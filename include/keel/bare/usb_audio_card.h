#pragma once

#include "keel/bare/usb.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

struct UsbAudioTopology;
class XhciController;

struct UsbAudioCardMatch {
    u16 vendor_id = 0u;
    u16 product_id = 0u;
    u16 bcd_device_min = 0x0000u;
    u16 bcd_device_max = 0xFFFFu;
};

struct UsbAudioQuirkFlags {
    u32 ctl_msg_delay_us = 0u;
    u32 rate_settle_ms = 0u;
    u32 clock_valid_timeout_ms = 500u;
    bool force_implicit_feedback = false;
    bool skip_clock_valid_check = false;
    bool keep_capture_alive_for_playback = false;
};

// Static, zero-allocation profile describing vendor/model-specific USB audio quirks and hooks.
// Standard class-compliant UAC 1.0 / 2.0 devices require no profile at all.
struct UsbAudioCardProfile {
    StringRef profile_name{};
    ArrayRef<UsbAudioCardMatch> matches{};

    void (*configure_quirks)(const UsbDeviceRecord& dev, UsbAudioQuirkFlags& out_flags) noexcept = nullptr;

    // Optional full topology builder for vendor-class (0xFF) cards without standard UAC descriptors.
    Result<UsbAudioTopology> (*build_topology)(const UsbDeviceRecord& dev) noexcept = nullptr;

    // Optional post-parse patch hook applied after generic UAC 1.0 / 2.0 descriptor parsing.
    void (*patch_topology)(const UsbDeviceRecord& dev, UsbAudioTopology& topo) noexcept = nullptr;

    // Optional human-readable channel label provider (empty StringRef falls back to generic names).
    StringRef (*channel_name)(const UsbDeviceRecord& dev,
                              bool is_input,
                              u32 ch_index,
                              u32 total_channels) noexcept = nullptr;

#if defined(KEEL_FREESTANDING)
    Error (*on_boot_init)(XhciController& xhci,
                          const UsbDeviceRecord& dev,
                          const UsbAudioQuirkFlags& quirks) noexcept = nullptr;
    Error (*on_sample_rate_change)(XhciController& xhci,
                                   const UsbDeviceRecord& dev,
                                   const UsbAudioQuirkFlags& quirks,
                                   u32 sample_rate) noexcept = nullptr;
    Error (*on_stream_start)(XhciController& xhci,
                             const UsbDeviceRecord& dev,
                             const UsbAudioQuirkFlags& quirks,
                             bool is_input,
                             u32 sample_rate) noexcept = nullptr;
    void (*on_stream_stop)(XhciController& xhci,
                           const UsbDeviceRecord& dev,
                           const UsbAudioQuirkFlags& quirks,
                           bool is_input) noexcept = nullptr;
#endif
};

// Searches registered card profiles by VID:PID and bcdDevice revision range.
[[nodiscard]] const UsbAudioCardProfile* find_usb_audio_card_profile(const UsbDeviceRecord& dev) noexcept;

// Returns true if `dev` matches a registered card profile OR exposes a standard USB AudioStreaming interface.
[[nodiscard]] bool is_usb_audio_device(const UsbDeviceRecord& dev) noexcept;

// Built-in isolated per-card profiles (each implemented in its own file under src/usb/cards/).
[[nodiscard]] const UsbAudioCardProfile& motu_m_series_card_profile() noexcept;

} // namespace keel::bare
