#include "keel/bare/gpu_ir.h"
#include "keel/format.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] constexpr bool ir_is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}
[[nodiscard]] constexpr bool ir_is_alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
[[nodiscard]] constexpr bool ir_is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}
[[nodiscard]] constexpr bool ir_is_alnum(char c) noexcept {
    return ir_is_alpha(c) || ir_is_digit(c);
}
[[nodiscard]] constexpr bool ir_is_hexdigit(char c) noexcept {
    return ir_is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] inline i32 ir_parse_i32(StringRef s) noexcept {
    usize i = 0u;
    bool neg = false;
    if (i < s.size() && s[i] == '-') { neg = true; ++i; }
    if (i + 1u < s.size() && s[i] == '0' && (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
        i += 2u;
        u32 v = 0u;
        while (i < s.size() && ir_is_hexdigit(s[i])) {
            const char c = s[i++];
            u32 d = 0u;
            if (ir_is_digit(c)) d = as<u32>(c - '0');
            else if (c >= 'a' && c <= 'f') d = 10u + as<u32>(c - 'a');
            else d = 10u + as<u32>(c - 'A');
            v = (v << 4u) | d;
        }
        return neg ? -as<i32>(v) : as<i32>(v);
    }
    i64 v = 0;
    while (i < s.size() && ir_is_digit(s[i])) {
        v = v * 10 + as<i64>(s[i++] - '0');
    }
    return as<i32>(neg ? -v : v);
}

[[nodiscard]] inline f32 ir_parse_f32(StringRef s) noexcept {
    usize i = 0u;
    bool neg = false;
    if (i < s.size() && s[i] == '-') { neg = true; ++i; }
    else if (i < s.size() && s[i] == '+') { ++i; }
    f64 val = 0.0;
    while (i < s.size() && ir_is_digit(s[i])) {
        val = val * 10.0 + as<f64>(s[i++] - '0');
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        f64 frac = 0.1;
        while (i < s.size() && ir_is_digit(s[i])) {
            val += as<f64>(s[i++] - '0') * frac;
            frac *= 0.1;
        }
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        bool eneg = false;
        if (i < s.size() && s[i] == '-') { eneg = true; ++i; }
        else if (i < s.size() && s[i] == '+') { ++i; }
        i32 exp = 0;
        while (i < s.size() && ir_is_digit(s[i])) {
            exp = exp * 10 + as<i32>(s[i++] - '0');
        }
        f64 p = 1.0;
        for (i32 k = 0; k < exp && k < 64; ++k) p *= 10.0;
        if (eneg) val /= p;
        else val *= p;
    }
    return as<f32>(neg ? -val : val);
}

inline void ir_append_char(String& dst, char c) noexcept {
    dst.append(StringRef(&c, 1u));
}

// ============================================================================
// Phase 1: Preprocessor
// ============================================================================

struct IrMacroDef {
    String name{};
    String body{};
};

[[nodiscard]] inline String ir_strip_comments(StringRef src) noexcept {
    String out;
    out.reserve(src.size());
    usize i = 0u;
    while (i < src.size()) {
        const char c = src[i];
        if (c == '/' && i + 1u < src.size() && src[i + 1u] == '/') {
            i += 2u;
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1u < src.size() && src[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < src.size() && !(src[i] == '*' && src[i + 1u] == '/')) {
                if (src[i] == '\n') ir_append_char(out, '\n');
                ++i;
            }
            if (i + 1u < src.size()) i += 2u;
            continue;
        }
        ir_append_char(out, c);
        ++i;
    }
    return out;
}

[[nodiscard]] inline const IrMacroDef* ir_find_macro(const Array<IrMacroDef>& macros, StringRef name) noexcept {
    for (usize i = 0u; i < macros.size(); ++i) {
        if (macros[i].name.as_ref() == name) return &macros[i];
    }
    return nullptr;
}

[[nodiscard]] inline String ir_expand_macros(StringRef line, const Array<IrMacroDef>& macros, u32 depth = 0u) noexcept {
    if (macros.empty() || depth > 8u) return String::from(line);
    String out;
    out.reserve(line.size());
    usize i = 0u;
    bool changed = false;
    while (i < line.size()) {
        if (ir_is_alpha(line[i])) {
            const usize s = i;
            while (i < line.size() && ir_is_alnum(line[i])) ++i;
            const StringRef id(line.data() + s, i - s);
            if (const IrMacroDef* m = ir_find_macro(macros, id)) {
                out.append(m->body.as_ref());
                changed = true;
            } else {
                out.append(id);
            }
        } else {
            ir_append_char(out, line[i++]);
        }
    }
    return changed ? ir_expand_macros(out.as_ref(), macros, depth + 1u) : keel::move(out);
}

[[nodiscard]] inline String ir_preprocess(StringRef raw_src) noexcept {
    const String clean = ir_strip_comments(raw_src);
    const StringRef s = clean.as_ref();

    Array<IrMacroDef> macros;
    struct CondFrame {
        bool parent_active = true;
        bool this_active = true;
        bool any_taken = false;
    };
    Array<CondFrame> cond_stack;
    auto is_active = [&]() noexcept -> bool {
        return cond_stack.empty() ? true : (cond_stack.back().parent_active && cond_stack.back().this_active);
    };

    String out;
    out.reserve(s.size());

    usize pos = 0u;
    while (pos < s.size()) {
        const usize ls = pos;
        while (pos < s.size() && s[pos] != '\n') ++pos;
        const StringRef line(s.data() + ls, pos - ls);
        if (pos < s.size() && s[pos] == '\n') ++pos;

        usize t = 0u;
        while (t < line.size() && ir_is_space(line[t])) ++t;
        if (t < line.size() && line[t] == '#') {
            ++t;
            while (t < line.size() && ir_is_space(line[t])) ++t;
            const usize kw_s = t;
            while (t < line.size() && ir_is_alnum(line[t])) ++t;
            const StringRef kw(line.data() + kw_s, t - kw_s);
            while (t < line.size() && ir_is_space(line[t])) ++t;

            if (kw == "ifdef" || kw == "ifndef") {
                const usize ns = t;
                while (t < line.size() && ir_is_alnum(line[t])) ++t;
                const StringRef name(line.data() + ns, t - ns);
                const bool defined = (ir_find_macro(macros, name) != nullptr);
                const bool take = (kw == "ifdef") ? defined : !defined;
                cond_stack.push_back(CondFrame{is_active(), take, take});
            } else if (kw == "else") {
                if (!cond_stack.empty()) {
                    auto& fr = cond_stack.back();
                    fr.this_active = !fr.any_taken;
                    fr.any_taken = true;
                }
            } else if (kw == "endif") {
                if (!cond_stack.empty()) cond_stack.pop_back();
            } else if (kw == "define" && is_active()) {
                const usize ns = t;
                while (t < line.size() && ir_is_alnum(line[t])) ++t;
                const StringRef name(line.data() + ns, t - ns);
                while (t < line.size() && ir_is_space(line[t])) ++t;
                usize be = line.size();
                while (be > t && ir_is_space(line[be - 1u])) --be;
                const StringRef body(line.data() + t, be - t);
                bool replaced = false;
                for (usize k = 0u; k < macros.size(); ++k) {
                    if (macros[k].name.as_ref() == name) {
                        macros[k].body = String::from(body);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced && !name.empty()) {
                    IrMacroDef md{};
                    md.name = String::from(name);
                    md.body = String::from(body);
                    macros.push_back(keel::move(md));
                }
            }
            ir_append_char(out, '\n');
            continue;
        }
        if (!is_active()) {
            ir_append_char(out, '\n');
            continue;
        }
        const String expanded = ir_expand_macros(line, macros);
        out.append(expanded.as_ref());
        ir_append_char(out, '\n');
    }
    return out;
}

// ============================================================================
// Phase 2: Lexer
// ============================================================================

enum class IrTokKind : u8 {
    Eof = 0,
    Ident,
    IntLit,
    UIntLit,
    FloatLit,
    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Comma, Semi, Dot, Colon, Question,
    Plus, Minus, Star, Slash, Percent,
    Assign, PlusEq, MinusEq, StarEq, SlashEq,
    PlusPlus, MinusMinus,
    Eq, Ne, Lt, Le, Gt, Ge,
    Not, AndAnd, OrOr,
    BitAnd, BitOr, BitXor, Shl, Shr,
};

struct IrToken {
    IrTokKind kind = IrTokKind::Eof;
    StringRef text{};
    i32 int_val = 0;
    f32 float_val = 0.0f;
};

[[nodiscard]] inline Array<IrToken> ir_tokenize(StringRef src) noexcept {
    Array<IrToken> toks;
    usize i = 0u;
    while (i < src.size()) {
        while (i < src.size() && ir_is_space(src[i])) ++i;
        if (i >= src.size()) break;
        const char c = src[i];
        const char n = (i + 1u < src.size()) ? src[i + 1u] : '\0';

        if (ir_is_alpha(c)) {
            const usize s = i;
            while (i < src.size() && ir_is_alnum(src[i])) ++i;
            toks.push_back(IrToken{IrTokKind::Ident, StringRef(src.data() + s, i - s), 0, 0.0f});
            continue;
        }
        if (ir_is_digit(c) || (c == '.' && ir_is_digit(n))) {
            const usize s = i;
            bool is_float = false;
            bool is_uint = false;
            if (c == '0' && (n == 'x' || n == 'X')) {
                i += 2u;
                while (i < src.size() && ir_is_hexdigit(src[i])) ++i;
            } else {
                while (i < src.size() && ir_is_digit(src[i])) ++i;
                if (i < src.size() && src[i] == '.') {
                    is_float = true;
                    ++i;
                    while (i < src.size() && ir_is_digit(src[i])) ++i;
                }
                if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
                    is_float = true;
                    ++i;
                    if (i < src.size() && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < src.size() && ir_is_digit(src[i])) ++i;
                }
                if (i < src.size() && (src[i] == 'f' || src[i] == 'F')) {
                    is_float = true;
                    ++i;
                } else if (i < src.size() && (src[i] == 'u' || src[i] == 'U')) {
                    is_uint = true;
                    ++i;
                }
            }
            const StringRef txt(src.data() + s, i - s);
            if (is_float) toks.push_back(IrToken{IrTokKind::FloatLit, txt, 0, ir_parse_f32(txt)});
            else if (is_uint) toks.push_back(IrToken{IrTokKind::UIntLit, txt, ir_parse_i32(txt), 0.0f});
            else toks.push_back(IrToken{IrTokKind::IntLit, txt, ir_parse_i32(txt), 0.0f});
            continue;
        }

        IrTokKind two = IrTokKind::Eof;
        if (c == '+' && n == '=') two = IrTokKind::PlusEq;
        else if (c == '-' && n == '=') two = IrTokKind::MinusEq;
        else if (c == '*' && n == '=') two = IrTokKind::StarEq;
        else if (c == '/' && n == '=') two = IrTokKind::SlashEq;
        else if (c == '+' && n == '+') two = IrTokKind::PlusPlus;
        else if (c == '-' && n == '-') two = IrTokKind::MinusMinus;
        else if (c == '=' && n == '=') two = IrTokKind::Eq;
        else if (c == '!' && n == '=') two = IrTokKind::Ne;
        else if (c == '<' && n == '=') two = IrTokKind::Le;
        else if (c == '>' && n == '=') two = IrTokKind::Ge;
        else if (c == '&' && n == '&') two = IrTokKind::AndAnd;
        else if (c == '|' && n == '|') two = IrTokKind::OrOr;
        else if (c == '<' && n == '<') two = IrTokKind::Shl;
        else if (c == '>' && n == '>') two = IrTokKind::Shr;
        if (two != IrTokKind::Eof) {
            toks.push_back(IrToken{two, StringRef(src.data() + i, 2u), 0, 0.0f});
            i += 2u;
            continue;
        }

        IrTokKind one = IrTokKind::Eof;
        switch (c) {
            case '(': one = IrTokKind::LParen; break;
            case ')': one = IrTokKind::RParen; break;
            case '{': one = IrTokKind::LBrace; break;
            case '}': one = IrTokKind::RBrace; break;
            case '[': one = IrTokKind::LBracket; break;
            case ']': one = IrTokKind::RBracket; break;
            case ',': one = IrTokKind::Comma; break;
            case ';': one = IrTokKind::Semi; break;
            case '.': one = IrTokKind::Dot; break;
            case ':': one = IrTokKind::Colon; break;
            case '?': one = IrTokKind::Question; break;
            case '+': one = IrTokKind::Plus; break;
            case '-': one = IrTokKind::Minus; break;
            case '*': one = IrTokKind::Star; break;
            case '/': one = IrTokKind::Slash; break;
            case '%': one = IrTokKind::Percent; break;
            case '=': one = IrTokKind::Assign; break;
            case '<': one = IrTokKind::Lt; break;
            case '>': one = IrTokKind::Gt; break;
            case '!': one = IrTokKind::Not; break;
            case '&': one = IrTokKind::BitAnd; break;
            case '|': one = IrTokKind::BitOr; break;
            case '^': one = IrTokKind::BitXor; break;
            default: break;
        }
        if (one != IrTokKind::Eof) {
            toks.push_back(IrToken{one, StringRef(src.data() + i, 1u), 0, 0.0f});
        }
        ++i;
    }
    toks.push_back(IrToken{IrTokKind::Eof, {}, 0, 0.0f});
    return toks;
}

// ============================================================================
// Phase 3: Flat Pool AST
// ============================================================================

constexpr u32 kIrInvalidNode = 0xFFFFFFFFu;

enum class IrExprKind : u8 {
    FloatLit = 0,
    IntLit,
    UIntLit,
    BoolLit,
    Ident,
    Member,
    Index,
    Unary,
    Binary,
    Ternary,
    Call,
};

struct IrExprNode {
    IrExprKind kind = IrExprKind::FloatLit;
    IrTokKind op = IrTokKind::Eof;
    bool is_postfix = false;
    f32 fval = 0.0f;
    i32 ival = 0;
    StringRef name{};
    u32 a = kIrInvalidNode;
    u32 b = kIrInvalidNode;
    u32 c = kIrInvalidNode;
    u32 arg_start = 0u;
    u32 arg_count = 0u;
};

enum class IrStmtKind : u8 {
    Block = 0,
    VarDecl,
    Expr,
    If,
    For,
    While,
    Return,
    Break,
    Continue,
    Discard,
    Empty,
};

struct IrStmtNode {
    IrStmtKind kind = IrStmtKind::Empty;
    GpuIrType type{};
    StringRef name{};
    u32 expr0 = kIrInvalidNode;
    u32 expr1 = kIrInvalidNode;
    u32 stmt0 = kIrInvalidNode;
    u32 stmt1 = kIrInvalidNode;
    u32 child_start = 0u;
    u32 child_count = 0u;
};

struct IrFuncParam {
    GpuIrType type{};
    StringRef name{};
};

struct IrFuncDef {
    GpuIrType ret_type{};
    StringRef name{};
    u32 param_start = 0u;
    u32 param_count = 0u;
    u32 body_stmt = kIrInvalidNode;
};

enum class IrGlobalStorage : u8 {
    In = 0,
    Out,
    Uniform,
    Const,
};

struct IrGlobalDecl {
    IrGlobalStorage storage = IrGlobalStorage::Uniform;
    GpuIrType type{};
    StringRef name{};
    bool has_location = false;
    u32 location = 0u;
    u32 out_index = 0u;
    bool is_flat = false;
    u32 init_expr = kIrInvalidNode;
};

struct IrAst {
    Array<IrExprNode> exprs{};
    Array<u32> expr_args{};
    Array<IrStmtNode> stmts{};
    Array<u32> stmt_children{};
    Array<IrFuncParam> params{};
    Array<IrFuncDef> funcs{};
    Array<IrGlobalDecl> globals{};
};

class IrParser {
public:
    explicit IrParser(const Array<IrToken>& toks) noexcept : m_toks(toks) {}
    [[nodiscard]] bool ok() const noexcept { return m_err.is_ok(); }
    [[nodiscard]] Error error() const noexcept { return m_err; }
    IrAst& ast() noexcept { return m_ast; }

    void parse_program() noexcept {
        while (peek().kind != IrTokKind::Eof && ok()) {
            if (peek().kind == IrTokKind::Semi) { advance(); continue; }
            if (peek().kind == IrTokKind::Ident && peek().text == "precision") {
                while (peek().kind != IrTokKind::Semi && peek().kind != IrTokKind::Eof) advance();
                if (peek().kind == IrTokKind::Semi) advance();
                continue;
            }
            parse_top_level();
        }
    }

private:
    const Array<IrToken>& m_toks;
    usize m_pos = 0u;
    IrAst m_ast{};
    Error m_err = Error::ok();

    void fail(ErrorCode code = ErrorCode::InvalidData) noexcept {
        if (m_err.is_ok()) m_err = Error{code, as<i32>(m_pos)};
    }
    [[nodiscard]] const IrToken& peek(usize ahead = 0u) const noexcept {
        const usize idx = m_pos + ahead;
        return (idx < m_toks.size()) ? m_toks[idx] : m_toks.back();
    }
    const IrToken& advance() noexcept {
        const IrToken& t = peek();
        if (m_pos + 1u < m_toks.size()) ++m_pos;
        return t;
    }
    bool match(IrTokKind k) noexcept {
        if (peek().kind == k) { advance(); return true; }
        return false;
    }
    bool expect(IrTokKind k) noexcept {
        if (match(k)) return true;
        fail(ErrorCode::InvalidData);
        return false;
    }
    [[nodiscard]] static bool is_precision_qual(StringRef s) noexcept {
        return s == "lowp" || s == "mediump" || s == "highp";
    }
    [[nodiscard]] bool parse_type(GpuIrType& out) noexcept {
        while (peek().kind == IrTokKind::Ident && is_precision_qual(peek().text)) advance();
        if (peek().kind != IrTokKind::Ident) return false;
        const StringRef s = peek().text;
        GpuIrType t{};
        if (s == "void") { t.base = GpuIrBase::Void; t.comps = 0u; }
        else if (s == "float") { t.base = GpuIrBase::Float; t.comps = 1u; }
        else if (s == "vec2") { t.base = GpuIrBase::Float; t.comps = 2u; }
        else if (s == "vec3") { t.base = GpuIrBase::Float; t.comps = 3u; }
        else if (s == "vec4") { t.base = GpuIrBase::Float; t.comps = 4u; }
        else if (s == "mat4") { t.base = GpuIrBase::Float; t.comps = 4u; t.cols = 4u; }
        else if (s == "int") { t.base = GpuIrBase::Int; t.comps = 1u; }
        else if (s == "ivec2") { t.base = GpuIrBase::Int; t.comps = 2u; }
        else if (s == "ivec3") { t.base = GpuIrBase::Int; t.comps = 3u; }
        else if (s == "ivec4") { t.base = GpuIrBase::Int; t.comps = 4u; }
        else if (s == "uint") { t.base = GpuIrBase::UInt; t.comps = 1u; }
        else if (s == "uvec2") { t.base = GpuIrBase::UInt; t.comps = 2u; }
        else if (s == "uvec3") { t.base = GpuIrBase::UInt; t.comps = 3u; }
        else if (s == "uvec4") { t.base = GpuIrBase::UInt; t.comps = 4u; }
        else if (s == "bool") { t.base = GpuIrBase::Bool; t.comps = 1u; }
        else if (s == "bvec2") { t.base = GpuIrBase::Bool; t.comps = 2u; }
        else if (s == "bvec3") { t.base = GpuIrBase::Bool; t.comps = 3u; }
        else if (s == "bvec4") { t.base = GpuIrBase::Bool; t.comps = 4u; }
        else if (s == "sampler2D") { t.base = GpuIrBase::Sampler2D; t.comps = 1u; }
        else return false;
        advance();
        out = t;
        return true;
    }
    [[nodiscard]] bool lookahead_is_type() const noexcept {
        usize k = 0u;
        while (peek(k).kind == IrTokKind::Ident && is_precision_qual(peek(k).text)) ++k;
        if (peek(k).kind != IrTokKind::Ident) return false;
        const StringRef s = peek(k).text;
        return s == "void" || s == "float" || s == "vec2" || s == "vec3" || s == "vec4" ||
               s == "mat4" || s == "int" || s == "uint" ||
               s == "ivec2" || s == "ivec3" || s == "ivec4" ||
               s == "uvec2" || s == "uvec3" || s == "uvec4" ||
               s == "bool" || s == "bvec2" || s == "bvec3" || s == "bvec4" || s == "sampler2D";
    }
    u32 push_stmt(const IrStmtNode& st) noexcept {
        const u32 id = as<u32>(m_ast.stmts.size());
        m_ast.stmts.push_back(st);
        return id;
    }
    u32 push_expr(const IrExprNode& ex) noexcept {
        const u32 id = as<u32>(m_ast.exprs.size());
        m_ast.exprs.push_back(ex);
        return id;
    }
    void parse_top_level() noexcept {
        bool has_loc = false;
        u32 loc = 0u;
        u32 out_index = 0u;
        bool is_flat = false;
        bool is_storage = false;
        IrGlobalStorage storage = IrGlobalStorage::Uniform;
        for (;;) {
            if (peek().kind != IrTokKind::Ident) break;
            const StringRef kw = peek().text;
            if (kw == "layout") {
                advance();
                if (!expect(IrTokKind::LParen)) return;
                while (peek().kind != IrTokKind::RParen && peek().kind != IrTokKind::Eof) {
                    if (peek().kind == IrTokKind::Ident) {
                        const StringRef lk = advance().text;
                        if (match(IrTokKind::Assign)) {
                            const IrToken& v = advance();
                            if (lk == "location") { has_loc = true; loc = as<u32>(v.int_val); }
                            else if (lk == "index") { out_index = as<u32>(v.int_val); }
                        }
                    } else {
                        advance();
                    }
                    match(IrTokKind::Comma);
                }
                if (!expect(IrTokKind::RParen)) return;
            } else if (kw == "flat") { is_flat = true; advance(); }
            else if (kw == "smooth" || kw == "centroid" || kw == "invariant") { advance(); }
            else if (kw == "in" || kw == "attribute") { is_storage = true; storage = IrGlobalStorage::In; advance(); }
            else if (kw == "out" || kw == "varying") { is_storage = true; storage = IrGlobalStorage::Out; advance(); }
            else if (kw == "uniform") { is_storage = true; storage = IrGlobalStorage::Uniform; advance(); }
            else if (kw == "const") { is_storage = true; storage = IrGlobalStorage::Const; advance(); }
            else if (is_precision_qual(kw)) { advance(); }
            else break;
        }
        GpuIrType type{};
        if (!parse_type(type)) { fail(ErrorCode::InvalidData); return; }
        if (peek().kind != IrTokKind::Ident) { fail(ErrorCode::InvalidData); return; }
        const StringRef name = advance().text;
        if (!is_storage && peek().kind == IrTokKind::LParen) {
            advance();
            Array<IrFuncParam> local_params;
            if (peek().kind != IrTokKind::RParen) {
                for (;;) {
                    while (peek().kind == IrTokKind::Ident && (peek().text == "in" || peek().text == "const")) advance();
                    GpuIrType pt{};
                    if (!parse_type(pt)) { fail(ErrorCode::InvalidData); return; }
                    if (pt.base == GpuIrBase::Void && local_params.empty() && peek().kind == IrTokKind::RParen) break;
                    StringRef pn{};
                    if (peek().kind == IrTokKind::Ident) pn = advance().text;
                    local_params.push_back(IrFuncParam{pt, pn});
                    if (!match(IrTokKind::Comma)) break;
                }
            }
            if (!expect(IrTokKind::RParen)) return;
            const u32 ps = as<u32>(m_ast.params.size());
            for (const auto& p : local_params) m_ast.params.push_back(p);
            const u32 body = parse_block();
            m_ast.funcs.push_back(IrFuncDef{type, name, ps, as<u32>(local_params.size()), body});
            return;
        }
        IrGlobalDecl gd{};
        gd.storage = storage;
        gd.type = type;
        gd.name = name;
        gd.has_location = has_loc;
        gd.location = loc;
        gd.out_index = out_index;
        gd.is_flat = is_flat;
        if (match(IrTokKind::LBracket)) {
            const IrToken& sz = advance();
            gd.type.array_size = as<u32>(sz.int_val > 0 ? sz.int_val : 1);
            if (!expect(IrTokKind::RBracket)) return;
        }
        if (match(IrTokKind::Assign)) gd.init_expr = parse_expr();
        if (!expect(IrTokKind::Semi)) return;
        m_ast.globals.push_back(gd);
    }
    u32 parse_block() noexcept {
        if (!expect(IrTokKind::LBrace)) return kIrInvalidNode;
        Array<u32> kids;
        while (peek().kind != IrTokKind::RBrace && peek().kind != IrTokKind::Eof && ok()) {
            const u32 s = parse_stmt();
            if (s != kIrInvalidNode) kids.push_back(s);
        }
        keel::discard(expect(IrTokKind::RBrace));
        const u32 cs = as<u32>(m_ast.stmt_children.size());
        for (u32 k : kids) m_ast.stmt_children.push_back(k);
        IrStmtNode blk{};
        blk.kind = IrStmtKind::Block;
        blk.child_start = cs;
        blk.child_count = as<u32>(kids.size());
        return push_stmt(blk);
    }
    u32 parse_stmt() noexcept {
        if (peek().kind == IrTokKind::LBrace) return parse_block();
        if (match(IrTokKind::Semi)) return push_stmt(IrStmtNode{IrStmtKind::Empty});
        if (peek().kind == IrTokKind::Ident) {
            const StringRef kw = peek().text;
            if (kw == "if") {
                advance();
                if (!expect(IrTokKind::LParen)) return kIrInvalidNode;
                const u32 cond = parse_expr();
                if (!expect(IrTokKind::RParen)) return kIrInvalidNode;
                const u32 then_s = parse_stmt();
                u32 else_s = kIrInvalidNode;
                if (peek().kind == IrTokKind::Ident && peek().text == "else") {
                    advance();
                    else_s = parse_stmt();
                }
                IrStmtNode st{};
                st.kind = IrStmtKind::If;
                st.expr0 = cond;
                st.stmt0 = then_s;
                st.stmt1 = else_s;
                return push_stmt(st);
            }
            if (kw == "for") {
                advance();
                if (!expect(IrTokKind::LParen)) return kIrInvalidNode;
                const u32 init_s = parse_stmt();
                u32 cond_e = kIrInvalidNode;
                if (peek().kind != IrTokKind::Semi) cond_e = parse_expr();
                if (!expect(IrTokKind::Semi)) return kIrInvalidNode;
                u32 step_e = kIrInvalidNode;
                if (peek().kind != IrTokKind::RParen) step_e = parse_expr();
                if (!expect(IrTokKind::RParen)) return kIrInvalidNode;
                const u32 body_s = parse_stmt();
                IrStmtNode st{};
                st.kind = IrStmtKind::For;
                st.expr0 = cond_e;
                st.expr1 = step_e;
                st.stmt0 = init_s;
                st.stmt1 = body_s;
                return push_stmt(st);
            }
            if (kw == "while") {
                advance();
                if (!expect(IrTokKind::LParen)) return kIrInvalidNode;
                const u32 cond_e = parse_expr();
                if (!expect(IrTokKind::RParen)) return kIrInvalidNode;
                const u32 body_s = parse_stmt();
                IrStmtNode st{};
                st.kind = IrStmtKind::While;
                st.expr0 = cond_e;
                st.stmt1 = body_s;
                return push_stmt(st);
            }
            if (kw == "return") {
                advance();
                u32 e = kIrInvalidNode;
                if (peek().kind != IrTokKind::Semi) e = parse_expr();
                keel::discard(expect(IrTokKind::Semi));
                IrStmtNode st{};
                st.kind = IrStmtKind::Return;
                st.expr0 = e;
                return push_stmt(st);
            }
            if (kw == "break") { advance(); keel::discard(expect(IrTokKind::Semi)); return push_stmt(IrStmtNode{IrStmtKind::Break}); }
            if (kw == "continue") { advance(); keel::discard(expect(IrTokKind::Semi)); return push_stmt(IrStmtNode{IrStmtKind::Continue}); }
            if (kw == "discard") { advance(); keel::discard(expect(IrTokKind::Semi)); return push_stmt(IrStmtNode{IrStmtKind::Discard}); }
            if (kw == "const") {
                advance();
                GpuIrType t{};
                if (!parse_type(t)) { fail(ErrorCode::InvalidData); return kIrInvalidNode; }
                return parse_var_decl_rest(t);
            }
            if (lookahead_is_type()) {
                GpuIrType t{};
                keel::discard(parse_type(t));
                return parse_var_decl_rest(t);
            }
        }
        const u32 e = parse_expr();
        keel::discard(expect(IrTokKind::Semi));
        IrStmtNode st{};
        st.kind = IrStmtKind::Expr;
        st.expr0 = e;
        return push_stmt(st);
    }
    u32 parse_var_decl_rest(GpuIrType t) noexcept {
        Array<u32> decls;
        for (;;) {
            if (peek().kind != IrTokKind::Ident) { fail(ErrorCode::InvalidData); return kIrInvalidNode; }
            const StringRef nm = advance().text;
            u32 init = kIrInvalidNode;
            if (match(IrTokKind::Assign)) init = parse_assign();
            IrStmtNode d{};
            d.kind = IrStmtKind::VarDecl;
            d.type = t;
            d.name = nm;
            d.expr0 = init;
            decls.push_back(push_stmt(d));
            if (!match(IrTokKind::Comma)) break;
        }
        keel::discard(expect(IrTokKind::Semi));
        if (decls.size() == 1u) return decls[0];
        const u32 cs = as<u32>(m_ast.stmt_children.size());
        for (u32 d : decls) m_ast.stmt_children.push_back(d);
        IrStmtNode blk{};
        blk.kind = IrStmtKind::Block;
        blk.child_start = cs;
        blk.child_count = as<u32>(decls.size());
        return push_stmt(blk);
    }
    u32 parse_expr() noexcept { return parse_assign(); }
    u32 parse_assign() noexcept {
        u32 lhs = parse_ternary();
        const IrTokKind k = peek().kind;
        if (k == IrTokKind::Assign || k == IrTokKind::PlusEq || k == IrTokKind::MinusEq ||
            k == IrTokKind::StarEq || k == IrTokKind::SlashEq) {
            advance();
            const u32 rhs = parse_assign();
            return push_expr(IrExprNode{IrExprKind::Binary, k, false, 0.0f, 0, {}, lhs, rhs, kIrInvalidNode, 0u, 0u});
        }
        return lhs;
    }
    u32 parse_ternary() noexcept {
        u32 cond = parse_or();
        if (match(IrTokKind::Question)) {
            const u32 th = parse_expr();
            if (!expect(IrTokKind::Colon)) return kIrInvalidNode;
            const u32 el = parse_ternary();
            return push_expr(IrExprNode{IrExprKind::Ternary, IrTokKind::Question, false, 0.0f, 0, {}, cond, th, el, 0u, 0u});
        }
        return cond;
    }
    u32 parse_or() noexcept {
        u32 l = parse_and();
        while (match(IrTokKind::OrOr)) l = push_expr(IrExprNode{IrExprKind::Binary, IrTokKind::OrOr, false, 0.0f, 0, {}, l, parse_and(), kIrInvalidNode, 0u, 0u});
        return l;
    }
    u32 parse_and() noexcept {
        u32 l = parse_bitor();
        while (match(IrTokKind::AndAnd)) l = push_expr(IrExprNode{IrExprKind::Binary, IrTokKind::AndAnd, false, 0.0f, 0, {}, l, parse_bitor(), kIrInvalidNode, 0u, 0u});
        return l;
    }
    u32 parse_bitor() noexcept {
        u32 l = parse_bitxor();
        while (match(IrTokKind::BitOr)) l = push_expr(IrExprNode{IrExprKind::Binary, IrTokKind::BitOr, false, 0.0f, 0, {}, l, parse_bitxor(), kIrInvalidNode, 0u, 0u});
        return l;
    }
    u32 parse_bitxor() noexcept {
        u32 l = parse_bitand();
        while (match(IrTokKind::BitXor)) l = push_expr(IrExprNode{IrExprKind::Binary, IrTokKind::BitXor, false, 0.0f, 0, {}, l, parse_bitand(), kIrInvalidNode, 0u, 0u});
        return l;
    }
    u32 parse_bitand() noexcept {
        u32 l = parse_eq();
        while (match(IrTokKind::BitAnd)) l = push_expr(IrExprNode{IrExprKind::Binary, IrTokKind::BitAnd, false, 0.0f, 0, {}, l, parse_eq(), kIrInvalidNode, 0u, 0u});
        return l;
    }
    u32 parse_eq() noexcept {
        u32 l = parse_rel();
        while (peek().kind == IrTokKind::Eq || peek().kind == IrTokKind::Ne) {
            const IrTokKind op = advance().kind;
            l = push_expr(IrExprNode{IrExprKind::Binary, op, false, 0.0f, 0, {}, l, parse_rel(), kIrInvalidNode, 0u, 0u});
        }
        return l;
    }
    u32 parse_rel() noexcept {
        u32 l = parse_shift();
        while (peek().kind == IrTokKind::Lt || peek().kind == IrTokKind::Le ||
               peek().kind == IrTokKind::Gt || peek().kind == IrTokKind::Ge) {
            const IrTokKind op = advance().kind;
            l = push_expr(IrExprNode{IrExprKind::Binary, op, false, 0.0f, 0, {}, l, parse_shift(), kIrInvalidNode, 0u, 0u});
        }
        return l;
    }
    u32 parse_shift() noexcept {
        u32 l = parse_add();
        while (peek().kind == IrTokKind::Shl || peek().kind == IrTokKind::Shr) {
            const IrTokKind op = advance().kind;
            l = push_expr(IrExprNode{IrExprKind::Binary, op, false, 0.0f, 0, {}, l, parse_add(), kIrInvalidNode, 0u, 0u});
        }
        return l;
    }
    u32 parse_add() noexcept {
        u32 l = parse_mul();
        while (peek().kind == IrTokKind::Plus || peek().kind == IrTokKind::Minus) {
            const IrTokKind op = advance().kind;
            l = push_expr(IrExprNode{IrExprKind::Binary, op, false, 0.0f, 0, {}, l, parse_mul(), kIrInvalidNode, 0u, 0u});
        }
        return l;
    }
    u32 parse_mul() noexcept {
        u32 l = parse_unary();
        while (peek().kind == IrTokKind::Star || peek().kind == IrTokKind::Slash || peek().kind == IrTokKind::Percent) {
            const IrTokKind op = advance().kind;
            l = push_expr(IrExprNode{IrExprKind::Binary, op, false, 0.0f, 0, {}, l, parse_unary(), kIrInvalidNode, 0u, 0u});
        }
        return l;
    }
    u32 parse_unary() noexcept {
        if (peek().kind == IrTokKind::Minus || peek().kind == IrTokKind::Plus ||
            peek().kind == IrTokKind::Not || peek().kind == IrTokKind::PlusPlus || peek().kind == IrTokKind::MinusMinus) {
            const IrTokKind op = advance().kind;
            const u32 a = parse_unary();
            if (op == IrTokKind::Plus) return a;
            return push_expr(IrExprNode{IrExprKind::Unary, op, false, 0.0f, 0, {}, a, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
        }
        return parse_postfix();
    }
    u32 parse_postfix() noexcept {
        u32 e = parse_primary();
        for (;;) {
            if (match(IrTokKind::Dot)) {
                if (peek().kind != IrTokKind::Ident) { fail(ErrorCode::InvalidData); return kIrInvalidNode; }
                e = push_expr(IrExprNode{IrExprKind::Member, IrTokKind::Dot, false, 0.0f, 0, advance().text, e, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
            } else if (match(IrTokKind::LBracket)) {
                const u32 idx = parse_expr();
                if (!expect(IrTokKind::RBracket)) return kIrInvalidNode;
                e = push_expr(IrExprNode{IrExprKind::Index, IrTokKind::LBracket, false, 0.0f, 0, {}, e, idx, kIrInvalidNode, 0u, 0u});
            } else if (peek().kind == IrTokKind::PlusPlus || peek().kind == IrTokKind::MinusMinus) {
                const IrTokKind op = advance().kind;
                e = push_expr(IrExprNode{IrExprKind::Unary, op, true, 0.0f, 0, {}, e, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
            } else break;
        }
        return e;
    }
    u32 parse_primary() noexcept {
        const IrToken& t = peek();
        if (t.kind == IrTokKind::FloatLit) {
            advance();
            return push_expr(IrExprNode{IrExprKind::FloatLit, IrTokKind::FloatLit, false, t.float_val, 0, {}, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
        }
        if (t.kind == IrTokKind::IntLit) {
            advance();
            return push_expr(IrExprNode{IrExprKind::IntLit, IrTokKind::IntLit, false, 0.0f, t.int_val, {}, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
        }
        if (t.kind == IrTokKind::UIntLit) {
            advance();
            return push_expr(IrExprNode{IrExprKind::UIntLit, IrTokKind::UIntLit, false, 0.0f, t.int_val, {}, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
        }
        if (t.kind == IrTokKind::LParen) {
            advance();
            const u32 e = parse_expr();
            keel::discard(expect(IrTokKind::RParen));
            return e;
        }
        if (t.kind == IrTokKind::Ident) {
            const StringRef nm = advance().text;
            if (nm == "true" || nm == "false") {
                return push_expr(IrExprNode{IrExprKind::BoolLit, IrTokKind::Ident, false, 0.0f, (nm == "true") ? 1 : 0, nm, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
            }
            if (match(IrTokKind::LParen)) {
                Array<u32> args;
                if (peek().kind != IrTokKind::RParen) {
                    for (;;) {
                        args.push_back(parse_assign());
                        if (!match(IrTokKind::Comma)) break;
                    }
                }
                keel::discard(expect(IrTokKind::RParen));
                const u32 as_idx = as<u32>(m_ast.expr_args.size());
                for (u32 a : args) m_ast.expr_args.push_back(a);
                return push_expr(IrExprNode{IrExprKind::Call, IrTokKind::LParen, false, 0.0f, 0, nm, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, as_idx, as<u32>(args.size())});
            }
            return push_expr(IrExprNode{IrExprKind::Ident, IrTokKind::Ident, false, 0.0f, 0, nm, kIrInvalidNode, kIrInvalidNode, kIrInvalidNode, 0u, 0u});
        }
        fail(ErrorCode::InvalidData);
        return kIrInvalidNode;
    }
};

// ============================================================================
// Phase 4: AST -> KeelGpuIr Lowering
// ============================================================================

[[nodiscard]] constexpr u8 ir_mask_for_comps(u8 comps) noexcept {
    return as<u8>((1u << ((comps >= 1u && comps <= 4u) ? comps : 1u)) - 1u);
}

[[nodiscard]] constexpr u8 ir_swiz_idx(char c) noexcept {
    switch (c) {
        case 'x': case 'r': case 's': return 0u;
        case 'y': case 'g': case 't': return 1u;
        case 'z': case 'b': case 'p': return 2u;
        case 'w': case 'a': case 'q': return 3u;
        default: return 0u;
    }
}

struct IrVal {
    GpuIrType type{};
    u32 vreg = kGpuIrNoReg;
    u32 mat_cols[4]{kGpuIrNoReg, kGpuIrNoReg, kGpuIrNoReg, kGpuIrNoReg};
    u8 swiz[4]{0u, 1u, 2u, 3u};
    bool is_const_int = false;
    i32 const_i = 0;
    bool is_const_float = false;
    f32 const_f = 0.0f;
    bool is_attrib = false;
    bool is_varying_out = false;
    bool is_varying_in = false;
    bool is_position_out = false;
    bool is_frag_out = false;
    bool is_uniform = false;
    bool is_sampler = false;
    u32 slot = 0u;
    u32 array_size = 0u;
    u32 cols = 1u;
};

struct IrLocal {
    StringRef name{};
    IrVal val{};
    u32 scope_depth = 0u;
};

struct IrFnFrame {
    bool is_main = false;
    GpuIrType ret_type{};
    IrVal ret_val{};
    bool has_early_ret = false;
    u32 alive_vreg = kGpuIrNoReg;
    bool inside_unrolled_loop = false;
    u32 loop_active_vreg = kGpuIrNoReg;
    bool loop_saw_break = false;
    bool inside_dynamic_loop = false;
};

class IrBuilder {
public:
    IrBuilder(GpuShaderStage stage, const IrAst& ast) noexcept
        : m_stage(stage), m_ast(ast) {
        m_mod.stage = stage;
    }

    [[nodiscard]] Result<GpuIrModule> build() noexcept {
        collect_globals();
        if (m_err.is_err()) return m_err;

        const IrFuncDef* main_fn = find_func("main");
        if (!main_fn) return Error{ErrorCode::NotFound, 0};

        IrFnFrame mf{};
        mf.is_main = true;
        mf.has_early_ret = stmt_has_return(main_fn->body_stmt);
        if (mf.has_early_ret) {
            mf.alive_vreg = emit_imm_bool(true).vreg;
        }
        m_frames.push_back(mf);
        emit_stmt(main_fn->body_stmt);
        m_frames.pop_back();
        if (m_err.is_err()) return m_err;
        return keel::move(m_mod);
    }

private:
    GpuShaderStage m_stage;
    const IrAst& m_ast;
    GpuIrModule m_mod{};
    Array<IrLocal> m_locals{};
    Array<IrFnFrame> m_frames{};
    u32 m_scope_depth = 0u;
    u32 m_inline_depth = 0u;
    StringRef m_frag_out_names[2]{};
    u32 m_frag_out_count = 0u;
    Error m_err = Error::ok();

    void fail(ErrorCode code = ErrorCode::NotSupported) noexcept {
        if (m_err.is_ok()) m_err = Error{code, 0};
    }

    u32 emit(const GpuIrInst& inst) noexcept {
        const u32 idx = as<u32>(m_mod.insts.size());
        m_mod.insts.push_back(inst);
        return idx;
    }

    void copy_swiz(u8 dst[4], const u8 src[4], u8 src_comps) noexcept {
        for (u8 c = 0u; c < 4u; ++c) {
            dst[c] = (src_comps == 1u) ? src[0] : src[(c < src_comps) ? c : (src_comps - 1u)];
        }
    }

    [[nodiscard]] IrVal make_vreg(GpuIrBase base, u8 comps) noexcept {
        const u8 cl = (comps >= 1u && comps <= 4u) ? comps : 1u;
        GpuIrType ty{base, cl, 1u, 0u};
        IrVal v{};
        v.type = ty;
        v.vreg = m_mod.alloc_vreg(ty);
        return v;
    }

    [[nodiscard]] IrVal emit_imm_f(f32 fv) noexcept {
        IrVal r = make_vreg(GpuIrBase::Float, 1u);
        GpuIrInst in{};
        in.op = GpuIrOp::ImmFloat;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = 1u;
        in.imm_f = fv;
        emit(in);
        r.is_const_float = true;
        r.const_f = fv;
        return r;
    }

    [[nodiscard]] IrVal emit_imm_i(i32 iv, GpuIrBase base = GpuIrBase::Int) noexcept {
        IrVal r = make_vreg(base, 1u);
        GpuIrInst in{};
        in.op = (base == GpuIrBase::UInt) ? GpuIrOp::ImmUInt : GpuIrOp::ImmInt;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = 1u;
        in.imm_i = iv;
        emit(in);
        r.is_const_int = true;
        r.const_i = iv;
        return r;
    }

    [[nodiscard]] IrVal emit_imm_bool(bool bv) noexcept {
        IrVal r = make_vreg(GpuIrBase::Bool, 1u);
        GpuIrInst in{};
        in.op = GpuIrOp::ImmBool;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = 1u;
        in.imm_i = bv ? -1 : 0;
        emit(in);
        r.is_const_int = true;
        r.const_i = bv ? 1 : 0;
        return r;
    }

    [[nodiscard]] IrVal emit_op1(GpuIrOp op, GpuIrBase base, u8 comps, const IrVal& a, bool neg_a = false, bool abs_a = false) noexcept {
        IrVal r = make_vreg(base, comps);
        GpuIrInst in{};
        in.op = op;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = ir_mask_for_comps(comps);
        in.src[0] = a.vreg;
        copy_swiz(in.src_swiz[0], a.swiz, a.type.comps);
        if (neg_a) in.src_neg |= 1u;
        if (abs_a) in.src_abs |= 1u;
        emit(in);
        return r;
    }

    [[nodiscard]] IrVal emit_op2(GpuIrOp op, GpuIrBase base, u8 comps, const IrVal& a, const IrVal& b) noexcept {
        IrVal r = make_vreg(base, comps);
        GpuIrInst in{};
        in.op = op;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = ir_mask_for_comps(comps);
        in.src[0] = a.vreg;
        in.src[1] = b.vreg;
        copy_swiz(in.src_swiz[0], a.swiz, a.type.comps);
        copy_swiz(in.src_swiz[1], b.swiz, b.type.comps);
        emit(in);
        return r;
    }

    [[nodiscard]] IrVal emit_op3(GpuIrOp op, GpuIrBase base, u8 comps, const IrVal& a, const IrVal& b, const IrVal& c) noexcept {
        IrVal r = make_vreg(base, comps);
        GpuIrInst in{};
        in.op = op;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = ir_mask_for_comps(comps);
        in.src[0] = a.vreg;
        in.src[1] = b.vreg;
        in.src[2] = c.vreg;
        copy_swiz(in.src_swiz[0], a.swiz, a.type.comps);
        copy_swiz(in.src_swiz[1], b.swiz, b.type.comps);
        copy_swiz(in.src_swiz[2], c.swiz, c.type.comps);
        emit(in);
        return r;
    }

    void emit_mov_to(const IrVal& dst, const IrVal& src_in) noexcept {
        if (dst.is_position_out) {
            const IrVal s = to_float(src_in);
            GpuIrInst in{};
            in.op = GpuIrOp::StorePosition;
            in.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
            in.write_mask = ir_mask_for_comps(dst.type.comps);
            in.src[0] = s.vreg;
            // Respect destination swizzle mask for partial stores like `gl_Position.xy = ...`
            u8 wmask = 0u;
            for (u8 k = 0u; k < dst.type.comps; ++k) wmask |= as<u8>(1u << dst.swiz[k]);
            in.write_mask = wmask;
            for (u8 p = 0u; p < 4u; ++p) {
                u8 sc = s.swiz[0];
                for (u8 k = 0u; k < dst.type.comps; ++k) {
                    if (dst.swiz[k] == p) {
                        sc = (s.type.comps == 1u) ? s.swiz[0] : s.swiz[(k < s.type.comps) ? k : (s.type.comps - 1u)];
                        break;
                    }
                }
                in.src_swiz[0][p] = sc;
            }
            emit(in);
            return;
        }
        if (dst.is_varying_out) {
            const IrVal s = dst.type.is_int_like() ? to_int(src_in) : to_float(src_in);
            GpuIrInst in{};
            in.op = GpuIrOp::StoreVarying;
            in.type = s.type;
            in.aux0 = dst.slot;
            u8 wmask = 0u;
            for (u8 k = 0u; k < dst.type.comps; ++k) wmask |= as<u8>(1u << dst.swiz[k]);
            in.write_mask = wmask;
            in.src[0] = s.vreg;
            for (u8 p = 0u; p < 4u; ++p) {
                u8 sc = s.swiz[0];
                for (u8 k = 0u; k < dst.type.comps; ++k) {
                    if (dst.swiz[k] == p) {
                        sc = (s.type.comps == 1u) ? s.swiz[0] : s.swiz[(k < s.type.comps) ? k : (s.type.comps - 1u)];
                        break;
                    }
                }
                in.src_swiz[0][p] = sc;
            }
            emit(in);
            return;
        }
        if (dst.is_frag_out) {
            const IrVal s = to_float(src_in);
            GpuIrInst in{};
            in.op = GpuIrOp::StoreFragColor;
            in.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
            in.aux0 = dst.slot;
            u8 wmask = 0u;
            for (u8 k = 0u; k < dst.type.comps; ++k) wmask |= as<u8>(1u << dst.swiz[k]);
            in.write_mask = wmask;
            in.src[0] = s.vreg;
            for (u8 p = 0u; p < 4u; ++p) {
                u8 sc = s.swiz[0];
                for (u8 k = 0u; k < dst.type.comps; ++k) {
                    if (dst.swiz[k] == p) {
                        sc = (s.type.comps == 1u) ? s.swiz[0] : s.swiz[(k < s.type.comps) ? k : (s.type.comps - 1u)];
                        break;
                    }
                }
                in.src_swiz[0][p] = sc;
            }
            emit(in);
            return;
        }
        IrVal s = src_in;
        if (dst.type.base == GpuIrBase::Float && s.type.base != GpuIrBase::Float) s = to_float(s);
        else if (dst.type.is_int_like() && s.type.base == GpuIrBase::Float) s = to_int(s);
        GpuIrInst in{};
        in.op = GpuIrOp::Mov;
        in.type = dst.type;
        in.dst = dst.vreg;
        u8 wmask = 0u;
        for (u8 k = 0u; k < dst.type.comps; ++k) wmask |= as<u8>(1u << dst.swiz[k]);
        in.write_mask = wmask;
        in.src[0] = s.vreg;
        for (u8 p = 0u; p < 4u; ++p) {
            u8 sc = s.swiz[0];
            for (u8 k = 0u; k < dst.type.comps; ++k) {
                if (dst.swiz[k] == p) {
                    sc = (s.type.comps == 1u) ? s.swiz[0] : s.swiz[(k < s.type.comps) ? k : (s.type.comps - 1u)];
                    break;
                }
            }
            in.src_swiz[0][p] = sc;
        }
        emit(in);
    }

    [[nodiscard]] IrVal to_float(const IrVal& v) noexcept {
        if (v.type.base == GpuIrBase::Float) return v;
        if (v.is_const_int) return emit_imm_f(as<f32>(v.const_i));
        const GpuIrOp op = (v.type.base == GpuIrBase::UInt) ? GpuIrOp::U2F : GpuIrOp::I2F;
        return emit_op1(op, GpuIrBase::Float, v.type.comps, v);
    }

    [[nodiscard]] IrVal to_int(const IrVal& v) noexcept {
        if (v.type.base == GpuIrBase::Int || v.type.base == GpuIrBase::UInt) return v;
        if (v.type.base == GpuIrBase::Bool) {
            IrVal r = v;
            r.type.base = GpuIrBase::Int;
            return r;
        }
        if (v.is_const_float) return emit_imm_i(as<i32>(v.const_f));
        return emit_op1(GpuIrOp::F2I, GpuIrBase::Int, v.type.comps, v);
    }

    void collect_globals() noexcept {
        u32 next_vs_in = 0u;
        u32 next_vs_out = 1u;
        u32 next_fs_in = 0u;
        u32 next_gen = 0u;
        u32 next_const = 0u;
        u32 next_samp = 0u;
        u32 max_out_col = 0u;

        for (const auto& g : m_ast.globals) {
            if (g.storage == IrGlobalStorage::In) {
                if (m_stage == GpuShaderStage::Vertex) {
                    GpuIrAttribDecl ad{};
                    ad.name = String::from(g.name);
                    ad.location = g.has_location ? g.location : next_vs_in;
                    ad.in_index = next_vs_in++;
                    ad.components = g.type.comps;
                    m_mod.attribs.push_back(keel::move(ad));
                } else {
                    GpuIrVaryingDecl vd{};
                    vd.name = String::from(g.name);
                    vd.reg_index = next_fs_in++;
                    vd.generic_slot = next_gen++;
                    vd.components = g.type.comps;
                    vd.is_flat = g.is_flat || g.type.is_int_like();
                    vd.is_int = g.type.is_int_like();
                    m_mod.varyings.push_back(keel::move(vd));
                }
            } else if (g.storage == IrGlobalStorage::Out) {
                if (m_stage == GpuShaderStage::Vertex) {
                    GpuIrVaryingDecl vd{};
                    vd.name = String::from(g.name);
                    vd.reg_index = next_vs_out++;
                    vd.generic_slot = next_gen++;
                    vd.components = g.type.comps;
                    vd.is_flat = g.is_flat || g.type.is_int_like();
                    vd.is_int = g.type.is_int_like();
                    m_mod.varyings.push_back(keel::move(vd));
                } else {
                    const u32 oi = (g.out_index < 2u) ? g.out_index : 0u;
                    m_frag_out_names[oi] = g.name;
                    if (oi + 1u > max_out_col) max_out_col = oi + 1u;
                    if (oi + 1u > m_frag_out_count) m_frag_out_count = oi + 1u;
                }
            } else if (g.storage == IrGlobalStorage::Uniform) {
                GpuIrUniformDecl ud{};
                ud.name = String::from(g.name);
                ud.array_size = (g.type.array_size > 0u) ? g.type.array_size : 1u;
                ud.components = g.type.comps;
                ud.base = g.type.base;
                ud.cols = (g.type.cols > 1u) ? g.type.cols : 1u;
                if (g.type.base == GpuIrBase::Sampler2D) {
                    ud.slot = next_samp++;
                } else {
                    ud.slot = next_const;
                    next_const += ud.array_size * as<u32>(ud.cols);
                }
                m_mod.uniforms.push_back(keel::move(ud));
            }
        }
        m_mod.const_vec4_count = next_const;
        m_mod.sampler_count = next_samp;
        m_mod.out_color_count = (max_out_col > 0u) ? max_out_col : 1u;
    }

    [[nodiscard]] const IrFuncDef* find_func(StringRef name) const noexcept {
        for (usize i = 0u; i < m_ast.funcs.size(); ++i) {
            if (m_ast.funcs[i].name == name) return &m_ast.funcs[i];
        }
        return nullptr;
    }

    [[nodiscard]] IrVal load_uniform_vec4(u32 slot, GpuIrBase base, u8 comps) noexcept {
        IrVal r = make_vreg(base, comps);
        GpuIrInst in{};
        in.op = GpuIrOp::LoadUniform;
        in.type = r.type;
        in.dst = r.vreg;
        in.write_mask = ir_mask_for_comps(comps);
        in.aux0 = slot;
        emit(in);
        return r;
    }

    [[nodiscard]] IrVal lookup_ident(StringRef name, bool for_lvalue) noexcept {
        for (usize i = m_locals.size(); i > 0u; --i) {
            if (m_locals[i - 1u].name == name) return m_locals[i - 1u].val;
        }
        if (m_stage == GpuShaderStage::Vertex) {
            if (name == "gl_Position") {
                IrVal r{};
                r.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
                r.is_position_out = true;
                return r;
            }
            if (name == "gl_VertexID") {
                m_mod.uses_vertex_id = true;
                IrVal r = make_vreg(GpuIrBase::Int, 1u);
                GpuIrInst in{};
                in.op = GpuIrOp::LoadVertexId;
                in.type = r.type;
                in.dst = r.vreg;
                in.write_mask = 1u;
                emit(in);
                return r;
            }
            if (name == "gl_InstanceID") {
                m_mod.uses_instance_id = true;
                IrVal r = make_vreg(GpuIrBase::Int, 1u);
                GpuIrInst in{};
                in.op = GpuIrOp::LoadInstanceId;
                in.type = r.type;
                in.dst = r.vreg;
                in.write_mask = 1u;
                emit(in);
                return r;
            }
        } else {
            if (name == "gl_FragCoord") {
                m_mod.uses_frag_coord = true;
                IrVal r = make_vreg(GpuIrBase::Float, 4u);
                GpuIrInst in{};
                in.op = GpuIrOp::LoadFragCoord;
                in.type = r.type;
                in.dst = r.vreg;
                in.write_mask = 0xFu;
                emit(in);
                return r;
            }
            for (u32 c = 0u; c < m_frag_out_count; ++c) {
                if (m_frag_out_names[c] == name) {
                    IrVal r{};
                    r.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
                    r.is_frag_out = true;
                    r.slot = c;
                    return r;
                }
            }
        }
        if (m_stage == GpuShaderStage::Vertex) {
            for (const auto& a : m_mod.attribs) {
                if (a.name.as_ref() == name) {
                    IrVal r = make_vreg(GpuIrBase::Float, a.components);
                    GpuIrInst in{};
                    in.op = GpuIrOp::LoadAttrib;
                    in.type = r.type;
                    in.dst = r.vreg;
                    in.write_mask = ir_mask_for_comps(a.components);
                    in.aux0 = a.in_index;
                    emit(in);
                    return r;
                }
            }
        }
        for (const auto& v : m_mod.varyings) {
            if (v.name.as_ref() == name) {
                if (m_stage == GpuShaderStage::Vertex || for_lvalue) {
                    IrVal r{};
                    r.type = GpuIrType{v.is_int ? GpuIrBase::Int : GpuIrBase::Float, v.components, 1u, 0u};
                    r.is_varying_out = true;
                    r.slot = v.reg_index;
                    return r;
                }
                IrVal r = make_vreg(v.is_int ? GpuIrBase::Int : GpuIrBase::Float, v.components);
                GpuIrInst in{};
                in.op = GpuIrOp::LoadVarying;
                in.type = r.type;
                in.dst = r.vreg;
                in.write_mask = ir_mask_for_comps(v.components);
                in.aux0 = v.reg_index;
                emit(in);
                return r;
            }
        }
        for (const auto& u : m_mod.uniforms) {
            if (u.name.as_ref() == name) {
                if (u.base == GpuIrBase::Sampler2D) {
                    IrVal r{};
                    r.type = GpuIrType{GpuIrBase::Sampler2D, 1u, 1u, 0u};
                    r.is_sampler = true;
                    r.slot = u.slot;
                    return r;
                }
                if (u.array_size > 1u || u.cols > 1u) {
                    IrVal r{};
                    r.type = GpuIrType{u.base, u.components, u.cols, u.array_size};
                    r.is_uniform = true;
                    r.slot = u.slot;
                    r.array_size = u.array_size;
                    r.cols = u.cols;
                    if (u.cols == 4u && u.array_size == 1u) {
                        for (u32 c = 0u; c < 4u; ++c) {
                            r.mat_cols[c] = load_uniform_vec4(u.slot + c, u.base, 4u).vreg;
                        }
                    }
                    return r;
                }
                return load_uniform_vec4(u.slot, u.base, u.components);
            }
        }
        fail(ErrorCode::NotFound);
        return emit_imm_f(0.0f);
    }

    [[nodiscard]] bool stmt_has_return(u32 stmt_id) const noexcept {
        if (stmt_id == kIrInvalidNode || stmt_id >= m_ast.stmts.size()) return false;
        const auto& s = m_ast.stmts[stmt_id];
        if (s.kind == IrStmtKind::Return) return true;
        if (s.kind == IrStmtKind::Block) {
            for (u32 i = 0u; i < s.child_count; ++i) {
                if (stmt_has_return(m_ast.stmt_children[s.child_start + i])) return true;
            }
        } else if (s.kind == IrStmtKind::If) return stmt_has_return(s.stmt0) || stmt_has_return(s.stmt1);
        else if (s.kind == IrStmtKind::For || s.kind == IrStmtKind::While) return stmt_has_return(s.stmt1);
        return false;
    }

    [[nodiscard]] bool stmt_has_break(u32 stmt_id) const noexcept {
        if (stmt_id == kIrInvalidNode || stmt_id >= m_ast.stmts.size()) return false;
        const auto& s = m_ast.stmts[stmt_id];
        if (s.kind == IrStmtKind::Break) return true;
        if (s.kind == IrStmtKind::Block) {
            for (u32 i = 0u; i < s.child_count; ++i) {
                if (stmt_has_break(m_ast.stmt_children[s.child_start + i])) return true;
            }
        } else if (s.kind == IrStmtKind::If) return stmt_has_break(s.stmt0) || stmt_has_break(s.stmt1);
        return false;
    }

    void pop_locals_to(usize saved) noexcept {
        while (m_locals.size() > saved) m_locals.pop_back();
    }

    void emit_if_open(u32 cond_vreg) noexcept {
        GpuIrInst in{};
        in.op = GpuIrOp::If;
        in.src[0] = cond_vreg;
        emit(in);
    }
    void emit_else() noexcept { GpuIrInst in{}; in.op = GpuIrOp::Else; emit(in); }
    void emit_endif() noexcept { GpuIrInst in{}; in.op = GpuIrOp::EndIf; emit(in); }

    void emit_stmt(u32 stmt_id) noexcept {
        if (!m_err.is_ok() || stmt_id == kIrInvalidNode || stmt_id >= m_ast.stmts.size()) return;
        const IrStmtNode& s = m_ast.stmts[stmt_id];
        switch (s.kind) {
            case IrStmtKind::Empty:
                break;
            case IrStmtKind::Block: {
                const usize saved = m_locals.size();
                ++m_scope_depth;
                u32 opened_ret = 0u;
                u32 opened_brk = 0u;
                for (u32 i = 0u; i < s.child_count && m_err.is_ok(); ++i) {
                    const u32 cid = m_ast.stmt_children[s.child_start + i];
                    emit_stmt(cid);
                    if (!m_frames.empty() && i + 1u < s.child_count) {
                        auto& fr = m_frames.back();
                        if (fr.inside_unrolled_loop && fr.loop_saw_break && stmt_has_break(cid)) {
                            emit_if_open(fr.loop_active_vreg);
                            ++opened_brk;
                        }
                        if (fr.has_early_ret && stmt_has_return(cid)) {
                            emit_if_open(fr.alive_vreg);
                            ++opened_ret;
                        }
                    }
                }
                for (u32 k = 0u; k < opened_ret; ++k) emit_endif();
                for (u32 k = 0u; k < opened_brk; ++k) emit_endif();
                --m_scope_depth;
                pop_locals_to(saved);
                break;
            }
            case IrStmtKind::VarDecl: {
                if (s.type.is_matrix()) {
                    IrVal mv{};
                    mv.type = s.type;
                    mv.cols = s.type.cols;
                    for (u32 c = 0u; c < 4u; ++c) {
                        mv.mat_cols[c] = make_vreg(GpuIrBase::Float, 4u).vreg;
                    }
                    m_locals.push_back(IrLocal{s.name, mv, m_scope_depth});
                    break;
                }
                IrVal lv = make_vreg(s.type.base, s.type.comps);
                if (s.expr0 != kIrInvalidNode) {
                    emit_mov_to(lv, emit_expr(s.expr0));
                } else {
                    const IrVal z = (s.type.base == GpuIrBase::Float)
                                        ? emit_imm_f(0.0f)
                                        : emit_imm_i(0, s.type.base);
                    emit_mov_to(lv, z);
                }
                m_locals.push_back(IrLocal{s.name, lv, m_scope_depth});
                break;
            }
            case IrStmtKind::Expr:
                keel::discard(emit_expr(s.expr0));
                break;
            case IrStmtKind::If: {
                const IrVal c = to_int(emit_expr(s.expr0));
                emit_if_open(c.vreg);
                emit_stmt(s.stmt0);
                if (s.stmt1 != kIrInvalidNode) {
                    emit_else();
                    emit_stmt(s.stmt1);
                }
                emit_endif();
                break;
            }
            case IrStmtKind::For: {
                if (!try_emit_unrolled_for(s)) {
                    emit_dynamic_for(s);
                }
                break;
            }
            case IrStmtKind::While: {
                GpuIrInst lp{}; lp.op = GpuIrOp::Loop; emit(lp);
                const IrVal cond = to_int(emit_expr(s.expr0));
                const IrVal neg_c = emit_op1(GpuIrOp::Not, GpuIrBase::Bool, 1u, cond);
                emit_if_open(neg_c.vreg);
                GpuIrInst brk{}; brk.op = GpuIrOp::Break; emit(brk);
                emit_endif();
                const bool prev_dyn = m_frames.back().inside_dynamic_loop;
                m_frames.back().inside_dynamic_loop = true;
                emit_stmt(s.stmt1);
                m_frames.back().inside_dynamic_loop = prev_dyn;
                GpuIrInst el{}; el.op = GpuIrOp::EndLoop; emit(el);
                break;
            }
            case IrStmtKind::Return: {
                if (m_frames.empty()) break;
                auto& fr = m_frames.back();
                if (!fr.is_main && fr.ret_type.base != GpuIrBase::Void && s.expr0 != kIrInvalidNode) {
                    emit_mov_to(fr.ret_val, emit_expr(s.expr0));
                }
                if (fr.has_early_ret) {
                    GpuIrInst in{};
                    in.op = GpuIrOp::ImmBool;
                    in.type = GpuIrType{GpuIrBase::Bool, 1u, 1u, 0u};
                    in.dst = fr.alive_vreg;
                    in.write_mask = 1u;
                    in.imm_i = 0;
                    emit(in);
                }
                break;
            }
            case IrStmtKind::Break: {
                if (!m_frames.empty() && m_frames.back().inside_unrolled_loop) {
                    m_frames.back().loop_saw_break = true;
                    GpuIrInst in{};
                    in.op = GpuIrOp::ImmBool;
                    in.type = GpuIrType{GpuIrBase::Bool, 1u, 1u, 0u};
                    in.dst = m_frames.back().loop_active_vreg;
                    in.write_mask = 1u;
                    in.imm_i = 0;
                    emit(in);
                } else {
                    GpuIrInst in{}; in.op = GpuIrOp::Break; emit(in);
                }
                break;
            }
            case IrStmtKind::Continue: {
                GpuIrInst in{}; in.op = GpuIrOp::Continue; emit(in);
                break;
            }
            case IrStmtKind::Discard: {
                m_mod.uses_discard = true;
                GpuIrInst in{}; in.op = GpuIrOp::Discard; emit(in);
                break;
            }
        }
    }

    [[nodiscard]] bool eval_const_i32(u32 expr_id, i32& out) const noexcept {
        if (expr_id == kIrInvalidNode || expr_id >= m_ast.exprs.size()) return false;
        const IrExprNode& e = m_ast.exprs[expr_id];
        if (e.kind == IrExprKind::IntLit || e.kind == IrExprKind::UIntLit) { out = e.ival; return true; }
        if (e.kind == IrExprKind::Unary && e.op == IrTokKind::Minus) {
            i32 v = 0;
            if (eval_const_i32(e.a, v)) { out = -v; return true; }
        }
        if (e.kind == IrExprKind::Ident) {
            for (usize i = m_locals.size(); i > 0u; --i) {
                if (m_locals[i - 1u].name == e.name && m_locals[i - 1u].val.is_const_int) {
                    out = m_locals[i - 1u].val.const_i;
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] bool try_emit_unrolled_for(const IrStmtNode& s) noexcept {
        if (s.stmt0 == kIrInvalidNode || s.expr0 == kIrInvalidNode) return false;
        const IrStmtNode& init = m_ast.stmts[s.stmt0];
        if (init.kind != IrStmtKind::VarDecl || init.expr0 == kIrInvalidNode) return false;
        i32 cur = 0;
        if (!eval_const_i32(init.expr0, cur)) return false;
        const IrExprNode& cond = m_ast.exprs[s.expr0];
        if (cond.kind != IrExprKind::Binary || cond.a == kIrInvalidNode || cond.b == kIrInvalidNode) return false;
        i32 limit = 0;
        if (!eval_const_i32(cond.b, limit)) return false;
        i32 step = 1;
        if (s.expr1 != kIrInvalidNode) {
            const IrExprNode& st = m_ast.exprs[s.expr1];
            if (st.kind == IrExprKind::Unary && st.op == IrTokKind::MinusMinus) step = -1;
            else if (st.kind == IrExprKind::Binary && st.op == IrTokKind::MinusEq) {
                i32 mag = 1;
                if (eval_const_i32(st.b, mag)) step = -mag;
            } else if (st.kind == IrExprKind::Binary && st.op == IrTokKind::PlusEq) {
                i32 mag = 1;
                if (eval_const_i32(st.b, mag)) step = mag;
            }
        }
        const bool has_brk = stmt_has_break(s.stmt1);
        const bool prev_loop = m_frames.back().inside_unrolled_loop;
        const u32 prev_lreg = m_frames.back().loop_active_vreg;
        const bool prev_brk = m_frames.back().loop_saw_break;
        u32 act_vreg = kGpuIrNoReg;
        if (has_brk) {
            act_vreg = emit_imm_bool(true).vreg;
            m_frames.back().inside_unrolled_loop = true;
            m_frames.back().loop_active_vreg = act_vreg;
            m_frames.back().loop_saw_break = false;
        }
        u32 opened = 0u;
        for (u32 iter = 0u; iter < 32u && m_err.is_ok(); ++iter) {
            bool go = false;
            if (cond.op == IrTokKind::Lt) go = (cur < limit);
            else if (cond.op == IrTokKind::Le) go = (cur <= limit);
            else if (cond.op == IrTokKind::Gt) go = (cur > limit);
            else if (cond.op == IrTokKind::Ge) go = (cur >= limit);
            if (!go) break;
            if (has_brk && iter > 0u) {
                emit_if_open(act_vreg);
                ++opened;
            }
            const usize saved = m_locals.size();
            IrVal iv = emit_imm_i(cur, init.type.base);
            m_locals.push_back(IrLocal{init.name, iv, m_scope_depth + 1u});
            emit_stmt(s.stmt1);
            pop_locals_to(saved);
            cur += step;
        }
        for (u32 k = 0u; k < opened; ++k) emit_endif();
        m_frames.back().inside_unrolled_loop = prev_loop;
        m_frames.back().loop_active_vreg = prev_lreg;
        m_frames.back().loop_saw_break = prev_brk;
        return true;
    }

    void emit_dynamic_for(const IrStmtNode& s) noexcept {
        const usize saved = m_locals.size();
        emit_stmt(s.stmt0);
        GpuIrInst lp{}; lp.op = GpuIrOp::Loop; emit(lp);
        if (s.expr0 != kIrInvalidNode) {
            const IrVal cond = to_int(emit_expr(s.expr0));
            const IrVal neg_c = emit_op1(GpuIrOp::Not, GpuIrBase::Bool, 1u, cond);
            emit_if_open(neg_c.vreg);
            GpuIrInst brk{}; brk.op = GpuIrOp::Break; emit(brk);
            emit_endif();
        }
        const bool prev_dyn = m_frames.back().inside_dynamic_loop;
        m_frames.back().inside_dynamic_loop = true;
        emit_stmt(s.stmt1);
        m_frames.back().inside_dynamic_loop = prev_dyn;
        if (s.expr1 != kIrInvalidNode) keel::discard(emit_expr(s.expr1));
        GpuIrInst el{}; el.op = GpuIrOp::EndLoop; emit(el);
        pop_locals_to(saved);
    }

    [[nodiscard]] static IrVal apply_swizzle(const IrVal& base, StringRef mem) noexcept {
        IrVal r = base;
        const u8 n = (mem.size() > 4u) ? 4u : as<u8>(mem.size());
        r.type.comps = (n > 0u) ? n : 1u;
        r.is_const_int = false;
        r.is_const_float = false;
        for (u8 c = 0u; c < r.type.comps; ++c) {
            const u8 k = ir_swiz_idx(mem[c]);
            r.swiz[c] = (k < 4u) ? base.swiz[(base.type.comps == 1u) ? 0u : ((k < base.type.comps) ? k : (base.type.comps - 1u))] : 0u;
        }
        for (u8 c = r.type.comps; c < 4u; ++c) r.swiz[c] = r.swiz[r.type.comps - 1u];
        return r;
    }

    [[nodiscard]] IrVal resolve_lvalue(u32 expr_id) noexcept {
        const IrExprNode& e = m_ast.exprs[expr_id];
        if (e.kind == IrExprKind::Ident) return lookup_ident(e.name, true);
        if (e.kind == IrExprKind::Member) return apply_swizzle(resolve_lvalue(e.a), e.name);
        fail(ErrorCode::NotSupported);
        return emit_imm_f(0.0f);
    }

    [[nodiscard]] IrVal emit_expr(u32 expr_id) noexcept {
        if (!m_err.is_ok() || expr_id == kIrInvalidNode || expr_id >= m_ast.exprs.size()) return emit_imm_f(0.0f);
        const IrExprNode& e = m_ast.exprs[expr_id];
        switch (e.kind) {
            case IrExprKind::FloatLit: return emit_imm_f(e.fval);
            case IrExprKind::IntLit: return emit_imm_i(e.ival, GpuIrBase::Int);
            case IrExprKind::UIntLit: return emit_imm_i(e.ival, GpuIrBase::UInt);
            case IrExprKind::BoolLit: return emit_imm_bool(e.ival != 0);
            case IrExprKind::Ident: return lookup_ident(e.name, false);
            case IrExprKind::Member: return apply_swizzle(emit_expr(e.a), e.name);
            case IrExprKind::Index: {
                const IrVal arr = emit_expr(e.a);
                i32 idx = 0;
                if (arr.is_uniform && arr.array_size > 0u && eval_const_i32(e.b, idx)) {
                    const u32 cl = (idx < 0) ? 0u : ((as<u32>(idx) >= arr.array_size) ? (arr.array_size - 1u) : as<u32>(idx));
                    return load_uniform_vec4(arr.slot + cl, arr.type.base, arr.type.comps);
                }
                if (arr.is_uniform && arr.array_size > 0u) {
                    const IrVal iv = to_int(emit_expr(e.b));
                    m_mod.uses_addr = true;
                    IrVal r = make_vreg(arr.type.base, arr.type.comps);
                    GpuIrInst in{};
                    in.op = GpuIrOp::LoadUniformDynamic;
                    in.type = r.type;
                    in.dst = r.vreg;
                    in.write_mask = ir_mask_for_comps(arr.type.comps);
                    in.src[0] = iv.vreg;
                    copy_swiz(in.src_swiz[0], iv.swiz, iv.type.comps);
                    in.aux0 = arr.slot;
                    in.aux1 = arr.array_size;
                    emit(in);
                    return r;
                }
                if (arr.cols == 4u && eval_const_i32(e.b, idx) && idx >= 0 && idx < 4) {
                    IrVal col{};
                    col.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
                    col.vreg = arr.mat_cols[idx];
                    return col;
                }
                fail(ErrorCode::NotSupported);
                return emit_imm_f(0.0f);
            }
            case IrExprKind::Unary: return emit_unary(e);
            case IrExprKind::Binary: return emit_binary(e);
            case IrExprKind::Ternary: {
                const IrVal cond = to_int(emit_expr(e.a));
                IrVal th = emit_expr(e.b);
                IrVal el = emit_expr(e.c);
                const u8 comps = (th.type.comps >= el.type.comps) ? th.type.comps : el.type.comps;
                const GpuIrBase bt = (th.type.base == GpuIrBase::Float || el.type.base == GpuIrBase::Float) ? GpuIrBase::Float : th.type.base;
                if (bt == GpuIrBase::Float) { th = to_float(th); el = to_float(el); }
                else { th = to_int(th); el = to_int(el); }
                return emit_op3(GpuIrOp::Select, bt, comps, cond, th, el);
            }
            case IrExprKind::Call: return emit_call(e);
        }
        return emit_imm_f(0.0f);
    }

    [[nodiscard]] IrVal emit_unary(const IrExprNode& e) noexcept {
        if (e.op == IrTokKind::Minus) {
            const IrVal a = emit_expr(e.a);
            if (a.is_const_float) return emit_imm_f(-a.const_f);
            if (a.is_const_int) return emit_imm_i(-a.const_i, a.type.base);
            if (a.type.base == GpuIrBase::Float) return emit_op1(GpuIrOp::Neg, GpuIrBase::Float, a.type.comps, a);
            return emit_op1(GpuIrOp::INeg, GpuIrBase::Int, a.type.comps, a);
        }
        if (e.op == IrTokKind::Not) {
            const IrVal a = to_int(emit_expr(e.a));
            return emit_op1(GpuIrOp::Not, GpuIrBase::Bool, a.type.comps, a);
        }
        if (e.op == IrTokKind::PlusPlus || e.op == IrTokKind::MinusMinus) {
            const IrVal lv = resolve_lvalue(e.a);
            const IrVal one = lv.type.is_int_like() ? emit_imm_i(1, lv.type.base) : emit_imm_f(1.0f);
            const GpuIrOp op = lv.type.is_int_like()
                                   ? ((e.op == IrTokKind::PlusPlus) ? GpuIrOp::IAdd : GpuIrOp::ISub)
                                   : ((e.op == IrTokKind::PlusPlus) ? GpuIrOp::Add : GpuIrOp::Sub);
            const IrVal res = emit_op2(op, lv.type.base, lv.type.comps, lv, one);
            emit_mov_to(lv, res);
            return res;
        }
        return emit_expr(e.a);
    }

    [[nodiscard]] IrVal emit_binary(const IrExprNode& e) noexcept {
        if (e.op == IrTokKind::Assign) {
            const IrVal dst = resolve_lvalue(e.a);
            const IrVal src = emit_expr(e.b);
            emit_mov_to(dst, src);
            return dst;
        }
        if (e.op == IrTokKind::PlusEq || e.op == IrTokKind::MinusEq ||
            e.op == IrTokKind::StarEq || e.op == IrTokKind::SlashEq) {
            const IrVal dst = resolve_lvalue(e.a);
            const IrVal rhs = emit_expr(e.b);
            IrTokKind bop = IrTokKind::Plus;
            if (e.op == IrTokKind::MinusEq) bop = IrTokKind::Minus;
            else if (e.op == IrTokKind::StarEq) bop = IrTokKind::Star;
            else if (e.op == IrTokKind::SlashEq) bop = IrTokKind::Slash;
            const IrVal res = emit_binary_vals(bop, dst, rhs);
            emit_mov_to(dst, res);
            return dst;
        }
        return emit_binary_vals(e.op, emit_expr(e.a), emit_expr(e.b));
    }

    [[nodiscard]] IrVal emit_binary_vals(IrTokKind op, const IrVal& lin, const IrVal& rin) noexcept {
        // mat4 * vec4
        if (op == IrTokKind::Star && lin.cols == 4u && rin.cols == 1u) {
            const IrVal v = to_float(rin);
            IrVal cols[4]{};
            for (u32 c = 0u; c < 4u; ++c) {
                cols[c].type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
                cols[c].vreg = lin.mat_cols[c];
            }
            const char lanes[4] = {'x', 'y', 'z', 'w'};
            IrVal acc = emit_op2(GpuIrOp::Mul, GpuIrBase::Float, 4u, cols[0], apply_swizzle(v, StringRef(&lanes[0], 1u)));
            for (u32 c = 1u; c < 4u; ++c) {
                acc = emit_op3(GpuIrOp::Fma, GpuIrBase::Float, 4u, cols[c], apply_swizzle(v, StringRef(&lanes[c], 1u)), acc);
            }
            return acc;
        }
        IrVal l = lin, r = rin;
        const u8 comps = (l.type.comps >= r.type.comps) ? l.type.comps : r.type.comps;
        const bool any_float = (l.type.base == GpuIrBase::Float || r.type.base == GpuIrBase::Float);

        if (op == IrTokKind::AndAnd || op == IrTokKind::OrOr) {
            l = to_int(l); r = to_int(r);
            return emit_op2(op == IrTokKind::AndAnd ? GpuIrOp::And : GpuIrOp::Or, GpuIrBase::Bool, comps, l, r);
        }
        if (op == IrTokKind::BitAnd || op == IrTokKind::BitOr || op == IrTokKind::BitXor ||
            op == IrTokKind::Shl || op == IrTokKind::Shr) {
            l = to_int(l); r = to_int(r);
            GpuIrOp io = GpuIrOp::BitAnd;
            if (op == IrTokKind::BitOr) io = GpuIrOp::BitOr;
            else if (op == IrTokKind::BitXor) io = GpuIrOp::BitXor;
            else if (op == IrTokKind::Shl) io = GpuIrOp::Shl;
            else if (op == IrTokKind::Shr) io = GpuIrOp::Shr;
            return emit_op2(io, l.type.base, comps, l, r);
        }
        if (op == IrTokKind::Eq || op == IrTokKind::Ne ||
            op == IrTokKind::Lt || op == IrTokKind::Le ||
            op == IrTokKind::Gt || op == IrTokKind::Ge) {
            if (any_float) { l = to_float(l); r = to_float(r); }
            else { l = to_int(l); r = to_int(r); }
            GpuIrOp co = GpuIrOp::CmpEq;
            if (op == IrTokKind::Ne) co = GpuIrOp::CmpNe;
            else if (op == IrTokKind::Lt) co = GpuIrOp::CmpLt;
            else if (op == IrTokKind::Le) co = GpuIrOp::CmpLe;
            else if (op == IrTokKind::Gt) co = GpuIrOp::CmpGt;
            else if (op == IrTokKind::Ge) co = GpuIrOp::CmpGe;
            return emit_op2(co, GpuIrBase::Bool, comps, l, r);
        }
        if (any_float) {
            l = to_float(l); r = to_float(r);
            switch (op) {
                case IrTokKind::Plus: return emit_op2(GpuIrOp::Add, GpuIrBase::Float, comps, l, r);
                case IrTokKind::Minus: return emit_op2(GpuIrOp::Sub, GpuIrBase::Float, comps, l, r);
                case IrTokKind::Star: return emit_op2(GpuIrOp::Mul, GpuIrBase::Float, comps, l, r);
                case IrTokKind::Slash: return emit_op2(GpuIrOp::Div, GpuIrBase::Float, comps, l, r);
                default: fail(ErrorCode::NotSupported); return emit_imm_f(0.0f);
            }
        }
        l = to_int(l); r = to_int(r);
        switch (op) {
            case IrTokKind::Plus: return emit_op2(GpuIrOp::IAdd, l.type.base, comps, l, r);
            case IrTokKind::Minus: return emit_op2(GpuIrOp::ISub, l.type.base, comps, l, r);
            case IrTokKind::Star: return emit_op2(GpuIrOp::IMul, l.type.base, comps, l, r);
            case IrTokKind::Slash: return emit_op2(GpuIrOp::IDiv, l.type.base, comps, l, r);
            case IrTokKind::Percent: return emit_op2(GpuIrOp::IMod, l.type.base, comps, l, r);
            default: fail(ErrorCode::NotSupported); return emit_imm_i(0);
        }
    }

    [[nodiscard]] IrVal emit_ctor(GpuIrBase base, u8 comps, const Array<IrVal>& args) noexcept {
        IrVal out = make_vreg(base, comps);
        if (args.size() == 1u && (args[0].type.comps == 1u || args[0].type.comps == comps)) {
            const IrVal v = (base == GpuIrBase::Float) ? to_float(args[0]) : to_int(args[0]);
            emit_mov_to(out, v);
            return out;
        }
        u8 ch = 0u;
        for (const auto& raw_a : args) {
            const IrVal a = (base == GpuIrBase::Float) ? to_float(raw_a) : to_int(raw_a);
            for (u8 k = 0u; k < a.type.comps && ch < comps; ++k, ++ch) {
                IrVal dst_lane = out;
                dst_lane.type.comps = 1u;
                dst_lane.swiz[0] = dst_lane.swiz[1] = dst_lane.swiz[2] = dst_lane.swiz[3] = ch;
                IrVal src_lane = a;
                src_lane.type.comps = 1u;
                src_lane.swiz[0] = src_lane.swiz[1] = src_lane.swiz[2] = src_lane.swiz[3] = a.swiz[k];
                emit_mov_to(dst_lane, src_lane);
            }
        }
        return out;
    }

    [[nodiscard]] IrVal emit_call(const IrExprNode& e) noexcept {
        Array<IrVal> args;
        for (u32 i = 0u; i < e.arg_count; ++i) {
            args.push_back(emit_expr(m_ast.expr_args[e.arg_start + i]));
        }
        const StringRef nm = e.name;

        if (nm == "float") return emit_ctor(GpuIrBase::Float, 1u, args);
        if (nm == "vec2") return emit_ctor(GpuIrBase::Float, 2u, args);
        if (nm == "vec3") return emit_ctor(GpuIrBase::Float, 3u, args);
        if (nm == "vec4") return emit_ctor(GpuIrBase::Float, 4u, args);
        if (nm == "int") return emit_ctor(GpuIrBase::Int, 1u, args);
        if (nm == "uint") return emit_ctor(GpuIrBase::UInt, 1u, args);
        if (nm == "ivec2") return emit_ctor(GpuIrBase::Int, 2u, args);
        if (nm == "ivec3") return emit_ctor(GpuIrBase::Int, 3u, args);
        if (nm == "ivec4") return emit_ctor(GpuIrBase::Int, 4u, args);
        if (nm == "uvec2") return emit_ctor(GpuIrBase::UInt, 2u, args);
        if (nm == "uvec3") return emit_ctor(GpuIrBase::UInt, 3u, args);
        if (nm == "uvec4") return emit_ctor(GpuIrBase::UInt, 4u, args);

        if (const IrFuncDef* fn = find_func(nm)) {
            if (m_inline_depth >= 12u) { fail(ErrorCode::OutOfRange); return emit_imm_f(0.0f); }
            ++m_inline_depth;
            const usize saved = m_locals.size();
            ++m_scope_depth;
            for (u32 i = 0u; i < fn->param_count && i < args.size(); ++i) {
                const IrFuncParam& fp = m_ast.params[fn->param_start + i];
                IrVal copy = make_vreg(fp.type.base, fp.type.comps);
                emit_mov_to(copy, args[i]);
                m_locals.push_back(IrLocal{fp.name, copy, m_scope_depth});
            }
            IrFnFrame ff{};
            ff.is_main = false;
            ff.ret_type = fn->ret_type;
            ff.has_early_ret = stmt_has_return(fn->body_stmt);
            if (ff.ret_type.base != GpuIrBase::Void) ff.ret_val = make_vreg(ff.ret_type.base, ff.ret_type.comps);
            if (ff.has_early_ret) ff.alive_vreg = emit_imm_bool(true).vreg;
            m_frames.push_back(ff);
            emit_stmt(fn->body_stmt);
            const IrVal ret_out = m_frames.back().ret_val;
            m_frames.pop_back();
            --m_scope_depth;
            pop_locals_to(saved);
            --m_inline_depth;
            return (fn->ret_type.base != GpuIrBase::Void) ? ret_out : emit_imm_f(0.0f);
        }

        if (nm == "abs" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Abs, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "min" && args.size() == 2u) { const IrVal a = to_float(args[0]), b = to_float(args[1]); return emit_op2(GpuIrOp::Min, GpuIrBase::Float, (a.type.comps >= b.type.comps) ? a.type.comps : b.type.comps, a, b); }
        if (nm == "max" && args.size() == 2u) { const IrVal a = to_float(args[0]), b = to_float(args[1]); return emit_op2(GpuIrOp::Max, GpuIrBase::Float, (a.type.comps >= b.type.comps) ? a.type.comps : b.type.comps, a, b); }
        if (nm == "clamp" && args.size() == 3u) { const IrVal x = to_float(args[0]), lo = to_float(args[1]), hi = to_float(args[2]); return emit_op3(GpuIrOp::Clamp, GpuIrBase::Float, x.type.comps, x, lo, hi); }
        if (nm == "mix" && args.size() == 3u) { const IrVal a = to_float(args[0]), b = to_float(args[1]), t = to_float(args[2]); return emit_op3(GpuIrOp::Mix, GpuIrBase::Float, (a.type.comps >= b.type.comps) ? a.type.comps : b.type.comps, a, b, t); }
        if (nm == "step" && args.size() == 2u) { const IrVal ed = to_float(args[0]), x = to_float(args[1]); return emit_op2(GpuIrOp::Step, GpuIrBase::Float, (ed.type.comps >= x.type.comps) ? ed.type.comps : x.type.comps, ed, x); }
        if (nm == "smoothstep" && args.size() == 3u) { const IrVal e0 = to_float(args[0]), e1 = to_float(args[1]), x = to_float(args[2]); return emit_op3(GpuIrOp::Smoothstep, GpuIrBase::Float, x.type.comps, e0, e1, x); }
        if (nm == "floor" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Floor, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "ceil" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Ceil, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "fract" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Fract, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "sqrt" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Sqrt, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "inversesqrt" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Rsq, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "sin" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Sin, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "cos" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Cos, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "tan" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Tan, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "atan" && (args.size() == 1u || args.size() == 2u)) {
            const IrVal y = to_float(args[0]);
            const IrVal x = (args.size() == 2u) ? to_float(args[1]) : emit_imm_f(1.0f);
            return emit_op2(GpuIrOp::Atan2, GpuIrBase::Float, (y.type.comps >= x.type.comps) ? y.type.comps : x.type.comps, y, x);
        }
        if (nm == "exp2" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Exp2, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "log2" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Log2, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "exp" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Exp, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "log" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Log, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "pow" && args.size() == 2u) { const IrVal x = to_float(args[0]), y = to_float(args[1]); return emit_op2(GpuIrOp::Pow, GpuIrBase::Float, (x.type.comps >= y.type.comps) ? x.type.comps : y.type.comps, x, y); }
        if (nm == "mod" && args.size() == 2u) { const IrVal x = to_float(args[0]), y = to_float(args[1]); return emit_op2(GpuIrOp::Mod, GpuIrBase::Float, (x.type.comps >= y.type.comps) ? x.type.comps : y.type.comps, x, y); }
        if (nm == "radians" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op2(GpuIrOp::Mul, GpuIrBase::Float, a.type.comps, a, emit_imm_f(0.0174532925f)); }
        if (nm == "degrees" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op2(GpuIrOp::Mul, GpuIrBase::Float, a.type.comps, a, emit_imm_f(57.2957795f)); }
        if (nm == "dot" && args.size() == 2u) {
            const IrVal a = to_float(args[0]), b = to_float(args[1]);
            const u8 n = (a.type.comps >= b.type.comps) ? a.type.comps : b.type.comps;
            const IrVal r = emit_op2(GpuIrOp::Dot, GpuIrBase::Float, 1u, a, b);
            m_mod.insts.back().aux1 = as<u32>(n);
            return r;
        }
        if (nm == "length" && args.size() == 1u) {
            const IrVal a = to_float(args[0]);
            const IrVal r = emit_op1(GpuIrOp::Length, GpuIrBase::Float, 1u, a);
            m_mod.insts.back().aux1 = as<u32>(a.type.comps);
            return r;
        }
        if (nm == "normalize" && args.size() == 1u) {
            const IrVal a = to_float(args[0]);
            const IrVal r = emit_op1(GpuIrOp::Normalize, GpuIrBase::Float, a.type.comps, a);
            m_mod.insts.back().aux1 = as<u32>(a.type.comps);
            return r;
        }
        if (nm == "distance" && args.size() == 2u) {
            const IrVal a = to_float(args[0]), b = to_float(args[1]);
            const u8 n = (a.type.comps >= b.type.comps) ? a.type.comps : b.type.comps;
            const IrVal diff = emit_op2(GpuIrOp::Sub, GpuIrBase::Float, n, a, b);
            const IrVal r = emit_op1(GpuIrOp::Length, GpuIrBase::Float, 1u, diff);
            m_mod.insts.back().aux1 = as<u32>(n);
            return r;
        }
        if (nm == "sign" && args.size() == 1u) { const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Sign, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "dFdx" && args.size() == 1u) { m_mod.uses_derivatives = true; const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Ddx, GpuIrBase::Float, a.type.comps, a); }
        if (nm == "dFdy" && args.size() == 1u) { m_mod.uses_derivatives = true; const IrVal a = to_float(args[0]); return emit_op1(GpuIrOp::Ddy, GpuIrBase::Float, a.type.comps, a); }
        if ((nm == "texture" || nm == "texture2D") && args.size() == 2u) {
            const IrVal samp = args[0];
            const IrVal uv = to_float(args[1]);
            IrVal r = make_vreg(GpuIrBase::Float, 4u);
            GpuIrInst in{};
            in.op = GpuIrOp::TexSample2D;
            in.type = r.type;
            in.dst = r.vreg;
            in.write_mask = 0xFu;
            in.src[0] = uv.vreg;
            copy_swiz(in.src_swiz[0], uv.swiz, uv.type.comps);
            in.aux0 = samp.slot;
            emit(in);
            return r;
        }
        if (nm == "texelFetch" && args.size() == 3u) {
            const IrVal samp = args[0];
            const IrVal coord = to_int(args[1]);
            const IrVal lod = to_int(args[2]);
            IrVal r = make_vreg(GpuIrBase::Float, 4u);
            GpuIrInst in{};
            in.op = GpuIrOp::TexFetch2D;
            in.type = r.type;
            in.dst = r.vreg;
            in.write_mask = 0xFu;
            in.src[0] = coord.vreg;
            in.src[1] = lod.vreg;
            copy_swiz(in.src_swiz[0], coord.swiz, coord.type.comps);
            copy_swiz(in.src_swiz[1], lod.swiz, lod.type.comps);
            in.aux0 = samp.slot;
            emit(in);
            return r;
        }

        fail(ErrorCode::NotSupported);
        return emit_imm_f(0.0f);
    }
};

// Helper emitters for `lower_transcendentals`
inline u32 lt_imm(GpuIrModule& mod, Array<GpuIrInst>& out, f32 v) noexcept {
    const u32 r = mod.alloc_vreg(GpuIrType{GpuIrBase::Float, 1u, 1u, 0u});
    GpuIrInst in{};
    in.op = GpuIrOp::ImmFloat;
    in.type = GpuIrType{GpuIrBase::Float, 1u, 1u, 0u};
    in.dst = r;
    in.write_mask = 1u;
    in.imm_f = v;
    out.push_back(in);
    return r;
}

inline u32 lt_op1(GpuIrModule& mod, Array<GpuIrInst>& out, GpuIrOp op, GpuIrBase base, u8 comps, u32 a, const u8 swiz_a[4]) noexcept {
    const u32 r = mod.alloc_vreg(GpuIrType{base, comps, 1u, 0u});
    GpuIrInst in{};
    in.op = op;
    in.type = GpuIrType{base, comps, 1u, 0u};
    in.dst = r;
    in.write_mask = ir_mask_for_comps(comps);
    in.src[0] = a;
    mem_copy(in.src_swiz[0], swiz_a, 4u);
    out.push_back(in);
    return r;
}

inline u32 lt_op2(GpuIrModule& mod, Array<GpuIrInst>& out, GpuIrOp op, GpuIrBase base, u8 comps,
                  u32 a, const u8 swiz_a[4], u32 b, const u8 swiz_b[4]) noexcept {
    const u32 r = mod.alloc_vreg(GpuIrType{base, comps, 1u, 0u});
    GpuIrInst in{};
    in.op = op;
    in.type = GpuIrType{base, comps, 1u, 0u};
    in.dst = r;
    in.write_mask = ir_mask_for_comps(comps);
    in.src[0] = a;
    in.src[1] = b;
    mem_copy(in.src_swiz[0], swiz_a, 4u);
    mem_copy(in.src_swiz[1], swiz_b, 4u);
    out.push_back(in);
    return r;
}

inline u32 lt_op3(GpuIrModule& mod, Array<GpuIrInst>& out, GpuIrOp op, GpuIrBase base, u8 comps,
                  u32 a, const u8 sa[4], u32 b, const u8 sb[4], u32 c, const u8 sc[4]) noexcept {
    const u32 r = mod.alloc_vreg(GpuIrType{base, comps, 1u, 0u});
    GpuIrInst in{};
    in.op = op;
    in.type = GpuIrType{base, comps, 1u, 0u};
    in.dst = r;
    in.write_mask = ir_mask_for_comps(comps);
    in.src[0] = a;
    in.src[1] = b;
    in.src[2] = c;
    mem_copy(in.src_swiz[0], sa, 4u);
    mem_copy(in.src_swiz[1], sb, 4u);
    mem_copy(in.src_swiz[2], sc, 4u);
    out.push_back(in);
    return r;
}

inline void lt_emit_atan2(GpuIrModule& mod, Array<GpuIrInst>& out, const GpuIrInst& inst) noexcept {
    const u8 id_sw[4]{0u, 1u, 2u, 3u};
    const u8 z_sw[4]{0u, 0u, 0u, 0u};
    const u8 comps = inst.type.comps;
    const u32 ax = lt_op1(mod, out, GpuIrOp::Abs, GpuIrBase::Float, comps, inst.src[1], inst.src_swiz[1]);
    const u32 ay = lt_op1(mod, out, GpuIrOp::Abs, GpuIrBase::Float, comps, inst.src[0], inst.src_swiz[0]);
    const u32 mn = lt_op2(mod, out, GpuIrOp::Min, GpuIrBase::Float, comps, ax, id_sw, ay, id_sw);
    u32 mx = lt_op2(mod, out, GpuIrOp::Max, GpuIrBase::Float, comps, ax, id_sw, ay, id_sw);
    const u32 eps = lt_imm(mod, out, 1.0e-12f);
    mx = lt_op2(mod, out, GpuIrOp::Max, GpuIrBase::Float, comps, mx, id_sw, eps, z_sw);
    const u32 t = lt_op2(mod, out, GpuIrOp::Div, GpuIrBase::Float, comps, mn, id_sw, mx, id_sw);
    const u32 u = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, comps, t, id_sw, t, id_sw);
    const u32 c0 = lt_imm(mod, out, 0.0208351f);
    const u32 c1 = lt_imm(mod, out, -0.0851330f);
    const u32 c2 = lt_imm(mod, out, 0.1801410f);
    const u32 c3 = lt_imm(mod, out, -0.3302995f);
    const u32 c4 = lt_imm(mod, out, 0.9998660f);
    u32 p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, u, id_sw, c0, z_sw, c1, z_sw);
    p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, u, id_sw, p, id_sw, c2, z_sw);
    p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, u, id_sw, p, id_sw, c3, z_sw);
    p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, u, id_sw, p, id_sw, c4, z_sw);
    p = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, comps, p, id_sw, t, id_sw);
    const u32 zero = lt_imm(mod, out, 0.0f);
    const u32 half_pi = lt_imm(mod, out, 1.57079633f);
    const u32 pi = lt_imm(mod, out, 3.14159265f);
    const u32 gt = lt_op2(mod, out, GpuIrOp::CmpLt, GpuIrBase::Bool, comps, ax, id_sw, ay, id_sw);
    const u32 hp_sub = lt_op2(mod, out, GpuIrOp::Sub, GpuIrBase::Float, comps, half_pi, z_sw, p, id_sw);
    p = lt_op3(mod, out, GpuIrOp::Select, GpuIrBase::Float, comps, gt, id_sw, hp_sub, id_sw, p, id_sw);
    const u32 x_neg = lt_op2(mod, out, GpuIrOp::CmpLt, GpuIrBase::Bool, comps, inst.src[1], inst.src_swiz[1], zero, z_sw);
    const u32 pi_sub = lt_op2(mod, out, GpuIrOp::Sub, GpuIrBase::Float, comps, pi, z_sw, p, id_sw);
    p = lt_op3(mod, out, GpuIrOp::Select, GpuIrBase::Float, comps, x_neg, id_sw, pi_sub, id_sw, p, id_sw);
    const u32 y_neg = lt_op2(mod, out, GpuIrOp::CmpLt, GpuIrBase::Bool, comps, inst.src[0], inst.src_swiz[0], zero, z_sw);
    const u32 neg_p = lt_op1(mod, out, GpuIrOp::Neg, GpuIrBase::Float, comps, p, id_sw);
    GpuIrInst sel{};
    sel.op = GpuIrOp::Select;
    sel.type = inst.type;
    sel.dst = inst.dst;
    sel.write_mask = inst.write_mask;
    sel.src[0] = y_neg;
    sel.src[1] = neg_p;
    sel.src[2] = p;
    out.push_back(sel);
}

inline void lt_emit_trig_poly(GpuIrModule& mod, Array<GpuIrInst>& out, const GpuIrInst& inst, bool is_cos) noexcept {
    const u8 id_sw[4]{0u, 1u, 2u, 3u};
    const u8 z_sw[4]{0u, 0u, 0u, 0u};
    const u8 comps = inst.type.comps;
    // Cody-Waite range reduction into [-pi, pi]
    const u32 inv_2pi = lt_imm(mod, out, 0.15915494f);
    const u32 half = lt_imm(mod, out, 0.5f);
    const u32 half_pi = lt_imm(mod, out, 1.57079633f);
    const u32 two_pi_hi = lt_imm(mod, out, 6.28318501f);
    const u32 two_pi_lo = lt_imm(mod, out, 2.97188759e-7f);
    u32 x = lt_op1(mod, out, GpuIrOp::Mov, GpuIrBase::Float, comps, inst.src[0], inst.src_swiz[0]);
    if (is_cos) {
        x = lt_op2(mod, out, GpuIrOp::Add, GpuIrBase::Float, comps, x, id_sw, half_pi, z_sw);
    }
    const u32 qf = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, x, id_sw, inv_2pi, z_sw, half, z_sw);
    const u32 q = lt_op1(mod, out, GpuIrOp::Floor, GpuIrBase::Float, comps, qf, id_sw);
    const u32 nq = lt_op1(mod, out, GpuIrOp::Neg, GpuIrBase::Float, comps, q, id_sw);
    u32 r = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, nq, id_sw, two_pi_hi, z_sw, x, id_sw);
    r = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, nq, id_sw, two_pi_lo, z_sw, r, id_sw);
    // Fold r from [-pi, +pi] into [-pi/2, +pi/2] before minimax polynomial evaluation
    const u32 pi = lt_imm(mod, out, 3.14159265f);
    const u32 zero = lt_imm(mod, out, 0.0f);
    const u32 abs_r = lt_op1(mod, out, GpuIrOp::Abs, GpuIrBase::Float, comps, r, id_sw);
    const u32 pi_sub = lt_op2(mod, out, GpuIrOp::Sub, GpuIrBase::Float, comps, pi, z_sw, abs_r, id_sw);
    const u32 mag = lt_op2(mod, out, GpuIrOp::Min, GpuIrBase::Float, comps, abs_r, id_sw, pi_sub, id_sw);
    const u32 is_neg = lt_op2(mod, out, GpuIrOp::CmpLt, GpuIrBase::Bool, comps, r, id_sw, zero, z_sw);
    const u32 neg_mag = lt_op1(mod, out, GpuIrOp::Neg, GpuIrBase::Float, comps, mag, id_sw);
    const u32 rf = lt_op3(mod, out, GpuIrOp::Select, GpuIrBase::Float, comps, is_neg, id_sw, neg_mag, id_sw, mag, id_sw);
    const u32 r2 = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, comps, rf, id_sw, rf, id_sw);
    const u32 s7 = lt_imm(mod, out, -0.00019841f);
    const u32 s5 = lt_imm(mod, out, 0.00833333f);
    const u32 s3 = lt_imm(mod, out, -0.16666667f);
    const u32 one = lt_imm(mod, out, 1.0f);
    u32 p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, r2, id_sw, s7, z_sw, s5, z_sw);
    p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, r2, id_sw, p, id_sw, s3, z_sw);
    p = lt_op3(mod, out, GpuIrOp::Fma, GpuIrBase::Float, comps, r2, id_sw, p, id_sw, one, z_sw);
    GpuIrInst fin{};
    fin.op = GpuIrOp::Mul;
    fin.type = inst.type;
    fin.dst = inst.dst;
    fin.write_mask = inst.write_mask;
    fin.src[0] = rf;
    fin.src[1] = p;
    out.push_back(fin);
}

} // namespace

Result<GpuIrModule> glsl_to_gpu_ir(GpuShaderStage stage, StringRef source) noexcept {
    if (source.empty()) return Error{ErrorCode::InvalidArgument, 0};
    const String pp = ir_preprocess(source);
    const Array<IrToken> toks = ir_tokenize(pp.as_ref());
    IrParser parser(toks);
    parser.parse_program();
    if (!parser.ok()) return parser.error();
    IrBuilder builder(stage, parser.ast());
    return builder.build();
}

Error lower_transcendentals(GpuIrModule& mod, bool lower_trig) noexcept {
    Array<GpuIrInst> out;
    out.reserve(mod.insts.size() + 32u);
    const u8 id_sw[4]{0u, 1u, 2u, 3u};
    const u8 z_sw[4]{0u, 0u, 0u, 0u};

    for (usize i = 0u; i < mod.insts.size(); ++i) {
        const GpuIrInst& in = mod.insts[i];
        switch (in.op) {
            case GpuIrOp::Atan2:
                lt_emit_atan2(mod, out, in);
                break;
            case GpuIrOp::Mod: {
                const u8 c = in.type.comps;
                const u32 q = lt_op2(mod, out, GpuIrOp::Div, GpuIrBase::Float, c, in.src[0], in.src_swiz[0], in.src[1], in.src_swiz[1]);
                const u32 fl = lt_op1(mod, out, GpuIrOp::Floor, GpuIrBase::Float, c, q, id_sw);
                const u32 prod = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, c, fl, id_sw, in.src[1], in.src_swiz[1]);
                GpuIrInst sub{};
                sub.op = GpuIrOp::Sub;
                sub.type = in.type;
                sub.dst = in.dst;
                sub.write_mask = in.write_mask;
                sub.src[0] = in.src[0];
                mem_copy(sub.src_swiz[0], in.src_swiz[0], 4u);
                sub.src[1] = prod;
                out.push_back(sub);
                break;
            }
            case GpuIrOp::Pow: {
                const u8 c = in.type.comps;
                const u32 eps = lt_imm(mod, out, 1.0e-6f);
                const u32 cx = lt_op2(mod, out, GpuIrOp::Max, GpuIrBase::Float, c, in.src[0], in.src_swiz[0], eps, z_sw);
                const u32 lg = lt_op1(mod, out, GpuIrOp::Log2, GpuIrBase::Float, c, cx, id_sw);
                const u32 pr = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, c, lg, id_sw, in.src[1], in.src_swiz[1]);
                GpuIrInst ex{};
                ex.op = GpuIrOp::Exp2;
                ex.type = in.type;
                ex.dst = in.dst;
                ex.write_mask = in.write_mask;
                ex.src[0] = pr;
                out.push_back(ex);
                break;
            }
            case GpuIrOp::Exp: {
                const u32 k = lt_imm(mod, out, 1.44269504f);
                const u32 t = lt_op2(mod, out, GpuIrOp::Mul, GpuIrBase::Float, in.type.comps, in.src[0], in.src_swiz[0], k, z_sw);
                GpuIrInst ex{};
                ex.op = GpuIrOp::Exp2;
                ex.type = in.type;
                ex.dst = in.dst;
                ex.write_mask = in.write_mask;
                ex.src[0] = t;
                out.push_back(ex);
                break;
            }
            case GpuIrOp::Log: {
                const u32 k = lt_imm(mod, out, 0.69314718f);
                const u32 t = lt_op1(mod, out, GpuIrOp::Log2, GpuIrBase::Float, in.type.comps, in.src[0], in.src_swiz[0]);
                GpuIrInst ml{};
                ml.op = GpuIrOp::Mul;
                ml.type = in.type;
                ml.dst = in.dst;
                ml.write_mask = in.write_mask;
                ml.src[0] = t;
                ml.src[1] = k;
                mem_copy(ml.src_swiz[1], z_sw, 4u);
                out.push_back(ml);
                break;
            }
            case GpuIrOp::Tan: {
                const u8 c = in.type.comps;
                u32 sn = kGpuIrNoReg;
                u32 cs = kGpuIrNoReg;
                if (lower_trig) {
                    sn = mod.alloc_vreg(in.type);
                    GpuIrInst s_in = in; s_in.op = GpuIrOp::Sin; s_in.dst = sn;
                    lt_emit_trig_poly(mod, out, s_in, false);
                    cs = mod.alloc_vreg(in.type);
                    GpuIrInst c_in = in; c_in.op = GpuIrOp::Cos; c_in.dst = cs;
                    lt_emit_trig_poly(mod, out, c_in, true);
                } else {
                    sn = lt_op1(mod, out, GpuIrOp::Sin, GpuIrBase::Float, c, in.src[0], in.src_swiz[0]);
                    cs = lt_op1(mod, out, GpuIrOp::Cos, GpuIrBase::Float, c, in.src[0], in.src_swiz[0]);
                }
                GpuIrInst dv{};
                dv.op = GpuIrOp::Div;
                dv.type = in.type;
                dv.dst = in.dst;
                dv.write_mask = in.write_mask;
                dv.src[0] = sn;
                dv.src[1] = cs;
                out.push_back(dv);
                break;
            }
            case GpuIrOp::Sin:
                if (lower_trig) lt_emit_trig_poly(mod, out, in, false);
                else out.push_back(in);
                break;
            case GpuIrOp::Cos:
                if (lower_trig) lt_emit_trig_poly(mod, out, in, true);
                else out.push_back(in);
                break;
            default:
                out.push_back(in);
                break;
        }
    }
    mod.insts = keel::move(out);
    mod.transcendentals_lowered = true;
    return Error::ok();
}

Error scalarize_ir(GpuIrModule& mod) noexcept {
    // Pre-pass: lower compound vector ops into lane-wise elementary ops.
    {
        const u8 id_sw[4]{0u, 1u, 2u, 3u};
        const u8 z_sw[4]{0u, 0u, 0u, 0u};
        Array<GpuIrInst> lowered;
        lowered.reserve(mod.insts.size() + 32u);
        for (usize i = 0u; i < mod.insts.size(); ++i) {
            const GpuIrInst& in = mod.insts[i];
            const u8 c = in.type.comps;
            switch (in.op) {
                case GpuIrOp::Clamp: {
                    const u32 mx = lt_op2(mod, lowered, GpuIrOp::Max, GpuIrBase::Float, c,
                                          in.src[0], in.src_swiz[0], in.src[1], in.src_swiz[1]);
                    GpuIrInst mn{};
                    mn.op = GpuIrOp::Min;
                    mn.type = in.type;
                    mn.dst = in.dst;
                    mn.write_mask = in.write_mask;
                    mn.src[0] = mx;
                    mn.src[1] = in.src[2];
                    mem_copy(mn.src_swiz[1], in.src_swiz[2], 4u);
                    lowered.push_back(mn);
                    break;
                }
                case GpuIrOp::Mix: {
                    const u32 diff = lt_op2(mod, lowered, GpuIrOp::Sub, GpuIrBase::Float, c,
                                            in.src[1], in.src_swiz[1], in.src[0], in.src_swiz[0]);
                    GpuIrInst fma{};
                    fma.op = GpuIrOp::Fma;
                    fma.type = in.type;
                    fma.dst = in.dst;
                    fma.write_mask = in.write_mask;
                    fma.src[0] = diff;
                    fma.src[1] = in.src[2];
                    mem_copy(fma.src_swiz[1], in.src_swiz[2], 4u);
                    fma.src[2] = in.src[0];
                    mem_copy(fma.src_swiz[2], in.src_swiz[0], 4u);
                    lowered.push_back(fma);
                    break;
                }
                case GpuIrOp::Step: {
                    const u32 z = lt_imm(mod, lowered, 0.0f);
                    const u32 o = lt_imm(mod, lowered, 1.0f);
                    const u32 cmp = lt_op2(mod, lowered, GpuIrOp::CmpGe, GpuIrBase::Bool, c,
                                           in.src[1], in.src_swiz[1], in.src[0], in.src_swiz[0]);
                    GpuIrInst sel{};
                    sel.op = GpuIrOp::Select;
                    sel.type = in.type;
                    sel.dst = in.dst;
                    sel.write_mask = in.write_mask;
                    sel.src[0] = cmp;
                    sel.src[1] = o;
                    mem_copy(sel.src_swiz[1], z_sw, 4u);
                    sel.src[2] = z;
                    mem_copy(sel.src_swiz[2], z_sw, 4u);
                    lowered.push_back(sel);
                    break;
                }
                case GpuIrOp::Smoothstep: {
                    const u32 z = lt_imm(mod, lowered, 0.0f);
                    const u32 o = lt_imm(mod, lowered, 1.0f);
                    const u32 two = lt_imm(mod, lowered, 2.0f);
                    const u32 three = lt_imm(mod, lowered, 3.0f);
                    const u32 num = lt_op2(mod, lowered, GpuIrOp::Sub, GpuIrBase::Float, c,
                                           in.src[2], in.src_swiz[2], in.src[0], in.src_swiz[0]);
                    const u32 den = lt_op2(mod, lowered, GpuIrOp::Sub, GpuIrBase::Float, c,
                                           in.src[1], in.src_swiz[1], in.src[0], in.src_swiz[0]);
                    u32 t = lt_op2(mod, lowered, GpuIrOp::Div, GpuIrBase::Float, c, num, id_sw, den, id_sw);
                    t = lt_op2(mod, lowered, GpuIrOp::Max, GpuIrBase::Float, c, t, id_sw, z, z_sw);
                    t = lt_op2(mod, lowered, GpuIrOp::Min, GpuIrBase::Float, c, t, id_sw, o, z_sw);
                    const u32 t2 = lt_op2(mod, lowered, GpuIrOp::Mul, GpuIrBase::Float, c, t, id_sw, t, id_sw);
                    const u32 two_t = lt_op2(mod, lowered, GpuIrOp::Mul, GpuIrBase::Float, c, t, id_sw, two, z_sw);
                    const u32 k = lt_op2(mod, lowered, GpuIrOp::Sub, GpuIrBase::Float, c, three, z_sw, two_t, id_sw);
                    GpuIrInst mul{};
                    mul.op = GpuIrOp::Mul;
                    mul.type = in.type;
                    mul.dst = in.dst;
                    mul.write_mask = in.write_mask;
                    mul.src[0] = t2;
                    mul.src[1] = k;
                    lowered.push_back(mul);
                    break;
                }
                case GpuIrOp::Sign: {
                    const u32 z = lt_imm(mod, lowered, 0.0f);
                    const u32 o = lt_imm(mod, lowered, 1.0f);
                    const u32 gt = lt_op2(mod, lowered, GpuIrOp::CmpLt, GpuIrBase::Bool, c, z, z_sw, in.src[0], in.src_swiz[0]);
                    const u32 lt = lt_op2(mod, lowered, GpuIrOp::CmpLt, GpuIrBase::Bool, c, in.src[0], in.src_swiz[0], z, z_sw);
                    const u32 p = lt_op3(mod, lowered, GpuIrOp::Select, GpuIrBase::Float, c, gt, id_sw, o, z_sw, z, z_sw);
                    const u32 n = lt_op3(mod, lowered, GpuIrOp::Select, GpuIrBase::Float, c, lt, id_sw, o, z_sw, z, z_sw);
                    GpuIrInst sub{};
                    sub.op = GpuIrOp::Sub;
                    sub.type = in.type;
                    sub.dst = in.dst;
                    sub.write_mask = in.write_mask;
                    sub.src[0] = p;
                    sub.src[1] = n;
                    lowered.push_back(sub);
                    break;
                }
                case GpuIrOp::Length: {
                    const u32 d = lt_op2(mod, lowered, GpuIrOp::Dot, GpuIrBase::Float, 1u,
                                         in.src[0], in.src_swiz[0], in.src[0], in.src_swiz[0]);
                    lowered.back().aux1 = (in.aux1 >= 1u && in.aux1 <= 4u) ? in.aux1 : as<u32>(c);
                    GpuIrInst sq{};
                    sq.op = GpuIrOp::Sqrt;
                    sq.type = GpuIrType{GpuIrBase::Float, 1u, 1u, 0u};
                    sq.dst = in.dst;
                    sq.write_mask = 1u;
                    sq.src[0] = d;
                    lowered.push_back(sq);
                    break;
                }
                case GpuIrOp::Normalize: {
                    const u32 n = (in.aux1 >= 1u && in.aux1 <= 4u) ? in.aux1 : as<u32>(c);
                    const u32 d = lt_op2(mod, lowered, GpuIrOp::Dot, GpuIrBase::Float, 1u,
                                         in.src[0], in.src_swiz[0], in.src[0], in.src_swiz[0]);
                    lowered.back().aux1 = n;
                    const u32 eps = lt_imm(mod, lowered, 1.0e-12f);
                    const u32 dm = lt_op2(mod, lowered, GpuIrOp::Max, GpuIrBase::Float, 1u, d, z_sw, eps, z_sw);
                    const u32 inv = lt_op1(mod, lowered, GpuIrOp::Rsq, GpuIrBase::Float, 1u, dm, z_sw);
                    GpuIrInst mul{};
                    mul.op = GpuIrOp::Mul;
                    mul.type = in.type;
                    mul.dst = in.dst;
                    mul.write_mask = in.write_mask;
                    mul.src[0] = in.src[0];
                    mem_copy(mul.src_swiz[0], in.src_swiz[0], 4u);
                    mul.src[1] = inv;
                    mem_copy(mul.src_swiz[1], z_sw, 4u);
                    lowered.push_back(mul);
                    break;
                }
                default:
                    lowered.push_back(in);
                    break;
            }
        }
        mod.insts = keel::move(lowered);
    }

    // Map each vector vreg to 4 scalar vreg IDs (lane 0..3).
    const usize orig_vregs = mod.vreg_types.size();
    Array<u32> lane_map;
    lane_map.resize(orig_vregs * 4u, kGpuIrNoReg);
    Array<GpuIrType> new_types;
    auto alloc_new = [&](GpuIrType ty) noexcept -> u32 {
        const u32 nv = as<u32>(new_types.size());
        new_types.push_back(ty);
        return nv;
    };
    auto get_lane = [&](u32 vreg, u8 lane, GpuIrBase base) noexcept -> u32 {
        if (vreg == kGpuIrNoReg || as<usize>(vreg) >= orig_vregs) return kGpuIrNoReg;
        const usize idx = as<usize>(vreg) * 4u + as<usize>(lane & 3u);
        if (lane_map[idx] == kGpuIrNoReg) {
            lane_map[idx] = alloc_new(GpuIrType{base, 1u, 1u, 0u});
        }
        return lane_map[idx];
    };

    Array<GpuIrInst> out;
    out.reserve(mod.insts.size() * 2u);
    for (usize i = 0u; i < mod.insts.size(); ++i) {
        const GpuIrInst& in = mod.insts[i];
        const bool is_vec_in = (in.op == GpuIrOp::LoadAttrib || in.op == GpuIrOp::LoadUniform ||
                                in.op == GpuIrOp::LoadUniformDynamic || in.op == GpuIrOp::LoadVarying ||
                                in.op == GpuIrOp::LoadFragCoord);
        const bool is_tex = (in.op == GpuIrOp::TexSample2D || in.op == GpuIrOp::TexFetch2D);
        const bool is_vec_out = (in.op == GpuIrOp::StorePosition || in.op == GpuIrOp::StoreVarying ||
                                 in.op == GpuIrOp::StoreFragColor);
        const bool is_ctrl = (in.op == GpuIrOp::If || in.op == GpuIrOp::Else || in.op == GpuIrOp::EndIf ||
                              in.op == GpuIrOp::Loop || in.op == GpuIrOp::Break ||
                              in.op == GpuIrOp::Continue || in.op == GpuIrOp::EndLoop ||
                              in.op == GpuIrOp::Return || in.op == GpuIrOp::Discard);

        if (in.op == GpuIrOp::Dot) {
            const u8 n = (in.aux1 >= 1u && in.aux1 <= 4u) ? as<u8>(in.aux1) : 4u;
            const u32 dst_final = get_lane(in.dst, 0u, GpuIrBase::Float);
            const GpuIrBase sb0 = (in.src[0] != kGpuIrNoReg && as<usize>(in.src[0]) < orig_vregs) ? mod.vreg_types[in.src[0]].base : GpuIrBase::Float;
            const GpuIrBase sb1 = (in.src[1] != kGpuIrNoReg && as<usize>(in.src[1]) < orig_vregs) ? mod.vreg_types[in.src[1]].base : GpuIrBase::Float;
            u32 acc = (n == 1u) ? dst_final : alloc_new(GpuIrType{GpuIrBase::Float, 1u, 1u, 0u});
            GpuIrInst mul0{};
            mul0.op = GpuIrOp::Mul;
            mul0.type = GpuIrType{GpuIrBase::Float, 1u, 1u, 0u};
            mul0.dst = acc;
            mul0.write_mask = 1u;
            mul0.src[0] = get_lane(in.src[0], in.src_swiz[0][0], sb0);
            mul0.src[1] = get_lane(in.src[1], in.src_swiz[1][0], sb1);
            out.push_back(mul0);
            for (u8 k = 1u; k < n; ++k) {
                const u32 next_acc = (k + 1u == n) ? dst_final : alloc_new(GpuIrType{GpuIrBase::Float, 1u, 1u, 0u});
                GpuIrInst fma{};
                fma.op = GpuIrOp::Fma;
                fma.type = GpuIrType{GpuIrBase::Float, 1u, 1u, 0u};
                fma.dst = next_acc;
                fma.write_mask = 1u;
                fma.src[0] = get_lane(in.src[0], in.src_swiz[0][k], sb0);
                fma.src[1] = get_lane(in.src[1], in.src_swiz[1][k], sb1);
                fma.src[2] = acc;
                out.push_back(fma);
                acc = next_acc;
            }
            continue;
        }

        if (is_vec_in) {
            const u8 n = (in.type.comps >= 1u && in.type.comps <= 4u) ? in.type.comps : 1u;
            for (u8 lane = 0u; lane < n; ++lane) {
                GpuIrInst sc = in;
                sc.type.comps = 1u;
                sc.write_mask = 1u;
                sc.dst = get_lane(in.dst, lane, in.type.base);
                sc.imm_i = as<i32>(lane);
                if (in.op == GpuIrOp::LoadUniformDynamic && in.src[0] != kGpuIrNoReg && as<usize>(in.src[0]) < orig_vregs) {
                    const GpuIrBase sb = mod.vreg_types[in.src[0]].base;
                    sc.src[0] = get_lane(in.src[0], in.src_swiz[0][0], sb);
                    sc.src_swiz[0][0] = sc.src_swiz[0][1] = sc.src_swiz[0][2] = sc.src_swiz[0][3] = 0u;
                }
                out.push_back(sc);
            }
            continue;
        }

        if (is_tex) {
            const u32 tex_vec = alloc_new(GpuIrType{GpuIrBase::Float, 4u, 1u, 0u});
            GpuIrInst sc = in;
            sc.type = GpuIrType{GpuIrBase::Float, 4u, 1u, 0u};
            sc.write_mask = 0xFu;
            sc.dst = tex_vec;
            if (in.op == GpuIrOp::TexSample2D) {
                const GpuIrBase sb = (in.src[0] != kGpuIrNoReg && as<usize>(in.src[0]) < orig_vregs) ? mod.vreg_types[in.src[0]].base : GpuIrBase::Float;
                sc.src[0] = get_lane(in.src[0], in.src_swiz[0][0], sb);
                sc.src[1] = get_lane(in.src[0], in.src_swiz[0][1], sb);
                sc.src[2] = kGpuIrNoReg;
                sc.src[3] = kGpuIrNoReg;
            } else {
                const GpuIrBase sb0 = (in.src[0] != kGpuIrNoReg && as<usize>(in.src[0]) < orig_vregs) ? mod.vreg_types[in.src[0]].base : GpuIrBase::Int;
                const GpuIrBase sb1 = (in.src[1] != kGpuIrNoReg && as<usize>(in.src[1]) < orig_vregs) ? mod.vreg_types[in.src[1]].base : GpuIrBase::Int;
                sc.src[0] = get_lane(in.src[0], in.src_swiz[0][0], sb0);
                sc.src[1] = get_lane(in.src[0], in.src_swiz[0][1], sb0);
                sc.src[2] = get_lane(in.src[1], in.src_swiz[1][0], sb1);
                sc.src[3] = kGpuIrNoReg;
            }
            for (usize k = 0u; k < kGpuIrMaxSrc; ++k) {
                sc.src_swiz[k][0] = sc.src_swiz[k][1] = sc.src_swiz[k][2] = sc.src_swiz[k][3] = 0u;
            }
            out.push_back(sc);
            for (u8 lane = 0u; lane < 4u; ++lane) {
                GpuIrInst ex{};
                ex.op = GpuIrOp::ExtractLane;
                ex.type = GpuIrType{GpuIrBase::Float, 1u, 1u, 0u};
                ex.write_mask = 1u;
                ex.dst = get_lane(in.dst, lane, GpuIrBase::Float);
                ex.src[0] = tex_vec;
                ex.aux0 = as<u32>(lane);
                out.push_back(ex);
            }
            continue;
        }

        if (is_vec_out) {
            GpuIrInst copy = in;
            const u32 sv = in.src[0];
            const GpuIrBase sb = (sv != kGpuIrNoReg && as<usize>(sv) < orig_vregs) ? mod.vreg_types[sv].base : GpuIrBase::Float;
            for (u8 p = 0u; p < 4u; ++p) {
                if ((in.write_mask & (1u << p)) != 0u && sv != kGpuIrNoReg) {
                    copy.src[p] = get_lane(sv, in.src_swiz[0][p], sb);
                } else {
                    copy.src[p] = kGpuIrNoReg;
                }
                copy.src_swiz[p][0] = copy.src_swiz[p][1] = copy.src_swiz[p][2] = copy.src_swiz[p][3] = 0u;
            }
            out.push_back(copy);
            continue;
        }

        if (is_ctrl || in.dst == kGpuIrNoReg || in.type.comps <= 1u) {
            GpuIrInst copy = in;
            if (copy.dst != kGpuIrNoReg) {
                copy.dst = get_lane(copy.dst, 0u, copy.type.base);
            }
            for (usize s = 0u; s < kGpuIrMaxSrc; ++s) {
                if (copy.src[s] != kGpuIrNoReg && as<usize>(copy.src[s]) < orig_vregs) {
                    const GpuIrBase sb = mod.vreg_types[copy.src[s]].base;
                    copy.src[s] = get_lane(copy.src[s], copy.src_swiz[s][0], sb);
                    copy.src_swiz[s][0] = copy.src_swiz[s][1] = copy.src_swiz[s][2] = copy.src_swiz[s][3] = 0u;
                }
            }
            out.push_back(copy);
            continue;
        }

        for (u8 lane = 0u; lane < 4u; ++lane) {
            if ((in.write_mask & (1u << lane)) == 0u) continue;
            GpuIrInst sc = in;
            sc.type.comps = 1u;
            sc.write_mask = 1u;
            sc.dst = get_lane(in.dst, lane, in.type.base);
            for (usize s = 0u; s < kGpuIrMaxSrc; ++s) {
                if (in.src[s] != kGpuIrNoReg && as<usize>(in.src[s]) < orig_vregs) {
                    const GpuIrBase sb = mod.vreg_types[in.src[s]].base;
                    const u8 slane = in.src_swiz[s][lane];
                    sc.src[s] = get_lane(in.src[s], slane, sb);
                    sc.src_swiz[s][0] = sc.src_swiz[s][1] = sc.src_swiz[s][2] = sc.src_swiz[s][3] = 0u;
                }
            }
            out.push_back(sc);
        }
    }

    mod.insts = keel::move(out);
    mod.vreg_types = keel::move(new_types);
    mod.scalarized = true;
    return Error::ok();
}

Result<GpuIrRegAllocResult> analyze_liveness_and_alloc_regs(const GpuIrModule& mod,
                                                            u32 max_phys_regs) noexcept {
    const usize n_vregs = mod.vreg_types.size();
    GpuIrRegAllocResult res{};
    Array<u32> def_count;
    res.ranges.resize(n_vregs, GpuIrLiveRange{});
    res.vreg_to_phys.resize(n_vregs, kGpuIrNoReg);
    def_count.resize(n_vregs, 0u);

    // Track loop nesting so values live across loop back-edges extend to EndLoop.
    Array<u32> loop_starts;
    struct LoopSpan { u32 start; u32 end; };
    Array<LoopSpan> loops;
    for (usize i = 0u; i < mod.insts.size(); ++i) {
        const GpuIrInst& in = mod.insts[i];
        if (in.op == GpuIrOp::Loop) {
            loop_starts.push_back(as<u32>(i));
        } else if (in.op == GpuIrOp::EndLoop && !loop_starts.empty()) {
            loops.push_back(LoopSpan{loop_starts.back(), as<u32>(i)});
            loop_starts.pop_back();
        }
        if (in.dst != kGpuIrNoReg && as<usize>(in.dst) < n_vregs) {
            ++def_count[in.dst];
            auto& lr = res.ranges[in.dst];
            if (!lr.valid) {
                lr.first_def = as<u32>(i);
                lr.last_use = as<u32>(i);
                lr.valid = true;
            } else {
                lr.last_use = as<u32>(i);
            }
        }
        for (usize s = 0u; s < kGpuIrMaxSrc; ++s) {
            const u32 sr = in.src[s];
            if (sr != kGpuIrNoReg && as<usize>(sr) < n_vregs) {
                auto& lr = res.ranges[sr];
                if (!lr.valid) {
                    lr.first_def = as<u32>(i);
                    lr.last_use = as<u32>(i);
                    lr.valid = true;
                } else if (as<u32>(i) > lr.last_use) {
                    lr.last_use = as<u32>(i);
                }
            }
        }
    }
    for (const auto& lp : loops) {
        for (usize v = 0u; v < n_vregs; ++v) {
            auto& lr = res.ranges[v];
            if (!lr.valid) continue;
            const bool touches_loop = (lr.first_def <= lp.end && lr.last_use >= lp.start);
            if (touches_loop && (lr.first_def < lp.start || def_count[v] > 1u)) {
                if (lr.first_def > lp.start) lr.first_def = lp.start;
                if (lr.last_use < lp.end) lr.last_use = lp.end;
            }
        }
    }

    // Linear scan over instruction indices (already sorted by first_def in program order).
    Array<u32> active_phys_end;
    active_phys_end.resize(as<usize>(max_phys_regs), kGpuIrNoReg);
    Array<bool> phys_used;
    phys_used.resize(as<usize>(max_phys_regs), false);

    // Order valid virtual regs by first_def
    Array<u32> order;
    for (usize v = 0u; v < n_vregs; ++v) {
        if (res.ranges[v].valid) order.push_back(as<u32>(v));
    }
    for (usize i = 1u; i < order.size(); ++i) {
        const u32 key = order[i];
        const u32 kd = res.ranges[key].first_def;
        usize j = i;
        while (j > 0u && res.ranges[order[j - 1u]].first_def > kd) {
            order[j] = order[j - 1u];
            --j;
        }
        order[j] = key;
    }

    for (u32 v : order) {
        const auto& lr = res.ranges[v];
        // Expire finished intervals
        for (u32 p = 0u; p < max_phys_regs; ++p) {
            if (phys_used[p] && active_phys_end[p] < lr.first_def) {
                phys_used[p] = false;
                active_phys_end[p] = kGpuIrNoReg;
            }
        }
        u32 chosen = kGpuIrNoReg;
        for (u32 p = 0u; p < max_phys_regs; ++p) {
            if (!phys_used[p]) {
                chosen = p;
                break;
            }
        }
        if (chosen == kGpuIrNoReg) {
            res.spilled = true;
            return Error{ErrorCode::OutOfRange, as<i32>(max_phys_regs)};
        }
        phys_used[chosen] = true;
        active_phys_end[chosen] = lr.last_use;
        res.vreg_to_phys[v] = chosen;
        if (chosen + 1u > res.phys_regs_used) {
            res.phys_regs_used = chosen + 1u;
        }
    }
    return res;
}

Error link_ir_varyings(GpuIrModule& vs, GpuIrModule& fs) noexcept {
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
    return Error::ok();
}

} // namespace keel::bare
