#include "keel/bare/gpu_ir.h"
#include "keel/bare/virgl_gles3.h"
#include "keel/format.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

inline void tgsi_append_char(String& dst, char c) noexcept {
    dst.append(StringRef(&c, 1u));
}

inline void tgsi_append_u32(String& dst, u32 v) noexcept {
    FixedString<16> tmp{};
    format_into(tmp, "{}", v);
    dst.append(tmp.as_ref());
}

inline void tgsi_append_i32(String& dst, i32 v) noexcept {
    FixedString<16> tmp{};
    format_into(tmp, "{}", v);
    dst.append(tmp.as_ref());
}

inline void tgsi_append_f32(String& dst, f32 v) noexcept {
    if (v == 0.0f) {
        dst.append("0.0000");
        return;
    }
    f64 d = as<f64>(v);
    if (d < 0.0) {
        tgsi_append_char(dst, '-');
        d = -d;
    }
    if (d >= 1.0e7 || (d > 0.0 && d < 1.0e-5)) {
        i32 exp = 0;
        while (d >= 10.0 && exp < 38) { d *= 0.1; ++exp; }
        while (d < 1.0 && exp > -38) { d *= 10.0; --exp; }
        const i64 scaled = as<i64>(d * 1000000.0 + 0.5);
        const u32 ip = as<u32>(scaled / 1000000);
        const u32 fp = as<u32>(scaled % 1000000);
        FixedString<32> tmp{};
        format_into(tmp, "{}.{:06}e{}", ip, fp, exp);
        dst.append(tmp.as_ref());
    } else {
        const i64 scaled = as<i64>(d * 10000000.0 + 0.5);
        const u64 ip = as<u64>(scaled / 10000000);
        const u64 fp = as<u64>(scaled % 10000000);
        FixedString<32> tmp{};
        format_into(tmp, "{}.{:07}", ip, fp);
        dst.append(tmp.as_ref());
    }
}

[[nodiscard]] inline i32 tgsi_parse_i32_dec(StringRef s) noexcept {
    usize i = 0u;
    bool neg = false;
    if (i < s.size() && s[i] == '-') { neg = true; ++i; }
    i64 v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + as<i64>(s[i++] - '0');
    }
    return as<i32>(neg ? -v : v);
}

[[nodiscard]] constexpr char tgsi_swiz_char(u8 ch) noexcept {
    constexpr char kMap[4] = {'x', 'y', 'z', 'w'};
    return kMap[ch & 3u];
}

enum class TgsiRegFile : u8 {
    Temp = 0,
    Const,
    In,
    Out,
    Sv,
    Imm,
    Samp,
};

struct TgsiOperand {
    TgsiRegFile file = TgsiRegFile::Temp;
    u32 reg = 0u;
    u8 comps = 1u;
    u8 swiz[4]{0u, 1u, 2u, 3u};
};

struct TgsiImmEntry {
    bool is_int = false;
    f32 fv[4]{};
    i32 iv[4]{};
    u8 count = 0u;
};

class IrToTgsiEmitter {
public:
    explicit IrToTgsiEmitter(const GpuIrModule& ir) noexcept : m_ir(ir) {}

    [[nodiscard]] Result<VirglTranslatedShader> emit() noexcept {
        VirglTranslatedShader out{};
        out.stage = (m_ir.stage == GpuShaderStage::Vertex) ? VirglShaderStage::Vertex : VirglShaderStage::Fragment;
        out.const_vec4_count = m_ir.const_vec4_count;
        out.sampler_count = m_ir.sampler_count;
        out.out_color_count = m_ir.out_color_count;
        out.uses_vertex_id = m_ir.uses_vertex_id;
        out.uses_instance_id = m_ir.uses_instance_id;
        out.uses_discard = m_ir.uses_discard;

        for (const auto& a : m_ir.attribs) {
            out.attribs.push_back(VirglAttribDecl{String::from(a.name.as_ref()), a.location, a.in_index, a.components});
        }
        for (const auto& v : m_ir.varyings) {
            out.varyings.push_back(VirglVaryingDecl{String::from(v.name.as_ref()), v.reg_index, v.generic_slot, v.components, v.is_flat, v.is_int});
        }
        for (const auto& u : m_ir.uniforms) {
            VirglScalarType st = VirglScalarType::Float;
            if (u.base == GpuIrBase::Sampler2D) st = VirglScalarType::Sampler2D;
            else if (u.base == GpuIrBase::Int || u.base == GpuIrBase::UInt || u.base == GpuIrBase::Bool) st = VirglScalarType::Int;
            const u32 total_slots = u.array_size * as<u32>((u.cols > 1u) ? u.cols : 1u);
            out.uniforms.push_back(VirglUniformDecl{String::from(u.name.as_ref()), u.slot, total_slots, u.components, st});
        }

        const usize n_vregs = m_ir.vreg_types.size();
        Array<u32> def_count;
        def_count.resize(n_vregs, 0u);
        m_vreg_comps.resize(n_vregs, 1u);
        m_ops.resize(n_vregs, TgsiOperand{});
        m_mapped.resize(n_vregs, false);
        for (usize v = 0u; v < n_vregs; ++v) {
            const u8 tc = m_ir.vreg_types[v].comps;
            m_vreg_comps[v] = (tc >= 1u && tc <= 4u) ? tc : u8{1u};
        }
        for (const auto& in : m_ir.insts) {
            if (in.dst != kGpuIrNoReg && as<usize>(in.dst) < n_vregs) {
                ++def_count[in.dst];
                u8 wm_c = 1u;
                if ((in.write_mask & 0x8u) != 0u) wm_c = 4u;
                else if ((in.write_mask & 0x4u) != 0u) wm_c = 3u;
                else if ((in.write_mask & 0x2u) != 0u) wm_c = 2u;
                if (wm_c > m_vreg_comps[in.dst]) m_vreg_comps[in.dst] = wm_c;
                if (in.type.comps <= 4u && in.type.comps > m_vreg_comps[in.dst]) {
                    m_vreg_comps[in.dst] = in.type.comps;
                }
            }
        }

        // Pre-assign system value & frag coord indices
        u32 next_sv = 0u;
        if (m_ir.stage == GpuShaderStage::Vertex) {
            if (m_ir.uses_vertex_id) m_sv_vid = next_sv++;
            if (m_ir.uses_instance_id) m_sv_iid = next_sv++;
        }
        if (m_ir.stage == GpuShaderStage::Fragment && m_ir.uses_frag_coord) {
            m_frag_coord_in = as<u32>(m_ir.varyings.size());
        }

        // Emit body instructions
        for (const auto& in : m_ir.insts) {
            emit_inst(in, def_count);
            if (m_err.is_err()) return m_err;
        }
        m_body.append("END\n");

        // Assemble final TGSI text
        String full;
        full.reserve(m_body.size() + 1024u);
        full.append((m_ir.stage == GpuShaderStage::Vertex) ? "VERT\n" : "FRAG\n");
        if (m_ir.stage == GpuShaderStage::Fragment) {
            full.append("PROPERTY FS_COORD_ORIGIN UPPER_LEFT\n");
            full.append("PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n");
        }

        if (m_ir.stage == GpuShaderStage::Vertex) {
            for (const auto& a : out.attribs) {
                full.append("DCL IN["); tgsi_append_u32(full, a.in_index); full.append("]\n");
            }
        } else {
            for (const auto& v : out.varyings) {
                full.append("DCL IN["); tgsi_append_u32(full, v.reg_index);
                full.append("], GENERIC["); tgsi_append_u32(full, v.generic_slot);
                full.append(v.is_flat ? "], CONSTANT\n" : "], PERSPECTIVE\n");
            }
            if (m_ir.uses_frag_coord) {
                full.append("DCL IN["); tgsi_append_u32(full, m_frag_coord_in); full.append("], POSITION\n");
            }
        }

        if (m_ir.stage == GpuShaderStage::Vertex) {
            full.append("DCL OUT[0], POSITION\n");
            for (const auto& v : out.varyings) {
                full.append("DCL OUT["); tgsi_append_u32(full, v.reg_index);
                full.append("], GENERIC["); tgsi_append_u32(full, v.generic_slot);
                full.append("]\n");
            }
        } else {
            for (u32 c = 0u; c < out.out_color_count; ++c) {
                full.append("DCL OUT["); tgsi_append_u32(full, c);
                full.append(c == 0u ? "], COLOR\n" : "], COLOR[1]\n");
            }
        }

        if (m_ir.stage == GpuShaderStage::Vertex) {
            if (m_ir.uses_vertex_id) { full.append("DCL SV["); tgsi_append_u32(full, m_sv_vid); full.append("], VERTEXID\n"); }
            if (m_ir.uses_instance_id) { full.append("DCL SV["); tgsi_append_u32(full, m_sv_iid); full.append("], INSTANCEID\n"); }
        }

        if (out.const_vec4_count > 0u) {
            full.append("DCL CONST[0][0.."); tgsi_append_u32(full, out.const_vec4_count - 1u); full.append("]\n");
        }
        for (u32 s = 0u; s < out.sampler_count; ++s) {
            full.append("DCL SAMP["); tgsi_append_u32(full, s);
            full.append("]\nDCL SVIEW["); tgsi_append_u32(full, s);
            full.append("], 2D, FLOAT\n");
        }
        if (m_next_temp > 0u) {
            full.append("DCL TEMP[0.."); tgsi_append_u32(full, m_next_temp - 1u); full.append("]\n");
        }
        if (m_uses_addr) {
            full.append("DCL ADDR[0]\n");
        }
        for (usize k = 0u; k < m_imms.size(); ++k) {
            const auto& im = m_imms[k];
            full.append("IMM["); tgsi_append_u32(full, as<u32>(k));
            full.append(im.is_int ? "] INT32 {" : "] FLT32 {");
            for (u8 c = 0u; c < 4u; ++c) {
                if (c > 0u) full.append(", ");
                if (im.is_int) tgsi_append_i32(full, (c < im.count) ? im.iv[c] : 0);
                else tgsi_append_f32(full, (c < im.count) ? im.fv[c] : 0.0f);
            }
            full.append("}\n");
        }
        full.append(m_body.as_ref());
        out.tgsi = keel::move(full);
        return keel::move(out);
    }

private:
    const GpuIrModule& m_ir;
    String m_body{};
    Array<TgsiImmEntry> m_imms{};
    Array<u8> m_vreg_comps{};
    Array<TgsiOperand> m_ops{};
    Array<bool> m_mapped{};
    u32 m_next_temp = 0u;
    u32 m_sv_vid = 0u;
    u32 m_sv_iid = 0u;
    u32 m_frag_coord_in = 0u;
    bool m_uses_addr = false;
    bool m_has_neg1 = false;
    TgsiOperand m_neg1_op{};
    Error m_err = Error::ok();

    [[nodiscard]] u32 alloc_temp() noexcept { return m_next_temp++; }

    [[nodiscard]] TgsiOperand make_imm_f(f32 v) noexcept {
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (m_imms[k].is_int) continue;
            for (u8 c = 0u; c < m_imms[k].count; ++c) {
                if (m_imms[k].fv[c] == v) {
                    return TgsiOperand{TgsiRegFile::Imm, as<u32>(k), 1u, {c, c, c, c}};
                }
            }
        }
        if (m_imms.empty() || m_imms.back().is_int || m_imms.back().count >= 4u) {
            TgsiImmEntry e{}; e.is_int = false; m_imms.push_back(e);
        }
        auto& last = m_imms.back();
        const u8 ch = last.count++;
        last.fv[ch] = v;
        return TgsiOperand{TgsiRegFile::Imm, as<u32>(m_imms.size() - 1u), 1u, {ch, ch, ch, ch}};
    }

    [[nodiscard]] TgsiOperand make_imm_i(i32 v) noexcept {
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (!m_imms[k].is_int) continue;
            for (u8 c = 0u; c < m_imms[k].count; ++c) {
                if (m_imms[k].iv[c] == v) {
                    return TgsiOperand{TgsiRegFile::Imm, as<u32>(k), 1u, {c, c, c, c}};
                }
            }
        }
        TgsiImmEntry* slot = nullptr;
        u32 idx = 0u;
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (m_imms[k].is_int && m_imms[k].count < 4u) { slot = &m_imms[k]; idx = as<u32>(k); break; }
        }
        if (!slot) {
            TgsiImmEntry e{}; e.is_int = true; m_imms.push_back(e);
            slot = &m_imms.back(); idx = as<u32>(m_imms.size() - 1u);
        }
        const u8 ch = slot->count++;
        slot->iv[ch] = v;
        return TgsiOperand{TgsiRegFile::Imm, idx, 1u, {ch, ch, ch, ch}};
    }

    [[nodiscard]] TgsiOperand get_or_alloc_temp(u32 vreg, u8 comps) noexcept {
        u8 c = (comps >= 1u && comps <= 4u) ? comps : u8{1u};
        if (vreg != kGpuIrNoReg && as<usize>(vreg) < m_vreg_comps.size() && m_vreg_comps[vreg] > c) {
            c = m_vreg_comps[vreg];
        }
        if (!m_mapped[vreg]) {
            m_ops[vreg] = TgsiOperand{TgsiRegFile::Temp, alloc_temp(), c, {0u, 1u, 2u, 3u}};
            m_mapped[vreg] = true;
        } else if (c > m_ops[vreg].comps) {
            m_ops[vreg].comps = c;
        }
        return m_ops[vreg];
    }

    [[nodiscard]] TgsiOperand get_src(u32 vreg) const noexcept {
        if (vreg == kGpuIrNoReg || as<usize>(vreg) >= m_ops.size()) {
            return TgsiOperand{TgsiRegFile::Temp, 0u, 1u, {0u, 0u, 0u, 0u}};
        }
        return m_ops[vreg];
    }

    void fmt_reg(TgsiRegFile f, u32 reg) noexcept {
        switch (f) {
            case TgsiRegFile::Temp: m_body.append("TEMP["); break;
            case TgsiRegFile::Const: m_body.append("CONST[0]["); break;
            case TgsiRegFile::In: m_body.append("IN["); break;
            case TgsiRegFile::Out: m_body.append("OUT["); break;
            case TgsiRegFile::Sv: m_body.append("SV["); break;
            case TgsiRegFile::Imm: m_body.append("IMM["); break;
            case TgsiRegFile::Samp: m_body.append("SAMP["); break;
        }
        tgsi_append_u32(m_body, reg);
        tgsi_append_char(m_body, ']');
    }

    void fmt_mask(u8 mask) noexcept {
        tgsi_append_char(m_body, '.');
        for (u8 c = 0u; c < 4u; ++c) {
            if ((mask & (1u << c)) != 0u) tgsi_append_char(m_body, tgsi_swiz_char(c));
        }
    }

    void fmt_src(const TgsiOperand& op, const u8 swiz[4], bool neg = false, bool abs_m = false) noexcept {
        if (neg) tgsi_append_char(m_body, '-');
        if (abs_m) tgsi_append_char(m_body, '|');
        fmt_reg(op.file, op.reg);
        if (op.file != TgsiRegFile::Samp) {
            tgsi_append_char(m_body, '.');
            for (u8 c = 0u; c < 4u; ++c) {
                const u8 sc = (op.comps == 1u) ? op.swiz[0] : op.swiz[swiz[c] & 3u];
                tgsi_append_char(m_body, tgsi_swiz_char(sc));
            }
        }
        if (abs_m) tgsi_append_char(m_body, '|');
    }

    void emit_1(StringRef mnem, const TgsiOperand& dst, u8 mask, const TgsiOperand& a, const u8 sa[4], bool neg = false, bool abs_m = false) noexcept {
        m_body.append(mnem); tgsi_append_char(m_body, ' ');
        fmt_reg(dst.file, dst.reg); fmt_mask(mask); m_body.append(", ");
        fmt_src(a, sa, neg, abs_m); tgsi_append_char(m_body, '\n');
    }

    void emit_2(StringRef mnem, const TgsiOperand& dst, u8 mask,
                const TgsiOperand& a, const u8 sa[4],
                const TgsiOperand& b, const u8 sb[4], bool neg_b = false) noexcept {
        m_body.append(mnem); tgsi_append_char(m_body, ' ');
        fmt_reg(dst.file, dst.reg); fmt_mask(mask); m_body.append(", ");
        fmt_src(a, sa); m_body.append(", ");
        fmt_src(b, sb, neg_b); tgsi_append_char(m_body, '\n');
    }

    void emit_3(StringRef mnem, const TgsiOperand& dst, u8 mask,
                const TgsiOperand& a, const u8 sa[4],
                const TgsiOperand& b, const u8 sb[4],
                const TgsiOperand& c, const u8 sc[4]) noexcept {
        m_body.append(mnem); tgsi_append_char(m_body, ' ');
        fmt_reg(dst.file, dst.reg); fmt_mask(mask); m_body.append(", ");
        fmt_src(a, sa); m_body.append(", ");
        fmt_src(b, sb); m_body.append(", ");
        fmt_src(c, sc); tgsi_append_char(m_body, '\n');
    }

    void emit_inst(const GpuIrInst& in, const Array<u32>& def_count) noexcept {
        const u8 id_sw[4]{0u, 1u, 2u, 3u};
        const u8 z_sw[4]{0u, 0u, 0u, 0u};

        // Single-definition constants map directly to IMM[k] without TEMP allocation.
        if (in.op == GpuIrOp::ImmFloat || in.op == GpuIrOp::ImmInt ||
            in.op == GpuIrOp::ImmUInt || in.op == GpuIrOp::ImmBool) {
            const TgsiOperand im = (in.op == GpuIrOp::ImmFloat) ? make_imm_f(in.imm_f) : make_imm_i(in.imm_i);
            if (in.dst != kGpuIrNoReg && def_count[in.dst] == 1u && !m_mapped[in.dst] &&
                in.write_mask == 1u && m_vreg_comps[in.dst] == 1u) {
                m_ops[in.dst] = im;
                m_mapped[in.dst] = true;
                return;
            }
            const TgsiOperand dst = get_or_alloc_temp(in.dst, in.type.comps);
            emit_1("MOV", dst, in.write_mask, im, id_sw);
            return;
        }

        // Single-definition I/O loads map straight to hardware register file.
        if (in.op == GpuIrOp::LoadAttrib || in.op == GpuIrOp::LoadVarying ||
            in.op == GpuIrOp::LoadUniform || in.op == GpuIrOp::LoadFragCoord ||
            in.op == GpuIrOp::LoadVertexId || in.op == GpuIrOp::LoadInstanceId) {
            TgsiOperand hw{};
            if (in.op == GpuIrOp::LoadAttrib) hw = TgsiOperand{TgsiRegFile::In, in.aux0, in.type.comps, {0u, 1u, 2u, 3u}};
            else if (in.op == GpuIrOp::LoadVarying) hw = TgsiOperand{TgsiRegFile::In, in.aux0, in.type.comps, {0u, 1u, 2u, 3u}};
            else if (in.op == GpuIrOp::LoadUniform) hw = TgsiOperand{TgsiRegFile::Const, in.aux0, in.type.comps, {0u, 1u, 2u, 3u}};
            else if (in.op == GpuIrOp::LoadFragCoord) hw = TgsiOperand{TgsiRegFile::In, m_frag_coord_in, 4u, {0u, 1u, 2u, 3u}};
            else if (in.op == GpuIrOp::LoadVertexId) hw = TgsiOperand{TgsiRegFile::Sv, m_sv_vid, 1u, {0u, 0u, 0u, 0u}};
            else hw = TgsiOperand{TgsiRegFile::Sv, m_sv_iid, 1u, {0u, 0u, 0u, 0u}};

            if (in.dst != kGpuIrNoReg && def_count[in.dst] == 1u && !m_mapped[in.dst]) {
                m_ops[in.dst] = hw;
                m_mapped[in.dst] = true;
                return;
            }
            const TgsiOperand dst = get_or_alloc_temp(in.dst, in.type.comps);
            emit_1("MOV", dst, in.write_mask, hw, id_sw);
            return;
        }

        if (in.op == GpuIrOp::LoadUniformDynamic) {
            m_uses_addr = true;
            m_body.append("UARL ADDR[0].x, ");
            fmt_src(get_src(in.src[0]), in.src_swiz[0]);
            tgsi_append_char(m_body, '\n');
            const TgsiOperand dst = get_or_alloc_temp(in.dst, in.type.comps);
            m_body.append("MOV ");
            fmt_reg(dst.file, dst.reg);
            fmt_mask(in.write_mask);
            m_body.append(", CONST[0][ADDR[0].x+");
            tgsi_append_u32(m_body, in.aux0);
            m_body.append("].xyzw\n");
            return;
        }

        if (in.op == GpuIrOp::StorePosition || in.op == GpuIrOp::StoreVarying || in.op == GpuIrOp::StoreFragColor) {
            const u32 out_reg = (in.op == GpuIrOp::StorePosition) ? 0u : in.aux0;
            const TgsiOperand dst{TgsiRegFile::Out, out_reg, 4u, {0u, 1u, 2u, 3u}};
            emit_1("MOV", dst, in.write_mask, get_src(in.src[0]), in.src_swiz[0]);
            return;
        }

        if (in.op == GpuIrOp::If) {
            m_body.append("UIF ");
            fmt_src(get_src(in.src[0]), z_sw);
            tgsi_append_char(m_body, '\n');
            return;
        }
        if (in.op == GpuIrOp::Else) { m_body.append("ELSE\n"); return; }
        if (in.op == GpuIrOp::EndIf) { m_body.append("ENDIF\n"); return; }
        if (in.op == GpuIrOp::Loop) { m_body.append("BGNLOOP\n"); return; }
        if (in.op == GpuIrOp::Break) { m_body.append("BRK\n"); return; }
        if (in.op == GpuIrOp::Continue) { m_body.append("CONT\n"); return; }
        if (in.op == GpuIrOp::EndLoop) { m_body.append("ENDLOOP\n"); return; }
        if (in.op == GpuIrOp::Return) { return; }
        if (in.op == GpuIrOp::Discard) {
            if (!m_has_neg1) { m_neg1_op = make_imm_f(-1.0f); m_has_neg1 = true; }
            m_body.append("KILL_IF ");
            fmt_src(m_neg1_op, z_sw);
            tgsi_append_char(m_body, '\n');
            return;
        }

        if (in.op == GpuIrOp::TexSample2D) {
            const u32 uv_t = alloc_temp();
            const TgsiOperand uv_op{TgsiRegFile::Temp, uv_t, 4u, {0u, 1u, 2u, 3u}};
            emit_1("MOV", uv_op, 0x3u, get_src(in.src[0]), in.src_swiz[0]);
            emit_1("MOV", uv_op, 0xCu, make_imm_f(0.0f), z_sw);
            const TgsiOperand dst = get_or_alloc_temp(in.dst, 4u);
            m_body.append("TEX ");
            fmt_reg(dst.file, dst.reg);
            m_body.append(".xyzw, ");
            fmt_reg(uv_op.file, uv_op.reg);
            m_body.append(".xyzw, SAMP[");
            tgsi_append_u32(m_body, in.aux0);
            m_body.append("], 2D\n");
            return;
        }
        if (in.op == GpuIrOp::TexFetch2D) {
            const u32 ct = alloc_temp();
            const TgsiOperand c_op{TgsiRegFile::Temp, ct, 4u, {0u, 1u, 2u, 3u}};
            emit_1("MOV", c_op, 0x3u, get_src(in.src[0]), in.src_swiz[0]);
            emit_1("MOV", c_op, 0x4u, make_imm_i(0), z_sw);
            emit_1("MOV", c_op, 0x8u, get_src(in.src[1]), in.src_swiz[1]);
            const TgsiOperand dst = get_or_alloc_temp(in.dst, 4u);
            m_body.append("TXF ");
            fmt_reg(dst.file, dst.reg);
            m_body.append(".xyzw, ");
            fmt_reg(c_op.file, c_op.reg);
            m_body.append(".xyzw, SAMP[");
            tgsi_append_u32(m_body, in.aux0);
            m_body.append("], 2D\n");
            return;
        }

        const TgsiOperand dst = get_or_alloc_temp(in.dst, in.type.comps);
        const TgsiOperand s0 = get_src(in.src[0]);
        const TgsiOperand s1 = get_src(in.src[1]);
        const TgsiOperand s2 = get_src(in.src[2]);
        const bool is_int = (in.type.base == GpuIrBase::Int || in.type.base == GpuIrBase::UInt || in.type.base == GpuIrBase::Bool);

        switch (in.op) {
            case GpuIrOp::Mov: emit_1("MOV", dst, in.write_mask, s0, in.src_swiz[0], (in.src_neg & 1u) != 0u, (in.src_abs & 1u) != 0u); break;
            case GpuIrOp::Neg: emit_1("MOV", dst, in.write_mask, s0, in.src_swiz[0], true, false); break;
            case GpuIrOp::Abs: emit_1("MOV", dst, in.write_mask, s0, in.src_swiz[0], false, true); break;
            case GpuIrOp::Add: emit_2("ADD", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Sub: emit_2("ADD", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1], true); break;
            case GpuIrOp::Mul: emit_2("MUL", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Fma: emit_3("MAD", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1], s2, in.src_swiz[2]); break;
            case GpuIrOp::Div: emit_2("DIV", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Min: emit_2("MIN", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Max: emit_2("MAX", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Floor: emit_1("FLR", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Ceil: emit_1("CEIL", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Fract: emit_1("FRC", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Sqrt: emit_1("SQRT", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Rsq: emit_1("RSQ", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Rcp: emit_1("RCP", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Exp2: emit_1("EX2", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Log2: emit_1("LG2", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Sin: emit_1("SIN", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Cos: emit_1("COS", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Ddx: emit_1("DDX", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Ddy: emit_1("DDY", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Clamp: {
                const TgsiOperand tmp{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_2("MAX", tmp, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                emit_2("MIN", dst, in.write_mask, tmp, id_sw, s2, in.src_swiz[2]);
                break;
            }
            case GpuIrOp::Mix: {
                const TgsiOperand diff{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_2("ADD", diff, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0], true);
                emit_3("MAD", dst, in.write_mask, diff, id_sw, s2, in.src_swiz[2], s0, in.src_swiz[0]);
                break;
            }
            case GpuIrOp::Step: {
                const TgsiOperand m{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_2("FSGE", m, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0]);
                emit_3("UCMP", dst, in.write_mask, m, id_sw, make_imm_f(1.0f), z_sw, make_imm_f(0.0f), z_sw);
                break;
            }
            case GpuIrOp::Smoothstep: {
                const u8 msk = in.write_mask;
                const TgsiOperand num{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand den{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand t{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand t2{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand k{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_2("ADD", num, msk, s2, in.src_swiz[2], s0, in.src_swiz[0], true);
                emit_2("ADD", den, msk, s1, in.src_swiz[1], s0, in.src_swiz[0], true);
                emit_2("DIV", t, msk, num, id_sw, den, id_sw);
                emit_2("MAX", t, msk, t, id_sw, make_imm_f(0.0f), z_sw);
                emit_2("MIN", t, msk, t, id_sw, make_imm_f(1.0f), z_sw);
                emit_2("MUL", t2, msk, t, id_sw, t, id_sw);
                emit_2("MUL", k, msk, t, id_sw, make_imm_f(2.0f), z_sw);
                emit_2("ADD", k, msk, make_imm_f(3.0f), z_sw, k, id_sw, true);
                emit_2("MUL", dst, msk, t2, id_sw, k, id_sw);
                break;
            }
            case GpuIrOp::Sign: {
                const u8 msk = in.write_mask;
                const TgsiOperand z = make_imm_f(0.0f), o = make_imm_f(1.0f);
                const TgsiOperand gt{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand lt{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand p{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                const TgsiOperand n{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_2("FSLT", gt, msk, z, z_sw, s0, in.src_swiz[0]);
                emit_2("FSLT", lt, msk, s0, in.src_swiz[0], z, z_sw);
                emit_3("UCMP", p, msk, gt, id_sw, o, z_sw, z, z_sw);
                emit_3("UCMP", n, msk, lt, id_sw, o, z_sw, z, z_sw);
                emit_2("ADD", dst, msk, p, id_sw, n, id_sw, true);
                break;
            }
            case GpuIrOp::Dot: {
                const u32 n = in.aux1;
                if (n == 2u) emit_2("DP2", dst, 1u, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                else if (n == 3u) emit_2("DP3", dst, 1u, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                else if (n == 4u) emit_2("DP4", dst, 1u, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                else emit_2("MUL", dst, 1u, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                break;
            }
            case GpuIrOp::Length: {
                const u32 n = in.aux1;
                const TgsiOperand d{TgsiRegFile::Temp, alloc_temp(), 1u, {0u, 0u, 0u, 0u}};
                if (n == 2u) emit_2("DP2", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                else if (n == 3u) emit_2("DP3", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                else if (n == 4u) emit_2("DP4", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                else emit_2("MUL", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                emit_1("SQRT", dst, 1u, d, z_sw);
                break;
            }
            case GpuIrOp::Normalize: {
                const u32 n = (in.aux1 >= 1u && in.aux1 <= 4u) ? in.aux1 : as<u32>(in.type.comps);
                const TgsiOperand d{TgsiRegFile::Temp, alloc_temp(), 1u, {0u, 0u, 0u, 0u}};
                if (n == 2u) emit_2("DP2", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                else if (n == 3u) emit_2("DP3", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                else emit_2("DP4", d, 1u, s0, in.src_swiz[0], s0, in.src_swiz[0]);
                emit_2("MAX", d, 1u, d, z_sw, make_imm_f(1.0e-12f), z_sw);
                const TgsiOperand inv{TgsiRegFile::Temp, alloc_temp(), 1u, {0u, 0u, 0u, 0u}};
                emit_1("RSQ", inv, 1u, d, z_sw);
                emit_2("MUL", dst, in.write_mask, s0, in.src_swiz[0], inv, z_sw);
                break;
            }
            case GpuIrOp::IAdd: emit_2("UADD", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::ISub: {
                const TgsiOperand neg{TgsiRegFile::Temp, alloc_temp(), in.type.comps, {0u, 1u, 2u, 3u}};
                emit_1("INEG", neg, in.write_mask, s1, in.src_swiz[1]);
                emit_2("UADD", dst, in.write_mask, s0, in.src_swiz[0], neg, id_sw);
                break;
            }
            case GpuIrOp::IMul: emit_2("UMUL", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::IDiv: emit_2("IDIV", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::IMod: emit_2("MOD", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::INeg: emit_1("INEG", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::BitAnd: case GpuIrOp::And: emit_2("AND", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::BitOr: case GpuIrOp::Or: emit_2("OR", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::BitXor: emit_2("XOR", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Shl: emit_2("SHL", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Shr: emit_2("ISHR", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]); break;
            case GpuIrOp::Not: emit_1("NOT", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::Select: emit_3("UCMP", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1], s2, in.src_swiz[2]); break;
            case GpuIrOp::F2I: case GpuIrOp::F2U: emit_1("F2I", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::I2F: case GpuIrOp::U2F: emit_1("I2F", dst, in.write_mask, s0, in.src_swiz[0]); break;
            case GpuIrOp::CmpEq:
            case GpuIrOp::CmpNe:
            case GpuIrOp::CmpLt:
            case GpuIrOp::CmpLe:
            case GpuIrOp::CmpGt:
            case GpuIrOp::CmpGe: {
                const bool s0_float = (in.src[0] != kGpuIrNoReg && as<usize>(in.src[0]) < m_ir.vreg_types.size() &&
                                       m_ir.vreg_types[in.src[0]].base == GpuIrBase::Float);
                if (s0_float) {
                    if (in.op == GpuIrOp::CmpEq) emit_2("FSEQ", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpNe) emit_2("FSNE", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpLt) emit_2("FSLT", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpLe) emit_2("FSGE", dst, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0]);
                    else if (in.op == GpuIrOp::CmpGt) emit_2("FSLT", dst, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0]);
                    else emit_2("FSGE", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                } else {
                    if (in.op == GpuIrOp::CmpEq) emit_2("USEQ", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpNe) emit_2("USNE", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpLt) emit_2("ISLT", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                    else if (in.op == GpuIrOp::CmpLe) emit_2("ISGE", dst, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0]);
                    else if (in.op == GpuIrOp::CmpGt) emit_2("ISLT", dst, in.write_mask, s1, in.src_swiz[1], s0, in.src_swiz[0]);
                    else emit_2("ISGE", dst, in.write_mask, s0, in.src_swiz[0], s1, in.src_swiz[1]);
                }
                keel::discard(is_int);
                break;
            }
            default:
                break;
        }
    }
};

String rewrite_generic_slots(StringRef tgsi, const Array<VirglVaryingDecl>& varyings, bool is_vs) noexcept {
    String out;
    out.reserve(tgsi.size() + 16u);
    const StringRef prefix = is_vs ? "DCL OUT[" : "DCL IN[";
    usize pos = 0u;
    while (pos < tgsi.size()) {
        const usize ls = pos;
        while (pos < tgsi.size() && tgsi[pos] != '\n') ++pos;
        const StringRef line(tgsi.data() + ls, pos - ls);
        const bool has_nl = (pos < tgsi.size());
        if (has_nl) ++pos;

        if (line.starts_with(prefix)) {
            const usize gpos = line.find("GENERIC[");
            if (gpos != StringRef::npos) {
                const usize reg_start = prefix.size();
                const usize reg_end = line.find(']', reg_start);
                const usize slot_end = line.find(']', gpos + 8u);
                if (reg_end != StringRef::npos && slot_end != StringRef::npos) {
                    const u32 reg_idx = as<u32>(tgsi_parse_i32_dec(StringRef(line.data() + reg_start, reg_end - reg_start)));
                    u32 new_slot = 0u;
                    bool found = false;
                    for (const auto& v : varyings) {
                        if (v.reg_index == reg_idx) { new_slot = v.generic_slot; found = true; break; }
                    }
                    if (found) {
                        out.append(StringRef(line.data(), gpos + 8u));
                        tgsi_append_u32(out, new_slot);
                        out.append(StringRef(line.data() + slot_end, line.size() - slot_end));
                        if (has_nl) tgsi_append_char(out, '\n');
                        continue;
                    }
                }
            }
        }
        out.append(line);
        if (has_nl) tgsi_append_char(out, '\n');
    }
    return out;
}

} // namespace

Result<VirglTranslatedShader> glsl_to_tgsi(VirglShaderStage stage, StringRef source) noexcept {
    const GpuShaderStage ir_stage = (stage == VirglShaderStage::Vertex) ? GpuShaderStage::Vertex : GpuShaderStage::Fragment;
    auto ir_r = glsl_to_gpu_ir(ir_stage, source);
    if (ir_r.is_err()) return ir_r.error();
    GpuIrModule ir = keel::move(ir_r.value());
    const Error lt_err = lower_transcendentals(ir, false);
    if (lt_err.is_err()) return lt_err;
    IrToTgsiEmitter emitter(ir);
    return emitter.emit();
}

Error link_tgsi_varyings(VirglTranslatedShader& vs, VirglTranslatedShader& fs) noexcept {
    u32 next_slot = 0u;
    for (auto& vv : vs.varyings) {
        vv.generic_slot = next_slot++;
    }
    for (auto& fv : fs.varyings) {
        bool matched = false;
        for (const auto& vv : vs.varyings) {
            if (vv.name.as_ref() == fv.name.as_ref()) {
                fv.generic_slot = vv.generic_slot;
                matched = true;
                break;
            }
        }
        if (!matched) {
            return Error{ErrorCode::NotFound, 0};
        }
    }
    vs.tgsi = rewrite_generic_slots(vs.tgsi.as_ref(), vs.varyings, true);
    fs.tgsi = rewrite_generic_slots(fs.tgsi.as_ref(), fs.varyings, false);
    return Error::ok();
}

} // namespace keel::bare
