// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "delta_skin.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <unordered_map>

#include "den/base/files.h"
#include "den/base/hash.h"
#include "den/base/json.h"
#include "den/base/log.h"
#include "den/base/zip.h"
#include "den/gfx/device.h"
#include "den/gfx/images.h"
#include "den/platform/pal.h"
#include "den/platform/pdf.h"

namespace den::app {

namespace {

bool IsMacJunk(std::string_view name) {
    if (name.starts_with("__MACOSX/") || name.find("/__MACOSX/") != std::string_view::npos) {
        return true;
    }
    const std::size_t slash = name.rfind('/');
    const std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    return base.starts_with("._");
}

std::string NormalizeZipName(std::string_view name) {
    std::string out(name);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.starts_with("./")) {
        out.erase(0, 2);
    }
    return out;
}

std::string SafeFileStem(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == '_')) {
        out.erase(out.begin());
    }
    if (out.empty()) {
        out = "skin";
    }
    if (out.size() > 72) {
        out.resize(72);
    }
    return out;
}

float JsonFloat(const JsonValue* obj, std::string_view key, float fallback = 0.0f) {
    if (!obj || obj->kind != JsonValue::Kind::Object) {
        return fallback;
    }
    const JsonValue* v = obj->Find(key);
    return (v && v->kind == JsonValue::Kind::Number) ? static_cast<float>(v->number) : fallback;
}

bool JsonBool(const JsonValue* obj, std::string_view key, bool fallback = false) {
    if (!obj || obj->kind != JsonValue::Kind::Object) {
        return fallback;
    }
    const JsonValue* v = obj->Find(key);
    return (v && v->kind == JsonValue::Kind::Bool) ? v->boolean : fallback;
}

gfx::Rect ParseRect(const JsonValue* obj) {
    if (!obj || obj->kind != JsonValue::Kind::Object) {
        return {};
    }
    return {
        JsonFloat(obj, "x"),
        JsonFloat(obj, "y"),
        JsonFloat(obj, "width"),
        JsonFloat(obj, "height"),
    };
}

DeltaSkinEdges ParseEdges(const JsonValue* obj, const DeltaSkinEdges& base = {}) {
    DeltaSkinEdges e = base;
    if (!obj || obj->kind != JsonValue::Kind::Object) {
        return e;
    }
    if (const JsonValue* v = obj->Find("top"); v && v->kind == JsonValue::Kind::Number) {
        e.top = static_cast<float>(v->number);
    }
    if (const JsonValue* v = obj->Find("bottom"); v && v->kind == JsonValue::Kind::Number) {
        e.bottom = static_cast<float>(v->number);
    }
    if (const JsonValue* v = obj->Find("left"); v && v->kind == JsonValue::Kind::Number) {
        e.left = static_cast<float>(v->number);
    }
    if (const JsonValue* v = obj->Find("right"); v && v->kind == JsonValue::Kind::Number) {
        e.right = static_cast<float>(v->number);
    }
    return e;
}

std::string PickBestAsset(const JsonValue* assets_obj) {
    if (!assets_obj || assets_obj->kind != JsonValue::Kind::Object) {
        return {};
    }
    // Prefer raster PNG assets for fast decoding, then vector PDF ("resizable").
    for (const char* key : {"large", "medium", "small", "resizable"}) {
        const std::string val = assets_obj->String(key);
        if (!val.empty()) {
            return val;
        }
    }
    for (const auto& [k, v] : assets_obj->members) {
        if (v.kind == JsonValue::Kind::String && !v.string.empty()) {
            return v.string;
        }
    }
    return {};
}

std::optional<DeltaSkinRepresentation> ParseRepresentation(const JsonValue* obj) {
    if (!obj || obj->kind != JsonValue::Kind::Object) {
        return std::nullopt;
    }
    DeltaSkinRepresentation rep;
    rep.asset_name = PickBestAsset(obj->Find("assets"));
    if (rep.asset_name.empty()) {
        return std::nullopt;
    }
    if (const JsonValue* ms = obj->Find("mappingSize"); ms && ms->kind == JsonValue::Kind::Object) {
        rep.mapping_width = JsonFloat(ms, "width");
        rep.mapping_height = JsonFloat(ms, "height");
    }
    if (rep.mapping_width <= 0.0f || rep.mapping_height <= 0.0f) {
        return std::nullopt;
    }
    rep.translucent = JsonBool(obj, "translucent", false);
    rep.default_extended_edges = ParseEdges(obj->Find("extendedEdges"));

    if (const JsonValue* screens = obj->Find("screens"); screens && screens->kind == JsonValue::Kind::Array) {
        for (const JsonValue& sc : screens->items) {
            if (sc.kind != JsonValue::Kind::Object) {
                continue;
            }
            DeltaSkinScreen s;
            if (const JsonValue* in_f = sc.Find("inputFrame"); in_f && in_f->kind == JsonValue::Kind::Object) {
                s.input_frame = ParseRect(in_f);
                s.has_input_frame = s.input_frame.w > 0 && s.input_frame.h > 0;
            }
            if (const JsonValue* out_f = sc.Find("outputFrame");
                out_f && out_f->kind == JsonValue::Kind::Object) {
                s.output_frame = ParseRect(out_f);
                s.has_output_frame = s.output_frame.w > 0 && s.output_frame.h > 0;
            }
            if (s.has_output_frame) {
                rep.screens.push_back(s);
            }
        }
    }

    if (const JsonValue* items = obj->Find("items"); items && items->kind == JsonValue::Kind::Array) {
        for (const JsonValue& it : items->items) {
            if (it.kind != JsonValue::Kind::Object) {
                continue;
            }
            DeltaSkinItem item;
            item.frame = ParseRect(it.Find("frame"));
            if (item.frame.w <= 0.0f || item.frame.h <= 0.0f) {
                continue;
            }
            item.extended_edges = ParseEdges(it.Find("extendedEdges"), rep.default_extended_edges);

            const JsonValue* inputs = it.Find("inputs");
            if (inputs && inputs->kind == JsonValue::Kind::Array) {
                for (const JsonValue& entry : inputs->items) {
                    if (entry.kind == JsonValue::Kind::String && !entry.string.empty()) {
                        item.button_inputs.push_back(entry.string);
                    }
                }
            } else if (inputs && inputs->kind == JsonValue::Kind::Object) {
                item.dir_up = inputs->String("up");
                item.dir_down = inputs->String("down");
                item.dir_left = inputs->String("left");
                item.dir_right = inputs->String("right");
            }

            if (const JsonValue* ts = it.Find("thumbstick"); ts && ts->kind == JsonValue::Kind::Object) {
                DeltaSkinThumbstick stick;
                stick.name = ts->String("name");
                stick.width = JsonFloat(ts, "width");
                stick.height = JsonFloat(ts, "height");
                if (!stick.name.empty()) {
                    item.thumbstick = std::move(stick);
                }
            }

            if (!item.button_inputs.empty() || !item.dir_up.empty() || !item.dir_down.empty() ||
                !item.dir_left.empty() || !item.dir_right.empty()) {
                rep.items.push_back(std::move(item));
            }
        }
    }
    return rep;
}

const ZipEntry* FindZipEntry(const std::vector<ZipEntry>& entries, std::string_view prefix,
                             std::string_view rel_path) {
    const std::string want = ToLower(NormalizeZipName(std::string(prefix) + std::string(rel_path)));
    for (const ZipEntry& e : entries) {
        if (IsMacJunk(e.name)) {
            continue;
        }
        if (ToLower(NormalizeZipName(e.name)) == want) {
            return &e;
        }
    }
    // Fallback: match by filename if a third-party skin used nested subdirectories.
    const std::string tail = ToLower(NormalizeZipName(rel_path));
    for (const ZipEntry& e : entries) {
        if (IsMacJunk(e.name)) {
            continue;
        }
        const std::string norm = ToLower(NormalizeZipName(e.name));
        if (norm == tail || (norm.size() > tail.size() && norm[norm.size() - tail.size() - 1] == '/' &&
                             norm.ends_with(tail))) {
            return &e;
        }
    }
    return nullptr;
}

struct MappedInput {
    TouchTargetKind kind = TouchTargetKind::ButtonBit;
    int bit_or_dir = -1;
    bool face_roll = false;
};

std::optional<MappedInput> MapDeltaInputName(std::string_view raw, std::string_view system_id) {
    const std::string k = ToLower(raw);
    if (k == "menu") return MappedInput{TouchTargetKind::UtilityMenu, 0, false};
    if (k == "quicksave" || k == "quick_save") return MappedInput{TouchTargetKind::UtilityQuickSave, 0, false};
    if (k == "quickload" || k == "quick_load") return MappedInput{TouchTargetKind::UtilityQuickLoad, 0, false};
    if (k == "fastforward" || k == "togglefastforward" || k == "fast_forward") {
        return MappedInput{TouchTargetKind::UtilityFastForward, 0, false};
    }
    if (k == "swapscreens" || k == "swap_screens" || k == "swap") {
        return MappedInput{TouchTargetKind::UtilitySwap, 0, false};
    }

    // D-pad / directional single buttons.
    if (k == "up") return MappedInput{TouchTargetKind::ButtonBit, RETRO_UP, false};
    if (k == "down") return MappedInput{TouchTargetKind::ButtonBit, RETRO_DOWN, false};
    if (k == "left") return MappedInput{TouchTargetKind::ButtonBit, RETRO_LEFT, false};
    if (k == "right") return MappedInput{TouchTargetKind::ButtonBit, RETRO_RIGHT, false};

    // N64 C-buttons and right-stick directions.
    if (k == "cup" || k == "c_up" || k == "cstickup" || k == "rightthumbstickup") {
        return MappedInput{TouchTargetKind::RightStickDir, 0, true};
    }
    if (k == "cdown" || k == "c_down" || k == "cstickdown" || k == "rightthumbstickdown") {
        return MappedInput{TouchTargetKind::RightStickDir, 1, true};
    }
    if (k == "cleft" || k == "c_left" || k == "cstickleft" || k == "rightthumbstickleft") {
        return MappedInput{TouchTargetKind::RightStickDir, 2, true};
    }
    if (k == "cright" || k == "c_right" || k == "cstickright" || k == "rightthumbstickright") {
        return MappedInput{TouchTargetKind::RightStickDir, 3, true};
    }

    // Left stick single directions.
    if (k == "analogstickup" || k == "leftthumbstickup") {
        return MappedInput{TouchTargetKind::LeftStickDir, 0, false};
    }
    if (k == "analogstickdown" || k == "leftthumbstickdown") {
        return MappedInput{TouchTargetKind::LeftStickDir, 1, false};
    }
    if (k == "analogstickleft" || k == "leftthumbstickleft") {
        return MappedInput{TouchTargetKind::LeftStickDir, 2, false};
    }
    if (k == "analogstickright" || k == "leftthumbstickright") {
        return MappedInput{TouchTargetKind::LeftStickDir, 3, false};
    }

    // System-specific remaps matching EmuDEN's libretro core expectations.
    if (system_id == "n64") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "z") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L2, false};
    } else if (system_id == "genesis" || system_id == "32x") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "c") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "x") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, true};
        if (k == "y") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "z") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, true};
        if (k == "mode") return MappedInput{TouchTargetKind::ButtonBit, RETRO_SELECT, false};
    } else if (system_id == "saturn") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "c") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, true};
        if (k == "x") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "y") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "z") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, true};
        if (k == "l") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L2, false};
        if (k == "r") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R2, false};
    } else if (system_id == "gamecube") {
        if (k == "l") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L2, false};
        if (k == "r") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R2, false};
        if (k == "z") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, false};
    } else if (system_id == "dreamcast") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "x") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "y") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "l") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L2, false};
        if (k == "r") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R2, false};
    } else if (system_id == "steam") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "x") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "y") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
    } else if (system_id == "jaguar") {
        if (k == "a") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "b") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "c") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "pause") return MappedInput{TouchTargetKind::ButtonBit, RETRO_SELECT, false};
        if (k == "option") return MappedInput{TouchTargetKind::ButtonBit, RETRO_START, false};
    } else if (system_id == "pce") {
        if (k == "i") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "ii") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "iii") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "iv") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "vi") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, true};
        if (k == "run") return MappedInput{TouchTargetKind::ButtonBit, RETRO_START, false};
    } else if (system_id == "arcade") {
        if (k == "1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
        if (k == "2") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "3") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, true};
        if (k == "4") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "5") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "6") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, true};
        if (k == "coin") return MappedInput{TouchTargetKind::ButtonBit, RETRO_SELECT, false};
    } else if (system_id == "vectrex") {
        if (k == "1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
        if (k == "2") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "3") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "4") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
    } else if (system_id == "wii") {
        if (k == "c") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, false};
        if (k == "z") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, false};
        if (k == "shake") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R2, false};
        if (k == "1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
        if (k == "2") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
    } else if (system_id == "pokemini") {
        if (k == "shake") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, false};
        if (k == "c") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, false};
        if (k == "power" || k == "pwr") return MappedInput{TouchTargetKind::ButtonBit, RETRO_SELECT, false};
    } else if (system_id == "atari2600") {
        if (k == "fire") return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
        if (k == "diff_l" || k == "difl") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, false};
        if (k == "reset") return MappedInput{TouchTargetKind::ButtonBit, RETRO_START, false};
    } else if (system_id == "atari7800") {
        if (k == "reset") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, false};
    } else if (system_id == "lynx") {
        if (k == "opt1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, false};
        if (k == "opt2") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, false};
    }

    // Standard RetroPad / Nintendo / PlayStation button names.
    if (k == "a" || k == "circle" || k == "2" || k == "fire2" || k == "x_pico8") {
        return MappedInput{TouchTargetKind::ButtonBit, RETRO_A, true};
    }
    if (k == "b" || k == "cross" || k == "1" || k == "fire" || k == "fire1" || k == "o") {
        return MappedInput{TouchTargetKind::ButtonBit, RETRO_B, true};
    }
    if (k == "x" || k == "triangle") return MappedInput{TouchTargetKind::ButtonBit, RETRO_X, true};
    if (k == "y" || k == "square") return MappedInput{TouchTargetKind::ButtonBit, RETRO_Y, true};
    if (k == "l" || k == "l1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L, false};
    if (k == "r" || k == "r1") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R, false};
    if (k == "l2" || k == "zl") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L2, false};
    if (k == "r2" || k == "zr") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R2, false};
    if (k == "l3" || k == "home") return MappedInput{TouchTargetKind::ButtonBit, RETRO_L3, false};
    if (k == "r3") return MappedInput{TouchTargetKind::ButtonBit, RETRO_R3, false};
    if (k == "select" || k == "minus" || k == "mode" || k == "rotate" || k == "view" || k == "coin") {
        return MappedInput{TouchTargetKind::ButtonBit, RETRO_SELECT, false};
    }
    if (k == "start" || k == "plus" || k == "pause" || k == "option" || k == "run" || k == "1p") {
        return MappedInput{TouchTargetKind::ButtonBit, RETRO_START, false};
    }
    return std::nullopt;
}

bool IsRightDirectional(const DeltaSkinItem& item) {
    const std::string u = ToLower(item.dir_up);
    return u.find("right") != std::string::npos || u.find("cstick") != std::string::npos ||
           u.find("c_") != std::string::npos || u == "cup" || u == "y_up" || u == "y1";
}

Result<std::filesystem::path> EnsureExtractedImage(const DeltaSkinPackage& pkg,
                                                   const std::vector<ZipEntry>& entries,
                                                   const std::filesystem::path& cache_root,
                                                   std::string_view asset_name,
                                                   int pdf_max_side) {
    const ZipEntry* entry = FindZipEntry(entries, pkg.entry_prefix, asset_name);
    if (!entry) {
        return Status::Fail("skin asset missing: " + std::string(asset_name));
    }
    const std::uint64_t stamp = HashFile(pkg.info.archive_path).value_or(0);
    const std::filesystem::path dir =
        cache_root / "skins" /
        std::format("{}_{:016x}", SafeFileStem(pkg.info.identifier), stamp);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const std::string ext = ToLower(PathFromUtf8(asset_name).extension().string());
    const std::string base = SafeFileStem(asset_name);

    if (ext == ".pdf") {
        const std::filesystem::path png_path =
            dir / std::format("{}_{}.png", base, pdf_max_side);
        if (IsRegularFile(png_path)) {
            return png_path;
        }
        const std::filesystem::path pdf_path = dir / (base + ".pdf");
        if (!IsRegularFile(pdf_path)) {
            if (Status st = ExtractZipEntry(pkg.info.archive_path, *entry, pdf_path); !st) {
                return st;
            }
        }
        pal::PdfRenderOptions opts;
        opts.max_side = pdf_max_side;
        opts.transparent_background = true;
        auto rendered = pal::RenderPdfPage(pdf_path, 0, opts);
        if (!rendered) {
            return Status::Fail("could not rasterize PDF skin asset: " + rendered.error());
        }
        if (!rendered->rgba.empty() && rendered->width > 0 && rendered->height > 0) {
            if (Status st = gfx::SavePng(png_path, rendered->width, rendered->height,
                                         rendered->rgba.data());
                !st) {
                return st;
            }
            return png_path;
        }
        if (!rendered->encoded_image.empty()) {
            // Re-encode or write directly if PNG; decode->SavePng ensures uniform PNG format.
            auto img = gfx::DecodeImage(rendered->encoded_image.data(), rendered->encoded_image.size());
            if (!img) {
                return Status::Fail("could not decode rasterized PDF skin image");
            }
            if (Status st = gfx::SavePng(png_path, img->width, img->height, img->rgba.data()); !st) {
                return st;
            }
            return png_path;
        }
        return Status::Fail("empty rasterized PDF skin asset");
    }

    const std::filesystem::path out_path = dir / (base + (ext.empty() ? ".png" : ext));
    if (IsRegularFile(out_path)) {
        return out_path;
    }
    if (Status st = ExtractZipEntry(pkg.info.archive_path, *entry, out_path); !st) {
        return st;
    }
    return out_path;
}

void ScanSkinFolder(const std::filesystem::path& folder, bool builtin,
                    std::string_view filter_system, std::vector<DeltaSkinInfo>& out) {
    if (!IsDirectory(folder)) {
        return;
    }
    for (const std::filesystem::path& entry : ListDirectory(folder)) {
        if (!IsRegularFile(entry)) {
            continue;
        }
        const std::string ext = ToLower(entry.extension().string());
        if (ext != ".deltaskin" && ext != ".zip") {
            continue;
        }
        auto info = InspectDeltaSkin(entry, builtin);
        if (!info) {
            continue;
        }
        if (!filter_system.empty() && !DeltaSkinMatchesSystem(info->system_id, filter_system)) {
            continue;
        }
        const bool dup = std::any_of(out.begin(), out.end(), [&](const DeltaSkinInfo& existing) {
            return existing.identifier == info->identifier;
        });
        if (!dup) {
            out.push_back(std::move(*info));
        }
    }
}

} // namespace

std::string SystemIdFromDeltaGameType(std::string_view game_type_id) {
    const std::string raw = ToLower(Trim(game_type_id));
    if (raw.empty()) {
        return {};
    }
    // Extract final segment after '.' (handles com.rileytestut.delta.game.*,
    // com.litritt.ignited.game.*, io.github.denarmo.emuden.game.*, etc.)
    const std::size_t dot = raw.rfind('.');
    const std::string tail = dot == std::string::npos ? raw : raw.substr(dot + 1);

    if (tail == "ds" || tail == "nds") return "nds";
    if (tail == "n3ds" || tail == "3ds") return "3ds";
    if (tail == "gb") return "gb";
    if (tail == "gbc") return "gbc";
    if (tail == "gba") return "gba";
    if (tail == "nes" || tail == "famicom") return "nes";
    if (tail == "snes" || tail == "sfc") return "snes";
    if (tail == "n64") return "n64";
    if (tail == "gc" || tail == "gamecube" || tail == "ngc") return "gamecube";
    if (tail == "wii") return "wii";
    if (tail == "vb" || tail == "virtualboy") return "virtualboy";
    if (tail == "pokemini" || tail == "pm") return "pokemini";
    if (tail == "genesis" || tail == "md" || tail == "megadrive" || tail == "sega") return "genesis";
    if (tail == "32x" || tail == "sega32x") return "32x";
    if (tail == "sms" || tail == "mastersystem") return "sms";
    if (tail == "sg1000") return "sg1000";
    if (tail == "gg" || tail == "gamegear") return "gg";
    if (tail == "saturn") return "saturn";
    if (tail == "dc" || tail == "dreamcast") return "dreamcast";
    if (tail == "psx" || tail == "ps1" || tail == "ps" || tail == "playstation") return "psx";
    if (tail == "ps2" || tail == "playstation2") return "ps2";
    if (tail == "psp") return "psp";
    if (tail == "pce" || tail == "tg16" || tail == "pcengine") return "pce";
    if (tail == "ngp") return "ngp";
    if (tail == "ngpc") return "ngpc";
    if (tail == "ws" || tail == "wonderswan") return "wonderswan";
    if (tail == "wsc" || tail == "wonderswancolor") return "wsc";
    if (tail == "atari2600" || tail == "2600") return "atari2600";
    if (tail == "atari5200" || tail == "5200") return "atari5200";
    if (tail == "atari7800" || tail == "7800") return "atari7800";
    if (tail == "lynx") return "lynx";
    if (tail == "jaguar") return "jaguar";
    if (tail == "vectrex") return "vectrex";
    if (tail == "msx") return "msx";
    if (tail == "arcade" || tail == "mame" || tail == "fbneo") return "arcade";
    if (tail == "pico8") return "pico8";
    if (tail == "steam" || tail == "switch" || tail == "switch2" || tail == "universal") {
        return "steam";
    }
    return tail;
}

bool DeltaSkinMatchesSystem(std::string_view skin_system, std::string_view target_system) {
    const std::string a = SystemIdFromDeltaGameType(skin_system);
    const std::string b = SystemIdFromDeltaGameType(target_system);
    if (a.empty() || b.empty()) {
        return false;
    }
    if (a == b) {
        return true;
    }
    // Delta Emulator uses "gbc" for both Game Boy and Game Boy Color skins.
    if ((a == "gbc" && b == "gb") || (a == "gb" && b == "gbc")) return true;
    if ((a == "genesis" && b == "32x") || (a == "32x" && b == "genesis")) return true;
    if ((a == "sms" && b == "sg1000") || (a == "sg1000" && b == "sms")) return true;
    if ((a == "ngpc" && b == "ngp") || (a == "ngp" && b == "ngpc")) return true;
    if ((a == "wsc" && b == "wonderswan") || (a == "wonderswan" && b == "wsc")) return true;
    if ((a == "psx" && b == "ps2") || (a == "ps2" && b == "psx")) return false;
    return false;
}

std::string TouchSkinSettingKey(std::string_view system_id) {
    const std::string sys = SystemIdFromDeltaGameType(system_id);
    return "touch.skin." + (sys.empty() ? std::string(system_id) : sys);
}

Result<DeltaSkinPackage> LoadDeltaSkinPackage(const std::filesystem::path& archive_path,
                                              bool builtin) {
    const auto entries = ListZip(archive_path);
    if (!entries || entries->empty()) {
        return Status::Fail("not a valid .deltaskin archive");
    }

    const ZipEntry* info_entry = nullptr;
    std::string prefix;
    for (const ZipEntry& e : *entries) {
        if (IsMacJunk(e.name)) {
            continue;
        }
        const std::string norm = NormalizeZipName(e.name);
        const std::string lower = ToLower(norm);
        if (lower == "info.json") {
            info_entry = &e;
            prefix.clear();
            break;
        }
        if (lower.ends_with("/info.json")) {
            info_entry = &e;
            prefix = norm.substr(0, norm.size() - 9);
        }
    }
    if (!info_entry) {
        return Status::Fail(".deltaskin is missing info.json");
    }

    std::error_code ec;
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path(ec);
    const std::uint64_t h = Fnv1a(FNV_OFFSET, archive_path.string().data(), archive_path.string().size());
    const std::filesystem::path tmp_json =
        tmp_dir / std::format("emuden_skin_info_{:016x}.json", h);
    if (Status st = ExtractZipEntry(archive_path, *info_entry, tmp_json); !st) {
        return st;
    }
    const auto text = ReadTextFile(tmp_json);
    std::filesystem::remove(tmp_json, ec);
    if (!text) {
        return Status::Fail("cannot read info.json in .deltaskin");
    }

    const auto root = ParseJson(*text);
    if (!root || root->kind != JsonValue::Kind::Object) {
        return Status::Fail("invalid JSON in .deltaskin info.json");
    }

    DeltaSkinPackage pkg;
    pkg.entry_prefix = prefix;
    pkg.info.archive_path = archive_path;
    pkg.info.builtin = builtin;
    pkg.info.name = root->String("name");
    pkg.info.identifier = root->String("identifier");
    pkg.info.game_type_identifier = root->String("gameTypeIdentifier");
    pkg.info.system_id = SystemIdFromDeltaGameType(pkg.info.game_type_identifier);

    if (pkg.info.name.empty()) {
        pkg.info.name = PathToUtf8(archive_path.stem());
    }
    if (pkg.info.identifier.empty()) {
        pkg.info.identifier = "imported." + SafeFileStem(pkg.info.name);
    }
    if (pkg.info.system_id.empty()) {
        return Status::Fail(".deltaskin is missing gameTypeIdentifier");
    }

    const JsonValue* reps = root->Find("representations");
    if (!reps || reps->kind != JsonValue::Kind::Object) {
        return Status::Fail(".deltaskin has no representations");
    }

    auto read_device = [&](const JsonValue* device) {
        if (!device || device->kind != JsonValue::Kind::Object) {
            return;
        }
        if (const JsonValue* e2e = device->Find("edgeToEdge");
            e2e && e2e->kind == JsonValue::Kind::Object) {
            if (!pkg.portrait_edge) {
                pkg.portrait_edge = ParseRepresentation(e2e->Find("portrait"));
            }
            if (!pkg.landscape_edge) {
                pkg.landscape_edge = ParseRepresentation(e2e->Find("landscape"));
            }
        }
        if (const JsonValue* std_rep = device->Find("standard");
            std_rep && std_rep->kind == JsonValue::Kind::Object) {
            if (!pkg.portrait_standard) {
                pkg.portrait_standard = ParseRepresentation(std_rep->Find("portrait"));
            }
            if (!pkg.landscape_standard) {
                pkg.landscape_standard = ParseRepresentation(std_rep->Find("landscape"));
            }
        }
    };

    // Prefer iPhone representations (ideal for vertical phones), fall back to iPad if absent.
    read_device(reps->Find("iphone"));
    read_device(reps->Find("ipad"));

    pkg.info.has_portrait = pkg.portrait_edge.has_value() || pkg.portrait_standard.has_value();
    pkg.info.has_landscape = pkg.landscape_edge.has_value() || pkg.landscape_standard.has_value();
    if (!pkg.info.has_portrait && !pkg.info.has_landscape) {
        return Status::Fail(".deltaskin contains no usable portrait or landscape representation");
    }
    return pkg;
}

Result<DeltaSkinInfo> InspectDeltaSkin(const std::filesystem::path& archive_path, bool builtin) {
    auto pkg = LoadDeltaSkinPackage(archive_path, builtin);
    if (!pkg) {
        return pkg.status();
    }
    return pkg->info;
}

std::vector<DeltaSkinInfo> ListDeltaSkins(const std::filesystem::path& data_dir,
                                          std::string_view system_id) {
    std::vector<DeltaSkinInfo> skins;
    // User-imported skins first so custom skins override or appear prominently.
    ScanSkinFolder(data_dir / "skins", false, system_id, skins);
    ScanSkinFolder(pal::AssetsDir() / "skins", true, system_id, skins);
    std::sort(skins.begin(), skins.end(), [](const DeltaSkinInfo& a, const DeltaSkinInfo& b) {
        if (a.builtin != b.builtin) {
            return a.builtin; // built-in default first, then imported alphabetically
        }
        return ToLower(a.name) < ToLower(b.name);
    });
    return skins;
}

Result<DeltaSkinInfo> ImportDeltaSkin(const std::filesystem::path& data_dir,
                                      const std::filesystem::path& source_path) {
    auto inspected = InspectDeltaSkin(source_path, false);
    if (!inspected) {
        return inspected.status();
    }
    const std::filesystem::path dest_dir = data_dir / "skins";
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        return Status::Fail("cannot create skins folder");
    }
    const std::filesystem::path dest_path =
        dest_dir / (SafeFileStem(inspected->identifier) + ".deltaskin");
    std::filesystem::copy_file(source_path, dest_path,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        return Status::Fail("cannot copy .deltaskin file");
    }
    inspected->archive_path = dest_path;
    inspected->builtin = false;
    log::Info("touch", "imported .deltaskin '{}' ({}) for {}", inspected->name, inspected->identifier,
              inspected->system_id);
    return *inspected;
}

Status RemoveDeltaSkin(const std::filesystem::path& data_dir, std::string_view identifier) {
    const std::vector<DeltaSkinInfo> skins = ListDeltaSkins(data_dir);
    for (const DeltaSkinInfo& skin : skins) {
        if (skin.identifier == identifier) {
            if (skin.builtin) {
                return Status::Fail("built-in skins cannot be removed");
            }
            std::error_code ec;
            std::filesystem::remove(skin.archive_path, ec);
            return ec ? Status::Fail("could not delete skin file") : Status{};
        }
    }
    return Status::Fail("skin not found");
}

std::optional<DeltaSkinInfo> ResolveActiveDeltaSkin(const std::filesystem::path& data_dir,
                                                    std::string_view system_id,
                                                    std::string_view selected_id) {
    if (selected_id == "procedural") {
        return std::nullopt;
    }
    const std::vector<DeltaSkinInfo> skins = ListDeltaSkins(data_dir, system_id);
    if (skins.empty()) {
        return std::nullopt;
    }
    if (!selected_id.empty() && selected_id != "auto" && selected_id != "builtin") {
        for (const DeltaSkinInfo& skin : skins) {
            if (skin.identifier == selected_id) {
                return skin;
            }
        }
    }
    // Prefer exact-system built-in default (e.g. "gb" skin for "gb" rather than "gbc" sibling).
    const std::string canonical = SystemIdFromDeltaGameType(system_id);
    for (const DeltaSkinInfo& skin : skins) {
        if (skin.builtin && skin.system_id == canonical) {
            return skin;
        }
    }
    for (const DeltaSkinInfo& skin : skins) {
        if (skin.builtin) {
            return skin;
        }
    }
    return skins.front();
}

Result<TouchDeckLayout> BuildDeltaSkinLayout(const DeltaSkinPackage& pkg,
                                             const std::filesystem::path& cache_dir,
                                             const TouchLayoutInput& in) {
    const bool portrait = in.area.h > in.area.w;
    const float aspect = portrait ? (in.area.h / std::max(1.0f, in.area.w))
                                  : (in.area.w / std::max(1.0f, in.area.h));
    const bool prefer_edge = aspect >= 1.75f || in.safe_bottom > 0.0f || in.safe_top > 0.0f;

    const DeltaSkinRepresentation* rep = nullptr;
    if (portrait) {
        rep = prefer_edge
                  ? (pkg.portrait_edge ? &*pkg.portrait_edge
                                       : (pkg.portrait_standard ? &*pkg.portrait_standard : nullptr))
                  : (pkg.portrait_standard ? &*pkg.portrait_standard
                                           : (pkg.portrait_edge ? &*pkg.portrait_edge : nullptr));
    } else {
        rep = prefer_edge
                  ? (pkg.landscape_edge ? &*pkg.landscape_edge
                                        : (pkg.landscape_standard ? &*pkg.landscape_standard : nullptr))
                  : (pkg.landscape_standard ? &*pkg.landscape_standard
                                            : (pkg.landscape_edge ? &*pkg.landscape_edge : nullptr));
    }
    if (!rep) {
        return Status::Fail("skin has no representation for current orientation");
    }

    const auto entries = ListZip(pkg.info.archive_path);
    if (!entries) {
        return Status::Fail("cannot reopen .deltaskin archive");
    }

    // Extract or rasterize main artwork image.
    const int pdf_max = static_cast<int>(std::clamp(std::max(in.area.w, in.area.h) * 2.0f, 1024.0f, 2048.0f));
    auto skin_img = EnsureExtractedImage(pkg, *entries, cache_dir, rep->asset_name, pdf_max);
    if (!skin_img) {
        return skin_img.status();
    }

    // Solve mappingSize -> canvas rect preserving aspect ratio without clipping buttons.
    const float usable_x = in.area.x + (portrait ? 0.0f : in.safe_left * 0.5f);
    const float usable_y = in.area.y + (portrait ? in.safe_top * 0.5f : 0.0f);
    const float usable_w = std::max(100.0f, in.area.w - (portrait ? 0.0f : (in.safe_left + in.safe_right) * 0.5f));
    const float usable_h = std::max(100.0f, in.area.h - (portrait ? (in.safe_top + in.safe_bottom) * 0.5f : 0.0f));

    const float scale = std::min(usable_w / rep->mapping_width, usable_h / rep->mapping_height);
    const float draw_w = rep->mapping_width * scale;
    const float draw_h = rep->mapping_height * scale;
    const float ox = usable_x + (usable_w - draw_w) * 0.5f;
    // In portrait, anchor the handheld skin cleanly toward the bottom so thumbs sit naturally
    // even on extra-tall phones, while keeping the top inside safe margins.
    const float oy = portrait && !rep->translucent
                         ? (usable_y + usable_h - draw_h)
                         : (usable_y + (usable_h - draw_h) * 0.5f);

    const auto map_rect = [&](const gfx::Rect& r) -> gfx::Rect {
        return {ox + r.x * scale, oy + r.y * scale, r.w * scale, r.h * scale};
    };
    const auto map_hit = [&](const gfx::Rect& r, const DeltaSkinEdges& e) -> gfx::Rect {
        const float x0 = ox + (r.x - e.left) * scale;
        const float y0 = oy + (r.y - e.top) * scale;
        const float x1 = ox + (r.x + r.w + e.right) * scale;
        const float y1 = oy + (r.y + r.h + e.bottom) * scale;
        return {x0, y0, std::max(1.0f, x1 - x0), std::max(1.0f, y1 - y0)};
    };

    const TouchConsoleSpec& spec = TouchSpecForSystem(pkg.info.system_id);
    TouchDeckLayout out;
    out.portrait = portrait;
    out.system_id = pkg.info.system_id;
    out.display_badge = pkg.info.name;
    out.shell_bg = spec.shell_bg;
    out.bezel_bg = spec.bezel_bg;
    out.shell_trim = spec.shell_trim;
    out.area = in.area;
    out.has_skin = true;
    out.skin_translucent = rep->translucent;
    out.skin_id = pkg.info.identifier;
    out.skin_name = pkg.info.name;
    out.skin_image_path = PathToUtf8(*skin_img);
    out.skin_image_rect = {ox, oy, draw_w, draw_h};

    // Map screen cutouts.
    for (const DeltaSkinScreen& sc : rep->screens) {
        if (sc.has_output_frame) {
            out.skin_screens.push_back(map_rect(sc.output_frame));
        }
    }
    if (!out.skin_screens.empty()) {
        gfx::Rect bounds = out.skin_screens.front();
        for (std::size_t i = 1; i < out.skin_screens.size(); ++i) {
            const gfx::Rect& s = out.skin_screens[i];
            const float x0 = std::min(bounds.x, s.x);
            const float y0 = std::min(bounds.y, s.y);
            const float x1 = std::max(bounds.Right(), s.Right());
            const float y1 = std::max(bounds.Bottom(), s.Bottom());
            bounds = {x0, y0, x1 - x0, y1 - y0};
        }
        out.game_room = bounds;
    } else if (portrait && !rep->translucent) {
        // Fallback when a portrait skin omits `screens`: top ~48% of skin area is the game room.
        const float h = draw_h * 0.48f;
        out.game_room = {ox + draw_w * 0.04f, oy + draw_h * 0.03f, draw_w * 0.92f, h};
    } else {
        out.game_room = in.area;
    }

    if (portrait && !rep->translucent) {
        const float deck_top = std::min(in.area.Bottom(), out.game_room.Bottom());
        out.bezel_rect = {in.area.x, in.area.y, in.area.w, std::max(0.0f, deck_top - in.area.y)};
        out.deck_rect = {in.area.x, deck_top, in.area.w, std::max(0.0f, in.area.Bottom() - deck_top)};
    } else {
        out.deck_rect = {};
        out.bezel_rect = {};
    }

    // Map items (buttons, D-pads, analog thumbsticks).
    int item_index = 0;
    for (const DeltaSkinItem& item : rep->items) {
        ++item_index;
        const gfx::Rect r = map_rect(item.frame);
        const gfx::Rect hit = map_hit(item.frame, item.extended_edges);

        const bool is_directional = !item.dir_up.empty() || !item.dir_down.empty() ||
                                    !item.dir_left.empty() || !item.dir_right.empty();
        if (item.thumbstick.has_value()) {
            const bool right = IsRightDirectional(item);
            PlacedStick& st = right ? out.right_stick : out.left_stick;
            st.style = right ? (spec.right_stick != StickStyle::None ? spec.right_stick : StickStyle::Round)
                             : (spec.left_stick != StickStyle::None ? spec.left_stick : StickStyle::Round);
            st.bounds = r;
            st.hit_rect = hit;
            st.cx = r.CenterX();
            st.cy = r.CenterY();
            st.well_r = std::min(r.w, r.h) * 0.5f;
            st.cap_r = std::min(item.thumbstick->width, item.thumbstick->height) * scale * 0.5f;
            if (st.cap_r <= 2.0f) {
                st.cap_r = st.well_r * 0.62f;
            }
            st.fill = right ? spec.cstick_fill : spec.stick_fill;
            st.right = right;

            if (auto thumb = EnsureExtractedImage(pkg, *entries, cache_dir, item.thumbstick->name, 256)) {
                if (right) {
                    out.right_stick_thumb_path = PathToUtf8(*thumb);
                    out.right_stick_thumb_w = item.thumbstick->width * scale;
                    out.right_stick_thumb_h = item.thumbstick->height * scale;
                } else {
                    out.left_stick_thumb_path = PathToUtf8(*thumb);
                    out.left_stick_thumb_w = item.thumbstick->width * scale;
                    out.left_stick_thumb_h = item.thumbstick->height * scale;
                }
            }
            continue;
        }

        if (is_directional) {
            const bool right = IsRightDirectional(item);
            PlacedDPad& dp = right ? out.right_dpad : out.left_dpad;
            dp.style = spec.dpad != DPadStyle::None ? spec.dpad : DPadStyle::Cross;
            dp.bounds = r;
            dp.hit_rect = hit;
            dp.cx = r.CenterX();
            dp.cy = r.CenterY();
            dp.radius = std::min(r.w, r.h) * 0.5f;
            dp.fill = spec.dpad_fill;
            dp.drives_right_stick = right && spec.right_dpad_drives_stick;
            continue;
        }

        // Standard button(s). A DeltaSkin item can map to multiple simultaneous inputs (e.g. A+B combo).
        for (const std::string& input_name : item.button_inputs) {
            auto mapped = MapDeltaInputName(input_name, pkg.info.system_id);
            if (!mapped) {
                continue;
            }
            PlacedButton b;
            b.id = std::format("{}_{}", ToLower(input_name), item_index);
            b.label = input_name;
            b.rect = r;
            b.hit_rect = hit;
            b.shape = (std::fabs(r.w - r.h) <= std::max(r.w, r.h) * 0.22f) ? ButtonShape::Circle
                                                                           : ButtonShape::Pill;
            b.kind = mapped->kind;
            b.bit_or_dir = mapped->bit_or_dir;
            b.face_roll = mapped->face_roll && item.button_inputs.size() == 1;
            b.fill = gfx::Color{255, 255, 255, 40};
            b.label_color = gfx::Color::Rgb(0xFFFFFF);
            out.buttons.push_back(std::move(b));
        }
    }

    // Ensure a MENU button is always reachable if a third-party skin omitted one.
    const bool has_menu = std::any_of(out.buttons.begin(), out.buttons.end(), [](const PlacedButton& b) {
        return b.kind == TouchTargetKind::UtilityMenu;
    });
    if (!has_menu) {
        PlacedButton menu;
        menu.id = "util.menu";
        menu.label = "MENU";
        menu.kind = TouchTargetKind::UtilityMenu;
        menu.shape = ButtonShape::Pill;
        menu.fill = gfx::Color{22, 26, 36, 200};
        menu.label_color = gfx::Color::Rgb(0xF5F7FB);
        menu.rect = {in.area.Right() - std::max(12.0f, in.safe_right + 8.0f) - 60.0f,
                     in.area.y + std::max(10.0f, in.safe_top + 6.0f), 60.0f, 26.0f};
        menu.hit_rect = menu.rect.Inset(-6.0f);
        out.buttons.push_back(std::move(menu));
    }

    return out;
}

} // namespace den::app
