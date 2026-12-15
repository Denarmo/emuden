// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.denarmo.emuden;

import android.app.Activity;
import android.app.ActivityOptions;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLControllerManager;

/**
 * Translucent pause-menu overlay drawn directly over a running external engine app (such as DenNX)
 * by EmuDEN's shared GLES context and native loop. Because the window is translucent, the engine
 * activity remains visible underneath without swapping apps or recreating its Vulkan surface.
 */
public class EngineMenuActivity extends Activity {
    private static final String EXTRA_GENERATION = "io.github.denarmo.emuden.overlay_generation";
    private static final Object LOCK = new Object();
    private static EngineMenuActivity current;
    private static boolean overlayOpen;
    private static int openGeneration;
    private static int dismissGeneration;
    private static int lastDisplayId = -1;

    private OnBackInvokedCallback backCallback;
    private long lastBack;
    private volatile boolean visible;
    private volatile boolean topResumed;
    private int instanceGeneration;

    static boolean isVisible() {
        EngineMenuActivity instance;
        synchronized (LOCK) {
            instance = current;
        }
        return instance != null && !instance.isFinishing() && !instance.isDestroyed() && instance.visible;
    }

    static void show(Activity main) {
        if (main == null) {
            return;
        }
        final int displayId;
        final int targetGen;
        synchronized (LOCK) {
            displayId = lastDisplayId >= 0 ? lastDisplayId : SecondScreen.ownDisplayId(main);
            overlayOpen = true;
            targetGen = ++openGeneration;
            EngineMenuActivity existing = current;
            if (existing != null && !existing.isFinishing() && !existing.isDestroyed()) {
                existing.instanceGeneration = Math.max(existing.instanceGeneration, targetGen);
                return;
            }
        }
        main.runOnUiThread(() -> launchOverlay(main, displayId, targetGen));
    }

    /**
     * Raises the translucent overlay synchronously from the caller's thread while EmuDEN is
     * still in the foreground (used right after launching an engine PLAY intent so Android 10+
     * background activity launch restrictions do not block the loading overlay).
     */
    static void showImmediate(Activity main, int displayId) {
        if (main == null) {
            return;
        }
        final int targetGen;
        synchronized (LOCK) {
            lastDisplayId = displayId;
            overlayOpen = true;
            targetGen = ++openGeneration;
        }
        launchOverlay(main, displayId, targetGen);
    }

    private static void launchOverlay(Activity main, int displayId, int targetGen) {
        synchronized (LOCK) {
            if (!overlayOpen || targetGen <= dismissGeneration) {
                return;
            }
            EngineMenuActivity existing = current;
            if (existing != null && !existing.isFinishing() && !existing.isDestroyed()) {
                existing.instanceGeneration = Math.max(existing.instanceGeneration, targetGen);
                return;
            }
        }
        Intent intent = new Intent(main, EngineMenuActivity.class)
                .setAction(Intent.ACTION_MAIN)
                .putExtra(EXTRA_GENERATION, targetGen)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_SINGLE_TOP
                        | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                        | Intent.FLAG_ACTIVITY_NO_ANIMATION);
        ActivityOptions options = ActivityOptions.makeCustomAnimation(main, 0, 0);
        if (displayId >= 0) {
            options.setLaunchDisplayId(displayId);
        }
        try {
            main.startActivity(intent, options.toBundle());
        } catch (RuntimeException ignored) {
            // Best-effort; if blocked by the system the engine still runs underneath.
        }
    }

    static boolean hide() {
        final boolean wasActive;
        final EngineMenuActivity snapshot;
        synchronized (LOCK) {
            wasActive = overlayOpen || (current != null && !current.isFinishing() && !current.isDestroyed());
            overlayOpen = false;
            dismissGeneration = ++openGeneration;
            snapshot = current;
        }
        Activity host = EmuDenActivity.current();
        Runnable task = () -> {
            EngineMenuActivity instance;
            synchronized (LOCK) {
                if (overlayOpen) {
                    return; // a newer session opened the overlay before this UI task ran
                }
                instance = current;
            }
            if (instance != null && !instance.isFinishing()) {
                instance.finish();
                instance.disableTransitions();
            }
        };
        if (host != null) {
            host.runOnUiThread(task);
        } else if (snapshot != null) {
            snapshot.runOnUiThread(task);
        }
        return wasActive;
    }

    static void close(Activity main, boolean returnHome) {
        final EngineMenuActivity snapshot;
        synchronized (LOCK) {
            overlayOpen = false;
            dismissGeneration = ++openGeneration;
            snapshot = current;
        }
        Runnable task = () -> {
            EngineMenuActivity instance;
            synchronized (LOCK) {
                if (overlayOpen) {
                    return; // a newer session opened the overlay before this UI task ran
                }
                instance = current;
            }
            boolean overlayVisible = instance != null && !instance.isFinishing() && !instance.isDestroyed()
                    && instance.visible;
            if (returnHome && main != null && !EmuDenActivity.isForeground()
                    && (overlayVisible || EmuDenActivity.hasVisibleActivity())) {
                FocusHop.home(main);
            }
            if (instance != null && !instance.isFinishing()) {
                instance.finish();
                instance.disableTransitions();
            }
        };
        if (main != null) {
            main.runOnUiThread(task);
        } else if (snapshot != null) {
            snapshot.runOnUiThread(task);
        }
    }

    private boolean acceptIntent(Intent intent) {
        int intentGen = intent != null ? intent.getIntExtra(EXTRA_GENERATION, -1) : -1;
        synchronized (LOCK) {
            // Stale queued launch from before hide()/close(): dismiss immediately so it never
            // steals focus or covers a game that already reached first_frame or resumed.
            // Concurrent open intents (e.g. engine MENU_INTENT racing with ECP ShowOverlay) both
            // have intentGen > dismissGeneration while overlayOpen is true and must not dismiss.
            if (intentGen >= 0 && (!overlayOpen || intentGen <= dismissGeneration)) {
                return false;
            }
            // PendingIntent from the engine (MENU_INTENT) has no generation extra: treat as live.
            if (intentGen < 0) {
                overlayOpen = true;
                intentGen = ++openGeneration;
            }
            instanceGeneration = Math.max(instanceGeneration, intentGen);
            current = this;
            return true;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (EmuDenActivity.current() == null || !acceptIntent(getIntent())) {
            finish();
            disableTransitions();
            return;
        }
        disableTransitions();

        Window window = getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
        setVolumeControlStream(AudioManager.STREAM_MUSIC);

        OverlaySurface surface = new OverlaySurface(this);
        surface.setZOrderOnTop(true);
        surface.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        surface.setFocusable(true);
        surface.setFocusableInTouchMode(true);
        setContentView(surface);
        surface.requestFocus();
        immersive();

        if (Build.VERSION.SDK_INT >= 33) {
            backCallback = this::back;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback);
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (!acceptIntent(intent)) {
            finish();
            disableTransitions();
            return;
        }
        disableTransitions();
        immersive();
    }

    @Override
    protected void onStart() {
        super.onStart();
        visible = true;
    }

    @Override
    protected void onResume() {
        super.onResume();
        visible = true;
        topResumed = true;
        immersive();
    }

    @Override
    protected void onPause() {
        topResumed = false;
        super.onPause();
    }

    @Override
    protected void onStop() {
        visible = false;
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        visible = false;
        synchronized (LOCK) {
            if (current == this) {
                current = null;
                if (instanceGeneration >= openGeneration) {
                    overlayOpen = false;
                }
            }
        }
        if (backCallback != null && Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback);
            backCallback = null;
        }
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            immersive();
        }
    }

    @SuppressWarnings("deprecation")
    private void disableTransitions() {
        overridePendingTransition(0, 0);
        if (Build.VERSION.SDK_INT >= 34) {
            overrideActivityTransition(OVERRIDE_TRANSITION_OPEN, 0, 0);
            overrideActivityTransition(OVERRIDE_TRANSITION_CLOSE, 0, 0);
        }
    }

    @SuppressWarnings("deprecation")
    private void immersive() {
        Window window = getWindow();
        if (window == null) {
            return;
        }
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false);
            WindowInsetsController insets = window.getInsetsController();
            if (insets != null) {
                insets.hide(WindowInsets.Type.systemBars());
                insets.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        }
        window.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
    }

    private void back() {
        long now = SystemClock.uptimeMillis();
        if (now - lastBack < 80) {
            return;
        }
        lastBack = now;
        if (EmuDenActivity.current() == null) {
            finish();
            disableTransitions();
            return;
        }
        EmuDenActivity.backFromPanel();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (isFinishing()) {
            return true;
        }
        int code = event.getKeyCode();
        if (code == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled()) {
                back();
            }
            return true;
        }
        if (code == KeyEvent.KEYCODE_VOLUME_DOWN || code == KeyEvent.KEYCODE_VOLUME_UP
                || code == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.dispatchKeyEvent(event);
        }
        try {
            if (SDLActivity.handleKeyEvent(getWindow().getDecorView(), code, event, null)) {
                return true;
            }
        } catch (UnsatisfiedLinkError e) {
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (isFinishing()) {
            return true;
        }
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
            try {
                return SDLControllerManager.handleJoystickMotionEvent(event);
            } catch (UnsatisfiedLinkError e) {
                return true;
            }
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private static final class OverlaySurface extends SurfaceView
            implements SurfaceHolder.Callback, View.OnTouchListener {
        private int pointer = -1;

        OverlaySurface(Context context) {
            super(context);
            getHolder().addCallback(this);
            setOnTouchListener(this);
        }

        @Override
        public void surfaceCreated(SurfaceHolder holder) {
        }

        @Override
        public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            nativeSurface(holder.getSurface(), width, height);
        }

        @Override
        public void surfaceDestroyed(SurfaceHolder holder) {
            nativeSurface(null, 0, 0);
        }

        @Override
        public boolean onTouch(View view, MotionEvent event) {
            int index = event.getActionIndex();
            switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                pointer = event.getPointerId(index);
                nativeTouch(0, event.getX(index), event.getY(index));
                break;
            case MotionEvent.ACTION_MOVE: {
                int at = event.findPointerIndex(pointer);
                if (at >= 0) {
                    nativeTouch(1, event.getX(at), event.getY(at));
                }
                break;
            }
            case MotionEvent.ACTION_POINTER_UP:
                if (event.getPointerId(index) != pointer) {
                    break;
                }
            case MotionEvent.ACTION_UP:
                if (pointer >= 0) {
                    nativeTouch(2, event.getX(index), event.getY(index));
                    pointer = -1;
                }
                break;
            case MotionEvent.ACTION_CANCEL:
                if (pointer >= 0) {
                    nativeTouch(2, -100000.0f, -100000.0f);
                    pointer = -1;
                }
                break;
            default:
                break;
            }
            return true;
        }
    }

    private static native void nativeSurface(Surface surface, int width, int height);

    private static native void nativeTouch(int kind, float x, float y);
}
