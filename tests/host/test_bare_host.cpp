#include "keel/memory_diag.h"
#include "keel/bare/acpi.h"
#include "keel/bare/elf.h"
#include "keel/bare/fdt.h"
#include "keel/bare/ipc_kernel.h"
#include "keel/bare/kmod.h"
#include "keel/bare/mmu.h"
#include "keel/bare/page_alloc.h"
#include "test_bare_common.h"

namespace {

void push_be32(keel::Array<keel::u8>& buf, keel::u32 v) {
    buf.push_back(keel::as<keel::u8>((v >> 24) & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 16) & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 8) & 0xFFu));
    buf.push_back(keel::as<keel::u8>(v & 0xFFu));
}

void push_le16(keel::Array<keel::u8>& buf, keel::u16 v) {
    buf.push_back(keel::as<keel::u8>(v & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 8) & 0xFFu));
}

void push_le32(keel::Array<keel::u8>& buf, keel::u32 v) {
    buf.push_back(keel::as<keel::u8>(v & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 8) & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 16) & 0xFFu));
    buf.push_back(keel::as<keel::u8>((v >> 24) & 0xFFu));
}

void push_le64(keel::Array<keel::u8>& buf, keel::u64 v) {
    push_le32(buf, keel::as<keel::u32>(v & 0xFFFFFFFFULL));
    push_le32(buf, keel::as<keel::u32>(v >> 32));
}

void push_cstr_padded4(keel::Array<keel::u8>& buf, keel::StringRef s) {
    for (keel::usize i = 0u; i < s.size(); ++i) {
        buf.push_back(keel::as<keel::u8>(s[i]));
    }
    buf.push_back(keel::u8{0});
    while ((buf.size() & 3u) != 0u) {
        buf.push_back(keel::u8{0});
    }
}

void finalize_sdt_checksum(keel::u8* tbl, keel::usize len) {
    tbl[9] = 0u;
    keel::u8 sum = 0u;
    for (keel::usize i = 0u; i < len; ++i) {
        sum = keel::as<keel::u8>(sum + tbl[i]);
    }
    tbl[9] = keel::as<keel::u8>(0u - sum);
}

void test_synthetic_fdt(keel::bare::tests::TestStats& st) {
    keel::Array<keel::u8> strings;
    auto add_str = [&](keel::StringRef s) -> keel::u32 {
        const keel::u32 off = keel::as<keel::u32>(strings.size());
        for (keel::usize i = 0u; i < s.size(); ++i) strings.push_back(keel::as<keel::u8>(s[i]));
        strings.push_back(keel::u8{0});
        return off;
    };
    const keel::u32 s_ac = add_str("#address-cells");
    const keel::u32 s_sc = add_str("#size-cells");
    const keel::u32 s_dt = add_str("device_type");
    const keel::u32 s_compat = add_str("compatible");
    const keel::u32 s_reg = add_str("reg");
    const keel::u32 s_method = add_str("method");
    const keel::u32 s_enable_method = add_str("enable-method");
    const keel::u32 s_release_addr = add_str("cpu-release-addr");

    keel::Array<keel::u8> structs;
    auto prop_u32 = [&](keel::u32 name_off, keel::u32 val) {
        push_be32(structs, 3u);
        push_be32(structs, 4u);
        push_be32(structs, name_off);
        push_be32(structs, val);
    };
    auto prop_str = [&](keel::u32 name_off, keel::StringRef val) {
        push_be32(structs, 3u);
        push_be32(structs, keel::as<keel::u32>(val.size() + 1u));
        push_be32(structs, name_off);
        push_cstr_padded4(structs, val);
    };
    auto prop_reg22 = [&](keel::u64 base, keel::u64 size) {
        push_be32(structs, 3u);
        push_be32(structs, 16u);
        push_be32(structs, s_reg);
        push_be32(structs, keel::as<keel::u32>(base >> 32));
        push_be32(structs, keel::as<keel::u32>(base & 0xFFFFFFFFULL));
        push_be32(structs, keel::as<keel::u32>(size >> 32));
        push_be32(structs, keel::as<keel::u32>(size & 0xFFFFFFFFULL));
    };

    // Root node
    push_be32(structs, 1u); push_cstr_padded4(structs, "");
    prop_u32(s_ac, 2u); prop_u32(s_sc, 2u);

    // /memory@40000000
    push_be32(structs, 1u); push_cstr_padded4(structs, "memory@40000000");
    prop_str(s_dt, "memory");
    prop_reg22(0x40000000ULL, 0x08000000ULL);
    push_be32(structs, 2u);

    // /cpus with 4 cores (#address-cells=1, #size-cells=0)
    push_be32(structs, 1u); push_cstr_padded4(structs, "cpus");
    prop_u32(s_ac, 1u); prop_u32(s_sc, 0u);
    for (keel::u32 c = 0u; c < 4u; ++c) {
        push_be32(structs, 1u); push_cstr_padded4(structs, "cpu");
        prop_str(s_dt, "cpu");
        prop_u32(s_reg, c);
        push_be32(structs, 2u);
    }
    push_be32(structs, 2u);

    // /psci
    push_be32(structs, 1u); push_cstr_padded4(structs, "psci");
    prop_str(s_compat, "arm,psci-1.0");
    prop_str(s_method, "hvc");
    push_be32(structs, 2u);

    // /pl011@9000000
    push_be32(structs, 1u); push_cstr_padded4(structs, "pl011@9000000");
    prop_str(s_compat, "arm,pl011");
    prop_reg22(0x09000000ULL, 0x1000ULL);
    push_be32(structs, 2u);

    // /virtio_mmio@a000000
    push_be32(structs, 1u); push_cstr_padded4(structs, "virtio_mmio@a000000");
    prop_str(s_compat, "virtio,mmio");
    prop_reg22(0x0A000000ULL, 0x200ULL);
    push_be32(structs, 2u);

    // /pcie@10000000
    push_be32(structs, 1u); push_cstr_padded4(structs, "pcie@10000000");
    prop_str(s_compat, "pci-host-ecam-generic");
    prop_reg22(0x4010000000ULL, 0x10000000ULL);
    push_be32(structs, 2u);

    // /intc@8000000 (GICv2: GICD + GICC)
    push_be32(structs, 1u); push_cstr_padded4(structs, "intc@8000000");
    prop_str(s_compat, "arm,cortex-a15-gic");
    push_be32(structs, 3u);
    push_be32(structs, 32u); // 2 * (2 + 2) * 4
    push_be32(structs, s_reg);
    push_be32(structs, 0u); push_be32(structs, 0x08000000u);
    push_be32(structs, 0u); push_be32(structs, 0x00010000u);
    push_be32(structs, 0u); push_be32(structs, 0x08010000u);
    push_be32(structs, 0u); push_be32(structs, 0x00010000u);
    push_be32(structs, 2u);

    push_be32(structs, 2u); // end root
    push_be32(structs, 9u); // FDT_END

    keel::Array<keel::u8> dtb;
    const keel::u32 off_struct = 40u;
    const keel::u32 off_strings = off_struct + keel::as<keel::u32>(structs.size());
    const keel::u32 total = off_strings + keel::as<keel::u32>(strings.size());
    push_be32(dtb, 0xD00DFEEDu);
    push_be32(dtb, total);
    push_be32(dtb, off_struct);
    push_be32(dtb, off_strings);
    push_be32(dtb, 0u); // off_mem_rsvmap
    push_be32(dtb, 17u); // version
    push_be32(dtb, 16u); // last_comp_version
    push_be32(dtb, 0u); // boot_cpuid_phys
    push_be32(dtb, keel::as<keel::u32>(strings.size()));
    push_be32(dtb, keel::as<keel::u32>(structs.size()));
    dtb.append(keel::ByteRef(structs.data(), structs.size()));
    dtb.append(keel::ByteRef(strings.data(), strings.size()));

    const auto res = keel::bare::parse_fdt_summary(keel::ByteRef(dtb.data(), dtb.size()));
    st.check(res.is_ok(), "fdt.parse_ok");
    if (res.is_ok()) {
        const auto& f = res.value();
        st.check(f.ram_range_count == 1u && f.ram_ranges[0].base == 0x40000000ULL &&
                     f.ram_ranges[0].size == 0x08000000ULL, "fdt.ram");
        st.check(f.cpu_count == 4u, "fdt.cpus");
        st.check(f.cpu_mpidrs[0] == 0u && f.cpu_mpidrs[1] == 1u &&
                     f.cpu_mpidrs[2] == 2u && f.cpu_mpidrs[3] == 3u, "fdt.cpu_mpidrs");
        st.check(f.psci_method == keel::bare::PsciMethod::Hvc, "fdt.psci_hvc");
        st.check(f.pl011_base == 0x09000000ULL, "fdt.pl011");
        st.check(f.virtio_mmio_count == 1u && f.virtio_mmio_bases[0] == 0x0A000000ULL, "fdt.virtio");
        st.check(f.pcie_ecam_base == 0x4010000000ULL, "fdt.ecam");
        st.check(f.gicd_base == 0x08000000ULL && f.gicc_base == 0x08010000ULL, "fdt.gicv2");
    }

    // Reject bad magic.
    dtb[0] = 0x00u;
    st.check(keel::bare::parse_fdt_summary(keel::ByteRef(dtb.data(), dtb.size())).is_err(), "fdt.bad_magic");

    // Synthetic Raspberry Pi 4 8GB-style DTB: single /memory@0 node with reg BEFORE device_type,
    // packing 3 RAM banks under #address-cells=2, #size-cells=1.
    keel::Array<keel::u8> rpi_structs;
    auto prop_reg21_triple = [&](keel::u64 b0, keel::u32 s0,
                                 keel::u64 b1, keel::u32 s1,
                                 keel::u64 b2, keel::u32 s2) {
        push_be32(rpi_structs, 3u);
        push_be32(rpi_structs, 36u); // 3 * (2 + 1) * 4
        push_be32(rpi_structs, s_reg);
        push_be32(rpi_structs, keel::as<keel::u32>(b0 >> 32));
        push_be32(rpi_structs, keel::as<keel::u32>(b0 & 0xFFFFFFFFULL));
        push_be32(rpi_structs, s0);
        push_be32(rpi_structs, keel::as<keel::u32>(b1 >> 32));
        push_be32(rpi_structs, keel::as<keel::u32>(b1 & 0xFFFFFFFFULL));
        push_be32(rpi_structs, s1);
        push_be32(rpi_structs, keel::as<keel::u32>(b2 >> 32));
        push_be32(rpi_structs, keel::as<keel::u32>(b2 & 0xFFFFFFFFULL));
        push_be32(rpi_structs, s2);
    };
    auto rpi_prop_u32 = [&](keel::u32 name_off, keel::u32 val) {
        push_be32(rpi_structs, 3u);
        push_be32(rpi_structs, 4u);
        push_be32(rpi_structs, name_off);
        push_be32(rpi_structs, val);
    };
    auto rpi_prop_str = [&](keel::u32 name_off, keel::StringRef val) {
        push_be32(rpi_structs, 3u);
        push_be32(rpi_structs, keel::as<keel::u32>(val.size() + 1u));
        push_be32(rpi_structs, name_off);
        push_cstr_padded4(rpi_structs, val);
    };

    push_be32(rpi_structs, 1u); push_cstr_padded4(rpi_structs, "");
    rpi_prop_u32(s_ac, 2u); rpi_prop_u32(s_sc, 1u);
    push_be32(rpi_structs, 1u); push_cstr_padded4(rpi_structs, "memory@0");
    // Deliberately emit `reg` BEFORE `device_type = "memory"`.
    prop_reg21_triple(0x00000000ULL, 0x3B400000u,
                      0x40000000ULL, 0xBC000000u,
                      0x100000000ULL, 0xF0000000u);
    rpi_prop_str(s_dt, "memory");
    push_be32(rpi_structs, 2u); // end memory@0

    // /cpus with 2 RPi 4-style spin-table cores
    auto rpi_prop_u64 = [&](keel::u32 name_off, keel::u64 val) {
        push_be32(rpi_structs, 3u);
        push_be32(rpi_structs, 8u);
        push_be32(rpi_structs, name_off);
        push_be32(rpi_structs, keel::as<keel::u32>(val >> 32));
        push_be32(rpi_structs, keel::as<keel::u32>(val & 0xFFFFFFFFULL));
    };
    push_be32(rpi_structs, 1u); push_cstr_padded4(rpi_structs, "cpus");
    rpi_prop_u32(s_ac, 1u); rpi_prop_u32(s_sc, 0u);
    push_be32(rpi_structs, 1u); push_cstr_padded4(rpi_structs, "cpu@0");
    rpi_prop_str(s_dt, "cpu");
    rpi_prop_u32(s_reg, 0u);
    rpi_prop_str(s_enable_method, "spin-table");
    rpi_prop_u64(s_release_addr, 0xD8ULL);
    push_be32(rpi_structs, 2u);
    push_be32(rpi_structs, 1u); push_cstr_padded4(rpi_structs, "cpu@1");
    rpi_prop_str(s_dt, "cpu");
    rpi_prop_u32(s_reg, 1u);
    rpi_prop_str(s_enable_method, "spin-table");
    rpi_prop_u64(s_release_addr, 0xE0ULL);
    push_be32(rpi_structs, 2u);
    push_be32(rpi_structs, 2u); // end cpus

    push_be32(rpi_structs, 2u); // end root
    push_be32(rpi_structs, 9u); // FDT_END

    keel::Array<keel::u8> rpi_dtb;
    const keel::u32 rpi_off_struct = 40u;
    const keel::u32 rpi_off_strings = rpi_off_struct + keel::as<keel::u32>(rpi_structs.size());
    const keel::u32 rpi_total = rpi_off_strings + keel::as<keel::u32>(strings.size());
    push_be32(rpi_dtb, 0xD00DFEEDu);
    push_be32(rpi_dtb, rpi_total);
    push_be32(rpi_dtb, rpi_off_struct);
    push_be32(rpi_dtb, rpi_off_strings);
    push_be32(rpi_dtb, 0u);
    push_be32(rpi_dtb, 17u);
    push_be32(rpi_dtb, 16u);
    push_be32(rpi_dtb, 0u);
    push_be32(rpi_dtb, keel::as<keel::u32>(strings.size()));
    push_be32(rpi_dtb, keel::as<keel::u32>(rpi_structs.size()));
    rpi_dtb.append(keel::ByteRef(rpi_structs.data(), rpi_structs.size()));
    rpi_dtb.append(keel::ByteRef(strings.data(), strings.size()));

    const auto rpi_res = keel::bare::parse_fdt_summary(keel::ByteRef(rpi_dtb.data(), rpi_dtb.size()));
    st.check(rpi_res.is_ok(), "fdt.rpi4_parse_ok");
    if (rpi_res.is_ok()) {
        const auto& f = rpi_res.value();
        st.check(f.ram_range_count == 3u, "fdt.rpi4_ram_count");
        if (f.ram_range_count == 3u) {
            st.check(f.ram_ranges[0].base == 0x00000000ULL && f.ram_ranges[0].size == 0x3B400000ULL, "fdt.rpi4_bank0");
            st.check(f.ram_ranges[1].base == 0x40000000ULL && f.ram_ranges[1].size == 0xBC000000ULL, "fdt.rpi4_bank1");
            st.check(f.ram_ranges[2].base == 0x100000000ULL && f.ram_ranges[2].size == 0xF0000000ULL, "fdt.rpi4_bank2");
        }
        st.check(f.cpu_count == 2u, "fdt.rpi4_cpu_count");
        st.check(f.cpu_enable_methods[0] == keel::bare::CpuEnableMethod::SpinTable &&
                     f.cpu_enable_methods[1] == keel::bare::CpuEnableMethod::SpinTable,
                 "fdt.rpi4_spin_table_method");
        st.check(f.cpu_release_addrs[0] == 0xD8ULL && f.cpu_release_addrs[1] == 0xE0ULL,
                 "fdt.rpi4_release_addrs");
    }
    keel::println("[PASS] FDT parser (synthetic DTB + RPi4 multi-bank reg + bounds/magic validation)");
}

void test_synthetic_acpi(keel::bare::tests::TestStats& st) {
    keel::Array<keel::u8> mem;
    mem.resize(4096u, keel::u8{0});

    constexpr keel::u64 kBasePa = 0x100000ULL;
    constexpr keel::usize kRsdpOff = 0u;
    constexpr keel::usize kXsdtOff = 64u;
    constexpr keel::usize kMadtOff = 256u;
    constexpr keel::usize kMcfgOff = 512u;
    constexpr keel::usize kHpetOff = 768u;

    auto write_hdr = [&](keel::usize off, keel::StringRef sig, keel::u32 len) {
        for (keel::usize i = 0u; i < 4u; ++i) mem[off + i] = keel::as<keel::u8>(sig[i]);
        mem[off + 4u] = keel::as<keel::u8>(len & 0xFFu);
        mem[off + 5u] = keel::as<keel::u8>((len >> 8) & 0xFFu);
        mem[off + 6u] = keel::as<keel::u8>((len >> 16) & 0xFFu);
        mem[off + 7u] = keel::as<keel::u8>((len >> 24) & 0xFFu);
    };

    // MADT ("APIC"): 2 Local APICs + 1 IOAPIC
    keel::Array<keel::u8> madt;
    madt.resize(44u, keel::u8{0});
    madt[36] = 0x00u; madt[37] = 0x00u; madt[38] = 0xE0u; madt[39] = 0xFEu;
    // LAPIC 0 enabled
    madt.push_back(0u); madt.push_back(8u); madt.push_back(0u); madt.push_back(0u); push_le32(madt, 1u);
    // LAPIC 1 enabled
    madt.push_back(0u); madt.push_back(8u); madt.push_back(1u); madt.push_back(1u); push_le32(madt, 1u);
    // IOAPIC
    madt.push_back(1u); madt.push_back(12u); madt.push_back(0u); madt.push_back(0u);
    push_le32(madt, 0xFEC00000u); push_le32(madt, 0u);
    keel::mem_copy(mem.data() + kMadtOff, madt.data(), madt.size());
    write_hdr(kMadtOff, "APIC", keel::as<keel::u32>(madt.size()));
    finalize_sdt_checksum(mem.data() + kMadtOff, madt.size());

    // MCFG
    keel::Array<keel::u8> mcfg;
    mcfg.resize(44u, keel::u8{0});
    push_le64(mcfg, 0xB0000000ULL);
    push_le16(mcfg, 0u);
    mcfg.push_back(0u);
    mcfg.push_back(255u);
    push_le32(mcfg, 0u);
    keel::mem_copy(mem.data() + kMcfgOff, mcfg.data(), mcfg.size());
    write_hdr(kMcfgOff, "MCFG", keel::as<keel::u32>(mcfg.size()));
    finalize_sdt_checksum(mem.data() + kMcfgOff, mcfg.size());

    // HPET
    keel::Array<keel::u8> hpet;
    hpet.resize(44u, keel::u8{0});
    hpet[40] = 0u; // System Memory
    push_le64(hpet, 0xFED00000ULL);
    push_le32(hpet, 0u);
    keel::mem_copy(mem.data() + kHpetOff, hpet.data(), hpet.size());
    write_hdr(kHpetOff, "HPET", keel::as<keel::u32>(hpet.size()));
    finalize_sdt_checksum(mem.data() + kHpetOff, hpet.size());

    // XSDT
    keel::Array<keel::u8> xsdt;
    xsdt.resize(36u, keel::u8{0});
    push_le64(xsdt, kBasePa + kMadtOff);
    push_le64(xsdt, kBasePa + kMcfgOff);
    push_le64(xsdt, kBasePa + kHpetOff);
    keel::mem_copy(mem.data() + kXsdtOff, xsdt.data(), xsdt.size());
    write_hdr(kXsdtOff, "XSDT", keel::as<keel::u32>(xsdt.size()));
    finalize_sdt_checksum(mem.data() + kXsdtOff, xsdt.size());

    // RSDP v2
    const keel::StringRef rsdp_sig = "RSD PTR ";
    for (keel::usize i = 0u; i < 8u; ++i) mem[kRsdpOff + i] = keel::as<keel::u8>(rsdp_sig[i]);
    mem[kRsdpOff + 15u] = 2u; // revision 2
    mem[kRsdpOff + 20u] = 36u;
    const keel::u64 xsdt_pa = kBasePa + kXsdtOff;
    for (keel::usize i = 0u; i < 8u; ++i) {
        mem[kRsdpOff + 24u + i] = keel::as<keel::u8>((xsdt_pa >> (i * 8u)) & 0xFFu);
    }
    keel::u8 s1 = 0u;
    for (keel::usize i = 0u; i < 20u; ++i) s1 = keel::as<keel::u8>(s1 + mem[kRsdpOff + i]);
    mem[kRsdpOff + 8u] = keel::as<keel::u8>(0u - s1);
    keel::u8 s2 = 0u;
    for (keel::usize i = 0u; i < 36u; ++i) s2 = keel::as<keel::u8>(s2 + mem[kRsdpOff + i]);
    mem[kRsdpOff + 32u] = keel::as<keel::u8>(0u - s2);

    auto reader = [&](keel::u64 pa, keel::usize len) noexcept -> keel::ByteRef {
        if (pa < kBasePa) return {};
        const keel::usize off = keel::as<keel::usize>(pa - kBasePa);
        if (off >= mem.size() || len > mem.size() - off) return {};
        return keel::ByteRef(mem.data() + off, len);
    };

    const auto res = keel::bare::parse_acpi_tables(kBasePa + kRsdpOff, reader);
    st.check(res.is_ok(), "acpi.parse_ok");
    if (res.is_ok()) {
        const auto& a = res.value();
        st.check(a.cpu_count == 2u, "acpi.cpus");
        st.check(a.lapic_phys == 0xFEE00000ULL, "acpi.lapic");
        st.check(a.ioapic_phys == 0xFEC00000ULL, "acpi.ioapic");
        st.check(a.pcie_ecam_phys == 0xB0000000ULL && a.pcie_bus_end == 255u, "acpi.mcfg");
        st.check(a.hpet_phys == 0xFED00000ULL, "acpi.hpet");
    }

    // Corrupt RSDP checksum.
    mem[kRsdpOff + 9u] ^= 0xFFu;
    st.check(keel::bare::parse_acpi_tables(kBasePa + kRsdpOff, reader).is_err(), "acpi.bad_checksum");
    keel::println("[PASS] ACPI parser (synthetic RSDP/XSDT/MADT/MCFG/HPET + checksum)");
}

void write_le16_at(keel::u8* p, keel::u16 v) {
    p[0] = keel::as<keel::u8>(v & 0xFFu);
    p[1] = keel::as<keel::u8>((v >> 8u) & 0xFFu);
}

void write_le32_at(keel::u8* p, keel::u32 v) {
    p[0] = keel::as<keel::u8>(v & 0xFFu);
    p[1] = keel::as<keel::u8>((v >> 8u) & 0xFFu);
    p[2] = keel::as<keel::u8>((v >> 16u) & 0xFFu);
    p[3] = keel::as<keel::u8>((v >> 24u) & 0xFFu);
}

void write_le64_at(keel::u8* p, keel::u64 v) {
    write_le32_at(p, keel::as<keel::u32>(v & 0xFFFFFFFFULL));
    write_le32_at(p + 4u, keel::as<keel::u32>(v >> 32u));
}

keel::Array<keel::u8> build_synthetic_elf64(keel::u16 machine,
                                            bool wx_seg = false,
                                            bool overlap_wx_page = false,
                                            bool exec_stack = false,
                                            bool use_jmprel = false) {
    using namespace keel;
    using namespace keel::bare;

    Array<u8> img;
    img.resize(0x4000u, u8{0});

    // ELF64 Header (64 bytes)
    u8* eh = img.data();
    eh[0] = 0x7Fu; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = kElfClass64;
    eh[5] = kElfData2Lsb;
    eh[6] = 1u;
    write_le16_at(eh + 16u, kElfTypeDyn);
    write_le16_at(eh + 18u, machine);
    write_le32_at(eh + 20u, 1u);
    write_le64_at(eh + 24u, 0x1000ULL);
    write_le64_at(eh + 32u, 64ULL);   // e_phoff
    write_le16_at(eh + 52u, 64u);     // e_ehsize
    write_le16_at(eh + 54u, 56u);     // e_phentsize
    write_le16_at(eh + 56u, 4u);      // e_phnum (2 LOAD, 1 DYNAMIC, 1 GNU_STACK)

    auto write_phdr = [&](usize idx, u32 type, u32 flags, u64 off, u64 va, u64 fsz, u64 msz, u64 align) {
        u8* p = img.data() + 64u + idx * 56u;
        write_le32_at(p + 0u, type);
        write_le32_at(p + 4u, flags);
        write_le64_at(p + 8u, off);
        write_le64_at(p + 16u, va);
        write_le64_at(p + 24u, va);
        write_le64_at(p + 32u, fsz);
        write_le64_at(p + 40u, msz);
        write_le64_at(p + 48u, align);
    };

    const u32 text_flags = wx_seg ? (kPfR | kPfW | kPfX) : (kPfR | kPfX);
    const u64 data_va = overlap_wx_page ? 0x1800ULL : 0x2000ULL;
    const u64 data_off = overlap_wx_page ? 0x1800ULL : 0x2000ULL;

    write_phdr(0u, kPtLoad, text_flags, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0x1000ULL);
    write_phdr(1u, kPtLoad, kPfR | kPfW, data_off, data_va, 0x1000ULL, 0x1000ULL, 0x1000ULL);
    write_phdr(2u, kPtDynamic, kPfR | kPfW, data_off, data_va, 16u * 12u, 16u * 12u, 8u);
    write_phdr(3u, kPtGnuStack, exec_stack ? (kPfR | kPfW | kPfX) : (kPfR | kPfW), 0u, 0u, 0u, 0u, 16u);

    // Put metadata inside RW segment (offset 0x2000..0x2FFF) when not overlapping.
    const usize meta = as<usize>(data_off);
    // Strtab at +0x200: "\0my_export\0ext_sym\0weak_sym\0"
    const u64 strtab_va = data_va + 0x200ULL;
    const char str_blob[] = "\0my_export\0ext_sym\0weak_sym\0";
    keel::mem_copy(img.data() + meta + 0x200u, str_blob, sizeof(str_blob));

    // Symtab at +0x300 (4 symbols: NULL, my_export(defined global), ext_sym(undef global), weak_sym(undef weak))
    const u64 symtab_va = data_va + 0x300ULL;
    auto write_sym = [&](usize idx, u32 name_off, u8 bind, u16 shndx, u64 value) {
        u8* s = img.data() + meta + 0x300u + idx * 24u;
        write_le32_at(s + 0u, name_off);
        s[4] = as<u8>(bind << 4u);
        write_le16_at(s + 6u, shndx);
        write_le64_at(s + 8u, value);
    };
    write_sym(1u, 1u, kStbGlobal, 1u, 0x1040ULL);   // my_export
    write_sym(2u, 11u, kStbGlobal, kShnUndef, 0u);  // ext_sym
    write_sym(3u, 19u, kStbWeak, kShnUndef, 0u);    // weak_sym

    // SysV hash table at +0x180: nbucket=1, nchain=4
    const u64 hash_va = data_va + 0x180ULL;
    write_le32_at(img.data() + meta + 0x180u, 1u);
    write_le32_at(img.data() + meta + 0x184u, 4u);

    // Relocation entries at +0x400 (3 x 24 bytes: RELATIVE, strong ABS64/64, weak GLOB_DAT/JUMP_SLOT)
    const u64 rel_va = data_va + 0x400ULL;
    const u32 r_rel = (machine == kElfMachineAArch64) ? kRAArch64Relative : kRX86_64Relative;
    const u32 r_abs = (machine == kElfMachineAArch64) ? kRAArch64Abs64 : kRX86_64_64;
    const u32 r_slot = (machine == kElfMachineAArch64) ? kRAArch64JumpSlot : kRX86_64GlobDat;
    auto write_rela = [&](usize idx, u64 r_off, u32 sym_idx, u32 type, i64 addend) {
        u8* r = img.data() + meta + 0x400u + idx * 24u;
        write_le64_at(r + 0u, r_off);
        write_le64_at(r + 8u, (as<u64>(sym_idx) << 32u) | as<u64>(type));
        write_le64_at(r + 16u, keel::bit_cast<u64>(addend));
    };
    write_rela(0u, data_va + 0x500ULL, 0u, r_rel, 0x1020);
    write_rela(1u, data_va + 0x508ULL, 2u, r_abs, 8);
    write_rela(2u, data_va + 0x510ULL, 3u, r_slot, 0);

    // DT_* entries at +0x000
    auto write_dyn = [&](usize idx, i64 tag, u64 val) {
        u8* d = img.data() + meta + idx * 16u;
        write_le64_at(d + 0u, keel::bit_cast<u64>(tag));
        write_le64_at(d + 8u, val);
    };
    usize di = 0u;
    write_dyn(di++, kDtHash, hash_va);
    write_dyn(di++, kDtSymTab, symtab_va);
    write_dyn(di++, kDtSymEnt, 24u);
    write_dyn(di++, kDtStrTab, strtab_va);
    write_dyn(di++, kDtStrSz, sizeof(str_blob));
    if (use_jmprel) {
        write_dyn(di++, kDtJmpRel, rel_va);
        write_dyn(di++, kDtPltRelSz, 72u);
    } else {
        write_dyn(di++, kDtRela, rel_va);
        write_dyn(di++, kDtRelaSz, 72u);
        write_dyn(di++, kDtRelaEnt, 24u);
    }
    write_dyn(di++, kDtNull, 0u);
    return img;
}

bool fake_ed25519_verify(const keel::StaticArray<keel::u8, 32>& pub,
                         keel::ByteRef msg,
                         const keel::StaticArray<keel::u8, 64>& sig) noexcept {
    for (keel::usize i = 0u; i < 32u; ++i) {
        if (sig[i] != pub[i]) return false;
    }
    keel::u64 h = 1469598103934665603ULL;
    for (keel::usize i = 0u; i < msg.size(); ++i) {
        h = (h ^ keel::as<keel::u64>(msg[i])) * 1099511628211ULL;
    }
    keel::u8 exp[8]{};
    write_le64_at(exp, h);
    return keel::mem_cmp(sig.data() + 32u, exp, 8u) == 0;
}

void fake_ed25519_sign(const keel::StaticArray<keel::u8, 32>& seed,
                       keel::ByteRef msg,
                       keel::StaticArray<keel::u8, 64>& out_sig) noexcept {
    out_sig.fill(0u);
    for (keel::usize i = 0u; i < 32u; ++i) {
        out_sig[i] = seed[i];
    }
    keel::u64 h = 1469598103934665603ULL;
    for (keel::usize i = 0u; i < msg.size(); ++i) {
        h = (h ^ keel::as<keel::u64>(msg[i])) * 1099511628211ULL;
    }
    write_le64_at(out_sig.data() + 32u, h);
}

void test_m5_host_subsystems(keel::bare::tests::TestStats& st) {
    using namespace keel;
    using namespace keel::bare;

    // 1. ELF64 parser/validator + relocations + export lookup (x86_64 & AArch64).
    const u16 machines[2] = {kElfMachineX86_64, kElfMachineAArch64};
    for (usize mi = 0u; mi < 2u; ++mi) {
        const u16 mach = machines[mi];
        Array<u8> elf = build_synthetic_elf64(mach, false, false, false, mi == 1u);
        auto parsed_r = parse_elf64_image(elf.as_ref(), mach);
        st.check(parsed_r.is_ok(), "elf64.parse_valid");
        if (parsed_r.is_ok()) {
            const Elf64ParsedImage& p = parsed_r.value();
            st.check(p.span_pages == 2u && p.sym_count == 4u, "elf64.layout_and_syms");

            auto map_vaddr = [&](u64 rel_va, usize len) noexcept -> u8* {
                if (rel_va >= 0x4000ULL || len > 0x4000u - as<usize>(rel_va)) return nullptr;
                return elf.data() + as<usize>(rel_va);
            };
            const u64 bias = 0x100000ULL;
            auto sym_fail = [&](StringRef) noexcept -> void* { return nullptr; };
            st.check(apply_elf64_relocations(p, bias, map_vaddr, sym_fail).is_err(),
                     "elf64.reject_unresolved_strong_sym");

            u64 dummy_ext = 0u;
            auto sym_ok = [&](StringRef name) noexcept -> void* {
                return (name == "ext_sym") ? &dummy_ext : nullptr;
            };
            st.check(apply_elf64_relocations(p, bias, map_vaddr, sym_ok).is_ok(),
                     "elf64.apply_relocs_ok");

            u64 rel_out = 0u, abs_out = 0u, weak_out = 0xFFu;
            mem_copy(&rel_out, elf.data() + 0x2500u, 8u);
            mem_copy(&abs_out, elf.data() + 0x2508u, 8u);
            mem_copy(&weak_out, elf.data() + 0x2510u, 8u);
            st.check(rel_out == bias + 0x1020ULL, "elf64.reloc_relative");
            st.check(abs_out == reinterpret_cast<u64>(&dummy_ext) + 8ULL, "elf64.reloc_abs_strong");
            st.check(weak_out == 0u, "elf64.reloc_weak_zero");

            void* exp_ptr = lookup_elf64_export_symbol(p, bias, "my_export", map_vaddr);
            st.check(reinterpret_cast<u64>(exp_ptr) == bias + 0x1040ULL, "elf64.export_lookup");
            st.check(lookup_elf64_export_symbol(p, bias, "missing", map_vaddr) == nullptr,
                     "elf64.export_missing");
        }
    }

    // Security rejections.
    {
        Array<u8> good = build_synthetic_elf64(kElfMachineX86_64);
        Array<u8> bad_magic = good.clone();
        bad_magic[0] = 0u;
        st.check(parse_elf64_image(bad_magic.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_bad_magic");

        Array<u8> bad_off = good.clone();
        write_le64_at(bad_off.data() + 64u + 8u, 0x90000ULL);
        st.check(parse_elf64_image(bad_off.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_oob_offset");

        Array<u8> bad_ovf = good.clone();
        write_le64_at(bad_ovf.data() + 64u + 40u, Limits<u64>::kMax);
        st.check(parse_elf64_image(bad_ovf.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_memsz_overflow");

        Array<u8> wx = build_synthetic_elf64(kElfMachineX86_64, true, false, false);
        st.check(parse_elf64_image(wx.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_wx_segment");

        Array<u8> overlap = build_synthetic_elf64(kElfMachineX86_64, false, true, false);
        st.check(parse_elf64_image(overlap.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_wx_page_overlap");

        Array<u8> xstack = build_synthetic_elf64(kElfMachineX86_64, false, false, true);
        st.check(parse_elf64_image(xstack.as_ref(), kElfMachineX86_64).is_err(), "elf64.reject_exec_stack");
    }

    // 2. KMODSIG1 signing & fail-closed verification.
    {
        kmod_clear_trusted_keys();
        kmod_set_ed25519_verifier(nullptr);
        Array<u8> raw = build_synthetic_elf64(kElfMachineX86_64);
        StaticArray<u8, 32> key{};
        key.fill(0x3Cu);
        auto signed_r = kmod_sign_image_with(raw.as_ref(), 7u, &fake_ed25519_sign, key);
        st.check(signed_r.is_ok(), "kmod.sign_ok");
        if (signed_r.is_ok()) {
            const auto& blob = signed_r.value();
            st.check(kmod_verify_signed_image(blob.as_ref()).is_err() &&
                         kmod_verify_signed_image(blob.as_ref()).error().code == ErrorCode::VerificationFailed,
                     "kmod.fail_closed_no_verifier");
            kmod_set_ed25519_verifier(&fake_ed25519_verify);
            st.check(kmod_verify_signed_image(blob.as_ref()).is_err() &&
                         kmod_verify_signed_image(blob.as_ref()).error().code == ErrorCode::VerificationFailed,
                     "kmod.fail_closed_no_key");
            st.check(kmod_add_trusted_key(7u, key).is_ok(), "kmod.add_key");
            auto vr = kmod_verify_signed_image(blob.as_ref());
            st.check(vr.is_ok() && vr.value().size() == raw.size(), "kmod.verify_valid");

            Array<u8> flip_byte = blob.clone();
            flip_byte[10] ^= 0x01u;
            st.check(kmod_verify_signed_image(flip_byte.as_ref()).is_err(), "kmod.reject_flipped_elf");

            Array<u8> flip_key = blob.clone();
            flip_key[raw.size() + 8u] ^= 0x01u;
            st.check(kmod_verify_signed_image(flip_key.as_ref()).is_err(), "kmod.reject_flipped_key_id");

            st.check(kmod_verify_signed_image(ByteRef(blob.data(), kKmodSigTrailerBytes - 1u)).is_err(),
                     "kmod.reject_truncated_trailer");
        }
        kmod_clear_trusted_keys();
        kmod_set_ed25519_verifier(nullptr);
    }

    // 3. vm_reserve_range / vm_release_range coalescing recycling.
    {
        const u64 a = vm_reserve_range(4u);
        const u64 b = vm_reserve_range(4u);
        const u64 c = vm_reserve_range(4u);
        st.check(a != 0u && b == a + 4u * kPageSize && c == b + 4u * kPageSize, "vm.reserve_contiguous");
        vm_release_range(b, 4u);
        vm_release_range(a, 4u); // coalesces with b into 8 pages
        const u64 big = vm_reserve_range(8u);
        st.check(big == a, "vm.release_coalesce_reuse");
        vm_release_range(c, 4u);
        vm_release_range(big, 8u);
        const u64 rewound = vm_reserve_range(4u);
        st.check(rewound == a, "vm.cursor_rewound");
        vm_release_range(rewound, 4u);
    }

    // 4. ShmObject & IpcChannel (host heap-backed).
    {
        ipc_kernel_init(nullptr);
        auto s1 = shm_create_or_open("host_shm", 4096u, true);
        auto s2 = shm_create_or_open("host_shm", 4096u, false);
        auto s_too_big = shm_create_or_open("host_shm", 8192u, false);
        st.check(s_too_big.is_err() && s_too_big.error().code == ErrorCode::InvalidArgument,
                 "shm.reject_oversize_reopen");
        st.check(s1.is_ok() && s2.is_ok() && s1.value() == s2.value(), "shm.create_open_same");
        if (s1.is_ok() && s2.is_ok()) {
            const u32 wval = 0x13579BDFu;
            u32 rval = 0u;
            st.check(shm_kernel_write(s1.value(), 16u, ByteRef(reinterpret_cast<const u8*>(&wval), 4u)).is_ok(),
                     "shm.write");
            st.check(shm_kernel_read(s2.value(), 16u, MutByteRef(reinterpret_cast<u8*>(&rval), 4u)).is_ok() &&
                         rval == wval,
                     "shm.read_match");
            st.check(shm_kernel_write(s1.value(), 4094u, ByteRef(reinterpret_cast<const u8*>(&wval), 4u)).is_err(),
                     "shm.reject_oob");
            shm_release(s2.value());
            shm_release(s1.value());
        }
        st.check(shm_active_count() == 0u, "shm.zero_leaks");

        u8 ep0 = 9u, ep1 = 9u, ep2 = 9u;
        auto c0 = ipc_channel_create_or_open("host_ipc", true, ep0);
        auto c1 = ipc_channel_create_or_open("host_ipc", false, ep1);
        auto c2 = ipc_channel_create_or_open("host_ipc", false, ep2);
        st.check(c2.is_err() && c2.error().code == ErrorCode::AlreadyExists, "ipc.reject_third_peer");
        st.check(c0.is_ok() && c1.is_ok() && ep0 == 0u && ep1 == 1u, "ipc.create_open_endpoints");
        if (c0.is_ok() && c1.is_ok()) {
            const u8 msg[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
            u8 rx[16]{};
            auto empty_rr = ipc_channel_recv(c1.value(), ep1, MutByteRef(rx, sizeof(rx)), 0u);
            st.check(empty_rr.is_err() && empty_rr.error().code == ErrorCode::WouldBlock,
                     "ipc.empty_would_block");
            for (usize i = 0u; i < kMaxIpcQueueDepth; ++i) {
                st.check(ipc_channel_send(c0.value(), ep0, ByteRef(msg, sizeof(msg)), 0u).is_ok(), "ipc.fill_queue");
            }
            st.check(ipc_channel_send(c0.value(), ep0, ByteRef(msg, sizeof(msg)), 0u).code == ErrorCode::WouldBlock,
                     "ipc.full_would_block");
            for (usize i = 0u; i < kMaxIpcQueueDepth; ++i) {
                auto rr = ipc_channel_recv(c1.value(), ep1, MutByteRef(rx, sizeof(rx)), 0u);
                st.check(rr.is_ok() && rr.value() == sizeof(msg) && mem_eq(rx, msg, sizeof(msg)), "ipc.drain_match");
            }
            st.check(ipc_channel_send(c1.value(), ep1, ByteRef(msg, 4u), 0u).is_ok(), "ipc.reply_send");
            auto rr2 = ipc_channel_recv(c0.value(), ep0, MutByteRef(rx, sizeof(rx)), 0u);
            st.check(rr2.is_ok() && rr2.value() == 4u, "ipc.reply_recv");
            ipc_channel_close_endpoint(c1.value(), ep1);
            auto eof_rr = ipc_channel_recv(c0.value(), ep0, MutByteRef(rx, sizeof(rx)), 0u);
            st.check(eof_rr.is_err() && eof_rr.error().code == ErrorCode::EndOfFile, "ipc.peer_close_eof");
            ipc_channel_close_endpoint(c0.value(), ep0);
        }
        st.check(ipc_channel_active_count() == 0u, "ipc.zero_leaks");
    }

    keel::println("[PASS] M5 Host subsystems (ELF64 validator/relocs, KMODSIG1, KernelVM recycle, Shm, IPC)");
}

} // namespace

int main() {
    keel::LeakCheckScope leak_check("test_bare_host");

    constexpr keel::usize kPoolPages = 512u;
    constexpr keel::usize kBitmapWords = keel::bare::PageBitmapAllocator::required_bitmap_words(kPoolPages);

    keel::Array<keel::u8> backing;
    backing.resize(kPoolPages * keel::bare::PageBitmapAllocator::kPageSize, keel::u8{0});
    keel::StaticArray<keel::u64, kBitmapWords> bitmap{};

    const keel::u64 raw_addr = keel::as<keel::u64>(reinterpret_cast<keel::usize>(backing.data()));
    const keel::u64 aligned_addr = keel::bare::align_up_page_u64(raw_addr);
    const keel::usize usable_pages = (aligned_addr == raw_addr) ? kPoolPages : (kPoolPages - 1u);

    keel::bare::PageBitmapAllocator pages;
    const keel::Error init_err = pages.init(aligned_addr, usable_pages, bitmap.as_mut_ref());
    if (init_err.is_err()) {
        keel::println("[FAIL] host PageBitmapAllocator::init");
        return 1;
    }

    const keel::i32 base_rc = keel::bare::tests::run_all(pages, nullptr);
    keel::bare::tests::TestStats extra{};
    test_synthetic_fdt(extra);
    test_synthetic_acpi(extra);
    test_m5_host_subsystems(extra);
    return (base_rc == 0 && extra.failed == 0u) ? 0 : 1;
}
