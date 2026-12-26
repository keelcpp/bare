#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// Bifrost Job Manager slot registers (`JS0` Fragment, `JS1` Vertex/Tiler)
constexpr usize kJmJsBase = 0x1800u;
constexpr usize kJmJsStride = 0x80u;
constexpr usize kJsStatus = 0x24u;
constexpr usize kJsHeadNextLo = 0x40u;
constexpr usize kJsHeadNextHi = 0x44u;
constexpr usize kJsConfigNext = 0x58u;
constexpr usize kJsCommandNext = 0x60u;
constexpr u32 kJsCmdStart = 0x01u;

// Valhall CSF MCU + Doorbell registers
constexpr usize kCsfMcuControl = 0x0700u;
constexpr usize kCsfGlbDoorbell = 0x0800u;
constexpr usize kCsfGlbStatus = 0x0804u;
constexpr usize kCsfCsgRingLo = 0x0820u;
constexpr usize kCsfCsgRingHi = 0x0824u;
constexpr usize kCsfCsgRingSize = 0x0828u;
constexpr u32 kCsfMcuAuto = 0x01u;
constexpr u64 kCsfMcuFwGpuVa = 0x04000000ULL;

} // namespace

Error MaliDevice::init_mmio(PageBitmapAllocator& pages,
                            GpuMmioIo& gpu_mmio,
                            MaliArch arch,
                            ByteRef csf_firmware_blob) noexcept {
    shutdown();
    if (arch == MaliArch::Unknown) return Error{ErrorCode::InvalidArgument, 0};

    m_mmio = &gpu_mmio;
    m_arch = arch;

    if (arch == MaliArch::ValhallG610 && csf_firmware_blob.empty()) {
        // Clean fallback: RK3588 VOP2 DisplayDriver runs standalone without error.
        m_csf_fallback = true;
        m_3d_ready = false;
        m_initialized = true;
        return Error::ok();
    }

    const Error me = m_mmu.init(pages, gpu_mmio, 0u);
    if (me.is_err()) {
        shutdown();
        return me;
    }

    if (arch == MaliArch::ValhallG610) {
        const usize fw_sz = csf_firmware_blob.size();
        const usize fw_pages = (fw_sz + kPageSize - 1u) / kPageSize;
        auto fw_r = DmaBuffer::alloc(pages, fw_pages, 1u);
        if (fw_r.is_err()) {
            shutdown();
            return fw_r.error();
        }
        mem_copy(fw_r.value().virt(), csf_firmware_blob.data(), fw_sz);
        if (m_mmu.map_pages(kCsfMcuFwGpuVa, fw_r.value().phys(), fw_pages, false).is_err()) {
            shutdown();
            return Error{ErrorCode::IoError, 0};
        }
        m_csf_fw_dma = keel::move(fw_r.value());

        auto ring_r = DmaBuffer::alloc(pages, 1u, 1u);
        if (ring_r.is_err()) {
            shutdown();
            return ring_r.error();
        }
        m_csf_ring_dma = keel::move(ring_r.value());
        m_mmio->write32(kCsfMcuControl, kCsfMcuAuto);
        m_mmio->write32(kCsfCsgRingLo, as<u32>(m_csf_ring_dma.phys() & 0xFFFFFFFFULL));
        m_mmio->write32(kCsfCsgRingHi, as<u32>(m_csf_ring_dma.phys() >> 32));
        m_mmio->write32(kCsfCsgRingSize, as<u32>(m_csf_ring_dma.size_bytes()));
    }

    m_3d_ready = true;
    m_csf_fallback = false;
    m_initialized = true;
    return Error::ok();
}

Error MaliDevice::init_fdt(PageBitmapAllocator& pages,
                           const FdtSummary& fdt,
                           ByteRef csf_firmware_blob) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (fdt.mali_gpu_base == 0u) return Error{ErrorCode::NotFound, 0};
    const usize sz = as<usize>((fdt.mali_gpu_size >= 0x4000u && fdt.mali_gpu_size <= 0x200000u)
                                   ? fdt.mali_gpu_size
                                   : 0x4000u);
    auto mr = mmu_map_mmio(fdt.mali_gpu_base, sz);
    if (mr.is_err()) return mr.error();
    m_mapped_mmio = static_cast<u8*>(mr.value());
    m_mapped_mmio_bytes = sz;
    m_live_mmio = LiveMmioIo(m_mapped_mmio, m_mapped_mmio_bytes);
    const MaliArch target_arch = fdt.mali_is_valhall_csf ? MaliArch::ValhallG610 : MaliArch::BifrostG52;
    const Error e = init_mmio(pages, m_live_mmio, target_arch, csf_firmware_blob);
    if (e.is_err()) shutdown();
    return e;
#else
    keel::discard(pages);
    keel::discard(fdt);
    keel::discard(csf_firmware_blob);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void MaliDevice::shutdown() noexcept {
    if (m_csf_fw_dma.is_valid() && m_mmu.is_initialized()) {
        m_mmu.unmap_pages(kCsfMcuFwGpuVa, m_csf_fw_dma.page_count());
    }
    m_csf_fw_dma.reset();
    m_csf_ring_dma.reset();
    m_mmu.shutdown();
#if defined(KEEL_FREESTANDING)
    if (m_mapped_mmio && m_mapped_mmio_bytes > 0u) {
        mmu_unmap_mmio(m_mapped_mmio, m_mapped_mmio_bytes);
    }
#endif
    m_mapped_mmio = nullptr;
    m_mapped_mmio_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_arch = MaliArch::Unknown;
    m_3d_ready = false;
    m_csf_fallback = false;
    m_submit_count = 0u;
    m_initialized = false;
}

Error MaliDevice::submit_jm_job(u64 job_desc_va, u32 slot_idx) noexcept {
    if (!m_initialized || !m_3d_ready || !m_mmio || m_arch != MaliArch::BifrostG52) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const usize jb = kJmJsBase + as<usize>(slot_idx & 1u) * kJmJsStride;
    m_mmio->write32(jb + kJsHeadNextLo, as<u32>(job_desc_va & 0xFFFFFFFFULL));
    m_mmio->write32(jb + kJsHeadNextHi, as<u32>(job_desc_va >> 32));
    m_mmio->write32(jb + kJsConfigNext, 0x00001000u); // AS0 | clean
    m_mmio->write32(jb + kJsCommandNext, kJsCmdStart);
    ++m_submit_count;
    return Error::ok();
}

Error MaliDevice::submit_csf_ring(u64 ring_va, u32 size_bytes) noexcept {
    if (!m_initialized || !m_3d_ready || !m_mmio || m_arch != MaliArch::ValhallG610) {
        return Error{ErrorCode::NotSupported, 0};
    }
    m_mmio->write32(kCsfCsgRingLo, as<u32>(ring_va & 0xFFFFFFFFULL));
    m_mmio->write32(kCsfCsgRingHi, as<u32>(ring_va >> 32));
    m_mmio->write32(kCsfCsgRingSize, size_bytes);
    m_mmio->write32(kCsfGlbDoorbell, 1u); // Ring CSG doorbell
    ++m_submit_count;
    return Error::ok();
}

void MaliDevice::wait_idle() noexcept {
    if (!m_initialized || !m_3d_ready || !m_mmio) return;
#if defined(KEEL_FREESTANDING)
    constexpr u32 kMaxSpins = 50000u;
#else
    constexpr u32 kMaxSpins = 8u;
#endif
    if (m_arch == MaliArch::BifrostG52) {
        const usize js0_stat = kJmJsBase + kJsStatus;
        const usize js1_stat = kJmJsBase + kJmJsStride + kJsStatus;
        for (u32 spin = 0u; spin < kMaxSpins; ++spin) {
            if (m_mmio->read32(js0_stat) == 0u && m_mmio->read32(js1_stat) == 0u) break;
            m_mmio->udelay(2u);
        }
    } else if (m_arch == MaliArch::ValhallG610) {
        for (u32 spin = 0u; spin < kMaxSpins; ++spin) {
            if ((m_mmio->read32(kCsfGlbStatus) & 1u) == 0u) break;
            m_mmio->udelay(2u);
        }
    }
}

} // namespace keel::bare
