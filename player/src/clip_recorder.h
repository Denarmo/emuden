// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight gameplay video clip recorder: encodes frames as MJPEG via stb_image_write
// and interleaves 16-bit stereo PCM audio into a standards-compliant RIFF AVI 1.0 file.
// Zero external dependencies beyond stb_image_write (already bundled via den_stb).

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <span>
#include <vector>

#include "den/base/result.h"

namespace den::player {

class ClipRecorder {
public:
    /// Begins recording a new manual clip (clears any previous manual buffer).
    void Start(double fps, int sample_rate);
    /// Stops recording and writes the captured MJPEG + PCM AVI file.
    Status StopAndWrite(const std::filesystem::path& avi_path);
    /// Cancels an active recording without writing to disk.
    void Cancel();

    bool Active() const {
        return active_.load(std::memory_order_acquire);
    }

    /// Feeds one RGBA8 video frame (no-op unless recording is active).
    void PushFrame(int width, int height, const std::uint8_t* rgba);
    /// Feeds interleaved 16-bit stereo PCM samples from the core audio callback.
    void PushAudio(std::span<const std::int16_t> stereo_pcm);

private:
    struct Frame {
        std::vector<std::uint8_t> jpeg;
    };

    mutable std::mutex mutex_;
    std::atomic<bool> active_{false};
    int width_ = 0;
    int height_ = 0;
    double fps_ = 60.0;
    int sample_rate_ = 48000;
    std::size_t bytes_used_ = 0;
    std::deque<Frame> frames_;
    std::vector<std::int16_t> audio_;
};

} // namespace den::player
