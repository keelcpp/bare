#pragma once

#include "keel/atomic.h"
#include "keel/bare/dma.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_audio_card.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/smart_ptr.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

inline constexpr u32 kUsbAudioMaxChannels = 64u;
inline constexpr usize kUsbAudioMaxRates = 16u;
inline constexpr usize kUsbAudioMaxAltFormats = 24u;
inline constexpr usize kUsbAudioMaxClocks = 8u;
inline constexpr usize kUsbAudioMaxFeatureUnits = 8u;
inline constexpr usize kUsbAudioMaxStreamIfaces = 8u;
inline constexpr usize kUsbAudioMaxTerminals = 16u;

enum class UsbAudioVersion : u8 {
    Unknown = 0,
    Uac1 = 1,
    Uac2 = 2,
};

enum class UsbAudioPcmFormat : u8 {
    Unknown = 0,
    U8,
    S8,
    S16Le,
    S24Le3,    // Packed 3-byte signed 24-bit little-endian PCM
    S24In32Le, // MSB-aligned signed 24-bit PCM in 4-byte little-endian container (bits [31:8], LSB zeroed)
    S32Le,
    F32Le,
};

[[nodiscard]] constexpr u8 usb_audio_subslot_bytes(UsbAudioPcmFormat fmt) noexcept {
    switch (fmt) {
    case UsbAudioPcmFormat::U8:
    case UsbAudioPcmFormat::S8:
        return 1u;
    case UsbAudioPcmFormat::S16Le:
        return 2u;
    case UsbAudioPcmFormat::S24Le3:
        return 3u;
    case UsbAudioPcmFormat::S24In32Le:
    case UsbAudioPcmFormat::S32Le:
    case UsbAudioPcmFormat::F32Le:
        return 4u;
    case UsbAudioPcmFormat::Unknown:
        return 0u;
    }
    return 0u;
}

enum class UsbAudioSyncMode : u8 {
    Sync = 0,
    Adaptive = 1,
    AsyncExplicitFb = 2,
    AsyncImplicitFb = 3,
};

struct UsbAudioTerminal {
    u8 id = 0u;
    bool is_input = false;
    u16 terminal_type = 0u;
    u8 clock_id = 0u;
    u8 channels = 0u;
    u8 source_id = 0u;
};

struct UsbAudioClockSource {
    u8 id = 0u;
    u8 attributes = 0u;
    u8 controls = 0u;
    bool has_freq_control = false;
    StaticArray<u32, kUsbAudioMaxRates> sample_rates{};
    usize sample_rate_count = 0u;

    void add_sample_rate(u32 rate) noexcept {
        if (rate == 0u) return;
        for (usize i = 0u; i < sample_rate_count; ++i) {
            if (sample_rates[i] == rate) return;
        }
        if (sample_rate_count < kUsbAudioMaxRates) {
            sample_rates[sample_rate_count++] = rate;
        }
    }
};

struct UsbAudioFeatureUnit {
    u8 id = 0u;
    u8 source_id = 0u;
    bool master_mute_control = false;
    bool master_volume_control = false;
};

struct UsbAudioAltFormat {
    u8 iface_num = 0u;
    u8 alt_setting = 0u;
    bool is_input = false;
    UsbAudioPcmFormat format = UsbAudioPcmFormat::Unknown;
    u8 channels = 0u;
    u8 subslot_bytes = 0u;
    u8 bit_resolution = 0u;
    u8 data_ep_addr = 0u;
    u8 data_ep_interval = 1u;
    u16 data_ep_mps = 0u;
    u8 data_ep_extra_tx = 0u;
    u8 data_ep_max_burst = 0u;
    u32 data_ep_ss_bpi = 0u;
    UsbAudioSyncMode sync_mode = UsbAudioSyncMode::Sync;
    u8 fb_ep_addr = 0u;
    u8 fb_ep_interval = 1u;
    u16 fb_ep_mps = 0u;
    u8 clock_id = 0u;
    u8 terminal_link = 0u;
    bool ep_supports_pitch_or_freq_ctrl = false;
    u32 sample_rate_min = 0u;
    u32 sample_rate_max = 0u;
    StaticArray<u32, kUsbAudioMaxRates> sample_rates{};
    usize sample_rate_count = 0u;

    void add_sample_rate(u32 rate) noexcept {
        if (rate == 0u) return;
        for (usize i = 0u; i < sample_rate_count; ++i) {
            if (sample_rates[i] == rate) return;
        }
        if (sample_rate_count < kUsbAudioMaxRates) {
            sample_rates[sample_rate_count++] = rate;
        }
    }

    [[nodiscard]] bool supports_rate(u32 rate) const noexcept {
        if (rate == 0u) return false;
        if (sample_rate_min > 0u && sample_rate_max >= sample_rate_min &&
            rate >= sample_rate_min && rate <= sample_rate_max) {
            return true;
        }
        for (usize i = 0u; i < sample_rate_count; ++i) {
            if (sample_rates[i] == rate) return true;
        }
        return false;
    }

    [[nodiscard]] u32 max_esit_payload() const noexcept {
        if (data_ep_ss_bpi > 0u) return data_ep_ss_bpi;
        return as<u32>(data_ep_mps) * (as<u32>(data_ep_extra_tx) + 1u);
    }
};

struct UsbAudioTopology {
    UsbAudioVersion version = UsbAudioVersion::Unknown;
    u8 control_iface = 0u;
    StaticArray<u8, kUsbAudioMaxStreamIfaces> streaming_ifaces{};
    usize streaming_iface_count = 0u;
    StaticArray<UsbAudioTerminal, kUsbAudioMaxTerminals> terminals{};
    usize terminal_count = 0u;
    StaticArray<UsbAudioClockSource, kUsbAudioMaxClocks> clocks{};
    usize clock_count = 0u;
    StaticArray<UsbAudioFeatureUnit, kUsbAudioMaxFeatureUnits> feature_units{};
    usize feature_unit_count = 0u;
    StaticArray<UsbAudioAltFormat, kUsbAudioMaxAltFormats> formats{};
    usize format_count = 0u;

    void add_streaming_iface(u8 iface_num) noexcept {
        for (usize i = 0u; i < streaming_iface_count; ++i) {
            if (streaming_ifaces[i] == iface_num) return;
        }
        if (streaming_iface_count < kUsbAudioMaxStreamIfaces) {
            streaming_ifaces[streaming_iface_count++] = iface_num;
        }
    }

    [[nodiscard]] const UsbAudioTerminal* find_terminal(u8 id) const noexcept {
        for (usize i = 0u; i < terminal_count; ++i) {
            if (terminals[i].id == id) return &terminals[i];
        }
        return nullptr;
    }

    [[nodiscard]] UsbAudioClockSource* find_clock_mut(u8 id) noexcept {
        for (usize i = 0u; i < clock_count; ++i) {
            if (clocks[i].id == id) return &clocks[i];
        }
        return nullptr;
    }

    [[nodiscard]] const UsbAudioClockSource* find_clock(u8 id) const noexcept {
        for (usize i = 0u; i < clock_count; ++i) {
            if (clocks[i].id == id) return &clocks[i];
        }
        return nullptr;
    }

    [[nodiscard]] u32 max_channels(bool is_input) const noexcept {
        u32 best = 0u;
        for (usize i = 0u; i < format_count; ++i) {
            if (formats[i].is_input == is_input && as<u32>(formats[i].channels) > best) {
                best = as<u32>(formats[i].channels);
            }
        }
        return best;
    }
};

// Parses standard UAC 1.0 / UAC 2.0 descriptors from `dev` and applies any matching UsbAudioCardProfile hooks.
[[nodiscard]] Result<UsbAudioTopology> parse_usb_audio_topology(const UsbDeviceRecord& dev) noexcept;

// Computes Isochronous packets per second from bus speed, descriptor bInterval, and UAC version.
[[nodiscard]] u32 usb_audio_packets_per_sec(UsbSpeed speed,
                                            u8 binterval,
                                            UsbAudioVersion ver) noexcept;

struct UsbAudioIsochScheduleDecision {
    bool sia = true;
    u16 frame_id = 0u;
};

// Computes target in-flight Isochronous packets bounded to [8, 32]:
// - Virtualized xHCI (QEMU TCG): 32 ms target (capped to 32 slots -> 32 ms FS, 4 ms HS).
// - Physical xHCI (MSI/MSI-X): 8 ms for Full-Speed (< 2000 pkt/s -> 8 slots),
//   4 ms for High/Super-Speed (>= 2000 pkt/s -> 32 slots @ 8000 pkt/s, 16 slots @ 4000 pkt/s).
[[nodiscard]] usize usb_audio_compute_target_in_flight(u32 packets_per_sec,
                                                       bool is_virtualized) noexcept;

// Portable xHCI 1.2 §4.11.2.5 Isochronous Frame ID scheduler with wrap guard and stall re-seed.
[[nodiscard]] UsbAudioIsochScheduleDecision usb_audio_schedule_isoch_frame(
    bool use_explicit_frame_id,
    bool is_input,
    UsbSpeed speed,
    u8 ep_binterval,
    u16 cur_mfindex_14bit,
    usize current_in_flight,
    bool& io_seeded,
    u16& io_next_frame_id) noexcept;

// Decodes a USB Audio explicit feedback endpoint packet (3-byte 10.14 LE on Full-Speed,
// 4-byte 16.16 LE on High/Super/SuperPlus) into Q16.16 frames per packet.
[[nodiscard]] u32 decode_usb_feedback_q16(ByteRef raw_pkt, UsbSpeed speed) noexcept;

// Exact rational / Q16.16 Isochronous packet frame-count accumulator (zero allocations).
class UsbAudioPacketizer {
public:
    void configure(u32 sample_rate, u32 packets_per_sec, u32 max_frames_per_pkt) noexcept;
    void set_explicit_feedback_q16(u32 fb_q16) noexcept;
    void reset_phase() noexcept;
    [[nodiscard]] u32 next_packet_frames() noexcept;

    [[nodiscard]] u32 sample_rate() const noexcept { return m_sample_rate; }
    [[nodiscard]] u32 packets_per_sec() const noexcept { return m_packets_per_sec; }
    [[nodiscard]] u32 nominal_frames_q16() const noexcept { return m_nominal_q16; }

private:
    u32 m_sample_rate = 48000u;
    u32 m_packets_per_sec = 8000u;
    u32 m_max_frames = 64u;
    u32 m_nominal_q16 = 0u;
    u32 m_active_q16 = 0u;
    u32 m_min_q16 = 0u;
    u32 m_max_q16 = 0u;
    u32 m_frac_accum = 0u;
    u64 m_rational_rem = 0u;
    bool m_use_feedback = false;
};

// Zero-allocation multichannel PCM pack/unpack helpers supporting hw_first_channel offset.
void usb_audio_pack_from_f32_planar(const f32* const* src_planes,
                                    u32 user_channels,
                                    u32 hw_first_channel,
                                    u32 hw_channels,
                                    u32 frames,
                                    UsbAudioPcmFormat dst_fmt,
                                    MutByteRef dst_bytes) noexcept;

void usb_audio_unpack_to_f32_planar(ByteRef src_bytes,
                                    UsbAudioPcmFormat src_fmt,
                                    u32 hw_channels,
                                    u32 hw_first_channel,
                                    u32 user_channels,
                                    u32 frames,
                                    f32* const* dst_planes) noexcept;

void usb_audio_pack_from_f64_planar(const f64* const* src_planes,
                                    u32 user_channels,
                                    u32 hw_first_channel,
                                    u32 hw_channels,
                                    u32 frames,
                                    UsbAudioPcmFormat dst_fmt,
                                    MutByteRef dst_bytes) noexcept;

void usb_audio_unpack_to_f64_planar(ByteRef src_bytes,
                                    UsbAudioPcmFormat src_fmt,
                                    u32 hw_channels,
                                    u32 hw_first_channel,
                                    u32 user_channels,
                                    u32 frames,
                                    f64* const* dst_planes) noexcept;

#if defined(KEEL_FREESTANDING)

struct UsbAudioStreamConfig {
    u32 sample_rate = 48000u;
    u32 input_channels = 0u;
    u32 input_first_channel = 0u;
    u32 output_channels = 0u;
    u32 output_first_channel = 0u;
    bool prefer_high_precision = false;
};

struct UsbAudioPumpStatus {
    bool input_overflow = false;
    bool output_underflow = false;
    bool clock_drift = false;
    bool device_error = false;
    u32 in_frames = 0u;
    u32 out_frames = 0u;
};

// Self-contained RAII USB Audio device driver (zero global state).
// Supports UAC 1.0, UAC 2.0, explicit/implicit async feedback, and isolated per-card profiles.
class UsbAudioDevice {
public:
    static constexpr usize kIsochRingSlots = 64u;
    static constexpr usize kIsochInitialFill = 8u;
    static constexpr usize kFbRingSlots = 8u;

    UsbAudioDevice() noexcept = default;
    ~UsbAudioDevice() noexcept;

    UsbAudioDevice(const UsbAudioDevice&) = delete;
    UsbAudioDevice& operator=(const UsbAudioDevice&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             UsbBus& bus,
                             const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_stream_open() const noexcept { return m_stream_open; }
    [[nodiscard]] bool is_streaming() const noexcept { return m_streaming; }
    [[nodiscard]] bool is_disconnected() const noexcept { return m_disconnected.load(MemoryOrder::Acquire); }
    void mark_disconnected() noexcept {
        m_disconnected.store(true, MemoryOrder::Release);
        m_streaming = false;
    }
    [[nodiscard]] const UsbBus* bus() const noexcept { return m_bus; }
    [[nodiscard]] XhciController* controller() const noexcept { return m_bus ? m_bus->controller() : nullptr; }
    [[nodiscard]] u8 slot_id() const noexcept { return m_slot_id; }
    [[nodiscard]] u8 root_port() const noexcept { return m_dev_record.root_port; }
    [[nodiscard]] u16 vendor_id() const noexcept { return m_dev_record.dev_desc.vendor_id; }
    [[nodiscard]] u16 product_id() const noexcept { return m_dev_record.dev_desc.product_id; }
    [[nodiscard]] StringRef device_id() const noexcept { return m_device_id.as_ref(); }
    [[nodiscard]] StringRef display_name() const noexcept { return m_display_name.as_ref(); }
    [[nodiscard]] const UsbAudioTopology* topology() const noexcept { return m_topo.get(); }
    [[nodiscard]] const UsbAudioCardProfile* card_profile() const noexcept { return m_profile; }
    [[nodiscard]] const UsbAudioQuirkFlags& quirks() const noexcept { return m_quirks; }
    [[nodiscard]] u32 max_input_channels() const noexcept;
    [[nodiscard]] u32 max_output_channels() const noexcept;
    [[nodiscard]] StringRef channel_name(bool is_input, u32 ch_index, u32 total_channels) const noexcept;
    [[nodiscard]] usize collect_sample_rates(MutArrayRef<u32> out_rates) const noexcept;

    [[nodiscard]] Error open_stream(const UsbAudioStreamConfig& cfg) noexcept;
    [[nodiscard]] Error start_stream() noexcept;
    void stop_stream() noexcept;
    void close_stream() noexcept;

    // Zero-allocation real-time Isochronous pump helpers.
    // Reaps completed IN packets into `in_bytes` (returns frames copied) and/or refills completed OUT slots.
    [[nodiscard]] u32 max_frames_per_packet(bool is_input) const noexcept;
    [[nodiscard]] u32 active_hw_channels(bool is_input) const noexcept;
    [[nodiscard]] UsbAudioPcmFormat active_format(bool is_input) const noexcept;
    [[nodiscard]] usize target_in_flight_packets(bool is_input) const noexcept;
    [[nodiscard]] u32 target_queue_frames(bool is_input) const noexcept;

    [[nodiscard]] bool poll_completed_in(f32* const* dst_f32,
                                         f64* const* dst_f64,
                                         u32 user_ch,
                                         u32 max_frames,
                                         UsbAudioPumpStatus& status) noexcept;
    [[nodiscard]] u32 next_out_slot_frames(UsbAudioPumpStatus& status) noexcept;
    [[nodiscard]] bool submit_out_slot(const f32* const* src_f32,
                                       const f64* const* src_f64,
                                       u32 user_ch,
                                       u32 frames,
                                       UsbAudioPumpStatus& status) noexcept;
    void service_feedback_and_clock_capture(UsbAudioPumpStatus& status) noexcept;

private:
    struct InFlightSlot {
        u64 trb_phys = 0u;
        u32 submitted_bytes = 0u;
        u32 submitted_frames = 0u;
        bool active = false;
    };

    struct IsochPipe {
        bool active = false;
        bool is_input = false;
        bool hidden_clock_driver = false;
        UsbAudioAltFormat fmt{};
        DmaBuffer dma{};
        u32 slot_stride_bytes = 0u;
        u32 rx_req_bytes = 0u;
        u32 max_frames_per_pkt = 0u;
        usize head = 0u;
        usize tail = 0u;
        usize in_flight = 0u;
        usize target_in_flight = kIsochInitialFill;
        u16 next_frame_id = 0u;
        bool frame_id_seeded = false;
        StaticArray<InFlightSlot, kIsochRingSlots> slots{};
        UsbAudioPacketizer packetizer{};
        u32 user_first_channel = 0u;
    };

    struct FeedbackPipe {
        bool active = false;
        u8 ep_addr = 0u;
        u8 ep_interval = 1u;
        u16 ep_mps = 4u;
        DmaBuffer dma{};
        u32 slot_stride_bytes = 64u;
        StaticArray<InFlightSlot, kFbRingSlots> slots{};
    };

    [[nodiscard]] Error query_uac2_clock_ranges() noexcept;
    [[nodiscard]] Error unmute_feature_units() noexcept;
    [[nodiscard]] Error set_sample_rate(u32 sample_rate,
                                        const UsbAudioAltFormat* out_fmt,
                                        const UsbAudioAltFormat* in_fmt) noexcept;
    [[nodiscard]] Error uac_control_xfer(const UsbSetupPacket& setup,
                                         MutByteRef data_in,
                                         ByteRef data_out,
                                         u32 timeout_ms = 500u) noexcept;
    [[nodiscard]] Error alloc_isoch_pipe(IsochPipe& pipe, const UsbAudioAltFormat& fmt, u32 sample_rate) noexcept;
    [[nodiscard]] bool submit_pipe_slot_raw(IsochPipe& pipe, usize slot_idx, u32 bytes, u32 frames) noexcept;
    void push_implicit_fb_frames(u32 frames) noexcept;
    [[nodiscard]] u32 pop_implicit_fb_frames(u32 fallback) noexcept;
    void release_stream_resources() noexcept;

    PageBitmapAllocator* m_pages = nullptr;
    UsbBus* m_bus = nullptr;
    UsbDeviceRecord m_dev_record{};
    const UsbDeviceRecord* m_dev = nullptr;
    u8 m_slot_id = 0u;
    UsbSpeed m_speed = UsbSpeed::Unknown;
    const UsbAudioCardProfile* m_profile = nullptr;
    UsbAudioQuirkFlags m_quirks{};
    UniquePtr<UsbAudioTopology> m_topo{};
    FixedString<32> m_device_id{};
    FixedString<96> m_display_name{};
    bool m_initialized = false;
    bool m_stream_open = false;
    bool m_streaming = false;
    Atomic<bool> m_disconnected{false};
    Mutex m_lifecycle_mu{};

    u32 m_active_rate = 48000u;
    IsochPipe m_out_pipe{};
    IsochPipe m_in_pipe{};
    FeedbackPipe m_fb_pipe{};

    StaticArray<u32, 32> m_implicit_fb_fifo{};
    usize m_implicit_head = 0u;
    usize m_implicit_tail = 0u;
    usize m_implicit_count = 0u;
};

// Thread-safe kernel registry of active USB audio devices attached on a UsbBus (used by keel::audiodevice PAL).
using UsbAudioHotplugListener = void (*)(bool added, StringRef device_id) noexcept;
[[nodiscard]] Result<usize> usb_audio_attach_bus(PageBitmapAllocator& pages, UsbBus& bus) noexcept;
[[nodiscard]] Result<usize> usb_audio_attach_buses(PageBitmapAllocator& pages, ArrayRef<UsbBus*> buses) noexcept;
[[nodiscard]] UsbHotplugSummary usb_audio_sync_bus(PageBitmapAllocator& pages, UsbBus& bus) noexcept;
[[nodiscard]] UsbHotplugSummary usb_audio_sync_buses(PageBitmapAllocator& pages, ArrayRef<UsbBus*> buses) noexcept;
void usb_audio_detach_bus() noexcept;
[[nodiscard]] bool usb_audio_is_bus_attached() noexcept;
void usb_audio_set_hotplug_listener(UsbAudioHotplugListener fn) noexcept;
[[nodiscard]] usize usb_audio_device_count() noexcept;
[[nodiscard]] UsbAudioDevice* usb_audio_device_at(usize index) noexcept;
[[nodiscard]] UsbAudioDevice* usb_audio_find_device(StringRef device_id) noexcept;

#endif // KEEL_FREESTANDING

} // namespace keel::bare
