#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace audio_engine {

enum class SoundId : int {
    TruckDoorOpen = 0,
    TruckDoorClose,
    CoachDoorOpen,
    CoachDoorClose,
    FootstepRoadL,
    FootstepRoadR,
    FootstepOffRoadL,
    FootstepOffRoadR,
    FootstepCoachL,
    FootstepCoachR,
    SeatbeltUnbuckle,
    SeatbeltBuckle,
    SeatbeltTug,
    SeatShift,
    Count
};

struct LoadReport {
    int loaded_from_wav = 0;
    int total_sounds    = static_cast<int>(SoundId::Count);
    std::string sounds_dir;
};

namespace detail {
    constexpr uint32_t MIX_RATE   = 44100;
    constexpr int      MIX_CH     = 2;
    constexpr int      BUF_FRAMES = 512;
    constexpr int      NUM_BUFS   = 5;
    constexpr int      MAX_VOICES = 8;
    constexpr float    PI         = 3.14159265358979323846f;

    struct DecodedSound {
        std::vector<float> samples;
        bool from_wav = false;
    };

    struct PlayRequest {
        int   sound_idx = -1;
        float gain      = 1.0f;
        float pitch     = 1.0f;
    };

    struct ActiveVoice {
        int    sound_idx = -1;
        double frame_pos = 0.0;
        float  gain      = 1.0f;
        float  pitch     = 1.0f;
        bool   active    = false;
    };

    inline DecodedSound             g_sounds[static_cast<int>(SoundId::Count)];
    inline std::mutex               g_queue_mutex;
    inline std::vector<PlayRequest> g_pending_plays;

    inline std::atomic<bool>  g_running{false};
    inline std::atomic<bool>  g_initialized{false};
    inline std::atomic<float> g_master_gain{0.42f};
    inline HWAVEOUT           g_hwo   = nullptr;
    inline HANDLE             g_event = nullptr;
    inline std::thread        g_thread;

    inline std::string get_sounds_dir() {
        HMODULE mod = nullptr;
        if (!GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(&get_sounds_dir), &mod) || !mod) {
            return {};
        }
        char path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameA(mod, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return {};

        std::string dir(path, len);
        const size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            dir.resize(slash + 1);
        }
        dir += "WalkPlugin_sounds\\";
        return dir;
    }

    inline DecodedSound resample_stereo(const std::vector<float>& src_stereo, uint32_t src_rate) {
        DecodedSound out{};
        const size_t src_frames = src_stereo.size() / 2;
        if (src_frames == 0 || src_rate == 0) return out;

        if (src_rate == MIX_RATE) {
            out.samples = src_stereo;
            return out;
        }

        const size_t dst_frames = static_cast<size_t>(
            (static_cast<double>(src_frames) * static_cast<double>(MIX_RATE)) / static_cast<double>(src_rate)
        );
        if (dst_frames == 0) return out;

        out.samples.resize(dst_frames * 2);
        const double step = static_cast<double>(src_rate) / static_cast<double>(MIX_RATE);

        for (size_t i = 0; i < dst_frames; ++i) {
            const double pos = static_cast<double>(i) * step;
            const size_t idx0 = std::min(static_cast<size_t>(pos), src_frames - 1);
            const size_t idx1 = std::min(idx0 + 1, src_frames - 1);
            const float  frac = static_cast<float>(pos - static_cast<double>(idx0));

            out.samples[i * 2 + 0] = src_stereo[idx0 * 2 + 0] * (1.0f - frac) + src_stereo[idx1 * 2 + 0] * frac;
            out.samples[i * 2 + 1] = src_stereo[idx0 * 2 + 1] * (1.0f - frac) + src_stereo[idx1 * 2 + 1] * frac;
        }
        return out;
    }

    inline void condition_clip(DecodedSound& clip, bool trim_front, float target_peak) {
        const size_t total_frames = clip.samples.size() / 2;
        if (total_frames == 0) return;

        float peak = 0.0f;
        for (float v : clip.samples) {
            peak = std::max(peak, std::fabs(v));
        }
        if (peak < 1e-5f) return;

        const float norm = target_peak / peak;
        for (float& v : clip.samples) {
            v *= norm;
        }

        if (trim_front) {
            const float threshold = target_peak * 0.035f;
            size_t first_hit = 0;
            for (size_t i = 0; i < total_frames; ++i) {
                const float amp = std::max(std::fabs(clip.samples[i * 2 + 0]),
                                           std::fabs(clip.samples[i * 2 + 1]));
                if (amp >= threshold) {
                    first_hit = i;
                    break;
                }
            }

            constexpr size_t PRE_ROLL = MIX_RATE / 500;
            if (first_hit > PRE_ROLL) {
                const size_t cut = first_hit - PRE_ROLL;
                clip.samples.erase(clip.samples.begin(), clip.samples.begin() + static_cast<ptrdiff_t>(cut * 2));
            }
        }

        const size_t frames = clip.samples.size() / 2;
        const size_t fade_in = std::min<size_t>(frames, MIX_RATE / 500);
        for (size_t i = 0; i < fade_in; ++i) {
            const float g = static_cast<float>(i) / static_cast<float>(fade_in);
            clip.samples[i * 2 + 0] *= g;
            clip.samples[i * 2 + 1] *= g;
        }
        const size_t fade_out = std::min<size_t>(frames, MIX_RATE / 250);
        for (size_t i = 0; i < fade_out; ++i) {
            const size_t idx = frames - 1 - i;
            const float g = static_cast<float>(i) / static_cast<float>(fade_out);
            clip.samples[idx * 2 + 0] *= g;
            clip.samples[idx * 2 + 1] *= g;
        }
    }

    inline bool try_load_wav(const std::string& filepath, DecodedSound& out, bool trim_front) {
        std::ifstream f(filepath, std::ios::binary);
        if (!f) return false;

        char riff[4]{};
        uint32_t file_size = 0;
        char wave[4]{};
        f.read(riff, 4);
        f.read(reinterpret_cast<char*>(&file_size), 4);
        f.read(wave, 4);
        if (!f || std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(wave, "WAVE", 4) != 0) {
            return false;
        }

        bool got_fmt = false;
        uint16_t audio_fmt = 0;
        uint16_t num_ch = 0;
        uint32_t sr = 0;
        uint16_t bps = 0;
        std::vector<uint8_t> raw_data;

        while (f) {
            char chunk_id[4]{};
            uint32_t chunk_size = 0;
            f.read(chunk_id, 4);
            f.read(reinterpret_cast<char*>(&chunk_size), 4);
            if (!f) break;

            if (std::memcmp(chunk_id, "fmt ", 4) == 0 && chunk_size >= 16 && chunk_size <= 4096) {
                std::vector<uint8_t> fmt_buf(chunk_size);
                f.read(reinterpret_cast<char*>(fmt_buf.data()), chunk_size);
                if (!f) break;

                std::memcpy(&audio_fmt, fmt_buf.data() + 0, 2);
                std::memcpy(&num_ch,    fmt_buf.data() + 2, 2);
                std::memcpy(&sr,        fmt_buf.data() + 4, 4);
                std::memcpy(&bps,       fmt_buf.data() + 14, 2);

                if (audio_fmt == 0xFFFE && chunk_size >= 40) {
                    std::memcpy(&audio_fmt, fmt_buf.data() + 24, 2);
                }

                const bool fmt_ok = ((audio_fmt == 1 && (bps == 8 || bps == 16 || bps == 24 || bps == 32)) ||
                                     (audio_fmt == 3 && bps == 32));
                if (fmt_ok && (num_ch == 1 || num_ch == 2) && sr >= 8000 && sr <= 192000) {
                    got_fmt = true;
                }
            } else if (std::memcmp(chunk_id, "data", 4) == 0 && chunk_size > 0 && chunk_size <= 32 * 1024 * 1024) {
                raw_data.resize(chunk_size);
                f.read(reinterpret_cast<char*>(raw_data.data()), chunk_size);
                if (!f) raw_data.clear();
            } else {
                f.seekg(chunk_size, std::ios::cur);
            }

            if (chunk_size & 1) {
                f.seekg(1, std::ios::cur);
            }
            if (got_fmt && !raw_data.empty()) break;
        }

        if (!got_fmt || raw_data.empty()) return false;

        const size_t bytes_per_sample = bps / 8;
        const size_t frame_bytes = bytes_per_sample * num_ch;
        const size_t frames = raw_data.size() / frame_bytes;
        if (frames == 0) return false;

        auto decode_sample = [&](const uint8_t* ptr) -> float {
            if (audio_fmt == 3 && bps == 32) {
                float v = 0.0f;
                std::memcpy(&v, ptr, 4);
                return std::clamp(v, -1.0f, 1.0f);
            }
            if (bps == 8) {
                return (static_cast<float>(ptr[0]) - 128.0f) / 128.0f;
            }
            if (bps == 16) {
                int16_t v = 0;
                std::memcpy(&v, ptr, 2);
                return static_cast<float>(v) / 32768.0f;
            }
            if (bps == 24) {
                const uint32_t u = (static_cast<uint32_t>(ptr[0]) << 8) |
                                   (static_cast<uint32_t>(ptr[1]) << 16) |
                                   (static_cast<uint32_t>(ptr[2]) << 24);
                return static_cast<float>(static_cast<int32_t>(u)) / 2147483648.0f;
            }
            int32_t v = 0;
            std::memcpy(&v, ptr, 4);
            return static_cast<float>(v) / 2147483648.0f;
        };

        std::vector<float> stereo(frames * 2);
        const uint8_t* base = raw_data.data();
        for (size_t i = 0; i < frames; ++i) {
            const uint8_t* frame_ptr = base + (i * frame_bytes);
            const float left = decode_sample(frame_ptr);
            const float right = (num_ch == 2) ? decode_sample(frame_ptr + bytes_per_sample) : left;
            stereo[i * 2 + 0] = left;
            stereo[i * 2 + 1] = right;
        }

        out = resample_stereo(stereo, sr);
        if (out.samples.empty()) return false;

        condition_clip(out, trim_front, 0.85f);
        out.from_wav = true;
        return true;
    }

    inline float next_noise(uint32_t& rng) {
        rng = rng * 1664525u + 1013904223u;
        return (static_cast<float>(rng >> 8) / 8388608.0f) - 1.0f;
    }

    inline DecodedSound mono_to_stereo(const std::vector<float>& mono) {
        DecodedSound buf{};
        buf.samples.resize(mono.size() * 2);
        for (size_t i = 0; i < mono.size(); ++i) {
            const float v = std::clamp(mono[i], -1.0f, 1.0f);
            buf.samples[i * 2 + 0] = v;
            buf.samples[i * 2 + 1] = v;
        }
        condition_clip(buf, false, 0.70f);
        buf.from_wav = false;
        return buf;
    }

    inline DecodedSound synth_door_fallback(bool closing) {
        constexpr int N = MIX_RATE * 24 / 100;
        std::vector<float> s(N, 0.0f);
        uint32_t rng = closing ? 0x2468ACE1u : 0x13579BDFu;
        float lp = 0.0f;
        for (int i = 0; i < N; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(MIX_RATE);
            const float n = next_noise(rng);
            lp += 0.08f * (n - lp);
            const float hz = closing ? 85.0f : 130.0f;
            s[i] = (std::sin(2.0f * PI * hz * t) * 0.65f + lp * 0.35f) * std::exp(-t * 22.0f);
        }
        return mono_to_stereo(s);
    }

    inline DecodedSound synth_step_fallback(float hz) {
        constexpr int N = MIX_RATE * 9 / 100;
        std::vector<float> s(N, 0.0f);
        uint32_t rng = 0xABCDEF01u;
        float lp = 0.0f;
        for (int i = 0; i < N; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(MIX_RATE);
            const float n = next_noise(rng);
            lp += 0.05f * (n - lp);
            s[i] = (std::sin(2.0f * PI * hz * std::exp(-t * 18.0f) * t) * 0.50f + lp * 0.30f) *
                   std::exp(-t * 42.0f);
        }
        return mono_to_stereo(s);
    }

    inline DecodedSound synth_click_fallback(float hz1, float hz2) {
        constexpr int N = MIX_RATE * 14 / 100;
        std::vector<float> s(N, 0.0f);
        for (int i = 0; i < N; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(MIX_RATE);
            float v = std::sin(2.0f * PI * hz1 * t) * std::exp(-t * 120.0f) * 0.6f;
            if (t > 0.03f) {
                const float td = t - 0.03f;
                v += std::sin(2.0f * PI * hz2 * td) * std::exp(-td * 95.0f) * 0.5f;
            }
            s[i] = v;
        }
        return mono_to_stereo(s);
    }

    inline void mixer_thread_main() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        int16_t pcm_bufs[NUM_BUFS][BUF_FRAMES * MIX_CH]{};
        WAVEHDR hdrs[NUM_BUFS]{};
        ActiveVoice voices[MAX_VOICES]{};
        std::vector<PlayRequest> local_plays;

        for (int b = 0; b < NUM_BUFS; ++b) {
            hdrs[b].lpData = reinterpret_cast<LPSTR>(pcm_bufs[b]);
            hdrs[b].dwBufferLength = static_cast<DWORD>(BUF_FRAMES * MIX_CH * sizeof(int16_t));
            waveOutPrepareHeader(g_hwo, &hdrs[b], sizeof(WAVEHDR));
            waveOutWrite(g_hwo, &hdrs[b], sizeof(WAVEHDR));
        }

        while (g_running.load(std::memory_order_relaxed)) {
            {
                std::lock_guard<std::mutex> lock(g_queue_mutex);
                if (!g_pending_plays.empty()) {
                    local_plays.swap(g_pending_plays);
                }
            }

            for (const auto& req : local_plays) {
                ActiveVoice* slot = nullptr;
                for (auto& v : voices) {
                    if (!v.active) {
                        slot = &v;
                        break;
                    }
                }
                if (!slot) slot = &voices[0];
                slot->sound_idx = req.sound_idx;
                slot->frame_pos = 0.0;
                slot->gain      = req.gain;
                slot->pitch     = std::clamp(req.pitch, 0.70f, 1.35f);
                slot->active    = true;
            }
            local_plays.clear();

            const float master = std::clamp(g_master_gain.load(std::memory_order_relaxed), 0.0f, 1.0f);

            for (int b = 0; b < NUM_BUFS; ++b) {
                if (hdrs[b].dwFlags & WHDR_DONE) {
                    int16_t* dst = pcm_bufs[b];
                    for (int f = 0; f < BUF_FRAMES; ++f) {
                        float mix_l = 0.0f;
                        float mix_r = 0.0f;

                        for (auto& v : voices) {
                            if (!v.active) continue;
                            const auto& smp = g_sounds[v.sound_idx].samples;
                            const size_t total_frames = smp.size() / 2;
                            const size_t idx0 = static_cast<size_t>(v.frame_pos);
                            if (idx0 + 1 < total_frames) {
                                const float frac = static_cast<float>(v.frame_pos - static_cast<double>(idx0));
                                const float sl = smp[idx0 * 2 + 0] * (1.0f - frac) + smp[(idx0 + 1) * 2 + 0] * frac;
                                const float sr = smp[idx0 * 2 + 1] * (1.0f - frac) + smp[(idx0 + 1) * 2 + 1] * frac;
                                mix_l += sl * v.gain;
                                mix_r += sr * v.gain;
                                v.frame_pos += static_cast<double>(v.pitch);
                            } else {
                                v.active = false;
                            }
                        }

                        const float out_l = std::tanh(mix_l * master);
                        const float out_r = std::tanh(mix_r * master);
                        dst[f * 2 + 0] = static_cast<int16_t>(out_l * 30000.0f);
                        dst[f * 2 + 1] = static_cast<int16_t>(out_r * 30000.0f);
                    }

                    waveOutWrite(g_hwo, &hdrs[b], sizeof(WAVEHDR));
                }
            }

            WaitForSingleObject(g_event, 15);
        }

        waveOutReset(g_hwo);
        for (int b = 0; b < NUM_BUFS; ++b) {
            waveOutUnprepareHeader(g_hwo, &hdrs[b], sizeof(WAVEHDR));
        }
    }
} // namespace detail

inline void set_master_volume(float vol) {
    detail::g_master_gain.store(std::clamp(vol, 0.0f, 1.0f), std::memory_order_relaxed);
}

inline LoadReport init(float initial_master_volume) {
    LoadReport report{};
    if (detail::g_initialized.load()) return report;

    set_master_volume(initial_master_volume);
    const std::string dir = detail::get_sounds_dir();
    report.sounds_dir = dir;

    auto load_slot = [&](SoundId id, const char* primary_file, const char* fallback_file,
                         bool trim_front, auto synth_fn) {
        auto& slot = detail::g_sounds[static_cast<int>(id)];
        if (!dir.empty()) {
            if (primary_file && detail::try_load_wav(dir + primary_file, slot, trim_front)) {
                ++report.loaded_from_wav;
                return;
            }
            if (fallback_file && detail::try_load_wav(dir + fallback_file, slot, trim_front)) {
                ++report.loaded_from_wav;
                return;
            }
        }
        slot = synth_fn();
    };

    // Doors
    load_slot(SoundId::TruckDoorOpen,  "truck_door_open.wav",  nullptr, true, []() { return detail::synth_door_fallback(false); });
    load_slot(SoundId::TruckDoorClose, "truck_door_close.wav", nullptr, true, []() { return detail::synth_door_fallback(true);  });
    load_slot(SoundId::CoachDoorOpen,  "coach_door_open.wav",  nullptr, true, []() { return detail::synth_door_fallback(false); });
    load_slot(SoundId::CoachDoorClose, "coach_door_close.wav", nullptr, true, []() { return detail::synth_door_fallback(true);  });

    // Unified 2-surface outdoor footsteps + coach interior floor
    load_slot(SoundId::FootstepRoadL,    "footstep_asphalt_1.wav", "footstep_1.wav",        true, []() { return detail::synth_step_fallback(102.0f); });
    load_slot(SoundId::FootstepRoadR,    "footstep_asphalt_2.wav", "footstep_2.wav",        true, []() { return detail::synth_step_fallback(114.0f); });
    load_slot(SoundId::FootstepOffRoadL, "footstep_grass_1.wav",   "footstep_gravel_1.wav", true, []() { return detail::synth_step_fallback(82.0f);  });
    load_slot(SoundId::FootstepOffRoadR, "footstep_grass_2.wav",   "footstep_gravel_2.wav", true, []() { return detail::synth_step_fallback(90.0f);  });
    load_slot(SoundId::FootstepCoachL,   "footstep_coach_1.wav",   "footstep_1.wav",        true, []() { return detail::synth_step_fallback(75.0f);  });
    load_slot(SoundId::FootstepCoachR,   "footstep_coach_2.wav",   "footstep_2.wav",        true, []() { return detail::synth_step_fallback(84.0f);  });

    // v0.6.0 Seatbelt & cabin interior SFX
    load_slot(SoundId::SeatbeltUnbuckle, "seatbelt_unbuckle.wav", nullptr, true, []() { return detail::synth_click_fallback(1600.0f, 900.0f);  });
    load_slot(SoundId::SeatbeltBuckle,   "seatbelt_buckle.wav",   nullptr, true, []() { return detail::synth_click_fallback(1200.0f, 2100.0f); });
    load_slot(SoundId::SeatbeltTug,      "seatbelt_tug.wav",      nullptr, true, []() { return detail::synth_click_fallback(320.0f,  240.0f);  });
    load_slot(SoundId::SeatShift,        "seat_shift.wav",        nullptr, true, []() { return detail::synth_door_fallback(false);              });

    detail::g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!detail::g_event) return report;

    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = detail::MIX_CH;
    wfx.nSamplesPerSec  = detail::MIX_RATE;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = static_cast<WORD>((wfx.nChannels * wfx.wBitsPerSample) / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    if (waveOutOpen(&detail::g_hwo, WAVE_MAPPER, &wfx,
                    reinterpret_cast<DWORD_PTR>(detail::g_event), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(detail::g_event);
        detail::g_event = nullptr;
        detail::g_hwo   = nullptr;
        return report;
    }

    detail::g_running.store(true);
    detail::g_initialized.store(true);
    detail::g_thread = std::thread(detail::mixer_thread_main);
    return report;
}

inline void play(SoundId id, float gain = 1.0f, float pitch = 1.0f) {
    if (!detail::g_initialized.load(std::memory_order_relaxed)) return;

    const int idx = static_cast<int>(id);
    if (idx < 0 || idx >= static_cast<int>(SoundId::Count)) return;
    if (detail::g_sounds[idx].samples.empty()) return;

    {
        std::lock_guard<std::mutex> lock(detail::g_queue_mutex);
        if (detail::g_pending_plays.size() < 16) {
            detail::g_pending_plays.push_back({ idx, std::clamp(gain, 0.0f, 1.5f), pitch });
        }
    }
    if (detail::g_event) {
        SetEvent(detail::g_event);
    }
}

inline void shutdown() {
    if (!detail::g_initialized.exchange(false)) return;

    detail::g_running.store(false);
    if (detail::g_event) {
        SetEvent(detail::g_event);
    }
    if (detail::g_thread.joinable()) {
        detail::g_thread.join();
    }
    if (detail::g_hwo) {
        waveOutClose(detail::g_hwo);
        detail::g_hwo = nullptr;
    }
    if (detail::g_event) {
        CloseHandle(detail::g_event);
        detail::g_event = nullptr;
    }
    std::lock_guard<std::mutex> lock(detail::g_queue_mutex);
    detail::g_pending_plays.clear();
}

} // namespace audio_engine