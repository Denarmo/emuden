// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Engine apps on Android: EngineApps.java (shells/android) asks the package manager, runs
// the PackageInstaller session and builds the PLAY intent.

#include <cstdlib>
#include <mutex>

#include <EGL/egl.h>
#include <android/native_window_jni.h>

#include "den/base/files.h"
#include "den/platform/engine_apps.h"
#include "jni_calls.h"

namespace den::pal::engine_apps {

namespace {

jint Where(apps::Display display) {
    return display == apps::Display::Main ? 1 : display == apps::Display::Second ? 2 : 0;
}

// A static String method of the activity taking strings: "" is fine, "error:..." is not.
Status Answer(const jni::ActivityCall& call, jobject answer) {
    if (call.Threw()) {
        return Status::Fail("The engine app could not be reached.");
    }
    const std::string text = call.Take(answer);
    if (text.rfind("error:", 0) == 0) {
        return Status::Fail(text.substr(6));
    }
    return {};
}

Status CallWithText(const char* name, const std::string& text) {
    const jni::ActivityCall call;
    const jmethodID method = call.Method(name, "(Ljava/lang/String;)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot start engine apps.");
    }
    jstring value = call.env->NewStringUTF(text.c_str());
    jobject answer = call.env->CallStaticObjectMethod(call.activity_class, method, value);
    call.env->DeleteLocalRef(value);
    return Answer(call, answer);
}

} // namespace

bool Available() {
    return true;
}

Installed Query(const std::string& package) {
    Installed out;
    const jni::ActivityCall call;
    const jmethodID method = call.Method("engineQuery", "(Ljava/lang/String;)Ljava/lang/String;");
    if (!method) {
        return out;
    }
    jstring name = call.env->NewStringUTF(package.c_str());
    jobject answer = call.env->CallStaticObjectMethod(call.activity_class, method, name);
    call.env->DeleteLocalRef(name);
    if (call.Threw()) {
        return out;
    }
    // "<cert hex>|<version code>|<plays 0/1>|<version name>", or "" when not installed.
    const std::string text = call.Take(answer);
    const std::size_t a = text.find('|');
    const std::size_t b = a == std::string::npos ? a : text.find('|', a + 1);
    const std::size_t c = b == std::string::npos ? b : text.find('|', b + 1);
    if (c == std::string::npos) {
        return out;
    }
    out.present = true;
    out.cert_sha256 = text.substr(0, a);
    out.version_code = std::strtoll(text.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
    out.plays = text.substr(b + 1, c - b - 1) == "1";
    out.version_name = text.substr(c + 1);
    return out;
}

Status Install(const std::filesystem::path& apk) {
    return CallWithText("engineInstall", PathToUtf8(apk));
}

Status OpenStore(const std::string& url) {
    return CallWithText("engineStore", url);
}

Status Play(const PlayRequest& request) {
    const jni::ActivityCall call;
    const jmethodID method =
        call.Method("enginePlay", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILjava/lang/String;"
                                  "Ljava/lang/String;ZILjava/lang/String;Ljava/lang/String;Ljava/lang/String;"
                                  "Ljava/lang/String;)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot start engine apps.");
    }
    JNIEnv* env = call.env;
    jstring package = env->NewStringUTF(request.package.c_str());
    jstring cert = env->NewStringUTF(request.cert_sha256.c_str());
    jstring content = env->NewStringUTF(PathToUtf8(request.content).c_str());
    jstring token = env->NewStringUTF(request.token.c_str());
    jstring session = env->NewStringUTF(request.session.c_str());
    jstring cover = env->NewStringUTF(PathToUtf8(request.cover).c_str());
    jstring gpu_driver = env->NewStringUTF(PathToUtf8(request.gpu_driver).c_str());
    jstring gpu_driver_id = env->NewStringUTF(request.gpu_driver_id.c_str());
    jstring mods_zip = env->NewStringUTF(PathToUtf8(request.mods_zip).c_str());
    jobject answer = env->CallStaticObjectMethod(call.activity_class, method, package, cert, content,
                                                 static_cast<jint>(request.port), token, session,
                                                 request.fullscreen ? JNI_TRUE : JNI_FALSE, Where(request.display),
                                                 cover, gpu_driver, gpu_driver_id, mods_zip);
    for (jstring text : {package, cert, content, token, session, cover, gpu_driver, gpu_driver_id, mods_zip}) {
        env->DeleteLocalRef(text);
    }
    return Answer(call, answer);
}

Status Open(const PlayRequest& request) {
    const jni::ActivityCall call;
    const jmethodID method =
        call.Method("engineOpen", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot start apps for games.");
    }
    JNIEnv* env = call.env;
    jstring package = env->NewStringUTF(request.package.c_str());
    jstring cert = env->NewStringUTF(request.cert_sha256.c_str());
    jstring content = env->NewStringUTF(PathToUtf8(request.content).c_str());
    jobject answer =
        env->CallStaticObjectMethod(call.activity_class, method, package, cert, content, Where(request.display));
    for (jstring text : {package, cert, content}) {
        env->DeleteLocalRef(text);
    }
    return Answer(call, answer);
}

Status Resume(const std::string& package, apps::Display display) {
    const jni::ActivityCall call;
    const jmethodID method = call.Method("engineResume", "(Ljava/lang/String;I)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot start engine apps.");
    }
    jstring name = call.env->NewStringUTF(package.c_str());
    jobject answer = call.env->CallStaticObjectMethod(call.activity_class, method, name, Where(display));
    call.env->DeleteLocalRef(name);
    return Answer(call, answer);
}

Result<std::string> Share(const std::string& package, const std::filesystem::path& path) {
    const jni::ActivityCall call;
    const jmethodID method = call.Method("engineShare", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot share files with engine apps.");
    }
    jstring name = call.env->NewStringUTF(package.c_str());
    jstring file = call.env->NewStringUTF(PathToUtf8(path).c_str());
    jobject answer = call.env->CallStaticObjectMethod(call.activity_class, method, name, file);
    call.env->DeleteLocalRef(name);
    call.env->DeleteLocalRef(file);
    if (call.Threw()) {
        return Status::Fail("The engine app could not be reached.");
    }
    std::string text = call.Take(answer);
    if (text.empty() || text.rfind("error:", 0) == 0) {
        return Status::Fail(text.empty() ? "The file could not be shared." : text.substr(6));
    }
    return text;
}

Status Configure(const std::string& package, const std::string& cert_sha256, const std::string& fields) {
    const jni::ActivityCall call;
    const jmethodID method = call.Method(
        "engineConfigure", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (!method) {
        return Status::Fail("This build cannot set up engine apps.");
    }
    JNIEnv* env = call.env;
    jstring name = env->NewStringUTF(package.c_str());
    jstring cert = env->NewStringUTF(cert_sha256.c_str());
    jstring json = env->NewStringUTF(fields.c_str());
    jobject answer = env->CallStaticObjectMethod(call.activity_class, method, name, cert, json);
    call.env->DeleteLocalRef(name);
    call.env->DeleteLocalRef(cert);
    call.env->DeleteLocalRef(json);
    return Answer(call, answer);
}

namespace {

class OverlaySurfaceState {
public:
    bool Ready() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return window_ != nullptr && !failed_;
    }

    bool Drawing() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return drawing_;
    }

    void PixelSize(int& width, int& height) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        width = width_;
        height = height_;
    }

    bool BeginFrame() {
        mutex_.lock();
        if (!window_ || failed_ || !MakeSurface()) {
            mutex_.unlock();
            return false;
        }
        context_ = eglGetCurrentContext();
        main_draw_ = eglGetCurrentSurface(EGL_DRAW);
        main_read_ = eglGetCurrentSurface(EGL_READ);
        if (!eglMakeCurrent(display_, surface_, surface_, context_)) {
            failed_ = true;
            eglMakeCurrent(display_, main_draw_, main_read_, context_);
            mutex_.unlock();
            return false;
        }
        eglSwapInterval(display_, 1);
        EGLint w = 0, h = 0;
        if (eglQuerySurface(display_, surface_, EGL_WIDTH, &w) &&
            eglQuerySurface(display_, surface_, EGL_HEIGHT, &h) && w > 0 && h > 0) {
            width_ = w;
            height_ = h;
        }
        drawing_ = true;
        return true;
    }

    void EndFrame() {
        eglSwapBuffers(display_, surface_);
        eglMakeCurrent(display_, main_draw_, main_read_, context_);
        drawing_ = false;
        mutex_.unlock();
    }

    void TakePointer(std::vector<OverlayPointer>& out) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        out.insert(out.end(), pointer_.begin(), pointer_.end());
        pointer_.clear();
    }

    void SetWindow(ANativeWindow* window, int width, int height) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (window != window_) {
            DropSurface();
            if (window_) {
                ANativeWindow_release(window_);
            }
            window_ = window;
            failed_ = false;
            pointer_.clear();
        } else if (window) {
            ANativeWindow_release(window);
        }
        width_ = width;
        height_ = height;
    }

    void Touch(OverlayPointer::Kind kind, float x, float y) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (window_ && pointer_.size() < 256) {
            pointer_.push_back({kind, x, y});
        }
    }

private:
    bool MakeSurface() {
        if (surface_ != EGL_NO_SURFACE) {
            return true;
        }
        display_ = eglGetCurrentDisplay();
        const EGLContext context = eglGetCurrentContext();
        EGLint config_id = 0;
        EGLConfig config = nullptr;
        EGLint count = 0;
        if (display_ == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT ||
            !eglQueryContext(display_, context, EGL_CONFIG_ID, &config_id)) {
            return false;
        }
        const EGLint wanted[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
        if (eglChooseConfig(display_, wanted, &config, 1, &count) && count == 1) {
            surface_ = eglCreateWindowSurface(display_, config, window_, nullptr);
        }
        if (surface_ == EGL_NO_SURFACE) {
            failed_ = true;
            return false;
        }
        return true;
    }

    void DropSurface() {
        if (surface_ != EGL_NO_SURFACE) {
            eglDestroySurface(display_, surface_);
            surface_ = EGL_NO_SURFACE;
        }
    }

    mutable std::recursive_mutex mutex_;
    bool failed_ = false;
    bool drawing_ = false;
    ANativeWindow* window_ = nullptr;
    int width_ = 0, height_ = 0;
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLSurface surface_ = EGL_NO_SURFACE;
    EGLSurface main_draw_ = EGL_NO_SURFACE, main_read_ = EGL_NO_SURFACE;
    EGLContext context_ = EGL_NO_CONTEXT;
    std::vector<OverlayPointer> pointer_;
};

OverlaySurfaceState& Overlay() {
    static auto* state = new OverlaySurfaceState();
    return *state;
}

} // namespace

void ShowOverlay() {
    const jni::ActivityCall call;
    if (const jmethodID method = call.Method("engineOverlayShow", "()V")) {
        call.env->CallStaticVoidMethod(call.activity_class, method);
        call.Threw();
    }
}

bool HideOverlay() {
    const jni::ActivityCall call;
    const jmethodID method = call.Method("engineOverlayHide", "()Z");
    if (!method) {
        return false;
    }
    const jboolean result = call.env->CallStaticBooleanMethod(call.activity_class, method);
    return !call.Threw() && result != JNI_FALSE;
}

void CloseOverlay(bool return_home) {
    const jni::ActivityCall call;
    if (const jmethodID method = call.Method("engineOverlayClose", "(Z)V")) {
        call.env->CallStaticVoidMethod(call.activity_class, method, static_cast<jboolean>(return_home));
        call.Threw();
    }
}

bool OverlayReady() {
    return Overlay().Ready();
}

bool OverlayDrawing() {
    return Overlay().Drawing();
}

void OverlayPixelSize(int& width, int& height) {
    Overlay().PixelSize(width, height);
}

bool OverlayBeginFrame() {
    return Overlay().BeginFrame();
}

void OverlayEndFrame() {
    Overlay().EndFrame();
}

void TakeOverlayPointer(std::vector<OverlayPointer>& out) {
    Overlay().TakePointer(out);
}

bool CanPickGpuDriverZip() {
    return true;
}

bool PickGpuDriverZip() {
    const jni::ActivityCall call;
    const jmethodID method = call.Method("enginePickGpuDriverZip", "()Z");
    if (!method) {
        return false;
    }
    const jboolean result = call.env->CallStaticBooleanMethod(call.activity_class, method);
    return !call.Threw() && result != JNI_FALSE;
}

std::optional<std::filesystem::path> TakePickedGpuDriverZip() {
    const jni::ActivityCall call;
    const jmethodID method = call.Method("takePickedGpuDriverZip", "()Ljava/lang/String;");
    if (!method) {
        return std::nullopt;
    }
    auto value = static_cast<jstring>(call.env->CallStaticObjectMethod(call.activity_class, method));
    if (call.Threw() || value == nullptr) {
        if (value != nullptr) {
            call.env->DeleteLocalRef(value);
        }
        return std::nullopt;
    }
    const char* utf = call.env->GetStringUTFChars(value, nullptr);
    std::string text = utf != nullptr ? utf : "";
    if (utf != nullptr) {
        call.env->ReleaseStringUTFChars(value, utf);
    }
    call.env->DeleteLocalRef(value);
    if (text.empty()) {
        return std::nullopt;
    }
    return PathFromUtf8(text);
}

} // namespace den::pal::engine_apps

extern "C" {

JNIEXPORT void JNICALL Java_io_github_denarmo_emuden_EngineMenuActivity_nativeSurface(
    JNIEnv* env, jclass, jobject surface, jint width, jint height) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    den::pal::engine_apps::Overlay().SetWindow(window, width, height);
}

JNIEXPORT void JNICALL Java_io_github_denarmo_emuden_EngineMenuActivity_nativeTouch(
    JNIEnv*, jclass, jint kind, jfloat x, jfloat y) {
    using Kind = den::pal::engine_apps::OverlayPointer::Kind;
    den::pal::engine_apps::Overlay().Touch(kind == 0 ? Kind::Down : kind == 1 ? Kind::Move : Kind::Up, x, y);
}

} // extern "C"
