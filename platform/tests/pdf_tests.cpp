// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/platform/pdf.h"

namespace {

// Builds a minimal standards-compliant 2-page PDF 1.4 with a valid xref table.
std::string MakeSyntheticTwoPagePdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<std::size_t> offsets(7, 0);
    auto add_obj = [&](int id, const std::string& body) {
        offsets[static_cast<std::size_t>(id)] = pdf.size();
        pdf += std::format("{} 0 obj\n{}\nendobj\n", id, body);
    };
    add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
    add_obj(2, "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");
    add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 600] /Contents 5 0 R >>");
    add_obj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 600] /Contents 6 0 R >>");
    const std::string stream1 = "0.1 0.3 0.8 rg 40 40 320 520 re f";
    add_obj(5, std::format("<< /Length {} >>\nstream\n{}\nendstream", stream1.size(), stream1));
    const std::string stream2 = "0.8 0.2 0.2 rg 60 60 280 480 re f";
    add_obj(6, std::format("<< /Length {} >>\nstream\n{}\nendstream", stream2.size(), stream2));

    const std::size_t xref_pos = pdf.size();
    pdf += "xref\n0 7\n0000000000 65535 f \n";
    for (int i = 1; i <= 6; ++i) {
        pdf += std::format("{:010} 00000 n \n", offsets[static_cast<std::size_t>(i)]);
    }
    pdf += std::format("trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", xref_pos);
    return pdf;
}

} // namespace

TEST_CASE("InspectPdf and RenderPdfPage handle a synthetic 2-page PDF", "[platform][pdf]") {
    std::error_code ec;
    const std::filesystem::path tmp =
        std::filesystem::temp_directory_path(ec) / "emuden_test_synthetic_manual.pdf";
    REQUIRE(den::WriteFileAtomic(tmp, MakeSyntheticTwoPagePdf()));

    auto info = den::pal::InspectPdf(tmp);
    REQUIRE(info.ok());
    CHECK(info->page_count == 2);
    CHECK(std::fabs(info->first_page_aspect - (400.0f / 600.0f)) < 0.05f);

    den::pal::PdfRenderOptions opts;
    opts.max_side = 256;
    opts.transparent_background = false;
    auto p0 = den::pal::RenderPdfPage(tmp, 0, opts);
    REQUIRE(p0.ok());
    CHECK((!p0->rgba.empty() || !p0->encoded_image.empty()));

    opts.transparent_background = true;
    auto p1 = den::pal::RenderPdfPage(tmp, 1, opts);
    REQUIRE(p1.ok());
    CHECK((!p1->rgba.empty() || !p1->encoded_image.empty()));

    CHECK_FALSE(den::pal::RenderPdfPage(tmp, -1, opts).ok());
    CHECK_FALSE(den::pal::RenderPdfPage(tmp, 99, opts).ok());

    std::filesystem::remove(tmp, ec);
}
