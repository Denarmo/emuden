// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/host/audio_capture_win.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <opus.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include "den/base/log.h"

namespace den::host {

using Microsoft::WRL::ComPtr;

namespace {

void WriteBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

void WriteBe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

} // namespace

struct AudioCapturePipeline::Impl {
    AudioStreamParams params;
    SOCKET udp_sock = INVALID_SOCKET;
    std::atomic<bool> stop{false};

    std::mutex endpoint_mutex;
    sockaddr_in client_addr{};
    bool has_client_addr = false;
    bool punch_pending = false;
    std::chrono::steady_clock::time_point punch_deadline{};
    std::chrono::steady_clock::time_point last_punch_sent{};

    std::thread ping_thread;
    std::thread audio_thread;

    ~Impl() {
        StopAll();
    }

    void StopAll() {
        stop.store(true);
        if (udp_sock != INVALID_SOCKET) {
            closesocket(udp_sock);
            udp_sock = INVALID_SOCKET;
        }
        if (ping_thread.joinable()) {
            ping_thread.join();
        }
        if (audio_thread.joinable()) {
            audio_thread.join();
        }
    }

    void RunPingThread() {
        static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
        std::array<char, 256> buf{};
        while (!stop.load()) {
            {
                sockaddr_in target{};
                bool do_punch = false;
                const auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard lock(endpoint_mutex);
                    if (punch_pending && has_client_addr && now < punch_deadline &&
                        now - last_punch_sent >= std::chrono::milliseconds(90)) {
                        target = client_addr;
                        last_punch_sent = now;
                        do_punch = true;
                    }
                }
                if (do_punch && udp_sock != INVALID_SOCKET) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&target), sizeof(target));
                }
            }

            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(udp_sock, &fds);
            timeval tv{0, 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) {
                continue;
            }
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(udp_sock, buf.data(), static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n > 0) {
                const bool is_punch =
                    (n == static_cast<int>(sizeof(kPunch) - 1) && std::memcmp(buf.data(), kPunch, sizeof(kPunch) - 1) == 0);
                {
                    std::lock_guard lock(endpoint_mutex);
                    client_addr = from;
                    has_client_addr = true;
                    if (!is_punch) {
                        punch_pending = false;
                    }
                }
                if (is_punch) {
                    sendto(udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
                           reinterpret_cast<const sockaddr*>(&from), flen);
                }
            }
        }
    }

    void RunAudioLoop() {
        DWORD task_idx = 0;
        HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        int opus_err = 0;
        OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &opus_err);
        if (!enc || opus_err != OPUS_OK) {
            log::Error("host", "opus_encoder_create failed.");
            if (avrt) AvRevertMmThreadCharacteristics(avrt);
            if (com_hr == S_OK || com_hr == S_FALSE) CoUninitialize();
            return;
        }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(std::clamp(params.bitrate_bps, 64000, 256000)));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> capture;

        bool wasapi_ok = false;
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(client.GetAddressOf()))) &&
            SUCCEEDED(client->GetMixFormat(&mix)) && mix != nullptr) {
            if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                             200000, 0, mix, nullptr)) &&
                SUCCEEDED(client->GetService(IID_PPV_ARGS(&capture))) &&
                SUCCEEDED(client->Start())) {
                wasapi_ok = true;
            }
        }

        constexpr int kFrameSamples = 240; // 5 ms at 48 kHz
        std::vector<float> fifo;
        fifo.reserve(4096 * 2);
        std::array<std::uint8_t, 12 + 512> rtp_pkt{};
        std::uint16_t seq = 1;
        std::uint32_t ts = 0;

        auto send_silence_or_fifo = [&] {
            sockaddr_in dst{};
            bool has_dst = false;
            {
                std::lock_guard lock(endpoint_mutex);
                dst = client_addr;
                has_dst = has_client_addr;
            }
            if (!has_dst) {
                return;
            }
            while (fifo.size() >= static_cast<std::size_t>(kFrameSamples * 2)) {
                const int enc_len = opus_encode_float(
                    enc, fifo.data(), kFrameSamples, rtp_pkt.data() + 12, static_cast<opus_int32>(rtp_pkt.size() - 12));
                fifo.erase(fifo.begin(), fifo.begin() + (kFrameSamples * 2));
                if (enc_len > 0) {
                    rtp_pkt[0] = 0x80u;
                    rtp_pkt[1] = 97u; // Opus payload type
                    WriteBe16(rtp_pkt.data() + 2, seq++);
                    WriteBe32(rtp_pkt.data() + 4, ts);
                    WriteBe32(rtp_pkt.data() + 8, 0x454D5541u);
                    ts += kFrameSamples;
                    sendto(udp_sock, reinterpret_cast<const char*>(rtp_pkt.data()), 12 + enc_len, 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
            }
        };

        const std::uint32_t src_rate = mix && mix->nSamplesPerSec > 0 ? mix->nSamplesPerSec : 48000u;
        const std::uint16_t src_ch = mix && mix->nChannels > 0 ? mix->nChannels : 2u;
        const bool is_float =
            mix && (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                    (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->wBitsPerSample == 32));

        while (!stop.load()) {
            if (!wasapi_ok) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                fifo.insert(fifo.end(), static_cast<std::size_t>(kFrameSamples * 2), 0.0f);
                send_silence_or_fifo();
                continue;
            }

            UINT32 pkt_len = 0;
            bool got_any = false;
            while (!stop.load() && SUCCEEDED(capture->GetNextPacketSize(&pkt_len)) && pkt_len > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    break;
                }
                got_any = true;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                    const std::size_t out_frames =
                        src_rate == 48000 ? frames : static_cast<std::size_t>((frames * 48000ULL) / src_rate);
                    fifo.insert(fifo.end(), out_frames * 2, 0.0f);
                } else {
                    const auto sample_at = [&](UINT32 f, UINT16 ch) -> float {
                        const std::size_t c = std::min<std::size_t>(ch, src_ch - 1);
                        if (is_float) {
                            const auto* fp = reinterpret_cast<const float*>(data);
                            return std::clamp(fp[static_cast<std::size_t>(f) * src_ch + c], -1.0f, 1.0f);
                        }
                        const auto* ip = reinterpret_cast<const std::int16_t*>(data);
                        return static_cast<float>(ip[static_cast<std::size_t>(f) * src_ch + c]) / 32768.0f;
                    };
                    if (src_rate == 48000) {
                        for (UINT32 f = 0; f < frames; ++f) {
                            fifo.push_back(sample_at(f, 0));
                            fifo.push_back(src_ch >= 2 ? sample_at(f, 1) : sample_at(f, 0));
                        }
                    } else {
                        const double step = static_cast<double>(src_rate) / 48000.0;
                        for (double pos = 0.0; static_cast<UINT32>(pos) < frames; pos += step) {
                            const UINT32 idx = static_cast<UINT32>(pos);
                            fifo.push_back(sample_at(idx, 0));
                            fifo.push_back(src_ch >= 2 ? sample_at(idx, 1) : sample_at(idx, 0));
                        }
                    }
                }
                capture->ReleaseBuffer(frames);
                send_silence_or_fifo();
            }

            if (!got_any) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }

        if (client) {
            client->Stop();
        }
        if (mix) {
            CoTaskMemFree(mix);
        }
        opus_encoder_destroy(enc);
        if (avrt) {
            AvRevertMmThreadCharacteristics(avrt);
        }
        if (com_hr == S_OK || com_hr == S_FALSE) {
            CoUninitialize();
        }
    }
};

AudioCapturePipeline::AudioCapturePipeline() = default;

AudioCapturePipeline::~AudioCapturePipeline() {
    Stop();
}

Status AudioCapturePipeline::ReservePort(std::uint16_t bind_port, std::string_view client_ip) {
    Stop();
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    auto impl = std::make_unique<Impl>();
    impl->params.audio_bind_port = bind_port;
    impl->params.client_ip = std::string(client_ip);

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return Status::Fail("Failed creating UDP socket for audio stream.");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(bind_port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return Status::Fail("Failed binding UDP audio stream socket.");
    }
    sockaddr_in bound{};
    int len = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_.store(ntohs(bound.sin_port));
    }

    impl->udp_sock = s;
    impl_ = std::move(impl);
    running_.store(false);
    impl_->ping_thread = std::thread(&Impl::RunPingThread, impl_.get());
    return {};
}

Status AudioCapturePipeline::Start(const AudioStreamParams& params) {
    if (impl_ && impl_->udp_sock != INVALID_SOCKET && !running_.load()) {
        impl_->params = params;
        running_.store(true);
        impl_->audio_thread = std::thread(&Impl::RunAudioLoop, impl_.get());
        return {};
    }

    const Status st = ReservePort(params.audio_bind_port, params.client_ip);
    if (!st.ok) {
        return st;
    }
    impl_->params = params;
    running_.store(true);
    impl_->audio_thread = std::thread(&Impl::RunAudioLoop, impl_.get());
    return {};
}

void AudioCapturePipeline::Stop() {
    if (!impl_) {
        return;
    }
    impl_->StopAll();
    impl_.reset();
    running_.store(false);
    bound_port_.store(0);
}

void AudioCapturePipeline::SetClientEndpoint(std::string_view ip, std::uint16_t port) {
    if (!impl_ || ip.empty() || port == 0 || impl_->udp_sock == INVALID_SOCKET) {
        return;
    }
    sockaddr_in ca{};
    ca.sin_family = AF_INET;
    ca.sin_port = htons(port);
    const std::string ip_s(ip);
    if (inet_pton(AF_INET, ip_s.c_str(), &ca.sin_addr) == 1) {
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(impl_->endpoint_mutex);
            impl_->client_addr = ca;
            impl_->has_client_addr = true;
            impl_->punch_pending = true;
            impl_->punch_deadline = now + std::chrono::seconds(5);
            impl_->last_punch_sent = now;
        }
        static constexpr char kPunch[] = "EMUDEN_PUNCH_V1";
        sendto(impl_->udp_sock, kPunch, static_cast<int>(sizeof(kPunch) - 1), 0,
               reinterpret_cast<const sockaddr*>(&ca), sizeof(ca));
    }
}

} // namespace den::host
