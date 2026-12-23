#include "keel/bare/pcie.h"
#include "keel/bare/board.h"
#include "keel/bare/mmu.h"

namespace keel::bare {

namespace {

[[nodiscard]] u32 ecam_read32_packed(void* ctx, PcieBdf bdf, u16 aligned_reg) noexcept {
    const usize packed = reinterpret_cast<usize>(ctx);
    u8* base = reinterpret_cast<u8*>(packed & ~usize{0xFFFu});
    const u8 bus_start = as<u8>(packed & 0xFFu);
    if (!base || bdf.bus < bus_start) {
        return 0xFFFFFFFFu;
    }
    const usize bus_off = as<usize>(bdf.bus - bus_start) << 20;
    const usize dev_off = as<usize>(bdf.device & 0x1Fu) << 15;
    const usize fn_off = as<usize>(bdf.function & 0x07u) << 12;
    const usize reg_off = as<usize>(aligned_reg & 0xFFCu);
    volatile const u32* ptr = reinterpret_cast<volatile const u32*>(base + bus_off + dev_off + fn_off + reg_off);
    return *ptr;
}

void ecam_write32_packed(void* ctx, PcieBdf bdf, u16 aligned_reg, u32 val) noexcept {
    const usize packed = reinterpret_cast<usize>(ctx);
    u8* base = reinterpret_cast<u8*>(packed & ~usize{0xFFFu});
    const u8 bus_start = as<u8>(packed & 0xFFu);
    if (!base || bdf.bus < bus_start) {
        return;
    }
    const usize bus_off = as<usize>(bdf.bus - bus_start) << 20;
    const usize dev_off = as<usize>(bdf.device & 0x1Fu) << 15;
    const usize fn_off = as<usize>(bdf.function & 0x07u) << 12;
    const usize reg_off = as<usize>(aligned_reg & 0xFFCu);
    volatile u32* ptr = reinterpret_cast<volatile u32*>(base + bus_off + dev_off + fn_off + reg_off);
    *ptr = val;
}

struct BusEcamCtx {
    u8* base = nullptr;
    u8 bus_start = 0u;
};

[[nodiscard]] u32 bus_ecam_read32(void* ctx, PcieBdf bdf, u16 aligned_reg) noexcept {
    const auto* st = static_cast<const BusEcamCtx*>(ctx);
    if (!st || !st->base || bdf.bus < st->bus_start) {
        return 0xFFFFFFFFu;
    }
    const usize bus_off = as<usize>(bdf.bus - st->bus_start) << 20;
    const usize dev_off = as<usize>(bdf.device & 0x1Fu) << 15;
    const usize fn_off = as<usize>(bdf.function & 0x07u) << 12;
    const usize reg_off = as<usize>(aligned_reg & 0xFFCu);
    volatile const u32* ptr = reinterpret_cast<volatile const u32*>(st->base + bus_off + dev_off + fn_off + reg_off);
    return *ptr;
}

void bus_ecam_write32(void* ctx, PcieBdf bdf, u16 aligned_reg, u32 val) noexcept {
    const auto* st = static_cast<const BusEcamCtx*>(ctx);
    if (!st || !st->base || bdf.bus < st->bus_start) {
        return;
    }
    const usize bus_off = as<usize>(bdf.bus - st->bus_start) << 20;
    const usize dev_off = as<usize>(bdf.device & 0x1Fu) << 15;
    const usize fn_off = as<usize>(bdf.function & 0x07u) << 12;
    const usize reg_off = as<usize>(aligned_reg & 0xFFCu);
    volatile u32* ptr = reinterpret_cast<volatile u32*>(st->base + bus_off + dev_off + fn_off + reg_off);
    *ptr = val;
}

[[nodiscard]] bool align_up_u64(u64 val, u64 align, u64& out) noexcept {
    if (align == 0u || (align & (align - 1u)) != 0u) return false;
    const u64 mask = align - 1u;
    if (val > Limits<u64>::kMax - mask) return false;
    out = (val + mask) & ~mask;
    return true;
}

} // namespace

PcieConfigOps PcieConfigOps::from_ecam(void* ecam_virt_base, u8 bus_start) noexcept {
    const usize raw = reinterpret_cast<usize>(ecam_virt_base);
    if (raw == 0u || (raw & 0xFFFu) != 0u) {
        return PcieConfigOps{};
    }
    const usize packed = (raw & ~usize{0xFFFu}) | as<usize>(bus_start);
    return PcieConfigOps{reinterpret_cast<void*>(packed), &ecam_read32_packed, &ecam_write32_packed};
}

Error PcieBus::init(PcieConfigOps ops,
                    u8 bus_start,
                    u8 bus_end,
                    PcieAperture mmio32,
                    PcieAperture mmio64) noexcept {
    if (!ops.read32 || !ops.write32 || bus_end < bus_start) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_ecam_ctx = EcamCtx{};
    m_ops = ops;
    m_bus_start = bus_start;
    m_bus_end = bus_end;
    m_mmio32 = mmio32;
    m_mmio64 = mmio64;
    // Start dynamic BAR allocations at least 1 MiB into each aperture to stay clear of fixed firmware regions.
    m_mmio32_cursor = mmio32.pci_bus_base;
    if (mmio32.size > 0x100000ULL && m_mmio32_cursor == 0u) {
        m_mmio32_cursor += 0x100000ULL;
    }
    m_mmio64_cursor = mmio64.pci_bus_base;
    m_devices.clear();
    return Error::ok();
}

void PcieBus::reset() noexcept {
    m_devices.clear();
    m_devices.shrink_to_fit();
    m_ops = PcieConfigOps{};
    m_ecam_ctx = EcamCtx{};
}

Error PcieBus::init_ecam(void* ecam_virt_base,
                         u8 bus_start,
                         u8 bus_end,
                         PcieAperture mmio32,
                         PcieAperture mmio64) noexcept {
    if (!ecam_virt_base || bus_end < bus_start) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_ecam_ctx.base = static_cast<u8*>(ecam_virt_base);
    m_ecam_ctx.bus_start = bus_start;
    m_ops = PcieConfigOps{&m_ecam_ctx, &bus_ecam_read32, &bus_ecam_write32};
    m_bus_start = bus_start;
    m_bus_end = bus_end;
    m_mmio32 = mmio32;
    m_mmio64 = mmio64;
    m_mmio32_cursor = mmio32.pci_bus_base;
    if (mmio32.size > 0x100000ULL && m_mmio32_cursor == 0u) {
        m_mmio32_cursor += 0x100000ULL;
    }
    m_mmio64_cursor = mmio64.pci_bus_base;
    m_devices.clear();
    return Error::ok();
}

u8 PcieBus::read_cfg8(PcieBdf bdf, u16 reg) const noexcept {
    if (!m_ops.read32) return 0xFFu;
    const u32 v = m_ops.read32(m_ops.ctx, bdf, as<u16>(reg & 0xFFCu));
    const u32 shift = as<u32>(reg & 3u) * 8u;
    return as<u8>((v >> shift) & 0xFFu);
}

u16 PcieBus::read_cfg16(PcieBdf bdf, u16 reg) const noexcept {
    if (!m_ops.read32) return 0xFFFFu;
    const u32 v = m_ops.read32(m_ops.ctx, bdf, as<u16>(reg & 0xFFCu));
    const u32 shift = as<u32>(reg & 2u) * 8u;
    return as<u16>((v >> shift) & 0xFFFFu);
}

u32 PcieBus::read_cfg32(PcieBdf bdf, u16 reg) const noexcept {
    if (!m_ops.read32) return 0xFFFFFFFFu;
    return m_ops.read32(m_ops.ctx, bdf, as<u16>(reg & 0xFFCu));
}

void PcieBus::write_cfg16(PcieBdf bdf, u16 reg, u16 val) const noexcept {
    if (!m_ops.read32 || !m_ops.write32) return;
    const u16 aligned = as<u16>(reg & 0xFFCu);
    u32 cur = m_ops.read32(m_ops.ctx, bdf, aligned);
    const u32 shift = as<u32>(reg & 2u) * 8u;
    cur &= ~(u32{0xFFFFu} << shift);
    cur |= as<u32>(val) << shift;
    m_ops.write32(m_ops.ctx, bdf, aligned, cur);
}

void PcieBus::write_cfg32(PcieBdf bdf, u16 reg, u32 val) const noexcept {
    if (!m_ops.write32) return;
    m_ops.write32(m_ops.ctx, bdf, as<u16>(reg & 0xFFCu), val);
}

void PcieBus::reserve_preassigned_bar(u64 bus_addr, u64 size) noexcept {
    if (bus_addr == 0u || size == 0u) return;
    const u64 bar_end = (size > Limits<u64>::kMax - bus_addr) ? Limits<u64>::kMax : (bus_addr + size);
    if (m_mmio64.size > 0u) {
        const u64 ap_start = m_mmio64.pci_bus_base;
        const u64 ap_end = ap_start + m_mmio64.size;
        if (bus_addr < ap_end && bar_end > ap_start) {
            const u64 end_in_ap = (bar_end > ap_end) ? ap_end : bar_end;
            if (end_in_ap > m_mmio64_cursor) {
                m_mmio64_cursor = end_in_ap;
            }
        }
    }
    if (m_mmio32.size > 0u) {
        const u64 ap_start = m_mmio32.pci_bus_base;
        const u64 ap_end = ap_start + m_mmio32.size;
        if (bus_addr < ap_end && bar_end > ap_start) {
            const u64 end_in_ap = (bar_end > ap_end) ? ap_end : bar_end;
            if (end_in_ap > m_mmio32_cursor) {
                m_mmio32_cursor = end_in_ap;
            }
        }
    }
}

u64 PcieBus::allocate_bar(u64 size, bool allow_64bit, bool& used_64) noexcept {
    used_64 = false;
    if (size == 0u) return 0u;
    const u64 align = (size < 4096ULL) ? 4096ULL : size;
    if (allow_64bit && m_mmio64.size > 0u) {
        u64 addr = 0u;
        if (align_up_u64(m_mmio64_cursor, align, addr)) {
            const u64 ap_end = m_mmio64.pci_bus_base + m_mmio64.size;
            if (addr >= m_mmio64.pci_bus_base && addr < ap_end && size <= ap_end - addr) {
                m_mmio64_cursor = addr + size;
                used_64 = true;
                return addr;
            }
        }
    }
    if (m_mmio32.size > 0u) {
        u64 addr = 0u;
        if (align_up_u64(m_mmio32_cursor, align, addr)) {
            const u64 ap_end = m_mmio32.pci_bus_base + m_mmio32.size;
            const bool fits_32 = allow_64bit || (addr <= 0x100000000ULL && size <= 0x100000000ULL - addr);
            if (fits_32 && addr >= m_mmio32.pci_bus_base && addr < ap_end && size <= ap_end - addr) {
                m_mmio32_cursor = addr + size;
                return addr;
            }
        }
    }
    return 0u;
}

u64 PcieBus::translate_bus_to_phys(u64 bus_addr, bool is_64bit) const noexcept {
    if (bus_addr == 0u) return 0u;
    if (m_mmio64.size > 0u) {
        const u64 end64 = m_mmio64.pci_bus_base + m_mmio64.size;
        if (bus_addr >= m_mmio64.pci_bus_base && bus_addr < end64) {
            return m_mmio64.cpu_phys_base + (bus_addr - m_mmio64.pci_bus_base);
        }
    }
    if (m_mmio32.size > 0u) {
        const u64 end32 = m_mmio32.pci_bus_base + m_mmio32.size;
        if (bus_addr >= m_mmio32.pci_bus_base && bus_addr < end32) {
            return m_mmio32.cpu_phys_base + (bus_addr - m_mmio32.pci_bus_base);
        }
    }
    keel::unused(is_64bit);
    return bus_addr;
}

Result<usize> PcieBus::enumerate() noexcept {
    if (!is_initialized()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_devices.clear();
    m_devices.reserve(32u);
    m_mmio32_cursor = m_mmio32.pci_bus_base;
    if (m_mmio32.size > 0x100000ULL && m_mmio32_cursor == 0u) {
        m_mmio32_cursor += 0x100000ULL;
    }
    m_mmio64_cursor = m_mmio64.pci_bus_base;

    // Pass 1: Discover all devices, probe BAR sizes, and reserve pre-assigned firmware BARs
    // before allocating any unassigned BARs so apertures never collide.
    for (u32 bus_u = m_bus_start; bus_u <= m_bus_end; ++bus_u) {
        const u8 bus = as<u8>(bus_u);
        for (u8 dev = 0u; dev < 32u; ++dev) {
            const PcieBdf bdf0{bus, dev, 0u};
            const u16 vid0 = read_cfg16(bdf0, 0x00u);
            if (vid0 == 0xFFFFu || vid0 == 0x0000u) {
                continue;
            }
            const u8 hdr0 = read_cfg8(bdf0, 0x0Eu);
            const u8 max_fn = ((hdr0 & 0x80u) != 0u) ? 8u : 1u;

            for (u8 fn = 0u; fn < max_fn; ++fn) {
                const PcieBdf bdf{bus, dev, fn};
                const u16 vid = (fn == 0u) ? vid0 : read_cfg16(bdf, 0x00u);
                if (vid == 0xFFFFu || vid == 0x0000u) {
                    continue;
                }
                if (m_devices.size() >= kMaxDevices) {
                    break;
                }

                PcieDeviceInfo info{};
                info.bdf = bdf;
                info.vendor_id = vid;
                info.device_id = read_cfg16(bdf, 0x02u);
                const u32 class_rev = read_cfg32(bdf, 0x08u);
                info.revision = as<u8>(class_rev & 0xFFu);
                info.prog_if = as<u8>((class_rev >> 8) & 0xFFu);
                info.subclass = as<u8>((class_rev >> 16) & 0xFFu);
                info.class_code = as<u8>((class_rev >> 24) & 0xFFu);
                info.header_type = read_cfg8(bdf, 0x0Eu);
                info.irq_line = read_cfg8(bdf, 0x3Cu);
                const u16 status = read_cfg16(bdf, 0x06u);
                if ((status & 0x0010u) != 0u) {
                    info.cap_ptr = as<u8>(read_cfg8(bdf, 0x34u) & 0xFCu);
                }

                if ((info.header_type & 0x7Fu) == 0u) {
                    const u16 orig_cmd = read_cfg16(bdf, 0x04u);
                    // Never disable Memory Space decode or probe 0xFFFFFFFF on active Display Controllers
                    // (would blank live UEFI GOP eDP panel scanout) or System Bridges.
                    const bool preserve_active_bars =
                        (info.class_code == 0x03u || info.class_code == 0x06u) &&
                        ((orig_cmd & 0x0002u) != 0u);

                    if (preserve_active_bars) {
                        for (u32 i = 0u; i < 6u; ++i) {
                            const u16 bar_reg = as<u16>(0x10u + i * 4u);
                            const u32 orig_lo = read_cfg32(bdf, bar_reg);
                            if ((orig_lo & 1u) != 0u) {
                                continue; // I/O BAR
                            }
                            const u32 type = (orig_lo >> 1) & 0x03u;
                            const bool is_64 = (type == 0x02u) && (i < 5u);
                            const bool prefetch = (orig_lo & 0x08u) != 0u;
                            const u32 orig_hi = is_64 ? read_cfg32(bdf, as<u16>(bar_reg + 4u)) : 0u;
                            const u64 bus_addr = (as<u64>(orig_hi) << 32) | as<u64>(orig_lo & 0xFFFFFFF0u);
                            if (bus_addr != 0u) {
                                PcieBar bar{};
                                bar.is_mmio = true;
                                bar.is_64bit = is_64;
                                bar.prefetchable = prefetch;
                                bar.size = 0u; // Active firmware BAR preserved without destructive sizing
                                bar.pci_bus_addr = bus_addr;
                                bar.phys_addr = translate_bus_to_phys(bus_addr, is_64);
                                info.bars[i] = bar;
                            }
                            if (is_64) {
                                ++i;
                            }
                        }
                    } else {
                        // Disable I/O & Memory decode while probing BAR sizes.
                        write_cfg16(bdf, 0x04u, as<u16>(orig_cmd & ~0x0003u));

                        for (u32 i = 0u; i < 6u; ++i) {
                            const u16 bar_reg = as<u16>(0x10u + i * 4u);
                            const u32 orig_lo = read_cfg32(bdf, bar_reg);
                            if ((orig_lo & 1u) != 0u) {
                                continue; // I/O BAR
                            }
                            const u32 type = (orig_lo >> 1) & 0x03u;
                            const bool is_64 = (type == 0x02u) && (i < 5u);
                            const bool prefetch = (orig_lo & 0x08u) != 0u;
                            const u32 orig_hi = is_64 ? read_cfg32(bdf, as<u16>(bar_reg + 4u)) : 0u;

                            write_cfg32(bdf, bar_reg, 0xFFFFFFFFu);
                            if (is_64) {
                                write_cfg32(bdf, as<u16>(bar_reg + 4u), 0xFFFFFFFFu);
                            }
                            const u32 mask_lo = read_cfg32(bdf, bar_reg);
                            const u32 mask_hi = is_64 ? read_cfg32(bdf, as<u16>(bar_reg + 4u)) : 0xFFFFFFFFu;

                            // Restore original BAR value.
                            write_cfg32(bdf, bar_reg, orig_lo);
                            if (is_64) {
                                write_cfg32(bdf, as<u16>(bar_reg + 4u), orig_hi);
                            }

                            const u64 full_mask = (as<u64>(mask_hi) << 32) | as<u64>(mask_lo & 0xFFFFFFF0u);
                            if (full_mask == 0u || full_mask == Limits<u64>::kMax) {
                                if (is_64) ++i;
                                continue;
                            }
                            const u64 size = (~full_mask) + 1ULL;
                            const u64 bus_addr = (as<u64>(orig_hi) << 32) | as<u64>(orig_lo & 0xFFFFFFF0u);
                            if (bus_addr != 0u) {
                                reserve_preassigned_bar(bus_addr, size);
                            }

                            PcieBar bar{};
                            bar.is_mmio = true;
                            bar.is_64bit = is_64;
                            bar.prefetchable = prefetch;
                            bar.size = size;
                            bar.pci_bus_addr = bus_addr;
                            bar.phys_addr = translate_bus_to_phys(bus_addr, is_64);
                            info.bars[i] = bar;
                            if (is_64) {
                                ++i;
                            }
                        }

                        write_cfg16(bdf, 0x04u, orig_cmd);
                    }
                }

                m_devices.push_back(info);
            }
        }
    }

    // Pass 2: Assign addresses for any unassigned MMIO BARs strictly above reserved firmware ranges.
    for (usize d_idx = 0u; d_idx < m_devices.size(); ++d_idx) {
        PcieDeviceInfo& info = m_devices[d_idx];
        if ((info.header_type & 0x7Fu) != 0u) continue;
        bool has_unassigned = false;
        for (u32 i = 0u; i < 6u; ++i) {
            if (info.bars[i].is_mmio && info.bars[i].size > 0u && info.bars[i].pci_bus_addr == 0u) {
                has_unassigned = true;
                break;
            }
        }
        if (!has_unassigned) continue;

        const u16 orig_cmd = read_cfg16(info.bdf, 0x04u);
        write_cfg16(info.bdf, 0x04u, as<u16>(orig_cmd & ~0x0003u));
        for (u32 i = 0u; i < 6u; ++i) {
            PcieBar& bar = info.bars[i];
            if (!bar.is_mmio || bar.size == 0u || bar.pci_bus_addr != 0u) continue;
            bool used_64 = false;
            const u64 assigned = allocate_bar(bar.size, bar.is_64bit, used_64);
            if (assigned != 0u) {
                const u16 bar_reg = as<u16>(0x10u + i * 4u);
                const u32 flags_lo = read_cfg32(info.bdf, bar_reg) & 0x0Fu;
                write_cfg32(info.bdf, bar_reg, as<u32>(assigned & 0xFFFFFFF0ULL) | flags_lo);
                if (bar.is_64bit) {
                    write_cfg32(info.bdf, as<u16>(bar_reg + 4u), as<u32>(assigned >> 32));
                }
                bar.pci_bus_addr = assigned;
                bar.phys_addr = translate_bus_to_phys(assigned, bar.is_64bit);
            }
        }
        write_cfg16(info.bdf, 0x04u, orig_cmd);
    }

    return m_devices.size();
}

void PcieBus::enable_bus_master_mmio(PcieBdf bdf) const noexcept {
    const u16 cmd = read_cfg16(bdf, 0x04u);
    write_cfg16(bdf, 0x04u, as<u16>(cmd | 0x0006u));
}

u8 PcieBus::find_capability(PcieBdf bdf, u8 target_cap_id) const noexcept {
    if (!is_initialized()) return 0u;
    const u16 status = read_cfg16(bdf, 0x06u);
    if ((status & 0x0010u) == 0u) {
        return 0u; // Capabilities List not implemented
    }
    u8 ptr = as<u8>(read_cfg8(bdf, 0x34u) & 0xFCu);
    for (u32 hop = 0u; hop < 48u && ptr >= 0x40u; ++hop) {
        const u8 id = read_cfg8(bdf, ptr);
        if (id == target_cap_id) {
            return ptr;
        }
        const u8 next = as<u8>(read_cfg8(bdf, as<u16>(ptr + 1u)) & 0xFCu);
        if (next == ptr) break;
        ptr = next;
    }
    return 0u;
}

Error PcieBus::enable_msi_or_msix(const PcieDeviceInfo& dev,
                                  IrqHandlerFn handler,
                                  void* ctx,
                                  u32 target_cpu,
                                  PcieMsiHandle& out_handle) noexcept {
    if (out_handle.active) {
        disable_msi_or_msix(out_handle);
    }
    out_handle = PcieMsiHandle{};
    if (!is_initialized() || !handler) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const u8 msix_cap = find_capability(dev.bdf, kPciCapIdMsix);
    const u8 msi_cap = find_capability(dev.bdf, kPciCapIdMsi);
    if (msix_cap == 0u && msi_cap == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    const BoardProfile& board = active_board_profile();
    if (!board.alloc_msi_vector) {
        return Error{ErrorCode::NotSupported, 0};
    }

    PcieMsiMessage msg{};
    const Error vec_err = board.alloc_msi_vector(dev.bdf, target_cpu, msg);
    if (vec_err.is_err()) {
        return vec_err;
    }

    const Error reg_err = irq_register(msg.irq_num, handler, ctx);
    if (reg_err.is_err()) {
        if (board.free_msi_vector) board.free_msi_vector(msg.irq_num);
        return reg_err;
    }

#if defined(KEEL_FREESTANDING)
    const Error en_err = irq_enable_line(msg.irq_num, 0x60u);
    if (en_err.is_err()) {
        keel::discard(irq_unregister(msg.irq_num));
        if (board.free_msi_vector) board.free_msi_vector(msg.irq_num);
        return en_err;
    }

    // Prefer MSI-X (0x11) when present and backed by a valid MMIO BAR.
    if (msix_cap != 0u) {
        const u16 init_ctrl = read_cfg16(dev.bdf, as<u16>(msix_cap + 2u));
        const usize raw_entries = as<usize>(init_ctrl & 0x07FFu) + 1u;
        const u32 dw1 = read_cfg32(dev.bdf, as<u16>(msix_cap + 4u));
        const u8 bir = as<u8>(dw1 & 0x07u);
        const u64 table_off = as<u64>(dw1 & ~0x07u);
        if (bir < 6u && dev.bars[bir].is_mmio && dev.bars[bir].phys_addr != 0u &&
            table_off + 16u <= dev.bars[bir].size) {
            const usize max_bar_entries = as<usize>((dev.bars[bir].size - table_off) / 16ULL);
            const usize table_entries = (raw_entries < max_bar_entries) ? raw_entries : max_bar_entries;
            const u64 entry_phys = dev.bars[bir].phys_addr + table_off;
            const u64 page_phys = align_down_page_u64(entry_phys);
            const usize entry_off_in_page = as<usize>(entry_phys - page_phys);
            const usize map_bytes = align_up_page(entry_off_in_page + table_entries * 16u);
            auto map_r = mmu_map_mmio(page_phys, map_bytes);
            if (map_r.is_ok()) {
                u16 cmd = read_cfg16(dev.bdf, 0x04u);
                // Ensure Memory Space (0x0002) and Bus Master (0x0004) are enabled before MSI-X table MMIO.
                write_cfg16(dev.bdf, 0x04u, as<u16>(cmd | 0x0006u));

                u16 ctrl = read_cfg16(dev.bdf, as<u16>(msix_cap + 2u));
                // Disable & function-mask while programming table entries.
                write_cfg16(dev.bdf, as<u16>(msix_cap + 2u), as<u16>((ctrl & ~0x8000u) | 0x4000u));

                auto* entry = reinterpret_cast<volatile u32*>(
                    static_cast<u8*>(map_r.value()) + entry_off_in_page
                );
                // Mask all stale vectors 1..N-1 left unmasked by UEFI firmware drivers.
                for (usize v = 1u; v < table_entries; ++v) {
                    volatile u32* vec = entry + v * 4u;
                    vec[3] = vec[3] | 1u;
                }
                entry[3] = 1u; // Mask entry 0
                entry[0] = as<u32>(msg.address & 0xFFFFFFFFULL);
                entry[1] = as<u32>(msg.address >> 32);
                entry[2] = msg.data;
                entry[3] = 0u; // Unmask entry 0
                keel::discard(entry[3]); // Flush posted MMIO write

                // Ensure Memory Space | Bus Master | Interrupt Disable (legacy INTx off) and enable MSI-X.
                cmd = read_cfg16(dev.bdf, 0x04u);
                write_cfg16(dev.bdf, 0x04u, as<u16>(cmd | 0x0406u));
                ctrl = read_cfg16(dev.bdf, as<u16>(msix_cap + 2u));
                write_cfg16(dev.bdf, as<u16>(msix_cap + 2u), as<u16>((ctrl | 0x8000u) & ~0x4000u));

                out_handle.bdf = dev.bdf;
                out_handle.irq_num = msg.irq_num;
                out_handle.cap_id = kPciCapIdMsix;
                out_handle.cap_offset = msix_cap;
                out_handle.active = true;
                out_handle.msix_table_virt = map_r.value();
                out_handle.msix_map_bytes = map_bytes;
                out_handle.msix_entry_off = entry_off_in_page;
                return Error::ok();
            }
        }
    }
#else
    keel::unused(msix_cap);
#endif

    // Fall back to MSI (0x05).
    if (msi_cap != 0u) {
        u16 ctrl = read_cfg16(dev.bdf, as<u16>(msi_cap + 2u));
        const bool is_64 = (ctrl & (u16{1} << 7)) != 0u;
        const bool has_pvm = (ctrl & (u16{1} << 8)) != 0u;

        // Clear MSI Enable (bit 0) and set Multiple Message Enable [6:4] = 0 (1 vector).
        ctrl = as<u16>(ctrl & ~(u16{1} | (u16{0x7u} << 4)));
        write_cfg16(dev.bdf, as<u16>(msi_cap + 2u), ctrl);

        write_cfg32(dev.bdf, as<u16>(msi_cap + 4u), as<u32>(msg.address & 0xFFFFFFFFULL));
        if (is_64) {
            write_cfg32(dev.bdf, as<u16>(msi_cap + 8u), as<u32>(msg.address >> 32));
            write_cfg16(dev.bdf, as<u16>(msi_cap + 12u), as<u16>(msg.data & 0xFFFFu));
            if (has_pvm) {
                const u32 mask = read_cfg32(dev.bdf, as<u16>(msi_cap + 16u));
                write_cfg32(dev.bdf, as<u16>(msi_cap + 16u), mask & ~u32{1});
            }
        } else {
            write_cfg16(dev.bdf, as<u16>(msi_cap + 8u), as<u16>(msg.data & 0xFFFFu));
            if (has_pvm) {
                const u32 mask = read_cfg32(dev.bdf, as<u16>(msi_cap + 12u));
                write_cfg32(dev.bdf, as<u16>(msi_cap + 12u), mask & ~u32{1});
            }
        }

        // Ensure Memory Space | Bus Master | Interrupt Disable (legacy INTx off) and enable MSI (bit 0).
        const u16 cmd = read_cfg16(dev.bdf, 0x04u);
        write_cfg16(dev.bdf, 0x04u, as<u16>(cmd | 0x0406u));
        write_cfg16(dev.bdf, as<u16>(msi_cap + 2u), as<u16>(ctrl | u16{1}));

        out_handle.bdf = dev.bdf;
        out_handle.irq_num = msg.irq_num;
        out_handle.cap_id = kPciCapIdMsi;
        out_handle.cap_offset = msi_cap;
        out_handle.active = true;
        return Error::ok();
    }

#if defined(KEEL_FREESTANDING)
    keel::discard(irq_disable_line(msg.irq_num));
#endif
    keel::discard(irq_unregister(msg.irq_num));
    if (board.free_msi_vector) board.free_msi_vector(msg.irq_num);
    return Error{ErrorCode::NotSupported, 0};
}

void PcieBus::disable_msi_or_msix(PcieMsiHandle& handle) noexcept {
    if (!handle.active) {
        return;
    }
    if (handle.cap_id == kPciCapIdMsix) {
        const u16 ctrl = read_cfg16(handle.bdf, as<u16>(handle.cap_offset + 2u));
        write_cfg16(handle.bdf, as<u16>(handle.cap_offset + 2u), as<u16>((ctrl & ~0x8000u) | 0x4000u));
#if defined(KEEL_FREESTANDING)
        if (handle.msix_table_virt) {
            auto* entry = reinterpret_cast<volatile u32*>(
                static_cast<u8*>(handle.msix_table_virt) + handle.msix_entry_off
            );
            entry[3] = 1u; // Mask entry 0
            keel::discard(entry[3]);
            mmu_unmap_mmio(handle.msix_table_virt, handle.msix_map_bytes);
        }
#endif
    } else if (handle.cap_id == kPciCapIdMsi) {
        const u16 ctrl = read_cfg16(handle.bdf, as<u16>(handle.cap_offset + 2u));
        write_cfg16(handle.bdf, as<u16>(handle.cap_offset + 2u), as<u16>(ctrl & ~u16{1}));
    }

#if defined(KEEL_FREESTANDING)
    keel::discard(irq_disable_line(handle.irq_num));
#endif
    keel::discard(irq_unregister(handle.irq_num));
    const BoardProfile& board = active_board_profile();
    if (board.free_msi_vector) {
        board.free_msi_vector(handle.irq_num);
    }
    handle = PcieMsiHandle{};
}

const PcieDeviceInfo* PcieBus::find_by_class(u8 cls, u8 sub, u8 prog_if, usize index) const noexcept {
    usize seen = 0u;
    for (usize i = 0u; i < m_devices.size(); ++i) {
        const auto& d = m_devices[i];
        if (d.class_code == cls && d.subclass == sub && d.prog_if == prog_if) {
            if (seen == index) return &d;
            ++seen;
        }
    }
    return nullptr;
}

const PcieDeviceInfo* PcieBus::find_by_vendor(u16 vendor_id, Optional<u16> device_id, usize index) const noexcept {
    usize seen = 0u;
    for (usize i = 0u; i < m_devices.size(); ++i) {
        const auto& d = m_devices[i];
        if (d.vendor_id == vendor_id && (!device_id.has_value() || d.device_id == *device_id)) {
            if (seen == index) return &d;
            ++seen;
        }
    }
    return nullptr;
}

} // namespace keel::bare
