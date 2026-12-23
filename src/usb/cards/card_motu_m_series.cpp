#include "keel/bare/usb_audio.h"
#include "keel/bare/usb_audio_card.h"
#include "keel/bare/xhci.h"
#if defined(KEEL_FREESTANDING)
#include "keel/bare/arch.h"
#include "keel/bare/irq.h"
#include "keel/time.h"
#endif

namespace keel::bare {

namespace {

constexpr u16 kMotuVendorId = 0x07FDu;
constexpr u16 kMotuMSeriesGen1Pid = 0x0008u; // MOTU M2 / M4 (Rev 1, XMOS)
constexpr u16 kMotuMSeriesGen2Pid = 0x000Bu; // MOTU M2 / M4 (Rev 2)

constexpr UsbAudioCardMatch kMotuMatches[] = {
    {kMotuVendorId, kMotuMSeriesGen1Pid, 0x0000u, 0xFFFFu},
    {kMotuVendorId, kMotuMSeriesGen2Pid, 0x0000u, 0xFFFFu},
};

constexpr u32 kMotuStdRates[] = {44100u, 48000u, 88200u, 96000u, 176400u, 192000u};

void motu_configure_quirks(const UsbDeviceRecord& dev, UsbAudioQuirkFlags& out_flags) noexcept {
    out_flags.force_implicit_feedback = true;
    out_flags.keep_capture_alive_for_playback = true;
    out_flags.clock_valid_timeout_ms = 2000u;
    out_flags.rate_settle_ms = 20u;
    // Gen 2 (0x000B) requires a 1 ms gap between control messages for firmware stability.
    out_flags.ctl_msg_delay_us = (dev.dev_desc.product_id == kMotuMSeriesGen2Pid) ? 1000u : 500u;
}

void motu_patch_topology(const UsbDeviceRecord& /*dev*/, UsbAudioTopology& topo) noexcept {
    // Ensure standard MOTU M-Series sample rates are advertised if descriptor pre-RANGE lists are empty.
    for (usize i = 0u; i < topo.clock_count; ++i) {
        if (topo.clocks[i].sample_rate_count == 0u) {
            for (u32 r : kMotuStdRates) {
                topo.clocks[i].add_sample_rate(r);
            }
        }
    }
    for (usize i = 0u; i < topo.format_count; ++i) {
        if (topo.formats[i].sample_rate_count == 0u && topo.formats[i].sample_rate_max == 0u) {
            for (u32 r : kMotuStdRates) {
                topo.formats[i].add_sample_rate(r);
            }
        }
    }

    // Explicitly pair every playback OUT format with a compatible capture IN endpoint for implicit feedback.
    for (usize i = 0u; i < topo.format_count; ++i) {
        UsbAudioAltFormat& out_fmt = topo.formats[i];
        if (out_fmt.is_input) continue;

        const UsbAudioAltFormat* best_in = nullptr;
        for (usize j = 0u; j < topo.format_count; ++j) {
            const UsbAudioAltFormat& cand = topo.formats[j];
            if (!cand.is_input || cand.data_ep_addr == 0u) continue;
            const bool same_clock = (out_fmt.clock_id != 0u && cand.clock_id == out_fmt.clock_id);
            const bool same_interval = (cand.data_ep_interval == out_fmt.data_ep_interval);
            if (same_clock && same_interval) {
                best_in = &cand;
                break;
            }
            if (!best_in && (same_clock || same_interval)) {
                best_in = &cand;
            }
            if (!best_in) {
                best_in = &cand;
            }
        }
        if (best_in) {
            out_fmt.sync_mode = UsbAudioSyncMode::AsyncImplicitFb;
            out_fmt.fb_ep_addr = best_in->data_ep_addr;
            out_fmt.fb_ep_interval = best_in->data_ep_interval;
            out_fmt.fb_ep_mps = best_in->data_ep_mps;
        }
    }
}

StringRef motu_channel_name(const UsbDeviceRecord& /*dev*/,
                            bool is_input,
                            u32 ch_index,
                            u32 total_channels) noexcept {
    if (is_input) {
        if (total_channels == 8u) {
            // MOTU M6 (8 in: Mic/Line 1-4, Line 5-6, Loopback 1-2)
            static constexpr StringRef kM6In[8] = {
                "Mic/Line/Inst 1",
                "Mic/Line/Inst 2",
                "Mic/Line/Inst 3",
                "Mic/Line/Inst 4",
                "Line In 5",
                "Line In 6",
                "Loopback 1 (L)",
                "Loopback 2 (R)",
            };
            return (ch_index < 8u) ? kM6In[ch_index] : StringRef{};
        }
        if (total_channels == 6u) {
            // MOTU M4 (6 in: Mic/Line 1-2, Line 3-4, Loopback 1-2)
            static constexpr StringRef kM4In[6] = {
                "Mic/Line/Inst 1",
                "Mic/Line/Inst 2",
                "Line In 3",
                "Line In 4",
                "Loopback 1 (L)",
                "Loopback 2 (R)",
            };
            return (ch_index < 6u) ? kM4In[ch_index] : StringRef{};
        }
        if (total_channels == 4u) {
            // MOTU M2 (4 in: Mic/Line 1-2, Loopback 1-2)
            static constexpr StringRef kM2In[4] = {
                "Mic/Line/Inst 1",
                "Mic/Line/Inst 2",
                "Loopback 1 (L)",
                "Loopback 2 (R)",
            };
            return (ch_index < 4u) ? kM2In[ch_index] : StringRef{};
        }
    } else {
        if (total_channels == 4u) {
            // MOTU M4 (4 out: Monitor 1-2, Line 3-4)
            static constexpr StringRef kM4Out[4] = {
                "Monitor Out 1 (L)",
                "Monitor Out 2 (R)",
                "Line Out 3 (L)",
                "Line Out 4 (R)",
            };
            return (ch_index < 4u) ? kM4Out[ch_index] : StringRef{};
        }
        if (total_channels == 2u) {
            // MOTU M2 (2 out: Monitor 1-2)
            static constexpr StringRef kM2Out[2] = {
                "Monitor Out 1 (L)",
                "Monitor Out 2 (R)",
            };
            return (ch_index < 2u) ? kM2Out[ch_index] : StringRef{};
        }
    }
    return {};
}

#if defined(KEEL_FREESTANDING)
Error motu_on_boot_init(XhciController& /*xhci*/,
                        const UsbDeviceRecord& dev,
                        const UsbAudioQuirkFlags& quirks) noexcept {
    // Gen 1 (0x07FD:0x0008, XMOS) hangs on premature EP0/URB traffic during DSP boot.
    // Mirror mainline ALSA snd_usb_motu_m_series_boot_quirk with a clean settle wait.
    if (dev.dev_desc.product_id == kMotuMSeriesGen1Pid) {
        keel::sleep_ns(u64{2000000000});
    } else if (quirks.ctl_msg_delay_us > 0u) {
        sleep_us(quirks.ctl_msg_delay_us);
    }
    return Error::ok();
}
#endif

} // namespace

const UsbAudioCardProfile& motu_m_series_card_profile() noexcept {
    static const UsbAudioCardProfile kProfile = {
        "MOTU M-Series (M2/M4/M6)",
        ArrayRef<UsbAudioCardMatch>(kMotuMatches, sizeof(kMotuMatches) / sizeof(kMotuMatches[0])),
        &motu_configure_quirks,
        nullptr, // Standard UAC 2.0 descriptors are parsed by usb_audio_desc.cpp
        &motu_patch_topology,
        &motu_channel_name,
#if defined(KEEL_FREESTANDING)
        &motu_on_boot_init,
        nullptr,
        nullptr,
        nullptr,
#endif
    };
    return kProfile;
}

} // namespace keel::bare
