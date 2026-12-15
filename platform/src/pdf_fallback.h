// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight pure-C++ PDF inspector and embedded-JPEG page fallback.
// Used when an external/OS PDF rasterizer is unavailable (e.g. minimal Linux environments
// without poppler/mupdf) or as a backup for scanned-image PDFs.

#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/files.h"
#include "den/platform/pdf.h"

namespace den::pal::pdf_fallback {

inline bool IsDelim(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0' ||
           c == '/' || c == '<' || c == '>' || c == '[' || c == ']' || c == '(' || c == ')' ||
           c == '{' || c == '}' || c == '%';
}

inline bool ParseFloatToken(std::string_view text, std::size_t& pos, float& out) {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' ||
                                 text[pos] == '\n')) {
        ++pos;
    }
    if (pos >= text.size()) {
        return false;
    }
    const std::size_t start = pos;
    if (text[pos] == '-' || text[pos] == '+') {
        ++pos;
    }
    bool any_digit = false;
    bool seen_dot = false;
    while (pos < text.size()) {
        const char c = text[pos];
        if (c >= '0' && c <= '9') {
            any_digit = true;
            ++pos;
        } else if (c == '.' && !seen_dot) {
            seen_dot = true;
            ++pos;
        } else {
            break;
        }
    }
    if (!any_digit) {
        return false;
    }
    std::string tmp(text.substr(start, pos - start));
    try {
        out = std::stof(tmp);
        return true;
    } catch (...) {
        return false;
    }
}

inline float ExtractFirstMediaBoxAspect(std::string_view data) {
    std::size_t pos = data.find("/MediaBox");
    while (pos != std::string_view::npos) {
        std::size_t bracket = data.find('[', pos + 9);
        if (bracket != std::string_view::npos && bracket - pos < 48) {
            std::size_t cur = bracket + 1;
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (ParseFloatToken(data, cur, x0) && ParseFloatToken(data, cur, y0) &&
                ParseFloatToken(data, cur, x1) && ParseFloatToken(data, cur, y1)) {
                const float w = std::abs(x1 - x0);
                const float h = std::abs(y1 - y0);
                if (w > 1.0f && h > 1.0f) {
                    return std::clamp(w / h, 0.25f, 4.0f);
                }
            }
        }
        pos = data.find("/MediaBox", pos + 9);
    }
    return 0.72f;
}

inline int CountPages(std::string_view data) {
    // Prefer /Type /Pages ... /Count N when present; otherwise count /Type /Page objects.
    int max_tree_count = 0;
    std::size_t pos = 0;
    while ((pos = data.find("/Type", pos)) != std::string_view::npos) {
        std::size_t cur = pos + 5;
        while (cur < data.size() && std::isspace(static_cast<unsigned char>(data[cur]))) {
            ++cur;
        }
        if (data.substr(cur, 6) == "/Pages" &&
            (cur + 6 >= data.size() || IsDelim(data[cur + 6]))) {
            const std::size_t end_dict = data.find(">>", cur);
            const std::size_t search_end =
                end_dict == std::string_view::npos ? std::min(data.size(), cur + 256) : end_dict;
            const std::string_view dict = data.substr(cur, search_end - cur);
            const std::size_t cnt_pos = dict.find("/Count");
            if (cnt_pos != std::string_view::npos) {
                std::size_t ncur = cnt_pos + 6;
                float val = 0;
                if (ParseFloatToken(dict, ncur, val) && val >= 1.0f && val <= 10000.0f) {
                    max_tree_count = std::max(max_tree_count, static_cast<int>(val));
                }
            }
        }
        pos = cur;
    }
    if (max_tree_count > 0) {
        return max_tree_count;
    }

    int leaf_pages = 0;
    pos = 0;
    while ((pos = data.find("/Type", pos)) != std::string_view::npos) {
        std::size_t cur = pos + 5;
        while (cur < data.size() && std::isspace(static_cast<unsigned char>(data[cur]))) {
            ++cur;
        }
        if (data.substr(cur, 5) == "/Page" &&
            (cur + 5 >= data.size() || IsDelim(data[cur + 5]))) {
            ++leaf_pages;
        }
        pos = cur;
    }
    return leaf_pages;
}

inline std::vector<std::vector<std::uint8_t>> ExtractEmbeddedJpegs(std::string_view data) {
    std::vector<std::vector<std::uint8_t>> images;
    std::size_t pos = 0;
    while ((pos = data.find("stream", pos)) != std::string_view::npos) {
        if (pos >= 3 && data.substr(pos - 3, 9) == "endstream") {
            pos += 6;
            continue;
        }
        std::size_t start = pos + 6;
        if (start < data.size() && data[start] == '\r') {
            ++start;
        }
        if (start < data.size() && data[start] == '\n') {
            ++start;
        } else {
            pos += 6;
            continue;
        }
        const std::size_t end = data.find("endstream", start);
        if (end == std::string_view::npos) {
            break;
        }
        // Trim trailing CR/LF before endstream.
        std::size_t actual_end = end;
        while (actual_end > start &&
               (data[actual_end - 1] == '\n' || data[actual_end - 1] == '\r')) {
            --actual_end;
        }
        if (actual_end - start >= 4 &&
            static_cast<unsigned char>(data[start]) == 0xFF &&
            static_cast<unsigned char>(data[start + 1]) == 0xD8 &&
            static_cast<unsigned char>(data[start + 2]) == 0xFF) {
            const auto* begin_ptr = reinterpret_cast<const std::uint8_t*>(data.data() + start);
            images.emplace_back(begin_ptr, begin_ptr + (actual_end - start));
        }
        pos = end + 9;
    }
    return images;
}

inline Result<PdfInfo> Inspect(const std::filesystem::path& path) {
    const auto bytes = ReadBinaryFile(path);
    if (!bytes || bytes->size() < 8) {
        return Status::Fail("cannot read PDF file");
    }
    const std::string_view view(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    if (view.find("%PDF-") == std::string_view::npos) {
        return Status::Fail("not a valid PDF file");
    }
    PdfInfo info;
    info.page_count = CountPages(view);
    if (info.page_count <= 0) {
        const auto jpegs = ExtractEmbeddedJpegs(view);
        info.page_count = static_cast<int>(jpegs.size());
    }
    if (info.page_count <= 0) {
        return Status::Fail("PDF contains no readable pages");
    }
    info.first_page_aspect = ExtractFirstMediaBoxAspect(view);
    return info;
}

inline Result<PdfRenderedPage> RenderPage(const std::filesystem::path& path, int page_index) {
    if (page_index < 0) {
        return Status::Fail("invalid PDF page index");
    }
    const auto bytes = ReadBinaryFile(path);
    if (!bytes || bytes->size() < 8) {
        return Status::Fail("cannot read PDF file");
    }
    const std::string_view view(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    if (view.find("%PDF-") == std::string_view::npos) {
        return Status::Fail("not a valid PDF file");
    }
    auto jpegs = ExtractEmbeddedJpegs(view);
    if (static_cast<std::size_t>(page_index) >= jpegs.size()) {
        return Status::Fail("PDF renderer unavailable for vector/non-JPEG page");
    }
    PdfRenderedPage out;
    out.encoded_image = std::move(jpegs[static_cast<std::size_t>(page_index)]);
    return out;
}

} // namespace den::pal::pdf_fallback
