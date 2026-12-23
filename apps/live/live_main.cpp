#include "keel/atomic.h"
#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/block_cache.h"
#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/e1000.h"
#include "keel/bare/exfat.h"
#include "keel/bare/fdt.h"
#include "keel/bare/fb_console.h"
#include "keel/bare/fb_console_font.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/net_stack.h"
#include "keel/bare/nvme.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/partition.h"
#include "keel/bare/pcie.h"
#include "keel/bare/ps2_kbd.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_audio.h"
#include "keel/bare/usb_hid.h"
#include "keel/bare/usb_net.h"
#include "keel/bare/vfs.h"
#include "keel/bare/virtio_blk.h"
#include "keel/bare/virtio_net.h"
#include "keel/bare/xhci.h"
#include "keel/format.h"
#include "keel/fs.h"
#include "keel/memory.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/sync.h"
#include "keel/time.h"

#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
#include "keel/audiodevice.h"
#endif
#if defined(KEEL_BARE_HAS_KEEL_HTTP)
#include "keel/http.h"
#endif
#if defined(KEEL_BARE_HAS_KEEL_FTP)
#include "keel/ftp.h"
#endif

namespace keel::bare {
usize freestanding_heap_free_bytes() noexcept;
#if defined(__aarch64__)
const FdtSummary& aarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return aarch64_fdt_summary(); }
#elif defined(__riscv)
const FdtSummary& riscv64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return riscv64_fdt_summary(); }
#elif defined(__loongarch__)
const FdtSummary& loongarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return loongarch64_fdt_summary(); }
#elif defined(__x86_64__)
const AcpiInfo& x86_64_acpi_info() noexcept;
#endif
} // namespace keel::bare

namespace {

using namespace keel;
using namespace keel::bare;

constexpr u32 kMaxMeterChannels = 8u;
constexpr usize kMaxLiveXhci = 4u;
constexpr u16 kLiveHttpPort = 8080u;
constexpr u16 kLiveFtpPort = 2121u;

enum class LiveAudioMode : u8 {
    Stopped = 0,
    ToneAndMeter = 1,
    LoopbackMonitor = 2,
};

enum class LiveChannelPolicy : u8 {
    Auto = 0,     // 2ch on virtualized xHCI (QEMU mixeng), All (up to 8ch) on physical hardware
    Stereo2Ch = 1,
    MultiAll = 2,
};

struct LiveXhciSlot {
    bool active = false;
    u16 vendor_id = 0u;
    u16 device_id = 0u;
    XhciController xhci{};
    UsbBus bus{};
    UsbHidKeyboard kbd{};
};

struct LiveAppState {
    FramebufferConsole* con = nullptr;
    PageBitmapAllocator* pages = nullptr;
    u64 boot_ns = 0u;

    Atomic<u32> hotplug_added{0u};
    Atomic<u32> hotplug_removed{0u};
    Atomic<bool> hotplug_dirty{false};
    FixedString<32> last_hotplug_id{};
    bool last_hotplug_added = false;
    IrqSpinLock hotplug_lock{};

    Atomic<u64> http_requests{0u};
    Atomic<bool> log_dirty{false};
    FixedString<160> last_http_log{};
    IrqSpinLock log_lock{};

    bool net_up = false;
    FixedString<32> ip_str{};
    FixedString<32> mac_str{};
    FixedString<32> nic_name{};

    bool data_mounted = false;
    FixedString<32> blk_name{};

    StaticArray<LiveXhciSlot, kMaxLiveXhci>* xhci_slots = nullptr;
    usize active_bus_count = 0u;
    Mutex usb_bus_mu{};

    Atomic<u32> peak_bits[kMaxMeterChannels]{};
    f32 phase_l = 0.0f;
    f32 phase_r = 0.0f;
    f32 tone_env = 0.0f;
    f32 loop_env = 0.0f;
    u32 warmup_frames_left = 0u;
    Atomic<u8> rt_mode{to_underlying(LiveAudioMode::Stopped)};
    Atomic<bool> rt_signal_active{false};
    Atomic<u32> tone_hz_bits{0x43DC0000u}; // 440.0f IEEE-754
    Atomic<bool> stereo_harmony{false};
    u32 sample_rate_override = 0u; // 0 = auto (preferred), 48000, 96000
    LiveChannelPolicy channel_policy = LiveChannelPolicy::Auto;
    u32 active_in_ch = 0u;
    u32 active_out_ch = 0u;
    bool engine_on = false;

    Mutex audio_mu{};
    LiveAudioMode active_mode = LiveAudioMode::Stopped;
#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
    audiodevice::AudioContext* audio_ctx = nullptr;
    audiodevice::AudioStream active_stream{};
#endif
};

constinit LiveAppState* g_live_state = nullptr;

[[nodiscard]] u32 f32_to_bits(f32 v) noexcept {
    u32 b = 0u;
    mem_copy(&b, &v, sizeof(b));
    return b;
}

[[nodiscard]] f32 bits_to_f32(u32 b) noexcept {
    f32 v = 0.0f;
    mem_copy(&v, &b, sizeof(v));
    return v;
}

void push_http_log(LiveAppState& app, StringRef msg) noexcept {
    IrqSpinLockGuard guard(app.log_lock);
    app.last_http_log.assign(msg);
    app.log_dirty.store(true, MemoryOrder::Release);
}

void live_write(FramebufferConsole* con, StringRef text) noexcept {
    console_write(text);
    if (con && con->is_initialized()) {
        con->write(text);
    }
}

void live_writeln(FramebufferConsole* con, StringRef text) noexcept {
    live_write(con, text);
    live_write(con, "\n");
    if (con && con->is_initialized()) {
        con->flush();
    }
}

template <typename... Args>
void live_println(FramebufferConsole* con, StringRef fmt, const Args&... args) noexcept {
    char buf[256]{};
    const StringRef line = format_buf(MutStringRef(buf, sizeof(buf)), fmt, args...);
    live_writeln(con, line);
}

[[nodiscard]] StringRef pixel_format_name(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Bgra8888: return "BGRA8888";
    case PixelFormat::Rgba8888: return "RGBA8888";
    case PixelFormat::BitMask: return "BitMask";
    case PixelFormat::Unknown: return "Unknown";
    }
    return "Unknown";
}

[[nodiscard]] StringRef audio_mode_name(LiveAudioMode m) noexcept {
    switch (m) {
    case LiveAudioMode::Stopped: return "stopped";
    case LiveAudioMode::ToneAndMeter: return "tone";
    case LiveAudioMode::LoopbackMonitor: return "loopback";
    }
    return "stopped";
}

[[nodiscard]] StringRef channel_policy_name(LiveChannelPolicy p) noexcept {
    switch (p) {
    case LiveChannelPolicy::Auto: return "auto";
    case LiveChannelPolicy::Stereo2Ch: return "2ch";
    case LiveChannelPolicy::MultiAll: return "multi";
    }
    return "auto";
}

[[nodiscard]] bool any_virtualized_xhci(const LiveAppState& app) noexcept {
    if (!app.xhci_slots) return false;
    for (usize i = 0u; i < kMaxLiveXhci; ++i) {
        if ((*app.xhci_slots)[i].active && (*app.xhci_slots)[i].xhci.is_virtualized()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] u32 resolve_desired_out_channels(const LiveAppState& app) noexcept {
    switch (app.channel_policy) {
    case LiveChannelPolicy::Stereo2Ch:
        return 2u;
    case LiveChannelPolicy::MultiAll:
        return kMaxMeterChannels;
    case LiveChannelPolicy::Auto:
        return any_virtualized_xhci(app) ? 2u : kMaxMeterChannels;
    }
    return 2u;
}

[[nodiscard]] f32 precise_sine_norm(f32 phase01) noexcept {
    f32 p = phase01;
    f32 sign = 1.0f;
    if (p >= 0.5f) {
        sign = -1.0f;
        p -= 0.5f;
    }
    if (p > 0.25f) {
        p = 0.5f - p;
    }
    constexpr f32 kTwoPi = 6.283185307f;
    const f32 x = p * kTwoPi;
    const f32 x2 = x * x;
    const f32 s = x * (1.0f - x2 * (0.16666667f - x2 * (0.0083333310f - x2 * 0.00019840874f)));
    return sign * s;
}

[[nodiscard]] f32 smooth_fade_gain(f32 env01) noexcept {
    if (env01 <= 0.0f) return 0.0f;
    if (env01 >= 1.0f) return 1.0f;
    const f32 ph = (env01 <= 0.5f) ? (0.25f - 0.5f * env01) : (1.25f - 0.5f * env01);
    return 0.5f * (1.0f - precise_sine_norm(ph));
}

void update_peak_atomic(Atomic<u32>& slot, f32 sample) noexcept {
    const f32 abs_s = (sample < 0.0f) ? -sample : sample;
    const u32 bits = f32_to_bits(abs_s);
    if (bits > slot.load(MemoryOrder::Relaxed)) {
        slot.store(bits, MemoryOrder::Relaxed);
    }
}

[[nodiscard]] f32 read_and_reset_peak(Atomic<u32>& slot) noexcept {
    return bits_to_f32(slot.exchange(0u, MemoryOrder::Relaxed));
}

[[nodiscard]] u64 sum_xhci_irqs(const LiveAppState& app) noexcept {
    if (!app.xhci_slots) return 0u;
    u64 total = 0u;
    for (usize i = 0u; i < kMaxLiveXhci; ++i) {
        if ((*app.xhci_slots)[i].active) {
            total += (*app.xhci_slots)[i].xhci.irq_count();
        }
    }
    return total;
}

void append_json_escaped(String& out, StringRef s) {
    for (usize i = 0u; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"') {
            out.append("\\\"");
        } else if (c == '\\') {
            out.append("\\\\");
        } else if (c == '\n') {
            out.append("\\n");
        } else if (c == '\r') {
            out.append("\\r");
        } else if (c == '\t') {
            out.append("\\t");
        } else if (as<u8>(c) < 0x20u) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
}

[[nodiscard]] bool is_safe_live_filename(StringRef name) noexcept {
    if (name.empty() || name.size() > 64u) return false;
    if (name == "." || name == "..") return false;
    for (usize i = 0u; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '/' || c == '\\' || c == ':' || c == '\0' || as<u8>(c) < 0x20u) {
            return false;
        }
    }
    if (name.contains("..")) return false;
    return true;
}

[[nodiscard]] bool is_buffer_all_zero(ByteRef buf) noexcept {
    for (usize i = 0u; i < buf.size(); ++i) {
        if (buf[i] != 0u) return false;
    }
    return true;
}

[[nodiscard]] StringRef guess_mime_type(StringRef name) noexcept {
    if (name.ends_with(".txt") || name.ends_with(".log") || name.ends_with(".md")) {
        return "text/plain; charset=utf-8";
    }
    if (name.ends_with(".json")) {
        return "application/json; charset=utf-8";
    }
    if (name.ends_with(".html") || name.ends_with(".htm")) {
        return "text/html; charset=utf-8";
    }
    if (name.ends_with(".css")) {
        return "text/css; charset=utf-8";
    }
    if (name.ends_with(".js")) {
        return "application/javascript; charset=utf-8";
    }
    return "application/octet-stream";
}

[[nodiscard]] f32 parse_positive_hz(StringRef s, f32 fallback) noexcept {
    if (s.empty()) return fallback;
    u32 val = 0u;
    for (usize i = 0u; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '.') break;
        if (c < '0' || c > '9') return fallback;
        val = val * 10u + as<u32>(c - '0');
        if (val > 20000u) return fallback;
    }
    if (val < 55u || val > 4000u) return fallback;
    return as<f32>(val);
}

[[nodiscard]] u32 parse_sample_rate_param(StringRef s, u32 fallback) noexcept {
    if (s.empty()) return fallback;
    if (s == "0" || s == "auto") return 0u;
    if (s == "44100") return 44100u;
    if (s == "48000") return 48000u;
    if (s == "96000") return 96000u;
    return fallback;
}

void print_usb_devices(FramebufferConsole* con, ArrayRef<LiveXhciSlot> slots) noexcept {
    for (usize si = 0u; si < slots.size(); ++si) {
        if (!slots[si].active) continue;
        const auto devs = slots[si].bus.devices();
        live_println(con, "xHCI #{} ({}:0x{:x}:0x{:x}) USB devices ({}):",
                     si, slots[si].xhci.controller_profile_name(),
                     slots[si].vendor_id, slots[si].device_id, devs.size());
        for (usize i = 0u; i < devs.size(); ++i) {
            const UsbDeviceRecord& d = devs[i];
            live_println(con,
                         "  slot={} port={} tier={} VID:PID=0x{:x}:0x{:x} {}",
                         d.slot_id, d.root_port, d.tier,
                         d.dev_desc.vendor_id, d.dev_desc.product_id,
                         d.product.empty() ? StringRef("(unnamed)") : d.product.as_ref());
        }
    }
}

#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
void print_audio_devices(FramebufferConsole* con, audiodevice::AudioContext& ctx) noexcept {
    auto devs_r = ctx.enumerate_devices(default_allocator());
    if (devs_r.is_err() || devs_r.value().empty()) {
        live_writeln(con, "Audio devices: (none connected - plug USB card to auto-detect)");
        return;
    }
    const auto& devs = devs_r.value();
    live_println(con, "Audio devices ({}):", devs.size());
    for (usize i = 0u; i < devs.size(); ++i) {
        const auto& d = devs[i];
        live_println(con, "  [{}] {} ({}) IN={} OUT={} pref={}Hz",
                     d.id.as_ref(), d.name.as_ref(),
                     d.input_channels > 0u && d.output_channels > 0u ? StringRef("duplex") : StringRef("simplex"),
                     d.input_channels, d.output_channels, d.preferred_sample_rate);
        const u32 show_in = (d.input_channel_info.size() < 8u) ? as<u32>(d.input_channel_info.size()) : 8u;
        for (u32 c = 0u; c < show_in; ++c) {
            live_println(con, "    IN{}: {}", c + 1u, d.input_channel_info[c].name.as_ref());
        }
        const u32 show_out = (d.output_channel_info.size() < 8u) ? as<u32>(d.output_channel_info.size()) : 8u;
        for (u32 c = 0u; c < show_out; ++c) {
            live_println(con, "    OUT{}: {}", c + 1u, d.output_channel_info[c].name.as_ref());
        }
    }
}

void stop_playback_only_locked(LiveAppState& app) noexcept {
    app.active_mode = LiveAudioMode::Stopped;
    app.rt_mode.store(to_underlying(LiveAudioMode::Stopped), MemoryOrder::Release);
}

void disable_engine_locked(LiveAppState& app) noexcept {
    if (app.active_stream.is_open()) {
        app.rt_mode.store(to_underlying(LiveAudioMode::Stopped), MemoryOrder::Release);
        if (app.active_stream.is_running()) {
            for (u32 w = 0u; w < 16u && app.rt_signal_active.load(MemoryOrder::Acquire); ++w) {
                keel::sleep_ms(5u);
            }
        }
        keel::discard(app.active_stream.stop());
        app.active_stream.close();
    }
    app.rt_signal_active.store(false, MemoryOrder::Release);
    app.rt_mode.store(to_underlying(LiveAudioMode::Stopped), MemoryOrder::Release);
    app.active_mode = LiveAudioMode::Stopped;
    app.engine_on = false;
    app.active_in_ch = 0u;
    app.active_out_ch = 0u;
}

[[nodiscard]] Error enable_engine_locked(LiveAppState& app) noexcept {
    if (app.engine_on && app.active_stream.is_open() && app.active_stream.is_running()) {
        return Error::ok();
    }
    disable_engine_locked(app);
    if (!app.audio_ctx) {
        return Error{ErrorCode::NotFound, 0};
    }
    auto devs_r = app.audio_ctx->enumerate_devices(default_allocator());
    if (devs_r.is_err() || devs_r.value().empty()) {
        return Error{ErrorCode::NotFound, 0};
    }
    const auto& dev = devs_r.value()[0];
    audiodevice::StreamConfig cfg{};
    const u32 pref_sr = (dev.preferred_sample_rate > 0u) ? dev.preferred_sample_rate : 48000u;
    cfg.sample_rate = (app.sample_rate_override > 0u) ? app.sample_rate_override : pref_sr;
    cfg.buffer_frames = 128u;
    cfg.format = audiodevice::SampleFormat::F32;
    cfg.layout = audiodevice::ChannelLayout::Planar;
    cfg.detect_rt_allocations = true;

    if (dev.output_channels > 0u) {
        cfg.output.device_id = dev.id.as_ref();
        const u32 want_out = resolve_desired_out_channels(app);
        cfg.output.channels = (dev.output_channels <= want_out)
                                  ? dev.output_channels
                                  : want_out;
    }
    if (dev.input_channels > 0u) {
        cfg.input.device_id = dev.id.as_ref();
        cfg.input.channels = (dev.input_channels <= kMaxMeterChannels)
                                 ? dev.input_channels
                                 : kMaxMeterChannels;
    }
    if (cfg.input.channels == 0u && cfg.output.channels == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    app.phase_l = 0.0f;
    app.phase_r = 0.0f;
    app.tone_env = 0.0f;
    app.loop_env = 0.0f;
    const u32 settle_ms = any_virtualized_xhci(app) ? 260u : 15u;
    app.warmup_frames_left = (cfg.sample_rate * settle_ms) / 1000u;
    app.rt_signal_active.store(false, MemoryOrder::Release);
    app.rt_mode.store(to_underlying(LiveAudioMode::Stopped), MemoryOrder::Release);
    app.active_mode = LiveAudioMode::Stopped;
    const u32 sr = cfg.sample_rate;
    const f32 env_step = (sr > 0u) ? (1.0f / (as<f32>(sr) * 0.025f)) : 1.0f;
    const u32 selected_in_ch = cfg.input.channels;
    const u32 selected_out_ch = cfg.output.channels;

    auto sr_r = app.audio_ctx->open_stream(
        cfg,
        [sr, env_step](audiodevice::ProcessContext& pctx) noexcept {
            if (!g_live_state) return audiodevice::CallbackResult::Stop;
            const u32 in_ch = (pctx.input_channels < kMaxMeterChannels)
                                  ? pctx.input_channels
                                  : kMaxMeterChannels;
            for (u32 c = 0u; c < in_ch; ++c) {
                auto in_buf = pctx.in_channel<f32>(c);
                for (u32 f = 0u; f < pctx.frame_count; ++f) {
                    update_peak_atomic(g_live_state->peak_bits[c], in_buf[f]);
                }
            }

            const u8 raw_mode = g_live_state->rt_mode.load(MemoryOrder::Acquire);
            const bool want_tone = (raw_mode == to_underlying(LiveAudioMode::ToneAndMeter));
            const bool want_loop = (raw_mode == to_underlying(LiveAudioMode::LoopbackMonitor));
            if (g_live_state->warmup_frames_left == 0u &&
                !want_tone && !want_loop &&
                g_live_state->tone_env <= 0.0f && g_live_state->loop_env <= 0.0f) {
                for (u32 c = 0u; c < pctx.output_channels; ++c) {
                    auto ob = pctx.out_channel<f32>(c);
                    for (u32 f = 0u; f < pctx.frame_count; ++f) {
                        ob[f] = 0.0f;
                    }
                }
                g_live_state->phase_l = 0.0f;
                g_live_state->phase_r = 0.0f;
                g_live_state->rt_signal_active.store(false, MemoryOrder::Release);
                return audiodevice::CallbackResult::Continue;
            }

            const f32 base_hz = bits_to_f32(g_live_state->tone_hz_bits.load(MemoryOrder::Relaxed));
            const bool harmony = g_live_state->stereo_harmony.load(MemoryOrder::Relaxed);
            const f32 step_l = base_hz / as<f32>(sr);
            const f32 step_r = (harmony ? (base_hz * 1.259921f) : base_hz) / as<f32>(sr);
            constexpr f32 kGain = 0.20f; // ~ -14 dBFS
            const u32 meter_out_ch = (pctx.input_channels == 0u)
                                         ? ((pctx.output_channels < kMaxMeterChannels)
                                                ? pctx.output_channels
                                                : kMaxMeterChannels)
                                         : 0u;

            for (u32 f = 0u; f < pctx.frame_count; ++f) {
                if (g_live_state->warmup_frames_left > 0u) {
                    --g_live_state->warmup_frames_left;
                    for (u32 c = 0u; c < pctx.output_channels; ++c) {
                        pctx.out_channel<f32>(c)[f] = 0.0f;
                    }
                    continue;
                }

                f32 tenv = g_live_state->tone_env;
                if (want_tone) {
                    tenv += env_step;
                    if (tenv > 1.0f) tenv = 1.0f;
                } else {
                    tenv -= env_step * 1.25f;
                    if (tenv < 0.0f) tenv = 0.0f;
                }
                g_live_state->tone_env = tenv;

                f32 lenv = g_live_state->loop_env;
                if (want_loop) {
                    lenv += env_step;
                    if (lenv > 1.0f) lenv = 1.0f;
                } else {
                    lenv -= env_step * 1.25f;
                    if (lenv < 0.0f) lenv = 0.0f;
                }
                g_live_state->loop_env = lenv;

                f32 sl = 0.0f;
                f32 sr_v = 0.0f;
                if (tenv > 0.0f) {
                    const f32 amp = kGain * smooth_fade_gain(tenv);
                    sl = amp * precise_sine_norm(g_live_state->phase_l);
                    sr_v = harmony ? (amp * precise_sine_norm(g_live_state->phase_r)) : sl;
                    g_live_state->phase_l += step_l;
                    if (g_live_state->phase_l >= 1.0f) g_live_state->phase_l -= 1.0f;
                    if (harmony) {
                        g_live_state->phase_r += step_r;
                        if (g_live_state->phase_r >= 1.0f) g_live_state->phase_r -= 1.0f;
                    } else {
                        g_live_state->phase_r = g_live_state->phase_l;
                    }
                } else if (!want_tone) {
                    g_live_state->phase_l = 0.0f;
                    g_live_state->phase_r = 0.0f;
                }

                const f32 lg = (lenv > 0.0f) ? smooth_fade_gain(lenv) : 0.0f;
                for (u32 c = 0u; c < pctx.output_channels; ++c) {
                    f32 s = ((c & 1u) == 0u) ? sl : sr_v;
                    if (lg > 0.0f && pctx.input_channels > 0u) {
                        s += lg * pctx.in_channel<f32>(c % pctx.input_channels)[f];
                    }
                    pctx.out_channel<f32>(c)[f] = s;
                    if (c < meter_out_ch) {
                        update_peak_atomic(g_live_state->peak_bits[c], s);
                    }
                }
            }
            g_live_state->rt_signal_active.store(
                g_live_state->tone_env > 0.0f || g_live_state->loop_env > 0.0f,
                MemoryOrder::Release);
            return audiodevice::CallbackResult::Continue;
        },
        default_allocator());

    if (sr_r.is_err()) {
        return sr_r.error();
    }
    app.active_stream = keel::move(sr_r.value());
    const Error start_err = app.active_stream.start();
    if (start_err.is_err()) {
        app.active_stream.close();
        return start_err;
    }
    app.engine_on = true;
    app.active_in_ch = selected_in_ch;
    app.active_out_ch = selected_out_ch;
    return Error::ok();
}

[[nodiscard]] Error set_playback_mode_locked(LiveAppState& app, LiveAudioMode mode) noexcept {
    if (mode == LiveAudioMode::Stopped) {
        stop_playback_only_locked(app);
        return Error::ok();
    }
    if (!app.engine_on || !app.active_stream.is_open()) {
        const Error e = enable_engine_locked(app);
        if (e.is_err()) return e;
    }
    if (mode == LiveAudioMode::ToneAndMeter && app.active_out_ch == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    if (mode == LiveAudioMode::LoopbackMonitor && (app.active_in_ch == 0u || app.active_out_ch == 0u)) {
        return Error{ErrorCode::NotSupported, 0};
    }
    app.active_mode = mode;
    app.rt_mode.store(to_underlying(mode), MemoryOrder::Release);
    return Error::ok();
}
#endif

void print_help(FramebufferConsole* con) noexcept {
    live_writeln(con, "");
    live_writeln(con, "Commands: [e] Engine On/Off  [1/t] Tone+Meters  [2/m] RT Loopback  [s/0] Stop");
    live_writeln(con, "          [f] Rate(Auto/48/96k) [c] Ch(Auto/2/Multi) [p] Telemetry [d] Devices [r] Rescan [q/Esc] Quit");
}

#if defined(KEEL_BARE_HAS_KEEL_HTTP)

constexpr StringRef kLiveDashboardHtml = R"HTML(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>keel::bare Live Studio</title>
<style>
:root{--bg:#0e1218;--card:#171d26;--line:#283244;--fg:#e6edf5;--mut:#8ea0b5;--acc:#6ec1e4;--ok:#5bd69f;--warn:#f0b857;--err:#f27474}
*{box-sizing:border-box;margin:0;padding:0}
body{background:var(--bg);color:var(--fg);font:14px/1.45 -apple-system,Segoe UI,Roboto,sans-serif;padding:20px;max-width:1120px;margin:0 auto}
header{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:18px;padding-bottom:14px;border-bottom:1px solid var(--line)}
h1{font-size:20px;font-weight:600;letter-spacing:.2px}
h1 span{color:var(--acc)}
.badge{padding:4px 10px;border-radius:999px;font-size:12px;font-weight:600;background:#1a2b26;color:var(--ok);border:1px solid #2b4e42}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:14px;margin-bottom:14px}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px}
.card h2{font-size:14px;text-transform:uppercase;letter-spacing:.6px;color:var(--mut);margin-bottom:12px}
.kv{display:grid;grid-template-columns:130px 1fr;gap:6px 10px;font-size:13px}
.kv div:nth-child(odd){color:var(--mut)}
.mono{font-family:ui-monospace,SFMono-Regular,Consolas,monospace}
.btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}
button{background:#222c3c;color:var(--fg);border:1px solid #35445c;border-radius:7px;padding:7px 12px;font-size:13px;cursor:pointer;transition:.12s}
button:hover{border-color:var(--acc);background:#283548}
button.pri{background:#1b3b4b;border-color:#2f6d8a;color:#c9ecfa}
button.stop{background:#3a2226;border-color:#6b353c;color:#ffd0d0}
.meters{display:grid;grid-template-columns:repeat(8,1fr);gap:6px;margin-top:12px}
.mbar{background:#10151c;border:1px solid var(--line);border-radius:5px;height:68px;display:flex;flex-direction:column;justify-content:flex-end;overflow:hidden;position:relative}
.mfill{background:linear-gradient(to top,#47c78e,#6ec1e4,#f0b857);width:100%;height:0%;transition:height .15s}
.mlbl{text-align:center;font-size:11px;color:var(--mut);margin-top:3px}
table{width:100%;border-collapse:collapse;font-size:13px;margin-top:8px}
th,td{text-align:left;padding:7px 6px;border-bottom:1px solid var(--line)}
th{color:var(--mut);font-weight:500}
input,textarea{width:100%;background:#10151c;color:var(--fg);border:1px solid var(--line);border-radius:6px;padding:7px 9px;font:13px ui-monospace,Consolas,monospace;margin-top:6px}
textarea{min-height:70px;resize:vertical}
.log{margin-top:8px;font-size:12px;color:var(--acc);min-height:18px}
</style>
</head>
<body>
<header>
  <h1><span>keel::bare</span> Live Control Studio</h1>
  <div id="statusBadge" class="badge">connecting...</div>
</header>

<div class="grid">
  <section class="card">
    <h2>Kernel & Hardware</h2>
    <div class="kv mono">
      <div>Board / Arch</div><div id="kBoard">-</div>
      <div>CPUs / Uptime</div><div id="kCpu">-</div>
      <div>RAM Free</div><div id="kRam">-</div>
      <div>Heap Free</div><div id="kHeap">-</div>
      <div>Network</div><div id="kNet">-</div>
      <div>xHCI / IRQs</div><div id="kXhci">-</div>
      <div>HTTP Requests</div><div id="kHttp">-</div>
    </div>
  </section>

  <section class="card">
    <h2>USB Audio Studio (RT / MSI-X)</h2>
    <div class="kv mono">
      <div>Card(s)</div><div id="aCards">-</div>
      <div>Engine</div><div id="aEngine">-</div>
      <div>Mode / Rate</div><div id="aMode">-</div>
      <div>Frames / CBs</div><div id="aFrames">-</div>
      <div>XRUNs (I/O)</div><div id="aXruns">-</div>
      <div>RT Alloc Viols</div><div id="aAlloc">-</div>
    </div>
    <div class="btns">
      <button id="btnEngOn" class="pri" onclick="audioCmd('engine_on')">Engine ON</button>
      <button id="btnEngOff" class="stop" onclick="audioCmd('engine_off')">Engine OFF</button>
    </div>
    <div class="btns">
      <button class="pri" onclick="audioCmd('tone',220)">220 Hz</button>
      <button class="pri" onclick="audioCmd('tone',440)">440 Hz</button>
      <button class="pri" onclick="audioCmd('tone',554)">554 Hz</button>
      <button class="pri" onclick="audioCmd('tone',880)">880 Hz</button>
      <button class="pri" onclick="audioCmd('tone',440,1)">440+554 Stereo</button>
      <button onclick="audioCmd('loopback')">RT Loopback</button>
      <button class="stop" onclick="audioCmd('stop')">Stop</button>
    </div>
    <div class="btns">
      <button onclick="rateCmd(0)">Rate: Auto</button>
      <button onclick="rateCmd(48000)">48 kHz</button>
      <button onclick="rateCmd(96000)">96 kHz</button>
      <button onclick="chCmd('auto')">Out: Auto</button>
      <button onclick="chCmd('2ch')">Out: 2ch</button>
      <button onclick="chCmd('multi')">Out: Multi</button>
    </div>
    <div class="meters" id="meters"></div>
    <div class="log mono" id="aLog"></div>
  </section>
</div>

<div class="grid">
  <section class="card">
    <h2>USB Bus Devices</h2>
    <table><thead><tr><th>Bus/Slot</th><th>VID:PID</th><th>Product</th></tr></thead><tbody id="usbBody" class="mono"></tbody></table>
  </section>

  <section class="card">
    <h2>NVMe exFAT (/data)</h2>
    <div class="mono" style="font-size:12px;color:var(--mut);margin-bottom:6px" id="diskInfo">-</div>
    <table><thead><tr><th>File</th><th>Size</th><th>Actions</th></tr></thead><tbody id="filesBody" class="mono"></tbody></table>
    <div style="margin-top:12px;border-top:1px solid var(--line);padding-top:10px">
      <input id="fName" placeholder="note.txt" value="hello_bare.txt">
      <textarea id="fBody" placeholder="Text written directly to bare-metal NVMe exFAT...">Saved from browser to keel::bare NVMe exFAT!</textarea>
      <div class="btns"><button class="pri" onclick="saveFile()">Save to /data</button><button onclick="refreshFiles()">Refresh Files</button></div>
      <div class="log mono" id="fLog"></div>
    </div>
  </section>
</div>

<script>
const mEl=document.getElementById('meters');
for(let i=0;i<8;i++){const d=document.createElement('div');d.innerHTML=`<div class="mbar"><div class="mfill" id="mf${i}"></div></div><div class="mlbl">CH${i+1}</div>`;mEl.appendChild(d);}
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
async function refreshStatus(){
  try{
    const r=await fetch('/api/status');
    const s=await r.json();
    document.getElementById('statusBadge').textContent='ONLINE';
    document.getElementById('kBoard').textContent=`${s.board} (${s.arch})`;
    document.getElementById('kCpu').textContent=`${s.cpus} cores / ${(s.uptime_ms/1000).toFixed(1)}s`;
    document.getElementById('kRam').textContent=`${s.ram_free_mib} / ${s.ram_total_mib} MiB`;
    document.getElementById('kHeap').textContent=`${s.heap_free_kib} KiB`;
    document.getElementById('kNet').textContent=s.net_up?`${s.ip} (${s.nic})`:'down';
    document.getElementById('kXhci').textContent=`${s.xhci_controllers} ctrl / ${s.xhci_irqs} IRQs`;
    document.getElementById('kHttp').textContent=s.http_reqs;
    document.getElementById('aCards').textContent=s.audio_devices.length?s.audio_devices.map(a=>`${a.name} (${a.in}in/${a.out}out)`).join(', '):'none';
    const engEl=document.getElementById('aEngine');
    engEl.textContent=s.engine_on?`ON @ ${s.sample_rate} Hz (${s.active_in_ch}in / ${s.active_out_ch}out, ch:${s.ch_policy})`:'OFF (AltSetting 0 — 0 IRQs/s)';
    engEl.style.color=s.engine_on?'var(--ok)':'var(--mut)';
    document.getElementById('aMode').textContent=s.audio_mode==='tone'?`tone (${s.tone_hz} Hz)`:s.audio_mode;
    document.getElementById('aFrames').textContent=`${s.frames} / ${s.callbacks}`;
    document.getElementById('aXruns').textContent=`${s.xrun_in} / ${s.xrun_out}`;
    document.getElementById('aAlloc').textContent=s.rt_alloc_viols;
    for(let i=0;i<8;i++){const v=(s.peaks&&s.peaks[i])||0;document.getElementById('mf'+i).style.height=Math.min(100,v)+'%';}
    document.getElementById('usbBody').innerHTML=s.usb_devices.map(u=>`<tr><td>b${u.bus}:s${u.slot}</td><td>${esc(u.vid_pid)}</td><td>${esc(u.name)}</td></tr>`).join('')||'<tr><td colspan=3>-</td></tr>';
    document.getElementById('diskInfo').textContent=s.data_mounted?`${s.blk}: ${s.data_free_kib} / ${s.data_total_kib} KiB free`:'not mounted';
  }catch(e){document.getElementById('statusBadge').textContent='OFFLINE';}
}
async function audioCmd(action,hz,harmony){
  const parts=[`action=${action}`];
  if(hz)parts.push(`hz=${hz}`);
  if(harmony!==undefined)parts.push(`harmony=${harmony}`);
  const r=await fetch('/api/audio?'+parts.join('&'),{method:'POST'});
  const j=await r.json();
  document.getElementById('aLog').textContent=j.ok?`OK: ${action}${hz?' '+hz+'Hz':''}${harmony?' (stereo)':''}`:`ERR: ${j.error||'failed'}`;
  refreshStatus();
}
async function rateCmd(rate){
  const r=await fetch('/api/audio?rate='+rate,{method:'POST'});
  const j=await r.json();
  document.getElementById('aLog').textContent=j.ok?`Rate -> ${rate||'Auto'}`:`ERR: ${j.error||'failed'}`;
  refreshStatus();
}
async function chCmd(ch){
  const r=await fetch('/api/audio?ch='+encodeURIComponent(ch),{method:'POST'});
  const j=await r.json();
  document.getElementById('aLog').textContent=j.ok?`Channels -> ${ch}`:`ERR: ${j.error||'failed'}`;
  refreshStatus();
}
async function refreshFiles(){
  try{
    const r=await fetch('/api/files');
    const j=await r.json();
    const rows=(j.files||[]).map(f=>`<tr><td>${esc(f.name)}</td><td>${f.is_dir?'&lt;DIR&gt;':f.size+' B'}</td><td>${f.is_dir?'':`<a style="color:var(--acc);margin-right:8px" href="/files/${encodeURIComponent(f.name)}" target="_blank">Open</a><button onclick="delFile('${esc(f.name)}')">Del</button>`}</td></tr>`).join('');
    document.getElementById('filesBody').innerHTML=rows||'<tr><td colspan=3>(empty)</td></tr>';
  }catch(e){document.getElementById('fLog').textContent='Failed to list /data';}
}
async function saveFile(){
  const n=document.getElementById('fName').value.trim();
  const b=document.getElementById('fBody').value;
  if(!n)return;
  const r=await fetch('/api/files?name='+encodeURIComponent(n),{method:'POST',body:b});
  const j=await r.json();
  document.getElementById('fLog').textContent=j.ok?`Saved /data/${n}`:`ERR: ${j.error||'failed'}`;
  refreshFiles();
}
async function delFile(n){
  const r=await fetch('/api/files?name='+encodeURIComponent(n),{method:'DELETE'});
  const j=await r.json();
  document.getElementById('fLog').textContent=j.ok?`Deleted /data/${n}`:`ERR: ${j.error||'failed'}`;
  refreshFiles();
}
refreshStatus();refreshFiles();
setInterval(refreshStatus,1000);
</script>
</body>
</html>
)HTML";

void handle_http_request(const http::HttpServerRequest& req, http::HttpServerResponse& resp) {
    LiveAppState* app_ptr = g_live_state;
    if (!app_ptr) {
        resp.status_code = 503;
        resp.set_text("Kernel shutting down");
        return;
    }
    LiveAppState& app = *app_ptr;
    const u64 req_num = app.http_requests.fetch_add(1u, MemoryOrder::Relaxed) + 1u;

    if (req.path == "/" || req.path == "/index.html") {
        resp.status_code = 200;
        resp.set_text(kLiveDashboardHtml, "text/html; charset=utf-8");
        return;
    }

    if (req.path == "/api/status") {
        const u64 up_ms = (keel::bare::monotonic_ns() - app.boot_ns) / 1000000ULL;
        const u64 ram_tot = app.pages ? ((app.pages->total_pages() * kPageSize) / (1024u * 1024u)) : 0u;
        const u64 ram_free = app.pages ? ((app.pages->free_pages() * kPageSize) / (1024u * 1024u)) : 0u;
        const u64 heap_free_kib = freestanding_heap_free_bytes() / 1024u;

        u64 disk_free_kib = 0u;
        u64 disk_tot_kib = 0u;
        if (app.data_mounted) {
            auto ds = fs_disk_space("/data");
            if (ds.is_ok()) {
                disk_free_kib = ds.value().free_bytes / 1024u;
                disk_tot_kib = ds.value().total_bytes / 1024u;
            }
        }

        String j(default_allocator());
        j.append("{\"arch\":\"");
        append_json_escaped(j, arch_name(current_arch()));
        j.append("\",\"board\":\"");
        append_json_escaped(j, active_board_profile().name);
        format_into(j, "\",\"cpus\":{},\"uptime_ms\":{},\"ram_total_mib\":{},\"ram_free_mib\":{},\"heap_free_kib\":{}",
                    online_cpu_count(), up_ms, ram_tot, ram_free, heap_free_kib);
        j.append(",\"net_up\":");
        j.append(app.net_up ? "true" : "false");
        j.append(",\"ip\":\"");
        append_json_escaped(j, app.ip_str.as_ref());
        j.append("\",\"nic\":\"");
        append_json_escaped(j, app.nic_name.as_ref());
        format_into(j, "\",\"http_reqs\":{},\"xhci_controllers\":{},\"xhci_irqs\":{}",
                    req_num, app.active_bus_count, sum_xhci_irqs(app));
        j.append(",\"data_mounted\":");
        j.append(app.data_mounted ? "true" : "false");
        j.append(",\"blk\":\"");
        append_json_escaped(j, app.blk_name.as_ref());
        format_into(j, "\",\"data_free_kib\":{},\"data_total_kib\":{}", disk_free_kib, disk_tot_kib);

        const u32 cur_hz = as<u32>(bits_to_f32(app.tone_hz_bits.load(MemoryOrder::Relaxed)));
        LiveAudioMode cur_mode = LiveAudioMode::Stopped;
        bool cur_engine_on = false;
        u32 cur_in_ch = 0u;
        u32 cur_out_ch = 0u;
        LiveChannelPolicy cur_ch_policy = LiveChannelPolicy::Auto;
        u32 sr = 0u;
        u64 frames = 0u;
        u64 cbs = 0u;
        u64 x_in = 0u;
        u64 x_out = 0u;
        u64 rt_viols = 0u;

        j.append(",\"audio_devices\":[");
#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
        {
            LockGuard<Mutex> lock(app.audio_mu);
            cur_mode = app.active_mode;
            cur_engine_on = app.engine_on;
            cur_in_ch = app.active_in_ch;
            cur_out_ch = app.active_out_ch;
            cur_ch_policy = app.channel_policy;
            if (app.active_stream.is_open()) {
                sr = app.active_stream.sample_rate();
                const auto m = app.active_stream.metrics();
                frames = m.frames_processed;
                cbs = m.callback_count;
                x_in = m.input_overflows;
                x_out = m.output_underflows;
                rt_viols = m.rt_alloc_violations;
            }
            if (app.audio_ctx) {
                auto devs_r = app.audio_ctx->enumerate_devices(default_allocator());
                if (devs_r.is_ok()) {
                    const auto& devs = devs_r.value();
                    for (usize i = 0u; i < devs.size(); ++i) {
                        if (i > 0u) j.push_back(',');
                        j.append("{\"id\":\"");
                        append_json_escaped(j, devs[i].id.as_ref());
                        j.append("\",\"name\":\"");
                        append_json_escaped(j, devs[i].name.as_ref());
                        format_into(j, "\",\"in\":{},\"out\":{}}}",
                                    devs[i].input_channels, devs[i].output_channels);
                    }
                }
            }
        }
#endif
        j.append("]");
        j.append(",\"audio_mode\":\"");
        append_json_escaped(j, audio_mode_name(cur_mode));
        format_into(j, "\",\"engine_on\":{},\"tone_hz\":{},\"active_in_ch\":{},\"active_out_ch\":{},\"ch_policy\":\"{}\",\"sample_rate\":{},\"frames\":{},\"callbacks\":{},\"xrun_in\":{},\"xrun_out\":{},\"rt_alloc_viols\":{},\"peaks\":[",
                    cur_engine_on ? "true" : "false", cur_hz, cur_in_ch, cur_out_ch,
                    channel_policy_name(cur_ch_policy), sr, frames, cbs, x_in, x_out, rt_viols);
        for (u32 c = 0u; c < kMaxMeterChannels; ++c) {
            if (c > 0u) j.push_back(',');
            const f32 p = read_and_reset_peak(app.peak_bits[c]);
            const u32 pct = (p >= 1.0f) ? 100u : as<u32>(p * 100.0f);
            format_into(j, "{}", pct);
        }
        j.append("],\"usb_devices\":[");
        if (app.xhci_slots) {
            LockGuard<Mutex> ulock(app.usb_bus_mu);
            bool first_u = true;
            for (usize si = 0u; si < kMaxLiveXhci; ++si) {
                if (!(*app.xhci_slots)[si].active) continue;
                const auto devs = (*app.xhci_slots)[si].bus.devices();
                for (usize i = 0u; i < devs.size(); ++i) {
                    if (!first_u) j.push_back(',');
                    first_u = false;
                    format_into(j, "{{\"bus\":{},\"slot\":{},\"vid_pid\":\"0x{:x}:0x{:x}\",\"name\":\"",
                                si, devs[i].slot_id, devs[i].dev_desc.vendor_id, devs[i].dev_desc.product_id);
                    append_json_escaped(j, devs[i].product.empty() ? StringRef("(unnamed)") : devs[i].product.as_ref());
                    j.append("\"}");
                }
            }
        }
        j.append("]}");
        resp.status_code = 200;
        resp.set_json(j.as_ref());
        return;
    }

    if (req.path == "/api/audio" && req.method == http::HttpMethod::Post) {
#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
        const auto params = http::parse_query_string(req.query.as_ref(), default_allocator());
        StringRef action{};
        f32 new_hz = bits_to_f32(app.tone_hz_bits.load(MemoryOrder::Relaxed));
        bool has_rate = false;
        u32 new_rate = 0u;
        bool has_harmony = false;
        bool new_harmony = false;
        bool has_ch = false;
        LiveChannelPolicy new_ch_policy = LiveChannelPolicy::Auto;
        for (usize i = 0u; i < params.size(); ++i) {
            if (params[i].key == "action") action = params[i].value.as_ref();
            else if (params[i].key == "hz") new_hz = parse_positive_hz(params[i].value.as_ref(), new_hz);
            else if (params[i].key == "rate") {
                has_rate = true;
                new_rate = parse_sample_rate_param(params[i].value.as_ref(), 0u);
            } else if (params[i].key == "harmony") {
                has_harmony = true;
                new_harmony = (params[i].value == "1" || params[i].value == "true");
            } else if (params[i].key == "ch") {
                has_ch = true;
                if (params[i].value == "auto") {
                    new_ch_policy = LiveChannelPolicy::Auto;
                } else if (params[i].value == "all" || params[i].value == "multi" || params[i].value == "0") {
                    new_ch_policy = LiveChannelPolicy::MultiAll;
                } else if (params[i].value == "2" || params[i].value == "2ch") {
                    new_ch_policy = LiveChannelPolicy::Stereo2Ch;
                } else {
                    has_ch = false;
                }
            }
        }
        app.tone_hz_bits.store(f32_to_bits(new_hz), MemoryOrder::Release);
        if (action == "tone") {
            app.stereo_harmony.store(has_harmony ? new_harmony : false, MemoryOrder::Release);
        } else if (has_harmony) {
            app.stereo_harmony.store(new_harmony, MemoryOrder::Release);
        }

        Error res = Error::ok();
        {
            LockGuard<Mutex> lock(app.audio_mu);
            bool need_reopen = false;
            if (has_rate && new_rate != app.sample_rate_override) {
                app.sample_rate_override = new_rate;
                need_reopen = true;
            }
            if (has_ch && new_ch_policy != app.channel_policy) {
                app.channel_policy = new_ch_policy;
                need_reopen = true;
            }
            if (need_reopen && app.engine_on) {
                const LiveAudioMode prev = app.active_mode;
                disable_engine_locked(app);
                res = enable_engine_locked(app);
                if (res.is_ok() && action.empty() && prev != LiveAudioMode::Stopped) {
                    res = set_playback_mode_locked(app, prev);
                }
            }
            if (action == "engine_on") {
                res = enable_engine_locked(app);
            } else if (action == "engine_off") {
                disable_engine_locked(app);
                res = Error::ok();
            } else if (action == "tone") {
                res = set_playback_mode_locked(app, LiveAudioMode::ToneAndMeter);
            } else if (action == "loopback") {
                res = set_playback_mode_locked(app, LiveAudioMode::LoopbackMonitor);
            } else if (action == "stop") {
                stop_playback_only_locked(app);
                res = Error::ok();
            }
        }
        char lbuf[128]{};
        push_http_log(app, format_buf(MutStringRef(lbuf, sizeof(lbuf)),
                                      "[HTTP] audio action={} hz={} rate={} ok={}",
                                      action.empty() ? StringRef("update") : action,
                                      as<u32>(new_hz), new_rate, res.is_ok() ? StringRef("yes") : StringRef("no")));
        if (res.is_ok()) {
            resp.status_code = 200;
            resp.set_json("{\"ok\":true}");
        } else {
            resp.status_code = 409;
            resp.set_json("{\"ok\":false,\"error\":\"audio_unavailable\"}");
        }
#else
        resp.status_code = 501;
        resp.set_json("{\"ok\":false,\"error\":\"no_audiodevice\"}");
#endif
        return;
    }

    if (req.path == "/api/files" && req.method == http::HttpMethod::Get) {
        if (!app.data_mounted) {
            resp.status_code = 200;
            resp.set_json("{\"mounted\":false,\"files\":[]}");
            return;
        }
        String j(default_allocator());
        j.append("{\"mounted\":true,\"files\":[");
        bool first = true;
        keel::discard(fs_read_dir("/data", [&](const DirEntry& ent) -> bool {
            if (!first) j.push_back(',');
            first = false;
            u64 sz = 0u;
            if (!ent.is_dir) {
                auto st = fs_stat(ent.full_path);
                if (st.is_ok()) sz = st.value().size;
            }
            j.append("{\"name\":\"");
            append_json_escaped(j, ent.name);
            format_into(j, "\",\"size\":{},\"is_dir\":{}}}", sz, ent.is_dir ? "true" : "false");
            return true;
        }));
        j.append("]}");
        resp.status_code = 200;
        resp.set_json(j.as_ref());
        return;
    }

    if (req.path == "/api/files" && req.method == http::HttpMethod::Post) {
        if (!app.data_mounted) {
            resp.status_code = 503;
            resp.set_json("{\"ok\":false,\"error\":\"data_not_mounted\"}");
            return;
        }
        const auto params = http::parse_query_string(req.query.as_ref(), default_allocator());
        StringRef name{};
        for (usize i = 0u; i < params.size(); ++i) {
            if (params[i].key == "name") name = params[i].value.as_ref();
        }
        if (!is_safe_live_filename(name)) {
            resp.status_code = 400;
            resp.set_json("{\"ok\":false,\"error\":\"invalid_filename\"}");
            return;
        }
        FixedString<128> path{};
        path.assign("/data/");
        path.append(name);
        const Error werr = fs_write_file(path.as_ref(), req.body.as_ref());
        if (werr.is_err()) {
            resp.status_code = 500;
            resp.set_json("{\"ok\":false,\"error\":\"write_failed\"}");
            return;
        }
        keel::discard(kernel_vfs().sync_all());
        char lbuf[160]{};
        push_http_log(app, format_buf(MutStringRef(lbuf, sizeof(lbuf)),
                                      "[HTTP] saved {} ({} B)", path.as_ref(), req.body.size()));
        resp.status_code = 200;
        resp.set_json("{\"ok\":true}");
        return;
    }

    if (req.path == "/api/files" && req.method == http::HttpMethod::Delete) {
        if (!app.data_mounted) {
            resp.status_code = 503;
            resp.set_json("{\"ok\":false,\"error\":\"data_not_mounted\"}");
            return;
        }
        const auto params = http::parse_query_string(req.query.as_ref(), default_allocator());
        StringRef name{};
        for (usize i = 0u; i < params.size(); ++i) {
            if (params[i].key == "name") name = params[i].value.as_ref();
        }
        if (!is_safe_live_filename(name)) {
            resp.status_code = 400;
            resp.set_json("{\"ok\":false,\"error\":\"invalid_filename\"}");
            return;
        }
        FixedString<128> path{};
        path.assign("/data/");
        path.append(name);
        const Error rerr = fs_remove(path.as_ref());
        if (rerr.is_err()) {
            resp.status_code = 404;
            resp.set_json("{\"ok\":false,\"error\":\"not_found\"}");
            return;
        }
        keel::discard(kernel_vfs().sync_all());
        char lbuf[160]{};
        push_http_log(app, format_buf(MutStringRef(lbuf, sizeof(lbuf)),
                                      "[HTTP] deleted {}", path.as_ref()));
        resp.status_code = 200;
        resp.set_json("{\"ok\":true}");
        return;
    }

    if (req.path.as_ref().starts_with("/files/") && req.method == http::HttpMethod::Get) {
        if (!app.data_mounted) {
            resp.status_code = 404;
            resp.set_text("Storage /data not mounted");
            return;
        }
        const StringRef name = req.path.as_ref().substr(7u);
        if (!is_safe_live_filename(name)) {
            resp.status_code = 400;
            resp.set_text("Invalid filename");
            return;
        }
        FixedString<128> path{};
        path.assign("/data/");
        path.append(name);
        auto fr = fs_read_file(path.as_ref());
        if (fr.is_err()) {
            resp.status_code = 404;
            resp.set_text("File not found");
            return;
        }
        resp.status_code = 200;
        resp.set_bytes(fr.value().as_ref(), guess_mime_type(name));
        return;
    }

    resp.status_code = 404;
    resp.set_text("Not found");
}

#endif // KEEL_BARE_HAS_KEEL_HTTP

} // namespace

extern "C" keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                                      const keel::bare::FramebufferInfo* fb) noexcept {
    LiveAppState app{};
    app.pages = &phys_pages;
    app.boot_ns = keel::bare::monotonic_ns();
    g_live_state = &app;

    FramebufferConsole con;
    void* fb_mapped = nullptr;
    usize fb_mapped_bytes = 0u;

    if (fb && fb->is_valid()) {
        auto wc_r = mmu_map_wc(fb->phys_base, fb->byte_size());
        if (wc_r.is_ok()) {
            fb_mapped = wc_r.value();
            fb_mapped_bytes = fb->byte_size();
#if defined(KEEL_BARE_HAS_KEEL_FONT)
            auto atlas_r = build_builtin_ttf_glyph_atlas(16.0f);
            if (atlas_r.is_ok() && atlas_r.value().is_valid()) {
                MutByteRef vram(static_cast<u8*>(fb_mapped), fb_mapped_bytes);
                if (con.init(*fb, vram, keel::move(atlas_r.value())).is_ok()) {
                    con.clear();
                    app.con = &con;
                }
            }
#endif
        }
    }

    live_writeln(app.con, "\x1b[38;2;136;192;208m========================================================\x1b[0m");
    live_writeln(app.con, "\x1b[38;2;136;192;208m  keel::bare Live Studio (Web + Audio + exFAT + SMP)    \x1b[0m");
    live_writeln(app.con, "\x1b[38;2;136;192;208m========================================================\x1b[0m");
    live_println(app.con, "Board: {}  Arch: {}  CPUs: {}",
                 active_board_profile().name, arch_name(current_arch()), online_cpu_count());
    live_println(app.con, "RAM: {} MiB total, {} MiB free",
                 (phys_pages.total_pages() * kPageSize) / (1024u * 1024u),
                 (phys_pages.free_pages() * kPageSize) / (1024u * 1024u));
    if (fb && fb->is_valid()) {
        live_println(app.con, "Display: {}x{} pitch={} fmt={}",
                     fb->width, fb->height, fb->pitch_bytes, pixel_format_name(fb->format));
    } else {
        live_writeln(app.con, "Display: headless (serial console only)");
    }

    // Initialize optional built-in PS/2 laptop keyboard (bounded i8042 init, safe if absent).
    Ps2Keyboard ps2_kbd;
    const Error ps2_err = ps2_kbd.init();
    live_println(app.con, "PS/2 Keyboard: {}", ps2_err.is_ok() ? StringRef("active") : StringRef("absent"));

    // Initialize PCIe ECAM bus covering the full ACPI/FDT bus range (up to 256 PCI functions).
    PcieBus pci;
    bool pci_ok = false;
    void* ecam_virt = nullptr;
    usize ecam_bytes = 0u;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        const u8 bus_end = as<u8>((fdt.pcie_ecam_size > 0x01000000ULL) ? 15u : ((fdt.pcie_ecam_size >> 20) - 1u));
        ecam_bytes = as<usize>(as<u32>(bus_end) + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, ecam_bytes);
        if (ecam_r.is_ok()) {
            ecam_virt = ecam_r.value();
            if (pci.init(PcieConfigOps::from_ecam(ecam_virt, 0u), 0u, bus_end,
                         fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u && acpi.pcie_bus_end >= acpi.pcie_bus_start) {
        ecam_bytes = as<usize>(as<u32>(acpi.pcie_bus_end - acpi.pcie_bus_start) + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, ecam_bytes);
        if (ecam_r.is_ok()) {
            ecam_virt = ecam_r.value();
            if (pci.init(PcieConfigOps::from_ecam(ecam_virt, acpi.pcie_bus_start),
                         acpi.pcie_bus_start, acpi.pcie_bus_end).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#endif

    // Initialize ALL discovered PCIe xHCI controllers.
    const u32 rt_cpu = (online_cpu_count() > 1u) ? (online_cpu_count() - 1u) : 0u;
    StaticArray<LiveXhciSlot, kMaxLiveXhci> xhci_slots{};
    StaticArray<UsbBus*, kMaxLiveXhci> active_buses{};
    usize active_bus_count = 0u;
    app.xhci_slots = &xhci_slots;

    if (pci_ok) {
        live_println(app.con, "PCIe functions discovered: {}", pci.devices().size());
        for (usize idx = 0u; idx < kMaxLiveXhci; ++idx) {
            const PcieDeviceInfo* dev = pci.find_by_class(0x0Cu, 0x03u, 0x30u, idx);
            if (!dev) break;

            LiveXhciSlot& slot = xhci_slots[idx];
            slot.vendor_id = dev->vendor_id;
            slot.device_id = dev->device_id;
            slot.bus.set_bus_id(as<u8>(idx));

            const Error irq_err = slot.xhci.enable_irq(pci, *dev, rt_cpu);
            const Error xe = slot.xhci.init_pci(phys_pages, pci, *dev);
            if (xe.is_err()) {
                live_println(app.con, "xHCI #{} (0x{:x}:0x{:x}) FAILED: code={}",
                             idx, dev->vendor_id, dev->device_id, to_underlying(xe.code));
                slot.xhci.shutdown();
                continue;
            }
            slot.active = true;
            active_buses[active_bus_count++] = &slot.bus;
            live_println(app.con, "xHCI #{} VID:PID=0x{:x}:0x{:x} profile={} ports={} irq={}",
                         idx, dev->vendor_id, dev->device_id,
                         slot.xhci.controller_profile_name(), slot.xhci.root_port_count(),
                         irq_err.is_ok() ? StringRef("MSI/MSI-X") : StringRef("polling"));
            keel::discard(slot.bus.enumerate(phys_pages, slot.xhci));
            if (const UsbDeviceRecord* kd = slot.bus.find_by_interface_class(0x03u, 0x01u, 0x01u)) {
                if (slot.kbd.init(phys_pages, slot.xhci, *kd).is_ok()) {
                    slot.kbd.attach_console(app.con);
                    live_println(app.con, "  USB HID Keyboard attached on xHCI #{}", idx);
                }
            }
        }
    }
    app.active_bus_count = active_bus_count;
    if (active_bus_count == 0u) {
        live_writeln(app.con, "xHCI controller: NOT FOUND");
    } else {
        print_usb_devices(app.con, xhci_slots.as_ref());
    }

    // ------------------------------------------------------------------------
    // Safe Persistent Block Storage (/data exFAT)
    // NEVER formats a non-zero disk — only formats 100% blank images or mounts
    // an existing partition named "KEEL_LIVE".
    // ------------------------------------------------------------------------
    NvmeDevice nvme_dev;
    VirtioBlkDevice vblk_dev;
    BlockDevice* raw_blk = nullptr;
    if (pci_ok) {
        if (const PcieDeviceInfo* nvme_pci = pci.find_by_class(0x01u, 0x08u, 0x02u)) {
            if (nvme_dev.init_pci(phys_pages, pci, *nvme_pci).is_ok()) {
                raw_blk = &nvme_dev;
                app.blk_name.assign("NVMe");
            }
        }
    }
    if (!raw_blk) {
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
        for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
            if (vblk_dev.init_mmio(phys_pages, fdt.virtio_mmio_bases[i]).is_ok()) {
                raw_blk = &vblk_dev;
                app.blk_name.assign("VirtIO-Blk");
                break;
            }
        }
        if (!raw_blk && pci_ok) {
            const PcieDeviceInfo* vp = pci.find_by_vendor(0x1AF4u, 0x1042u);
            if (!vp) vp = pci.find_by_vendor(0x1AF4u, 0x1001u);
            if (vp && vblk_dev.init_pci(phys_pages, pci, *vp).is_ok()) {
                raw_blk = &vblk_dev;
                app.blk_name.assign("VirtIO-Blk");
            }
        }
#elif defined(__x86_64__)
        if (pci_ok) {
            const PcieDeviceInfo* vp = pci.find_by_vendor(0x1AF4u, 0x1042u);
            if (!vp) vp = pci.find_by_vendor(0x1AF4u, 0x1001u);
            if (vp && vblk_dev.init_pci(phys_pages, pci, *vp).is_ok()) {
                raw_blk = &vblk_dev;
                app.blk_name.assign("VirtIO-Blk");
            }
        }
#endif
    }

    PartitionBlockDevice data_part;
    BlockCache data_cache;
    if (raw_blk && raw_blk->block_size() == 512u && raw_blk->block_count() >= 8192u) {
        bool found_part = false;
        u64 first_lba = 0u;
        u64 part_blocks = 0u;
        bool freshly_formatted = false;

        auto pt = parse_partitions(*raw_blk);
        if (pt.is_ok()) {
            for (usize i = 0u; i < pt.value().count; ++i) {
                if (pt.value().entries[i].name.as_ref() == "KEEL_LIVE") {
                    first_lba = pt.value().entries[i].first_lba;
                    part_blocks = pt.value().entries[i].block_count;
                    found_part = true;
                    break;
                }
            }
        }
        if (!found_part) {
            u8 probe[4096]{};
            if (raw_blk->read_blocks(0u, MutByteRef(probe, sizeof(probe))).is_ok() &&
                is_buffer_all_zero(ByteRef(probe, sizeof(probe)))) {
                const StaticArray<u8, 16> live_guid = {
                    0x4Bu, 0x45u, 0x45u, 0x4Cu, 0x4Cu, 0x49u, 0x56u, 0x45u,
                    0xB1u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
                };
                if (format_gpt_single_partition(*raw_blk, "KEEL_LIVE", kGptBasicDataTypeGuid, live_guid, 64u).is_ok()) {
                    auto pt2 = parse_partitions(*raw_blk);
                    if (pt2.is_ok() && pt2.value().count > 0u) {
                        first_lba = pt2.value().entries[0].first_lba;
                        part_blocks = pt2.value().entries[0].block_count;
                        found_part = true;
                        freshly_formatted = true;
                    }
                }
            }
        }
        if (found_part &&
            data_part.init(*raw_blk, first_lba, part_blocks).is_ok() &&
            data_cache.init(data_part, 64u).is_ok()) {
            if (freshly_formatted) {
                keel::discard(ExfatFilesystem::mkfs(data_cache, "KEELLIVE", 8u));
            }
            auto fs_r = ExfatFilesystem::mount(data_cache);
            if (fs_r.is_ok() && kernel_vfs().mount("/data", keel::move(fs_r.value())).is_ok()) {
                app.data_mounted = true;
                if (freshly_formatted) {
                    keel::discard(fs_create_dirs("/data/ftp"));
                    keel::discard(fs_write_text("/data/welcome.txt",
                                                "Hello from keel::bare bare-metal microkernel (NVMe exFAT)!\n"));
                    keel::discard(kernel_vfs().sync_all());
                }
                live_println(app.con, "Storage: {} mounted at /data (exFAT, {} MiB){}",
                             app.blk_name.as_ref(),
                             (part_blocks * 512ULL) / (1024ULL * 1024ULL),
                             freshly_formatted ? StringRef(" [freshly formatted]") : StringRef(" [persisted]"));
            }
        } else {
            live_println(app.con, "Storage: {} detected (no KEEL_LIVE partition - left untouched)",
                         app.blk_name.as_ref());
        }
    }

    // ------------------------------------------------------------------------
    // Networking + Embedded keel::http::HttpServer (:8080) & FtpServer (:2121)
    // ------------------------------------------------------------------------
    E1000Device e1000_dev;
    VirtioNetDevice vnet_dev;
    UsbCdcEcmDevice ecm_dev;
    NetDevice* active_nic = nullptr;

    if (pci_ok) {
        const PcieDeviceInfo* ep = pci.find_by_vendor(0x8086u, 0x100Eu);
        if (!ep) ep = pci.find_by_vendor(0x8086u, 0x10D3u);
        if (!ep) ep = pci.find_by_class(0x02u, 0x00u, 0x00u);
        if (ep && e1000_dev.init_pci(phys_pages, pci, *ep).is_ok()) {
            active_nic = &e1000_dev;
            app.nic_name.assign("e1000");
        }
    }
    if (!active_nic) {
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
        for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
            if (vnet_dev.init_mmio(phys_pages, fdt.virtio_mmio_bases[i]).is_ok()) {
                active_nic = &vnet_dev;
                app.nic_name.assign("virtio-net");
                break;
            }
        }
        if (!active_nic && pci_ok) {
            const PcieDeviceInfo* vp = pci.find_by_vendor(0x1AF4u, 0x1041u);
            if (!vp) vp = pci.find_by_vendor(0x1AF4u, 0x1000u);
            if (vp && vnet_dev.init_pci(phys_pages, pci, *vp).is_ok()) {
                active_nic = &vnet_dev;
                app.nic_name.assign("virtio-net");
            }
        }
#elif defined(__x86_64__)
        if (pci_ok) {
            const PcieDeviceInfo* vp = pci.find_by_vendor(0x1AF4u, 0x1041u);
            if (!vp) vp = pci.find_by_vendor(0x1AF4u, 0x1000u);
            if (vp && vnet_dev.init_pci(phys_pages, pci, *vp).is_ok()) {
                active_nic = &vnet_dev;
                app.nic_name.assign("virtio-net");
            }
        }
#endif
    }
    if (!active_nic) {
        for (usize i = 0u; i < kMaxLiveXhci; ++i) {
            if (!xhci_slots[i].active) continue;
            if (const UsbDeviceRecord* ed = xhci_slots[i].bus.find_by_interface_class(0x02u, 0x06u)) {
                if (ecm_dev.init(phys_pages, xhci_slots[i].bus, *ed).is_ok()) {
                    active_nic = &ecm_dev;
                    app.nic_name.assign("usb-cdc-ecm");
                    break;
                }
            }
        }
    }

    NetStack& net = kernel_net_stack();
    bool net_started = false;
    if (active_nic && net.init(*active_nic).is_ok() && net.start_worker().is_ok()) {
        net_started = true;
        const MacAddr mac = active_nic->mac_addr();
        format_into(app.mac_str, "{:x}:{:x}:{:x}:{:x}:{:x}:{:x}",
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        if (net.dhcp_configure(4000u).is_err()) {
            net.configure_static(NetInterfaceConfig{
                NetIpv4(10u, 0u, 2u, 15u),
                NetIpv4(255u, 255u, 255u, 0u),
                NetIpv4(10u, 0u, 2u, 2u),
                NetIpv4(10u, 0u, 2u, 3u),
                50u,
            });
        }
        const NetIpv4 ip = net.config().local_ip;
        format_into(app.ip_str, "{}.{}.{}.{}", ip.octets[0], ip.octets[1], ip.octets[2], ip.octets[3]);
        app.net_up = true;
        live_println(app.con, "Network: {} MAC={} IP={}",
                     app.nic_name.as_ref(), app.mac_str.as_ref(), app.ip_str.as_ref());
    } else {
        live_writeln(app.con, "Network: no NIC initialized");
    }

#if defined(KEEL_BARE_HAS_KEEL_HTTP)
    http::HttpServer http_srv;
    if (app.net_up) {
        http::HttpServerConfig hcfg{};
        hcfg.bind_host = String::from("0.0.0.0");
        hcfg.port = kLiveHttpPort;
        hcfg.max_clients = 16u;
        hcfg.io_timeout_ms = 10000u;
        hcfg.keep_alive = true;
        auto hsr = http::HttpServer::create(hcfg, &handle_http_request);
        if (hsr.is_ok() && hsr.value().start().is_ok()) {
            http_srv = keel::move(hsr.value());
            live_println(app.con, "\x1b[38;2;91;214;159mHTTP Server: listening on 0.0.0.0:{}\x1b[0m", kLiveHttpPort);
        } else {
            live_writeln(app.con, "HTTP Server: FAILED to start");
        }
    }
#endif

#if defined(KEEL_BARE_HAS_KEEL_FTP)
    UniquePtr<ftp::LocalFsVfs> ftp_vfs;
    ftp::FtpServer ftp_srv;
    if (app.net_up && app.data_mounted) {
        auto fv = ftp::LocalFsVfs::open("/data");
        if (fv.is_ok()) {
            ftp_vfs = make_unique<ftp::LocalFsVfs>(keel::move(fv.value()));
            ftp::ServerConfig fcfg{};
            fcfg.bind_addr = keel::net::SocketAddr(keel::net::Ipv4Addr::any(), kLiveFtpPort);
            fcfg.allow_anonymous = true;
            auto auth = [](StringRef u, StringRef p) -> ftp::AuthResult {
                if (u == "keel" && p == "baremetal") {
                    return ftp::AuthResult::allow(ftp::PermFlags::ReadWrite);
                }
                if (u == "anonymous") {
                    return ftp::AuthResult::allow(ftp::PermFlags::ReadOnly);
                }
                return ftp::AuthResult::deny();
            };
            auto fsrv_r = ftp::FtpServer::create(fcfg, ftp_vfs.get(), keel::move(auth));
            if (fsrv_r.is_ok() && fsrv_r.value().start().is_ok()) {
                ftp_srv = keel::move(fsrv_r.value());
                live_println(app.con, "FTP Server:  listening on 0.0.0.0:{} (keel/baremetal)", kLiveFtpPort);
            }
        }
    }
#endif

    // ------------------------------------------------------------------------
    // USB Audio + Interactive Local Keyboard & Hot-Plug Loop
    // ------------------------------------------------------------------------
    const ArrayRef<UsbBus*> bus_list(active_buses.data(), active_bus_count);
#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
    keel::discard(usb_audio_attach_buses(phys_pages, bus_list));
    auto ctx_r = audiodevice::AudioContext::create(audiodevice::Backend::UsbAudio, default_allocator());
    if (ctx_r.is_ok()) {
        app.audio_ctx = &ctx_r.value();
        keel::discard(app.audio_ctx->set_device_change_callback(
            [](audiodevice::DeviceEvent ev, StringRef dev_id) noexcept {
                if (!g_live_state) return;
                IrqSpinLockGuard guard(g_live_state->hotplug_lock);
                g_live_state->last_hotplug_added = (ev == audiodevice::DeviceEvent::Added);
                g_live_state->last_hotplug_id.assign(dev_id);
                if (ev == audiodevice::DeviceEvent::Added) {
                    g_live_state->hotplug_added.fetch_add(1u, MemoryOrder::Relaxed);
                } else {
                    g_live_state->hotplug_removed.fetch_add(1u, MemoryOrder::Relaxed);
                }
                g_live_state->hotplug_dirty.store(true, MemoryOrder::Release);
            }));

        print_audio_devices(app.con, *app.audio_ctx);
        {
            LockGuard<Mutex> lock(app.audio_mu);
            if (enable_engine_locked(app).is_ok()) {
                live_println(app.con, "Audio Engine: ON ({} Hz, IN={} OUT={}) - press [e] or Web UI to toggle",
                             app.active_stream.sample_rate(), app.active_in_ch, app.active_out_ch);
            }
        }
        print_help(app.con);

        bool running = true;
        u64 last_hotplug_ns = keel::bare::monotonic_ns();
        while (running) {
            bool any_bus_change = false;
            const u64 now = keel::bare::monotonic_ns();
            const bool do_hotplug = (now - last_hotplug_ns >= 200000000ULL);
            if (do_hotplug) {
                last_hotplug_ns = now;
            }

            {
                LockGuard<Mutex> ulock(app.usb_bus_mu);
                for (usize i = 0u; i < kMaxLiveXhci; ++i) {
                    if (!xhci_slots[i].active) continue;
                    if (xhci_slots[i].kbd.is_initialized()) {
                        keel::discard(xhci_slots[i].kbd.poll());
                    }
                    if (do_hotplug) {
                        const UsbHotplugSummary hp = xhci_slots[i].bus.poll_hotplug(phys_pages);
                        if (hp.added > 0u || hp.removed > 0u) {
                            any_bus_change = true;
                            if (!xhci_slots[i].kbd.is_initialized()) {
                                if (const UsbDeviceRecord* kd = xhci_slots[i].bus.find_by_interface_class(0x03u, 0x01u, 0x01u)) {
                                    if (xhci_slots[i].kbd.init(phys_pages, xhci_slots[i].xhci, *kd).is_ok()) {
                                        xhci_slots[i].kbd.attach_console(app.con);
                                        live_println(app.con, "[HOTPLUG] USB HID Keyboard attached on xHCI #{}", i);
                                    }
                                }
                            }
                        }
                    }
                }
                if (any_bus_change) {
                    keel::discard(usb_audio_sync_buses(phys_pages, bus_list));
                }
            }

            // Auto-close active stream if its USB audio card was unplugged mid-stream.
            {
                LockGuard<Mutex> lock(app.audio_mu);
                if (app.engine_on && !app.active_stream.is_running()) {
                    disable_engine_locked(app);
                    live_writeln(app.con, "[HOTPLUG] Active audio device disconnected - Audio Engine OFF.");
                }
            }

            if (app.hotplug_dirty.exchange(false, MemoryOrder::AcqRel)) {
                FixedString<32> id{};
                bool added = false;
                {
                    IrqSpinLockGuard guard(app.hotplug_lock);
                    id = app.last_hotplug_id;
                    added = app.last_hotplug_added;
                }
                live_println(app.con, "[HOTPLUG] {} {}", added ? StringRef("+ Added") : StringRef("- Removed"),
                             id.as_ref());
            }

            if (app.log_dirty.exchange(false, MemoryOrder::AcqRel)) {
                FixedString<160> lmsg{};
                {
                    IrqSpinLockGuard guard(app.log_lock);
                    lmsg = app.last_http_log;
                }
                live_writeln(app.con, lmsg.as_ref());
            }

            char ch = '\0';
            if (ps2_kbd.is_present()) {
                ch = ps2_kbd.poll_ascii();
            }
            if (ch == '\0' && app.con && app.con->is_initialized()) {
                if (auto kc = app.con->pop_input_char()) {
                    ch = kc.value();
                }
            }

            switch (ch) {
            case 'e':
            case 'E': {
                bool now_on = false;
                Error e = Error::ok();
                {
                    LockGuard<Mutex> lock(app.audio_mu);
                    if (app.engine_on) {
                        disable_engine_locked(app);
                        now_on = false;
                    } else {
                        e = enable_engine_locked(app);
                        now_on = e.is_ok();
                    }
                }
                if (e.is_err()) live_writeln(app.con, "Audio Engine: FAILED to enable");
                else live_writeln(app.con, now_on ? StringRef("Audio Engine: ON") : StringRef("Audio Engine: OFF (AltSetting 0)"));
                break;
            }
            case '1':
            case 't':
            case 'T': {
                Error e;
                {
                    LockGuard<Mutex> lock(app.audio_mu);
                    e = set_playback_mode_locked(app, LiveAudioMode::ToneAndMeter);
                }
                live_println(app.con, e.is_ok() ? StringRef("Started Tone+Meter") : StringRef("Tone start FAILED"));
                break;
            }
            case '2':
            case 'm':
            case 'M': {
                Error e;
                {
                    LockGuard<Mutex> lock(app.audio_mu);
                    e = set_playback_mode_locked(app, LiveAudioMode::LoopbackMonitor);
                }
                live_println(app.con, e.is_ok() ? StringRef("Started RT Loopback") : StringRef("Loopback start FAILED"));
                break;
            }
            case 'f':
            case 'F': {
                u32 next_sr = 0u;
                {
                    LockGuard<Mutex> lock(app.audio_mu);
                    if (app.sample_rate_override == 0u) app.sample_rate_override = 48000u;
                    else if (app.sample_rate_override == 48000u) app.sample_rate_override = 96000u;
                    else app.sample_rate_override = 0u;
                    next_sr = app.sample_rate_override;
                    if (app.engine_on) {
                        const LiveAudioMode prev = app.active_mode;
                        disable_engine_locked(app);
                        if (enable_engine_locked(app).is_ok() && prev != LiveAudioMode::Stopped) {
                            keel::discard(set_playback_mode_locked(app, prev));
                        }
                    }
                }
                if (next_sr == 0u) live_writeln(app.con, "Sample rate: Auto");
                else live_println(app.con, "Sample rate override: {} Hz", next_sr);
                break;
            }
            case 'c':
            case 'C': {
                LiveChannelPolicy next_pol = LiveChannelPolicy::Auto;
                {
                    LockGuard<Mutex> lock(app.audio_mu);
                    if (app.channel_policy == LiveChannelPolicy::Auto) {
                        app.channel_policy = LiveChannelPolicy::Stereo2Ch;
                    } else if (app.channel_policy == LiveChannelPolicy::Stereo2Ch) {
                        app.channel_policy = LiveChannelPolicy::MultiAll;
                    } else {
                        app.channel_policy = LiveChannelPolicy::Auto;
                    }
                    next_pol = app.channel_policy;
                    if (app.engine_on) {
                        const LiveAudioMode prev = app.active_mode;
                        disable_engine_locked(app);
                        if (enable_engine_locked(app).is_ok() && prev != LiveAudioMode::Stopped) {
                            keel::discard(set_playback_mode_locked(app, prev));
                        }
                    }
                }
                live_println(app.con, "Output channel policy: {}", channel_policy_name(next_pol));
                break;
            }
            case 's':
            case 'S':
            case '0': {
                LockGuard<Mutex> lock(app.audio_mu);
                stop_playback_only_locked(app);
                live_writeln(app.con, "Playback stopped (Engine stays ON).");
                break;
            }
            case 'p':
            case 'P': {
                LockGuard<Mutex> lock(app.audio_mu);
                if (!app.active_stream.is_open()) {
                    live_println(app.con, "Stream: stopped  xHCI_IRQs={}  HTTP_reqs={}",
                                 sum_xhci_irqs(app), app.http_requests.load(MemoryOrder::Relaxed));
                } else {
                    const auto m = app.active_stream.metrics();
                    live_println(app.con,
                                 "Stream mode={} {}Hz frames={} cbs={} xHCI_IRQs={} xruns={}/{} rt_alloc={} http={}",
                                 to_underlying(app.active_mode), app.active_stream.sample_rate(),
                                 m.frames_processed, m.callback_count, sum_xhci_irqs(app),
                                 m.input_overflows, m.output_underflows, m.rt_alloc_violations,
                                 app.http_requests.load(MemoryOrder::Relaxed));
                }
                break;
            }
            case 'd':
            case 'D': {
                {
                    LockGuard<Mutex> ulock(app.usb_bus_mu);
                    print_usb_devices(app.con, xhci_slots.as_ref());
                }
                print_audio_devices(app.con, *app.audio_ctx);
                break;
            }
            case 'r':
            case 'R': {
                usize usb_add = 0u;
                usize usb_rem = 0u;
                UsbHotplugSummary ahp{};
                {
                    LockGuard<Mutex> ulock(app.usb_bus_mu);
                    for (usize i = 0u; i < kMaxLiveXhci; ++i) {
                        if (!xhci_slots[i].active) continue;
                        xhci_slots[i].bus.request_rescan();
                        const UsbHotplugSummary hp = xhci_slots[i].bus.poll_hotplug(phys_pages);
                        usb_add += hp.added;
                        usb_rem += hp.removed;
                    }
                    ahp = usb_audio_sync_buses(phys_pages, bus_list);
                }
                live_println(app.con, "Rescan: usb(+{}/-{}) audio(+{}/-{})",
                             usb_add, usb_rem, ahp.added, ahp.removed);
                break;
            }
            case 'q':
            case 'Q':
            case '\x1B':
                running = false;
                break;
            default:
                break;
            }

            keel::sleep_ms(25u);
        }

        {
            LockGuard<Mutex> lock(app.audio_mu);
            disable_engine_locked(app);
            app.audio_ctx = nullptr;
        }
    } else {
        live_writeln(app.con, "AudioContext::create(UsbAudio) FAILED.");
    }
    usb_audio_detach_bus();
#else
    live_writeln(app.con, "Built without keel::audiodevice.");
#endif

#if defined(KEEL_BARE_HAS_KEEL_FTP)
    ftp_srv.stop();
    ftp_vfs.reset();
#endif
#if defined(KEEL_BARE_HAS_KEEL_HTTP)
    http_srv.stop();
#endif
    if (net_started) {
        net.shutdown();
    }
    ecm_dev.shutdown();
    vnet_dev.shutdown();
    e1000_dev.shutdown();

    if (app.data_mounted) {
        keel::discard(kernel_vfs().sync_all());
        kernel_vfs().clear_mounts();
    }
    nvme_dev.shutdown();
    vblk_dev.shutdown();

    for (usize i = 0u; i < kMaxLiveXhci; ++i) {
        xhci_slots[i].kbd.shutdown();
        xhci_slots[i].bus.shutdown();
        xhci_slots[i].xhci.shutdown();
    }
    pci.reset();
    if (ecam_virt && ecam_bytes > 0u) {
        mmu_unmap_mmio(ecam_virt, ecam_bytes);
    }

    live_writeln(app.con, "System halted - safe to power off.");
    if (con.is_initialized()) {
        con.flush();
        con.shutdown();
    }
    if (fb_mapped && fb_mapped_bytes > 0u) {
        mmu_unmap_wc(fb_mapped, fb_mapped_bytes);
    }
    g_live_state = nullptr;
    halt_forever();
}
