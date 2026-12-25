#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// ============================================================================
// ARM Mali Bifrost (G52) 16-byte Clause Header + 8-byte FMA/ADD Tuple Encoding
// ============================================================================
constexpr u16 kBifrostClauseTag = 0xBF16u;
constexpr u8 kBfMsgNone = 0u;
constexpr u8 kBfMsgLdVar = 1u;
constexpr u8 kBfMsgTex = 2u;
constexpr u8 kBfMsgAtest = 3u;
constexpr u8 kBfMsgBlend = 4u;
constexpr u8 kBfFlowNone = 0u;
constexpr u8 kBfFlowEnd = 7u;

// ============================================================================
// ARM Mali Valhall (G610) Fixed 64-bit Instruction Layout
//   [63:59] flow action (0=none, 1=wait0, 6=reconverge, 7=end)
//   [58:48] 11-bit opcode
//   [47:40] dst reg (0..63)
//   [39:32] src2 / slot
//   [31:24] modifiers (bit0=s0_neg, bit1=s0_abs, bit2=s1_neg, bit3=s1_abs)
//   [23:16] src1 reg (or 0x80 | uniform_slot)
//   [15:8]  reserved / fau_slot
//   [7:0]   src0 reg (or 0x80 | uniform_slot)
// ============================================================================
constexpr u8 kValFlowNone = 0u;
constexpr u8 kValFlowWait0 = 1u;
constexpr u8 kValFlowEnd = 7u;

constexpr u16 kValOpNop = 0x000u;
constexpr u16 kValOpBranchz = 0x01Fu;
constexpr u16 kValOpLdVar = 0x062u;
constexpr u16 kValOpLdAttr = 0x066u;
constexpr u16 kValOpIadd = 0x080u;
constexpr u16 kValOpImul = 0x084u;
constexpr u16 kValOpBitAnd = 0x090u;
constexpr u16 kValOpMov = 0x091u;
constexpr u16 kValOpBitOr = 0x092u;
constexpr u16 kValOpBitXor = 0x093u;
constexpr u16 kValOpShift = 0x098u;
constexpr u16 kValOpNot = 0x099u;
constexpr u16 kValOpFadd = 0x100u;
constexpr u16 kValOpFma = 0x102u;
constexpr u16 kValOpFmul = 0x104u;
constexpr u16 kValOpFmin = 0x108u;
constexpr u16 kValOpFmax = 0x109u;
constexpr u16 kValOpCsel = 0x115u;
constexpr u16 kValOpFcmp = 0x120u;
constexpr u16 kValOpCvt = 0x130u;
constexpr u16 kValOpSfuRcp = 0x140u;
constexpr u16 kValOpSfuRsq = 0x141u;
constexpr u16 kValOpSfuSqrt = 0x142u;
constexpr u16 kValOpSfuExp2 = 0x143u;
constexpr u16 kValOpSfuLog2 = 0x144u;
constexpr u16 kValOpSfuSin = 0x145u;
constexpr u16 kValOpAtest = 0x17Du;
constexpr u16 kValOpBlend = 0x17Fu;
constexpr u16 kValOpTexSingle = 0x1C8u;

[[nodiscard]] constexpr bool is_valid_valhall_op(u16 op) noexcept {
    switch (op) {
        case kValOpNop:
        case kValOpBranchz:
        case kValOpLdVar:
        case kValOpLdAttr:
        case kValOpIadd:
        case kValOpImul:
        case kValOpBitAnd:
        case kValOpMov:
        case kValOpBitOr:
        case kValOpBitXor:
        case kValOpShift:
        case kValOpNot:
        case kValOpFadd:
        case kValOpFma:
        case kValOpFmul:
        case kValOpFmin:
        case kValOpFmax:
        case kValOpCsel:
        case kValOpFcmp:
        case kValOpCvt:
        case kValOpSfuRcp:
        case kValOpSfuRsq:
        case kValOpSfuSqrt:
        case kValOpSfuExp2:
        case kValOpSfuLog2:
        case kValOpSfuSin:
        case kValOpAtest:
        case kValOpBlend:
        case kValOpTexSingle:
            return true;
        default:
            return false;
    }
}

inline void emit_u64(Array<u8>& code, u64 v) noexcept {
    const usize off = code.size();
    code.resize(off + 8u, u8{0});
    mem_copy(code.data() + off, &v, 8u);
}

inline void emit_bifrost_clause(Array<u8>& code,
                                const StaticArray<u64, 8>& tuples,
                                u32 tuple_count,
                                u8 msg_type,
                                u8 flow_ctrl) noexcept {
    if (tuple_count == 0u) return;
    // 16-byte Bifrost clause header:
    //   q0: [63:48]=tag 0xBF16, [47:40]=msg_type, [39:32]=flow_ctrl, [7:0]=tuple_count (1..8)
    //   q1: dependency / constant slot mask
    const u64 h0 = (as<u64>(kBifrostClauseTag) << 48u) |
                   (as<u64>(msg_type & 0x0Fu) << 40u) |
                   (as<u64>(flow_ctrl & 0x07u) << 32u) |
                   as<u64>(tuple_count & 0xFFu);
    const u64 h1 = (msg_type != kBfMsgNone) ? 1ULL : 0ULL;
    emit_u64(code, h0);
    emit_u64(code, h1);
    for (u32 i = 0u; i < tuple_count; ++i) {
        emit_u64(code, tuples[i]);
    }
}

inline u64 pack_bifrost_tuple(u8 fma_cls, u8 add_cls, u8 dst, u8 s0, u8 s1, u8 mods = 0u) noexcept {
    return (as<u64>(fma_cls & 0x1Fu) << 59u) |
           (as<u64>(add_cls & 0x1Fu) << 54u) |
           (as<u64>(dst & 0x3Fu) << 40u) |
           (as<u64>(mods & 0xFFu) << 32u) |
           (as<u64>(s0 & 0xFFu) << 16u) |
           as<u64>(s1 & 0xFFu);
}

inline u64 pack_valhall_64(u8 flow, u16 op, u8 dst, u8 s0, u8 s1, u8 s2 = 0u, u8 mods = 0u) noexcept {
    return (as<u64>(flow & 0x1Fu) << 59u) |
           (as<u64>(op & 0x7FFu) << 48u) |
           (as<u64>(dst & 0x3Fu) << 40u) |
           (as<u64>(s2 & 0xFFu) << 32u) |
           (as<u64>(mods & 0xFFu) << 24u) |
           (as<u64>(s1 & 0xFFu) << 16u) |
           as<u64>(s0 & 0xFFu);
}

} // namespace

Result<MaliShaderKernel> compile_mali_shader(const GpuIrModule& ir, MaliArch arch) noexcept {
    if (arch == MaliArch::Unknown) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    GpuIrModule work{};
    work.stage = ir.stage;
    for (const auto& a : ir.attribs) work.attribs.push_back(GpuIrAttribDecl{String::from(a.name.as_ref()), a.location, a.in_index, a.components});
    for (const auto& v : ir.varyings) work.varyings.push_back(GpuIrVaryingDecl{String::from(v.name.as_ref()), v.reg_index, v.generic_slot, v.components, v.is_flat, v.is_int});
    for (const auto& u : ir.uniforms) work.uniforms.push_back(GpuIrUniformDecl{String::from(u.name.as_ref()), u.slot, u.array_size, u.components, u.base, u.cols});
    work.insts.reserve(ir.insts.size());
    for (const auto& inst : ir.insts) work.insts.push_back(inst);
    work.vreg_types.reserve(ir.vreg_types.size());
    for (const auto& vt : ir.vreg_types) work.vreg_types.push_back(vt);
    work.const_vec4_count = ir.const_vec4_count;
    work.sampler_count = ir.sampler_count;
    work.out_color_count = ir.out_color_count;
    work.uses_discard = ir.uses_discard;
    work.transcendentals_lowered = ir.transcendentals_lowered;
    work.scalarized = ir.scalarized;

    if (!work.transcendentals_lowered) {
        const Error e = lower_transcendentals(work, true);
        if (e.is_err()) return e;
    }
    if (!work.scalarized) {
        const Error e = scalarize_ir(work);
        if (e.is_err()) return e;
    }

    constexpr u32 kMaxRegs = 64u;
    auto ra_r = analyze_liveness_and_alloc_regs(work, kMaxRegs);
    if (ra_r.is_err()) return ra_r.error();
    const auto& ra = ra_r.value();

    auto reg_of = [&](u32 vreg) noexcept -> u8 {
        if (vreg == kGpuIrNoReg || as<usize>(vreg) >= ra.vreg_to_phys.size()) return 60u;
        const u32 p = ra.vreg_to_phys[vreg];
        return (p == kGpuIrNoReg) ? 60u : as<u8>(p % kMaxRegs);
    };

    MaliShaderKernel out{};
    out.arch = arch;
    out.stage = ir.stage;
    out.reg_used = ra.phys_regs_used;

    // Bifrost clause accumulator (flush at every message-passing op or 8 tuples)
    StaticArray<u64, 8> bf_tuples{};
    u32 bf_count = 0u;
    u8 bf_msg = kBfMsgNone;
    auto flush_bf_clause = [&](u8 flow) noexcept {
        if (bf_count == 0u) return;
        emit_bifrost_clause(out.code, bf_tuples, bf_count, bf_msg, flow);
        ++out.clause_count;
        bf_count = 0u;
        bf_msg = kBfMsgNone;
    };

    for (const auto& in : work.insts) {
        const u8 d = reg_of(in.dst);
        u8 s0 = reg_of(in.src[0]);
        const u8 s1 = reg_of(in.src[1]);
        const u8 s2 = reg_of(in.src[2]);
        u8 mods = 0u;
        u16 val_op = kValOpMov;
        u8 bf_fma = 0u;
        u8 bf_add = 0u;
        u8 msg = kBfMsgNone;
        u8 flow = kValFlowNone;

        switch (in.op) {
            case GpuIrOp::LoadUniform:
            case GpuIrOp::LoadUniformDynamic:
                s0 = as<u8>(0x80u | (in.aux0 & 0x3Fu)); // FAU uniform reference
                val_op = kValOpMov;
                bf_fma = 1u;
                break;
            case GpuIrOp::Fma: val_op = kValOpFma; bf_fma = 2u; break;
            case GpuIrOp::Add: val_op = kValOpFadd; bf_add = 2u; break;
            case GpuIrOp::Sub: val_op = kValOpFadd; bf_add = 2u; mods = 0x04u; break; // -src1
            case GpuIrOp::Neg:
            case GpuIrOp::INeg:
                val_op = kValOpMov; bf_fma = 1u; mods = 0x01u; // -src0
                break;
            case GpuIrOp::Abs: val_op = kValOpMov; bf_fma = 1u; mods = 0x02u; break; // |src0|
            case GpuIrOp::Mul: val_op = kValOpFmul; bf_fma = 3u; break;
            case GpuIrOp::Min: val_op = kValOpFmin; bf_add = 4u; break;
            case GpuIrOp::Max: val_op = kValOpFmax; bf_add = 5u; break;
            case GpuIrOp::F2I: case GpuIrOp::F2U: case GpuIrOp::I2F: case GpuIrOp::U2F:
                val_op = kValOpCvt; bf_add = 6u;
                break;
            case GpuIrOp::Div: case GpuIrOp::Rcp: val_op = kValOpSfuRcp; bf_add = 7u; break;
            case GpuIrOp::Rsq: val_op = kValOpSfuRsq; bf_add = 7u; break;
            case GpuIrOp::Sqrt: val_op = kValOpSfuSqrt; bf_add = 7u; break;
            case GpuIrOp::Exp2: val_op = kValOpSfuExp2; bf_add = 7u; break;
            case GpuIrOp::Log2: val_op = kValOpSfuLog2; bf_add = 7u; break;
            case GpuIrOp::Sin: case GpuIrOp::Cos: val_op = kValOpSfuSin; bf_add = 7u; break;
            case GpuIrOp::LoadAttrib: case GpuIrOp::LoadVertexId: case GpuIrOp::LoadInstanceId:
                val_op = kValOpLdAttr; bf_add = 8u;
                break;
            case GpuIrOp::LoadVarying:
                val_op = kValOpLdVar; bf_add = 9u; msg = kBfMsgLdVar;
                break;
            case GpuIrOp::TexSample2D: case GpuIrOp::TexFetch2D:
                val_op = kValOpTexSingle; bf_add = 10u; msg = kBfMsgTex; flow = kValFlowWait0;
                out.uses_tex = true;
                break;
            case GpuIrOp::CmpEq: case GpuIrOp::CmpNe: case GpuIrOp::CmpLt:
            case GpuIrOp::CmpLe: case GpuIrOp::CmpGt: case GpuIrOp::CmpGe:
                val_op = kValOpFcmp; bf_add = 13u;
                break;
            case GpuIrOp::Select: val_op = kValOpCsel; bf_add = 14u; break;
            case GpuIrOp::IAdd: case GpuIrOp::ISub: val_op = kValOpIadd; bf_add = 15u; break;
            case GpuIrOp::IMul: val_op = kValOpImul; bf_fma = 15u; break;
            case GpuIrOp::BitAnd: case GpuIrOp::And: val_op = kValOpBitAnd; bf_add = 15u; break;
            case GpuIrOp::BitOr: case GpuIrOp::Or: val_op = kValOpBitOr; bf_add = 15u; break;
            case GpuIrOp::BitXor: val_op = kValOpBitXor; bf_add = 15u; break;
            case GpuIrOp::Shl: case GpuIrOp::Shr: val_op = kValOpShift; bf_add = 15u; break;
            case GpuIrOp::Not: val_op = kValOpNot; bf_add = 15u; break;
            case GpuIrOp::If: case GpuIrOp::Else: case GpuIrOp::Break: case GpuIrOp::Continue:
                val_op = kValOpBranchz; bf_add = 16u;
                break;
            case GpuIrOp::Discard:
                val_op = kValOpAtest; bf_add = 12u; msg = kBfMsgAtest;
                break;
            case GpuIrOp::StoreFragColor:
                val_op = kValOpBlend; bf_add = 11u; msg = kBfMsgBlend;
                out.has_blend = true;
                break;
            default:
                val_op = kValOpMov; bf_fma = 1u;
                break;
        }

        if (arch == MaliArch::ValhallG610) {
            emit_u64(out.code, pack_valhall_64(flow, val_op, d, s0, s1, s2, mods));
        } else {
            if (msg != kBfMsgNone && bf_count > 0u) {
                flush_bf_clause(kBfFlowNone);
            }
            bf_tuples[bf_count++] = pack_bifrost_tuple(bf_fma, bf_add, d, s0, s1, mods);
            if (msg != kBfMsgNone) {
                bf_msg = msg;
                flush_bf_clause(kBfFlowNone);
            } else if (bf_count == 8u) {
                flush_bf_clause(kBfFlowNone);
            }
        }
    }

    if (arch == MaliArch::BifrostG52) {
        if (!out.has_blend && ir.stage == GpuShaderStage::Fragment) {
            if (bf_count > 0u) flush_bf_clause(kBfFlowNone);
            bf_tuples[bf_count++] = pack_bifrost_tuple(0u, 11u, 0u, 0u, 0u, 0u);
            bf_msg = kBfMsgBlend;
            out.has_blend = true;
        }
        if (bf_count > 0u) {
            flush_bf_clause(kBfFlowEnd);
        } else if (out.clause_count == 0u) {
            bf_tuples[0] = pack_bifrost_tuple(1u, 0u, 0u, 0u, 0u, 0u);
            bf_count = 1u;
            flush_bf_clause(kBfFlowEnd);
        } else {
            // Patch last emitted clause header to carry kBfFlowEnd
            // Walk clause headers cleanly to locate the final one
            usize off = 0u;
            usize last_hdr = 0u;
            while (off + 16u <= out.code.size()) {
                last_hdr = off;
                u64 h0 = 0u;
                mem_copy(&h0, out.code.data() + off, 8u);
                const usize tc = as<usize>(h0 & 0xFFu);
                off += 16u + tc * 8u;
            }
            u64 lh = 0u;
            mem_copy(&lh, out.code.data() + last_hdr, 8u);
            lh = (lh & ~(0x7ULL << 32u)) | (as<u64>(kBfFlowEnd) << 32u);
            mem_copy(out.code.data() + last_hdr, &lh, 8u);
        }
    } else {
        if (!out.has_blend && ir.stage == GpuShaderStage::Fragment) {
            emit_u64(out.code, pack_valhall_64(kValFlowEnd, kValOpBlend, 0u, 0u, 0u));
            out.has_blend = true;
        } else if (out.code.empty()) {
            emit_u64(out.code, pack_valhall_64(kValFlowEnd, kValOpNop, 0u, 0u, 0u));
        } else {
            const usize last = out.code.size() - 8u;
            u64 insn = 0u;
            mem_copy(&insn, out.code.data() + last, 8u);
            insn = (insn & ~(0x1FULL << 59u)) | (as<u64>(kValFlowEnd) << 59u);
            mem_copy(out.code.data() + last, &insn, 8u);
        }
        out.clause_count = 1u;
    }

    return out;
}

Result<MaliDisasmSummary> validate_mali_kernel(const MaliShaderKernel& kernel,
                                               MaliArch arch) noexcept {
    if (kernel.code.empty() || (kernel.code.size() % 8u) != 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    MaliDisasmSummary sum{};
    if (arch == MaliArch::BifrostG52) {
        usize off = 0u;
        bool saw_end = false;
        while (off < kernel.code.size()) {
            if (off + 16u > kernel.code.size()) return Error{ErrorCode::InvalidData, as<i32>(off)};
            u64 h0 = 0u;
            mem_copy(&h0, kernel.code.data() + off, 8u);
            if ((h0 >> 48u) != kBifrostClauseTag) {
                return Error{ErrorCode::InvalidData, as<i32>(off)};
            }
            const u8 msg = as<u8>((h0 >> 40u) & 0x0Fu);
            const u8 flow = as<u8>((h0 >> 32u) & 0x07u);
            const usize tc = as<usize>(h0 & 0xFFu);
            if (tc == 0u || tc > 8u || off + 16u + tc * 8u > kernel.code.size()) {
                return Error{ErrorCode::InvalidData, as<i32>(off)};
            }
            if (msg == kBfMsgTex) ++sum.tex_count;
            if (msg == kBfMsgBlend) ++sum.blend_count;
            if (flow == kBfFlowEnd) saw_end = true;
            sum.inst_count += as<u32>(tc);
            ++sum.clause_count;
            off += 16u + tc * 8u;
        }
        if (!saw_end) return Error{ErrorCode::InvalidData, 1};
        return sum;
    }

    // Valhall G610 fixed 64-bit validation
    const usize qwords = kernel.code.size() / 8u;
    bool saw_end = false;
    sum.clause_count = 1u;
    for (usize i = 0u; i < qwords; ++i) {
        u64 insn = 0u;
        mem_copy(&insn, kernel.code.data() + i * 8u, 8u);
        const u8 flow = as<u8>((insn >> 59u) & 0x1Fu);
        const u16 op = as<u16>((insn >> 48u) & 0x7FFu);
        if (!is_valid_valhall_op(op)) {
            return Error{ErrorCode::InvalidData, as<i32>(i)};
        }
        if (op == kValOpTexSingle) ++sum.tex_count;
        if (op == kValOpBlend) ++sum.blend_count;
        if (flow == kValFlowEnd) saw_end = true;
        ++sum.inst_count;
    }
    if (!saw_end) return Error{ErrorCode::InvalidData, 2};
    return sum;
}

} // namespace keel::bare
