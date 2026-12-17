// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/platform/media_decode.h"

namespace den::pal::media {

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec, int, int, std::string* error_out) {
    if (error_out) {
        *error_out = "Hardware video decoding is not implemented on this POSIX platform.";
    }
    return nullptr;
}

std::unique_ptr<VideoDecoder> VideoDecoder::Create(VideoCodec codec,
                                                   int width,
                                                   int height,
                                                   int,
                                                   std::string* error_out) {
    return Create(codec, width, height, error_out);
}

std::unique_ptr<OpusAudioDecoder> OpusAudioDecoder::Create(int, int, std::string* error_out) {
    if (error_out) {
        *error_out = "Opus hardware/system decoding is not implemented on this POSIX platform.";
    }
    return nullptr;
}

} // namespace den::pal::media
