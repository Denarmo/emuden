// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "download_queue.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace den::app {

DownloadEnqueueResult DownloadQueue::Enqueue(DownloadRecord item, bool front) {
    if (active_ && active_->key == item.key) {
        return {active_->uid, false, false};
    }
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (it->key == item.key) {
            bool moved = false;
            if (it->state == DownloadState::Paused) {
                it->state = DownloadState::Queued;
            }
            if (front && it != pending_.begin()) {
                DownloadRecord copy = std::move(*it);
                pending_.erase(it);
                pending_.insert(pending_.begin(), std::move(copy));
                moved = true;
            }
            ++revision_;
            return {front ? pending_.front().uid : it->uid, false, moved};
        }
    }
    std::erase_if(history_, [&](const DownloadRecord& h) { return h.key == item.key; });
    item.uid = next_uid_++;
    item.state = DownloadState::Queued;
    item.progress = -1.0f;
    item.bytes_done = 0;
    item.speed_bps = 0.0;
    item.cancelling = false;
    item.error.clear();
    if (item.status_text.empty()) {
        item.status_text = "Queued";
    }
    const std::uint64_t uid = item.uid;
    if (front) {
        pending_.insert(pending_.begin(), std::move(item));
    } else {
        pending_.push_back(std::move(item));
    }
    ++revision_;
    return {uid, true, front};
}

const DownloadRecord* DownloadQueue::NextToStart() const {
    if (active_ || queue_paused_) {
        return nullptr;
    }
    for (const DownloadRecord& item : pending_) {
        if (item.state == DownloadState::Queued) {
            return &item;
        }
    }
    return nullptr;
}

bool DownloadQueue::BeginActive(std::uint64_t uid) {
    if (active_) {
        return false;
    }
    const auto it = FindPendingIt(uid);
    if (it == pending_.end()) {
        return false;
    }
    DownloadRecord rec = std::move(*it);
    pending_.erase(it);
    rec.state = DownloadState::Downloading;
    rec.progress = -1.0f;
    rec.bytes_done = 0;
    rec.speed_bps = 0.0;
    rec.cancelling = false;
    rec.error.clear();
    rec.status_text = "Starting";
    active_ = std::move(rec);
    last_sample_bytes_ = 0;
    sample_accum_sec_ = 0.0;
    ++revision_;
    return true;
}

void DownloadQueue::UpdateActiveProgress(float progress, std::uint64_t bytes_done, std::uint64_t bytes_total,
                                         std::string status_text, bool cancelling) {
    if (!active_) {
        return;
    }
    if (bytes_total > 0) {
        active_->bytes_total = bytes_total;
    }
    if (progress >= 0.0f) {
        active_->progress = std::clamp(progress, 0.0f, 1.0f);
    }
    if (bytes_done > 0) {
        active_->bytes_done = bytes_total > 0 ? std::min(bytes_done, bytes_total) : bytes_done;
    } else if (active_->progress >= 0.0f && active_->bytes_total > 0) {
        active_->bytes_done =
            static_cast<std::uint64_t>(std::llround(static_cast<double>(active_->progress) *
                                                    static_cast<double>(active_->bytes_total)));
    }
    if (!status_text.empty()) {
        active_->status_text = std::move(status_text);
    }
    active_->cancelling = cancelling;
}

void DownloadQueue::TickSpeed(double dt_sec) {
    if (dt_sec <= 0.0) {
        return;
    }
    sample_accum_sec_ += std::min(dt_sec, 1.0);
    if (sample_accum_sec_ < SAMPLE_INTERVAL_SEC) {
        return;
    }
    const double elapsed = sample_accum_sec_;
    sample_accum_sec_ = 0.0;

    if (active_ && !active_->cancelling) {
        const std::uint64_t cur = active_->bytes_done;
        const std::uint64_t delta = cur >= last_sample_bytes_ ? (cur - last_sample_bytes_) : 0;
        last_sample_bytes_ = cur;
        total_session_bytes_ += delta;
        const double instant = static_cast<double>(delta) / elapsed;
        current_speed_bps_ = current_speed_bps_ > 0.0 ? (current_speed_bps_ * 0.45 + instant * 0.55) : instant;
        if (current_speed_bps_ < 1.0 && delta == 0) {
            current_speed_bps_ = 0.0;
        }
        active_->speed_bps = current_speed_bps_;
        if (current_speed_bps_ > peak_speed_bps_) {
            peak_speed_bps_ = current_speed_bps_;
        }
        PushSpeedSample(current_speed_bps_);
    } else {
        current_speed_bps_ = current_speed_bps_ > 1024.0 ? current_speed_bps_ * 0.35 : 0.0;
        if (active_) {
            active_->speed_bps = current_speed_bps_;
        }
        PushSpeedSample(0.0);
    }
}

void DownloadQueue::FinishActiveCompleted(std::string status_text) {
    if (!active_) {
        return;
    }
    DownloadRecord rec = std::move(*active_);
    active_.reset();
    if (rec.bytes_total > 0 && rec.bytes_done < rec.bytes_total) {
        total_session_bytes_ += (rec.bytes_total - rec.bytes_done);
        rec.bytes_done = rec.bytes_total;
    }
    rec.state = DownloadState::Completed;
    rec.progress = 1.0f;
    rec.speed_bps = 0.0;
    rec.cancelling = false;
    rec.error.clear();
    rec.status_text = status_text.empty() ? "Completed" : std::move(status_text);
    last_sample_bytes_ = 0;
    PushHistory(std::move(rec));
    ++revision_;
}

void DownloadQueue::FinishActiveFailed(std::string error) {
    if (!active_) {
        return;
    }
    DownloadRecord rec = std::move(*active_);
    active_.reset();
    rec.state = DownloadState::Failed;
    rec.speed_bps = 0.0;
    rec.cancelling = false;
    rec.error = error.empty() ? "Download failed." : std::move(error);
    rec.status_text = "Failed";
    last_sample_bytes_ = 0;
    PushHistory(std::move(rec));
    ++revision_;
}

void DownloadQueue::FinishActiveCancelled() {
    if (!active_) {
        return;
    }
    active_.reset();
    last_sample_bytes_ = 0;
    ++revision_;
}

void DownloadQueue::RequeueActive(DownloadState target_state, std::size_t insert_index) {
    if (!active_) {
        return;
    }
    DownloadRecord rec = std::move(*active_);
    active_.reset();
    rec.state = target_state == DownloadState::Paused ? DownloadState::Paused : DownloadState::Queued;
    rec.progress = -1.0f;
    rec.bytes_done = 0;
    rec.speed_bps = 0.0;
    rec.cancelling = false;
    rec.error.clear();
    rec.status_text = rec.state == DownloadState::Paused ? "Paused" : "Queued";
    const std::size_t clamped = std::min(insert_index, pending_.size());
    pending_.insert(pending_.begin() + static_cast<std::ptrdiff_t>(clamped), std::move(rec));
    last_sample_bytes_ = 0;
    ++revision_;
}

bool DownloadQueue::PausePending(std::uint64_t uid) {
    const auto it = FindPendingIt(uid);
    if (it == pending_.end() || it->state == DownloadState::Paused) {
        return false;
    }
    it->state = DownloadState::Paused;
    it->status_text = "Paused";
    ++revision_;
    return true;
}

bool DownloadQueue::ResumePending(std::uint64_t uid) {
    const auto it = FindPendingIt(uid);
    if (it == pending_.end()) {
        return false;
    }
    it->state = DownloadState::Queued;
    it->status_text = "Queued";
    queue_paused_ = false;
    ++revision_;
    return true;
}

bool DownloadQueue::MoveToTop(std::uint64_t uid) {
    const auto it = FindPendingIt(uid);
    if (it == pending_.end()) {
        return false;
    }
    DownloadRecord rec = std::move(*it);
    pending_.erase(it);
    rec.state = DownloadState::Queued;
    rec.status_text = "Queued";
    pending_.insert(pending_.begin(), std::move(rec));
    queue_paused_ = false;
    ++revision_;
    return true;
}

bool DownloadQueue::MoveUp(std::uint64_t uid) {
    const auto it = FindPendingIt(uid);
    if (it == pending_.end() || it == pending_.begin()) {
        return false;
    }
    std::iter_swap(it, it - 1);
    ++revision_;
    return true;
}

bool DownloadQueue::MoveDown(std::uint64_t uid) {
    const auto it = FindPendingIt(uid);
    if (it == pending_.end() || std::next(it) == pending_.end()) {
        return false;
    }
    std::iter_swap(it, std::next(it));
    ++revision_;
    return true;
}

bool DownloadQueue::RemovePendingOrHistory(std::uint64_t uid) {
    const auto pit = FindPendingIt(uid);
    if (pit != pending_.end()) {
        pending_.erase(pit);
        ++revision_;
        return true;
    }
    const std::size_t before = history_.size();
    std::erase_if(history_, [&](const DownloadRecord& h) { return h.uid == uid; });
    if (history_.size() != before) {
        ++revision_;
        return true;
    }
    return false;
}

bool DownloadQueue::RetryHistory(std::uint64_t uid) {
    for (auto it = history_.begin(); it != history_.end(); ++it) {
        if (it->uid == uid && it->state == DownloadState::Failed) {
            DownloadRecord rec = std::move(*it);
            history_.erase(it);
            rec.state = DownloadState::Queued;
            rec.progress = -1.0f;
            rec.bytes_done = 0;
            rec.speed_bps = 0.0;
            rec.cancelling = false;
            rec.error.clear();
            rec.status_text = "Queued";
            pending_.push_back(std::move(rec));
            queue_paused_ = false;
            ++revision_;
            return true;
        }
    }
    return false;
}

void DownloadQueue::PauseAll() {
    if (!queue_paused_) {
        queue_paused_ = true;
        ++revision_;
    }
}

void DownloadQueue::ResumeAll() {
    bool changed = queue_paused_;
    queue_paused_ = false;
    for (DownloadRecord& item : pending_) {
        if (item.state == DownloadState::Paused) {
            item.state = DownloadState::Queued;
            item.status_text = "Queued";
            changed = true;
        }
    }
    if (changed) {
        ++revision_;
    }
}

void DownloadQueue::ClearHistory() {
    if (!history_.empty()) {
        history_.clear();
        ++revision_;
    }
}

const DownloadRecord* DownloadQueue::FindActiveOrPending(std::string_view key) const {
    if (active_ && active_->key == key) {
        return &*active_;
    }
    for (const DownloadRecord& item : pending_) {
        if (item.key == key) {
            return &item;
        }
    }
    return nullptr;
}

const DownloadRecord* DownloadQueue::FindByUid(std::uint64_t uid) const {
    if (active_ && active_->uid == uid) {
        return &*active_;
    }
    for (const DownloadRecord& item : pending_) {
        if (item.uid == uid) {
            return &item;
        }
    }
    for (const DownloadRecord& item : history_) {
        if (item.uid == uid) {
            return &item;
        }
    }
    return nullptr;
}

int DownloadQueue::QueuePosition(std::string_view key) const {
    if (active_ && active_->key == key) {
        return 0;
    }
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        if (pending_[i].key == key) {
            return static_cast<int>(i) + 1;
        }
    }
    return -1;
}

std::uint64_t DownloadQueue::RemainingBytes() const {
    std::uint64_t total = 0;
    if (active_ && active_->bytes_total > active_->bytes_done) {
        total += active_->bytes_total - active_->bytes_done;
    }
    for (const DownloadRecord& item : pending_) {
        total += item.bytes_total;
    }
    return total;
}

double DownloadQueue::ActiveEtaSeconds() const {
    if (!active_ || active_->cancelling || current_speed_bps_ <= 1.0) {
        return -1.0;
    }
    if (active_->bytes_total <= active_->bytes_done) {
        return -1.0;
    }
    return static_cast<double>(active_->bytes_total - active_->bytes_done) / current_speed_bps_;
}

std::vector<DownloadRecord>::iterator DownloadQueue::FindPendingIt(std::uint64_t uid) {
    return std::find_if(pending_.begin(), pending_.end(), [&](const DownloadRecord& item) {
        return item.uid == uid;
    });
}

void DownloadQueue::PushSpeedSample(double sample_bps) {
    for (std::size_t i = 1; i < SPEED_HISTORY_LEN; ++i) {
        speed_history_[i - 1] = speed_history_[i];
    }
    speed_history_[SPEED_HISTORY_LEN - 1] = std::max(0.0, sample_bps);
}

void DownloadQueue::PushHistory(DownloadRecord item) {
    std::erase_if(history_, [&](const DownloadRecord& h) { return h.key == item.key; });
    history_.insert(history_.begin(), std::move(item));
    if (history_.size() > MAX_HISTORY) {
        history_.resize(MAX_HISTORY);
    }
}

std::string FormatSpeed(double bps) {
    if (bps < 1.0) {
        return "0 B/s";
    }
    constexpr double KB = 1024.0;
    constexpr double MB = 1024.0 * 1024.0;
    constexpr double GB = 1024.0 * 1024.0 * 1024.0;
    if (bps >= GB) {
        return std::format("{:.2f} GB/s", bps / GB);
    }
    if (bps >= MB) {
        return std::format("{:.1f} MB/s", bps / MB);
    }
    if (bps >= KB) {
        return std::format("{:.0f} KB/s", bps / KB);
    }
    return std::format("{:.0f} B/s", bps);
}

std::string FormatEta(double seconds) {
    if (seconds < 0.0 || !std::isfinite(seconds)) {
        return {};
    }
    const long long total = static_cast<long long>(std::ceil(seconds));
    if (total < 60) {
        return "< 1m";
    }
    const long long hours = total / 3600;
    const long long mins = (total % 3600) / 60;
    const long long secs = total % 60;
    if (hours > 0) {
        return std::format("{}h {}m", hours, mins);
    }
    if (mins >= 10) {
        return std::format("{}m", mins);
    }
    return std::format("{}m {}s", mins, secs);
}

} // namespace den::app
