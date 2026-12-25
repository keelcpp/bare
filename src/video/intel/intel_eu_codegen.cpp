#include "keel/bare/intel_gpu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// Intel GEN EU canonical opcodes (Gen9 / Gen11 base)
constexpr u8 kEuOpMov = 0x01u;
constexpr u8 kEuOpSel = 0x02u;
constexpr u8 kEuOpNot = 0x04u;
constexpr u8 kEuOpAnd = 0x05u;
constexpr u8 kEuOpOr = 0x06u;
constexpr u8 kEuOpXor = 0x07u;
constexpr u8 kEuOpShr = 0x08u;
constexpr u8 kEuOpShl = 0x09u;
constexpr u8 kEuOpCmp = 0x10u;
constexpr u8 kEuOpIf = 0x22u;
constexpr u8 kEuOpElse = 0x24u;
constexpr u8 kEuOpEndIf = 0x25u;
constexpr u8 kEuOpWhile = 0x27u;
constexpr u8 kEuOpBreak = 0x28u;
constexpr u8 kEuOpCont = 0x29u;
constexpr u8 kEuOpSend = 0x31u;
constexpr u8 kEuOpMath = 0x38u;
constexpr u8 kEuOpAdd = 0x40u;
constexpr u8 kEuOpMul = 0x41u;
constexpr u8 kEuOpFrc = 0x43u;
constexpr u8 kEuOpRndd = 0x45u;
constexpr u8 kEuOpMad = 0x4Bu;
constexpr u8 kEuOpPln = 0x5Au;

// Register files (DW1)
constexpr u8 kRfArf = 0u;
constexpr u8 kRfGrf = 1u;
constexpr u8 kRfImm = 3u;

// Register types (DW1)
constexpr u8 kTypeUd = 0u;
constexpr u8 kTypeD = 1u;
constexpr u8 kTypeF = 7u;

// Conditional modifiers (DW0[27:24])
constexpr u8 kCondNone = 0u;
constexpr u8 kCondZ = 1u;  // EQ
constexpr u8 kCondNz = 2u; // NE
constexpr u8 kCondG = 3u;  // GT
constexpr u8 kCondGe = 4u; // GE
constexpr u8 kCondL = 5u;  // LT
constexpr u8 kCondLe = 6u; // LE

// Extended math function codes (DW0[27:24] when opcode == MATH)
constexpr u8 kMathInv = 0x01u;
constexpr u8 kMathLog = 0x02u;
constexpr u8 kMathExp = 0x03u;
constexpr u8 kMathSqrt = 0x04u;
constexpr u8 kMathRsq = 0x05u;
constexpr u8 kMathSin = 0x06u;
constexpr u8 kMathCos = 0x07u;

// SFID targets for SEND (DW0[27:24] when opcode == SEND)
constexpr u8 kSfidSampler = 0x02u;
constexpr u8 kSfidRenderTarget = 0x05u;
constexpr u8 kSfidUrb = 0x06u;

// Gen12 Xe remapped opcodes
[[nodiscard]] constexpr u8 encode_opcode(u8 canonical_op, IntelGen gen) noexcept {
    if (gen == IntelGen::Gen12) {
        switch (canonical_op) {
            case kEuOpMov: return 0x61u;
            case kEuOpSel: return 0x62u;
            case kEuOpNot: return 0x64u;
            case kEuOpAnd: return 0x65u;
            case kEuOpOr:  return 0x66u;
            case kEuOpXor: return 0x67u;
            case kEuOpShr: return 0x68u;
            case kEuOpShl: return 0x69u;
            case kEuOpCmp: return 0x70u;
            case kEuOpMad: return 0x5Bu;
            default: break;
        }
    }
    return canonical_op;
}

[[nodiscard]] constexpr u8 decode_canonical_opcode(u8 op, IntelGen gen) noexcept {
    if (gen == IntelGen::Gen12) {
        switch (op) {
            case 0x61u: return kEuOpMov;
            case 0x62u: return kEuOpSel;
            case 0x64u: return kEuOpNot;
            case 0x65u: return kEuOpAnd;
            case 0x66u: return kEuOpOr;
            case 0x67u: return kEuOpXor;
            case 0x68u: return kEuOpShr;
            case 0x69u: return kEuOpShl;
            case 0x70u: return kEuOpCmp;
            case 0x5Bu: return kEuOpMad;
            default: break;
        }
    }
    return op;
}

[[nodiscard]] constexpr bool is_valid_canonical_opcode(u8 op) noexcept {
    switch (op) {
        case kEuOpMov:
        case kEuOpSel:
        case kEuOpNot:
        case kEuOpAnd:
        case kEuOpOr:
        case kEuOpXor:
        case kEuOpShr:
        case kEuOpShl:
        case kEuOpCmp:
        case kEuOpIf:
        case kEuOpElse:
        case kEuOpEndIf:
        case kEuOpWhile:
        case kEuOpBreak:
        case kEuOpCont:
        case kEuOpSend:
        case kEuOpMath:
        case kEuOpAdd:
        case kEuOpMul:
        case kEuOpFrc:
        case kEuOpRndd:
        case kEuOpMad:
        case kEuOpPln:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] constexpr u32 make_send_desc(u8 bti,
                                           u8 sampler,
                                           u8 msg_type,
                                           bool header_present,
                                           u8 rlen,
                                           u8 mlen,
                                           bool eot) noexcept {
    return as<u32>(bti) |
           (as<u32>(sampler & 0x0Fu) << 8u) |
           (as<u32>(msg_type & 0x1Fu) << 12u) |
           (header_present ? (1u << 19u) : 0u) |
           (as<u32>(rlen & 0x1Fu) << 20u) |
           (as<u32>(mlen & 0x0Fu) << 25u) |
           (eot ? (1u << 31u) : 0u);
}

// Gen12 SWSB annotation packed in DW0[15:8]:
//   bits [7:6] = 00 RegDist, 01 SBID.set, 10 SBID.dst (wait)
//   bits [5:0] = dist (1..7) or sbid (0..15)
[[nodiscard]] constexpr u8 make_swsb_regdist(u8 dist) noexcept {
    const u8 d = (dist == 0u) ? 1u : ((dist > 7u) ? 7u : dist);
    return as<u8>(d & 0x3Fu);
}

[[nodiscard]] constexpr u8 make_swsb_sbid_set(u8 sbid) noexcept {
    return as<u8>(0x40u | (sbid & 0x0Fu));
}

[[nodiscard]] constexpr u8 make_swsb_sbid_dst(u8 sbid) noexcept {
    return as<u8>(0x80u | (sbid & 0x0Fu));
}

struct EuInst128 {
    u32 dw[4]{};
};

inline usize emit_eu(Array<u8>& code, const EuInst128& inst) noexcept {
    const usize off = code.size();
    code.resize(off + 16u, u8{0});
    mem_copy(code.data() + off, inst.dw, 16u);
    return off;
}

inline void patch_eu_jip_uip(Array<u8>& code, usize inst_off, i32 jip_bytes, i32 uip_bytes) noexcept {
    if (inst_off + 16u > code.size()) return;
    mem_copy(code.data() + inst_off + 8u, &jip_bytes, 4u);
    mem_copy(code.data() + inst_off + 12u, &uip_bytes, 4u);
}

inline void patch_eu_jip(Array<u8>& code, usize inst_off, i32 jip_bytes) noexcept {
    if (inst_off + 16u > code.size()) return;
    mem_copy(code.data() + inst_off + 8u, &jip_bytes, 4u);
}

struct SrcSpec {
    u8 rf = kRfGrf;
    u8 type = kTypeF;
    u8 reg = 0u;
    bool abs = false;
    bool neg = false;
    u32 imm = 0u;
};

struct DstSpec {
    u8 rf = kRfGrf;
    u8 type = kTypeF;
    u8 reg = 0u;
};

// Track per-GRF last writer for real Gen12 SWSB RegDist & SBID scoreboard waits.
struct SwsbTracker {
    u32 seq = 1u;
    u8 next_sbid = 1u;
    StaticArray<u32, 128> last_write_seq{};
    StaticArray<u8, 128> pending_sbid{};

    [[nodiscard]] u8 compute_tag(bool is_oo_writer, u8 dst_reg, u8 src0, u8 src1, u8 src2) noexcept {
        u8 wait_sbid = 0u;
        const u8 srcs[3]{src0, src1, src2};
        for (u8 s : srcs) {
            if (s < 128u && pending_sbid[s] != 0u) {
                wait_sbid = pending_sbid[s];
                pending_sbid[s] = 0u;
                break;
            }
        }
        u8 tag = 0u;
        if (is_oo_writer) {
            const u8 sbid = next_sbid;
            next_sbid = as<u8>((next_sbid % 15u) + 1u);
            if (dst_reg < 128u) pending_sbid[dst_reg] = sbid;
            tag = make_swsb_sbid_set(sbid);
        } else if (wait_sbid != 0u) {
            tag = make_swsb_sbid_dst(wait_sbid);
        } else {
            u32 min_dist = 7u;
            bool found = false;
            for (u8 s : srcs) {
                if (s < 128u && last_write_seq[s] != 0u && seq > last_write_seq[s]) {
                    const u32 d = seq - last_write_seq[s];
                    if (d < min_dist) {
                        min_dist = d;
                        found = true;
                    }
                }
            }
            tag = make_swsb_regdist(found ? as<u8>(min_dist) : 1u);
        }
        if (dst_reg < 128u) {
            last_write_seq[dst_reg] = seq;
            if (!is_oo_writer) pending_sbid[dst_reg] = 0u;
        }
        ++seq;
        return tag;
    }
};

inline EuInst128 pack_eu_alu(IntelGen gen,
                             u8 canonical_op,
                             u8 exec_size_log2,
                             DstSpec dst,
                             SrcSpec s0,
                             SrcSpec s1,
                             u8 cond_or_fc,
                             u8 pred_ctrl,
                             u8 swsb) noexcept {
    EuInst128 inst{};
    const u8 enc_op = encode_opcode(canonical_op, gen);
    inst.dw[0] = as<u32>(enc_op) |
                 (as<u32>(pred_ctrl & 0x0Fu) << 16u) |
                 (as<u32>(exec_size_log2 & 0x07u) << 21u) |
                 (as<u32>(cond_or_fc & 0x0Fu) << 24u);
    if (gen == IntelGen::Gen12) {
        inst.dw[0] |= (as<u32>(swsb != 0u ? swsb : make_swsb_regdist(1u)) << 8u);
    }
    inst.dw[1] = as<u32>(dst.rf & 0x03u) |
                 (as<u32>(dst.type & 0x07u) << 2u) |
                 (as<u32>(dst.reg & 0x7Fu) << 5u) |
                 (1u << 13u) | // HorzStride = 1
                 (as<u32>(s0.rf & 0x03u) << 16u) |
                 (as<u32>(s0.type & 0x07u) << 18u) |
                 (as<u32>(s1.rf & 0x03u) << 21u) |
                 (as<u32>(s1.type & 0x07u) << 23u);
    if (s0.rf == kRfImm) {
        inst.dw[2] = s0.imm;
    } else {
        // Region <8,8,1> encoded in bits [28:20]
        inst.dw[2] = (as<u32>(s0.reg & 0x7Fu) << 5u) |
                     (s0.abs ? (1u << 14u) : 0u) |
                     (s0.neg ? (1u << 15u) : 0u) |
                     (0x3u << 20u) | (0x3u << 24u);
    }
    if (s1.rf == kRfImm) {
        inst.dw[3] = s1.imm;
    } else {
        inst.dw[3] = (as<u32>(s1.reg & 0x7Fu) << 5u) |
                     (s1.abs ? (1u << 14u) : 0u) |
                     (s1.neg ? (1u << 15u) : 0u) |
                     (0x3u << 20u) | (0x3u << 24u);
    }
    return inst;
}

inline EuInst128 pack_eu_mad(IntelGen gen,
                             u8 exec_size_log2,
                             DstSpec dst,
                             u8 s0_reg,
                             u8 s1_reg,
                             u8 s2_reg,
                             u8 swsb) noexcept {
    EuInst128 inst{};
    const u8 enc_op = encode_opcode(kEuOpMad, gen);
    inst.dw[0] = as<u32>(enc_op) | (as<u32>(exec_size_log2 & 0x07u) << 21u);
    if (gen == IntelGen::Gen12) {
        inst.dw[0] |= (as<u32>(swsb != 0u ? swsb : make_swsb_regdist(1u)) << 8u);
    }
    inst.dw[1] = as<u32>(dst.rf & 0x03u) |
                 (as<u32>(dst.type & 0x07u) << 2u) |
                 (as<u32>(dst.reg & 0x7Fu) << 5u) |
                 (1u << 13u) |
                 (as<u32>(kRfGrf) << 16u) | (as<u32>(kTypeF) << 18u) |
                 (as<u32>(kRfGrf) << 21u) | (as<u32>(kTypeF) << 23u);
    inst.dw[2] = (as<u32>(s0_reg & 0x7Fu) << 5u) | (as<u32>(s1_reg & 0x7Fu) << 21u);
    inst.dw[3] = (as<u32>(s2_reg & 0x7Fu) << 5u);
    return inst;
}

inline EuInst128 pack_eu_cf(IntelGen gen, u8 canonical_op, u8 exec_size_log2, u8 swsb) noexcept {
    EuInst128 inst{};
    inst.dw[0] = as<u32>(canonical_op) | (as<u32>(exec_size_log2 & 0x07u) << 21u);
    if (gen == IntelGen::Gen12) {
        inst.dw[0] |= (as<u32>(swsb != 0u ? swsb : make_swsb_regdist(1u)) << 8u);
    }
    inst.dw[1] = (as<u32>(kRfArf) << 0u);
    return inst;
}

inline EuInst128 pack_eu_send(IntelGen gen,
                              u8 exec_size_log2,
                              u8 dst_reg,
                              u8 src0_reg,
                              u8 sfid,
                              u32 msg_desc,
                              u8 swsb) noexcept {
    EuInst128 inst{};
    inst.dw[0] = as<u32>(kEuOpSend) |
                 (as<u32>(exec_size_log2 & 0x07u) << 21u) |
                 (as<u32>(sfid & 0x0Fu) << 24u);
    if (gen == IntelGen::Gen12) {
        inst.dw[0] |= (as<u32>(swsb != 0u ? swsb : make_swsb_sbid_set(1u)) << 8u);
    }
    inst.dw[1] = as<u32>((dst_reg == 0u) ? kRfArf : kRfGrf) |
                 (as<u32>(kTypeF) << 2u) |
                 (as<u32>(dst_reg & 0x7Fu) << 5u) |
                 (as<u32>(kRfGrf) << 16u) |
                 (as<u32>(kTypeF) << 18u);
    inst.dw[2] = (as<u32>(src0_reg & 0x7Fu) << 5u);
    inst.dw[3] = msg_desc;
    return inst;
}

} // namespace

Result<IntelEuKernel> compile_intel_eu_shader(const GpuIrModule& ir, IntelGen gen) noexcept {
    if (gen == IntelGen::Unknown) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    GpuIrModule work{};
    work.stage = ir.stage;
    work.attribs.reserve(ir.attribs.size());
    for (const auto& a : ir.attribs) work.attribs.push_back(GpuIrAttribDecl{String::from(a.name.as_ref()), a.location, a.in_index, a.components});
    work.varyings.reserve(ir.varyings.size());
    for (const auto& v : ir.varyings) work.varyings.push_back(GpuIrVaryingDecl{String::from(v.name.as_ref()), v.reg_index, v.generic_slot, v.components, v.is_flat, v.is_int});
    work.uniforms.reserve(ir.uniforms.size());
    for (const auto& u : ir.uniforms) work.uniforms.push_back(GpuIrUniformDecl{String::from(u.name.as_ref()), u.slot, u.array_size, u.components, u.base, u.cols});
    work.insts.reserve(ir.insts.size());
    for (const auto& inst : ir.insts) work.insts.push_back(inst);
    work.vreg_types.reserve(ir.vreg_types.size());
    for (const auto& vt : ir.vreg_types) work.vreg_types.push_back(vt);
    work.const_vec4_count = ir.const_vec4_count;
    work.sampler_count = ir.sampler_count;
    work.out_color_count = ir.out_color_count;
    work.uses_vertex_id = ir.uses_vertex_id;
    work.uses_instance_id = ir.uses_instance_id;
    work.uses_frag_coord = ir.uses_frag_coord;
    work.uses_discard = ir.uses_discard;
    work.uses_derivatives = ir.uses_derivatives;
    work.uses_addr = ir.uses_addr;
    work.transcendentals_lowered = ir.transcendentals_lowered;
    work.scalarized = ir.scalarized;

    if (!work.transcendentals_lowered) {
        const Error lt_e = lower_transcendentals(work, false);
        if (lt_e.is_err()) return lt_e;
    }
    if (!work.scalarized) {
        const Error sc_e = scalarize_ir(work);
        if (sc_e.is_err()) return sc_e;
    }

    // Reserve: r0..r1 thread hdr, r2..r3 barycentrics/payload, r4..r15 push consts/attribs,
    // r16..r111 allocated temporaries, r112..r127 SEND message payloads/scratch.
    constexpr u32 kMaxAllocGrf = 96u;
    auto ra_r = analyze_liveness_and_alloc_regs(work, kMaxAllocGrf);
    if (ra_r.is_err()) return ra_r.error();
    const auto& ra = ra_r.value();

    auto grf_of = [&](u32 vreg) noexcept -> u8 {
        if (vreg == kGpuIrNoReg || as<usize>(vreg) >= ra.vreg_to_phys.size()) return 116u;
        const u32 p = ra.vreg_to_phys[vreg];
        if (p == kGpuIrNoReg) return 116u;
        return as<u8>(16u + (p % kMaxAllocGrf));
    };

    IntelEuKernel out{};
    out.gen = gen;
    out.stage = ir.stage;
    out.simd_width = (ir.stage == GpuShaderStage::Fragment && !ir.uses_discard) ? 16u : 8u;
    const u8 exec_log2 = (out.simd_width == 16u) ? 4u : 3u;
    out.grf_used = 16u + ra.phys_regs_used + 16u;
    if (out.grf_used > 128u) out.grf_used = 128u;
    out.urb_read_len = as<u32>((ir.stage == GpuShaderStage::Vertex)
                                   ? ((ir.attribs.size() + 1u) / 2u + 1u)
                                   : ((ir.varyings.size() + 1u) / 2u + 1u));
    out.binding_table_count = ir.out_color_count + ir.sampler_count;
    out.uses_kill = ir.uses_discard;

    SwsbTracker swsb{};

    // Structured CF backpatching stacks
    struct IfEntry {
        usize if_off = 0u;
        usize else_off = 0u;
        bool has_else = false;
    };
    struct LoopEntry {
        usize start_off = 0u;
        StaticArray<usize, 16> breaks{};
        usize break_count = 0u;
        StaticArray<usize, 16> conts{};
        usize cont_count = 0u;
    };
    StaticArray<IfEntry, 32> if_stack{};
    usize if_sp = 0u;
    StaticArray<LoopEntry, 16> loop_stack{};
    usize loop_sp = 0u;

    auto emit_alu = [&](u8 op, DstSpec dst, SrcSpec s0, SrcSpec s1, u8 cond_fc = kCondNone, u8 pred = 0u) {
        const u8 tag = swsb.compute_tag(op == kEuOpMath, dst.reg,
                                        (s0.rf == kRfGrf) ? s0.reg : 127u,
                                        (s1.rf == kRfGrf) ? s1.reg : 127u, 127u);
        emit_eu(out.code, pack_eu_alu(gen, op, exec_log2, dst, s0, s1, cond_fc, pred, tag));
    };

    for (const auto& in : work.insts) {
        const u8 d = grf_of(in.dst);
        const u8 s0 = grf_of(in.src[0]);
        const u8 s1 = grf_of(in.src[1]);
        const u8 s2 = grf_of(in.src[2]);
        const DstSpec df{kRfGrf, kTypeF, d};
        const DstSpec di{kRfGrf, kTypeD, d};
        const DstSpec du{kRfGrf, kTypeUd, d};
        const SrcSpec sf0{kRfGrf, kTypeF, s0, false, false, 0u};
        const SrcSpec sf1{kRfGrf, kTypeF, s1, false, false, 0u};
        const SrcSpec si0{kRfGrf, kTypeD, s0, false, false, 0u};
        const SrcSpec si1{kRfGrf, kTypeD, s1, false, false, 0u};
        const SrcSpec su0{kRfGrf, kTypeUd, s0, false, false, 0u};
        const SrcSpec su1{kRfGrf, kTypeUd, s1, false, false, 0u};
        const SrcSpec snone{kRfArf, kTypeF, 0u, false, false, 0u};

        switch (in.op) {
            case GpuIrOp::ImmFloat: {
                u32 bits = 0u;
                mem_copy(&bits, &in.imm_f, 4u);
                emit_alu(kEuOpMov, df, SrcSpec{kRfImm, kTypeF, 0u, false, false, bits}, snone);
                break;
            }
            case GpuIrOp::ImmInt:
            case GpuIrOp::ImmBool:
                emit_alu(kEuOpMov, di, SrcSpec{kRfImm, kTypeD, 0u, false, false, as<u32>(in.imm_i)}, snone);
                break;
            case GpuIrOp::ImmUInt:
                emit_alu(kEuOpMov, du, SrcSpec{kRfImm, kTypeUd, 0u, false, false, as<u32>(in.imm_i)}, snone);
                break;
            case GpuIrOp::Mov:
            case GpuIrOp::ExtractLane:
                emit_alu(kEuOpMov, df, sf0, snone);
                break;
            case GpuIrOp::Neg:
                emit_alu(kEuOpMov, df, SrcSpec{kRfGrf, kTypeF, s0, false, true, 0u}, snone);
                break;
            case GpuIrOp::INeg:
                emit_alu(kEuOpMov, di, SrcSpec{kRfGrf, kTypeD, s0, false, true, 0u}, snone);
                break;
            case GpuIrOp::Abs:
                emit_alu(kEuOpMov, df, SrcSpec{kRfGrf, kTypeF, s0, true, false, 0u}, snone);
                break;
            case GpuIrOp::F2I:
                emit_alu(kEuOpMov, di, sf0, snone);
                break;
            case GpuIrOp::F2U:
                emit_alu(kEuOpMov, du, sf0, snone);
                break;
            case GpuIrOp::I2F:
                emit_alu(kEuOpMov, df, si0, snone);
                break;
            case GpuIrOp::U2F:
                emit_alu(kEuOpMov, df, su0, snone);
                break;
            case GpuIrOp::LoadAttrib:
                emit_alu(kEuOpMov, df, SrcSpec{kRfGrf, kTypeF, as<u8>(4u + (in.aux0 & 0x07u)), false, false, 0u}, snone);
                break;
            case GpuIrOp::LoadUniform:
            case GpuIrOp::LoadUniformDynamic:
                emit_alu(kEuOpMov, df, SrcSpec{kRfGrf, kTypeF, as<u8>(4u + (in.aux0 & 0x0Bu)), false, false, 0u}, snone);
                break;
            case GpuIrOp::LoadFragCoord:
            case GpuIrOp::LoadVertexId:
            case GpuIrOp::LoadInstanceId:
                emit_alu(kEuOpMov, df, SrcSpec{kRfGrf, kTypeF, 2u, false, false, 0u}, snone);
                break;
            case GpuIrOp::LoadVarying:
                emit_alu(kEuOpPln, df, SrcSpec{kRfGrf, kTypeF, 2u, false, false, 0u},
                         SrcSpec{kRfGrf, kTypeF, as<u8>(4u + (in.aux0 & 0x0Bu)), false, false, 0u});
                break;
            case GpuIrOp::Add: emit_alu(kEuOpAdd, df, sf0, sf1); break;
            case GpuIrOp::Sub:
                emit_alu(kEuOpAdd, df, sf0, SrcSpec{kRfGrf, kTypeF, s1, false, true, 0u});
                break;
            case GpuIrOp::IAdd: emit_alu(kEuOpAdd, di, si0, si1); break;
            case GpuIrOp::ISub:
                emit_alu(kEuOpAdd, di, si0, SrcSpec{kRfGrf, kTypeD, s1, false, true, 0u});
                break;
            case GpuIrOp::Mul: emit_alu(kEuOpMul, df, sf0, sf1); break;
            case GpuIrOp::IMul: emit_alu(kEuOpMul, di, si0, si1); break;
            case GpuIrOp::Fma: {
                const u8 tag = swsb.compute_tag(false, d, s0, s1, s2);
                emit_eu(out.code, pack_eu_mad(gen, exec_log2, df, s0, s1, s2, tag));
                break;
            }
            case GpuIrOp::Div:
            case GpuIrOp::IDiv:
                emit_alu(kEuOpMath, DstSpec{kRfGrf, kTypeF, 118u}, sf1, snone, kMathInv);
                emit_alu(kEuOpMul, df, sf0, SrcSpec{kRfGrf, kTypeF, 118u, false, false, 0u});
                break;
            case GpuIrOp::Rcp: emit_alu(kEuOpMath, df, sf0, snone, kMathInv); break;
            case GpuIrOp::Sqrt: emit_alu(kEuOpMath, df, sf0, snone, kMathSqrt); break;
            case GpuIrOp::Rsq: emit_alu(kEuOpMath, df, sf0, snone, kMathRsq); break;
            case GpuIrOp::Exp2: emit_alu(kEuOpMath, df, sf0, snone, kMathExp); break;
            case GpuIrOp::Log2: emit_alu(kEuOpMath, df, sf0, snone, kMathLog); break;
            case GpuIrOp::Sin: emit_alu(kEuOpMath, df, sf0, snone, kMathSin); break;
            case GpuIrOp::Cos: emit_alu(kEuOpMath, df, sf0, snone, kMathCos); break;
            case GpuIrOp::Min: emit_alu(kEuOpSel, df, sf0, sf1, kCondL); break;
            case GpuIrOp::Max: emit_alu(kEuOpSel, df, sf0, sf1, kCondGe); break;
            case GpuIrOp::Select: {
                emit_alu(kEuOpCmp, DstSpec{kRfArf, kTypeD, 0u}, si0,
                         SrcSpec{kRfImm, kTypeD, 0u, false, false, 0u}, kCondNz);
                emit_alu(kEuOpSel, df, sf1, SrcSpec{kRfGrf, kTypeF, s2, false, false, 0u}, kCondNone, 1u);
                break;
            }
            case GpuIrOp::Floor:
            case GpuIrOp::Ceil:
                emit_alu(kEuOpRndd, df, sf0, snone);
                break;
            case GpuIrOp::Fract:
                emit_alu(kEuOpFrc, df, sf0, snone);
                break;
            case GpuIrOp::BitAnd:
            case GpuIrOp::And:
                emit_alu(kEuOpAnd, du, su0, su1);
                break;
            case GpuIrOp::BitOr:
            case GpuIrOp::Or:
                emit_alu(kEuOpOr, du, su0, su1);
                break;
            case GpuIrOp::BitXor:
                emit_alu(kEuOpXor, du, su0, su1);
                break;
            case GpuIrOp::Not:
                emit_alu(kEuOpNot, du, su0, snone);
                break;
            case GpuIrOp::Shl:
                emit_alu(kEuOpShl, du, su0, su1);
                break;
            case GpuIrOp::Shr:
                emit_alu(kEuOpShr, du, su0, su1);
                break;
            case GpuIrOp::CmpEq: emit_alu(kEuOpCmp, df, sf0, sf1, kCondZ); break;
            case GpuIrOp::CmpNe: emit_alu(kEuOpCmp, df, sf0, sf1, kCondNz); break;
            case GpuIrOp::CmpLt: emit_alu(kEuOpCmp, df, sf0, sf1, kCondL); break;
            case GpuIrOp::CmpLe: emit_alu(kEuOpCmp, df, sf0, sf1, kCondLe); break;
            case GpuIrOp::CmpGt: emit_alu(kEuOpCmp, df, sf0, sf1, kCondG); break;
            case GpuIrOp::CmpGe: emit_alu(kEuOpCmp, df, sf0, sf1, kCondGe); break;
            case GpuIrOp::TexSample2D:
            case GpuIrOp::TexFetch2D: {
                // Pack UV coordinates into message payload r112..r113 and emit Sampler SEND
                emit_alu(kEuOpMov, DstSpec{kRfGrf, kTypeF, 112u}, sf0, snone);
                emit_alu(kEuOpMov, DstSpec{kRfGrf, kTypeF, 113u}, sf1, snone);
                const u8 bti = as<u8>(1u + (in.aux0 & 0x07u));
                const u8 sampler_idx = as<u8>(in.aux0 & 0x0Fu);
                const u8 msg_type = (in.op == GpuIrOp::TexFetch2D) ? 0x07u : 0x00u;
                const u32 desc = make_send_desc(bti, sampler_idx, msg_type, true, 4u, 2u, false);
                const u8 tag = swsb.compute_tag(true, d, 112u, 113u, 127u);
                emit_eu(out.code, pack_eu_send(gen, exec_log2, d, 112u, kSfidSampler, desc, tag));
                break;
            }
            case GpuIrOp::If: {
                const u8 tag = swsb.compute_tag(false, 127u, s0, 127u, 127u);
                const usize off = emit_eu(out.code, pack_eu_cf(gen, kEuOpIf, exec_log2, tag));
                if (if_sp < if_stack.size()) {
                    if_stack[if_sp++] = IfEntry{off, 0u, false};
                }
                break;
            }
            case GpuIrOp::Else: {
                const usize off = emit_eu(out.code, pack_eu_cf(gen, kEuOpElse, exec_log2, make_swsb_regdist(1u)));
                if (if_sp > 0u) {
                    if_stack[if_sp - 1u].else_off = off;
                    if_stack[if_sp - 1u].has_else = true;
                }
                break;
            }
            case GpuIrOp::EndIf: {
                const usize endif_off = emit_eu(out.code, pack_eu_cf(gen, kEuOpEndIf, exec_log2, make_swsb_regdist(1u)));
                if (if_sp > 0u) {
                    const IfEntry& e = if_stack[--if_sp];
                    const i32 uip = as<i32>(endif_off) - as<i32>(e.if_off);
                    const i32 jip = e.has_else ? (as<i32>(e.else_off + 16u) - as<i32>(e.if_off)) : uip;
                    patch_eu_jip_uip(out.code, e.if_off, jip, uip);
                    if (e.has_else) {
                        const i32 else_jip = as<i32>(endif_off) - as<i32>(e.else_off);
                        patch_eu_jip_uip(out.code, e.else_off, else_jip, else_jip);
                    }
                }
                break;
            }
            case GpuIrOp::Loop: {
                // Record loop body entry offset (no instruction emitted yet)
                if (loop_sp < loop_stack.size()) {
                    loop_stack[loop_sp++] = LoopEntry{out.code.size(), {}, 0u, {}, 0u};
                }
                break;
            }
            case GpuIrOp::Break: {
                const usize off = emit_eu(out.code, pack_eu_cf(gen, kEuOpBreak, exec_log2, make_swsb_regdist(1u)));
                if (loop_sp > 0u) {
                    auto& le = loop_stack[loop_sp - 1u];
                    if (le.break_count < le.breaks.size()) le.breaks[le.break_count++] = off;
                }
                break;
            }
            case GpuIrOp::Continue: {
                const usize off = emit_eu(out.code, pack_eu_cf(gen, kEuOpCont, exec_log2, make_swsb_regdist(1u)));
                if (loop_sp > 0u) {
                    auto& le = loop_stack[loop_sp - 1u];
                    if (le.cont_count < le.conts.size()) le.conts[le.cont_count++] = off;
                }
                break;
            }
            case GpuIrOp::EndLoop: {
                const usize while_off = emit_eu(out.code, pack_eu_cf(gen, kEuOpWhile, exec_log2, make_swsb_regdist(1u)));
                if (loop_sp > 0u) {
                    const LoopEntry& le = loop_stack[--loop_sp];
                    const i32 back = as<i32>(le.start_off) - as<i32>(while_off);
                    patch_eu_jip(out.code, while_off, back);
                    for (usize bi = 0u; bi < le.break_count; ++bi) {
                        const i32 brk_off = as<i32>(le.breaks[bi]);
                        const i32 jip = as<i32>(while_off + 16u) - brk_off;
                        patch_eu_jip_uip(out.code, le.breaks[bi], jip, jip);
                    }
                    for (usize ci = 0u; ci < le.cont_count; ++ci) {
                        const i32 cnt_off = as<i32>(le.conts[ci]);
                        const i32 jip = as<i32>(while_off) - cnt_off;
                        patch_eu_jip_uip(out.code, le.conts[ci], jip, jip);
                    }
                }
                break;
            }
            case GpuIrOp::Discard:
                // Zero execution mask pixel flag for killed lanes
                emit_alu(kEuOpMov, DstSpec{kRfArf, kTypeUd, 1u},
                         SrcSpec{kRfImm, kTypeUd, 0u, false, false, 0u}, snone);
                break;
            case GpuIrOp::StorePosition:
            case GpuIrOp::StoreVarying:
            case GpuIrOp::StoreFragColor:
                for (usize ch = 0u; ch < 4u; ++ch) {
                    if (in.src[ch] != kGpuIrNoReg) {
                        emit_alu(kEuOpMov, DstSpec{kRfGrf, kTypeF, as<u8>(120u + ch)},
                                 SrcSpec{kRfGrf, kTypeF, grf_of(in.src[ch]), false, false, 0u}, snone);
                    }
                }
                break;
            default:
                break;
        }
    }

    // Terminating thread EOT SEND (URB Write for VS, Render Target Write for FS)
    const u8 eot_sfid = (ir.stage == GpuShaderStage::Vertex) ? kSfidUrb : kSfidRenderTarget;
    const u8 eot_msg = (ir.stage == GpuShaderStage::Vertex) ? 0x07u : 0x0Cu;
    const u32 eot_desc = make_send_desc(0u, 0u, eot_msg, false, 0u, 4u, true);
    const u8 eot_tag = swsb.compute_tag(true, 127u, 120u, 121u, 122u);
    emit_eu(out.code, pack_eu_send(gen, exec_log2, 0u, 120u, eot_sfid, eot_desc, eot_tag));

    return out;
}

Result<IntelEuDisasmSummary> validate_intel_eu_kernel(const IntelEuKernel& kernel,
                                                      IntelGen gen) noexcept {
    if (kernel.code.empty() || (kernel.code.size() % 16u) != 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    IntelEuDisasmSummary sum{};
    i32 if_depth = 0;
    const usize total_bytes = kernel.code.size();
    const usize count = total_bytes / 16u;
    for (usize i = 0u; i < count; ++i) {
        u32 dw[4]{};
        mem_copy(dw, kernel.code.data() + i * 16u, 16u);
        const u8 raw_op = as<u8>(dw[0] & 0x7Fu);
        const u8 op = decode_canonical_opcode(raw_op, gen);
        if (!is_valid_canonical_opcode(op)) {
            return Error{ErrorCode::InvalidData, as<i32>(i)};
        }
        if (gen == IntelGen::Gen12 && ((dw[0] >> 8u) & 0xFFu) != 0u) {
            ++sum.swsb_annotated_count;
        }
        const u8 s0_rf = as<u8>((dw[1] >> 16u) & 0x03u);
        const u8 s1_rf = as<u8>((dw[1] >> 21u) & 0x03u);
        if (op != kEuOpSend && op != kEuOpIf && op != kEuOpElse && op != kEuOpEndIf &&
            op != kEuOpWhile && op != kEuOpBreak && op != kEuOpCont && op != kEuOpMad) {
            if (s0_rf == kRfGrf && ((dw[2] & (3u << 14u)) != 0u)) ++sum.src_mod_count;
            if (s1_rf == kRfGrf && ((dw[3] & (3u << 14u)) != 0u)) ++sum.src_mod_count;
        }

        const i64 cur_byte = as<i64>(i * 16u);
        if (op == kEuOpIf) {
            ++if_depth;
            ++sum.branch_count;
            const i32 jip = as<i32>(dw[2]);
            const i32 uip = as<i32>(dw[3]);
            const i64 jt = cur_byte + as<i64>(jip);
            const i64 ut = cur_byte + as<i64>(uip);
            if ((jip & 15) != 0 || (uip & 15) != 0 ||
                jt < 0 || jt >= as<i64>(total_bytes) ||
                ut < 0 || ut >= as<i64>(total_bytes)) {
                sum.jip_uip_valid = false;
            }
        } else if (op == kEuOpElse || op == kEuOpBreak || op == kEuOpCont || op == kEuOpWhile) {
            ++sum.branch_count;
            const i32 jip = as<i32>(dw[2]);
            const i64 jt = cur_byte + as<i64>(jip);
            if ((jip & 15) != 0 || jt < 0 || jt > as<i64>(total_bytes)) {
                sum.jip_uip_valid = false;
            }
        } else if (op == kEuOpEndIf) {
            --if_depth;
            if (if_depth < 0) sum.balanced_cf = false;
        } else if (op == kEuOpMath) {
            ++sum.math_count;
        } else if (op == kEuOpSend) {
            ++sum.send_count;
            const u32 mlen = (dw[3] >> 25u) & 0x0Fu;
            if (mlen == 0u) return Error{ErrorCode::InvalidData, as<i32>(i)};
            if ((dw[3] & (1u << 31u)) != 0u) {
                sum.has_eot = true;
            }
        }
        ++sum.inst_count;
    }
    if (if_depth != 0) sum.balanced_cf = false;
    return sum;
}

} // namespace keel::bare
