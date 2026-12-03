// A DualSense's voice coils for the game's HD rumble, through RenHDrum (renhdrum.dll / librenhdrum.so beside the game,
// loaded at run time). See dualsense_haptics.h. The library's own DSP turns the game's amplitude and frequency per band
// into samples, which go to the controller's four-channel sound card over its cable (channels 3 and 4 are the voice
// coils).
#include "dualsense_haptics.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_hidapi.h>
#include <nx/runtime.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace nx::dualsense {
namespace {

struct Dsp;  // RenHdcDualSenseDsp, opaque

// RenHDrum's C ABI (include/renhdrum.h): 0.7.0+ keeps backwards compatibility within major 0
constexpr uint32_t kMinAbi = 0x000700;
constexpr float kFreqLow = 160.0f, kFreqHigh = 320.0f;  // the game's own when it sends none
constexpr int64_t kStaleMs = 250;                       // a side the game stopped sending to goes silent
constexpr int64_t kIdleCloseMs = 30000;                 // the controller is let go of after this long quiet
constexpr int64_t kRetryMs = 3000;
constexpr int64_t kBtPeriodNs = 10666666LL;             // RENHDRUM_DS5_BT_PERIOD_NS (~10.67 ms)
constexpr size_t kBtReportSize = 142;                   // RENHDRUM_DS5_BT_REPORT_SIZE (0x32)
constexpr size_t kBt36ReportSize = 398;                 // RENHDRUM_DS5_BT36_REPORT_SIZE (0x36)
constexpr uint8_t kBtBufLenDefault = 0xFF;              // RENHDRUM_DS5_BT_BUFFER_LENGTH_DEFAULT
constexpr int kBtMaxOpenFails = 3;
constexpr int kBtMaxWriteFails = 5;

struct Api {
    uint32_t (*version)();
    Dsp* (*create)(int32_t volume, bool crisp);
    void (*destroy)(Dsp*);
    int32_t (*set_half)(Dsp*, bool right, float al, float fl, float ah, float fh);
    int32_t (*fill)(Dsp*, float* out, size_t frames);
    int32_t (*set_speaker)(Dsp*, int32_t percent);
    int32_t (*push_audio)(Dsp*, uint32_t voice_id, int32_t cls, const float* pcm, size_t frames, int32_t channels,
                          int32_t rate);
    int32_t (*build_bt)(Dsp*, uint8_t buffer_length, uint8_t* out_report142);
    int32_t (*build_bt36)(Dsp*, const uint8_t* state47_or_null, uint8_t seq, uint8_t* out_report398);
};
Api g_api{};
bool g_loaded = false;

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool enabled() {
    static const bool on = [] {
        const char* e = std::getenv("NX_DUALSENSE_HAPTICS");
        return !(e && e[0] == '0');
    }();
    return on;
}

std::atomic<bool> g_cfg_speaker_enabled{true};
std::atomic<int> g_cfg_speaker_vol{80};

bool env_speaker_disabled() {
    static const bool off = [] {
        const char* e = std::getenv("NX_DUALSENSE_SPEAKER");
        return e && e[0] == '0';
    }();
    return off;
}

int env_speaker_vol() {
    static const int pct = [] {
        const char* e = std::getenv("NX_DUALSENSE_SPEAKER_VOL");
        return e && *e ? std::clamp(std::atoi(e), 0, 100) : -1;
    }();
    return pct;
}

bool speaker_enabled() {
    return !env_speaker_disabled() && g_cfg_speaker_enabled.load(std::memory_order_relaxed);
}

int speaker_percent() {
    const int env = env_speaker_vol();
    return env >= 0 ? env : g_cfg_speaker_vol.load(std::memory_order_relaxed);
}

void apply_speaker_gate(Dsp* dsp, bool as_speaker, int spk_vol) {
    // RenHDrum enables game_audio_push at any value > 0, while higher values scale up rumble-to-speaker tap clicks.
    // Keep Talking Flower voice output at full level using 1 so the speaker controller keeps clean haptics.
    if (dsp && g_api.set_speaker) g_api.set_speaker(dsp, as_speaker && spk_vol > 0 ? 1 : 0);
}

#ifdef _WIN32
using LibHandle = HMODULE;
constexpr const char* kLibName = "renhdrum.dll";

LibHandle open_beside_exe() {
    wchar_t exe[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
    if (n == 0 || n >= std::size(exe)) return nullptr;
    std::wstring path(exe, n);
    path.resize(path.find_last_of(L"\\/") + 1);
    path += L"renhdrum.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        nx::log("vibration: renhdrum.dll is not beside the game: the DualSense plays the plain rumble");
        return nullptr;
    }
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) nx::log("vibration: renhdrum.dll would not load (error %lu)", GetLastError());
    return m;
}

void* get_sym(LibHandle m, const char* name) { return reinterpret_cast<void*>(GetProcAddress(m, name)); }
void close_lib(LibHandle m) { FreeLibrary(m); }
void set_thread_name(const char*) { SetThreadDescription(GetCurrentThread(), L"dualsense-haptics"); }
#else
using LibHandle = void*;
constexpr const char* kLibName = "librenhdrum.so";

LibHandle open_beside_exe() {
    char exe[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0 || size_t(n) >= sizeof(exe)) return nullptr;
    exe[n] = '\0';
    std::string path(exe, size_t(n));
    const size_t slash = path.find_last_of('/');
    path.resize(slash == std::string::npos ? 0 : slash + 1);
    path += kLibName;
    if (access(path.c_str(), F_OK) != 0) {
        nx::log("vibration: %s is not beside the game: the DualSense plays the plain rumble", kLibName);
        return nullptr;
    }
    void* m = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m) {
        const char* err = dlerror();
        nx::log("vibration: %s would not load (%s)", kLibName, err ? err : "unknown error");
    }
    return m;
}

void* get_sym(LibHandle m, const char* name) { return dlsym(m, name); }
void close_lib(LibHandle m) { dlclose(m); }
void set_thread_name(const char* name) { pthread_setname_np(pthread_self(), name); }
#endif

// renhdrum.dll / librenhdrum.so from beside the game, by its full path (no search of PATH or the working folder)
bool load_library() {
    LibHandle m = open_beside_exe();
    if (!m) return false;
    g_api.version = reinterpret_cast<decltype(Api::version)>(get_sym(m, "renhdrum_version"));
    g_api.create = reinterpret_cast<decltype(Api::create)>(get_sym(m, "renhdrum_dualsense_dsp_create"));
    g_api.destroy = reinterpret_cast<decltype(Api::destroy)>(get_sym(m, "renhdrum_dualsense_dsp_destroy"));
    g_api.set_half = reinterpret_cast<decltype(Api::set_half)>(get_sym(m, "renhdrum_dualsense_dsp_set_half_target"));
    g_api.fill = reinterpret_cast<decltype(Api::fill)>(get_sym(m, "renhdrum_dualsense_dsp_fill_f32"));
    g_api.set_speaker = reinterpret_cast<decltype(Api::set_speaker)>(get_sym(m, "renhdrum_dualsense_dsp_set_speaker"));
    g_api.push_audio = reinterpret_cast<decltype(Api::push_audio)>(get_sym(m, "renhdrum_game_audio_push"));
    g_api.build_bt = reinterpret_cast<decltype(Api::build_bt)>(get_sym(m, "renhdrum_dualsense_dsp_build_bt_report"));
    g_api.build_bt36 = reinterpret_cast<decltype(Api::build_bt36)>(get_sym(m, "renhdrum_dualsense_dsp_build_bt36_report"));
    if (!g_api.version || !g_api.create || !g_api.destroy || !g_api.set_half || !g_api.fill) {
        nx::log("vibration: %s lacks the DualSense functions: the plain rumble", kLibName);
        close_lib(m);
        return false;
    }
    const uint32_t v = g_api.version();
    if ((v >> 16) != (kMinAbi >> 16) || v < kMinAbi) {
        nx::log("vibration: %s is version %u.%u.%u, this build wants >= %u.%u.%u: the plain rumble", kLibName,
                (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF, (kMinAbi >> 16) & 0xFF, (kMinAbi >> 8) & 0xFF,
                kMinAbi & 0xFF);
        close_lib(m);
        return false;
    }
    // (no Switch 2 mode: Super Mario Bros. Wonder is a Switch 1 game, which is RenHDrum's default)
    nx::log("vibration: RenHDrum %u.%u.%u loaded", (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return true;
}

// ---- per-controller slots (g_lk for lifecycle/routing, slot.dsp_lk for DSP) ------------------------------------------
constexpr size_t kMaxControllers = 4;

int scaled_strength_percent(int raw_pct) {
    const float n = std::clamp(float(raw_pct) / 100.0f, 0.0f, 1.0f);
    return int(std::lround(100.0f * n * std::sqrt(n)));
}

template <typename CharT> std::string norm_hex(const CharT* s) {
    std::string out;
    if (!s) return out;
    for (; *s; ++s) {
        const auto c = static_cast<unsigned int>(*s);
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) out.push_back(char(c));
        else if (c >= 'A' && c <= 'F') out.push_back(char(c - 'A' + 'a'));
    }
    return out;
}

struct Slot {
    std::mutex dsp_lk;
    Dsp* dsp = nullptr;

    // Under g_lk:
    uint32_t id = 0;
    uint64_t order = 0;  // recognition order (smallest eligible owns Talking Flower speaker)
    bool connected = false;
    bool want_open = false;
    bool want_bt = false;
    std::string path;
    std::string serial;
    uint16_t pid = 0x0CE6;
    int strength = 100;
    int64_t at[2] = {0, 0};
    bool quiet[2] = {true, true};
    bool is_open = false;
    bool open_bt = false;
    int open_dsp_vol = 100;
    int64_t retry_at = 0;
    int bt_open_fails = 0;
    int bt_write_fails = 0;
    bool bt_write_logged = false;
    bool open_failed_perm = false;

    // Worker-owned transport handles:
    SDL_AudioDeviceID audio_dev = 0;
    SDL_AudioStream* stream = nullptr;
    SDL_hid_device* hid = nullptr;

    // Lock-free hot-path state:
    std::atomic<uint32_t> owned_id{0};
    std::atomic<int> gain_percent{100};
    std::atomic<int64_t> last_loud_ms{0};
    std::atomic<bool> is_speaker{false};
};

std::mutex g_lk;
std::array<Slot, kMaxControllers> g_slots;
uint64_t g_next_order = 0;
std::atomic<int> g_global_strength{100};
std::atomic<int> g_speaker_slot_idx{-1};  // index of first recognized DualSense with active speaker, else -1
bool g_thread_started = false;

void feed_locked(Slot& s, int side, float al, float fl, float ah, float fh) {  // (s.dsp_lk held)
    if (s.dsp) g_api.set_half(s.dsp, side == 1, al, fl, ah, fh);
}

// Find existing slot by id, or allocate a free slot (g_lk held).
Slot* find_slot(uint32_t id) {
    for (auto& s : g_slots)
        if (s.id == id) return &s;
    return nullptr;
}

Slot* find_or_alloc_slot(uint32_t id) {  // (g_lk held)
    if (Slot* s = find_slot(id)) return s;
    for (auto& s : g_slots) {
        if (s.id == 0 && !s.is_open) {
            s.id = id;
            s.order = ++g_next_order;
            s.connected = false;
            s.want_open = false;
            s.want_bt = false;
            s.path.clear();
            s.serial.clear();
            s.pid = 0x0CE6;
            s.strength = g_global_strength.load(std::memory_order_relaxed);
            s.gain_percent.store(s.strength, std::memory_order_relaxed);
            s.last_loud_ms.store(0, std::memory_order_relaxed);
            s.at[0] = s.at[1] = 0;
            s.quiet[0] = s.quiet[1] = true;
            s.retry_at = 0;
            s.bt_open_fails = s.bt_write_fails = 0;
            s.bt_write_logged = s.open_failed_perm = false;
            return &s;
        }
    }
    return nullptr;
}

bool slot_eligible_for_speaker(const Slot& s) {  // (g_lk held)
    if (s.id == 0 || s.open_failed_perm) return false;
    if (!s.connected && !s.want_open) return false;
    if (!speaker_enabled() || !g_api.set_speaker || !g_api.push_audio) return false;
    if (s.want_bt && !g_api.build_bt36) return false;
    return true;
}

uint32_t pick_speaker_target_id() {  // (g_lk held)
    const Slot* best = nullptr;
    for (const auto& s : g_slots) {
        if (!slot_eligible_for_speaker(s)) continue;
        if (!best || s.order < best->order) best = &s;
    }
    return best ? best->id : 0;
}

void sync_speaker_routing() {  // (g_lk held)
    const uint32_t target_id = pick_speaker_target_id();
    const int spk_vol = speaker_percent();
    int ready_idx = -1;
    const int64_t ms = now_ms();
    for (size_t i = 0; i < kMaxControllers; ++i) {
        Slot& s = g_slots[i];
        const bool is_target = target_id != 0 && s.id == target_id;
        if (is_target && !s.want_open) {
            s.want_open = true;
            s.last_loud_ms.store(ms, std::memory_order_relaxed);
        }
        const bool ready = is_target && s.is_open && (!s.open_bt || g_api.build_bt36 != nullptr);
        if (s.is_speaker.exchange(ready, std::memory_order_acq_rel) != ready) {
            std::lock_guard dlk(s.dsp_lk);
            apply_speaker_gate(s.dsp, ready, spk_vol);
        }
        if (ready) ready_idx = int(i);
    }
    g_speaker_slot_idx.store(ready_idx, std::memory_order_release);
}

// ---- over USB: each wired DualSense's four-channel sound card --------------------------------------------------------
void SDLCALL pull(void* userdata, SDL_AudioStream* stream, int additional, int) {
    auto* s = static_cast<Slot*>(userdata);
    constexpr int kChunk = 256;
    float buf[kChunk * 4];
    int frames = additional / int(4 * sizeof(float));
    const float gain_norm = std::clamp(float(s->gain_percent.load(std::memory_order_relaxed)) / 100.0f, 0.0f, 1.0f);
    const float gain = gain_norm * std::sqrt(gain_norm);  // x^1.5 keeps 20-30% tactile while softening 40-70%
    const bool spk_on = s->is_speaker.load(std::memory_order_relaxed);
    // RenHDrum's set_speaker behaves as an on/off gate rather than an attenuator; apply an audio taper here.
    const float spk_norm = spk_on ? float(speaker_percent()) / 100.0f : 0.0f;
    const float spk_gain = spk_norm * spk_norm;
    while (frames > 0) {
        const int n = std::min(frames, kChunk);
        bool filled = false;
        {
            std::lock_guard lk(s->dsp_lk);
            if (s->dsp) filled = g_api.fill(s->dsp, buf, size_t(n)) >= 0;
        }
        if (!filled) {
            std::memset(buf, 0, size_t(n) * 4 * sizeof(float));
        } else {
            // ch 1 is the controller speaker (only on first DualSense); ch 2..3 are the voice coils.
            float spk_peak = 0.0f;
            for (int i = 0; i < n; ++i) {
                if (spk_on) {
                    const float spk = std::clamp(buf[i * 4 + 1] * spk_gain, -1.0f, 1.0f);
                    spk_peak = std::max(spk_peak, std::abs(spk));
                    buf[i * 4 + 1] = spk;
                } else {
                    buf[i * 4 + 1] = 0.0f;
                }
                for (int ch = 2; ch < 4; ++ch) {
                    const float v = buf[i * 4 + ch] * gain;
                    buf[i * 4 + ch] = std::clamp(v, -1.0f, 1.0f);
                }
            }
            if (spk_peak > 1e-4f) {
                static std::atomic<bool> logged_spk{false};
                if (!logged_spk.exchange(true, std::memory_order_relaxed))
                    nx::log("vibration: DualSense speaker PCM active (ch1 peak %.3f)", double(spk_peak));
            }
        }
        SDL_PutAudioStreamData(stream, buf, n * 4 * int(sizeof(float)));
        frames -= n;
    }
}

bool audio_dev_claimed(SDL_AudioDeviceID dev) {
    std::lock_guard lk(g_lk);
    for (const auto& s : g_slots)
        if (s.is_open && !s.open_bt && s.audio_dev == dev) return true;
    return false;
}

bool usb_open(Slot& s) {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        nx::log("vibration: SDL audio unavailable: %s", SDL_GetError());
        return false;
    }
    int count = 0;
    SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);
    SDL_AudioDeviceID found = 0;
    int named = 0;
    for (int i = 0; devices && i < count; ++i) {
        const char* name = SDL_GetAudioDeviceName(devices[i]);
        if (!name || (!std::strstr(name, "DualSense") && !std::strstr(name, "Wireless Controller"))) continue;
        ++named;
        if (audio_dev_claimed(devices[i])) continue;
        SDL_AudioSpec spec;
        int frames = 0;
        if (!found && SDL_GetAudioDeviceFormat(devices[i], &spec, &frames) && spec.channels >= 4) found = devices[i];
    }
    SDL_free(devices);
    if (!found) {
        nx::log("vibration: %d playback devices named for a DualSense, none free with four channels: the plain rumble",
                named);
        return false;
    }
    SDL_AudioSpec want{};
    want.format = SDL_AUDIO_F32;
    want.channels = 4;
    want.freq = 48000;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");  // ~10 ms: the vibration is not to lag
    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(found, &want, pull, &s);
    SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES);
    if (!stream) {
        nx::log("vibration: the DualSense's sound card would not open: %s", SDL_GetError());
        return false;
    }
    s.audio_dev = found;
    s.stream = stream;
    SDL_ResumeAudioStreamDevice(stream);
    nx::log("vibration: DualSense #%llu voice coils on its cable (48 kHz, four channels)",
            (unsigned long long)s.order);
    return true;
}

void usb_close(Slot& s) {
    SDL_AudioStream* stream = s.stream;
    s.stream = nullptr;
    s.audio_dev = 0;
    if (stream) SDL_DestroyAudioStream(stream);  // (waits for pull(), which only takes s.dsp_lk)
}

// ---- over Bluetooth: HID output reports 0x36 (haptics+speaker) or 0x32 (haptics-only) ------------------------------
bool hid_path_claimed(const char* path) {
    if (!path) return false;
    std::lock_guard lk(g_lk);
    for (const auto& s : g_slots)
        if (s.is_open && s.open_bt && s.path == path) return true;
    return false;
}

bool bt_open(Slot& s, const std::string& hint_path, const std::string& serial, uint16_t pid, const char*& opened_via) {
    opened_via = "";
    if (SDL_hid_init() < 0) {
        nx::log("vibration: SDL HID init failed: %s", SDL_GetError());
        return false;
    }
    if (!hint_path.empty() && hint_path.find("hidraw") != std::string::npos) {
        if (SDL_hid_device* d = SDL_hid_open_path(hint_path.c_str())) {
            s.hid = d;
            opened_via = "SDL_GetGamepadPath";
            return true;
        }
    }
    const std::string want_ser = norm_hex(serial.c_str());
    SDL_hid_device_info* devs = SDL_hid_enumerate(0x054C, 0);
    std::string fallback_path;
    std::string matched_path;
    for (SDL_hid_device_info* cur = devs; cur; cur = cur->next) {
        if (cur->product_id != pid && cur->product_id != 0x0CE6 && cur->product_id != 0x0DF2) continue;
        if (cur->bus_type != SDL_HID_API_BUS_BLUETOOTH || !cur->path) continue;
        if (!want_ser.empty() && norm_hex(cur->serial_number) == want_ser) {
            matched_path = cur->path;
            break;
        }
        if (fallback_path.empty() && !hid_path_claimed(cur->path)) fallback_path = cur->path;
    }
    SDL_free(devs);
    const std::string& chosen = !matched_path.empty() ? matched_path : fallback_path;
    if (chosen.empty()) {
        nx::log("vibration: DualSense Bluetooth HID device not found (fallback to plain rumble)");
        return false;
    }
    SDL_hid_device* d = SDL_hid_open_path(chosen.c_str());
    if (!d) {
        nx::log("vibration: DualSense Bluetooth HID (%s) would not open: %s (plain rumble)", chosen.c_str(),
                SDL_GetError());
        return false;
    }
    s.hid = d;
    if (!matched_path.empty() || !fallback_path.empty()) {
        std::lock_guard lk(g_lk);
        s.path = chosen;
    }
    opened_via = !matched_path.empty() ? "hid_enumerate(serial)" : "hid_enumerate";
    return true;
}

void bt_close(Slot& s) {
    SDL_hid_device* d = s.hid;
    s.hid = nullptr;
    if (d) SDL_hid_close(d);
}

void close_slot(Slot& s, bool clear_identity) {
    s.owned_id.store(0, std::memory_order_release);
    s.is_speaker.store(false, std::memory_order_release);
    {
        std::lock_guard lk(g_lk);
        s.is_open = false;
        sync_speaker_routing();
    }
    usb_close(s);
    bt_close(s);
    Dsp* dsp = nullptr;
    {
        std::lock_guard dlk(s.dsp_lk);
        dsp = s.dsp;
        s.dsp = nullptr;
    }
    if (dsp) g_api.destroy(dsp);
    std::lock_guard lk(g_lk);
    s.open_bt = false;
    s.open_dsp_vol = 100;
    s.bt_write_fails = 0;
    s.bt_write_logged = false;
    if (clear_identity && !s.connected && !s.want_open) {
        s.id = 0;
        s.order = 0;
        s.path.clear();
        s.serial.clear();
    }
}

void worker() {
    set_thread_name("dualsense-haptics");
    auto next_bt = std::chrono::steady_clock::now();
    for (;;) {
        const int64_t ms = now_ms();
        bool any_bt_open = false;

        for (size_t i = 0; i < kMaxControllers; ++i) {
            Slot& s = g_slots[i];

            uint32_t id = 0;
            bool want_open = false, want_bt = false, is_open = false, open_bt = false;
            bool disconnected_or_idle = false, mode_changed = false;
            std::string path, serial;
            uint16_t pid = 0x0CE6;
            int strength = 100, open_dsp_vol = 100;
            int64_t retry_at = 0;
            bool perm_failed = false;

            {
                std::lock_guard lk(g_lk);
                if (s.id == 0 && !s.is_open) continue;
                {
                    std::lock_guard dlk(s.dsp_lk);
                    for (int side = 0; side < 2; ++side)
                        if (s.at[side] && !s.quiet[side] && ms - s.at[side] > kStaleMs)
                            feed_locked(s, side, 0.0f, kFreqLow, 0.0f, kFreqHigh), s.quiet[side] = true;
                }
                const bool is_spk_target = pick_speaker_target_id() == s.id && s.id != 0;
                const int64_t last_loud = s.last_loud_ms.load(std::memory_order_relaxed);
                if (!is_spk_target && s.is_open && last_loud && ms - last_loud > kIdleCloseMs) s.want_open = false;
                if (!s.connected && s.is_open && !s.want_open) disconnected_or_idle = true;
                if (s.is_open && (!s.want_open || s.open_bt != s.want_bt)) mode_changed = true;

                id = s.id;
                want_open = s.want_open;
                want_bt = s.want_bt;
                is_open = s.is_open;
                open_bt = s.open_bt;
                path = s.path;
                serial = s.serial;
                pid = s.pid;
                strength = s.strength;
                open_dsp_vol = s.open_dsp_vol;
                retry_at = s.retry_at;
                perm_failed = s.open_failed_perm;
            }

            if (is_open && (disconnected_or_idle || mode_changed)) {
                close_slot(s, true);
                continue;
            }

            if (want_open && !is_open && !perm_failed && ms >= retry_at && id) {
                if (want_bt && !g_api.build_bt && !g_api.build_bt36) {
                    std::lock_guard lk(g_lk);
                    s.open_failed_perm = true;
                    s.want_open = false;
                    sync_speaker_routing();
                    continue;
                }
                const int init_vol = want_bt ? scaled_strength_percent(strength) : 100;
                Dsp* dsp = g_api.create(init_vol, false);
                if (dsp) {
                    bool as_speaker = false;
                    {
                        std::lock_guard lk(g_lk);
                        as_speaker = (pick_speaker_target_id() == id) && (!want_bt || g_api.build_bt36 != nullptr);
                    }
                    apply_speaker_gate(dsp, as_speaker, speaker_percent());
                    {
                        std::lock_guard dlk(s.dsp_lk);
                        s.dsp = dsp;
                    }
                    const char* bt_via = "";
                    const bool ok = want_bt ? bt_open(s, path, serial, pid, bt_via) : usb_open(s);
                    if (ok) {
                        bool is_spk_now = false;
                        {
                            std::lock_guard lk(g_lk);
                            s.is_open = true;
                            s.open_bt = want_bt;
                            s.open_dsp_vol = init_vol;
                            s.bt_open_fails = 0;
                            s.bt_write_fails = 0;
                            s.bt_write_logged = false;
                            sync_speaker_routing();
                            is_spk_now = s.is_speaker.load(std::memory_order_relaxed);
                        }
                        s.owned_id.store(id, std::memory_order_release);
                        is_open = true;
                        open_bt = want_bt;
                        open_dsp_vol = init_vol;
                        if (want_bt) {
                            nx::log("vibration: DualSense #%llu over Bluetooth (%s, report %s)",
                                    (unsigned long long)s.order, bt_via, is_spk_now ? "0x36" : "0x32");
                        }
                        if (is_spk_now) {
                            nx::log("vibration: DualSense #%llu speaker ready (vol %d%%)",
                                    (unsigned long long)s.order, speaker_percent());
                        }
                    } else {
                        close_slot(s, false);
                        std::lock_guard lk(g_lk);
                        if (want_bt) {
                            ++s.bt_open_fails;
                            if (s.bt_open_fails >= kBtMaxOpenFails) {
                                s.open_failed_perm = true;
                                s.want_open = false;
                            }
                        } else {
                            s.open_failed_perm = true;
                            s.want_open = false;
                        }
                        s.retry_at = ms + kRetryMs;
                        sync_speaker_routing();
                        continue;
                    }
                } else {
                    std::lock_guard lk(g_lk);
                    s.retry_at = ms + kRetryMs;
                    continue;
                }
            }

            if (!is_open) continue;

            if (!open_bt) {
                s.gain_percent.store(std::clamp(strength, 0, 100), std::memory_order_relaxed);
                continue;
            }

            any_bt_open = true;
            const int target_vol = scaled_strength_percent(strength);
            if (strength > 0 && target_vol > 0 && target_vol != open_dsp_vol) {
                if (Dsp* fresh = g_api.create(target_vol, false)) {
                    const bool is_spk = s.is_speaker.load(std::memory_order_relaxed);
                    apply_speaker_gate(fresh, is_spk, speaker_percent());
                    Dsp* old = nullptr;
                    {
                        std::lock_guard dlk(s.dsp_lk);
                        old = s.dsp;
                        s.dsp = fresh;
                    }
                    {
                        std::lock_guard lk(g_lk);
                        s.open_dsp_vol = target_vol;
                    }
                    if (old) g_api.destroy(old);
                }
            }

            uint8_t report[kBt36ReportSize];
            int rep_len = 0;
            int32_t rc = 0;
            {
                std::lock_guard dlk(s.dsp_lk);
                const bool use_bt36 = g_api.build_bt36 && s.is_speaker.load(std::memory_order_relaxed);
                if (s.dsp) {
                    if (use_bt36) {
                        rc = g_api.build_bt36(s.dsp, nullptr, 0, report);
                        rep_len = int(kBt36ReportSize);
                    } else if (g_api.build_bt) {
                        rc = g_api.build_bt(s.dsp, kBtBufLenDefault, report);
                        rep_len = int(kBtReportSize);
                    }
                }
            }
            if (rc == 1 && s.hid && rep_len > 0) {
                const int written = SDL_hid_write(s.hid, report, size_t(rep_len));
                if (written < 0) {
                    ++s.bt_write_fails;
                    if (!s.bt_write_logged) {
                        s.bt_write_logged = true;
                        nx::log("vibration: DualSense #%llu Bluetooth HID write failed: %s",
                                (unsigned long long)s.order, SDL_GetError());
                    }
                    if (s.bt_write_fails >= kBtMaxWriteFails) {
                        close_slot(s, false);
                        std::lock_guard lk(g_lk);
                        s.retry_at = ms + kRetryMs;
                    }
                } else {
                    s.bt_write_fails = 0;
                    s.bt_write_logged = false;
                }
            }
        }

        if (any_bt_open) {
            next_bt += std::chrono::nanoseconds(kBtPeriodNs);
            const auto now_tp = std::chrono::steady_clock::now();
            if (now_tp - next_bt > std::chrono::milliseconds(40)) {
                next_bt = now_tp + std::chrono::nanoseconds(kBtPeriodNs);
            }
            std::this_thread::sleep_until(next_bt);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            next_bt = std::chrono::steady_clock::now();
        }
    }
}

bool ensure_started() {  // (g_lk held)
    if (!g_thread_started) {
        g_thread_started = true;
        g_loaded = load_library();
        if (g_loaded) std::thread(worker).detach();
    }
    return g_loaded;
}

}  // namespace

void play(uint32_t sdl_id, const float left[4], const float right[4], int strength, bool bluetooth,
          const char* hid_path, const char* serial, uint16_t product_id) {
    if (!enabled() || !sdl_id) return;
    std::lock_guard lk(g_lk);
    if (!ensure_started()) return;
    Slot* s = find_or_alloc_slot(sdl_id);
    if (!s) return;
    s->connected = true;
    if (s->want_bt != bluetooth) s->open_failed_perm = false, s->bt_open_fails = 0;
    s->want_bt = bluetooth;
    if (hid_path && *hid_path) s->path = hid_path;
    else if (!bluetooth) s->path.clear();
    if (serial && *serial) s->serial = serial;
    else if (!bluetooth) s->serial.clear();
    if (product_id) s->pid = product_id;
    s->strength = std::clamp(strength, 0, 100);
    g_global_strength.store(s->strength, std::memory_order_relaxed);
    const int64_t ms = now_ms();
    const bool zero = s->strength <= 0;
    {
        std::lock_guard dlk(s->dsp_lk);
        const float* sides[2] = {left, right};
        for (int side = 0; side < 2; ++side) {
            const float* v = sides[side];
            const float al = v[0] > 0.0f ? std::min(v[0], 1.0f) : 0.0f;  // (also a NaN: 0)
            const float ah = v[2] > 0.0f ? std::min(v[2], 1.0f) : 0.0f;
            const float fl = v[1] > 0.0f ? v[1] : kFreqLow, fh = v[3] > 0.0f ? v[3] : kFreqHigh;
            feed_locked(*s, side, zero ? 0.0f : al, fl, zero ? 0.0f : ah, fh);
            s->at[side] = ms;
            s->quiet[side] = false;
            if (!zero && (al > 0.0f || ah > 0.0f) && !s->open_failed_perm) {
                s->last_loud_ms.store(ms, std::memory_order_relaxed);
                s->want_open = true;
            }
        }
    }
    sync_speaker_routing();
}

bool owns(uint32_t sdl_id) {
    if (!sdl_id) return false;
    for (const auto& s : g_slots)
        if (s.owned_id.load(std::memory_order_acquire) == sdl_id) return true;
    return false;
}

void set_strength(int strength) {
    const int clamped = std::clamp(strength, 0, 100);
    g_global_strength.store(clamped, std::memory_order_relaxed);
    std::lock_guard lk(g_lk);
    for (auto& s : g_slots) {
        if (s.id == 0 && !s.is_open) continue;
        s.strength = clamped;
        s.gain_percent.store(clamped, std::memory_order_relaxed);
        if (clamped <= 0) {
            std::lock_guard dlk(s.dsp_lk);
            feed_locked(s, 0, 0.0f, kFreqLow, 0.0f, kFreqHigh);
            feed_locked(s, 1, 0.0f, kFreqLow, 0.0f, kFreqHigh);
        }
    }
}

void notify_connected(uint32_t sdl_id, bool bluetooth, const char* hid_path, const char* serial, uint16_t product_id) {
    if (!enabled() || !sdl_id) return;
    std::lock_guard lk(g_lk);
    if (!ensure_started()) return;
    Slot* s = find_or_alloc_slot(sdl_id);
    if (!s) return;
    s->connected = true;
    if (s->want_bt != bluetooth) s->open_failed_perm = false, s->bt_open_fails = 0;
    s->want_bt = bluetooth;
    s->path = hid_path ? hid_path : "";
    s->serial = serial ? serial : "";
    s->pid = product_id ? product_id : 0x0CE6;
    sync_speaker_routing();
}

void notify_disconnected(uint32_t sdl_id) {
    if (!sdl_id) return;
    std::lock_guard lk(g_lk);
    if (Slot* s = find_slot(sdl_id)) {
        s->connected = false;
        s->want_open = false;
        sync_speaker_routing();
    }
}

bool speaker_active() { return g_speaker_slot_idx.load(std::memory_order_acquire) >= 0; }

void configure_speaker(bool talk_flower_enabled, int speaker_volume_percent) {
    const int clamped_vol = std::clamp(speaker_volume_percent, 0, 100);
    g_cfg_speaker_enabled.store(talk_flower_enabled, std::memory_order_relaxed);
    g_cfg_speaker_vol.store(clamped_vol, std::memory_order_relaxed);
    if (!enabled()) return;
    std::lock_guard lk(g_lk);
    sync_speaker_routing();
    const int spk_vol = speaker_percent();
    for (auto& s : g_slots) {
        if (!s.is_open) continue;
        const bool is_spk = s.is_speaker.load(std::memory_order_relaxed);
        std::lock_guard dlk(s.dsp_lk);
        apply_speaker_gate(s.dsp, is_spk, spk_vol);
    }
}

void push_game_audio(uint32_t voice_id, const float* mono_or_stereo, size_t frames, int channels, int rate) {
    const int idx = g_speaker_slot_idx.load(std::memory_order_acquire);
    if (idx < 0 || idx >= int(kMaxControllers) || !mono_or_stereo || !frames || (channels != 1 && channels != 2)) return;
    Slot& s = g_slots[size_t(idx)];
    if (!s.is_speaker.load(std::memory_order_relaxed)) return;

    const bool is_bt = s.open_bt;
    if (is_bt) {
        const int spk_pct = speaker_percent();
        if (spk_pct <= 0) return;
        const float p = float(spk_pct) / 100.0f;
        const float spk_gain = p * p;
        float scaled[1024];
        const size_t max_chunk = sizeof(scaled) / (sizeof(float) * size_t(channels));
        std::lock_guard dlk(s.dsp_lk);
        if (!s.dsp || !g_api.push_audio) return;
        size_t off = 0;
        while (off < frames) {
            const size_t n = std::min(frames - off, max_chunk);
            const size_t samples = n * size_t(channels);
            for (size_t i = 0; i < samples; ++i) scaled[i] = mono_or_stereo[off * size_t(channels) + i] * spk_gain;
            const int rc = g_api.push_audio(s.dsp, voice_id, 1 /* RENHDRUM_SND_DEVICE */, scaled, n, channels, rate);
            static std::atomic<bool> logged_push_bt{false};
            if (!logged_push_bt.exchange(true, std::memory_order_relaxed)) {
                nx::log("vibration: push_game_audio[BT](voice=%u, frames=%zu, ch=%d, rate=%d) -> %d", voice_id, n,
                        channels, rate, rc);
            }
            off += n;
        }
        s.last_loud_ms.store(now_ms(), std::memory_order_relaxed);
        return;
    }

    std::lock_guard dlk(s.dsp_lk);
    if (s.dsp && g_api.push_audio) {
        const int rc = g_api.push_audio(s.dsp, voice_id, 1 /* RENHDRUM_SND_DEVICE */, mono_or_stereo, frames, channels, rate);
        s.last_loud_ms.store(now_ms(), std::memory_order_relaxed);
        static std::atomic<bool> logged_push{false};
        if (!logged_push.exchange(true, std::memory_order_relaxed)) {
            nx::log("vibration: push_game_audio(voice=%u, frames=%zu, ch=%d, rate=%d) -> %d", voice_id, frames,
                    channels, rate, rc);
        }
    }
}

}  // namespace nx::dualsense
