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
    // ACPI 2.0+ FADT ("FACP"): Flags at offset 112 (bit 10 = RESET_REG_SUP),
    // ResetReg GAS at offset 116 (12 bytes), ResetValue at offset 128.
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
        }
    }

    return info;
}

} // namespace keel::bare
