// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Touch controller skins manager (route "touch_skins", optional param "system"):
// - Choose active .deltaskin per console (37 built-in console skins, imported skins, or classic procedural)
// - Import .deltaskin files manually from device storage
// - Browse and download skins from community .deltaskin providers via the in-app browser

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include "delta_skin.h"
#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/web_browser.h"
#include "den/base/files.h"
#include "den/ui/page.h"
#include "den/ui/text_entry.h"

namespace den::app {

namespace {

struct SkinProvider {
    const char* id;
    const char* name;
    const char* url;
    const char* description;
};

constexpr SkinProvider kSkinProviders[] = {
    {"deltastyles", "DeltaStyles", "https://deltastyles.com",
     "Large community gallery of portrait & landscape .deltaskin themes"},
    {"skins4delta", "Skins4Delta", "https://skins4delta.com",
     "Curated catalog of retro handheld and console .deltaskin skins"},
    {"delta_github", "Delta Skins Directory", "https://delta-skins.github.io",
     "Open-source GitHub directory of .deltaskin downloads"},
};

std::string SystemDisplayName(std::string_view system_id) {
    if (const auto console = Svc().plugins->FindConsole(std::string(system_id))) {
        if (!console->name.empty()) {
            return console->name;
        }
    }
    const TouchConsoleSpec& spec = TouchSpecForSystem(system_id);
    if (spec.display_badge && spec.display_badge[0] != '\0') {
        return spec.display_badge;
    }
    return std::string(system_id);
}

void HandleImportedSkinFile(const std::filesystem::path& file, const std::string& preferred_system) {
    auto imported = ImportDeltaSkin(Svc().data_dir, file);
    if (!imported) {
        Svc().stage->Toast("Could not install skin: " + imported.error(), 5.0f);
        return;
    }
    const std::string target_sys =
        (!preferred_system.empty() && DeltaSkinMatchesSystem(imported->system_id, preferred_system))
            ? preferred_system
            : imported->system_id;
    Svc().settings->SetString(TouchSkinSettingKey(target_sys), imported->identifier);
    Svc().stage->Toast(
        std::format("Installed '{}' for {}", imported->name, SystemDisplayName(target_sys)), 4.0f);
    RebuildTop();
}

void OpenSkinProviderBrowser(const std::string& title, const std::string& url,
                             const std::string& preferred_system) {
    web::OpenRequest req;
    req.url = url;
    req.title = title;
    // Skin sites commonly host .deltaskin files on CDNs (Cloudflare R2, GitHub, Dropbox, Drive).
    req.allowed_hosts = {"*"};
    req.opener.extensions = {"deltaskin", "zip"};
    req.opener.on_download = [preferred_system](const web::Download& dl) {
        HandleImportedSkinFile(dl.file, preferred_system);
        std::error_code ec;
        std::filesystem::remove(dl.file, ec);
    };
    web::Open(std::move(req));
}

void OpenManualSkinPicker(const std::string& preferred_system) {
    PickOptions opts;
    opts.title = "Choose a .deltaskin file";
    opts.files = true;
    opts.extensions = {"deltaskin", "zip"};
    Pick(std::move(opts), [preferred_system](const std::string& path) {
        HandleImportedSkinFile(PathFromUtf8(path), preferred_system);
    });
}

void OpenCustomProviderPrompt(const std::string& preferred_system) {
    ui::TextRequest req;
    req.title = "Skin provider URL";
    req.text = "https://";
    req.placeholder = "https://deltastyles.com";
    req.max_length = 160;
    Svc().stage->AskText(std::move(req), [preferred_system](const std::string& typed) {
        const std::string url = web::AddressFor(typed);
        if (url.empty()) {
            return;
        }
        OpenSkinProviderBrowser("Skin Provider", url, preferred_system);
    });
}

std::string ActiveSkinLabel(std::string_view system_id) {
    const std::string choice = Svc().settings->GetString(TouchSkinSettingKey(system_id), "auto");
    if (choice == "procedural") {
        return "Classic procedural";
    }
    if (const auto active = ResolveActiveDeltaSkin(Svc().data_dir, system_id, choice)) {
        return active->builtin ? (active->name + " (Built-in)") : active->name;
    }
    return "Classic procedural";
}

class TouchSkinsScreen final : public ui::Page {
public:
    void Build() override {
        const std::string system = Param("system");
        if (!system.empty()) {
            BuildForSystem(system);
        } else {
            BuildOverview();
        }
    }

private:
    void BuildForSystem(const std::string& system) {
        ui::Node* content = BuildLevelFrame(*this, SystemDisplayName(system) + " Touch Skin");
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "touch_skins.system_list";
        list->pad_bottom = 28;

        const std::string key = TouchSkinSettingKey(system);
        const std::string current = Svc().settings->GetString(key, "auto");
        const auto resolved = ResolveActiveDeltaSkin(Svc().data_dir, system, current);
        const std::string active_id =
            current == "procedural" ? "procedural" : (resolved ? resolved->identifier : "procedural");

        auto h_avail = ui::MakeHeading("Available Skins");
        h_avail->pad_top = 4;
        h_avail->pad_bottom = 4;
        list->Add(std::move(h_avail));

        std::vector<ui::RowSpec> rows;
        const std::vector<DeltaSkinInfo> skins = ListDeltaSkins(Svc().data_dir, system);
        for (const DeltaSkinInfo& skin : skins) {
            const bool selected = active_id == skin.identifier;
            const std::string id = skin.identifier;
            ui::RowSpec row = ValueRow(
                "skin.pick." + id, skin.name,
                [selected] { return selected ? std::string("Active") : std::string(); },
                [key, id, name = skin.name] {
                    Svc().settings->SetString(key, id);
                    Svc().stage->Toast("Active skin: " + name, 2.5f);
                    RebuildTop();
                });
            row.description = std::format("{}{}{} · {}", skin.builtin ? "Built-in .deltaskin" : "Imported .deltaskin",
                                          skin.has_portrait ? " · Portrait" : "",
                                          skin.has_landscape ? " · Landscape" : "",
                                          skin.game_type_identifier);
            rows.push_back(std::move(row));
        }

        {
            const bool selected = active_id == "procedural";
            ui::RowSpec proc = ValueRow(
                "skin.pick.procedural", "Classic procedural controls",
                [selected] { return selected ? std::string("Active") : std::string(); },
                [key] {
                    Svc().settings->SetString(key, "procedural");
                    Svc().stage->Toast("Using classic procedural controls", 2.5f);
                    RebuildTop();
                });
            proc.description = "Built-in vector controls without a .deltaskin image overlay";
            rows.push_back(std::move(proc));
        }
        AddRows(list, std::move(rows));

        AddInstallSections(list, system);
    }

    void BuildOverview() {
        ui::Node* content = BuildLevelFrame(*this, "Touch Controller Skins");
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "touch_skins.list";
        list->pad_bottom = 28;

        AddInstallSections(list, "");

        // Imported custom skins (with remove option).
        const std::vector<DeltaSkinInfo> all_skins = ListDeltaSkins(Svc().data_dir);
        std::vector<DeltaSkinInfo> imported;
        for (const DeltaSkinInfo& s : all_skins) {
            if (!s.builtin) {
                imported.push_back(s);
            }
        }
        if (!imported.empty()) {
            auto h_imp = ui::MakeHeading("Imported Skins");
            h_imp->pad_top = 16;
            h_imp->pad_bottom = 4;
            list->Add(std::move(h_imp));

            std::vector<ui::RowSpec> imp_rows;
            for (const DeltaSkinInfo& skin : imported) {
                ui::RowSpec row = ValueRow(
                    "skin.imported." + skin.identifier, skin.name,
                    [sys = skin.system_id, id = skin.identifier] {
                        const std::string cur =
                            Svc().settings->GetString(TouchSkinSettingKey(sys), "auto");
                        return cur == id ? std::string("Active") : SystemDisplayName(sys);
                    },
                    [skin] {
                        std::vector<ui::Stage::Choice> choices;
                        choices.push_back(
                            {"Use for " + SystemDisplayName(skin.system_id), [skin] {
                                 Svc().settings->SetString(TouchSkinSettingKey(skin.system_id),
                                                           skin.identifier);
                                 Svc().stage->Toast("Active skin: " + skin.name, 2.5f);
                                 RebuildTop();
                             }});
                        choices.push_back(
                            {"Remove skin", [skin] {
                                 if (Status st = RemoveDeltaSkin(Svc().data_dir, skin.identifier); !st) {
                                     Svc().stage->Toast(st.error, 4.0f);
                                 } else {
                                     const std::string key = TouchSkinSettingKey(skin.system_id);
                                     if (Svc().settings->GetString(key, "auto") == skin.identifier) {
                                         Svc().settings->SetString(key, "auto");
                                     }
                                     Svc().stage->Toast("Removed " + skin.name, 2.5f);
                                     RebuildTop();
                                 }
                             }});
                        choices.push_back({"Cancel", {}});
                        Svc().stage->Choose(
                            skin.name, "Imported .deltaskin for " + SystemDisplayName(skin.system_id),
                            std::move(choices));
                    });
                row.description = std::format("{} · Tap to activate or remove",
                                              SystemDisplayName(skin.system_id));
                imp_rows.push_back(std::move(row));
            }
            AddRows(list, std::move(imp_rows));
        }

        // Per-console skin selector for every bundled console.
        auto h_sys = ui::MakeHeading("Per-Console Skins");
        h_sys->pad_top = 16;
        h_sys->pad_bottom = 4;
        list->Add(std::move(h_sys));

        std::vector<ui::RowSpec> sys_rows;
        for (const std::string_view sys : AllBundledTouchSystems()) {
            const std::string sys_str(sys);
            sys_rows.push_back(ValueRow(
                "skin.console." + sys_str, SystemDisplayName(sys_str),
                [sys_str] { return ActiveSkinLabel(sys_str); },
                [sys_str] { Svc().stage->Push("touch_skins", {{"system", sys_str}}); }));
        }
        AddRows(list, std::move(sys_rows));
    }

    void AddInstallSections(ui::Node* list, const std::string& preferred_system) {
        auto h_add = ui::MakeHeading("Load .deltaskin Files");
        h_add->pad_top = 14;
        h_add->pad_bottom = 4;
        list->Add(std::move(h_add));

        std::vector<ui::RowSpec> manual_rows;
        manual_rows.push_back(ActionRow(
            "skin.import_file", "Import .deltaskin from device",
            [preferred_system] { OpenManualSkinPicker(preferred_system); },
            "Choose a .deltaskin or .zip file from internal storage, Downloads, or SD card"));
        AddRows(list, std::move(manual_rows));

        auto h_web = ui::MakeHeading("Browse Online Skin Providers");
        h_web->pad_top = 14;
        h_web->pad_bottom = 4;
        list->Add(std::move(h_web));

        std::vector<ui::RowSpec> provider_rows;
        for (const SkinProvider& p : kSkinProviders) {
            provider_rows.push_back(ActionRow(
                std::string("skin.provider.") + p.id, p.name,
                [name = std::string(p.name), url = std::string(p.url), preferred_system] {
                    OpenSkinProviderBrowser(name, url, preferred_system);
                },
                p.description));
        }
        provider_rows.push_back(ActionRow(
            "skin.provider.custom", "Browse custom skin provider URL\xE2\x80\xA6",
            [preferred_system] { OpenCustomProviderPrompt(preferred_system); },
            "Open any web address to download and auto-install .deltaskin skins"));
        AddRows(list, std::move(provider_rows));
    }
};

} // namespace

DEN_REGISTER_SCREEN("touch_skins", TouchSkinsScreen);

} // namespace den::app
