// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Android PDF inspection and rasterization via android.graphics.pdf.PdfRenderer (PdfHelper.java).

#include <algorithm>
#include <cstdint>
#include <string>

#include <SDL3/SDL.h>
#include <jni.h>

#include "den/base/files.h"
#include "den/platform/pdf.h"
#include "pdf_fallback.h"

namespace den::pal {

namespace {

jclass LoadPdfHelper(JNIEnv* env, jobject activity) {
    jclass activity_class = env->GetObjectClass(activity);
    jclass class_class = env->FindClass("java/lang/Class");
    jclass loader_class = env->FindClass("java/lang/ClassLoader");
    jmethodID get_loader = env->GetMethodID(class_class, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jmethodID load = env->GetMethodID(loader_class, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jobject loader = env->CallObjectMethod(activity_class, get_loader);
    jstring name = env->NewStringUTF("io.github.denarmo.emuden.PdfHelper");
    auto cls = static_cast<jclass>(loader ? env->CallObjectMethod(loader, load, name) : nullptr);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        cls = nullptr;
    }
    return cls;
}

} // namespace

Result<PdfInfo> InspectPdf(const std::filesystem::path& path) {
    if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
        if (const auto activity = static_cast<jobject>(SDL_GetAndroidActivity())) {
            env->PushLocalFrame(32);
            PdfInfo info;
            bool ok = false;
            if (jclass cls = LoadPdfHelper(env, activity)) {
                jmethodID mid = env->GetStaticMethodID(cls, "inspect", "(Ljava/lang/String;)[F");
                if (mid && !env->ExceptionCheck()) {
                    jstring jpath = env->NewStringUTF(PathToUtf8(path).c_str());
                    auto arr = static_cast<jfloatArray>(env->CallStaticObjectMethod(cls, mid, jpath));
                    if (!env->ExceptionCheck() && arr && env->GetArrayLength(arr) >= 2) {
                        jfloat vals[2] = {0.0f, 0.72f};
                        env->GetFloatArrayRegion(arr, 0, 2, vals);
                        info.page_count = static_cast<int>(vals[0]);
                        info.first_page_aspect = std::clamp(vals[1], 0.25f, 4.0f);
                        ok = info.page_count > 0;
                    }
                }
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            env->PopLocalFrame(nullptr);
            env->DeleteLocalRef(activity);
            if (ok) {
                return info;
            }
        }
    }
    return pdf_fallback::Inspect(path);
}

Result<PdfRenderedPage> RenderPdfPage(const std::filesystem::path& path, int page_index,
                                      const PdfRenderOptions& options) {
    if (page_index < 0) {
        return Status::Fail("invalid PDF page index");
    }
    if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
        if (const auto activity = static_cast<jobject>(SDL_GetAndroidActivity())) {
            env->PushLocalFrame(32);
            PdfRenderedPage out;
            bool ok = false;
            if (jclass cls = LoadPdfHelper(env, activity)) {
                jmethodID mid =
                    env->GetStaticMethodID(cls, "renderPage", "(Ljava/lang/String;IIZ)[B");
                if (mid && !env->ExceptionCheck()) {
                    jstring jpath = env->NewStringUTF(PathToUtf8(path).c_str());
                    auto arr = static_cast<jbyteArray>(env->CallStaticObjectMethod(
                        cls, mid, jpath, static_cast<jint>(page_index),
                        static_cast<jint>(std::clamp(options.max_side, 64, 4096)),
                        static_cast<jboolean>(options.transparent_background ? JNI_TRUE : JNI_FALSE)));
                    if (!env->ExceptionCheck() && arr) {
                        const jsize len = env->GetArrayLength(arr);
                        if (len > 8) {
                            std::vector<std::uint8_t> raw(static_cast<std::size_t>(len));
                            env->GetByteArrayRegion(arr, 0, len,
                                                    reinterpret_cast<jbyte*>(raw.data()));
                            const int w = (static_cast<int>(raw[0]) << 24) |
                                          (static_cast<int>(raw[1]) << 16) |
                                          (static_cast<int>(raw[2]) << 8) | static_cast<int>(raw[3]);
                            const int h = (static_cast<int>(raw[4]) << 24) |
                                          (static_cast<int>(raw[5]) << 16) |
                                          (static_cast<int>(raw[6]) << 8) | static_cast<int>(raw[7]);
                            if (w > 0 && h > 0 &&
                                static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u ==
                                    raw.size() - 8u) {
                                out.width = w;
                                out.height = h;
                                out.rgba.assign(raw.begin() + 8, raw.end());
                                ok = true;
                            }
                        }
                    }
                }
            }
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            env->PopLocalFrame(nullptr);
            env->DeleteLocalRef(activity);
            if (ok) {
                return out;
            }
        }
    }
    return pdf_fallback::RenderPage(path, page_index);
}

} // namespace den::pal
