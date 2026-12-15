// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "den/base/files.h"
#include "den/library/manuals.h"

namespace den::library {

namespace {

std::string MakeSyntheticManualPdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<std::size_t> offsets(6, 0);
    auto add_obj = [&](int id, const std::string& body) {
        offsets[static_cast<std::size_t>(id)] = pdf.size();
        pdf += std::format("{} 0 obj\n{}\nendobj\n", id, body);
    };
    add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
    add_obj(2, "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");
    add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 420 600] /Contents 5 0 R >>");
    add_obj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 420 600] /Contents 5 0 R >>");
    const std::string stream = "0.2 0.4 0.7 rg 20 20 380 560 re f";
    add_obj(5, std::format("<< /Length {} >>\nstream\n{}\nendstream", stream.size(), stream));
    const std::size_t xref_pos = pdf.size();
    pdf += "xref\n0 6\n0000000000 65535 f \n";
    for (int i = 1; i <= 5; ++i) {
        pdf += std::format("{:010} 00000 n \n", offsets[static_cast<std::size_t>(i)]);
    }
    pdf += std::format("trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", xref_pos);
    return pdf;
}

} // namespace

TEST_CASE("Internet Archive search and metadata JSON parsing and scoring") {
    const std::string search_json = R"json({
        "response": {
            "docs": [
                {"identifier": "chrono-trigger-snes-manual", "title": "Chrono Trigger SNES Manual (USA)", "downloads": 4200},
                {"identifier": "other-item", "title": "Cooking Recipes", "downloads": 100}
            ]
        }
    })json";
    const auto items = ParseArchiveSearchJson(search_json);
    REQUIRE(items.size() == 2);
    CHECK(items[0].identifier == "chrono-trigger-snes-manual");
    CHECK(items[0].downloads == 4200);

    const std::string meta_json = R"json({
        "files": [
            {"name": "Chrono Trigger (USA).pdf", "format": "Text PDF", "size": "1234567"},
            {"name": "Chrono Trigger (USA)_text.pdf", "format": "Text PDF", "size": "1234"},
            {"name": "cover.jpg", "format": "JPEG", "size": "50000"}
        ]
    })json";
    const auto files = ParseArchiveMetadataFiles(meta_json);
    REQUIRE(files.size() == 3);
    CHECK(files[0].name == "Chrono Trigger (USA).pdf");
    CHECK(files[0].size_bytes == 1234567);

    CHECK(ScoreManualMatch("Chrono Trigger", "snes", "Chrono Trigger (USA)") >
          ScoreManualMatch("Chrono Trigger", "snes", "Super Mario World (USA)"));
    CHECK(BuildArchiveDownloadUrl("SuperNintendoEntertainmentSystemManuals", "Chrono Trigger (USA).pdf") ==
          "https://archive.org/download/SuperNintendoEntertainmentSystemManuals/Chrono%20Trigger%20%28USA%29.pdf");
}

TEST_CASE("SearchOnlineManuals matches curated pack PDFs via mock HTTP") {
    std::error_code ec;
    const std::filesystem::path data_dir =
        std::filesystem::temp_directory_path(ec) / "emuden_manuals_search_test";
    std::filesystem::remove_all(data_dir, ec);

    Entry game;
    game.id = "gba:test1234";
    game.name = "Metroid Fusion";
    game.system = "gba";

    HttpFetcher mock = [](const std::string& url) -> HttpAnswer {
        if (url.find("GameBoyAdvanceManuals") != std::string::npos) {
            return {200, R"json({"files":[
                {"name":"Metroid Fusion (USA).pdf","size":"2048000"},
                {"name":"Metroid Fusion (USA)_text.pdf","size":"1000"},
                {"name":"Golden Sun (USA).pdf","size":"3000000"}
            ]})json"};
        }
        return {200, R"json({"response":{"docs":[]}})json"};
    };

    const auto cands = SearchOnlineManuals(data_dir, game, mock);
    REQUIRE(cands.size() == 1);
    CHECK(cands[0].title == "Metroid Fusion (USA)");
    CHECK(cands[0].source == "Internet Archive");
    CHECK(cands[0].download_url.find("Metroid%20Fusion%20%28USA%29.pdf") != std::string::npos);

    std::filesystem::remove_all(data_dir, ec);
}

TEST_CASE("ImportLocalManual, FindLocalManual, sidecar lookup, and RemoveLocalManual") {
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path(ec) / "emuden_manuals_local_test";
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path data_dir = root / "data";
    const std::filesystem::path rom_dir = root / "roms";
    std::filesystem::create_directories(rom_dir, ec);

    const std::filesystem::path src_pdf = root / "sample_manual.pdf";
    REQUIRE(WriteFileAtomic(src_pdf, MakeSyntheticManualPdf()));

    Entry game;
    game.id = "gba:abcd1234";
    game.name = "Synthetic Quest";
    game.system = "gba";
    game.path = PathToUtf8(rom_dir / "Synthetic Quest.gba");

    CHECK_FALSE(FindLocalManual(data_dir, game).has_value());

    // Sidecar PDF next to ROM is discovered automatically.
    const std::filesystem::path sidecar = rom_dir / "Synthetic Quest.pdf";
    REQUIRE(WriteFileAtomic(sidecar, MakeSyntheticManualPdf()));
    const auto found_sidecar = FindLocalManual(data_dir, game);
    REQUIRE(found_sidecar.has_value());
    CHECK(found_sidecar->pdf_path == sidecar);
    std::filesystem::remove(sidecar, ec);

    // Managed import persists index, page count, aspect, and cover thumbnail.
    const std::uint64_t rev_before = ManualsRevision();
    auto imported = ImportLocalManual(data_dir, game, src_pdf);
    REQUIRE(imported.ok());
    CHECK(ManualsRevision() > rev_before);
    CHECK(imported->page_count == 2);
    CHECK(IsRegularFile(imported->pdf_path));

    const auto found = FindLocalManual(data_dir, game);
    REQUIRE(found.has_value());
    CHECK(found->pdf_path == imported->pdf_path);
    CHECK(found->page_count == 2);

    REQUIRE(RemoveLocalManual(data_dir, game.id).ok);
    CHECK_FALSE(FindLocalManual(data_dir, game).has_value());

    std::filesystem::remove_all(root, ec);
}

} // namespace den::library
