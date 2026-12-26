#include "keel/bare/virtio_gpu.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/format.h"
#include "keel/memory.h"
#include "keel/time.h"

namespace keel::bare {

u32 VirtioGpuDevice::virgl_glsl_level() const noexcept {
    // In VirGL caps v1/v2, bytes [0..3] = max_version, [4..43] = prim_bitmask/formats,
    // we guard bounds safely and return 0 when no capset bytes are present.
    if (m_virgl_caps.size() < 4u) {
        return 0u;
    }
    u32 max_ver = 0u;
    mem_copy(&max_ver, m_virgl_caps.data(), sizeof(max_ver));
    return max_ver;
}

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u32 kVirtioMagic = 0x74726976u; // "virt"
constexpr u16 kCtrlQueueSize = 32u;
constexpr u16 kCursorQueueSize = 16u;

constexpr u16 kDescFlagNext = 1u;
constexpr u16 kDescFlagWrite = 2u;

constexpr u8 kStatusAcknowledge = 1u;
constexpr u8 kStatusDriver = 2u;
constexpr u8 kStatusDriverOk = 4u;
constexpr u8 kStatusFeaturesOk = 8u;

// controlq DMA layout:
//   Page 0: VirtqDesc[32] (512B) + VirtqAvail (70B)
//   Page 1: VirtqUsed (262B)
//   Page 2: req staging (4096B)
//   Page 3: resp staging (4096B)
constexpr usize kCtrlDmaPages = 4u;
constexpr usize kCtrlAvailOffset = 16u * kCtrlQueueSize;
constexpr usize kCtrlUsedOffset = kPageSize;
constexpr usize kCtrlReqOffset = 2u * kPageSize;
constexpr usize kCtrlRespOffset = 3u * kPageSize;
constexpr usize kCtrlReqCap = kPageSize;
constexpr usize kCtrlRespCap = kPageSize;

// cursorq DMA layout:
//   Page 0: VirtqDesc[16] (256B) + VirtqAvail (38B)
//   Page 1: VirtqUsed (134B)
//   Page 2: VirtioGpuUpdateCursor cmd staging (56B)
constexpr usize kCursorDmaPages = 3u;
constexpr usize kCursorAvailOffset = 16u * kCursorQueueSize;
constexpr usize kCursorUsedOffset = kPageSize;
constexpr usize kCursorCmdOffset = 2u * kPageSize;

// 64x64 BGRA8888 cursor image = 16 KiB = 4 pages
constexpr usize kCursorImgBytes = as<usize>(kVirtioGpuCursorSize) * as<usize>(kVirtioGpuCursorSize) * 4u;
constexpr usize kCursorImgPages = kCursorImgBytes / kPageSize;

// Dedicated 3D submit/extra payload DMA buffer (2 MiB = 512 pages)
constexpr usize kSubmitDmaPages = 512u;
constexpr usize kSubmitDmaBytes = kSubmitDmaPages * kPageSize;

struct VirtqDesc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
};

struct VirtqCtrlAvail {
    u16 flags;
    u16 idx;
    u16 ring[kCtrlQueueSize];
    u16 used_event;
};

struct VirtqCursorAvail {
    u16 flags;
    u16 idx;
    u16 ring[kCursorQueueSize];
    u16 used_event;
};

struct VirtqUsedElem {
    u32 id;
    u32 len;
};

struct VirtqCtrlUsed {
    u16 flags;
    u16 idx;
    VirtqUsedElem ring[kCtrlQueueSize];
    u16 avail_event;
};

struct VirtqCursorUsed {
    u16 flags;
    u16 idx;
    VirtqUsedElem ring[kCursorQueueSize];
    u16 avail_event;
};

static_assert(kCtrlAvailOffset + sizeof(VirtqCtrlAvail) <= kPageSize, "controlq desc+avail must fit in page 0");
static_assert(sizeof(VirtqCtrlUsed) <= kPageSize, "controlq used must fit in page 1");
static_assert(kCursorAvailOffset + sizeof(VirtqCursorAvail) <= kPageSize, "cursorq desc+avail must fit in page 0");
static_assert(sizeof(VirtqCursorUsed) <= kPageSize, "cursorq used must fit in page 1");
static_assert(kCursorImgPages == 4u, "64x64 BGRA cursor image must be 4 pages");

[[nodiscard]] inline u32 mmio_read32(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u32*>(base + off);
}

inline void mmio_write32(u8* base, usize off, u32 val) noexcept {
    *reinterpret_cast<volatile u32*>(base + off) = val;
}

[[nodiscard]] inline u16 mmio_read16(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u16*>(base + off);
}

inline void mmio_write16(u8* base, usize off, u16 val) noexcept {
    *reinterpret_cast<volatile u16*>(base + off) = val;
}

[[nodiscard]] inline u8 mmio_read8(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u8*>(base + off);
}

inline void mmio_write8(u8* base, usize off, u8 val) noexcept {
    *reinterpret_cast<volatile u8*>(base + off) = val;
}

} // namespace

VirtioGpuDevice::~VirtioGpuDevice() noexcept {
    shutdown();
}

void VirtioGpuDevice::unmap_mmio_locked() noexcept {
    if (m_mmio_base && m_mmio_len > 0u) {
        mmu_unmap_mmio(m_mmio_base, m_mmio_len);
    }
    if (m_pci_common && m_pci_common_len > 0u) {
        mmu_unmap_mmio(m_pci_common, m_pci_common_len);
    }
    if (m_pci_notify && m_pci_notify_len > 0u) {
        mmu_unmap_mmio(m_pci_notify, m_pci_notify_len);
    }
    if (m_pci_isr && m_pci_isr_len > 0u) {
        mmu_unmap_mmio(m_pci_isr, m_pci_isr_len);
    }
    if (m_pci_device && m_pci_device_len > 0u) {
        mmu_unmap_mmio(m_pci_device, m_pci_device_len);
    }
    m_mmio_base = nullptr;
    m_mmio_len = 0u;
    m_pci_common = nullptr;
    m_pci_common_len = 0u;
    m_pci_notify = nullptr;
    m_pci_notify_len = 0u;
    m_pci_isr = nullptr;
    m_pci_isr_len = 0u;
    m_pci_device = nullptr;
    m_pci_device_len = 0u;
}

void VirtioGpuDevice::shutdown() noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    LockGuard<Mutex> cur_lk(m_cursor_mu);

    if (m_initialized && m_transport != Transport::None && m_ctrl_dma.is_valid()) {
        VirtioGpuSetScanout detach{};
        detach.hdr.type = kVirtioGpuCmdSetScanout;
        detach.r = VirtioGpuRect{0u, 0u, 0u, 0u};
        detach.scanout_id = 0u;
        detach.resource_id = 0u;
        VirtioGpuCtrlHdr resp{};
        keel::discard(ctrl_cmd_locked(&detach, sizeof(detach), nullptr, 0u, &resp, sizeof(resp), false));
    }

    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        if (m_mmio_base) {
            mmio_write32(m_mmio_base, 0x070u, 0u);
        }
    } else if (m_transport == Transport::PciModern) {
        if (m_pci_common) {
            mmio_write8(m_pci_common, 0x14u, 0u);
        }
    }

    m_cursor_move_pending.store(false, MemoryOrder::Release);
    m_cursor_img_uploaded.store(false, MemoryOrder::Release);
    m_initialized = false;
    m_has_virgl = false;
    m_has_edid = false;
    m_has_hw_cursor = false;
    m_ctrl_wedged = false;
    m_cursor_wedged = false;
    m_cached_edid_valid = false;
    m_cached_edid = {};
    m_pages = nullptr;
    m_dpi_hint = 0u;
    m_scanout_is_3d = false;
    m_scanout_3d_ctx_id = 0u;
    m_scanout_format = kVirtioGpuFormatB8G8R8X8Unorm;
    m_capset_id = 0u;
    m_capset_version = 0u;
    m_virgl_caps.clear();

    m_submit_dma.reset();
    m_scanout_dma.reset();
    m_scanout_ref = {};
    m_fb_info = {};
    m_cursor_img_dma.reset();
    m_cursor_dma.reset();
    m_ctrl_dma.reset();
    unmap_mmio_locked();

    m_width = 0u;
    m_height = 0u;
    m_ctrl_avail_idx = 0u;
    m_ctrl_last_used = 0u;
    m_cursor_avail_idx = 0u;
    m_cursor_last_used = 0u;
    m_next_fence_id = 1u;
    m_ctrl_cmd_count.store(0u, MemoryOrder::Relaxed);
    m_transport = Transport::None;
}

void VirtioGpuDevice::notify_ctrl_locked() noexcept {
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        mmio_write32(m_mmio_base, 0x050u, 0u);
    } else if (m_transport == Transport::PciModern) {
        const usize off = as<usize>(m_ctrl_notify_off) * as<usize>(m_pci_notify_mult);
        mmio_write16(m_pci_notify, off, 0u);
    }
}

void VirtioGpuDevice::notify_cursor_locked() noexcept {
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        mmio_write32(m_mmio_base, 0x050u, 1u);
    } else if (m_transport == Transport::PciModern) {
        const usize off = as<usize>(m_cursor_notify_off) * as<usize>(m_pci_notify_mult);
        mmio_write16(m_pci_notify, off, 1u);
    }
}

Error VirtioGpuDevice::ctrl_cmd_locked(const void* req,
                                       usize req_len,
                                       const void* extra,
                                       usize extra_len,
                                       void* resp,
                                       usize resp_len,
                                       bool with_fence,
                                       u32* out_resp_type) noexcept {
    if (m_transport == Transport::None || !req || req_len < sizeof(VirtioGpuCtrlHdr) || req_len > kCtrlReqCap) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (m_ctrl_wedged) {
        return Error{ErrorCode::TimedOut, 0};
    }
    if (!resp || resp_len < sizeof(VirtioGpuCtrlHdr) || resp_len > kCtrlRespCap) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (extra_len > 0u && (!extra || !m_submit_dma.is_valid() || extra_len > m_submit_dma.size_bytes())) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    u8* base = m_ctrl_dma.virt();
    const u64 dma_pa = m_ctrl_dma.phys();
    auto* desc = reinterpret_cast<VirtqDesc*>(base);
    auto* avail = reinterpret_cast<VirtqCtrlAvail*>(base + kCtrlAvailOffset);
    auto* used = reinterpret_cast<volatile VirtqCtrlUsed*>(base + kCtrlUsedOffset);

    if (used->idx != m_ctrl_last_used || m_ctrl_avail_idx != m_ctrl_last_used) {
        m_ctrl_wedged = true;
        return Error{ErrorCode::TimedOut, 0};
    }

    u8* req_dst = base + kCtrlReqOffset;
    u8* resp_dst = base + kCtrlRespOffset;
    mem_copy(req_dst, req, req_len);
    if (with_fence) {
        auto* hdr = reinterpret_cast<VirtioGpuCtrlHdr*>(req_dst);
        hdr->flags |= kVirtioGpuFlagFence;
        hdr->fence_id = m_next_fence_id++;
    }
    mem_zero(resp_dst, resp_len);

    if (extra_len > 0u) {
        mem_copy(m_submit_dma.virt(), extra, extra_len);
        desc[0].addr = dma_pa + as<u64>(kCtrlReqOffset);
        desc[0].len = as<u32>(req_len);
        desc[0].flags = kDescFlagNext;
        desc[0].next = 1u;

        desc[1].addr = m_submit_dma.phys();
        desc[1].len = as<u32>(extra_len);
        desc[1].flags = kDescFlagNext;
        desc[1].next = 2u;

        desc[2].addr = dma_pa + as<u64>(kCtrlRespOffset);
        desc[2].len = as<u32>(resp_len);
        desc[2].flags = kDescFlagWrite;
        desc[2].next = 0u;
    } else {
        desc[0].addr = dma_pa + as<u64>(kCtrlReqOffset);
        desc[0].len = as<u32>(req_len);
        desc[0].flags = kDescFlagNext;
        desc[0].next = 1u;

        desc[1].addr = dma_pa + as<u64>(kCtrlRespOffset);
        desc[1].len = as<u32>(resp_len);
        desc[1].flags = kDescFlagWrite;
        desc[1].next = 0u;
    }

    dma_wmb();
    avail->ring[m_ctrl_avail_idx % kCtrlQueueSize] = 0u;
    ++m_ctrl_avail_idx;
    dma_wmb();
    avail->idx = m_ctrl_avail_idx;
    dma_mb();
    notify_ctrl_locked();
    m_ctrl_cmd_count.fetch_add(1u, MemoryOrder::Relaxed);

    const u64 start_ns = monotonic_ns();
    constexpr u64 kCtrlTimeoutNs = 5000000000ULL;
    constexpr u64 kFallbackCtrlSpins = 2000000000ULL;
    u64 spin = 0u;
    while (used->idx == m_ctrl_last_used) {
        cpu_relax();
        ++spin;
        if ((spin & 0x3FFULL) == 0u) {
            const u64 now_ns = monotonic_ns();
            if (now_ns > start_ns) {
                if (now_ns - start_ns >= kCtrlTimeoutNs) {
                    m_ctrl_wedged = true;
                    return Error{ErrorCode::TimedOut, 0};
                }
            } else if (spin >= kFallbackCtrlSpins) {
                m_ctrl_wedged = true;
                return Error{ErrorCode::TimedOut, 0};
            }
        }
    }
    dma_rmb();
    m_ctrl_last_used = used->idx;

    mem_copy(resp, resp_dst, resp_len);
    const auto* rhdr = reinterpret_cast<const VirtioGpuCtrlHdr*>(resp);
    if (out_resp_type) {
        *out_resp_type = rhdr->type;
    }
    if (rhdr->type < 0x1100u || rhdr->type >= 0x1200u) {
        return Error{ErrorCode::IoError, 0};
    }
    return Error::ok();
}

void VirtioGpuDevice::post_cursor_cmd_locked(const VirtioGpuUpdateCursor& cmd) noexcept {
    if (m_transport == Transport::None || !m_cursor_dma.is_valid() || m_cursor_wedged) return;
    u8* base = m_cursor_dma.virt();
    const u64 dma_pa = m_cursor_dma.phys();
    auto* desc = reinterpret_cast<VirtqDesc*>(base);
    auto* avail = reinterpret_cast<VirtqCursorAvail*>(base + kCursorAvailOffset);
    auto* used = reinterpret_cast<volatile VirtqCursorUsed*>(base + kCursorUsedOffset);

    if (used->idx != m_cursor_last_used || m_cursor_avail_idx != m_cursor_last_used) {
        m_cursor_wedged = true;
        return;
    }

    mem_copy(base + kCursorCmdOffset, &cmd, sizeof(cmd));

    // Per VirtIO-GPU spec §5.7.4.2, cursorq commands have NO response descriptor.
    desc[0].addr = dma_pa + as<u64>(kCursorCmdOffset);
    desc[0].len = as<u32>(sizeof(cmd));
    desc[0].flags = 0u;
    desc[0].next = 0u;

    dma_wmb();
    avail->ring[m_cursor_avail_idx % kCursorQueueSize] = 0u;
    ++m_cursor_avail_idx;
    dma_wmb();
    avail->idx = m_cursor_avail_idx;
    dma_mb();
    notify_cursor_locked();

    const u64 start_ns = monotonic_ns();
    constexpr u64 kCursorTimeoutNs = 1000000000ULL;
    constexpr u64 kFallbackCursorSpins = 500000000ULL;
    u64 spin = 0u;
    while (used->idx == m_cursor_last_used) {
        cpu_relax();
        ++spin;
        if ((spin & 0x3FFULL) == 0u) {
            const u64 now_ns = monotonic_ns();
            if (now_ns > start_ns) {
                if (now_ns - start_ns >= kCursorTimeoutNs) {
                    m_cursor_wedged = true;
                    return;
                }
            } else if (spin >= kFallbackCursorSpins) {
                m_cursor_wedged = true;
                return;
            }
        }
    }
    dma_rmb();
    m_cursor_last_used = used->idx;
}

bool VirtioGpuDevice::query_edid_locked(EdidInfo& out_edid) noexcept {
    out_edid = EdidInfo{};
    if (!m_has_edid) {
        return false;
    }
    VirtioGpuCmdGetEdid req{};
    req.hdr.type = kVirtioGpuCmdGetEdid;
    req.scanout = 0u;
    VirtioGpuRespEdid resp{};
    u32 rt = 0u;
    if (ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false, &rt).is_err()) {
        return false;
    }
    if (rt != kVirtioGpuRespOkEdid || resp.size < 128u) {
        return false;
    }
    const usize avail = (as<usize>(resp.size) <= sizeof(resp.edid)) ? as<usize>(resp.size) : sizeof(resp.edid);
    auto pr = parse_edid(ByteRef(resp.edid, avail));
    if (pr.is_err()) {
        return false;
    }
    out_edid = pr.value();
    return true;
}

void VirtioGpuDevice::clear_display_event_locked() noexcept {
    if (m_transport == Transport::PciModern) {
        if (m_pci_device && m_pci_device_len >= 8u) {
            mmio_write32(m_pci_device, 4u, kVirtioGpuEventDisplay);
        }
    } else if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        if (m_mmio_base && m_mmio_len >= 0x108u) {
            mmio_write32(m_mmio_base, 0x104u, kVirtioGpuEventDisplay);
        }
    }
}

bool VirtioGpuDevice::has_display_event() const noexcept {
    if (!m_initialized) return false;
    if (m_transport == Transport::PciModern) {
        return (m_pci_device && m_pci_device_len >= 8u)
                   ? ((mmio_read32(m_pci_device, 0u) & kVirtioGpuEventDisplay) != 0u)
                   : false;
    }
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        return (m_mmio_base && m_mmio_len >= 0x108u)
                   ? ((mmio_read32(m_mmio_base, 0x100u) & kVirtioGpuEventDisplay) != 0u)
                   : false;
    }
    return false;
}

Error VirtioGpuDevice::setup_display_and_caps_locked(PageBitmapAllocator& pages,
                                                     u32 pref_width,
                                                     u32 pref_height,
                                                     bool force_pref_size,
                                                     u32 pref_dpi) noexcept {
    // 1. Allocate 3D/payload staging DMA buffer (2 MiB).
    auto sub_r = DmaBuffer::alloc(pages, kSubmitDmaPages, 1u);
    if (sub_r.is_err()) return sub_r.error();
    m_submit_dma = keel::move(sub_r.value());

    // 2. Query display info.
    VirtioGpuCtrlHdr disp_req{};
    disp_req.type = kVirtioGpuCmdGetDisplayInfo;
    VirtioGpuRespDisplayInfo disp_resp{};
    u32 resp_type = 0u;
    const Error disp_err = ctrl_cmd_locked(&disp_req, sizeof(disp_req), nullptr, 0u,
                                           &disp_resp, sizeof(disp_resp), false, &resp_type);
    u32 w = (pref_width >= 320u && pref_width <= 4096u) ? pref_width : 1280u;
    u32 h = (pref_height >= 240u && pref_height <= 4096u) ? pref_height : 800u;
    if (!force_pref_size && disp_err.is_ok() && resp_type == kVirtioGpuRespOkDisplayInfo) {
        const auto& p0 = disp_resp.pmodes[0];
        if (p0.enabled != 0u && p0.r.width >= w && p0.r.height >= h &&
            p0.r.width <= 4096u && p0.r.height <= 4096u) {
            w = p0.r.width;
            h = p0.r.height;
        }
    }

    EdidInfo edid{};
    const bool edid_ok = query_edid_locked(edid);
    if (!force_pref_size && edid_ok &&
        edid.preferred_width >= w && edid.preferred_height >= h &&
        edid.preferred_width <= 4096u && edid.preferred_height <= 4096u) {
        w = edid.preferred_width;
        h = edid.preferred_height;
    }

    // 3. Probe VirGL capsets first if VIRTIO_GPU_F_VIRGL was negotiated, so
    //    diagnostics and capability queries succeed regardless of scanout mode.
    if (m_has_virgl) {
        u32 best_id = 0u;
        u32 best_ver = 0u;
        u32 best_size = 0u;
        for (u32 idx = 0u; idx < 4u; ++idx) {
            VirtioGpuGetCapsetInfo ci{};
            ci.hdr.type = kVirtioGpuCmdGetCapsetInfo;
            ci.capset_index = idx;
            VirtioGpuRespCapsetInfo cinfo{};
            u32 rt = 0u;
            if (ctrl_cmd_locked(&ci, sizeof(ci), nullptr, 0u, &cinfo, sizeof(cinfo), false, &rt).is_err()) {
                break;
            }
            if (rt != kVirtioGpuRespOkCapsetInfo || cinfo.capset_max_size == 0u) {
                continue;
            }
            if (cinfo.capset_id == kVirtioGpuCapsetVirgl2) {
                best_id = cinfo.capset_id;
                best_ver = cinfo.capset_max_version;
                best_size = cinfo.capset_max_size;
                break;
            }
            if (cinfo.capset_id == kVirtioGpuCapsetVirgl && best_id == 0u) {
                best_id = cinfo.capset_id;
                best_ver = cinfo.capset_max_version;
                best_size = cinfo.capset_max_size;
            }
        }
        if (best_id != 0u && best_size > 0u) {
            const usize max_resp = kCtrlRespCap - sizeof(VirtioGpuCtrlHdr);
            const usize want_bytes = (as<usize>(best_size) > max_resp) ? max_resp : as<usize>(best_size);
            Array<u8> resp_buf;
            resp_buf.resize(sizeof(VirtioGpuCtrlHdr) + want_bytes, 0u);
            VirtioGpuGetCapset gc{};
            gc.hdr.type = kVirtioGpuCmdGetCapset;
            gc.capset_id = best_id;
            gc.capset_version = best_ver;
            u32 rt = 0u;
            if (ctrl_cmd_locked(&gc, sizeof(gc), nullptr, 0u,
                                resp_buf.data(), resp_buf.size(), false, &rt).is_ok() &&
                rt == kVirtioGpuRespOkCapset) {
                m_capset_id = best_id;
                m_capset_version = best_ver;
                m_virgl_caps.clear();
                m_virgl_caps.append(ByteRef(resp_buf.data() + sizeof(VirtioGpuCtrlHdr), want_bytes));
            }
        }
    }

    // 4. Allocate scanout DMA backing (B8G8R8X8_UNORM, 4 bytes/px).
    const usize scanout_bytes = as<usize>(w) * as<usize>(h) * 4u;
    const usize scanout_pages = (scanout_bytes + kPageSize - 1u) / kPageSize;
    auto so_r = DmaBuffer::alloc(pages, scanout_pages, 1u);
    if (so_r.is_err()) return so_r.error();
    m_scanout_dma = keel::move(so_r.value());
    mem_zero(m_scanout_dma.virt(), m_scanout_dma.size_bytes());

    // 5. Create scanout resource (id = 1) + attach backing + set scanout 0.
    //    On virtio-gpu-gl-pci (VirGL), create directly via RESOURCE_CREATE_3D
    //    (PIPE_TEXTURE_2D | RENDER_TARGET | SAMPLER_VIEW | SCANOUT) to avoid noisy
    //    0x1203 rejections on 2D scanout resources; fall back to 2D if needed.
    auto try_setup_scanout_2d = [&](u32 fmt, u32* out_rt) -> Error {
        VirtioGpuResourceCreate2d c2d{};
        c2d.hdr.type = kVirtioGpuCmdResourceCreate2d;
        c2d.resource_id = m_scanout_res_id;
        c2d.format = fmt;
        c2d.width = w;
        c2d.height = h;
        VirtioGpuCtrlHdr ok_resp{};
        u32 rt = 0u;
        Error e = ctrl_cmd_locked(&c2d, sizeof(c2d), nullptr, 0u, &ok_resp, sizeof(ok_resp), false, &rt);
        if (e.is_err()) {
            if (out_rt) *out_rt = rt;
            return e;
        }
        VirtioGpuResourceAttachBacking ab{};
        ab.hdr.type = kVirtioGpuCmdResourceAttachBacking;
        ab.resource_id = m_scanout_res_id;
        ab.nr_entries = 1u;
        VirtioGpuMemEntry entry{};
        entry.addr = m_scanout_dma.phys();
        entry.length = as<u32>(scanout_bytes);
        rt = 0u;
        e = ctrl_cmd_locked(&ab, sizeof(ab), &entry, sizeof(entry), &ok_resp, sizeof(ok_resp), false, &rt);
        if (e.is_err()) {
            if (out_rt) *out_rt = rt;
            return e;
        }
        VirtioGpuSetScanout ss{};
        ss.hdr.type = kVirtioGpuCmdSetScanout;
        ss.r = VirtioGpuRect{0u, 0u, w, h};
        ss.scanout_id = 0u;
        ss.resource_id = m_scanout_res_id;
        rt = 0u;
        e = ctrl_cmd_locked(&ss, sizeof(ss), nullptr, 0u, &ok_resp, sizeof(ok_resp), false, &rt);
        if (out_rt) *out_rt = rt;
        if (e.is_ok()) {
            m_scanout_format = fmt;
            m_scanout_is_3d = false;
        } else {
            VirtioGpuResourceUnref unref{};
            unref.hdr.type = kVirtioGpuCmdResourceUnref;
            unref.resource_id = m_scanout_res_id;
            keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        }
        return e;
    };

    auto try_setup_scanout_3d = [&](u32* out_rt) -> Error {
        // PIPE_TEXTURE_2D = 2; VIRGL_BIND_RENDER_TARGET (1<<1) | SAMPLER_VIEW (1<<3) | SCANOUT (1<<18).
        constexpr u32 kPipeTexture2d = 2u;
        constexpr u32 kVirglBindScanout = (1u << 1) | (1u << 3) | (1u << 18);
        const u32 try_fmts[2] = {kVirtioGpuFormatB8G8R8X8Unorm, kVirtioGpuFormatB8G8R8A8Unorm};
        VirtioGpuCtrlHdr ok_resp{};
        Error last_err{ErrorCode::IoError, 0};
        for (u32 fmt : try_fmts) {
            VirtioGpuResourceCreate3d c3d{};
            c3d.hdr.type = kVirtioGpuCmdResourceCreate3d;
            c3d.resource_id = m_scanout_res_id;
            c3d.target = kPipeTexture2d;
            c3d.format = fmt;
            c3d.bind = kVirglBindScanout;
            c3d.width = w;
            c3d.height = h;
            c3d.depth = 1u;
            c3d.array_size = 1u;
            c3d.last_level = 0u;
            c3d.nr_samples = 0u;
            c3d.flags = 0u;
            u32 rt = 0u;
            Error e3 = ctrl_cmd_locked(&c3d, sizeof(c3d), nullptr, 0u, &ok_resp, sizeof(ok_resp), false, &rt);
            if (e3.is_err()) {
                if (out_rt) *out_rt = rt;
                last_err = e3;
                continue;
            }
            VirtioGpuResourceAttachBacking ab{};
            ab.hdr.type = kVirtioGpuCmdResourceAttachBacking;
            ab.resource_id = m_scanout_res_id;
            ab.nr_entries = 1u;
            VirtioGpuMemEntry entry{};
            entry.addr = m_scanout_dma.phys();
            entry.length = as<u32>(scanout_bytes);
            rt = 0u;
            e3 = ctrl_cmd_locked(&ab, sizeof(ab), &entry, sizeof(entry), &ok_resp, sizeof(ok_resp), false, &rt);
            if (e3.is_err()) {
                if (out_rt) *out_rt = rt;
                last_err = e3;
                VirtioGpuResourceUnref unref{};
                unref.hdr.type = kVirtioGpuCmdResourceUnref;
                unref.resource_id = m_scanout_res_id;
                keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
                continue;
            }
            VirtioGpuSetScanout ss{};
            ss.hdr.type = kVirtioGpuCmdSetScanout;
            ss.r = VirtioGpuRect{0u, 0u, w, h};
            ss.scanout_id = 0u;
            ss.resource_id = m_scanout_res_id;
            rt = 0u;
            e3 = ctrl_cmd_locked(&ss, sizeof(ss), nullptr, 0u, &ok_resp, sizeof(ok_resp), false, &rt);
            if (out_rt) *out_rt = rt;
            if (e3.is_ok()) {
                m_scanout_format = fmt;
                m_scanout_is_3d = true;
                return Error::ok();
            }
            last_err = e3;
            VirtioGpuResourceUnref unref{};
            unref.hdr.type = kVirtioGpuCmdResourceUnref;
            unref.resource_id = m_scanout_res_id;
            keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        }
        return last_err;
    };

    VirtioGpuCtrlHdr ok_resp{};
    u32 rt = 0u;
    Error e{ErrorCode::IoError, 0};
    if (m_has_virgl) {
        e = try_setup_scanout_3d(&rt);
        if (e.is_err()) {
            e = try_setup_scanout_2d(kVirtioGpuFormatB8G8R8X8Unorm, &rt);
        }
    } else {
        e = try_setup_scanout_2d(kVirtioGpuFormatB8G8R8X8Unorm, &rt);
    }
    if (e.is_err()) {
        keel::println("[KEEL-BARE] VirtIO-GPU scanout setup failed: resp=0x{:x} (virgl={} capset_id={} caps={})",
                      rt, m_has_virgl ? "yes" : "no", m_capset_id, m_virgl_caps.size());
        return e;
    }

    // 6. Allocate 64x64 BGRA8888 cursor resource (id = 2) + attach backing.
    auto cimg_r = DmaBuffer::alloc(pages, kCursorImgPages, 1u);
    if (cimg_r.is_ok()) {
        m_cursor_img_dma = keel::move(cimg_r.value());
        mem_zero(m_cursor_img_dma.virt(), kCursorImgBytes);

        VirtioGpuResourceCreate2d ccur{};
        ccur.hdr.type = kVirtioGpuCmdResourceCreate2d;
        ccur.resource_id = m_cursor_res_id;
        ccur.format = kVirtioGpuFormatB8G8R8A8Unorm;
        ccur.width = kVirtioGpuCursorSize;
        ccur.height = kVirtioGpuCursorSize;
        if (ctrl_cmd_locked(&ccur, sizeof(ccur), nullptr, 0u, &ok_resp, sizeof(ok_resp), false).is_ok()) {
            VirtioGpuResourceAttachBacking cab{};
            cab.hdr.type = kVirtioGpuCmdResourceAttachBacking;
            cab.resource_id = m_cursor_res_id;
            cab.nr_entries = 1u;
            VirtioGpuMemEntry centry{};
            centry.addr = m_cursor_img_dma.phys();
            centry.length = as<u32>(kCursorImgBytes);
            if (ctrl_cmd_locked(&cab, sizeof(cab), &centry, sizeof(centry), &ok_resp, sizeof(ok_resp), false).is_ok()) {
                m_has_hw_cursor = true;
            }
        }
    }

    m_width = w;
    m_height = h;
    m_pages = &pages;
    m_cached_edid = edid;
    m_cached_edid_valid = edid_ok;
    m_dpi_hint = pref_dpi;
    m_scanout_ref = MutByteRef(m_scanout_dma.virt(), scanout_bytes);
    m_fb_info = FramebufferInfo{};
    m_fb_info.phys_base = m_scanout_dma.phys();
    m_fb_info.width = w;
    m_fb_info.height = h;
    m_fb_info.pitch_bytes = w * 4u;
    if (edid_ok && edid.preferred_width == w && edid.preferred_height == h) {
        m_fb_info.width_mm = edid.width_mm;
        m_fb_info.height_mm = edid.height_mm;
    }
    m_fb_info.dpi_hint = (pref_dpi > 0u)
        ? pref_dpi
        : ((edid_ok && edid.preferred_width == w && edid.preferred_height == h)
               ? edid.computed_dpi()
               : 0u);
    m_fb_info.format = PixelFormat::Bgra8888;
    clear_display_event_locked();
    m_initialized = true;
    return Error::ok();
}

bool VirtioGpuDevice::poll_display_resize(PageBitmapAllocator& pages,
                                          bool defer_old_res_unref,
                                          u32& out_old_scanout_res_id) noexcept {
    out_old_scanout_res_id = 0u;
    if (!m_initialized || !has_display_event()) {
        return false;
    }
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !has_display_event()) {
        return false;
    }
    clear_display_event_locked();

    VirtioGpuCtrlHdr disp_req{};
    disp_req.type = kVirtioGpuCmdGetDisplayInfo;
    VirtioGpuRespDisplayInfo disp_resp{};
    u32 resp_type = 0u;
    if (ctrl_cmd_locked(&disp_req, sizeof(disp_req), nullptr, 0u,
                        &disp_resp, sizeof(disp_resp), false, &resp_type).is_err() ||
        resp_type != kVirtioGpuRespOkDisplayInfo) {
        return false;
    }
    const auto& p0 = disp_resp.pmodes[0];
    const u32 nw = p0.r.width;
    const u32 nh = p0.r.height;
    if (p0.enabled == 0u || nw < 320u || nh < 240u || nw > 4096u || nh > 4096u ||
        (nw == m_width && nh == m_height)) {
        return false;
    }
    // Ignore stale UEFI boot placeholder echo after desktop mode is already active.
    if (nw == 640u && nh == 480u && m_width > 640u) {
        return false;
    }

    const usize scanout_bytes = as<usize>(nw) * as<usize>(nh) * 4u;
    const usize scanout_pages = (scanout_bytes + kPageSize - 1u) / kPageSize;
    auto so_r = DmaBuffer::alloc(pages, scanout_pages, 1u);
    if (so_r.is_err()) {
        return false;
    }
    DmaBuffer new_dma = keel::move(so_r.value());
    mem_zero(new_dma.virt(), new_dma.size_bytes());

    const u32 new_res_id = alloc_resource_id();
    VirtioGpuCtrlHdr ok_resp{};
    Error create_err{ErrorCode::IoError, 0};
    if (m_scanout_is_3d) {
        constexpr u32 kPipeTexture2d = 2u;
        constexpr u32 kVirglBindScanout = (1u << 1) | (1u << 3) | (1u << 18);
        VirtioGpuResourceCreate3d c3d{};
        c3d.hdr.type = kVirtioGpuCmdResourceCreate3d;
        c3d.resource_id = new_res_id;
        c3d.target = kPipeTexture2d;
        c3d.format = m_scanout_format;
        c3d.bind = kVirglBindScanout;
        c3d.width = nw;
        c3d.height = nh;
        c3d.depth = 1u;
        c3d.array_size = 1u;
        create_err = ctrl_cmd_locked(&c3d, sizeof(c3d), nullptr, 0u, &ok_resp, sizeof(ok_resp), false);
    } else {
        VirtioGpuResourceCreate2d c2d{};
        c2d.hdr.type = kVirtioGpuCmdResourceCreate2d;
        c2d.resource_id = new_res_id;
        c2d.format = m_scanout_format;
        c2d.width = nw;
        c2d.height = nh;
        create_err = ctrl_cmd_locked(&c2d, sizeof(c2d), nullptr, 0u, &ok_resp, sizeof(ok_resp), false);
    }
    if (create_err.is_err()) {
        return false;
    }

    VirtioGpuResourceAttachBacking ab{};
    ab.hdr.type = kVirtioGpuCmdResourceAttachBacking;
    ab.resource_id = new_res_id;
    ab.nr_entries = 1u;
    VirtioGpuMemEntry entry{};
    entry.addr = new_dma.phys();
    entry.length = as<u32>(scanout_bytes);
    if (ctrl_cmd_locked(&ab, sizeof(ab), &entry, sizeof(entry), &ok_resp, sizeof(ok_resp), false).is_err()) {
        VirtioGpuResourceUnref unref{};
        unref.hdr.type = kVirtioGpuCmdResourceUnref;
        unref.resource_id = new_res_id;
        keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        return false;
    }

    VirtioGpuSetScanout ss{};
    ss.hdr.type = kVirtioGpuCmdSetScanout;
    ss.r = VirtioGpuRect{0u, 0u, nw, nh};
    ss.scanout_id = 0u;
    ss.resource_id = new_res_id;
    if (ctrl_cmd_locked(&ss, sizeof(ss), nullptr, 0u, &ok_resp, sizeof(ok_resp), false).is_err()) {
        VirtioGpuResourceDetachBacking db{};
        db.hdr.type = kVirtioGpuCmdResourceDetachBacking;
        db.resource_id = new_res_id;
        keel::discard(ctrl_cmd_locked(&db, sizeof(db), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        VirtioGpuResourceUnref unref{};
        unref.hdr.type = kVirtioGpuCmdResourceUnref;
        unref.resource_id = new_res_id;
        keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        return false;
    }

    const u32 old_res_id = m_scanout_res_id;
    if (defer_old_res_unref) {
        out_old_scanout_res_id = old_res_id;
    } else if (old_res_id != 0u) {
        VirtioGpuResourceDetachBacking db{};
        db.hdr.type = kVirtioGpuCmdResourceDetachBacking;
        db.resource_id = old_res_id;
        keel::discard(ctrl_cmd_locked(&db, sizeof(db), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
        VirtioGpuResourceUnref unref{};
        unref.hdr.type = kVirtioGpuCmdResourceUnref;
        unref.resource_id = old_res_id;
        keel::discard(ctrl_cmd_locked(&unref, sizeof(unref), nullptr, 0u, &ok_resp, sizeof(ok_resp), false));
    }

    m_scanout_dma = keel::move(new_dma);
    m_scanout_res_id = new_res_id;
    m_width = nw;
    m_height = nh;
    m_scanout_ref = MutByteRef(m_scanout_dma.virt(), scanout_bytes);
    m_fb_info.phys_base = m_scanout_dma.phys();
    m_fb_info.width = nw;
    m_fb_info.height = nh;
    m_fb_info.pitch_bytes = nw * 4u;
    m_fb_info.width_mm = 0u;
    m_fb_info.height_mm = 0u;
    m_fb_info.dpi_hint = m_dpi_hint;
    EdidInfo edid{};
    if (query_edid_locked(edid)) {
        m_cached_edid = edid;
        m_cached_edid_valid = true;
        if (edid.preferred_width == nw && edid.preferred_height == nh) {
            m_fb_info.width_mm = edid.width_mm;
            m_fb_info.height_mm = edid.height_mm;
            if (m_dpi_hint == 0u) {
                m_fb_info.dpi_hint = edid.computed_dpi();
            }
        }
    }
    return true;
}

Error VirtioGpuDevice::init_mmio(PageBitmapAllocator& pages,
                                  u64 mmio_phys,
                                  u32 pref_width,
                                  u32 pref_height,
                                  bool force_pref_size,
                                  u32 pref_dpi) noexcept {
    shutdown();
    LockGuard<Mutex> clk(m_ctrl_mu);
    LockGuard<Mutex> cur_lk(m_cursor_mu);

    auto map_r = mmu_map_mmio(mmio_phys, kPageSize);
    if (map_r.is_err()) return map_r.error();
    u8* base = static_cast<u8*>(map_r.value());
    m_mmio_base = base;
    m_mmio_len = kPageSize;

    const u32 magic = mmio_read32(base, 0x000u);
    const u32 ver = mmio_read32(base, 0x004u);
    const u32 dev_id = mmio_read32(base, 0x008u);
    if (magic != kVirtioMagic || (ver != 1u && ver != 2u) || dev_id != kVirtioGpuDeviceId) {
        unmap_mmio_locked();
        return Error{ErrorCode::NotFound, 0};
    }

    auto fail = [&](Error err) noexcept -> Error {
        mmio_write32(base, 0x070u, 0u);
        m_submit_dma.reset();
        m_scanout_dma.reset();
        m_cursor_img_dma.reset();
        m_cursor_dma.reset();
        m_ctrl_dma.reset();
        unmap_mmio_locked();
        m_transport = Transport::None;
        return err;
    };

    mmio_write32(base, 0x070u, 0u);
    mmio_write32(base, 0x070u, kStatusAcknowledge);
    mmio_write32(base, 0x070u, kStatusAcknowledge | kStatusDriver);

    bool has_virgl = false;
    bool has_edid = false;
    if (ver == 1u) {
        mmio_write32(base, 0x028u, as<u32>(kPageSize));
        const u32 dev_feat = mmio_read32(base, 0x010u);
        u32 drv_feat = 0u;
        if ((dev_feat & kVirtioGpuFeatureVirgl) != 0u) {
            drv_feat |= kVirtioGpuFeatureVirgl;
            has_virgl = true;
        }
        if ((dev_feat & kVirtioGpuFeatureEdid) != 0u) {
            drv_feat |= kVirtioGpuFeatureEdid;
            has_edid = true;
        }
        mmio_write32(base, 0x020u, drv_feat);
    } else {
        mmio_write32(base, 0x014u, 0u);
        const u32 dev_feat0 = mmio_read32(base, 0x010u);
        mmio_write32(base, 0x014u, 1u);
        const u32 dev_feat1 = mmio_read32(base, 0x010u);
        if ((dev_feat1 & 1u) == 0u) {
            return fail(Error{ErrorCode::NotSupported, 0});
        }
        u32 drv_feat0 = 0u;
        if ((dev_feat0 & kVirtioGpuFeatureVirgl) != 0u) {
            drv_feat0 |= kVirtioGpuFeatureVirgl;
            has_virgl = true;
        }
        if ((dev_feat0 & kVirtioGpuFeatureEdid) != 0u) {
            drv_feat0 |= kVirtioGpuFeatureEdid;
            has_edid = true;
        }
        mmio_write32(base, 0x024u, 0u);
        mmio_write32(base, 0x020u, drv_feat0);
        mmio_write32(base, 0x024u, 1u);
        mmio_write32(base, 0x020u, 1u);

        mmio_write32(base, 0x070u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk);
        if ((mmio_read32(base, 0x070u) & kStatusFeaturesOk) == 0u) {
            return fail(Error{ErrorCode::NotSupported, 0});
        }
    }

    auto ctrl_r = DmaBuffer::alloc(pages, kCtrlDmaPages, 1u);
    if (ctrl_r.is_err()) return fail(ctrl_r.error());
    m_ctrl_dma = keel::move(ctrl_r.value());

    auto cur_r = DmaBuffer::alloc(pages, kCursorDmaPages, 1u);
    if (cur_r.is_err()) return fail(cur_r.error());
    m_cursor_dma = keel::move(cur_r.value());

    auto setup_queue = [&](u32 qidx, u16 qsize, const DmaBuffer& dma, usize avail_off, usize used_off) -> Error {
        mmio_write32(base, 0x030u, qidx);
        const u32 max_q = mmio_read32(base, 0x034u);
        if (max_q < qsize) return Error{ErrorCode::IoError, 0};
        mmio_write32(base, 0x038u, qsize);
        const u64 desc_pa = dma.phys();
        const u64 avail_pa = desc_pa + as<u64>(avail_off);
        const u64 used_pa = desc_pa + as<u64>(used_off);
        if (ver == 1u) {
            mmio_write32(base, 0x03Cu, as<u32>(kPageSize));
            mmio_write32(base, 0x040u, as<u32>(desc_pa >> 12));
        } else {
            mmio_write32(base, 0x080u, as<u32>(desc_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x084u, as<u32>(desc_pa >> 32));
            mmio_write32(base, 0x090u, as<u32>(avail_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x094u, as<u32>(avail_pa >> 32));
            mmio_write32(base, 0x0A0u, as<u32>(used_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x0A4u, as<u32>(used_pa >> 32));
            mmio_write32(base, 0x044u, 1u);
        }
        return Error::ok();
    };

    Error qe = setup_queue(0u, kCtrlQueueSize, m_ctrl_dma, kCtrlAvailOffset, kCtrlUsedOffset);
    if (qe.is_err()) return fail(qe);
    qe = setup_queue(1u, kCursorQueueSize, m_cursor_dma, kCursorAvailOffset, kCursorUsedOffset);
    if (qe.is_err()) return fail(qe);

    const u32 ok_bits = (ver == 1u)
                            ? (kStatusAcknowledge | kStatusDriver | kStatusDriverOk)
                            : (kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);
    mmio_write32(base, 0x070u, ok_bits);

    m_transport = (ver == 1u) ? Transport::MmioV1 : Transport::MmioV2;
    m_has_virgl = has_virgl;
    m_has_edid = has_edid;
    m_ctrl_avail_idx = 0u;
    m_ctrl_last_used = 0u;
    m_cursor_avail_idx = 0u;
    m_cursor_last_used = 0u;
    m_next_fence_id = 1u;
    m_ctrl_wedged = false;
    m_cursor_wedged = false;

    const Error se = setup_display_and_caps_locked(pages, pref_width, pref_height, force_pref_size, pref_dpi);
    if (se.is_err()) return fail(se);
    return Error::ok();
}

Error VirtioGpuDevice::init_pci(PageBitmapAllocator& pages,
                                 PcieBus& bus,
                                 const PcieDeviceInfo& dev,
                                 u32 pref_width,
                                 u32 pref_height,
                                 bool force_pref_size,
                                 u32 pref_dpi) noexcept {
    shutdown();
    LockGuard<Mutex> clk(m_ctrl_mu);
    LockGuard<Mutex> cur_lk(m_cursor_mu);

    if (dev.vendor_id != kVirtioGpuPciVendorId || dev.device_id != kVirtioGpuPciDeviceId) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (dev.cap_ptr == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    struct CapLoc {
        bool found = false;
        u8 bar_idx = 0u;
        u32 offset = 0u;
        u32 length = 0u;
    };
    CapLoc common_cap{};
    CapLoc notify_cap{};
    CapLoc isr_cap{};
    CapLoc device_cap{};
    u32 notify_mult = 0u;

    u8 ptr = dev.cap_ptr;
    u32 guard = 0u;
    while (ptr >= 0x40u && guard++ < 64u) {
        const u8 cap_id = bus.read_cfg8(dev.bdf, ptr);
        const u8 next = as<u8>(bus.read_cfg8(dev.bdf, as<u16>(ptr + 1u)) & 0xFCu);
        if (cap_id == 0x09u) {
            const u8 cfg_type = bus.read_cfg8(dev.bdf, as<u16>(ptr + 3u));
            const u8 bar_idx = bus.read_cfg8(dev.bdf, as<u16>(ptr + 4u));
            const u32 off = bus.read_cfg32(dev.bdf, as<u16>(ptr + 8u));
            const u32 len = bus.read_cfg32(dev.bdf, as<u16>(ptr + 12u));
            if (bar_idx < 6u) {
                if (cfg_type == 1u && !common_cap.found) {
                    common_cap = CapLoc{true, bar_idx, off, len};
                } else if (cfg_type == 2u && !notify_cap.found) {
                    notify_cap = CapLoc{true, bar_idx, off, len};
                    notify_mult = bus.read_cfg32(dev.bdf, as<u16>(ptr + 16u));
                } else if (cfg_type == 3u && !isr_cap.found) {
                    isr_cap = CapLoc{true, bar_idx, off, len};
                } else if (cfg_type == 4u && !device_cap.found) {
                    device_cap = CapLoc{true, bar_idx, off, len};
                }
            }
        }
        ptr = next;
    }

    if (!common_cap.found || !notify_cap.found || !device_cap.found) {
        return Error{ErrorCode::NotSupported, 0};
    }

    bus.enable_bus_master_mmio(dev.bdf);

    auto map_cap = [&](const CapLoc& c, u32 min_bytes, usize* out_len) -> Result<u8*> {
        const auto& b = dev.bars[c.bar_idx];
        if (!b.is_mmio || b.phys_addr == 0u) {
            return Error{ErrorCode::IoError, 0};
        }
        const u64 raw_len = (c.length != 0u) ? as<u64>(c.length) : as<u64>(min_bytes);
        if (raw_len < as<u64>(min_bytes)) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        u64 clamped = raw_len;
        if (b.size != 0u) {
            if (as<u64>(c.offset) >= b.size) {
                return Error{ErrorCode::OutOfRange, 0};
            }
            const u64 avail = b.size - as<u64>(c.offset);
            if (avail < as<u64>(min_bytes)) {
                return Error{ErrorCode::OutOfRange, 0};
            }
            clamped = (raw_len > avail) ? avail : raw_len;
        }
        const usize map_span = as<usize>((clamped > 0x100000ULL) ? 0x100000ULL : clamped);
        auto r = mmu_map_mmio(b.phys_addr + as<u64>(c.offset), map_span);
        if (r.is_err()) return r.error();
        if (out_len) *out_len = map_span;
        return static_cast<u8*>(r.value());
    };

    auto fail = [&](Error err) noexcept -> Error {
        if (m_pci_common) {
            mmio_write8(m_pci_common, 0x14u, 0u);
        }
        m_submit_dma.reset();
        m_scanout_dma.reset();
        m_cursor_img_dma.reset();
        m_cursor_dma.reset();
        m_ctrl_dma.reset();
        unmap_mmio_locked();
        m_transport = Transport::None;
        return err;
    };

    auto com_r = map_cap(common_cap, 0x38u, &m_pci_common_len);
    if (com_r.is_err()) return fail(com_r.error());
    m_pci_common = com_r.value();

    auto not_r = map_cap(notify_cap, 16u, &m_pci_notify_len);
    if (not_r.is_err()) return fail(not_r.error());
    m_pci_notify = not_r.value();

    auto dev_r = map_cap(device_cap, 16u, &m_pci_device_len);
    if (dev_r.is_err()) return fail(dev_r.error());
    m_pci_device = dev_r.value();

    if (isr_cap.found) {
        auto isr_r = map_cap(isr_cap, 1u, &m_pci_isr_len);
        if (isr_r.is_ok()) m_pci_isr = isr_r.value();
    }

    u8* common = m_pci_common;
    mmio_write8(common, 0x14u, 0u);
    for (u32 s = 0u; s < 100000u && mmio_read8(common, 0x14u) != 0u; ++s) {
        cpu_relax();
    }
    mmio_write8(common, 0x14u, kStatusAcknowledge);
    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver);

    mmio_write32(common, 0x00u, 0u);
    const u32 dev_feat0 = mmio_read32(common, 0x04u);
    mmio_write32(common, 0x00u, 1u);
    const u32 dev_feat1 = mmio_read32(common, 0x04u);
    if ((dev_feat1 & 1u) == 0u) {
        return fail(Error{ErrorCode::NotSupported, 0});
    }

    bool has_virgl = false;
    bool has_edid = false;
    u32 drv_feat0 = 0u;
    if ((dev_feat0 & kVirtioGpuFeatureVirgl) != 0u) {
        drv_feat0 |= kVirtioGpuFeatureVirgl;
        has_virgl = true;
    }
    if ((dev_feat0 & kVirtioGpuFeatureEdid) != 0u) {
        drv_feat0 |= kVirtioGpuFeatureEdid;
        has_edid = true;
    }
    mmio_write32(common, 0x08u, 0u);
    mmio_write32(common, 0x0Cu, drv_feat0);
    mmio_write32(common, 0x08u, 1u);
    mmio_write32(common, 0x0Cu, 1u);

    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk);
    if ((mmio_read8(common, 0x14u) & kStatusFeaturesOk) == 0u) {
        return fail(Error{ErrorCode::NotSupported, 0});
    }

    auto ctrl_r = DmaBuffer::alloc(pages, kCtrlDmaPages, 1u);
    if (ctrl_r.is_err()) return fail(ctrl_r.error());
    m_ctrl_dma = keel::move(ctrl_r.value());

    auto cur_r = DmaBuffer::alloc(pages, kCursorDmaPages, 1u);
    if (cur_r.is_err()) return fail(cur_r.error());
    m_cursor_dma = keel::move(cur_r.value());

    auto setup_pci_queue = [&](u16 qidx, u16 qsize, const DmaBuffer& dma, usize avail_off, usize used_off, u16& out_notify_off) -> Error {
        mmio_write16(common, 0x16u, qidx);
        const u16 max_q = mmio_read16(common, 0x18u);
        if (max_q < qsize) return Error{ErrorCode::IoError, 0};
        mmio_write16(common, 0x18u, qsize);
        mmio_write16(common, 0x1Au, 0xFFFFu); // polling (no MSI-X vector)
        const u16 q_notify_off = mmio_read16(common, 0x1Eu);
        const u64 byte_off = as<u64>(q_notify_off) * as<u64>(notify_mult);
        if (byte_off + 2ULL > as<u64>(m_pci_notify_len)) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const u64 desc_pa = dma.phys();
        const u64 avail_pa = desc_pa + as<u64>(avail_off);
        const u64 used_pa = desc_pa + as<u64>(used_off);
        mmio_write32(common, 0x20u, as<u32>(desc_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x24u, as<u32>(desc_pa >> 32));
        mmio_write32(common, 0x28u, as<u32>(avail_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x2Cu, as<u32>(avail_pa >> 32));
        mmio_write32(common, 0x30u, as<u32>(used_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x34u, as<u32>(used_pa >> 32));
        mmio_write16(common, 0x1Cu, 1u); // queue_enable = 1
        out_notify_off = q_notify_off;
        return Error::ok();
    };

    Error qe = setup_pci_queue(0u, kCtrlQueueSize, m_ctrl_dma, kCtrlAvailOffset, kCtrlUsedOffset, m_ctrl_notify_off);
    if (qe.is_err()) return fail(qe);
    qe = setup_pci_queue(1u, kCursorQueueSize, m_cursor_dma, kCursorAvailOffset, kCursorUsedOffset, m_cursor_notify_off);
    if (qe.is_err()) return fail(qe);

    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);

    m_pci_notify_mult = notify_mult;
    m_transport = Transport::PciModern;
    m_has_virgl = has_virgl;
    m_has_edid = has_edid;
    m_ctrl_avail_idx = 0u;
    m_ctrl_last_used = 0u;
    m_cursor_avail_idx = 0u;
    m_cursor_last_used = 0u;
    m_next_fence_id = 1u;
    m_ctrl_wedged = false;
    m_cursor_wedged = false;

    const Error se = setup_display_and_caps_locked(pages, pref_width, pref_height, force_pref_size, pref_dpi);
    if (se.is_err()) return fail(se);
    return Error::ok();
}

void VirtioGpuDevice::flush_2d_rect(u32 x, u32 y, u32 w, u32 h) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || w == 0u || h == 0u || x >= m_width || y >= m_height) return;
    const u32 cw = (x + w > m_width) ? (m_width - x) : w;
    const u32 ch = (y + h > m_height) ? (m_height - y) : h;
    if (cw == 0u || ch == 0u) return;

    if (m_scanout_is_3d && m_scanout_3d_ctx_id != 0u) {
        VirtioGpuTransferHost3d tx3{};
        tx3.hdr.type = kVirtioGpuCmdTransferToHost3d;
        tx3.hdr.ctx_id = m_scanout_3d_ctx_id;
        tx3.box = VirtioGpuBox{x, y, 0u, cw, ch, 1u};
        tx3.offset = (as<u64>(y) * as<u64>(m_width) + as<u64>(x)) * 4ULL;
        tx3.resource_id = m_scanout_res_id;
        tx3.level = 0u;
        tx3.stride = m_width * 4u;
        tx3.layer_stride = 0u;
        VirtioGpuCtrlHdr resp{};
        keel::discard(ctrl_cmd_locked(&tx3, sizeof(tx3), nullptr, 0u, &resp, sizeof(resp), true));

        VirtioGpuResourceFlush fl{};
        fl.hdr.type = kVirtioGpuCmdResourceFlush;
        fl.r = VirtioGpuRect{x, y, cw, ch};
        fl.resource_id = m_scanout_res_id;
        keel::discard(ctrl_cmd_locked(&fl, sizeof(fl), nullptr, 0u, &resp, sizeof(resp), false));
        return;
    }

    VirtioGpuTransferToHost2d tx{};
    tx.hdr.type = kVirtioGpuCmdTransferToHost2d;
    tx.r = VirtioGpuRect{x, y, cw, ch};
    tx.offset = (as<u64>(y) * as<u64>(m_width) + as<u64>(x)) * 4ULL;
    tx.resource_id = m_scanout_res_id;
    VirtioGpuCtrlHdr resp{};
    keel::discard(ctrl_cmd_locked(&tx, sizeof(tx), nullptr, 0u, &resp, sizeof(resp), false));

    VirtioGpuResourceFlush fl{};
    fl.hdr.type = kVirtioGpuCmdResourceFlush;
    fl.r = VirtioGpuRect{x, y, cw, ch};
    fl.resource_id = m_scanout_res_id;
    keel::discard(ctrl_cmd_locked(&fl, sizeof(fl), nullptr, 0u, &resp, sizeof(resp), false));
}

void VirtioGpuDevice::flush_2d_full() noexcept {
    flush_2d_rect(0u, 0u, m_width, m_height);
}

Error VirtioGpuDevice::readback_scanout_to_dma(u32 ctx_id) noexcept {
    if (!m_initialized || !m_has_virgl || !m_scanout_is_3d) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const Error e = transfer_from_host_3d(
        ctx_id,
        m_scanout_res_id,
        0u,
        VirtioGpuBox{0u, 0u, 0u, m_width, m_height, 1u},
        0u,
        m_width * 4u,
        0u
    );
    if (e.is_ok()) {
        dma_rmb();
    }
    return e;
}

void VirtioGpuDevice::set_cursor_image(const u32* bgra64x64,
                                       u32 hot_x,
                                       u32 hot_y,
                                       u32 x,
                                       u32 y,
                                       bool visible) noexcept {
    if (!m_initialized || !m_cursor_img_dma.is_valid()) return;
    if (bgra64x64) {
        LockGuard<Mutex> clk(m_ctrl_mu);
        mem_copy(m_cursor_img_dma.virt(), bgra64x64, kCursorImgBytes);
        VirtioGpuTransferToHost2d tx{};
        tx.hdr.type = kVirtioGpuCmdTransferToHost2d;
        tx.r = VirtioGpuRect{0u, 0u, kVirtioGpuCursorSize, kVirtioGpuCursorSize};
        tx.offset = 0u;
        tx.resource_id = m_cursor_res_id;
        VirtioGpuCtrlHdr resp{};
        if (ctrl_cmd_locked(&tx, sizeof(tx), nullptr, 0u, &resp, sizeof(resp), false).is_ok()) {
            m_cursor_img_uploaded.store(true, MemoryOrder::Release);
        }
    }

    const u32 cx = (m_width > 0u && x >= m_width) ? (m_width - 1u) : x;
    const u32 cy = (m_height > 0u && y >= m_height) ? (m_height - 1u) : y;
    m_desired_cursor_packed.store(pack_cursor(cx, cy, visible), MemoryOrder::Release);
    m_cursor_move_pending.store(false, MemoryOrder::Release);

    LockGuard<Mutex> cur_lk(m_cursor_mu);
    m_cursor_hot_x = (hot_x < kVirtioGpuCursorSize) ? hot_x : 0u;
    m_cursor_hot_y = (hot_y < kVirtioGpuCursorSize) ? hot_y : 0u;
    VirtioGpuUpdateCursor cmd{};
    cmd.hdr.type = kVirtioGpuCmdUpdateCursor;
    cmd.pos = VirtioGpuCursorPos{0u, cx, cy, 0u};
    cmd.resource_id = (visible && m_cursor_img_uploaded.load(MemoryOrder::Acquire)) ? m_cursor_res_id : 0u;
    cmd.hot_x = m_cursor_hot_x;
    cmd.hot_y = m_cursor_hot_y;
    post_cursor_cmd_locked(cmd);
}

void VirtioGpuDevice::move_cursor(u32 x, u32 y, bool visible) noexcept {
    if (!m_initialized) return;
    const u32 cx = (m_width > 0u && x >= m_width) ? (m_width - 1u) : x;
    const u32 cy = (m_height > 0u && y >= m_height) ? (m_height - 1u) : y;
    m_desired_cursor_packed.store(pack_cursor(cx, cy, visible), MemoryOrder::Release);
    m_cursor_move_pending.store(true, MemoryOrder::Release);

    if (!m_cursor_mu.try_lock()) {
        return;
    }
    while (m_cursor_move_pending.exchange(false, MemoryOrder::AcqRel)) {
        const u64 p = m_desired_cursor_packed.load(MemoryOrder::Acquire);
        VirtioGpuUpdateCursor cmd{};
        cmd.hdr.type = kVirtioGpuCmdMoveCursor;
        cmd.pos = VirtioGpuCursorPos{0u, unpack_cursor_x(p), unpack_cursor_y(p), 0u};
        cmd.resource_id = (unpack_cursor_vis(p) && m_cursor_img_uploaded.load(MemoryOrder::Acquire)) ? m_cursor_res_id : 0u;
        cmd.hot_x = m_cursor_hot_x;
        cmd.hot_y = m_cursor_hot_y;
        post_cursor_cmd_locked(cmd);
    }
    m_cursor_mu.unlock();
}

Error VirtioGpuDevice::resource_unref(u32 res_id) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || res_id == 0u) return Error{ErrorCode::InvalidArgument, 0};
    VirtioGpuResourceUnref req{};
    req.hdr.type = kVirtioGpuCmdResourceUnref;
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::resource_attach_backing(u32 res_id, ArrayRef<VirtioGpuMemEntry> entries) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || res_id == 0u || entries.empty()) return Error{ErrorCode::InvalidArgument, 0};
    VirtioGpuResourceAttachBacking req{};
    req.hdr.type = kVirtioGpuCmdResourceAttachBacking;
    req.resource_id = res_id;
    req.nr_entries = as<u32>(entries.size());
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), entries.data(), entries.size() * sizeof(VirtioGpuMemEntry),
                           &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::resource_detach_backing(u32 res_id) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || res_id == 0u) return Error{ErrorCode::InvalidArgument, 0};
    VirtioGpuResourceDetachBacking req{};
    req.hdr.type = kVirtioGpuCmdResourceDetachBacking;
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::set_scanout(u32 scanout_id, u32 res_id, u32 x, u32 y, u32 w, u32 h) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    VirtioGpuSetScanout req{};
    req.hdr.type = kVirtioGpuCmdSetScanout;
    req.r = VirtioGpuRect{x, y, w, h};
    req.scanout_id = scanout_id;
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::resource_flush(u32 res_id, u32 x, u32 y, u32 w, u32 h) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || w == 0u || h == 0u) return Error{ErrorCode::InvalidArgument, 0};
    VirtioGpuResourceFlush req{};
    req.hdr.type = kVirtioGpuCmdResourceFlush;
    req.r = VirtioGpuRect{x, y, w, h};
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::ctx_create(u32 ctx_id, StringRef debug_name) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuCtxCreate req{};
    req.hdr.type = kVirtioGpuCmdCtxCreate;
    req.hdr.ctx_id = ctx_id;
    const usize n = (debug_name.size() < sizeof(req.debug_name)) ? debug_name.size() : (sizeof(req.debug_name) - 1u);
    if (n > 0u) {
        mem_copy(req.debug_name, debug_name.data(), n);
    }
    req.nlen = as<u32>(n);
    req.context_init = 0u;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::ctx_destroy(u32 ctx_id) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuCtxDestroy req{};
    req.hdr.type = kVirtioGpuCmdCtxDestroy;
    req.hdr.ctx_id = ctx_id;
    VirtioGpuCtrlHdr resp{};
    const Error err = ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
    if (err.is_ok() && m_scanout_3d_ctx_id == ctx_id) {
        m_scanout_3d_ctx_id = 0u;
    }
    return err;
}

Error VirtioGpuDevice::ctx_attach_resource(u32 ctx_id, u32 res_id) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuCtxResource req{};
    req.hdr.type = kVirtioGpuCmdCtxAttachResource;
    req.hdr.ctx_id = ctx_id;
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    const Error err = ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
    if (err.is_ok() && res_id == m_scanout_res_id) {
        m_scanout_3d_ctx_id = ctx_id;
    }
    return err;
}

Error VirtioGpuDevice::ctx_detach_resource(u32 ctx_id, u32 res_id) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuCtxResource req{};
    req.hdr.type = kVirtioGpuCmdCtxDetachResource;
    req.hdr.ctx_id = ctx_id;
    req.resource_id = res_id;
    VirtioGpuCtrlHdr resp{};
    const Error err = ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
    if (err.is_ok() && res_id == m_scanout_res_id && m_scanout_3d_ctx_id == ctx_id) {
        m_scanout_3d_ctx_id = 0u;
    }
    return err;
}

Error VirtioGpuDevice::resource_create_3d(const VirtioGpuResourceCreate3d& cmd) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuResourceCreate3d req = cmd;
    req.hdr.type = kVirtioGpuCmdResourceCreate3d;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), false);
}

Error VirtioGpuDevice::transfer_to_host_3d(u32 ctx_id,
                                           u32 res_id,
                                           u32 level,
                                           const VirtioGpuBox& box,
                                           u64 offset,
                                           u32 stride,
                                           u32 layer_stride) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuTransferHost3d req{};
    req.hdr.type = kVirtioGpuCmdTransferToHost3d;
    req.hdr.ctx_id = ctx_id;
    req.box = box;
    req.offset = offset;
    req.resource_id = res_id;
    req.level = level;
    req.stride = stride;
    req.layer_stride = layer_stride;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), true);
}

Error VirtioGpuDevice::transfer_from_host_3d(u32 ctx_id,
                                             u32 res_id,
                                             u32 level,
                                             const VirtioGpuBox& box,
                                             u64 offset,
                                             u32 stride,
                                             u32 layer_stride) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    VirtioGpuTransferHost3d req{};
    req.hdr.type = kVirtioGpuCmdTransferFromHost3d;
    req.hdr.ctx_id = ctx_id;
    req.box = box;
    req.offset = offset;
    req.resource_id = res_id;
    req.level = level;
    req.stride = stride;
    req.layer_stride = layer_stride;
    VirtioGpuCtrlHdr resp{};
    return ctrl_cmd_locked(&req, sizeof(req), nullptr, 0u, &resp, sizeof(resp), true);
}

Error VirtioGpuDevice::submit_3d(u32 ctx_id, ArrayRef<u32> dwords) noexcept {
    LockGuard<Mutex> clk(m_ctrl_mu);
    if (!m_initialized || !m_has_virgl) return Error{ErrorCode::NotSupported, 0};
    if (dwords.empty()) return Error::ok();

    const usize max_dwords = kSubmitDmaBytes / sizeof(u32);
    usize off = 0u;
    while (off < dwords.size()) {
        const usize rem = dwords.size() - off;
        const usize chunk = (rem > max_dwords) ? max_dwords : rem;
        VirtioGpuCmdSubmit req{};
        req.hdr.type = kVirtioGpuCmdSubmit3d;
        req.hdr.ctx_id = ctx_id;
        req.size = as<u32>(chunk * sizeof(u32));
        VirtioGpuCtrlHdr resp{};
        const Error e = ctrl_cmd_locked(&req, sizeof(req),
                                        dwords.data() + off, chunk * sizeof(u32),
                                        &resp, sizeof(resp), true);
        if (e.is_err()) return e;
        off += chunk;
    }
    return Error::ok();
}

#else // !KEEL_FREESTANDING

VirtioGpuDevice::~VirtioGpuDevice() noexcept = default;

Error VirtioGpuDevice::init_pci(PageBitmapAllocator&, PcieBus&, const PcieDeviceInfo&, u32, u32, bool, u32) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

Error VirtioGpuDevice::init_mmio(PageBitmapAllocator&, u64, u32, u32, bool, u32) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

bool VirtioGpuDevice::has_display_event() const noexcept { return false; }
bool VirtioGpuDevice::poll_display_resize(PageBitmapAllocator&, bool, u32& out_old_scanout_res_id) noexcept {
    out_old_scanout_res_id = 0u;
    return false;
}

void VirtioGpuDevice::shutdown() noexcept {}
void VirtioGpuDevice::flush_2d_rect(u32, u32, u32, u32) noexcept {}
void VirtioGpuDevice::flush_2d_full() noexcept {}
Error VirtioGpuDevice::readback_scanout_to_dma(u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
void VirtioGpuDevice::set_cursor_image(const u32*, u32, u32, u32, u32, bool) noexcept {}
void VirtioGpuDevice::move_cursor(u32, u32, bool) noexcept {}
Error VirtioGpuDevice::resource_unref(u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::resource_attach_backing(u32, ArrayRef<VirtioGpuMemEntry>) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::resource_detach_backing(u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::set_scanout(u32, u32, u32, u32, u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::resource_flush(u32, u32, u32, u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::ctx_create(u32, StringRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::ctx_destroy(u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::ctx_attach_resource(u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::ctx_detach_resource(u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::resource_create_3d(const VirtioGpuResourceCreate3d&) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::transfer_to_host_3d(u32, u32, u32, const VirtioGpuBox&, u64, u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::transfer_from_host_3d(u32, u32, u32, const VirtioGpuBox&, u64, u32, u32) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioGpuDevice::submit_3d(u32, ArrayRef<u32>) noexcept { return Error{ErrorCode::NotSupported, 0}; }

#endif // KEEL_FREESTANDING

} // namespace keel::bare
