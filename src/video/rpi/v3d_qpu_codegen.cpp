#include "keel/bare/rpi_gpu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// Authentic Broadcom V3D 4.2 / 7.1 64-bit QPU bitfield layout:
//   [63:59] sig (5 bits)
//   [58:56] cond (0=none, 1=pushz, 2=ifa, 3=ifna)
//   [55:50] add_op (6 bits)
//   [49:45] mul_op (5 bits)
//   [44:39] waddr_a (6 bits)
//   [38:33] waddr_m (6 bits)
//   [32]    magic_a
//   [31]    magic_m
//   [29:24] raddr_a (6 bits)
//   [23:18] raddr_b (6 bits)
//   [17:12] mux / ext (6 bits)
//   [11:0]  src modifiers (bit0=s0_neg, bit1=s0_abs, bit2=s1_neg, bit3=s1_abs, [7:4]=cmp_mode)
constexpr u8 kSigThrsw = 0u;
constexpr u8 kSigNone = 1u;
constexpr u8 kSigLdunif = 2u;
constexpr u8 kSigLdtmu = 6u;
constexpr u8 kSigLdvary = 7u;
constexpr u8 kSigSmallImm = 13u;

constexpr u8 kCondNone = 0u;
constexpr u8 kCondPushz = 1u;
constexpr u8 kCondIfa = 2u;

// Add ALU opcodes
constexpr u8 kAddNop = 0x00u;
constexpr u8 kAddFadd = 0x01u;
constexpr u8 kAddFsub = 0x02u;
constexpr u8 kAddFmin = 0x03u;
constexpr u8 kAddFmax = 0x04u;
constexpr u8 kAddFfloor = 0x05u;
constexpr u8 kAddFcmp = 0x07u;
constexpr u8 kAddIadd = 0x08u;
constexpr u8 kAddIsub = 0x09u;
constexpr u8 kAddAnd = 0x0Au;
constexpr u8 kAddOr = 0x0Bu;
constexpr u8 kAddXor = 0x0Cu;
constexpr u8 kAddNot = 0x0Du;
constexpr u8 kAddShl = 0x0Eu;
constexpr u8 kAddShr = 0x0Fu;
constexpr u8 kAddFtos = 0x16u;
constexpr u8 kAddStof = 0x17u;
constexpr u8 kAddMov = 0x18u;
constexpr u8 kAddSel = 0x19u;

// V3D 7.1 native SFU Add opcodes (forbidden on V3D 4.2)
constexpr u8 kAddV71Recip = 0x30u;
constexpr u8 kAddV71Rsqrt = 0x31u;
constexpr u8 kAddV71Exp2 = 0x32u;
constexpr u8 kAddV71Log2 = 0x33u;
constexpr u8 kAddV71Sin = 0x34u;
constexpr u8 kAddV71Sqrt = 0x35u;

// Mul ALU opcodes
constexpr u8 kMulNop = 0x00u;
constexpr u8 kMulFmul = 0x01u;
constexpr u8 kMulSmul24 = 0x02u;

// Magic peripheral write addresses (magic_a = 1)
constexpr u8 kMagicVpm = 14u;
constexpr u8 kMagicTmud = 36u;
constexpr u8 kMagicTmus = 37u;
constexpr u8 kMagicTmut = 38u;
constexpr u8 kMagicTlbz = 41u;
constexpr u8 kMagicTlbu = 42u;

// V3D 4.2 magic SFU write addresses (forbidden on V3D 7.1)
constexpr u8 kMagicV42Recip = 52u;
constexpr u8 kMagicV42Rsqrt = 53u;
constexpr u8 kMagicV42Exp2 = 54u;
constexpr u8 kMagicV42Log2 = 55u;
constexpr u8 kMagicV42Sin = 56u;

inline u64 pack_qpu(u8 sig,
                    u8 cond,
                    u8 add_op,
                    u8 mul_op,
                    u8 waddr_a,
                    u8 waddr_m,
                    bool magic_a,
                    bool magic_m,
                    u8 ra,
                    u8 rb,
                    u8 mux = 0u,
                    u16 mods = 0u) noexcept {
    return (as<u64>(sig & 0x1Fu) << 59u) |
           (as<u64>(cond & 0x07u) << 56u) |
           (as<u64>(add_op & 0x3Fu) << 50u) |
           (as<u64>(mul_op & 0x1Fu) << 45u) |
           (as<u64>(waddr_a & 0x3Fu) << 39u) |
           (as<u64>(waddr_m & 0x3Fu) << 33u) |
           (magic_a ? (1ULL << 32u) : 0ULL) |
           (magic_m ? (1ULL << 31u) : 0ULL) |
           (as<u64>(ra & 0x3Fu) << 24u) |
           (as<u64>(rb & 0x3Fu) << 18u) |
           (as<u64>(mux & 0x3Fu) << 12u) |
           as<u64>(mods & 0x0FFFu);
}

inline void emit_qpu(Array<u8>& code, u64 insn) noexcept {
    const usize off = code.size();
    code.resize(off + 8u, u8{0});
    mem_copy(code.data() + off, &insn, 8u);
}

inline void emit_sfu(Array<u8>& code, u32 v3d_ver, u8 dst, u8 src, u8 v42_magic, u8 v71_op) noexcept {
    if (v3d_ver >= 71u) {
        emit_qpu(code, pack_qpu(kSigNone, kCondNone, v71_op, kMulNop, dst, 0u, false, false, src, 0u));
    } else {
        // V3D 4.2 writes SFU operand to magic register, waits 2 slots, reads r4 accumulator
        emit_qpu(code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, v42_magic, 0u, true, false, src, 0u));
        emit_qpu(code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
        emit_qpu(code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, dst, 0u, false, false, 4u, 0u, 1u));
    }
}

[[nodiscard]] constexpr bool is_v71_sfu_opcode(u8 op) noexcept {
    return op >= kAddV71Recip && op <= kAddV71Sqrt;
}

[[nodiscard]] constexpr bool is_v42_sfu_magic(u8 waddr) noexcept {
    return waddr >= kMagicV42Recip && waddr <= kMagicV42Sin;
}

} // namespace

Result<V3dQpuKernel> compile_v3d_qpu_shader(const GpuIrModule& ir, u32 v3d_ver) noexcept {
    if (v3d_ver != 42u && v3d_ver != 71u) {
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
        const Error e = lower_transcendentals(work, false);
        if (e.is_err()) return e;
    }
    if (!work.scalarized) {
        const Error e = scalarize_ir(work);
        if (e.is_err()) return e;
    }

    constexpr u32 kMaxRf = 58u;
    auto ra_r = analyze_liveness_and_alloc_regs(work, kMaxRf);
    if (ra_r.is_err()) return ra_r.error();
    const auto& ra = ra_r.value();

    auto rf_of = [&](u32 vreg) noexcept -> u8 {
        if (vreg == kGpuIrNoReg || as<usize>(vreg) >= ra.vreg_to_phys.size()) return 59u;
        const u32 p = ra.vreg_to_phys[vreg];
        return (p == kGpuIrNoReg) ? 59u : as<u8>(p % kMaxRf);
    };

    V3dQpuKernel out{};
    out.v3d_ver = v3d_ver;
    out.stage = ir.stage;
    out.unif_count = ir.const_vec4_count;
    out.vary_count = as<u32>(ir.varyings.size());
    out.rf_used = ra.phys_regs_used;

    for (const auto& in : work.insts) {
        const u8 d = rf_of(in.dst);
        const u8 s0 = rf_of(in.src[0]);
        const u8 s1 = rf_of(in.src[1]);
        const u8 s2 = rf_of(in.src[2]);

        switch (in.op) {
            case GpuIrOp::ImmFloat:
            case GpuIrOp::ImmInt:
            case GpuIrOp::ImmUInt:
            case GpuIrOp::ImmBool:
                emit_qpu(out.code, pack_qpu(kSigSmallImm, kCondNone, kAddMov, kMulNop, d, 0u, false, false, 0u, 0u));
                break;
            case GpuIrOp::LoadUniform:
            case GpuIrOp::LoadUniformDynamic:
                emit_qpu(out.code, pack_qpu(kSigLdunif, kCondNone, kAddMov, kMulNop, d, 0u, false, false, 0u, 0u));
                break;
            case GpuIrOp::LoadVarying:
                // ldvary followed by perspective-correct multiply by W (in rf60)
                emit_qpu(out.code, pack_qpu(kSigLdvary, kCondNone, kAddMov, kMulNop, d, 0u, false, false, 0u, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulFmul, 0u, d, false, false, d, 60u));
                break;
            case GpuIrOp::LoadAttrib:
            case GpuIrOp::LoadFragCoord:
            case GpuIrOp::LoadVertexId:
            case GpuIrOp::LoadInstanceId:
            case GpuIrOp::Mov:
            case GpuIrOp::ExtractLane:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, d, 0u, false, false, s0, 0u));
                break;
            case GpuIrOp::Neg:
            case GpuIrOp::INeg:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, d, 0u, false, false, s0, 0u, 0u, 0x01u));
                break;
            case GpuIrOp::Abs:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, d, 0u, false, false, s0, 0u, 0u, 0x02u));
                break;
            case GpuIrOp::Add: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFadd, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::Sub: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFsub, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::Mul: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulFmul, 0u, d, false, false, s0, s1)); break;
            case GpuIrOp::Fma:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulFmul, 0u, 61u, false, false, s0, s1));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFadd, kMulNop, d, 0u, false, false, 61u, s2));
                break;
            case GpuIrOp::Div:
                emit_sfu(out.code, v3d_ver, 61u, s1, kMagicV42Recip, kAddV71Recip);
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulFmul, 0u, d, false, false, s0, 61u));
                break;
            case GpuIrOp::Min: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFmin, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::Max: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFmax, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::Floor:
            case GpuIrOp::Ceil:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFfloor, kMulNop, d, 0u, false, false, s0, 0u));
                break;
            case GpuIrOp::Fract:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFfloor, kMulNop, 61u, 0u, false, false, s0, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFsub, kMulNop, d, 0u, false, false, s0, 61u));
                break;
            case GpuIrOp::Sin:
            case GpuIrOp::Cos:
                emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Sin, kAddV71Sin);
                break;
            case GpuIrOp::Exp2: emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Exp2, kAddV71Exp2); break;
            case GpuIrOp::Log2: emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Log2, kAddV71Log2); break;
            case GpuIrOp::Rcp: emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Recip, kAddV71Recip); break;
            case GpuIrOp::Rsq: emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Rsqrt, kAddV71Rsqrt); break;
            case GpuIrOp::Sqrt:
                if (v3d_ver >= 71u) {
                    emit_sfu(out.code, v3d_ver, d, s0, kMagicV42Rsqrt, kAddV71Sqrt);
                } else {
                    emit_sfu(out.code, v3d_ver, 61u, s0, kMagicV42Rsqrt, kAddV71Rsqrt);
                    emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulFmul, 0u, d, false, false, s0, 61u));
                }
                break;
            case GpuIrOp::F2I:
            case GpuIrOp::F2U:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddFtos, kMulNop, d, 0u, false, false, s0, 0u));
                break;
            case GpuIrOp::I2F:
            case GpuIrOp::U2F:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddStof, kMulNop, d, 0u, false, false, s0, 0u));
                break;
            case GpuIrOp::IAdd: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddIadd, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::ISub: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddIsub, kMulNop, d, 0u, false, false, s0, s1)); break;
            case GpuIrOp::IMul: emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulSmul24, 0u, d, false, false, s0, s1)); break;
            case GpuIrOp::BitAnd:
            case GpuIrOp::And:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddAnd, kMulNop, d, 0u, false, false, s0, s1));
                break;
            case GpuIrOp::BitOr:
            case GpuIrOp::Or:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddOr, kMulNop, d, 0u, false, false, s0, s1));
                break;
            case GpuIrOp::BitXor:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddXor, kMulNop, d, 0u, false, false, s0, s1));
                break;
            case GpuIrOp::Not:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNot, kMulNop, d, 0u, false, false, s0, 0u));
                break;
            case GpuIrOp::Shl:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddShl, kMulNop, d, 0u, false, false, s0, s1));
                break;
            case GpuIrOp::Shr:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddShr, kMulNop, d, 0u, false, false, s0, s1));
                break;
            case GpuIrOp::CmpEq:
            case GpuIrOp::CmpNe:
            case GpuIrOp::CmpLt:
            case GpuIrOp::CmpLe:
            case GpuIrOp::CmpGt:
            case GpuIrOp::CmpGe: {
                const u16 mode = as<u16>((as<u16>(in.op) & 0x0Fu) << 4u);
                emit_qpu(out.code, pack_qpu(kSigNone, kCondPushz, kAddFcmp, kMulNop, d, 0u, false, false, s0, s1, 0u, mode));
                break;
            }
            case GpuIrOp::Select:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondPushz, kAddMov, kMulNop, 0u, 0u, true, false, s0, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondIfa, kAddSel, kMulNop, d, 0u, false, false, s1, s2));
                break;
            case GpuIrOp::TexSample2D:
            case GpuIrOp::TexFetch2D:
                // Write TMUT (V coord), TMUS (S coord), thrsw + 2 delay slots + ldtmu
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, kMagicTmut, 0u, true, false, s1, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop,
                                            (in.op == GpuIrOp::TexFetch2D) ? kMagicTmud : kMagicTmus,
                                            0u, true, false, s0, 0u));
                emit_qpu(out.code, pack_qpu(kSigThrsw, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
                emit_qpu(out.code, pack_qpu(kSigLdtmu, kCondNone, kAddMov, kMulNop, d, 0u, false, false, 0u, 0u));
                out.uses_tmu = true;
                out.uses_thrsw = true;
                break;
            case GpuIrOp::Discard:
                emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, kMagicTlbz, 0u, true, false, 0u, 0u));
                break;
            case GpuIrOp::StoreFragColor:
                for (usize ch = 0u; ch < 4u; ++ch) {
                    if (in.src[ch] != kGpuIrNoReg) {
                        emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, kMagicTlbu, 0u, true, false, rf_of(in.src[ch]), 0u));
                    }
                }
                break;
            case GpuIrOp::StorePosition:
            case GpuIrOp::StoreVarying:
                for (usize ch = 0u; ch < 4u; ++ch) {
                    if (in.src[ch] != kGpuIrNoReg) {
                        emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddMov, kMulNop, kMagicVpm, 0u, true, false, rf_of(in.src[ch]), 0u));
                    }
                }
                break;
            default:
                break;
        }
    }

    // Mandatory thread switch + 2 delay slots to terminate QPU program
    emit_qpu(out.code, pack_qpu(kSigThrsw, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
    emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
    emit_qpu(out.code, pack_qpu(kSigNone, kCondNone, kAddNop, kMulNop, 0u, 0u, false, false, 0u, 0u));
    out.uses_thrsw = true;
    return out;
}

Result<V3dQpuDisasmSummary> validate_v3d_qpu_kernel(const V3dQpuKernel& kernel, u32 v3d_ver) noexcept {
    if ((v3d_ver != 42u && v3d_ver != 71u) || kernel.code.empty() || (kernel.code.size() % 8u) != 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    V3dQpuDisasmSummary sum{};
    const usize count = kernel.code.size() / 8u;
    for (usize i = 0u; i < count; ++i) {
        u64 insn = 0u;
        mem_copy(&insn, kernel.code.data() + i * 8u, 8u);
        const u8 sig = as<u8>((insn >> 59u) & 0x1Fu);
        const u8 add_op = as<u8>((insn >> 50u) & 0x3Fu);
        const u8 waddr_a = as<u8>((insn >> 39u) & 0x3Fu);
        const bool magic_a = ((insn >> 32u) & 1ULL) != 0ULL;

        if (sig > kSigSmallImm) {
            return Error{ErrorCode::InvalidData, as<i32>(i)};
        }
        // Strict V3D 4.2 vs V3D 7.1 cross-architecture encoding verification:
        if (v3d_ver == 42u && is_v71_sfu_opcode(add_op)) {
            return Error{ErrorCode::InvalidData, as<i32>(i)};
        }
        if (v3d_ver == 71u && magic_a && is_v42_sfu_magic(waddr_a)) {
            return Error{ErrorCode::InvalidData, as<i32>(i)};
        }

        if (sig == kSigThrsw) {
            ++sum.thrsw_count;
            if (i + 2u >= count) {
                sum.has_delay_slots_after_thrsw = false;
            }
        } else if (sig == kSigLdvary) {
            ++sum.ldvary_count;
        }
        if (magic_a && (waddr_a == kMagicTmus || waddr_a == kMagicTmud)) {
            ++sum.tmu_count;
        }
        ++sum.inst_count;
    }
    return sum;
}

} // namespace keel::bare
