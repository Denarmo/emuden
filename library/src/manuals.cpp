// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/library/manuals.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <format>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/gfx/device.h"
#include "den/gfx/images.h"
#include "den/library/names.h"
#include "den/platform/pal.h"
#include "den/platform/pdf.h"

namespace den::library {

namespace {

std::atomic<std::uint64_t> g_manuals_rev{1};
std::mutex g_index_mutex;
std::filesystem::path g_loaded_data_dir;
std::uint64_t g_loaded_rev = 0;
std::unordered_map<std::string, LocalManual> g_index_entries;

std::string SafeId(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "game";
    }
    if (out.size() > 80) {
        out.resize(80);
    }
    return out;
}

std::string UrlEncodeSegment(std::string_view text) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 2);
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(HEX[(c >> 4) & 0x0F]);
            out.push_back(HEX[c & 0x0F]);
        }
    }
    return out;
}

std::string UrlEncodePath(std::string_view rel_path) {
    std::string out;
    std::size_t pos = 0;
    while (pos < rel_path.size()) {
        const std::size_t slash = rel_path.find('/', pos);
        const std::string_view seg =
            slash == std::string_view::npos ? rel_path.substr(pos) : rel_path.substr(pos, slash - pos);
        if (!out.empty()) {
            out.push_back('/');
        }
        out += UrlEncodeSegment(seg);
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return out;
}

std::vector<std::string> Tokenize(std::string_view raw) {
    const std::string clean = ToLower(CleanDisplayName(raw));
    std::vector<std::string> tokens;
    std::string cur;
    auto flush = [&] {
        if (cur.size() >= 2 && cur != "the" && cur != "and" && cur != "for" && cur != "manual" &&
            cur != "instruction" && cur != "booklet" && cur != "usa" && cur != "eur" &&
            cur != "europe" && cur != "japan" && cur != "jpn" && cur != "pdf" && cur != "rev") {
            tokens.push_back(cur);
        }
        cur.clear();
    };
    for (unsigned char c : clean) {
        if (std::isalnum(c)) {
            cur.push_back(static_cast<char>(c));
        } else {
            flush();
        }
    }
    flush();
    return tokens;
}

std::vector<const char*> CuratedCollectionsFor(std::string_view sys) {
    if (sys == "gb") return {"GameBoyManuals"};
    if (sys == "gbc") return {"GameBoyColorManuals", "GameBoyManuals"};
    if (sys == "gba") return {"GameBoyAdvanceManuals"};
    if (sys == "nds") return {"NintendoDSManuals"};
    if (sys == "nes") return {"NintendoEntertainmentSystemManuals"};
    if (sys == "snes") return {"SuperNintendoEntertainmentSystemManuals"};
    if (sys == "n64") return {"N64Manuals", "Nintendo64Manuals"};
    if (sys == "gamecube") return {"NintendoGameCubeManuals"};
    if (sys == "wii") return {"NintendoWiiManuals"};
    if (sys == "genesis" || sys == "32x") return {"SEGAGenesisMegaDriveManuals"};
    if (sys == "sms" || sys == "sg1000") return {"SEGAMasterSystemManuals"};
    if (sys == "gg") return {"SEGAGameGearManuals"};
    if (sys == "saturn") return {"SEGASaturnManuals"};
    if (sys == "dreamcast") return {"SEGADreamcastManuals"};
    if (sys == "psx") return {"SonyPlayStationManuals", "playstation-manuals"};
    if (sys == "ps2") return {"SonyPlayStation2Manuals"};
    if (sys == "psp") return {"SonyPSPManuals"};
    if (sys == "pce") return {"TurboGrafx16Manuals"};
    if (sys == "atari2600" || sys == "atari7800") return {"Atari2600Manuals"};
    if (sys == "lynx") return {"AtariLynxManuals"};
    return {};
}

std::string SystemSearchKeyword(std::string_view sys) {
    if (sys == "gb") return "Game Boy";
    if (sys == "gbc") return "Game Boy Color";
    if (sys == "gba") return "Game Boy Advance";
    if (sys == "nds") return "Nintendo DS";
    if (sys == "3ds" || sys == "n3ds") return "Nintendo 3DS";
    if (sys == "nes") return "NES";
    if (sys == "snes") return "SNES";
    if (sys == "n64") return "Nintendo 64";
    if (sys == "gamecube") return "GameCube";
    if (sys == "wii") return "Wii";
    if (sys == "switch" || sys == "switch2") return "Nintendo Switch";
    if (sys == "genesis") return "Genesis";
    if (sys == "32x") return "Sega 32X";
    if (sys == "sms") return "Master System";
    if (sys == "gg") return "Game Gear";
    if (sys == "saturn") return "Sega Saturn";
    if (sys == "dreamcast") return "Dreamcast";
    if (sys == "psx") return "PlayStation";
    if (sys == "ps2") return "PlayStation 2";
    if (sys == "psp") return "PSP";
    if (sys == "pce") return "TurboGrafx";
    if (sys == "ngp" || sys == "ngpc") return "Neo Geo Pocket";
    if (sys == "wonderswan" || sys == "wsc") return "WonderSwan";
    if (sys == "atari2600") return "Atari 2600";
    if (sys == "atari5200") return "Atari 5200";
    if (sys == "atari7800") return "Atari 7800";
    if (sys == "lynx") return "Atari Lynx";
    if (sys == "jaguar") return "Atari Jaguar";
    if (sys == "virtualboy") return "Virtual Boy";
    if (sys == "vectrex") return "Vectrex";
    if (sys == "msx") return "MSX";
    return std::string(sys);
}

std::filesystem::path IndexFile(const std::filesystem::path& data_dir) {
    return data_dir / "manuals" / "index.json";
}

void EnsureIndexLoadedLocked(const std::filesystem::path& data_dir) {
    const std::uint64_t rev = g_manuals_rev.load();
    if (g_loaded_data_dir == data_dir && g_loaded_rev == rev) {
        return;
    }
    g_loaded_data_dir = data_dir;
    g_loaded_rev = rev;
    g_index_entries.clear();
    const auto text = ReadTextFile(IndexFile(data_dir));
    if (!text) {
        return;
    }
    const auto root = ParseJson(*text);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return;
    }
    const JsonValue* entries = root->Find("entries");
    if (!entries || entries->kind != JsonValue::Kind::Array) {
        return;
    }
    for (const JsonValue& item : entries->items) {
        if (item.kind != JsonValue::Kind::Object) {
            continue;
        }
        LocalManual m;
        m.game_id = item.String("game_id");
        m.pdf_path = PathFromUtf8(item.String("pdf_path"));
        m.cover_path = PathFromUtf8(item.String("cover_path"));
        m.title = item.String("title");
        m.source = item.String("source");
        if (const JsonValue* pc = item.Find("page_count"); pc && pc->kind == JsonValue::Kind::Number) {
            m.page_count = static_cast<int>(pc->number);
        }
        if (const JsonValue* asp = item.Find("aspect"); asp && asp->kind == JsonValue::Kind::Number) {
            m.aspect = std::clamp(static_cast<float>(asp->number), 0.35f, 2.0f);
        }
        if (!m.game_id.empty() && !m.pdf_path.empty()) {
            g_index_entries[m.game_id] = std::move(m);
        }
    }
}

void SaveIndexLocked(const std::filesystem::path& data_dir) {
    std::vector<JsonValue> arr;
    arr.reserve(g_index_entries.size());
    for (const auto& [id, m] : g_index_entries) {
        arr.push_back(JsonObject({
            {"game_id", JsonString(m.game_id)},
            {"pdf_path", JsonString(PathToUtf8(m.pdf_path))},
            {"cover_path", JsonString(PathToUtf8(m.cover_path))},
            {"title", JsonString(m.title)},
            {"source", JsonString(m.source)},
            {"page_count", JsonNumber(static_cast<double>(m.page_count))},
            {"aspect", JsonNumber(static_cast<double>(m.aspect))},
        }));
    }
    const std::filesystem::path idx = IndexFile(data_dir);
    std::error_code ec;
    std::filesystem::create_directories(idx.parent_path(), ec);
    WriteFileAtomic(idx, WriteJson(JsonObject({{"entries", JsonArray(std::move(arr))}})));
    g_loaded_rev = g_manuals_rev.fetch_add(1) + 1;
}

HttpAnswer DefaultHttpGet(const std::string& url) {
    pal::HttpRequest req;
    req.url = url;
    req.timeout_seconds = 18;
    req.max_body = 32u << 20;
    req.headers = {{"User-Agent", "EmuDEN/1.0 (+https://github.com/Denarmo/emuden)"}};
    const pal::HttpResponse resp = pal::HttpGet(req);
    return {resp.status, resp.body};
}

std::string FetchCachedMetadata(const std::filesystem::path& data_dir,
                                const std::string& identifier, const HttpFetcher& fetch,
                                const std::function<bool()>& cancel) {
    if (cancel && cancel()) {
        return {};
    }
    const std::filesystem::path cache_file =
        data_dir / "cache" / "manual_catalogs" / (SafeId(identifier) + ".json");
    std::error_code ec;
    if (IsRegularFile(cache_file)) {
        const auto mtime = std::filesystem::last_write_time(cache_file, ec);
        const auto now = std::filesystem::file_time_type::clock::now();
        if (!ec && now - mtime < std::chrono::hours(24 * 7)) {
            if (auto cached = ReadTextFile(cache_file)) {
                return *cached;
            }
        }
    }
    const HttpAnswer ans = fetch("https://archive.org/metadata/" + UrlEncodeSegment(identifier));
    if (ans.status >= 200 && ans.status < 300 && !ans.body.empty()) {
        std::filesystem::create_directories(cache_file.parent_path(), ec);
        WriteFileAtomic(cache_file, ans.body);
        return ans.body;
    }
    return {};
}

Result<LocalManual> FinalizeStoredManual(const std::filesystem::path& data_dir, const Entry& game,
                                         const std::filesystem::path& dest_pdf,
                                         const std::string& title, const std::string& source) {
    auto info = pal::InspectPdf(dest_pdf);
    if (!info) {
        return Status::Fail("manual PDF could not be read: " + info.error());
    }
    LocalManual m;
    m.game_id = game.id;
    m.pdf_path = dest_pdf;
    m.title = title.empty() ? (game.name + " Manual") : title;
    m.source = source;
    m.page_count = info->page_count;
    m.aspect = info->first_page_aspect;
    m.cover_path = PathFromUtf8(EnsureManualCoverThumbnail(data_dir, m));

    {
        std::lock_guard lock(g_index_mutex);
        EnsureIndexLoadedLocked(data_dir);
        g_index_entries[game.id] = m;
        SaveIndexLocked(data_dir);
    }
    return m;
}

} // namespace

std::uint64_t ManualsRevision() {
    return g_manuals_rev.load();
}

std::optional<LocalManual> FindLocalManual(const std::filesystem::path& data_dir,
                                           const Entry& game) {
    if (game.id.empty()) {
        return std::nullopt;
    }
    {
        std::lock_guard lock(g_index_mutex);
        EnsureIndexLoadedLocked(data_dir);
        const auto it = g_index_entries.find(game.id);
        if (it != g_index_entries.end() && IsRegularFile(it->second.pdf_path)) {
            return it->second;
        }
    }

    // Check conventional managed path.
    const std::filesystem::path managed =
        data_dir / "manuals" / SafeId(game.system) / (SafeId(game.id) + ".pdf");
    if (IsRegularFile(managed)) {
        LocalManual m;
        m.game_id = game.id;
        m.pdf_path = managed;
        m.title = game.name + " Manual";
        m.source = "Local";
        const std::filesystem::path cached_cov =
            data_dir / "cache" / "manuals" / (SafeId(game.id) + "_cover.png");
        if (IsRegularFile(cached_cov)) {
            m.cover_path = cached_cov;
        }
        return m;
    }

    // Check ROM sidecar PDFs (<rom_dir>/<stem>.pdf and <rom_dir>/manuals/<stem>.pdf).
    if (!game.path.empty()) {
        const std::filesystem::path rom = PathFromUtf8(game.path);
        const std::filesystem::path dir = rom.parent_path();
        const std::filesystem::path stem = rom.stem();
        if (!dir.empty() && !stem.empty()) {
            for (const std::filesystem::path& candidate : {
                     dir / (PathToUtf8(stem) + ".pdf"),
                     dir / "manuals" / (PathToUtf8(stem) + ".pdf"),
                     dir / "Manuals" / (PathToUtf8(stem) + ".pdf"),
                 }) {
                if (IsRegularFile(candidate)) {
                    LocalManual m;
                    m.game_id = game.id;
                    m.pdf_path = candidate;
                    m.title = game.name + " Manual";
                    m.source = "Sidecar PDF";
                    const std::filesystem::path cached_cov =
                        data_dir / "cache" / "manuals" / (SafeId(game.id) + "_cover.png");
                    if (IsRegularFile(cached_cov)) {
                        m.cover_path = cached_cov;
                    }
                    return m;
                }
            }
        }
    }
    return std::nullopt;
}

std::string EnsureManualCoverThumbnail(const std::filesystem::path& data_dir,
                                       const LocalManual& manual) {
    if (manual.pdf_path.empty() || !IsRegularFile(manual.pdf_path)) {
        return {};
    }
    const std::filesystem::path cover =
        data_dir / "cache" / "manuals" / (SafeId(manual.game_id) + "_cover.png");
    if (IsRegularFile(cover)) {
        return PathToUtf8(cover);
    }
    std::error_code ec;
    std::filesystem::create_directories(cover.parent_path(), ec);
    pal::PdfRenderOptions opts;
    opts.max_side = 512;
    opts.transparent_background = false;
    auto page = pal::RenderPdfPage(manual.pdf_path, 0, opts);
    if (!page) {
        return {};
    }
    if (!page->rgba.empty() && page->width > 0 && page->height > 0) {
        if (gfx::SavePng(cover, page->width, page->height, page->rgba.data())) {
            return PathToUtf8(cover);
        }
    } else if (!page->encoded_image.empty()) {
        if (auto img = gfx::DecodeImage(page->encoded_image.data(), page->encoded_image.size())) {
            gfx::ShrinkImage(*img, 512);
            if (gfx::SavePng(cover, img->width, img->height, img->rgba.data())) {
                return PathToUtf8(cover);
            }
        }
    }
    return {};
}

Result<LocalManual> ImportLocalManual(const std::filesystem::path& data_dir, const Entry& game,
                                      const std::filesystem::path& source_pdf) {
    if (!IsRegularFile(source_pdf)) {
        return Status::Fail("selected PDF file does not exist");
    }
    const std::filesystem::path dest_dir = data_dir / "manuals" / SafeId(game.system);
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    const std::filesystem::path dest_pdf = dest_dir / (SafeId(game.id) + ".pdf");
    std::filesystem::copy_file(source_pdf, dest_pdf,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        return Status::Fail("could not copy PDF into manuals folder");
    }
    // Remove stale thumbnail if replacing an earlier manual.
    std::filesystem::remove(data_dir / "cache" / "manuals" / (SafeId(game.id) + "_cover.png"), ec);
    return FinalizeStoredManual(data_dir, game, dest_pdf, PathToUtf8(source_pdf.stem()),
                                "Local PDF");
}

std::vector<ArchiveItemSummary> ParseArchiveSearchJson(std::string_view json) {
    std::vector<ArchiveItemSummary> out;
    const auto root = ParseJson(json);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return out;
    }
    const JsonValue* response = root->Find("response");
    if (!response || response->kind != JsonValue::Kind::Object) {
        return out;
    }
    const JsonValue* docs = response->Find("docs");
    if (!docs || docs->kind != JsonValue::Kind::Array) {
        return out;
    }
    for (const JsonValue& doc : docs->items) {
        if (doc.kind != JsonValue::Kind::Object) {
            continue;
        }
        ArchiveItemSummary item;
        item.identifier = doc.String("identifier");
        item.title = doc.String("title");
        if (const JsonValue* dl = doc.Find("downloads"); dl && dl->kind == JsonValue::Kind::Number) {
            item.downloads = static_cast<std::uint64_t>(std::max(0.0, dl->number));
        }
        if (!item.identifier.empty()) {
            out.push_back(std::move(item));
        }
    }
    return out;
}

std::vector<ArchiveFileEntry> ParseArchiveMetadataFiles(std::string_view json) {
    std::vector<ArchiveFileEntry> out;
    const auto root = ParseJson(json);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return out;
    }
    const JsonValue* files = root->Find("files");
    if (!files || files->kind != JsonValue::Kind::Array) {
        return out;
    }
    for (const JsonValue& f : files->items) {
        if (f.kind != JsonValue::Kind::Object) {
            continue;
        }
        ArchiveFileEntry e;
        e.name = f.String("name");
        e.format = f.String("format");
        if (const JsonValue* sz = f.Find("size")) {
            if (sz->kind == JsonValue::Kind::Number) {
                e.size_bytes = static_cast<std::uint64_t>(std::max(0.0, sz->number));
            } else if (sz->kind == JsonValue::Kind::String) {
                try {
                    e.size_bytes = std::stoull(sz->string);
                } catch (...) {
                }
            }
        }
        if (!e.name.empty()) {
            out.push_back(std::move(e));
        }
    }
    return out;
}

int ScoreManualMatch(std::string_view game_name, std::string_view system_id,
                     std::string_view candidate_name) {
    const std::string want_key = MatchKey(game_name);
    const std::string cand_key = MatchKey(candidate_name);
    if (want_key.empty() || cand_key.empty()) {
        return 0;
    }
    int score = 0;
    if (cand_key == want_key) {
        score += 100;
    } else if (cand_key.find(want_key) != std::string::npos) {
        score += 78;
    } else if (want_key.find(cand_key) != std::string::npos && cand_key.size() >= 5) {
        score += 55;
    }

    const std::vector<std::string> want_toks = Tokenize(game_name);
    const std::vector<std::string> cand_toks = Tokenize(candidate_name);
    if (!want_toks.empty() && !cand_toks.empty()) {
        int matched = 0;
        for (const std::string& wt : want_toks) {
            if (std::find(cand_toks.begin(), cand_toks.end(), wt) != cand_toks.end()) {
                ++matched;
            }
        }
        if (matched == 0 && score == 0) {
            return 0;
        }
        const float recall = static_cast<float>(matched) / static_cast<float>(want_toks.size());
        const float precision = static_cast<float>(matched) / static_cast<float>(cand_toks.size());
        score += static_cast<int>(recall * 60.0f + precision * 22.0f);
    }

    const std::string lower = ToLower(candidate_name);
    if (lower.find("manual") != std::string::npos || lower.find("instruction") != std::string::npos) {
        score += 10;
    }
    const std::string sys_kw = ToLower(SystemSearchKeyword(system_id));
    if (!sys_kw.empty() && lower.find(sys_kw) != std::string::npos) {
        score += 8;
    }
    // Prefer English/USA/Europe editions slightly when scores tie.
    if (lower.find("(usa") != std::string::npos || lower.find("(u)") != std::string::npos ||
        lower.find("(europe") != std::string::npos || lower.find("(en") != std::string::npos) {
        score += 6;
    }
    // Deprioritize non-manual scans (box/map/poster/cheat sheets) if labelled as such.
    if (lower.find("box") != std::string::npos || lower.find("poster") != std::string::npos ||
        lower.find("map") != std::string::npos || lower.find("guide") != std::string::npos) {
        score -= 12;
    }
    return score;
}

std::string BuildArchiveDownloadUrl(std::string_view identifier, std::string_view file_name) {
    return "https://archive.org/download/" + UrlEncodeSegment(identifier) + "/" +
           UrlEncodePath(file_name);
}

std::vector<ManualCandidate> SearchOnlineManuals(const std::filesystem::path& data_dir,
                                                 const Entry& game, const HttpFetcher& http,
                                                 const std::function<bool()>& cancel) {
    const HttpFetcher fetch = http ? http : HttpFetcher(DefaultHttpGet);
    std::vector<ManualCandidate> results;
    std::set<std::string> seen_urls;

    const std::string search_name = CleanDisplayName(game.name.empty() ? game.original_name : game.name);
    if (search_name.empty()) {
        return results;
    }

    auto consider_file = [&](const std::string& identifier, const std::string& item_title,
                             const ArchiveFileEntry& f) {
        const std::string lower = ToLower(f.name);
        if (!lower.ends_with(".pdf")) {
            return;
        }
        // Skip Archive.org auto-generated text-only derivatives when original PDF exists.
        if (lower.ends_with("_text.pdf")) {
            return;
        }
        const std::string stem = PathToUtf8(PathFromUtf8(f.name).stem());
        const int score = std::max(ScoreManualMatch(search_name, game.system, stem),
                                   ScoreManualMatch(search_name, game.system, item_title + " " + stem));
        if (score < 42) {
            return;
        }
        const std::string url = BuildArchiveDownloadUrl(identifier, f.name);
        if (!seen_urls.insert(url).second) {
            return;
        }
        ManualCandidate c;
        c.title = stem.empty() ? item_title : stem;
        c.source = "Internet Archive";
        c.identifier = identifier;
        c.file_name = f.name;
        c.download_url = url;
        c.thumb_url = "https://archive.org/services/img/" + UrlEncodeSegment(identifier);
        c.size_bytes = f.size_bytes;
        c.score = score;
        results.push_back(std::move(c));
    };

    // 1. Check curated system manual packs on Internet Archive (cached 7 days on disk!).
    for (const char* pack_id : CuratedCollectionsFor(game.system)) {
        if (cancel && cancel()) {
            return results;
        }
        const std::string meta_json = FetchCachedMetadata(data_dir, pack_id, fetch, cancel);
        if (meta_json.empty()) {
            continue;
        }
        for (const ArchiveFileEntry& f : ParseArchiveMetadataFiles(meta_json)) {
            consider_file(pack_id, pack_id, f);
        }
    }

    // 2. Also query Internet Archive global search API for individual game manuals.
    if (!(cancel && cancel())) {
        const std::vector<std::string> toks = Tokenize(search_name);
        std::string query_terms;
        for (std::size_t i = 0; i < std::min<std::size_t>(toks.size(), 5); ++i) {
            if (!query_terms.empty()) {
                query_terms += " AND ";
            }
            query_terms += toks[i];
        }
        if (!query_terms.empty()) {
            const std::string q = "(" + query_terms + ") AND (manual OR instruction) AND mediatype:texts";
            const std::string search_url =
                "https://archive.org/advancedsearch.php?q=" + UrlEncodeSegment(q) +
                "&fl[]=identifier&fl[]=title&fl[]=downloads&sort[]=downloads+desc&rows=10&output=json";
            const HttpAnswer ans = fetch(search_url);
            if (ans.status >= 200 && ans.status < 300 && !ans.body.empty()) {
                auto items = ParseArchiveSearchJson(ans.body);
                int inspected = 0;
                for (const ArchiveItemSummary& item : items) {
                    if (cancel && cancel()) {
                        break;
                    }
                    if (inspected >= 6) {
                        break;
                    }
                    const int item_score = ScoreManualMatch(search_name, game.system, item.title);
                    if (item_score < 35) {
                        continue;
                    }
                    ++inspected;
                    const std::string meta = FetchCachedMetadata(data_dir, item.identifier, fetch, cancel);
                    for (const ArchiveFileEntry& f : ParseArchiveMetadataFiles(meta)) {
                        consider_file(item.identifier, item.title, f);
                    }
                }
            }
        }
    }

    std::sort(results.begin(), results.end(), [](const ManualCandidate& a, const ManualCandidate& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return a.size_bytes < b.size_bytes;
    });
    if (results.size() > 25) {
        results.resize(25);
    }
    return results;
}

Result<LocalManual> DownloadManual(
    const std::filesystem::path& data_dir, const Entry& game, const ManualCandidate& candidate,
    const std::function<bool(std::uint64_t received, std::uint64_t total)>& progress,
    const std::function<bool()>& cancel) {
    if (candidate.download_url.empty()) {
        return Status::Fail("manual download URL is empty");
    }
    const std::filesystem::path dest_dir = data_dir / "manuals" / SafeId(game.system);
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    const std::filesystem::path dest_pdf = dest_dir / (SafeId(game.id) + ".pdf");

    pal::HttpRequest req;
    req.url = candidate.download_url;
    req.to_file = dest_pdf;
    req.timeout_seconds = 60;
    req.headers = {{"User-Agent", "EmuDEN/1.0 (+https://github.com/Denarmo/emuden)"}};
    req.progress = [&](std::uint64_t received, std::uint64_t total) -> bool {
        if (cancel && cancel()) {
            return false;
        }
        return progress ? progress(received, total) : true;
    };
    const pal::HttpResponse resp = pal::HttpGet(req);
    if (!resp.ok()) {
        std::filesystem::remove(dest_pdf, ec);
        return Status::Fail(resp.error.empty()
                                ? std::format("download failed (HTTP {})", resp.status)
                                : resp.error);
    }
    std::filesystem::remove(data_dir / "cache" / "manuals" / (SafeId(game.id) + "_cover.png"), ec);
    return FinalizeStoredManual(data_dir, game, dest_pdf, candidate.title, candidate.source);
}

Status RemoveLocalManual(const std::filesystem::path& data_dir, const std::string& game_id) {
    std::filesystem::path to_delete;
    std::filesystem::path cover_delete =
        data_dir / "cache" / "manuals" / (SafeId(game_id) + "_cover.png");
    {
        std::lock_guard lock(g_index_mutex);
        EnsureIndexLoadedLocked(data_dir);
        const auto it = g_index_entries.find(game_id);
        if (it != g_index_entries.end()) {
            // Only delete files stored under our managed manuals folder.
            const std::string managed_root = PathToUtf8((data_dir / "manuals").lexically_normal());
            const std::string pdf_norm = PathToUtf8(it->second.pdf_path.lexically_normal());
            if (pdf_norm.starts_with(managed_root)) {
                to_delete = it->second.pdf_path;
            }
            g_index_entries.erase(it);
            SaveIndexLocked(data_dir);
        }
    }
    std::error_code ec;
    if (!to_delete.empty()) {
        std::filesystem::remove(to_delete, ec);
    }
    std::filesystem::remove(cover_delete, ec);
    return {};
}

} // namespace den::library
