#include "keel/bare/usb.h"
#include "keel/bare/irq.h"
#include "keel/bare/xhci.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

// Hub class-specific feature selectors (USB 2.0 §11.24.2 / USB 3.x §10.16.2).
constexpr u16 kHubFeatPortReset = 4u;
constexpr u16 kHubFeatPortPower = 8u;
constexpr u16 kHubFeatCPortConn = 16u;
constexpr u16 kHubFeatCPortReset = 20u;

// Port status bits.
constexpr u16 kHubPortStatConn = 1u << 0;
constexpr u16 kHubPortStatEnable = 1u << 1;
constexpr u16 kHubPortStatReset = 1u << 4;
constexpr u16 kHubPortStatLowSpeed = 1u << 9;
constexpr u16 kHubPortStatHighSpeed = 1u << 10;

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u32>(p[0]) | (as<u32>(p[1]) << 8));
}

} // namespace

Error usb_enumerate_hub_children(PageBitmapAllocator& pages,
                                 XhciController& xhci,
                                 UsbBus& bus,
                                 usize hub_dev_index) {
    if (hub_dev_index >= bus.devices().size()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const UsbDeviceRecord hub = bus.devices()[hub_dev_index].tier <= 4u
                                    ? UsbDeviceRecord{
                                          bus.devices()[hub_dev_index].slot_id,
                                          bus.devices()[hub_dev_index].parent_slot_id,
                                          bus.devices()[hub_dev_index].root_port,
                                          bus.devices()[hub_dev_index].hub_port,
                                          bus.devices()[hub_dev_index].tier,
                                          bus.devices()[hub_dev_index].tt_hub_slot,
                                          bus.devices()[hub_dev_index].tt_port,
                                          bus.devices()[hub_dev_index].route_string,
                                          bus.devices()[hub_dev_index].speed,
                                          bus.devices()[hub_dev_index].dev_desc,
                                          bus.devices()[hub_dev_index].manufacturer,
                                          bus.devices()[hub_dev_index].product,
                                          bus.devices()[hub_dev_index].serial,
                                          bus.devices()[hub_dev_index].active_config,
                                          {},
                                      }
                                    : UsbDeviceRecord{};
    if (hub.slot_id == 0u || hub.tier > 4u) {
        return Error::ok();
    }

    const bool is_usb3 = (hub.speed == UsbSpeed::Super || hub.speed == UsbSpeed::SuperPlus);
    const u16 desc_type = is_usb3 ? 0x2Au : 0x29u;
    u8 hub_desc[16]{};
    const UsbSetupPacket get_desc{
        0xA0u, 0x06u, as<u16>(desc_type << 8), 0u, is_usb3 ? u16{12u} : u16{9u},
    };
    auto hd_r = xhci.control_transfer(hub.slot_id, get_desc,
                                      MutByteRef(hub_desc, is_usb3 ? 12u : 9u), {}, 1000u);
    if (hd_r.is_err() || hd_r.value() < 7u) {
        return hd_r.is_err() ? hd_r.error() : Error{ErrorCode::InvalidData, 0};
    }

    const u8 num_ports = (hub_desc[2] > 15u) ? 15u : hub_desc[2];
    const u8 pwr_on_2ms = hub_desc[5];
    const u8 tt_think_time = is_usb3 ? 0u : as<u8>((hub_desc[3] >> 5) & 0x03u);

    const Error cfg_err = xhci.configure_as_hub(hub.slot_id, num_ports, tt_think_time);
    if (cfg_err.is_err()) {
        return cfg_err;
    }

    // Power on all downstream ports.
    for (u8 p = 1u; p <= num_ports; ++p) {
        const UsbSetupPacket pwr{0x23u, 0x03u, kHubFeatPortPower, as<u16>(p), 0u};
        keel::discard(xhci.control_transfer(hub.slot_id, pwr, {}, {}, 500u));
    }
    const u64 pwr_delay_us = as<u64>(pwr_on_2ms) * 2000ULL + 10000ULL;
    sleep_us((pwr_delay_us > 100000ULL) ? 100000ULL : pwr_delay_us);

    for (u8 p = 1u; p <= num_ports; ++p) {
        u8 ps_buf[4]{};
        const UsbSetupPacket get_st{0xA3u, 0x00u, 0u, as<u16>(p), 4u};
        auto st_r = xhci.control_transfer(hub.slot_id, get_st, MutByteRef(ps_buf, 4u), {}, 500u);
        if (st_r.is_err() || st_r.value() < 4u) continue;
        const u16 port_stat = read_le16(ps_buf);
        if ((port_stat & kHubPortStatConn) == 0u) continue;

        // Clear connection change bit and reset downstream port.
        const UsbSetupPacket clr_c{0x23u, 0x01u, kHubFeatCPortConn, as<u16>(p), 0u};
        keel::discard(xhci.control_transfer(hub.slot_id, clr_c, {}, {}, 500u));

        const UsbSetupPacket do_rst{0x23u, 0x03u, kHubFeatPortReset, as<u16>(p), 0u};
        if (xhci.control_transfer(hub.slot_id, do_rst, {}, {}, 500u).is_err()) continue;

        bool ready = false;
        u16 final_stat = 0u;
        for (u32 tries = 0u; tries < 200u; ++tries) {
            sleep_us(1000u);
            st_r = xhci.control_transfer(hub.slot_id, get_st, MutByteRef(ps_buf, 4u), {}, 500u);
            if (st_r.is_err() || st_r.value() < 4u) break;
            final_stat = read_le16(ps_buf);
            if ((final_stat & kHubPortStatReset) == 0u && (final_stat & kHubPortStatEnable) != 0u) {
                ready = true;
                break;
            }
        }
        const UsbSetupPacket clr_r{0x23u, 0x01u, kHubFeatCPortReset, as<u16>(p), 0u};
        keel::discard(xhci.control_transfer(hub.slot_id, clr_r, {}, {}, 500u));
        if (!ready) continue;

        UsbSpeed child_speed = UsbSpeed::Full;
        if (is_usb3) {
            child_speed = UsbSpeed::Super;
        } else if ((final_stat & kHubPortStatLowSpeed) != 0u) {
            child_speed = UsbSpeed::Low;
        } else if ((final_stat & kHubPortStatHighSpeed) != 0u) {
            child_speed = UsbSpeed::High;
        }

        // Compute xHCI Route String (4 bits per hub tier, shifted by (hub.tier - 1) * 4).
        const u32 shift = as<u32>(hub.tier - 1u) * 4u;
        const u32 child_route = hub.route_string | (as<u32>(p & 0x0Fu) << shift);

        // Compute High-Speed Transaction Translator (TT) for LS/FS devices behind HS hub.
        u8 child_tt_hub = hub.tt_hub_slot;
        u8 child_tt_port = hub.tt_port;
        if (child_speed == UsbSpeed::Low || child_speed == UsbSpeed::Full) {
            if (hub.speed == UsbSpeed::High) {
                child_tt_hub = hub.slot_id;
                child_tt_port = p;
            }
        } else {
            child_tt_hub = 0u;
            child_tt_port = 0u;
        }

        sleep_us(5000u);
        auto child_r = bus.register_device(
            hub.slot_id, hub.root_port, p, as<u8>(hub.tier + 1u),
            child_route, child_speed, child_tt_hub, child_tt_port
        );
        if (child_r.is_ok()) {
            const usize child_idx = child_r.value();
            if (bus.devices()[child_idx].is_hub()) {
                keel::discard(usb_enumerate_hub_children(pages, xhci, bus, child_idx));
            }
        }
    }
    return Error::ok();
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
