#include "keel/bare/system_session.h"

#if defined(KEEL_FREESTANDING)

#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/edid.h"
#include "keel/bare/exfat.h"
#include "keel/bare/fdt.h"
#include "keel/bare/mmu.h"
#include "keel/bare/net_stack.h"
#include "keel/bare/smp.h"
#include "keel/bare/vfs.h"
#include "keel/format.h"
#include "keel/fs.h"

namespace keel::bare {

#if defined(__aarch64__)
const FdtSummary& aarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return aarch64_fdt_summary(); }
#elif defined(__riscv)
const FdtSummary& riscv64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return riscv64_fdt_summary(); }
#elif defined(__loongarch__)
const FdtSummary& loongarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return loongarch64_fdt_summary(); }
#elif defined(__x86_64__)
const AcpiInfo& x86_64_acpi_info() noexcept;
#endif

namespace {

[[nodiscard]] bool is_all_zero_bytes(ByteRef buf) noexcept {
    for (usize i = 0u; i < buf.size(); ++i) {
        if (buf[i] != 0u) return false;
    }
    return true;
}

} // namespace

void SystemSession::detach_unplugged_hid_for_slot(XhciSlot& slot) noexcept {
    for (usize k = 0u; k < kMaxKeyboardsPerBus; ++k) {
        if (!slot.keyboards[k].is_initialized()) continue;
        const u8 sid = slot.keyboards[k].slot_id();
        bool found = false;
        for (usize d = 0u; d < slot.bus.devices().size(); ++d) {
            if (slot.bus.devices()[d].slot_id == sid) {
                found = true;
                break;
            }
        }
        if (!found) {
            slot.keyboards[k].shutdown();
        }
    }
    for (usize p = 0u; p < kMaxPointersPerBus; ++p) {
        if (!slot.pointers[p].is_initialized()) continue;
        const u8 sid = slot.pointers[p].slot_id();
        bool found = false;
        for (usize d = 0u; d < slot.bus.devices().size(); ++d) {
            if (slot.bus.devices()[d].slot_id == sid) {
                found = true;
                break;
            }
        }
        if (!found) {
            slot.pointers[p].shutdown();
        }
    }
}

void SystemSession::attach_hid_devices_for_slot(XhciSlot& slot) noexcept {
    if (!m_pages || !slot.active) return;
    const auto devs = slot.bus.devices();
    for (usize d = 0u; d < devs.size(); ++d) {
        const UsbDeviceRecord& dev = devs[d];
        if (dev.slot_id == 0u) continue;

        for (usize ai = 0u; ai < dev.active_config.alt_count; ++ai) {
            const UsbInterfaceAltInfo& iface = dev.active_config.alts[ai];
            if (iface.class_code != 0x03u || iface.alt_setting != 0u) continue;
            if (iface.find_endpoint(UsbEndpointType::Interrupt, true) == nullptr) continue;

            bool kbd_already = false;
            bool kbd_has_companion_ptr = false;
            usize kbd_free = kInvalidIndex;
            for (usize k = 0u; k < kMaxKeyboardsPerBus; ++k) {
                if (slot.keyboards[k].is_initialized() &&
                    slot.keyboards[k].slot_id() == dev.slot_id &&
                    slot.keyboards[k].iface_num() == iface.iface_num) {
                    kbd_already = true;
                    if (slot.keyboards[k].has_companion_pointer()) {
                        kbd_has_companion_ptr = true;
                    }
                }
                if (!slot.keyboards[k].is_initialized() && kbd_free == kInvalidIndex) {
                    kbd_free = k;
                }
            }

            bool ptr_already = kbd_has_companion_ptr;
            usize ptr_free = kInvalidIndex;
            for (usize p = 0u; p < kMaxPointersPerBus; ++p) {
                if (slot.pointers[p].is_initialized() &&
                    slot.pointers[p].slot_id() == dev.slot_id &&
                    slot.pointers[p].iface_num() == iface.iface_num) {
                    ptr_already = true;
                }
                if (!slot.pointers[p].is_initialized() && ptr_free == kInvalidIndex) {
                    ptr_free = p;
                }
            }

            if (kbd_already && ptr_already) continue;

            HidReportLayout layout{};
            const bool parsed = fetch_hid_report_descriptor(
                slot.xhci, dev.slot_id, iface.iface_num, iface.hid_report_desc_len, layout
            );
            const bool want_kbd = parsed ? layout.has_keyboard : (iface.protocol == 0x01u);
            const bool want_ptr = parsed ? layout.has_pointer : (iface.protocol == 0x02u);

            // Single-endpoint composite HID interfaces (e.g. wireless keyboard+mouse combo dongles)
            // are owned exclusively by UsbHidKeyboard, which demuxes pointer reports into its
            // companion queue to avoid configuring the same Interrupt-IN endpoint twice.
            bool kbd_attached = kbd_already;
            if (want_kbd && !kbd_already && kbd_free != kInvalidIndex) {
                if (slot.keyboards[kbd_free].init(
                        *m_pages, slot.xhci, dev, &iface, parsed ? &layout : nullptr
                    ).is_ok()) {
                    kbd_attached = true;
                }
            }
            if (want_ptr && !(want_kbd && kbd_attached) && !ptr_already && ptr_free != kInvalidIndex) {
                keel::discard(slot.pointers[ptr_free].init(
                    *m_pages, slot.xhci, dev, &iface, parsed ? &layout : nullptr
                ));
            }
        }
    }
}

Error SystemSession::init(PageBitmapAllocator& phys_pages,
                          const FramebufferInfo* fb,
                          const SystemSessionConfig& cfg) noexcept {
    shutdown();
    m_pages = &phys_pages;

    if (cfg.map_framebuffer && fb && fb->is_valid()) {
        auto wc_r = mmu_map_wc(fb->phys_base, fb->byte_size());
        if (wc_r.is_ok()) {
            m_fb = *fb;
            m_fb_mapped = wc_r.value();
            m_fb_mapped_bytes = fb->byte_size();
            m_vram_wc = MutByteRef(static_cast<u8*>(m_fb_mapped), m_fb_mapped_bytes);
            m_has_fb = true;
        }
    }

    if (cfg.init_input) {
        keel::discard(m_ps2_kbd.init());
    }

#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        const u8 bus_end = as<u8>((fdt.pcie_ecam_size > 0x01000000ULL) ? 15u : ((fdt.pcie_ecam_size >> 20) - 1u));
        m_ecam_bytes = as<usize>(as<u32>(bus_end) + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, m_ecam_bytes);
        if (ecam_r.is_ok()) {
            m_ecam_virt = ecam_r.value();
            if (m_pci.init(PcieConfigOps::from_ecam(m_ecam_virt, 0u), 0u, bus_end,
                           fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok()) {
                m_pci_ok = m_pci.enumerate().is_ok();
            }
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u && acpi.pcie_bus_end >= acpi.pcie_bus_start) {
        m_ecam_bytes = as<usize>(as<u32>(acpi.pcie_bus_end - acpi.pcie_bus_start) + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, m_ecam_bytes);
        if (ecam_r.is_ok()) {
            m_ecam_virt = ecam_r.value();
            if (m_pci.init(PcieConfigOps::from_ecam(m_ecam_virt, acpi.pcie_bus_start),
                           acpi.pcie_bus_start, acpi.pcie_bus_end).is_ok()) {
                m_pci_ok = m_pci.enumerate().is_ok();
            }
        }
    }
#endif

    const BootVideoOverride vid_ov = parse_boot_video_cmdline(boot_cmdline());
    if (m_has_fb && vid_ov.dpi > 0u) {
        m_fb.dpi_hint = vid_ov.dpi;
    }

    // Initialize xHCI buses before /data mount so KEEL_LIVE on USB flash drives
    // can supply optional GPU firmware blobs (Intel GuC, Mali CSF) before GPU init.
    if (m_pci_ok && (cfg.init_input || cfg.init_network || cfg.mount_data_vfs)) {
        const u32 rt_cpu = (online_cpu_count() > 1u) ? (online_cpu_count() - 1u) : 0u;
        for (usize idx = 0u; idx < kMaxXhciSlots; ++idx) {
            const PcieDeviceInfo* dev = m_pci.find_by_class(0x0Cu, 0x03u, 0x30u, idx);
            if (!dev) break;

            XhciSlot& slot = m_xhci_slots[idx];
            slot.vendor_id = dev->vendor_id;
            slot.device_id = dev->device_id;
            slot.bus.set_bus_id(as<u8>(idx));

            keel::discard(slot.xhci.enable_irq(m_pci, *dev, rt_cpu));
            if (slot.xhci.init_pci(phys_pages, m_pci, *dev).is_err()) {
                slot.xhci.shutdown();
                continue;
            }
            slot.active = true;
            m_active_buses[m_active_bus_count++] = &slot.bus;
            keel::discard(slot.bus.enumerate(phys_pages, slot.xhci));
            if (cfg.init_input) {
                attach_hid_devices_for_slot(slot);
            }
        }
    }

    // Mount /data before native GPU bring-up so optional firmware blobs (GuC, Mali CSF)
    // can be loaded from /data/firmware/... during GPU initialization.
    if (cfg.mount_data_vfs) {
        BlockDevice* raw_blk = nullptr;
        bool raw_blk_is_usb = false;
        if (m_pci_ok) {
            if (const PcieDeviceInfo* nvme_pci = m_pci.find_by_class(0x01u, 0x08u, 0x02u)) {
                if (m_nvme_dev.init_pci(phys_pages, m_pci, *nvme_pci).is_ok()) {
                    raw_blk = &m_nvme_dev;
                    m_blk_name.assign("NVMe");
                }
            }
        }
        if (!raw_blk) {
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
            for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
                if (m_vblk_dev.init_mmio(phys_pages, fdt.virtio_mmio_bases[i]).is_ok()) {
                    raw_blk = &m_vblk_dev;
                    m_blk_name.assign("VirtIO-Blk");
                    break;
                }
            }
            if (!raw_blk && m_pci_ok) {
                const PcieDeviceInfo* vp = m_pci.find_by_vendor(0x1AF4u, 0x1042u);
                if (!vp) vp = m_pci.find_by_vendor(0x1AF4u, 0x1001u);
                if (vp && m_vblk_dev.init_pci(phys_pages, m_pci, *vp).is_ok()) {
                    raw_blk = &m_vblk_dev;
                    m_blk_name.assign("VirtIO-Blk");
                }
            }
#elif defined(__x86_64__)
            if (m_pci_ok) {
                const PcieDeviceInfo* vp = m_pci.find_by_vendor(0x1AF4u, 0x1042u);
                if (!vp) vp = m_pci.find_by_vendor(0x1AF4u, 0x1001u);
                if (vp && m_vblk_dev.init_pci(phys_pages, m_pci, *vp).is_ok()) {
                    raw_blk = &m_vblk_dev;
                    m_blk_name.assign("VirtIO-Blk");
                }
            }
#endif
        }
        if (!raw_blk) {
            for (usize bi = 0u; bi < kMaxXhciSlots && !raw_blk; ++bi) {
                XhciSlot& slot = m_xhci_slots[bi];
                if (!slot.active) continue;
                for (usize di = 0u; di < UsbBus::kMaxDevices; ++di) {
                    const UsbDeviceRecord* udev =
                        slot.bus.find_by_interface_class(0x08u, u8{0x06u}, u8{0x50u}, di);
                    if (!udev) break;
                    if (m_usb_msc_dev.init(slot.bus, *udev).is_err()) {
                        m_usb_msc_dev.shutdown();
                        continue;
                    }
                    if (m_usb_msc_dev.block_size() != 512u || m_usb_msc_dev.block_count() < 8192u) {
                        m_usb_msc_dev.shutdown();
                        continue;
                    }
                    auto pt = parse_partitions(m_usb_msc_dev);
                    bool has_live = false;
                    if (pt.is_ok()) {
                        for (usize pi = 0u; pi < pt.value().count; ++pi) {
                            if (pt.value().entries[pi].name.as_ref() == "KEEL_LIVE") {
                                has_live = true;
                                break;
                            }
                        }
                    }
                    if (!has_live) {
                        m_usb_msc_dev.shutdown();
                        continue;
                    }
                    raw_blk = &m_usb_msc_dev;
                    raw_blk_is_usb = true;
                    m_blk_name.assign("USB-MSC");
                    break;
                }
            }
        }

        if (raw_blk && raw_blk->block_size() == 512u && raw_blk->block_count() >= 8192u) {
            bool found_part = false;
            u64 first_lba = 0u;
            u64 part_blocks = 0u;
            bool freshly_formatted = false;

            auto pt = parse_partitions(*raw_blk);
            if (pt.is_ok()) {
                for (usize i = 0u; i < pt.value().count; ++i) {
                    if (pt.value().entries[i].name.as_ref() == "KEEL_LIVE") {
                        first_lba = pt.value().entries[i].first_lba;
                        part_blocks = pt.value().entries[i].block_count;
                        found_part = true;
                        break;
                    }
                }
            }
            // Never auto-format an arbitrary USB flash drive.
            if (!found_part && cfg.format_blank_data_disk && !raw_blk_is_usb) {
                u8 probe[4096]{};
                if (raw_blk->read_blocks(0u, MutByteRef(probe, sizeof(probe))).is_ok() &&
                    is_all_zero_bytes(ByteRef(probe, sizeof(probe)))) {
                    const StaticArray<u8, 16> live_guid = {
                        0x4Bu, 0x45u, 0x45u, 0x4Cu, 0x4Cu, 0x49u, 0x56u, 0x45u,
                        0xB1u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
                    };
                    if (format_gpt_single_partition(*raw_blk, "KEEL_LIVE", kGptBasicDataTypeGuid, live_guid, 64u).is_ok()) {
                        auto pt2 = parse_partitions(*raw_blk);
                        if (pt2.is_ok() && pt2.value().count > 0u) {
                            first_lba = pt2.value().entries[0].first_lba;
                            part_blocks = pt2.value().entries[0].block_count;
                            found_part = true;
                            freshly_formatted = true;
                        }
                    }
                }
            }
            if (found_part &&
                m_data_part.init(*raw_blk, first_lba, part_blocks).is_ok() &&
                m_data_cache.init(m_data_part, 64u).is_ok()) {
                if (freshly_formatted) {
                    keel::discard(ExfatFilesystem::mkfs(m_data_cache, "KEELLIVE", 8u));
                }
                auto fs_r = ExfatFilesystem::mount(m_data_cache);
                if (fs_r.is_ok() && kernel_vfs().mount("/data", keel::move(fs_r.value())).is_ok()) {
                    m_data_mounted = true;
                    if (freshly_formatted) {
                        keel::discard(fs_create_dirs("/data/ftp"));
                        keel::discard(fs_write_text("/data/welcome.txt",
                                                    "Hello from keel::bare + guikit (NVMe exFAT)!\n"));
                        keel::discard(kernel_vfs().sync_all());
                    }
                }
            }
        }
    }

    if (cfg.map_framebuffer && cfg.prefer_virtio_gpu) {
        const u32 pref_w = vid_ov.has_resolution ? vid_ov.width : ((fb && fb->width >= 1024u) ? fb->width : 1280u);
        const u32 pref_h = vid_ov.has_resolution ? vid_ov.height : ((fb && fb->height >= 600u) ? fb->height : 800u);
        const bool force_pref = vid_ov.has_resolution;
        bool vgpu_ok = false;
        if (m_pci_ok) {
            if (const PcieDeviceInfo* vgpu_pci = m_pci.find_by_vendor(kVirtioGpuPciVendorId, kVirtioGpuPciDeviceId)) {
                const Error ve = m_vgpu.init_pci(phys_pages, m_pci, *vgpu_pci, pref_w, pref_h, force_pref, vid_ov.dpi);
                vgpu_ok = ve.is_ok();
                if (!vgpu_ok) {
                    keel::println("[KEEL-BARE] VirtIO-GPU PCI init failed: code={}",
                                  as<i32>(ve.code));
                }
            }
        }
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
        if (!vgpu_ok) {
            for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
                if (m_vgpu.init_mmio(phys_pages, fdt.virtio_mmio_bases[i], pref_w, pref_h, force_pref, vid_ov.dpi).is_ok()) {
                    vgpu_ok = true;
                    break;
                }
            }
        }
#endif
        if (vgpu_ok && m_vgpu.is_initialized()) {
            if (m_fb_mapped && m_fb_mapped_bytes > 0u) {
                mmu_unmap_wc(m_fb_mapped, m_fb_mapped_bytes);
                m_fb_mapped = nullptr;
                m_fb_mapped_bytes = 0u;
            }
            m_fb = m_vgpu.framebuffer_info();
            m_vram_wc = m_vgpu.scanout_bytes();
            m_has_fb = true;
            m_active_display = &m_vgpu;
            m_gpu_name.assign(m_vgpu.backend_name());
            keel::println("[KEEL-BARE] VirtIO-GPU: {}x{} dpi={} edid={} virgl={} virgl2={} capset_id={} capset_ver={} capset_bytes={}",
                          m_vgpu.width(), m_vgpu.height(),
                          m_fb.effective_dpi(),
                          m_vgpu.has_edid() ? "yes" : "no",
                          m_vgpu.has_virgl() ? "yes" : "no",
                          m_vgpu.has_virgl2() ? "yes" : "no",
                          m_vgpu.virgl_capset_id(),
                          m_vgpu.virgl_capset_version(),
                          m_vgpu.virgl_caps_bytes().size());
        }
    }

    if (!m_active_display && m_has_fb) {
#if defined(__x86_64__)
        if (cfg.map_framebuffer && m_pci_ok) {
            for (usize i = 0u; i < m_pci.devices().size(); ++i) {
                const PcieDeviceInfo& pd = m_pci.devices()[i];
                if (pd.class_code != 0x03u) continue;
                if (!classify_intel_gpu_pci_id(pd.vendor_id, pd.device_id).has_value()) continue;
                auto ig = make_unique<IntelGpuDevice>();
                if (!ig) break;
                IntelGpuInitOptions opts{};
                opts.pref_width = m_fb.width;
                opts.pref_height = m_fb.height;
                opts.pref_dpi = vid_ov.dpi;
                opts.enable_3d = cfg.init_3d_gles3;
                Array<u8> guc_fw{};
                if (m_data_mounted && cfg.init_3d_gles3) {
                    static constexpr StringRef kGucPaths[3] = {
                        "/data/firmware/i915/adlp_guc_70.bin",
                        "/data/firmware/i915/tgl_guc_70.bin",
                        "/data/firmware/i915/guc.bin",
                    };
                    for (StringRef gp : kGucPaths) {
                        auto fr = fs_read_file(gp);
                        if (fr.is_ok() && !fr.value().empty()) {
                            guc_fw = keel::move(fr.value());
                            opts.guc_firmware_blob = ByteRef(guc_fw.data(), guc_fw.size());
                            break;
                        }
                    }
                }
                if (ig->init_pci(phys_pages, m_pci, pd, opts).is_ok()) {
                    m_intel_gpu = keel::move(ig);
                    m_active_display = m_intel_gpu.get();
                    m_fb = m_intel_gpu->display_fb_info();
                    m_vram_wc = m_intel_gpu->display_scanout_bytes();
                    m_gpu_name.assign(m_intel_gpu->backend_name());
                    keel::println("[KEEL-BARE] Intel GPU: {} ({}x{}, pipe={}, 3d={}, guc_fb={})",
                                  m_intel_gpu->backend_name(),
                                  m_fb.width, m_fb.height,
                                  m_intel_gpu->active_pipe(),
                                  m_intel_gpu->has_3d_engine() ? "yes" : "no",
                                  m_intel_gpu->guc_fallback_active() ? "yes" : "no");
                    break;
                }
            }
        }
#endif
    }

    if (!m_active_display && m_has_fb) {
#if defined(__x86_64__)
        if (cfg.map_framebuffer && m_pci_ok) {
            for (usize i = 0u; i < m_pci.devices().size(); ++i) {
                const PcieDeviceInfo& pd = m_pci.devices()[i];
                if (pd.class_code != 0x03u) continue;
                if (!classify_amd_gpu_pci_id(pd.vendor_id, pd.device_id).has_value()) continue;
                auto ag = make_unique<AmdDisplayDevice>();
                if (!ag) break;
                if (ag->init_pci(phys_pages, m_pci, pd, 2u).is_ok()) {
                    m_amd_gpu = keel::move(ag);
                    m_active_display = m_amd_gpu.get();
                    m_fb = m_amd_gpu->display_fb_info();
                    m_vram_wc = m_amd_gpu->display_scanout_bytes();
                    m_gpu_name.assign(m_amd_gpu->backend_name());
                    keel::println("[KEEL-BARE] AMD Display: {} ({}x{}, pipe={})",
                                  m_amd_gpu->backend_name(),
                                  m_fb.width, m_fb.height,
                                  m_amd_gpu->active_pipe());
                    break;
                }
            }
        }
#endif
    }

    if (!m_active_display && m_has_fb) {
#if defined(__aarch64__)
        if (cfg.map_framebuffer && fdt.bcm_hvs_base != 0u) {
            if (fdt.bcm_mbox_base != 0u) {
                auto mb = make_unique<VcMailbox>();
                if (mb && mb->init_fdt(phys_pages, fdt).is_ok()) {
                    keel::discard(mb->set_power_state(VcMailbox::kPowerDeviceV3d, true));
                    keel::discard(mb->set_clock_rate(VcMailbox::kClockV3d,
                                                     fdt.bcm_is_2712 ? 800000000u : 500000000u));
                    m_rpi_mbox = keel::move(mb);
                }
            }
            auto rpi = make_unique<RpiHvsDisplayDevice>();
            if (rpi && rpi->init_fdt(phys_pages, fdt, m_fb.width, m_fb.height).is_ok()) {
                m_rpi_hvs = keel::move(rpi);
                m_active_display = m_rpi_hvs.get();
                m_fb = m_rpi_hvs->display_fb_info();
                m_vram_wc = m_rpi_hvs->display_scanout_bytes();
                m_gpu_name.assign(m_rpi_hvs->backend_name());
                if (cfg.init_3d_gles3 && fdt.bcm_v3d_hub_base != 0u) {
                    auto vd = make_unique<V3dDevice>();
                    if (vd && vd->init_fdt(phys_pages, fdt).is_ok()) {
                        m_rpi_v3d = keel::move(vd);
                    }
                }
                keel::println("[KEEL-BARE] RPi Display: {} ({}x{}, v3d={})",
                              m_rpi_hvs->backend_name(), m_fb.width, m_fb.height,
                              (m_rpi_v3d && m_rpi_v3d->is_initialized()) ? "yes" : "no");
            }
        }
        if (!m_active_display && cfg.map_framebuffer && fdt.rk_vop2_base != 0u) {
            auto rk = make_unique<RkVop2DisplayDevice>();
            if (rk && rk->init_fdt(phys_pages, fdt, m_fb.width, m_fb.height).is_ok()) {
                m_rk_vop2 = keel::move(rk);
                m_active_display = m_rk_vop2.get();
                m_fb = m_rk_vop2->display_fb_info();
                m_vram_wc = m_rk_vop2->display_scanout_bytes();
                m_gpu_name.assign(m_rk_vop2->backend_name());
                if (cfg.init_3d_gles3 && fdt.mali_gpu_base != 0u) {
                    Array<u8> csf_fw{};
                    ByteRef csf_ref{};
                    if (m_data_mounted && fdt.mali_is_valhall_csf) {
                        auto fr = fs_read_file("/data/firmware/arm/mali/arch10.8/mali_csffw.bin");
                        if (fr.is_ok() && !fr.value().empty()) {
                            csf_fw = keel::move(fr.value());
                            csf_ref = ByteRef(csf_fw.data(), csf_fw.size());
                        }
                    }
                    auto md = make_unique<MaliDevice>();
                    if (md && md->init_fdt(phys_pages, fdt, csf_ref).is_ok()) {
                        m_mali_gpu = keel::move(md);
                    }
                }
                keel::println("[KEEL-BARE] Rockchip Display: {} ({}x{}, mali_3d={}, csf_fb={})",
                              m_rk_vop2->backend_name(), m_fb.width, m_fb.height,
                              (m_mali_gpu && m_mali_gpu->has_3d_ready()) ? "yes" : "no",
                              (m_mali_gpu && m_mali_gpu->csf_fallback_active()) ? "yes" : "no");
            }
        }
#endif
    }

    if (!m_active_display && m_has_fb) {
        m_gop_display = make_unique<UefiGopDisplayDriver>(m_fb, m_vram_wc);
        if (m_gop_display) {
            m_active_display = m_gop_display.get();
            m_gpu_name.assign("uefi-gop");
        }
    }

    if (cfg.init_3d_gles3) {
        keel::discard(ensure_gles3_driver(1u));
    }

    if (cfg.init_network) {
        NetDevice* active_nic = nullptr;
        if (m_pci_ok) {
            const PcieDeviceInfo* ep = m_pci.find_by_vendor(0x8086u, 0x100Eu);
            if (!ep) ep = m_pci.find_by_vendor(0x8086u, 0x10D3u);
            if (!ep) ep = m_pci.find_by_class(0x02u, 0x00u, 0x00u);
            if (ep && m_e1000_dev.init_pci(phys_pages, m_pci, *ep).is_ok()) {
                active_nic = &m_e1000_dev;
                m_nic_name.assign("e1000");
            }
        }
        if (!active_nic) {
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
            for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
                if (m_vnet_dev.init_mmio(phys_pages, fdt.virtio_mmio_bases[i]).is_ok()) {
                    active_nic = &m_vnet_dev;
                    m_nic_name.assign("virtio-net");
                    break;
                }
            }
            if (!active_nic && m_pci_ok) {
                const PcieDeviceInfo* vp = m_pci.find_by_vendor(0x1AF4u, 0x1041u);
                if (!vp) vp = m_pci.find_by_vendor(0x1AF4u, 0x1000u);
                if (vp && m_vnet_dev.init_pci(phys_pages, m_pci, *vp).is_ok()) {
                    active_nic = &m_vnet_dev;
                    m_nic_name.assign("virtio-net");
                }
            }
#elif defined(__x86_64__)
            if (m_pci_ok) {
                const PcieDeviceInfo* vp = m_pci.find_by_vendor(0x1AF4u, 0x1041u);
                if (!vp) vp = m_pci.find_by_vendor(0x1AF4u, 0x1000u);
                if (vp && m_vnet_dev.init_pci(phys_pages, m_pci, *vp).is_ok()) {
                    active_nic = &m_vnet_dev;
                    m_nic_name.assign("virtio-net");
                }
            }
#endif
        }
        if (!active_nic) {
            for (usize i = 0u; i < kMaxXhciSlots; ++i) {
                if (!m_xhci_slots[i].active) continue;
                if (const UsbDeviceRecord* ed = m_xhci_slots[i].bus.find_by_interface_class(0x02u, 0x06u)) {
                    if (m_ecm_dev.init(phys_pages, m_xhci_slots[i].bus, *ed).is_ok()) {
                        active_nic = &m_ecm_dev;
                        m_nic_name.assign("usb-cdc-ecm");
                        break;
                    }
                }
            }
        }

        NetStack& net = kernel_net_stack();
        if (active_nic && net.init(*active_nic).is_ok() && net.start_worker().is_ok()) {
            m_net_started = true;
            const MacAddr mac = active_nic->mac_addr();
            format_into(m_mac_str, "{:x}:{:x}:{:x}:{:x}:{:x}:{:x}",
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            if (net.dhcp_configure(cfg.dhcp_timeout_ms).is_err()) {
                net.configure_static(NetInterfaceConfig{
                    NetIpv4(10u, 0u, 2u, 15u),
                    NetIpv4(255u, 255u, 255u, 0u),
                    NetIpv4(10u, 0u, 2u, 2u),
                    NetIpv4(10u, 0u, 2u, 3u),
                    50u,
                });
            }
            const NetIpv4 ip = net.config().local_ip;
            format_into(m_ip_str, "{}.{}.{}.{}", ip.octets[0], ip.octets[1], ip.octets[2], ip.octets[3]);
            m_net_up = true;
        }
    }

    m_initialized = true;
    return Error::ok();
}

void SystemSession::shutdown() noexcept {
    if (!m_initialized && !m_fb_mapped && !m_ecam_virt) {
        return;
    }

    if (m_net_started) {
        kernel_net_stack().shutdown();
        m_net_started = false;
    }
    m_net_up = false;
    m_ecm_dev.shutdown();
    m_vnet_dev.shutdown();
    m_e1000_dev.shutdown();
    m_nic_name.clear();
    m_ip_str.clear();
    m_mac_str.clear();

    if (m_data_mounted) {
        keel::discard(kernel_vfs().sync_all());
        kernel_vfs().clear_mounts();
        m_data_mounted = false;
    }
    m_nvme_dev.shutdown();
    m_vblk_dev.shutdown();
    m_usb_msc_dev.shutdown();
    m_blk_name.clear();

    for (usize i = 0u; i < kMaxXhciSlots; ++i) {
        for (usize k = 0u; k < kMaxKeyboardsPerBus; ++k) {
            m_xhci_slots[i].keyboards[k].shutdown();
        }
        for (usize p = 0u; p < kMaxPointersPerBus; ++p) {
            m_xhci_slots[i].pointers[p].shutdown();
        }
        m_xhci_slots[i].bus.shutdown();
        m_xhci_slots[i].xhci.shutdown();
        m_xhci_slots[i].active = false;
    }
    m_active_bus_count = 0u;

    if (m_mali_ctx) {
        m_mali_ctx->shutdown();
        m_mali_ctx.reset();
    }
    if (m_v3d_ctx) {
        m_v3d_ctx->shutdown();
        m_v3d_ctx.reset();
    }
    if (m_intel_ctx) {
        m_intel_ctx->shutdown();
        m_intel_ctx.reset();
    }
    if (m_virgl_ctx) {
        m_virgl_ctx->shutdown();
        m_virgl_ctx.reset();
    }
    m_active_gles3 = nullptr;
    m_active_display = nullptr;
    m_gop_display.reset();
    if (m_mali_gpu) {
        m_mali_gpu->shutdown();
        m_mali_gpu.reset();
    }
    if (m_rk_vop2) {
        m_rk_vop2->shutdown();
        m_rk_vop2.reset();
    }
    if (m_rpi_v3d) {
        m_rpi_v3d->shutdown();
        m_rpi_v3d.reset();
    }
    if (m_rpi_hvs) {
        m_rpi_hvs->shutdown();
        m_rpi_hvs.reset();
    }
    if (m_rpi_mbox) {
        m_rpi_mbox->shutdown();
        m_rpi_mbox.reset();
    }
    if (m_amd_gpu) {
        m_amd_gpu->shutdown();
        m_amd_gpu.reset();
    }
    if (m_intel_gpu) {
        m_intel_gpu->shutdown();
        m_intel_gpu.reset();
    }
    m_gpu_name.clear();
    m_vgpu.shutdown();
    m_pci.reset();
    m_pci_ok = false;
    if (m_ecam_virt && m_ecam_bytes > 0u) {
        mmu_unmap_mmio(m_ecam_virt, m_ecam_bytes);
        m_ecam_virt = nullptr;
        m_ecam_bytes = 0u;
    }

    if (m_fb_mapped && m_fb_mapped_bytes > 0u) {
        mmu_unmap_wc(m_fb_mapped, m_fb_mapped_bytes);
        m_fb_mapped = nullptr;
        m_fb_mapped_bytes = 0u;
    }
    m_vram_wc = {};
    m_has_fb = false;
    m_fb = {};
    m_pages = nullptr;
    m_initialized = false;
}

UsbSessionHotplugSummary SystemSession::poll_usb_hotplug() noexcept {
    UsbSessionHotplugSummary total{};
    if (!m_initialized || !m_pages) return total;
    for (usize i = 0u; i < kMaxXhciSlots; ++i) {
        XhciSlot& slot = m_xhci_slots[i];
        if (!slot.active) continue;
        const UsbHotplugSummary hp = slot.bus.poll_hotplug(*m_pages);
        if (hp.added > 0u || hp.removed > 0u) {
            total.added += hp.added;
            total.removed += hp.removed;
            detach_unplugged_hid_for_slot(slot);
            attach_hid_devices_for_slot(slot);
        }
    }
    return total;
}

usize SystemSession::poll_usb_keyboards(MutArrayRef<UsbKeyEvent> out_events) noexcept {
    if (!m_initialized || out_events.empty()) return 0u;
    usize written = 0u;
    for (usize i = 0u; i < kMaxXhciSlots && written < out_events.size(); ++i) {
        XhciSlot& slot = m_xhci_slots[i];
        if (!slot.active) continue;
        for (usize k = 0u; k < kMaxKeyboardsPerBus && written < out_events.size(); ++k) {
            if (!slot.keyboards[k].is_initialized()) continue;
            const usize remain = out_events.size() - written;
            written += slot.keyboards[k].poll(MutArrayRef<UsbKeyEvent>(out_events.data() + written, remain));
        }
    }
    return written;
}

usize SystemSession::poll_usb_pointers(MutArrayRef<UsbPointerEvent> out_events) noexcept {
    if (!m_initialized || out_events.empty()) return 0u;
    usize written = 0u;
    for (usize i = 0u; i < kMaxXhciSlots && written < out_events.size(); ++i) {
        XhciSlot& slot = m_xhci_slots[i];
        if (!slot.active) continue;
        for (usize k = 0u; k < kMaxKeyboardsPerBus && written < out_events.size(); ++k) {
            if (!slot.keyboards[k].has_companion_pointer()) continue;
            while (written < out_events.size()) {
                if (auto ev = slot.keyboards[k].pop_companion_pointer()) {
                    out_events[written++] = *ev;
                } else {
                    break;
                }
            }
        }
        for (usize p = 0u; p < kMaxPointersPerBus && written < out_events.size(); ++p) {
            if (!slot.pointers[p].is_initialized()) continue;
            while (written < out_events.size()) {
                if (auto ev = slot.pointers[p].poll()) {
                    out_events[written++] = *ev;
                } else {
                    break;
                }
            }
        }
    }
    return written;
}

Error SystemSession::ensure_gles3_driver(u32 ctx_id) noexcept {
    if (m_active_gles3 && m_active_gles3->gles_is_initialized()) {
        return Error::ok();
    }
    if (!m_pages) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (m_vgpu.is_initialized() && m_vgpu.has_virgl()) {
        if (!m_virgl_ctx) {
            m_virgl_ctx = make_unique<VirglGlEs3Context>();
            if (!m_virgl_ctx) {
                return Error{ErrorCode::OutOfRange, 0};
            }
        }
        const Error e = m_virgl_ctx->init(*m_pages, m_vgpu, ctx_id);
        if (e.is_err()) {
            m_virgl_ctx.reset();
            return e;
        }
        m_active_gles3 = m_virgl_ctx.get();
        return Error::ok();
    }
    if (m_intel_gpu && m_intel_gpu->is_initialized() && m_intel_gpu->has_3d_engine()) {
        if (!m_intel_ctx) {
            m_intel_ctx = make_unique<IntelGlEs3Context>();
            if (!m_intel_ctx) {
                return Error{ErrorCode::OutOfRange, 0};
            }
        }
        const Error e = m_intel_ctx->init(*m_pages, *m_intel_gpu);
        if (e.is_err()) {
            m_intel_ctx.reset();
            return e;
        }
        m_active_gles3 = m_intel_ctx.get();
        return Error::ok();
    }
    if (m_rpi_v3d && m_rpi_v3d->is_initialized()) {
        if (!m_v3d_ctx) {
            m_v3d_ctx = make_unique<V3dGlEs3Context>();
            if (!m_v3d_ctx) {
                return Error{ErrorCode::OutOfRange, 0};
            }
        }
        const Error e = m_v3d_ctx->init(*m_pages, *m_rpi_v3d, m_rpi_hvs.get());
        if (e.is_err()) {
            m_v3d_ctx.reset();
            return e;
        }
        m_active_gles3 = m_v3d_ctx.get();
        return Error::ok();
    }
    if (m_mali_gpu && m_mali_gpu->is_initialized() && m_mali_gpu->has_3d_ready()) {
        if (!m_mali_ctx) {
            m_mali_ctx = make_unique<MaliGlEs3Context>();
            if (!m_mali_ctx) {
                return Error{ErrorCode::OutOfRange, 0};
            }
        }
        const Error e = m_mali_ctx->init(*m_pages, *m_mali_gpu, m_rk_vop2.get());
        if (e.is_err()) {
            m_mali_ctx.reset();
            return e;
        }
        m_active_gles3 = m_mali_ctx.get();
        return Error::ok();
    }
    return Error{ErrorCode::NotSupported, 0};
}

void SystemSession::release_gles3_driver() noexcept {
    if (m_virgl_ctx) {
        m_virgl_ctx->shutdown();
        m_virgl_ctx.reset();
    }
    if (m_intel_ctx) {
        m_intel_ctx->shutdown();
        m_intel_ctx.reset();
    }
    if (m_v3d_ctx) {
        m_v3d_ctx->shutdown();
        m_v3d_ctx.reset();
    }
    if (m_mali_ctx) {
        m_mali_ctx->shutdown();
        m_mali_ctx.reset();
    }
    m_active_gles3 = nullptr;
}

ByteRef SystemSession::active_scanout_bytes() const noexcept {
    if (m_active_display != nullptr) {
        return m_active_display->scanout_bytes(m_active_display->active_scanout_index());
    }
    return ByteRef(m_vram_wc.data(), m_vram_wc.size());
}

Error SystemSession::flip_display(bool wait_vsync) noexcept {
    if (!m_initialized || !m_active_display) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const Error e = m_active_display->flip_scanout(m_active_display->back_scanout_index(), wait_vsync);
    if (e.is_err()) return e;
    m_fb = m_active_display->display_fb_info();
    m_vram_wc = m_active_display->display_scanout_bytes();
    return Error::ok();
}

bool SystemSession::poll_display_resize(bool defer_old_res_unref, u32& out_old_scanout_res_id) noexcept {
    out_old_scanout_res_id = 0u;
    if (!m_initialized || !m_pages || !m_active_display) {
        return false;
    }
    if (!m_active_display->poll_resize(*m_pages, defer_old_res_unref, out_old_scanout_res_id)) {
        return false;
    }
    m_fb = m_active_display->display_fb_info();
    m_vram_wc = m_active_display->display_scanout_bytes();
    return true;
}

u64 SystemSession::total_xhci_irqs() const noexcept {
    u64 total = 0u;
    for (usize i = 0u; i < kMaxXhciSlots; ++i) {
        if (m_xhci_slots[i].active) {
            total += m_xhci_slots[i].xhci.irq_count();
        }
    }
    return total;
}

} // namespace keel::bare

#endif // KEEL_FREESTANDING
