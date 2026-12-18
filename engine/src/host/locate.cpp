// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "den/base/files.h"
#include "den/store/settings.h"
#include "host/locate.h"

namespace den::engine {

namespace {

struct KnownEngine {
    const char* system;  // its settings and its folder under engines/ are named after this one
    std::vector<std::string> also; // other consoles it plays
    // Executable names, most capable first, with the protocol level each is driven at.
    struct Name {
        const char* file;
        int level;
    };
    std::vector<Name> names;
    const char* desktop_folder; // a copy the user keeps on the desktop
};

// EmuDEN's own Switch 2 engine speaks ECP; the previous emulator only takes a game file.
const std::vector<KnownEngine>& Known() {
    static const std::vector<KnownEngine> known = {
        // DenNX plays Switch 2 and Switch 1 games.
        {"switch2",
         {"switch"},
         {{"emuden-switch2.exe", 2}, {"emuden-switch2", 2}, {"lichii.exe", 0}, {"lichii", 0}},
         "Lichii"},
    };
    return known;
}

const KnownEngine* FindKnown(const std::string& system) {
    for (const KnownEngine& engine : Known()) {
        if (system == engine.system ||
            std::find(engine.also.begin(), engine.also.end(), system) != engine.also.end()) {
            return &engine;
        }
    }
    return nullptr;
}

// The level a program chosen by hand is driven at: that of the known engine it is named as.
int LevelOf(const KnownEngine* engine, const std::filesystem::path& file) {
    if (engine) {
        const std::string name = PathToUtf8(file.filename());
        for (const KnownEngine::Name& known : engine->names) {
            if (name == known.file) {
                return known.level;
            }
        }
    }
    return 0;
}

std::optional<Install> FindByManifestNames(const std::string& system, const std::filesystem::path& data_dir,
                                           const store::Settings* settings) {
    if (!settings) {
        return std::nullopt;
    }
    const std::vector<std::string> exes = settings->GetList("engine." + system + ".executables");
    if (exes.empty()) {
        return std::nullopt;
    }
    for (const char* folder : {"engines", "emulators"}) {
        const std::filesystem::path root = data_dir / folder / system;
        for (const std::filesystem::path& dir : {root / "bin", root}) {
            for (const std::string& exe : exes) {
                const std::filesystem::path file = dir / PathFromUtf8(exe);
                if (IsRegularFile(file)) {
                    return Install{file, "plugin", 2};
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<Install> InFolder(const KnownEngine& engine, const std::filesystem::path& folder,
                                const char* source) {
    if (folder.empty() || !IsDirectory(folder)) {
        return std::nullopt;
    }
    // The engine EmuDEN downloads keeps its program in bin/, with its libraries; it comes
    // before a copy the player put in the folder itself.
    for (const std::filesystem::path& dir : {folder / "bin", folder}) {
        for (const KnownEngine::Name& name : engine.names) {
            const std::filesystem::path file = dir / name.file;
            if (IsRegularFile(file)) {
                return Install{file, source, name.level};
            }
        }
    }
    return std::nullopt;
}

std::filesystem::path HomeDir() {
    std::string home = GetEnv("USERPROFILE");
    if (home.empty()) {
        home = GetEnv("HOME");
    }
    return PathFromUtf8(home);
}

} // namespace

// The consoles of one engine share its settings.
std::string EngineName(const std::string& system) {
    const KnownEngine* engine = FindKnown(system);
    return engine ? std::string(engine->system) : system;
}

std::string PathKey(const std::string& system) {
    return "engine." + EngineName(system) + ".path";
}

std::string ArgsKey(const std::string& system) {
    return "engine." + EngineName(system) + ".args";
}

bool KnownSystem(const std::string& system) {
    return FindKnown(system) != nullptr;
}

std::optional<Install> Locate(const std::string& system, const std::filesystem::path& data_dir,
                              const store::Settings* settings) {
    // The program the user chose on this device comes first, for any console.
    const KnownEngine* engine = FindKnown(system);
    const std::string chosen = settings ? Trim(settings->GetString(PathKey(system))) : std::string();
    if (!chosen.empty()) {
        const std::filesystem::path path = PathFromUtf8(chosen);
        if (IsRegularFile(path)) {
            return Install{path, "setting", LevelOf(engine, path)};
        }
        return engine ? InFolder(*engine, path, "setting") : std::nullopt;
    }
    if (auto manifest_found = FindByManifestNames(EngineName(system), data_dir, settings)) {
        return manifest_found;
    }
    if (!engine) {
        return std::nullopt;
    }
    for (const char* folder : {"engines", "emulators"}) {
        if (auto found = InFolder(*engine, data_dir / folder / engine->system, "plugin")) {
            return found;
        }
    }
    const std::filesystem::path home = HomeDir();
    if (!home.empty()) {
        return InFolder(*engine, home / "Desktop" / engine->desktop_folder, "desktop");
    }
    return std::nullopt;
}

std::vector<std::string> LaunchArgs(const Install& install, const LaunchRequest& request,
                                    const store::Settings* settings) {
    const std::string content = PathToUtf8(request.content);
    std::vector<std::string> args =
        settings ? settings->GetList(ArgsKey(request.system)) : std::vector<std::string>();
    if (args.empty() && !install.args.empty()) {
        args = install.args;
    }
    if (args.empty()) {
        // The previous emulator's command line: -f full screen, -g <game file>.
        if (request.fullscreen) {
            args.push_back("-f");
        }
        args.push_back("-g");
        args.push_back(content);
        return args;
    }
    for (std::string& arg : args) {
        const std::string token = "{content}";
        for (std::size_t at = arg.find(token); at != std::string::npos;
             at = arg.find(token, at + content.size())) {
            arg.replace(at, token.size(), content);
        }
    }
    return args;
}

} // namespace den::engine
