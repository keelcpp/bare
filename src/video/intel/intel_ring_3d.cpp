#include "keel/bare/intel_gpu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// MI & 3D command headers (Intel PRM)
constexpr u32 kMiNoop = 0x00000000u;
constexpr u32 kMiBatchBufferEnd = 0x05000000u;
constexpr u32 kMiBatchBufferStart = 0x18800101u; // PPGTT + len(3 dwords)

constexpr u32 kPipelineSelect3d = 0x69040000u; // PIPELINE_SELECT | 3D
constexpr u32 kStateBaseAddress = 0x61010014u; // 22 dwords (Gen9/Gen12)
constexpr u32 k3dStateUrbVs = 0x78300000u;
constexpr u32 k3dStateUrbHs = 0x78310000u;
constexpr u32 k3dStateUrbDs = 0x78320000u;
constexpr u32 k3dStateUrbGs = 0x78330000u;
constexpr u32 k3dStateVs = 0x78100007u;
constexpr u32 k3dStateHs = 0x781B0005u;
constexpr u32 k3dStateTe = 0x781C0002u;
constexpr u32 k3dStateDs = 0x781D0009u;
constexpr u32 k3dStateGs = 0x78110008u;
constexpr u32 k3dStateClip = 0x78120002u;
constexpr u32 k3dStateSf = 0x78130002u;
constexpr u32 k3dStateSbe = 0x781F0004u;
constexpr u32 k3dStateWm = 0x78140000u;
constexpr u32 k3dStatePs = 0x7820000Au;
constexpr u32 k3dStatePsExtra = 0x784F0000u;
constexpr u32 k3dStatePsBlend = 0x784D0000u;
constexpr u32 k3dStateBlendPtrs = 0x78240000u;
constexpr u32 k3dStateCcPtrs = 0x780E0000u;
constexpr u32 k3dStateScissorPtrs = 0x780F0000u;
constexpr u32 k3dStateWmDepthStencil = 0x784E0001u;
constexpr u32 k3dStateBtPtrsPs = 0x782A0000u;
constexpr u32 k3dStateSampPtrsPs = 0x782F0000u;
constexpr u32 k3dStateConstantVs = 0x78150009u;
constexpr u32 k3dStateConstantPs = 0x78170009u;
constexpr u32 k3dStateIndexBuffer = 0x780A0003u;
constexpr u32 k3dStateVertexBuffers = 0x78080000u;
constexpr u32 k3dStateVertexElements = 0x78090000u;
constexpr u32 k3dStateVfInstancing = 0x78490001u;
constexpr u32 k3dPrimitive = 0x7B000005u;
constexpr u32 kPipeControl = 0x7A000004u;

// Engine Execlist MMIO offsets relative to engine base (`RCS0 = 0x02000`, `BCS0 = 0x22000`)
constexpr usize kElspGen9 = 0x230u;
constexpr usize kExeclistSubmitPortGen12 = 0x510u;
constexpr usize kExeclistControlGen12 = 0x550u;
constexpr usize kRingSizeBytes = 16u * 1024u; // 4 pages
constexpr usize kCtxImagePages = 20u;         // 80 KiB LRCA context state image

} // namespace

Error IntelGpuDevice::init_engine_lrca(PageBitmapAllocator& pages, EngineLrca& eng, u32 mmio_base) noexcept {
    destroy_engine_lrca(eng);
    eng.mmio_base = mmio_base;

    auto hws_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto ring_r = DmaBuffer::alloc(pages, kRingSizeBytes / kPageSize, 1u);
    auto ctx_r = DmaBuffer::alloc(pages, kCtxImagePages, 1u);
    if (hws_r.is_err() || ring_r.is_err() || ctx_r.is_err()) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u64 hws_g = m_ggtt.alloc_pages(1u);
    const u64 ring_g = m_ggtt.alloc_pages(kRingSizeBytes / kPageSize);
    const u64 ctx_g = m_ggtt.alloc_pages(kCtxImagePages);
    if (hws_g == 0u || ring_g == 0u || ctx_g == 0u) {
        if (hws_g) m_ggtt.free_pages(hws_g, 1u);
        if (ring_g) m_ggtt.free_pages(ring_g, kRingSizeBytes / kPageSize);
        if (ctx_g) m_ggtt.free_pages(ctx_g, kCtxImagePages);
        return Error{ErrorCode::OutOfRange, 0};
    }

    if (m_ggtt.map_pages(hws_g, hws_r.value().phys(), 1u, true).is_err() ||
        m_ggtt.map_pages(ring_g, ring_r.value().phys(), kRingSizeBytes / kPageSize, false).is_err() ||
        m_ggtt.map_pages(ctx_g, ctx_r.value().phys(), kCtxImagePages, true).is_err()) {
        m_ggtt.free_pages(hws_g, 1u);
        m_ggtt.free_pages(ring_g, kRingSizeBytes / kPageSize);
        m_ggtt.free_pages(ctx_g, kCtxImagePages);
        return Error{ErrorCode::IoError, 0};
    }

    eng.hws_dma = keel::move(hws_r.value());
    eng.ring_dma = keel::move(ring_r.value());
    eng.ctx_dma = keel::move(ctx_r.value());
    eng.hws_ggtt = hws_g;
    eng.ring_ggtt = ring_g;
    eng.ctx_ggtt = ctx_g;
    eng.ring_tail = 0u;
    eng.submit_count = 0u;
    eng.last_fence = 0u;

    // Populate initial LRCA context header (RING_HEAD/TAIL/START/CTL + PPGTT PML4 root)
    u32* ctx_dw = reinterpret_cast<u32*>(eng.ctx_dma.virt() + kPageSize);
    ctx_dw[0x00] = kMiNoop;
    ctx_dw[0x01] = 0x11001011u; // LRI 9 registers
    ctx_dw[0x02] = mmio_base + 0x244u; // CTX_CTRL
    ctx_dw[0x03] = 0x00090009u;        // Inhibit sync + Engine ctx restore
    ctx_dw[0x04] = mmio_base + 0x034u; // RING_HEAD
    ctx_dw[0x05] = 0u;
    ctx_dw[0x06] = mmio_base + 0x030u; // RING_TAIL
    ctx_dw[0x07] = 0u;
    ctx_dw[0x08] = mmio_base + 0x038u; // RING_START
    ctx_dw[0x09] = as<u32>(ring_g & ~0xFFFULL);
    ctx_dw[0x0A] = mmio_base + 0x03Cu; // RING_CTL
    ctx_dw[0x0B] = as<u32>(((kRingSizeBytes - kPageSize) & 0x1FF000u) | 1u);
    ctx_dw[0x0C] = mmio_base + 0x270u; // PDP0_UDW (PML4 high)
    ctx_dw[0x0D] = as<u32>(m_ppgtt.pml4_phys() >> 32);
    ctx_dw[0x0E] = mmio_base + 0x274u; // PDP0_LDW (PML4 low)
    ctx_dw[0x0F] = as<u32>(m_ppgtt.pml4_phys() & 0xFFFFFFFFULL);

    eng.ready = true;
    return Error::ok();
}

void IntelGpuDevice::destroy_engine_lrca(EngineLrca& eng) noexcept {
    if (eng.hws_ggtt != 0u) {
        m_ggtt.unmap_pages(eng.hws_ggtt, 1u);
        m_ggtt.free_pages(eng.hws_ggtt, 1u);
        eng.hws_ggtt = 0u;
    }
    if (eng.ring_ggtt != 0u) {
        const usize rp = kRingSizeBytes / kPageSize;
        m_ggtt.unmap_pages(eng.ring_ggtt, rp);
        m_ggtt.free_pages(eng.ring_ggtt, rp);
        eng.ring_ggtt = 0u;
    }
    if (eng.ctx_ggtt != 0u) {
        m_ggtt.unmap_pages(eng.ctx_ggtt, kCtxImagePages);
        m_ggtt.free_pages(eng.ctx_ggtt, kCtxImagePages);
        eng.ctx_ggtt = 0u;
    }
    eng.hws_dma.reset();
    eng.ring_dma.reset();
    eng.ctx_dma.reset();
    eng.ring_tail = 0u;
    eng.ready = false;
}

Error IntelGpuDevice::submit_batch_buffer(u64 batch_gpu_va, u32 batch_bytes, bool is_blitter) noexcept {
    keel::discard(batch_bytes);
    if (!m_initialized || !m_3d_ready || !m_mmio) {
        return Error{ErrorCode::NotSupported, 0};
    }
    EngineLrca& eng = is_blitter ? m_bcs0 : m_rcs0;
    if (!eng.ready) return Error{ErrorCode::InvalidArgument, 0};

    // Wrap ring tail if approaching end
    if (eng.ring_tail + 32u >= as<u32>(kRingSizeBytes)) {
        eng.ring_tail = 0u;
    }
    u32* ring = reinterpret_cast<u32*>(eng.ring_dma.virt() + eng.ring_tail);
    ring[0] = kMiBatchBufferStart;
    ring[1] = as<u32>(batch_gpu_va & 0xFFFFFFFFULL);
    ring[2] = as<u32>(batch_gpu_va >> 32);
    ring[3] = kMiNoop;
    eng.ring_tail += 16u;

    // Update RING_TAIL inside LRCA context image
    u32* ctx_dw = reinterpret_cast<u32*>(eng.ctx_dma.virt() + kPageSize);
    ctx_dw[0x07] = eng.ring_tail;

    // Build 64-bit Execlist Context Descriptor (valid | legacy_48b_ppgtt | lrca_ggtt)
    const u64 el_desc = (eng.ctx_ggtt & ~0xFFFULL) | (1ULL << 0) | (1ULL << 3) | (1ULL << 5);
    if (m_sku.gen == IntelGen::Gen12) {
        m_mmio->write32(eng.mmio_base + kExeclistSubmitPortGen12, as<u32>(el_desc & 0xFFFFFFFFULL));
        m_mmio->write32(eng.mmio_base + kExeclistSubmitPortGen12 + 4u, as<u32>(el_desc >> 32));
        m_mmio->write32(eng.mmio_base + kExeclistControlGen12, 1u); // load submit port
    } else {
        // Gen9 / Gen11 ELSP accepts high dword then low dword (4 writes for 2 slots, slot 1 empty)
        m_mmio->write32(eng.mmio_base + kElspGen9, 0u);
        m_mmio->write32(eng.mmio_base + kElspGen9, 0u);
        m_mmio->write32(eng.mmio_base + kElspGen9, as<u32>(el_desc >> 32));
        m_mmio->write32(eng.mmio_base + kElspGen9, as<u32>(el_desc & 0xFFFFFFFFULL));
    }

    ++eng.submit_count;
    eng.last_fence = as<u64>(eng.submit_count);
    return Error::ok();
}

void build_intel_3d_batch(Array<u32>& out_dwords,
                          IntelGen gen,
                          const Intel3dBatchState& st) noexcept {
    // 1. PIPELINE_SELECT (3D)
    out_dwords.push_back(kPipelineSelect3d | ((gen == IntelGen::Gen12) ? (1u << 8) : 0u));

    // 2. STATE_BASE_ADDRESS (General/Surface/Dynamic/Indirect/Instruction bases)
    out_dwords.push_back(kStateBaseAddress);
    out_dwords.push_back(1u); out_dwords.push_back(0u); // General base
    out_dwords.push_back(0u); // Stateless data port MOCS
    out_dwords.push_back(as<u32>(st.surface_state_base & ~0xFFFULL) | 1u);
    out_dwords.push_back(as<u32>(st.surface_state_base >> 32));
    out_dwords.push_back(as<u32>(st.dynamic_state_base & ~0xFFFULL) | 1u);
    out_dwords.push_back(as<u32>(st.dynamic_state_base >> 32));
    out_dwords.push_back(1u); out_dwords.push_back(0u); // Indirect obj base
    out_dwords.push_back(as<u32>(st.instruction_base & ~0xFFFULL) | 1u);
    out_dwords.push_back(as<u32>(st.instruction_base >> 32));
    out_dwords.push_back(0xFFFFF001u); // General state size
    out_dwords.push_back(0xFFFFF001u); // Dynamic state size
    out_dwords.push_back(0xFFFFF001u); // Indirect state size
    out_dwords.push_back(0xFFFFF001u); // Instruction state size
    out_dwords.push_back(0u); out_dwords.push_back(0u); // Bindless surface state
    out_dwords.push_back(0u); out_dwords.push_back(0u); // Bindless sampler state
    out_dwords.push_back(0u); out_dwords.push_back(0u);

    // 3. URB partitioning
    out_dwords.push_back(k3dStateUrbVs); out_dwords.push_back((st.urb_vs_entries & 0xFFFFu) | (1u << 16));
    out_dwords.push_back(k3dStateUrbHs); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateUrbDs); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateUrbGs); out_dwords.push_back(0u);

    // 4. VS / disabled HS,TE,DS,GS
    out_dwords.push_back(k3dStateVs);
    out_dwords.push_back(as<u32>(st.vs_kernel_offset & ~0x3FULL));
    out_dwords.push_back(as<u32>(st.vs_kernel_offset >> 32));
    out_dwords.push_back(0u);
    out_dwords.push_back((st.vs_grf_count & 0x3Fu) << 16);
    out_dwords.push_back(0u);
    out_dwords.push_back(0u);
    out_dwords.push_back(1u); // VS Enable
    out_dwords.push_back(0u);

    out_dwords.push_back(k3dStateHs); for (u32 i = 0u; i < 6u; ++i) out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateTe); out_dwords.push_back(0u); out_dwords.push_back(0u); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateDs); for (u32 i = 0u; i < 10u; ++i) out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateGs); for (u32 i = 0u; i < 9u; ++i) out_dwords.push_back(0u);

    // 5. CLIP / SF / SBE / WM / PS / PS_EXTRA / PS_BLEND
    out_dwords.push_back(k3dStateClip); out_dwords.push_back(0u); out_dwords.push_back(1u << 31); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateSf);
    out_dwords.push_back(st.scissor_enable ? (1u << 11) : 0u);
    out_dwords.push_back(0u); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStateSbe);
    out_dwords.push_back((1u << 28) | (1u << 11) | (1u << 1));
    out_dwords.push_back(0u); out_dwords.push_back(0u); out_dwords.push_back(0u); out_dwords.push_back(0u);

    out_dwords.push_back(k3dStateWm); out_dwords.push_back(0u);
    out_dwords.push_back(k3dStatePs);
    out_dwords.push_back(as<u32>(st.ps_kernel_offset & ~0x3FULL));
    out_dwords.push_back(as<u32>(st.ps_kernel_offset >> 32));
    out_dwords.push_back(0u);
    out_dwords.push_back(0u);
    out_dwords.push_back(0u);
    out_dwords.push_back((st.ps_simd_width == 16u) ? (1u << 1) : (1u << 0));
    out_dwords.push_back((st.ps_grf_count & 0x7Fu) << 16);
    out_dwords.push_back(0u); out_dwords.push_back(0u); out_dwords.push_back(0u); out_dwords.push_back(0u);

    out_dwords.push_back(k3dStatePsExtra);
    out_dwords.push_back((1u << 31) | (st.ps_uses_kill ? (1u << 22) : 0u));

    out_dwords.push_back(k3dStatePsBlend);
    out_dwords.push_back((st.blend_enable ? (1u << 29) : 0u) | (1u << 31));

    // 6. State pointers (Blend, ColorCalc, Scissor, DepthStencil, Binding Table, Sampler, Constants)
    out_dwords.push_back(k3dStateBlendPtrs); out_dwords.push_back((st.blend_state_offset & ~0x3Fu) | 1u);
    out_dwords.push_back(k3dStateCcPtrs); out_dwords.push_back((st.cc_state_offset & ~0x3Fu) | 1u);
    if (st.scissor_enable) {
        out_dwords.push_back(k3dStateScissorPtrs);
        out_dwords.push_back(st.scissor_state_offset & ~0x1Fu);
    }
    out_dwords.push_back(k3dStateWmDepthStencil);
    out_dwords.push_back((st.depth_test ? (1u << 1) : 0u) |
                         (st.depth_write ? (1u << 0) : 0u) |
                         ((st.depth_func & 0x7u) << 27u));
    out_dwords.push_back((st.stencil_test ? (1u << 31) : 0u) |
                         ((st.stencil_func & 0x7u) << 28u) |
                         ((st.stencil_read_mask & 0xFFu) << 8u) |
                         (st.stencil_write_mask & 0xFFu));
    out_dwords.push_back(k3dStateBtPtrsPs); out_dwords.push_back(st.binding_table_offset & ~0x1Fu);
    out_dwords.push_back(k3dStateSampPtrsPs); out_dwords.push_back(st.sampler_state_offset & ~0x1Fu);

    if (st.vs_const_va != 0u && st.vs_const_len > 0u) {
        out_dwords.push_back(k3dStateConstantVs);
        out_dwords.push_back(st.vs_const_len & 0xFFFFu);
        out_dwords.push_back(0u);
        out_dwords.push_back(as<u32>(st.vs_const_va & 0xFFFFFFE0ULL));
        out_dwords.push_back(as<u32>(st.vs_const_va >> 32));
        for (u32 k = 0u; k < 6u; ++k) out_dwords.push_back(0u);
    }
    if (st.ps_const_va != 0u && st.ps_const_len > 0u) {
        out_dwords.push_back(k3dStateConstantPs);
        out_dwords.push_back(st.ps_const_len & 0xFFFFu);
        out_dwords.push_back(0u);
        out_dwords.push_back(as<u32>(st.ps_const_va & 0xFFFFFFE0ULL));
        out_dwords.push_back(as<u32>(st.ps_const_va >> 32));
        for (u32 k = 0u; k < 6u; ++k) out_dwords.push_back(0u);
    }

    // 7. Vertex Buffers / Elements / Instancing
    if (st.vertex_buffer_count > 0u) {
        const u32 vb_cnt = (st.vertex_buffer_count <= 8u) ? st.vertex_buffer_count : 8u;
        const u32 vb_len = vb_cnt * 4u - 1u;
        out_dwords.push_back(k3dStateVertexBuffers | (vb_len & 0xFFu));
        for (u32 i = 0u; i < vb_cnt; ++i) {
            out_dwords.push_back((i << 26u) | (st.vertex_buffer_stride[i] & 0x0FFFu));
            out_dwords.push_back(as<u32>(st.vertex_buffer_va[i] & 0xFFFFFFFFULL));
            out_dwords.push_back(as<u32>(st.vertex_buffer_va[i] >> 32));
            out_dwords.push_back(st.vertex_buffer_size[i]);
        }
    }
    if (st.vertex_elem_count > 0u) {
        const u32 ve_cnt = (st.vertex_elem_count <= 8u) ? st.vertex_elem_count : 8u;
        const u32 ve_len = ve_cnt * 2u - 1u;
        out_dwords.push_back(k3dStateVertexElements | (ve_len & 0xFFu));
        for (u32 i = 0u; i < ve_cnt; ++i) {
            out_dwords.push_back((st.vertex_elem_buf[i] << 26u) | (1u << 25u) |
                                 ((st.vertex_elem_fmt[i] & 0x1FFu) << 16u) |
                                 (st.vertex_elem_off[i] & 0x0FFFu));
            out_dwords.push_back(0x11110000u);
        }
        for (u32 i = 0u; i < ve_cnt; ++i) {
            out_dwords.push_back(k3dStateVfInstancing);
            out_dwords.push_back((i & 0x1Fu) | ((st.vertex_elem_div[i] > 0u) ? (1u << 8) : 0u));
            out_dwords.push_back(st.vertex_elem_div[i]);
        }
    }

    if (st.has_index_buffer && st.index_buffer_va != 0u) {
        out_dwords.push_back(k3dStateIndexBuffer);
        out_dwords.push_back((st.index_format & 0x3u) << 8u);
        out_dwords.push_back(as<u32>(st.index_buffer_va & 0xFFFFFFFFULL));
        out_dwords.push_back(as<u32>(st.index_buffer_va >> 32));
        out_dwords.push_back(st.index_buffer_size);
    }

    // 8. 3DPRIMITIVE
    out_dwords.push_back(k3dPrimitive);
    out_dwords.push_back((st.prim_topology & 0x3Fu) | (st.has_index_buffer ? (1u << 8u) : 0u));
    out_dwords.push_back(st.vertex_count);
    out_dwords.push_back(st.start_vertex);
    out_dwords.push_back((st.instance_count > 0u) ? st.instance_count : 1u);
    out_dwords.push_back(0u);
    out_dwords.push_back(0u);

    // 9. PIPE_CONTROL with QWord fence writeback + cache flush
    if (st.fence_gpu_va != 0u) {
        out_dwords.push_back(kPipeControl);
        out_dwords.push_back((1u << 12) | (1u << 20) | (2u << 14)); // RT flush + CS stall + WriteImm QWord
        out_dwords.push_back(as<u32>(st.fence_gpu_va & 0xFFFFFFF8ULL));
        out_dwords.push_back(as<u32>(st.fence_gpu_va >> 32));
        out_dwords.push_back(as<u32>(st.fence_value & 0xFFFFFFFFULL));
        out_dwords.push_back(as<u32>(st.fence_value >> 32));
    }

    // 10. MI_BATCH_BUFFER_END
    out_dwords.push_back(kMiBatchBufferEnd);
    if ((out_dwords.size() & 1u) != 0u) {
        out_dwords.push_back(kMiNoop);
    }
}

} // namespace keel::bare
