// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Cross-platform PDF inspection and page rasterization:
// - Windows: Windows.Data.Pdf (WinRT) with pure-C++ fallback
// - Android: android.graphics.pdf.PdfRenderer via JNI
// - Linux/POSIX: pdftoppm / mutool with pure-C++ fallback

#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "den/base/result.h"

namespace den::pal {

struct PdfInfo {
    int page_count = 0;
    float first_page_aspect = 0.72f; // width / height
};

struct PdfRenderOptions {
    int max_side = 1024;
    bool transparent_background = false;
};

/// Either raw RGBA8 pixels (`width`, `height`, `rgba`) or encoded PNG/JPEG bytes
/// (`encoded_image`, decoded by den::gfx::DecodeImage). Callers should accept either.
struct PdfRenderedPage {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
    std::vector<std::uint8_t> encoded_image;
};

/// Inspects a PDF file to obtain its page count and first-page aspect ratio.
Result<PdfInfo> InspectPdf(const std::filesystem::path& path);

/// Renders 0-based `page_index` of a PDF file. Safe to call on worker threads.
Result<PdfRenderedPage> RenderPdfPage(const std::filesystem::path& path, int page_index,
                                      const PdfRenderOptions& options = {});

} // namespace den::pal
