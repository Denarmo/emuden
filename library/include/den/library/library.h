// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Facade of the game library. Screens use only this header.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "den/base/jobs.h"
#include "den/base/result.h"

namespace den::store {
class Settings;
}

namespace den::library {

/// One game: a ROM for a core or a game for an out-of-app engine (Switch 2) alike.
struct Entry {
    std::string id;     // stable across scans and renames of the library folder
    std::string name;   // cleaned up for display ("Pokemon Emerald", no region tags)
    std::string system; // system id as plugin manifests use it: "gb", "gba", "nds", "psx", "switch2"
    std::string path;   // UTF-8 path of the file to start
    std::string cover;  // UTF-8 path of an image file; set for every entry once artwork ran
    std::uint64_t size_bytes = 0;
    bool favourite = false;
    std::int64_t last_played = 0;  // unix seconds, 0 = never
    std::int64_t play_seconds = 0; // total
    int play_count = 0;
    std::int64_t added = 0; // unix seconds the library first saw the game, 0 = not known
    /// The name as found (a ROM's file name without extension); artwork is matched on it.
    std::string original_name;
    /// For a ROM packed in a zip archive (`path` is the archive): the file in it to start.
    /// PrepareRom (content.h) unpacks it.
    std::string archive_member;
    int disc = 0; // disc number of a multi-disc game, 0 otherwise
    /// `cover` is a drawn placeholder (colour and initials): print the name over it.
    bool placeholder_cover = false;
    /// Files of the same game in other regions, hidden behind this entry.
    std::vector<std::string> other_versions;
    /// For a ROM hack (hacks.h): the id of the game it was patched from.
    std::string hack_of;
};

struct SystemInfo {
    std::string id;
    std::string name;       // "Game Boy Advance"
    std::string short_name; // "GBA"
    int game_count = 0;
};

struct SystemDef;
class SystemTable;
class Hacks;

/// One time a game was played, as RecordPlay booked it.
struct Session {
    std::string id; // the entry's id
    std::int64_t started = 0; // unix seconds
    std::int64_t seconds = 0;
};

/// Play time as one device counts it. Sync adds up the devices' (docs/sync.md, section 3.2).
struct PlayTotals {
    std::int64_t seconds = 0;
    std::int64_t last_played = 0; // unix seconds
    int count = 0;
};

struct Folder {
    std::string path;   // UTF-8
    std::string system; // empty = decide per file from its extension and folder name
};

/// A cover the user may pick for a game ("Find cover").
struct CoverChoice {
    std::string source; // "collection", "libretro", "launchbox", "retroachievements", "steamgriddb", "base"
    std::string title;  // the name at the source
    std::string image;  // UTF-8 path of the downloaded image
};

/// A game's other faces (Library::Faces): UTF-8 paths of downloaded images, "" for none.
struct GameFaces {
    std::string back;      // the box's back
    std::string spine;     // the box's spine, top to bottom
    std::string cart;      // the cartridge's front, the whole cartridge on a clear ground
    std::string cart_back; // the cartridge's back
    std::string disc;      // the disc's printed side, round on a clear ground
    /// The box's front, for a game whose own picture is not one (a Switch game's square icon);
    /// empty when its cover is the box's front already.
    std::string front;
    /// The faces are the game a ROM hack was made from: its cartridge and box, not its disc.
    /// Its own cover belongs on the label.
    bool base_game = false;
};

/// What the LaunchBox Games Database says about a game: "", 0 or empty for what it does not
/// know. `found` is false when it knows nothing of the game.
struct GameDetails {
    bool found = false;
    std::string title;    // the game's name in the database
    std::string overview; // a paragraph or a few about the game
    std::string date;     // the release, "YYYY-MM-DD"
    int year = 0;         // the release year, also without a date
    std::vector<std::string> genres;
    std::string developer, publisher;
    int players = 0;    // the most players at once
    double rating = 0;  // the community's, 0..5
    int votes = 0;      // how many gave it
    std::string esrb;   // "E - Everyone"
};

class Library {
public:
    virtual ~Library() = default;

    virtual std::vector<Folder> Folders() const = 0;
    virtual Status AddFolder(const std::string& path, const std::string& system = {}) = 0;
    virtual Status RemoveFolder(const std::string& path) = 0;
    /// Permanently deletes the game's file(s) from disk and drops the entry from the library.
    /// Never deletes PC/store/streaming entries. Saves, states, and play records stay untouched.
    virtual Status DeleteGame(const std::string& id) {
        (void)id;
        return Status::Fail("Deleting games is not supported");
    }

    /// Rescans every folder as a job with progress and cancel; artwork follows in the same
    /// job. The entries change while it runs, in steps.
    virtual JobPtr Scan() = 0;
    /// Grows whenever the entries or their records changed; screens rebuild when it moves.
    virtual std::uint64_t Revision() const = 0;

    /// Snapshots, sorted by name. Safe from any thread.
    virtual std::vector<Entry> Entries() const = 0;
    virtual std::optional<Entry> Find(const std::string& id) const = 0;
    /// The systems that have at least one game.
    virtual std::vector<SystemInfo> Systems() const = 0;
    virtual std::vector<Entry> RecentlyPlayed(int limit) const = 0;
    virtual std::vector<Entry> Favourites() const = 0;
    /// The games the library saw first most recently, newest first.
    virtual std::vector<Entry> RecentlyAdded(int limit) const = 0;
    /// The session log, oldest first; with `since_unix`, the sessions that ended after it.
    virtual std::vector<Session> Sessions(std::int64_t since_unix = 0) const = 0;

    virtual void SetFavourite(const std::string& id, bool favourite) = 0;
    /// Adds one play session to the entry's records and the session log. Time the log already
    /// holds for another game inside this session (a game opened over this one) is left out.
    virtual void RecordPlay(const std::string& id, std::int64_t started_unix, std::int64_t seconds) = 0;
    /// What this device played, per entry id: without the other devices' time.
    /// The systems of every game the library keeps a record of, by the system part of its id:
    /// games that are gone, or hidden because their console's plugin is not there, included.
    virtual std::set<std::string> SystemsWithRecords() const {
        return {};
    }
    virtual std::map<std::string, PlayTotals> OwnPlay() const {
        return {};
    }
    /// What the other devices played, per entry id, added up; replaces the earlier figures.
    /// An entry shows its own time and theirs together, and the latest of the two last plays.
    virtual void SetOtherPlay(const std::map<std::string, PlayTotals>& others) {
        (void)others;
    }

    /// The covers found for a game at the hack cover sources, downloaded, and the tagged box
    /// of the game it was made from. Blocks on the network: call it from a job.
    virtual std::vector<CoverChoice> CoverChoices(const std::string& id,
                                                  const std::function<bool()>& stopping = {}) = 0;
    /// Pictures of the game's box back and spine, cartridge and disc, downloaded once from the
    /// LaunchBox Games Database. Blocks on the network: call it from a job.
    virtual GameFaces Faces(const std::string& id, const std::function<bool()>& stopping = {}) {
        (void)id;
        (void)stopping;
        return {};
    }
    /// What the LaunchBox Games Database says about the game, fetched once and kept. Blocking,
    /// like Faces.
    virtual GameDetails Details(const std::string& id, const std::function<bool()>& stopping = {}) {
        (void)id;
        (void)stopping;
        return {};
    }
    /// A picture of the console of the game's system, seen from the front on a clear ground:
    /// a UTF-8 path, "" for none. Blocking, like Faces.
    /// `url`, when given, is the picture to use instead of the database's.
    virtual std::string Device(const std::string& id, const std::string& url = {},
                               const std::function<bool()>& stopping = {}) {
        (void)id;
        (void)url;
        (void)stopping;
        return {};
    }
    /// Makes an image file the game's cover: it is copied into the library's own covers
    /// folder, where every later scan finds it first.
    virtual Status SetCover(const std::string& id, const std::string& image_path) = 0;
    /// Forgets a cover set with SetCover; the next scan looks one up again.
    virtual void ResetCover(const std::string& id) = 0;

    /// The consoles of the installed plugins (systems.h), each call the whole set. They replace
    /// the built-in rules of the same id and add new ones; a console left out of a later call
    /// is gone again, and its games are hidden. The next scan uses them.
    virtual void SetSystems(std::vector<SystemDef> systems) = 0;
    /// The consoles the library works with now: the built-in ones and the plugins'.
    virtual SystemTable Consoles() const;
    /// Adds the host folders an earlier app's profile lists as game folders (its
    /// config/qt-config.ini, read only). Fails when there is no such profile.
    virtual Status ImportFolders(const std::filesystem::path& old_profile) = 0;

    /// The ROM hacks of this library; use HacksOf (hacks.h). Null for a library without any.
    virtual Hacks* HackStore() {
        return nullptr;
    }

    /// Shows a game under `name` instead of its file's name ("" = the file's again).
    virtual void SetDisplayName(const std::string& id, const std::string& name) {
        (void)id;
        (void)name;
    }
    /// Links a game to the game it is a hack of ("" = not a hack again), without moving its file.
    virtual void SetHackOf(const std::string& id, const std::string& base_id) {
        (void)id;
        (void)base_id;
    }
    /// What the library keeps by a game's id (play time, favourite, sessions, shown name) now
    /// belongs to `new_id`: the game's file was renamed. The next scan lists it under it.
    virtual void MoveRecord(const std::string& old_id, const std::string& new_id) {
        (void)old_id;
        (void)new_id;
    }
    /// Games shown with a drawn placeholder ask for their box again with the next scan (a
    /// hack's base game may be found now), instead of waiting out the week a miss is kept.
    virtual void RetryCovers() {}

    /// Looks up or resolves a cover image for a game by `system` and `name` (such as a remote
    /// game not yet on this device). Checks existing indexed entries first, then runs the
    /// artwork cache/online/placeholder resolver. Blocking: call from a job.
    virtual std::string ResolveCoverForName(const std::string& system, const std::string& name,
                                            const std::function<bool()>& stopping = {});
};

/// An answer to a GET: status 0 when the request never got one.
struct HttpAnswer {
    int status = 0;
    std::string body;
};
using HttpFetcher = std::function<HttpAnswer(const std::string& url)>;

struct Config {
    std::filesystem::path data_dir; // the library keeps its files under data_dir / "library"
    Jobs* jobs = nullptr;
    store::Settings* settings = nullptr;
    /// Cover downloads. Empty = the platform's HTTP client; with `offline` nothing is fetched.
    HttpFetcher http;
    bool offline = false;
    /// Milliseconds between two requests to one host of the hack cover sources.
    int cover_request_interval_ms = 700;
    /// On the first run (no library file yet) the game folders of this old profile are taken
    /// over. Empty = the folder the environment variable EMUDEN_IMPORT_PROFILE names, if any.
    std::filesystem::path import_profile;
};

std::unique_ptr<Library> CreateLibrary(const Config& config);

} // namespace den::library
