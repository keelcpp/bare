#pragma once

#include "keel/bare/edid.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/string.h"

namespace keel::bare {

enum class GpuBackendKind : u8 {
    None = 0,
    UefiGop = 1,
    VirtioGpu = 2,
    Intel = 3,
    Amd = 4,
    RpiV3d = 5,
    RockchipMali = 6,
};

[[nodiscard]] constexpr StringRef gpu_backend_kind_name(GpuBackendKind kind) noexcept {
    switch (kind) {
        case GpuBackendKind::None: return "none";
        case GpuBackendKind::UefiGop: return "uefi-gop";
        case GpuBackendKind::VirtioGpu: return "virtio-gpu";
        case GpuBackendKind::Intel: return "intel";
        case GpuBackendKind::Amd: return "amd";
        case GpuBackendKind::RpiV3d: return "rpi-v3d";
        case GpuBackendKind::RockchipMali: return "rockchip-mali";
    }
    return "unknown";
}

struct DisplayCaps {
    bool has_hw_cursor = false;
    bool has_page_flip = false;
    bool has_vsync = false;
    bool has_edid = false;
    bool has_3d = false;
    u32 max_width = 0u;
    u32 max_height = 0u;
};

/// Abstract display scanout interface implemented by UEFI GOP, VirtIO-GPU, Intel,
/// AMD DCE/DCN, Raspberry Pi HVS/PixelValve, and Rockchip VOP2 backends.
class DisplayDriver {
public:
    virtual ~DisplayDriver() noexcept = default;

    [[nodiscard]] virtual GpuBackendKind backend_kind() const noexcept = 0;
    [[nodiscard]] virtual StringRef backend_name() const noexcept = 0;
    [[nodiscard]] virtual DisplayCaps display_caps() const noexcept = 0;
    [[nodiscard]] virtual u32 display_width() const noexcept = 0;
    [[nodiscard]] virtual u32 display_height() const noexcept = 0;
    [[nodiscard]] virtual const FramebufferInfo& display_fb_info() const noexcept = 0;
    [[nodiscard]] virtual MutByteRef display_scanout_bytes() noexcept = 0;
    [[nodiscard]] virtual ByteRef display_scanout_bytes() const noexcept = 0;

    [[nodiscard]] virtual u32 scanout_count() const noexcept { return 1u; }
    [[nodiscard]] virtual u32 active_scanout_index() const noexcept { return 0u; }
    [[nodiscard]] virtual u32 back_scanout_index() const noexcept { return 0u; }
    [[nodiscard]] virtual MutByteRef scanout_bytes(u32 buffer_index) noexcept {
        return (buffer_index == 0u) ? display_scanout_bytes() : MutByteRef{};
    }
    [[nodiscard]] virtual ByteRef scanout_bytes(u32 buffer_index) const noexcept {
        return (buffer_index == 0u) ? display_scanout_bytes() : ByteRef{};
    }
    [[nodiscard]] virtual Error flip_scanout(u32 buffer_index, bool wait_vsync = true) noexcept {
        keel::discard(buffer_index);
        if (wait_vsync) {
            keel::discard(wait_vblank());
        }
        display_flush_full();
        return Error::ok();
    }

    virtual void display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept = 0;
    virtual void display_flush_full() noexcept {
        display_flush_rect(0u, 0u, display_width(), display_height());
    }
    [[nodiscard]] virtual Error present_flip(u64 fb_phys, u32 pitch_bytes) noexcept {
        keel::discard(fb_phys);
        keel::discard(pitch_bytes);
        display_flush_full();
        return Error::ok();
    }
    [[nodiscard]] virtual Error wait_vblank() noexcept {
        return Error::ok();
    }
    virtual void display_set_cursor_image(const u32* bgra64x64,
                                          u32 hot_x,
                                          u32 hot_y,
                                          u32 x,
                                          u32 y,
                                          bool visible) noexcept {
        keel::discard(bgra64x64);
        keel::discard(hot_x);
        keel::discard(hot_y);
        keel::discard(x);
        keel::discard(y);
        keel::discard(visible);
    }
    virtual void display_move_cursor(u32 x, u32 y, bool visible = true) noexcept {
        keel::discard(x);
        keel::discard(y);
        keel::discard(visible);
    }
    [[nodiscard]] virtual bool read_edid(EdidInfo& out) const noexcept {
        keel::discard(out);
        return false;
    }
    [[nodiscard]] virtual bool poll_resize(PageBitmapAllocator& pages,
                                           bool defer_old_res_unref,
                                           u32& out_old_res_id) noexcept {
        keel::discard(pages);
        keel::discard(defer_old_res_unref);
        out_old_res_id = 0u;
        return false;
    }
    [[nodiscard]] virtual u8 display_backlight_percent() const noexcept { return 100u; }
    [[nodiscard]] virtual Error display_set_backlight_percent(u8 percent) noexcept {
        keel::discard(percent);
        return Error{ErrorCode::NotSupported, 0};
    }
};

/// Abstract OpenGL ES 3.0 backend interface implemented by VirGL, Intel EU,
/// Raspberry Pi V3D, and ARM Mali Bifrost/Valhall drivers.
class GlEs3Driver {
public:
    using ProcAddressFn = void* (*)(const char* proc_name);

    virtual ~GlEs3Driver() noexcept = default;

    [[nodiscard]] virtual GpuBackendKind backend_kind() const noexcept = 0;
    [[nodiscard]] virtual StringRef backend_name() const noexcept = 0;
    [[nodiscard]] virtual bool gles_is_initialized() const noexcept = 0;
    virtual void gles_make_current() noexcept = 0;
    [[nodiscard]] virtual void* resolve_proc(const char* proc_name) const noexcept = 0;
    [[nodiscard]] virtual ProcAddressFn gles_proc_address_fn() const noexcept = 0;
    virtual void gles_flush() noexcept = 0;
    virtual void gles_swap_buffers() noexcept = 0;
    virtual void gles_set_vsync(bool enabled) noexcept {
        keel::discard(enabled);
    }
    [[nodiscard]] virtual Error gles_readback_scanout() noexcept {
        return Error::ok();
    }
    [[nodiscard]] virtual Error resize_default_framebuffer(u32 old_res_id, u32 new_w, u32 new_h) noexcept = 0;
};

/// Register/MMIO I/O abstraction so hardware GPU drivers run identically on
/// bare-metal volatile MMIO and deterministic host `MockMmioSpace` test fixtures.
class GpuMmioIo {
public:
    virtual ~GpuMmioIo() noexcept = default;

    [[nodiscard]] virtual u32 read32(usize offset) const noexcept = 0;
    virtual void write32(usize offset, u32 value) noexcept = 0;
    [[nodiscard]] virtual u64 read64(usize offset) const noexcept {
        const u64 lo = as<u64>(read32(offset));
        const u64 hi = as<u64>(read32(offset + 4u));
        return lo | (hi << 32);
    }
    virtual void write64(usize offset, u64 value) noexcept {
        write32(offset, as<u32>(value & 0xFFFFFFFFULL));
        write32(offset + 4u, as<u32>(value >> 32));
    }
    [[nodiscard]] virtual u16 read16(usize offset) const noexcept {
        const u32 v = read32(offset & ~usize{3});
        return ((offset & 2u) != 0u) ? as<u16>(v >> 16) : as<u16>(v & 0xFFFFu);
    }
    virtual void write16(usize offset, u16 value) noexcept {
        const usize aligned = offset & ~usize{3};
        const u32 cur = read32(aligned);
        if ((offset & 2u) != 0u) {
            write32(aligned, (cur & 0x0000FFFFu) | (as<u32>(value) << 16));
        } else {
            write32(aligned, (cur & 0xFFFF0000u) | as<u32>(value));
        }
    }
    [[nodiscard]] virtual u8 read8(usize offset) const noexcept {
        const u32 w = read32(offset & ~usize{3});
        return as<u8>((w >> ((offset & usize{3}) * 8u)) & 0xFFu);
    }
    virtual void write8(usize offset, u8 value) noexcept {
        const usize aligned = offset & ~usize{3};
        const u32 shift = as<u32>((offset & usize{3}) * 8u);
        const u32 w = (read32(aligned) & ~(0xFFu << shift)) | (as<u32>(value) << shift);
        write32(aligned, w);
    }
    virtual void udelay(u32 usec) const noexcept {
        keel::discard(usec);
    }
    [[nodiscard]] virtual usize window_size() const noexcept { return 0u; }
};

/// Non-owning volatile MMIO view for bare-metal BAR / SoC register blocks.
class LiveMmioIo final : public GpuMmioIo {
public:
    constexpr LiveMmioIo() noexcept = default;
    constexpr LiveMmioIo(u8* base, usize size) noexcept : m_base(base), m_size(size) {}

    [[nodiscard]] bool is_valid() const noexcept { return m_base != nullptr && m_size > 0u; }
    [[nodiscard]] u8* base() const noexcept { return m_base; }

    [[nodiscard]] u32 read32(usize offset) const noexcept override {
        if (!m_base || offset + 4u > m_size) return 0u;
        return *reinterpret_cast<const volatile u32*>(m_base + offset);
    }
    void write32(usize offset, u32 value) noexcept override {
        if (!m_base || offset + 4u > m_size) return;
        *reinterpret_cast<volatile u32*>(m_base + offset) = value;
    }
    [[nodiscard]] u16 read16(usize offset) const noexcept override {
        if (!m_base || offset + 2u > m_size) return 0u;
        return *reinterpret_cast<const volatile u16*>(m_base + offset);
    }
    void write16(usize offset, u16 value) noexcept override {
        if (!m_base || offset + 2u > m_size) return;
        *reinterpret_cast<volatile u16*>(m_base + offset) = value;
    }
    [[nodiscard]] u8 read8(usize offset) const noexcept override {
        if (!m_base || offset >= m_size) return 0u;
        return *reinterpret_cast<const volatile u8*>(m_base + offset);
    }
    void write8(usize offset, u8 value) noexcept override {
        if (!m_base || offset >= m_size) return;
        *reinterpret_cast<volatile u8*>(m_base + offset) = value;
    }
    void udelay(u32 usec) const noexcept override;
    [[nodiscard]] usize window_size() const noexcept override { return m_size; }

private:
    u8* m_base = nullptr;
    usize m_size = 0u;
};

/// Software fallback `DisplayDriver` wrapping a linear UEFI GOP / firmware framebuffer.
class UefiGopDisplayDriver final : public DisplayDriver {
public:
    UefiGopDisplayDriver() noexcept = default;
    UefiGopDisplayDriver(const FramebufferInfo& info, MutByteRef vram_wc) noexcept
        : m_fb(info), m_vram(vram_wc) {}

    void bind(const FramebufferInfo& info, MutByteRef vram_wc) noexcept {
        m_fb = info;
        m_vram = vram_wc;
    }

    [[nodiscard]] GpuBackendKind backend_kind() const noexcept override { return GpuBackendKind::UefiGop; }
    [[nodiscard]] StringRef backend_name() const noexcept override { return "uefi-gop"; }
    [[nodiscard]] DisplayCaps display_caps() const noexcept override {
        return DisplayCaps{false, false, false, false, false, m_fb.width, m_fb.height};
    }
    [[nodiscard]] u32 display_width() const noexcept override { return m_fb.width; }
    [[nodiscard]] u32 display_height() const noexcept override { return m_fb.height; }
    [[nodiscard]] const FramebufferInfo& display_fb_info() const noexcept override { return m_fb; }
    [[nodiscard]] MutByteRef display_scanout_bytes() noexcept override { return m_vram; }
    [[nodiscard]] ByteRef display_scanout_bytes() const noexcept override {
        return ByteRef(m_vram.data(), m_vram.size());
    }
    void display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept override {
        keel::discard(x);
        keel::discard(y);
        keel::discard(w);
        keel::discard(h);
    }

private:
    FramebufferInfo m_fb{};
    MutByteRef m_vram{};
};

/// Copies a clamped dirty rectangle between two linear BGRA8888/XRGB8888 scanout buffers.
void copy_dirty_rect_bgra32(MutByteRef dst,
                            ByteRef src,
                            u32 width,
                            u32 height,
                            u32 pitch_bytes,
                            u32 x,
                            u32 y,
                            u32 w,
                            u32 h) noexcept;

/// Returns the canonical 76-entry GLES 3.0 procedure table required across all backends.
[[nodiscard]] ArrayRef<StringRef> required_gles3_proc_names() noexcept;

/// Checks that every procedure in `required_gles3_proc_names()` resolves to a non-null pointer.
[[nodiscard]] bool verify_gles3_proc_table(GlEs3Driver::ProcAddressFn fn,
                                           StringRef* out_missing_name = nullptr) noexcept;

} // namespace keel::bare
