#include "keel/atomic.h"
#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/fb_console.h"
#include "keel/bare/fb_console_font.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/bare/ps2_kbd.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_audio.h"
#include "keel/bare/usb_hid.h"
#include "keel/bare/xhci.h"
#include "keel/format.h"
#include "keel/memory.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/time.h"

#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
#include "keel/audiodevice.h"
#endif

namespace keel::bare {
#if defined(__aarch64__)
const FdtSummary& aarch64_fdt_summary() noexcept;
#elif defined(__x86_64__)
const AcpiInfo& x86_64_acpi_info() noexcept;
#endif
} // namespace keel::bare

namespace {

using namespace keel;
using namespace keel::bare;

constexpr u32 kMaxMeterChannels = 8u;
constexpr usize kMaxLiveXhci = 4u;

enum class LiveAudioMode : u8 {
    Stopped = 0,
    ToneAndMeter = 1,
    LoopbackMonitor = 2,
};

struct LiveAppState {
    FramebufferConsole* con = nullptr;
    Atomic<u32> hotplug_added{0u};
    Atomic<u32> hotplug_removed{0u};
    Atomic<bool> hotplug_dirty{false};
    FixedString<32> last_hotplug_id{};
    bool last_hotplug_added = false;
    IrqSpinLock hotplug_lock{};

    Atomic<u32> peak_bits[kMaxMeterChannels]{};
    f32 phase_l = 0.0f;
    f32 phase_r = 0.0f;
    u32 sample_rate_override = 0u; // 0 = auto (preferred), 48000, 96000
};

struct LiveXhciSlot {
    bool active = false;
    u16 vendor_id = 0u;
    u16 device_id = 0u;
    XhciController xhci{};
    UsbBus bus{};
    UsbHidKeyboard kbd{};
};

constinit LiveAppState* g_live_state = nullptr;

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

[[nodiscard]] f32 fast_sine_norm(f32 phase01) noexcept {
    // Bhaskara-free parabolic sine approximation on normalized phase [0, 1).
    const f32 x = (phase01 < 0.5f) ? (phase01 * 4.0f - 1.0f) : (3.0f - phase01 * 4.0f);
    const f32 abs_x = (x < 0.0f) ? -x : x;
    return x * (2.0f - abs_x);
}

void update_peak_atomic(Atomic<u32>& slot, f32 sample) noexcept {
    const f32 abs_s = (sample < 0.0f) ? -sample : sample;
    u32 bits = 0u;
    mem_copy(&bits, &abs_s, sizeof(bits));
    u32 cur = slot.load(MemoryOrder::Relaxed);
    if (bits > cur) {
        slot.store(bits, MemoryOrder::Relaxed);
    }
}

[[nodiscard]] f32 read_and_reset_peak(Atomic<u32>& slot) noexcept {
    const u32 bits = slot.exchange(0u, MemoryOrder::Relaxed);
    f32 val = 0.0f;
    mem_copy(&val, &bits, sizeof(val));
    return val;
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

void print_help(FramebufferConsole* con) noexcept {
    live_writeln(con, "");
    live_writeln(con, "Commands: [1/t] -18dBFS Tone+Meters  [2/m] RT Loopback  [s/0] Stop");
    live_writeln(con, "          [f] Rate(Auto/48/96k) [p] Telemetry [d] Devices [r] Rescan [q/Esc] Quit");
}
#endif

} // namespace

extern "C" keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                                      const keel::bare::FramebufferInfo* fb) noexcept {
    LiveAppState app{};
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
    live_writeln(app.con, "\x1b[38;2;136;192;208m  keel::bare Live Console  (M7.2 Real Hardware Ready)   \x1b[0m");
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
#if defined(__aarch64__)
    const FdtSummary& fdt = aarch64_fdt_summary();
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

    // Initialize ALL discovered PCIe xHCI controllers (critical on laptops with both USB4/TB
    // SuperSpeed-only 00:0d.0 and PCH USB2/USB3 00:14.0).
    const u32 rt_cpu = (online_cpu_count() > 1u) ? (online_cpu_count() - 1u) : 0u;
    StaticArray<LiveXhciSlot, kMaxLiveXhci> xhci_slots{};
    StaticArray<UsbBus*, kMaxLiveXhci> active_buses{};
    usize active_bus_count = 0u;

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
            if (slot.xhci.is_irq_enabled()) {
                live_println(app.con, "  RT IRQ vector={} pinned_cpu={}", slot.xhci.irq_vector(), rt_cpu);
            }
            keel::discard(slot.bus.enumerate(phys_pages, slot.xhci));
            if (const UsbDeviceRecord* kd = slot.bus.find_by_interface_class(0x03u, 0x01u, 0x01u)) {
                if (slot.kbd.init(phys_pages, slot.xhci, *kd).is_ok()) {
                    slot.kbd.attach_console(app.con);
                    live_println(app.con, "  USB HID Keyboard attached on xHCI #{}", idx);
                }
            }
        }
    }
    if (active_bus_count == 0u) {
        live_writeln(app.con, "xHCI controller: NOT FOUND");
    } else {
        print_usb_devices(app.con, xhci_slots.as_ref());
    }

    auto sum_xhci_irqs = [&]() noexcept -> u64 {
        u64 total = 0u;
        for (usize i = 0u; i < kMaxLiveXhci; ++i) {
            if (xhci_slots[i].active) total += xhci_slots[i].xhci.irq_count();
        }
        return total;
    };

#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
    const ArrayRef<UsbBus*> bus_list(active_buses.data(), active_bus_count);
    keel::discard(usb_audio_attach_buses(phys_pages, bus_list));
    auto ctx_r = audiodevice::AudioContext::create(audiodevice::Backend::UsbAudio, default_allocator());
    if (ctx_r.is_ok()) {
        audiodevice::AudioContext& ctx = ctx_r.value();
        keel::discard(ctx.set_device_change_callback([](audiodevice::DeviceEvent ev, StringRef dev_id) noexcept {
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

        print_audio_devices(app.con, ctx);
        print_help(app.con);

        audiodevice::AudioStream active_stream;
        LiveAudioMode active_mode = LiveAudioMode::Stopped;

        auto stop_active = [&]() noexcept {
            if (active_stream.is_open()) {
                keel::discard(active_stream.stop());
                active_stream.close();
                live_writeln(app.con, "Audio stream stopped.");
            }
            active_mode = LiveAudioMode::Stopped;
        };

        auto start_mode = [&](LiveAudioMode mode) noexcept {
            stop_active();
            auto devs_r = ctx.enumerate_devices(default_allocator());
            if (devs_r.is_err() || devs_r.value().empty()) {
                live_writeln(app.con, "No USB audio card connected.");
                return;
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
                cfg.output.channels = (dev.output_channels <= kMaxMeterChannels)
                                          ? dev.output_channels
                                          : kMaxMeterChannels;
            }
            if (dev.input_channels > 0u) {
                cfg.input.device_id = dev.id.as_ref();
                cfg.input.channels = (dev.input_channels <= kMaxMeterChannels)
                                         ? dev.input_channels
                                         : kMaxMeterChannels;
            }
            if (mode == LiveAudioMode::LoopbackMonitor && (cfg.input.channels == 0u || cfg.output.channels == 0u)) {
                live_writeln(app.con, "Loopback requires a duplex USB audio device.");
                return;
            }

            app.phase_l = 0.0f;
            app.phase_r = 0.0f;
            const u32 sr = cfg.sample_rate;
            auto sr_r = ctx.open_stream(
                cfg,
                [mode, sr](audiodevice::ProcessContext& pctx) noexcept {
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

                    if (mode == LiveAudioMode::ToneAndMeter) {
                        const f32 step_l = 440.0f / as<f32>(sr);
                        const f32 step_r = 554.37f / as<f32>(sr);
                        constexpr f32 kGain = 0.12589f; // -18 dBFS
                        for (u32 f = 0u; f < pctx.frame_count; ++f) {
                            const f32 sl = kGain * fast_sine_norm(g_live_state->phase_l);
                            const f32 sr_v = kGain * fast_sine_norm(g_live_state->phase_r);
                            // Mirror stereo tone across all output pairs (e.g. MOTU M4 Main 1-2 + Line 3-4).
                            for (u32 c = 0u; c < pctx.output_channels; ++c) {
                                pctx.out_channel<f32>(c)[f] = ((c & 1u) == 0u) ? sl : sr_v;
                            }
                            g_live_state->phase_l += step_l;
                            g_live_state->phase_r += step_r;
                            if (g_live_state->phase_l >= 1.0f) g_live_state->phase_l -= 1.0f;
                            if (g_live_state->phase_r >= 1.0f) g_live_state->phase_r -= 1.0f;
                        }
                    } else if (mode == LiveAudioMode::LoopbackMonitor) {
                        for (u32 c = 0u; c < pctx.output_channels; ++c) {
                            auto ob = pctx.out_channel<f32>(c);
                            if (pctx.input_channels > 0u) {
                                auto ib = pctx.in_channel<f32>(c % pctx.input_channels);
                                for (u32 f = 0u; f < pctx.frame_count; ++f) {
                                    ob[f] = ib[f];
                                }
                            } else {
                                for (u32 f = 0u; f < pctx.frame_count; ++f) {
                                    ob[f] = 0.0f;
                                }
                            }
                        }
                    }
                    return audiodevice::CallbackResult::Continue;
                },
                default_allocator());

            if (sr_r.is_err()) {
                live_println(app.con, "open_stream FAILED @ {}Hz: code={}",
                             cfg.sample_rate, to_underlying(sr_r.error().code));
                return;
            }
            active_stream = keel::move(sr_r.value());
            if (active_stream.start().is_err()) {
                live_writeln(app.con, "start_stream FAILED");
                active_stream.close();
                return;
            }
            active_mode = mode;
            live_println(app.con, "Started {} @ {}Hz IN={} OUT={}",
                         (mode == LiveAudioMode::ToneAndMeter) ? StringRef("Tone+Meter") : StringRef("RT Loopback"),
                         cfg.sample_rate, cfg.input.channels, cfg.output.channels);
        };

        auto print_telemetry = [&]() noexcept {
            if (!active_stream.is_open()) {
                live_println(app.con, "Stream: stopped  xHCI_IRQs={}", sum_xhci_irqs());
                return;
            }
            const auto m = active_stream.metrics();
            live_println(app.con,
                         "Stream mode={} {}Hz frames={} cbs={} xHCI_IRQs={} xrun_in={} xrun_out={} rt_alloc={}",
                         to_underlying(active_mode), active_stream.sample_rate(),
                         m.frames_processed, m.callback_count, sum_xhci_irqs(),
                         m.input_overflows, m.output_underflows, m.rt_alloc_violations);
            if (active_stream.input_channels() > 0u) {
                FixedString<160> line{};
                line.assign("Peaks:");
                const u32 nch = (active_stream.input_channels() < kMaxMeterChannels)
                                    ? active_stream.input_channels()
                                    : kMaxMeterChannels;
                for (u32 c = 0u; c < nch; ++c) {
                    const f32 p = read_and_reset_peak(app.peak_bits[c]);
                    const u32 pct = (p >= 1.0f) ? 100u : as<u32>(p * 100.0f);
                    format_into(line, " IN{}={}%", c + 1u, pct);
                }
                live_writeln(app.con, line.as_ref());
            }
        };

        bool running = true;
        u64 last_hotplug_ns = keel::bare::monotonic_ns();
        while (running) {
            bool any_bus_change = false;
            const u64 now = keel::bare::monotonic_ns();
            const bool do_hotplug = (now - last_hotplug_ns >= 200000000ULL);
            if (do_hotplug) {
                last_hotplug_ns = now;
            }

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

            // Auto-close active stream immediately if its USB audio card was unplugged mid-stream.
            if (active_mode != LiveAudioMode::Stopped && !active_stream.is_running()) {
                live_writeln(app.con, "[HOTPLUG] Active audio device disconnected - closing stream.");
                stop_active();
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
            case '1':
            case 't':
            case 'T':
                start_mode(LiveAudioMode::ToneAndMeter);
                break;
            case '2':
            case 'm':
            case 'M':
                start_mode(LiveAudioMode::LoopbackMonitor);
                break;
            case 'f':
            case 'F': {
                if (app.sample_rate_override == 0u) {
                    app.sample_rate_override = 48000u;
                } else if (app.sample_rate_override == 48000u) {
                    app.sample_rate_override = 96000u;
                } else {
                    app.sample_rate_override = 0u;
                }
                if (app.sample_rate_override == 0u) {
                    live_writeln(app.con, "Sample rate: Auto (device preferred)");
                } else {
                    live_println(app.con, "Sample rate override: {} Hz", app.sample_rate_override);
                }
                if (active_mode != LiveAudioMode::Stopped) {
                    start_mode(active_mode);
                }
                break;
            }
            case 's':
            case 'S':
            case '0':
                stop_active();
                break;
            case 'p':
            case 'P':
                print_telemetry();
                break;
            case 'd':
            case 'D':
                print_usb_devices(app.con, xhci_slots.as_ref());
                print_audio_devices(app.con, ctx);
                break;
            case 'r':
            case 'R': {
                usize usb_add = 0u;
                usize usb_rem = 0u;
                for (usize i = 0u; i < kMaxLiveXhci; ++i) {
                    if (!xhci_slots[i].active) continue;
                    xhci_slots[i].bus.request_rescan();
                    const UsbHotplugSummary hp = xhci_slots[i].bus.poll_hotplug(phys_pages);
                    usb_add += hp.added;
                    usb_rem += hp.removed;
                }
                const UsbHotplugSummary ahp = usb_audio_sync_buses(phys_pages, bus_list);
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

            keel::sleep_ms(10u);
        }

        stop_active();
    } else {
        live_writeln(app.con, "AudioContext::create(UsbAudio) FAILED.");
    }
    usb_audio_detach_bus();
#else
    live_writeln(app.con, "Built without keel::audiodevice.");
#endif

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
