#include "keel/bare/amd_display.h"

namespace keel::bare {

namespace {

[[nodiscard]] inline u16 amd_le16(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8));
}

[[nodiscard]] inline u32 amd_le32(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8) |
           (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] constexpr AmdDisplayArch arch_from_dcn_version(u8 major, u8 minor) noexcept {
    if (major == 1u) return AmdDisplayArch::Dcn1_0;
    if (major == 2u) return (minor >= 1u) ? AmdDisplayArch::Dcn2_1 : AmdDisplayArch::Dcn2_0;
    if (major == 3u) {
        if (minor >= 5u) return AmdDisplayArch::Dcn3_5;
        if (minor >= 1u) return AmdDisplayArch::Dcn3_1;
        return AmdDisplayArch::Dcn3_0;
    }
    return AmdDisplayArch::Unknown;
}

[[nodiscard]] constexpr StringRef dcn_arch_name(AmdDisplayArch arch) noexcept {
    switch (arch) {
        case AmdDisplayArch::Dce11: return "AMD DCE 11";
        case AmdDisplayArch::Dce12: return "AMD DCE 12";
        case AmdDisplayArch::Dcn1_0: return "AMD DCN 1.0";
        case AmdDisplayArch::Dcn2_0: return "AMD DCN 2.0";
        case AmdDisplayArch::Dcn2_1: return "AMD DCN 2.1";
        case AmdDisplayArch::Dcn3_0: return "AMD DCN 3.0";
        case AmdDisplayArch::Dcn3_1: return "AMD DCN 3.1";
        case AmdDisplayArch::Dcn3_5: return "AMD DCN 3.5";
        case AmdDisplayArch::Unknown: return "AMD Unknown";
    }
    return "AMD Unknown";
}

// AMD hardware block IDs in IP_DISCOVERY table
constexpr u16 kAmdHwIdDcn = 12u;
constexpr u16 kAmdHwIdDce = 1u;

struct AmdPciEntry {
    u16 device_id;
    AmdDisplayArch arch;
    u8 major;
    u8 minor;
    u8 rev;
    StringRef name;
};

constexpr AmdPciEntry kAmdPciTable[] = {
    // Polaris (DCE 11)
    {0x67DFu, AmdDisplayArch::Dce11, 11u, 0u, 0u, "AMD Radeon Polaris (DCE 11)"},
    {0x67EFu, AmdDisplayArch::Dce11, 11u, 0u, 0u, "AMD Radeon Polaris 11 (DCE 11)"},
    // Vega (DCE 12)
    {0x687Fu, AmdDisplayArch::Dce12, 12u, 0u, 0u, "AMD Radeon Vega (DCE 12)"},
    {0x66AFu, AmdDisplayArch::Dce12, 12u, 0u, 0u, "AMD Radeon VII (DCE 12)"},
    // Raven / Picasso (DCN 1.0)
    {0x15DDu, AmdDisplayArch::Dcn1_0, 1u, 0u, 0u, "AMD Ryzen Raven (DCN 1.0)"},
    {0x15D8u, AmdDisplayArch::Dcn1_0, 1u, 0u, 0u, "AMD Ryzen Picasso (DCN 1.0)"},
    // Navi 10 (DCN 2.0)
    {0x731Fu, AmdDisplayArch::Dcn2_0, 2u, 0u, 0u, "AMD Radeon RX 5700 (DCN 2.0)"},
    // Renoir / Cezanne (DCN 2.1)
    {0x1636u, AmdDisplayArch::Dcn2_1, 2u, 1u, 0u, "AMD Ryzen Renoir (DCN 2.1)"},
    {0x1638u, AmdDisplayArch::Dcn2_1, 2u, 1u, 0u, "AMD Ryzen Cezanne (DCN 2.1)"},
    // Navi 21 / 23 (DCN 3.0)
    {0x73BFu, AmdDisplayArch::Dcn3_0, 3u, 0u, 0u, "AMD Radeon RX 6800/6900 (DCN 3.0)"},
    {0x73FFu, AmdDisplayArch::Dcn3_0, 3u, 0u, 0u, "AMD Radeon RX 6600 (DCN 3.0)"},
    // Rembrandt / Phoenix (DCN 3.1)
    {0x1681u, AmdDisplayArch::Dcn3_1, 3u, 1u, 5u, "AMD Ryzen Rembrandt (DCN 3.1)"},
    {0x15BFu, AmdDisplayArch::Dcn3_1, 3u, 1u, 4u, "AMD Ryzen Phoenix (DCN 3.1)"},
    // Navi 31 / 33 (DCN 3.2 -> DCN 3.1 class register layout)
    {0x744Cu, AmdDisplayArch::Dcn3_1, 3u, 2u, 0u, "AMD Radeon RX 7900 (DCN 3.2)"},
    {0x7480u, AmdDisplayArch::Dcn3_1, 3u, 2u, 1u, "AMD Radeon RX 7600 (DCN 3.2)"},
    // Strix Point (DCN 3.5)
    {0x150Eu, AmdDisplayArch::Dcn3_5, 3u, 5u, 0u, "AMD Ryzen Strix (DCN 3.5)"},
};

} // namespace

Result<AmdIpDiscoveryInfo> parse_amd_ip_discovery(ByteRef blob) noexcept {
    // Compact binary header:
    //   [0..3]  signature = 0x53445049 ("IPDS")
    //   [4..5]  version (u16)
    //   [6..7]  table_size (u16)
    //   [8..11] id (u32)
    //   [12..13] checksum (u16)
    //   [14..15] num_ips (u16)
    // Followed by `num_ips` records:
    //   [0..1]  hw_id (u16)
    //   [2]     instance (u8)
    //   [3]     num_base_addresses (u8)
    //   [4]     major (u8)
    //   [5]     minor (u8)
    //   [6]     rev (u8)
    //   [7]     reserved (u8)
    //   [8..]   base_address[num_base_addresses] (u32 dword offsets)
    if (!blob.data() || blob.size() < 16u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u8* p = blob.data();
    if (amd_le32(p) != kAmdIpdsSignature) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const usize tbl_size = as<usize>(amd_le16(p + 6u));
    const usize num_ips = as<usize>(amd_le16(p + 14u));
    if (tbl_size < 16u || tbl_size > blob.size()) {
        return Error{ErrorCode::InvalidData, 0};
    }

    AmdIpDiscoveryInfo out{};
    out.from_ipds_table = true;
    usize off = 16u;
    for (usize i = 0u; i < num_ips; ++i) {
        if (off + 8u > tbl_size) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const u16 hw_id = amd_le16(p + off);
        const usize n_base = as<usize>(p[off + 3u]);
        const u8 maj = p[off + 4u];
        const u8 min = p[off + 5u];
        const u8 rev = p[off + 6u];
        off += 8u;
        if (n_base > 16u || off + n_base * 4u > tbl_size) {
            return Error{ErrorCode::InvalidData, 0};
        }
        if (hw_id == kAmdHwIdDcn || hw_id == kAmdHwIdDce) {
            out.dcn_major = maj;
            out.dcn_minor = min;
            out.dcn_rev = rev;
            out.arch = (hw_id == kAmdHwIdDcn)
                           ? arch_from_dcn_version(maj, min)
                           : ((maj >= 12u) ? AmdDisplayArch::Dce12 : AmdDisplayArch::Dce11);
            out.name = dcn_arch_name(out.arch);
            const usize copy_n = (n_base < 6u) ? n_base : 6u;
            for (usize b = 0u; b < copy_n; ++b) {
                out.dce_base_dword_off[b] = amd_le32(p + off + b * 4u);
            }
            out.segment_count = copy_n;
        }
        off += n_base * 4u;
    }

    if (out.arch == AmdDisplayArch::Unknown) {
        return Error{ErrorCode::NotFound, 0};
    }
    return out;
}

Optional<AmdIpDiscoveryInfo> classify_amd_gpu_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x1002u) return kNullOpt;
    for (const auto& e : kAmdPciTable) {
        if (e.device_id == device_id) {
            AmdIpDiscoveryInfo info{};
            info.arch = e.arch;
            info.dcn_major = e.major;
            info.dcn_minor = e.minor;
            info.dcn_rev = e.rev;
            info.from_ipds_table = false;
            info.name = e.name;
            return info;
        }
    }
    return kNullOpt;
}

} // namespace keel::bare
