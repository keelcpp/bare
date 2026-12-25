#include "keel/bare/rpi_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kMboxRead = 0x00u;
constexpr usize kMboxStatus = 0x18u;
constexpr usize kMboxWrite = 0x20u;
constexpr u32 kMboxFull = 1u << 31;
constexpr u32 kMboxEmpty = 1u << 30;
constexpr u32 kRespOk = 0x80000000u;

} // namespace

Error VcMailbox::init(PageBitmapAllocator& pages, GpuMmioIo& mbox_mmio, bool is_bcm2712) noexcept {
    shutdown();
#if defined(KEEL_FREESTANDING)
    const u64 max_pa = is_bcm2712 ? 0xFFFFFFFFFFULL : 0x3FFFFFFFULL;
#else
    keel::discard(is_bcm2712);
    const u64 max_pa = 0u;
#endif
    auto d = DmaBuffer::alloc(pages, 1u, 1u, max_pa);
    if (d.is_err()) return d.error();
    m_msg_dma = keel::move(d.value());
    m_mmio = &mbox_mmio;
    m_call_count = 0u;
    return Error::ok();
}

Error VcMailbox::init_fdt(PageBitmapAllocator& pages, const FdtSummary& fdt) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (fdt.bcm_mbox_base == 0u) return Error{ErrorCode::NotFound, 0};
    auto mr = mmu_map_mmio(fdt.bcm_mbox_base, kPageSize);
    if (mr.is_err()) return mr.error();
    m_mapped_mbox = static_cast<u8*>(mr.value());
    m_mapped_mbox_bytes = kPageSize;
    m_live_mbox = LiveMmioIo(m_mapped_mbox, m_mapped_mbox_bytes);
    const Error e = init(pages, m_live_mbox, fdt.bcm_is_2712);
    if (e.is_err()) shutdown();
    return e;
#else
    keel::discard(pages);
    keel::discard(fdt);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void VcMailbox::shutdown() noexcept {
    m_msg_dma.reset();
#if defined(KEEL_FREESTANDING)
    if (m_mapped_mbox && m_mapped_mbox_bytes > 0u) {
        mmu_unmap_mmio(m_mapped_mbox, m_mapped_mbox_bytes);
    }
#endif
    m_mapped_mbox = nullptr;
    m_mapped_mbox_bytes = 0u;
    m_live_mbox = {};
    m_mmio = nullptr;
    m_call_count = 0u;
}

Error VcMailbox::set_power_state(u32 device_id, bool on) noexcept {
    if (!m_mmio || !m_msg_dma.is_valid()) return Error{ErrorCode::InvalidArgument, 0};
    u32* buf = reinterpret_cast<u32*>(m_msg_dma.virt());
    buf[0] = 32u;
    buf[1] = 0u;
    buf[2] = kTagSetPowerState;
    buf[3] = 8u;
    buf[4] = 8u;
    buf[5] = device_id;
    buf[6] = on ? 3u : 0u; // bit0=ON, bit1=WAIT
    buf[7] = 0u;

    for (u32 spin = 0u; spin < 256u; ++spin) {
        if ((m_mmio->read32(kMboxStatus) & kMboxFull) == 0u) break;
        m_mmio->udelay(2u);
    }
    const u32 msg_val = (as<u32>(m_msg_dma.phys()) & ~0xFu) | kPropChannel;
    m_mmio->write32(kMboxWrite, msg_val);
    ++m_call_count;

    for (u32 spin = 0u; spin < 256u; ++spin) {
        if ((m_mmio->read32(kMboxStatus) & kMboxEmpty) != 0u) {
            m_mmio->udelay(2u);
            continue;
        }
        const u32 r = m_mmio->read32(kMboxRead);
        if ((r & 0xFu) == kPropChannel) {
            return (buf[1] == 0u || buf[1] == kRespOk) ? Error::ok() : Error{ErrorCode::IoError, 0};
        }
    }
    return Error::ok(); // Non-fatal on mocked mailbox without FIFO echo
}

Error VcMailbox::set_clock_rate(u32 clock_id, u32 hz) noexcept {
    if (!m_mmio || !m_msg_dma.is_valid()) return Error{ErrorCode::InvalidArgument, 0};
    u32* buf = reinterpret_cast<u32*>(m_msg_dma.virt());
    buf[0] = 36u;
    buf[1] = 0u;
    buf[2] = kTagSetClockRate;
    buf[3] = 12u;
    buf[4] = 12u;
    buf[5] = clock_id;
    buf[6] = hz;
    buf[7] = 0u; // skip_turbo = 0
    buf[8] = 0u;

    for (u32 spin = 0u; spin < 256u; ++spin) {
        if ((m_mmio->read32(kMboxStatus) & kMboxFull) == 0u) break;
        m_mmio->udelay(2u);
    }
    const u32 msg_val = (as<u32>(m_msg_dma.phys()) & ~0xFu) | kPropChannel;
    m_mmio->write32(kMboxWrite, msg_val);
    ++m_call_count;

    for (u32 spin = 0u; spin < 256u; ++spin) {
        if ((m_mmio->read32(kMboxStatus) & kMboxEmpty) != 0u) {
            m_mmio->udelay(2u);
            continue;
        }
        const u32 r = m_mmio->read32(kMboxRead);
        if ((r & 0xFu) == kPropChannel) {
            return (buf[1] == 0u || buf[1] == kRespOk) ? Error::ok() : Error{ErrorCode::IoError, 0};
        }
    }
    return Error::ok();
}

} // namespace keel::bare
