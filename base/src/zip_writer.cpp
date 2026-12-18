// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/base/zip_writer.h"

#include <cstring>
#include <system_error>

#ifdef DEN_HAVE_ZLIB
#include <zlib.h>
#endif

#include "den/base/files.h"

namespace den {

namespace {

void AppendLe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

std::string NormalizeEntryName(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    return out;
}

std::uint32_t ComputeCrc32(const void* data, std::size_t size) {
#ifdef DEN_HAVE_ZLIB
    return static_cast<std::uint32_t>(
        ::crc32(::crc32(0L, Z_NULL, 0), static_cast<const Bytef*>(data), static_cast<uInt>(size)));
#else
    std::uint32_t crc = 0xFFFFFFFFu;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (-(static_cast<std::int32_t>(crc & 1u))));
        }
    }
    return ~crc;
#endif
}

} // namespace

ZipWriter::ZipWriter(std::filesystem::path output_path) : path_(std::move(output_path)) {}

ZipWriter::~ZipWriter() = default;

Status ZipWriter::AddBytes(std::string_view entry_name, const void* data, std::size_t size) {
    if (finished_) {
        return Status::Fail("Zip archive is already finalized.");
    }
    const std::string name = NormalizeEntryName(entry_name);
    if (name.empty()) {
        return Status::Fail("Zip entry name is empty.");
    }
    if (size > 0xFFFFFFFFu) {
        return Status::Fail("Zip entry exceeds 4 GiB limit.");
    }
    const auto* raw = static_cast<const std::uint8_t*>(data);
    const std::uint32_t crc = size > 0 ? ComputeCrc32(raw, size) : 0u;
    std::uint16_t method = 0; // STORE
    std::vector<std::uint8_t> payload;

#ifdef DEN_HAVE_ZLIB
    if (size > 64) {
        z_stream zs{};
        if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
            payload.resize(deflateBound(&zs, static_cast<uLong>(size)));
            zs.next_in = const_cast<Bytef*>(raw);
            zs.avail_in = static_cast<uInt>(size);
            zs.next_out = payload.data();
            zs.avail_out = static_cast<uInt>(payload.size());
            const int rc = deflate(&zs, Z_FINISH);
            const std::size_t comp_len = zs.total_out;
            deflateEnd(&zs);
            if (rc == Z_STREAM_END && comp_len < size) {
                payload.resize(comp_len);
                method = 8; // DEFLATE
            } else {
                payload.clear();
            }
        }
    }
#endif

    const std::uint8_t* stored_ptr = method == 8 ? payload.data() : raw;
    const std::uint32_t stored_size =
        static_cast<std::uint32_t>(method == 8 ? payload.size() : size);

    CentralRecord rec;
    rec.name = name;
    rec.crc32 = crc;
    rec.compressed_size = stored_size;
    rec.uncompressed_size = static_cast<std::uint32_t>(size);
    rec.method = method;
    rec.local_offset = static_cast<std::uint32_t>(buffer_.size());

    // Local file header (30 bytes + name).
    AppendLe32(buffer_, 0x04034B50u);
    AppendLe16(buffer_, 20);
    AppendLe16(buffer_, 0x0800u); // UTF-8 names
    AppendLe16(buffer_, rec.method);
    AppendLe16(buffer_, 0);
    AppendLe16(buffer_, 0);
    AppendLe32(buffer_, rec.crc32);
    AppendLe32(buffer_, rec.compressed_size);
    AppendLe32(buffer_, rec.uncompressed_size);
    AppendLe16(buffer_, static_cast<std::uint16_t>(name.size()));
    AppendLe16(buffer_, 0);
    buffer_.insert(buffer_.end(), name.begin(), name.end());
    if (stored_size > 0) {
        buffer_.insert(buffer_.end(), stored_ptr, stored_ptr + stored_size);
    }
    records_.push_back(std::move(rec));
    return {};
}

Status ZipWriter::AddText(std::string_view entry_name, std::string_view text) {
    return AddBytes(entry_name, text.data(), text.size());
}

Status ZipWriter::AddFile(std::string_view entry_name, const std::filesystem::path& source_file) {
    const auto bytes = ReadBinaryFile(source_file);
    if (!bytes) {
        return Status::Fail("Could not read " + PathToUtf8(source_file));
    }
    return AddBytes(entry_name, bytes->data(), bytes->size());
}

Status ZipWriter::Finish() {
    if (finished_) {
        return {};
    }
    finished_ = true;
    const std::uint32_t cd_offset = static_cast<std::uint32_t>(buffer_.size());
    for (const CentralRecord& rec : records_) {
        AppendLe32(buffer_, 0x02014B50u);
        AppendLe16(buffer_, 20);
        AppendLe16(buffer_, 20);
        AppendLe16(buffer_, 0x0800u);
        AppendLe16(buffer_, rec.method);
        AppendLe16(buffer_, 0);
        AppendLe16(buffer_, 0);
        AppendLe32(buffer_, rec.crc32);
        AppendLe32(buffer_, rec.compressed_size);
        AppendLe32(buffer_, rec.uncompressed_size);
        AppendLe16(buffer_, static_cast<std::uint16_t>(rec.name.size()));
        AppendLe16(buffer_, 0);
        AppendLe16(buffer_, 0);
        AppendLe16(buffer_, 0);
        AppendLe16(buffer_, 0);
        AppendLe32(buffer_, 0);
        AppendLe32(buffer_, rec.local_offset);
        buffer_.insert(buffer_.end(), rec.name.begin(), rec.name.end());
    }
    const std::uint32_t cd_size = static_cast<std::uint32_t>(buffer_.size()) - cd_offset;
    AppendLe32(buffer_, 0x06054B50u);
    AppendLe16(buffer_, 0);
    AppendLe16(buffer_, 0);
    AppendLe16(buffer_, static_cast<std::uint16_t>(records_.size()));
    AppendLe16(buffer_, static_cast<std::uint16_t>(records_.size()));
    AppendLe32(buffer_, cd_size);
    AppendLe32(buffer_, cd_offset);
    AppendLe16(buffer_, 0);

    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    const std::string_view sv(reinterpret_cast<const char*>(buffer_.data()), buffer_.size());
    if (!WriteFileAtomic(path_, sv)) {
        return Status::Fail("Could not write " + PathToUtf8(path_));
    }
    return {};
}

} // namespace den
