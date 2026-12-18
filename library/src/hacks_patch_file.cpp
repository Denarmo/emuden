// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// "Patch a game": from a patch file the user chose to the game it is for.

#include <algorithm>

#include "den/base/files.h"
#include "den/base/archive.h"
#include "den/library/content.h"
#include "den/library/hacks.h"

namespace den::library {

namespace fs = std::filesystem;

namespace {

std::string ExtensionOf(const fs::path& file) {
    const std::string extension = ToLower(PathToUtf8(file.extension()));
    return extension.empty() ? extension : extension.substr(1);
}

// All patch files a zip or 7z archive holds, unpacked to `work_dir` preserving subpaths.
Result<std::vector<std::pair<fs::path, std::string>>> PatchesInZip(const fs::path& archive, const fs::path& work_dir,
                                                                   const Job* cancel) {
    const auto members = ListArchive(archive);
    if (!members) {
        return Status::Fail("Cannot read " + PathToUtf8(archive.filename()));
    }
    std::vector<const ZipEntry*> candidates;
    for (const ZipEntry& member : *members) {
        const fs::path inside = PathFromUtf8(member.name);
        if (!patching::IsPatchExtension(ExtensionOf(inside)) || !IsSafeRelativePath(member.name) ||
            !CanExtractArchiveEntry(member)) {
            continue;
        }
        candidates.push_back(&member);
    }
    if (candidates.empty()) {
        return Status::Fail("There is no patch file (IPS, UPS, BPS, APS, PPF, xdelta) in " +
                            PathToUtf8(archive.filename()));
    }
    const bool keep_subdirs = candidates.size() > 1;
    std::vector<std::pair<fs::path, std::string>> found;
    for (const ZipEntry* member : candidates) {
        const fs::path inside = PathFromUtf8(member->name);
        const fs::path patch = keep_subdirs ? (work_dir / inside) : (work_dir / inside.filename());
        std::error_code ec;
        fs::create_directories(patch.parent_path(), ec);
        const Status unpacked = ExtractArchiveEntry(archive, *member, patch, [cancel] {
            return cancel != nullptr && cancel->CancelRequested();
        });
        if (!unpacked) {
            return unpacked;
        }
        found.emplace_back(patch, member->name);
    }
    return found;
}

Status InspectVariant(Library& library, PatchFile& opened, const fs::path& patch, const Job* cancel) {
    auto info = patching::Inspect(patch);
    if (!info) {
        return info.status();
    }
    opened.patch = patch;
    opened.info = info.take();
    opened.title = Trim(PathToUtf8(patch.stem()));
    opened.base.reset();
    opened.choices.clear();
    opened.missing.clear();

    if (opened.info.source_crc32) {
        // The patch names its game.
        BaseQuery query;
        query.crc32 = opened.info.source_crc32;
        query.size = opened.info.source_size;
        opened.base = HacksOf(library).FindBase(query, cancel);
        if (!opened.base) {
            opened.missing = "This patch needs a game with CRC32 " + patching::CrcText(*query.crc32) +
                             (query.size ? " (" + std::to_string(*query.size) + " bytes)" : "") +
                             " that is not in your library. Add your own copy of that game, then choose "
                             "the patch again.";
        }
        return {};
    }
    // It does not: the user chooses, among the games of the right size when the patch says it.
    for (Entry& entry : library.Entries()) {
        if (entry.system == "switch2") {
            continue;
        }
        // A cue sheet's own size says nothing about its image.
        if (opened.info.source_size && entry.archive_member.empty() && !ToLower(entry.path).ends_with(".cue")) {
            const std::uint64_t size = entry.size_bytes;
            if (size < *opened.info.source_size || size - *opened.info.source_size > 512) {
                continue;
            }
        }
        opened.choices.push_back(std::move(entry));
    }
    if (opened.choices.empty()) {
        opened.missing = opened.info.source_size
                             ? "This patch needs a game of " + std::to_string(*opened.info.source_size) +
                                   " bytes, and none in your library has that size."
                             : "There is no game in your library to patch yet.";
    }
    return {};
}

} // namespace

Result<PatchFile> OpenPatchFile(Library& library, const fs::path& file, const fs::path& work_dir,
                                const Job* cancel) {
    PatchFile opened;
    if (const std::string extension = ExtensionOf(file); extension == "rar") {
        return Status::Fail(PathToUtf8(file.filename()) +
                            " is a rar archive, which EmuDEN does not open: unpack it and choose the "
                            "patch file");
    } else if (IsArchiveExtension(extension)) {
        auto inside = PatchesInZip(file, work_dir, cancel);
        if (!inside) {
            return inside.status();
        }
        for (const auto& [path, label] : *inside) {
            opened.patches.push_back(path);
            opened.patch_labels.push_back(label);
        }
    } else {
        opened.patches.push_back(file);
        opened.patch_labels.push_back(PathToUtf8(file.filename()));
    }
    if (const Status inspected = InspectVariant(library, opened, opened.patches.front(), cancel); !inspected) {
        return inspected;
    }
    return opened;
}

Status SelectPatchVariant(Library& library, PatchFile& opened, std::size_t index, const Job* cancel) {
    if (index >= opened.patches.size()) {
        return Status::Fail("That patch variant is not available.");
    }
    return InspectVariant(library, opened, opened.patches[index], cancel);
}

} // namespace den::library
