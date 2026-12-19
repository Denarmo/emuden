// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The cheats of the running game (den/app/cheats.h). One page in two forms: rows for the pad
// on the main stage (Confirm turns a cheat on or off, Option edits it), and on the second
// screen the same rows with buttons for the finger. A cheat opens its own view: name, code,
// on or off, delete. Changes reach the game at once (Session::SetCheats).

#include <algorithm>
#include <format>
#include <optional>
#include <set>

#include "den/app/app.h"
#include "den/app/cheats.h"
#include "den/app/frame.h"
#include "den/app/games.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/second_screen.h"
#include "den/base/files.h"
#include "den/platform/pal.h"
#include "den/player/cheat_db.h"
#include "den/player/cheats.h"
#include "den/plugins/title_mods.h"

namespace den::app {

namespace {

constexpr float ROW_HEIGHT = 64;
constexpr float BUTTON_HEIGHT = 56;
constexpr int NAME_LENGTH = 64;
constexpr int CODE_LENGTH = 512;

// Grows when an import changes the cheats behind a page's back (it finishes on another page).
int g_revision = 0;

bool Playing(const player::Snapshot& snapshot) {
    return snapshot.state == player::State::Running || snapshot.state == player::State::Paused;
}

// The new list for the game; a refusal (hardcore, playing together, an empty code) is told.
bool Commit(ui::Stage& stage, std::vector<player::Cheat> cheats) {
    const Status set = Svc().player->SetCheats(std::move(cheats));
    if (!set) {
        stage.Toast(set.error.empty() ? "The cheats could not be changed" : set.error, 5.0f);
    }
    ++g_revision;
    return set.ok;
}

void OpenCheatsDatabase(ui::Stage& stage, const std::string& mode, const std::string& game_id,
                        const std::string& system, const std::string& name, const std::string& title_id) {
    const std::string route =
        stage.HasRoute("cheats.database") ? "cheats.database" : "companion.cheats.database";
    stage.Push(route, {{"mode", mode},
                       {"game_id", game_id},
                       {"system", system},
                       {"name", name},
                       {"title_id", title_id}});
}

std::string DbSystemLabel(const std::string& sys) {
    const std::string short_name = SystemShortName(sys);
    if (!short_name.empty() && short_name != sys) {
        return short_name;
    }
    struct Named {
        const char* id;
        const char* label;
    };
    static constexpr Named FALLBACKS[] = {
        {"switch2", "Switch 2"}, {"switch", "Switch"},   {"gba", "GBA"},
        {"gbc", "GBC"},          {"gb", "GB"},           {"nds", "NDS"},
        {"n64", "N64"},          {"snes", "SNES"},       {"nes", "NES"},
        {"psx", "PS1"},          {"ps2", "PS2"},         {"psp", "PSP"},
        {"genesis", "Genesis"},  {"gamecube", "GameCube"},
    };
    for (const Named& item : FALLBACKS) {
        if (sys == item.id) {
            return item.label;
        }
    }
    return sys;
}

Result<std::vector<player::Cheat>> ReadCheatImportFile(const std::filesystem::path& file) {
    if (EqualsNoCase(PathToUtf8(file.extension()), ".txt")) {
        const auto text = ReadTextFile(file);
        if (!text) {
            return Status::Fail("The file could not be read.");
        }
        const auto parsed = plugins::ParseAtmosphereCheats(*text);
        if (!parsed) {
            return parsed.status();
        }
        std::vector<player::Cheat> out;
        out.reserve(parsed.value().size());
        for (const plugins::AtmosphereCheat& item : parsed.value()) {
            out.push_back(player::Cheat{item.name, item.code, item.enabled});
        }
        return out;
    }
    auto cht = player::ReadChtFile(file);
    if (cht) {
        return cht;
    }
    // Fall back to Atmosphere text format if the file had another extension.
    if (const auto text = ReadTextFile(file)) {
        if (const auto parsed = plugins::ParseAtmosphereCheats(*text); parsed.ok()) {
            std::vector<player::Cheat> out;
            out.reserve(parsed.value().size());
            for (const plugins::AtmosphereCheat& item : parsed.value()) {
                out.push_back(player::Cheat{item.name, item.code, item.enabled});
            }
            return out;
        }
    }
    return cht;
}

void ImportCht(ui::Stage& stage) {
    PickOptions options;
    options.title = "Choose a .cht or .txt cheat file";
    options.files = true;
    options.extensions = {"cht", "txt"};
    if (const auto game = Svc().library->Find(Svc().player->GetSnapshot().game_id)) {
        options.start = PathToUtf8(PathFromUtf8(game->path).parent_path());
    }
    Pick(std::move(options), [&stage](const std::string& path) {
        auto imported = ReadCheatImportFile(PathFromUtf8(path));
        if (!imported) {
            stage.Toast(imported.error(), 5.0f);
            return;
        }
        std::vector<player::Cheat> cheats = Svc().player->Cheats();
        const int added = player::MergeCheats(cheats, imported.value());
        if (added == 0) {
            stage.Toast("This game has those cheats already");
        } else if (Commit(stage, std::move(cheats))) {
            stage.Toast(added == 1 ? std::string("1 cheat added") : std::format("{} cheats added", added));
        }
    });
}

// TOUCH: the second screen's form, which, like its other pages, has no hint bar and no
// selection unless the pad was handed over to it.
template <bool TOUCH>
class CheatsPage final : public ui::Page {
public:
    bool Immersive() const override {
        return TOUCH;
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        if constexpr (TOUCH) {
            if (!CompanionPad()) {
                SetFocus(nullptr, false);
            }
        }
        ui::Page::Draw(ctx, area);
    }

    void Build() override {
        Services& svc = Svc();
        const player::Snapshot snapshot = svc.player->GetSnapshot();
        cheats_ = svc.player->Cheats();
        revision_ = g_revision;
        if (editing_ >= static_cast<int>(cheats_.size())) {
            editing_ = -1;
        }
        const auto game = svc.library->Find(snapshot.game_id);
        game_id_ = game ? game->id : snapshot.game_id;
        system_ = game ? game->system : std::string();
        game_name_ = game ? game->name : std::string();
        title_id_ = (system_ == "switch2" || system_ == "switch")
                        ? plugins::ExtractTitleIdHex(game_id_)
                        : std::string();
        const std::string title = editing_ >= 0 ? cheats_[static_cast<std::size_t>(editing_)].name : "Cheats";

        ui::Node* content = &Root();
        if constexpr (TOUCH) {
            content->axis = ui::Axis::Column;
            content->gap = 12;
            content->SetPadding(24, 16);
            ui::Node* bar = content->Add(ui::MakeBox(ui::Axis::Row, 12));
            bar->align = ui::Align::Center;
            Button(*bar, "cheats.back", "Back", [this] { Back(); });
            bar->Emplace<ui::Label>(title, svc.theme->text_heading, gfx::FONT_BOLD)->grow = 1;
            if (editing_ < 0) {
                Button(*bar, "cheats.add", "Add", [this] { Add(); });
                Button(*bar, "cheats.import", "Import .cht", [this] { ImportCht(GetStage()); });
                Button(*bar, "cheats.database", "Database", [this] { OpenDatabase(); });
            }
        } else {
            content = BuildPlainFrame(*this, title);
        }
        if (game) {
            content->Emplace<ui::Label>(game->name)->tone = ui::Tone::Dim;
        }
        if (!snapshot.cheats_off.empty()) {
            content->Emplace<ui::Label>(snapshot.cheats_off, svc.theme->text_small, gfx::FONT_BOLD);
        }
        ui::Node* list = content->Add(ui::MakeList(TOUCH ? 10 : 6));
        list->id = "cheats.list";
        list->grow = 1;
        if (editing_ >= 0) {
            BuildEdit(list, static_cast<std::size_t>(editing_));
        } else {
            BuildList(list);
        }
    }

    void Update(ui::Context&) override {
        if (!Playing(Svc().player->GetSnapshot())) {
            GetStage().Pop(); // the game ended
        } else if (revision_ != g_revision) {
            Rebuild();
        }
        // Back from a cheat's view: to its row, once the list is built.
        if (!refocus_.empty()) {
            if (ui::Node* row = Root().FindById(refocus_)) {
                SetFocus(row);
                refocus_.clear();
            } else if (++refocus_tries_ > 2) {
                refocus_.clear();
            }
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Back && editing_ >= 0) {
            Back();
            return true;
        }
        const ui::Node* focus = Focus();
        if (nav == input::Nav::Option && editing_ < 0 && focus && focus->id.starts_with("cheats.item.")) {
            Edit(std::stoi(focus->id.substr(12)));
            return true;
        }
        return false;
    }

    std::vector<ui::Hint> Hints() const override {
        if constexpr (TOUCH) {
            return {};
        }
        if (editing_ >= 0) {
            return {{input::Nav::Confirm, "Select"}, {input::Nav::Back, "Back"}};
        }
        return {{input::Nav::Confirm, "On / off"}, {input::Nav::Option, "Edit"}, {input::Nav::Back, "Back"}};
    }

private:
    void Button(ui::Node& parent, const char* id, const std::string& text, std::function<void()> fn) {
        auto* button = parent.Emplace<ui::Button>(text, std::move(fn));
        button->id = id;
        button->height = BUTTON_HEIGHT;
        button->SetPadding(20, 0);
    }

    void BuildList(ui::Node* list) {
        std::vector<ui::RowSpec> rows;
        if constexpr (!TOUCH) {
            rows.push_back(ActionRow("cheats.add", "Add a cheat", [this] { Add(); }));
            rows.push_back(ActionRow("cheats.import", "Import a .cht file", [this] { ImportCht(GetStage()); }));
            rows.push_back(ActionRow("cheats.database", "Browse cheats database", [this] { OpenDatabase(); }));
        } else {
            rows.push_back(ActionRow("cheats.database.row", "Browse cheats database", [this] { OpenDatabase(); }));
        }
        if (cheats_.empty()) {
            rows.push_back(ValueRow("cheats.none", "No cheats for this game yet", [] { return std::string(); }));
        }
        AddRows(list, std::move(rows), ROW_HEIGHT);
        for (std::size_t i = 0; i < cheats_.size(); ++i) {
            const int index = static_cast<int>(i);
            ui::RowSpec row = ToggleRow(
                std::format("cheats.item.{}", i), cheats_[i].name,
                [this, i] { return i < cheats_.size() && cheats_[i].enabled; },
                [this, i](bool on) {
                    if (i < cheats_.size()) {
                        std::vector<player::Cheat> next = cheats_;
                        next[i].enabled = on;
                        Commit(GetStage(), std::move(next));
                    }
                });
            if (cheats_[i].name != cheats_[i].code) {
                row.description = cheats_[i].code;
            }
            if constexpr (!TOUCH) {
                AddRows(list, {std::move(row)}, ROW_HEIGHT);
                list->Children().back()->on_hold = [this, index] { Edit(index); }; // the mouse
                continue;
            }
            ui::Node* line = list->Add(ui::MakeBox(ui::Axis::Row, 10));
            line->align = ui::Align::Center;
            ui::Node* holder = line->Add(ui::MakeBox(ui::Axis::Column));
            holder->grow = 1;
            AddRows(holder, {std::move(row)}, ROW_HEIGHT);
            Button(*line, "", "Edit", [this, index] { Edit(index); });
            line->Children().back()->id = std::format("cheats.edit.{}", i);
        }
    }

    void BuildEdit(ui::Node* list, std::size_t i) {
        std::vector<ui::RowSpec> rows;
        rows.push_back(ToggleRow(
            "cheat.on", "On", [this, i] { return i < cheats_.size() && cheats_[i].enabled; },
            [this, i](bool on) { Change(i, [on](player::Cheat& cheat) { cheat.enabled = on; }); }));
        rows.push_back(ValueRow("cheat.name", "Name", [this, i] { return i < cheats_.size() ? cheats_[i].name : ""; },
                                [this, i] { AskName(i); }));
        rows.push_back(ValueRow("cheat.code", "Code", [this, i] { return i < cheats_.size() ? cheats_[i].code : ""; },
                                [this, i] { AskCode(i); }));
        rows.push_back(ActionRow("cheat.delete", "Delete", [this, i] {
            GetStage().Confirm("Delete this cheat?", cheats_[i].name, "Delete", [this, i] {
                std::vector<player::Cheat> next = cheats_;
                if (i < next.size()) {
                    next.erase(next.begin() + static_cast<std::ptrdiff_t>(i));
                    if (Commit(GetStage(), std::move(next))) {
                        Back();
                    }
                }
            });
        }));
        AddRows(list, std::move(rows), ROW_HEIGHT);
    }

    void Change(std::size_t i, const std::function<void(player::Cheat&)>& change) {
        if (i < cheats_.size()) {
            std::vector<player::Cheat> next = cheats_;
            change(next[i]);
            Commit(GetStage(), std::move(next));
        }
    }

    void AskName(std::size_t i) {
        ui::TextRequest request;
        request.title = "Name of the cheat";
        request.text = cheats_[i].name;
        request.max_length = NAME_LENGTH;
        GetStage().AskText(std::move(request), [this, i](const std::string& name) {
            Change(i, [name](player::Cheat& cheat) { cheat.name = name; });
        });
    }

    void AskCode(std::size_t i) {
        GetStage().AskText(CodeRequest(cheats_[i].code), [this, i](const std::string& code) {
            Change(i, [code](player::Cheat& cheat) { cheat.code = code; });
        });
    }

    static ui::TextRequest CodeRequest(std::string text) {
        ui::TextRequest request;
        request.title = "Code (several joined with +)";
        request.text = std::move(text);
        request.placeholder = "Game Genie, Action Replay, GameShark or raw";
        request.max_length = CODE_LENGTH;
        return request;
    }

    // A name, then the code; the new cheat is on.
    void Add() {
        ui::TextRequest request;
        request.title = "Name of the new cheat";
        request.placeholder = "Infinite lives";
        request.max_length = NAME_LENGTH;
        request.allow_empty = true;
        GetStage().AskText(std::move(request), [this](const std::string& name) {
            GetStage().AskText(CodeRequest({}), [this, name](const std::string& code) {
                const player::Cheat cheat{name, code, true};
                if (const std::string problem = player::CheatProblem(cheat); !problem.empty()) {
                    GetStage().Toast(problem);
                    return;
                }
                std::vector<player::Cheat> next = cheats_;
                next.push_back(cheat);
                Commit(GetStage(), std::move(next));
            });
        });
    }

    void Edit(int index) {
        editing_ = index;
        Rebuild(false);
    }

    void Back() {
        if (editing_ < 0) {
            GetStage().Pop();
            return;
        }
        refocus_ = std::format("cheats.item.{}", editing_);
        refocus_tries_ = 0;
        editing_ = -1;
        Rebuild(false);
    }

    void OpenDatabase() {
        OpenCheatsDatabase(GetStage(), "live", game_id_, system_, game_name_, title_id_);
    }

    int editing_ = -1; // the cheat whose own view is shown
    int revision_ = 0;
    std::string game_id_, system_, game_name_, title_id_;
    std::string refocus_;
    int refocus_tries_ = 0;
    std::vector<player::Cheat> cheats_;
};

// Pre-launch per-game cheats manager opened from a game's X-button options menu (DetailsScreen).
// Reads/writes the game's canonical cheats file (RetroArch .cht + Switch Atmosphere .txt imports)
// before launching the game. Route "game.cheats", param id.
class GameCheatsPage final : public ui::Page {
public:
    void Build() override {
        Services& svc = Svc();
        game_id_ = Param("id");
        const auto game = svc.library->Find(game_id_);
        if (!game) {
            ui::Node* content = BuildPlainFrame(*this, "Cheats");
            content->Emplace<ui::Label>("That game is not in your library any more.")->tone = ui::Tone::Dim;
            return;
        }
        system_ = game->system;
        rom_path_ = PathFromUtf8(game->path);
        cheat_file_ = player::CheatFile(svc.data_dir, game->system, game->id);
        cheats_ = player::LoadGameCheats(cheat_file_, rom_path_);
        revision_ = g_revision;
        if (editing_ >= static_cast<int>(cheats_.size())) {
            editing_ = -1;
        }
        const std::string title =
            editing_ >= 0 ? cheats_[static_cast<std::size_t>(editing_)].name : "Cheats";
        ui::Node* content = BuildPlainFrame(*this, title);
        content->Emplace<ui::Label>(game->name)->tone = ui::Tone::Dim;
        ui::Node* list = content->Add(ui::MakeList(6));
        list->id = "game_cheats.list";
        list->grow = 1;
        if (editing_ >= 0) {
            BuildEdit(list, static_cast<std::size_t>(editing_));
        } else {
            BuildList(list, *game);
        }
    }

    void Update(ui::Context&) override {
        if (revision_ != g_revision) {
            Rebuild();
        }
        if (!refocus_.empty()) {
            if (ui::Node* row = Root().FindById(refocus_)) {
                SetFocus(row);
                refocus_.clear();
            } else if (++refocus_tries_ > 2) {
                refocus_.clear();
            }
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Back && editing_ >= 0) {
            Back();
            return true;
        }
        const ui::Node* focus = Focus();
        if (nav == input::Nav::Option && editing_ < 0 && focus && focus->id.starts_with("game_cheats.item.")) {
            Edit(std::stoi(focus->id.substr(17)));
            return true;
        }
        return false;
    }

    std::vector<ui::Hint> Hints() const override {
        if (editing_ >= 0) {
            return {{input::Nav::Confirm, "Select"}, {input::Nav::Back, "Back"}};
        }
        return {{input::Nav::Confirm, "On / off"}, {input::Nav::Option, "Edit"}, {input::Nav::Back, "Back"}};
    }

private:
    bool Save(std::vector<player::Cheat> next) {
        if (const Status tidy = player::TidyCheats(next); !tidy) {
            GetStage().Toast(tidy.error, 5.0f);
            return false;
        }
        if (const Status written = player::WriteCheats(cheat_file_, next); !written) {
            GetStage().Toast(written.error.empty() ? "The cheats could not be saved." : written.error, 5.0f);
            return false;
        }
        ++g_revision;
        return true;
    }

    void ImportFile() {
        PickOptions options;
        options.title = "Choose a .cht or .txt cheat file";
        options.files = true;
        options.extensions = {"cht", "txt"};
        if (!rom_path_.empty()) {
            options.start = PathToUtf8(rom_path_.parent_path());
        }
        const std::filesystem::path target_file = cheat_file_;
        const std::filesystem::path rom_path = rom_path_;
        ui::Stage& stage = GetStage();
        Pick(std::move(options), [&stage, target_file, rom_path](const std::string& path) {
            auto imported = ReadCheatImportFile(PathFromUtf8(path));
            if (!imported) {
                stage.Toast(imported.error(), 5.0f);
                return;
            }
            std::vector<player::Cheat> cheats = player::LoadGameCheats(target_file, rom_path);
            const int added = player::MergeCheats(cheats, imported.value());
            if (added == 0) {
                stage.Toast("This game has those cheats already");
                return;
            }
            if (const Status tidy = player::TidyCheats(cheats); !tidy) {
                stage.Toast(tidy.error, 5.0f);
                return;
            }
            if (const Status written = player::WriteCheats(target_file, cheats); !written) {
                stage.Toast(written.error, 5.0f);
                return;
            }
            ++g_revision;
            stage.Toast(added == 1 ? std::string("1 cheat added") : std::format("{} cheats added", added));
        });
    }

    void ScanInstalledMods(const library::Entry& game) {
        const std::string tid = plugins::ExtractTitleIdHex(game.id);
        if (tid.empty()) {
            GetStage().Toast("No Switch title ID found for this game.");
            return;
        }
        const std::vector<plugins::AtmosphereCheat> found =
            plugins::ScanModCheats(Svc().data_dir, game.system, tid);
        if (found.empty()) {
            GetStage().Toast("No cheat files found in this game's installed mods.");
            return;
        }
        std::vector<player::Cheat> imported;
        imported.reserve(found.size());
        for (const plugins::AtmosphereCheat& item : found) {
            imported.push_back(player::Cheat{item.name, item.code, item.enabled});
        }
        std::vector<player::Cheat> next = cheats_;
        const int added = player::MergeCheats(next, imported);
        if (added == 0) {
            GetStage().Toast("All cheats from installed mods are already added.");
        } else if (Save(std::move(next))) {
            GetStage().Toast(added == 1 ? std::string("1 cheat imported from mods")
                                        : std::format("{} cheats imported from mods", added));
        }
    }

    void BuildList(ui::Node* list, const library::Entry& game) {
        std::vector<ui::RowSpec> rows;
        rows.push_back(ActionRow("game_cheats.add", "Add a cheat", [this] { Add(); }));
        rows.push_back(ActionRow("game_cheats.import", "Import a .cht or .txt cheat file", [this] { ImportFile(); }));
        rows.push_back(ActionRow("game_cheats.database", "Browse cheats database", [this, game] {
            const std::string tid = (game.system == "switch2" || game.system == "switch")
                                        ? plugins::ExtractTitleIdHex(game.id)
                                        : std::string();
            OpenCheatsDatabase(GetStage(), "game", game.id, game.system, game.name, tid);
        }));
        if (game.system == "switch2" || game.system == "switch") {
            rows.push_back(ActionRow("game_cheats.scan_mods", "Import cheats from installed mods",
                                     [this, game] { ScanInstalledMods(game); }));
        }
        if (cheats_.empty()) {
            rows.push_back(ValueRow("game_cheats.none", "No cheats for this game yet", [] { return std::string(); }));
        }
        AddRows(list, std::move(rows), ROW_HEIGHT);
        for (std::size_t i = 0; i < cheats_.size(); ++i) {
            const int index = static_cast<int>(i);
            ui::RowSpec row = ToggleRow(
                std::format("game_cheats.item.{}", i), cheats_[i].name,
                [this, i] { return i < cheats_.size() && cheats_[i].enabled; },
                [this, i](bool on) {
                    if (i < cheats_.size()) {
                        std::vector<player::Cheat> next = cheats_;
                        next[i].enabled = on;
                        Save(std::move(next));
                    }
                });
            if (cheats_[i].name != cheats_[i].code) {
                row.description = cheats_[i].code;
            }
            AddRows(list, {std::move(row)}, ROW_HEIGHT);
            list->Children().back()->on_hold = [this, index] { Edit(index); };
        }
    }

    void BuildEdit(ui::Node* list, std::size_t i) {
        std::vector<ui::RowSpec> rows;
        rows.push_back(ToggleRow(
            "game_cheat.on", "On", [this, i] { return i < cheats_.size() && cheats_[i].enabled; },
            [this, i](bool on) { Change(i, [on](player::Cheat& cheat) { cheat.enabled = on; }); }));
        rows.push_back(ValueRow("game_cheat.name", "Name",
                                [this, i] { return i < cheats_.size() ? cheats_[i].name : ""; },
                                [this, i] { AskName(i); }));
        rows.push_back(ValueRow("game_cheat.code", "Code",
                                [this, i] { return i < cheats_.size() ? cheats_[i].code : ""; },
                                [this, i] { AskCode(i); }));
        rows.push_back(ActionRow("game_cheat.delete", "Delete", [this, i] {
            GetStage().Confirm("Delete this cheat?", cheats_[i].name, "Delete", [this, i] {
                std::vector<player::Cheat> next = cheats_;
                if (i < next.size()) {
                    next.erase(next.begin() + static_cast<std::ptrdiff_t>(i));
                    if (Save(std::move(next))) {
                        Back();
                    }
                }
            });
        }));
        AddRows(list, std::move(rows), ROW_HEIGHT);
    }

    void Change(std::size_t i, const std::function<void(player::Cheat&)>& change) {
        if (i < cheats_.size()) {
            std::vector<player::Cheat> next = cheats_;
            change(next[i]);
            Save(std::move(next));
        }
    }

    void AskName(std::size_t i) {
        ui::TextRequest request;
        request.title = "Name of the cheat";
        request.text = cheats_[i].name;
        request.max_length = NAME_LENGTH;
        GetStage().AskText(std::move(request), [this, i](const std::string& name) {
            Change(i, [name](player::Cheat& cheat) { cheat.name = name; });
        });
    }

    void AskCode(std::size_t i) {
        GetStage().AskText(CodeRequest(cheats_[i].code), [this, i](const std::string& code) {
            Change(i, [code](player::Cheat& cheat) { cheat.code = code; });
        });
    }

    static ui::TextRequest CodeRequest(std::string text) {
        ui::TextRequest request;
        request.title = "Code (several joined with +)";
        request.text = std::move(text);
        request.placeholder = "Atmosphere hex, Game Genie, Action Replay, GameShark or raw";
        request.max_length = CODE_LENGTH;
        return request;
    }

    void Add() {
        ui::TextRequest request;
        request.title = "Name of the new cheat";
        request.placeholder = "Infinite lives";
        request.max_length = NAME_LENGTH;
        request.allow_empty = true;
        GetStage().AskText(std::move(request), [this](const std::string& name) {
            GetStage().AskText(CodeRequest({}), [this, name](const std::string& code) {
                const player::Cheat cheat{name, code, true};
                if (const std::string problem = player::CheatProblem(cheat); !problem.empty()) {
                    GetStage().Toast(problem);
                    return;
                }
                std::vector<player::Cheat> next = cheats_;
                next.push_back(cheat);
                Save(std::move(next));
            });
        });
    }

    void Edit(int index) {
        editing_ = index;
        Rebuild(false);
    }

    void Back() {
        if (editing_ < 0) {
            GetStage().Pop();
            return;
        }
        refocus_ = std::format("game_cheats.item.{}", editing_);
        refocus_tries_ = 0;
        editing_ = -1;
        Rebuild(false);
    }

    std::string game_id_, system_;
    std::filesystem::path rom_path_, cheat_file_;
    int editing_ = -1;
    int revision_ = 0;
    std::string refocus_;
    int refocus_tries_ = 0;
    std::vector<player::Cheat> cheats_;
};

// Offline cheats database browser. Supports both "live" (in-game pause/companion) and "game"
// (pre-launch X-button options) modes. Route "cheats.database" on main stage and
// "companion.cheats.database" on the companion second screen stage.
template <bool TOUCH>
class CheatsDatabaseScreen final : public ui::Page {
public:
    bool Immersive() const override {
        return TOUCH;
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        if constexpr (TOUCH) {
            if (!CompanionPad()) {
                SetFocus(nullptr, false);
            }
        }
        ui::Page::Draw(ctx, area);
    }

    void Build() override {
        Services& svc = Svc();
        if (!loaded_) {
            mode_ = Param("mode");
            game_id_ = Param("game_id");
            system_ = Param("system");
            game_name_ = Param("name");
            title_id_ = Param("title_id");
            if (mode_ != "live" && !game_id_.empty()) {
                if (const auto game = svc.library->Find(game_id_)) {
                    rom_path_ = PathFromUtf8(game->path);
                    if (system_.empty()) {
                        system_ = game->system;
                    }
                    if (game_name_.empty()) {
                        game_name_ = game->name;
                    }
                }
                if (!system_.empty()) {
                    cheat_file_ = player::CheatFile(svc.data_dir, system_, game_id_);
                }
            }
            if (title_id_.empty() && (system_ == "switch2" || system_ == "switch") && !game_id_.empty()) {
                title_id_ = plugins::ExtractTitleIdHex(game_id_);
            }
            db_ = player::LoadCheatDatabase(pal::AssetsDir(), svc.data_dir);
            BuildSystemChipsList();
            loaded_ = true;
        }
        revision_ = g_revision;
        current_cheats_ = CurrentCheats();

        const std::string title = selected_game_ ? selected_game_->title : "Cheats database";
        ui::Node* content = &Root();
        if constexpr (TOUCH) {
            content->axis = ui::Axis::Column;
            content->gap = 12;
            content->SetPadding(24, 16);
            ui::Node* bar = content->Add(ui::MakeBox(ui::Axis::Row, 12));
            bar->align = ui::Align::Center;
            Button(*bar, "cheats_db.back", "Back", [this] { Back(); });
            bar->Emplace<ui::Label>(title, svc.theme->text_heading, gfx::FONT_BOLD)->grow = 1;
            if (!selected_game_) {
                Button(*bar, "cheats_db.search",
                       query_.empty() ? "Search" : std::format("Search: {}", query_), [this] { AskSearch(); });
                if (!query_.empty()) {
                    Button(*bar, "cheats_db.clear", "Clear", [this] { ClearSearch(); });
                }
            }
        } else {
            content = BuildLevelFrame(*this, title);
        }

        if (selected_game_) {
            const std::string subtitle =
                selected_game_->title_id.empty()
                    ? DbSystemLabel(selected_game_->system)
                    : std::format("{} · {}", DbSystemLabel(selected_game_->system), selected_game_->title_id);
            content->Emplace<ui::Label>(subtitle)->tone = ui::Tone::Dim;
            BuildGameDetail(content);
        } else {
            if (!game_name_.empty()) {
                content->Emplace<ui::Label>(game_name_)->tone = ui::Tone::Dim;
            }
            BuildDatabaseList(content);
        }
    }

    void Update(ui::Context&) override {
        if (mode_ == "live" && !Playing(Svc().player->GetSnapshot())) {
            GetStage().Pop();
            return;
        }
        if (revision_ != g_revision) {
            Rebuild();
            return;
        }
        if (!refocus_.empty()) {
            if (ui::Node* row = Root().FindById(refocus_)) {
                SetFocus(row);
                refocus_.clear();
            } else if (++refocus_tries_ > 2) {
                refocus_.clear();
            }
        }
    }

    bool OnNav(input::Nav nav) override {
        if (nav == input::Nav::Back && selected_game_) {
            Back();
            return true;
        }
        return false;
    }

    std::vector<ui::Hint> Hints() const override {
        if constexpr (TOUCH) {
            return {};
        }
        return {{input::Nav::Confirm, selected_game_ ? "Add cheat" : "Select"},
                {input::Nav::Back, "Back"}};
    }

private:
    void Button(ui::Node& parent, const char* id, const std::string& text, std::function<void()> fn) {
        auto* button = parent.Emplace<ui::Button>(text, std::move(fn));
        button->id = id;
        button->height = BUTTON_HEIGHT;
        button->SetPadding(20, 0);
    }

    void BuildSystemChipsList() {
        std::set<std::string> present;
        for (const player::CheatDbGame& game : db_.games) {
            if (!game.system.empty()) {
                present.insert(game.system);
            }
        }
        systems_.clear();
        if (!system_.empty() && present.count(system_) != 0) {
            systems_.push_back(system_);
            present.erase(system_);
        }
        std::vector<std::string> rest(present.begin(), present.end());
        std::sort(rest.begin(), rest.end(), [](const std::string& a, const std::string& b) {
            return DbSystemLabel(a) < DbSystemLabel(b);
        });
        systems_.insert(systems_.end(), rest.begin(), rest.end());
    }

    std::vector<player::Cheat> CurrentCheats() const {
        if (mode_ == "live") {
            return Svc().player->Cheats();
        }
        if (cheat_file_.empty()) {
            return {};
        }
        return player::LoadGameCheats(cheat_file_, rom_path_);
    }

    bool SaveCheatsList(std::vector<player::Cheat> next) {
        if (mode_ == "live") {
            return Commit(GetStage(), std::move(next));
        }
        if (cheat_file_.empty()) {
            GetStage().Toast("No game cheat file for this entry", 5.0f);
            return false;
        }
        if (const Status tidy = player::TidyCheats(next); !tidy) {
            GetStage().Toast(tidy.error, 5.0f);
            return false;
        }
        if (const Status written = player::WriteCheats(cheat_file_, next); !written) {
            GetStage().Toast(written.error.empty() ? "The cheats could not be saved." : written.error, 5.0f);
            return false;
        }
        ++g_revision;
        return true;
    }

    void AskSearch() {
        ui::TextRequest request;
        request.title = "Search cheats database";
        request.text = query_;
        request.placeholder = "Game title, console, or cheat name";
        request.max_length = NAME_LENGTH;
        request.allow_empty = true;
        GetStage().AskText(std::move(request), [this](const std::string& text) {
            const std::string trimmed = Trim(text);
            if (trimmed != query_) {
                query_ = trimmed;
                Rebuild(false);
            }
        });
    }

    void ClearSearch() {
        if (!query_.empty()) {
            query_.clear();
            Rebuild(false);
        }
    }

    void SetSystemFilter(const std::string& sys) {
        if (sys != system_filter_) {
            system_filter_ = sys;
            Rebuild(false);
        }
    }

    void AddChip(ui::Node* chips, const std::string& sys, const std::string& text) {
        auto* chip = chips->Emplace<ui::Button>(text, [this, sys] { SetSystemFilter(sys); });
        chip->id = sys.empty() ? std::string("cheats_db.chip.all") : ("cheats_db.chip." + sys);
        chip->height = 40;
        chip->SetPadding(16, 0);
        chip->selected = sys == system_filter_;
    }

    void BuildDatabaseList(ui::Node* content) {
        if constexpr (!TOUCH) {
            ui::Node* actions = content->Add(ui::MakeBox(ui::Axis::Row, 10));
            actions->align = ui::Align::Center;
            auto* search_btn = actions->Emplace<ui::Button>(
                query_.empty() ? "Search" : std::format("Search: {}", query_), [this] { AskSearch(); });
            search_btn->id = "cheats_db.search";
            search_btn->height = 42;
            search_btn->SetPadding(18, 0);
            if (!query_.empty()) {
                auto* clear_btn = actions->Emplace<ui::Button>("Clear", [this] { ClearSearch(); });
                clear_btn->id = "cheats_db.clear";
                clear_btn->height = 42;
                clear_btn->SetPadding(18, 0);
            }
        }

        ui::Node* chips = content->Add(ui::MakeShelf(8));
        chips->id = "cheats_db.chips";
        chips->SetPadding(4, 4);
        AddChip(chips, "", "All");
        for (const std::string& sys : systems_) {
            AddChip(chips, sys, DbSystemLabel(sys));
        }

        ui::Node* list = content->Add(ui::MakeList(TOUCH ? 10 : 6));
        list->id = "cheats_db.list";
        list->grow = 1;

        if (query_.empty() && !game_name_.empty()) {
            const std::vector<player::CheatDbGame> matches =
                player::MatchCheatDbGames(db_, system_, game_name_, title_id_);
            if (!matches.empty()) {
                auto heading = ui::MakeHeading(std::format("Matches for {}", game_name_));
                heading->pad_top = 4;
                heading->pad_bottom = 2;
                list->Add(std::move(heading));

                std::vector<ui::RowSpec> match_rows;
                match_rows.reserve(matches.size());
                for (std::size_t i = 0; i < matches.size(); ++i) {
                    const player::CheatDbGame& match = matches[i];
                    const std::string row_id = std::format("cheats_db.match.{}", i);
                    const std::string meta =
                        std::format("{} · {} cheats", DbSystemLabel(match.system), match.cheats.size());
                    ui::RowSpec row = ValueRow(
                        row_id, match.title, [meta] { return meta; },
                        [this, match, row_id] { OpenGame(match, row_id); });
                    if (!match.title_id.empty()) {
                        row.description = match.title_id;
                    }
                    match_rows.push_back(std::move(row));
                }
                AddRows(list, std::move(match_rows), ROW_HEIGHT);
            }
        }

        const std::vector<player::CheatDbGame> filtered =
            player::SearchCheatDbGames(db_, system_filter_, query_);
        const std::string list_heading =
            !query_.empty()
                ? std::format("Search results ({})", filtered.size())
                : (!system_filter_.empty()
                       ? std::format("{} ({})", DbSystemLabel(system_filter_), filtered.size())
                       : std::format("All games ({})", filtered.size()));
        auto heading = ui::MakeHeading(list_heading);
        heading->pad_top = 8;
        heading->pad_bottom = 2;
        list->Add(std::move(heading));

        if (filtered.empty()) {
            AddRows(list,
                    {ValueRow("cheats_db.empty", "No matching games in offline database",
                              [] { return std::string(); })},
                    ROW_HEIGHT);
            return;
        }

        std::vector<ui::RowSpec> rows;
        rows.reserve(filtered.size());
        for (std::size_t i = 0; i < filtered.size(); ++i) {
            const player::CheatDbGame& game = filtered[i];
            const std::string row_id = std::format("cheats_db.game.{}", i);
            const std::string meta =
                std::format("{} · {} cheats", DbSystemLabel(game.system), game.cheats.size());
            ui::RowSpec row = ValueRow(
                row_id, game.title, [meta] { return meta; },
                [this, game, row_id] { OpenGame(game, row_id); });
            if (!game.title_id.empty()) {
                row.description = game.title_id;
            }
            rows.push_back(std::move(row));
        }
        AddRows(list, std::move(rows), ROW_HEIGHT);
    }

    void BuildGameDetail(ui::Node* content) {
        ui::Node* list = content->Add(ui::MakeList(TOUCH ? 10 : 6));
        list->id = "cheats_db.detail_list";
        list->grow = 1;

        const auto find_existing = [this](std::string_view code) -> const player::Cheat* {
            const std::string clean = player::CleanCode(code);
            for (const player::Cheat& c : current_cheats_) {
                if (player::CleanCode(c.code) == clean) {
                    return &c;
                }
            }
            return nullptr;
        };

        std::size_t missing_or_off = 0;
        for (const player::CheatDbEntry& entry : selected_game_->cheats) {
            const player::Cheat* existing = find_existing(entry.code);
            if (!existing || !existing->enabled) {
                ++missing_or_off;
            }
        }

        std::vector<ui::RowSpec> rows;
        rows.reserve(selected_game_->cheats.size() + 1);
        ui::RowSpec add_all = ActionRow(
            "cheats_db.add_all",
            std::format("Add all cheats ({})", selected_game_->cheats.size()),
            [this] { AddAllCheats(); },
            missing_or_off == 0 ? std::string("All cheats from this entry are already added and enabled")
                                : std::string("Adds and enables all cheats for this game"));
        rows.push_back(std::move(add_all));

        for (std::size_t i = 0; i < selected_game_->cheats.size(); ++i) {
            const player::CheatDbEntry& entry = selected_game_->cheats[i];
            const bool added = find_existing(entry.code) != nullptr;
            ui::RowSpec row = ValueRow(
                std::format("cheats_db.cheat.{}", i), entry.name,
                [added] { return added ? std::string("Added") : std::string("Add"); },
                [this, i] { AddSingleCheat(i); });
            row.description = entry.note.empty() ? entry.code
                                                 : std::format("{} ({})", entry.code, entry.note);
            rows.push_back(std::move(row));
        }
        AddRows(list, std::move(rows), ROW_HEIGHT);
    }

    void OpenGame(player::CheatDbGame game, std::string row_id) {
        last_list_focus_ = std::move(row_id);
        selected_game_ = std::move(game);
        Rebuild(false);
    }

    void AddSingleCheat(std::size_t index) {
        if (!selected_game_ || index >= selected_game_->cheats.size()) {
            return;
        }
        const player::CheatDbEntry& entry = selected_game_->cheats[index];
        const std::string clean = player::CleanCode(entry.code);
        std::vector<player::Cheat> next = CurrentCheats();
        for (player::Cheat& existing : next) {
            if (player::CleanCode(existing.code) == clean) {
                if (!existing.enabled) {
                    existing.enabled = true;
                    if (SaveCheatsList(std::move(next))) {
                        GetStage().Toast(std::format("Enabled: {}", entry.name));
                    }
                } else {
                    GetStage().Toast("This cheat is already added");
                }
                return;
            }
        }
        next.push_back(player::Cheat{entry.name, entry.code, true});
        if (SaveCheatsList(std::move(next))) {
            GetStage().Toast(std::format("Added: {}", entry.name));
        }
    }

    void AddAllCheats() {
        if (!selected_game_ || selected_game_->cheats.empty()) {
            return;
        }
        std::vector<player::Cheat> imported;
        imported.reserve(selected_game_->cheats.size());
        for (const player::CheatDbEntry& entry : selected_game_->cheats) {
            imported.push_back(player::Cheat{entry.name, entry.code, true});
        }
        std::vector<player::Cheat> next = CurrentCheats();
        const int added = player::MergeCheats(next, imported);
        int enabled_existing = 0;
        for (const player::CheatDbEntry& entry : selected_game_->cheats) {
            const std::string clean = player::CleanCode(entry.code);
            for (player::Cheat& existing : next) {
                if (player::CleanCode(existing.code) == clean && !existing.enabled) {
                    existing.enabled = true;
                    ++enabled_existing;
                }
            }
        }
        if (added == 0 && enabled_existing == 0) {
            GetStage().Toast("All cheats from this game are already added");
            return;
        }
        if (SaveCheatsList(std::move(next))) {
            if (added > 0) {
                GetStage().Toast(added == 1 ? std::string("1 cheat added")
                                            : std::format("{} cheats added", added));
            } else {
                GetStage().Toast(enabled_existing == 1 ? std::string("1 cheat enabled")
                                                       : std::format("{} cheats enabled", enabled_existing));
            }
        }
    }

    void Back() {
        if (!selected_game_) {
            GetStage().Pop();
            return;
        }
        refocus_ = last_list_focus_;
        refocus_tries_ = 0;
        selected_game_.reset();
        Rebuild(false);
    }

    bool loaded_ = false;
    std::string mode_, game_id_, system_, game_name_, title_id_;
    std::filesystem::path rom_path_, cheat_file_;
    player::CheatDatabase db_;
    std::vector<std::string> systems_;
    std::string system_filter_, query_;
    std::optional<player::CheatDbGame> selected_game_;
    std::vector<player::Cheat> current_cheats_;
    int revision_ = 0;
    std::string last_list_focus_, refocus_;
    int refocus_tries_ = 0;
};

} // namespace

void OpenCheats(ui::Stage& stage) {
    // The second screen's stage has only the companion routes.
    stage.Push(stage.HasRoute("player.cheats") ? "player.cheats" : "companion.cheats");
}

void OpenCheats() {
    OpenCheats(CompanionStage());
}

std::string CheatsSummary() {
    const player::Snapshot snapshot = Svc().player->GetSnapshot();
    if (!snapshot.cheats_off.empty()) {
        return snapshot.hardcore ? "Off in hardcore mode" : "Off while playing together";
    }
    return snapshot.cheats_active > 0 ? std::format("{} on", snapshot.cheats_active) : std::string("None on");
}

using PadCheats = CheatsPage<false>;
using TouchCheats = CheatsPage<true>;
using PadCheatsDatabase = CheatsDatabaseScreen<false>;
using TouchCheatsDatabase = CheatsDatabaseScreen<true>;
DEN_REGISTER_SCREEN("player.cheats", PadCheats);
DEN_REGISTER_SCREEN("companion.cheats", TouchCheats);
DEN_REGISTER_SCREEN("game.cheats", GameCheatsPage);
DEN_REGISTER_SCREEN("cheats.database", PadCheatsDatabase);
DEN_REGISTER_SCREEN("companion.cheats.database", TouchCheatsDatabase);

} // namespace den::app
