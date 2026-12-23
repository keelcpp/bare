#include "keel/bare/usb_hid.h"

namespace keel::bare {

namespace {

constexpr u8 kModShiftMask = 0x22u; // Left Shift (bit 1) | Right Shift (bit 5)
constexpr u8 kModCtrlMask = 0x11u;  // Left Ctrl (bit 0) | Right Ctrl (bit 4)
constexpr u8 kUsageCapsLock = 0x39u;

[[nodiscard]] bool key_array_contains(const StaticArray<u8, 6>& keys, u8 usage) noexcept {
    for (usize i = 0u; i < 6u; ++i) {
        if (keys[i] == usage) return true;
    }
    return false;
}

[[nodiscard]] char usage_to_ascii(u8 usage, bool shift, bool caps, bool ctrl) noexcept {
    if (usage >= 0x04u && usage <= 0x1Du) {
        const u8 idx = as<u8>(usage - 0x04u);
        const bool upper = shift ^ caps;
        if (ctrl) {
            return as<char>(1u + idx); // Ctrl+A..Z -> 0x01..0x1A
        }
        return as<char>((upper ? as<u32>('A') : as<u32>('a')) + as<u32>(idx));
    }
    if (usage >= 0x1Eu && usage <= 0x26u) {
        constexpr char kNorm[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
        constexpr char kShft[9] = {'!', '@', '#', '$', '%', '^', '&', '*', '('};
        return shift ? kShft[usage - 0x1Eu] : kNorm[usage - 0x1Eu];
    }
    switch (usage) {
    case 0x27u: return shift ? ')' : '0';
    case 0x28u: return '\n';
    case 0x29u: return '\x1B';
    case 0x2Au: return '\b';
    case 0x2Bu: return '\t';
    case 0x2Cu: return ' ';
    case 0x2Du: return shift ? '_' : '-';
    case 0x2Eu: return shift ? '+' : '=';
    case 0x2Fu: return shift ? '{' : '[';
    case 0x30u: return shift ? '}' : ']';
    case 0x31u: return shift ? '|' : '\\';
    case 0x33u: return shift ? ':' : ';';
    case 0x34u: return shift ? '"' : '\'';
    case 0x35u: return shift ? '~' : '`';
    case 0x36u: return shift ? '<' : ',';
    case 0x37u: return shift ? '>' : '.';
    case 0x38u: return shift ? '?' : '/';
    default: return '\0';
    }
}

void append_text(MutStringRef out_text, usize& len, StringRef s) noexcept {
    for (usize i = 0u; i < s.size(); ++i) {
        if (len + 1u < out_text.size()) {
            out_text[len++] = s[i];
        }
    }
}

} // namespace

usize decode_hid_boot_keyboard_report(ByteRef report8,
                                      UsbKeyboardState& state,
                                      MutArrayRef<UsbKeyEvent> out_events,
                                      MutStringRef out_text,
                                      usize& out_text_len) noexcept {
    out_text_len = 0u;
    if (!out_text.empty()) out_text[0] = '\0';
    if (report8.size() < 8u || !report8.data()) {
        return 0u;
    }

    const u8 old_mods = state.modifiers;
    const u8 mods = report8[0];
    const bool shift = (mods & kModShiftMask) != 0u;
    const bool ctrl = (mods & kModCtrlMask) != 0u;

    StaticArray<u8, 6> cur_keys{};
    for (usize i = 0u; i < 6u; ++i) {
        cur_keys[i] = report8[2u + i];
    }
    // Error rollover (0x01) means report is invalid; preserve state.
    if (cur_keys[0] == 0x01u) {
        return 0u;
    }

    usize emitted = 0u;

    // Emit modifier releases (HID usages 0xE0..0xE7) before regular key releases.
    const u8 released_mods = as<u8>(old_mods & as<u8>(~mods));
    for (u8 bit = 0u; bit < 8u; ++bit) {
        if ((released_mods & as<u8>(u32{1} << bit)) != 0u) {
            if (emitted < out_events.size()) {
                out_events[emitted++] = UsbKeyEvent{as<u8>(0xE0u + bit), mods, false, '\0'};
            }
        }
    }

    // Emit key releases first.
    for (usize i = 0u; i < 6u; ++i) {
        const u8 old_k = state.keys[i];
        if (old_k >= 0x04u && !key_array_contains(cur_keys, old_k)) {
            if (emitted < out_events.size()) {
                out_events[emitted++] = UsbKeyEvent{old_k, mods, false, '\0'};
            }
        }
    }

    // Emit newly pressed modifiers (0xE0..0xE7) before regular keys so chords like Ctrl+C see Ctrl first.
    const u8 pressed_mods = as<u8>(mods & as<u8>(~old_mods));
    for (u8 bit = 0u; bit < 8u; ++bit) {
        if ((pressed_mods & as<u8>(u32{1} << bit)) != 0u) {
            if (emitted < out_events.size()) {
                out_events[emitted++] = UsbKeyEvent{as<u8>(0xE0u + bit), mods, true, '\0'};
            }
        }
    }

    // Emit newly pressed keys.
    for (usize i = 0u; i < 6u; ++i) {
        const u8 k = cur_keys[i];
        if (k < 0x04u || key_array_contains(state.keys, k)) continue;
        if (k == kUsageCapsLock) {
            state.caps_lock = !state.caps_lock;
        }
        const char ch = usage_to_ascii(k, shift, state.caps_lock, ctrl);
        if (emitted < out_events.size()) {
            out_events[emitted++] = UsbKeyEvent{k, mods, true, ch};
        }
        if (ch != '\0') {
            if (out_text_len + 1u < out_text.size()) {
                out_text[out_text_len++] = ch;
            }
        } else if (k == 0x4Fu) {
            append_text(out_text, out_text_len, "\x1b[C"); // Right
        } else if (k == 0x50u) {
            append_text(out_text, out_text_len, "\x1b[D"); // Left
        } else if (k == 0x51u) {
            append_text(out_text, out_text_len, "\x1b[B"); // Down
        } else if (k == 0x52u) {
            append_text(out_text, out_text_len, "\x1b[A"); // Up
        }
    }

    if (!out_text.empty()) {
        out_text[out_text_len] = '\0';
    }
    state.modifiers = mods;
    state.keys = cur_keys;
    return emitted;
}

Optional<UsbPointerEvent> decode_hid_pointer_report(ByteRef report,
                                                    bool is_absolute_tablet) noexcept {
    if (!report.data() || report.size() < 3u) {
        return kNullOpt;
    }
    UsbPointerEvent ev{};
    ev.buttons = report[0];
    ev.is_absolute = is_absolute_tablet;
    if (is_absolute_tablet && report.size() >= 5u) {
        ev.abs_x = as<u16>(as<u32>(report[1]) | (as<u32>(report[2]) << 8));
        ev.abs_y = as<u16>(as<u32>(report[3]) | (as<u32>(report[4]) << 8));
        if (report.size() >= 6u) {
            ev.wheel = as<i8>(report[5]);
        }
        return ev;
    }
    ev.dx = as<i16>(as<i8>(report[1]));
    ev.dy = as<i16>(as<i8>(report[2]));
    if (report.size() >= 4u) {
        ev.wheel = as<i8>(report[3]);
    }
    return ev;
}

#if defined(KEEL_FREESTANDING)

Error UsbHidKeyboard::init(PageBitmapAllocator& pages,
                           XhciController& xhci,
                           const UsbDeviceRecord& dev) noexcept {
    shutdown();
    const UsbInterfaceAltInfo* kbd = dev.active_config.find_class_alt(0x03u, 0x01u, 0x01u);
    if (!kbd) {
        kbd = dev.active_config.find_class_alt(0x03u, kNullOpt, 0x01u);
    }
    if (!kbd) {
        return Error{ErrorCode::NotFound, 0};
    }
    const UsbEndpointInfo* ep = kbd->find_endpoint(UsbEndpointType::Interrupt, true);
    if (!ep) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto dma_r = DmaBuffer::alloc(pages, 1u);
    if (dma_r.is_err()) return dma_r.error();

    const XhciEndpointConfig ec{
        ep->addr, UsbEndpointType::Interrupt, ep->max_packet_size,
        ep->extra_tx_per_uframe, ep->max_burst, ep->interval, ep->max_esit_payload(),
    };
    const Error cfg_err = xhci.configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(&ec, 1u));
    if (cfg_err.is_err()) return cfg_err;

    // SET_PROTOCOL(Boot = 0) and SET_IDLE(0).
    const UsbSetupPacket set_proto{0x21u, 0x0Bu, 0u, as<u16>(kbd->iface_num), 0u};
    keel::discard(xhci.control_transfer(dev.slot_id, set_proto, {}, {}, 500u));
    const UsbSetupPacket set_idle{0x21u, 0x0Au, 0u, as<u16>(kbd->iface_num), 0u};
    keel::discard(xhci.control_transfer(dev.slot_id, set_idle, {}, {}, 500u));

    m_xhci = &xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep->addr;
    m_mps = (ep->max_packet_size > 64u) ? 64u : ep->max_packet_size;
    m_dma = keel::move(dma_r.value());
    mem_set(m_dma.virt(), 0, m_dma.size_bytes());
    m_state = UsbKeyboardState{};
    m_report_count = 0u;
    m_head = 0u;
    m_in_flight = 0u;
    m_slot_trb_phys.fill(0u);
    m_initialized = true;

    for (usize s = 0u; s < kRingSlots; ++s) {
        const auto sub_r = m_xhci->submit_async_transfer(
            m_slot_id,
            m_ep_in,
            m_dma.phys() + as<u64>(s) * as<u64>(kSlotStride),
            as<u32>(m_mps),
            false
        );
        if (sub_r.is_ok()) {
            m_slot_trb_phys[s] = sub_r.value();
            ++m_in_flight;
        }
    }
    return Error::ok();
}

void UsbHidKeyboard::shutdown() noexcept {
    if (m_initialized && m_xhci && m_xhci->is_initialized() && m_slot_id != 0u && m_ep_in != 0u) {
        keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_in));
    }
    m_dma.reset();
    m_xhci = nullptr;
    m_slot_id = 0u;
    m_ep_in = 0u;
    m_initialized = false;
    m_head = 0u;
    m_in_flight = 0u;
    m_slot_trb_phys.fill(0u);
}

usize UsbHidKeyboard::poll(MutArrayRef<UsbKeyEvent> out_events) noexcept {
    if (!m_initialized || !m_xhci || m_in_flight == 0u) return 0u;
    usize total_events = 0u;
    for (usize step = 0u; step < kRingSlots && m_in_flight > 0u; ++step) {
        if (!out_events.empty() && total_events > 0u && (out_events.size() - total_events) < 8u) {
            break;
        }
        XhciAsyncCompletion comp{};
        if (!m_xhci->poll_endpoint_completion(m_slot_id, m_ep_in, as<u32>(m_mps), comp)) {
            break;
        }

        usize slot = m_head;
        if (m_slot_trb_phys[m_head] != comp.trb_phys) {
            for (usize i = 0u; i < kRingSlots; ++i) {
                if (m_slot_trb_phys[i] == comp.trb_phys) {
                    slot = i;
                    break;
                }
            }
        }
        --m_in_flight;
        m_slot_trb_phys[slot] = 0u;
        m_head = as<u8>((slot + 1u) % kRingSlots);

        if (comp.ok() && comp.actual_bytes >= 8u) {
            dma_rmb();
            char text_buf[32]{};
            usize text_len = 0u;
            const MutArrayRef<UsbKeyEvent> rem = out_events.empty()
                ? MutArrayRef<UsbKeyEvent>{}
                : MutArrayRef<UsbKeyEvent>(out_events.data() + total_events, out_events.size() - total_events);
            const usize count = decode_hid_boot_keyboard_report(
                ByteRef(m_dma.virt() + slot * kSlotStride, as<usize>(comp.actual_bytes)),
                m_state,
                rem,
                MutStringRef(text_buf, sizeof(text_buf)),
                text_len
            );
            if (m_console && text_len > 0u) {
                m_console->push_input(StringRef(text_buf, text_len));
            }
            ++m_report_count;
            total_events += count;
        }
        const auto resub = m_xhci->submit_async_transfer(
            m_slot_id,
            m_ep_in,
            m_dma.phys() + as<u64>(slot) * as<u64>(kSlotStride),
            as<u32>(m_mps),
            false
        );
        if (resub.is_ok()) {
            m_slot_trb_phys[slot] = resub.value();
            ++m_in_flight;
        }
    }
    return total_events;
}

Error UsbHidPointer::init(PageBitmapAllocator& pages,
                          XhciController& xhci,
                          const UsbDeviceRecord& dev) noexcept {
    shutdown();
    const bool is_qemu_tablet = (dev.dev_desc.vendor_id == 0x0627u && dev.dev_desc.product_id == 0x0001u);
    const UsbInterfaceAltInfo* ptr = dev.active_config.find_class_alt(0x03u, 0x01u, 0x02u);
    if (!ptr && is_qemu_tablet) {
        ptr = dev.active_config.find_class_alt(0x03u);
    }
    if (!ptr) {
        return Error{ErrorCode::NotFound, 0};
    }
    const UsbEndpointInfo* ep = ptr->find_endpoint(UsbEndpointType::Interrupt, true);
    if (!ep) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto dma_r = DmaBuffer::alloc(pages, 1u);
    if (dma_r.is_err()) return dma_r.error();

    const XhciEndpointConfig ec{
        ep->addr, UsbEndpointType::Interrupt, ep->max_packet_size,
        ep->extra_tx_per_uframe, ep->max_burst, ep->interval, ep->max_esit_payload(),
    };
    const Error cfg_err = xhci.configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(&ec, 1u));
    if (cfg_err.is_err()) return cfg_err;

    if (!is_qemu_tablet) {
        const UsbSetupPacket set_proto{0x21u, 0x0Bu, 0u, as<u16>(ptr->iface_num), 0u};
        keel::discard(xhci.control_transfer(dev.slot_id, set_proto, {}, {}, 500u));
    }
    const UsbSetupPacket set_idle{0x21u, 0x0Au, 0u, as<u16>(ptr->iface_num), 0u};
    keel::discard(xhci.control_transfer(dev.slot_id, set_idle, {}, {}, 500u));

    m_xhci = &xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep->addr;
    m_mps = (ep->max_packet_size > 64u) ? 64u : ep->max_packet_size;
    m_is_absolute = is_qemu_tablet;
    m_dma = keel::move(dma_r.value());
    mem_set(m_dma.virt(), 0, m_dma.size_bytes());
    m_head = 0u;
    m_in_flight = 0u;
    m_slot_trb_phys.fill(0u);
    m_initialized = true;

    for (usize s = 0u; s < kRingSlots; ++s) {
        const auto sub_r = m_xhci->submit_async_transfer(
            m_slot_id,
            m_ep_in,
            m_dma.phys() + as<u64>(s) * as<u64>(kSlotStride),
            as<u32>(m_mps),
            false
        );
        if (sub_r.is_ok()) {
            m_slot_trb_phys[s] = sub_r.value();
            ++m_in_flight;
        }
    }
    return Error::ok();
}

void UsbHidPointer::shutdown() noexcept {
    if (m_initialized && m_xhci && m_xhci->is_initialized() && m_slot_id != 0u && m_ep_in != 0u) {
        keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_in));
    }
    m_dma.reset();
    m_xhci = nullptr;
    m_slot_id = 0u;
    m_ep_in = 0u;
    m_initialized = false;
    m_head = 0u;
    m_in_flight = 0u;
    m_slot_trb_phys.fill(0u);
}

Optional<UsbPointerEvent> UsbHidPointer::poll() noexcept {
    if (!m_initialized || !m_xhci || m_in_flight == 0u) return kNullOpt;
    XhciAsyncCompletion comp{};
    if (!m_xhci->poll_endpoint_completion(m_slot_id, m_ep_in, as<u32>(m_mps), comp)) {
        return kNullOpt;
    }

    usize slot = m_head;
    if (m_slot_trb_phys[m_head] != comp.trb_phys) {
        for (usize i = 0u; i < kRingSlots; ++i) {
            if (m_slot_trb_phys[i] == comp.trb_phys) {
                slot = i;
                break;
            }
        }
    }
    --m_in_flight;
    m_slot_trb_phys[slot] = 0u;
    m_head = as<u8>((slot + 1u) % kRingSlots);

    Optional<UsbPointerEvent> ev = kNullOpt;
    if (comp.ok() && comp.actual_bytes >= 3u) {
        dma_rmb();
        ev = decode_hid_pointer_report(
            ByteRef(m_dma.virt() + slot * kSlotStride, as<usize>(comp.actual_bytes)),
            m_is_absolute
        );
    }
    const auto resub = m_xhci->submit_async_transfer(
        m_slot_id,
        m_ep_in,
        m_dma.phys() + as<u64>(slot) * as<u64>(kSlotStride),
        as<u32>(m_mps),
        false
    );
    if (resub.is_ok()) {
        m_slot_trb_phys[slot] = resub.value();
        ++m_in_flight;
    }
    return ev;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
