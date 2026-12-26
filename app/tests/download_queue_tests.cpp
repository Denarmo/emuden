// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "download_queue.h"

using namespace den::app;

namespace {

DownloadRecord MakeItem(const std::string& key, const std::string& title, std::uint64_t total_bytes = 1000,
                        DownloadKind kind = DownloadKind::Game) {
    DownloadRecord rec;
    rec.key = key;
    rec.title = title;
    rec.kind = kind;
    rec.bytes_total = total_bytes;
    return rec;
}

} // namespace

TEST_CASE("DownloadQueue enqueues serially and deduplicates by key") {
    DownloadQueue q;
    const auto r1 = q.Enqueue(MakeItem("game:gba/a", "Alpha", 1024));
    REQUIRE(r1.added);
    CHECK(q.QueuePosition("game:gba/a") == 1);

    const auto dup = q.Enqueue(MakeItem("game:gba/a", "Alpha", 1024));
    CHECK_FALSE(dup.added);
    CHECK(dup.uid == r1.uid);
    CHECK(q.Pending().size() == 1);

    const auto r2 = q.Enqueue(MakeItem("game:nds/b", "Beta", 2048));
    REQUIRE(r2.added);
    CHECK(q.QueuePosition("game:nds/b") == 2);

    const DownloadRecord* next = q.NextToStart();
    REQUIRE(next != nullptr);
    CHECK(next->uid == r1.uid);

    REQUIRE(q.BeginActive(r1.uid));
    CHECK(q.QueuePosition("game:gba/a") == 0);
    CHECK(q.QueuePosition("game:nds/b") == 1);
    CHECK(q.NextToStart() == nullptr);

    // Duplicate while active does not re-queue.
    const auto dup_active = q.Enqueue(MakeItem("game:gba/a", "Alpha", 1024));
    CHECK_FALSE(dup_active.added);
    CHECK(dup_active.uid == r1.uid);
    CHECK(q.Pending().size() == 1);

    q.FinishActiveCompleted();
    REQUIRE_FALSE(q.Active().has_value());
    REQUIRE(q.History().size() == 1);
    CHECK(q.History().front().state == DownloadState::Completed);

    const DownloadRecord* next2 = q.NextToStart();
    REQUIRE(next2 != nullptr);
    CHECK(next2->uid == r2.uid);
}

TEST_CASE("DownloadQueue supports front insertion, reordering, pause, resume, and retry") {
    DownloadQueue q;
    const auto r1 = q.Enqueue(MakeItem("game:a", "A", 100));
    const auto r2 = q.Enqueue(MakeItem("game:b", "B", 200));
    const auto r3 = q.Enqueue(MakeItem("game:c", "C", 300));

    CHECK(q.MoveUp(r3.uid));
    CHECK(q.Pending()[1].uid == r3.uid);
    CHECK(q.MoveDown(r3.uid));
    CHECK(q.Pending()[2].uid == r3.uid);

    CHECK(q.PausePending(r1.uid));
    CHECK(q.NextToStart()->uid == r2.uid);

    CHECK(q.MoveToTop(r3.uid));
    CHECK(q.Pending()[0].uid == r3.uid);
    CHECK(q.Pending()[0].state == DownloadState::Queued);

    q.PauseAll();
    CHECK(q.QueuePaused());
    CHECK(q.NextToStart() == nullptr);

    CHECK(q.ResumePending(r1.uid));
    CHECK_FALSE(q.QueuePaused());
    CHECK(q.FindByUid(r1.uid)->state == DownloadState::Queued);

    // Simulate active preemption: put active back at index 1 behind promoted item.
    REQUIRE(q.BeginActive(r3.uid));
    q.RequeueActive(DownloadState::Queued, 1);
    REQUIRE(q.Pending().size() == 3);
    CHECK(q.Pending()[1].uid == r3.uid);

    // Failing then retrying puts the item back at the tail.
    REQUIRE(q.BeginActive(r1.uid));
    q.FinishActiveFailed("network down");
    REQUIRE(q.History().size() == 1);
    CHECK(q.History().front().state == DownloadState::Failed);
    CHECK(q.RetryHistory(r1.uid));
    CHECK(q.History().empty());
    CHECK(q.Pending().back().uid == r1.uid);

    // Cancelled active items do not pollute history.
    REQUIRE(q.BeginActive(r2.uid));
    q.FinishActiveCancelled();
    CHECK(q.History().empty());

    // Re-enqueueing replaces stale history entry with same key.
    REQUIRE(q.BeginActive(r3.uid));
    q.FinishActiveCompleted();
    REQUIRE(q.History().size() == 1);
    const auto again = q.Enqueue(MakeItem("game:c", "C", 300));
    CHECK(again.added);
    CHECK(q.History().empty());
}

TEST_CASE("DownloadQueue tracks bytes, speed history, ETA, and formatting") {
    DownloadQueue q;
    const auto r1 = q.Enqueue(MakeItem("game:big", "Big", 10 * 1024 * 1024));
    q.Enqueue(MakeItem("plugin:p1", "Plugin", 2 * 1024 * 1024, DownloadKind::PluginUpdate));
    REQUIRE(q.BeginActive(r1.uid));

    q.UpdateActiveProgress(0.25f, 0, 0, "Downloading", false);
    CHECK(q.Active()->bytes_done == static_cast<std::uint64_t>(2.5 * 1024 * 1024));
    CHECK(q.RemainingBytes() == static_cast<std::uint64_t>(9.5 * 1024 * 1024));

    q.TickSpeed(0.5);
    CHECK(q.CurrentSpeedBps() > 0.0);
    CHECK(q.PeakSpeedBps() == q.CurrentSpeedBps());
    CHECK(q.TotalSessionBytes() == static_cast<std::uint64_t>(2.5 * 1024 * 1024));
    CHECK(q.SpeedHistory().back() > 0.0);
    CHECK(q.ActiveEtaSeconds() > 0.0);

    CHECK(FormatSpeed(0.0) == "0 B/s");
    CHECK(FormatSpeed(2048.0) == "2 KB/s");
    CHECK(FormatSpeed(2.5 * 1024.0 * 1024.0) == "2.5 MB/s");
    CHECK(FormatEta(-1.0).empty());
    CHECK(FormatEta(12.0) == "< 1m");
    CHECK(FormatEta(135.0) == "2m 15s");
    CHECK(FormatEta(3900.0) == "1h 5m");
}
