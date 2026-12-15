// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/player/cheat_db.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>
#include <utility>

#include "den/base/files.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/player/cheats.h"

namespace den::player {

namespace fs = std::filesystem;

namespace {

bool IsHexChar(char c) {
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}

std::string NormalizeTitleId(std::string_view raw) {
    // Look for a 16-hex token (e.g. "01007EF00011E000" inside "switch2:01007EF00011E000").
    for (std::size_t i = 0; i + 16 <= raw.size(); ++i) {
        const bool prev_hex = i > 0 && IsHexChar(raw[i - 1]);
        const bool next_hex = i + 16 < raw.size() && IsHexChar(raw[i + 16]);
        if (prev_hex || next_hex) {
            continue;
        }
        bool all_hex = true;
        bool all_zero = true;
        std::string out;
        out.reserve(16);
        for (std::size_t k = 0; k < 16; ++k) {
            const char c = raw[i + k];
            if (!IsHexChar(c)) {
                all_hex = false;
                break;
            }
            if (c != '0') {
                all_zero = false;
            }
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        if (all_hex && !all_zero) {
            return out;
        }
    }
    std::string fallback = Trim(raw);
    for (char& c : fallback) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return fallback;
}

bool SystemsCompatible(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) {
        return true;
    }
    if (EqualsNoCase(a, b)) {
        return true;
    }
    const bool a_switch = EqualsNoCase(a, "switch") || EqualsNoCase(a, "switch2");
    const bool b_switch = EqualsNoCase(b, "switch") || EqualsNoCase(b, "switch2");
    return a_switch && b_switch;
}

// Strips "(...)" and "[...]" tags, converts common UTF-8 accented Latin letters to ASCII,
// drops apostrophes, turns punctuation into spaces, and lowercases.
std::string CleanTitleText(std::string_view text) {
    std::string stripped;
    stripped.reserve(text.size());
    int paren_depth = 0;
    int bracket_depth = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(text[i]);
        if (b == '(') {
            ++paren_depth;
            continue;
        }
        if (b == ')' && paren_depth > 0) {
            --paren_depth;
            continue;
        }
        if (b == '[') {
            ++bracket_depth;
            continue;
        }
        if (b == ']' && bracket_depth > 0) {
            --bracket_depth;
            continue;
        }
        if (paren_depth > 0 || bracket_depth > 0) {
            continue;
        }
        // UTF-8 right single quote U+2019: E2 80 99
        if (b == 0xE2 && i + 2 < text.size() &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x99) {
            i += 2;
            continue;
        }
        // UTF-8 Latin-1 Supplement (C3 80..BF)
        if (b == 0xC3 && i + 1 < text.size()) {
            const unsigned char next = static_cast<unsigned char>(text[i + 1]);
            char mapped = 0;
            if ((next >= 0x80 && next <= 0x85) || (next >= 0xA0 && next <= 0xA5)) {
                mapped = 'a';
            } else if ((next >= 0x88 && next <= 0x8B) || (next >= 0xA8 && next <= 0xAB)) {
                mapped = 'e';
            } else if ((next >= 0x8C && next <= 0x8F) || (next >= 0xAC && next <= 0xAF)) {
                mapped = 'i';
            } else if ((next >= 0x92 && next <= 0x96) || (next >= 0xB2 && next <= 0xB6)) {
                mapped = 'o';
            } else if ((next >= 0x99 && next <= 0x9C) || (next >= 0xB9 && next <= 0xBC)) {
                mapped = 'u';
            } else if (next == 0x91 || next == 0xB1) {
                mapped = 'n';
            } else if (next == 0x87 || next == 0xA7) {
                mapped = 'c';
            } else if (next == 0x9D || next == 0xBD || next == 0xBF) {
                mapped = 'y';
            }
            if (mapped != 0) {
                stripped.push_back(mapped);
                ++i;
                continue;
            }
        }
        if (b == '\'') {
            continue;
        }
        if (std::isalnum(b)) {
            stripped.push_back(static_cast<char>(std::tolower(b)));
        } else {
            if (!stripped.empty() && stripped.back() != ' ') {
                stripped.push_back(' ');
            }
        }
    }
    while (!stripped.empty() && stripped.back() == ' ') {
        stripped.pop_back();
    }
    return stripped;
}

std::vector<std::string> SplitTokens(std::string_view normalized) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < normalized.size()) {
        while (i < normalized.size() && normalized[i] == ' ') {
            ++i;
        }
        if (i >= normalized.size()) {
            break;
        }
        std::size_t end = normalized.find(' ', i);
        if (end == std::string_view::npos) {
            end = normalized.size();
        }
        tokens.emplace_back(normalized.substr(i, end - i));
        i = end;
    }
    return tokens;
}

std::set<std::string> UniqueTokens(std::string_view normalized) {
    const std::vector<std::string> list = SplitTokens(normalized);
    return std::set<std::string>(list.begin(), list.end());
}

void AppendUniqueCheat(std::vector<CheatDbEntry>& target, CheatDbEntry entry) {
    entry.name = Trim(entry.name);
    entry.code = CleanCode(entry.code);
    entry.note = Trim(entry.note);
    if (!CheatProblem(Cheat{entry.name, entry.code, false}).empty()) {
        return;
    }
    if (entry.name.empty()) {
        entry.name = entry.code;
    }
    const bool duplicate = std::any_of(target.begin(), target.end(), [&](const CheatDbEntry& existing) {
        return CleanCode(existing.code) == entry.code;
    });
    if (!duplicate) {
        target.push_back(std::move(entry));
    }
}

void MergeGame(CheatDatabase& db, CheatDbGame incoming) {
    incoming.system = ToLower(Trim(incoming.system));
    incoming.title = Trim(incoming.title);
    incoming.title_id = incoming.title_id.empty() ? std::string() : NormalizeTitleId(incoming.title_id);
    if (incoming.title.empty() || incoming.cheats.empty()) {
        return;
    }
    const std::string norm_title = NormalizeCheatDbTitle(incoming.title);
    for (CheatDbGame& existing : db.games) {
        const bool same_sys = EqualsNoCase(existing.system, incoming.system);
        const bool same_tid = !incoming.title_id.empty() && !existing.title_id.empty() &&
                              existing.title_id == incoming.title_id;
        const bool same_title = !norm_title.empty() && NormalizeCheatDbTitle(existing.title) == norm_title;
        if (same_sys && (same_tid || same_title)) {
            for (const std::string& alias : incoming.aliases) {
                const std::string trimmed = Trim(alias);
                if (!trimmed.empty() &&
                    std::find(existing.aliases.begin(), existing.aliases.end(), trimmed) == existing.aliases.end()) {
                    existing.aliases.push_back(trimmed);
                }
            }
            if (existing.title_id.empty() && !incoming.title_id.empty()) {
                existing.title_id = incoming.title_id;
            }
            for (CheatDbEntry& entry : incoming.cheats) {
                AppendUniqueCheat(existing.cheats, std::move(entry));
            }
            return;
        }
    }
    db.games.push_back(std::move(incoming));
}

std::optional<CheatDbGame> ParseGameObject(const JsonValue& obj, std::string_view default_system) {
    if (obj.kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    CheatDbGame game;
    game.system = ToLower(Trim(obj.String("system")));
    if (game.system.empty() && !default_system.empty()) {
        game.system = ToLower(Trim(default_system));
    }
    game.title = Trim(obj.String("title"));
    const std::string tid = Trim(obj.String("title_id"));
    if (!tid.empty()) {
        game.title_id = NormalizeTitleId(tid);
    }
    if (const JsonValue* aliases = obj.Find("aliases"); aliases && aliases->kind == JsonValue::Kind::Array) {
        for (const JsonValue& alias : aliases->items) {
            if (alias.kind == JsonValue::Kind::String) {
                const std::string clean = Trim(alias.string);
                if (!clean.empty()) {
                    game.aliases.push_back(clean);
                }
            }
        }
    }
    if (const JsonValue* cheats = obj.Find("cheats"); cheats && cheats->kind == JsonValue::Kind::Array) {
        for (const JsonValue& item : cheats->items) {
            if (item.kind != JsonValue::Kind::Object) {
                continue;
            }
            CheatDbEntry entry;
            entry.name = item.String("name");
            entry.code = item.String("code");
            entry.note = item.String("note");
            AppendUniqueCheat(game.cheats, std::move(entry));
        }
    }
    if (game.title.empty() || game.cheats.empty()) {
        return std::nullopt;
    }
    return game;
}

void LoadJsonDatabaseFile(const fs::path& file, std::string_view default_system, CheatDatabase& db) {
    const auto text = ReadTextFile(file);
    if (!text) {
        log::Warn("cheat_db", "Could not read {}", PathToUtf8(file));
        return;
    }
    const auto root = ParseJson(*text);
    if (!root || root->kind != JsonValue::Kind::Object) {
        log::Warn("cheat_db", "Invalid JSON in {}", PathToUtf8(file));
        return;
    }
    if (const JsonValue* ver = root->Find("version"); ver && ver->kind == JsonValue::Kind::Number) {
        db.version = static_cast<int>(ver->number);
    }
    if (const JsonValue* games = root->Find("games"); games && games->kind == JsonValue::Kind::Array) {
        for (const JsonValue& item : games->items) {
            if (auto parsed = ParseGameObject(item, default_system)) {
                MergeGame(db, std::move(*parsed));
            }
        }
        return;
    }
    // Also allow single-game user JSON files.
    if (auto parsed = ParseGameObject(*root, default_system)) {
        MergeGame(db, std::move(*parsed));
    }
}

void LoadUserDbFile(const fs::path& file, std::string_view default_system, CheatDatabase& db) {
    const std::string ext = ToLower(PathToUtf8(file.extension()));
    if (ext == ".json") {
        LoadJsonDatabaseFile(file, default_system, db);
    } else if (ext == ".cht") {
        const auto parsed = ReadChtFile(file);
        if (!parsed) {
            log::Warn("cheat_db", "{}: {}", PathToUtf8(file), parsed.error());
            return;
        }
        CheatDbGame game;
        game.system = ToLower(Trim(default_system));
        game.title = Trim(PathToUtf8(file.stem()));
        for (const Cheat& cheat : parsed.value()) {
            AppendUniqueCheat(game.cheats, CheatDbEntry{cheat.name, cheat.code, {}});
        }
        MergeGame(db, std::move(game));
    }
}

int ScoreCandidateTitle(std::string_view norm_query, const std::set<std::string>& query_tokens,
                        std::string_view candidate) {
    const std::string norm_cand = NormalizeCheatDbTitle(candidate);
    if (norm_cand.empty() || norm_query.empty()) {
        return 0;
    }
    if (norm_cand == norm_query) {
        return 5000;
    }
    const std::set<std::string> cand_tokens = UniqueTokens(norm_cand);
    if (query_tokens.empty() || cand_tokens.empty()) {
        return 0;
    }
    int shared = 0;
    for (const std::string& tok : query_tokens) {
        if (cand_tokens.count(tok) != 0) {
            ++shared;
        }
    }
    if (shared == 0) {
        return 0;
    }
    const std::size_t union_size = query_tokens.size() + cand_tokens.size() - static_cast<std::size_t>(shared);
    const double jaccard = static_cast<double>(shared) / static_cast<double>(union_size);
    const double cont_cand = static_cast<double>(shared) / static_cast<double>(cand_tokens.size());
    const double cont_query = static_cast<double>(shared) / static_cast<double>(query_tokens.size());
    if (jaccard >= 0.55 || (shared >= 2 && (cont_cand >= 0.80 || cont_query >= 0.80))) {
        return static_cast<int>(jaccard * 1000.0 + cont_cand * 500.0 + cont_query * 300.0);
    }
    return 0;
}

} // namespace

CheatDatabase LoadCheatDatabase(const fs::path& assets_dir, const fs::path& data_dir) {
    CheatDatabase db;
    if (!assets_dir.empty()) {
        const fs::path bundled = assets_dir / "cheats" / "database.json";
        if (IsRegularFile(bundled)) {
            LoadJsonDatabaseFile(bundled, {}, db);
        }
    }
    if (!data_dir.empty()) {
        const fs::path user_dir = data_dir / "cheats" / "db";
        if (IsDirectory(user_dir)) {
            std::vector<fs::path> entries = ListDirectory(user_dir);
            std::sort(entries.begin(), entries.end());
            for (const fs::path& entry : entries) {
                if (IsRegularFile(entry)) {
                    LoadUserDbFile(entry, {}, db);
                } else if (IsDirectory(entry)) {
                    const std::string sys = PathToUtf8(entry.filename());
                    std::vector<fs::path> sub = ListDirectory(entry);
                    std::sort(sub.begin(), sub.end());
                    for (const fs::path& file : sub) {
                        if (IsRegularFile(file)) {
                            LoadUserDbFile(file, sys, db);
                        }
                    }
                }
            }
        }
    }
    return db;
}

std::string NormalizeCheatDbTitle(std::string_view title) {
    return CleanTitleText(title);
}

std::vector<CheatDbGame> MatchCheatDbGames(const CheatDatabase& db, std::string_view system,
                                           std::string_view game_name, std::string_view title_id) {
    const std::string norm_tid = title_id.empty() ? std::string() : NormalizeTitleId(title_id);
    const std::string norm_query = NormalizeCheatDbTitle(game_name);
    const std::set<std::string> query_tokens = UniqueTokens(norm_query);

    struct Scored {
        int score = 0;
        const CheatDbGame* game = nullptr;
    };
    std::vector<Scored> scored;
    for (const CheatDbGame& game : db.games) {
        if (!SystemsCompatible(system, game.system)) {
            continue;
        }
        int score = 0;
        if (!norm_tid.empty() && !game.title_id.empty() && NormalizeTitleId(game.title_id) == norm_tid) {
            score += 10000;
        }
        int title_score = ScoreCandidateTitle(norm_query, query_tokens, game.title);
        for (const std::string& alias : game.aliases) {
            title_score = std::max(title_score, ScoreCandidateTitle(norm_query, query_tokens, alias));
        }
        score += title_score;
        if (score == 0) {
            continue;
        }
        if (!system.empty() && EqualsNoCase(system, game.system)) {
            score += 10;
        }
        scored.push_back({score, &game});
    }

    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        if (a.game->cheats.size() != b.game->cheats.size()) {
            return a.game->cheats.size() > b.game->cheats.size();
        }
        return ToLower(a.game->title) < ToLower(b.game->title);
    });

    std::vector<CheatDbGame> out;
    out.reserve(scored.size());
    for (const Scored& item : scored) {
        out.push_back(*item.game);
    }
    return out;
}

std::vector<CheatDbGame> SearchCheatDbGames(const CheatDatabase& db, std::string_view system_filter,
                                            std::string_view query) {
    const std::string sys = ToLower(Trim(system_filter));
    const bool all_systems = sys.empty() || sys == "all";
    const std::string q_lower = ToLower(Trim(query));
    const std::string q_norm = NormalizeCheatDbTitle(query);
    const std::vector<std::string> words = SplitTokens(q_lower);

    std::vector<CheatDbGame> out;
    for (const CheatDbGame& game : db.games) {
        if (!all_systems && !EqualsNoCase(game.system, sys)) {
            continue;
        }
        if (!q_lower.empty()) {
            std::string hay = ToLower(game.title) + " " + ToLower(game.system) + " " + ToLower(game.title_id);
            for (const std::string& alias : game.aliases) {
                hay += " " + ToLower(alias);
            }
            for (const CheatDbEntry& entry : game.cheats) {
                hay += " " + ToLower(entry.name) + " " + ToLower(entry.note);
            }
            bool matched = hay.find(q_lower) != std::string::npos;
            if (!matched && !q_norm.empty()) {
                if (NormalizeCheatDbTitle(game.title).find(q_norm) != std::string::npos) {
                    matched = true;
                } else {
                    for (const std::string& alias : game.aliases) {
                        if (NormalizeCheatDbTitle(alias).find(q_norm) != std::string::npos) {
                            matched = true;
                            break;
                        }
                    }
                }
            }
            if (!matched && !words.empty()) {
                matched = std::all_of(words.begin(), words.end(), [&](const std::string& word) {
                    return hay.find(word) != std::string::npos;
                });
            }
            if (!matched) {
                continue;
            }
        }
        out.push_back(game);
    }
    std::sort(out.begin(), out.end(), [](const CheatDbGame& a, const CheatDbGame& b) {
        const std::string la = ToLower(a.title);
        const std::string lb = ToLower(b.title);
        if (la != lb) {
            return la < lb;
        }
        return a.system < b.system;
    });
    return out;
}

} // namespace den::player
