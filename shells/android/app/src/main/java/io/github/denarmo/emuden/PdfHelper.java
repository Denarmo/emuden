// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.denarmo.emuden;

import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.pdf.PdfRenderer;
import android.os.ParcelFileDescriptor;
import java.io.File;
import java.nio.ByteBuffer;

/** Renders PDF pages via Android's built-in PdfRenderer (API 21+). Safe from worker threads. */
public final class PdfHelper {
    private PdfHelper() {}

    /**
     * Returns float[2]: { pageCount, firstPageAspect }, or null on error.
     */
    public static float[] inspect(String path) {
        if (path == null || path.isEmpty()) {
            return null;
        }
        ParcelFileDescriptor pfd = null;
        PdfRenderer renderer = null;
        try {
            File file = new File(path);
            if (!file.isFile()) {
                return null;
            }
            pfd = ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
            renderer = new PdfRenderer(pfd);
            int count = renderer.getPageCount();
            if (count <= 0) {
                return null;
            }
            float aspect = 0.72f;
            PdfRenderer.Page page = renderer.openPage(0);
            try {
                int w = page.getWidth();
                int h = page.getHeight();
                if (w > 0 && h > 0) {
                    aspect = Math.max(0.25f, Math.min(4.0f, (float) w / (float) h));
                }
            } finally {
                page.close();
            }
            return new float[] { (float) count, aspect };
        } catch (Throwable ignored) {
            return null;
        } finally {
            if (renderer != null) {
                try { renderer.close(); } catch (Throwable ignored) {}
            }
            if (pfd != null) {
                try { pfd.close(); } catch (Throwable ignored) {}
            }
        }
    }

    /**
     * Renders 0-based pageIndex into RGBA8 bytes prefixed by 8 bytes: big-endian width, height.
     */
    public static byte[] renderPage(String path, int pageIndex, int maxSide, boolean transparentBg) {
        if (path == null || path.isEmpty() || pageIndex < 0) {
            return null;
        }
        int clampedMax = Math.max(64, Math.min(4096, maxSide));
        ParcelFileDescriptor pfd = null;
        PdfRenderer renderer = null;
        Bitmap bitmap = null;
        try {
            File file = new File(path);
            if (!file.isFile()) {
                return null;
            }
            pfd = ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
            renderer = new PdfRenderer(pfd);
            if (pageIndex >= renderer.getPageCount()) {
                return null;
            }
            PdfRenderer.Page page = renderer.openPage(pageIndex);
            int dstW;
            int dstH;
            try {
                int srcW = Math.max(1, page.getWidth());
                int srcH = Math.max(1, page.getHeight());
                float scale = (float) clampedMax / (float) Math.max(srcW, srcH);
                dstW = Math.max(1, Math.round(srcW * scale));
                dstH = Math.max(1, Math.round(srcH * scale));
                bitmap = Bitmap.createBitmap(dstW, dstH, Bitmap.Config.ARGB_8888);
                bitmap.eraseColor(transparentBg ? Color.TRANSPARENT : Color.WHITE);
                page.render(bitmap, null, null, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
            } finally {
                page.close();
            }
            int pixelBytes = dstW * dstH * 4;
            byte[] out = new byte[8 + pixelBytes];
            out[0] = (byte) ((dstW >>> 24) & 0xFF);
            out[1] = (byte) ((dstW >>> 16) & 0xFF);
            out[2] = (byte) ((dstW >>> 8) & 0xFF);
            out[3] = (byte) (dstW & 0xFF);
            out[4] = (byte) ((dstH >>> 24) & 0xFF);
            out[5] = (byte) ((dstH >>> 16) & 0xFF);
            out[6] = (byte) ((dstH >>> 8) & 0xFF);
            out[7] = (byte) (dstH & 0xFF);
            // Bitmap.copyPixelsToBuffer on ARGB_8888 produces RGBA byte order on Android.
            ByteBuffer buf = ByteBuffer.wrap(out, 8, pixelBytes);
            bitmap.copyPixelsToBuffer(buf);
            return out;
        } catch (Throwable ignored) {
            return null;
        } finally {
            if (bitmap != null) {
                bitmap.recycle();
            }
            if (renderer != null) {
                try { renderer.close(); } catch (Throwable ignored) {}
            }
            if (pfd != null) {
                try { pfd.close(); } catch (Throwable ignored) {}
            }
        }
    }
}
