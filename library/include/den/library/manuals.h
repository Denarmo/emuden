// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Game instruction manual discovery, online search (Internet Archive retro manual archives),
// local PDF import, cover thumbnail caching, and per-game attachment registry.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "den/base/result.h"
#include "den/library/library.h"

namespace den::library {

struct LocalManual {
    std::string game_id;
    std::filesystem::path pdf_path;
    std::filesystem::path cover_path; // cached PNG of page 0 for 3D shelf preview
    std::string title;
    std::string source;
    int page_count = 0;
    float aspect = 0.72f; // width / height
};

struct ManualCandidate {
    std::string title;
    std::string source;      // e.g. "Internet Archive"
    std::string identifier;  // Archive.org item identifier
    std::string file_name;   // PDF path inside the item
    std::string download_url;
    std::string thumb_url;
    std::uint64_t size_bytes = 0;
    int score = 0;
};

struct ArchiveItemSummary {
    std::string identifier;
    std::string title;
    std::uint64_t downloads = 0;
};

struct ArchiveFileEntry {
    std::string name;
    std::string format;
    std::uint64_t size_bytes = 0;
};

/// Increments whenever a manual is imported, downloaded, or removed so UI caches refresh.
std::uint64_t ManualsRevision();

/// Fast lookup (memory-cached index + sidecar PDF check) for a game's local manual.
std::optional<LocalManual> FindLocalManual(const std::filesystem::path& data_dir,
                                           const Entry& game);

/// Ensures page 0 of `manual.pdf_path` is rasterized to PNG for 3D shelf rendering.
/// Blocking: call from a worker job. Returns UTF-8 cover path or empty string.
std::string EnsureManualCoverThumbnail(const std::filesystem::path& data_dir,
                                       const LocalManual& manual);

/// Copies a local PDF file into `<data_dir>/manuals/<system>/`, inspects its pages,
/// builds a page-0 cover thumbnail, and binds it to `game`.
Result<LocalManual> ImportLocalManual(const std::filesystem::path& data_dir, const Entry& game,
                                      const std::filesystem::path& source_pdf);

/// Searches online manual providers (Internet Archive console manual packs + global archive
/// search) for PDF manuals matching `game`. Blocking: call from a worker job.
std::vector<ManualCandidate> SearchOnlineManuals(const std::filesystem::path& data_dir,
                                                 const Entry& game,
                                                 const HttpFetcher& http = {},
                                                 const std::function<bool()>& cancel = {});

/// Downloads `candidate` to `<data_dir>/manuals/<system>/`, validates the PDF, builds its
/// cover thumbnail, and attaches it to `game`. Blocking: call from a worker job.
Result<LocalManual> DownloadManual(
    const std::filesystem::path& data_dir, const Entry& game, const ManualCandidate& candidate,
    const std::function<bool(std::uint64_t received, std::uint64_t total)>& progress = {},
    const std::function<bool()>& cancel = {});

/// Detaches and removes the stored manual for `game_id` (leaves ROM-sidecar PDFs untouched).
Status RemoveLocalManual(const std::filesystem::path& data_dir, const std::string& game_id);

// Pure parsing & scoring helpers (exposed for unit tests).
std::vector<ArchiveItemSummary> ParseArchiveSearchJson(std::string_view json);
std::vector<ArchiveFileEntry> ParseArchiveMetadataFiles(std::string_view json);
int ScoreManualMatch(std::string_view game_name, std::string_view system_id,
                     std::string_view candidate_name);
std::string BuildArchiveDownloadUrl(std::string_view identifier, std::string_view file_name);

} // namespace den::library
