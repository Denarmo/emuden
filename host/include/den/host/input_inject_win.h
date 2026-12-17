// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include "den/host/video_capture_win.h"

namespace den::host {

using RumbleCallback = std::function<void(std::uint16_t controller, std::uint16_t low_freq, std::uint16_t high_freq)>;

/// Decodes Moonlight/Artemis ENet `0x0206` input packets and injects them on Windows via
/// `SendInput` (mouse, keyboard) and dynamically loaded `ViGEmClient.dll` Xbox 360 pads.
class WinInputInjector {
public:
    explicit WinInputInjector(RumbleCallback on_rumble = {});
    ~WinInputInjector();

    WinInputInjector(const WinInputInjector&) = delete;
    WinInputInjector& operator=(const WinInputInjector&) = delete;

    void Initialize();
    void Shutdown();

    /// Injects one decoded Moonlight/Artemis binary input packet (4-byte LE size prefix + payload).
    void InjectInputPacket(std::span<const std::uint8_t> packet);

    /// Returns the most recent cursor state sampled on the active input desktop (including UAC).
    ObservedCursorSnapshot LatestObservedCursor() const;

    bool HasViGEm() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::host
