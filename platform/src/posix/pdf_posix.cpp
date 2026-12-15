// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// POSIX/Linux PDF inspection and rasterization via pdftoppm / mutool when available,
// with pure-C++ embedded-JPEG fallback.

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/platform/pdf.h"
#include "pdf_fallback.h"

namespace den::pal {

namespace {

std::filesystem::path FindTool(const char* name) {
    static const char* kDirs[] = {"/usr/bin", "/usr/local/bin", "/bin"};
    for (const char* dir : kDirs) {
        std::filesystem::path p = std::filesystem::path(dir) / name;
        if (IsRegularFile(p)) {
            return p;
        }
    }
    return {};
}

} // namespace

Result<PdfInfo> InspectPdf(const std::filesystem::path& path) {
    return pdf_fallback::Inspect(path);
}

Result<PdfRenderedPage> RenderPdfPage(const std::filesystem::path& path, int page_index,
                                      const PdfRenderOptions& options) {
    if (page_index < 0) {
        return Status::Fail("invalid PDF page index");
    }
    static std::atomic<unsigned long long> seq{1};
    const unsigned long long id = seq.fetch_add(1);
    std::error_code ec;
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path(ec);
    const std::filesystem::path out_prefix =
        tmp_dir / ("emuden_pdf_" + std::to_string(id));
    const std::filesystem::path out_png =
        tmp_dir / ("emuden_pdf_" + std::to_string(id) + ".png");
    const int max_side = std::clamp(options.max_side, 64, 4096);
    const std::string page_num = std::to_string(page_index + 1);

    if (const auto pdftoppm = FindTool("pdftoppm"); !pdftoppm.empty()) {
        ProcessDesc desc;
        desc.executable = pdftoppm;
        desc.args = {"-png", "-singlefile", "-scale-to", std::to_string(max_side),
                     "-f", page_num, "-l", page_num, PathToUtf8(path), PathToUtf8(out_prefix)};
        if (auto proc = StartProcess(desc); proc && proc.value()->Wait() == 0) {
            if (auto png = ReadBinaryFile(out_png); png && !png->empty()) {
                std::filesystem::remove(out_png, ec);
                PdfRenderedPage res;
                res.encoded_image = std::move(*png);
                return res;
            }
        }
        std::filesystem::remove(out_png, ec);
    }

    if (const auto mutool = FindTool("mutool"); !mutool.empty()) {
        ProcessDesc desc;
        desc.executable = mutool;
        desc.args = {"draw", "-F", "png", "-r", "144", "-o", PathToUtf8(out_png),
                     PathToUtf8(path), page_num};
        if (auto proc = StartProcess(desc); proc && proc.value()->Wait() == 0) {
            if (auto png = ReadBinaryFile(out_png); png && !png->empty()) {
                std::filesystem::remove(out_png, ec);
                PdfRenderedPage res;
                res.encoded_image = std::move(*png);
                return res;
            }
        }
        std::filesystem::remove(out_png, ec);
    }

    return pdf_fallback::RenderPage(path, page_index);
}

} // namespace den::pal
