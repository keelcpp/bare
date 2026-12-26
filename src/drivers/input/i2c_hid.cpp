#include "keel/bare/i2c_hid.h"
#include "keel/bare/arch.h"
#include "keel/bare/irq.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 rle16(const u8* p) noexcept {
    return as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8);
}

[[nodiscard]] i32 read_hid_item_s32(const u8* data, u8 sz) noexcept {
    if (sz == 1u) return as<i32>(as<i8>(data[0]));
    if (sz == 2u) return as<i32>(as<i16>(rle16(data)));
    if (sz == 4u) {
        const u32 v = as<u32>(data[0]) | (as<u32>(data[1]) << 8) |
                      (as<u32>(data[2]) << 16) | (as<u32>(data[3]) << 24);
        i32 sv = 0;
        mem_copy(&sv, &v, 4u);
        return sv;
    }
    return 0;
}

[[nodiscard]] u32 read_hid_item_u32(const u8* data, u8 sz) noexcept {
    if (sz == 1u) return as<u32>(data[0]);
    if (sz == 2u) return as<u32>(rle16(data));
    if (sz == 4u) {
        return as<u32>(data[0]) | (as<u32>(data[1]) << 8) |
               (as<u32>(data[2]) << 16) | (as<u32>(data[3]) << 24);
    }
    return 0u;
}

} // namespace

bool parse_i2c_hid_descriptor(ByteRef bytes, I2cHidDescriptor& out) noexcept {
    out = I2cHidDescriptor{};
    if (bytes.size() < 30u || !bytes.data()) return false;
    const u8* p = bytes.data();
    out.desc_length = rle16(p + 0u);
    out.bcd_version = rle16(p + 2u);
    if (out.desc_length != 30u || out.bcd_version != 0x0100u) {
        return false;
    }
    out.report_desc_length = rle16(p + 4u);
    out.report_desc_register = rle16(p + 6u);
    out.input_register = rle16(p + 8u);
    out.max_input_length = rle16(p + 10u);
    out.output_register = rle16(p + 12u);
    out.max_output_length = rle16(p + 14u);
    out.command_register = rle16(p + 16u);
    out.data_register = rle16(p + 18u);
    out.vendor_id = rle16(p + 20u);
    out.product_id = rle16(p + 22u);
    out.version_id = rle16(p + 24u);
    return out.report_desc_length > 0u && out.max_input_length >= 3u;
}

bool parse_ptp_report_descriptor(ByteRef desc, PtpReportLayout& out) noexcept {
    out = PtpReportLayout{};
    if (desc.empty() || !desc.data()) return false;

    u32 usage_page = 0u;
    u32 usage = 0u;
    u32 report_size = 0u;
    u32 report_count = 0u;
    u8 report_id = 0u;
    i32 log_min = 0;
    i32 log_max = 0;
    u32 bit_cursor[256]{};

    bool in_touch_pad = false;
    bool in_finger = false;
    u32 collection_depth = 0u;
    u32 touch_pad_depth = 0u;
    u32 finger_depth = 0u;
    u32 cur_contact = 0u;

    StaticArray<u32, 16> local_usages{};
    u32 local_usage_count = 0u;

    usize pos = 0u;
    while (pos < desc.size()) {
        const u8 hdr = desc[pos++];
        if (hdr == 0xFEu) {
            if (pos + 2u > desc.size()) break;
            const usize lsz = as<usize>(desc[pos]);
            pos += 2u + lsz;
            continue;
        }
        const u8 sz_code = as<u8>(hdr & 0x03u);
        const u8 sz = (sz_code == 3u) ? 4u : sz_code;
        if (pos + sz > desc.size()) break;
        const u8* d = desc.data() + pos;
        pos += sz;

        const u8 type = as<u8>((hdr >> 2) & 0x03u);
        const u8 tag = as<u8>((hdr >> 4) & 0x0Fu);

        if (type == 1u) { // Global
            if (tag == 0u) usage_page = read_hid_item_u32(d, sz);
            else if (tag == 1u) log_min = read_hid_item_s32(d, sz);
            else if (tag == 2u) log_max = read_hid_item_s32(d, sz);
            else if (tag == 7u) report_size = read_hid_item_u32(d, sz);
            else if (tag == 8u) {
                report_id = as<u8>(read_hid_item_u32(d, sz) & 0xFFu);
                out.uses_report_id = true;
            } else if (tag == 9u) report_count = read_hid_item_u32(d, sz);
        } else if (type == 2u) { // Local
            if (tag == 0u) {
                usage = read_hid_item_u32(d, sz);
                if (local_usage_count < local_usages.size()) {
                    local_usages[local_usage_count++] = usage;
                }
            }
        } else if (type == 0u) { // Main
            if (tag == 10u) { // Collection
                ++collection_depth;
                if (usage_page == 0x0Du && usage == 0x05u) { // Digitizers / Touch Pad
                    in_touch_pad = true;
                    touch_pad_depth = collection_depth;
                } else if (in_touch_pad && usage_page == 0x0Du && usage == 0x22u) { // Finger
                    in_finger = true;
                    finger_depth = collection_depth;
                    if (out.contact_field_count < PtpReportLayout::kMaxContacts) {
                        cur_contact = out.contact_field_count++;
                    }
                }
                local_usage_count = 0u;
                usage = 0u;
            } else if (tag == 12u) { // End Collection
                if (in_finger && collection_depth == finger_depth) in_finger = false;
                if (in_touch_pad && collection_depth == touch_pad_depth) in_touch_pad = false;
                if (collection_depth > 0u) --collection_depth;
                local_usage_count = 0u;
            } else if (tag == 8u) { // Input
                const u32 flags = read_hid_item_u32(d, sz);
                const bool is_const = (flags & 1u) != 0u;
                u32 cursor = bit_cursor[report_id];
                if (!is_const && in_touch_pad && report_size > 0u && report_count > 0u) {
                    if (out.report_id == 0u && report_id != 0u) {
                        out.report_id = report_id;
                    }
                    for (u32 idx = 0u; idx < report_count; ++idx) {
                        const u32 u = (idx < local_usage_count) ? local_usages[idx] : usage;
                        if (in_finger && cur_contact < PtpReportLayout::kMaxContacts) {
                            PtpContactField& cf = out.contacts[cur_contact];
                            if (usage_page == 0x0Du && u == 0x42u) cf.tip_bit = as<u16>(cursor);
                            else if (usage_page == 0x0Du && u == 0x47u) {
                                cf.has_conf = true;
                                cf.conf_bit = as<u16>(cursor);
                            }
                            else if (usage_page == 0x0Du && u == 0x51u) {
                                cf.id_bit = as<u16>(cursor);
                                cf.id_bits = as<u8>(report_size);
                            } else if (usage_page == 0x01u && u == 0x30u) {
                                cf.x_bit = as<u16>(cursor);
                                cf.x_bits = as<u8>(report_size);
                                cf.x_min = log_min;
                                cf.x_max = (log_max > log_min) ? log_max : 1000;
                                cf.valid = true;
                            } else if (usage_page == 0x01u && u == 0x31u) {
                                cf.y_bit = as<u16>(cursor);
                                cf.y_bits = as<u8>(report_size);
                                cf.y_min = log_min;
                                cf.y_max = (log_max > log_min) ? log_max : 1000;
                                cf.valid = true;
                            }
                        } else if (usage_page == 0x0Du && u == 0x54u) { // Contact Count
                            out.has_contact_count = true;
                            out.contact_count_bit = as<u16>(cursor);
                            out.contact_count_bits = as<u8>(report_size);
                        } else if (usage_page == 0x09u && u == 0x01u) { // Button 1
                            out.has_button = true;
                            out.button_bit = as<u16>(cursor);
                        }
                        cursor += report_size;
                    }
                    bit_cursor[report_id] = cursor;
                } else {
                    bit_cursor[report_id] += report_size * report_count;
                }
                local_usage_count = 0u;
                usage = 0u;
            } else if (tag == 11u) { // Feature
                if (in_touch_pad && usage_page == 0x0Du) {
                    for (u32 idx = 0u; idx < local_usage_count; ++idx) {
                        if (local_usages[idx] == 0x52u) { // Input Mode
                            out.has_input_mode = true;
                            out.input_mode_report_id = report_id;
                        }
                    }
                }
                local_usage_count = 0u;
                usage = 0u;
            } else if (tag == 9u) { // Output
                local_usage_count = 0u;
                usage = 0u;
            }
        }
    }

    out.valid = (out.contact_field_count > 0u && out.contacts[0].valid && out.contacts[0].x_bits > 0u && out.contacts[0].y_bits > 0u);
    return out.valid;
}

Error I2cHidTouchpad::send_reset_cmd() noexcept {
    if (!m_i2c) return Error{ErrorCode::InvalidArgument, 0};
    const u8 cmd[4] = {
        as<u8>(m_desc.command_register & 0xFFu),
        as<u8>(m_desc.command_register >> 8),
        0x00u,
        0x01u, // RESET opcode
    };
    return m_i2c->write(m_addr7, ByteRef(cmd, sizeof(cmd)));
}

Error I2cHidTouchpad::send_set_power(bool on) noexcept {
    if (!m_i2c) return Error{ErrorCode::InvalidArgument, 0};
    const u8 cmd[4] = {
        as<u8>(m_desc.command_register & 0xFFu),
        as<u8>(m_desc.command_register >> 8),
        on ? u8{0x00u} : u8{0x01u}, // 0=ON, 1=SLEEP
        0x08u,                      // SET_POWER opcode
    };
    return m_i2c->write(m_addr7, ByteRef(cmd, sizeof(cmd)));
}

Error I2cHidTouchpad::send_set_feature_input_mode(u8 report_id, u8 mode) noexcept {
    if (!m_i2c) return Error{ErrorCode::InvalidArgument, 0};
    // SET_REPORT (opcode 0x03), type Feature (0x03), report_id in low nibble or byte 4 when >= 15
    const bool ext_id = (report_id >= 15u);
    u8 pkt[10]{};
    usize n = 0u;
    pkt[n++] = as<u8>(m_desc.command_register & 0xFFu);
    pkt[n++] = as<u8>(m_desc.command_register >> 8);
    pkt[n++] = ext_id ? 0x3Fu : as<u8>(0x30u | (report_id & 0x0Fu));
    pkt[n++] = 0x03u; // SET_REPORT
    if (ext_id) pkt[n++] = report_id;
    pkt[n++] = as<u8>(m_desc.data_register & 0xFFu);
    pkt[n++] = as<u8>(m_desc.data_register >> 8);
    pkt[n++] = 0x04u; // payload len lo (2 len + id + mode)
    pkt[n++] = 0x00u; // payload len hi
    pkt[n++] = report_id;
    pkt[n++] = mode;
    return m_i2c->write(m_addr7, ByteRef(pkt, n));
}

Error I2cHidTouchpad::init(DwI2cController& i2c, u16 addr7, u16 hid_desc_reg) noexcept {
    m_initialized = false;
    m_ptp_mode = false;
    m_i2c = &i2c;
    m_addr7 = addr7;
    m_desc_reg = hid_desc_reg;

    const u8 reg_req[2] = {as<u8>(hid_desc_reg & 0xFFu), as<u8>(hid_desc_reg >> 8)};
    u8 raw_desc[30]{};
    const Error de = i2c.write_read(addr7, ByteRef(reg_req, 2u), MutByteRef(raw_desc, sizeof(raw_desc)));
    if (de.is_err()) return de;
    if (!parse_i2c_hid_descriptor(ByteRef(raw_desc, sizeof(raw_desc)), m_desc)) {
        return Error{ErrorCode::InvalidData, 0};
    }

    keel::discard(send_set_power(true));
    keel::discard(send_reset_cmd());
#if defined(KEEL_FREESTANDING)
    sleep_us(2000u);
#endif
    // Drain optional 0x0000 reset sentinel.
    u8 sentinel[2]{};
    keel::discard(i2c.read(addr7, MutByteRef(sentinel, 2u)));

    // Fetch HID Report Descriptor (capped at 512B stack buffer).
    const usize rd_len = (m_desc.report_desc_length > 512u) ? 512u : as<usize>(m_desc.report_desc_length);
    u8 rd_buf[512]{};
    const u8 rd_req[2] = {
        as<u8>(m_desc.report_desc_register & 0xFFu),
        as<u8>(m_desc.report_desc_register >> 8),
    };
    if (i2c.write_read(addr7, ByteRef(rd_req, 2u), MutByteRef(rd_buf, rd_len)).is_ok()) {
        const ByteRef rdesc(rd_buf, rd_len);
        keel::discard(parse_hid_report_descriptor(rdesc, m_mouse_layout));
        if (parse_ptp_report_descriptor(rdesc, m_ptp)) {
            m_ptp_mode = true;
            if (m_ptp.has_input_mode) {
                keel::discard(send_set_feature_input_mode(m_ptp.input_mode_report_id, 0x03u)); // PTP mode
            }
        }
    }

    m_prev_active = false;
    m_prev_count = 0u;
    m_prev_btn = 0u;
    m_tap_pending = false;
    m_tap_pulse = 0u;
    m_scroll_accum = 0;
    m_initialized = true;
    return Error::ok();
}

Error I2cHidTouchpad::init_auto_probe(DwI2cController& i2c,
                                      ArrayRef<u16> hint_addrs,
                                      ArrayRef<u16> hint_regs) noexcept {
    for (usize i = 0u; i < hint_addrs.size(); ++i) {
        const u16 reg = (i < hint_regs.size() && hint_regs[i] != 0u) ? hint_regs[i] : 0x0001u;
        if (init(i2c, hint_addrs[i], reg).is_ok()) {
            return Error::ok();
        }
    }
    static constexpr u16 kCommonAddrs[6] = {0x15u, 0x2Cu, 0x20u, 0x38u, 0x10u, 0x4Cu};
    static constexpr u16 kCommonRegs[2] = {0x0001u, 0x0020u};
    for (u16 addr : kCommonAddrs) {
        for (u16 reg : kCommonRegs) {
            if (init(i2c, addr, reg).is_ok()) {
                return Error::ok();
            }
        }
    }
    return Error{ErrorCode::NotFound, 0};
}

bool I2cHidTouchpad::feed_input_report(ByteRef packet, u64 now_ns, UsbPointerEvent& out_ev) noexcept {
    out_ev = UsbPointerEvent{};
    if (packet.size() < 3u || !packet.data()) return false;
    const u16 pkt_len = rle16(packet.data());
    if (pkt_len == 0u || pkt_len > packet.size() || pkt_len < 3u) {
        return false;
    }
    ByteRef payload(packet.data() + 2u, as<usize>(pkt_len - 2u));

    if (!m_ptp_mode || !m_ptp.valid) {
        auto ev = decode_hid_pointer_report_ex(m_mouse_layout, payload, false);
        if (!ev.has_value()) return false;
        out_ev = ev.value();
        return true;
    }

    if (m_ptp.uses_report_id) {
        if (payload.empty()) return false;
        if (m_ptp.report_id != 0u && payload[0] != m_ptp.report_id) return false;
        payload = ByteRef(payload.data() + 1u, payload.size() - 1u);
    }

    const u32 count = m_ptp.has_contact_count
                          ? extract_hid_bits_unsigned(payload, m_ptp.contact_count_bit, m_ptp.contact_count_bits)
                          : 1u;
    const bool btn = m_ptp.has_button
                         ? (extract_hid_bits_unsigned(payload, m_ptp.button_bit, 1u) != 0u)
                         : false;

    const auto& c0 = m_ptp.contacts[0];
    const bool tip0 = (extract_hid_bits_unsigned(payload, c0.tip_bit, 1u) != 0u);
    const bool conf0 = (!c0.has_conf) || (extract_hid_bits_unsigned(payload, c0.conf_bit, 1u) != 0u);
    const bool active0 = (count > 0u) && tip0 && conf0;
    const i32 span_x = (c0.x_max > c0.x_min) ? (c0.x_max - c0.x_min) : 1000;
    const i32 span_y = (c0.y_max > c0.y_min) ? (c0.y_max - c0.y_min) : 1000;

    i32 x0 = as<i32>(extract_hid_bits_unsigned(payload, c0.x_bit, c0.x_bits));
    i32 y0 = as<i32>(extract_hid_bits_unsigned(payload, c0.y_bit, c0.y_bits));

    const u8 cur_btn = btn ? u8{1} : u8{0};
    bool emit = false;

    if (active0) {
        const bool is_two_finger = (count >= 2u && m_ptp.contact_field_count >= 2u && m_ptp.contacts[1].valid);
        if (!m_prev_active) {
            m_prev_x0 = x0;
            m_prev_y0 = y0;
            m_touch_down_ns = now_ns;
            m_tap_move_accum = 0;
            m_tap_pending = true;
            m_rem_x = 0;
            m_rem_y = 0;
            m_rem_scroll_y = 0;
            m_scroll_accum = 0;
            if (is_two_finger) {
                const i32 y1 = as<i32>(extract_hid_bits_unsigned(payload, m_ptp.contacts[1].y_bit, m_ptp.contacts[1].y_bits));
                m_prev_avg_y = (y0 + y1) / 2;
                m_tap_pending = false;
            }
        } else if (is_two_finger) {
            const i32 y1 = as<i32>(extract_hid_bits_unsigned(payload, m_ptp.contacts[1].y_bit, m_ptp.contacts[1].y_bits));
            const i32 avg_y = (y0 + y1) / 2;
            if (m_prev_count < 2u) {
                m_prev_avg_y = avg_y;
                m_rem_scroll_y = 0;
            } else {
                const i64 num_sy = as<i64>(avg_y - m_prev_avg_y) * 1000LL + as<i64>(m_rem_scroll_y);
                const i32 norm_sy = as<i32>(num_sy / as<i64>(span_y));
                m_rem_scroll_y = as<i32>(num_sy % as<i64>(span_y));
                m_scroll_accum += norm_sy;
                m_prev_avg_y = avg_y;
                if (m_scroll_accum >= 24 || m_scroll_accum <= -24) {
                    const i32 steps = m_scroll_accum / 24;
                    m_scroll_accum -= steps * 24;
                    out_ev.wheel = as<i8>((steps > 120) ? 120 : ((steps < -120) ? -120 : steps));
                    emit = true;
                }
            }
            m_tap_pending = false;
        } else {
            const i64 num_x = as<i64>(x0 - m_prev_x0) * 1000LL + as<i64>(m_rem_x);
            const i64 num_y = as<i64>(y0 - m_prev_y0) * 1000LL + as<i64>(m_rem_y);
            const i32 norm_dx = as<i32>(num_x / as<i64>(span_x));
            const i32 norm_dy = as<i32>(num_y / as<i64>(span_y));
            m_rem_x = as<i32>(num_x % as<i64>(span_x));
            m_rem_y = as<i32>(num_y % as<i64>(span_y));
            m_prev_x0 = x0;
            m_prev_y0 = y0;
            const i32 abs_dx = (norm_dx < 0) ? -norm_dx : norm_dx;
            const i32 abs_dy = (norm_dy < 0) ? -norm_dy : norm_dy;
            m_tap_move_accum += abs_dx + abs_dy;
            if (m_tap_move_accum > 12) {
                m_tap_pending = false;
            }
            if (norm_dx != 0 || norm_dy != 0) {
                const i32 cl_dx = (norm_dx > 500) ? 500 : ((norm_dx < -500) ? -500 : norm_dx);
                const i32 cl_dy = (norm_dy > 500) ? 500 : ((norm_dy < -500) ? -500 : norm_dy);
                out_ev.dx = as<i16>(cl_dx);
                out_ev.dy = as<i16>(cl_dy);
                emit = true;
            }
        }
    } else if (m_prev_active && m_tap_pending) {
        const u64 held_ns = (now_ns >= m_touch_down_ns) ? (now_ns - m_touch_down_ns) : 0u;
        if (held_ns <= 180000000ULL && m_tap_move_accum <= 12 && !btn) {
            m_tap_pulse = 2u; // Emit press on this event, release on next poll.
        }
        m_tap_pending = false;
    }

    if (m_tap_pulse == 2u) {
        out_ev.buttons = u8{1} | cur_btn;
        m_tap_pulse = 1u;
        emit = true;
    } else if (m_tap_pulse == 1u) {
        out_ev.buttons = cur_btn;
        m_tap_pulse = 0u;
        emit = true;
    } else if (cur_btn != m_prev_btn) {
        out_ev.buttons = cur_btn;
        emit = true;
    } else if (emit) {
        out_ev.buttons = cur_btn;
    }

    m_prev_active = active0;
    m_prev_count = as<u8>(count);
    m_prev_btn = cur_btn;
    return emit;
}

bool I2cHidTouchpad::poll(UsbPointerEvent& out_ev) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || !m_i2c) return false;
    if (m_tap_pulse == 1u) {
        out_ev = UsbPointerEvent{};
        out_ev.buttons = m_prev_btn;
        m_tap_pulse = 0u;
        return true;
    }
#if defined(KEEL_FREESTANDING)
    const u64 now = monotonic_ns();
#else
    const u64 now = 0u;
#endif
    // Throttle idle I2C polling to ~125 Hz (8 ms) so quiet touchpads never saturate the bus.
    if (!m_prev_active && now != 0u && m_last_idle_poll_ns != 0u && (now - m_last_idle_poll_ns) < 8000000ULL) {
        return false;
    }
    const usize max_rd = (as<usize>(m_desc.max_input_length) > m_rx_buf.size())
                             ? m_rx_buf.size()
                             : as<usize>(m_desc.max_input_length);
    if (max_rd < 3u) return false;
    if (m_i2c->read(m_addr7, MutByteRef(m_rx_buf.data(), max_rd)).is_err()) {
        if (!m_prev_active) m_last_idle_poll_ns = now;
        return false;
    }
    const bool emitted = feed_input_report(ByteRef(m_rx_buf.data(), max_rd), now, out_ev);
    if (!emitted && !m_prev_active) {
        m_last_idle_poll_ns = now;
    }
    return emitted;
}

} // namespace keel::bare
