// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Storage roots on Android: internal shared storage and any mounted removable SD card
// queried through Android's StorageManager (shells/android, StorageAccess.listStorageRoots).

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <jni.h>

#include "den/base/files.h"
#include "den/platform/pal.h"

namespace den::pal {

namespace {

std::string QueryRoots(JNIEnv* env, jobject activity) {
    std::string text;
    jclass activity_class = env->GetObjectClass(activity);
    jclass class_class = env->FindClass("java/lang/Class");
    jclass loader_class = env->FindClass("java/lang/ClassLoader");
    jmethodID get_loader = env->GetMethodID(class_class, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jmethodID load = env->GetMethodID(loader_class, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jobject loader = env->CallObjectMethod(activity_class, get_loader);
    jstring name = env->NewStringUTF("io.github.denarmo.emuden.StorageAccess");
    const auto storage_class = static_cast<jclass>(loader ? env->CallObjectMethod(loader, load, name) : nullptr);
    if (!env->ExceptionCheck() && storage_class) {
        jmethodID list_roots =
            env->GetStaticMethodID(storage_class, "listStorageRoots", "(Landroid/app/Activity;)Ljava/lang/String;");
        const auto result = static_cast<jstring>(
            list_roots && !env->ExceptionCheck() ? env->CallStaticObjectMethod(storage_class, list_roots, activity)
                                                  : nullptr);
        if (!env->ExceptionCheck() && result) {
            if (const char* chars = env->GetStringUTFChars(result, nullptr)) {
                text = chars;
                env->ReleaseStringUTFChars(result, chars);
            }
        }
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return text;
}

void AppendUnique(std::vector<std::filesystem::path>& roots, const std::filesystem::path& candidate) {
    std::error_code ec;
    if (candidate.empty() || !std::filesystem::is_directory(candidate, ec)) {
        return;
    }
    const std::string key = PathToUtf8(candidate.lexically_normal());
    const bool already = std::any_of(
        roots.begin(), roots.end(),
        [&](const auto& existing) { return PathToUtf8(existing.lexically_normal()) == key; });
    if (!already) {
        roots.push_back(candidate);
    }
}

} // namespace

std::vector<std::filesystem::path> StorageRoots() {
    std::vector<std::filesystem::path> roots;
    if (auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
        if (const auto activity = static_cast<jobject>(SDL_GetAndroidActivity())) {
            env->PushLocalFrame(32);
            const std::string listed = QueryRoots(env, activity);
            env->PopLocalFrame(nullptr);
            env->DeleteLocalRef(activity);
            std::istringstream in(listed);
            for (std::string line; std::getline(in, line);) {
                if (!line.empty()) {
                    AppendUnique(roots, PathFromUtf8(line));
                }
            }
        }
    }
    if (const std::string home = GetEnv("HOME"); !home.empty()) {
        AppendUnique(roots, PathFromUtf8(home));
    }
    AppendUnique(roots, "/storage/emulated/0");
    std::error_code ec;
    if (std::filesystem::is_directory("/storage", ec)) {
        for (const std::filesystem::path& entry : ListDirectory("/storage")) {
            const std::string name = PathToUtf8(entry.filename());
            if (!name.empty() && name != "self" && name != "emulated") {
                AppendUnique(roots, entry);
            }
        }
    }
    return roots;
}

OsReleaseInfo OsRelease() {
    return {};
}

} // namespace den::pal
