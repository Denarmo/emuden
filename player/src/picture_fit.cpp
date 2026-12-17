// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include "picture_fit.h"

namespace den::player {

PictureSize FitPicture(float area_w, float area_h, float aspect, int rows, WholeScale whole) {
    if (aspect <= 0 || area_w <= 0 || area_h <= 0) {
        return PictureSize{area_w, area_h};
    }
    float w = area_w, h = area_w / aspect;
    if (h > area_h) {
        h = area_h;
        w = area_h * aspect;
    }
    if (whole == WholeScale::Off || rows <= 0) {
        return PictureSize{w, h};
    }
    const float multiple = std::floor(h / static_cast<float>(rows) + 1e-3f);
    if (multiple < 1.0f) {
        return PictureSize{w, h};
    }
    const float whole_h = multiple * static_cast<float>(rows);
    const float loss = 1.0f - whole_h / h;
    if (whole == WholeScale::Always || (multiple >= 2.0f && loss <= NEAR_WHOLE_LOSS)) {
        h = whole_h;
        w = h * aspect;
    }
    return PictureSize{w, h};
}

int NativePictureHeight(std::string_view system) {
    if (system == "nds") {
        return 192;
    }
    if (system == "gba") {
        return 160;
    }
    if (system == "gb" || system == "gbc" || system == "gg" || system == "wonderswan" || system == "wsc") {
        return 144;
    }
    if (system == "3ds" || system == "psx" || system == "n64" || system == "saturn" || system == "nes" ||
        system == "snes" || system == "genesis" || system == "sms" || system == "sg1000" || system == "32x" ||
        system == "pce" || system == "msx" || system == "atari2600" || system == "atari5200" ||
        system == "atari7800" || system == "jaguar" || system == "arcade") {
        return 240;
    }
    if (system == "psp") {
        return 272;
    }
    if (system == "ps2" || system == "dreamcast" || system == "gc" || system == "wii") {
        return 480;
    }
    if (system == "lynx") {
        return 102;
    }
    if (system == "ngp" || system == "ngpc") {
        return 152;
    }
    if (system == "pokemini") {
        return 64;
    }
    if (system == "pico8") {
        return 128;
    }
    return 0;
}

PictureSize NativeGridSize(std::string_view system, float width, float height) {
    const int native_h = NativePictureHeight(system);
    if (native_h > 0 && height > static_cast<float>(native_h) * 1.35f && width > 0.0f) {
        const float scale = static_cast<float>(native_h) / height;
        return PictureSize{std::max(1.0f, std::round(width * scale)), static_cast<float>(native_h)};
    }
    return PictureSize{width, height};
}

} // namespace den::player
