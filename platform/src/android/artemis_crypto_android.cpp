// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Android implementation of Artemis pairing crypto & mutual-TLS HTTP, bridged via JNI to
// io.github.denarmo.emuden.ArtemisCrypto (loaded through the activity's ClassLoader so background
// worker threads resolve it without touching EmuDenActivity.java).

#include "den/platform/artemis_crypto.h"

#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <jni.h>

namespace den::pal::artemis {

namespace {

std::mutex g_class_mutex;
jclass g_artemis_class = nullptr;

std::string TakeString(JNIEnv* env, jobject obj) {
    if (!obj) {
        return {};
    }
    const auto str = static_cast<jstring>(obj);
    const char* chars = env->GetStringUTFChars(str, nullptr);
    std::string out = chars ? chars : "";
    if (chars) {
        env->ReleaseStringUTFChars(str, chars);
    }
    return out;
}

std::string TakeException(JNIEnv* env) {
    if (!env || !env->ExceptionCheck()) {
        return {};
    }
    jthrowable ex = env->ExceptionOccurred();
    env->ExceptionClear();
    if (!ex) {
        return "Java exception in ArtemisCrypto";
    }
    jclass ex_cls = env->GetObjectClass(ex);
    jmethodID get_msg = env->GetMethodID(ex_cls, "getMessage", "()Ljava/lang/String;");
    std::string msg;
    if (get_msg) {
        msg = TakeString(env, env->CallObjectMethod(ex, get_msg));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    if (msg.empty()) {
        msg = "ArtemisCrypto Java exception";
    }
    return msg;
}

jclass GetArtemisClass(JNIEnv* env, std::string& error) {
    std::lock_guard lock(g_class_mutex);
    if (g_artemis_class) {
        return g_artemis_class;
    }
    const auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!activity) {
        error = "No Android activity available for ArtemisCrypto.";
        return nullptr;
    }
    jclass act_cls = env->GetObjectClass(activity);
    jclass class_cls = env->FindClass("java/lang/Class");
    jmethodID get_loader = env->GetMethodID(class_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject loader = env->CallObjectMethod(act_cls, get_loader);
    if (env->ExceptionCheck() || !loader) {
        error = TakeException(env);
        return nullptr;
    }
    jclass loader_cls = env->FindClass("java/lang/ClassLoader");
    jmethodID load_class = env->GetMethodID(loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring cls_name = env->NewStringUTF("io.github.denarmo.emuden.ArtemisCrypto");
    auto loaded = static_cast<jclass>(env->CallObjectMethod(loader, load_class, cls_name));
    if (env->ExceptionCheck() || !loaded) {
        error = TakeException(env);
        return nullptr;
    }
    g_artemis_class = static_cast<jclass>(env->NewGlobalRef(loaded));
    return g_artemis_class;
}

jbyteArray ToByteArray(JNIEnv* env, std::span<const std::uint8_t> data) {
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(data.size()));
    if (arr && !data.empty()) {
        env->SetByteArrayRegion(arr, 0, static_cast<jsize>(data.size()),
                                reinterpret_cast<const jbyte*>(data.data()));
    }
    return arr;
}

std::vector<std::uint8_t> FromByteArray(JNIEnv* env, jbyteArray arr) {
    if (!arr) {
        return {};
    }
    const jsize len = env->GetArrayLength(arr);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(len));
    if (len > 0) {
        env->GetByteArrayRegion(arr, 0, len, reinterpret_cast<jbyte*>(out.data()));
    }
    return out;
}

struct ScopedJniFrame {
    JNIEnv* env = nullptr;
    bool ok = false;

    ScopedJniFrame() {
        env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        if (env && env->PushLocalFrame(64) == 0) {
            ok = true;
        }
    }
    ~ScopedJniFrame() {
        if (ok && env) {
            env->PopLocalFrame(nullptr);
        }
    }
};

Result<std::vector<std::uint8_t>> Aes128EcbOp(std::span<const std::uint8_t> key,
                                              std::span<const std::uint8_t> input,
                                              bool encrypt) {
    if (key.size() != 16) {
        return Status::Fail("AES-128 key must be 16 bytes.");
    }
    if (input.empty() || (input.size() % 16) != 0) {
        return Status::Fail("AES-128-ECB input length must be a non-zero multiple of 16 bytes.");
    }
    ScopedJniFrame jni;
    if (!jni.ok) {
        return Status::Fail("No Android JNI environment.");
    }
    std::string err;
    jclass cls = GetArtemisClass(jni.env, err);
    if (!cls) {
        return Status::Fail(err);
    }
    jmethodID mid = jni.env->GetStaticMethodID(cls, "aes128Ecb", "([B[BZ)[B");
    if (!mid) {
        return Status::Fail(TakeException(jni.env));
    }
    auto res = static_cast<jbyteArray>(jni.env->CallStaticObjectMethod(
        cls, mid, ToByteArray(jni.env, key), ToByteArray(jni.env, input), static_cast<jboolean>(encrypt)));
    if (jni.env->ExceptionCheck() || !res) {
        return Status::Fail(TakeException(jni.env));
    }
    return FromByteArray(jni.env, res);
}

Result<bool> RsaVerifyCertImpl(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature,
                               bool sha256) {
    ScopedJniFrame jni;
    if (!jni.ok) {
        return Status::Fail("No Android JNI environment.");
    }
    std::string err;
    jclass cls = GetArtemisClass(jni.env, err);
    if (!cls) {
        return Status::Fail(err);
    }
    jmethodID mid = jni.env->GetStaticMethodID(cls, "rsaVerifyCert", "(Ljava/lang/String;[B[BZ)Z");
    if (!mid) {
        return Status::Fail(TakeException(jni.env));
    }
    const std::string cert_copy(cert_pem);
    const jboolean ok = jni.env->CallStaticBooleanMethod(
        cls, mid, jni.env->NewStringUTF(cert_copy.c_str()), ToByteArray(jni.env, data),
        ToByteArray(jni.env, signature), static_cast<jboolean>(sha256));
    if (jni.env->ExceptionCheck()) {
        return Status::Fail(TakeException(jni.env));
    }
    return ok == JNI_TRUE;
}

} // namespace

Result<ClientKeyPair> GenerateClientCertAndKey(std::string_view common_name) {
    ScopedJniFrame jni;
    if (!jni.ok) {
        return Status::Fail("No Android JNI environment.");
    }
    std::string err;
    jclass cls = GetArtemisClass(jni.env, err);
    if (!cls) {
        return Status::Fail(err);
    }
    jmethodID mid =
        jni.env->GetStaticMethodID(cls, "generateClientCertAndKey", "(Ljava/lang/String;)[Ljava/lang/String;");
    if (!mid) {
        return Status::Fail(TakeException(jni.env));
    }
    const std::string cn(common_name);
    auto arr = static_cast<jobjectArray>(
        jni.env->CallStaticObjectMethod(cls, mid, jni.env->NewStringUTF(cn.c_str())));
    if (jni.env->ExceptionCheck() || !arr || jni.env->GetArrayLength(arr) < 4) {
        return Status::Fail(TakeException(jni.env));
    }
    const std::string java_err = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 3));
    if (!java_err.empty()) {
        return Status::Fail(java_err);
    }
    ClientKeyPair out;
    out.cert_pem = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 0));
    out.key_pem = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 1));
    out.cert_der_sha256 = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 2));
    return out;
}

Result<std::vector<std::uint8_t>> RandomBytes(std::size_t count) {
    ScopedJniFrame jni;
    if (!jni.ok) {
        return Status::Fail("No Android JNI environment.");
    }
    std::string err;
    jclass cls = GetArtemisClass(jni.env, err);
    if (!cls) {
        return Status::Fail(err);
    }
    jmethodID mid = jni.env->GetStaticMethodID(cls, "randomBytes", "(I)[B");
    if (!mid) {
        return Status::Fail(TakeException(jni.env));
    }
    auto res = static_cast<jbyteArray>(jni.env->CallStaticObjectMethod(cls, mid, static_cast<jint>(count)));
    if (jni.env->ExceptionCheck() || !res) {
        return Status::Fail(TakeException(jni.env));
    }
    return FromByteArray(jni.env, res);
}

Result<std::vector<std::uint8_t>> Aes128EcbEncrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> plaintext) {
    return Aes128EcbOp(key, plaintext, true);
}

Result<std::vector<std::uint8_t>> Aes128EcbDecrypt(std::span<const std::uint8_t> key,
                                                   std::span<const std::uint8_t> ciphertext) {
    return Aes128EcbOp(key, ciphertext, false);
}

Result<std::vector<std::uint8_t>> RsaSha256Sign(std::string_view key_pem,
                                                std::span<const std::uint8_t> data) {
    ScopedJniFrame jni;
    if (!jni.ok) {
        return Status::Fail("No Android JNI environment.");
    }
    std::string err;
    jclass cls = GetArtemisClass(jni.env, err);
    if (!cls) {
        return Status::Fail(err);
    }
    jmethodID mid = jni.env->GetStaticMethodID(cls, "rsaSha256Sign", "(Ljava/lang/String;[B)[B");
    if (!mid) {
        return Status::Fail(TakeException(jni.env));
    }
    const std::string key_copy(key_pem);
    auto res = static_cast<jbyteArray>(jni.env->CallStaticObjectMethod(
        cls, mid, jni.env->NewStringUTF(key_copy.c_str()), ToByteArray(jni.env, data)));
    if (jni.env->ExceptionCheck() || !res) {
        return Status::Fail(TakeException(jni.env));
    }
    return FromByteArray(jni.env, res);
}

Result<bool> RsaSha256VerifyCert(std::string_view cert_pem,
                                 std::span<const std::uint8_t> data,
                                 std::span<const std::uint8_t> signature) {
    return RsaVerifyCertImpl(cert_pem, data, signature, true);
}

Result<bool> RsaSha1VerifyCert(std::string_view cert_pem,
                               std::span<const std::uint8_t> data,
                               std::span<const std::uint8_t> signature) {
    return RsaVerifyCertImpl(cert_pem, data, signature, false);
}

MutualTlsResponse MutualTlsHttpGet(const MutualTlsRequest& request) {
    MutualTlsResponse resp;
    ScopedJniFrame jni;
    if (!jni.ok) {
        resp.error = "No Android JNI environment.";
        return resp;
    }
    jclass cls = GetArtemisClass(jni.env, resp.error);
    if (!cls) {
        return resp;
    }
    jmethodID mid = jni.env->GetStaticMethodID(
        cls, "mutualTlsHttpGetRaw",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)[Ljava/lang/Object;");
    if (!mid) {
        resp.error = TakeException(jni.env);
        return resp;
    }
    auto arr = static_cast<jobjectArray>(jni.env->CallStaticObjectMethod(
        cls, mid,
        jni.env->NewStringUTF(request.url.c_str()),
        jni.env->NewStringUTF(request.client_cert_pem.c_str()),
        jni.env->NewStringUTF(request.client_key_pem.c_str()),
        jni.env->NewStringUTF(request.pinned_server_cert_pem.c_str()),
        static_cast<jint>(request.timeout_seconds)));
    if (jni.env->ExceptionCheck() || !arr || jni.env->GetArrayLength(arr) < 3) {
        resp.error = TakeException(jni.env);
        return resp;
    }
    if (jobject status_obj = jni.env->GetObjectArrayElement(arr, 0)) {
        if (jclass int_cls = jni.env->GetObjectClass(status_obj)) {
            if (jmethodID int_val = jni.env->GetMethodID(int_cls, "intValue", "()I")) {
                resp.status = static_cast<int>(jni.env->CallIntMethod(status_obj, int_val));
            }
        }
    }
    if (jobject body_obj = jni.env->GetObjectArrayElement(arr, 1)) {
        auto body_bytes = static_cast<jbyteArray>(body_obj);
        const jsize len = jni.env->GetArrayLength(body_bytes);
        if (len > 0) {
            jbyte* raw = jni.env->GetByteArrayElements(body_bytes, nullptr);
            if (raw) {
                resp.body.assign(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(len));
                jni.env->ReleaseByteArrayElements(body_bytes, raw, JNI_ABORT);
            }
        }
    }
    resp.error = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 2));
    return resp;
}

HttpResponse PlainHttpGet(const std::string& url, int timeout_seconds) {
    HttpResponse resp;
    ScopedJniFrame jni;
    if (!jni.ok) {
        resp.error = "No Android JNI environment.";
        return resp;
    }
    jclass cls = GetArtemisClass(jni.env, resp.error);
    if (!cls) {
        return resp;
    }
    jmethodID mid =
        jni.env->GetStaticMethodID(cls, "plainHttpGet", "(Ljava/lang/String;I)[Ljava/lang/String;");
    if (!mid) {
        resp.error = TakeException(jni.env);
        return resp;
    }
    auto arr = static_cast<jobjectArray>(jni.env->CallStaticObjectMethod(
        cls, mid, jni.env->NewStringUTF(url.c_str()), static_cast<jint>(timeout_seconds)));
    if (jni.env->ExceptionCheck() || !arr || jni.env->GetArrayLength(arr) < 3) {
        resp.error = TakeException(jni.env);
        return resp;
    }
    const std::string status_str = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 0));
    resp.status = static_cast<int>(std::strtol(status_str.c_str(), nullptr, 10));
    resp.body = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 1));
    resp.error = TakeString(jni.env, jni.env->GetObjectArrayElement(arr, 2));
    resp.received = resp.body.size();
    return resp;
}

} // namespace den::pal::artemis
