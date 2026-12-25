#include "keel/bare/virgl_gles3.h"
#include "keel/format.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// ============================================================================
// Minimal String / Char Helpers (Zero STL, KeelGuidelines Strict)
// ============================================================================

[[nodiscard]] constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

[[nodiscard]] constexpr bool is_alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

[[nodiscard]] constexpr bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_alnum(char c) noexcept {
    return is_alpha(c) || is_digit(c);
}

[[nodiscard]] constexpr bool is_hexdigit(char c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] inline i32 parse_i32_dec(StringRef s) noexcept {
    usize i = 0u;
    bool neg = false;
    if (i < s.size() && s[i] == '-') {
        neg = true;
        ++i;
    }
    if (i + 1u < s.size() && s[i] == '0' && (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
        i += 2u;
        u32 v = 0u;
        while (i < s.size() && is_hexdigit(s[i])) {
            const char c = s[i++];
            u32 d = 0u;
            if (is_digit(c)) d = as<u32>(c - '0');
            else if (c >= 'a' && c <= 'f') d = 10u + as<u32>(c - 'a');
            else d = 10u + as<u32>(c - 'A');
            v = (v << 4u) | d;
        }
        return neg ? -as<i32>(v) : as<i32>(v);
    }
    i64 v = 0;
    while (i < s.size() && is_digit(s[i])) {
        v = v * 10 + as<i64>(s[i++] - '0');
    }
    return as<i32>(neg ? -v : v);
}

[[nodiscard]] inline f32 parse_f32_simple(StringRef s) noexcept {
    usize i = 0u;
    bool neg = false;
    if (i < s.size() && s[i] == '-') {
        neg = true;
        ++i;
    } else if (i < s.size() && s[i] == '+') {
        ++i;
    }
    f64 val = 0.0;
    while (i < s.size() && is_digit(s[i])) {
        val = val * 10.0 + as<f64>(s[i++] - '0');
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        f64 frac = 0.1;
        while (i < s.size() && is_digit(s[i])) {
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
        while (i < s.size() && is_digit(s[i])) {
            exp = exp * 10 + as<i32>(s[i++] - '0');
        }
        f64 p = 1.0;
        for (i32 k = 0; k < exp && k < 64; ++k) {
            p *= 10.0;
        }
        if (eneg) val /= p;
        else val *= p;
    }
    return as<f32>(neg ? -val : val);
}

inline void append_char(String& dst, char c) noexcept {
    dst.append(StringRef(&c, 1u));
}

inline void append_str(String& dst, StringRef s) noexcept {
    if (!s.empty()) dst.append(s);
}

inline void append_u32(String& dst, u32 v) noexcept {
    FixedString<16> tmp{};
    format_into(tmp, "{}", v);
    dst.append(tmp.as_ref());
}

inline void append_i32(String& dst, i32 v) noexcept {
    FixedString<16> tmp{};
    format_into(tmp, "{}", v);
    dst.append(tmp.as_ref());
}

inline void append_f32(String& dst, f32 v) noexcept {
    if (v == 0.0f) {
        dst.append("0.0000");
        return;
    }
    bool neg = false;
    f64 d = as<f64>(v);
    if (d < 0.0) {
        neg = true;
        d = -d;
    }
    if (neg) append_char(dst, '-');

    // Emit fixed/scientific precision safely for TGSI FLT32 literals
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

[[nodiscard]] constexpr char swiz_char(u8 ch) noexcept {
    constexpr char kMap[4] = {'x', 'y', 'z', 'w'};
    return kMap[ch & 3u];
}

// ============================================================================
// Phase 1: Lightweight GLSL Preprocessor
// ============================================================================

struct MacroDef {
    String name{};
    String body{};
};

[[nodiscard]] inline String strip_comments(StringRef src) noexcept {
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
                if (src[i] == '\n') append_char(out, '\n');
                ++i;
            }
            if (i + 1u < src.size()) i += 2u;
            continue;
        }
        append_char(out, c);
        ++i;
    }
    return out;
}

[[nodiscard]] inline const MacroDef* find_macro(const Array<MacroDef>& macros, StringRef name) noexcept {
    for (usize i = 0u; i < macros.size(); ++i) {
        if (macros[i].name.as_ref() == name) return &macros[i];
    }
    return nullptr;
}

[[nodiscard]] inline String expand_macros(StringRef line, const Array<MacroDef>& macros, u32 depth = 0u) noexcept {
    if (macros.empty() || depth > 8u) return String::from(line);
    String out;
    out.reserve(line.size());
    usize i = 0u;
    bool changed = false;
    while (i < line.size()) {
        if (is_alpha(line[i])) {
            const usize start = i;
            while (i < line.size() && is_alnum(line[i])) ++i;
            const StringRef id(line.data() + start, i - start);
            if (const MacroDef* m = find_macro(macros, id)) {
                append_str(out, m->body.as_ref());
                changed = true;
            } else {
                append_str(out, id);
            }
        } else {
            append_char(out, line[i++]);
        }
    }
    if (changed) {
        return expand_macros(out.as_ref(), macros, depth + 1u);
    }
    return out;
}

[[nodiscard]] inline String preprocess(StringRef raw_src) noexcept {
    const String clean = strip_comments(raw_src);
    const StringRef s = clean.as_ref();

    Array<MacroDef> macros;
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
        const usize line_start = pos;
        while (pos < s.size() && s[pos] != '\n') ++pos;
        const StringRef line(s.data() + line_start, pos - line_start);
        if (pos < s.size() && s[pos] == '\n') ++pos;

        usize t = 0u;
        while (t < line.size() && is_space(line[t])) ++t;
        if (t < line.size() && line[t] == '#') {
            ++t;
            while (t < line.size() && is_space(line[t])) ++t;
            const usize kw_s = t;
            while (t < line.size() && is_alnum(line[t])) ++t;
            const StringRef kw(line.data() + kw_s, t - kw_s);
            while (t < line.size() && is_space(line[t])) ++t;

            if (kw == "ifdef" || kw == "ifndef") {
                const usize ns = t;
                while (t < line.size() && is_alnum(line[t])) ++t;
                const StringRef name(line.data() + ns, t - ns);
                const bool defined = (find_macro(macros, name) != nullptr);
                const bool take = (kw == "ifdef") ? defined : !defined;
                CondFrame fr{};
                fr.parent_active = is_active();
                fr.this_active = take;
                fr.any_taken = take;
                cond_stack.push_back(fr);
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
                while (t < line.size() && is_alnum(line[t])) ++t;
                const StringRef name(line.data() + ns, t - ns);
                while (t < line.size() && is_space(line[t])) ++t;
                usize be = line.size();
                while (be > t && is_space(line[be - 1u])) --be;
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
                    MacroDef md{};
                    md.name = String::from(name);
                    md.body = String::from(body);
                    macros.push_back(keel::move(md));
                }
            }
            append_char(out, '\n');
            continue;
        }

        if (!is_active()) {
            append_char(out, '\n');
            continue;
        }
        const String expanded = expand_macros(line, macros);
        append_str(out, expanded.as_ref());
        append_char(out, '\n');
    }
    return out;
}

// ============================================================================
// Phase 2: Lexer
// ============================================================================

enum class TokKind : u8 {
    Eof = 0,
    Ident,
    IntLit,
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

struct Token {
    TokKind kind = TokKind::Eof;
    StringRef text{};
    i32 int_val = 0;
    f32 float_val = 0.0f;
};

[[nodiscard]] inline Array<Token> tokenize(StringRef src) noexcept {
    Array<Token> toks;
    usize i = 0u;
    while (i < src.size()) {
        while (i < src.size() && is_space(src[i])) ++i;
        if (i >= src.size()) break;
        const char c = src[i];
        const char n = (i + 1u < src.size()) ? src[i + 1u] : '\0';

        if (is_alpha(c)) {
            const usize s = i;
            while (i < src.size() && is_alnum(src[i])) ++i;
            toks.push_back(Token{TokKind::Ident, StringRef(src.data() + s, i - s), 0, 0.0f});
            continue;
        }
        if (is_digit(c) || (c == '.' && is_digit(n))) {
            const usize s = i;
            bool is_float = false;
            if (c == '0' && (n == 'x' || n == 'X')) {
                i += 2u;
                while (i < src.size() && is_hexdigit(src[i])) ++i;
            } else {
                while (i < src.size() && is_digit(src[i])) ++i;
                if (i < src.size() && src[i] == '.') {
                    is_float = true;
                    ++i;
                    while (i < src.size() && is_digit(src[i])) ++i;
                }
                if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
                    is_float = true;
                    ++i;
                    if (i < src.size() && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < src.size() && is_digit(src[i])) ++i;
                }
                if (i < src.size() && (src[i] == 'f' || src[i] == 'F')) {
                    is_float = true;
                    ++i;
                } else if (i < src.size() && (src[i] == 'u' || src[i] == 'U')) {
                    ++i;
                }
            }
            const StringRef txt(src.data() + s, i - s);
            if (is_float) {
                toks.push_back(Token{TokKind::FloatLit, txt, 0, parse_f32_simple(txt)});
            } else {
                toks.push_back(Token{TokKind::IntLit, txt, parse_i32_dec(txt), 0.0f});
            }
            continue;
        }

        // Two-character operators
        TokKind two = TokKind::Eof;
        if (c == '+' && n == '=') two = TokKind::PlusEq;
        else if (c == '-' && n == '=') two = TokKind::MinusEq;
        else if (c == '*' && n == '=') two = TokKind::StarEq;
        else if (c == '/' && n == '=') two = TokKind::SlashEq;
        else if (c == '+' && n == '+') two = TokKind::PlusPlus;
        else if (c == '-' && n == '-') two = TokKind::MinusMinus;
        else if (c == '=' && n == '=') two = TokKind::Eq;
        else if (c == '!' && n == '=') two = TokKind::Ne;
        else if (c == '<' && n == '=') two = TokKind::Le;
        else if (c == '>' && n == '=') two = TokKind::Ge;
        else if (c == '&' && n == '&') two = TokKind::AndAnd;
        else if (c == '|' && n == '|') two = TokKind::OrOr;
        else if (c == '<' && n == '<') two = TokKind::Shl;
        else if (c == '>' && n == '>') two = TokKind::Shr;
        if (two != TokKind::Eof) {
            toks.push_back(Token{two, StringRef(src.data() + i, 2u), 0, 0.0f});
            i += 2u;
            continue;
        }

        TokKind one = TokKind::Eof;
        switch (c) {
            case '(': one = TokKind::LParen; break;
            case ')': one = TokKind::RParen; break;
            case '{': one = TokKind::LBrace; break;
            case '}': one = TokKind::RBrace; break;
            case '[': one = TokKind::LBracket; break;
            case ']': one = TokKind::RBracket; break;
            case ',': one = TokKind::Comma; break;
            case ';': one = TokKind::Semi; break;
            case '.': one = TokKind::Dot; break;
            case ':': one = TokKind::Colon; break;
            case '?': one = TokKind::Question; break;
            case '+': one = TokKind::Plus; break;
            case '-': one = TokKind::Minus; break;
            case '*': one = TokKind::Star; break;
            case '/': one = TokKind::Slash; break;
            case '%': one = TokKind::Percent; break;
            case '=': one = TokKind::Assign; break;
            case '<': one = TokKind::Lt; break;
            case '>': one = TokKind::Gt; break;
            case '!': one = TokKind::Not; break;
            case '&': one = TokKind::BitAnd; break;
            case '|': one = TokKind::BitOr; break;
            case '^': one = TokKind::BitXor; break;
            default: break;
        }
        if (one != TokKind::Eof) {
            toks.push_back(Token{one, StringRef(src.data() + i, 1u), 0, 0.0f});
        }
        ++i;
    }
    toks.push_back(Token{TokKind::Eof, {}, 0, 0.0f});
    return toks;
}

// ============================================================================
// Phase 3: Flat Pool AST
// ============================================================================

enum class GlslBase : u8 {
    Void = 0,
    Float,
    Int,
    Bool,
    Sampler2D,
};

struct GlslType {
    GlslBase base = GlslBase::Void;
    u8 comps = 0u;
    u32 array_size = 0u; // 0 = not an array

    [[nodiscard]] bool is_vec() const noexcept { return comps >= 1u && comps <= 4u && array_size == 0u; }
    [[nodiscard]] bool is_int_or_bool() const noexcept { return base == GlslBase::Int || base == GlslBase::Bool; }
    bool operator==(const GlslType& o) const noexcept {
        return base == o.base && comps == o.comps && array_size == o.array_size;
    }
};

constexpr u32 kInvalidNode = 0xFFFFFFFFu;

enum class ExprKind : u8 {
    FloatLit = 0,
    IntLit,
    BoolLit,
    Ident,
    Member,
    Index,
    Unary,
    Binary,
    Ternary,
    Call,
};

struct ExprNode {
    ExprKind kind = ExprKind::FloatLit;
    TokKind op = TokKind::Eof;
    bool is_postfix = false;
    f32 fval = 0.0f;
    i32 ival = 0;
    StringRef name{};
    u32 a = kInvalidNode;
    u32 b = kInvalidNode;
    u32 c = kInvalidNode;
    u32 arg_start = 0u;
    u32 arg_count = 0u;
};

enum class StmtKind : u8 {
    Block = 0,
    VarDecl,
    Expr,
    If,
    For,
    Return,
    Break,
    Discard,
    Empty,
};

struct StmtNode {
    StmtKind kind = StmtKind::Empty;
    GlslType type{};
    StringRef name{};
    u32 expr0 = kInvalidNode; // init / cond / ret / expr
    u32 expr1 = kInvalidNode; // for step
    u32 stmt0 = kInvalidNode; // then / body / init stmt
    u32 stmt1 = kInvalidNode; // else / loop body
    u32 child_start = 0u;
    u32 child_count = 0u;
};

struct FuncParam {
    GlslType type{};
    StringRef name{};
};

struct FuncDef {
    GlslType ret_type{};
    StringRef name{};
    u32 param_start = 0u;
    u32 param_count = 0u;
    u32 body_stmt = kInvalidNode;
};

enum class GlobalStorage : u8 {
    In = 0,
    Out,
    Uniform,
    Const,
};

struct GlobalDecl {
    GlobalStorage storage = GlobalStorage::Uniform;
    GlslType type{};
    StringRef name{};
    bool has_location = false;
    u32 location = 0u;
    u32 out_index = 0u;
    bool is_flat = false;
    u32 init_expr = kInvalidNode;
};

struct ProgramAst {
    Array<ExprNode> exprs{};
    Array<u32> expr_args{};
    Array<StmtNode> stmts{};
    Array<u32> stmt_children{};
    Array<FuncParam> params{};
    Array<FuncDef> funcs{};
    Array<GlobalDecl> globals{};
};

class Parser {
public:
    explicit Parser(const Array<Token>& toks) noexcept : m_toks(toks) {}

    [[nodiscard]] bool ok() const noexcept { return m_err.is_ok(); }
    [[nodiscard]] Error error() const noexcept { return m_err; }
    ProgramAst& ast() noexcept { return m_ast; }

    void parse_program() noexcept {
        while (peek().kind != TokKind::Eof && ok()) {
            if (peek().kind == TokKind::Semi) { advance(); continue; }
            if (peek().kind == TokKind::Ident && peek().text == "precision") {
                while (peek().kind != TokKind::Semi && peek().kind != TokKind::Eof) advance();
                if (peek().kind == TokKind::Semi) advance();
                continue;
            }
            parse_top_level();
        }
    }

private:
    const Array<Token>& m_toks;
    usize m_pos = 0u;
    ProgramAst m_ast{};
    Error m_err = Error::ok();

    void fail(ErrorCode code = ErrorCode::InvalidData) noexcept {
        if (m_err.is_ok()) m_err = Error{code, as<i32>(m_pos)};
    }

    [[nodiscard]] const Token& peek(usize ahead = 0u) const noexcept {
        const usize idx = m_pos + ahead;
        return (idx < m_toks.size()) ? m_toks[idx] : m_toks.back();
    }

    const Token& advance() noexcept {
        const Token& t = peek();
        if (m_pos + 1u < m_toks.size()) ++m_pos;
        return t;
    }

    bool match(TokKind k) noexcept {
        if (peek().kind == k) { advance(); return true; }
        return false;
    }

    bool expect(TokKind k) noexcept {
        if (match(k)) return true;
        fail(ErrorCode::InvalidData);
        return false;
    }

    [[nodiscard]] bool is_precision_qual(StringRef s) const noexcept {
        return s == "lowp" || s == "mediump" || s == "highp";
    }

    [[nodiscard]] bool parse_type(GlslType& out) noexcept {
        while (peek().kind == TokKind::Ident && is_precision_qual(peek().text)) advance();
        if (peek().kind != TokKind::Ident) return false;
        const StringRef s = peek().text;
        GlslType t{};
        if (s == "void") { t.base = GlslBase::Void; t.comps = 0u; }
        else if (s == "float") { t.base = GlslBase::Float; t.comps = 1u; }
        else if (s == "vec2") { t.base = GlslBase::Float; t.comps = 2u; }
        else if (s == "vec3") { t.base = GlslBase::Float; t.comps = 3u; }
        else if (s == "vec4") { t.base = GlslBase::Float; t.comps = 4u; }
        else if (s == "int" || s == "uint") { t.base = GlslBase::Int; t.comps = 1u; }
        else if (s == "ivec2" || s == "uvec2") { t.base = GlslBase::Int; t.comps = 2u; }
        else if (s == "ivec3" || s == "uvec3") { t.base = GlslBase::Int; t.comps = 3u; }
        else if (s == "ivec4" || s == "uvec4") { t.base = GlslBase::Int; t.comps = 4u; }
        else if (s == "bool") { t.base = GlslBase::Bool; t.comps = 1u; }
        else if (s == "bvec2") { t.base = GlslBase::Bool; t.comps = 2u; }
        else if (s == "bvec3") { t.base = GlslBase::Bool; t.comps = 3u; }
        else if (s == "bvec4") { t.base = GlslBase::Bool; t.comps = 4u; }
        else if (s == "sampler2D") { t.base = GlslBase::Sampler2D; t.comps = 1u; }
        else return false;
        advance();
        out = t;
        return true;
    }

    [[nodiscard]] bool lookahead_is_type() const noexcept {
        usize k = 0u;
        while (peek(k).kind == TokKind::Ident && is_precision_qual(peek(k).text)) ++k;
        if (peek(k).kind != TokKind::Ident) return false;
        const StringRef s = peek(k).text;
        return s == "void" || s == "float" || s == "vec2" || s == "vec3" || s == "vec4" ||
               s == "int" || s == "uint" || s == "ivec2" || s == "ivec3" || s == "ivec4" ||
               s == "uvec2" || s == "uvec3" || s == "uvec4" ||
               s == "bool" || s == "bvec2" || s == "bvec3" || s == "bvec4" || s == "sampler2D";
    }

    void parse_top_level() noexcept {
        bool has_loc = false;
        u32 loc = 0u;
        u32 out_index = 0u;
        bool is_flat = false;
        bool is_storage = false;
        GlobalStorage storage = GlobalStorage::Uniform;

        for (;;) {
            if (peek().kind != TokKind::Ident) break;
            const StringRef kw = peek().text;
            if (kw == "layout") {
                advance();
                if (!expect(TokKind::LParen)) return;
                while (peek().kind != TokKind::RParen && peek().kind != TokKind::Eof) {
                    if (peek().kind == TokKind::Ident) {
                        const StringRef lk = advance().text;
                        if (match(TokKind::Assign)) {
                            const Token& v = advance();
                            if (lk == "location") { has_loc = true; loc = as<u32>(v.int_val); }
                            else if (lk == "index") { out_index = as<u32>(v.int_val); }
                        }
                    } else {
                        advance();
                    }
                    match(TokKind::Comma);
                }
                if (!expect(TokKind::RParen)) return;
            } else if (kw == "flat") {
                is_flat = true;
                advance();
            } else if (kw == "smooth" || kw == "centroid" || kw == "invariant") {
                advance();
            } else if (kw == "in" || kw == "attribute") {
                is_storage = true;
                storage = GlobalStorage::In;
                advance();
            } else if (kw == "out" || kw == "varying") {
                is_storage = true;
                storage = GlobalStorage::Out;
                advance();
            } else if (kw == "uniform") {
                is_storage = true;
                storage = GlobalStorage::Uniform;
                advance();
            } else if (kw == "const") {
                is_storage = true;
                storage = GlobalStorage::Const;
                advance();
            } else if (is_precision_qual(kw)) {
                advance();
            } else {
                break;
            }
        }

        GlslType type{};
        if (!parse_type(type)) { fail(ErrorCode::InvalidData); return; }
        if (peek().kind != TokKind::Ident) { fail(ErrorCode::InvalidData); return; }
        const StringRef name = advance().text;

        if (!is_storage && peek().kind == TokKind::LParen) {
            // Function definition
            advance();
            Array<FuncParam> local_params;
            if (peek().kind != TokKind::RParen) {
                for (;;) {
                    while (peek().kind == TokKind::Ident && (peek().text == "in" || peek().text == "const")) advance();
                    GlslType pt{};
                    if (!parse_type(pt)) { fail(ErrorCode::InvalidData); return; }
                    if (pt.base == GlslBase::Void && local_params.empty() && peek().kind == TokKind::RParen) {
                        break;
                    }
                    StringRef pn{};
                    if (peek().kind == TokKind::Ident) pn = advance().text;
                    local_params.push_back(FuncParam{pt, pn});
                    if (!match(TokKind::Comma)) break;
                }
            }
            if (!expect(TokKind::RParen)) return;
            const u32 ps = as<u32>(m_ast.params.size());
            for (const auto& p : local_params) m_ast.params.push_back(p);
            const u32 body = parse_block();
            FuncDef fn{};
            fn.ret_type = type;
            fn.name = name;
            fn.param_start = ps;
            fn.param_count = as<u32>(local_params.size());
            fn.body_stmt = body;
            m_ast.funcs.push_back(fn);
            return;
        }

        // Global declaration (supports array `[N]` and optional `= init`)
        GlobalDecl gd{};
        gd.storage = storage;
        gd.type = type;
        gd.name = name;
        gd.has_location = has_loc;
        gd.location = loc;
        gd.out_index = out_index;
        gd.is_flat = is_flat;
        if (match(TokKind::LBracket)) {
            const Token& sz = advance();
            gd.type.array_size = as<u32>(sz.int_val > 0 ? sz.int_val : 1);
            if (!expect(TokKind::RBracket)) return;
        }
        if (match(TokKind::Assign)) {
            gd.init_expr = parse_expr();
        }
        if (!expect(TokKind::Semi)) return;
        m_ast.globals.push_back(gd);
    }

    u32 push_stmt(const StmtNode& st) noexcept {
        const u32 id = as<u32>(m_ast.stmts.size());
        m_ast.stmts.push_back(st);
        return id;
    }

    u32 push_expr(const ExprNode& ex) noexcept {
        const u32 id = as<u32>(m_ast.exprs.size());
        m_ast.exprs.push_back(ex);
        return id;
    }

    u32 parse_block() noexcept {
        if (!expect(TokKind::LBrace)) return kInvalidNode;
        Array<u32> kids;
        while (peek().kind != TokKind::RBrace && peek().kind != TokKind::Eof && ok()) {
            const u32 s = parse_stmt();
            if (s != kInvalidNode) kids.push_back(s);
        }
        keel::discard(expect(TokKind::RBrace));
        const u32 cs = as<u32>(m_ast.stmt_children.size());
        for (u32 k : kids) m_ast.stmt_children.push_back(k);
        StmtNode blk{};
        blk.kind = StmtKind::Block;
        blk.child_start = cs;
        blk.child_count = as<u32>(kids.size());
        return push_stmt(blk);
    }

    u32 parse_stmt() noexcept {
        if (peek().kind == TokKind::LBrace) return parse_block();
        if (match(TokKind::Semi)) return push_stmt(StmtNode{StmtKind::Empty});

        if (peek().kind == TokKind::Ident) {
            const StringRef kw = peek().text;
            if (kw == "if") {
                advance();
                if (!expect(TokKind::LParen)) return kInvalidNode;
                const u32 cond = parse_expr();
                if (!expect(TokKind::RParen)) return kInvalidNode;
                const u32 then_s = parse_stmt();
                u32 else_s = kInvalidNode;
                if (peek().kind == TokKind::Ident && peek().text == "else") {
                    advance();
                    else_s = parse_stmt();
                }
                StmtNode st{};
                st.kind = StmtKind::If;
                st.expr0 = cond;
                st.stmt0 = then_s;
                st.stmt1 = else_s;
                return push_stmt(st);
            }
            if (kw == "for") {
                advance();
                if (!expect(TokKind::LParen)) return kInvalidNode;
                const u32 init_s = parse_stmt(); // consumes ';'
                u32 cond_e = kInvalidNode;
                if (peek().kind != TokKind::Semi) cond_e = parse_expr();
                if (!expect(TokKind::Semi)) return kInvalidNode;
                u32 step_e = kInvalidNode;
                if (peek().kind != TokKind::RParen) step_e = parse_expr();
                if (!expect(TokKind::RParen)) return kInvalidNode;
                const u32 body_s = parse_stmt();
                StmtNode st{};
                st.kind = StmtKind::For;
                st.expr0 = cond_e;
                st.expr1 = step_e;
                st.stmt0 = init_s;
                st.stmt1 = body_s;
                return push_stmt(st);
            }
            if (kw == "return") {
                advance();
                u32 e = kInvalidNode;
                if (peek().kind != TokKind::Semi) e = parse_expr();
                keel::discard(expect(TokKind::Semi));
                StmtNode st{};
                st.kind = StmtKind::Return;
                st.expr0 = e;
                return push_stmt(st);
            }
            if (kw == "break") {
                advance();
                keel::discard(expect(TokKind::Semi));
                return push_stmt(StmtNode{StmtKind::Break});
            }
            if (kw == "discard") {
                advance();
                keel::discard(expect(TokKind::Semi));
                return push_stmt(StmtNode{StmtKind::Discard});
            }
            if (kw == "const") {
                advance();
                GlslType t{};
                if (!parse_type(t)) { fail(ErrorCode::InvalidData); return kInvalidNode; }
                return parse_var_decl_rest(t);
            }
            if (lookahead_is_type()) {
                GlslType t{};
                keel::discard(parse_type(t));
                return parse_var_decl_rest(t);
            }
        }

        const u32 e = parse_expr();
        keel::discard(expect(TokKind::Semi));
        StmtNode st{};
        st.kind = StmtKind::Expr;
        st.expr0 = e;
        return push_stmt(st);
    }

    u32 parse_var_decl_rest(GlslType t) noexcept {
        Array<u32> decls;
        for (;;) {
            if (peek().kind != TokKind::Ident) { fail(ErrorCode::InvalidData); return kInvalidNode; }
            const StringRef nm = advance().text;
            u32 init = kInvalidNode;
            if (match(TokKind::Assign)) {
                init = parse_assign();
            }
            StmtNode d{};
            d.kind = StmtKind::VarDecl;
            d.type = t;
            d.name = nm;
            d.expr0 = init;
            decls.push_back(push_stmt(d));
            if (!match(TokKind::Comma)) break;
        }
        keel::discard(expect(TokKind::Semi));
        if (decls.size() == 1u) return decls[0];
        const u32 cs = as<u32>(m_ast.stmt_children.size());
        for (u32 d : decls) m_ast.stmt_children.push_back(d);
        StmtNode blk{};
        blk.kind = StmtKind::Block;
        blk.child_start = cs;
        blk.child_count = as<u32>(decls.size());
        return push_stmt(blk);
    }

    u32 parse_expr() noexcept { return parse_assign(); }

    u32 parse_assign() noexcept {
        u32 lhs = parse_ternary();
        const TokKind k = peek().kind;
        if (k == TokKind::Assign || k == TokKind::PlusEq || k == TokKind::MinusEq ||
            k == TokKind::StarEq || k == TokKind::SlashEq) {
            advance();
            const u32 rhs = parse_assign();
            ExprNode ex{};
            ex.kind = ExprKind::Binary;
            ex.op = k;
            ex.a = lhs;
            ex.b = rhs;
            return push_expr(ex);
        }
        return lhs;
    }

    u32 parse_ternary() noexcept {
        u32 cond = parse_or();
        if (match(TokKind::Question)) {
            const u32 th = parse_expr();
            if (!expect(TokKind::Colon)) return kInvalidNode;
            const u32 el = parse_ternary();
            ExprNode ex{};
            ex.kind = ExprKind::Ternary;
            ex.a = cond;
            ex.b = th;
            ex.c = el;
            return push_expr(ex);
        }
        return cond;
    }

    u32 parse_or() noexcept {
        u32 l = parse_and();
        while (match(TokKind::OrOr)) {
            const u32 r = parse_and();
            l = push_expr(ExprNode{ExprKind::Binary, TokKind::OrOr, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_and() noexcept {
        u32 l = parse_bitor();
        while (match(TokKind::AndAnd)) {
            const u32 r = parse_bitor();
            l = push_expr(ExprNode{ExprKind::Binary, TokKind::AndAnd, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_bitor() noexcept {
        u32 l = parse_bitxor();
        while (match(TokKind::BitOr)) {
            const u32 r = parse_bitxor();
            l = push_expr(ExprNode{ExprKind::Binary, TokKind::BitOr, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_bitxor() noexcept {
        u32 l = parse_bitand();
        while (match(TokKind::BitXor)) {
            const u32 r = parse_bitand();
            l = push_expr(ExprNode{ExprKind::Binary, TokKind::BitXor, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_bitand() noexcept {
        u32 l = parse_eq();
        while (match(TokKind::BitAnd)) {
            const u32 r = parse_eq();
            l = push_expr(ExprNode{ExprKind::Binary, TokKind::BitAnd, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_eq() noexcept {
        u32 l = parse_rel();
        while (peek().kind == TokKind::Eq || peek().kind == TokKind::Ne) {
            const TokKind op = advance().kind;
            const u32 r = parse_rel();
            l = push_expr(ExprNode{ExprKind::Binary, op, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_rel() noexcept {
        u32 l = parse_shift();
        while (peek().kind == TokKind::Lt || peek().kind == TokKind::Le ||
               peek().kind == TokKind::Gt || peek().kind == TokKind::Ge) {
            const TokKind op = advance().kind;
            const u32 r = parse_shift();
            l = push_expr(ExprNode{ExprKind::Binary, op, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_shift() noexcept {
        u32 l = parse_add();
        while (peek().kind == TokKind::Shl || peek().kind == TokKind::Shr) {
            const TokKind op = advance().kind;
            const u32 r = parse_add();
            l = push_expr(ExprNode{ExprKind::Binary, op, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_add() noexcept {
        u32 l = parse_mul();
        while (peek().kind == TokKind::Plus || peek().kind == TokKind::Minus) {
            const TokKind op = advance().kind;
            const u32 r = parse_mul();
            l = push_expr(ExprNode{ExprKind::Binary, op, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_mul() noexcept {
        u32 l = parse_unary();
        while (peek().kind == TokKind::Star || peek().kind == TokKind::Slash || peek().kind == TokKind::Percent) {
            const TokKind op = advance().kind;
            const u32 r = parse_unary();
            l = push_expr(ExprNode{ExprKind::Binary, op, false, 0.0f, 0, {}, l, r, kInvalidNode, 0u, 0u});
        }
        return l;
    }

    u32 parse_unary() noexcept {
        if (peek().kind == TokKind::Minus || peek().kind == TokKind::Plus ||
            peek().kind == TokKind::Not || peek().kind == TokKind::PlusPlus || peek().kind == TokKind::MinusMinus) {
            const TokKind op = advance().kind;
            const u32 a = parse_unary();
            if (op == TokKind::Plus) return a;
            return push_expr(ExprNode{ExprKind::Unary, op, false, 0.0f, 0, {}, a, kInvalidNode, kInvalidNode, 0u, 0u});
        }
        return parse_postfix();
    }

    u32 parse_postfix() noexcept {
        u32 e = parse_primary();
        for (;;) {
            if (match(TokKind::Dot)) {
                if (peek().kind != TokKind::Ident) { fail(ErrorCode::InvalidData); return kInvalidNode; }
                const StringRef mem = advance().text;
                e = push_expr(ExprNode{ExprKind::Member, TokKind::Dot, false, 0.0f, 0, mem, e, kInvalidNode, kInvalidNode, 0u, 0u});
            } else if (match(TokKind::LBracket)) {
                const u32 idx = parse_expr();
                if (!expect(TokKind::RBracket)) return kInvalidNode;
                e = push_expr(ExprNode{ExprKind::Index, TokKind::LBracket, false, 0.0f, 0, {}, e, idx, kInvalidNode, 0u, 0u});
            } else if (peek().kind == TokKind::PlusPlus || peek().kind == TokKind::MinusMinus) {
                const TokKind op = advance().kind;
                e = push_expr(ExprNode{ExprKind::Unary, op, true, 0.0f, 0, {}, e, kInvalidNode, kInvalidNode, 0u, 0u});
            } else {
                break;
            }
        }
        return e;
    }

    u32 parse_primary() noexcept {
        const Token& t = peek();
        if (t.kind == TokKind::FloatLit) {
            advance();
            return push_expr(ExprNode{ExprKind::FloatLit, TokKind::FloatLit, false, t.float_val, 0, {}, kInvalidNode, kInvalidNode, kInvalidNode, 0u, 0u});
        }
        if (t.kind == TokKind::IntLit) {
            advance();
            return push_expr(ExprNode{ExprKind::IntLit, TokKind::IntLit, false, 0.0f, t.int_val, {}, kInvalidNode, kInvalidNode, kInvalidNode, 0u, 0u});
        }
        if (t.kind == TokKind::LParen) {
            advance();
            const u32 e = parse_expr();
            keel::discard(expect(TokKind::RParen));
            return e;
        }
        if (t.kind == TokKind::Ident) {
            const StringRef nm = advance().text;
            if (nm == "true" || nm == "false") {
                return push_expr(ExprNode{ExprKind::BoolLit, TokKind::Ident, false, 0.0f, (nm == "true") ? 1 : 0, nm, kInvalidNode, kInvalidNode, kInvalidNode, 0u, 0u});
            }
            if (match(TokKind::LParen)) {
                Array<u32> args;
                if (peek().kind != TokKind::RParen) {
                    for (;;) {
                        args.push_back(parse_assign());
                        if (!match(TokKind::Comma)) break;
                    }
                }
                keel::discard(expect(TokKind::RParen));
                const u32 as_idx = as<u32>(m_ast.expr_args.size());
                for (u32 a : args) m_ast.expr_args.push_back(a);
                return push_expr(ExprNode{ExprKind::Call, TokKind::LParen, false, 0.0f, 0, nm, kInvalidNode, kInvalidNode, kInvalidNode, as_idx, as<u32>(args.size())});
            }
            return push_expr(ExprNode{ExprKind::Ident, TokKind::Ident, false, 0.0f, 0, nm, kInvalidNode, kInvalidNode, kInvalidNode, 0u, 0u});
        }
        fail(ErrorCode::InvalidData);
        return kInvalidNode;
    }
};

// ============================================================================
// Phase 4: TGSI Emitter
// ============================================================================

enum class RegFile : u8 {
    Temp = 0,
    Const,
    In,
    Out,
    Sv,
    Imm,
    Samp,
};

struct Val {
    GlslBase base = GlslBase::Float;
    u8 comps = 1u;
    RegFile file = RegFile::Temp;
    u32 reg = 0u;
    u8 swiz[4]{0u, 1u, 2u, 3u};
    bool is_const_int = false;
    i32 const_i = 0;
    bool is_const_float = false;
    f32 const_f = 0.0f;
    u32 array_base_slot = 0u;
    u32 array_size = 0u;
    StringRef array_name{};

    [[nodiscard]] bool is_int_like() const noexcept {
        return base == GlslBase::Int || base == GlslBase::Bool;
    }
};

struct ImmEntry {
    bool is_int = false;
    f32 fv[4]{};
    i32 iv[4]{};
    u8 count = 0u;
};

struct LocalVar {
    StringRef name{};
    Val val{};
    u32 scope_depth = 0u;
};

struct FnFrame {
    bool is_main = false;
    GlslBase ret_base = GlslBase::Void;
    u8 ret_comps = 0u;
    Val ret_val{};
    bool has_early_ret = false;
    u32 alive_reg = 0u;
    u32 open_alive_uifs = 0u;
    bool inside_loop = false;
    u32 loop_active_reg = 0u;
    bool loop_saw_break = false;
    u32 open_loop_uifs = 0u;
};

class TgsiEmitter {
public:
    TgsiEmitter(VirglShaderStage stage, const ProgramAst& ast) noexcept
        : m_stage(stage), m_ast(ast) {
        m_out.stage = stage;
    }

    [[nodiscard]] Result<VirglTranslatedShader> compile() noexcept {
        // 1. Allocate declarations (attribs, varyings, uniforms, outputs)
        collect_globals();
        if (m_err.is_err()) return m_err;

        // 2. Find main() and scan for system values & discard
        const FuncDef* main_fn = find_func("main");
        if (!main_fn) return Error{ErrorCode::NotFound, 0};

        // 3. Emit body into m_body; declarations + temps + imms are prepended after compilation
        FnFrame mf{};
        mf.is_main = true;
        mf.has_early_ret = stmt_has_return(main_fn->body_stmt);
        if (mf.has_early_ret) {
            mf.alive_reg = alloc_temp();
            emit_mov_imm_i(mf.alive_reg, 0x1u, -1); // 0xFFFFFFFF = alive
        }
        m_frames.push_back(mf);
        emit_stmt(main_fn->body_stmt);
        auto& top = m_frames.back();
        for (u32 k = 0u; k < top.open_alive_uifs; ++k) {
            append_str(m_body, "ENDIF\n");
        }
        m_frames.pop_back();
        if (m_err.is_err()) return m_err;

        append_str(m_body, "END\n");

        // 4. Assemble final TGSI text
        String full;
        full.reserve(m_body.size() + 1024u);
        append_str(full, (m_stage == VirglShaderStage::Vertex) ? "VERT\n" : "FRAG\n");
        if (m_stage == VirglShaderStage::Fragment) {
            append_str(full, "PROPERTY FS_COORD_ORIGIN UPPER_LEFT\n");
            append_str(full, "PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n");
        }

        // Inputs
        if (m_stage == VirglShaderStage::Vertex) {
            for (const auto& a : m_out.attribs) {
                append_str(full, "DCL IN[");
                append_u32(full, a.in_index);
                append_str(full, "]\n");
            }
        } else {
            for (const auto& v : m_out.varyings) {
                append_str(full, "DCL IN[");
                append_u32(full, v.reg_index);
                append_str(full, "], GENERIC[");
                append_u32(full, v.generic_slot);
                append_str(full, v.is_flat ? "], CONSTANT\n" : "], PERSPECTIVE\n");
            }
        }

        // Outputs
        if (m_stage == VirglShaderStage::Vertex) {
            append_str(full, "DCL OUT[0], POSITION\n");
            for (const auto& v : m_out.varyings) {
                append_str(full, "DCL OUT[");
                append_u32(full, v.reg_index);
                append_str(full, "], GENERIC[");
                append_u32(full, v.generic_slot);
                append_str(full, "]\n");
            }
        } else {
            for (u32 c = 0u; c < m_out.out_color_count; ++c) {
                append_str(full, "DCL OUT[");
                append_u32(full, c);
                append_str(full, c == 0u ? "], COLOR\n" : "], COLOR[1]\n");
            }
        }

        // System values
        if (m_stage == VirglShaderStage::Vertex) {
            if (m_out.uses_vertex_id) {
                append_str(full, "DCL SV[");
                append_u32(full, m_sv_vertex_id);
                append_str(full, "], VERTEXID\n");
            }
            if (m_out.uses_instance_id) {
                append_str(full, "DCL SV[");
                append_u32(full, m_sv_instance_id);
                append_str(full, "], INSTANCEID\n");
            }
        }

        // Constant buffer
        if (m_out.const_vec4_count > 0u) {
            append_str(full, "DCL CONST[0][0..");
            append_u32(full, m_out.const_vec4_count - 1u);
            append_str(full, "]\n");
        }

        // Samplers & views
        for (u32 s = 0u; s < m_out.sampler_count; ++s) {
            append_str(full, "DCL SAMP[");
            append_u32(full, s);
            append_str(full, "]\nDCL SVIEW[");
            append_u32(full, s);
            append_str(full, "], 2D, FLOAT\n");
        }

        // Temporaries
        if (m_next_temp > 0u) {
            append_str(full, "DCL TEMP[0..");
            append_u32(full, m_next_temp - 1u);
            append_str(full, "]\n");
        }
        if (m_uses_addr) {
            append_str(full, "DCL ADDR[0]\n");
        }

        // Immediates
        for (usize k = 0u; k < m_imms.size(); ++k) {
            const ImmEntry& im = m_imms[k];
            append_str(full, "IMM[");
            append_u32(full, as<u32>(k));
            append_str(full, im.is_int ? "] INT32 {" : "] FLT32 {");
            for (u8 c = 0u; c < 4u; ++c) {
                if (c > 0u) append_str(full, ", ");
                if (im.is_int) append_i32(full, (c < im.count) ? im.iv[c] : 0);
                else append_f32(full, (c < im.count) ? im.fv[c] : 0.0f);
            }
            append_str(full, "}\n");
        }

        append_str(full, m_body.as_ref());
        m_out.tgsi = keel::move(full);
        return keel::move(m_out);
    }

private:
    VirglShaderStage m_stage;
    const ProgramAst& m_ast;
    VirglTranslatedShader m_out{};
    String m_body{};
    Array<ImmEntry> m_imms{};
    Array<LocalVar> m_locals{};
    Array<FnFrame> m_frames{};
    u32 m_scope_depth = 0u;
    u32 m_next_temp = 0u;
    u32 m_next_sv = 0u;
    u32 m_sv_vertex_id = 0u;
    u32 m_sv_instance_id = 0u;
    bool m_uses_addr = false;
    bool m_has_neg1_imm = false;
    u32 m_neg1_imm_reg = 0u;
    u8 m_neg1_imm_ch = 0u;
    StringRef m_frag_out_names[2]{};
    u32 m_frag_out_count = 0u;
    u32 m_inline_depth = 0u;
    Error m_err = Error::ok();

    void fail(ErrorCode code = ErrorCode::NotSupported) noexcept {
        if (m_err.is_ok()) m_err = Error{code, 0};
    }

    u32 alloc_temp() noexcept { return m_next_temp++; }

    void ensure_sv_vertex_id() noexcept {
        if (!m_out.uses_vertex_id) {
            m_out.uses_vertex_id = true;
            m_sv_vertex_id = m_next_sv++;
        }
    }

    void ensure_sv_instance_id() noexcept {
        if (!m_out.uses_instance_id) {
            m_out.uses_instance_id = true;
            m_sv_instance_id = m_next_sv++;
        }
    }

    void collect_globals() noexcept {
        u32 next_vs_in = 0u;
        u32 next_vs_out = 1u; // OUT[0] = POSITION
        u32 next_fs_in = 0u;
        u32 next_gen = 0u;
        u32 next_const = 0u;
        u32 next_samp = 0u;
        u32 max_out_col = 0u;

        for (const auto& g : m_ast.globals) {
            if (g.storage == GlobalStorage::In) {
                if (m_stage == VirglShaderStage::Vertex) {
                    VirglAttribDecl ad{};
                    ad.name = String::from(g.name);
                    ad.location = g.has_location ? g.location : next_vs_in;
                    ad.in_index = next_vs_in++;
                    ad.components = g.type.comps;
                    m_out.attribs.push_back(keel::move(ad));
                } else {
                    VirglVaryingDecl vd{};
                    vd.name = String::from(g.name);
                    vd.reg_index = next_fs_in++;
                    vd.generic_slot = next_gen++;
                    vd.components = g.type.comps;
                    vd.is_flat = g.is_flat || g.type.is_int_or_bool();
                    vd.is_int = g.type.is_int_or_bool();
                    m_out.varyings.push_back(keel::move(vd));
                }
            } else if (g.storage == GlobalStorage::Out) {
                if (m_stage == VirglShaderStage::Vertex) {
                    VirglVaryingDecl vd{};
                    vd.name = String::from(g.name);
                    vd.reg_index = next_vs_out++;
                    vd.generic_slot = next_gen++;
                    vd.components = g.type.comps;
                    vd.is_flat = g.is_flat || g.type.is_int_or_bool();
                    vd.is_int = g.type.is_int_or_bool();
                    m_out.varyings.push_back(keel::move(vd));
                } else {
                    const u32 oi = (g.out_index < 2u) ? g.out_index : 0u;
                    m_frag_out_names[oi] = g.name;
                    if (oi + 1u > max_out_col) max_out_col = oi + 1u;
                    if (oi + 1u > m_frag_out_count) m_frag_out_count = oi + 1u;
                }
            } else if (g.storage == GlobalStorage::Uniform) {
                VirglUniformDecl ud{};
                ud.name = String::from(g.name);
                ud.array_size = (g.type.array_size > 0u) ? g.type.array_size : 1u;
                ud.components = g.type.comps;
                if (g.type.base == GlslBase::Sampler2D) {
                    ud.type = VirglScalarType::Sampler2D;
                    ud.slot = next_samp++;
                } else if (g.type.is_int_or_bool()) {
                    ud.type = VirglScalarType::Int;
                    ud.slot = next_const;
                    next_const += ud.array_size;
                } else {
                    ud.type = VirglScalarType::Float;
                    ud.slot = next_const;
                    next_const += ud.array_size;
                }
                m_out.uniforms.push_back(keel::move(ud));
            }
        }
        m_out.const_vec4_count = next_const;
        m_out.sampler_count = next_samp;
        m_out.out_color_count = (max_out_col > 0u) ? max_out_col : 1u;
    }

    [[nodiscard]] const FuncDef* find_func(StringRef name) const noexcept {
        for (usize i = 0u; i < m_ast.funcs.size(); ++i) {
            if (m_ast.funcs[i].name == name) return &m_ast.funcs[i];
        }
        return nullptr;
    }

    [[nodiscard]] Val make_imm_f(f32 v) noexcept {
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (m_imms[k].is_int) continue;
            for (u8 c = 0u; c < m_imms[k].count; ++c) {
                if (m_imms[k].fv[c] == v) {
                    Val r{};
                    r.base = GlslBase::Float;
                    r.comps = 1u;
                    r.file = RegFile::Imm;
                    r.reg = as<u32>(k);
                    r.swiz[0] = r.swiz[1] = r.swiz[2] = r.swiz[3] = c;
                    r.is_const_float = true;
                    r.const_f = v;
                    return r;
                }
            }
        }
        if (m_imms.empty() || m_imms.back().is_int || m_imms.back().count >= 4u) {
            ImmEntry e{};
            e.is_int = false;
            m_imms.push_back(e);
        }
        ImmEntry& last = m_imms.back();
        const u8 ch = last.count++;
        last.fv[ch] = v;
        Val r{};
        r.base = GlslBase::Float;
        r.comps = 1u;
        r.file = RegFile::Imm;
        r.reg = as<u32>(m_imms.size() - 1u);
        r.swiz[0] = r.swiz[1] = r.swiz[2] = r.swiz[3] = ch;
        r.is_const_float = true;
        r.const_f = v;
        return r;
    }

    [[nodiscard]] Val make_imm_i(i32 v, GlslBase base = GlslBase::Int) noexcept {
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (!m_imms[k].is_int) continue;
            for (u8 c = 0u; c < m_imms[k].count; ++c) {
                if (m_imms[k].iv[c] == v) {
                    Val r{};
                    r.base = base;
                    r.comps = 1u;
                    r.file = RegFile::Imm;
                    r.reg = as<u32>(k);
                    r.swiz[0] = r.swiz[1] = r.swiz[2] = r.swiz[3] = c;
                    r.is_const_int = true;
                    r.const_i = v;
                    return r;
                }
            }
        }
        ImmEntry* slot = nullptr;
        u32 slot_idx = 0u;
        for (usize k = 0u; k < m_imms.size(); ++k) {
            if (m_imms[k].is_int && m_imms[k].count < 4u) {
                slot = &m_imms[k];
                slot_idx = as<u32>(k);
                break;
            }
        }
        if (!slot) {
            ImmEntry e{};
            e.is_int = true;
            m_imms.push_back(e);
            slot = &m_imms.back();
            slot_idx = as<u32>(m_imms.size() - 1u);
        }
        const u8 ch = slot->count++;
        slot->iv[ch] = v;
        Val r{};
        r.base = base;
        r.comps = 1u;
        r.file = RegFile::Imm;
        r.reg = slot_idx;
        r.swiz[0] = r.swiz[1] = r.swiz[2] = r.swiz[3] = ch;
        r.is_const_int = true;
        r.const_i = v;
        return r;
    }

    void format_reg(String& s, RegFile f, u32 reg) const noexcept {
        switch (f) {
            case RegFile::Temp: append_str(s, "TEMP["); break;
            case RegFile::Const: append_str(s, "CONST[0]["); break;
            case RegFile::In: append_str(s, "IN["); break;
            case RegFile::Out: append_str(s, "OUT["); break;
            case RegFile::Sv: append_str(s, "SV["); break;
            case RegFile::Imm: append_str(s, "IMM["); break;
            case RegFile::Samp: append_str(s, "SAMP["); break;
        }
        append_u32(s, reg);
        append_char(s, ']');
    }

    void format_mask(String& s, u8 mask) const noexcept {
        append_char(s, '.');
        for (u8 c = 0u; c < 4u; ++c) {
            if ((mask & (1u << c)) != 0u) append_char(s, swiz_char(c));
        }
    }

    void format_src(String& s, const Val& v, u8 want_comps = 4u, bool neg = false, bool abs_mod = false) const noexcept {
        if (neg) append_char(s, '-');
        if (abs_mod) append_char(s, '|');
        format_reg(s, v.file, v.reg);
        if (v.file != RegFile::Samp) {
            append_char(s, '.');
            const u8 n = (want_comps == 0u) ? 4u : want_comps;
            for (u8 c = 0u; c < n; ++c) {
                const u8 sc = (v.comps == 1u) ? v.swiz[0] : v.swiz[(c < v.comps) ? c : (v.comps - 1u)];
                append_char(s, swiz_char(sc));
            }
        }
        if (abs_mod) append_char(s, '|');
    }

    [[nodiscard]] Val make_temp_val(GlslBase base, u8 comps) noexcept {
        Val v{};
        v.base = base;
        v.comps = (comps >= 1u && comps <= 4u) ? comps : 1u;
        v.file = RegFile::Temp;
        v.reg = alloc_temp();
        return v;
    }

    [[nodiscard]] static u8 mask_for_comps(u8 comps) noexcept {
        return as<u8>((1u << ((comps >= 1u && comps <= 4u) ? comps : 1u)) - 1u);
    }

    void emit_mov_imm_i(u32 dst_reg, u8 mask, i32 imm_val) noexcept {
        const Val im = make_imm_i(imm_val);
        append_str(m_body, "MOV ");
        format_reg(m_body, RegFile::Temp, dst_reg);
        format_mask(m_body, mask);
        append_str(m_body, ", ");
        format_src(m_body, im, 4u);
        append_char(m_body, '\n');
    }

    void emit_op1(StringRef op, u32 dst_reg, u8 mask, const Val& a, bool neg_a = false, bool abs_a = false) noexcept {
        append_str(m_body, op);
        append_char(m_body, ' ');
        format_reg(m_body, RegFile::Temp, dst_reg);
        format_mask(m_body, mask);
        append_str(m_body, ", ");
        format_src(m_body, a, 4u, neg_a, abs_a);
        append_char(m_body, '\n');
    }

    void emit_op1_val(StringRef op, const Val& dst, const Val& a, bool neg_a = false, bool abs_a = false) noexcept {
        u8 mask = 0u;
        for (u8 c = 0u; c < dst.comps; ++c) mask |= as<u8>(1u << dst.swiz[c]);
        append_str(m_body, op);
        append_char(m_body, ' ');
        format_reg(m_body, dst.file, dst.reg);
        format_mask(m_body, mask);
        append_str(m_body, ", ");
        // Match source components to destination swizzle positions
        if (neg_a) append_char(m_body, '-');
        if (abs_a) append_char(m_body, '|');
        format_reg(m_body, a.file, a.reg);
        append_char(m_body, '.');
        for (u8 p = 0u; p < 4u; ++p) {
            u8 sc = a.swiz[0];
            for (u8 k = 0u; k < dst.comps; ++k) {
                if (dst.swiz[k] == p) {
                    sc = (a.comps == 1u) ? a.swiz[0] : a.swiz[(k < a.comps) ? k : (a.comps - 1u)];
                    break;
                }
            }
            append_char(m_body, swiz_char(sc));
        }
        if (abs_a) append_char(m_body, '|');
        append_char(m_body, '\n');
    }

    void emit_op2(StringRef op, u32 dst_reg, u8 mask, const Val& a, const Val& b, bool neg_b = false) noexcept {
        append_str(m_body, op);
        append_char(m_body, ' ');
        format_reg(m_body, RegFile::Temp, dst_reg);
        format_mask(m_body, mask);
        append_str(m_body, ", ");
        format_src(m_body, a, 4u);
        append_str(m_body, ", ");
        format_src(m_body, b, 4u, neg_b);
        append_char(m_body, '\n');
    }

    void emit_op3(StringRef op, u32 dst_reg, u8 mask, const Val& a, const Val& b, const Val& c, bool neg_c = false) noexcept {
        append_str(m_body, op);
        append_char(m_body, ' ');
        format_reg(m_body, RegFile::Temp, dst_reg);
        format_mask(m_body, mask);
        append_str(m_body, ", ");
        format_src(m_body, a, 4u);
        append_str(m_body, ", ");
        format_src(m_body, b, 4u);
        append_str(m_body, ", ");
        format_src(m_body, c, 4u, neg_c);
        append_char(m_body, '\n');
    }

    [[nodiscard]] Val to_float(const Val& v) noexcept {
        if (v.base == GlslBase::Float) return v;
        if (v.is_const_int) return make_imm_f(as<f32>(v.const_i));
        Val r = make_temp_val(GlslBase::Float, v.comps);
        emit_op1("I2F", r.reg, mask_for_comps(r.comps), v);
        return r;
    }

    [[nodiscard]] Val to_int(const Val& v) noexcept {
        if (v.base == GlslBase::Int) return v;
        if (v.base == GlslBase::Bool) {
            Val r = v;
            r.base = GlslBase::Int;
            return r;
        }
        if (v.is_const_float) return make_imm_i(as<i32>(v.const_f));
        Val r = make_temp_val(GlslBase::Int, v.comps);
        emit_op1("F2I", r.reg, mask_for_comps(r.comps), v);
        return r;
    }

    [[nodiscard]] Val lookup_ident(StringRef name) noexcept {
        // Locals (search innermost first)
        for (usize i = m_locals.size(); i > 0u; --i) {
            if (m_locals[i - 1u].name == name) return m_locals[i - 1u].val;
        }
        // Built-ins
        if (m_stage == VirglShaderStage::Vertex) {
            if (name == "gl_Position") {
                return Val{GlslBase::Float, 4u, RegFile::Out, 0u, {0u, 1u, 2u, 3u}};
            }
            if (name == "gl_VertexID") {
                ensure_sv_vertex_id();
                return Val{GlslBase::Int, 1u, RegFile::Sv, m_sv_vertex_id, {0u, 0u, 0u, 0u}};
            }
            if (name == "gl_InstanceID") {
                ensure_sv_instance_id();
                return Val{GlslBase::Int, 1u, RegFile::Sv, m_sv_instance_id, {0u, 0u, 0u, 0u}};
            }
        } else {
            for (u32 c = 0u; c < m_frag_out_count; ++c) {
                if (m_frag_out_names[c] == name) {
                    return Val{GlslBase::Float, 4u, RegFile::Out, c, {0u, 1u, 2u, 3u}};
                }
            }
        }
        // Attribs (VS)
        if (m_stage == VirglShaderStage::Vertex) {
            for (const auto& a : m_out.attribs) {
                if (a.name.as_ref() == name) {
                    return Val{GlslBase::Float, a.components, RegFile::In, a.in_index, {0u, 1u, 2u, 3u}};
                }
            }
        }
        // Varyings
        for (const auto& v : m_out.varyings) {
            if (v.name.as_ref() == name) {
                const RegFile rf = (m_stage == VirglShaderStage::Vertex) ? RegFile::Out : RegFile::In;
                return Val{v.is_int ? GlslBase::Int : GlslBase::Float, v.components, rf, v.reg_index, {0u, 1u, 2u, 3u}};
            }
        }
        // Uniforms
        for (const auto& u : m_out.uniforms) {
            if (u.name.as_ref() == name) {
                if (u.type == VirglScalarType::Sampler2D) {
                    return Val{GlslBase::Sampler2D, 1u, RegFile::Samp, u.slot, {0u, 0u, 0u, 0u}};
                }
                const GlslBase bt = (u.type == VirglScalarType::Int) ? GlslBase::Int : GlslBase::Float;
                Val r{bt, u.components, RegFile::Const, u.slot, {0u, 1u, 2u, 3u}};
                if (u.array_size > 1u) {
                    r.array_base_slot = u.slot;
                    r.array_size = u.array_size;
                    r.array_name = u.name.as_ref();
                }
                return r;
            }
        }
        fail(ErrorCode::NotFound);
        return make_imm_f(0.0f);
    }

    [[nodiscard]] bool stmt_has_return(u32 stmt_id) const noexcept {
        if (stmt_id == kInvalidNode || stmt_id >= m_ast.stmts.size()) return false;
        const auto& s = m_ast.stmts[stmt_id];
        if (s.kind == StmtKind::Return) return true;
        if (s.kind == StmtKind::Block) {
            for (u32 i = 0u; i < s.child_count; ++i) {
                if (stmt_has_return(m_ast.stmt_children[s.child_start + i])) return true;
            }
        } else if (s.kind == StmtKind::If) {
            return stmt_has_return(s.stmt0) || stmt_has_return(s.stmt1);
        } else if (s.kind == StmtKind::For) {
            return stmt_has_return(s.stmt1);
        }
        return false;
    }

    [[nodiscard]] bool stmt_has_break(u32 stmt_id) const noexcept {
        if (stmt_id == kInvalidNode || stmt_id >= m_ast.stmts.size()) return false;
        const auto& s = m_ast.stmts[stmt_id];
        if (s.kind == StmtKind::Break) return true;
        if (s.kind == StmtKind::Block) {
            for (u32 i = 0u; i < s.child_count; ++i) {
                if (stmt_has_break(m_ast.stmt_children[s.child_start + i])) return true;
            }
        } else if (s.kind == StmtKind::If) {
            return stmt_has_break(s.stmt0) || stmt_has_break(s.stmt1);
        }
        return false;
    }

    void pop_locals_to(usize saved_size) noexcept {
        while (m_locals.size() > saved_size) m_locals.pop_back();
    }

    void emit_stmt(u32 stmt_id) noexcept {
        if (!m_err.is_ok() || stmt_id == kInvalidNode || stmt_id >= m_ast.stmts.size()) return;
        const StmtNode& s = m_ast.stmts[stmt_id];
        switch (s.kind) {
            case StmtKind::Empty:
                break;
            case StmtKind::Block: {
                const usize saved = m_locals.size();
                ++m_scope_depth;
                u32 opened_here = 0u;
                u32 loop_opened_here = 0u;
                for (u32 i = 0u; i < s.child_count && m_err.is_ok(); ++i) {
                    const u32 cid = m_ast.stmt_children[s.child_start + i];
                    emit_stmt(cid);
                    if (!m_frames.empty() && i + 1u < s.child_count) {
                        auto& fr = m_frames.back();
                        if (fr.inside_loop && fr.loop_saw_break && stmt_has_break(cid)) {
                            append_str(m_body, "UIF ");
                            format_reg(m_body, RegFile::Temp, fr.loop_active_reg);
                            append_str(m_body, ".xxxx\n");
                            ++loop_opened_here;
                        }
                        if (fr.has_early_ret && stmt_has_return(cid)) {
                            append_str(m_body, "UIF ");
                            format_reg(m_body, RegFile::Temp, fr.alive_reg);
                            append_str(m_body, ".xxxx\n");
                            ++opened_here;
                        }
                    }
                }
                for (u32 k = 0u; k < opened_here; ++k) append_str(m_body, "ENDIF\n");
                for (u32 k = 0u; k < loop_opened_here; ++k) append_str(m_body, "ENDIF\n");
                --m_scope_depth;
                pop_locals_to(saved);
                break;
            }
            case StmtKind::VarDecl: {
                const GlslBase bt = s.type.base;
                const u8 comps = s.type.comps;
                Val lv = make_temp_val(bt, comps);
                if (s.expr0 != kInvalidNode) {
                    const Val init = emit_expr(s.expr0);
                    assign_val(lv, init, false);
                } else {
                    const Val z = (bt == GlslBase::Float) ? make_imm_f(0.0f) : make_imm_i(0, bt);
                    assign_val(lv, z, false);
                }
                m_locals.push_back(LocalVar{s.name, lv, m_scope_depth});
                break;
            }
            case StmtKind::Expr:
                keel::discard(emit_expr(s.expr0));
                break;
            case StmtKind::If: {
                const Val cond = emit_expr(s.expr0);
                Val c_int = to_int(cond);
                append_str(m_body, "UIF ");
                format_src(m_body, c_int, 4u);
                append_char(m_body, '\n');
                emit_stmt(s.stmt0);
                if (s.stmt1 != kInvalidNode) {
                    append_str(m_body, "ELSE\n");
                    emit_stmt(s.stmt1);
                }
                append_str(m_body, "ENDIF\n");
                break;
            }
            case StmtKind::For: {
                emit_unrolled_for(s);
                break;
            }
            case StmtKind::Return: {
                if (m_frames.empty()) break;
                auto& fr = m_frames.back();
                if (!fr.is_main && fr.ret_base != GlslBase::Void && s.expr0 != kInvalidNode) {
                    const Val rv = emit_expr(s.expr0);
                    assign_val(fr.ret_val, rv, false);
                }
                if (fr.has_early_ret) {
                    emit_mov_imm_i(fr.alive_reg, 0x1u, 0);
                }
                break;
            }
            case StmtKind::Break: {
                if (!m_frames.empty() && m_frames.back().inside_loop) {
                    m_frames.back().loop_saw_break = true;
                    emit_mov_imm_i(m_frames.back().loop_active_reg, 0x1u, 0);
                }
                break;
            }
            case StmtKind::Discard: {
                m_out.uses_discard = true;
                if (!m_has_neg1_imm) {
                    const Val neg = make_imm_f(-1.0f);
                    m_neg1_imm_reg = neg.reg;
                    m_neg1_imm_ch = neg.swiz[0];
                    m_has_neg1_imm = true;
                }
                append_str(m_body, "KILL_IF ");
                format_reg(m_body, RegFile::Imm, m_neg1_imm_reg);
                append_char(m_body, '.');
                for (u8 c = 0u; c < 4u; ++c) append_char(m_body, swiz_char(m_neg1_imm_ch));
                append_char(m_body, '\n');
                break;
            }
        }
    }

    void emit_unrolled_for(const StmtNode& s) noexcept {
        // Expects `for (int i = C0; i < C1; ++i)` or `i > C1; --i` with bounded range <= 32
        if (s.stmt0 == kInvalidNode || s.expr0 == kInvalidNode) { fail(ErrorCode::NotSupported); return; }
        const StmtNode& init = m_ast.stmts[s.stmt0];
        if (init.kind != StmtKind::VarDecl || init.expr0 == kInvalidNode) { fail(ErrorCode::NotSupported); return; }
        i32 cur = 0;
        if (!eval_const_i32(init.expr0, cur)) { fail(ErrorCode::NotSupported); return; }

        const ExprNode& cond = m_ast.exprs[s.expr0];
        if (cond.kind != ExprKind::Binary || cond.a == kInvalidNode || cond.b == kInvalidNode) {
            fail(ErrorCode::NotSupported);
            return;
        }
        i32 limit = 0;
        if (!eval_const_i32(cond.b, limit)) { fail(ErrorCode::NotSupported); return; }

        i32 step = 1;
        if (s.expr1 != kInvalidNode) {
            const ExprNode& st = m_ast.exprs[s.expr1];
            if (st.kind == ExprKind::Unary && st.op == TokKind::MinusMinus) step = -1;
            else if (st.kind == ExprKind::Binary && st.op == TokKind::MinusEq) {
                i32 mag = 1;
                if (eval_const_i32(st.b, mag)) step = -mag;
            } else if (st.kind == ExprKind::Binary && st.op == TokKind::PlusEq) {
                i32 mag = 1;
                if (eval_const_i32(st.b, mag)) step = mag;
            }
        }

        const bool has_brk = stmt_has_break(s.stmt1);
        const bool prev_loop = m_frames.back().inside_loop;
        const u32 prev_lreg = m_frames.back().loop_active_reg;
        const bool prev_brk = m_frames.back().loop_saw_break;
        u32 act_reg = 0u;
        if (has_brk) {
            act_reg = alloc_temp();
            emit_mov_imm_i(act_reg, 0x1u, -1);
            m_frames.back().inside_loop = true;
            m_frames.back().loop_active_reg = act_reg;
            m_frames.back().loop_saw_break = false;
        }

        u32 opened_uifs = 0u;
        for (u32 iter = 0u; iter < 32u && m_err.is_ok(); ++iter) {
            bool go = false;
            if (cond.op == TokKind::Lt) go = (cur < limit);
            else if (cond.op == TokKind::Le) go = (cur <= limit);
            else if (cond.op == TokKind::Gt) go = (cur > limit);
            else if (cond.op == TokKind::Ge) go = (cur >= limit);
            if (!go) break;

            if (has_brk && iter > 0u) {
                append_str(m_body, "UIF ");
                format_reg(m_body, RegFile::Temp, act_reg);
                append_str(m_body, ".xxxx\n");
                ++opened_uifs;
            }

            const usize saved = m_locals.size();
            Val iv = make_imm_i(cur);
            iv.is_const_int = true;
            iv.const_i = cur;
            m_locals.push_back(LocalVar{init.name, iv, m_scope_depth + 1u});
            emit_stmt(s.stmt1);
            pop_locals_to(saved);
            cur += step;
        }
        for (u32 k = 0u; k < opened_uifs; ++k) append_str(m_body, "ENDIF\n");

        m_frames.back().inside_loop = prev_loop;
        m_frames.back().loop_active_reg = prev_lreg;
        m_frames.back().loop_saw_break = prev_brk;
    }

    [[nodiscard]] bool eval_const_i32(u32 expr_id, i32& out) const noexcept {
        if (expr_id == kInvalidNode || expr_id >= m_ast.exprs.size()) return false;
        const ExprNode& e = m_ast.exprs[expr_id];
        if (e.kind == ExprKind::IntLit) { out = e.ival; return true; }
        if (e.kind == ExprKind::Unary && e.op == TokKind::Minus) {
            i32 v = 0;
            if (eval_const_i32(e.a, v)) { out = -v; return true; }
        }
        if (e.kind == ExprKind::Ident) {
            for (usize i = m_locals.size(); i > 0u; --i) {
                if (m_locals[i - 1u].name == e.name && m_locals[i - 1u].val.is_const_int) {
                    out = m_locals[i - 1u].val.const_i;
                    return true;
                }
            }
        }
        return false;
    }

    void assign_val(const Val& dst, const Val& src_in, bool preserve_const_prop = false) noexcept {
        keel::unused(preserve_const_prop);
        Val src = src_in;
        if (dst.base == GlslBase::Float && src.base != GlslBase::Float) src = to_float(src);
        else if (dst.is_int_like() && src.base == GlslBase::Float) src = to_int(src);
        emit_op1_val("MOV", dst, src);
    }

    [[nodiscard]] Val resolve_lvalue(u32 expr_id) noexcept {
        const ExprNode& e = m_ast.exprs[expr_id];
        if (e.kind == ExprKind::Ident) return lookup_ident(e.name);
        if (e.kind == ExprKind::Member) {
            Val base = resolve_lvalue(e.a);
            return apply_swizzle(base, e.name);
        }
        fail(ErrorCode::NotSupported);
        return make_imm_f(0.0f);
    }

    [[nodiscard]] static u8 swiz_idx(char c) noexcept {
        switch (c) {
            case 'x': case 'r': case 's': return 0u;
            case 'y': case 'g': case 't': return 1u;
            case 'z': case 'b': case 'p': return 2u;
            case 'w': case 'a': case 'q': return 3u;
            default: return 0u;
        }
    }

    [[nodiscard]] static Val apply_swizzle(const Val& base, StringRef mem) noexcept {
        Val r = base;
        const u8 n = (mem.size() > 4u) ? 4u : as<u8>(mem.size());
        r.comps = (n > 0u) ? n : 1u;
        r.is_const_int = false;
        r.is_const_float = false;
        for (u8 c = 0u; c < r.comps; ++c) {
            const u8 k = swiz_idx(mem[c]);
            r.swiz[c] = (k < 4u) ? base.swiz[(base.comps == 1u) ? 0u : ((k < base.comps) ? k : (base.comps - 1u))] : 0u;
        }
        for (u8 c = r.comps; c < 4u; ++c) r.swiz[c] = r.swiz[r.comps - 1u];
        return r;
    }

    [[nodiscard]] Val emit_expr(u32 expr_id) noexcept {
        if (!m_err.is_ok() || expr_id == kInvalidNode || expr_id >= m_ast.exprs.size()) {
            return make_imm_f(0.0f);
        }
        const ExprNode& e = m_ast.exprs[expr_id];
        switch (e.kind) {
            case ExprKind::FloatLit:
                return make_imm_f(e.fval);
            case ExprKind::IntLit:
                return make_imm_i(e.ival, GlslBase::Int);
            case ExprKind::BoolLit:
                return make_imm_i(e.ival ? -1 : 0, GlslBase::Bool);
            case ExprKind::Ident:
                return lookup_ident(e.name);
            case ExprKind::Member: {
                const Val base = emit_expr(e.a);
                return apply_swizzle(base, e.name);
            }
            case ExprKind::Index: {
                const Val arr = emit_expr(e.a);
                i32 idx = 0;
                if (arr.array_size > 0u && eval_const_i32(e.b, idx)) {
                    const u32 clamped = (idx < 0) ? 0u : ((as<u32>(idx) >= arr.array_size) ? (arr.array_size - 1u) : as<u32>(idx));
                    Val r = arr;
                    r.reg = arr.array_base_slot + clamped;
                    r.array_size = 0u;
                    return r;
                }
                if (arr.array_size > 0u) {
                    // Fallback indirect constant load via ADDR[0].x
                    const Val iv = to_int(emit_expr(e.b));
                    m_uses_addr = true;
                    append_str(m_body, "UARL ADDR[0].x, ");
                    format_src(m_body, iv, 4u);
                    append_char(m_body, '\n');
                    Val r = make_temp_val(arr.base, arr.comps);
                    append_str(m_body, "MOV ");
                    format_reg(m_body, RegFile::Temp, r.reg);
                    format_mask(m_body, mask_for_comps(r.comps));
                    append_str(m_body, ", CONST[0][ADDR[0].x+");
                    append_u32(m_body, arr.array_base_slot);
                    append_str(m_body, "].xyzw\n");
                    return r;
                }
                fail(ErrorCode::NotSupported);
                return make_imm_f(0.0f);
            }
            case ExprKind::Unary:
                return emit_unary(e);
            case ExprKind::Binary:
                return emit_binary(e);
            case ExprKind::Ternary: {
                const Val cond = to_int(emit_expr(e.a));
                // Evaluate both branches safely with UCMP when simple; for side-effect-free UI shaders UCMP is ideal
                Val th = emit_expr(e.b);
                Val el = emit_expr(e.c);
                const u8 comps = (th.comps >= el.comps) ? th.comps : el.comps;
                const GlslBase bt = (th.base == GlslBase::Float || el.base == GlslBase::Float) ? GlslBase::Float : th.base;
                if (bt == GlslBase::Float) { th = to_float(th); el = to_float(el); }
                else { th = to_int(th); el = to_int(el); }
                Val r = make_temp_val(bt, comps);
                emit_op3("UCMP", r.reg, mask_for_comps(comps), cond, th, el);
                return r;
            }
            case ExprKind::Call:
                return emit_call(e);
        }
        return make_imm_f(0.0f);
    }

    [[nodiscard]] Val emit_unary(const ExprNode& e) noexcept {
        if (e.op == TokKind::Minus) {
            const Val a = emit_expr(e.a);
            if (a.is_const_float) return make_imm_f(-a.const_f);
            if (a.is_const_int) return make_imm_i(-a.const_i, a.base);
            if (a.base == GlslBase::Float) {
                Val r = make_temp_val(GlslBase::Float, a.comps);
                emit_op1("MOV", r.reg, mask_for_comps(r.comps), a, true, false);
                return r;
            }
            Val r = make_temp_val(GlslBase::Int, a.comps);
            emit_op1("INEG", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (e.op == TokKind::Not) {
            const Val a = to_int(emit_expr(e.a));
            Val r = make_temp_val(GlslBase::Bool, a.comps);
            emit_op1("NOT", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (e.op == TokKind::PlusPlus || e.op == TokKind::MinusMinus) {
            Val lv = resolve_lvalue(e.a);
            Val one = lv.is_int_like() ? make_imm_i(1) : make_imm_f(1.0f);
            Val res = make_temp_val(lv.base, lv.comps);
            if (lv.is_int_like()) {
                if (e.op == TokKind::MinusMinus) one = make_imm_i(-1);
                emit_op2("UADD", res.reg, mask_for_comps(res.comps), lv, one);
            } else {
                emit_op2("ADD", res.reg, mask_for_comps(res.comps), lv, one, e.op == TokKind::MinusMinus);
            }
            assign_val(lv, res);
            return res;
        }
        return emit_expr(e.a);
    }

    [[nodiscard]] Val emit_binary(const ExprNode& e) noexcept {
        if (e.op == TokKind::Assign) {
            const Val dst = resolve_lvalue(e.a);
            const Val src = emit_expr(e.b);
            assign_val(dst, src);
            return dst;
        }
        if (e.op == TokKind::PlusEq || e.op == TokKind::MinusEq ||
            e.op == TokKind::StarEq || e.op == TokKind::SlashEq) {
            const Val dst = resolve_lvalue(e.a);
            const Val rhs = emit_expr(e.b);
            TokKind bop = TokKind::Plus;
            if (e.op == TokKind::MinusEq) bop = TokKind::Minus;
            else if (e.op == TokKind::StarEq) bop = TokKind::Star;
            else if (e.op == TokKind::SlashEq) bop = TokKind::Slash;
            const Val res = emit_binary_vals(bop, dst, rhs);
            assign_val(dst, res);
            return dst;
        }
        const Val l = emit_expr(e.a);
        const Val r = emit_expr(e.b);
        return emit_binary_vals(e.op, l, r);
    }

    [[nodiscard]] Val emit_binary_vals(TokKind op, const Val& lin, const Val& rin) noexcept {
        Val l = lin;
        Val r = rin;
        const u8 comps = (l.comps >= r.comps) ? l.comps : r.comps;
        const bool any_float = (l.base == GlslBase::Float || r.base == GlslBase::Float);

        // Logical ops
        if (op == TokKind::AndAnd || op == TokKind::OrOr) {
            l = to_int(l);
            r = to_int(r);
            Val out = make_temp_val(GlslBase::Bool, comps);
            emit_op2(op == TokKind::AndAnd ? "AND" : "OR", out.reg, mask_for_comps(comps), l, r);
            return out;
        }

        // Bitwise / shift ops (always integer)
        if (op == TokKind::BitAnd || op == TokKind::BitOr || op == TokKind::BitXor ||
            op == TokKind::Shl || op == TokKind::Shr) {
            l = to_int(l);
            r = to_int(r);
            StringRef mnem = "AND";
            if (op == TokKind::BitOr) mnem = "OR";
            else if (op == TokKind::BitXor) mnem = "XOR";
            else if (op == TokKind::Shl) mnem = "SHL";
            else if (op == TokKind::Shr) mnem = "ISHR";
            Val out = make_temp_val(GlslBase::Int, comps);
            emit_op2(mnem, out.reg, mask_for_comps(comps), l, r);
            return out;
        }

        // Comparisons (return Bool 0xFFFFFFFF / 0)
        if (op == TokKind::Eq || op == TokKind::Ne ||
            op == TokKind::Lt || op == TokKind::Le ||
            op == TokKind::Gt || op == TokKind::Ge) {
            Val out = make_temp_val(GlslBase::Bool, comps);
            if (any_float) {
                l = to_float(l);
                r = to_float(r);
                switch (op) {
                    case TokKind::Eq: emit_op2("FSEQ", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Ne: emit_op2("FSNE", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Lt: emit_op2("FSLT", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Le: emit_op2("FSGE", out.reg, mask_for_comps(comps), r, l); break;
                    case TokKind::Gt: emit_op2("FSLT", out.reg, mask_for_comps(comps), r, l); break;
                    case TokKind::Ge: emit_op2("FSGE", out.reg, mask_for_comps(comps), l, r); break;
                    default: break;
                }
            } else {
                l = to_int(l);
                r = to_int(r);
                switch (op) {
                    case TokKind::Eq: emit_op2("USEQ", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Ne: emit_op2("USNE", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Lt: emit_op2("ISLT", out.reg, mask_for_comps(comps), l, r); break;
                    case TokKind::Le: emit_op2("ISGE", out.reg, mask_for_comps(comps), r, l); break;
                    case TokKind::Gt: emit_op2("ISLT", out.reg, mask_for_comps(comps), r, l); break;
                    case TokKind::Ge: emit_op2("ISGE", out.reg, mask_for_comps(comps), l, r); break;
                    default: break;
                }
            }
            return out;
        }

        // Arithmetic
        if (any_float) {
            l = to_float(l);
            r = to_float(r);
            Val out = make_temp_val(GlslBase::Float, comps);
            switch (op) {
                case TokKind::Plus: emit_op2("ADD", out.reg, mask_for_comps(comps), l, r); break;
                case TokKind::Minus: emit_op2("ADD", out.reg, mask_for_comps(comps), l, r, true); break;
                case TokKind::Star: emit_op2("MUL", out.reg, mask_for_comps(comps), l, r); break;
                case TokKind::Slash: emit_op2("DIV", out.reg, mask_for_comps(comps), l, r); break;
                default: fail(ErrorCode::NotSupported); break;
            }
            return out;
        }
        l = to_int(l);
        r = to_int(r);
        Val out = make_temp_val(GlslBase::Int, comps);
        switch (op) {
            case TokKind::Plus: emit_op2("UADD", out.reg, mask_for_comps(comps), l, r); break;
            case TokKind::Minus: {
                Val neg = make_temp_val(GlslBase::Int, r.comps);
                emit_op1("INEG", neg.reg, mask_for_comps(neg.comps), r);
                emit_op2("UADD", out.reg, mask_for_comps(comps), l, neg);
                break;
            }
            case TokKind::Star: emit_op2("UMUL", out.reg, mask_for_comps(comps), l, r); break;
            case TokKind::Slash: emit_op2("IDIV", out.reg, mask_for_comps(comps), l, r); break;
            case TokKind::Percent: emit_op2("MOD", out.reg, mask_for_comps(comps), l, r); break;
            default: fail(ErrorCode::NotSupported); break;
        }
        return out;
    }

    [[nodiscard]] Val emit_ctor(GlslBase base, u8 comps, const Array<Val>& args) noexcept {
        Val out = make_temp_val(base, comps);
        if (args.size() == 1u && args[0].comps == 1u) {
            const Val v = (base == GlslBase::Float) ? to_float(args[0]) : to_int(args[0]);
            emit_op1("MOV", out.reg, mask_for_comps(comps), v);
            return out;
        }
        if (args.size() == 1u && args[0].comps == comps) {
            const Val v = (base == GlslBase::Float) ? to_float(args[0]) : to_int(args[0]);
            emit_op1("MOV", out.reg, mask_for_comps(comps), v);
            return out;
        }
        u8 ch = 0u;
        for (const auto& raw_a : args) {
            const Val a = (base == GlslBase::Float) ? to_float(raw_a) : to_int(raw_a);
            for (u8 k = 0u; k < a.comps && ch < comps; ++k, ++ch) {
                Val dst_lane = out;
                dst_lane.comps = 1u;
                dst_lane.swiz[0] = dst_lane.swiz[1] = dst_lane.swiz[2] = dst_lane.swiz[3] = ch;
                Val src_lane = a;
                src_lane.comps = 1u;
                const u8 sc = a.swiz[k];
                src_lane.swiz[0] = src_lane.swiz[1] = src_lane.swiz[2] = src_lane.swiz[3] = sc;
                emit_op1_val("MOV", dst_lane, src_lane);
            }
        }
        return out;
    }

    [[nodiscard]] Val emit_atan2_lane(const Val& y, const Val& x) noexcept {
        Val ax = make_temp_val(GlslBase::Float, 1u);
        Val ay = make_temp_val(GlslBase::Float, 1u);
        emit_op1("MOV", ax.reg, 1u, x, false, true);
        emit_op1("MOV", ay.reg, 1u, y, false, true);
        Val mn = make_temp_val(GlslBase::Float, 1u);
        Val mx = make_temp_val(GlslBase::Float, 1u);
        emit_op2("MIN", mn.reg, 1u, ax, ay);
        emit_op2("MAX", mx.reg, 1u, ax, ay);
        const Val eps = make_imm_f(1.0e-12f);
        emit_op2("MAX", mx.reg, 1u, mx, eps);
        Val t = make_temp_val(GlslBase::Float, 1u);
        emit_op2("DIV", t.reg, 1u, mn, mx);
        Val u = make_temp_val(GlslBase::Float, 1u);
        emit_op2("MUL", u.reg, 1u, t, t);

        const Val c0 = make_imm_f(0.0208351f);
        const Val c1 = make_imm_f(-0.0851330f);
        const Val c2 = make_imm_f(0.1801410f);
        const Val c3 = make_imm_f(-0.3302995f);
        const Val c4 = make_imm_f(0.9998660f);
        Val p = make_temp_val(GlslBase::Float, 1u);
        emit_op3("MAD", p.reg, 1u, u, c0, c1);
        emit_op3("MAD", p.reg, 1u, u, p, c2);
        emit_op3("MAD", p.reg, 1u, u, p, c3);
        emit_op3("MAD", p.reg, 1u, u, p, c4);
        emit_op2("MUL", p.reg, 1u, p, t);

        const Val z = make_imm_f(0.0f);
        const Val half_pi = make_imm_f(1.57079633f);
        const Val pi = make_imm_f(3.14159265f);

        Val gt = make_temp_val(GlslBase::Bool, 1u);
        emit_op2("FSLT", gt.reg, 1u, ax, ay);
        Val hp_sub = make_temp_val(GlslBase::Float, 1u);
        emit_op2("ADD", hp_sub.reg, 1u, half_pi, p, true);
        emit_op3("UCMP", p.reg, 1u, gt, hp_sub, p);

        Val x_neg = make_temp_val(GlslBase::Bool, 1u);
        emit_op2("FSLT", x_neg.reg, 1u, x, z);
        Val pi_sub = make_temp_val(GlslBase::Float, 1u);
        emit_op2("ADD", pi_sub.reg, 1u, pi, p, true);
        emit_op3("UCMP", p.reg, 1u, x_neg, pi_sub, p);

        Val y_neg = make_temp_val(GlslBase::Bool, 1u);
        emit_op2("FSLT", y_neg.reg, 1u, y, z);
        Val neg_p = make_temp_val(GlslBase::Float, 1u);
        emit_op1("MOV", neg_p.reg, 1u, p, true, false);
        Val res = make_temp_val(GlslBase::Float, 1u);
        emit_op3("UCMP", res.reg, 1u, y_neg, neg_p, p);
        return res;
    }

    [[nodiscard]] Val emit_call(const ExprNode& e) noexcept {
        Array<Val> args;
        for (u32 i = 0u; i < e.arg_count; ++i) {
            args.push_back(emit_expr(m_ast.expr_args[e.arg_start + i]));
        }
        const StringRef nm = e.name;

        // Vector / scalar constructors
        if (nm == "float") return emit_ctor(GlslBase::Float, 1u, args);
        if (nm == "vec2") return emit_ctor(GlslBase::Float, 2u, args);
        if (nm == "vec3") return emit_ctor(GlslBase::Float, 3u, args);
        if (nm == "vec4") return emit_ctor(GlslBase::Float, 4u, args);
        if (nm == "int" || nm == "uint") return emit_ctor(GlslBase::Int, 1u, args);
        if (nm == "ivec2") return emit_ctor(GlslBase::Int, 2u, args);
        if (nm == "ivec3") return emit_ctor(GlslBase::Int, 3u, args);
        if (nm == "ivec4") return emit_ctor(GlslBase::Int, 4u, args);

        // User-defined helper function inlining
        if (const FuncDef* fn = find_func(nm)) {
            if (m_inline_depth >= 12u) { fail(ErrorCode::OutOfRange); return make_imm_f(0.0f); }
            ++m_inline_depth;
            const usize saved_locals = m_locals.size();
            ++m_scope_depth;
            for (u32 i = 0u; i < fn->param_count && i < args.size(); ++i) {
                const FuncParam& fp = m_ast.params[fn->param_start + i];
                Val copy = make_temp_val(fp.type.base, fp.type.comps);
                assign_val(copy, args[i]);
                m_locals.push_back(LocalVar{fp.name, copy, m_scope_depth});
            }
            FnFrame ff{};
            ff.is_main = false;
            ff.ret_base = fn->ret_type.base;
            ff.ret_comps = fn->ret_type.comps;
            ff.has_early_ret = stmt_has_return(fn->body_stmt);
            if (ff.ret_base != GlslBase::Void) {
                ff.ret_val = make_temp_val(ff.ret_base, ff.ret_comps);
            }
            if (ff.has_early_ret) {
                ff.alive_reg = alloc_temp();
                emit_mov_imm_i(ff.alive_reg, 0x1u, -1);
            }
            m_frames.push_back(ff);
            emit_stmt(fn->body_stmt);
            Val ret_out = m_frames.back().ret_val;
            m_frames.pop_back();
            --m_scope_depth;
            pop_locals_to(saved_locals);
            --m_inline_depth;
            return (fn->ret_type.base != GlslBase::Void) ? ret_out : make_imm_f(0.0f);
        }

        // Built-in GLSL functions
        if (nm == "abs" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("MOV", r.reg, mask_for_comps(r.comps), a, false, true);
            return r;
        }
        if (nm == "min" && args.size() == 2u) {
            const Val a = to_float(args[0]), b = to_float(args[1]);
            const u8 c = (a.comps >= b.comps) ? a.comps : b.comps;
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op2("MIN", r.reg, mask_for_comps(c), a, b);
            return r;
        }
        if (nm == "max" && args.size() == 2u) {
            const Val a = to_float(args[0]), b = to_float(args[1]);
            const u8 c = (a.comps >= b.comps) ? a.comps : b.comps;
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op2("MAX", r.reg, mask_for_comps(c), a, b);
            return r;
        }
        if (nm == "clamp" && args.size() == 3u) {
            const Val x = to_float(args[0]), lo = to_float(args[1]), hi = to_float(args[2]);
            const u8 c = x.comps;
            Val t = make_temp_val(GlslBase::Float, c);
            emit_op2("MAX", t.reg, mask_for_comps(c), x, lo);
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op2("MIN", r.reg, mask_for_comps(c), t, hi);
            return r;
        }
        if (nm == "floor" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("FLR", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "ceil" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("CEIL", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "fract" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("FRC", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "sqrt" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("SQRT", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "inversesqrt" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("RSQ", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "sin" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("SIN", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "cos" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("COS", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "tan" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val sn = make_temp_val(GlslBase::Float, a.comps);
            Val cs = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("SIN", sn.reg, mask_for_comps(sn.comps), a);
            emit_op1("COS", cs.reg, mask_for_comps(cs.comps), a);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("DIV", r.reg, mask_for_comps(r.comps), sn, cs);
            return r;
        }
        if (nm == "atan" && (args.size() == 1u || args.size() == 2u)) {
            const Val y = to_float(args[0]);
            const Val x = (args.size() == 2u) ? to_float(args[1]) : make_imm_f(1.0f);
            const u8 c = (y.comps >= x.comps) ? y.comps : x.comps;
            if (c == 1u) {
                return emit_atan2_lane(y, x);
            }
            Val r = make_temp_val(GlslBase::Float, c);
            for (u8 k = 0u; k < c; ++k) {
                Val yk = y; yk.comps = 1u; yk.swiz[0] = yk.swiz[1] = yk.swiz[2] = yk.swiz[3] = (y.comps == 1u) ? y.swiz[0] : y.swiz[k];
                Val xk = x; xk.comps = 1u; xk.swiz[0] = xk.swiz[1] = xk.swiz[2] = xk.swiz[3] = (x.comps == 1u) ? x.swiz[0] : x.swiz[k];
                const Val lk = emit_atan2_lane(yk, xk);
                Val dst_lane = r;
                dst_lane.comps = 1u;
                dst_lane.swiz[0] = dst_lane.swiz[1] = dst_lane.swiz[2] = dst_lane.swiz[3] = k;
                emit_op1_val("MOV", dst_lane, lk);
            }
            return r;
        }
        if (nm == "exp2" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("EX2", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "log2" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("LG2", r.reg, mask_for_comps(r.comps), a);
            return r;
        }
        if (nm == "log" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            const Val ln2 = make_imm_f(0.69314718f);
            Val t = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("LG2", t.reg, mask_for_comps(t.comps), a);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("MUL", r.reg, mask_for_comps(r.comps), t, ln2);
            return r;
        }
        if (nm == "radians" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            const Val k = make_imm_f(0.0174532925f);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("MUL", r.reg, mask_for_comps(r.comps), a, k);
            return r;
        }
        if (nm == "degrees" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            const Val k = make_imm_f(57.2957795f);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("MUL", r.reg, mask_for_comps(r.comps), a, k);
            return r;
        }
        if (nm == "distance" && args.size() == 2u) {
            const Val a = to_float(args[0]), b = to_float(args[1]);
            const u8 c = (a.comps >= b.comps) ? a.comps : b.comps;
            Val diff = make_temp_val(GlslBase::Float, c);
            emit_op2("ADD", diff.reg, mask_for_comps(c), a, b, true);
            Val d = make_temp_val(GlslBase::Float, 1u);
            if (c == 2u) emit_op2("DP2", d.reg, 1u, diff, diff);
            else if (c == 3u) emit_op2("DP3", d.reg, 1u, diff, diff);
            else if (c == 4u) emit_op2("DP4", d.reg, 1u, diff, diff);
            else emit_op2("MUL", d.reg, 1u, diff, diff);
            Val r = make_temp_val(GlslBase::Float, 1u);
            emit_op1("SQRT", r.reg, 1u, d);
            return r;
        }
        if (nm == "exp" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            const Val log2e = make_imm_f(1.44269504f);
            Val t = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("MUL", t.reg, mask_for_comps(t.comps), a, log2e);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op1("EX2", r.reg, mask_for_comps(r.comps), t);
            return r;
        }
        if (nm == "pow" && args.size() == 2u) {
            const Val x = to_float(args[0]), y = to_float(args[1]);
            const u8 c = (x.comps >= y.comps) ? x.comps : y.comps;
            const Val eps = make_imm_f(1.0e-12f);
            Val r = make_temp_val(GlslBase::Float, c);
            // Component-wise LG2/MUL/EX2 so vec3 pow() is strictly valid in TGSI
            for (u8 k = 0u; k < c; ++k) {
                Val xk = x; xk.comps = 1u; xk.swiz[0] = xk.swiz[1] = xk.swiz[2] = xk.swiz[3] = (x.comps == 1u) ? x.swiz[0] : x.swiz[k];
                Val yk = y; yk.comps = 1u; yk.swiz[0] = yk.swiz[1] = yk.swiz[2] = yk.swiz[3] = (y.comps == 1u) ? y.swiz[0] : y.swiz[k];
                Val t = make_temp_val(GlslBase::Float, 1u);
                emit_op2("MAX", t.reg, 1u, xk, eps);
                emit_op1("LG2", t.reg, 1u, t);
                emit_op2("MUL", t.reg, 1u, t, yk);
                Val dst_lane = r;
                dst_lane.comps = 1u;
                dst_lane.swiz[0] = dst_lane.swiz[1] = dst_lane.swiz[2] = dst_lane.swiz[3] = k;
                emit_op1_val("EX2", dst_lane, t);
            }
            return r;
        }
        if (nm == "dot" && args.size() == 2u) {
            const Val a = to_float(args[0]), b = to_float(args[1]);
            const u8 c = (a.comps >= b.comps) ? a.comps : b.comps;
            Val r = make_temp_val(GlslBase::Float, 1u);
            if (c == 2u) emit_op2("DP2", r.reg, 1u, a, b);
            else if (c == 3u) emit_op2("DP3", r.reg, 1u, a, b);
            else if (c == 4u) emit_op2("DP4", r.reg, 1u, a, b);
            else emit_op2("MUL", r.reg, 1u, a, b);
            return r;
        }
        if (nm == "length" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val d = make_temp_val(GlslBase::Float, 1u);
            if (a.comps == 2u) emit_op2("DP2", d.reg, 1u, a, a);
            else if (a.comps == 3u) emit_op2("DP3", d.reg, 1u, a, a);
            else if (a.comps == 4u) emit_op2("DP4", d.reg, 1u, a, a);
            else emit_op2("MUL", d.reg, 1u, a, a);
            Val r = make_temp_val(GlslBase::Float, 1u);
            emit_op1("SQRT", r.reg, 1u, d);
            return r;
        }
        if (nm == "normalize" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            Val d = make_temp_val(GlslBase::Float, 1u);
            if (a.comps == 2u) emit_op2("DP2", d.reg, 1u, a, a);
            else if (a.comps == 3u) emit_op2("DP3", d.reg, 1u, a, a);
            else emit_op2("DP4", d.reg, 1u, a, a);
            const Val eps = make_imm_f(1.0e-12f);
            emit_op2("MAX", d.reg, 1u, d, eps);
            Val inv = make_temp_val(GlslBase::Float, 1u);
            emit_op1("RSQ", inv.reg, 1u, d);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("MUL", r.reg, mask_for_comps(r.comps), a, inv);
            return r;
        }
        if (nm == "mix" && args.size() == 3u) {
            const Val a = to_float(args[0]), b = to_float(args[1]), t = to_float(args[2]);
            const u8 c = (a.comps >= b.comps) ? a.comps : b.comps;
            Val diff = make_temp_val(GlslBase::Float, c);
            emit_op2("ADD", diff.reg, mask_for_comps(c), b, a, true);
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op3("MAD", r.reg, mask_for_comps(c), diff, t, a);
            return r;
        }
        if (nm == "smoothstep" && args.size() == 3u) {
            const Val e0 = to_float(args[0]), e1 = to_float(args[1]), x = to_float(args[2]);
            const u8 c = x.comps;
            Val num = make_temp_val(GlslBase::Float, c);
            emit_op2("ADD", num.reg, mask_for_comps(c), x, e0, true);
            Val den = make_temp_val(GlslBase::Float, c);
            emit_op2("ADD", den.reg, mask_for_comps(c), e1, e0, true);
            Val t = make_temp_val(GlslBase::Float, c);
            emit_op2("DIV", t.reg, mask_for_comps(c), num, den);
            const Val z = make_imm_f(0.0f), o = make_imm_f(1.0f), two = make_imm_f(2.0f), three = make_imm_f(3.0f);
            emit_op2("MAX", t.reg, mask_for_comps(c), t, z);
            emit_op2("MIN", t.reg, mask_for_comps(c), t, o);
            Val t2 = make_temp_val(GlslBase::Float, c);
            emit_op2("MUL", t2.reg, mask_for_comps(c), t, t);
            Val k = make_temp_val(GlslBase::Float, c);
            emit_op2("MUL", k.reg, mask_for_comps(c), t, two);
            emit_op2("ADD", k.reg, mask_for_comps(c), three, k, true);
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op2("MUL", r.reg, mask_for_comps(c), t2, k);
            return r;
        }
        if (nm == "sign" && args.size() == 1u) {
            const Val a = to_float(args[0]);
            const Val z = make_imm_f(0.0f), o = make_imm_f(1.0f);
            Val gt = make_temp_val(GlslBase::Bool, a.comps);
            Val lt = make_temp_val(GlslBase::Bool, a.comps);
            emit_op2("FSLT", gt.reg, mask_for_comps(a.comps), z, a);
            emit_op2("FSLT", lt.reg, mask_for_comps(a.comps), a, z);
            Val p = make_temp_val(GlslBase::Float, a.comps);
            Val n = make_temp_val(GlslBase::Float, a.comps);
            emit_op3("UCMP", p.reg, mask_for_comps(a.comps), gt, o, z);
            emit_op3("UCMP", n.reg, mask_for_comps(a.comps), lt, o, z);
            Val r = make_temp_val(GlslBase::Float, a.comps);
            emit_op2("ADD", r.reg, mask_for_comps(a.comps), p, n, true);
            return r;
        }
        if ((nm == "texture" || nm == "texture2D") && args.size() == 2u) {
            const Val samp = args[0];
            const Val uv = to_float(args[1]);
            Val uv4 = make_temp_val(GlslBase::Float, 4u);
            emit_op1("MOV", uv4.reg, 0x3u, uv);
            const Val z = make_imm_f(0.0f);
            emit_op1("MOV", uv4.reg, 0xCu, z);
            Val r = make_temp_val(GlslBase::Float, 4u);
            append_str(m_body, "TEX ");
            format_reg(m_body, RegFile::Temp, r.reg);
            append_str(m_body, ".xyzw, ");
            format_reg(m_body, RegFile::Temp, uv4.reg);
            append_str(m_body, ".xyzw, ");
            format_reg(m_body, RegFile::Samp, samp.reg);
            append_str(m_body, ", 2D\n");
            return r;
        }
        if (nm == "texelFetch" && args.size() == 3u) {
            const Val samp = args[0];
            const Val coord = to_int(args[1]);
            const Val lod = to_int(args[2]);
            Val c4 = make_temp_val(GlslBase::Int, 4u);
            emit_op1("MOV", c4.reg, 0x3u, coord);
            const Val zi = make_imm_i(0);
            emit_op1("MOV", c4.reg, 0x4u, zi);
            emit_op1("MOV", c4.reg, 0x8u, lod);
            Val r = make_temp_val(GlslBase::Float, 4u);
            append_str(m_body, "TXF ");
            format_reg(m_body, RegFile::Temp, r.reg);
            append_str(m_body, ".xyzw, ");
            format_reg(m_body, RegFile::Temp, c4.reg);
            append_str(m_body, ".xyzw, ");
            format_reg(m_body, RegFile::Samp, samp.reg);
            append_str(m_body, ", 2D\n");
            return r;
        }
        if (nm == "step" && args.size() == 2u) {
            const Val edge = to_float(args[0]), x = to_float(args[1]);
            const u8 c = (edge.comps >= x.comps) ? edge.comps : x.comps;
            const Val z = make_imm_f(0.0f), o = make_imm_f(1.0f);
            Val m = make_temp_val(GlslBase::Bool, c);
            emit_op2("FSGE", m.reg, mask_for_comps(c), x, edge);
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op3("UCMP", r.reg, mask_for_comps(c), m, o, z);
            return r;
        }
        if (nm == "mod" && args.size() == 2u) {
            const Val x = to_float(args[0]), y = to_float(args[1]);
            const u8 c = (x.comps >= y.comps) ? x.comps : y.comps;
            Val q = make_temp_val(GlslBase::Float, c);
            emit_op2("DIV", q.reg, mask_for_comps(c), x, y);
            emit_op1("FLR", q.reg, mask_for_comps(c), q);
            Val p = make_temp_val(GlslBase::Float, c);
            emit_op2("MUL", p.reg, mask_for_comps(c), q, y);
            Val r = make_temp_val(GlslBase::Float, c);
            emit_op2("ADD", r.reg, mask_for_comps(c), x, p, true);
            return r;
        }

        fail(ErrorCode::NotSupported);
        return make_imm_f(0.0f);
    }
};

} // namespace

Result<VirglTranslatedShader> glsl_to_tgsi(VirglShaderStage stage, StringRef source) noexcept {
    if (source.empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const String pp = preprocess(source);
    const Array<Token> toks = tokenize(pp.as_ref());
    Parser parser(toks);
    parser.parse_program();
    if (!parser.ok()) {
        return parser.error();
    }
    TgsiEmitter emitter(stage, parser.ast());
    return emitter.compile();
}

static String rewrite_generic_slots(StringRef tgsi, const Array<VirglVaryingDecl>& varyings, bool is_vs) noexcept {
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
                    const u32 reg_idx = as<u32>(parse_i32_dec(StringRef(line.data() + reg_start, reg_end - reg_start)));
                    u32 new_slot = 0u;
                    bool found = false;
                    for (const auto& v : varyings) {
                        if (v.reg_index == reg_idx) {
                            new_slot = v.generic_slot;
                            found = true;
                            break;
                        }
                    }
                    if (found) {
                        append_str(out, StringRef(line.data(), gpos + 8u));
                        append_u32(out, new_slot);
                        append_str(out, StringRef(line.data() + slot_end, line.size() - slot_end));
                        if (has_nl) append_char(out, '\n');
                        continue;
                    }
                }
            }
        }
        append_str(out, line);
        if (has_nl) append_char(out, '\n');
    }
    return out;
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
