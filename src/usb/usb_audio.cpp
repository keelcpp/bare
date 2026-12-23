#include "keel/bare/usb_audio.h"
#include "keel/bare/arch.h"
#include "keel/bare/irq.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/xhci.h"
#include "keel/memory.h"
#include "keel/number.h"
#include "keel/sync.h"

namespace keel::bare {

usize usb_audio_compute_target_in_flight(u32 packets_per_sec, bool is_virtualized) noexcept {
    if (packets_per_sec == 0u) return 8u;
    const u32 target_ms = is_virtualized ? 32u : ((packets_per_sec >= 2000u) ? 4u : 8u);
    u32 slots = (packets_per_sec * target_ms + 999u) / 1000u;
    if (slots < 8u) slots = 8u;
    if (slots > 32u) slots = 32u;
    return as<usize>(slots);
}

UsbAudioIsochScheduleDecision usb_audio_schedule_isoch_frame(
    bool use_explicit_frame_id,
    bool is_input,
    UsbSpeed speed,
    u8 ep_binterval,
    u16 cur_mfindex_14bit,
    usize current_in_flight,
    bool& io_seeded,
    u16& io_next_frame_id) noexcept {
    if (!use_explicit_frame_id || is_input || speed != UsbSpeed::Full || ep_binterval > 1u) {
        return UsbAudioIsochScheduleDecision{true, 0u};
    }
    const u16 cur_fid = as<u16>((cur_mfindex_14bit >> 3) & 0x07FFu);
    const u16 ahead = as<u16>((io_next_frame_id - cur_fid) & 0x07FFu);
    if (!io_seeded || current_in_flight == 0u || ahead > 512u) {
        io_next_frame_id = as<u16>((cur_fid + 4u) & 0x07FFu);
        io_seeded = true;
    }
    const u16 fid = io_next_frame_id;
    io_next_frame_id = as<u16>((fid + 1u) & 0x07FFu);
    if (fid >= 16u && fid <= 2000u) {
        return UsbAudioIsochScheduleDecision{false, fid};
    }
    return UsbAudioIsochScheduleDecision{true, 0u};
}

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u32 kStdFallbackRates[] = {44100u, 48000u, 88200u, 96000u, 176400u, 192000u};

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u32>(p[0]) | (as<u32>(p[1]) << 8));
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
}

void write_le24(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
}

void write_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

[[nodiscard]] u32 next_pow2_clamped(u32 v, u32 min_v, u32 max_v) noexcept {
    u32 p = min_v;
    while (p < v && p < max_v) {
        p <<= 1;
    }
    return (p > max_v) ? max_v : p;
}

[[nodiscard]] const UsbAudioAltFormat* select_best_alt_format(const UsbAudioTopology& topo,
                                                              bool is_input,
                                                              u32 min_channels,
                                                              u32 sample_rate,
                                                              bool prefer_hi_res) noexcept {
    const UsbAudioAltFormat* best = nullptr;
    i32 best_score = -1;
    for (usize i = 0u; i < topo.format_count; ++i) {
        const UsbAudioAltFormat& f = topo.formats[i];
        if (f.is_input != is_input) continue;
        if (as<u32>(f.channels) < min_channels) continue;
        if (f.data_ep_addr == 0u || f.data_ep_mps == 0u) continue;

        i32 score = 0;
        if (f.supports_rate(sample_rate)) {
            score += 1000;
        } else if (topo.version == UsbAudioVersion::Uac2) {
            // UAC 2.0 clock sources may accept dynamic rates not listed in pre-RANGE descriptors.
            score += 500;
        }
        // Prefer closest channel count that covers `min_channels`.
        const u32 extra_ch = as<u32>(f.channels) - min_channels;
        score += (extra_ch < 64u) ? as<i32>(64u - extra_ch) : 0;
        if (prefer_hi_res) {
            score += as<i32>(f.bit_resolution);
        } else if (f.bit_resolution >= 16u && f.bit_resolution <= 24u) {
            score += 24;
        }
        if (score > best_score) {
            best_score = score;
            best = &f;
        }
    }
    return best;
}

struct UsbAudioRegistryState {
    Mutex mu;
    bool bus_attached = false;
    Array<UniquePtr<UsbAudioDevice>> devices{};
    Array<UniquePtr<UsbAudioDevice>> retired_devices{};
};

constinit IrqSpinLock g_reg_init_lock{};
constinit UsbAudioRegistryState* g_registry = nullptr;
alignas(UsbAudioRegistryState) u8 g_registry_storage[sizeof(UsbAudioRegistryState)]{};
constinit UsbAudioHotplugListener g_hotplug_listener = nullptr;

[[nodiscard]] UsbAudioRegistryState& ensure_registry() noexcept {
    IrqSpinLockGuard guard(g_reg_init_lock);
    if (!g_registry) {
        g_registry = ::new (static_cast<void*>(g_registry_storage)) UsbAudioRegistryState{};
    }
    return *g_registry;
}

void copy_device_record_metadata(UsbDeviceRecord& dst, const UsbDeviceRecord& src) noexcept {
    dst.slot_id = src.slot_id;
    dst.parent_slot_id = src.parent_slot_id;
    dst.root_port = src.root_port;
    dst.hub_port = src.hub_port;
    dst.tier = src.tier;
    dst.tt_hub_slot = src.tt_hub_slot;
    dst.tt_port = src.tt_port;
    dst.route_string = src.route_string;
    dst.speed = src.speed;
    dst.dev_desc = src.dev_desc;
    dst.manufacturer = src.manufacturer;
    dst.product = src.product;
    dst.serial = src.serial;
    dst.active_config = src.active_config;
    dst.raw_config_bytes.clear();
}

} // namespace

UsbAudioDevice::~UsbAudioDevice() noexcept {
    shutdown();
}

Error UsbAudioDevice::uac_control_xfer(const UsbSetupPacket& setup,
                                       MutByteRef data_in,
                                       ByteRef data_out,
                                       u32 timeout_ms) noexcept {
    if (!m_bus || !m_bus->controller()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto r = m_bus->controller()->control_transfer(m_slot_id, setup, data_in, data_out, timeout_ms);
    if (m_quirks.ctl_msg_delay_us > 0u) {
        sleep_us(m_quirks.ctl_msg_delay_us);
    }
    if (r.is_err()) {
        return r.error();
    }
    return Error::ok();
}

Error UsbAudioDevice::query_uac2_clock_ranges() noexcept {
    if (!m_topo || m_topo->version != UsbAudioVersion::Uac2 || !m_bus || !m_bus->controller()) {
        return Error::ok();
    }
    for (usize ci = 0u; ci < m_topo->clock_count; ++ci) {
        UsbAudioClockSource& clk = m_topo->clocks[ci];
        if (clk.id == 0u) continue;

        u8 buf[128]{};
        const UsbSetupPacket get_range{
            0xA1u, // Class | Interface | IN
            0x02u, // UAC2 RANGE
            0x0100u, // CS_SAM_FREQ_CONTROL (1) << 8
            as<u16>((as<u32>(clk.id) << 8) | as<u32>(m_topo->control_iface)),
            as<u16>(sizeof(buf)),
        };
        auto r = m_bus->controller()->control_transfer(
            m_slot_id, get_range, MutByteRef(buf, sizeof(buf)), {}, 500u
        );
        if (m_quirks.ctl_msg_delay_us > 0u) {
            sleep_us(m_quirks.ctl_msg_delay_us);
        }
        if (r.is_ok() && r.value() >= 14u) {
            const u16 num_sub = read_le16(buf);
            usize off = 2u;
            for (u16 s = 0u; s < num_sub && off + 12u <= r.value(); ++s) {
                const u32 fmin = read_le32(buf + off);
                const u32 fmax = read_le32(buf + off + 4u);
                const u32 fres = read_le32(buf + off + 8u);
                off += 12u;
                if (fmin == 0u || fmax < fmin) continue;
                if (fmin == fmax || fres == 0u) {
                    clk.add_sample_rate(fmin);
                } else {
                    for (u32 std_r : kStdFallbackRates) {
                        if (std_r >= fmin && std_r <= fmax && ((std_r - fmin) % fres) == 0u) {
                            clk.add_sample_rate(std_r);
                        }
                    }
                    clk.add_sample_rate(fmin);
                    clk.add_sample_rate(fmax);
                }
            }
        }
        if (clk.sample_rate_count == 0u) {
            for (u32 std_r : kStdFallbackRates) {
                clk.add_sample_rate(std_r);
            }
        }
    }

    // Propagate clock source rates down to associated AudioStreaming alt formats.
    for (usize fi = 0u; fi < m_topo->format_count; ++fi) {
        UsbAudioAltFormat& fmt = m_topo->formats[fi];
        const UsbAudioClockSource* clk = m_topo->find_clock(fmt.clock_id);
        if (!clk && m_topo->clock_count > 0u) {
            clk = &m_topo->clocks[0];
        }
        if (clk) {
            for (usize ri = 0u; ri < clk->sample_rate_count; ++ri) {
                fmt.add_sample_rate(clk->sample_rates[ri]);
            }
        }
    }
    return Error::ok();
}

Error UsbAudioDevice::unmute_feature_units() noexcept {
    if (!m_topo) return Error::ok();
    const bool is_uac2 = (m_topo->version == UsbAudioVersion::Uac2);
    for (usize i = 0u; i < m_topo->feature_unit_count; ++i) {
        const UsbAudioFeatureUnit& fu = m_topo->feature_units[i];
        if (!fu.master_mute_control || fu.id == 0u) continue;
        const u8 unmute = 0u;
        const UsbSetupPacket req{
            0x21u, // Class | Interface | OUT
            0x01u, // SET_CUR (same value 0x01 in UAC 1.0 and UAC 2.0)
            0x0100u, // FU_MUTE_CONTROL (1) << 8 | master channel (0)
            as<u16>((as<u32>(fu.id) << 8) | as<u32>(m_topo->control_iface)),
            1u,
        };
        keel::discard(is_uac2 ? uac_control_xfer(req, {}, ByteRef(&unmute, 1u), 300u)
                              : uac_control_xfer(req, {}, ByteRef(&unmute, 1u), 300u));
    }
    return Error::ok();
}

Error UsbAudioDevice::init(PageBitmapAllocator& pages,
                           UsbBus& bus,
                           const UsbDeviceRecord& dev) noexcept {
    shutdown();
    if (!bus.controller()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    m_pages = &pages;
    m_bus = &bus;
    copy_device_record_metadata(m_dev_record, dev);
    m_dev = &m_dev_record;
    m_slot_id = dev.slot_id;
    m_speed = dev.speed;
    m_disconnected.store(false, MemoryOrder::Release);
    m_quirks = UsbAudioQuirkFlags{};
    m_profile = find_usb_audio_card_profile(dev);

    if (m_profile && m_profile->configure_quirks) {
        m_profile->configure_quirks(dev, m_quirks);
    }
    if (m_profile && m_profile->on_boot_init) {
        const Error berr = m_profile->on_boot_init(*bus.controller(), dev, m_quirks);
        if (berr.is_err()) {
            shutdown();
            return berr;
        }
    }

    auto topo_r = parse_usb_audio_topology(dev);
    if (topo_r.is_err()) {
        shutdown();
        return topo_r.error();
    }

    m_topo = make_unique<UsbAudioTopology>(topo_r.value());
    if (!m_topo) {
        shutdown();
        return Error{ErrorCode::Overflow, 0};
    }

    // Build stable device identifier ("usb:slot<N>" on bus 0, "usb:b<B>:slot<N>" on secondary buses).
    {
        char num_buf[16]{};
        if (bus.bus_id() == 0u) {
            m_device_id.assign("usb:slot");
        } else {
            const usize bn = format_u64(as<u64>(bus.bus_id()), num_buf, sizeof(num_buf));
            m_device_id.assign("usb:b");
            m_device_id.append(StringRef(num_buf, bn));
            m_device_id.append(":slot");
        }
        const usize n = format_u64(as<u64>(m_slot_id), num_buf, sizeof(num_buf));
        m_device_id.append(StringRef(num_buf, n));
    }
    {
        if (!dev.product.empty()) {
            if (!dev.manufacturer.empty()) {
                m_display_name.assign(dev.manufacturer.as_ref());
                m_display_name.append(" ");
                m_display_name.append(dev.product.as_ref());
            } else {
                m_display_name.assign(dev.product.as_ref());
            }
        } else if (m_profile && !m_profile->profile_name.empty()) {
            m_display_name.assign(m_profile->profile_name);
        } else {
            m_display_name.assign("USB Audio Device");
        }
    }

    // Reset all AudioStreaming interfaces to zero-bandwidth AltSetting 0.
    for (usize i = 0u; i < m_topo->streaming_iface_count; ++i) {
        keel::discard(bus.set_interface(m_slot_id, m_topo->streaming_ifaces[i], 0u));
    }

    keel::discard(query_uac2_clock_ranges());
    keel::discard(unmute_feature_units());

    m_initialized = true;
    return Error::ok();
}

void UsbAudioDevice::shutdown() noexcept {
    close_stream();
    m_topo.reset();
    m_profile = nullptr;
    m_quirks = UsbAudioQuirkFlags{};
    m_device_id.clear();
    m_display_name.clear();
    m_dev = nullptr;
    m_dev_record = UsbDeviceRecord{};
    m_bus = nullptr;
    m_pages = nullptr;
    m_slot_id = 0u;
    m_speed = UsbSpeed::Unknown;
    m_disconnected.store(false, MemoryOrder::Release);
    m_initialized = false;
}

u32 UsbAudioDevice::max_input_channels() const noexcept {
    return m_topo ? m_topo->max_channels(true) : 0u;
}

u32 UsbAudioDevice::max_output_channels() const noexcept {
    return m_topo ? m_topo->max_channels(false) : 0u;
}

StringRef UsbAudioDevice::channel_name(bool is_input, u32 ch_index, u32 total_channels) const noexcept {
    if (m_profile && m_profile->channel_name && m_dev) {
        const StringRef custom = m_profile->channel_name(*m_dev, is_input, ch_index, total_channels);
        if (!custom.empty()) return custom;
    }
    return {};
}

usize UsbAudioDevice::collect_sample_rates(MutArrayRef<u32> out_rates) const noexcept {
    if (!m_topo || out_rates.empty()) return 0u;
    usize count = 0u;
    auto push_unique = [&](u32 rate) noexcept {
        if (rate == 0u) return;
        for (usize i = 0u; i < count; ++i) {
            if (out_rates[i] == rate) return;
        }
        if (count < out_rates.size()) {
            out_rates[count++] = rate;
        }
    };
    for (usize i = 0u; i < m_topo->format_count; ++i) {
        const UsbAudioAltFormat& f = m_topo->formats[i];
        for (usize r = 0u; r < f.sample_rate_count; ++r) {
            push_unique(f.sample_rates[r]);
        }
        if (f.sample_rate_min > 0u && f.sample_rate_max >= f.sample_rate_min) {
            for (u32 std_r : kStdFallbackRates) {
                if (std_r >= f.sample_rate_min && std_r <= f.sample_rate_max) {
                    push_unique(std_r);
                }
            }
        }
    }
    if (count == 0u) {
        for (u32 std_r : kStdFallbackRates) {
            push_unique(std_r);
        }
    }
    return count;
}

Error UsbAudioDevice::set_sample_rate(u32 sample_rate,
                                      const UsbAudioAltFormat* out_fmt,
                                      const UsbAudioAltFormat* in_fmt) noexcept {
    if (!m_topo || !m_bus || !m_bus->controller()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    if (m_profile && m_profile->on_sample_rate_change && m_dev) {
        const Error herr = m_profile->on_sample_rate_change(
            *m_bus->controller(), *m_dev, m_quirks, sample_rate
        );
        if (herr.is_err()) return herr;
    }

    if (m_topo->version == UsbAudioVersion::Uac2) {
        u8 clock_ids[2] = {
            out_fmt ? out_fmt->clock_id : u8{0u},
            in_fmt ? in_fmt->clock_id : u8{0u},
        };
        if (clock_ids[0] == 0u && clock_ids[1] == 0u && m_topo->clock_count > 0u) {
            clock_ids[0] = m_topo->clocks[0].id;
        }
        u8 rate_buf[4]{};
        write_le32(rate_buf, sample_rate);
        for (usize ci = 0u; ci < 2u; ++ci) {
            const u8 cid = clock_ids[ci];
            if (cid == 0u) continue;
            if (ci == 1u && cid == clock_ids[0]) continue;
            const UsbSetupPacket set_cur{
                0x21u, // Class | Interface | OUT
                0x01u, // UAC2 CUR
                0x0100u, // CS_SAM_FREQ_CONTROL (1) << 8
                as<u16>((as<u32>(cid) << 8) | as<u32>(m_topo->control_iface)),
                4u,
            };
            const Error err = uac_control_xfer(set_cur, {}, ByteRef(rate_buf, 4u), 1000u);
            if (err.is_err()) {
                return err;
            }
            if (!m_quirks.skip_clock_valid_check) {
                const u64 deadline_ns = monotonic_ns() + as<u64>(m_quirks.clock_valid_timeout_ms) * 1000000ULL;
                for (;;) {
                    u8 valid = 0u;
                    const UsbSetupPacket get_valid{
                        0xA1u, // Class | Interface | IN
                        0x01u, // UAC2 CUR
                        0x0200u, // CS_CLOCK_VALID_CONTROL (2) << 8
                        as<u16>((as<u32>(cid) << 8) | as<u32>(m_topo->control_iface)),
                        1u,
                    };
                    const Error verr = uac_control_xfer(get_valid, MutByteRef(&valid, 1u), {}, 500u);
                    if (verr.is_err() || valid != 0u) {
                        break;
                    }
                    if (monotonic_ns() >= deadline_ns) {
                        break;
                    }
                    sleep_us(10000u);
                }
            }
        }
    } else {
        // UAC 1.0: endpoint SAMPLING_FREQ_CONTROL (3-byte LE).
        const UsbAudioAltFormat* list[2] = {out_fmt, in_fmt};
        u8 freq_buf[3]{};
        write_le24(freq_buf, sample_rate);
        for (usize i = 0u; i < 2u; ++i) {
            if (!list[i] || !list[i]->ep_supports_pitch_or_freq_ctrl) continue;
            const UsbSetupPacket set_ep{
                0x22u, // Class | Endpoint | OUT
                0x01u, // SET_CUR
                0x0100u, // SAMPLING_FREQ_CONTROL (1) << 8
                as<u16>(list[i]->data_ep_addr),
                3u,
            };
            keel::discard(uac_control_xfer(set_ep, {}, ByteRef(freq_buf, 3u), 500u));
        }
    }

    if (m_quirks.rate_settle_ms > 0u) {
        sleep_us(m_quirks.rate_settle_ms * 1000u);
    }
    return Error::ok();
}

Error UsbAudioDevice::alloc_isoch_pipe(IsochPipe& pipe,
                                       const UsbAudioAltFormat& fmt,
                                       u32 sample_rate) noexcept {
    if (!m_pages || !m_topo) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 pps = usb_audio_packets_per_sec(m_speed, fmt.data_ep_interval, m_topo->version);
    const u32 frame_bytes = as<u32>(fmt.channels) * as<u32>(fmt.subslot_bytes);
    if (frame_bytes == 0u || pps == 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u32 max_esit = fmt.max_esit_payload();
    u32 max_frames = (max_esit > 0u) ? (max_esit / frame_bytes) : ((sample_rate + pps - 1u) / pps + 2u);
    if (max_frames == 0u) max_frames = 1u;

    const u32 max_bytes = max_frames * frame_bytes;
    const u32 min_stride = (max_esit > max_bytes) ? max_esit : max_bytes;
    const u32 stride = next_pow2_clamped(min_stride, 256u, 4096u);
    const usize total_bytes = kIsochRingSlots * as<usize>(stride);
    const usize pages_needed = (total_bytes + kPageSize - 1u) / kPageSize;
    auto dma_r = DmaBuffer::alloc(*m_pages, pages_needed);
    if (dma_r.is_err()) {
        return dma_r.error();
    }

    pipe.active = true;
    pipe.is_input = fmt.is_input;
    pipe.fmt = fmt;
    pipe.dma = keel::move(dma_r.value());
    pipe.slot_stride_bytes = stride;
    pipe.max_frames_per_pkt = (max_bytes <= stride) ? max_frames : (stride / frame_bytes);
    pipe.rx_req_bytes = (max_esit > 0u && max_esit <= stride)
                            ? max_esit
                            : (pipe.max_frames_per_pkt * frame_bytes);
    pipe.head = 0u;
    pipe.tail = 0u;
    pipe.in_flight = 0u;
    const bool virt_xhci = (m_bus != nullptr && m_bus->controller() != nullptr &&
                            m_bus->controller()->is_virtualized());
    pipe.target_in_flight = usb_audio_compute_target_in_flight(pps, virt_xhci);
    pipe.next_frame_id = 0u;
    pipe.frame_id_seeded = false;
    pipe.slots = StaticArray<InFlightSlot, kIsochRingSlots>{};
    pipe.packetizer.configure(sample_rate, pps, pipe.max_frames_per_pkt);
    return Error::ok();
}

Error UsbAudioDevice::open_stream(const UsbAudioStreamConfig& cfg) noexcept {
    if (!m_initialized || !m_topo || !m_bus || !m_bus->controller() || !m_pages) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (cfg.input_channels == 0u && cfg.output_channels == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> guard(m_lifecycle_mu);
    if (m_stream_open || m_streaming) {
        return Error{ErrorCode::AlreadyExists, 0};
    }

    const UsbAudioAltFormat* out_fmt = nullptr;
    const UsbAudioAltFormat* in_fmt = nullptr;

    if (cfg.output_channels > 0u) {
        const u32 need_out = cfg.output_first_channel + cfg.output_channels;
        out_fmt = select_best_alt_format(*m_topo, false, need_out, cfg.sample_rate, cfg.prefer_high_precision);
        if (!out_fmt) {
            return Error{ErrorCode::NotSupported, 0};
        }
    }
    if (cfg.input_channels > 0u) {
        const u32 need_in = cfg.input_first_channel + cfg.input_channels;
        in_fmt = select_best_alt_format(*m_topo, true, need_in, cfg.sample_rate, cfg.prefer_high_precision);
        if (!in_fmt) {
            return Error{ErrorCode::NotSupported, 0};
        }
    }

    bool hidden_capture = false;
    if (out_fmt && !in_fmt &&
        (out_fmt->sync_mode == UsbAudioSyncMode::AsyncImplicitFb ||
         m_quirks.keep_capture_alive_for_playback)) {
        // Match the implicit feedback IN endpoint (or any compatible capture alt format).
        if (out_fmt->fb_ep_addr != 0u) {
            for (usize i = 0u; i < m_topo->format_count; ++i) {
                if (m_topo->formats[i].is_input &&
                    m_topo->formats[i].data_ep_addr == out_fmt->fb_ep_addr) {
                    in_fmt = &m_topo->formats[i];
                    hidden_capture = true;
                    break;
                }
            }
        }
        if (!in_fmt) {
            in_fmt = select_best_alt_format(*m_topo, true, 1u, cfg.sample_rate, cfg.prefer_high_precision);
            if (in_fmt) hidden_capture = true;
        }
    }

    m_active_rate = cfg.sample_rate;
    const bool is_uac2 = (m_topo->version == UsbAudioVersion::Uac2);
    if (is_uac2) {
        const Error rate_err = set_sample_rate(cfg.sample_rate, out_fmt, in_fmt);
        if (rate_err.is_err()) {
            return rate_err;
        }
    }

    StaticArray<XhciEndpointConfig, 3> ep_cfgs{};
    usize ep_count = 0u;

    if (out_fmt) {
        const Error aerr = alloc_isoch_pipe(m_out_pipe, *out_fmt, cfg.sample_rate);
        if (aerr.is_err()) {
            release_stream_resources();
            return aerr;
        }
        m_out_pipe.user_first_channel = cfg.output_first_channel;
        ep_cfgs[ep_count++] = XhciEndpointConfig{
            out_fmt->data_ep_addr,
            UsbEndpointType::Isochronous,
            out_fmt->data_ep_mps,
            out_fmt->data_ep_extra_tx,
            out_fmt->data_ep_max_burst,
            out_fmt->data_ep_interval,
            out_fmt->max_esit_payload(),
        };
    }

    if (in_fmt) {
        const Error aerr = alloc_isoch_pipe(m_in_pipe, *in_fmt, cfg.sample_rate);
        if (aerr.is_err()) {
            release_stream_resources();
            return aerr;
        }
        m_in_pipe.hidden_clock_driver = hidden_capture;
        m_in_pipe.user_first_channel = hidden_capture ? 0u : cfg.input_first_channel;
        ep_cfgs[ep_count++] = XhciEndpointConfig{
            in_fmt->data_ep_addr,
            UsbEndpointType::Isochronous,
            in_fmt->data_ep_mps,
            in_fmt->data_ep_extra_tx,
            in_fmt->data_ep_max_burst,
            in_fmt->data_ep_interval,
            in_fmt->max_esit_payload(),
        };
    }

    // Explicit async feedback endpoint (separate IN Isoch endpoint).
    if (out_fmt && out_fmt->sync_mode == UsbAudioSyncMode::AsyncExplicitFb &&
        out_fmt->fb_ep_addr != 0u && ep_count < 3u) {
        auto fb_dma = DmaBuffer::alloc(*m_pages, 1u);
        if (fb_dma.is_err()) {
            release_stream_resources();
            return fb_dma.error();
        }
        m_fb_pipe.active = true;
        m_fb_pipe.ep_addr = out_fmt->fb_ep_addr;
        m_fb_pipe.ep_interval = (out_fmt->fb_ep_interval == 0u) ? 1u : out_fmt->fb_ep_interval;
        m_fb_pipe.ep_mps = (out_fmt->fb_ep_mps == 0u) ? 4u : out_fmt->fb_ep_mps;
        m_fb_pipe.dma = keel::move(fb_dma.value());
        m_fb_pipe.slot_stride_bytes = 64u;
        m_fb_pipe.slots = StaticArray<InFlightSlot, kFbRingSlots>{};
        ep_cfgs[ep_count++] = XhciEndpointConfig{
            m_fb_pipe.ep_addr,
            UsbEndpointType::Isochronous,
            m_fb_pipe.ep_mps,
            0u,
            0u,
            m_fb_pipe.ep_interval,
            as<u32>(m_fb_pipe.ep_mps),
        };
    }

    XhciController& xhci = *m_bus->controller();
    const Error cfg_err = xhci.configure_endpoints(
        m_slot_id, ArrayRef<XhciEndpointConfig>(ep_cfgs.data(), ep_count)
    );
    if (cfg_err.is_err()) {
        release_stream_resources();
        return cfg_err;
    }

    if (out_fmt) {
        const Error ierr = m_bus->set_interface(m_slot_id, out_fmt->iface_num, out_fmt->alt_setting);
        if (ierr.is_err()) {
            release_stream_resources();
            return ierr;
        }
    }
    if (in_fmt) {
        const Error ierr = m_bus->set_interface(m_slot_id, in_fmt->iface_num, in_fmt->alt_setting);
        if (ierr.is_err()) {
            release_stream_resources();
            return ierr;
        }
    }
    if (!is_uac2) {
        const Error rate_err = set_sample_rate(cfg.sample_rate, out_fmt, in_fmt);
        if (rate_err.is_err()) {
            release_stream_resources();
            return rate_err;
        }
    }

    m_stream_open = true;
    return Error::ok();
}

bool UsbAudioDevice::submit_pipe_slot_raw(IsochPipe& pipe,
                                          usize slot_idx,
                                          u32 bytes,
                                          u32 frames) noexcept {
    if (!pipe.active || !m_bus || !m_bus->controller() || slot_idx >= kIsochRingSlots) {
        return false;
    }
    const u64 phys = pipe.dma.phys() + as<u64>(slot_idx) * as<u64>(pipe.slot_stride_bytes);
    XhciController& xhci = *m_bus->controller();
    const UsbAudioIsochScheduleDecision sched = usb_audio_schedule_isoch_frame(
        xhci.use_explicit_isoch_frame_id(),
        pipe.is_input,
        m_speed,
        pipe.fmt.data_ep_interval,
        xhci.current_frame_index(),
        pipe.in_flight,
        pipe.frame_id_seeded,
        pipe.next_frame_id);
    auto sr = xhci.submit_async_transfer(
        m_slot_id, pipe.fmt.data_ep_addr, phys, bytes, true, sched.sia, sched.frame_id
    );
    if (sr.is_err()) {
        return false;
    }
    pipe.slots[slot_idx] = InFlightSlot{sr.value(), bytes, frames, true};
    ++pipe.in_flight;
    return true;
}

void UsbAudioDevice::push_implicit_fb_frames(u32 frames) noexcept {
    if (frames == 0u || !m_out_pipe.active) return;
    if (frames > m_out_pipe.max_frames_per_pkt) {
        frames = m_out_pipe.max_frames_per_pkt;
    }
    if (m_implicit_count >= m_implicit_fb_fifo.size()) {
        m_implicit_head = (m_implicit_head + 1u) % m_implicit_fb_fifo.size();
        --m_implicit_count;
    }
    m_implicit_fb_fifo[m_implicit_tail] = frames;
    m_implicit_tail = (m_implicit_tail + 1u) % m_implicit_fb_fifo.size();
    ++m_implicit_count;
}

u32 UsbAudioDevice::pop_implicit_fb_frames(u32 fallback) noexcept {
    if (m_implicit_count == 0u) return fallback;
    const u32 frames = m_implicit_fb_fifo[m_implicit_head];
    m_implicit_head = (m_implicit_head + 1u) % m_implicit_fb_fifo.size();
    --m_implicit_count;
    return frames;
}

Error UsbAudioDevice::start_stream() noexcept {
    if (!m_stream_open || !m_bus || !m_bus->controller()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (m_streaming) return Error::ok();

    m_implicit_head = 0u;
    m_implicit_tail = 0u;
    m_implicit_count = 0u;

    if (m_profile && m_profile->on_stream_start && m_dev) {
        if (m_out_pipe.active) {
            const Error e = m_profile->on_stream_start(
                *m_bus->controller(), *m_dev, m_quirks, false, m_active_rate
            );
            if (e.is_err()) return e;
        }
        if (m_in_pipe.active) {
            const Error e = m_profile->on_stream_start(
                *m_bus->controller(), *m_dev, m_quirks, true, m_active_rate
            );
            if (e.is_err()) return e;
        }
    }

    // Pre-arm capture IN slots first so implicit feedback starts flowing immediately.
    if (m_in_pipe.active) {
        m_in_pipe.packetizer.reset_phase();
        m_in_pipe.head = 0u;
        m_in_pipe.tail = 0u;
        m_in_pipe.in_flight = 0u;
        m_in_pipe.next_frame_id = 0u;
        m_in_pipe.frame_id_seeded = false;
        const u32 frame_bytes = as<u32>(m_in_pipe.fmt.channels) * as<u32>(m_in_pipe.fmt.subslot_bytes);
        const u32 pkt_bytes = (m_in_pipe.rx_req_bytes > 0u)
                                  ? m_in_pipe.rx_req_bytes
                                  : (m_in_pipe.max_frames_per_pkt * frame_bytes);
        for (usize i = 0u; i < m_in_pipe.target_in_flight; ++i) {
            const usize idx = m_in_pipe.tail;
            mem_zero(m_in_pipe.dma.virt() + idx * m_in_pipe.slot_stride_bytes, pkt_bytes);
            dma_wmb();
            if (submit_pipe_slot_raw(m_in_pipe, idx, pkt_bytes, m_in_pipe.max_frames_per_pkt)) {
                m_in_pipe.tail = (m_in_pipe.tail + 1u) % kIsochRingSlots;
            }
        }
    }

    // Pre-arm explicit async feedback IN slots.
    if (m_fb_pipe.active) {
        const u32 bytes = (m_fb_pipe.ep_mps >= 3u && as<u32>(m_fb_pipe.ep_mps) <= m_fb_pipe.slot_stride_bytes)
                              ? as<u32>(m_fb_pipe.ep_mps)
                              : 4u;
        for (usize i = 0u; i < kFbRingSlots / 2u; ++i) {
            const u64 phys = m_fb_pipe.dma.phys() + as<u64>(i) * as<u64>(m_fb_pipe.slot_stride_bytes);
            mem_zero(m_fb_pipe.dma.virt() + i * m_fb_pipe.slot_stride_bytes, bytes);
            dma_wmb();
            auto sr = m_bus->controller()->submit_async_transfer(
                m_slot_id, m_fb_pipe.ep_addr, phys, bytes, true, true, 0u
            );
            if (sr.is_ok()) {
                m_fb_pipe.slots[i] = InFlightSlot{sr.value(), bytes, 0u, true};
            }
        }
    }

    // Prime playback OUT ring with silence so hardware never underruns during thread startup.
    if (m_out_pipe.active) {
        m_out_pipe.packetizer.reset_phase();
        m_out_pipe.head = 0u;
        m_out_pipe.tail = 0u;
        m_out_pipe.in_flight = 0u;
        m_out_pipe.next_frame_id = 0u;
        m_out_pipe.frame_id_seeded = false;
        const u32 frame_bytes = as<u32>(m_out_pipe.fmt.channels) * as<u32>(m_out_pipe.fmt.subslot_bytes);
        for (usize i = 0u; i < m_out_pipe.target_in_flight; ++i) {
            const u32 frames = m_out_pipe.packetizer.next_packet_frames();
            const u32 bytes = frames * frame_bytes;
            const usize idx = m_out_pipe.tail;
            mem_zero(m_out_pipe.dma.virt() + idx * m_out_pipe.slot_stride_bytes, bytes);
            dma_wmb();
            if (submit_pipe_slot_raw(m_out_pipe, idx, bytes, frames)) {
                m_out_pipe.tail = (m_out_pipe.tail + 1u) % kIsochRingSlots;
            }
        }
    }

    m_streaming = true;
    return Error::ok();
}

u32 UsbAudioDevice::max_frames_per_packet(bool is_input) const noexcept {
    const IsochPipe& p = is_input ? m_in_pipe : m_out_pipe;
    return p.active ? p.max_frames_per_pkt : 0u;
}

u32 UsbAudioDevice::active_hw_channels(bool is_input) const noexcept {
    const IsochPipe& p = is_input ? m_in_pipe : m_out_pipe;
    return p.active ? as<u32>(p.fmt.channels) : 0u;
}

UsbAudioPcmFormat UsbAudioDevice::active_format(bool is_input) const noexcept {
    const IsochPipe& p = is_input ? m_in_pipe : m_out_pipe;
    return p.active ? p.fmt.format : UsbAudioPcmFormat::Unknown;
}

usize UsbAudioDevice::target_in_flight_packets(bool is_input) const noexcept {
    const IsochPipe& p = is_input ? m_in_pipe : m_out_pipe;
    return p.active ? p.target_in_flight : 0u;
}

u32 UsbAudioDevice::target_queue_frames(bool is_input) const noexcept {
    const IsochPipe& p = is_input ? m_in_pipe : m_out_pipe;
    if (!p.active) return 0u;
    const u32 pps = p.packetizer.packets_per_sec();
    if (pps == 0u) return p.max_frames_per_pkt * as<u32>(p.target_in_flight);
    return as<u32>((as<u64>(p.packetizer.sample_rate()) * as<u64>(p.target_in_flight) + as<u64>(pps - 1u)) / as<u64>(pps));
}

void UsbAudioDevice::service_feedback_and_clock_capture(UsbAudioPumpStatus& status) noexcept {
    if (is_disconnected()) {
        status.device_error = true;
        return;
    }
    if (!m_streaming || !m_bus || !m_bus->controller()) return;
    XhciController& xhci = *m_bus->controller();

    if (m_fb_pipe.active) {
        const u32 req_bytes = (m_fb_pipe.ep_mps >= 3u && as<u32>(m_fb_pipe.ep_mps) <= m_fb_pipe.slot_stride_bytes)
                                  ? as<u32>(m_fb_pipe.ep_mps)
                                  : 4u;
        XhciAsyncCompletion ce{};
        while (xhci.poll_endpoint_completion(m_slot_id, m_fb_pipe.ep_addr, req_bytes, ce)) {
            if (ce.cc == kXhciCcRingOverrun) {
                status.clock_drift = true;
                continue;
            }
            if (ce.cc == kXhciCcMissedService) {
                status.clock_drift = true;
            }
            usize matched = kFbRingSlots;
            for (usize i = 0u; i < kFbRingSlots; ++i) {
                if (m_fb_pipe.slots[i].active && m_fb_pipe.slots[i].trb_phys == ce.trb_phys) {
                    matched = i;
                    break;
                }
            }
            if (matched < kFbRingSlots) {
                m_fb_pipe.slots[matched].active = false;
                const u32 actual = (ce.residual_bytes <= m_fb_pipe.slots[matched].submitted_bytes)
                                       ? (m_fb_pipe.slots[matched].submitted_bytes - ce.residual_bytes)
                                       : 0u;
                if (ce.ok() && actual >= 3u) {
                    dma_rmb();
                    const u8* ptr = m_fb_pipe.dma.virt() + matched * m_fb_pipe.slot_stride_bytes;
                    const u32 q16 = decode_usb_feedback_q16(ByteRef(ptr, actual), m_speed);
                    if (q16 > 0u) {
                        m_out_pipe.packetizer.set_explicit_feedback_q16(q16);
                    }
                }
                const u64 phys = m_fb_pipe.dma.phys() + as<u64>(matched) * as<u64>(m_fb_pipe.slot_stride_bytes);
                mem_zero(m_fb_pipe.dma.virt() + matched * m_fb_pipe.slot_stride_bytes, req_bytes);
                dma_wmb();
                auto sr = xhci.submit_async_transfer(m_slot_id, m_fb_pipe.ep_addr, phys, req_bytes, true, true, 0u);
                if (sr.is_ok()) {
                    m_fb_pipe.slots[matched] = InFlightSlot{sr.value(), req_bytes, 0u, true};
                }
            }
        }
    }

    if (m_in_pipe.active && m_in_pipe.hidden_clock_driver) {
        const u32 frame_bytes = as<u32>(m_in_pipe.fmt.channels) * as<u32>(m_in_pipe.fmt.subslot_bytes);
        const u32 pkt_bytes = (m_in_pipe.rx_req_bytes > 0u)
                                  ? m_in_pipe.rx_req_bytes
                                  : (m_in_pipe.max_frames_per_pkt * frame_bytes);
        XhciAsyncCompletion ce{};
        while (xhci.poll_endpoint_completion(m_slot_id, m_in_pipe.fmt.data_ep_addr, pkt_bytes, ce)) {
            if (ce.cc == kXhciCcRingOverrun) {
                status.input_overflow = true;
                continue;
            }
            const bool missed_service = (ce.cc == kXhciCcMissedService);
            if (missed_service) {
                status.input_overflow = true;
            }
            usize matched = kIsochRingSlots;
            for (usize i = 0u; i < kIsochRingSlots; ++i) {
                if (m_in_pipe.slots[i].active && m_in_pipe.slots[i].trb_phys == ce.trb_phys) {
                    matched = i;
                    break;
                }
            }
            if (matched == kIsochRingSlots && m_in_pipe.slots[m_in_pipe.head].active) {
                matched = m_in_pipe.head;
            }
            if (matched < kIsochRingSlots) {
                const InFlightSlot slot = m_in_pipe.slots[matched];
                m_in_pipe.slots[matched].active = false;
                if (m_in_pipe.in_flight > 0u) --m_in_pipe.in_flight;
                const u32 actual_bytes = (ce.residual_bytes <= slot.submitted_bytes)
                                             ? (slot.submitted_bytes - ce.residual_bytes)
                                             : 0u;
                if (!missed_service && frame_bytes > 0u && actual_bytes >= frame_bytes) {
                    push_implicit_fb_frames(actual_bytes / frame_bytes);
                }
                mem_zero(m_in_pipe.dma.virt() + matched * m_in_pipe.slot_stride_bytes, pkt_bytes);
                dma_wmb();
                keel::discard(submit_pipe_slot_raw(m_in_pipe, matched, pkt_bytes, m_in_pipe.max_frames_per_pkt));
                m_in_pipe.head = (matched + 1u) % kIsochRingSlots;
            }
        }
    }
}

bool UsbAudioDevice::poll_completed_in(f32* const* dst_f32,
                                       f64* const* dst_f64,
                                       u32 user_ch,
                                       u32 max_frames,
                                       UsbAudioPumpStatus& status) noexcept {
    if (is_disconnected()) {
        status.device_error = true;
        return false;
    }
    if (!m_streaming || !m_in_pipe.active || m_in_pipe.hidden_clock_driver || !m_bus || !m_bus->controller()) {
        return false;
    }
    XhciController& xhci = *m_bus->controller();
    const u32 frame_bytes = as<u32>(m_in_pipe.fmt.channels) * as<u32>(m_in_pipe.fmt.subslot_bytes);
    const u32 pkt_bytes = (m_in_pipe.rx_req_bytes > 0u)
                              ? m_in_pipe.rx_req_bytes
                              : (m_in_pipe.max_frames_per_pkt * frame_bytes);

    XhciAsyncCompletion ce{};
    while (xhci.poll_endpoint_completion(m_slot_id, m_in_pipe.fmt.data_ep_addr, pkt_bytes, ce)) {
        if (ce.cc == kXhciCcRingOverrun) {
            status.input_overflow = true;
            continue;
        }
        const bool missed_service = (ce.cc == kXhciCcMissedService);
        if (missed_service) {
            status.input_overflow = true;
        }
        usize matched = kIsochRingSlots;
        for (usize i = 0u; i < kIsochRingSlots; ++i) {
            if (m_in_pipe.slots[i].active && m_in_pipe.slots[i].trb_phys == ce.trb_phys) {
                matched = i;
                break;
            }
        }
        if (matched == kIsochRingSlots && m_in_pipe.slots[m_in_pipe.head].active) {
            matched = m_in_pipe.head;
        }
        if (matched == kIsochRingSlots) {
            continue;
        }

        const InFlightSlot slot = m_in_pipe.slots[matched];
        m_in_pipe.slots[matched].active = false;
        if (m_in_pipe.in_flight > 0u) --m_in_pipe.in_flight;

        if (missed_service) {
            mem_zero(m_in_pipe.dma.virt() + matched * m_in_pipe.slot_stride_bytes, pkt_bytes);
            dma_wmb();
            keel::discard(submit_pipe_slot_raw(m_in_pipe, matched, pkt_bytes, m_in_pipe.max_frames_per_pkt));
            m_in_pipe.head = (matched + 1u) % kIsochRingSlots;
            continue;
        }

        const u32 actual_bytes = (ce.residual_bytes <= slot.submitted_bytes)
                                     ? (slot.submitted_bytes - ce.residual_bytes)
                                     : 0u;
        const u32 avail_frames = (frame_bytes > 0u) ? (actual_bytes / frame_bytes) : 0u;
        const u32 copy_frames = (avail_frames <= max_frames) ? avail_frames : max_frames;

        if (m_out_pipe.active && m_out_pipe.fmt.sync_mode == UsbAudioSyncMode::AsyncImplicitFb &&
            avail_frames > 0u) {
            push_implicit_fb_frames(avail_frames);
        }

        dma_rmb();
        const u8* src = m_in_pipe.dma.virt() + matched * m_in_pipe.slot_stride_bytes;
        if (copy_frames > 0u) {
            if (dst_f64) {
                usb_audio_unpack_to_f64_planar(ByteRef(src, actual_bytes),
                                               m_in_pipe.fmt.format,
                                               as<u32>(m_in_pipe.fmt.channels),
                                               m_in_pipe.user_first_channel,
                                               user_ch,
                                               copy_frames,
                                               dst_f64);
            } else if (dst_f32) {
                usb_audio_unpack_to_f32_planar(ByteRef(src, actual_bytes),
                                               m_in_pipe.fmt.format,
                                               as<u32>(m_in_pipe.fmt.channels),
                                               m_in_pipe.user_first_channel,
                                               user_ch,
                                               copy_frames,
                                               dst_f32);
            }
        }
        status.in_frames = copy_frames;

        mem_zero(m_in_pipe.dma.virt() + matched * m_in_pipe.slot_stride_bytes, pkt_bytes);
        dma_wmb();
        keel::discard(submit_pipe_slot_raw(m_in_pipe, matched, pkt_bytes, m_in_pipe.max_frames_per_pkt));
        m_in_pipe.head = (matched + 1u) % kIsochRingSlots;
        return true;
    }
    return false;
}

u32 UsbAudioDevice::next_out_slot_frames(UsbAudioPumpStatus& status) noexcept {
    if (is_disconnected()) {
        status.device_error = true;
        return 0u;
    }
    if (!m_streaming || !m_out_pipe.active || !m_bus || !m_bus->controller()) {
        return 0u;
    }
    XhciController& xhci = *m_bus->controller();
    const u32 frame_bytes = as<u32>(m_out_pipe.fmt.channels) * as<u32>(m_out_pipe.fmt.subslot_bytes);
    const u32 max_bytes = m_out_pipe.max_frames_per_pkt * frame_bytes;

    XhciAsyncCompletion ce{};
    while (xhci.poll_endpoint_completion(m_slot_id, m_out_pipe.fmt.data_ep_addr, max_bytes, ce)) {
        if (ce.cc == kXhciCcRingUnderrun) {
            status.output_underflow = true;
            m_out_pipe.frame_id_seeded = false;
            continue;
        }
        if (ce.cc == kXhciCcMissedService) {
            status.output_underflow = true;
        }
        usize matched = kIsochRingSlots;
        for (usize i = 0u; i < kIsochRingSlots; ++i) {
            if (m_out_pipe.slots[i].active && m_out_pipe.slots[i].trb_phys == ce.trb_phys) {
                matched = i;
                break;
            }
        }
        if (matched == kIsochRingSlots && m_out_pipe.slots[m_out_pipe.head].active) {
            matched = m_out_pipe.head;
        }
        if (matched < kIsochRingSlots) {
            m_out_pipe.slots[matched].active = false;
            if (m_out_pipe.in_flight > 0u) --m_out_pipe.in_flight;
            m_out_pipe.head = (matched + 1u) % kIsochRingSlots;
        }
    }

    if (m_out_pipe.in_flight >= m_out_pipe.target_in_flight) {
        return 0u;
    }
    const u32 nominal = m_out_pipe.packetizer.next_packet_frames();
    if (m_out_pipe.fmt.sync_mode == UsbAudioSyncMode::AsyncImplicitFb) {
        return pop_implicit_fb_frames(nominal);
    }
    return nominal;
}

bool UsbAudioDevice::submit_out_slot(const f32* const* src_f32,
                                     const f64* const* src_f64,
                                     u32 user_ch,
                                     u32 frames,
                                     UsbAudioPumpStatus& status) noexcept {
    if (is_disconnected()) {
        status.device_error = true;
        return false;
    }
    if (!m_streaming || !m_out_pipe.active || frames == 0u || m_out_pipe.in_flight >= kIsochRingSlots) {
        return false;
    }
    if (frames > m_out_pipe.max_frames_per_pkt) {
        frames = m_out_pipe.max_frames_per_pkt;
    }
    const u32 frame_bytes = as<u32>(m_out_pipe.fmt.channels) * as<u32>(m_out_pipe.fmt.subslot_bytes);
    const u32 bytes = frames * frame_bytes;
    const usize idx = m_out_pipe.tail;
    u8* dst = m_out_pipe.dma.virt() + idx * m_out_pipe.slot_stride_bytes;

    if (src_f64) {
        usb_audio_pack_from_f64_planar(src_f64,
                                       user_ch,
                                       m_out_pipe.user_first_channel,
                                       as<u32>(m_out_pipe.fmt.channels),
                                       frames,
                                       m_out_pipe.fmt.format,
                                       MutByteRef(dst, bytes));
    } else if (src_f32) {
        usb_audio_pack_from_f32_planar(src_f32,
                                       user_ch,
                                       m_out_pipe.user_first_channel,
                                       as<u32>(m_out_pipe.fmt.channels),
                                       frames,
                                       m_out_pipe.fmt.format,
                                       MutByteRef(dst, bytes));
    } else {
        mem_zero(dst, bytes);
    }
    dma_wmb();

    if (!submit_pipe_slot_raw(m_out_pipe, idx, bytes, frames)) {
        status.device_error = true;
        return false;
    }
    m_out_pipe.tail = (m_out_pipe.tail + 1u) % kIsochRingSlots;
    status.out_frames = frames;
    return true;
}

void UsbAudioDevice::stop_stream() noexcept {
    if (!m_streaming) return;
    m_streaming = false;
    if (!is_disconnected() && m_bus && m_bus->controller()) {
        XhciController& xhci = *m_bus->controller();
        if (m_out_pipe.active) {
            keel::discard(xhci.stop_endpoint(m_slot_id, m_out_pipe.fmt.data_ep_addr));
            if (m_profile && m_profile->on_stream_stop && m_dev) {
                m_profile->on_stream_stop(xhci, *m_dev, m_quirks, false);
            }
        }
        if (m_in_pipe.active) {
            keel::discard(xhci.stop_endpoint(m_slot_id, m_in_pipe.fmt.data_ep_addr));
            if (m_profile && m_profile->on_stream_stop && m_dev) {
                m_profile->on_stream_stop(xhci, *m_dev, m_quirks, true);
            }
        }
        if (m_fb_pipe.active) {
            keel::discard(xhci.stop_endpoint(m_slot_id, m_fb_pipe.ep_addr));
        }
    }
    for (usize i = 0u; i < kIsochRingSlots; ++i) {
        m_out_pipe.slots[i].active = false;
        m_in_pipe.slots[i].active = false;
    }
    m_out_pipe.in_flight = 0u;
    m_in_pipe.in_flight = 0u;
    for (usize i = 0u; i < kFbRingSlots; ++i) {
        m_fb_pipe.slots[i].active = false;
    }
}

void UsbAudioDevice::release_stream_resources() noexcept {
    if (!is_disconnected() && m_bus && m_bus->controller()) {
        XhciController& xhci = *m_bus->controller();
        StaticArray<u8, 3> eps{};
        usize n = 0u;
        if (m_out_pipe.active && m_out_pipe.fmt.data_ep_addr != 0u) {
            eps[n++] = m_out_pipe.fmt.data_ep_addr;
        }
        if (m_in_pipe.active && m_in_pipe.fmt.data_ep_addr != 0u) {
            eps[n++] = m_in_pipe.fmt.data_ep_addr;
        }
        if (m_fb_pipe.active && m_fb_pipe.ep_addr != 0u) {
            eps[n++] = m_fb_pipe.ep_addr;
        }
        if (n > 0u) {
            keel::discard(xhci.deconfigure_endpoints(m_slot_id, ArrayRef<u8>(eps.data(), n)));
        }
        if (m_out_pipe.active) {
            keel::discard(m_bus->set_interface(m_slot_id, m_out_pipe.fmt.iface_num, 0u));
        }
        if (m_in_pipe.active) {
            keel::discard(m_bus->set_interface(m_slot_id, m_in_pipe.fmt.iface_num, 0u));
        }
    }
    m_out_pipe.dma.reset();
    m_in_pipe.dma.reset();
    m_fb_pipe.dma.reset();
    m_out_pipe = IsochPipe{};
    m_in_pipe = IsochPipe{};
    m_fb_pipe = FeedbackPipe{};
    m_stream_open = false;
}

void UsbAudioDevice::close_stream() noexcept {
    LockGuard<Mutex> guard(m_lifecycle_mu);
    stop_stream();
    if (m_stream_open || m_out_pipe.active || m_in_pipe.active || m_fb_pipe.active) {
        release_stream_resources();
    }
}

// ============================================================================
// Thread-Safe Kernel USB Audio Bus Registry
// ============================================================================

Result<usize> usb_audio_attach_buses(PageBitmapAllocator& pages, ArrayRef<UsbBus*> buses) noexcept {
    usb_audio_detach_bus();
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    reg.bus_attached = true;

    usize attached = 0u;
    for (usize bi = 0u; bi < buses.size(); ++bi) {
        UsbBus* bus_ptr = buses[bi];
        if (!bus_ptr) continue;
        const ArrayRef<UsbDeviceRecord> devs = bus_ptr->devices();
        for (usize i = 0u; i < devs.size(); ++i) {
            if (!is_usb_audio_device(devs[i])) continue;
            UniquePtr<UsbAudioDevice> dev = make_unique<UsbAudioDevice>();
            if (!dev) return Error{ErrorCode::Overflow, 0};
            const Error ierr = dev->init(pages, *bus_ptr, devs[i]);
            if (ierr.is_ok()) {
                reg.devices.push_back(keel::move(dev));
                ++attached;
            }
        }
    }
    return attached;
}

Result<usize> usb_audio_attach_bus(PageBitmapAllocator& pages, UsbBus& bus) noexcept {
    UsbBus* ptr = &bus;
    return usb_audio_attach_buses(pages, ArrayRef<UsbBus*>(&ptr, 1u));
}

UsbHotplugSummary usb_audio_sync_buses(PageBitmapAllocator& pages, ArrayRef<UsbBus*> buses) noexcept {
    UsbHotplugSummary summary{};
    StaticArray<FixedString<32>, 16> removed_ids{};
    usize removed_id_count = 0u;
    StaticArray<FixedString<32>, 16> added_ids{};
    usize added_id_count = 0u;
    UsbAudioHotplugListener listener = nullptr;

    {
        UsbAudioRegistryState& reg = ensure_registry();
        LockGuard<Mutex> guard(reg.mu);
        reg.bus_attached = true;
        listener = g_hotplug_listener;

        // Reap any previously unplugged devices whose streams have now been closed.
        usize rw = 0u;
        for (usize i = 0u; i < reg.retired_devices.size(); ++i) {
            if (reg.retired_devices[i] && reg.retired_devices[i]->is_stream_open()) {
                if (rw != i) {
                    reg.retired_devices[rw] = keel::move(reg.retired_devices[i]);
                }
                ++rw;
            } else if (reg.retired_devices[i]) {
                reg.retired_devices[i]->shutdown();
            }
        }
        reg.retired_devices.resize(rw);

        // 1. Detect and detach removed devices across all attached USB buses.
        usize dw = 0u;
        for (usize i = 0u; i < reg.devices.size(); ++i) {
            UniquePtr<UsbAudioDevice>& entry = reg.devices[i];
            if (!entry) continue;
            bool still_present = false;
            for (usize bi = 0u; bi < buses.size() && !still_present; ++bi) {
                const UsbBus* bus_ptr = buses[bi];
                if (!bus_ptr || entry->bus() != bus_ptr) continue;
                const ArrayRef<UsbDeviceRecord> bus_devs = bus_ptr->devices();
                for (usize b = 0u; b < bus_devs.size(); ++b) {
                    const UsbDeviceRecord& rec = bus_devs[b];
                    if (rec.slot_id == entry->slot_id() &&
                        rec.root_port == entry->root_port() &&
                        rec.dev_desc.vendor_id == entry->vendor_id() &&
                        rec.dev_desc.product_id == entry->product_id() &&
                        is_usb_audio_device(rec)) {
                        still_present = true;
                        break;
                    }
                }
            }
            if (still_present) {
                if (dw != i) {
                    reg.devices[dw] = keel::move(entry);
                }
                ++dw;
                continue;
            }
            if (removed_id_count < removed_ids.size()) {
                removed_ids[removed_id_count++].assign(entry->device_id());
            }
            entry->mark_disconnected();
            if (entry->is_stream_open()) {
                reg.retired_devices.push_back(keel::move(entry));
            } else {
                entry->shutdown();
            }
            ++summary.removed;
        }
        reg.devices.resize(dw);

        // 2. Detect and attach newly plugged USB audio devices across all buses.
        for (usize bi = 0u; bi < buses.size(); ++bi) {
            UsbBus* bus_ptr = buses[bi];
            if (!bus_ptr) continue;
            const ArrayRef<UsbDeviceRecord> bus_devs = bus_ptr->devices();
            for (usize b = 0u; b < bus_devs.size(); ++b) {
                const UsbDeviceRecord& rec = bus_devs[b];
                if (!is_usb_audio_device(rec)) continue;
                bool already = false;
                for (usize i = 0u; i < reg.devices.size(); ++i) {
                    if (reg.devices[i] && reg.devices[i]->bus() == bus_ptr &&
                        reg.devices[i]->slot_id() == rec.slot_id) {
                        already = true;
                        break;
                    }
                }
                if (already) continue;
                UniquePtr<UsbAudioDevice> dev = make_unique<UsbAudioDevice>();
                if (!dev) break;
                if (dev->init(pages, *bus_ptr, rec).is_ok()) {
                    if (added_id_count < added_ids.size()) {
                        added_ids[added_id_count++].assign(dev->device_id());
                    }
                    reg.devices.push_back(keel::move(dev));
                    ++summary.added;
                }
            }
        }
    }

    // Invoke hot-plug listener outside registry lock to prevent lock-order inversions.
    if (listener) {
        for (usize i = 0u; i < removed_id_count; ++i) {
            listener(false, removed_ids[i].as_ref());
        }
        for (usize i = 0u; i < added_id_count; ++i) {
            listener(true, added_ids[i].as_ref());
        }
    }
    return summary;
}

UsbHotplugSummary usb_audio_sync_bus(PageBitmapAllocator& pages, UsbBus& bus) noexcept {
    UsbBus* ptr = &bus;
    return usb_audio_sync_buses(pages, ArrayRef<UsbBus*>(&ptr, 1u));
}

void usb_audio_detach_bus() noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    reg.bus_attached = false;
    for (usize i = 0u; i < reg.devices.size(); ++i) {
        if (reg.devices[i]) {
            reg.devices[i]->shutdown();
        }
    }
    reg.devices.clear();
    reg.devices.shrink_to_fit();
    for (usize i = 0u; i < reg.retired_devices.size(); ++i) {
        if (reg.retired_devices[i]) {
            reg.retired_devices[i]->shutdown();
        }
    }
    reg.retired_devices.clear();
    reg.retired_devices.shrink_to_fit();
}

bool usb_audio_is_bus_attached() noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    return reg.bus_attached;
}

void usb_audio_set_hotplug_listener(UsbAudioHotplugListener fn) noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    g_hotplug_listener = fn;
}

usize usb_audio_device_count() noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    return reg.devices.size();
}

UsbAudioDevice* usb_audio_device_at(usize index) noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    if (index >= reg.devices.size()) return nullptr;
    return reg.devices[index].get();
}

UsbAudioDevice* usb_audio_find_device(StringRef device_id) noexcept {
    UsbAudioRegistryState& reg = ensure_registry();
    LockGuard<Mutex> guard(reg.mu);
    if (device_id.empty()) {
        return reg.devices.empty() ? nullptr : reg.devices[0].get();
    }
    for (usize i = 0u; i < reg.devices.size(); ++i) {
        if (reg.devices[i] && reg.devices[i]->device_id() == device_id) {
            return reg.devices[i].get();
        }
    }
    return nullptr;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
