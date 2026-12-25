#include "keel/bare/fdt.h"
#include "keel/memory.h"
#include "keel/string.h"

namespace keel::bare {

namespace {

constexpr u32 kFdtMagic = 0xD00DFEEDu;
constexpr usize kFdtHeaderBytes = 40u;

constexpr u32 kFdtBeginNode = 0x00000001u;
constexpr u32 kFdtEndNode = 0x00000002u;
constexpr u32 kFdtProp = 0x00000003u;
constexpr u32 kFdtNop = 0x00000004u;
constexpr u32 kFdtEnd = 0x00000009u;

[[nodiscard]] u32 read_be32(const u8* p) noexcept {
    return (as<u32>(p[0]) << 24) |
           (as<u32>(p[1]) << 16) |
           (as<u32>(p[2]) << 8) |
           as<u32>(p[3]);
}

[[nodiscard]] u64 read_be_cells(const u8* p, u32 cells) noexcept {
    u64 val = 0u;
    for (u32 i = 0u; i < cells; ++i) {
        val = (val << 32) | as<u64>(read_be32(p + as<usize>(i) * 4u));
    }
    return val;
}

[[nodiscard]] usize align4(usize v) noexcept {
    return (v + 3u) & ~usize{3u};
}

[[nodiscard]] bool compat_list_contains(ByteRef prop_val, StringRef target) noexcept {
    usize pos = 0u;
    while (pos < prop_val.size()) {
        usize end = pos;
        while (end < prop_val.size() && prop_val[end] != 0u) {
            ++end;
        }
        const StringRef entry(reinterpret_cast<const char*>(prop_val.data() + pos), end - pos);
        if (entry == target) return true;
        pos = (end < prop_val.size()) ? (end + 1u) : end;
    }
    return false;
}

[[nodiscard]] bool prop_string_eq(ByteRef prop_val, StringRef target) noexcept {
    usize len = 0u;
    while (len < prop_val.size() && prop_val[len] != 0u) {
        ++len;
    }
    return StringRef(reinterpret_cast<const char*>(prop_val.data()), len) == target;
}

[[nodiscard]] bool isa_string_has_ext(ByteRef prop_val, StringRef ext) noexcept {
    usize len = 0u;
    while (len < prop_val.size() && prop_val[len] != 0u) {
        ++len;
    }
    const StringRef isa(reinterpret_cast<const char*>(prop_val.data()), len);
    usize pos = 0u;
    while (pos < isa.size()) {
        usize end = pos;
        while (end < isa.size() && isa[end] != '_') {
            ++end;
        }
        const StringRef tok = isa.substr(pos, end - pos);
        if (tok.equals_ignore_ascii_case(ext)) {
            return true;
        }
        pos = (end < isa.size()) ? (end + 1u) : end;
    }
    return false;
}

[[nodiscard]] StringRef read_cstr_bounded(ByteRef strings, u32 offset) noexcept {
    if (as<usize>(offset) >= strings.size()) return {};
    const usize start = as<usize>(offset);
    usize end = start;
    while (end < strings.size() && strings[end] != 0u) {
        ++end;
    }
    return StringRef(reinterpret_cast<const char*>(strings.data() + start), end - start);
}

struct NodeState {
    u32 addr_cells = 2u;
    u32 size_cells = 1u;
    bool in_cpus_branch = false;
    bool is_reserved_mem_root = false;
    bool in_reserved_mem_branch = false;
    bool is_memory = false;
    bool is_cpu = false;
    bool is_cpus_root = false;
    bool is_cpu_intc = false;
    bool is_pl011 = false;
    bool is_ns16550a = false;
    bool is_sifive_test = false;
    bool is_ged_syscon = false;
    bool is_chosen = false;
    bool is_fw_cfg = false;
    bool is_pcie_ecam = false;
    bool is_virtio_mmio = false;
    bool is_gic_v2 = false;
    bool is_gic_v2m = false;
    bool is_plic = false;
    bool is_imsic = false;
    bool is_pch_pic = false;
    bool is_pch_msi = false;
    bool is_psci = false;
    bool is_bcm_mbox = false;
    bool is_bcm_hvs = false;
    bool is_bcm_pv = false;
    bool is_bcm_v3d = false;
    bool is_bcm_2712 = false;
    bool is_rk_vop2 = false;
    bool is_rk_pmu = false;
    bool is_rk_cru = false;
    bool is_rk_3588 = false;
    bool is_mali_bifrost = false;
    bool is_mali_valhall_csf = false;
    PsciMethod psci_method = PsciMethod::None;
    CpuEnableMethod cpu_enable_method = CpuEnableMethod::Unknown;
    u64 cpu_release_addr = 0u;
    u32 cpu_intc_phandle = 0u;
    u32 imsic_num_ids = 0u;
    u32 msi_base_vec = 0u;
    u32 msi_num_vecs = 0u;
    bool has_reg = false;
    u64 reg_base = 0u;
    u64 reg_size = 0u;
    ByteRef raw_reg{};
    ByteRef raw_ranges{};
    ByteRef raw_irq_ext{};
};

} // namespace

Result<usize> fdt_total_size(const void* header_ptr) noexcept {
    if (!header_ptr) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const auto* p = static_cast<const u8*>(header_ptr);
    if (read_be32(p + 0u) != kFdtMagic) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const usize total_size = as<usize>(read_be32(p + 4u));
    const u32 version = read_be32(p + 20u);
    if (total_size < kFdtHeaderBytes || version < 16u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    return total_size;
}

Result<FdtSummary> parse_fdt_summary(ByteRef dtb_blob) noexcept {
    if (dtb_blob.size() < kFdtHeaderBytes || !dtb_blob.data()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u8* base = dtb_blob.data();
    const u32 magic = read_be32(base + 0u);
    const usize total_size = as<usize>(read_be32(base + 4u));
    const usize off_struct = as<usize>(read_be32(base + 8u));
    const usize off_strings = as<usize>(read_be32(base + 12u));
    const usize off_mem_rsvmap = as<usize>(read_be32(base + 16u));
    const u32 version = read_be32(base + 20u);
    const usize size_strings = as<usize>(read_be32(base + 32u));
    const usize size_struct = as<usize>(read_be32(base + 36u));

    if (magic != kFdtMagic || version < 16u || total_size < kFdtHeaderBytes || total_size > dtb_blob.size()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    if (off_struct > total_size || size_struct > total_size - off_struct ||
        off_strings > total_size || size_strings > total_size - off_strings) {
        return Error{ErrorCode::InvalidData, 0};
    }

    const ByteRef struct_blk(base + off_struct, size_struct);
    const ByteRef strings_blk(base + off_strings, size_strings);

    constexpr usize kMaxDepth = 16u;
    StaticArray<NodeState, kMaxDepth> stack{};
    usize depth = 0u;
    bool overflow_depth = false;

    FdtSummary out{};

    // Parse header memory reservation block (`off_mem_rsvmap`): pairs of big-endian {u64 addr, u64 size}.
    if (off_mem_rsvmap >= kFdtHeaderBytes && off_mem_rsvmap < total_size) {
        usize rsv_off = off_mem_rsvmap;
        while (rsv_off + 16u <= total_size) {
            const u64 rsv_addr = read_be_cells(base + rsv_off, 2u);
            const u64 rsv_size = read_be_cells(base + rsv_off + 8u, 2u);
            if (rsv_addr == 0u && rsv_size == 0u) {
                break;
            }
            if (rsv_size > 0u && out.reserved_range_count < FdtSummary::kMaxReservedRanges) {
                out.reserved_ranges[out.reserved_range_count++] = MemRange{rsv_addr, rsv_size};
            }
            rsv_off += 16u;
        }
    }

    usize pos = 0u;
    bool saw_end = false;

    while (pos + 4u <= struct_blk.size()) {
        const u32 token = read_be32(struct_blk.data() + pos);
        pos += 4u;

        if (token == kFdtNop) {
            continue;
        }
        if (token == kFdtEnd) {
            saw_end = true;
            break;
        }
        if (token == kFdtBeginNode) {
            const usize name_start = pos;
            while (pos < struct_blk.size() && struct_blk[pos] != 0u) {
                ++pos;
            }
            if (pos >= struct_blk.size()) {
                return Error{ErrorCode::InvalidData, 0};
            }
            const StringRef name(reinterpret_cast<const char*>(struct_blk.data() + name_start), pos - name_start);
            pos = align4(pos + 1u);
            if (pos > struct_blk.size()) {
                return Error{ErrorCode::InvalidData, 0};
            }

            if (depth >= kMaxDepth) {
                overflow_depth = true;
                ++depth;
                continue;
            }
            NodeState st{};
            if (depth > 0u) {
                // Inherit parent address/size cells as default only when querying reg below.
                st.in_cpus_branch = stack[depth - 1u].in_cpus_branch;
                st.in_reserved_mem_branch = stack[depth - 1u].is_reserved_mem_root;
            }
            if (name == "cpus") {
                st.in_cpus_branch = true;
                st.is_cpus_root = true;
            }
            if (depth >= 2u && stack[depth - 1u].is_cpu &&
                (name == "interrupt-controller" || name.starts_with("interrupt-controller@"))) {
                st.is_cpu_intc = true;
            }
            if (depth == 1u && name == "reserved-memory") {
                st.is_reserved_mem_root = true;
            }
            if (name.starts_with("memory@") || name == "memory") {
                st.is_memory = true;
            }
            if (name == "psci") {
                st.is_psci = true;
            }
            if (name == "chosen") {
                st.is_chosen = true;
            }
            if (name.starts_with("ged@")) {
                st.is_ged_syscon = true;
            }
            stack[depth] = st;
            ++depth;
            continue;
        }
        if (token == kFdtEndNode) {
            if (depth == 0u) {
                return Error{ErrorCode::InvalidData, 0};
            }
            --depth;
            if (depth >= kMaxDepth) {
                continue;
            }
            overflow_depth = false;
            const NodeState& node = stack[depth];
            if (node.is_cpu && node.in_cpus_branch) {
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 1u;
                const u32 p_size_cells = (depth >= 1u) ? stack[depth - 1u].size_cells : 0u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                const u64 mpidr = (entry_bytes > 0u && node.raw_reg.size() >= entry_bytes)
                                      ? read_be_cells(node.raw_reg.data(), p_addr_cells)
                                      : as<u64>(out.cpu_count);
                if (out.cpu_count < FdtSummary::kMaxCpus) {
                    out.cpu_mpidrs[out.cpu_count] = mpidr & 0xFF00FFFFFFULL;
                    out.cpu_intc_phandles[out.cpu_count] = node.cpu_intc_phandle;
                    out.cpu_enable_methods[out.cpu_count] = node.cpu_enable_method;
                    out.cpu_release_addrs[out.cpu_count] = node.cpu_release_addr;
                }
                ++out.cpu_count;
            }
            if (node.is_psci && node.psci_method != PsciMethod::None && out.psci_method == PsciMethod::None) {
                out.psci_method = node.psci_method;
            }
            if (node.is_memory && !node.raw_reg.empty()) {
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 2u;
                const u32 p_size_cells = (depth >= 1u) ? stack[depth - 1u].size_cells : 1u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                if (entry_bytes > 0u) {
                    for (usize off = 0u; off + entry_bytes <= node.raw_reg.size(); off += entry_bytes) {
                        const u64 base_addr = read_be_cells(node.raw_reg.data() + off, p_addr_cells);
                        const u64 region_size =
                            (p_size_cells > 0u)
                                ? read_be_cells(node.raw_reg.data() + off + as<usize>(p_addr_cells) * 4u, p_size_cells)
                                : 0u;
                        if (region_size > 0u && out.ram_range_count < FdtSummary::kMaxRamRanges) {
                            out.ram_ranges[out.ram_range_count++] = MemRange{base_addr, region_size};
                        }
                    }
                }
            }
            if (node.is_pl011 && node.has_reg && out.pl011_base == 0u) {
                out.pl011_base = node.reg_base;
            }
            if (node.is_ns16550a && node.has_reg && out.ns16550a_base == 0u) {
                out.ns16550a_base = node.reg_base;
            }
            if (node.is_sifive_test && node.has_reg && out.sifive_test_base == 0u) {
                out.sifive_test_base = node.reg_base;
            }
            if (node.is_ged_syscon && node.has_reg && out.ged_poweroff_base == 0u) {
                out.ged_poweroff_base = node.reg_base;
            }
            if (node.is_fw_cfg && node.has_reg && out.fw_cfg_base == 0u) {
                out.fw_cfg_base = node.reg_base;
            }
            if (node.is_pcie_ecam && node.has_reg && out.pcie_ecam_base == 0u) {
                out.pcie_ecam_base = node.reg_base;
                out.pcie_ecam_size = node.reg_size;
                // Decode IEEE 1275 PCI ranges: [pci_hi, pci_mid, pci_lo] [cpu_addr...] [size...]
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 2u;
                const u32 c_size_cells = node.size_cells;
                const usize tuple_bytes = as<usize>(3u + p_addr_cells + c_size_cells) * 4u;
                if (tuple_bytes > 0u && c_size_cells > 0u && !node.raw_ranges.empty()) {
                    for (usize off = 0u; off + tuple_bytes <= node.raw_ranges.size(); off += tuple_bytes) {
                        const u8* p = node.raw_ranges.data() + off;
                        const u32 pci_hi = read_be32(p);
                        const u32 space = (pci_hi >> 24) & 0x03u;
                        const u64 pci_addr = (as<u64>(read_be32(p + 4u)) << 32) | as<u64>(read_be32(p + 8u));
                        const u64 cpu_addr = read_be_cells(p + 12u, p_addr_cells);
                        const u64 win_size = read_be_cells(p + 12u + as<usize>(p_addr_cells) * 4u, c_size_cells);
                        if (space == 0x02u && win_size > out.pcie_mmio32.size) {
                            out.pcie_mmio32 = PcieAperture{pci_addr, cpu_addr, win_size};
                        } else if (space == 0x03u && win_size > out.pcie_mmio64.size) {
                            out.pcie_mmio64 = PcieAperture{pci_addr, cpu_addr, win_size};
                        }
                    }
                }
            }
            if (node.is_virtio_mmio && node.has_reg &&
                out.virtio_mmio_count < FdtSummary::kMaxVirtioMmio) {
                out.virtio_mmio_bases[out.virtio_mmio_count++] = node.reg_base;
            }
            if (node.in_reserved_mem_branch && !node.raw_reg.empty()) {
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 2u;
                const u32 p_size_cells = (depth >= 1u) ? stack[depth - 1u].size_cells : 1u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                if (entry_bytes > 0u) {
                    for (usize off = 0u; off + entry_bytes <= node.raw_reg.size(); off += entry_bytes) {
                        const u64 base_addr = read_be_cells(node.raw_reg.data() + off, p_addr_cells);
                        const u64 region_size =
                            (p_size_cells > 0u)
                                ? read_be_cells(node.raw_reg.data() + off + as<usize>(p_addr_cells) * 4u, p_size_cells)
                                : 0u;
                        if (region_size > 0u && out.reserved_range_count < FdtSummary::kMaxReservedRanges) {
                            out.reserved_ranges[out.reserved_range_count++] = MemRange{base_addr, region_size};
                        }
                    }
                }
            }
            if (node.is_gic_v2 && out.gicd_base == 0u) {
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 2u;
                const u32 p_size_cells = (depth >= 1u) ? stack[depth - 1u].size_cells : 1u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                if (entry_bytes > 0u && node.raw_reg.size() >= 2u * entry_bytes) {
                    out.gicd_base = read_be_cells(node.raw_reg.data(), p_addr_cells);
                    out.gicc_base = read_be_cells(node.raw_reg.data() + entry_bytes, p_addr_cells);
                }
            }
            if (node.is_gic_v2m && node.has_reg && out.gicv2m_base == 0u) {
                out.gicv2m_base = node.reg_base;
                out.gicv2m_size = node.reg_size;
            }
            if (node.is_plic && node.has_reg && out.plic_base == 0u) {
                out.plic_base = node.reg_base;
                out.plic_size = node.reg_size;
            }
            if (node.is_pch_pic && node.has_reg && out.pch_pic_base == 0u) {
                out.pch_pic_base = node.reg_base;
            }
            if (node.is_pch_msi && node.has_reg && out.pch_msi_base == 0u) {
                out.pch_msi_base = node.reg_base;
                out.pch_msi_base_vec = node.msi_base_vec;
                out.pch_msi_num_vecs = node.msi_num_vecs;
            }
            if (node.is_bcm_mbox && node.has_reg && out.bcm_mbox_base == 0u) {
                out.bcm_mbox_base = node.reg_base;
            }
            if (node.is_bcm_hvs && node.has_reg && out.bcm_hvs_base == 0u) {
                out.bcm_hvs_base = node.reg_base;
                out.bcm_hvs_size = node.reg_size;
                if (node.is_bcm_2712) out.bcm_is_2712 = true;
            }
            if (node.is_bcm_pv && node.has_reg && out.bcm_pv_count < 4u) {
                out.bcm_pv_bases[out.bcm_pv_count++] = node.reg_base;
            }
            if (node.is_bcm_v3d && node.has_reg && out.bcm_v3d_hub_base == 0u) {
                const u32 p_addr_cells = (depth >= 1u) ? stack[depth - 1u].addr_cells : 2u;
                const u32 p_size_cells = (depth >= 1u) ? stack[depth - 1u].size_cells : 1u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                out.bcm_v3d_hub_base = node.reg_base;
                if (entry_bytes > 0u && node.raw_reg.size() >= 2u * entry_bytes) {
                    out.bcm_v3d_core_base = read_be_cells(node.raw_reg.data() + entry_bytes, p_addr_cells);
                } else {
                    out.bcm_v3d_core_base = node.reg_base + 0x4000u;
                }
                if (node.is_bcm_2712) out.bcm_is_2712 = true;
            }
            if (node.is_rk_vop2 && node.has_reg && out.rk_vop2_base == 0u) {
                out.rk_vop2_base = node.reg_base;
                out.rk_vop2_size = node.reg_size;
                if (node.is_rk_3588) out.rk_is_3588 = true;
            }
            if (node.is_rk_pmu && node.has_reg && out.rk_pmu_base == 0u) {
                out.rk_pmu_base = node.reg_base;
                if (node.is_rk_3588) out.rk_is_3588 = true;
            }
            if (node.is_rk_cru && node.has_reg && out.rk_cru_base == 0u) {
                out.rk_cru_base = node.reg_base;
                if (node.is_rk_3588) out.rk_is_3588 = true;
            }
            if ((node.is_mali_bifrost || node.is_mali_valhall_csf) && node.has_reg && out.mali_gpu_base == 0u) {
                out.mali_gpu_base = node.reg_base;
                out.mali_gpu_size = node.reg_size;
                out.mali_is_valhall_csf = node.is_mali_valhall_csf;
            }
            if (node.is_imsic && node.has_reg && out.imsic_s_base == 0u && node.raw_irq_ext.size() >= 8u) {
                // Distinguish S-mode IMSIC (`IRQ_S_EXT == 9`) from M-mode IMSIC (`IRQ_M_EXT == 11`).
                bool is_s_mode = true;
                usize hcount = 0u;
                for (usize off = 0u; off + 8u <= node.raw_irq_ext.size(); off += 8u) {
                    const u32 irq_id = read_be32(node.raw_irq_ext.data() + off + 4u);
                    if (irq_id != 9u) {
                        is_s_mode = false;
                        break;
                    }
                    ++hcount;
                }
                if (is_s_mode && hcount > 0u) {
                    out.imsic_s_base = node.reg_base;
                    out.imsic_s_size = node.reg_size;
                    out.imsic_s_num_ids = node.imsic_num_ids;
                    out.imsic_s_hart_count = (hcount > FdtSummary::kMaxCpus) ? FdtSummary::kMaxCpus : hcount;
                    for (usize i = 0u; i < out.imsic_s_hart_count; ++i) {
                        out.imsic_s_intc_phandles[i] = read_be32(node.raw_irq_ext.data() + i * 8u);
                    }
                }
            }
            continue;
        }
        if (token == kFdtProp) {
            if (pos + 8u > struct_blk.size()) {
                return Error{ErrorCode::InvalidData, 0};
            }
            const usize prop_len = as<usize>(read_be32(struct_blk.data() + pos));
            const u32 name_off = read_be32(struct_blk.data() + pos + 4u);
            pos += 8u;
            if (prop_len > struct_blk.size() - pos) {
                return Error{ErrorCode::InvalidData, 0};
            }
            const ByteRef prop_val(struct_blk.data() + pos, prop_len);
            pos = align4(pos + prop_len);
            if (pos > struct_blk.size()) {
                return Error{ErrorCode::InvalidData, 0};
            }
            if (depth == 0u || overflow_depth || depth > kMaxDepth) {
                continue;
            }
            NodeState& cur = stack[depth - 1u];
            const StringRef prop_name = read_cstr_bounded(strings_blk, name_off);
            if (prop_name == "#address-cells" && prop_len == 4u) {
                const u32 cells = read_be32(prop_val.data());
                if (cells >= 1u && cells <= 2u) cur.addr_cells = cells;
            } else if (prop_name == "#size-cells" && prop_len == 4u) {
                const u32 cells = read_be32(prop_val.data());
                if (cells <= 2u) cur.size_cells = cells;
            } else if (prop_name == "device_type") {
                if (prop_string_eq(prop_val, "memory")) cur.is_memory = true;
                if (prop_string_eq(prop_val, "cpu")) cur.is_cpu = true;
            } else if (prop_name == "compatible") {
                if (depth == 1u && out.root_compatible.empty() && prop_len > 0u) {
                    usize first_len = 0u;
                    while (first_len < prop_len && prop_val[first_len] != 0u) {
                        ++first_len;
                    }
                    if (first_len > 0u) {
                        out.root_compatible.assign(
                            StringRef(reinterpret_cast<const char*>(prop_val.data()), first_len)
                        );
                    }
                }
                if (compat_list_contains(prop_val, "arm,pl011")) cur.is_pl011 = true;
                if (compat_list_contains(prop_val, "ns16550a") || compat_list_contains(prop_val, "ns16550")) {
                    cur.is_ns16550a = true;
                }
                if (compat_list_contains(prop_val, "sifive,test1") || compat_list_contains(prop_val, "sifive,test0")) {
                    cur.is_sifive_test = true;
                }
                if (compat_list_contains(prop_val, "qemu,fw-cfg-mmio")) cur.is_fw_cfg = true;
                if (compat_list_contains(prop_val, "pci-host-ecam-generic")) cur.is_pcie_ecam = true;
                if (compat_list_contains(prop_val, "virtio,mmio")) cur.is_virtio_mmio = true;
                if (compat_list_contains(prop_val, "arm,cortex-a15-gic") ||
                    compat_list_contains(prop_val, "arm,gic-400") ||
                    compat_list_contains(prop_val, "arm,gic-v2")) {
                    cur.is_gic_v2 = true;
                }
                if (compat_list_contains(prop_val, "arm,gic-v2m-frame")) {
                    cur.is_gic_v2m = true;
                }
                if (compat_list_contains(prop_val, "sifive,plic-1.0.0") ||
                    compat_list_contains(prop_val, "riscv,plic0")) {
                    cur.is_plic = true;
                }
                if (compat_list_contains(prop_val, "riscv,imsics") ||
                    compat_list_contains(prop_val, "qemu,imsics")) {
                    cur.is_imsic = true;
                }
                if (compat_list_contains(prop_val, "loongson,pch-pic-1.0")) {
                    cur.is_pch_pic = true;
                }
                if (compat_list_contains(prop_val, "loongson,pch-msi-1.0")) {
                    cur.is_pch_msi = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2835-mbox") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-mbox")) {
                    cur.is_bcm_mbox = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2711-hvs")) {
                    cur.is_bcm_hvs = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2712-hvs")) {
                    cur.is_bcm_hvs = true;
                    cur.is_bcm_2712 = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2711-pixelvalve0") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-pixelvalve1") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-pixelvalve2") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-pixelvalve3") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-pixelvalve4") ||
                    compat_list_contains(prop_val, "brcm,bcm2712-pixelvalve0") ||
                    compat_list_contains(prop_val, "brcm,bcm2712-pixelvalve1") ||
                    compat_list_contains(prop_val, "brcm,bcm2835-pixelvalve0") ||
                    compat_list_contains(prop_val, "brcm,bcm2835-pixelvalve1") ||
                    compat_list_contains(prop_val, "brcm,bcm2835-pixelvalve2")) {
                    cur.is_bcm_pv = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2711-vc5") ||
                    compat_list_contains(prop_val, "brcm,bcm2711-v3d")) {
                    cur.is_bcm_v3d = true;
                }
                if (compat_list_contains(prop_val, "brcm,bcm2712-v3d")) {
                    cur.is_bcm_v3d = true;
                    cur.is_bcm_2712 = true;
                }
                if (compat_list_contains(prop_val, "rockchip,rk3568-vop") ||
                    compat_list_contains(prop_val, "rockchip,rk3566-vop")) {
                    cur.is_rk_vop2 = true;
                }
                if (compat_list_contains(prop_val, "rockchip,rk3588-vop")) {
                    cur.is_rk_vop2 = true;
                    cur.is_rk_3588 = true;
                }
                if (compat_list_contains(prop_val, "rockchip,rk3568-pmu")) cur.is_rk_pmu = true;
                if (compat_list_contains(prop_val, "rockchip,rk3588-pmu")) { cur.is_rk_pmu = true; cur.is_rk_3588 = true; }
                if (compat_list_contains(prop_val, "rockchip,rk3568-cru")) cur.is_rk_cru = true;
                if (compat_list_contains(prop_val, "rockchip,rk3588-cru")) { cur.is_rk_cru = true; cur.is_rk_3588 = true; }
                if (compat_list_contains(prop_val, "arm,mali-bifrost")) cur.is_mali_bifrost = true;
                if (compat_list_contains(prop_val, "arm,mali-valhall-csf")) cur.is_mali_valhall_csf = true;
                if (compat_list_contains(prop_val, "riscv,cpu-intc") && depth >= 2u && stack[depth - 2u].is_cpu) {
                    cur.is_cpu_intc = true;
                }
                if (compat_list_contains(prop_val, "arm,psci-1.0") ||
                    compat_list_contains(prop_val, "arm,psci-0.2") ||
                    compat_list_contains(prop_val, "arm,psci")) {
                    cur.is_psci = true;
                }
            } else if (prop_name == "phandle" && prop_len == 4u) {
                if (cur.is_cpu_intc && depth >= 2u && stack[depth - 2u].is_cpu) {
                    stack[depth - 2u].cpu_intc_phandle = read_be32(prop_val.data());
                }
            } else if (prop_name == "timebase-frequency" && cur.is_cpus_root) {
                if (prop_len == 4u) {
                    out.timebase_freq_hz = as<u64>(read_be32(prop_val.data()));
                } else if (prop_len == 8u) {
                    out.timebase_freq_hz = read_be_cells(prop_val.data(), 2u);
                }
            } else if (prop_name == "riscv,isa" && cur.is_cpu) {
                if (isa_string_has_ext(prop_val, "svpbmt")) {
                    out.riscv_has_svpbmt = true;
                }
            } else if (prop_name == "riscv,isa-extensions" && cur.is_cpu) {
                if (compat_list_contains(prop_val, "svpbmt")) {
                    out.riscv_has_svpbmt = true;
                }
            } else if (prop_name == "riscv,num-ids" && prop_len == 4u) {
                cur.imsic_num_ids = read_be32(prop_val.data());
            } else if (prop_name == "loongson,msi-base-vec" && prop_len == 4u) {
                cur.msi_base_vec = read_be32(prop_val.data());
            } else if (prop_name == "loongson,msi-num-vecs" && prop_len == 4u) {
                cur.msi_num_vecs = read_be32(prop_val.data());
            } else if (prop_name == "rng-seed" && cur.is_chosen && prop_len >= 16u) {
                const usize take = (prop_len > out.rng_seed.size()) ? out.rng_seed.size() : prop_len;
                mem_copy(out.rng_seed.data(), prop_val.data(), take);
                out.has_rng_seed = true;
            } else if (prop_name == "bootargs" && cur.is_chosen && prop_len > 0u) {
                usize len = 0u;
                while (len < prop_len && prop_val[len] != 0u) {
                    ++len;
                }
                if (len > 0u) {
                    out.bootargs.assign(StringRef(reinterpret_cast<const char*>(prop_val.data()), len));
                }
            } else if (prop_name == "interrupts-extended") {
                cur.raw_irq_ext = prop_val;
            } else if (prop_name == "method") {
                if (prop_string_eq(prop_val, "hvc")) {
                    cur.psci_method = PsciMethod::Hvc;
                } else if (prop_string_eq(prop_val, "smc")) {
                    cur.psci_method = PsciMethod::Smc;
                }
            } else if (prop_name == "enable-method") {
                if (prop_string_eq(prop_val, "psci")) {
                    cur.cpu_enable_method = CpuEnableMethod::Psci;
                } else if (prop_string_eq(prop_val, "spin-table")) {
                    cur.cpu_enable_method = CpuEnableMethod::SpinTable;
                }
            } else if (prop_name == "cpu-release-addr") {
                if (prop_len == 8u) {
                    cur.cpu_release_addr = read_be_cells(prop_val.data(), 2u);
                } else if (prop_len == 4u) {
                    cur.cpu_release_addr = as<u64>(read_be32(prop_val.data()));
                }
            } else if (prop_name == "ranges") {
                cur.raw_ranges = prop_val;
            } else if (prop_name == "reg") {
                cur.raw_reg = prop_val;
                const u32 p_addr_cells = (depth >= 2u) ? stack[depth - 2u].addr_cells : 2u;
                const u32 p_size_cells = (depth >= 2u) ? stack[depth - 2u].size_cells : 1u;
                const usize entry_bytes = as<usize>(p_addr_cells + p_size_cells) * 4u;
                if (entry_bytes > 0u && prop_len >= entry_bytes) {
                    cur.reg_base = read_be_cells(prop_val.data(), p_addr_cells);
                    cur.reg_size = (p_size_cells > 0u)
                                       ? read_be_cells(prop_val.data() + as<usize>(p_addr_cells) * 4u, p_size_cells)
                                       : 0u;
                    cur.has_reg = true;
                }
            }
            continue;
        }
        return Error{ErrorCode::InvalidData, 0};
    }

    if (!saw_end) {
        return Error{ErrorCode::InvalidData, 0};
    }
    return out;
}

} // namespace keel::bare
