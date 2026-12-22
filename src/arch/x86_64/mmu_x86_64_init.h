#pragma once

#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"

namespace keel::bare {

struct X86EfiMemMapView {
    const u8* base = nullptr;
    usize entry_count = 0u;
    usize desc_stride = 0u;
};

struct X86PeImageRange {
    u64 image_base = 0u;
    u64 image_size = 0u;
};

[[nodiscard]] Error x86_64_init_mmu(PageBitmapAllocator& pages,
                                    const X86EfiMemMapView& mem_map,
                                    const X86PeImageRange& kernel_pe,
                                    const FramebufferInfo* fb) noexcept;

[[nodiscard]] Error x86_64_ensure_mmio_uc(u64 phys_addr, usize byte_len) noexcept;
void x86_64_set_ap_trampoline_phys(u64 phys_addr) noexcept;
[[nodiscard]] u64 x86_64_ap_trampoline_phys() noexcept;

} // namespace keel::bare
