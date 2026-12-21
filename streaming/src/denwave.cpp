// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/streaming/denwave.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define DENWAVE_HAS_NEON 1
#else
#define DENWAVE_HAS_NEON 0
#endif

namespace den::streaming {

namespace {

constexpr std::array<std::uint8_t, 4> kMagic = {'D', 'W', 'V', '1'};
constexpr int kTileSize = 32;
constexpr int kTilePixels = kTileSize * kTileSize;
constexpr int kMaxMv = 16;
constexpr std::size_t kHeaderBaseSize = 20;
constexpr int kRiceEscapeLimit = 16;

constexpr std::uint8_t kFlagKeyframe = 0x01u;
constexpr std::uint8_t kFlagLossless = 0x02u;

enum TileMode : std::uint8_t {
    kModeSkip = 0,
    kModeIntra = 1,
    kModeDeltaZero = 2,
    kModeInterMv = 3,
};

struct SubbandDesc {
    int x0;
    int y0;
    int w;
    int h;
    int idx_bits; // log2(w * h)
    int level;    // 0=LL3, 1=L3, 2=L2, 3=L1_HV, 4=L1_HH
};

// 10 subbands partitioning a 32x32 3-level wavelet tile (total = 1024 coeffs).
constexpr std::array<SubbandDesc, 10> kSubbands = {{
    {0, 0, 4, 4, 4, 0},     // 0: LL3 (16)
    {4, 0, 4, 4, 4, 1},     // 1: HL3 (16)
    {0, 4, 4, 4, 4, 1},     // 2: LH3 (16)
    {4, 4, 4, 4, 4, 1},     // 3: HH3 (16)
    {8, 0, 8, 8, 6, 2},     // 4: HL2 (64)
    {0, 8, 8, 8, 6, 2},     // 5: LH2 (64)
    {8, 8, 8, 8, 6, 2},     // 6: HH2 (64)
    {16, 0, 16, 16, 8, 3},  // 7: HL1 (256)
    {0, 16, 16, 16, 8, 3},  // 8: LH1 (256)
    {16, 16, 16, 16, 8, 4}, // 9: HH1 (256)
}};

struct QuantTable {
    std::array<int, 10> luma{};
    std::array<int, 10> chroma{};
};

QuantTable BuildQuantTable(int q_index) {
    QuantTable qt;
    if (q_index <= 0) {
        qt.luma.fill(1);
        qt.chroma.fill(1);
        return qt;
    }
    const int q = std::clamp(q_index, 1, 32);
    // Keep LL3 lossless up to q=12 so tile borders never show step seams.
    const int y_ll3 = q <= 12 ? 1 : 2;
    const int y_l3 = std::max(1, (q + 1) / 4);
    const int y_l2 = std::max(1, (q + 1) / 2);
    const int y_l1 = std::max(1, q);
    const int y_hh1 = std::max(1, (q * 3) / 2);

    // 4:4:4 chroma stays sharp for text while gently trimming fine high-frequency chroma noise.
    const int c_ll3 = q <= 10 ? 1 : 2;
    const int c_l3 = std::max(1, (q + 1) / 3);
    const int c_l2 = std::max(1, (q * 2 + 1) / 3);
    const int c_l1 = std::max(1, (q * 5) / 4);
    const int c_hh1 = std::max(1, (q * 7) / 4);

    for (std::size_t i = 0; i < kSubbands.size(); ++i) {
        switch (kSubbands[i].level) {
        case 0:
            qt.luma[i] = y_ll3;
            qt.chroma[i] = c_ll3;
            break;
        case 1:
            qt.luma[i] = y_l3;
            qt.chroma[i] = c_l3;
            break;
        case 2:
            qt.luma[i] = y_l2;
            qt.chroma[i] = c_l2;
            break;
        case 3:
            qt.luma[i] = y_l1;
            qt.chroma[i] = c_l1;
            break;
        case 4:
        default:
            qt.luma[i] = y_hh1;
            qt.chroma[i] = c_hh1;
            break;
        }
    }
    return qt;
}

inline int QuantizeCoeff(int v, int step) {
    if (step <= 1 || v == 0) {
        return v;
    }
    // Slight dead-zone trims noise without smearing strong text edges.
    return v / step;
}

inline int DequantizeCoeff(int qv, int step) {
    if (step <= 1 || qv == 0) {
        return qv;
    }
    const int half = step >> 1;
    return qv > 0 ? (qv * step + half) : (qv * step - half);
}

inline std::uint8_t ClampU8(int v) {
    return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

void WriteLe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void WriteLe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

std::uint16_t ReadLe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t ReadLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

// --- Fast Bitstream Writer & Reader -------------------------------------------------------------

class BitWriter {
public:
    explicit BitWriter(std::vector<std::uint8_t>& out) : out_(out) {}

    inline void WriteBits(std::uint32_t val, int count) {
        buf_ |= (static_cast<std::uint64_t>(val) & ((1ULL << count) - 1ULL)) << bits_;
        bits_ += count;
        while (bits_ >= 8) {
            out_.push_back(static_cast<std::uint8_t>(buf_ & 0xFFu));
            buf_ >>= 8;
            bits_ -= 8;
        }
    }

    inline void WriteRice(std::uint32_t val, int k) {
        const std::uint32_t q = val >> k;
        if (q < static_cast<std::uint32_t>(kRiceEscapeLimit)) {
            // q zero-bits followed by a single 1-bit, then k remainder bits.
            WriteBits(1u << q, static_cast<int>(q) + 1);
            if (k > 0) {
                WriteBits(val, k);
            }
        } else {
            // Escape: 16 zero-bits + 16-bit raw unsigned payload (bounds max symbol to 32 bits).
            WriteBits(0u, kRiceEscapeLimit);
            WriteBits(std::min<std::uint32_t>(val, 65535u), 16);
        }
    }

    void Flush() {
        if (bits_ > 0) {
            out_.push_back(static_cast<std::uint8_t>(buf_ & 0xFFu));
            buf_ = 0;
            bits_ = 0;
        }
    }

private:
    std::vector<std::uint8_t>& out_;
    std::uint64_t buf_ = 0;
    int bits_ = 0;
};

class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

    inline bool ReadBits(int count, std::uint32_t& out) {
        while (bits_ < count) {
            if (pos_ >= size_) {
                return false;
            }
            buf_ |= static_cast<std::uint64_t>(data_[pos_++]) << bits_;
            bits_ += 8;
        }
        out = static_cast<std::uint32_t>(buf_ & ((1ULL << count) - 1ULL));
        buf_ >>= count;
        bits_ -= count;
        return true;
    }

    inline bool ReadRice(int k, std::uint32_t& out) {
        int q = 0;
        while (q < kRiceEscapeLimit) {
            std::uint32_t b = 0;
            if (!ReadBits(1, b)) {
                return false;
            }
            if (b != 0) {
                if (k > 0) {
                    std::uint32_t rem = 0;
                    if (!ReadBits(k, rem)) {
                        return false;
                    }
                    out = (static_cast<std::uint32_t>(q) << k) | rem;
                } else {
                    out = static_cast<std::uint32_t>(q);
                }
                return true;
            }
            ++q;
        }
        // Escape prefix (16 consecutive zeros): read 16-bit raw unsigned value.
        return ReadBits(16, out);
    }

private:
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t pos_ = 0;
    std::uint64_t buf_ = 0;
    int bits_ = 0;
};

// --- Reversible 2D Integer CDF 5/3 Lifting Wavelet (32x32 tile, 3 levels) -----------------------

inline void ForwardCdf53_1D(const std::int16_t* in, std::int16_t* out, int n) {
    const int half = n >> 1;
    std::int16_t s[16];
    std::int16_t d[16];
    for (int i = 0; i < half; ++i) {
        s[i] = in[i * 2];
        d[i] = in[i * 2 + 1];
    }
    for (int i = 0; i < half - 1; ++i) {
        d[i] = static_cast<std::int16_t>(d[i] - ((static_cast<int>(s[i]) + static_cast<int>(s[i + 1])) >> 1));
    }
    d[half - 1] = static_cast<std::int16_t>(d[half - 1] - s[half - 1]);

    s[0] = static_cast<std::int16_t>(s[0] + ((static_cast<int>(d[0]) * 2 + 2) >> 2));
    for (int i = 1; i < half; ++i) {
        s[i] = static_cast<std::int16_t>(s[i] + ((static_cast<int>(d[i - 1]) + static_cast<int>(d[i]) + 2) >> 2));
    }
    for (int i = 0; i < half; ++i) {
        out[i] = s[i];
        out[half + i] = d[i];
    }
}

inline void InverseCdf53_1D(const std::int16_t* in, std::int16_t* out, int n) {
    const int half = n >> 1;
    std::int16_t s[16];
    std::int16_t d[16];
    for (int i = 0; i < half; ++i) {
        s[i] = in[i];
        d[i] = in[half + i];
    }
    s[0] = static_cast<std::int16_t>(s[0] - ((static_cast<int>(d[0]) * 2 + 2) >> 2));
    for (int i = 1; i < half; ++i) {
        s[i] = static_cast<std::int16_t>(s[i] - ((static_cast<int>(d[i - 1]) + static_cast<int>(d[i]) + 2) >> 2));
    }
    for (int i = 0; i < half - 1; ++i) {
        d[i] = static_cast<std::int16_t>(d[i] + ((static_cast<int>(s[i]) + static_cast<int>(s[i + 1])) >> 1));
    }
    d[half - 1] = static_cast<std::int16_t>(d[half - 1] + s[half - 1]);

    for (int i = 0; i < half; ++i) {
        out[i * 2] = s[i];
        out[i * 2 + 1] = d[i];
    }
}

void ForwardDwt2D_3Level(std::int16_t tile[kTilePixels]) {
    std::int16_t tmp[kTileSize];
    std::int16_t col_in[kTileSize];
    std::int16_t col_out[kTileSize];
    for (int n = kTileSize; n >= 8; n >>= 1) {
        for (int y = 0; y < n; ++y) {
            std::int16_t* row = tile + y * kTileSize;
            ForwardCdf53_1D(row, tmp, n);
            std::memcpy(row, tmp, static_cast<std::size_t>(n) * sizeof(std::int16_t));
        }
        for (int x = 0; x < n; ++x) {
            for (int y = 0; y < n; ++y) {
                col_in[y] = tile[y * kTileSize + x];
            }
            ForwardCdf53_1D(col_in, col_out, n);
            for (int y = 0; y < n; ++y) {
                tile[y * kTileSize + x] = col_out[y];
            }
        }
    }
}

void InverseDwt2D_3Level(std::int16_t tile[kTilePixels]) {
    std::int16_t tmp[kTileSize];
    std::int16_t col_in[kTileSize];
    std::int16_t col_out[kTileSize];
    for (int n = 8; n <= kTileSize; n <<= 1) {
        for (int x = 0; x < n; ++x) {
            for (int y = 0; y < n; ++y) {
                col_in[y] = tile[y * kTileSize + x];
            }
            InverseCdf53_1D(col_in, col_out, n);
            for (int y = 0; y < n; ++y) {
                tile[y * kTileSize + x] = col_out[y];
            }
        }
        for (int y = 0; y < n; ++y) {
            std::int16_t* row = tile + y * kTileSize;
            InverseCdf53_1D(row, tmp, n);
            std::memcpy(row, tmp, static_cast<std::size_t>(n) * sizeof(std::int16_t));
        }
    }
}

// --- Subband Entropy Coding (10-bit CBP + last_nz + zero-run + Rice) ----------------------------

void EncodePlaneSubbands(std::int16_t tile[kTilePixels],
                         const std::array<int, 10>& steps,
                         BitWriter& bw) {
    std::int16_t qbuf[256];
    std::uint32_t cbp = 0;
    std::array<int, 10> last_nz{};
    std::array<int, 10> rice_k{};

    // Pass 1: quantize in-place (for exact closed-loop dequant) and detect non-zero subbands.
    for (std::size_t s = 0; s < kSubbands.size(); ++s) {
        const SubbandDesc& sb = kSubbands[s];
        const int step = steps[s];
        int last = -1;
        int sum_abs = 0;
        int nz_cnt = 0;
        int idx = 0;
        for (int dy = 0; dy < sb.h; ++dy) {
            std::int16_t* row = tile + (sb.y0 + dy) * kTileSize + sb.x0;
            for (int dx = 0; dx < sb.w; ++dx, ++idx) {
                const int qv = QuantizeCoeff(row[dx], step);
                row[dx] = static_cast<std::int16_t>(qv);
                if (qv != 0) {
                    last = idx;
                    sum_abs += std::abs(qv);
                    ++nz_cnt;
                }
            }
        }
        if (last >= 0) {
            cbp |= (1u << s);
            last_nz[s] = last;
            const int avg = sum_abs / std::max(1, nz_cnt);
            rice_k[s] = avg <= 2 ? 0 : (avg <= 5 ? 1 : (avg <= 12 ? 2 : 3));
        }
    }

    bw.WriteBits(cbp, 10);
    if (cbp == 0) {
        return;
    }

    for (std::size_t s = 0; s < kSubbands.size(); ++s) {
        if ((cbp & (1u << s)) == 0) {
            continue;
        }
        const SubbandDesc& sb = kSubbands[s];
        const int last = last_nz[s];
        const int k = rice_k[s];
        bw.WriteBits(static_cast<std::uint32_t>(k), 2);
        bw.WriteBits(static_cast<std::uint32_t>(last), sb.idx_bits);

        int idx = 0;
        for (int dy = 0; dy < sb.h; ++dy) {
            const std::int16_t* row = tile + (sb.y0 + dy) * kTileSize + sb.x0;
            for (int dx = 0; dx < sb.w; ++dx, ++idx) {
                qbuf[idx] = row[dx];
            }
        }

        int i = 0;
        while (i <= last) {
            int run = 0;
            while (i + run <= last && qbuf[i + run] == 0) {
                ++run;
            }
            bw.WriteRice(static_cast<std::uint32_t>(run), 1);
            i += run;
            const int qv = qbuf[i++];
            const std::uint32_t mag = static_cast<std::uint32_t>(std::abs(qv) - 1);
            bw.WriteRice(mag, k);
            bw.WriteBits(qv < 0 ? 1u : 0u, 1);
        }
    }

    // Closed-loop dequantize in-place so the encoder's inverse DWT matches the decoder bit-for-bit.
    for (std::size_t s = 0; s < kSubbands.size(); ++s) {
        const int step = steps[s];
        if (step <= 1 || (cbp & (1u << s)) == 0) {
            continue;
        }
        const SubbandDesc& sb = kSubbands[s];
        for (int dy = 0; dy < sb.h; ++dy) {
            std::int16_t* row = tile + (sb.y0 + dy) * kTileSize + sb.x0;
            for (int dx = 0; dx < sb.w; ++dx) {
                row[dx] = static_cast<std::int16_t>(DequantizeCoeff(row[dx], step));
            }
        }
    }
}

bool DecodePlaneSubbands(std::int16_t tile[kTilePixels],
                         const std::array<int, 10>& steps,
                         BitReader& br,
                         bool& out_all_zero) {
    std::uint32_t cbp = 0;
    if (!br.ReadBits(10, cbp)) {
        return false;
    }
    if (cbp == 0) {
        out_all_zero = true;
        return true;
    }
    out_all_zero = false;
    std::memset(tile, 0, kTilePixels * sizeof(std::int16_t));

    std::int16_t qbuf[256];
    for (std::size_t s = 0; s < kSubbands.size(); ++s) {
        if ((cbp & (1u << s)) == 0) {
            continue;
        }
        const SubbandDesc& sb = kSubbands[s];
        const int n = sb.w * sb.h;
        std::uint32_t k_u = 0;
        std::uint32_t last_u = 0;
        if (!br.ReadBits(2, k_u) || !br.ReadBits(sb.idx_bits, last_u)) {
            return false;
        }
        const int k = static_cast<int>(k_u);
        const int last = static_cast<int>(last_u);
        if (last >= n) {
            return false;
        }
        std::memset(qbuf, 0, static_cast<std::size_t>(n) * sizeof(std::int16_t));

        int i = 0;
        while (i <= last) {
            std::uint32_t run = 0;
            std::uint32_t mag = 0;
            std::uint32_t sign = 0;
            if (!br.ReadRice(1, run)) {
                return false;
            }
            if (run > static_cast<std::uint32_t>(last - i)) {
                return false;
            }
            i += static_cast<int>(run);
            if (!br.ReadRice(k, mag) || !br.ReadBits(1, sign)) {
                return false;
            }
            const int v = static_cast<int>(mag) + 1;
            qbuf[i++] = static_cast<std::int16_t>(sign != 0 ? -v : v);
        }

        const int step = steps[s];
        int idx = 0;
        for (int dy = 0; dy < sb.h; ++dy) {
            std::int16_t* row = tile + (sb.y0 + dy) * kTileSize + sb.x0;
            for (int dx = 0; dx < sb.w; ++dx, ++idx) {
                row[dx] = static_cast<std::int16_t>(DequantizeCoeff(qbuf[idx], step));
            }
        }
    }
    return true;
}

// --- Persistent Reusable Worker Thread Pool -----------------------------------------------------

class SliceThreadPool {
public:
    explicit SliceThreadPool(int thread_count) {
        const int workers = std::max(0, thread_count - 1);
        workers_.reserve(static_cast<std::size_t>(workers));
        for (int i = 0; i < workers; ++i) {
            workers_.emplace_back([this, idx = i + 1] { WorkerLoop(idx); });
        }
    }

    ~SliceThreadPool() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
            ++gen_;
        }
        cv_start_.notify_all();
        for (std::thread& t : workers_) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    int ThreadCount() const {
        return static_cast<int>(workers_.size()) + 1;
    }

    void Run(int task_count, const std::function<void(int)>& fn) {
        if (task_count <= 1 || workers_.empty()) {
            for (int i = 0; i < task_count; ++i) {
                fn(i);
            }
            return;
        }
        const int active_workers = std::min<int>(static_cast<int>(workers_.size()), task_count - 1);
        {
            std::lock_guard lock(mu_);
            fn_ = &fn;
            task_count_ = task_count;
            remaining_ = active_workers;
            ++gen_;
        }
        cv_start_.notify_all();

        // Calling thread executes its own share (tasks where idx == 0 mod total_threads).
        const int stride = active_workers + 1;
        for (int t = 0; t < task_count; t += stride) {
            fn(t);
        }

        std::unique_lock lock(mu_);
        cv_done_.wait(lock, [&] { return remaining_ == 0; });
        fn_ = nullptr;
    }

private:
    void WorkerLoop(int worker_idx) {
        std::uint64_t seen_gen = 0;
        while (true) {
            const std::function<void(int)>* job = nullptr;
            int count = 0;
            int stride = 1;
            {
                std::unique_lock lock(mu_);
                cv_start_.wait(lock, [&] { return stop_ || gen_ != seen_gen; });
                if (stop_) {
                    return;
                }
                seen_gen = gen_;
                if (worker_idx >= task_count_) {
                    continue;
                }
                job = fn_;
                count = task_count_;
                stride = std::min<int>(static_cast<int>(workers_.size()) + 1, count);
            }
            if (job) {
                for (int t = worker_idx; t < count; t += stride) {
                    (*job)(t);
                }
            }
            {
                std::lock_guard lock(mu_);
                if (--remaining_ == 0) {
                    cv_done_.notify_one();
                }
            }
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_start_;
    std::condition_variable cv_done_;
    const std::function<void(int)>* fn_ = nullptr;
    int task_count_ = 0;
    int remaining_ = 0;
    std::uint64_t gen_ = 0;
    bool stop_ = false;
};

// --- Color Space Helpers (Reversible YCoCg-R 4:4:4) ---------------------------------------------

inline void ConvertTileToYCoCg(const std::uint8_t* src,
                               int stride_bytes,
                               DenWavePixelOrder order,
                               int width,
                               int height,
                               int x0,
                               int y0,
                               std::int16_t out_y[kTilePixels],
                               std::int16_t out_co[kTilePixels],
                               std::int16_t out_cg[kTilePixels]) {
    const int r_off = (order == DenWavePixelOrder::Rgba) ? 0 : 2;
    const int b_off = (order == DenWavePixelOrder::Rgba) ? 2 : 0;
    for (int dy = 0; dy < kTileSize; ++dy) {
        const int sy = std::min(y0 + dy, height - 1);
        const std::uint8_t* row = src + static_cast<std::size_t>(sy) * static_cast<std::size_t>(stride_bytes);
        std::int16_t* py = out_y + dy * kTileSize;
        std::int16_t* pco = out_co + dy * kTileSize;
        std::int16_t* pcg = out_cg + dy * kTileSize;
        for (int dx = 0; dx < kTileSize; ++dx) {
            const int sx = std::min(x0 + dx, width - 1);
            const std::uint8_t* px = row + sx * 4;
            const int r = px[r_off];
            const int g = px[1];
            const int b = px[b_off];
            const int co = r - b;
            const int t = b + (co >> 1);
            const int cg = g - t;
            const int y = t + (cg >> 1);
            py[dx] = static_cast<std::int16_t>(y);
            pco[dx] = static_cast<std::int16_t>(co);
            pcg[dx] = static_cast<std::int16_t>(cg);
        }
    }
}

inline void ConvertTileYCoCgToRgba(const std::int16_t* in_y,
                                   const std::int16_t* in_co,
                                   const std::int16_t* in_cg,
                                   int plane_stride,
                                   int width,
                                   int height,
                                   int x0,
                                   int y0,
                                   std::uint8_t* dst_rgba) {
    const int copy_w = std::min(kTileSize, width - x0);
    const int copy_h = std::min(kTileSize, height - y0);
    const std::size_t dst_stride = static_cast<std::size_t>(width) * 4u;

    for (int dy = 0; dy < copy_h; ++dy) {
        const std::size_t p_off =
            static_cast<std::size_t>(y0 + dy) * static_cast<std::size_t>(plane_stride) + static_cast<std::size_t>(x0);
        const std::int16_t* py = in_y + p_off;
        const std::int16_t* pco = in_co + p_off;
        const std::int16_t* pcg = in_cg + p_off;
        std::uint8_t* out = dst_rgba + static_cast<std::size_t>(y0 + dy) * dst_stride + static_cast<std::size_t>(x0) * 4u;

        int dx = 0;
#if DENWAVE_HAS_NEON
        const uint8x8_t alpha_v = vdup_n_u8(255);
        for (; dx + 8 <= copy_w; dx += 8) {
            const int16x8_t yv = vld1q_s16(py + dx);
            const int16x8_t cov = vld1q_s16(pco + dx);
            const int16x8_t cgv = vld1q_s16(pcg + dx);
            const int16x8_t tv = vsubq_s16(yv, vshrq_n_s16(cgv, 1));
            const int16x8_t gv = vaddq_s16(cgv, tv);
            const int16x8_t bv = vsubq_s16(tv, vshrq_n_s16(cov, 1));
            const int16x8_t rv = vaddq_s16(bv, cov);
            uint8x8x4_t rgba;
            rgba.val[0] = vqmovun_s16(rv);
            rgba.val[1] = vqmovun_s16(gv);
            rgba.val[2] = vqmovun_s16(bv);
            rgba.val[3] = alpha_v;
            vst4_u8(out + dx * 4, rgba);
        }
#endif
        for (; dx < copy_w; ++dx) {
            const int y = py[dx];
            const int co = pco[dx];
            const int cg = pcg[dx];
            const int t = y - (cg >> 1);
            const int g = cg + t;
            const int b = t - (co >> 1);
            const int r = b + co;
            out[dx * 4 + 0] = ClampU8(r);
            out[dx * 4 + 1] = ClampU8(g);
            out[dx * 4 + 2] = ClampU8(b);
            out[dx * 4 + 3] = 255;
        }
    }
}

inline int SubsampledLumaSad(const std::int16_t cur_y[kTilePixels],
                             const std::int16_t* ref_y,
                             int padded_w,
                             int width,
                             int height,
                             int rx0,
                             int ry0) {
    int sad = 0;
    for (int dy = 0; dy < kTileSize; dy += 2) {
        const int ry = std::clamp(ry0 + dy, 0, height - 1);
        const std::int16_t* rrow = ref_y + static_cast<std::size_t>(ry) * static_cast<std::size_t>(padded_w);
        const std::int16_t* crow = cur_y + dy * kTileSize;
        for (int dx = 0; dx < kTileSize; dx += 2) {
            const int rx = std::clamp(rx0 + dx, 0, width - 1);
            sad += std::abs(static_cast<int>(crow[dx]) - static_cast<int>(rrow[rx]));
        }
    }
    return sad;
}

inline void LoadRefTile(const std::int16_t* ref_plane,
                        int padded_w,
                        int width,
                        int height,
                        int rx0,
                        int ry0,
                        std::int16_t out[kTilePixels]) {
    const bool interior = (rx0 >= 0 && ry0 >= 0 && rx0 + kTileSize <= width && ry0 + kTileSize <= height);
    if (interior) {
        for (int dy = 0; dy < kTileSize; ++dy) {
            std::memcpy(out + dy * kTileSize,
                        ref_plane + static_cast<std::size_t>(ry0 + dy) * static_cast<std::size_t>(padded_w) +
                            static_cast<std::size_t>(rx0),
                        kTileSize * sizeof(std::int16_t));
        }
        return;
    }
    for (int dy = 0; dy < kTileSize; ++dy) {
        const int ry = std::clamp(ry0 + dy, 0, height - 1);
        const std::int16_t* rrow = ref_plane + static_cast<std::size_t>(ry) * static_cast<std::size_t>(padded_w);
        std::int16_t* drow = out + dy * kTileSize;
        for (int dx = 0; dx < kTileSize; ++dx) {
            drow[dx] = rrow[std::clamp(rx0 + dx, 0, width - 1)];
        }
    }
}

inline void StoreTileToPlane(const std::int16_t in[kTilePixels],
                             std::int16_t* dst_plane,
                             int padded_w,
                             int x0,
                             int y0) {
    for (int dy = 0; dy < kTileSize; ++dy) {
        std::memcpy(dst_plane + static_cast<std::size_t>(y0 + dy) * static_cast<std::size_t>(padded_w) +
                        static_cast<std::size_t>(x0),
                    in + dy * kTileSize, kTileSize * sizeof(std::int16_t));
    }
}

int DefaultThreadCount(int requested) {
    if (requested > 0) {
        return std::clamp(requested, 1, 16);
    }
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) {
        return 4;
    }
    return std::clamp(static_cast<int>(hw >= 8 ? 8 : hw), 1, 8);
}

} // namespace

// --- DenWaveEncoder -----------------------------------------------------------------------------

struct DenWaveEncoder::Impl {
    DenWaveConfig cfg{};
    int tile_cols = 0;
    int tile_rows = 0;
    int padded_w = 0;
    int padded_h = 0;
    std::vector<std::int16_t> prev_y, prev_co, prev_cg;
    std::vector<std::int16_t> curr_y, curr_co, curr_cg;
    bool has_prev = false;
    std::uint32_t frame_seq = 0;
    double rc_q = 4.0;
    std::atomic<int> target_bitrate_kbps{80000};
    std::unique_ptr<SliceThreadPool> pool;
    std::vector<std::vector<std::uint8_t>> slice_bufs;

    struct SliceCounters {
        int skipped = 0;
        int intra = 0;
        int delta = 0;
        int inter_mv = 0;
    };

    void EncodeSlice(int slice_idx,
                     int slice_count,
                     const std::uint8_t* pixels,
                     int stride_bytes,
                     DenWavePixelOrder order,
                     bool is_keyframe,
                     int q_index,
                     const QuantTable& qt,
                     SliceCounters& counters) {
        std::vector<std::uint8_t>& out = slice_bufs[static_cast<std::size_t>(slice_idx)];
        out.clear();
        BitWriter bw(out);

        const int row_start = (tile_rows * slice_idx) / slice_count;
        const int row_end = (tile_rows * (slice_idx + 1)) / slice_count;
        const int skip_tol = (q_index <= 0) ? 0 : (q_index <= 3 ? 1 : (q_index <= 8 ? 2 : 3));
        const int ir_period = cfg.intra_refresh_period;

        std::int16_t src_y[kTilePixels], src_co[kTilePixels], src_cg[kTilePixels];
        std::int16_t ref_y[kTilePixels], ref_co[kTilePixels], ref_cg[kTilePixels];
        std::int16_t work_y[kTilePixels], work_co[kTilePixels], work_cg[kTilePixels];

        for (int ty = row_start; ty < row_end; ++ty) {
            int pred_mvx = 0;
            int pred_mvy = 0;
            const int y0 = ty * kTileSize;
            for (int tx = 0; tx < tile_cols; ++tx) {
                const int x0 = tx * kTileSize;
                ConvertTileToYCoCg(pixels, stride_bytes, order, cfg.width, cfg.height, x0, y0, src_y, src_co, src_cg);

                const bool force_ir =
                    !is_keyframe && ir_period > 0 && (((tx + static_cast<int>(frame_seq)) % ir_period) == 0);

                TileMode mode = kModeIntra;
                int best_mvx = 0;
                int best_mvy = 0;

                if (!is_keyframe && has_prev && !force_ir) {
                    LoadRefTile(prev_y.data(), padded_w, cfg.width, cfg.height, x0, y0, ref_y);
                    LoadRefTile(prev_co.data(), padded_w, cfg.width, cfg.height, x0, y0, ref_co);
                    LoadRefTile(prev_cg.data(), padded_w, cfg.width, cfg.height, x0, y0, ref_cg);

                    bool can_skip = true;
                    for (int i = 0; i < kTilePixels; ++i) {
                        if (std::abs(static_cast<int>(src_y[i]) - static_cast<int>(ref_y[i])) > skip_tol ||
                            std::abs(static_cast<int>(src_co[i]) - static_cast<int>(ref_co[i])) > skip_tol * 2 ||
                            std::abs(static_cast<int>(src_cg[i]) - static_cast<int>(ref_cg[i])) > skip_tol * 2) {
                            can_skip = false;
                            break;
                        }
                    }

                    if (can_skip) {
                        mode = kModeSkip;
                        pred_mvx = 0;
                        pred_mvy = 0;
                    } else {
                        const int zero_sad =
                            SubsampledLumaSad(src_y, prev_y.data(), padded_w, cfg.width, cfg.height, x0, y0);
                        int best_sad = zero_sad;
                        best_mvx = 0;
                        best_mvy = 0;

                        auto try_mv = [&](int mx, int my) {
                            mx = std::clamp(mx, -kMaxMv, kMaxMv);
                            my = std::clamp(my, -kMaxMv, kMaxMv);
                            const int s = SubsampledLumaSad(src_y, prev_y.data(), padded_w, cfg.width, cfg.height,
                                                            x0 + mx, y0 + my);
                            if (s < best_sad) {
                                best_sad = s;
                                best_mvx = mx;
                                best_mvy = my;
                            }
                        };

                        // Only run diamond motion search when zero-motion residual is non-trivial.
                        if (zero_sad > 512) {
                            if (pred_mvx != 0 || pred_mvy != 0) {
                                try_mv(pred_mvx, pred_mvy);
                            }
                            for (int step : {8, 4, 2, 1}) {
                                const int cx = best_mvx;
                                const int cy = best_mvy;
                                try_mv(cx - step, cy);
                                try_mv(cx + step, cy);
                                try_mv(cx, cy - step);
                                try_mv(cx, cy + step);
                            }
                        }

                        // Compare against intra variance around mean luma (2x2 subsampled).
                        int mean_y = 0;
                        for (int dy = 0; dy < kTileSize; dy += 2) {
                            for (int dx = 0; dx < kTileSize; dx += 2) {
                                mean_y += src_y[dy * kTileSize + dx];
                            }
                        }
                        mean_y >>= 8;
                        int intra_sad = 0;
                        for (int dy = 0; dy < kTileSize; dy += 2) {
                            for (int dx = 0; dx < kTileSize; dx += 2) {
                                intra_sad += std::abs(static_cast<int>(src_y[dy * kTileSize + dx]) - mean_y);
                            }
                        }

                        if ((best_mvx != 0 || best_mvy != 0) && best_sad + 160 < zero_sad &&
                            best_sad + 160 < (intra_sad * 9) / 10) {
                            mode = kModeInterMv;
                            pred_mvx = best_mvx;
                            pred_mvy = best_mvy;
                        } else if (zero_sad < (intra_sad * 9) / 10) {
                            mode = kModeDeltaZero;
                            pred_mvx = 0;
                            pred_mvy = 0;
                        } else {
                            mode = kModeIntra;
                            pred_mvx = 0;
                            pred_mvy = 0;
                        }
                    }
                }

                bw.WriteBits(static_cast<std::uint32_t>(mode), 2);

                if (mode == kModeSkip) {
                    StoreTileToPlane(ref_y, curr_y.data(), padded_w, x0, y0);
                    StoreTileToPlane(ref_co, curr_co.data(), padded_w, x0, y0);
                    StoreTileToPlane(ref_cg, curr_cg.data(), padded_w, x0, y0);
                    ++counters.skipped;
                    continue;
                }

                if (mode == kModeIntra) {
                    ++counters.intra;
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(src_y[i] - 128);
                        work_co[i] = src_co[i];
                        work_cg[i] = src_cg[i];
                    }
                } else {
                    if (mode == kModeInterMv) {
                        ++counters.inter_mv;
                        bw.WriteBits(static_cast<std::uint32_t>(best_mvx + kMaxMv), 6);
                        bw.WriteBits(static_cast<std::uint32_t>(best_mvy + kMaxMv), 6);
                        LoadRefTile(prev_y.data(), padded_w, cfg.width, cfg.height, x0 + best_mvx, y0 + best_mvy, ref_y);
                        LoadRefTile(prev_co.data(), padded_w, cfg.width, cfg.height, x0 + best_mvx, y0 + best_mvy,
                                    ref_co);
                        LoadRefTile(prev_cg.data(), padded_w, cfg.width, cfg.height, x0 + best_mvx, y0 + best_mvy,
                                    ref_cg);
                    } else {
                        ++counters.delta;
                    }
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(src_y[i] - ref_y[i]);
                        work_co[i] = static_cast<std::int16_t>(src_co[i] - ref_co[i]);
                        work_cg[i] = static_cast<std::int16_t>(src_cg[i] - ref_cg[i]);
                    }
                }

                ForwardDwt2D_3Level(work_y);
                ForwardDwt2D_3Level(work_co);
                ForwardDwt2D_3Level(work_cg);

                EncodePlaneSubbands(work_y, qt.luma, bw);
                EncodePlaneSubbands(work_co, qt.chroma, bw);
                EncodePlaneSubbands(work_cg, qt.chroma, bw);

                // Closed-loop reconstruction guarantees zero temporal drift against the decoder.
                InverseDwt2D_3Level(work_y);
                InverseDwt2D_3Level(work_co);
                InverseDwt2D_3Level(work_cg);

                if (mode == kModeIntra) {
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(std::clamp<int>(work_y[i] + 128, 0, 255));
                        work_co[i] = static_cast<std::int16_t>(std::clamp<int>(work_co[i], -255, 255));
                        work_cg[i] = static_cast<std::int16_t>(std::clamp<int>(work_cg[i], -255, 255));
                    }
                } else {
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(std::clamp<int>(work_y[i] + ref_y[i], 0, 255));
                        work_co[i] = static_cast<std::int16_t>(std::clamp<int>(work_co[i] + ref_co[i], -255, 255));
                        work_cg[i] = static_cast<std::int16_t>(std::clamp<int>(work_cg[i] + ref_cg[i], -255, 255));
                    }
                }
                StoreTileToPlane(work_y, curr_y.data(), padded_w, x0, y0);
                StoreTileToPlane(work_co, curr_co.data(), padded_w, x0, y0);
                StoreTileToPlane(work_cg, curr_cg.data(), padded_w, x0, y0);
            }
        }
        bw.Flush();
    }
};

DenWaveEncoder::DenWaveEncoder() = default;
DenWaveEncoder::~DenWaveEncoder() = default;

bool DenWaveEncoder::Init(const DenWaveConfig& cfg) {
    if (cfg.width < 16 || cfg.height < 16 || cfg.width > 7680 || cfg.height > 4320) {
        return false;
    }
    auto impl = std::make_unique<Impl>();
    impl->cfg = cfg;
    impl->cfg.fps = std::clamp(cfg.fps, 1, 240);
    impl->target_bitrate_kbps.store(std::clamp(cfg.target_bitrate_kbps, 2000, 300000));
    impl->tile_cols = (cfg.width + kTileSize - 1) / kTileSize;
    impl->tile_rows = (cfg.height + kTileSize - 1) / kTileSize;
    impl->padded_w = impl->tile_cols * kTileSize;
    impl->padded_h = impl->tile_rows * kTileSize;

    const std::size_t plane_sz = static_cast<std::size_t>(impl->padded_w) * static_cast<std::size_t>(impl->padded_h);
    impl->prev_y.assign(plane_sz, 0);
    impl->prev_co.assign(plane_sz, 0);
    impl->prev_cg.assign(plane_sz, 0);
    impl->curr_y.assign(plane_sz, 0);
    impl->curr_co.assign(plane_sz, 0);
    impl->curr_cg.assign(plane_sz, 0);

    const int threads = DefaultThreadCount(cfg.threads);
    impl->pool = std::make_unique<SliceThreadPool>(threads);
    const int slice_count = std::min(threads, impl->tile_rows);
    impl->slice_bufs.resize(static_cast<std::size_t>(slice_count));

    // Seed initial q_index conservatively from bits-per-pixel so frame 1 stays crisp and bounded.
    const double bpp = (static_cast<double>(impl->target_bitrate_kbps.load()) * 1000.0) /
                       (static_cast<double>(cfg.width) * static_cast<double>(cfg.height) * impl->cfg.fps);
    impl->rc_q = std::clamp(1.2 / std::max(0.05, bpp), 1.0, 14.0);
    impl_ = std::move(impl);
    return true;
}

void DenWaveEncoder::SetTargetBitrateKbps(int kbps) {
    if (impl_) {
        impl_->target_bitrate_kbps.store(std::clamp(kbps, 2000, 300000));
    }
}

void DenWaveEncoder::ResetState() {
    if (impl_) {
        impl_->has_prev = false;
        impl_->frame_seq = 0;
    }
}

bool DenWaveEncoder::EncodeFrame(const std::uint8_t* pixels,
                                 int stride_bytes,
                                 DenWavePixelOrder order,
                                 bool force_keyframe,
                                 std::vector<std::uint8_t>& out_bitstream,
                                 DenWaveFrameStats* out_stats) {
    out_bitstream.clear();
    if (!impl_ || !pixels || stride_bytes < impl_->cfg.width * 4) {
        return false;
    }

    const bool is_keyframe = force_keyframe || !impl_->has_prev;
    const int slice_count = static_cast<int>(impl_->slice_bufs.size());
    const double target_bytes =
        (static_cast<double>(impl_->target_bitrate_kbps.load()) * 1000.0) /
        (8.0 * static_cast<double>(impl_->cfg.fps));

    int q_index = impl_->cfg.fixed_q >= 0 ? std::clamp(impl_->cfg.fixed_q, 0, 32)
                                          : std::clamp(static_cast<int>(std::lround(impl_->rc_q)), 1, 32);

    std::vector<Impl::SliceCounters> slice_counts(static_cast<std::size_t>(slice_count));
    std::size_t payload_bytes = 0;

    // Encode once; if rate-controlled frame exceeds safe FEC ceiling (~300 KB), step q up and retry once.
    for (int pass = 0; pass < 2; ++pass) {
        const QuantTable qt = BuildQuantTable(q_index);
        for (auto& c : slice_counts) {
            c = {};
        }
        impl_->pool->Run(slice_count, [&](int s) {
            impl_->EncodeSlice(s, slice_count, pixels, stride_bytes, order, is_keyframe, q_index, qt,
                               slice_counts[static_cast<std::size_t>(s)]);
        });
        payload_bytes = 0;
        for (const auto& sb : impl_->slice_bufs) {
            payload_bytes += sb.size();
        }
        if (pass == 0 && impl_->cfg.fixed_q < 0 && payload_bytes > 300u * 1024u && q_index < 28) {
            q_index = std::min(32, std::max(q_index + 4, q_index * 2));
            continue;
        }
        break;
    }

    const std::size_t header_size = kHeaderBaseSize + static_cast<std::size_t>(slice_count) * 4u;
    out_bitstream.resize(header_size + payload_bytes);
    std::memcpy(out_bitstream.data(), kMagic.data(), 4);
    WriteLe16(out_bitstream.data() + 4, static_cast<std::uint16_t>(impl_->cfg.width));
    WriteLe16(out_bitstream.data() + 6, static_cast<std::uint16_t>(impl_->cfg.height));
    std::uint8_t flags = is_keyframe ? kFlagKeyframe : 0u;
    if (q_index == 0) {
        flags |= kFlagLossless;
    }
    out_bitstream[8] = flags;
    out_bitstream[9] = static_cast<std::uint8_t>(q_index);
    WriteLe16(out_bitstream.data() + 10, static_cast<std::uint16_t>(impl_->tile_cols));
    WriteLe16(out_bitstream.data() + 12, static_cast<std::uint16_t>(impl_->tile_rows));
    WriteLe16(out_bitstream.data() + 14, static_cast<std::uint16_t>(slice_count));
    WriteLe32(out_bitstream.data() + 16, impl_->frame_seq);

    std::size_t offset = header_size;
    for (int s = 0; s < slice_count; ++s) {
        const auto& sb = impl_->slice_bufs[static_cast<std::size_t>(s)];
        WriteLe32(out_bitstream.data() + kHeaderBaseSize + static_cast<std::size_t>(s) * 4u,
                  static_cast<std::uint32_t>(sb.size()));
        if (!sb.empty()) {
            std::memcpy(out_bitstream.data() + offset, sb.data(), sb.size());
            offset += sb.size();
        }
    }

    // Closed-loop rate control update.
    if (impl_->cfg.fixed_q < 0) {
        const double budget = is_keyframe ? (target_bytes * 2.5) : target_bytes;
        const double ratio = static_cast<double>(out_bitstream.size()) / std::max(1024.0, budget);
        if (ratio > 1.15) {
            impl_->rc_q = std::clamp(impl_->rc_q * std::min(1.5, std::sqrt(ratio)) + 0.35, 1.0, 28.0);
        } else if (ratio < 0.80) {
            impl_->rc_q = std::clamp(impl_->rc_q * 0.88 - 0.15, 1.0, 28.0);
        }
    }

    std::swap(impl_->prev_y, impl_->curr_y);
    std::swap(impl_->prev_co, impl_->curr_co);
    std::swap(impl_->prev_cg, impl_->curr_cg);
    impl_->has_prev = true;
    ++impl_->frame_seq;

    if (out_stats) {
        DenWaveFrameStats st{};
        st.is_keyframe = is_keyframe;
        st.q_index = q_index;
        st.tiles_total = impl_->tile_cols * impl_->tile_rows;
        st.bytes = out_bitstream.size();
        for (const auto& c : slice_counts) {
            st.tiles_skipped += c.skipped;
            st.tiles_intra += c.intra;
            st.tiles_delta += c.delta;
            st.tiles_inter_mv += c.inter_mv;
        }
        *out_stats = st;
    }
    return true;
}

// --- DenWaveDecoder -----------------------------------------------------------------------------

struct DenWaveDecoder::Impl {
    int width = 0;
    int height = 0;
    int tile_cols = 0;
    int tile_rows = 0;
    int padded_w = 0;
    int padded_h = 0;
    int requested_threads = 0;
    std::vector<std::int16_t> prev_y, prev_co, prev_cg;
    std::vector<std::int16_t> curr_y, curr_co, curr_cg;
    bool has_prev = false;
    std::unique_ptr<SliceThreadPool> pool;

    void EnsureDimensions(int w, int h) {
        if (width == w && height == h && !prev_y.empty()) {
            return;
        }
        width = w;
        height = h;
        tile_cols = (w + kTileSize - 1) / kTileSize;
        tile_rows = (h + kTileSize - 1) / kTileSize;
        padded_w = tile_cols * kTileSize;
        padded_h = tile_rows * kTileSize;
        const std::size_t sz = static_cast<std::size_t>(padded_w) * static_cast<std::size_t>(padded_h);
        prev_y.assign(sz, 0);
        prev_co.assign(sz, 0);
        prev_cg.assign(sz, 0);
        curr_y.assign(sz, 0);
        curr_co.assign(sz, 0);
        curr_cg.assign(sz, 0);
        has_prev = false;
    }

    bool DecodeSlice(int slice_idx,
                     int slice_count,
                     const std::uint8_t* slice_data,
                     std::size_t slice_size,
                     const QuantTable& qt,
                     std::uint8_t* out_rgba) {
        BitReader br(slice_data, slice_size);
        const int row_start = (tile_rows * slice_idx) / slice_count;
        const int row_end = (tile_rows * (slice_idx + 1)) / slice_count;

        std::int16_t ref_y[kTilePixels], ref_co[kTilePixels], ref_cg[kTilePixels];
        std::int16_t work_y[kTilePixels], work_co[kTilePixels], work_cg[kTilePixels];

        for (int ty = row_start; ty < row_end; ++ty) {
            const int y0 = ty * kTileSize;
            for (int tx = 0; tx < tile_cols; ++tx) {
                const int x0 = tx * kTileSize;
                std::uint32_t mode_u = 0;
                if (!br.ReadBits(2, mode_u)) {
                    return false;
                }
                const auto mode = static_cast<TileMode>(mode_u);

                if (mode == kModeSkip) {
                    LoadRefTile(prev_y.data(), padded_w, width, height, x0, y0, ref_y);
                    LoadRefTile(prev_co.data(), padded_w, width, height, x0, y0, ref_co);
                    LoadRefTile(prev_cg.data(), padded_w, width, height, x0, y0, ref_cg);
                    StoreTileToPlane(ref_y, curr_y.data(), padded_w, x0, y0);
                    StoreTileToPlane(ref_co, curr_co.data(), padded_w, x0, y0);
                    StoreTileToPlane(ref_cg, curr_cg.data(), padded_w, x0, y0);
                    ConvertTileYCoCgToRgba(curr_y.data(), curr_co.data(), curr_cg.data(), padded_w, width, height, x0,
                                           y0, out_rgba);
                    continue;
                }

                int mvx = 0;
                int mvy = 0;
                if (mode == kModeInterMv) {
                    std::uint32_t ux = 0, uy = 0;
                    if (!br.ReadBits(6, ux) || !br.ReadBits(6, uy)) {
                        return false;
                    }
                    mvx = static_cast<int>(ux) - kMaxMv;
                    mvy = static_cast<int>(uy) - kMaxMv;
                }

                bool z_y = false, z_co = false, z_cg = false;
                if (!DecodePlaneSubbands(work_y, qt.luma, br, z_y) ||
                    !DecodePlaneSubbands(work_co, qt.chroma, br, z_co) ||
                    !DecodePlaneSubbands(work_cg, qt.chroma, br, z_cg)) {
                    return false;
                }

                if (!z_y) {
                    InverseDwt2D_3Level(work_y);
                }
                if (!z_co) {
                    InverseDwt2D_3Level(work_co);
                }
                if (!z_cg) {
                    InverseDwt2D_3Level(work_cg);
                }

                if (mode == kModeIntra) {
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(z_y ? 128 : std::clamp<int>(work_y[i] + 128, 0, 255));
                        work_co[i] = static_cast<std::int16_t>(z_co ? 0 : std::clamp<int>(work_co[i], -255, 255));
                        work_cg[i] = static_cast<std::int16_t>(z_cg ? 0 : std::clamp<int>(work_cg[i], -255, 255));
                    }
                } else {
                    LoadRefTile(prev_y.data(), padded_w, width, height, x0 + mvx, y0 + mvy, ref_y);
                    LoadRefTile(prev_co.data(), padded_w, width, height, x0 + mvx, y0 + mvy, ref_co);
                    LoadRefTile(prev_cg.data(), padded_w, width, height, x0 + mvx, y0 + mvy, ref_cg);
                    for (int i = 0; i < kTilePixels; ++i) {
                        work_y[i] = static_cast<std::int16_t>(
                            z_y ? ref_y[i] : std::clamp<int>(work_y[i] + ref_y[i], 0, 255));
                        work_co[i] = static_cast<std::int16_t>(
                            z_co ? ref_co[i] : std::clamp<int>(work_co[i] + ref_co[i], -255, 255));
                        work_cg[i] = static_cast<std::int16_t>(
                            z_cg ? ref_cg[i] : std::clamp<int>(work_cg[i] + ref_cg[i], -255, 255));
                    }
                }

                StoreTileToPlane(work_y, curr_y.data(), padded_w, x0, y0);
                StoreTileToPlane(work_co, curr_co.data(), padded_w, x0, y0);
                StoreTileToPlane(work_cg, curr_cg.data(), padded_w, x0, y0);
                ConvertTileYCoCgToRgba(curr_y.data(), curr_co.data(), curr_cg.data(), padded_w, width, height, x0, y0,
                                       out_rgba);
            }
        }
        return true;
    }
};

DenWaveDecoder::DenWaveDecoder() = default;
DenWaveDecoder::~DenWaveDecoder() = default;

bool DenWaveDecoder::Init(int width, int height, int threads) {
    auto impl = std::make_unique<Impl>();
    impl->requested_threads = threads;
    impl->pool = std::make_unique<SliceThreadPool>(DefaultThreadCount(threads));
    if (width >= 16 && height >= 16 && width <= 7680 && height <= 4320) {
        impl->EnsureDimensions(width, height);
    }
    impl_ = std::move(impl);
    return true;
}

void DenWaveDecoder::Reset() {
    if (impl_) {
        impl_->has_prev = false;
    }
}

bool DenWaveDecoder::DecodeFrame(std::span<const std::uint8_t> bitstream,
                                 int& out_width,
                                 int& out_height,
                                 std::vector<std::uint8_t>& out_rgba,
                                 bool* out_is_keyframe) {
    if (!impl_ || bitstream.size() < kHeaderBaseSize) {
        return false;
    }
    if (std::memcmp(bitstream.data(), kMagic.data(), 4) != 0) {
        return false;
    }
    const int w = ReadLe16(bitstream.data() + 4);
    const int h = ReadLe16(bitstream.data() + 6);
    const std::uint8_t flags = bitstream[8];
    const int q_index = bitstream[9];
    const int cols = ReadLe16(bitstream.data() + 10);
    const int rows = ReadLe16(bitstream.data() + 12);
    const int slice_count = ReadLe16(bitstream.data() + 14);
    const bool is_keyframe = (flags & kFlagKeyframe) != 0;
    if (out_is_keyframe) {
        *out_is_keyframe = is_keyframe;
    }
    if (w < 16 || h < 16 || w > 7680 || h > 4320 || slice_count <= 0 || slice_count > rows) {
        return false;
    }
    if (cols != (w + kTileSize - 1) / kTileSize || rows != (h + kTileSize - 1) / kTileSize) {
        return false;
    }
    const std::size_t header_size = kHeaderBaseSize + static_cast<std::size_t>(slice_count) * 4u;
    if (bitstream.size() < header_size) {
        return false;
    }

    std::vector<std::size_t> offsets(static_cast<std::size_t>(slice_count));
    std::vector<std::size_t> sizes(static_cast<std::size_t>(slice_count));
    std::size_t cur = header_size;
    for (int s = 0; s < slice_count; ++s) {
        const std::size_t sz = ReadLe32(bitstream.data() + kHeaderBaseSize + static_cast<std::size_t>(s) * 4u);
        if (sz > bitstream.size() - cur) {
            return false;
        }
        offsets[static_cast<std::size_t>(s)] = cur;
        sizes[static_cast<std::size_t>(s)] = sz;
        cur += sz;
    }

    impl_->EnsureDimensions(w, h);
    if (!is_keyframe && !impl_->has_prev) {
        return false;
    }

    out_rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    const QuantTable qt = BuildQuantTable(q_index);
    std::atomic<bool> all_ok{true};

    impl_->pool->Run(slice_count, [&](int s) {
        if (!impl_->DecodeSlice(s, slice_count, bitstream.data() + offsets[static_cast<std::size_t>(s)],
                                sizes[static_cast<std::size_t>(s)], qt, out_rgba.data())) {
            all_ok.store(false, std::memory_order_relaxed);
        }
    });

    if (!all_ok.load()) {
        return false;
    }
    std::swap(impl_->prev_y, impl_->curr_y);
    std::swap(impl_->prev_co, impl_->curr_co);
    std::swap(impl_->prev_cg, impl_->curr_cg);
    impl_->has_prev = true;
    out_width = w;
    out_height = h;
    return true;
}

bool IsDenWaveKeyframe(std::span<const std::uint8_t> bitstream) {
    return bitstream.size() >= kHeaderBaseSize &&
           std::memcmp(bitstream.data(), kMagic.data(), 4) == 0 &&
           (bitstream[8] & kFlagKeyframe) != 0;
}

} // namespace den::streaming
