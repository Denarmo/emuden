// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The desktop starts engines as child processes; there are no engine apps.

#include "den/platform/engine_apps.h"

namespace den::pal::engine_apps {

bool Available() {
    return false;
}

Installed Query(const std::string&) {
    return {};
}

Status Install(const std::filesystem::path&) {
    return Status::Fail("This device installs no apps.");
}

Status OpenStore(const std::string&) {
    return Status::Fail("This device has no app store.");
}

Status Play(const PlayRequest&) {
    return Status::Fail("This device starts no apps.");
}

Status Open(const PlayRequest&) {
    return Status::Fail("This device starts no apps.");
}

Status Resume(const std::string&, apps::Display) {
    return Status::Fail("This device starts no apps.");
}

Result<std::string> Share(const std::string&, const std::filesystem::path&) {
    return Status::Fail("This device starts no apps.");
}

Status Configure(const std::string&, const std::string&, const std::string&) {
    return Status::Fail("This device starts no apps.");
}

void ShowOverlay() {}

bool HideOverlay() {
    return false;
}

void CloseOverlay(bool) {}

bool OverlayReady() {
    return false;
}

bool OverlayDrawing() {
    return false;
}

void OverlayPixelSize(int& width, int& height) {
    width = 0;
    height = 0;
}

bool OverlayBeginFrame() {
    return false;
}

void OverlayEndFrame() {}

void TakeOverlayPointer(std::vector<OverlayPointer>&) {}

bool CanPickGpuDriverZip() {
    return false;
}

bool PickGpuDriverZip() {
    return false;
}

std::optional<std::filesystem::path> TakePickedGpuDriverZip() {
    return std::nullopt;
}

} // namespace den::pal::engine_apps
