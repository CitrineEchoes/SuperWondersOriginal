// nn::audio AudioOut at the API level. FMOD (inside main) mixes s16 stereo 48 kHz into AudioOutBuffers and appends
// them; a player thread hands each one to the platform's audio device (XAudio2 / AAudio / SDL3) and gives it back to
// the game (released + system event signalled) when it has been played, so the device clock paces FMOD's mixer.
// Without a device the same pacing runs on a timer. Audio input reports no devices. SDK 16 games (Wonder) use the
// AudioRenderer instead, rendered in process; its final mix goes to the same device (see below).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dualsense_haptics.h"
#include "kernel.h"
#include "platform.h"

namespace nx {

namespace {

constexpr uint64_t kBytesPerSecond = 48000 * 2 * 2;
constexpr uint32_t kMaxInFlight = 4;  // buffers queued in the device (4 x ~21 ms)

// Our AudioOutBuffer layout (only our HLE reads it): {void* data; u64 capacity; u64 size}.
struct Out {
    std::mutex lock;
    std::condition_variable cv;
    std::deque<uint64_t> queued, released;
    std::shared_ptr<EventState> event = std::make_shared<EventState>();
    bool started = false;
};
Out g_out;

void release(void* ctx) {
    std::lock_guard lk(g_out.lock);
    g_out.released.push_back(reinterpret_cast<uint64_t>(ctx));
    g_out.event->signaled = true;
    notify_all();
    g_out.cv.notify_all();
}

// The platform device has one completion callback: AudioOut buffers are guest addresses, the renderer's blocks
// live in g_render (below) and go back to its free list.
void render_block_done(void* ctx);
bool render_owns(void* ctx);

void device_done(void* ctx) {
    if (render_owns(ctx))
        render_block_done(ctx);
    else
        release(ctx);
}

std::atomic<int> g_audio_mode{0};          // 0 Stereo, 1 Mono, 2 5.1 Surround (PCM)
std::atomic<int> g_stereo_separation{100}; // 0..100%
std::atomic<int> g_device_channels{2};

bool device_open() {
    static const bool ok = [] {
        const int want = g_audio_mode.load(std::memory_order_relaxed) == 2 ? 6 : 2;
        if (plat::audio_open(device_done, want)) {
            g_device_channels.store(want, std::memory_order_relaxed);
            return true;
        }
        if (want == 6 && plat::audio_open(device_done, 2)) {
            log("audio: 5.1 surround device unavailable, falling back to 2-channel stereo");
            g_device_channels.store(2, std::memory_order_relaxed);
            return true;
        }
        return false;
    }();
    return ok;
}

void player() {
    bool device = device_open();
    log("audio: %s", device ? "device output (48 kHz stereo s16)" : "no audio device, timer pacing");
    using clock = std::chrono::steady_clock;
    auto next = clock::now();
    for (;;) {
        uint64_t buf = 0, size = 0;
        {
            std::unique_lock lk(g_out.lock);
            auto ready = [&] {
                return g_out.started && !g_out.queued.empty() && (!device || plat::audio_queued() < kMaxInFlight);
            };
            g_out.cv.wait_for(lk, std::chrono::milliseconds(5), ready);
            if (!ready()) continue;
            buf = g_out.queued.front();
            g_out.queued.pop_front();
            size = ld<uint64_t>(buf + 16);
        }
        if (device && plat::audio_submit(reinterpret_cast<const void*>(ld<uint64_t>(buf)), size,
                                         reinterpret_cast<void*>(buf)))
            continue;
        next = std::max(next, clock::now() - std::chrono::milliseconds(50));
        next += std::chrono::microseconds(size * 1000000 / kBytesPerSecond);
        std::this_thread::sleep_until(next);
        release(reinterpret_cast<void*>(buf));
    }
}

void InitializeAudioOutParameter(CPU& c) {  // {u32 sample_rate; u16 channels; u16 reserved}
    st<uint32_t>(c.x[0], 0);
    st<uint16_t>(c.x[0] + 4, 0);
    st<uint16_t>(c.x[0] + 6, 0);
}

void OpenDefaultAudioOut(CPU& c) {  // (AudioOut*, os::SystemEvent*, const AudioOutParameter&)
    uint64_t out = c.x[0], sysev = c.x[1];
    // Give the guest a system event backed by our kernel event: nn::os::AttachSystemEvent(type, read, managed,
    // write, managed, clear mode = manual).
    auto w = std::make_shared<KEvent>();
    auto r = std::make_shared<KEvent>();
    w->state = r->state = g_out.event;
    uint32_t hr = handle_add(r), hw = handle_add(w);
    uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    uint64_t saved[8];
    for (int k = 0; k < 8; k++) saved[k] = c.x[k];
    c.x[0] = sysev;
    c.x[1] = hr;
    c.x[2] = 1;
    c.x[3] = hw;
    c.x[4] = 1;
    c.x[5] = 1;  // manual clear
    call(c, attach);
    for (int k = 0; k < 8; k++) c.x[k] = saved[k];
    st<uint64_t>(out, 0xA0D10);  // opaque
    static std::once_flag once;
    std::call_once(once, [] { std::thread(player).detach(); });
    c.x[0] = 0;
}

void StartAudioOut(CPU& c) {
    std::lock_guard lk(g_out.lock);
    g_out.started = true;
    g_out.cv.notify_all();
    c.x[0] = 0;
}

void StopAudioOut(CPU&) {
    std::lock_guard lk(g_out.lock);
    g_out.started = false;
}

void CloseAudioOut(CPU&) {}

void SetAudioOutBufferInfo(CPU& c) {  // (AudioOutBuffer*, void* data, size_t capacity, size_t size)
    st<uint64_t>(c.x[0], c.x[1]);
    st<uint64_t>(c.x[0] + 8, c.x[2]);
    st<uint64_t>(c.x[0] + 16, c.x[3]);
}

void GetAudioOutBufferDataPointer(CPU& c) { c.x[0] = ld<uint64_t>(c.x[0]); }

void AppendAudioOutBuffer(CPU& c) {  // (AudioOut*, AudioOutBuffer*)
    std::lock_guard lk(g_out.lock);
    g_out.queued.push_back(c.x[1]);
    g_out.cv.notify_all();
    c.x[0] = 1;  // bool: appended
}

void GetReleasedAudioOutBuffer(CPU& c) {
    std::lock_guard lk(g_out.lock);
    if (g_out.released.empty()) {
        c.x[0] = 0;
        return;
    }
    c.x[0] = g_out.released.front();
    g_out.released.pop_front();
    if (g_out.released.empty()) g_out.event->signaled = false;
}

void ListAudioIns(CPU& c) { c.x[0] = 0; }
void audio_in_fail(CPU& c) { c.x[0] = (1u << 9) | 153u; }  // audio: not found
void zero(CPU& c) { c.x[0] = 0; }

// SDK 16 (Super Mario Bros. Wonder): the AudioRenderer. The sdk carries the renderer's server side too and can
// reach it in process ("direct function call") instead of over IPC to audren:u: hand out that one.
// Both return nn::sf::SharedPointer<IAudioRendererManager> through x8.
void CreateAudioRendererManagerByHipc(CPU& c) {
    static uint64_t dfc = find_symbol("_ZN2nn5audio31CreateAudioRendererManagerByDfcEv");
    if (!dfc) fatal("CreateAudioRendererManagerByDfc not found");
    log("audio: AudioRenderer manager in process (DFC) instead of audren:u");
    call(c, dfc);
}

// The AudioRenderer, in process (DFC). On the console the ADSP renders one audio frame every 5 ms and signals the
// renderer's system event, which paces the game's sound thread. In process nothing does that on its own: the
// renderer object (AudioRendererManagerImpl::AudioRendererImpl) has ExecuteAudioRendererRendering, which generates
// the frame's commands and runs the sdk's own DSP command processor on the calling thread, and its render system
// (impl + 0x60) signals its own event, which has no kernel object in process. A guest thread of ours renders every
// 5 ms and signals the game's event itself, then sends the frame's final mix to the host device.
constexpr uint64_t kRendererVtableFallback = 0xd04910;    // SDK 16.2.0 fallback if symbol is absent
constexpr uint64_t kExecuteRenderingFallback = 0x20cac8;  // SDK 16.2.0 fallback if symbol is absent
constexpr const char* kRendererVtableSym =
    "_ZTVN2nn2sf6detail38ObjectImplFactoryWithStatefulAllocatorINS0_13InterfaceInfoINS_5audio6detail14IAudioRendererEE"
    "4_tABINS7_5_tO2NINS4_6server24AudioRendererManagerImpl17AudioRendererImplEE4typeES6_E4typeENS0_"
    "24StatefulAllocationPolicyINS0_16ExpHeapAllocatorEEEE6ObjectE";
constexpr const char* kExecuteRenderingSym =
    "_ZN2nn5audio6server24AudioRendererManagerImpl17AudioRendererImpl29ExecuteAudioRendererRenderingEv";

// The in-process render system hands the client a readable handle of 0 for the renderer's event (there is no
// kernel event behind it), so the SystemEvent the game waits on is ours: an InterProcessEventType keeps its
// readable handle at +0x14 and its writable one at +0x18 (nn::os::detail::WaitInterProcessEvent, sdk+1305a0).
std::shared_ptr<EventState> g_audio_frame = std::make_shared<EventState>();

std::mutex g_renderers_lock;
std::vector<uint64_t> g_renderers;  // AudioRendererImpl*

uint64_t sdk_base() {
    static uint64_t base = [] {
        const LoadedModule* m = module_at(find_symbol("nvnBootstrapLoader"));
        return m ? m->base : 0;
    }();
    return base;
}

uint64_t renderer_vtable() {
    static uint64_t addr = [] {
        uint64_t sym = find_symbol(kRendererVtableSym);
        return sym ? sym : sdk_base() + kRendererVtableFallback;
    }();
    return addr;
}

uint64_t execute_rendering_fn() {
    static uint64_t addr = [] {
        uint64_t sym = find_symbol(kExecuteRenderingSym);
        return sym ? sym : sdk_base() + kExecuteRenderingFallback;
    }();
    return addr;
}

// The AudioRendererImpl behind an AudioRendererHandle: an sf object whose vtable pointer is that one, within two
// pointer hops of the handle.
uint64_t find_renderer(uint64_t handle) {
    uint64_t vptr = renderer_vtable() + 0x10;
    auto valid = [](uint64_t p) { return p >= kModuleBase && p < kKernelBase + kKernelSize && (p & 7) == 0; };
    for (uint64_t a = 0; a < 0x40; a += 8) {
        uint64_t p = ld<uint64_t>(handle + a);
        if (!valid(p)) continue;
        if (ld<uint64_t>(p) == vptr) return p + 0x10;
        for (uint64_t b = 0; b < 0x40; b += 8) {
            uint64_t q = ld<uint64_t>(p + b);
            if (valid(q) && ld<uint64_t>(q) == vptr) return q + 0x10;
        }
    }
    return 0;
}

// ---- the renderer's final mix to the host device ----
// The command list ends with a DeviceSink command (id 19) naming the final mix's buffers, but the sdk's DSP command
// processor skips it: on the console the ADSP's sink stage hands those buffers to the output device. So
// CommandListProcessor::Process is wrapped: after the real one has run the list, the sink's input mix buffers (s32
// samples in the PCM16 range, one buffer per channel) are summed into g_render.mix; the render thread converts each
// 5 ms frame to s16 stereo and queues it on the device. Command header: {u32 magic 0xcafebabe; u8 enabled; s8 id;
// s16 size; u32 estimated time}. DeviceSink (CommandBuffer::Generate<DeviceSink>, sdk+211e10): +0x128 the mix
// buffers (or the upsampler's), +0x130 input count, +0x134 s16 buffer index per input.
constexpr uint8_t kCmdDownMix6chTo2ch = 17, kCmdDeviceSink = 19;
constexpr int kFrame = 240;          // samples per 5 ms at 48 kHz
constexpr int kBlocks = 64;          // 320 ms of output blocks
constexpr uint32_t kMaxQueued = 12;  // 60 ms in the device queue: past that, frames are dropped
constexpr size_t kPrime = 4;         // after an underrun, 20 ms are gathered before playing again

struct RenderOut {
    std::mutex lock;
    int32_t mix[kFrame * 6] = {};
    bool mixed = false;
    int16_t blocks[kBlocks][kFrame * 6];
    std::vector<int> free, held;
    bool priming = true;
    // statistics since the last log, and the optional dump (NX_AUDIO_DUMP=file.wav: 10 s from the first sound)
    uint64_t frames = 0, dropped = 0, underruns = 0, silent = 0;
    double sum_sq = 0;
    int peak = 0;
    std::vector<int16_t> dump;
    RenderOut() {
        for (int k = kBlocks - 1; k >= 0; k--) free.push_back(k);
    }
};
RenderOut g_render;

bool render_owns(void* ctx) {
    auto p = static_cast<const uint8_t*>(ctx), b = reinterpret_cast<const uint8_t*>(g_render.blocks);
    return p >= b && p < b + sizeof g_render.blocks;
}

void render_block_done(void* ctx) {
    std::lock_guard lk(g_render.lock);
    g_render.free.push_back(int((static_cast<int16_t*>(ctx) - g_render.blocks[0]) / (kFrame * 6)));
}

void capture_device_sink(uint64_t proc) {  // proc: nn::audio::dsp::CommandListProcessor after Process
    uint64_t cmd = ld<uint64_t>(proc) + 0x20;  // the list header, then the commands (+8 is the cursor: at the end)
    uint32_t count = ld<uint32_t>(proc + 0x1c), samples = ld<uint32_t>(proc + 0x20), rate = ld<uint32_t>(proc + 0x28);
    uint32_t frames = rate == 48000 ? samples : kFrame;  // other rates: the upsampler's 48 kHz buffers
    bool downmixed = false;
    const int out_ch = g_device_channels.load(std::memory_order_relaxed);
    const int mode = g_audio_mode.load(std::memory_order_relaxed);
    const int sep = g_stereo_separation.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count && ld<uint32_t>(cmd) == 0xcafebabe; i++, cmd += ld<int16_t>(cmd + 6)) {
        if (!ld<uint8_t>(cmd + 4)) continue;
        uint8_t id = ld<uint8_t>(cmd + 5);
        if (id == kCmdDownMix6chTo2ch) downmixed = true;
        if (id != kCmdDeviceSink) continue;
        uint64_t buffers = ld<uint64_t>(cmd + 0x128);
        uint32_t inputs = ld<uint32_t>(cmd + 0x130);
        static bool once = false;
        if (!once) {
            once = true;
            log("audio: device sink '%s', %u inputs%s, %u samples at %u Hz -> %d ch host",
                reinterpret_cast<const char*>(cmd + 0x20), inputs,
                downmixed ? " (downmixed to stereo)" : "", samples, rate, out_ch);
        }
        if (!buffers || !inputs || frames != kFrame) continue;
        auto ch = [&](uint32_t k) {
            return reinterpret_cast<const int32_t*>(buffers + uint64_t(ld<int16_t>(cmd + 0x134 + 2 * k)) * frames * 4);
        };
        const int32_t* l = ch(0);
        const int32_t* r = inputs > 1 ? ch(1) : l;
        std::lock_guard lk(g_render.lock);
        if (out_ch == 6) {
            if (inputs >= 6 && !downmixed) {
                const int32_t* src[6] = {ch(0), ch(1), ch(2), ch(3), ch(4), ch(5)};
                for (int s = 0; s < kFrame; s++)
                    for (int k = 0; k < 6; k++)
                        g_render.mix[6 * s + k] = int32_t(
                            std::clamp<int64_t>(int64_t(g_render.mix[6 * s + k]) + src[k][s], INT32_MIN, INT32_MAX));
            } else {
                for (int s = 0; s < kFrame; s++) {
                    g_render.mix[6 * s + 0] = int32_t(
                        std::clamp<int64_t>(int64_t(g_render.mix[6 * s + 0]) + l[s], INT32_MIN, INT32_MAX));
                    g_render.mix[6 * s + 1] = int32_t(
                        std::clamp<int64_t>(int64_t(g_render.mix[6 * s + 1]) + r[s], INT32_MIN, INT32_MAX));
                }
            }
        } else {
            // Six channels without the sdk's own downmix (FL FR FC LFE RL RR): fold them to stereo here.
            const int32_t *c = nullptr, *rl = nullptr, *rr = nullptr;
            if (inputs >= 6 && !downmixed) c = ch(2), rl = ch(4), rr = ch(5);
            for (int s = 0; s < kFrame; s++) {
                int64_t a = l[s], b = r[s];
                if (c) {
                    a += (int64_t(c[s]) + rl[s]) * 707 / 1000;
                    b += (int64_t(c[s]) + rr[s]) * 707 / 1000;
                }
                if (mode == 1) {  // Mono
                    const int64_t m = (a + b) / 2;
                    a = b = m;
                } else if (sep < 100) {  // Stereo width / separation (0..100%)
                    const int64_t mid = (a + b) / 2;
                    const int64_t side = (a - b) / 2 * sep / 100;
                    a = mid + side;
                    b = mid - side;
                }
                g_render.mix[2 * s] += int32_t(std::clamp<int64_t>(a, INT32_MIN, INT32_MAX));
                g_render.mix[2 * s + 1] += int32_t(std::clamp<int64_t>(b, INT32_MIN, INT32_MAX));
            }
        }
        g_render.mixed = true;
    }
}

// AudioRenderSystem::Update (the game's RequestUpdate) takes the render system's mutex, but GenerateCommand runs
// without it: on the console both run on the audio system's side, one after the other. Here the game's sound thread
// updates while our render thread generates, and an effect being updated mid-generation crashed
// (EffectContext::UpdateStateByDspShared on a null effect). Both are serialized by this lock.
std::mutex g_render_system;

// One update per rendered frame, as on the console: an update copies the game's parameters and a new effect's
// "initialize" status rides on exactly one of them. Our render thread signals the game's audio event every 5 ms
// whether or not it rendered since the last update, so a sound thread that fell behind updated twice in a row, the
// second update overwrote the status, and the next render applied a LightLimiter whose state was never initialized
// (null pointers in ApplyLightLimiterEffect, an intermittent crash at startup; docs/nvn/DEBUG.md #28). An update
// now waits (at most 1 s, outside the lock) until a render ran since the previous one.
std::mutex g_pace_lock;
std::condition_variable g_pace_cv;
uint64_t g_renders = 0, g_renders_at_update = ~0ull;

void AudioRenderSystemUpdate(CPU& c) {
    static uint64_t real = find_symbol("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm");
    {
        std::unique_lock pk(g_pace_lock);
        static uint64_t waited = 0;
        if (g_renders == g_renders_at_update && waited++ < 5) log("audio: update waits for a render");
        // 1 s, not 50 ms: at boot, with every thread loading, a render took longer and the second update went through
        // (the limiter crash again, once in ~25 Windows runs). The render thread runs every 5 ms: 1 s only bounds a stall.
        if (!g_pace_cv.wait_for(pk, std::chrono::seconds(1), [] { return g_renders != g_renders_at_update; }))
            log("audio: no render for 1 s since the last update: updating anyway");
    }
    std::lock_guard lk(g_render_system);
    call(c, real);
    // Counted after the update, under the render lock (renders count themselves under it too): a render that began
    // before this update and ended after it no longer passes for one that used it (the limiter crash, DEBUG-2 #74).
    std::lock_guard pk(g_pace_lock);
    g_renders_at_update = g_renders;
}

void CommandListProcessorProcess(CPU& c) {
    static uint64_t real = find_symbol("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv");
    uint64_t proc = c.x[0];
    call(c, real);
    capture_device_sink(proc);
}

#if (defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32)
struct TalkFlowerTable {
    static constexpr size_t kSlots = 4096;  // 743 voices (~755 channels) -> <19% load, L2-cache resident
    struct Slot {
        uint64_t k0 = 0;
        uint8_t coeffs[32]{};
        uint8_t ch = 0;
        bool used = false;
    };
    std::array<Slot, kSlots> slots{};
    size_t count = 0;

    static size_t hash_k0(uint64_t k0) { return size_t((k0 * 11400714819323198485ull) >> 52) & (kSlots - 1); }

    bool insert(const uint8_t coeffs[32], uint8_t ch) {
        uint64_t k0 = 0;
        std::memcpy(&k0, coeffs, 8);
        size_t i = hash_k0(k0);
        for (size_t step = 0; step < kSlots; ++step, i = (i + 1) & (kSlots - 1)) {
            Slot& s = slots[i];
            if (!s.used) {
                s.k0 = k0;
                std::memcpy(s.coeffs, coeffs, 32);
                s.ch = ch;
                s.used = true;
                ++count;
                return true;
            }
            if (s.k0 == k0 && std::memcmp(s.coeffs, coeffs, 32) == 0) return false;
        }
        return false;
    }

    int match(const uint8_t* p) const {
        uint64_t k0 = 0;
        std::memcpy(&k0, p, 8);
        size_t i = hash_k0(k0);
        for (size_t step = 0; step < kSlots; ++step, i = (i + 1) & (kSlots - 1)) {
            const Slot& s = slots[i];
            if (!s.used) return -1;
            if (s.k0 == k0 && std::memcmp(s.coeffs, p, 32) == 0) return int(s.ch);
        }
        return -1;
    }
};

std::mutex g_tf_lock;
std::vector<std::string> g_tf_indexed_dirs;
std::vector<std::unique_ptr<TalkFlowerTable>> g_tf_tables;
std::atomic<const TalkFlowerTable*> g_tf_table{nullptr};

bool speaker_only() {
    static const bool on = [] {
        const char* e = std::getenv("NX_DUALSENSE_SPEAKER_ONLY");
        return !(e && e[0] == '0');
    }();
    return on;
}

void index_talk_flower_bwav_dir(TalkFlowerTable& tbl, const std::filesystem::path& dir, size_t& files, size_t& entries) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        const std::filesystem::path& fp = ent.path();
        if (fp.extension() != ".bwav") continue;
        const auto u8p = fp.u8string();
        FILE* f = plat::fopen_utf8(std::string(reinterpret_cast<const char*>(u8p.data()), u8p.size()), "rb");
        if (!f) continue;
        uint8_t hdr[0xA8];
        const size_t n = std::fread(hdr, 1, sizeof hdr, f);
        std::fclose(f);
        if (n < 0x54 || std::memcmp(hdr, "BWAV", 4) != 0) continue;
        ++files;
        uint16_t ch_count = 0;
        std::memcpy(&ch_count, hdr + 0x0E, 2);
        const uint16_t lim = std::min<uint16_t>(ch_count, 2);
        for (uint16_t ch = 0; ch < lim; ++ch) {
            const size_t off = 0x10 + size_t(ch) * 0x4C;
            if (off + 0x30 > n) break;
            uint16_t codec = 0;
            std::memcpy(&codec, hdr + off, 2);
            if (codec != 1) continue;  // DSP-ADPCM
            if (tbl.insert(hdr + off + 0x10, uint8_t(ch))) ++entries;
        }
    }
}

void DecodeFromWaveBuffers(CPU& c) {
    static uint64_t real = find_symbol("_ZN2nn5audio3dsp21DecodeFromWaveBuffersERKNS1_25DecodeFromWaveBuffersArgsE");
    const uint64_t args = c.x[0];
    call(c, real);
    if (!dualsense::speaker_active() || !args) return;
    const TalkFlowerTable* tbl = g_tf_table.load(std::memory_order_acquire);
    if (!tbl) return;
    if (ld<int32_t>(args + 0x00) != 6) return;  // ADPCM v2
    const uint64_t adpcm_ptr = ld<uint64_t>(args + 0x40);
    if (!adpcm_ptr) return;
    const int ch_idx = tbl->match(reinterpret_cast<const uint8_t*>(adpcm_ptr));
    if (ch_idx < 0) return;
    const uint64_t out_ptr = ld<uint64_t>(args + 0x08);
    const int32_t target_rate = ld<int32_t>(args + 0x34);
    const int32_t count = ld<int32_t>(args + 0x38);
    if (!out_ptr || count <= 0 || count > 1024) return;
    static std::atomic<bool> logged_match{false};
    if (!logged_match.exchange(true, std::memory_order_relaxed)) {
        log("audio: Talking Flower voice matched (ch %d, %d Hz, %d samples, speaker_only=%d)", ch_idx, target_rate,
            count, speaker_only() ? 1 : 0);
    }
    auto* samples = reinterpret_cast<int32_t*>(out_ptr);
    if (ch_idx == 0) {
        float pcm[1024];
        bool any = false;
        for (int32_t i = 0; i < count; ++i) {
            const int32_t s = samples[i];
            any |= s != 0;
            pcm[i] = float(s) * (1.0f / 32768.0f);
        }
        if (any) {
            const uint64_t voice_state = ld<uint64_t>(args + 0x10);
            const uint32_t voice_id = uint32_t(voice_state ^ (voice_state >> 32));
            dualsense::push_game_audio(voice_id, pcm, size_t(count), 1, target_rate > 0 ? target_rate : 48000);
        }
    }
    if (speaker_only()) std::memset(samples, 0, size_t(count) * sizeof(int32_t));
}
#endif

void write_wav(const char* path, const std::vector<int16_t>& pcm, int channels) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    uint32_t bytes = uint32_t(pcm.size() * 2);
    uint16_t block = uint16_t(channels * 2);
    std::fwrite("RIFF", 1, 4, f), u32(36 + bytes), std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16), u16(1), u16(uint16_t(channels)), u32(48000), u32(48000u * block), u16(block), u16(16);
    std::fwrite("data", 1, 4, f), u32(bytes), std::fwrite(pcm.data(), 2, pcm.size(), f);
    std::fclose(f);
    log("audio: wrote %s (%zu frames, %d ch)", path, pcm.size() / size_t(channels), channels);
}

// Called by the render thread after each 5 ms frame.
void render_submit() {
    static const bool device = device_open();
    static const char* dump_path = std::getenv("NX_AUDIO_DUMP");
    std::lock_guard lk(g_render.lock);
    RenderOut& o = g_render;
    if (!o.mixed) return;
    o.mixed = false;
    const int ch = g_device_channels.load(std::memory_order_relaxed);
    const int count = kFrame * ch;
    int16_t pcm[kFrame * 6];
    bool any = false;
    for (int s = 0; s < count; s++) {
        int v = std::clamp(o.mix[s], -32768, 32767);
        pcm[s] = int16_t(v);
        o.mix[s] = 0;
        o.peak = std::max(o.peak, std::abs(v));
        o.sum_sq += double(v) * v;
        any |= v != 0;
    }
    o.silent += !any;
    if (dump_path && o.dump.size() < size_t(48000 * ch * 10) && (any || !o.dump.empty())) {
        o.dump.insert(o.dump.end(), pcm, pcm + count);
        if (o.dump.size() >= size_t(48000 * ch * 10)) write_wav(dump_path, o.dump, ch);
    }
    if (++o.frames % 2000 == 0) {
        log("audio: mix out: peak %d, rms %.0f, %llu of 2000 frames silent, %llu dropped, %llu underruns, queue %u",
            o.peak, std::sqrt(o.sum_sq / (2000.0 * count)), (unsigned long long)o.silent,
            (unsigned long long)o.dropped, (unsigned long long)o.underruns, device ? plat::audio_queued() : 0);
        o.peak = 0, o.sum_sq = 0, o.silent = o.dropped = o.underruns = 0;
    }
    if (!device) return;
    uint32_t queued = plat::audio_queued();
    if (queued + o.held.size() >= kMaxQueued || o.free.empty()) {  // the device fell behind: keep latency bounded
        o.dropped++;
        return;
    }
    if (queued == 0 && !o.priming) o.priming = true, o.underruns++;
    int k = o.free.back();
    o.free.pop_back();
    const size_t bytes = size_t(count) * sizeof(int16_t);
    std::memcpy(o.blocks[k], pcm, bytes);
    o.held.push_back(k);
    if (o.priming && o.held.size() < kPrime) return;
    o.priming = false;
    for (int h : o.held) plat::audio_submit(o.blocks[h], bytes, o.blocks[h]);
    o.held.clear();
}

void audio_render_thread(CPU& c) {
    plat::set_thread_name("audio");
    log("audio: render thread running");
    uint64_t next = plat::monotonic_ns();
    for (;;) {
        if (plat::paused()) {
            plat::sleep_ns(20'000'000);
            next = plat::monotonic_ns();
            continue;
        }
        if (plat::fast_forward()) {
            plat::sleep_ns(1'000'000);
            next = plat::monotonic_ns();
        } else {
            next += 5'000'000;
            int64_t wait = int64_t(next - plat::monotonic_ns());
            if (wait > 0) plat::sleep_ns(wait);
        }
        std::vector<uint64_t> list;
        {
            std::lock_guard lk(g_renderers_lock);
            list = g_renderers;
        }
        static uint64_t frames = 0, busy_ns = 0, last_rc = 0;
        uint64_t t0 = plat::monotonic_ns();
        for (uint64_t impl : list) {
            uint64_t saved[31];
            std::memcpy(saved, c.x, sizeof saved);
            c.x[0] = impl;
            std::lock_guard lk(g_render_system);
            call(c, execute_rendering_fn());
            last_rc = c.x[0];
            std::memcpy(c.x, saved, sizeof saved);
            std::lock_guard pk(g_pace_lock);  // counted under the render lock (AudioRenderSystemUpdate)
            g_renders++;
            g_pace_cv.notify_all();
        }
        busy_ns += plat::monotonic_ns() - t0;
        render_submit();
        if (++frames % 2000 == 0)
            log("audio: %llu frames rendered, %.1f us each, last result %llx", (unsigned long long)frames,
                double(busy_ns) / 1000.0 / 2000.0, (unsigned long long)last_rc), busy_ns = 0;
        g_audio_frame->signaled = true;
        notify_all();
    }
}

void start_render_thread(CPU& c) {
    uint64_t create = find_symbol("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi");
    uint64_t start = find_symbol("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE");
    if (!create || !start) {
        log("audio: nn::os::CreateThread/StartThread not found, no render thread");
        return;
    }
    uint64_t thread = kernel_alloc(0x1000), stack = kernel_alloc(0x40000);
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    c.x[0] = thread, c.x[1] = hle_address("__audio_render_thread"), c.x[2] = 0, c.x[3] = stack, c.x[4] = 0x40000;
    c.x[5] = 16;  // high priority, like the audio system's own threads
    call(c, create);
    uint64_t rc = c.x[0];
    c.x[0] = thread;
    if (rc == 0) call(c, start);
    std::memcpy(c.x, saved, sizeof saved);
    if (rc) log("audio: CreateThread failed (%llx)", (unsigned long long)rc);
}

// OpenAudioRenderer(AudioRendererHandle*, os::SystemEvent*, const AudioRendererParameter&, void* work, size_t)
void OpenAudioRenderer(CPU& c) {
    static uint64_t real = find_symbol(
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm");
    uint64_t handle = c.x[0], sysev = c.x[1];
    call(c, real);
    if (c.x[0] == 0 && ld<uint32_t>(sysev + 0x14) == 0) {
        auto r = std::make_shared<KEvent>(), w = std::make_shared<KEvent>();
        r->state = w->state = g_audio_frame;
        st<uint32_t>(sysev + 0x14, handle_add(r));
        st<uint32_t>(sysev + 0x18, handle_add(w));
    }
    uint64_t rc = c.x[0];
    uint64_t impl = rc == 0 ? find_renderer(handle) : 0;
    log("audio: renderer opened (result %llx), impl %llx", (unsigned long long)rc, (unsigned long long)impl);
    if (!impl) return;
    // ExecuteAudioRendererRendering only renders in the manual execution mode on the CPU rendering device
    // (AudioRenderSystem::GetExecutionMode / GetRenderingDevice == 1, at render system + 0x2d0 / + 0x2d4); the game
    // opens the renderer in the automatic mode, where the ADSP renders on its own. Our 5 ms thread is that ADSP, so
    // the renderer is switched to manual/CPU; otherwise every call failed with 0x40299 and nothing was ever rendered
    // (streamed music never advanced, and the opening cutscene waited for it forever).
    uint64_t system = impl + 0x60;
    log("audio: execution mode %u, rendering device %u -> 1, 1", ld<uint32_t>(system + 0x2d0), ld<uint32_t>(system + 0x2d4));
    st<uint32_t>(system + 0x2d0, 1);
    st<uint32_t>(system + 0x2d4, 1);
    {
        std::lock_guard lk(g_renderers_lock);
        g_renderers.push_back(impl);
    }
    static bool started = false;
    if (!started) {
        started = true;
        start_render_thread(c);
    }
    c.x[0] = rc;
}

// The audio device (output) side: one stereo output that never changes.
constexpr const char* kOutputName = "AudioTvOutput";

void AcquireAudioDeviceNotificationForOutput(CPU& c) {  // (os::SystemEvent*): an event that is never signaled
    auto w = std::make_shared<KEvent>(), r = std::make_shared<KEvent>();
    r->state = w->state = std::make_shared<EventState>();
    uint32_t hr = handle_add(r), hw = handle_add(w);
    uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    uint64_t saved[8];
    for (int k = 0; k < 8; k++) saved[k] = c.x[k];
    c.x[1] = hr, c.x[2] = 1, c.x[3] = hw, c.x[4] = 1, c.x[5] = 1;  // x0: the SystemEvent's SystemEventType
    call(c, attach);
    for (int k = 0; k < 8; k++) c.x[k] = saved[k];
    c.x[0] = 0;
}

void ListAudioOutputDeviceName(CPU& c) {  // int (AudioDeviceName* names, int count): 256 chars each
    if (int(c.x[1]) < 1) {
        c.x[0] = 0;
        return;
    }
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 256);
    std::strcpy(reinterpret_cast<char*>(c.x[0]), kOutputName);
    c.x[0] = 1;
}

void GetActiveAudioOutputDeviceName(CPU& c) {  // (AudioDeviceName*)
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 256);
    std::strcpy(reinterpret_cast<char*>(c.x[0]), kOutputName);
    c.x[0] = 0;
}

void output_channel_count(CPU& c) { c.x[0] = g_audio_mode.load(std::memory_order_relaxed) == 2 ? 6 : 2; }

}  // namespace

void set_audio_output(int mode, int stereo_separation) {
    g_audio_mode.store(std::clamp(mode, 0, 2), std::memory_order_relaxed);
    g_stereo_separation.store(std::clamp(stereo_separation, 0, 100), std::memory_order_relaxed);
}

void register_talk_flower_path(const std::filesystem::path& host_path) {
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32)
    namespace fs = std::filesystem;
    const auto u8str = [](const fs::path& p) {
        const auto s = p.u8string();
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    };
    const std::string fname = u8str(host_path.filename());
    const std::string pname = u8str(host_path.parent_path().filename());
    fs::path voice_dir;
    if (fname.rfind("TalkFlower_", 0) == 0) voice_dir = host_path.parent_path();
    else if (pname.rfind("TalkFlower_", 0) == 0) voice_dir = host_path.parent_path().parent_path();
    else return;
    const std::string dir_key = u8str(voice_dir);
    std::lock_guard lk(g_tf_lock);
    if (std::find(g_tf_indexed_dirs.begin(), g_tf_indexed_dirs.end(), dir_key) != g_tf_indexed_dirs.end()) return;
    // Keep previously indexed directories (needed for regional overrides like CNzh->TWzh and USfr->EUfr)
    // unless hash table load reaches 50%.
    const bool extend = !g_tf_tables.empty() && g_tf_tables.back()->count < TalkFlowerTable::kSlots / 2;
    auto tbl = extend ? std::make_unique<TalkFlowerTable>(*g_tf_tables.back()) : std::make_unique<TalkFlowerTable>();
    if (!extend) g_tf_indexed_dirs.clear();
    size_t files = 0, entries = 0;
    index_talk_flower_bwav_dir(*tbl, voice_dir / "TalkFlower_Placement_Stream", files, entries);
    index_talk_flower_bwav_dir(*tbl, voice_dir / "TalkFlower_VoiceOnly_Stream", files, entries);
    g_tf_indexed_dirs.push_back(dir_key);
    if (entries > 0) {
        const size_t total = tbl->count;
        const TalkFlowerTable* raw = tbl.get();
        g_tf_tables.push_back(std::move(tbl));
        g_tf_table.store(raw, std::memory_order_release);
        log("audio: indexed %zu Talking Flower BWAVs (%zu ADPCM channels, %zu total) for DualSense speaker", files,
            entries, total);
    }
#else
    (void)host_path;
#endif
}

NX_HLE("_ZN2nn5audio39AcquireAudioDeviceNotificationForOutputEPNS_2os11SystemEventE", AcquireAudioDeviceNotificationForOutput);
NX_HLE("_ZN2nn5audio25ListAudioOutputDeviceNameEPNS0_15AudioDeviceNameEi", ListAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio30GetActiveAudioOutputDeviceNameEPNS0_15AudioDeviceNameE", GetActiveAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf", zero);
NX_HLE("_ZN2nn5audio41GetActiveAudioDeviceChannelCountForOutputEv", output_channel_count);
NX_HLE("_ZN2nn5audio27InitializeAudioOutParameterEPNS0_17AudioOutParameterE", InitializeAudioOutParameter);
NX_HLE("_ZN2nn5audio19OpenDefaultAudioOutEPNS0_8AudioOutEPNS_2os11SystemEventERKNS0_17AudioOutParameterE", OpenDefaultAudioOut);
NX_HLE("_ZN2nn5audio13StartAudioOutEPNS0_8AudioOutE", StartAudioOut);
NX_HLE("_ZN2nn5audio12StopAudioOutEPNS0_8AudioOutE", StopAudioOut);
NX_HLE("_ZN2nn5audio13CloseAudioOutEPNS0_8AudioOutE", CloseAudioOut);
NX_HLE("_ZN2nn5audio21SetAudioOutBufferInfoEPNS0_14AudioOutBufferEPvmm", SetAudioOutBufferInfo);
NX_HLE("_ZN2nn5audio28GetAudioOutBufferDataPointerEPKNS0_14AudioOutBufferE", GetAudioOutBufferDataPointer);
NX_HLE("_ZN2nn5audio20AppendAudioOutBufferEPNS0_8AudioOutEPNS0_14AudioOutBufferE", AppendAudioOutBuffer);
NX_HLE("_ZN2nn5audio25GetReleasedAudioOutBufferEPNS0_8AudioOutE", GetReleasedAudioOutBuffer);
NX_HLE("_ZN2nn5audio12ListAudioInsEPNS0_11AudioInInfoEi", ListAudioIns);
NX_HLE("_ZN2nn5audio11OpenAudioInEPNS0_7AudioInEPKcRKNS0_16AudioInParameterE", audio_in_fail);
NX_HLE("_ZN2nn5audio26InitializeAudioInParameterEPNS0_16AudioInParameterE", zero);
NX_HLE("_ZN2nn5audio32CreateAudioRendererManagerByHipcEv", CreateAudioRendererManagerByHipc);
NX_HLE("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm", OpenAudioRenderer);
NX_HLE("__audio_render_thread", audio_render_thread);
NX_HLE("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv", CommandListProcessorProcess);
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32)
NX_HLE("_ZN2nn5audio3dsp21DecodeFromWaveBuffersERKNS1_25DecodeFromWaveBuffersArgsE", DecodeFromWaveBuffers);
#endif
NX_HLE("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm", AudioRenderSystemUpdate);

}  // namespace nx
