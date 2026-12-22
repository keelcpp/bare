#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "test_bare_common.h"

extern "C" keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                                      const keel::bare::FramebufferInfo* fb) noexcept {
    return keel::bare::tests::run_all(phys_pages, fb);
}
