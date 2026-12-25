#include "keel/bare/mtrr.h"
#include "keel/bare/arch.h"
#include "keel/format.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] constexpr u64 make_phys_addr_mask(u8 phys_addr_bits) noexcept {
    const u8 bits = (phys_addr_bits < 32u) ? 32u : ((phys_addr_bits > 52u) ? 52u : phys_addr_bits);
    const u64 hi = (bits == 64u) ? ~0ULL : ((1ULL << bits) - 1ULL);
    return hi & ~0xFFFULL;
}

[[nodiscard]] constexpr bool is_power_of_two_u64(u64 v) noexcept {
    return v != 0u && (v & (v - 1u)) == 0u;
}

[[nodiscard]] constexpr u64 highest_pow2_le(u64 v) noexcept {
    if (v == 0u) return 0u;
    u64 p = 1ULL;
    while (p <= (v >> 1)) {
        p <<= 1;
    }
    return p;
}

[[nodiscard]] constexpr u64 largest_aligned_pow2_chunk(u64 base, u64 remain) noexcept {
    if (remain < 0x1000ULL) return 0u;
    const u64 align = (base == 0u) ? highest_pow2_le(remain) : (base & (0ULL - base));
    const u64 rem_pow = highest_pow2_le(remain);
    u64 sz = (align < rem_pow) ? align : rem_pow;
    if (sz < 0x1000ULL) return 0u;
    while (!is_power_of_two_u64(sz) || (base & (sz - 1u)) != 0u) {
        sz >>= 1;
    }
    return sz;
}

[[nodiscard]] constexpr MtrrVarRange encode_range(u64 base, u64 size, u8 type, u64 addr_mask) noexcept {
    MtrrVarRange r{};
    r.phys_base_msr = (base & addr_mask) | as<u64>(type);
    const u64 mask = (~(size - 1u)) & addr_mask;
    r.phys_mask_msr = mask | (1ULL << 11);
    return r;
}

[[nodiscard]] bool range_overlaps(u64 a0, u64 a1, u64 b0, u64 b1) noexcept {
    return a0 < b1 && b0 < a1;
}

[[nodiscard]] bool append_split_ranges(MtrrWcPlan& plan,
                                       usize hw_cap,
                                       u64 addr_mask,
                                       u64 start,
                                       u64 end,
                                       u8 type,
                                       bool count_wc) noexcept {
    u64 cur = start;
    while (cur < end) {
        const u64 chunk = largest_aligned_pow2_chunk(cur, end - cur);
        if (chunk < 0x1000ULL || plan.count >= hw_cap || plan.count >= kMaxMtrrVarRanges) {
            return false;
        }
        plan.ranges[plan.count++] = encode_range(cur, chunk, type, addr_mask);
        if (count_wc && type == kMtrrTypeWc) {
            ++plan.added_wc_ranges;
            plan.covered_bytes += chunk;
        }
        cur += chunk;
    }
    return true;
}

[[nodiscard]] bool range_is_completely_covered_by_wc_or_wb(ArrayRef<MtrrVarRange> ranges,
                                                           u8 default_type,
                                                           u64 addr_mask,
                                                           u64 start,
                                                           u64 end) noexcept {
    if (start >= end) return false;
    u64 cur = start;
    while (cur < end) {
        bool hit_ok = (default_type == kMtrrTypeWc || default_type == kMtrrTypeWb);
        u64 next = hit_ok ? end : cur;
        for (usize i = 0u; i < ranges.size(); ++i) {
            const MtrrVarRange& r = ranges[i];
            if (!r.valid()) continue;
            const u64 rb = r.base_addr(addr_mask);
            const u64 rs = r.size_bytes(addr_mask);
            if (rs == 0u || rb > Limits<u64>::kMax - rs) continue;
            const u64 re = rb + rs;
            if (re <= cur || rb >= end) continue;
            if (cur >= rb && cur < re) {
                if (r.type() == kMtrrTypeUc) return false;
                if (r.type() == kMtrrTypeWc || r.type() == kMtrrTypeWb) {
                    hit_ok = true;
                    if (re < next) next = re;
                    else if (next == cur) next = re;
                } else {
                    return false;
                }
            } else if (rb > cur && rb < next) {
                next = rb;
            }
        }
        if (!hit_ok || next <= cur) return false;
        cur = next;
    }
    return true;
}

} // namespace

u8 eval_mtrr_effective_type(ArrayRef<MtrrVarRange> ranges,
                            u8 default_type,
                            u64 phys_addr,
                            u8 phys_addr_bits) noexcept {
    const u64 addr_mask = make_phys_addr_mask(phys_addr_bits);
    bool any = false;
    bool has_uc = false;
    bool has_wt = false;
    bool has_wb = false;
    bool has_wc = false;
    bool has_wp = false;
    u8 single_type = default_type;
    usize hit_count = 0u;

    for (usize i = 0u; i < ranges.size(); ++i) {
        const MtrrVarRange& r = ranges[i];
        if (!r.matches(phys_addr, addr_mask)) continue;
        const u8 t = r.type();
        any = true;
        ++hit_count;
        single_type = t;
        if (t == kMtrrTypeUc) has_uc = true;
        else if (t == kMtrrTypeWt) has_wt = true;
        else if (t == kMtrrTypeWb) has_wb = true;
        else if (t == kMtrrTypeWc) has_wc = true;
        else if (t == kMtrrTypeWp) has_wp = true;
    }

    if (!any) return default_type;
    if (hit_count == 1u) return single_type;
    // Intel SDM Vol. 3A §12.11.4.1 overlap precedence.
    if (has_uc) return kMtrrTypeUc;
    if (has_wt && has_wb && !has_wc && !has_wp) return kMtrrTypeWt;
    if (has_wc && !has_wt && !has_wb && !has_wp) return kMtrrTypeWc;
    if (has_wp && !has_wt && !has_wb && !has_wc) return kMtrrTypeWp;
    if (has_wb && !has_wt && !has_wc && !has_wp) return kMtrrTypeWb;
    return kMtrrTypeUc;
}

Result<MtrrWcPlan> plan_mtrr_wc_ranges(ArrayRef<MtrrVarRange> current_ranges,
                                       u8 default_type,
                                       usize hw_var_count,
                                       u8 phys_addr_bits,
                                       u64 target_base,
                                       u64 target_size) noexcept {
    keel::discard(default_type);
    const usize cap = (hw_var_count < kMaxMtrrVarRanges) ? hw_var_count : kMaxMtrrVarRanges;
    if (cap == 0u || target_size == 0u || (target_base & 0xFFFULL) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 addr_mask = make_phys_addr_mask(phys_addr_bits);
    const u64 aligned_size = (target_size + 0xFFFULL) & ~0xFFFULL;
    if (aligned_size == 0u || target_base > Limits<u64>::kMax - aligned_size) {
        return Error{ErrorCode::Overflow, 0};
    }
    const u64 target_end = target_base + aligned_size;
    if (((target_end - 0x1000ULL) & ~addr_mask) != 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    // Fast path: if the entire target is already WC or WB (PAT(WC) overrides WB -> WC)
    // with zero UC overlap, no MTRR reprogramming is required.
    if (range_is_completely_covered_by_wc_or_wb(current_ranges, default_type, addr_mask, target_base, target_end)) {
        MtrrWcPlan noop{};
        for (usize i = 0u; i < current_ranges.size(); ++i) {
            if (!current_ranges[i].valid()) continue;
            if (noop.count >= cap) return Error{ErrorCode::OutOfRange, 0};
            noop.ranges[noop.count++] = current_ranges[i];
        }
        noop.covered_bytes = aligned_size;
        return noop;
    }

    MtrrWcPlan plan{};
    // Preserve non-overlapping ranges as-is; carve overlapping UC ranges around target.
    for (usize i = 0u; i < current_ranges.size(); ++i) {
        const MtrrVarRange& r = current_ranges[i];
        if (!r.valid()) continue;
        const u64 rb = r.base_addr(addr_mask);
        const u64 rs = r.size_bytes(addr_mask);
        if (rs == 0u || rb > Limits<u64>::kMax - rs) continue;
        const u64 re = rb + rs;

        if (!range_overlaps(rb, re, target_base, target_end)) {
            if (plan.count >= cap) return Error{ErrorCode::OutOfRange, 0};
            plan.ranges[plan.count++] = r;
            continue;
        }
        if (r.type() == kMtrrTypeUc) {
            if (rb < target_base) {
                if (!append_split_ranges(plan, cap, addr_mask, rb, target_base, kMtrrTypeUc, false)) {
                    return Error{ErrorCode::OutOfRange, 0};
                }
            }
            if (re > target_end) {
                if (!append_split_ranges(plan, cap, addr_mask, target_end, re, kMtrrTypeUc, false)) {
                    return Error{ErrorCode::OutOfRange, 0};
                }
            }
            continue;
        }
        // Keep other overlapping ranges (e.g., WB covers RAM; WC already covers part of target).
        if (plan.count >= cap) return Error{ErrorCode::OutOfRange, 0};
        plan.ranges[plan.count++] = r;
    }

    if (!range_is_completely_covered_by_wc_or_wb(ArrayRef<MtrrVarRange>(plan.ranges, plan.count),
                                                 default_type, addr_mask, target_base, target_end)) {
        // Only emit WC sub-ranges for gaps not already covered by a WC range.
        u64 cur = target_base;
        while (cur < target_end) {
            bool already_wc = false;
            u64 next_gap_end = target_end;
            for (usize i = 0u; i < plan.count; ++i) {
                const MtrrVarRange& r = plan.ranges[i];
                if (!r.valid() || r.type() != kMtrrTypeWc) continue;
                const u64 rb = r.base_addr(addr_mask);
                const u64 rs = r.size_bytes(addr_mask);
                if (rs == 0u || rb > Limits<u64>::kMax - rs) continue;
                const u64 re = rb + rs;
                if (cur >= rb && cur < re) {
                    already_wc = true;
                    cur = (re < target_end) ? re : target_end;
                    break;
                }
                if (rb > cur && rb < next_gap_end) {
                    next_gap_end = rb;
                }
            }
            if (already_wc) continue;
            if (!append_split_ranges(plan, cap, addr_mask, cur, next_gap_end, kMtrrTypeWc, true)) {
                return Error{ErrorCode::OutOfRange, 0};
            }
            cur = next_gap_end;
        }
    }

    // Verify no UC or WB conflicts defeat WC across sampled sub-boundaries of target.
    const u64 verify_step = 0x1000ULL;
    const u64 total_pages = aligned_size / verify_step;
    const u64 stride = (total_pages > 64u) ? (aligned_size / 64u) : verify_step;
    const u64 aligned_stride = (stride + 0xFFFULL) & ~0xFFFULL;
    for (u64 addr = target_base; addr < target_end; addr += aligned_stride) {
        const u8 eff = eval_mtrr_effective_type(
            ArrayRef<MtrrVarRange>(plan.ranges, plan.count), default_type, addr, phys_addr_bits);
        if (eff != kMtrrTypeWc && eff != kMtrrTypeWb) {
            return Error{ErrorCode::NotSupported, 0};
        }
    }
    return plan;
}

#if defined(KEEL_FREESTANDING) && (defined(__x86_64__) || defined(_M_X64))

namespace {

constexpr u32 kMsrMtrrCap = 0x000000FEu;
constexpr u32 kMsrMtrrDefType = 0x000002FFu;
constexpr u32 kMsrMtrrPhysBase0 = 0x00000200u;

constinit bool g_mtrr_plan_ready = false;
constinit u64 g_mtrr_def_type = 0u;
constinit usize g_mtrr_hw_vcnt = 0u;
constinit MtrrVarRange g_mtrr_target[kMaxMtrrVarRanges]{};

[[nodiscard]] u64 mtrr_rdmsr(u32 msr) noexcept {
    u32 lo = 0u;
    u32 hi = 0u;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

void mtrr_wrmsr(u32 msr, u64 val) noexcept {
    const u32 lo = as<u32>(val & 0xFFFFFFFFULL);
    const u32 hi = as<u32>(val >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

void mtrr_cpuid(u32 leaf, u32 subleaf, u32& eax, u32& ebx, u32& ecx, u32& edx) noexcept {
    asm volatile("cpuid"
                 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(leaf), "c"(subleaf));
}

[[nodiscard]] u8 query_phys_addr_bits() noexcept {
    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    mtrr_cpuid(0x80000000u, 0u, eax, ebx, ecx, edx);
    if (eax >= 0x80000008u) {
        mtrr_cpuid(0x80000008u, 0u, eax, ebx, ecx, edx);
        const u8 bits = as<u8>(eax & 0xFFu);
        if (bits >= 32u && bits <= 52u) return bits;
    }
    return 36u;
}

// Intel SDM Vol. 3A §12.11.7.2 MTRR update sequence (zero heap allocations).
void apply_mtrr_table_hw(const MtrrVarRange* ranges, usize hw_vcnt, u64 def_type) noexcept {
    u64 rflags = 0u;
    asm volatile("pushfq; popq %0; cli" : "=r"(rflags) : : "memory");

    // Step 1-2: Disable caching (CD=1, NW=0) and flush caches before touching CR4/CR3/MSRs.
    u64 cr0 = 0u;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    const u64 cr0_cd = (cr0 | (1ULL << 30)) & ~(1ULL << 29);
    asm volatile("mov %0, %%cr0\n wbinvd" : : "r"(cr0_cd) : "memory");

    // Step 3: Flush all TLBs (clear CR4.PGE if enabled, otherwise explicitly reload CR3).
    u64 cr4 = 0u;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    const u64 cr4_no_pge = cr4 & ~(1ULL << 7);
    if (cr4_no_pge != cr4) {
        asm volatile("mov %0, %%cr4" : : "r"(cr4_no_pge) : "memory");
    } else {
        u64 cr3_pre = 0u;
        asm volatile("mov %%cr3, %0\n mov %0, %%cr3" : "=&r"(cr3_pre) : : "memory");
    }

    // Step 4: Disable MTRRs (IA32_MTRR_DEF_TYPE.E = 0).
    const u64 saved_def = mtrr_rdmsr(kMsrMtrrDefType);
    mtrr_wrmsr(kMsrMtrrDefType, saved_def & ~(1ULL << 11));

    // Step 5: Program variable MTRR PHYSBASEn / PHYSMASKn pairs.
    for (usize i = 0u; i < hw_vcnt; ++i) {
        const u32 base_msr = kMsrMtrrPhysBase0 + as<u32>(i * 2u);
        mtrr_wrmsr(base_msr, ranges[i].phys_base_msr);
        mtrr_wrmsr(base_msr + 1u, ranges[i].phys_mask_msr);
    }

    // Step 6: Flush caches and TLBs before re-enabling MTRRs.
    u64 cr3 = 0u;
    asm volatile(
        "wbinvd\n"
        "mov %%cr3, %0\n"
        "mov %0, %%cr3\n"
        : "=&r"(cr3)
        :
        : "memory"
    );

    // Step 7: Re-enable MTRRs (def_type carries E=1).
    mtrr_wrmsr(kMsrMtrrDefType, def_type);

    // Step 8: Restore CR0, CR4 (including PGE if previously set), and RFLAGS.
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    if (cr4_no_pge != cr4) {
        asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    }

    if ((rflags & (1ULL << 9)) != 0u) {
        asm volatile("sti" : : : "memory");
    }
}

void log_mtrr_line(u64 fb_phys, u64 fb_size, StringRef mode, usize range_count) noexcept {
    char buf[160]{};
    const usize n = format_buf(buf, sizeof(buf),
                               "[KEEL-BARE] MTRR: fb=0x{:x} size={} mode={} ranges={}\n",
                               fb_phys, fb_size, mode, range_count);
    console_write(StringRef(buf, n));
}

} // namespace

void x86_64_init_mtrr_wc_bsp(u64 fb_phys, u64 fb_size) noexcept {
    if (fb_phys == 0u || fb_size == 0u) return;

    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    mtrr_cpuid(1u, 0u, eax, ebx, ecx, edx);
    if ((edx & (1u << 12)) == 0u) {
        log_mtrr_line(fb_phys, fb_size, "PAT-only", 0u);
        return;
    }

    const u64 cap = mtrr_rdmsr(kMsrMtrrCap);
    const usize vcnt = as<usize>(cap & 0xFFu);
    const bool has_wc = (cap & (1ULL << 10)) != 0u;
    const u64 def_type_msr = mtrr_rdmsr(kMsrMtrrDefType);
    const bool mtrr_enabled = (def_type_msr & (1ULL << 11)) != 0u;
    if (!has_wc || !mtrr_enabled || vcnt == 0u) {
        log_mtrr_line(fb_phys, fb_size, "PAT-only", 0u);
        return;
    }

    const usize clamped_vcnt = (vcnt < kMaxMtrrVarRanges) ? vcnt : kMaxMtrrVarRanges;
    MtrrVarRange current[kMaxMtrrVarRanges]{};
    for (usize i = 0u; i < clamped_vcnt; ++i) {
        const u32 base_msr = kMsrMtrrPhysBase0 + as<u32>(i * 2u);
        current[i].phys_base_msr = mtrr_rdmsr(base_msr);
        current[i].phys_mask_msr = mtrr_rdmsr(base_msr + 1u);
    }

    const u8 def_type = as<u8>(def_type_msr & 0xFFu);
    const u8 phys_bits = query_phys_addr_bits();
    const u64 aligned_base = fb_phys & ~0xFFFULL;
    const u64 end_raw = (fb_size > Limits<u64>::kMax - fb_phys) ? Limits<u64>::kMax : (fb_phys + fb_size);
    const u64 aligned_end = (end_raw + 0xFFFULL) & ~0xFFFULL;
    if (aligned_end <= aligned_base) {
        log_mtrr_line(fb_phys, fb_size, "PAT-only", 0u);
        return;
    }

    auto plan_r = plan_mtrr_wc_ranges(
        ArrayRef<MtrrVarRange>(current, clamped_vcnt),
        def_type,
        clamped_vcnt,
        phys_bits,
        aligned_base,
        aligned_end - aligned_base
    );
    if (plan_r.is_err()) {
        log_mtrr_line(fb_phys, fb_size, "PAT-only", 0u);
        return;
    }

    const MtrrWcPlan& plan = plan_r.value();
    mem_zero(g_mtrr_target, sizeof(g_mtrr_target));
    for (usize i = 0u; i < plan.count; ++i) {
        g_mtrr_target[i] = plan.ranges[i];
    }
    g_mtrr_hw_vcnt = clamped_vcnt;
    g_mtrr_def_type = def_type_msr;
    g_mtrr_plan_ready = true;

    apply_mtrr_table_hw(g_mtrr_target, g_mtrr_hw_vcnt, g_mtrr_def_type);
    log_mtrr_line(aligned_base, aligned_end - aligned_base, "WC", plan.count);
}

void x86_64_apply_mtrr_ap() noexcept {
    if (!g_mtrr_plan_ready || g_mtrr_hw_vcnt == 0u) return;
    apply_mtrr_table_hw(g_mtrr_target, g_mtrr_hw_vcnt, g_mtrr_def_type);
}

#endif // KEEL_FREESTANDING && x86_64

} // namespace keel::bare
