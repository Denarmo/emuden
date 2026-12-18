// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Minimal PKZIP writer backed by zlib (DEN_HAVE_ZLIB). Produces standard .zip archives
// readable by Windows Explorer, unzip, Python zipfile, and Android Files.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"

namespace den {

class ZipWriter {
public:
    explicit ZipWriter(std::filesystem::path output_path);
    ~ZipWriter();

    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;

    Status AddBytes(std::string_view entry_name, const void* data, std::size_t size);
    Status AddText(std::string_view entry_name, std::string_view text);
    Status AddFile(std::string_view entry_name, const std::filesystem::path& source_file);
    Status Finish();

private:
    struct CentralRecord {
        std::string name;
        std::uint32_t crc32 = 0;
        std::uint32_t compressed_size = 0;
        std::uint32_t uncompressed_size = 0;
        std::uint16_t method = 0;
        std::uint32_t local_offset = 0;
    };

    std::filesystem::path path_;
    std::vector<std::uint8_t> buffer_;
    std::vector<CentralRecord> records_;
    bool finished_ = false;
};

} // namespace den
