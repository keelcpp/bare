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

[[nodiscard]] usize emit_keyboard_diff(u8 mods,
                                       const StaticArray<u8, 6>& cur_keys,
                                       UsbKeyboardState& state,
                                       MutArrayRef<UsbKeyEvent> out_events,
                                       MutStringRef out_text,
                                       usize& out_text_len) noexcept {
    const u8 old_mods = state.modifiers;
    const bool shift = (mods & kModShiftMask) != 0u;
    const bool ctrl = (mods & kModCtrlMask) != 0u;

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

[[nodiscard]] u32 read_item_unsigned(const u8* data, usize size) noexcept {
    u32 val = 0u;
    for (usize i = 0u; i < size && i < 4u; ++i) {
        val |= as<u32>(data[i]) << (i * 8u);
    }
    return val;
}

[[nodiscard]] i32 read_item_signed(const u8* data, usize size) noexcept {
    if (size == 0u) return 0;
    const u32 raw = read_item_unsigned(data, size);
    if (size == 1u) return as<i32>(as<i8>(raw & 0xFFu));
    if (size == 2u) return as<i32>(as<i16>(raw & 0xFFFFu));
    return as<i32>(raw);
}

struct HidGlobalState {
    u16 usage_page = 0u;
    i32 logical_min = 0;
    i32 logical_max = 0;
    u32 report_size = 0u;
    u32 report_count = 0u;
    u8 report_id = 0u;
};

struct HidLocalState {
    static constexpr usize kMaxUsages = 16u;
    StaticArray<u32, kMaxUsages> usages{};
    usize usage_count = 0u;
    u32 usage_min = 0u;
    u32 usage_max = 0u;
    bool has_usage_min = false;
    bool has_usage_max = false;

    void clear() noexcept {
        usage_count = 0u;
        usage_min = 0u;
        usage_max = 0u;
        has_usage_min = false;
        has_usage_max = false;
    }

    [[nodiscard]] u32 usage_at(usize idx, u16 default_page) const noexcept {
        u32 u = 0u;
        if (has_usage_min && has_usage_max) {
            const u32 cand = usage_min + as<u32>(idx);
            u = (cand <= usage_max) ? cand : usage_max;
        } else if (usage_count > 0u) {
            const usize clamped = (idx < usage_count) ? idx : (usage_count - 1u);
            u = usages[clamped];
        } else {
            return 0u;
        }
        // Extended usages embed page in upper 16 bits; otherwise prepend global page.
        if ((u & 0xFFFF0000u) == 0u) {
            u |= as<u32>(default_page) << 16;
        }
        return u;
    }
};

struct ReportBitCursor {
    u8 report_id = 0u;
    u32 bit_pos = 0u;
    bool has_x = false;
    bool has_y = false;
    bool has_wheel = false;
    bool has_tip = false;
};

[[nodiscard]] ReportBitCursor& get_report_cursor(StaticArray<ReportBitCursor, 16>& cursors,
                                                 usize& count,
                                                 u8 report_id,
                                                 bool& ok) noexcept {
    for (usize i = 0u; i < count; ++i) {
        if (cursors[i].report_id == report_id) {
            ok = true;
            return cursors[i];
        }
    }
    if (count < cursors.size()) {
        cursors[count] = ReportBitCursor{report_id, 0u, false, false, false, false};
        ok = true;
        return cursors[count++];
    }
    ok = false;
    return cursors[0];
}

void push_hid_field(HidReportLayout& layout, const HidFieldDesc& f) noexcept {
    if (layout.field_count < HidReportLayout::kMaxFields) {
        layout.fields[layout.field_count++] = f;
    }
}

[[nodiscard]] i16 clamp_i16(i32 v) noexcept {
    if (v < -32768) return -32768;
    if (v > 32767) return 32767;
    return as<i16>(v);
}

[[nodiscard]] i8 clamp_i8(i32 v) noexcept {
    if (v < -128) return -128;
    if (v > 127) return 127;
    return as<i8>(v);
}

[[nodiscard]] u16 normalize_abs_to_32767(i32 val, i32 lmin, i32 lmax) noexcept {
    if (lmax <= lmin) {
        return (val < 0) ? u16{0u} : as<u16>(val > 32767 ? 32767 : val);
    }
    i64 clamped = as<i64>(val);
    if (clamped < as<i64>(lmin)) clamped = as<i64>(lmin);
    if (clamped > as<i64>(lmax)) clamped = as<i64>(lmax);
    const i64 span = as<i64>(lmax) - as<i64>(lmin);
    const i64 num = (clamped - as<i64>(lmin)) * 32767LL;
    return as<u16>(num / span);
}

} // namespace

u32 extract_hid_bits_unsigned(ByteRef payload, u32 bit_offset, u8 bit_size) noexcept {
    if (!payload.data() || bit_size == 0u || bit_size > 32u) return 0u;
    const u32 end_bit = bit_offset + as<u32>(bit_size);
    const usize total_bits = payload.size() * 8u;
    if (as<usize>(end_bit) > total_bits) return 0u;

    u32 val = 0u;
    for (u8 i = 0u; i < bit_size; ++i) {
        const u32 bpos = bit_offset + as<u32>(i);
        const u8 byte_v = payload[as<usize>(bpos >> 3u)];
        if ((byte_v & as<u8>(u32{1} << (bpos & 7u))) != 0u) {
            val |= (u32{1} << i);
        }
    }
    return val;
}

i32 extract_hid_bits_signed(ByteRef payload, u32 bit_offset, u8 bit_size) noexcept {
    if (bit_size == 0u || bit_size > 32u) return 0;
    u32 uval = extract_hid_bits_unsigned(payload, bit_offset, bit_size);
    if (bit_size < 32u) {
        const u32 sign_bit = u32{1} << (bit_size - 1u);
        if ((uval & sign_bit) != 0u) {
            uval |= ~(sign_bit - 1u);
        }
    }
    return as<i32>(uval);
}

bool parse_hid_report_descriptor(ByteRef desc, HidReportLayout& out) noexcept {
    out = HidReportLayout{};
    if (!desc.data() || desc.size() < 2u) {
        return false;
    }

    HidGlobalState global{};
    StaticArray<HidGlobalState, 4> global_stack{};
    usize global_sp = 0u;
    HidLocalState local{};
    StaticArray<ReportBitCursor, 16> cursors{};
    usize cursor_count = 0u;

    u32 collection_depth = 0u;
    u32 app_usage_full = 0u;

    usize pos = 0u;
    while (pos < desc.size()) {
        const u8 prefix = desc[pos++];
        if (prefix == 0xFEu) {
            // Long item: [0xFE, bDataSize, bLongItemTag, data...]
            if (pos + 2u > desc.size()) break;
            const usize data_len = as<usize>(desc[pos]);
            pos += 2u;
            if (pos + data_len > desc.size()) break;
            pos += data_len;
            continue;
        }

        const u8 size_code = as<u8>(prefix & 0x03u);
        const usize data_len = (size_code == 3u) ? 4u : as<usize>(size_code);
        const u8 item_type = as<u8>((prefix >> 2u) & 0x03u);
        const u8 item_tag = as<u8>((prefix >> 4u) & 0x0Fu);
        if (pos + data_len > desc.size()) break;

        const u8* item_data = desc.data() + pos;
        pos += data_len;

        if (item_type == 1u) {
            // Global item
            switch (item_tag) {
            case 0x0u: global.usage_page = as<u16>(read_item_unsigned(item_data, data_len)); break;
            case 0x1u: global.logical_min = read_item_signed(item_data, data_len); break;
            case 0x2u: global.logical_max = read_item_signed(item_data, data_len); break;
            case 0x7u: global.report_size = read_item_unsigned(item_data, data_len); break;
            case 0x8u:
                global.report_id = as<u8>(read_item_unsigned(item_data, data_len) & 0xFFu);
                if (global.report_id != 0u) {
                    out.uses_report_id = true;
                }
                break;
            case 0x9u: global.report_count = read_item_unsigned(item_data, data_len); break;
            case 0xAu:
                if (global_sp < global_stack.size()) {
                    global_stack[global_sp++] = global;
                }
                break;
            case 0xBu:
                if (global_sp > 0u) {
                    global = global_stack[--global_sp];
                }
                break;
            default: break;
            }
        } else if (item_type == 2u) {
            // Local item
            switch (item_tag) {
            case 0x0u:
                if (local.usage_count < HidLocalState::kMaxUsages) {
                    local.usages[local.usage_count++] = read_item_unsigned(item_data, data_len);
                }
                break;
            case 0x1u:
                local.usage_min = read_item_unsigned(item_data, data_len);
                local.has_usage_min = true;
                break;
            case 0x2u:
                local.usage_max = read_item_unsigned(item_data, data_len);
                local.has_usage_max = true;
                break;
            default: break;
            }
        } else if (item_type == 0u) {
            // Main item
            if (item_tag == 0xAu) {
                // Collection
                const u32 coll_type = read_item_unsigned(item_data, data_len);
                if (collection_depth == 0u && coll_type == 1u) {
                    app_usage_full = local.usage_at(0u, global.usage_page);
                }
                ++collection_depth;
            } else if (item_tag == 0xCu) {
                // End Collection
                if (collection_depth > 0u) {
                    --collection_depth;
                    if (collection_depth == 0u) {
                        app_usage_full = 0u;
                    }
                }
            } else if (item_tag == 0x8u) {
                // Input
                const u32 flags = read_item_unsigned(item_data, data_len);
                const bool is_const = (flags & 0x01u) != 0u;
                const bool is_var = (flags & 0x02u) != 0u;
                const bool is_rel = (flags & 0x04u) != 0u;
                const bool is_signed = (global.logical_min < 0);

                bool cursor_ok = false;
                ReportBitCursor& cursor = get_report_cursor(cursors, cursor_count, global.report_id, cursor_ok);
                u32& bit_pos = cursor.bit_pos;
                if (cursor_ok && global.report_size > 0u && global.report_count > 0u) {
                    const u32 total_bits = global.report_size * global.report_count;
                    if (!is_const && global.report_size <= 32u && bit_pos <= 65535u) {
                        const u16 app_page = as<u16>(app_usage_full >> 16u);
                        const u16 app_usage = as<u16>(app_usage_full & 0xFFFFu);
                        const bool in_pointer_app = (app_page == 0x01u && (app_usage == 0x01u || app_usage == 0x02u)) ||
                                                    (app_page == 0x0Du);
                        const bool in_kbd_app = (app_page == 0x01u && (app_usage == 0x06u || app_usage == 0x07u));
                        const u8 cnt_clamped = (global.report_count > 255u) ? u8{255u} : as<u8>(global.report_count);
                        const u8 sz_clamped = as<u8>(global.report_size);

                        if (global.usage_page == 0x09u && sz_clamped == 1u && is_var && (in_pointer_app || app_usage_full == 0u)) {
                            const u16 btn_base = local.has_usage_min
                                ? as<u16>(local.usage_min & 0xFFFFu)
                                : ((local.usage_count > 0u) ? as<u16>(local.usages[0] & 0xFFFFu) : u16{1u});
                            push_hid_field(out, HidFieldDesc{
                                global.report_id, HidFieldKind::Buttons, false, false,
                                as<u16>(bit_pos), sz_clamped, cnt_clamped, btn_base,
                                global.logical_min, global.logical_max,
                            });
                            out.has_pointer = true;
                        } else if (global.usage_page == 0x07u && (in_kbd_app || app_usage_full == 0u)) {
                            if (is_var && sz_clamped == 1u) {
                                const u16 ubase = local.has_usage_min
                                    ? as<u16>(local.usage_min & 0xFFFFu)
                                    : ((local.usage_count > 0u) ? as<u16>(local.usages[0] & 0xFFFFu) : u16{0u});
                                if (ubase >= 0xE0u && ubase <= 0xE7u) {
                                    push_hid_field(out, HidFieldDesc{
                                        global.report_id, HidFieldKind::KeyModifiers, false, false,
                                        as<u16>(bit_pos), 1u, cnt_clamped, ubase,
                                        global.logical_min, global.logical_max,
                                    });
                                    out.has_keyboard = true;
                                } else if (cnt_clamped >= 8u && ubase <= 0xDFu) {
                                    push_hid_field(out, HidFieldDesc{
                                        global.report_id, HidFieldKind::KeyBitmap, false, false,
                                        as<u16>(bit_pos), 1u, cnt_clamped, ubase,
                                        global.logical_min, global.logical_max,
                                    });
                                    out.has_keyboard = true;
                                }
                            } else if (!is_var && sz_clamped == 8u) {
                                push_hid_field(out, HidFieldDesc{
                                    global.report_id, HidFieldKind::KeyArray, false, false,
                                    as<u16>(bit_pos), 8u, cnt_clamped, 0u,
                                    global.logical_min, global.logical_max,
                                });
                                out.has_keyboard = true;
                            }
                        } else if (is_var) {
                            for (u32 i = 0u; i < global.report_count; ++i) {
                                const u32 full_u = local.usage_at(as<usize>(i), global.usage_page);
                                const u16 upage = as<u16>(full_u >> 16u);
                                const u16 ucode = as<u16>(full_u & 0xFFFFu);
                                const u32 item_bit = bit_pos + i * global.report_size;
                                if (item_bit > 65535u) break;

                                if (upage == 0x01u && (ucode == 0x30u || ucode == 0x31u || ucode == 0x38u)) {
                                    bool* seen = (ucode == 0x30u) ? &cursor.has_x
                                               : (ucode == 0x31u) ? &cursor.has_y
                                                                  : &cursor.has_wheel;
                                    // Keep only the primary (first) contact/axis per Report ID so inactive
                                    // secondary multi-touch finger slots never overwrite Finger 0 coordinates.
                                    if (*seen) continue;
                                    *seen = true;
                                    const HidFieldKind kind = (ucode == 0x30u) ? HidFieldKind::PointerX
                                                            : (ucode == 0x31u) ? HidFieldKind::PointerY
                                                                               : HidFieldKind::Wheel;
                                    push_hid_field(out, HidFieldDesc{
                                        global.report_id, kind, is_rel, is_signed,
                                        as<u16>(item_bit), sz_clamped, 1u, ucode,
                                        global.logical_min, global.logical_max,
                                    });
                                    if (kind == HidFieldKind::PointerX || kind == HidFieldKind::PointerY) {
                                        out.has_pointer = true;
                                        if (!is_rel) {
                                            out.pointer_is_absolute = true;
                                        }
                                    }
                                } else if (upage == 0x0Du && ucode == 0x42u && sz_clamped == 1u) {
                                    if (cursor.has_tip) continue;
                                    cursor.has_tip = true;
                                    push_hid_field(out, HidFieldDesc{
                                        global.report_id, HidFieldKind::TipSwitch, false, false,
                                        as<u16>(item_bit), 1u, 1u, ucode,
                                        global.logical_min, global.logical_max,
                                    });
                                    out.has_pointer = true;
                                }
                            }
                        }
                    }
                    bit_pos += total_bits;
                }
            }
            local.clear();
        }
    }

    out.valid = (out.field_count > 0u) && (out.has_keyboard || out.has_pointer);
    return out.valid;
}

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

    const u8 mods = report8[0];
    StaticArray<u8, 6> cur_keys{};
    for (usize i = 0u; i < 6u; ++i) {
        cur_keys[i] = report8[2u + i];
    }
    // Error rollover (0x01) means report is invalid; preserve state.
    if (cur_keys[0] == 0x01u) {
        return 0u;
    }
    return emit_keyboard_diff(mods, cur_keys, state, out_events, out_text, out_text_len);
}

usize decode_hid_keyboard_report_ex(const HidReportLayout& layout,
                                    ByteRef report,
                                    UsbKeyboardState& state,
                                    MutArrayRef<UsbKeyEvent> out_events,
                                    MutStringRef out_text,
                                    usize& out_text_len) noexcept {
    if (!layout.valid || !layout.has_keyboard) {
        return decode_hid_boot_keyboard_report(report, state, out_events, out_text, out_text_len);
    }
    out_text_len = 0u;
    if (!out_text.empty()) out_text[0] = '\0';
    if (!report.data() || report.empty()) return 0u;

    u8 report_id = 0u;
    ByteRef payload = report;
    if (layout.uses_report_id) {
        report_id = report[0];
        payload = ByteRef(report.data() + 1u, report.size() - 1u);
    }

    bool matched = false;
    u8 mods = state.modifiers;
    StaticArray<u8, 6> cur_keys{};
    usize key_count = 0u;
    bool rollover = false;

    for (u32 fi = 0u; fi < layout.field_count; ++fi) {
        const HidFieldDesc& f = layout.fields[fi];
        if (layout.uses_report_id && f.report_id != report_id) continue;

        if (f.kind == HidFieldKind::KeyModifiers) {
            if (!matched) {
                mods = 0u;
                matched = true;
            }
            for (u8 b = 0u; b < f.report_count; ++b) {
                const u32 usage = as<u32>(f.usage_base) + as<u32>(b);
                if (usage < 0xE0u || usage > 0xE7u) continue;
                const u32 bit = extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset) + as<u32>(b), 1u);
                if (bit != 0u) {
                    mods = as<u8>(mods | as<u8>(u32{1} << (usage - 0xE0u)));
                }
            }
        } else if (f.kind == HidFieldKind::KeyArray) {
            matched = true;
            for (u8 k = 0u; k < f.report_count; ++k) {
                const u8 code = as<u8>(extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset) + as<u32>(k) * 8u, 8u) & 0xFFu);
                if (code == 0x01u) {
                    rollover = true;
                    break;
                }
                if (code >= 0x04u && key_count < 6u && !key_array_contains(cur_keys, code)) {
                    cur_keys[key_count++] = code;
                }
            }
        } else if (f.kind == HidFieldKind::KeyBitmap) {
            matched = true;
            for (u8 b = 0u; b < f.report_count; ++b) {
                const u32 usage = as<u32>(f.usage_base) + as<u32>(b);
                if (usage < 0x04u || usage > 0xDFu) continue;
                const u32 bit = extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset) + as<u32>(b), 1u);
                if (bit != 0u && key_count < 6u && !key_array_contains(cur_keys, as<u8>(usage))) {
                    cur_keys[key_count++] = as<u8>(usage);
                }
            }
        }
    }

    if (!matched || rollover) {
        return 0u;
    }
    return emit_keyboard_diff(mods, cur_keys, state, out_events, out_text, out_text_len);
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

Optional<UsbPointerEvent> decode_hid_pointer_report_ex(const HidReportLayout& layout,
                                                       ByteRef report,
                                                       bool fallback_abs_tablet) noexcept {
    if (!layout.valid || !layout.has_pointer) {
        return decode_hid_pointer_report(report, fallback_abs_tablet);
    }
    if (!report.data() || report.empty()) {
        return kNullOpt;
    }

    u8 report_id = 0u;
    ByteRef payload = report;
    if (layout.uses_report_id) {
        report_id = report[0];
        payload = ByteRef(report.data() + 1u, report.size() - 1u);
    }

    bool matched = false;
    UsbPointerEvent ev{};
    ev.is_absolute = layout.pointer_is_absolute;

    for (u32 fi = 0u; fi < layout.field_count; ++fi) {
        const HidFieldDesc& f = layout.fields[fi];
        if (layout.uses_report_id && f.report_id != report_id) continue;

        switch (f.kind) {
        case HidFieldKind::Buttons: {
            matched = true;
            for (u8 b = 0u; b < f.report_count && b < 8u; ++b) {
                const u32 btn_num = as<u32>(f.usage_base) + as<u32>(b);
                if (btn_num == 0u || btn_num > 8u) continue;
                const u32 pressed = extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset) + as<u32>(b), 1u);
                if (pressed != 0u) {
                    ev.buttons = as<u8>(ev.buttons | as<u8>(u32{1} << (btn_num - 1u)));
                }
            }
            break;
        }
        case HidFieldKind::TipSwitch: {
            matched = true;
            const u32 pressed = extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset), 1u);
            if (pressed != 0u) {
                ev.buttons = as<u8>(ev.buttons | 0x01u);
            }
            break;
        }
        case HidFieldKind::PointerX: {
            matched = true;
            const i32 v = f.is_signed
                ? extract_hid_bits_signed(payload, as<u32>(f.bit_offset), f.bit_size)
                : as<i32>(extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset), f.bit_size));
            if (f.is_relative) {
                ev.dx = clamp_i16(v);
                ev.is_absolute = false;
            } else {
                ev.abs_x = normalize_abs_to_32767(v, f.logical_min, f.logical_max);
                ev.is_absolute = true;
            }
            break;
        }
        case HidFieldKind::PointerY: {
            matched = true;
            const i32 v = f.is_signed
                ? extract_hid_bits_signed(payload, as<u32>(f.bit_offset), f.bit_size)
                : as<i32>(extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset), f.bit_size));
            if (f.is_relative) {
                ev.dy = clamp_i16(v);
                ev.is_absolute = false;
            } else {
                ev.abs_y = normalize_abs_to_32767(v, f.logical_min, f.logical_max);
                ev.is_absolute = true;
            }
            break;
        }
        case HidFieldKind::Wheel: {
            matched = true;
            const i32 v = f.is_signed
                ? extract_hid_bits_signed(payload, as<u32>(f.bit_offset), f.bit_size)
                : as<i32>(extract_hid_bits_unsigned(payload, as<u32>(f.bit_offset), f.bit_size));
            ev.wheel = clamp_i8(v);
            break;
        }
        default:
            break;
        }
    }

    if (!matched) {
        return kNullOpt;
    }
    return ev;
}

#if defined(KEEL_FREESTANDING)

bool fetch_hid_report_descriptor(XhciController& xhci,
                                 u8 slot_id,
                                 u8 iface_num,
                                 u16 hint_len,
                                 HidReportLayout& out_layout) noexcept {
    out_layout = HidReportLayout{};
    if (slot_id == 0u) return false;
    u16 req_len = (hint_len > 0u) ? hint_len : u16{256u};
    if (req_len > 1024u) req_len = 1024u;
    u8 raw[1024]{};
    const UsbSetupPacket get_desc{
        0x81u, 0x06u, 0x2200u, as<u16>(iface_num), req_len,
    };
    const auto r = xhci.control_transfer(slot_id, get_desc, MutByteRef(raw, as<usize>(req_len)), {}, 500u);
    if (r.is_err() || r.value() < 2u) {
        return false;
    }
    return parse_hid_report_descriptor(ByteRef(raw, r.value()), out_layout);
}

Error UsbHidKeyboard::init(PageBitmapAllocator& pages,
                           XhciController& xhci,
                           const UsbDeviceRecord& dev,
                           const UsbInterfaceAltInfo* iface_override,
                           const HidReportLayout* layout_override) noexcept {
    shutdown();
    const UsbInterfaceAltInfo* kbd = iface_override;
    if (!kbd) {
        kbd = dev.active_config.find_class_alt(0x03u, 0x01u, 0x01u);
    }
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

    HidReportLayout parsed{};
    if (layout_override && layout_override->valid) {
        parsed = *layout_override;
    } else {
        keel::discard(fetch_hid_report_descriptor(xhci, dev.slot_id, kbd->iface_num, kbd->hid_report_desc_len, parsed));
    }

    // Use native Report Protocol (1) when a valid HID Report Descriptor was parsed;
    // fall back to Boot Protocol (0) only on Boot-subclass interfaces without a parsed descriptor.
    if (parsed.valid && parsed.has_keyboard) {
        if (kbd->subclass == 0x01u) {
            const UsbSetupPacket set_report_proto{0x21u, 0x0Bu, 1u, as<u16>(kbd->iface_num), 0u};
            keel::discard(xhci.control_transfer(dev.slot_id, set_report_proto, {}, {}, 500u));
        }
    } else if (kbd->subclass == 0x01u) {
        const UsbSetupPacket set_boot_proto{0x21u, 0x0Bu, 0u, as<u16>(kbd->iface_num), 0u};
        keel::discard(xhci.control_transfer(dev.slot_id, set_boot_proto, {}, {}, 500u));
    }
    const UsbSetupPacket set_idle{0x21u, 0x0Au, 0u, as<u16>(kbd->iface_num), 0u};
    keel::discard(xhci.control_transfer(dev.slot_id, set_idle, {}, {}, 500u));

    m_xhci = &xhci;
    m_slot_id = dev.slot_id;
    m_iface_num = kbd->iface_num;
    m_ep_in = ep->addr;
    m_mps = (ep->max_packet_size > 64u) ? 64u : ep->max_packet_size;
    m_dma = keel::move(dma_r.value());
    mem_set(m_dma.virt(), 0, m_dma.size_bytes());
    m_state = UsbKeyboardState{};
    m_layout = parsed;
    m_ptr_head = 0u;
    m_ptr_count = 0u;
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
    m_iface_num = 0u;
    m_ep_in = 0u;
    m_layout = HidReportLayout{};
    m_ptr_head = 0u;
    m_ptr_count = 0u;
    m_initialized = false;
    m_head = 0u;
    m_in_flight = 0u;
    m_slot_trb_phys.fill(0u);
}

void UsbHidKeyboard::push_companion_pointer(const UsbPointerEvent& ev) noexcept {
    if (m_ptr_count == as<u8>(kCompanionPointerQueueSize)) {
        // Drop oldest sample so live pointer motion remains responsive.
        m_ptr_head = as<u8>((as<usize>(m_ptr_head) + 1u) % kCompanionPointerQueueSize);
        --m_ptr_count;
    }
    const usize tail = (as<usize>(m_ptr_head) + as<usize>(m_ptr_count)) % kCompanionPointerQueueSize;
    m_ptr_queue[tail] = ev;
    ++m_ptr_count;
}

Optional<UsbPointerEvent> UsbHidKeyboard::pop_companion_pointer() noexcept {
    if (m_ptr_count == 0u) {
        return kNullOpt;
    }
    const UsbPointerEvent ev = m_ptr_queue[m_ptr_head];
    m_ptr_head = as<u8>((as<usize>(m_ptr_head) + 1u) % kCompanionPointerQueueSize);
    --m_ptr_count;
    return ev;
}

usize UsbHidKeyboard::poll(MutArrayRef<UsbKeyEvent> out_events) noexcept {
    if (!m_initialized || !m_xhci || m_in_flight == 0u) return 0u;
    usize total_events = 0u;
    const u32 min_bytes = m_layout.valid ? 1u : 8u;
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

        if (comp.ok() && comp.actual_bytes >= min_bytes) {
            dma_rmb();
            const ByteRef pkt(m_dma.virt() + slot * kSlotStride, as<usize>(comp.actual_bytes));
            char text_buf[32]{};
            usize text_len = 0u;
            const MutArrayRef<UsbKeyEvent> rem = out_events.empty()
                ? MutArrayRef<UsbKeyEvent>{}
                : MutArrayRef<UsbKeyEvent>(out_events.data() + total_events, out_events.size() - total_events);
            const usize count = decode_hid_keyboard_report_ex(
                m_layout,
                pkt,
                m_state,
                rem,
                MutStringRef(text_buf, sizeof(text_buf)),
                text_len
            );
            if (m_console && text_len > 0u) {
                m_console->push_input(StringRef(text_buf, text_len));
            }
            if (m_layout.valid && m_layout.has_pointer && (!m_layout.uses_report_id || count == 0u)) {
                if (auto ptr_ev = decode_hid_pointer_report_ex(m_layout, pkt, m_layout.pointer_is_absolute)) {
                    push_companion_pointer(*ptr_ev);
                }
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
                          const UsbDeviceRecord& dev,
                          const UsbInterfaceAltInfo* iface_override,
                          const HidReportLayout* layout_override) noexcept {
    shutdown();
    const UsbInterfaceAltInfo* ptr = iface_override;
    if (!ptr) {
        ptr = dev.active_config.find_class_alt(0x03u, 0x01u, 0x02u);
    }
    if (!ptr) {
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

    HidReportLayout parsed{};
    if (layout_override && layout_override->valid) {
        parsed = *layout_override;
    } else {
        keel::discard(fetch_hid_report_descriptor(xhci, dev.slot_id, ptr->iface_num, ptr->hid_report_desc_len, parsed));
    }

    // Prefer native Report Protocol (1) whenever a valid HID Report Descriptor is parsed
    // (supports QEMU usb-tablet, 16-bit gaming mice, touchscreens, composite Report IDs).
    // Only fall back to Boot Protocol (0) if no pointer Report Descriptor could be parsed.
    if (parsed.valid && parsed.has_pointer) {
        if (ptr->subclass == 0x01u) {
            const UsbSetupPacket set_report_proto{0x21u, 0x0Bu, 1u, as<u16>(ptr->iface_num), 0u};
            keel::discard(xhci.control_transfer(dev.slot_id, set_report_proto, {}, {}, 500u));
        }
    } else if (ptr->subclass == 0x01u && ptr->protocol == 0x02u) {
        const UsbSetupPacket set_boot_proto{0x21u, 0x0Bu, 0u, as<u16>(ptr->iface_num), 0u};
        keel::discard(xhci.control_transfer(dev.slot_id, set_boot_proto, {}, {}, 500u));
    }
    const UsbSetupPacket set_idle{0x21u, 0x0Au, 0u, as<u16>(ptr->iface_num), 0u};
    keel::discard(xhci.control_transfer(dev.slot_id, set_idle, {}, {}, 500u));

    m_xhci = &xhci;
    m_slot_id = dev.slot_id;
    m_iface_num = ptr->iface_num;
    m_ep_in = ep->addr;
    m_mps = (ep->max_packet_size > 64u) ? 64u : ep->max_packet_size;
    m_layout = parsed;
    m_is_absolute = parsed.valid && parsed.has_pointer ? parsed.pointer_is_absolute : false;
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
    m_iface_num = 0u;
    m_ep_in = 0u;
    m_layout = HidReportLayout{};
    m_is_absolute = false;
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
    const u32 min_bytes = (m_layout.valid && m_layout.has_pointer) ? 1u : 3u;
    if (comp.ok() && comp.actual_bytes >= min_bytes) {
        dma_rmb();
        ev = decode_hid_pointer_report_ex(
            m_layout,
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
