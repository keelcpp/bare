#include "keel/bare/ramfb.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] u32 read_be32(const u8* p) noexcept {
    return (as<u32>(p[0]) << 24) |
           (as<u32>(p[1]) << 16) |
           (as<u32>(p[2]) << 8) |
           as<u32>(p[3]);
}

[[nodiscard]] u16 read_be16(const u8* p) noexcept {
    return as<u16>((as<u32>(p[0]) << 8) | as<u32>(p[1]));
}

void write_be32(u8* p, u32 v) noexcept {
    p[0] = as<u8>((v >> 24) & 0xFFu);
    p[1] = as<u8>((v >> 16) & 0xFFu);
    p[2] = as<u8>((v >> 8) & 0xFFu);
    p[3] = as<u8>(v & 0xFFu);
}

void write_be64(u8* p, u64 v) noexcept {
    write_be32(p + 0u, as<u32>(v >> 32));
    write_be32(p + 4u, as<u32>(v & 0xFFFFFFFFULL));
}

[[nodiscard]] constexpr u32 byte_swap32(u32 v) noexcept {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

} // namespace

RamfbConfigWire encode_ramfb_cfg_be(u64 phys_addr,
                                    u32 fourcc,
                                    u32 width,
                                    u32 height,
                                    u32 stride_bytes) noexcept {
    RamfbConfigWire wire{};
    write_be64(wire.bytes + 0u, phys_addr);
    write_be32(wire.bytes + 8u, fourcc);
    write_be32(wire.bytes + 12u, 0u); // flags
    write_be32(wire.bytes + 16u, width);
    write_be32(wire.bytes + 20u, height);
    write_be32(wire.bytes + 24u, stride_bytes);
    return wire;
}

Optional<u16> find_fw_cfg_file_selector(ByteRef dir_blob, StringRef target_name) noexcept {
    if (dir_blob.size() < 4u || !dir_blob.data() || target_name.empty()) {
        return kNullOpt;
    }
    const u32 count = read_be32(dir_blob.data());
    usize pos = 4u;
    constexpr usize kEntryBytes = 64u;
    for (u32 i = 0u; i < count; ++i) {
        if (pos > dir_blob.size() || dir_blob.size() - pos < kEntryBytes) {
            break;
        }
        const u8* entry = dir_blob.data() + pos;
        const u16 selector = read_be16(entry + 4u);
        usize name_len = 0u;
        while (name_len < 56u && entry[8u + name_len] != 0u) {
            ++name_len;
        }
        const StringRef entry_name(reinterpret_cast<const char*>(entry + 8u), name_len);
        if (entry_name == target_name) {
            return selector;
        }
        pos += kEntryBytes;
    }
    return kNullOpt;
}

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u32 kFwCfgDmaCtlError = 1u << 0;
constexpr u32 kFwCfgDmaCtlRead = 1u << 1;
constexpr u32 kFwCfgDmaCtlSelect = 1u << 3;
constexpr u32 kFwCfgDmaCtlWrite = 1u << 4;

// Executes a single QEMU fw_cfg DMA transaction using a scratch DMA buffer (2 pages = 8 KiB).
// Layout: [0..15] FWCfgDmaAccess (big-endian), [64..8191] payload buffer.
Error fw_cfg_dma_op(volatile u8* mmio_base,
                    const DmaBuffer& scratch,
                    u16 selector,
                    bool is_write,
                    u32 length) noexcept {
    if (scratch.size_bytes() < 64u || as<usize>(length) > scratch.size_bytes() - 64u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u8* desc = scratch.virt();
    const u64 desc_phys = scratch.phys();
    const u64 buf_phys = desc_phys + 64u;
    const u32 ctl = kFwCfgDmaCtlSelect | (as<u32>(selector) << 16) |
                    (is_write ? kFwCfgDmaCtlWrite : kFwCfgDmaCtlRead);

    write_be32(desc + 0u, ctl);
    write_be32(desc + 4u, length);
    write_be64(desc + 8u, buf_phys);
    dma_wmb();

    // QEMU MMIO fw_cfg DMA address register at +0x10 is big-endian 64-bit.
    // Writing the low 32 bits (+0x14) triggers the DMA transaction.
    auto* dma_hi = reinterpret_cast<volatile u32*>(mmio_base + 0x10u);
    auto* dma_lo = reinterpret_cast<volatile u32*>(mmio_base + 0x14u);
    *dma_hi = byte_swap32(as<u32>(desc_phys >> 32));
    dma_wmb();
    *dma_lo = byte_swap32(as<u32>(desc_phys & 0xFFFFFFFFULL));
    dma_mb();

    for (u64 spins = 0u; spins < 50000000ULL; ++spins) {
        dma_rmb();
        const u32 cur = read_be32(desc + 0u);
        if ((cur & ~kFwCfgDmaCtlError) == 0u) {
            if ((cur & kFwCfgDmaCtlError) != 0u) {
                return Error{ErrorCode::IoError, as<i32>(cur)};
            }
            return Error::ok();
        }
        cpu_relax();
    }
    return Error{ErrorCode::TimedOut, 0};
}

void clean_invalidate_cache_range(void* virt, usize len) noexcept {
#if defined(__aarch64__)
    const u64 start = as<u64>(reinterpret_cast<usize>(virt)) & ~u64{63u};
    const u64 end = as<u64>(reinterpret_cast<usize>(virt)) + as<u64>(len);
    for (u64 addr = start; addr < end; addr += 64u) {
        asm volatile("dc civac, %0" : : "r"(addr) : "memory");
    }
    asm volatile("dsb sy" ::: "memory");
#else
    keel::discard(virt);
    keel::discard(len);
#endif
}

} // namespace

Error ramfb_init_from_fw_cfg(PageBitmapAllocator& pages,
                             u64 fw_cfg_phys,
                             u32 width,
                             u32 height,
                             DmaBuffer& out_dma,
                             FramebufferInfo& out_fb) noexcept {
    if (fw_cfg_phys == 0u || width == 0u || height == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 total_bytes_u64 = as<u64>(width) * as<u64>(height) * 4u;
    if (total_bytes_u64 == 0u || total_bytes_u64 > 64ULL * 1024ULL * 1024ULL) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize fb_bytes = as<usize>(total_bytes_u64);
    const usize fb_pages = align_up_page(fb_bytes) / kPageSize;

    auto map_r = mmu_map_mmio(fw_cfg_phys, 0x20u);
    if (map_r.is_err()) {
        return map_r.error();
    }
    auto* mmio = static_cast<volatile u8*>(map_r.value());

    // Check FW_CFG_DMA_SIGNATURE ("QEMU CFG") at offset +0x10.
    const u8 expected_sig[8] = {0x51u, 0x45u, 0x4Du, 0x55u, 0x20u, 0x43u, 0x46u, 0x47u};
    for (usize i = 0u; i < 8u; ++i) {
        if (mmio[0x10u + i] != expected_sig[i]) {
            return Error{ErrorCode::NotFound, 0};
        }
    }

    auto scratch_r = DmaBuffer::alloc(pages, 2u);
    if (scratch_r.is_err()) {
        return scratch_r.error();
    }
    DmaBuffer scratch = keel::move(scratch_r.value());

    // Read file count first, then full directory (up to 126 entries in 2 scratch pages).
    const Error cnt_err = fw_cfg_dma_op(mmio, scratch, kFwCfgFileDirSelector, false, 4u);
    if (cnt_err.is_err()) {
        return cnt_err;
    }
    const u32 file_count = read_be32(scratch.virt() + 64u);
    if (file_count == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }
    constexpr u32 kMaxDirEntries = 126u; // 4 + 126 * 64 = 8068 <= 8128 bytes
    const u32 capped_count = (file_count > kMaxDirEntries) ? kMaxDirEntries : file_count;
    const u32 dir_bytes = 4u + capped_count * 64u;
    const Error dir_err = fw_cfg_dma_op(mmio, scratch, kFwCfgFileDirSelector, false, dir_bytes);
    if (dir_err.is_err()) {
        return dir_err;
    }

    const Optional<u16> sel =
        find_fw_cfg_file_selector(ByteRef(scratch.virt() + 64u, as<usize>(dir_bytes)), "etc/ramfb");
    if (!sel.has_value()) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto fb_dma_r = DmaBuffer::alloc(pages, fb_pages, 1u);
    if (fb_dma_r.is_err()) {
        return fb_dma_r.error();
    }
    DmaBuffer fb_dma = keel::move(fb_dma_r.value());

    // Flush zeroed WB HHDM cache lines before any Write-Combining alias writes pixels.
    clean_invalidate_cache_range(fb_dma.virt(), fb_dma.size_bytes());

    const u32 pitch = width * 4u;
    const RamfbConfigWire wire = encode_ramfb_cfg_be(fb_dma.phys(), kRamfbFourccXrgb8888, width, height, pitch);
    mem_copy(scratch.virt() + 64u, wire.bytes, sizeof(wire.bytes));
    const Error cfg_err = fw_cfg_dma_op(mmio, scratch, *sel, true, as<u32>(sizeof(wire.bytes)));
    if (cfg_err.is_err()) {
        return cfg_err;
    }

    out_dma = keel::move(fb_dma);
    out_fb = FramebufferInfo{
        out_dma.phys(),
        width,
        height,
        pitch,
        PixelFormat::Bgra8888,
    };
    return Error::ok();
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
