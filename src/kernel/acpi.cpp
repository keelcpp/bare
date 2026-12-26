#include "keel/bare/acpi.h"
#include "keel/memory.h"
#include "keel/string.h"

namespace keel::bare {

namespace {

constexpr usize kSdtHeaderBytes = 36u;

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8);
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8) |
           (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] u64 read_le64(const u8* p) noexcept {
    return as<u64>(read_le32(p)) | (as<u64>(read_le32(p + 4u)) << 32);
}

[[nodiscard]] bool checksum_valid(ByteRef bytes) noexcept {
    u8 sum = 0u;
    for (usize i = 0u; i < bytes.size(); ++i) {
        sum = as<u8>(sum + bytes[i]);
    }
    return sum == 0u;
}

[[nodiscard]] StringRef sdt_signature(ByteRef table) noexcept {
    if (table.size() < 4u) return {};
    return StringRef(reinterpret_cast<const char*>(table.data()), 4u);
}

[[nodiscard]] ByteRef read_verified_sdt(AcpiTableReader read_phys, u64 phys_addr) noexcept {
    if (phys_addr == 0u) return {};
    const ByteRef hdr = read_phys(phys_addr, kSdtHeaderBytes);
    if (hdr.size() < kSdtHeaderBytes || !hdr.data()) return {};
    const usize length = as<usize>(read_le32(hdr.data() + 4u));
    if (length < kSdtHeaderBytes) return {};
    const ByteRef full = read_phys(phys_addr, length);
    if (full.size() < length || !full.data()) return {};
    if (!checksum_valid(ByteRef(full.data(), length))) return {};
    return ByteRef(full.data(), length);
}

void parse_madt(ByteRef tbl, AcpiInfo& out) noexcept {
    if (tbl.size() < 44u) return;
    out.lapic_phys = as<u64>(read_le32(tbl.data() + 36u));
    usize pos = 44u;
    while (pos + 2u <= tbl.size()) {
        const u8 entry_type = tbl[pos + 0u];
        const usize entry_len = as<usize>(tbl[pos + 1u]);
        if (entry_len < 2u || entry_len > tbl.size() - pos) {
            break;
        }
        const u8* e = tbl.data() + pos;
        if (entry_type == 0u && entry_len >= 8u) {
            // Processor Local APIC
            const u32 apic_id = as<u32>(e[3]);
            const u32 flags = read_le32(e + 4u);
            if ((flags & 0x3u) != 0u) {
                if (out.cpu_count < AcpiInfo::kMaxCpus) {
                    out.apic_ids[out.cpu_count] = apic_id;
                }
                ++out.cpu_count;
            }
        } else if (entry_type == 1u && entry_len >= 12u) {
            // I/O APIC
            if (out.ioapic_phys == 0u) {
                out.ioapic_phys = as<u64>(read_le32(e + 4u));
            }
        } else if (entry_type == 2u && entry_len >= 10u) {
            // Interrupt Source Override (ISA IRQ -> GSI + polarity/trigger flags)
            if (out.iso_count < AcpiInfo::kMaxIsos) {
                AcpiIsoEntry iso{};
                iso.bus_irq = e[3];
                iso.gsi = read_le32(e + 4u);
                iso.flags = read_le16(e + 8u);
                out.isos[out.iso_count++] = iso;
            }
        } else if (entry_type == 5u && entry_len >= 12u) {
            // Local APIC Address Override (64-bit)
            out.lapic_phys = read_le64(e + 4u);
        } else if (entry_type == 9u && entry_len >= 16u) {
            // Processor Local x2APIC
            const u32 x2apic_id = read_le32(e + 4u);
            const u32 flags = read_le32(e + 8u);
            if ((flags & 0x3u) != 0u) {
                if (out.cpu_count < AcpiInfo::kMaxCpus) {
                    out.apic_ids[out.cpu_count] = x2apic_id;
                }
                ++out.cpu_count;
            }
        }
        pos += entry_len;
    }
}

void parse_mcfg(ByteRef tbl, AcpiInfo& out) noexcept {
    // Header (36B) + Reserved (8B) + Allocation entries (16B each)
    if (tbl.size() < 44u + 16u) return;
    const u8* e = tbl.data() + 44u;
    out.pcie_ecam_phys = read_le64(e + 0u);
    out.pcie_segment = read_le16(e + 8u);
    out.pcie_bus_start = e[10];
    out.pcie_bus_end = e[11];
}

void parse_hpet(ByteRef tbl, AcpiInfo& out) noexcept {
    // Base Address GAS starts at offset 40 (12 bytes): [0] space_id, [4..11] address
    if (tbl.size() < 56u) return;
    const u8 address_space_id = tbl[40];
    if (address_space_id == 0u) {
        out.hpet_phys = read_le64(tbl.data() + 44u);
    }
}

void parse_fadt(ByteRef tbl, AcpiInfo& out) noexcept {
    // ACPI 1.0/2.0+ FADT ("FACP"):
    //   [40..43] DSDT (32-bit), [48..51] SMI_CMD, [52] ACPI_ENABLE,
    //   [64..67] PM1a_CNT_BLK, [68..71] PM1b_CNT_BLK,
    //   [112..115] Flags (bit 10 = RESET_REG_SUP), [116..127] ResetReg GAS, [128] ResetValue,
    //   [140..147] X_DSDT (64-bit), [172..183] X_PM1a_CNT_BLK GAS, [184..195] X_PM1b_CNT_BLK GAS.
    if (tbl.size() >= 72u) {
        out.dsdt_phys = as<u64>(read_le32(tbl.data() + 40u));
        out.smi_cmd_port = read_le32(tbl.data() + 48u);
        out.acpi_enable_val = tbl[52];
        out.pm1a_cnt_blk = read_le32(tbl.data() + 64u);
        out.pm1b_cnt_blk = read_le32(tbl.data() + 68u);
    }
    if (tbl.size() >= 148u) {
        const u64 x_dsdt = read_le64(tbl.data() + 140u);
        if (x_dsdt != 0u) {
            out.dsdt_phys = x_dsdt;
        }
    }
    if (tbl.size() >= 184u) {
        if (tbl[172] == 1u) {
            const u64 x_pm1a = read_le64(tbl.data() + 176u);
            if (x_pm1a != 0u) out.pm1a_cnt_blk = as<u32>(x_pm1a);
        }
    }
    if (tbl.size() >= 196u) {
        if (tbl[184] == 1u) {
            const u64 x_pm1b = read_le64(tbl.data() + 188u);
            if (x_pm1b != 0u) out.pm1b_cnt_blk = as<u32>(x_pm1b);
        }
    }
    if (tbl.size() < 129u) return;
    const u32 flags = read_le32(tbl.data() + 112u);
    if ((flags & (u32{1} << 10)) == 0u) return;
    const u8 space = tbl[116];
    const u8 bit_width = tbl[117];
    const u8 bit_offset = tbl[118];
    const u64 addr = read_le64(tbl.data() + 120u);
    const u8 val = tbl[128];
    if (addr != 0u && bit_offset == 0u && (space == 0u || space == 1u)) {
        out.has_reset_reg = true;
        out.reset_reg_space = space;
        out.reset_reg_bit_width = bit_width;
        out.reset_reg_addr = addr;
        out.reset_value = val;
    }
}

[[nodiscard]] bool decode_aml_int(const u8* p, usize avail, usize& consumed, u16& out_val) noexcept {
    if (avail == 0u) return false;
    const u8 op = p[0];
    if (op == 0x00u) { consumed = 1u; out_val = 0u; return true; } // ZeroOp
    if (op == 0x01u) { consumed = 1u; out_val = 1u; return true; } // OneOp
    if (op == 0x0Au && avail >= 2u) { consumed = 2u; out_val = as<u16>(p[1]); return true; } // BytePrefix
    if (op == 0x0Bu && avail >= 3u) { consumed = 3u; out_val = read_le16(p + 1u); return true; } // WordPrefix
    return false;
}

void scan_aml_s5(ByteRef tbl, AcpiInfo& out) noexcept {
    if (out.has_s5 || tbl.size() < kSdtHeaderBytes + 8u) return;
    const u8* base = tbl.data() + kSdtHeaderBytes;
    const usize len = tbl.size() - kSdtHeaderBytes;
    for (usize i = 0u; i + 8u < len; ++i) {
        if (base[i] != '_' || base[i + 1u] != 'S' || base[i + 2u] != '5' || base[i + 3u] != '_') {
            continue;
        }
        usize p = i + 4u;
        if (p >= len || base[p] != 0x12u) { // PackageOp
            continue;
        }
        ++p;
        if (p >= len) continue;
        // Decode AML PkgLength (1..4 bytes: top 2 bits of byte 0 = extra bytes count)
        const usize extra = as<usize>((base[p] >> 6) & 0x3u);
        p += 1u + extra;
        if (p + 2u > len) continue;
        const u8 num_elems = base[p++];
        if (num_elems < 2u) continue;
        usize c0 = 0u;
        u16 typa = 0u;
        if (!decode_aml_int(base + p, len - p, c0, typa)) continue;
        p += c0;
        usize c1 = 0u;
        u16 typb = 0u;
        if (!decode_aml_int(base + p, len - p, c1, typb)) continue;
        out.has_s5 = true;
        out.s5_slp_typa = as<u8>(typa & 0x7u);
        out.s5_slp_typb = as<u8>(typb & 0x7u);
        return;
    }
}

void scan_aml_i2c_hid(ByteRef tbl, AcpiInfo& out) noexcept {
    // Microsoft HID-over-I2C _DSM UUID: 3CDFF6F7-4267-4555-AD05-B30A3D8938DE
    static constexpr u8 kMsftI2cHidUuid[16] = {
        0xF7u, 0xF6u, 0xDFu, 0x3Cu, 0x67u, 0x42u, 0x55u, 0x45u,
        0xADu, 0x05u, 0xB3u, 0x0Au, 0x3Du, 0x89u, 0x38u, 0xDEu,
    };
    if (tbl.size() < kSdtHeaderBytes + 20u) return;
    const u8* base = tbl.data() + kSdtHeaderBytes;
    const usize len = tbl.size() - kSdtHeaderBytes;

    for (usize i = 0u; i + 20u <= len && out.i2c_hid_count < AcpiInfo::kMaxI2cHid; ++i) {
        // I2cSerialBusV2 large resource descriptor: tag=0x8E, type_id=0x01 (I2C)
        if (base[i] != 0x8Eu) continue;
        const usize desc_len = as<usize>(read_le16(base + i + 1u));
        if (desc_len < 16u || i + 3u + desc_len > len) continue;
        const u8* d = base + i;
        if (d[5] != 0x01u) continue; // SerialBusType == I2C (1)
        const u16 slave_addr = read_le16(d + 16u);
        if (slave_addr < 0x08u || slave_addr > 0x77u) continue;

        // Check nearby window for Microsoft HID-over-I2C _DSM UUID
        const usize win_lo = (i > 512u) ? (i - 512u) : 0u;
        const usize win_hi = (i + 512u < len) ? (i + 512u) : len;
        bool has_uuid = false;
        u16 hid_reg = 0x0001u;
        for (usize j = win_lo; j + 16u <= win_hi; ++j) {
            if (mem_cmp(base + j, kMsftI2cHidUuid, 16u) == 0) {
                has_uuid = true;
                // Heuristic: look ahead up to 48 bytes for Return(0x0020) or Return(0x0001)
                const usize ah_hi = (j + 64u < len) ? (j + 64u) : len;
                for (usize k = j + 16u; k + 2u <= ah_hi; ++k) {
                    if (base[k] == 0xA4u) { // ReturnOp
                        usize cons = 0u;
                        u16 val = 0u;
                        if (decode_aml_int(base + k + 1u, len - (k + 1u), cons, val) &&
                            (val == 0x0001u || val == 0x0020u || val == 0x0010u)) {
                            hid_reg = val;
                            break;
                        }
                    }
                }
                break;
            }
        }
        if (!has_uuid) continue;

        // Deduplicate by slave_addr
        bool dup = false;
        for (u32 e = 0u; e < out.i2c_hid_count; ++e) {
            if (out.i2c_hid_entries[e].slave_addr == slave_addr) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        AcpiI2cHidEntry entry{};
        entry.slave_addr = slave_addr;
        entry.hid_desc_reg = hid_reg;
        out.i2c_hid_entries[out.i2c_hid_count++] = entry;
    }
}

} // namespace

Result<AcpiInfo> parse_acpi_tables(u64 rsdp_phys, AcpiTableReader read_phys) noexcept {
    if (rsdp_phys == 0u || !read_phys) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const ByteRef rsdp_v1 = read_phys(rsdp_phys, 20u);
    if (rsdp_v1.size() < 20u || !rsdp_v1.data()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const StringRef sig(reinterpret_cast<const char*>(rsdp_v1.data()), 8u);
    if (sig != "RSD PTR " || !checksum_valid(ByteRef(rsdp_v1.data(), 20u))) {
        return Error{ErrorCode::InvalidData, 0};
    }

    AcpiInfo info{};
    info.revision = rsdp_v1[15];
    u64 root_phys = 0u;
    bool is_xsdt = false;

    if (info.revision >= 2u) {
        const ByteRef rsdp_v2 = read_phys(rsdp_phys, 36u);
        if (rsdp_v2.size() < 36u || !rsdp_v2.data()) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const usize ext_len = as<usize>(read_le32(rsdp_v2.data() + 20u));
        if (ext_len < 36u) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const ByteRef rsdp_ext = read_phys(rsdp_phys, ext_len);
        if (rsdp_ext.size() < ext_len || !checksum_valid(ByteRef(rsdp_ext.data(), ext_len))) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const u64 xsdt = read_le64(rsdp_ext.data() + 24u);
        if (xsdt != 0u) {
            root_phys = xsdt;
            is_xsdt = true;
        }
    }
    if (root_phys == 0u) {
        root_phys = as<u64>(read_le32(rsdp_v1.data() + 16u));
        is_xsdt = false;
    }

    const ByteRef root_tbl = read_verified_sdt(read_phys, root_phys);
    if (root_tbl.empty()) {
        return Error{ErrorCode::InvalidData, 0};
    }

    const usize entry_size = is_xsdt ? 8u : 4u;
    const usize payload_bytes = root_tbl.size() - kSdtHeaderBytes;
    const usize entry_count = payload_bytes / entry_size;

    for (usize i = 0u; i < entry_count; ++i) {
        const u8* ep = root_tbl.data() + kSdtHeaderBytes + i * entry_size;
        const u64 tbl_phys = is_xsdt ? read_le64(ep) : as<u64>(read_le32(ep));
        const ByteRef tbl = read_verified_sdt(read_phys, tbl_phys);
        if (tbl.empty()) continue;

        const StringRef tbl_sig = sdt_signature(tbl);
        if (tbl_sig == "APIC") {
            parse_madt(tbl, info);
        } else if (tbl_sig == "MCFG") {
            parse_mcfg(tbl, info);
        } else if (tbl_sig == "HPET") {
            parse_hpet(tbl, info);
        } else if (tbl_sig == "FACP") {
            parse_fadt(tbl, info);
        } else if (tbl_sig == "SSDT") {
            scan_aml_s5(tbl, info);
            scan_aml_i2c_hid(tbl, info);
        }
    }

    if (info.dsdt_phys != 0u) {
        const ByteRef dsdt = read_verified_sdt(read_phys, info.dsdt_phys);
        if (!dsdt.empty()) {
            scan_aml_s5(dsdt, info);
            scan_aml_i2c_hid(dsdt, info);
        }
    }

    return info;
}

} // namespace keel::bare
