#include "keel/bare/gpu_hal.h"
#include "keel/bare/arch.h"
#include "keel/memory.h"

namespace keel::bare {

void LiveMmioIo::udelay(u32 usec) const noexcept {
#if defined(KEEL_FREESTANDING)
    const u64 freq = monotonic_freq_hz();
    if (freq > 0u && usec > 0u) {
        const u64 wait_ticks = (freq * as<u64>(usec) + 999999ULL) / 1000000ULL;
        const u64 start = monotonic_ticks();
        while ((monotonic_ticks() - start) < wait_ticks) {
            cpu_relax();
        }
        return;
    }
    for (u32 i = 0u; i < usec * 16u; ++i) {
        cpu_relax();
    }
#else
    keel::discard(usec);
#endif
}

namespace {

// Exact 76 GLES 3.0 entry points provided by `VirglGlEs3Context` and required on every backend.
constexpr StringRef kRequiredGles3Procs[] = {
    "glGetString",
    "glGetError",
    "glGetIntegerv",
    "glGetFramebufferAttachmentParameteriv",
    "glViewport",
    "glScissor",
    "glEnable",
    "glDisable",
    "glClearColor",
    "glClearDepthf",
    "glClearDepth",
    "glClearStencil",
    "glClear",
    "glDepthFunc",
    "glDepthMask",
    "glColorMask",
    "glStencilFunc",
    "glStencilOp",
    "glStencilOpSeparate",
    "glStencilMask",
    "glBlendFuncSeparate",
    "glBlendColor",
    "glBlendEquation",
    "glPixelStorei",
    "glCreateShader",
    "glShaderSource",
    "glCompileShader",
    "glGetShaderiv",
    "glGetShaderInfoLog",
    "glDeleteShader",
    "glCreateProgram",
    "glAttachShader",
    "glLinkProgram",
    "glGetProgramiv",
    "glGetProgramInfoLog",
    "glUseProgram",
    "glDeleteProgram",
    "glGetUniformLocation",
    "glUniform1i",
    "glUniform1f",
    "glUniform2f",
    "glUniform3f",
    "glUniform4f",
    "glUniform4fv",
    "glGenVertexArrays",
    "glBindVertexArray",
    "glDeleteVertexArrays",
    "glGenBuffers",
    "glBindBuffer",
    "glBufferData",
    "glBufferSubData",
    "glDeleteBuffers",
    "glEnableVertexAttribArray",
    "glVertexAttribPointer",
    "glVertexAttribDivisor",
    "glDrawArrays",
    "glDrawArraysInstanced",
    "glDrawElements",
    "glGenTextures",
    "glBindTexture",
    "glActiveTexture",
    "glTexParameteri",
    "glTexImage2D",
    "glTexSubImage2D",
    "glDeleteTextures",
    "glGenFramebuffers",
    "glDeleteFramebuffers",
    "glBindFramebuffer",
    "glFramebufferTexture2D",
    "glCheckFramebufferStatus",
    "glBlitFramebuffer",
    "glGenRenderbuffers",
    "glDeleteRenderbuffers",
    "glBindRenderbuffer",
    "glRenderbufferStorage",
    "glFramebufferRenderbuffer",
};

static_assert(sizeof(kRequiredGles3Procs) / sizeof(kRequiredGles3Procs[0]) == 76u,
              "Expected 76 canonical GLES 3.0 procedures");

} // namespace

void copy_dirty_rect_bgra32(MutByteRef dst,
                            ByteRef src,
                            u32 width,
                            u32 height,
                            u32 pitch_bytes,
                            u32 x,
                            u32 y,
                            u32 w,
                            u32 h) noexcept {
    if (dst.empty() || src.empty() || width == 0u || height == 0u || w == 0u || h == 0u) return;
    if (x >= width || y >= height) return;
    const u32 cw = (x + w > width) ? (width - x) : w;
    const u32 ch = (y + h > height) ? (height - y) : h;
    const usize row_bytes = as<usize>(cw) * 4u;
    const usize col_off = as<usize>(x) * 4u;
    const usize stride = (pitch_bytes >= width * 4u) ? as<usize>(pitch_bytes) : (as<usize>(width) * 4u);
    for (u32 row = 0u; row < ch; ++row) {
        const usize off = as<usize>(y + row) * stride + col_off;
        if (off + row_bytes > dst.size() || off + row_bytes > src.size()) break;
        mem_copy(dst.data() + off, src.data() + off, row_bytes);
    }
}

ArrayRef<StringRef> required_gles3_proc_names() noexcept {
    return ArrayRef<StringRef>(kRequiredGles3Procs,
                               sizeof(kRequiredGles3Procs) / sizeof(kRequiredGles3Procs[0]));
}

bool verify_gles3_proc_table(GlEs3Driver::ProcAddressFn fn,
                             StringRef* out_missing_name) noexcept {
    if (!fn) {
        if (out_missing_name) *out_missing_name = kRequiredGles3Procs[0];
        return false;
    }
    const auto list = required_gles3_proc_names();
    for (usize i = 0u; i < list.size(); ++i) {
        // Every string literal in kRequiredGles3Procs is guaranteed null-terminated.
        if (fn(list[i].data()) == nullptr) {
            if (out_missing_name) *out_missing_name = list[i];
            return false;
        }
    }
    return true;
}

} // namespace keel::bare
