// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A game's own sync: the check before it starts (newer online copies come down without a
// question, files changed on both sides wait for the user), the upload when it ends, and the
// content comparison that keeps identical files from ever being a conflict.

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "sync_fixture.h"

namespace {

// Two devices that synced one save: the PC and the handheld.
struct Pair {
    Cloud cloud;
    Device pc, handheld;
    explicit Pair(std::vector<std::string> categories = {"saves", "states", "config"})
        : pc(cloud, "PC", categories), handheld(cloud, "Retroid", categories) {
        pc.entries = {Game("gba:pc", "gba", pc.scratch.dir / "roms" / "Lazarus.gba")};
        handheld.entries = {Game("gba:hh", "gba", handheld.scratch.dir / "roms" / "Lazarus.gba")};
        pc.own_play["gba:pc"] = {60, 1'800'000'050, 1};
        Write(pc.Save("gba:pc"), "save 1", 1'800'000'100);
        REQUIRE(pc.Sync().ok);
        REQUIRE(handheld.Sync().ok);
        REQUIRE(pc.Sync().ok);
        REQUIRE(Read(handheld.Save("gba:hh")) == "save 1");
    }
    std::string Online() {
        std::lock_guard lock(cloud.mutex);
        return cloud.files.at("saves/gba/Lazarus.srm").data;
    }
};

GameCheck Check(Device& device, const std::string& game) {
    CheckGate gate;
    return device.engine->CheckGame(game, gate, 3);
}

} // namespace

TEST_CASE("a fetched copy decides by content whether files changed on both sides conflict") {
    const JournalEntry agreed{"base", "r1", 4, 1};
    CHECK(AfterFetch("same", "same", &agreed) == Op::Adopt);     // identical: never a conflict
    CHECK(AfterFetch("same", "same", nullptr) == Op::Adopt);     // new on both sides, the same
    CHECK(AfterFetch("mine", "base", &agreed) == Op::Upload);    // only the rev moved online
    CHECK(AfterFetch("mine", "theirs", &agreed) == Op::Conflict);
    CHECK(AfterFetch("mine", "theirs", nullptr) == Op::Conflict);
    CHECK(AfterFetch("mine", "", &agreed) == Op::Conflict);      // nothing fetched: no guess
}

TEST_CASE("before a game starts, a save changed only online comes down without a question") {
    Pair pair;
    Write(pair.pc.Save("gba:pc"), "save 2 from the PC", 1'800'000'200);
    REQUIRE(pair.pc.engine->SyncGameOnce("gba:pc", nullptr).ok);
    CHECK(pair.Online() == "save 2 from the PC");

    const GameCheck check = Check(pair.handheld, "gba:hh");
    CHECK(check.reached);
    CHECK(check.downloaded == 1);
    CHECK(check.conflicts.empty());
    CHECK(Read(pair.handheld.Save("gba:hh")) == "save 2 from the PC");
    // Nothing is left over for the next run.
    pair.cloud.puts.clear();
    REQUIRE(pair.handheld.Sync().ok);
    CHECK(pair.handheld.engine->Conflicts().empty());
    CHECK(pair.cloud.puts.empty());
}

TEST_CASE("a save changed only here waits for the game's end, then goes up at once") {
    Pair pair;
    Write(pair.handheld.Save("gba:hh"), "played offline", 1'800'000'300);
    const GameCheck check = Check(pair.handheld, "gba:hh");
    CHECK(check.reached);
    CHECK(check.waiting == 1);
    CHECK(check.conflicts.empty());
    CHECK(pair.Online() == "save 1");

    Write(pair.handheld.Save("gba:hh"), "played some more", 1'800'000'400);
    REQUIRE(pair.handheld.engine->SyncGameOnce("gba:hh", nullptr).ok);
    CHECK(pair.Online() == "played some more");
    // The other device takes it before it starts.
    CHECK(Check(pair.pc, "gba:pc").downloaded == 1);
    CHECK(Read(pair.pc.Save("gba:pc")) == "played some more");
}

TEST_CASE("a save changed on both sides asks, and the choice keeps the other copy") {
    Pair pair;
    Write(pair.pc.Save("gba:pc"), "pc's progress", 1'800'000'500);
    REQUIRE(pair.pc.engine->SyncGameOnce("gba:pc", nullptr).ok);
    Write(pair.handheld.Save("gba:hh"), "handheld's progress", 1'800'000'400);

    SECTION("the online save") {
        const GameCheck check = Check(pair.handheld, "gba:hh");
        REQUIRE(check.conflicts.size() == 1);
        CHECK(check.online_device == "PC");
        CHECK(check.online_time == 1'800'000'500);
        CHECK(check.local_time == 1'800'000'400);
        CHECK(Read(pair.handheld.Save("gba:hh")) == "handheld's progress"); // nothing replaced yet
        REQUIRE(pair.handheld.engine->ResolveGame("gba:hh", true).ok);
        CHECK(Read(pair.handheld.Save("gba:hh")) == "pc's progress");
        const auto conflicts = pair.handheld.engine->Conflicts();
        REQUIRE(conflicts.size() == 1);
        CHECK(Read(conflicts[0].file) == "handheld's progress");
        pair.cloud.puts.clear();
        REQUIRE(pair.handheld.engine->SyncGameOnce("gba:hh", nullptr).ok);
        CHECK(pair.cloud.puts.empty());
    }
    SECTION("this device's save") {
        REQUIRE(Check(pair.handheld, "gba:hh").conflicts.size() == 1);
        REQUIRE(pair.handheld.engine->ResolveGame("gba:hh", false).ok);
        CHECK(Read(pair.handheld.Save("gba:hh")) == "handheld's progress");
        const auto conflicts = pair.handheld.engine->Conflicts();
        REQUIRE(conflicts.size() == 1);
        CHECK(conflicts[0].from == "PC");
        CHECK(Read(conflicts[0].file) == "pc's progress");
        REQUIRE(pair.handheld.engine->SyncGameOnce("gba:hh", nullptr).ok);
        CHECK(pair.Online() == "handheld's progress");
        CHECK(pair.handheld.engine->Conflicts().size() == 1); // no second copy
        REQUIRE(pair.handheld.Sync().ok);
        CHECK(pair.handheld.engine->Conflicts().size() == 1);
    }
}

TEST_CASE("the same content changed on both sides is never a conflict") {
    Pair pair;
    Write(pair.pc.Save("gba:pc"), "same progress", 1'800'000'500);
    REQUIRE(pair.pc.engine->SyncGameOnce("gba:pc", nullptr).ok);
    Write(pair.handheld.Save("gba:hh"), "same progress", 1'800'000'450);
    const GameCheck check = Check(pair.handheld, "gba:hh");
    CHECK(check.conflicts.empty());
    CHECK(check.waiting == 0);
    pair.cloud.puts.clear();
    REQUIRE(pair.handheld.Sync().ok);
    CHECK(pair.handheld.engine->Conflicts().empty());
    CHECK(pair.cloud.puts.empty());
}

TEST_CASE("a rev that moved online without a change is not a conflict") {
    Pair pair;
    {
        std::lock_guard lock(pair.cloud.mutex);
        pair.cloud.files.at("saves/gba/Lazarus.srm").rev = pair.cloud.next_rev++; // renumbered
    }
    Write(pair.handheld.Save("gba:hh"), "handheld's progress", 1'800'000'400);
    REQUIRE(pair.handheld.Sync().ok);
    CHECK(pair.handheld.engine->Conflicts().empty());
    CHECK(pair.Online() == "handheld's progress");
}

TEST_CASE("a check that was given up writes nothing") {
    Pair pair;
    Write(pair.pc.Save("gba:pc"), "save 2", 1'800'000'200);
    REQUIRE(pair.pc.engine->SyncGameOnce("gba:pc", nullptr).ok);
    CheckGate gate;
    gate.Abandon();
    const GameCheck check = pair.handheld.engine->CheckGame("gba:hh", gate, 3);
    CHECK(check.downloaded == 0);
    CHECK(Read(pair.handheld.Save("gba:hh")) == "save 1");
}

TEST_CASE("a game's check does not wait for a full run's game uploads") {
    Pair pair({"saves", "states", "config", "games"});
    const fs::path rom = pair.handheld.scratch.dir / "roms" / "Big.gba";
    Write(rom, "a big game");
    pair.handheld.entries.push_back(Game("gba:big", "gba", rom));
    pair.handheld.engine->SetUploadGames(true);

    // The upload is held until the check is done; a check that waited for it would let the
    // hold run out instead.
    std::mutex mutex;
    std::condition_variable changed;
    bool uploading = false, released = false, held_out = false;
    pair.cloud.on_put = [&](const std::string& path) {
        if (path == "games/gba/Big.gba") {
            std::unique_lock lock(mutex);
            uploading = true;
            changed.notify_all();
            held_out = !changed.wait_for(lock, std::chrono::seconds(10), [&] { return released; });
        }
    };
    // Only the hold matters here; the run's own result is checked by the other tests.
    std::thread full([&] { (void)pair.handheld.engine->RunOnce({}, nullptr); });
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return uploading; });
    }
    // The other device plays meanwhile.
    Write(pair.pc.Save("gba:pc"), "save 2", 1'800'000'200);
    REQUIRE(pair.pc.engine->SyncGameOnce("gba:pc", nullptr).ok);
    const GameCheck check = Check(pair.handheld, "gba:hh");
    {
        std::lock_guard lock(mutex);
        released = true;
    }
    changed.notify_all();
    full.join();
    CHECK(check.downloaded == 1);
    CHECK_FALSE(held_out);
    CHECK(Read(pair.handheld.Save("gba:hh")) == "save 2");
}

namespace {

struct StreamingCloud {
    struct Entry {
        std::string data;
        std::int64_t modified = 1;
        int rev = 1;
    };
    std::mutex mutex;
    std::map<std::string, Entry> files;
    int next_rev = 1;
    int list_calls = 0;
    std::vector<std::string> puts;
    bool report_total = true;
    std::size_t chunk_size = 100;
    std::function<void(const std::string& path, double done, double total)> on_chunk;
};

class StreamingProvider final : public Provider {
public:
    explicit StreamingProvider(StreamingCloud& cloud) : cloud_(cloud) {}
    std::string Id() const override {
        return "test.cloud";
    }
    Result<std::vector<RemoteFile>> List(const std::string& prefix) override {
        std::lock_guard lock(cloud_.mutex);
        ++cloud_.list_calls;
        std::vector<RemoteFile> out;
        const std::string lower_prefix = ToLower(prefix);
        for (const auto& [path, entry] : cloud_.files) {
            if (ToLower(path).starts_with(lower_prefix)) {
                out.push_back({path, entry.data.size(), entry.modified, std::to_string(entry.rev)});
            }
        }
        return out;
    }
    Status Get(const std::string& path, const fs::path& local, const Progress& progress) override {
        std::string data;
        bool report_total = true;
        std::size_t chunk_size = 100;
        std::function<void(const std::string&, double, double)> on_chunk;
        {
            std::lock_guard lock(cloud_.mutex);
            const auto found = cloud_.files.find(path);
            if (found == cloud_.files.end()) {
                return Status::Fail("missing");
            }
            data = found->second.data;
            report_total = cloud_.report_total;
            chunk_size = std::max<std::size_t>(1, cloud_.chunk_size);
            on_chunk = cloud_.on_chunk;
        }
        fs::create_directories(local.parent_path());
        std::ofstream out(local, std::ios::binary);
        const double total = static_cast<double>(data.size());
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::size_t take = std::min(chunk_size, data.size() - offset);
            out.write(data.data() + offset, static_cast<std::streamsize>(take));
            offset += take;
            const double done = static_cast<double>(offset);
            const double reported_total = report_total ? total : 0.0;
            if (progress) {
                progress(done, reported_total);
            }
            if (on_chunk) {
                on_chunk(path, done, reported_total);
            }
        }
        return {};
    }
    Result<std::string> Put(const std::string& path, const fs::path& local, const std::string& rev,
                            std::int64_t modified, const Progress& progress) override {
        std::ifstream in(local, std::ios::binary);
        if (!in) {
            return Status::Fail("missing local file");
        }
        const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        bool report_total = true;
        std::size_t chunk_size = 100;
        std::function<void(const std::string&, double, double)> on_chunk;
        {
            std::lock_guard lock(cloud_.mutex);
            report_total = cloud_.report_total;
            chunk_size = std::max<std::size_t>(1, cloud_.chunk_size);
            on_chunk = cloud_.on_chunk;
        }
        const double total = static_cast<double>(data.size());
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::size_t take = std::min(chunk_size, data.size() - offset);
            offset += take;
            const double done = static_cast<double>(offset);
            const double reported_total = report_total ? total : 0.0;
            if (progress) {
                progress(done, reported_total);
            }
            if (on_chunk) {
                on_chunk(path, done, reported_total);
            }
        }
        std::lock_guard lock(cloud_.mutex);
        auto& file = cloud_.files[path];
        if (!rev.empty() && file.rev != 0 && std::to_string(file.rev) != rev) {
            return Status::Fail("conflict");
        }
        file.data = data;
        file.modified = modified;
        file.rev = ++cloud_.next_rev;
        cloud_.puts.push_back(path);
        return std::to_string(file.rev);
    }
    Status Delete(const std::string& path) override {
        std::lock_guard lock(cloud_.mutex);
        cloud_.files.erase(path);
        return {};
    }

private:
    StreamingCloud& cloud_;
};

struct RemoteDevice {
    Scratch scratch;
    std::unique_ptr<store::Settings> settings;
    Jobs jobs{2};
    std::unique_ptr<plugins::Host> consoles;
    std::vector<library::Entry> entries;
    std::shared_ptr<Engine> engine;

    explicit RemoteDevice(StreamingCloud& cloud) {
        settings = std::make_unique<store::Settings>(scratch.dir / "settings.json");
        consoles = plugins::CreateHost({scratch.dir, &jobs, settings.get()});
        EngineConfig config;
        config.data_dir = scratch.dir;
        config.jobs = &jobs;
        config.settings = settings.get();
        config.consoles = consoles.get();
        config.device = "Handheld";
        config.now = [] { return std::int64_t{1'800'000'000}; };
        config.entries = [this] { return entries; };
        config.providers = {{"test.cloud", "Cloud", {"games"}}};
        config.provider_factory = [&cloud](const std::string&) { return std::make_unique<StreamingProvider>(cloud); };
        engine = CreateEngine(config);
        settings->SetString("sync.active", "test.cloud");
    }
};

} // namespace

TEST_CASE("StartDownload reports chunked progress and marks RemoteGame present without RefreshRemoteGames") {
    StreamingCloud cloud;
    const std::string emerald_rom(400, 'E');
    const std::string other_rom(200, 'O');
    cloud.files["games/gba/Emerald.gba"] = {emerald_rom};
    cloud.files["games/gba/Other.gba"] = {other_rom};
    RemoteDevice dev(cloud);

    const JobPtr list_job = dev.engine->RefreshRemoteGames();
    dev.jobs.Wait(list_job);
    REQUIRE(list_job->State() == JobState::Done);
    const std::vector<RemoteGame> listed = dev.engine->RemoteGames();
    REQUIRE(listed.size() == 2);
    REQUIRE_FALSE(listed[0].present);
    REQUIRE_FALSE(listed[1].present);

    {
        std::lock_guard lock(cloud.mutex);
        cloud.list_calls = 0;
    }

    auto run_and_verify = [&](bool report_total) {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        int paused_chunk = 0;
        int release_up_to = 0;
        std::vector<float> observed_progress;
        JobPtr dl;

        {
            std::lock_guard lock(cloud.mutex);
            cloud.report_total = report_total;
            cloud.on_chunk = [&](const std::string&, double, double) {
                std::unique_lock lk(gate_mutex);
                ++paused_chunk;
                const int mine = paused_chunk;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&] { return release_up_to >= mine; });
            };
        }

        const std::uint64_t remote_rev_before_dl = dev.engine->RemoteGamesRevision();
        dl = dev.engine->StartDownload(listed[0]);
        for (int step = 1; step <= 4; ++step) {
            {
                std::unique_lock lk(gate_mutex);
                gate_cv.wait(lk, [&] { return paused_chunk >= step; });
                observed_progress.push_back(dl->Progress());
                CHECK(dev.engine->RemoteGamesRevision() == remote_rev_before_dl);
                release_up_to = step;
            }
            gate_cv.notify_all();
        }
        dev.jobs.Wait(dl);
        CHECK(dev.engine->RemoteGamesRevision() == remote_rev_before_dl);

        REQUIRE(dl->State() == JobState::Done);
        CHECK(std::fabs(dl->Progress() - 1.0f) < 0.001f);
        REQUIRE(observed_progress.size() == 4);
        CHECK(std::fabs(observed_progress[0] - 0.25f) < 0.01f);
        CHECK(std::fabs(observed_progress[1] - 0.50f) < 0.01f);
        CHECK(std::fabs(observed_progress[2] - 0.75f) < 0.01f);
        CHECK(std::fabs(observed_progress[3] - 1.00f) < 0.01f);

        {
            std::lock_guard lock(cloud.mutex);
            CHECK(cloud.list_calls == 0);
        }
        const std::vector<RemoteGame> after = dev.engine->RemoteGames();
        REQUIRE(after.size() == 2);
        CHECK(after[0].present);
        CHECK_FALSE(after[1].present);
        CHECK(Read(dev.engine->GamesFolder() / "gba" / "Emerald.gba") == emerald_rom);
    };

    SECTION("with per-file total reported by provider") {
        run_and_verify(true);
    }
    SECTION("using RemoteGame::size fallback when provider omits per-file total") {
        run_and_verify(false);
    }
}

TEST_CASE("StartDownload handles multi-file progress and cancellation cleanly") {
    StreamingCloud cloud;
    cloud.files["games/psx/Racer.cue"] = {std::string(100, 'C')};
    cloud.files["games/psx/Racer.bin"] = {std::string(300, 'B')};
    cloud.files["games/gba/Alpha.gba"] = {std::string(200, 'A')};
    cloud.files["games/gba/Beta.gba"] = {std::string(200, 'Z')};
    RemoteDevice dev(cloud);

    const JobPtr list_job = dev.engine->RefreshRemoteGames();
    dev.jobs.Wait(list_job);
    const std::vector<RemoteGame> listed = dev.engine->RemoteGames();
    REQUIRE(listed.size() == 3);

    const auto find_game = [&](const std::string& name) -> RemoteGame {
        for (const RemoteGame& g : listed) {
            if (g.name == name) {
                return g;
            }
        }
        return {};
    };
    const RemoteGame racer = find_game("Racer");
    const RemoteGame alpha = find_game("Alpha");
    const RemoteGame beta = find_game("Beta");
    REQUIRE(racer.paths.size() == 2);
    REQUIRE(racer.size == 400);

    {
        std::lock_guard lock(cloud.mutex);
        cloud.list_calls = 0;
    }

    SECTION("multi-file progress advances smoothly across all paths") {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        int paused_chunk = 0;
        int release_up_to = 0;
        std::vector<float> observed;
        cloud.on_chunk = [&](const std::string&, double, double) {
            std::unique_lock lk(gate_mutex);
            ++paused_chunk;
            const int mine = paused_chunk;
            gate_cv.notify_all();
            gate_cv.wait(lk, [&] { return release_up_to >= mine; });
        };

        const JobPtr dl = dev.engine->StartDownload(racer);
        for (int step = 1; step <= 4; ++step) {
            {
                std::unique_lock lk(gate_mutex);
                gate_cv.wait(lk, [&] { return paused_chunk >= step; });
                observed.push_back(dl->Progress());
                release_up_to = step;
            }
            gate_cv.notify_all();
        }
        dev.jobs.Wait(dl);
        REQUIRE(dl->State() == JobState::Done);
        REQUIRE(observed.size() == 4);
        CHECK(std::fabs(observed[0] - 0.25f) < 0.01f);
        CHECK(std::fabs(observed[1] - 0.50f) < 0.01f);
        CHECK(std::fabs(observed[2] - 0.75f) < 0.01f);
        CHECK(std::fabs(observed[3] - 1.00f) < 0.01f);
        CHECK(find_game("Racer").name == "Racer");
        bool racer_present = false;
        for (const RemoteGame& g : dev.engine->RemoteGames()) {
            if (g.name == "Racer") {
                racer_present = g.present;
            }
        }
        CHECK(racer_present);
        CHECK(cloud.list_calls == 0);
    }

    SECTION("cancelling an active download cleans up partial files and keeps present false") {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool in_bin = false;
        bool release = false;
        cloud.on_chunk = [&](const std::string& path, double, double) {
            if (path == "games/psx/Racer.bin") {
                std::unique_lock lk(gate_mutex);
                in_bin = true;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&] { return release; });
            }
        };

        const JobPtr dl = dev.engine->StartDownload(racer);
        {
            std::unique_lock lk(gate_mutex);
            gate_cv.wait(lk, [&] { return in_bin; });
        }
        dl->Cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        {
            std::lock_guard lk(gate_mutex);
            release = true;
        }
        gate_cv.notify_all();
        dev.jobs.Wait(dl);

        CHECK(dl->State() == JobState::Cancelled);
        CHECK_FALSE(fs::exists(dev.engine->GamesFolder() / "psx" / "Racer.bin"));
        CHECK_FALSE(fs::exists(dev.engine->GamesFolder() / "psx" / "Racer.bin.sync-part"));
        for (const RemoteGame& g : dev.engine->RemoteGames()) {
            if (g.name == "Racer") {
                CHECK_FALSE(g.present);
            }
        }
    }

    SECTION("cancelling a queued download finishes immediately without waiting for active download") {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool first_paused = false;
        bool release_first = false;
        cloud.on_chunk = [&](const std::string& path, double, double) {
            if (path == "games/gba/Alpha.gba") {
                std::unique_lock lk(gate_mutex);
                first_paused = true;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&] { return release_first; });
            }
        };

        const JobPtr dl1 = dev.engine->StartDownload(alpha);
        {
            std::unique_lock lk(gate_mutex);
            gate_cv.wait(lk, [&] { return first_paused; });
        }
        const JobPtr dl2 = dev.engine->StartDownload(beta);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        dl2->Cancel();
        dev.jobs.Wait(dl2);
        CHECK(dl2->State() == JobState::Cancelled);

        {
            std::lock_guard lk(gate_mutex);
            release_first = true;
        }
        gate_cv.notify_all();
        dev.jobs.Wait(dl1);
        CHECK(dl1->State() == JobState::Done);
        for (const RemoteGame& g : dev.engine->RemoteGames()) {
            if (g.name == "Alpha") {
                CHECK(g.present);
            }
            if (g.name == "Beta") {
                CHECK_FALSE(g.present);
            }
        }
    }
}

TEST_CASE("StartUploadGame uploads to games/<system>/<filename>, updates progress and RemoteGames, and rejects PC/Steam") {
    StreamingCloud cloud;
    RemoteDevice dev(cloud);

    const std::string payload(400, 'F');
    const fs::path temp_nsp_file = dev.scratch.dir / "source" / "Fever.nsp";
    Write(temp_nsp_file, payload, 1'800'000'000);

    SECTION("uploads switch2 .nsp with chunked progress and updates RemoteGames immediately") {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        int paused_chunk = 0;
        int release_up_to = 0;
        std::vector<float> observed_progress;

        {
            std::lock_guard lock(cloud.mutex);
            cloud.chunk_size = 100;
            cloud.on_chunk = [&](const std::string&, double, double) {
                std::unique_lock lk(gate_mutex);
                ++paused_chunk;
                const int mine = paused_chunk;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&] { return release_up_to >= mine; });
            };
        }

        const JobPtr up = dev.engine->StartUploadGame("switch2", temp_nsp_file);
        REQUIRE(up != nullptr);
        for (int step = 1; step <= 4; ++step) {
            {
                std::unique_lock lk(gate_mutex);
                gate_cv.wait(lk, [&] { return paused_chunk >= step; });
                observed_progress.push_back(up->Progress());
                release_up_to = step;
            }
            gate_cv.notify_all();
        }
        dev.jobs.Wait(up);

        REQUIRE(up->State() == JobState::Done);
        CHECK(std::fabs(up->Progress() - 1.0f) < 0.001f);
        REQUIRE(observed_progress.size() == 4);
        CHECK(std::fabs(observed_progress[0] - 0.25f) < 0.01f);
        CHECK(std::fabs(observed_progress[1] - 0.50f) < 0.01f);
        CHECK(std::fabs(observed_progress[2] - 0.75f) < 0.01f);
        CHECK(std::fabs(observed_progress[3] - 1.00f) < 0.01f);

        {
            std::lock_guard lock(cloud.mutex);
            CHECK(cloud.list_calls == 0);
            REQUIRE(cloud.files.contains("games/switch2/Fever.nsp"));
            CHECK(cloud.files.at("games/switch2/Fever.nsp").data == payload);
        }

        const std::vector<RemoteGame> remote = dev.engine->RemoteGames();
        REQUIRE(remote.size() == 1);
        CHECK(remote[0].system == "switch2");
        CHECK(remote[0].name == "Fever");
        CHECK(remote[0].present);
        CHECK(remote[0].size == payload.size());
        CHECK(remote[0].paths == std::vector<std::string>{"games/switch2/Fever.nsp"});

        const Journal journal(dev.scratch.dir / "sync" / "test.cloud" / "journal.json");
        CHECK(journal.entries.contains("games/switch2/Fever.nsp"));
    }

    SECTION("rejects PC and Steam systems") {
        const JobPtr steam_up = dev.engine->StartUploadGame("steam", temp_nsp_file);
        dev.jobs.Wait(steam_up);
        CHECK(steam_up->State() == JobState::Failed);

        const JobPtr pc_up = dev.engine->StartUploadGame("pc", temp_nsp_file);
        dev.jobs.Wait(pc_up);
        CHECK(pc_up->State() == JobState::Failed);

        {
            std::lock_guard lock(cloud.mutex);
            CHECK(cloud.puts.empty());
            CHECK(cloud.files.empty());
        }
        CHECK(dev.engine->RemoteGames().empty());
    }
}

TEST_CASE("RefreshRemoteGames normalizes capitalized folders and isolates nested subfolders") {
    StreamingCloud cloud;
    cloud.files["Games/Switch2/BotW.nsp"] = {std::string(120, 'B')};
    cloud.files["games/Switch2/DLC/Update.xci"] = {std::string(80, 'U')};
    cloud.files["games/psx/Disc1/Racer.cue"] = {std::string(50, 'C')};
    cloud.files["games/psx/Disc1/Racer.bin"] = {std::string(150, 'D')};
    cloud.files["games/psx/Disc2/Racer.bin"] = {std::string(200, 'E')};
    cloud.files["Games/Steam/Hack.exe"] = {std::string(100, 'S')};
    RemoteDevice dev(cloud);

    const JobPtr list_job = dev.engine->RefreshRemoteGames();
    dev.jobs.Wait(list_job);
    REQUIRE(list_job->State() == JobState::Done);

    const std::vector<RemoteGame> listed = dev.engine->RemoteGames();
    REQUIRE(listed.size() == 4);

    int switch2_count = 0;
    int psx_cue_paths = 0;
    bool found_disc2 = false;
    for (const RemoteGame& g : listed) {
        CHECK(g.system != "steam");
        if (g.system == "switch2") {
            ++switch2_count;
            CHECK((g.name == "BotW" || g.name == "Update"));
        }
        if (g.system == "psx" && g.paths.size() == 2) {
            psx_cue_paths = static_cast<int>(g.paths.size());
            CHECK(g.size == 200);
        }
        if (g.system == "psx" && g.paths == std::vector<std::string>{"games/psx/Disc2/Racer.bin"}) {
            found_disc2 = true;
            CHECK(g.size == 200);
        }
    }
    CHECK(switch2_count == 2);
    CHECK(psx_cue_paths == 2);
    CHECK(found_disc2);
}

TEST_CASE("Switch 2 .nup games catalog, upload automatically, list remotely, and download cleanly") {
    Cloud cloud;
    Device pc(cloud, "PC", {"saves", "states", "config", "games"});

    const fs::path nup_path = pc.scratch.dir / "roms" / "SWITCH 2" / "Mario Tennis Fever.nup";
    const std::string nup_data(256, 'T');
    Write(nup_path, nup_data, 1'800'000'600);
    pc.entries = {Game("switch2:0400D4201C6EA000", "switch2", nup_path)};

    // Catalog includes switch2 .nup when upload_games is enabled.
    HashCache hashes(pc.scratch.dir / "sync" / "hashes.json");
    const GameIndex index(pc.entries, {});
    const Catalog cat = BuildCatalog({pc.scratch.dir, pc.scratch.dir / "games", {"games"}, true, &index}, hashes);
    REQUIRE(cat.contains("games/switch2/Mario Tennis Fever.nup"));
    CHECK(cat.at("games/switch2/Mario Tennis Fever.nup").size == nup_data.size());

    // Automatic upload when upload_games is turned on.
    pc.engine->SetUploadGames(true);
    REQUIRE(pc.Sync().ok);
    {
        std::lock_guard lock(cloud.mutex);
        REQUIRE(cloud.files.contains("games/switch2/Mario Tennis Fever.nup"));
        CHECK(cloud.files.at("games/switch2/Mario Tennis Fever.nup").data == nup_data);
    }

    // Second device sees the Switch 2 .nup game and downloads it into games/switch2/.
    StreamingCloud scloud;
    scloud.files["games/switch2/Mario Tennis Fever.nup"] = {nup_data, 1'800'000'600, 1};
    RemoteDevice handheld(scloud);

    const JobPtr refresh = handheld.engine->RefreshRemoteGames();
    REQUIRE(refresh != nullptr);
    handheld.jobs.Wait(refresh);
    REQUIRE(refresh->State() == JobState::Done);
    const std::vector<RemoteGame> remote = handheld.engine->RemoteGames();
    REQUIRE(remote.size() == 1);
    CHECK(remote[0].system == "switch2");
    CHECK(remote[0].name == "Mario Tennis Fever");
    CHECK_FALSE(remote[0].present);

    const JobPtr dl = handheld.engine->StartDownload(remote[0]);
    REQUIRE(dl != nullptr);
    handheld.jobs.Wait(dl);
    REQUIRE(dl->State() == JobState::Done);
    const fs::path downloaded = handheld.engine->GamesFolder() / "switch2" / "Mario Tennis Fever.nup";
    CHECK(fs::is_regular_file(downloaded));
    CHECK(Read(downloaded) == nup_data);

    // Also test direct manual StartUploadGame for a second Switch 2 .nup package.
    const fs::path bananza_path = handheld.scratch.dir / "other" / "Donkey Kong Bananza.nup";
    const std::string bananza_data(192, 'B');
    Write(bananza_path, bananza_data, 1'800'000'700);
    const JobPtr up = handheld.engine->StartUploadGame("switch2", bananza_path);
    REQUIRE(up != nullptr);
    handheld.jobs.Wait(up);
    REQUIRE(up->State() == JobState::Done);
    {
        std::lock_guard lock(scloud.mutex);
        REQUIRE(scloud.files.contains("games/switch2/Donkey Kong Bananza.nup"));
        CHECK(scloud.files.at("games/switch2/Donkey Kong Bananza.nup").data == bananza_data);
    }
}

TEST_CASE("deleting a remote game removes it from cloud and avoids re-uploading") {
    StreamingCloud cloud;
    cloud.files["games/psx/Racer.cue"] = {"FILE \"Racer.bin\" BINARY\n", 1'800'000'100, 1};
    cloud.files["games/psx/Racer.bin"] = {std::string(300, 'R'), 1'800'000'100, 2};
    cloud.files["games/gba/Keep.gba"] = {std::string(128, 'K'), 1'800'000'100, 3};

    RemoteDevice dev(cloud);
    const fs::path local_racer_cue = dev.engine->GamesFolder() / "psx" / "Racer.cue";
    const fs::path local_racer_bin = dev.engine->GamesFolder() / "psx" / "Racer.bin";
    Write(local_racer_cue, "FILE \"Racer.bin\" BINARY\n", 1'800'000'100);
    Write(local_racer_bin, std::string(300, 'R'), 1'800'000'100);

    const JobPtr refresh = dev.engine->RefreshRemoteGames();
    dev.jobs.Wait(refresh);
    REQUIRE(refresh->State() == JobState::Done);

    RemoteGame racer;
    for (const RemoteGame& g : dev.engine->RemoteGames()) {
        if (g.name == "Racer") {
            racer = g;
        }
    }
    REQUIRE(racer.paths.size() == 2);
    REQUIRE(racer.present);

    // MarkLocalGameDeleted marks the local entry absent so RemoteGames() flips present to false.
    const std::uint64_t rev_before_mark = dev.engine->Revision();
    const std::uint64_t remote_rev_before_mark = dev.engine->RemoteGamesRevision();
    dev.engine->MarkLocalGameDeleted("psx", "Racer");
    CHECK(dev.engine->Revision() > rev_before_mark);
    CHECK(dev.engine->RemoteGamesRevision() > remote_rev_before_mark);
    for (const RemoteGame& g : dev.engine->RemoteGames()) {
        if (g.name == "Racer") {
            CHECK_FALSE(g.present);
        }
    }

    // StartDeleteRemoteGame deletes every cloud file of the game and removes it from RemoteGames().
    const std::uint64_t remote_rev_before_del = dev.engine->RemoteGamesRevision();
    const JobPtr del = dev.engine->StartDeleteRemoteGame(racer);
    REQUIRE(del != nullptr);
    dev.jobs.Wait(del);
    REQUIRE(del->State() == JobState::Done);
    CHECK(dev.engine->RemoteGamesRevision() > remote_rev_before_del);
    {
        std::lock_guard lock(cloud.mutex);
        CHECK_FALSE(cloud.files.contains("games/psx/Racer.cue"));
        CHECK_FALSE(cloud.files.contains("games/psx/Racer.bin"));
        CHECK(cloud.files.contains("games/gba/Keep.gba"));
    }
    for (const RemoteGame& g : dev.engine->RemoteGames()) {
        CHECK(g.name != "Racer");
    }

    // Rejects PC/Steam paths.
    RemoteGame steam_game;
    steam_game.system = "steam";
    steam_game.name = "Portal";
    steam_game.paths = {"games/steam/Portal.steam"};
    const JobPtr bad = dev.engine->StartDeleteRemoteGame(steam_game);
    REQUIRE(bad != nullptr);
    dev.jobs.Wait(bad);
    CHECK(bad->State() == JobState::Failed);

    // Enabling Upload my games while the local copy stays in library must NOT immediately re-upload.
    StreamingCloud sync_cloud;
    RemoteDevice pc(sync_cloud);
    const fs::path rom = pc.scratch.dir / "roms" / "Golden Sun.gba";
    Write(rom, std::string(128, 'G'), 1'800'000'200);
    pc.entries = {Game("gba:golden", "gba", rom)};
    pc.engine->SetUploadGames(true);
    REQUIRE(pc.engine->RunOnce({}, nullptr).ok);
    {
        std::lock_guard lock(sync_cloud.mutex);
        REQUIRE(sync_cloud.files.contains("games/gba/Golden Sun.gba"));
    }

    const JobPtr pc_refresh = pc.engine->RefreshRemoteGames();
    REQUIRE(pc_refresh != nullptr);
    pc.jobs.Wait(pc_refresh);
    REQUIRE(pc_refresh->State() == JobState::Done);
    RemoteGame golden;
    for (const RemoteGame& g : pc.engine->RemoteGames()) {
        if (g.name == "Golden Sun") {
            golden = g;
        }
    }
    REQUIRE(golden.paths.size() == 1);
    const JobPtr pc_del = pc.engine->StartDeleteRemoteGame(golden);
    REQUIRE(pc_del != nullptr);
    pc.jobs.Wait(pc_del);
    REQUIRE(pc_del->State() == JobState::Done);
    {
        std::lock_guard lock(sync_cloud.mutex);
        CHECK_FALSE(sync_cloud.files.contains("games/gba/Golden Sun.gba"));
    }

    REQUIRE(pc.engine->RunOnce({}, nullptr).ok);
    {
        std::lock_guard lock(sync_cloud.mutex);
        CHECK_FALSE(sync_cloud.files.contains("games/gba/Golden Sun.gba"));
    }
}
