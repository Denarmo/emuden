// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clip_recorder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <system_error>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <stb_image_write.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace den::player {

namespace {

constexpr std::size_t kMaxClipBytes = 96u * 1024u * 1024u; // cap memory on handhelds

void WriteLe16(std::ofstream& out, std::uint16_t v) {
    const unsigned char b[2] = {static_cast<unsigned char>(v & 0xFFu),
                                static_cast<unsigned char>((v >> 8) & 0xFFu)};
    out.write(reinterpret_cast<const char*>(b), 2);
}

void WriteLe32(std::ofstream& out, std::uint32_t v) {
    const unsigned char b[4] = {
        static_cast<unsigned char>(v & 0xFFu),
        static_cast<unsigned char>((v >> 8) & 0xFFu),
        static_cast<unsigned char>((v >> 16) & 0xFFu),
        static_cast<unsigned char>((v >> 24) & 0xFFu),
    };
    out.write(reinterpret_cast<const char*>(b), 4);
}

void WriteFourCc(std::ofstream& out, const char id[4]) {
    out.write(id, 4);
}

void JpegWriteFunc(void* ctx, void* data, int size) {
    if (!ctx || !data || size <= 0) {
        return;
    }
    auto* buf = static_cast<std::vector<std::uint8_t>*>(ctx);
    const auto* src = static_cast<const std::uint8_t*>(data);
    buf->insert(buf->end(), src, src + size);
}

struct IdxEntry {
    char id[4];
    std::uint32_t flags;
    std::uint32_t offset;
    std::uint32_t size;
};

} // namespace

void ClipRecorder::Start(double fps, int sample_rate) {
    std::lock_guard lock(mutex_);
    frames_.clear();
    audio_.clear();
    bytes_used_ = 0;
    width_ = 0;
    height_ = 0;
    fps_ = std::clamp(fps, 10.0, 120.0);
    sample_rate_ = sample_rate > 0 ? sample_rate : 48000;
    active_.store(true, std::memory_order_release);
}

void ClipRecorder::Cancel() {
    active_.store(false, std::memory_order_release);
    std::lock_guard lock(mutex_);
    frames_.clear();
    audio_.clear();
    bytes_used_ = 0;
}

void ClipRecorder::PushFrame(int width, int height, const std::uint8_t* rgba) {
    if (!active_.load(std::memory_order_acquire) || !rgba || width <= 0 || height <= 0) {
        return;
    }
    std::vector<std::uint8_t> jpeg;
    jpeg.reserve(static_cast<std::size_t>(width * height) / 4u + 1024u);
    if (!stbi_write_jpg_to_func(JpegWriteFunc, &jpeg, width, height, 4, rgba, 80) || jpeg.empty()) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (!active_.load(std::memory_order_acquire)) {
        return;
    }
    if (width_ == 0 || height_ == 0) {
        width_ = width;
        height_ = height;
    } else if (width != width_ || height != height_) {
        // Keep the initial AVI stream geometry consistent if core resolution shifts mid-clip.
        return;
    }
    bytes_used_ += jpeg.size();
    frames_.push_back({std::move(jpeg)});
    while (bytes_used_ > kMaxClipBytes && !frames_.empty()) {
        bytes_used_ -= frames_.front().jpeg.size();
        frames_.pop_front();
    }
}

void ClipRecorder::PushAudio(std::span<const std::int16_t> stereo_pcm) {
    if (!active_.load(std::memory_order_acquire) || stereo_pcm.empty()) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (!active_.load(std::memory_order_acquire)) {
        return;
    }
    const std::size_t add_bytes = stereo_pcm.size() * sizeof(std::int16_t);
    if (audio_.size() * sizeof(std::int16_t) + add_bytes > kMaxClipBytes / 4u) {
        return;
    }
    audio_.insert(audio_.end(), stereo_pcm.begin(), stereo_pcm.end());
}

Status ClipRecorder::StopAndWrite(const std::filesystem::path& avi_path) {
    active_.store(false, std::memory_order_release);
    std::deque<Frame> frames;
    std::vector<std::int16_t> audio;
    int width = 0;
    int height = 0;
    double fps = 60.0;
    int sample_rate = 48000;
    {
        std::lock_guard lock(mutex_);
        frames = std::move(frames_);
        audio = std::move(audio_);
        width = width_;
        height = height_;
        fps = fps_;
        sample_rate = sample_rate_;
        bytes_used_ = 0;
    }
    if (frames.empty() || width <= 0 || height <= 0) {
        return Status::Fail("No video frames were captured.");
    }

    std::error_code ec;
    std::filesystem::create_directories(avi_path.parent_path(), ec);
    std::ofstream out(avi_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return Status::Fail("Could not open clip output file.");
    }

    const bool has_audio = audio.size() >= 2;
    const std::uint32_t frame_count = static_cast<std::uint32_t>(frames.size());
    const std::uint32_t us_per_frame = static_cast<std::uint32_t>(std::lround(1000000.0 / fps));
    const std::uint32_t fps_num = static_cast<std::uint32_t>(std::lround(fps * 1000.0));
    const std::uint32_t fps_den = 1000u;
    std::uint32_t max_frame_bytes = 0;
    for (const Frame& f : frames) {
        max_frame_bytes = std::max(max_frame_bytes, static_cast<std::uint32_t>(f.jpeg.size()));
    }
    const std::uint32_t audio_bytes = static_cast<std::uint32_t>(audio.size() * sizeof(std::int16_t));
    const std::uint32_t stream_count = has_audio ? 2u : 1u;

    // RIFF header placeholder.
    WriteFourCc(out, "RIFF");
    const std::streampos riff_size_pos = out.tellp();
    WriteLe32(out, 0);
    WriteFourCc(out, "AVI ");

    // hdrl LIST.
    WriteFourCc(out, "LIST");
    const std::streampos hdrl_size_pos = out.tellp();
    WriteLe32(out, 0);
    const std::streampos hdrl_body_start = out.tellp();
    WriteFourCc(out, "hdrl");

    // avih (56 bytes).
    WriteFourCc(out, "avih");
    WriteLe32(out, 56u);
    WriteLe32(out, us_per_frame);
    WriteLe32(out, max_frame_bytes * static_cast<std::uint32_t>(std::max(1.0, fps)));
    WriteLe32(out, 0);
    WriteLe32(out, 0x10u); // AVIF_HASINDEX
    WriteLe32(out, frame_count);
    WriteLe32(out, 0);
    WriteLe32(out, stream_count);
    WriteLe32(out, max_frame_bytes);
    WriteLe32(out, static_cast<std::uint32_t>(width));
    WriteLe32(out, static_cast<std::uint32_t>(height));
    WriteLe32(out, 0);
    WriteLe32(out, 0);
    WriteLe32(out, 0);
    WriteLe32(out, 0);

    // Video strl LIST.
    WriteFourCc(out, "LIST");
    const std::streampos vstrl_size_pos = out.tellp();
    WriteLe32(out, 0);
    const std::streampos vstrl_start = out.tellp();
    WriteFourCc(out, "strl");

    WriteFourCc(out, "strh");
    WriteLe32(out, 56u);
    WriteFourCc(out, "vids");
    WriteFourCc(out, "MJPG");
    WriteLe32(out, 0);
    WriteLe16(out, 0);
    WriteLe16(out, 0);
    WriteLe32(out, 0);
    WriteLe32(out, fps_den);
    WriteLe32(out, fps_num);
    WriteLe32(out, 0);
    WriteLe32(out, frame_count);
    WriteLe32(out, max_frame_bytes);
    WriteLe32(out, 0xFFFFFFFFu);
    WriteLe32(out, 0);
    WriteLe16(out, 0);
    WriteLe16(out, 0);
    WriteLe16(out, static_cast<std::uint16_t>(width));
    WriteLe16(out, static_cast<std::uint16_t>(height));

    WriteFourCc(out, "strf");
    WriteLe32(out, 40u);
    WriteLe32(out, 40u);
    WriteLe32(out, static_cast<std::uint32_t>(width));
    WriteLe32(out, static_cast<std::uint32_t>(height));
    WriteLe16(out, 1);
    WriteLe16(out, 24);
    WriteFourCc(out, "MJPG");
    WriteLe32(out, static_cast<std::uint32_t>(width * height * 3));
    WriteLe32(out, 0);
    WriteLe32(out, 0);
    WriteLe32(out, 0);
    WriteLe32(out, 0);

    const std::streampos vstrl_end = out.tellp();
    out.seekp(vstrl_size_pos);
    WriteLe32(out, static_cast<std::uint32_t>(vstrl_end - vstrl_start));
    out.seekp(vstrl_end);

    // Optional Audio strl LIST (16-bit stereo PCM).
    if (has_audio) {
        const std::uint32_t sample_frames = static_cast<std::uint32_t>(audio.size() / 2u);
        WriteFourCc(out, "LIST");
        const std::streampos astrl_size_pos = out.tellp();
        WriteLe32(out, 0);
        const std::streampos astrl_start = out.tellp();
        WriteFourCc(out, "strl");

        WriteFourCc(out, "strh");
        WriteLe32(out, 56u);
        WriteFourCc(out, "auds");
        WriteLe32(out, 0);
        WriteLe32(out, 0);
        WriteLe16(out, 0);
        WriteLe16(out, 0);
        WriteLe32(out, 0);
        WriteLe32(out, 1);
        WriteLe32(out, static_cast<std::uint32_t>(sample_rate));
        WriteLe32(out, 0);
        WriteLe32(out, sample_frames);
        WriteLe32(out, static_cast<std::uint32_t>(sample_rate * 4));
        WriteLe32(out, 0xFFFFFFFFu);
        WriteLe32(out, 4);
        WriteLe16(out, 0);
        WriteLe16(out, 0);
        WriteLe16(out, 0);
        WriteLe16(out, 0);

        WriteFourCc(out, "strf");
        WriteLe32(out, 18u);
        WriteLe16(out, 1); // WAVE_FORMAT_PCM
        WriteLe16(out, 2);
        WriteLe32(out, static_cast<std::uint32_t>(sample_rate));
        WriteLe32(out, static_cast<std::uint32_t>(sample_rate * 4));
        WriteLe16(out, 4);
        WriteLe16(out, 16);
        WriteLe16(out, 0);

        const std::streampos astrl_end = out.tellp();
        out.seekp(astrl_size_pos);
        WriteLe32(out, static_cast<std::uint32_t>(astrl_end - astrl_start));
        out.seekp(astrl_end);
    }

    const std::streampos hdrl_end = out.tellp();
    out.seekp(hdrl_size_pos);
    WriteLe32(out, static_cast<std::uint32_t>(hdrl_end - hdrl_body_start));
    out.seekp(hdrl_end);

    // movi LIST.
    WriteFourCc(out, "LIST");
    const std::streampos movi_size_pos = out.tellp();
    WriteLe32(out, 0);
    const std::streampos movi_start = out.tellp();
    WriteFourCc(out, "movi");

    std::vector<IdxEntry> index;
    index.reserve(frames.size() + (has_audio ? 1u : 0u));

    auto write_chunk = [&](const char id[4], const void* data, std::uint32_t size, std::uint32_t flags) {
        const std::uint32_t rel = static_cast<std::uint32_t>(out.tellp() - movi_start);
        WriteFourCc(out, id);
        WriteLe32(out, size);
        out.write(static_cast<const char*>(data), size);
        if (size & 1u) {
            out.put('\0');
        }
        IdxEntry e{};
        std::memcpy(e.id, id, 4);
        e.flags = flags;
        e.offset = rel;
        e.size = size;
        index.push_back(e);
    };

    for (const Frame& f : frames) {
        write_chunk("00dc", f.jpeg.data(), static_cast<std::uint32_t>(f.jpeg.size()), 0x10u);
    }
    if (has_audio) {
        write_chunk("01wb", audio.data(), audio_bytes, 0x10u);
    }

    const std::streampos movi_end = out.tellp();
    out.seekp(movi_size_pos);
    WriteLe32(out, static_cast<std::uint32_t>(movi_end - movi_start));
    out.seekp(movi_end);

    // idx1 chunk.
    WriteFourCc(out, "idx1");
    WriteLe32(out, static_cast<std::uint32_t>(index.size() * 16u));
    for (const IdxEntry& e : index) {
        WriteFourCc(out, e.id);
        WriteLe32(out, e.flags);
        WriteLe32(out, e.offset);
        WriteLe32(out, e.size);
    }

    const std::streampos end_pos = out.tellp();
    out.seekp(riff_size_pos);
    WriteLe32(out, static_cast<std::uint32_t>(end_pos - riff_size_pos - 4));
    out.flush();
    return out.good() ? Status{} : Status::Fail("Failed while writing clip file.");
}

} // namespace den::player
