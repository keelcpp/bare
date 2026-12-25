#include "keel/bare/dma.h"
#include "keel/bare/board.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

Result<DmaBuffer> DmaBuffer::alloc(PageBitmapAllocator& pool,
                                   usize page_count,
                                   usize align_pages,
                                   u64 max_phys_addr) noexcept {
#if defined(KEEL_FREESTANDING)
    if (page_count == 0u || !pool.is_initialized() || !mmu_is_active()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 board_limit = active_board_profile().dma_phys_limit;
    const u64 eff_limit = (max_phys_addr == 0u || max_phys_addr > board_limit) ? board_limit : max_phys_addr;
    const u64 phys = pool.alloc_pages(page_count, align_pages, eff_limit);
    if (phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    u8* virt = static_cast<u8*>(phys_to_virt(phys));
    const usize total_bytes = page_count * PageBitmapAllocator::kPageSize;
    mem_zero(virt, total_bytes);
    return DmaBuffer(&pool, phys, virt, page_count);
#else
    if (page_count == 0u || !pool.is_initialized()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 eff_limit = (max_phys_addr == 0u) ? Limits<u64>::kMax : max_phys_addr;
    const u64 phys = pool.alloc_pages(page_count, align_pages, eff_limit);
    if (phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    u8* virt = reinterpret_cast<u8*>(as<usize>(phys));
    const usize total_bytes = page_count * PageBitmapAllocator::kPageSize;
    mem_zero(virt, total_bytes);
    return DmaBuffer(&pool, phys, virt, page_count);
#endif
}

void DmaBuffer::reset() noexcept {
    if (m_pool && m_phys != 0u && m_pages > 0u) {
        keel::discard(m_pool->free_pages(m_phys, m_pages));
    }
    m_pool = nullptr;
    m_phys = 0u;
    m_virt = nullptr;
    m_pages = 0u;
}

} // namespace keel::bare
