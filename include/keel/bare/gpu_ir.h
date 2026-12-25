#pragma once

#include "keel/array.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::bare {

enum class GpuShaderStage : u8 {
    Vertex = 0,
    Fragment = 1,
};

enum class GpuIrBase : u8 {
    Void = 0,
    Bool = 1,
    Int = 2,
    UInt = 3,
    Float = 4,
    Sampler2D = 5,
};

struct GpuIrType {
    GpuIrBase base = GpuIrBase::Float;
    u8 comps = 1u;      // 1..4 for scalars/vectors; 4 for mat4 (cols = 4)
    u8 cols = 1u;       // 1 for scalar/vec, 4 for mat4
    u32 array_size = 0u; // 0 = non-array

    [[nodiscard]] constexpr bool is_int_like() const noexcept {
        return base == GpuIrBase::Int || base == GpuIrBase::UInt || base == GpuIrBase::Bool;
    }
    [[nodiscard]] constexpr bool is_matrix() const noexcept { return cols > 1u; }
    [[nodiscard]] constexpr bool is_float() const noexcept { return base == GpuIrBase::Float; }
};

enum class GpuIrOp : u16 {
    Nop = 0,
    // Constants & Moves
    ImmFloat,
    ImmInt,
    ImmUInt,
    ImmBool,
    Mov,
    ExtractLane,
    InsertLane,

    // Float ALU
    Add,
    Sub,
    Mul,
    Fma,
    Div,
    Mod,
    Neg,
    Abs,
    Min,
    Max,
    Clamp,
    Mix,
    Step,
    Smoothstep,
    Floor,
    Ceil,
    Fract,
    Sqrt,
    Rsq,
    Rcp,
    Exp,
    Exp2,
    Log,
    Log2,
    Pow,
    Sin,
    Cos,
    Tan,
    Atan2,
    Dot,
    Length,
    Normalize,
    Sign,
    Ddx,
    Ddy,

    // Integer & Bitwise ALU
    IAdd,
    ISub,
    IMul,
    IDiv,
    IMod,
    INeg,
    BitAnd,
    BitOr,
    BitXor,
    Shl,
    Shr,

    // Comparisons, Logic, Casts
    CmpEq,
    CmpNe,
    CmpLt,
    CmpLe,
    CmpGt,
    CmpGe,
    And,
    Or,
    Not,
    Select,
    F2I,
    F2U,
    I2F,
    U2F,

    // Shader I/O
    LoadAttrib,
    LoadUniform,
    LoadUniformDynamic,
    LoadVarying,
    LoadFragCoord,
    LoadVertexId,
    LoadInstanceId,
    StorePosition,
    StoreVarying,
    StoreFragColor,

    // Textures
    TexSample2D,
    TexFetch2D,

    // Structured Control Flow
    If,
    Else,
    EndIf,
    Loop,
    Break,
    Continue,
    EndLoop,
    Return,
    Discard,
};

inline constexpr u32 kGpuIrNoReg = 0xFFFFFFFFu;
inline constexpr usize kGpuIrMaxSrc = 4u;

struct GpuIrInst {
    GpuIrOp op = GpuIrOp::Nop;
    GpuIrType type{};
    u32 dst = kGpuIrNoReg;
    u32 src[kGpuIrMaxSrc]{kGpuIrNoReg, kGpuIrNoReg, kGpuIrNoReg, kGpuIrNoReg};
    u8 write_mask = 0xFu;
    u8 src_swiz[kGpuIrMaxSrc][4]{
        {0u, 1u, 2u, 3u},
        {0u, 1u, 2u, 3u},
        {0u, 1u, 2u, 3u},
        {0u, 1u, 2u, 3u},
    };
    u8 src_neg = 0u;
    u8 src_abs = 0u;
    u32 aux0 = 0u; // slot / reg index / lane index
    u32 aux1 = 0u; // array size / component / extra
    f32 imm_f = 0.0f;
    i32 imm_i = 0;
};

struct GpuIrAttribDecl {
    String name{};
    u32 location = 0u;
    u32 in_index = 0u;
    u8 components = 4u;
};

struct GpuIrVaryingDecl {
    String name{};
    u32 reg_index = 0u;
    u32 generic_slot = 0u;
    u8 components = 4u;
    bool is_flat = false;
    bool is_int = false;
};

struct GpuIrUniformDecl {
    String name{};
    u32 slot = 0u;
    u32 array_size = 1u;
    u8 components = 4u;
    GpuIrBase base = GpuIrBase::Float;
    u8 cols = 1u; // 4 for mat4 (consumes 4 * array_size vec4 slots)
};

struct GpuIrModule {
    GpuShaderStage stage = GpuShaderStage::Vertex;
    Array<GpuIrAttribDecl> attribs{};
    Array<GpuIrVaryingDecl> varyings{};
    Array<GpuIrUniformDecl> uniforms{};
    Array<GpuIrInst> insts{};
    Array<GpuIrType> vreg_types{};
    u32 const_vec4_count = 0u;
    u32 sampler_count = 0u;
    u32 out_color_count = 1u;
    bool uses_vertex_id = false;
    bool uses_instance_id = false;
    bool uses_frag_coord = false;
    bool uses_discard = false;
    bool uses_derivatives = false;
    bool uses_addr = false;
    bool transcendentals_lowered = false;
    bool scalarized = false;

    [[nodiscard]] u32 alloc_vreg(GpuIrType ty) noexcept {
        const u32 id = as<u32>(vreg_types.size());
        vreg_types.push_back(ty);
        return id;
    }
};

struct GpuIrLiveRange {
    u32 first_def = 0u;
    u32 last_use = 0u;
    bool valid = false;
};

struct GpuIrRegAllocResult {
    Array<GpuIrLiveRange> ranges{};
    Array<u32> vreg_to_phys{};
    u32 phys_regs_used = 0u;
    bool spilled = false;
};

/// Parses GLSL ES 3.0 / 2.0 vertex or fragment shader source into `KeelGpuIr`.
[[nodiscard]] Result<GpuIrModule> glsl_to_gpu_ir(GpuShaderStage stage,
                                                 StringRef source) noexcept;

/// Lowers `Atan2`, `Pow`, `Mod`, `Tan`, `Exp`, `Log` (and optionally `Sin`/`Cos`
/// via Cody-Waite range reduction + minimax polynomial) into elementary ALU ops.
[[nodiscard]] Error lower_transcendentals(GpuIrModule& mod,
                                          bool lower_trig = true) noexcept;

/// Splits vector ALU / compare / select / constant instructions into scalar
/// 1-component instructions suitable for Intel EU, V3D QPU, and Mali ISAs.
[[nodiscard]] Error scalarize_ir(GpuIrModule& mod) noexcept;

/// Performs loop-aware liveness analysis and linear-scan register allocation.
/// Returns `ErrorCode::OutOfRange` if `max_phys_regs` is exceeded (spill detected).
[[nodiscard]] Result<GpuIrRegAllocResult> analyze_liveness_and_alloc_regs(
    const GpuIrModule& mod,
    u32 max_phys_regs
) noexcept;

/// Links matching varying names between VS and FS `GpuIrModule`s so they share
/// identical `generic_slot` indices.
[[nodiscard]] Error link_ir_varyings(GpuIrModule& vs,
                                     GpuIrModule& fs) noexcept;

} // namespace keel::bare
