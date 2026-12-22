#include "keel/memory_diag.h"
#include "keel/bare/acpi.h"
#include "keel/bare/fdt.h"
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
    return (base_rc == 0 && extra.failed == 0u) ? 0 : 1;
}
