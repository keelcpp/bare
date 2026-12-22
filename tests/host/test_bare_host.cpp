#include "keel/memory_diag.h"
#include "keel/bare/page_alloc.h"
#include "test_bare_common.h"

int main() {
    keel::LeakCheckScope leak_check("test_bare_host");

    constexpr keel::usize kPoolPages = 512u;
    constexpr keel::usize kBitmapWords = keel::bare::PageBitmapAllocator::required_bitmap_words(kPoolPages);

    keel::Array<keel::u8> backing;
    backing.resize(kPoolPages * keel::bare::PageBitmapAllocator::kPageSize, keel::u8{0});
    keel::StaticArray<keel::u64, kBitmapWords> bitmap{};

    const keel::u64 raw_addr = keel::as<keel::u64>(reinterpret_cast<keel::usize>(backing.data()));
    const keel::u64 aligned_addr = keel::bare::align_up_page_u64(raw_addr);
    const keel::usize usable_pages = (aligned_addr == raw_addr) ? kPoolPages : (kPoolPages - 1u);

    keel::bare::PageBitmapAllocator pages;
    const keel::Error init_err = pages.init(aligned_addr, usable_pages, bitmap.as_mut_ref());
    if (init_err.is_err()) {
        keel::println("[FAIL] host PageBitmapAllocator::init");
        return 1;
    }

    return keel::bare::tests::run_all(pages, nullptr);
}
