// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstring>
#include <filesystem>
#include <set>
#include <thread>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/base/jobs.h"
#include "den/gfx/canvas.h"
#include "den/gfx/device.h"
#include "den/gfx/gl.h"
#include "den/gfx/images.h"
#include "den/gfx/mesh3d.h"
#include "den/gfx/text.h"

using namespace den;
using namespace den::gfx;

namespace {

struct MockGlState {
    unsigned int next_id = 1;
    std::set<unsigned int> textures;
    std::set<unsigned int> framebuffers;
    std::set<unsigned int> renderbuffers;
    int deleted_textures = 0;
    int flushes = 0;

    void Reset() {
        next_id = 1;
        textures.clear();
        framebuffers.clear();
        renderbuffers.clear();
        deleted_textures = 0;
        flushes = 0;
    }
};

MockGlState g_gl;

template <typename Fn>
struct Stub;

template <typename R, typename... Args>
struct Stub<R (*)(Args...)> {
    static R Call(Args...) {
        if constexpr (!std::is_void_v<R>) {
            return R{};
        }
    }
};

void GenIds(gl::Sizei n, gl::UInt* out, std::set<unsigned int>& bucket) {
    for (gl::Sizei i = 0; i < n; ++i) {
        const unsigned int id = g_gl.next_id++;
        out[i] = id;
        bucket.insert(id);
    }
}

void DeleteIds(gl::Sizei n, const gl::UInt* ids, std::set<unsigned int>& bucket) {
    for (gl::Sizei i = 0; i < n; ++i) {
        if (ids[i] != 0) {
            bucket.erase(ids[i]);
        }
    }
}

void MockGenTextures(gl::Sizei n, gl::UInt* out) {
    GenIds(n, out, g_gl.textures);
}

void MockDeleteTextures(gl::Sizei n, const gl::UInt* ids) {
    for (gl::Sizei i = 0; i < n; ++i) {
        if (ids[i] != 0 && g_gl.textures.erase(ids[i]) > 0) {
            ++g_gl.deleted_textures;
        }
    }
}

void MockGenFramebuffers(gl::Sizei n, gl::UInt* out) {
    GenIds(n, out, g_gl.framebuffers);
}

void MockDeleteFramebuffers(gl::Sizei n, const gl::UInt* ids) {
    DeleteIds(n, ids, g_gl.framebuffers);
}

void MockGenRenderbuffers(gl::Sizei n, gl::UInt* out) {
    GenIds(n, out, g_gl.renderbuffers);
}

void MockDeleteRenderbuffers(gl::Sizei n, const gl::UInt* ids) {
    DeleteIds(n, ids, g_gl.renderbuffers);
}

gl::UInt MockCreateShader(gl::Enum) {
    return g_gl.next_id++;
}

gl::UInt MockCreateProgram() {
    return g_gl.next_id++;
}

void MockGetShaderiv(gl::UInt, gl::Enum name, gl::Int* out) {
    if (out && name == gl::COMPILE_STATUS) {
        *out = 1;
    }
}

void MockGetProgramiv(gl::UInt, gl::Enum name, gl::Int* out) {
    if (out && name == gl::LINK_STATUS) {
        *out = 1;
    }
}

const unsigned char* MockGetString(gl::Enum) {
    return reinterpret_cast<const unsigned char*>("MockGL");
}

gl::Enum MockCheckFramebufferStatus(gl::Enum) {
    return gl::FRAMEBUFFER_COMPLETE;
}

void MockFlush() {
    ++g_gl.flushes;
}

void* MockProcLoader(const char* name) {
    if (std::strcmp(name, "glGenTextures") == 0) {
        return reinterpret_cast<void*>(&MockGenTextures);
    }
    if (std::strcmp(name, "glDeleteTextures") == 0) {
        return reinterpret_cast<void*>(&MockDeleteTextures);
    }
    if (std::strcmp(name, "glGenFramebuffers") == 0) {
        return reinterpret_cast<void*>(&MockGenFramebuffers);
    }
    if (std::strcmp(name, "glDeleteFramebuffers") == 0) {
        return reinterpret_cast<void*>(&MockDeleteFramebuffers);
    }
    if (std::strcmp(name, "glGenRenderbuffers") == 0) {
        return reinterpret_cast<void*>(&MockGenRenderbuffers);
    }
    if (std::strcmp(name, "glDeleteRenderbuffers") == 0) {
        return reinterpret_cast<void*>(&MockDeleteRenderbuffers);
    }
    if (std::strcmp(name, "glCreateShader") == 0) {
        return reinterpret_cast<void*>(&MockCreateShader);
    }
    if (std::strcmp(name, "glCreateProgram") == 0) {
        return reinterpret_cast<void*>(&MockCreateProgram);
    }
    if (std::strcmp(name, "glGetShaderiv") == 0) {
        return reinterpret_cast<void*>(&MockGetShaderiv);
    }
    if (std::strcmp(name, "glGetProgramiv") == 0) {
        return reinterpret_cast<void*>(&MockGetProgramiv);
    }
    if (std::strcmp(name, "glGetString") == 0) {
        return reinterpret_cast<void*>(&MockGetString);
    }
    if (std::strcmp(name, "glCheckFramebufferStatus") == 0) {
        return reinterpret_cast<void*>(&MockCheckFramebufferStatus);
    }
    if (std::strcmp(name, "glFlush") == 0) {
        return reinterpret_cast<void*>(&MockFlush);
    }
#define DEN_MOCK_FALLBACK(ret, fn, args)                                                          \
    if (std::strcmp(name, "gl" #fn) == 0) {                                                       \
        return reinterpret_cast<void*>(&Stub<decltype(den::gl::fn)>::Call);                       \
    }
    DEN_GL_FUNCTIONS(DEN_MOCK_FALLBACK)
#undef DEN_MOCK_FALLBACK
    return nullptr;
}

ImageData SolidImage(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    ImageData im;
    im.width = w;
    im.height = h;
    im.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i + 3 < im.rgba.size(); i += 4) {
        im.rgba[i] = r;
        im.rgba[i + 1] = g;
        im.rgba[i + 2] = b;
        im.rgba[i + 3] = 255;
    }
    return im;
}

struct TempPng {
    std::filesystem::path dir;
    std::filesystem::path file;

    explicit TempPng(const char* name, int w = 16, int h = 16) {
        dir = std::filesystem::temp_directory_path() / "emuden_gfx_cache_test";
        std::filesystem::create_directories(dir);
        file = dir / name;
        const ImageData im = SolidImage(w, h, 40, 120, 220);
        REQUIRE(SavePng(file, im.width, im.height, im.rgba.data()).ok);
    }
    ~TempPng() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void PumpUntilReady(TextureCache& cache, Jobs& jobs, const std::string& key) {
    for (int i = 0; i < 200; ++i) {
        jobs.DrainMain();
        cache.Pump();
        if (cache.StateOf(key) == TextureCache::State::Ready) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

} // namespace

TEST_CASE("TextureCache aggressive Trim destroys all GPU textures and reloads lazily") {
    g_gl.Reset();
    Device device;
    REQUIRE(device.Init(MockProcLoader, false).ok);
    Jobs jobs(2);
    TextureCache cache(device, jobs);
    TempPng png("cover.png", 32, 32);
    const std::string cover_path = PathToUtf8(png.file);

    // 1. Trigger async disk decode + Put synthetic artwork (blur/spine/cart face).
    CHECK_FALSE(cache.Get(cover_path, 512));
    CHECK(cache.StateOf(cover_path) == TextureCache::State::Loading);
    PumpUntilReady(cache, jobs, cover_path);

    cache.Put("blur:" + cover_path, SolidImage(16, 16, 10, 20, 30));
    cache.Put("shelf_spine:game1", SolidImage(16, 64, 50, 60, 70));

    REQUIRE(cache.ReadyCount() == 3);
    REQUIRE(cache.TextureBytes() == (32u * 32u + 16u * 16u + 16u * 64u) * 4u);
    REQUIRE(g_gl.textures.size() == 3);

    const Texture before = cache.Get(cover_path, 512);
    REQUIRE(before.id != 0);

    // 2. Aggressive trim releases every GL texture and clears metadata/memory.
    cache.Trim(true);
    device.Flush();
    CHECK(cache.Size() == 0);
    CHECK(cache.ReadyCount() == 0);
    CHECK(cache.TextureBytes() == 0);
    CHECK(cache.StateOf(cover_path) == TextureCache::State::Unknown);
    CHECK(cache.StateOf("blur:" + cover_path) == TextureCache::State::Unknown);
    CHECK(cache.StateOf("shelf_spine:game1") == TextureCache::State::Unknown);
    CHECK(g_gl.textures.empty());
    CHECK(g_gl.deleted_textures == 3);
    CHECK(g_gl.flushes == 1);

    // 3. Subsequent lookup returns empty while reloading and produces a fresh texture handle.
    const Texture reloading = cache.Get(cover_path, 512);
    CHECK(reloading.id == 0);
    CHECK(cache.StateOf(cover_path) == TextureCache::State::Loading);
    PumpUntilReady(cache, jobs, cover_path);
    const Texture after = cache.Get(cover_path, 512);
    CHECK(after.id != 0);
    CHECK(after.id != before.id);
    CHECK(after.width == 32);
    CHECK(after.height == 32);
    CHECK(g_gl.textures.size() == 1);
}

TEST_CASE("TextureCache moderate Trim evicts stale textures while keeping active ones") {
    g_gl.Reset();
    Device device;
    REQUIRE(device.Init(MockProcLoader, false).ok);
    Jobs jobs(1);
    TextureCache cache(device, jobs);

    cache.Put("stale", SolidImage(16, 16, 1, 2, 3));
    for (int i = 0; i < 70; ++i) {
        cache.Pump();
    }
    cache.Put("active", SolidImage(16, 16, 4, 5, 6));
    REQUIRE(cache.ReadyCount() == 2);
    REQUIRE(g_gl.textures.size() == 2);

    cache.Trim(false);
    CHECK(cache.StateOf("stale") == TextureCache::State::Unknown);
    CHECK(cache.StateOf("active") == TextureCache::State::Ready);
    CHECK(cache.ReadyCount() == 1);
    CHECK(g_gl.textures.size() == 1);
}

TEST_CASE("TextureCache suspension prevents background reloads and discards pre-trim decodes") {
    g_gl.Reset();
    Device device;
    REQUIRE(device.Init(MockProcLoader, false).ok);
    Jobs jobs(2);
    TextureCache cache(device, jobs);
    TempPng png("suspended.png", 16, 16);
    const std::string cover_path = PathToUtf8(png.file);

    // Start a decode, then trim aggressively before it is pumped.
    CHECK_FALSE(cache.Get(cover_path, 512));
    cache.Trim(true);
    cache.SetSuspended(true);
    CHECK(cache.Suspended());

    // Even after worker threads finish, pre-trim decodes are discarded and suspended Get() is a no-op.
    for (int i = 0; i < 25; ++i) {
        jobs.DrainMain();
        cache.Pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(cache.Get(cover_path, 512));
    CHECK(cache.Size() == 0);
    CHECK(cache.ReadyCount() == 0);
    CHECK(g_gl.textures.empty());

    // Returning to foreground un-suspends and lazily reloads on demand.
    cache.SetSuspended(false);
    CHECK_FALSE(cache.Get(cover_path, 512));
    CHECK(cache.StateOf(cover_path) == TextureCache::State::Loading);
    PumpUntilReady(cache, jobs, cover_path);
    CHECK(cache.Get(cover_path, 512).id != 0);
}

TEST_CASE("Renderer3D TrimTargets releases offscreen FBO, color texture, and depth renderbuffer") {
    g_gl.Reset();
    Device device;
    REQUIRE(device.Init(MockProcLoader, false).ok);
    Text text;
    REQUIRE(text.Init(device).ok);
    Canvas canvas;
    REQUIRE(canvas.Init(device, text).ok);
    Renderer3D renderer;
    REQUIRE(renderer.Init(device).ok);

    // Font atlas + Renderer3D initial FBO/color target exist.
    const std::size_t base_textures = g_gl.textures.size();
    CHECK(g_gl.framebuffers.size() == 1);
    CHECK(g_gl.renderbuffers.size() == 1);

    canvas.Begin(1280, 720, 1.0f);
    renderer.Begin(canvas, Rect{0, 0, 640, 360});
    renderer.End(canvas);
    canvas.End();

    renderer.TrimTargets();
    CHECK(g_gl.framebuffers.empty());
    CHECK(g_gl.renderbuffers.empty());
    CHECK(g_gl.textures.size() == base_textures - 1);

    // Next Begin() lazily recreates FBO/color/depth without error.
    canvas.Begin(1280, 720, 1.0f);
    renderer.Begin(canvas, Rect{0, 0, 640, 360});
    renderer.End(canvas);
    canvas.End();
    CHECK(g_gl.framebuffers.size() == 1);
    CHECK(g_gl.renderbuffers.size() == 1);
    CHECK(g_gl.textures.size() == base_textures);
}
