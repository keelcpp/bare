#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/string.h"

namespace keel::bare {

// DRM fourcc 'XR24' = little-endian [B, G, R, X] -> PixelFormat::Bgra8888.
inline constexpr u32 kRamfbFourccXrgb8888 = 0x34325258u;
inline constexpr u16 kFwCfgFileDirSelector = 0x0019u;

struct RamfbConfigWire {
    u8 bytes[28]{};
};

// Encodes QEMU's big-endian packed 28-byte RAMFBCfg structure.
[[nodiscard]] RamfbConfigWire encode_ramfb_cfg_be(u64 phys_addr,
                                                  u32 fourcc,
                                                  u32 width,
                                                  u32 height,
                                                  u32 stride_bytes) noexcept;

// Parses a QEMU fw_cfg file directory blob (`u32 count_be` + 64-byte FWCfgFile records)
// and returns the selector for `target_name` if present.
[[nodiscard]] Optional<u16> find_fw_cfg_file_selector(ByteRef dir_blob, StringRef target_name) noexcept;

#if defined(KEEL_FREESTANDING)
// Discovers "etc/ramfb" via QEMU MMIO fw_cfg DMA, allocates backing physical pages,
// flushes initial WB cache lines, and programs the ramfb display controller.
[[nodiscard]] Error ramfb_init_from_fw_cfg(PageBitmapAllocator& pages,
                                           u64 fw_cfg_phys,
                                           u32 width,
                                           u32 height,
                                           DmaBuffer& out_dma,
                                           FramebufferInfo& out_fb) noexcept;
#endif

} // namespace keel::bare
