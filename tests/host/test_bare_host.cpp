#include "keel/memory_diag.h"
#include "keel/bare/acpi.h"
#include "keel/bare/amd_display.h"
#include "keel/bare/board.h"
#include "keel/bare/dma.h"
#include "keel/bare/edid.h"
#include "keel/bare/elf.h"
#include "keel/bare/fb_console.h"
#include "keel/bare/fb_console_font.h"
#include "keel/bare/fdt.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/gpu_ir.h"
#include "keel/bare/hda_audio.h"
#include "keel/bare/hda_codec.h"
#include "keel/bare/i2c_hid.h"
#include "keel/bare/intel_gpu.h"
#include "keel/bare/ipc_kernel.h"
#include "keel/bare/kmod.h"
#include "keel/bare/laptop_power.h"
#include "keel/bare/mmu.h"
#include "keel/bare/mtrr.h"
#include "keel/bare/nic_drivers.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/ps2_kbd.h"
#include "keel/bare/ramfb.h"
#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/bare/rpi_gpu.h"
#include "keel/bare/storage_drivers.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_audio.h"
#include "keel/bare/usb_audio_card.h"
#include "keel/bare/usb_hid.h"
#include "keel/bare/usb_msc.h"
#include "keel/bare/usb_net.h"
#include "keel/bare/virtio_gpu.h"
#include "keel/bare/virgl_gles3.h"
#include "keel/bare/xhci.h"
#include "keel/bare/xhci_controller_profile.h"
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

    // /fw-cfg@9020000
    push_be32(structs, 1u); push_cstr_padded4(structs, "fw-cfg@9020000");
    prop_str(s_compat, "qemu,fw-cfg-mmio");
    prop_reg22(0x09020000ULL, 0x18ULL);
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
        st.check(f.fw_cfg_base == 0x09020000ULL, "fdt.fw_cfg");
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
    // Synthetic RISC-V virt + AIA (IMSIC + PLIC + ns16550a + sifive,test0 + timebase-frequency) DTB.
    const keel::u32 s_tb = add_str("timebase-frequency");
    const keel::u32 s_phandle = add_str("phandle");
    const keel::u32 s_num_ids = add_str("riscv,num-ids");
    const keel::u32 s_isa = add_str("riscv,isa");
    const keel::u32 s_irq_ext = add_str("interrupts-extended");

    keel::Array<keel::u8> rv_structs;
    auto rv_prop_u32 = [&](keel::u32 name_off, keel::u32 val) {
        push_be32(rv_structs, 3u);
        push_be32(rv_structs, 4u);
        push_be32(rv_structs, name_off);
        push_be32(rv_structs, val);
    };
    auto rv_prop_str = [&](keel::u32 name_off, keel::StringRef val) {
        push_be32(rv_structs, 3u);
        push_be32(rv_structs, keel::as<keel::u32>(val.size() + 1u));
        push_be32(rv_structs, name_off);
        push_cstr_padded4(rv_structs, val);
    };
    auto rv_prop_reg22 = [&](keel::u64 base, keel::u64 size) {
        push_be32(rv_structs, 3u);
        push_be32(rv_structs, 16u);
        push_be32(rv_structs, s_reg);
        push_be32(rv_structs, keel::as<keel::u32>(base >> 32));
        push_be32(rv_structs, keel::as<keel::u32>(base & 0xFFFFFFFFULL));
        push_be32(rv_structs, keel::as<keel::u32>(size >> 32));
        push_be32(rv_structs, keel::as<keel::u32>(size & 0xFFFFFFFFULL));
    };

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "");
    rv_prop_u32(s_ac, 2u); rv_prop_u32(s_sc, 2u);
    rv_prop_str(s_compat, "riscv-virtio");

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "cpus");
    rv_prop_u32(s_ac, 1u); rv_prop_u32(s_sc, 0u);
    rv_prop_u32(s_tb, 10000000u);
    for (keel::u32 c = 0u; c < 2u; ++c) {
        push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "cpu");
        rv_prop_str(s_dt, "cpu");
        rv_prop_u32(s_reg, c);
        rv_prop_str(s_isa, "rv64imafdc_zicntr_svpbmt_sstc");
        push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "interrupt-controller");
        rv_prop_str(s_compat, "riscv,cpu-intc");
        rv_prop_u32(s_phandle, 10u + c);
        push_be32(rv_structs, 2u);
        push_be32(rv_structs, 2u);
    }
    push_be32(rv_structs, 2u);

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "serial@10000000");
    rv_prop_str(s_compat, "ns16550a");
    rv_prop_reg22(0x10000000ULL, 0x100ULL);
    push_be32(rv_structs, 2u);

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "syscon@100000");
    rv_prop_str(s_compat, "sifive,test0");
    rv_prop_reg22(0x100000ULL, 0x1000ULL);
    push_be32(rv_structs, 2u);

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "plic@c000000");
    rv_prop_str(s_compat, "sifive,plic-1.0.0");
    rv_prop_reg22(0x0C000000ULL, 0x4000000ULL);
    push_be32(rv_structs, 2u);

    // M-mode IMSIC (irq_id = 11) must be ignored in favor of S-mode IMSIC (irq_id = 9).
    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "imsics@24000000");
    rv_prop_str(s_compat, "riscv,imsics");
    rv_prop_reg22(0x24000000ULL, 0x2000ULL);
    rv_prop_u32(s_num_ids, 255u);
    push_be32(rv_structs, 3u); push_be32(rv_structs, 16u); push_be32(rv_structs, s_irq_ext);
    push_be32(rv_structs, 11u); push_be32(rv_structs, 11u);
    push_be32(rv_structs, 10u); push_be32(rv_structs, 11u);
    push_be32(rv_structs, 2u);

    push_be32(rv_structs, 1u); push_cstr_padded4(rv_structs, "imsics@28000000");
    rv_prop_str(s_compat, "riscv,imsics");
    rv_prop_reg22(0x28000000ULL, 0x2000ULL);
    rv_prop_u32(s_num_ids, 255u);
    push_be32(rv_structs, 3u); push_be32(rv_structs, 16u); push_be32(rv_structs, s_irq_ext);
    push_be32(rv_structs, 11u); push_be32(rv_structs, 9u);
    push_be32(rv_structs, 10u); push_be32(rv_structs, 9u);
    push_be32(rv_structs, 2u);

    push_be32(rv_structs, 2u);
    push_be32(rv_structs, 9u);

    keel::Array<keel::u8> rv_dtb;
    const keel::u32 rv_off_struct = 40u;
    const keel::u32 rv_off_strings = rv_off_struct + keel::as<keel::u32>(rv_structs.size());
    const keel::u32 rv_total = rv_off_strings + keel::as<keel::u32>(strings.size());
    push_be32(rv_dtb, 0xD00DFEEDu);
    push_be32(rv_dtb, rv_total);
    push_be32(rv_dtb, rv_off_struct);
    push_be32(rv_dtb, rv_off_strings);
    push_be32(rv_dtb, 0u);
    push_be32(rv_dtb, 17u);
    push_be32(rv_dtb, 16u);
    push_be32(rv_dtb, 0u);
    push_be32(rv_dtb, keel::as<keel::u32>(strings.size()));
    push_be32(rv_dtb, keel::as<keel::u32>(rv_structs.size()));
    rv_dtb.append(keel::ByteRef(rv_structs.data(), rv_structs.size()));
    rv_dtb.append(keel::ByteRef(strings.data(), strings.size()));

    const auto rv_res = keel::bare::parse_fdt_summary(keel::ByteRef(rv_dtb.data(), rv_dtb.size()));
    st.check(rv_res.is_ok(), "fdt.rv_parse_ok");
    if (rv_res.is_ok()) {
        const auto& f = rv_res.value();
        st.check(f.timebase_freq_hz == 10000000ULL, "fdt.rv_timebase");
        st.check(f.ns16550a_base == 0x10000000ULL, "fdt.rv_uart");
        st.check(f.sifive_test_base == 0x100000ULL, "fdt.rv_sifive_test");
        st.check(f.plic_base == 0x0C000000ULL, "fdt.rv_plic");
        st.check(f.imsic_s_base == 0x28000000ULL && f.imsic_s_num_ids == 255u, "fdt.rv_imsic_s");
        st.check(f.cpu_intc_phandles[0] == 10u && f.cpu_intc_phandles[1] == 11u, "fdt.rv_cpu_phandles");
        st.check(f.imsic_s_hart_count == 2u && f.imsic_s_intc_phandles[0] == 11u &&
                     f.imsic_s_intc_phandles[1] == 10u,
                 "fdt.rv_imsic_hart_map");
        st.check(f.riscv_has_svpbmt, "fdt.rv_svpbmt");
    }

    // Synthetic LoongArch64 virt (pch-pic + pch-msi + ged syscon + /chosen rng-seed) DTB.
    const keel::u32 s_msi_base = add_str("loongson,msi-base-vec");
    const keel::u32 s_msi_num = add_str("loongson,msi-num-vecs");
    const keel::u32 s_rng = add_str("rng-seed");

    keel::Array<keel::u8> la_structs;
    auto la_prop_u32 = [&](keel::u32 name_off, keel::u32 val) {
        push_be32(la_structs, 3u);
        push_be32(la_structs, 4u);
        push_be32(la_structs, name_off);
        push_be32(la_structs, val);
    };
    auto la_prop_str = [&](keel::u32 name_off, keel::StringRef val) {
        push_be32(la_structs, 3u);
        push_be32(la_structs, keel::as<keel::u32>(val.size() + 1u));
        push_be32(la_structs, name_off);
        push_cstr_padded4(la_structs, val);
    };
    auto la_prop_reg22 = [&](keel::u64 base, keel::u64 size) {
        push_be32(la_structs, 3u);
        push_be32(la_structs, 16u);
        push_be32(la_structs, s_reg);
        push_be32(la_structs, keel::as<keel::u32>(base >> 32));
        push_be32(la_structs, keel::as<keel::u32>(base & 0xFFFFFFFFULL));
        push_be32(la_structs, keel::as<keel::u32>(size >> 32));
        push_be32(la_structs, keel::as<keel::u32>(size & 0xFFFFFFFFULL));
    };

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "");
    la_prop_u32(s_ac, 2u); la_prop_u32(s_sc, 2u);
    la_prop_str(s_compat, "linux,dummy-loongson3");

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "ged@100e001c");
    la_prop_str(s_compat, "syscon");
    la_prop_reg22(0x100E001CULL, 0x3ULL);
    push_be32(la_structs, 2u);

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "serial@1fe001e0");
    la_prop_str(s_compat, "ns16550a");
    la_prop_reg22(0x1FE001E0ULL, 0x100ULL);
    push_be32(la_structs, 2u);

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "platic@10000000");
    la_prop_str(s_compat, "loongson,pch-pic-1.0");
    la_prop_reg22(0x10000000ULL, 0x400ULL);
    push_be32(la_structs, 2u);

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "msi@2ff00000");
    la_prop_str(s_compat, "loongson,pch-msi-1.0");
    la_prop_reg22(0x2FF00000ULL, 0x8ULL);
    la_prop_u32(s_msi_base, 0x20u);
    la_prop_u32(s_msi_num, 0xE0u);
    push_be32(la_structs, 2u);

    push_be32(la_structs, 1u); push_cstr_padded4(la_structs, "chosen");
    push_be32(la_structs, 3u); push_be32(la_structs, 32u); push_be32(la_structs, s_rng);
    for (keel::u32 i = 0u; i < 8u; ++i) push_be32(la_structs, 0x11223344u + i);
    push_be32(la_structs, 2u);

    push_be32(la_structs, 2u);
    push_be32(la_structs, 9u);

    keel::Array<keel::u8> la_dtb;
    const keel::u32 la_off_struct = 40u;
    const keel::u32 la_off_strings = la_off_struct + keel::as<keel::u32>(la_structs.size());
    const keel::u32 la_total = la_off_strings + keel::as<keel::u32>(strings.size());
    push_be32(la_dtb, 0xD00DFEEDu);
    push_be32(la_dtb, la_total);
    push_be32(la_dtb, la_off_struct);
    push_be32(la_dtb, la_off_strings);
    push_be32(la_dtb, 0u);
    push_be32(la_dtb, 17u);
    push_be32(la_dtb, 16u);
    push_be32(la_dtb, 0u);
    push_be32(la_dtb, keel::as<keel::u32>(strings.size()));
    push_be32(la_dtb, keel::as<keel::u32>(la_structs.size()));
    la_dtb.append(keel::ByteRef(la_structs.data(), la_structs.size()));
    la_dtb.append(keel::ByteRef(strings.data(), strings.size()));

    const auto la_res = keel::bare::parse_fdt_summary(keel::ByteRef(la_dtb.data(), la_dtb.size()));
    st.check(la_res.is_ok(), "fdt.la_parse_ok");
    if (la_res.is_ok()) {
        const auto& f = la_res.value();
        st.check(f.ged_poweroff_base == 0x100E001CULL, "fdt.la_ged");
        st.check(f.ns16550a_base == 0x1FE001E0ULL, "fdt.la_uart");
        st.check(f.pch_pic_base == 0x10000000ULL, "fdt.la_pch_pic");
        st.check(f.pch_msi_base == 0x2FF00000ULL && f.pch_msi_base_vec == 0x20u &&
                     f.pch_msi_num_vecs == 0xE0u, "fdt.la_pch_msi");
        st.check(f.has_rng_seed && f.rng_seed[0] == 0x11u, "fdt.la_rng_seed");
    }

    // Synthetic RPi 5 (BCM2712) + Rockchip RK3588 / Mali Valhall CSF DTB.
    keel::Array<keel::u8> gpu_structs;
    auto gpu_prop_u32 = [&](keel::u32 name_off, keel::u32 val) {
        push_be32(gpu_structs, 3u);
        push_be32(gpu_structs, 4u);
        push_be32(gpu_structs, name_off);
        push_be32(gpu_structs, val);
    };
    auto gpu_prop_str = [&](keel::u32 name_off, keel::StringRef val) {
        push_be32(gpu_structs, 3u);
        push_be32(gpu_structs, keel::as<keel::u32>(val.size() + 1u));
        push_be32(gpu_structs, name_off);
        push_cstr_padded4(gpu_structs, val);
    };
    auto gpu_prop_reg22 = [&](keel::u64 base, keel::u64 size) {
        push_be32(gpu_structs, 3u);
        push_be32(gpu_structs, 16u);
        push_be32(gpu_structs, s_reg);
        push_be32(gpu_structs, keel::as<keel::u32>(base >> 32));
        push_be32(gpu_structs, keel::as<keel::u32>(base & 0xFFFFFFFFULL));
        push_be32(gpu_structs, keel::as<keel::u32>(size >> 32));
        push_be32(gpu_structs, keel::as<keel::u32>(size & 0xFFFFFFFFULL));
    };
    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "");
    gpu_prop_u32(s_ac, 2u); gpu_prop_u32(s_sc, 2u);
    gpu_prop_str(s_compat, "raspberrypi,5-model-b");

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "mailbox@107c013880");
    gpu_prop_str(s_compat, "brcm,bcm2711-mbox");
    gpu_prop_reg22(0x107C013880ULL, 0x40ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "hvs@107c580000");
    gpu_prop_str(s_compat, "brcm,bcm2712-hvs");
    gpu_prop_reg22(0x107C580000ULL, 0x10000ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "pixelvalve@107c412000");
    gpu_prop_str(s_compat, "brcm,bcm2712-pixelvalve0");
    gpu_prop_reg22(0x107C412000ULL, 0x100ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "v3d@1002000000");
    gpu_prop_str(s_compat, "brcm,bcm2712-v3d");
    push_be32(gpu_structs, 3u); push_be32(gpu_structs, 32u); push_be32(gpu_structs, s_reg);
    push_be32(gpu_structs, 0x10u); push_be32(gpu_structs, 0x02000000u);
    push_be32(gpu_structs, 0x00u); push_be32(gpu_structs, 0x00004000u);
    push_be32(gpu_structs, 0x10u); push_be32(gpu_structs, 0x02008000u);
    push_be32(gpu_structs, 0x00u); push_be32(gpu_structs, 0x00004000u);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "vop@fdd90000");
    gpu_prop_str(s_compat, "rockchip,rk3588-vop");
    gpu_prop_reg22(0xFDD90000ULL, 0x4000ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "pmu@fd8d0000");
    gpu_prop_str(s_compat, "rockchip,rk3588-pmu");
    gpu_prop_reg22(0xFD8D0000ULL, 0x1000ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "cru@fd7c0000");
    gpu_prop_str(s_compat, "rockchip,rk3588-cru");
    gpu_prop_reg22(0xFD7C0000ULL, 0x4000ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 1u); push_cstr_padded4(gpu_structs, "gpu@fb000000");
    gpu_prop_str(s_compat, "arm,mali-valhall-csf");
    gpu_prop_reg22(0xFB000000ULL, 0x200000ULL);
    push_be32(gpu_structs, 2u);

    push_be32(gpu_structs, 2u);
    push_be32(gpu_structs, 9u);

    keel::Array<keel::u8> gpu_dtb;
    const keel::u32 gpu_off_struct = 40u;
    const keel::u32 gpu_off_strings = gpu_off_struct + keel::as<keel::u32>(gpu_structs.size());
    const keel::u32 gpu_total = gpu_off_strings + keel::as<keel::u32>(strings.size());
    push_be32(gpu_dtb, 0xD00DFEEDu);
    push_be32(gpu_dtb, gpu_total);
    push_be32(gpu_dtb, gpu_off_struct);
    push_be32(gpu_dtb, gpu_off_strings);
    push_be32(gpu_dtb, 0u);
    push_be32(gpu_dtb, 17u);
    push_be32(gpu_dtb, 16u);
    push_be32(gpu_dtb, 0u);
    push_be32(gpu_dtb, keel::as<keel::u32>(strings.size()));
    push_be32(gpu_dtb, keel::as<keel::u32>(gpu_structs.size()));
    gpu_dtb.append(keel::ByteRef(gpu_structs.data(), gpu_structs.size()));
    gpu_dtb.append(keel::ByteRef(strings.data(), strings.size()));

    const auto gpu_res = keel::bare::parse_fdt_summary(keel::ByteRef(gpu_dtb.data(), gpu_dtb.size()));
    st.check(gpu_res.is_ok(), "fdt.gpu_parse_ok");
    if (gpu_res.is_ok()) {
        const auto& f = gpu_res.value();
        st.check(f.bcm_mbox_base == 0x107C013880ULL, "fdt.bcm_mbox");
        st.check(f.bcm_hvs_base == 0x107C580000ULL && f.bcm_is_2712, "fdt.bcm_hvs_2712");
        st.check(f.bcm_pv_count == 1u && f.bcm_pv_bases[0] == 0x107C412000ULL, "fdt.bcm_pv");
        st.check(f.bcm_v3d_hub_base == 0x1002000000ULL && f.bcm_v3d_core_base == 0x1002008000ULL, "fdt.bcm_v3d_banks");
        st.check(f.rk_vop2_base == 0xFDD90000ULL && f.rk_is_3588, "fdt.rk_vop2");
        st.check(f.rk_pmu_base == 0xFD8D0000ULL && f.rk_cru_base == 0xFD7C0000ULL, "fdt.rk_pmu_cru");
        st.check(f.mali_gpu_base == 0xFB000000ULL && f.mali_is_valhall_csf, "fdt.mali_csf");
    }

    keel::println("[PASS] FDT parser (synthetic DTB + RPi4/5 + RK3588/Mali + RISC-V AIA/PLIC + LoongArch64 + bounds/magic validation)");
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
    constexpr keel::usize kFadtOff = 1024u;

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

    // FADT ("FACP") with RESET_REG_SUP (bit 10) -> SystemIO port 0xCF9, ResetValue = 0x06
    keel::Array<keel::u8> fadt;
    fadt.resize(132u, keel::u8{0});
    fadt[112] = 0x00u; fadt[113] = 0x04u; // bit 10 = RESET_REG_SUP
    fadt[116] = 1u;   // AddressSpaceID = SystemIO
    fadt[117] = 8u;   // RegisterBitWidth = 8
    fadt[118] = 0u;   // RegisterBitOffset = 0
    fadt[120] = 0xF9u; fadt[121] = 0x0Cu; // 0x0CF9
    fadt[128] = 0x06u; // ResetValue
    keel::mem_copy(mem.data() + kFadtOff, fadt.data(), fadt.size());
    write_hdr(kFadtOff, "FACP", keel::as<keel::u32>(fadt.size()));
    finalize_sdt_checksum(mem.data() + kFadtOff, fadt.size());

    // XSDT
    keel::Array<keel::u8> xsdt;
    xsdt.resize(36u, keel::u8{0});
    push_le64(xsdt, kBasePa + kMadtOff);
    push_le64(xsdt, kBasePa + kMcfgOff);
    push_le64(xsdt, kBasePa + kHpetOff);
    push_le64(xsdt, kBasePa + kFadtOff);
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
        st.check(a.has_reset_reg && a.reset_reg_space == 1u &&
                     a.reset_reg_addr == 0x0CF9ULL && a.reset_value == 0x06u,
                 "acpi.fadt_reset_reg");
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
    const u32 r_rel = (machine == kElfMachineAArch64)
                          ? kRAArch64Relative
                          : ((machine == kElfMachineRiscv)
                                 ? kRRiscvRelative
                                 : (machine == kElfMachineLoongArch ? kRLarchRelative : kRX86_64Relative));
    const u32 r_abs = (machine == kElfMachineAArch64)
                          ? kRAArch64Abs64
                          : ((machine == kElfMachineRiscv)
                                 ? kRRiscv64
                                 : (machine == kElfMachineLoongArch ? kRLarch64 : kRX86_64_64));
    const u32 r_slot = (machine == kElfMachineAArch64)
                           ? kRAArch64JumpSlot
                           : ((machine == kElfMachineRiscv)
                                  ? kRRiscvJumpSlot
                                  : (machine == kElfMachineLoongArch ? kRLarchJumpSlot : kRX86_64GlobDat));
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

    // 1. ELF64 parser/validator + relocations + export lookup (x86_64, AArch64, RISC-V, LoongArch64).
    const u16 machines[4] = {kElfMachineX86_64, kElfMachineAArch64, kElfMachineRiscv, kElfMachineLoongArch};
    for (usize mi = 0u; mi < 4u; ++mi) {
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

void test_m6_host_subsystems(keel::bare::tests::TestStats& st) {
    using namespace keel;
    using namespace keel::bare;

    // 1. fw_cfg file directory parser & big-endian RAMFBCfg wire encoder.
    {
        const RamfbConfigWire wire = encode_ramfb_cfg_be(0x42000000ULL, kRamfbFourccXrgb8888, 800u, 600u, 3200u);
        st.check(wire.bytes[4] == 0x42u && wire.bytes[8] == 0x34u && wire.bytes[9] == 0x32u &&
                     wire.bytes[10] == 0x52u && wire.bytes[11] == 0x58u,
                 "ramfb.wire_be_enc");
        st.check(wire.bytes[18] == 0x03u && wire.bytes[19] == 0x20u &&
                     wire.bytes[22] == 0x02u && wire.bytes[23] == 0x58u,
                 "ramfb.dims_be");

        Array<u8> dir;
        dir.resize(4u + 2u * 64u, u8{0});
        dir[3] = 2u; // count_be = 2
        const StringRef n0 = "etc/other";
        mem_copy(dir.data() + 4u + 8u, n0.data(), n0.size());
        dir[4u + 5u] = 0x10u;
        const StringRef n1 = "etc/ramfb";
        mem_copy(dir.data() + 4u + 64u + 8u, n1.data(), n1.size());
        dir[4u + 64u + 4u] = 0x01u;
        dir[4u + 64u + 5u] = 0x23u;
        const Optional<u16> sel = find_fw_cfg_file_selector(dir.as_ref(), "etc/ramfb");
        st.check(sel.has_value() && *sel == 0x0123u, "ramfb.fw_cfg_dir_find");
        st.check(!find_fw_cfg_file_selector(dir.as_ref(), "etc/missing").has_value(), "ramfb.fw_cfg_missing");
    }

    // 2. Built-in procedural TrueType (.ttf) + keel::font glyph atlas + FramebufferConsole.
#if defined(KEEL_BARE_HAS_KEEL_FONT)
    {
        Array<u8> ttf = build_builtin_mono_ttf();
        st.check(ttf.size() > 1000u, "fb_ttf.generated");
        auto face_r = keel::font::FontFace::from_bytes(ByteRef(ttf.data(), ttf.size()));
        st.check(face_r.is_ok() && face_r.value().family_name() == "KeelMono" &&
                     face_r.value().is_monospace(),
                 "fb_ttf.keel_font_valid");

        auto atlas_r = build_glyph_atlas_from_ttf(ByteRef(ttf.data(), ttf.size()), 16.0f);
        st.check(atlas_r.is_ok() && atlas_r.value().is_valid(), "fb_ttf.atlas_built");
        if (atlas_r.is_ok()) {
            const ByteRef g_cyr = atlas_r.value().lookup_glyph(0x041F); // 'П'
            u32 lit = 0u;
            for (usize i = 0u; i < g_cyr.size(); ++i) {
                if (g_cyr[i] > 0u) ++lit;
            }
            st.check(lit > 4u, "fb_ttf.cyrillic_rasterized");

            FramebufferInfo fb{0x10000000ULL, 640u, 320u, 640u * 4u, PixelFormat::Bgra8888};
            Array<u8> vram;
            vram.resize(fb.byte_size(), u8{0});
            FramebufferConsole con;
            st.check(con.init(fb, vram.as_mut_ref(), keel::move(atlas_r.value())).is_ok(), "fb_con.init");
            con.write("\x1b[38;2;136;192;208mKEEL\x1b[0m ");
            // Split Cyrillic UTF-8 sequence across two write() calls!
            const StringRef cyr = "Привет, MOTU M4!";
            con.write(StringRef(cyr.data(), 3u));
            con.write(StringRef(cyr.data() + 3u, cyr.size() - 3u));
            con.write("\nLine2");
            st.check(con.has_dirty_rows(), "fb_con.dirty_set");
            con.flush();
            st.check(!con.has_dirty_rows() && con.flush_count() == 1u, "fb_con.flushed");
            const FbCell* c0 = con.cell_at(0u, 0u);
            const FbCell* c5 = con.cell_at(5u, 0u);
            st.check(c0 && c0->codepoint == u32{'K'} && c0->fg_rgb == 0x0088C0D0u, "fb_con.truecolor");
            st.check(c5 && c5->codepoint == 0x041Fu, "fb_con.split_utf8_cyrillic");

            // Check VRAM actually contains non-zero rendered pixels.
            u32 non_zero_px = 0u;
            for (usize i = 0u; i < 640u * 20u * 4u; ++i) {
                if (vram[i] != 0u) ++non_zero_px;
            }
            st.check(non_zero_px > 100u, "fb_con.vram_rendered");

            // Test keyboard input ring.
            con.push_input("ok");
            st.check(con.input_available() == 2u, "fb_con.input_count");
            st.check(con.pop_input_char().value_or('\0') == 'o' &&
                         con.pop_input_char().value_or('\0') == 'k' &&
                         !con.pop_input_char().has_value(),
                     "fb_con.input_fifo");
            con.shutdown();

            // Non-multiple height bottom-margin clear check (zero firmware artifacts in leftover scanlines).
            auto atlas2_r = build_glyph_atlas_from_ttf(ByteRef(ttf.data(), ttf.size()), 16.0f);
            if (atlas2_r.is_ok()) {
                const u32 ch = atlas2_r.value().cell_h();
                const u32 odd_h = ch * 4u + 6u;
                FramebufferInfo fb_odd{0x10000000ULL, 320u, odd_h, 320u * 4u, PixelFormat::Bgra8888};
                Array<u8> vram_odd;
                vram_odd.resize(fb_odd.byte_size(), u8{0xFFu});
                FramebufferConsole con_odd;
                st.check(con_odd.init(fb_odd, vram_odd.as_mut_ref(), keel::move(atlas2_r.value())).is_ok(),
                         "fb_con.odd_h_init");
                con_odd.flush();
                const u32 expected_bg = fb_odd.encode_rgb(0x12u, 0x16u, 0x1Eu);
                bool margin_ok = true;
                for (u32 y = ch * 4u; y < odd_h && margin_ok; ++y) {
                    const usize roff = as<usize>(y) * as<usize>(fb_odd.pitch_bytes);
                    const u32 px = as<u32>(vram_odd[roff + 0u]) |
                                   (as<u32>(vram_odd[roff + 1u]) << 8) |
                                   (as<u32>(vram_odd[roff + 2u]) << 16) |
                                   (as<u32>(vram_odd[roff + 3u]) << 24);
                    if (px != expected_bg) margin_ok = false;
                }
                st.check(margin_ok, "fb_con.bottom_margin_cleared");
                con_odd.shutdown();
            }
        }
    }
#endif

    // 3. xHCI TRB ring Link/Toggle-Cycle wrap, 64 KiB boundary split, and Interval calculation.
    {
        StaticArray<XhciTrb, 4> ring_mem{};
        XhciRingState rs;
        rs.init(ring_mem.data(), 0x200000ULL, 4u);
        const u64 p0 = rs.enqueue(1u, 0u, kTrbNormal << 10);
        const u64 p1 = rs.enqueue(2u, 0u, kTrbNormal << 10);
        const u64 p2 = rs.enqueue(3u, 0u, kTrbNormal << 10);
        st.check(p0 == 0x200000ULL && p1 == 0x200010ULL && p2 == 0x200020ULL, "xhci.ring_seq");
        const u64 p3 = rs.enqueue(4u, 0u, kTrbNormal << 10);
        st.check(p3 == 0x200000ULL && rs.cycle == 0u && ring_mem[3].type() == kTrbLink &&
                     (ring_mem[3].control & 0x3u) == 0x3u,
                 "xhci.ring_link_toggle");

        StaticArray<XhciDmaChunk, 8> chunks{};
        const usize nc = xhci_split_64k_chunks(0x10F000ULL, 10000u, 65536u, chunks.as_mut_ref());
        st.check(nc == 2u && chunks[0].phys_addr == 0x10F000ULL && chunks[0].length == 4096u &&
                     chunks[1].phys_addr == 0x110000ULL && chunks[1].length == 5904u,
                 "xhci.split_64k");

        st.check(xhci_compute_endpoint_interval(UsbSpeed::High, UsbEndpointType::Isochronous, 1u) == 0u,
                 "xhci.interval_hs_isoch");
        st.check(xhci_compute_endpoint_interval(UsbSpeed::Full, UsbEndpointType::Interrupt, 10u) == 6u,
                 "xhci.interval_fs_int");
        st.check(xhci_compute_endpoint_interval(UsbSpeed::High, UsbEndpointType::Bulk, 1u) == 0u,
                 "xhci.interval_bulk");
    }

    // 4. Multi-config USB descriptor parser (RNDIS vs CDC-ECM), IAD, UTF-16LE MAC, HID, MSC CBW/CSW.
    {
        // Config 1: RNDIS (0x02/0x02/0xFF)
        const u8 cfg_rndis[] = {
            9u, 0x02u, 18u, 0u, 1u, 1u, 0u, 0x80u, 50u,
            9u, 0x04u, 0u, 0u, 0u, 0x02u, 0x02u, 0xFFu, 0u,
        };
        // Config 2: CDC-ECM (0x02/0x06) + Union (0x06) + Ethernet (0x0F) + Data 0x0A Alt 0 & Alt 1
        const u8 cfg_ecm[] = {
            9u, 0x02u, 62u, 0u, 2u, 2u, 0u, 0x80u, 50u,
            8u, 0x0Bu, 0u, 2u, 0x02u, 0x06u, 0x00u, 0u,                 // IAD
            9u, 0x04u, 0u, 0u, 0u, 0x02u, 0x06u, 0x00u, 0u,             // Comm iface 0
            5u, 0x24u, 0x06u, 0u, 1u,                                   // CDC Union: ctrl=0, data=1
            13u, 0x24u, 0x0Fu, 4u, 0u, 0u, 0u, 0u, 0xEAu, 0x05u, 0u, 0u, 0u, // CDC Eth: iMAC=4, seg=1514
            9u, 0x04u, 1u, 0u, 0u, 0x0Au, 0x00u, 0x00u, 0u,             // Data iface 1 alt 0
            9u, 0x04u, 1u, 1u, 2u, 0x0Au, 0x00u, 0x00u, 0u,             // Data iface 1 alt 1
            7u, 0x05u, 0x81u, 0x02u, 0x00u, 0x02u, 0u,                  // Bulk IN 0x81 MPS=512
            7u, 0x05u, 0x02u, 0x02u, 0x00u, 0x02u, 0u,                  // Bulk OUT 0x02 MPS=512
        };
        auto c1 = parse_usb_configuration(ByteRef(cfg_rndis, sizeof(cfg_rndis)));
        auto c2 = parse_usb_configuration(ByteRef(cfg_ecm, sizeof(cfg_ecm)));
        // Adjust total_length byte for cfg_ecm!
        Array<u8> ecm_fix;
        ecm_fix.append(ByteRef(cfg_ecm, sizeof(cfg_ecm)));
        ecm_fix[2] = as<u8>(ecm_fix.size() & 0xFFu);
        ecm_fix[3] = as<u8>((ecm_fix.size() >> 8) & 0xFFu);
        c2 = parse_usb_configuration(ecm_fix.as_ref());
        st.check(c1.is_ok() && c2.is_ok(), "usb.parse_cfgs");
        if (c1.is_ok() && c2.is_ok()) {
            const UsbParsedConfig both[2] = {c1.value(), c2.value()};
            st.check(select_best_usb_configuration(ArrayRef<UsbParsedConfig>(both, 2u)) == 1u,
                     "usb.select_cdc_ecm_over_rndis");
            const UsbInterfaceAltInfo* comm = c2.value().find_class_alt(0x02u, 0x06u);
            CdcEcmDescInfo ecm_info{};
            st.check(comm && parse_cdc_ecm_functional_descriptors(
                                 ByteRef(ecm_fix.data() + comm->cs_offset, comm->cs_length), ecm_info).is_ok() &&
                         ecm_info.has_union && ecm_info.data_iface == 1u &&
                         ecm_info.has_ethernet && ecm_info.i_mac_address == 4u &&
                         ecm_info.max_segment_size == 1514u,
                     "usb.cdc_ecm_func_desc");
        }

        // UTF-16LE string descriptor -> MAC address.
        const u8 str_desc[] = {
            26u, 0x03u,
            '5', 0u, '2', 0u, '5', 0u, '4', 0u, '0', 0u, '0', 0u,
            '1', 0u, '2', 0u, '3', 0u, '4', 0u, '5', 0u, '8', 0u,
        };
        char mac_buf[32]{};
        const StringRef mac_s = decode_usb_string_utf16le(ByteRef(str_desc, sizeof(str_desc)),
                                                          MutStringRef(mac_buf, sizeof(mac_buf)));
        const Optional<MacAddr> mac = parse_usb_hex_mac(mac_s);
        st.check(mac.has_value() && (*mac)[0] == 0x52u && (*mac)[5] == 0x58u, "usb.utf16_mac_parse");

        // HID Keyboard boot report (LeftShift + 'a' + RightArrow).
        UsbKeyboardState kstate{};
        StaticArray<UsbKeyEvent, 12> kevs{};
        char ktext[32]{};
        usize klen = 0u;
        const u8 krep[8] = {0x02u, 0u, 0x04u, 0x4Fu, 0u, 0u, 0u, 0u};
        const usize ne = decode_hid_boot_keyboard_report(
            ByteRef(krep, sizeof(krep)), kstate, kevs.as_mut_ref(), MutStringRef(ktext, sizeof(ktext)), klen
        );
        st.check(ne == 3u && kevs[0].usage == 0xE1u && kevs[0].pressed &&
                     kevs[1].usage == 0x04u && kevs[1].pressed &&
                     kevs[2].usage == 0x4Fu && kevs[2].pressed &&
                     StringRef(ktext, klen) == "A\x1b[C",
                 "usb.hid_kbd_decode");

        // Release Shift + keys, press LeftCtrl + 'a' chord in one report.
        const u8 krep_rel[8] = {0x00u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        const usize nrel = decode_hid_boot_keyboard_report(
            ByteRef(krep_rel, sizeof(krep_rel)), kstate, kevs.as_mut_ref(), MutStringRef(ktext, sizeof(ktext)), klen
        );
        st.check(nrel == 3u && kevs[0].usage == 0xE1u && !kevs[0].pressed &&
                     !kevs[1].pressed && !kevs[2].pressed,
                 "usb.hid_kbd_mod_release");
        const u8 krep_ctrl_a[8] = {0x01u, 0u, 0x04u, 0u, 0u, 0u, 0u, 0u};
        const usize nctrl = decode_hid_boot_keyboard_report(
            ByteRef(krep_ctrl_a, sizeof(krep_ctrl_a)), kstate, kevs.as_mut_ref(), MutStringRef(ktext, sizeof(ktext)), klen
        );
        st.check(nctrl == 2u && kevs[0].usage == 0xE0u && kevs[0].pressed &&
                     kevs[1].usage == 0x04u && kevs[1].pressed && kevs[1].ascii == 0x01,
                 "usb.hid_kbd_ctrl_chord");

        // HID absolute tablet report.
        const u8 trep[6] = {0x01u, 0x34u, 0x12u, 0x78u, 0x56u, 0xFFu};
        const auto pev = decode_hid_pointer_report(ByteRef(trep, sizeof(trep)), true);
        st.check(pev.has_value() && pev->is_absolute && pev->buttons == 1u &&
                     pev->abs_x == 0x1234u && pev->abs_y == 0x5678u && pev->wheel == -1,
                 "usb.hid_tablet_decode");

        // HID 1.11 Report Descriptor parser: 1) QEMU usb-tablet (absolute 0..32767 + 3 buttons + wheel).
        {
            const u8 tablet_desc[] = {
                0x05u, 0x01u,       // Usage Page (Generic Desktop)
                0x09u, 0x02u,       // Usage (Mouse)
                0xA1u, 0x01u,       // Collection (Application)
                0x09u, 0x01u,       //   Usage (Pointer)
                0xA1u, 0x00u,       //   Collection (Physical)
                0x05u, 0x09u,       //     Usage Page (Button)
                0x19u, 0x01u,       //     Usage Min (1)
                0x29u, 0x03u,       //     Usage Max (3)
                0x15u, 0x00u,       //     Logical Min (0)
                0x25u, 0x01u,       //     Logical Max (1)
                0x95u, 0x03u,       //     Report Count (3)
                0x75u, 0x01u,       //     Report Size (1)
                0x81u, 0x02u,       //     Input (Data,Var,Abs)
                0x95u, 0x01u,       //     Report Count (1)
                0x75u, 0x05u,       //     Report Size (5)
                0x81u, 0x01u,       //     Input (Const)
                0x05u, 0x01u,       //     Usage Page (Generic Desktop)
                0x09u, 0x30u,       //     Usage (X)
                0x09u, 0x31u,       //     Usage (Y)
                0x15u, 0x00u,       //     Logical Min (0)
                0x26u, 0xFFu, 0x7Fu,//     Logical Max (32767)
                0x75u, 0x10u,       //     Report Size (16)
                0x95u, 0x02u,       //     Report Count (2)
                0x81u, 0x02u,       //     Input (Data,Var,Abs)
                0x09u, 0x38u,       //     Usage (Wheel)
                0x15u, 0x81u,       //     Logical Min (-127)
                0x25u, 0x7Fu,       //     Logical Max (127)
                0x75u, 0x08u,       //     Report Size (8)
                0x95u, 0x01u,       //     Report Count (1)
                0x81u, 0x06u,       //     Input (Data,Var,Rel)
                0xC0u,              //   End Collection
                0xC0u,              // End Collection
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(tablet_desc, sizeof(tablet_desc)), layout) &&
                         layout.has_pointer && layout.pointer_is_absolute && !layout.uses_report_id,
                     "usb.hid_desc_qemu_tablet_parse");
            const auto ev = decode_hid_pointer_report_ex(layout, ByteRef(trep, sizeof(trep)), false);
            st.check(ev.has_value() && ev->is_absolute && ev->buttons == 1u &&
                         ev->abs_x == 0x1234u && ev->abs_y == 0x5678u && ev->wheel == -1,
                     "usb.hid_desc_qemu_tablet_decode");
        }

        // 2) Modern 16-bit gaming mouse with Report ID = 2, 8 buttons, 16-bit signed relative X/Y, 8-bit wheel.
        {
            const u8 gmouse_desc[] = {
                0x05u, 0x01u,       // Usage Page (Generic Desktop)
                0x09u, 0x02u,       // Usage (Mouse)
                0xA1u, 0x01u,       // Collection (Application)
                0x85u, 0x02u,       //   Report ID (2)
                0x05u, 0x09u,       //   Usage Page (Button)
                0x19u, 0x01u, 0x29u, 0x08u,
                0x15u, 0x00u, 0x25u, 0x01u,
                0x95u, 0x08u, 0x75u, 0x01u,
                0x81u, 0x02u,       //   Input (8 buttons)
                0x05u, 0x01u,
                0x09u, 0x30u, 0x09u, 0x31u,
                0x16u, 0x01u, 0x80u,//   Logical Min (-32767)
                0x26u, 0xFFu, 0x7Fu,//   Logical Max (32767)
                0x75u, 0x10u, 0x95u, 0x02u,
                0x81u, 0x06u,       //   Input (Data,Var,Rel 16-bit X/Y)
                0x09u, 0x38u,
                0x15u, 0x81u, 0x25u, 0x7Fu,
                0x75u, 0x08u, 0x95u, 0x01u,
                0x81u, 0x06u,       //   Input (Wheel)
                0xC0u,
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(gmouse_desc, sizeof(gmouse_desc)), layout) &&
                         layout.has_pointer && !layout.pointer_is_absolute && layout.uses_report_id,
                     "usb.hid_desc_gaming_mouse_parse");
            // Report ID=2, btn=0x05, dx=+500 (0x01F4), dy=-300 (0xFED4), wheel=+2
            const u8 rep[] = {0x02u, 0x05u, 0xF4u, 0x01u, 0xD4u, 0xFEu, 0x02u};
            const auto ev = decode_hid_pointer_report_ex(layout, ByteRef(rep, sizeof(rep)), false);
            st.check(ev.has_value() && !ev->is_absolute && ev->buttons == 0x05u &&
                         ev->dx == 500 && ev->dy == -300 && ev->wheel == 2,
                     "usb.hid_desc_gaming_mouse_decode");
            // Wrong report ID must be ignored cleanly.
            const u8 other[] = {0x09u, 0xFFu, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u};
            st.check(!decode_hid_pointer_report_ex(layout, ByteRef(other, sizeof(other)), false).has_value(),
                     "usb.hid_desc_wrong_report_id_ignored");
        }

        // 3) USB Touchscreen Digitizer (Tip Switch 0x42 + X/Y normalized 0..4095 -> 0..32767).
        {
            const u8 touch_desc[] = {
                0x05u, 0x0Du,       // Usage Page (Digitizers)
                0x09u, 0x04u,       // Usage (Touch Screen)
                0xA1u, 0x01u,       // Collection (Application)
                0x09u, 0x42u,       //   Usage (Tip Switch)
                0x15u, 0x00u, 0x25u, 0x01u,
                0x75u, 0x01u, 0x95u, 0x01u,
                0x81u, 0x02u,       //   Input (Tip Switch)
                0x75u, 0x07u, 0x95u, 0x01u,
                0x81u, 0x03u,       //   Input (Const padding)
                0x05u, 0x01u,       //   Usage Page (Generic Desktop)
                0x09u, 0x30u, 0x09u, 0x31u,
                0x15u, 0x00u,       //   Logical Min (0)
                0x26u, 0xFFu, 0x0Fu,//   Logical Max (4095)
                0x75u, 0x10u, 0x95u, 0x02u,
                0x81u, 0x02u,       //   Input (Abs X/Y)
                0xC0u,
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(touch_desc, sizeof(touch_desc)), layout) &&
                         layout.has_pointer && layout.pointer_is_absolute,
                     "usb.hid_desc_touch_parse");
            // Tip=1, X=4095 -> 32767, Y=0 -> 0
            const u8 trep2[] = {0x01u, 0xFFu, 0x0Fu, 0x00u, 0x00u};
            const auto ev = decode_hid_pointer_report_ex(layout, ByteRef(trep2, sizeof(trep2)), false);
            st.check(ev.has_value() && ev->is_absolute && ev->buttons == 0x01u &&
                         ev->abs_x == 32767u && ev->abs_y == 0u,
                     "usb.hid_desc_touch_decode");
        }

        // 4) NKRO keyboard with Report ID = 1.
        {
            const u8 nkro_desc[] = {
                0x05u, 0x01u,       // Usage Page (Generic Desktop)
                0x09u, 0x06u,       // Usage (Keyboard)
                0xA1u, 0x01u,       // Collection (Application)
                0x85u, 0x01u,       //   Report ID (1)
                0x05u, 0x07u,       //   Usage Page (Keyboard/Keypad)
                0x19u, 0xE0u, 0x29u, 0xE7u,
                0x15u, 0x00u, 0x25u, 0x01u,
                0x75u, 0x01u, 0x95u, 0x08u,
                0x81u, 0x02u,       //   Input (Modifiers)
                0x19u, 0x00u, 0x29u, 0x77u,
                0x75u, 0x01u, 0x95u, 0x78u, // 120-bit key bitmap (15 bytes)
                0x81u, 0x02u,       //   Input (Data,Var,Abs bitmap)
                0xC0u,
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(nkro_desc, sizeof(nkro_desc)), layout) &&
                         layout.has_keyboard && layout.uses_report_id,
                     "usb.hid_desc_nkro_parse");
            u8 nrep[17]{};
            nrep[0] = 0x01u; // Report ID 1
            nrep[1] = 0x02u; // Left Shift
            // Usage 0x04 ('a') -> bit 4 -> payload byte 0, bit 4 -> nrep[2]
            nrep[2] = 0x10u;
            UsbKeyboardState ns{};
            StaticArray<UsbKeyEvent, 8> nevs{};
            char ntxt[16]{};
            usize nlen = 0u;
            const usize cnt = decode_hid_keyboard_report_ex(
                layout, ByteRef(nrep, sizeof(nrep)), ns, nevs.as_mut_ref(), MutStringRef(ntxt, sizeof(ntxt)), nlen
            );
            st.check(cnt == 2u && StringRef(ntxt, nlen) == "A", "usb.hid_desc_nkro_decode");
        }

        // 5) 2-contact multi-touch USB touchscreen: secondary inactive finger (0, 0) must not overwrite Finger 0.
        {
            const u8 mt_desc[] = {
                0x05u, 0x0Du,       // Usage Page (Digitizers)
                0x09u, 0x04u,       // Usage (Touch Screen)
                0xA1u, 0x01u,       // Collection (Application)
                0x85u, 0x05u,       //   Report ID (5)
                // Finger 0
                0x09u, 0x22u,       //   Usage (Finger)
                0xA1u, 0x02u,       //   Collection (Logical)
                0x09u, 0x42u,       //     Usage (Tip Switch)
                0x15u, 0x00u, 0x25u, 0x01u,
                0x75u, 0x01u, 0x95u, 0x01u,
                0x81u, 0x02u,       //     Input (Data,Var,Abs)
                0x75u, 0x07u, 0x95u, 0x01u,
                0x81u, 0x03u,       //     Input (Const padding)
                0x05u, 0x01u,       //     Usage Page (Generic Desktop)
                0x09u, 0x30u, 0x09u, 0x31u,
                0x15u, 0x00u, 0x26u, 0xFFu, 0x0Fu, // 0..4095
                0x75u, 0x10u, 0x95u, 0x02u,
                0x81u, 0x02u,       //     Input (X, Y)
                0xC0u,              //   End Collection
                // Finger 1
                0x05u, 0x0Du,       //   Usage Page (Digitizers)
                0x09u, 0x22u,       //   Usage (Finger)
                0xA1u, 0x02u,       //   Collection (Logical)
                0x09u, 0x42u,       //     Usage (Tip Switch)
                0x15u, 0x00u, 0x25u, 0x01u,
                0x75u, 0x01u, 0x95u, 0x01u,
                0x81u, 0x02u,       //     Input (Data,Var,Abs)
                0x75u, 0x07u, 0x95u, 0x01u,
                0x81u, 0x03u,       //     Input (Const padding)
                0x05u, 0x01u,       //     Usage Page (Generic Desktop)
                0x09u, 0x30u, 0x09u, 0x31u,
                0x15u, 0x00u, 0x26u, 0xFFu, 0x0Fu, // 0..4095
                0x75u, 0x10u, 0x95u, 0x02u,
                0x81u, 0x02u,       //     Input (X, Y)
                0xC0u,              //   End Collection
                0xC0u,              // End Collection
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(mt_desc, sizeof(mt_desc)), layout) &&
                         layout.has_pointer && layout.pointer_is_absolute && layout.uses_report_id,
                     "usb.hid_desc_multitouch_parse");
            // Report ID=5; Finger 0: tip=1, x=2048 (0x0800), y=1024 (0x0400); Finger 1: tip=0, x=0, y=0
            const u8 mt_rep[] = {
                0x05u,
                0x01u, 0x00u, 0x08u, 0x00u, 0x04u,
                0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            };
            const auto ev = decode_hid_pointer_report_ex(layout, ByteRef(mt_rep, sizeof(mt_rep)), false);
            const u16 exp_x = keel::as<u16>((2048LL * 32767LL) / 4095LL);
            const u16 exp_y = keel::as<u16>((1024LL * 32767LL) / 4095LL);
            st.check(ev.has_value() && ev->is_absolute && ev->buttons == 0x01u &&
                         ev->abs_x == exp_x && ev->abs_y == exp_y,
                     "usb.hid_desc_multitouch_primary_contact");
        }

        // 6) Composite single-descriptor receiver (Report ID 1 = Keyboard, Report ID 2 = Mouse + Wheel).
        {
            const u8 combo_desc[] = {
                // Report ID 1: 6KRO Keyboard
                0x05u, 0x01u, 0x09u, 0x06u, 0xA1u, 0x01u,
                0x85u, 0x01u,
                0x05u, 0x07u, 0x19u, 0xE0u, 0x29u, 0xE7u,
                0x15u, 0x00u, 0x25u, 0x01u, 0x75u, 0x01u, 0x95u, 0x08u, 0x81u, 0x02u,
                0x75u, 0x08u, 0x95u, 0x01u, 0x81u, 0x01u,
                0x95u, 0x06u, 0x75u, 0x08u, 0x15u, 0x00u, 0x25u, 0x65u,
                0x05u, 0x07u, 0x19u, 0x00u, 0x29u, 0x65u, 0x81u, 0x00u,
                0xC0u,
                // Report ID 2: 12-bit packed relative mouse + buttons + wheel
                0x05u, 0x01u, 0x09u, 0x02u, 0xA1u, 0x01u,
                0x85u, 0x02u,
                0x05u, 0x09u, 0x19u, 0x01u, 0x29u, 0x03u,
                0x15u, 0x00u, 0x25u, 0x01u, 0x75u, 0x01u, 0x95u, 0x03u, 0x81u, 0x02u,
                0x75u, 0x05u, 0x95u, 0x01u, 0x81u, 0x03u,
                0x05u, 0x01u, 0x09u, 0x30u, 0x09u, 0x31u,
                0x16u, 0x01u, 0xF8u, 0x26u, 0xFFu, 0x07u, // -2047..2047
                0x75u, 0x0Cu, 0x95u, 0x02u, 0x81u, 0x06u, // 12-bit signed rel X, Y
                0x09u, 0x38u, 0x15u, 0x81u, 0x25u, 0x7Fu,
                0x75u, 0x08u, 0x95u, 0x01u, 0x81u, 0x06u, // 8-bit rel Wheel
                0xC0u,
            };
            HidReportLayout layout{};
            st.check(parse_hid_report_descriptor(ByteRef(combo_desc, sizeof(combo_desc)), layout) &&
                         layout.uses_report_id && layout.has_keyboard && layout.has_pointer &&
                         !layout.pointer_is_absolute,
                     "usb.hid_desc_combo_parse");

            UsbKeyboardState cs{};
            StaticArray<UsbKeyEvent, 8> cevs{};
            char ctxt[16]{};
            usize clen = 0u;
            const u8 ckrep[] = {0x01u, 0x00u, 0x00u, 0x04u, 0u, 0u, 0u, 0u, 0u}; // Report ID 1, key 'a'
            const usize kc1 = decode_hid_keyboard_report_ex(
                layout, ByteRef(ckrep, sizeof(ckrep)), cs, cevs.as_mut_ref(), MutStringRef(ctxt, sizeof(ctxt)), clen
            );
            st.check(kc1 == 1u && StringRef(ctxt, clen) == "a", "usb.hid_desc_combo_kbd_press");
            st.check(!decode_hid_pointer_report_ex(layout, ByteRef(ckrep, sizeof(ckrep)), false).has_value(),
                     "usb.hid_desc_combo_kbd_not_ptr");

            // Report ID 2: buttons=0x01, dx=+300 (0x12C), dy=-50 (0xFCE in 12-bit two's complement), wheel=+1
            // Packed 12-bit X/Y: byte0=0x2C, byte1=(0xE<<4)|0x1=0xE1, byte2=0xFC
            const u8 cmrep[] = {0x02u, 0x01u, 0x2Cu, 0xE1u, 0xFCu, 0x01u};
            const usize kc2 = decode_hid_keyboard_report_ex(
                layout, ByteRef(cmrep, sizeof(cmrep)), cs, cevs.as_mut_ref(), MutStringRef(ctxt, sizeof(ctxt)), clen
            );
            st.check(kc2 == 0u && cs.keys[0] == 0x04u, "usb.hid_desc_combo_ptr_keeps_kbd_state");
            const auto mev = decode_hid_pointer_report_ex(layout, ByteRef(cmrep, sizeof(cmrep)), false);
            st.check(mev.has_value() && !mev->is_absolute && mev->buttons == 0x01u &&
                         mev->dx == 300 && mev->dy == -50 && mev->wheel == 1,
                     "usb.hid_desc_combo_ptr_12bit_decode");
        }

        // MSC BOT CBW / CSW framing.
        const u8 cdb[6] = {0x12u, 0u, 0u, 0u, 36u, 0u};
        u8 cbw[31]{};
        st.check(encode_msc_cbw(0xAABBCCDDu, 36u, true, 0u, ByteRef(cdb, 6u), MutByteRef(cbw, 31u)).is_ok() &&
                     cbw[0] == 'U' && cbw[1] == 'S' && cbw[2] == 'B' && cbw[3] == 'C' &&
                     cbw[12] == 0x80u && cbw[14] == 6u,
                 "usb.msc_cbw_encode");
        const u8 csw_raw[13] = {'U', 'S', 'B', 'S', 0xDDu, 0xCCu, 0xBBu, 0xAAu, 0u, 0u, 0u, 0u, 0u};
        MscCsw csw{};
        st.check(decode_msc_csw(ByteRef(csw_raw, 13u), 0xAABBCCDDu, csw).is_ok() && csw.status == 0u,
                 "usb.msc_csw_decode");

        // SCSI READ(16) / WRITE(16) CDB encoding for > 2 TiB LBAs.
        u8 cdb16_r[16]{};
        u8 cdb16_w[16]{};
        encode_scsi_rw16_cdb(false, 0x0000000100000020ULL, 16u, cdb16_r);
        encode_scsi_rw16_cdb(true, 0x0000000200000040ULL, 32u, cdb16_w);
        st.check(cdb16_r[0] == 0x88u && cdb16_r[5] == 0x01u && cdb16_r[9] == 0x20u && cdb16_r[13] == 16u &&
                     cdb16_w[0] == 0x8Au && cdb16_w[5] == 0x02u && cdb16_w[9] == 0x40u && cdb16_w[13] == 32u,
                 "usb.msc_rw16_cdb");
    }

    keel::println("[PASS] M6.1 Host subsystems (ramfb/fw_cfg, KeelMono TTF + keel::font, FramebufferConsole, xHCI, USB/HID/MSC/CDC-ECM)");
}

keel::Array<keel::u8> build_synthetic_motu_m4_uac2_config() {
    using namespace keel;
    Array<u8> c;
    auto push_b = [&](u8 v) { c.push_back(v); };
    auto push_w = [&](u16 v) {
        c.push_back(as<u8>(v & 0xFFu));
        c.push_back(as<u8>((v >> 8) & 0xFFu));
    };
    auto push_d = [&](u32 v) { push_le32(c, v); };

    // Configuration descriptor (total length patched at end).
    push_b(9u); push_b(0x02u); push_w(0u); push_b(3u); push_b(1u); push_b(0u); push_b(0x80u); push_b(250u);

    // IAD: Audio Function (ifaces 0..2, UAC 2.0)
    push_b(8u); push_b(0x0Bu); push_b(0u); push_b(3u); push_b(0x01u); push_b(0x00u); push_b(0x20u); push_b(0u);

    // Interface 0 Alt 0: AudioControl (UAC 2.0)
    push_b(9u); push_b(0x04u); push_b(0u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x01u); push_b(0x20u); push_b(0u);
    // CS AC HEADER (9B)
    const usize hdr_pos = c.size();
    push_b(9u); push_b(0x24u); push_b(0x01u); push_w(0x0200u); push_b(0x08u); push_w(0u); push_b(0u);
    const usize ac_body_start = c.size();
    // CLOCK_SOURCE id=41 (8B)
    push_b(8u); push_b(0x24u); push_b(0x0Au); push_b(41u); push_b(0x01u); push_b(0x07u); push_b(0u); push_b(0u);
    // INPUT_TERMINAL id=1 (USB Streaming OUT -> 4ch, clock 41) (17B)
    push_b(17u); push_b(0x24u); push_b(0x02u); push_b(1u); push_w(0x0101u); push_b(0u); push_b(41u);
    push_b(4u); push_d(0x0Fu); push_b(0u); push_w(0u); push_b(0u);
    // OUTPUT_TERMINAL id=2 (USB Streaming IN <- 6ch, clock 41) (12B)
    push_b(12u); push_b(0x24u); push_b(0x03u); push_b(2u); push_w(0x0101u); push_b(0u); push_b(10u);
    push_b(41u); push_w(0u); push_b(0u);
    // INPUT_TERMINAL id=10 (Mic/Line/Loopback 6ch, clock 41) (17B)
    push_b(17u); push_b(0x24u); push_b(0x02u); push_b(10u); push_w(0x0201u); push_b(0u); push_b(41u);
    push_b(6u); push_d(0x3Fu); push_b(0u); push_w(0u); push_b(0u);
    // FEATURE_UNIT id=11 (master mute + vol) (10B)
    push_b(10u); push_b(0x24u); push_b(0x06u); push_b(11u); push_b(1u);
    push_d(0x0Fu); push_b(0u);
    const u16 ac_total = as<u16>(9u + (c.size() - ac_body_start));
    write_le16_at(c.data() + hdr_pos + 6u, ac_total);

    // Interface 1 Alt 0: Playback zero-bw
    push_b(9u); push_b(0x04u); push_b(1u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x02u); push_b(0x20u); push_b(0u);
    // Interface 1 Alt 1: Playback 4ch S24-in-I32 Async OUT EP 0x01
    push_b(9u); push_b(0x04u); push_b(1u); push_b(1u); push_b(1u); push_b(0x01u); push_b(0x02u); push_b(0x20u); push_b(0u);
    // AS_GENERAL (16B): link=1, format_type=1, bmFormats=PCM(1), bNrChannels=4
    push_b(16u); push_b(0x24u); push_b(0x01u); push_b(1u); push_b(0u); push_b(1u); push_d(1u);
    push_b(4u); push_d(0x0Fu); push_b(0u);
    // FORMAT_TYPE I (6B): subslot=4, bitRes=24
    push_b(6u); push_b(0x24u); push_b(0x02u); push_b(1u); push_b(4u); push_b(24u);
    // Endpoint 0x01 OUT Isoch Async (bmAttr = 0x05)
    push_b(7u); push_b(0x05u); push_b(0x01u); push_b(0x05u); push_w(512u); push_b(1u);

    // Interface 2 Alt 0: Capture zero-bw
    push_b(9u); push_b(0x04u); push_b(2u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x02u); push_b(0x20u); push_b(0u);
    // Interface 2 Alt 1: Capture 6ch S24-in-I32 Async IN EP 0x82
    push_b(9u); push_b(0x04u); push_b(2u); push_b(1u); push_b(1u); push_b(0x01u); push_b(0x02u); push_b(0x20u); push_b(0u);
    // AS_GENERAL (16B): link=2, format_type=1, bmFormats=PCM(1), bNrChannels=6
    push_b(16u); push_b(0x24u); push_b(0x01u); push_b(2u); push_b(0u); push_b(1u); push_d(1u);
    push_b(6u); push_d(0x3Fu); push_b(0u);
    // FORMAT_TYPE I (6B): subslot=4, bitRes=24
    push_b(6u); push_b(0x24u); push_b(0x02u); push_b(1u); push_b(4u); push_b(24u);
    // Endpoint 0x82 IN Isoch Async (bmAttr = 0x05)
    push_b(7u); push_b(0x05u); push_b(0x82u); push_b(0x05u); push_w(768u); push_b(1u);

    write_le16_at(c.data() + 2u, as<u16>(c.size()));
    return c;
}

keel::Array<keel::u8> build_synthetic_uac1_config() {
    using namespace keel;
    Array<u8> c;
    auto push_b = [&](u8 v) { c.push_back(v); };
    auto push_w = [&](u16 v) {
        c.push_back(as<u8>(v & 0xFFu));
        c.push_back(as<u8>((v >> 8) & 0xFFu));
    };
    auto push_24 = [&](u32 v) {
        c.push_back(as<u8>(v & 0xFFu));
        c.push_back(as<u8>((v >> 8) & 0xFFu));
        c.push_back(as<u8>((v >> 16) & 0xFFu));
    };

    push_b(9u); push_b(0x02u); push_w(0u); push_b(2u); push_b(1u); push_b(0u); push_b(0x80u); push_b(100u);
    // Interface 0: AC (UAC 1.0)
    push_b(9u); push_b(0x04u); push_b(0u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x01u); push_b(0x00u); push_b(0u);
    // AC HEADER (9B)
    push_b(9u); push_b(0x24u); push_b(0x01u); push_w(0x0100u); push_w(21u); push_b(1u); push_b(1u);
    // INPUT_TERMINAL id=1 (12B)
    push_b(12u); push_b(0x24u); push_b(0x02u); push_b(1u); push_w(0x0101u); push_b(0u);
    push_b(2u); push_w(0x0003u); push_b(0u); push_b(0u);

    // Interface 1 Alt 0: zero-bw
    push_b(9u); push_b(0x04u); push_b(1u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x02u); push_b(0x00u); push_b(0u);
    // Interface 1 Alt 1: Stereo S16LE Async OUT with 9-byte bSynchAddress=0x83
    push_b(9u); push_b(0x04u); push_b(1u); push_b(1u); push_b(1u); push_b(0x01u); push_b(0x02u); push_b(0x00u); push_b(0u);
    // AS_GENERAL (7B): link=1, delay=1, wFormatTag=PCM(1)
    push_b(7u); push_b(0x24u); push_b(0x01u); push_b(1u); push_b(1u); push_w(0x0001u);
    // FORMAT_TYPE I (14B): 2ch, 2B subslot, 16b res, 2 discrete rates (44100, 48000)
    push_b(14u); push_b(0x24u); push_b(0x02u); push_b(1u); push_b(2u); push_b(2u); push_b(16u);
    push_b(2u); push_24(44100u); push_24(48000u);
    // 9-byte Endpoint 0x01 OUT Async with bSynchAddress = 0x83
    push_b(9u); push_b(0x05u); push_b(0x01u); push_b(0x05u); push_w(200u); push_b(1u); push_b(0u); push_b(0x83u);
    // CS Endpoint EP_GENERAL (7B): freq control bit 0 set
    push_b(7u); push_b(0x25u); push_b(0x01u); push_b(0x01u); push_b(0u); push_w(0u);

    write_le16_at(c.data() + 2u, as<u16>(c.size()));
    return c;
}

void test_m6_2_usb_audio_host(keel::bare::tests::TestStats& st) {
    using namespace keel;
    using namespace keel::bare;

    // 1. xHCI 1.2 Isochronous TRB TBC / TLBPC helper.
    {
        u8 tbc = 9u, tlbpc = 9u;
        xhci_compute_isoch_tbc_tlbpc(UsbSpeed::High, 1024u, 0u, 144u, tbc, tlbpc);
        st.check(tbc == 0u && tlbpc == 0u, "xhci.isoch_hs_1pkt");
        xhci_compute_isoch_tbc_tlbpc(UsbSpeed::High, 1024u, 2u, 2500u, tbc, tlbpc);
        st.check(tbc == 0u && tlbpc == 2u, "xhci.isoch_hs_3pkt");
        xhci_compute_isoch_tbc_tlbpc(UsbSpeed::Super, 1024u, 1u, 3072u, tbc, tlbpc);
        st.check(tbc == 1u && tlbpc == 0u, "xhci.isoch_ss_multiburst");
    }

    // 2. MOTU M4 (07fd:0008 Rev 1 & 07fd:000b Rev 2) card profile + UAC 2.0 topology.
    {
        Array<u8> raw_cfg = build_synthetic_motu_m4_uac2_config();
        auto parsed_r = parse_usb_configuration(raw_cfg.as_ref());
        st.check(parsed_r.is_ok(), "uac2.motu_raw_cfg_parse");
        if (parsed_r.is_ok()) {
            const u16 pids[2] = {0x0008u, 0x000Bu};
            for (usize pi = 0u; pi < 2u; ++pi) {
                UsbDeviceRecord dev{};
                dev.speed = UsbSpeed::High;
                dev.dev_desc.vendor_id = 0x07FDu;
                dev.dev_desc.product_id = pids[pi];
                dev.dev_desc.bcd_device = 0x0200u;
                dev.active_config = parsed_r.value();
                dev.raw_config_bytes = raw_cfg.clone();

                st.check(is_usb_audio_device(dev), "uac2.motu_detected");
                const UsbAudioCardProfile* prof = find_usb_audio_card_profile(dev);
                st.check(prof != nullptr && prof->profile_name == "MOTU M-Series (M2/M4/M6)",
                         "uac2.motu_profile_match");
                UsbAudioQuirkFlags q{};
                if (prof && prof->configure_quirks) {
                    prof->configure_quirks(dev, q);
                }
                const u32 expected_delay = (pids[pi] == 0x000Bu) ? 1000u : 500u;
                st.check(q.force_implicit_feedback && q.keep_capture_alive_for_playback &&
                             q.ctl_msg_delay_us == expected_delay && q.clock_valid_timeout_ms == 2000u,
                         "uac2.motu_quirks");

                auto topo_r = parse_usb_audio_topology(dev);
                st.check(topo_r.is_ok(), "uac2.motu_topo_parse");
                if (topo_r.is_ok()) {
                    const UsbAudioTopology& topo = topo_r.value();
                    st.check(topo.version == UsbAudioVersion::Uac2 &&
                                 topo.max_channels(false) == 4u &&
                                 topo.max_channels(true) == 6u,
                             "uac2.motu_channels_4out_6in");
                    bool out_implicit_ok = false;
                    for (usize i = 0u; i < topo.format_count; ++i) {
                        if (!topo.formats[i].is_input) {
                            out_implicit_ok =
                                (topo.formats[i].format == UsbAudioPcmFormat::S24In32Le) &&
                                (topo.formats[i].sync_mode == UsbAudioSyncMode::AsyncImplicitFb) &&
                                (topo.formats[i].fb_ep_addr == 0x82u) &&
                                (topo.formats[i].clock_id == 41u) &&
                                topo.formats[i].supports_rate(192000u);
                        }
                    }
                    st.check(out_implicit_ok, "uac2.motu_implicit_fb_s24in32");
                }

                if (prof && prof->channel_name) {
                    st.check(prof->channel_name(dev, true, 0u, 6u) == "Mic/Line/Inst 1" &&
                                 prof->channel_name(dev, true, 2u, 6u) == "Line In 3" &&
                                 prof->channel_name(dev, true, 4u, 6u) == "Loopback 1 (L)" &&
                                 prof->channel_name(dev, false, 0u, 4u) == "Monitor Out 1 (L)",
                             "uac2.motu_m4_channel_names");
                    st.check(prof->channel_name(dev, true, 3u, 8u) == "Mic/Line/Inst 4" &&
                                 prof->channel_name(dev, true, 5u, 8u) == "Line In 6" &&
                                 prof->channel_name(dev, true, 7u, 8u) == "Loopback 2 (R)",
                             "uac2.motu_m6_channel_names");
                }
            }
        }
    }

    // 2b. UAC 2.0 descriptor with bInterfaceProtocol=0x00 (inferred from bcdADC=0x0200)
    //     and AS_GENERAL.bNrChannels=0 inherited via OUTPUT_TERMINAL -> FEATURE_UNIT -> INPUT_TERMINAL.
    {
        Array<u8> c;
        auto push_b = [&](u8 v) { c.push_back(v); };
        auto push_w = [&](u16 v) {
            c.push_back(as<u8>(v & 0xFFu));
            c.push_back(as<u8>((v >> 8) & 0xFFu));
        };
        auto push_d = [&](u32 v) { push_le32(c, v); };

        push_b(9u); push_b(0x02u); push_w(0u); push_b(2u); push_b(1u); push_b(0u); push_b(0x80u); push_b(100u);
        // AC interface with bInterfaceProtocol = 0x00!
        push_b(9u); push_b(0x04u); push_b(0u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x01u); push_b(0x00u); push_b(0u);
        // CS AC HEADER with bcdADC = 0x0200
        push_b(9u); push_b(0x24u); push_b(0x01u); push_w(0x0200u); push_b(0x08u); push_w(56u); push_b(0u);
        // CLOCK_SOURCE id=41
        push_b(8u); push_b(0x24u); push_b(0x0Au); push_b(41u); push_b(0x01u); push_b(0x07u); push_b(0u); push_b(0u);
        // INPUT_TERMINAL id=10 (6ch, clock 41)
        push_b(17u); push_b(0x24u); push_b(0x02u); push_b(10u); push_w(0x0201u); push_b(0u); push_b(41u);
        push_b(6u); push_d(0x3Fu); push_b(0u); push_w(0u); push_b(0u);
        // FEATURE_UNIT id=11 (source=10)
        push_b(10u); push_b(0x24u); push_b(0x06u); push_b(11u); push_b(10u);
        push_d(0x0Fu); push_b(0u);
        // OUTPUT_TERMINAL id=2 (source=11, clock 41)
        push_b(12u); push_b(0x24u); push_b(0x03u); push_b(2u); push_w(0x0101u); push_b(0u); push_b(11u);
        push_b(41u); push_w(0u); push_b(0u);

        // AS interface alt 0 & alt 1 (bInterfaceProtocol = 0x00, AS_GENERAL.bNrChannels = 0)
        push_b(9u); push_b(0x04u); push_b(1u); push_b(0u); push_b(0u); push_b(0x01u); push_b(0x02u); push_b(0x00u); push_b(0u);
        push_b(9u); push_b(0x04u); push_b(1u); push_b(1u); push_b(1u); push_b(0x01u); push_b(0x02u); push_b(0x00u); push_b(0u);
        push_b(16u); push_b(0x24u); push_b(0x01u); push_b(2u); push_b(0u); push_b(1u); push_d(1u);
        push_b(0u); push_d(0u); push_b(0u);
        push_b(6u); push_b(0x24u); push_b(0x02u); push_b(1u); push_b(4u); push_b(24u);
        push_b(7u); push_b(0x05u); push_b(0x82u); push_b(0x05u); push_w(768u); push_b(1u);
        write_le16_at(c.data() + 2u, as<u16>(c.size()));

        auto parsed_r = parse_usb_configuration(c.as_ref());
        st.check(parsed_r.is_ok(), "uac2.proto0_cfg_parse");
        if (parsed_r.is_ok()) {
            UsbDeviceRecord dev{};
            dev.speed = UsbSpeed::High;
            dev.dev_desc.vendor_id = 0x2222u;
            dev.dev_desc.product_id = 0x3333u;
            dev.active_config = parsed_r.value();
            dev.raw_config_bytes = c.clone();
            auto topo_r = parse_usb_audio_topology(dev);
            st.check(topo_r.is_ok() && topo_r.value().version == UsbAudioVersion::Uac2 &&
                         topo_r.value().clock_count == 1u &&
                         topo_r.value().max_channels(true) == 6u,
                     "uac2.proto0_and_term_chain_channels");
        }
    }

    // 3. Generic UAC 1.0 device (zero card profile required, 9-byte bSynchAddress).
    {
        Array<u8> raw_cfg = build_synthetic_uac1_config();
        auto parsed_r = parse_usb_configuration(raw_cfg.as_ref());
        st.check(parsed_r.is_ok(), "uac1.generic_cfg_parse");
        if (parsed_r.is_ok()) {
            UsbDeviceRecord dev{};
            dev.speed = UsbSpeed::Full;
            dev.dev_desc.vendor_id = 0x1234u;
            dev.dev_desc.product_id = 0x5678u;
            dev.active_config = parsed_r.value();
            dev.raw_config_bytes = raw_cfg.clone();

            st.check(find_usb_audio_card_profile(dev) == nullptr, "uac1.no_card_profile");
            st.check(is_usb_audio_device(dev), "uac1.generic_detected");
            auto topo_r = parse_usb_audio_topology(dev);
            st.check(topo_r.is_ok(), "uac1.generic_topo_parse");
            if (topo_r.is_ok()) {
                const UsbAudioTopology& topo = topo_r.value();
                st.check(topo.version == UsbAudioVersion::Uac1 && topo.format_count == 1u &&
                             topo.formats[0].format == UsbAudioPcmFormat::S16Le &&
                             topo.formats[0].channels == 2u &&
                             topo.formats[0].sync_mode == UsbAudioSyncMode::AsyncExplicitFb &&
                             topo.formats[0].fb_ep_addr == 0x83u &&
                             topo.formats[0].ep_supports_pitch_or_freq_ctrl &&
                             topo.formats[0].supports_rate(44100u) &&
                             topo.formats[0].supports_rate(48000u),
                         "uac1.generic_synch_addr_and_rates");
            }
        }
    }

    // 4. UsbAudioPacketizer exact 1-second frame sums + explicit feedback decoding/clamping.
    {
        const u32 rates[4] = {44100u, 48000u, 96000u, 192000u};
        for (u32 rate : rates) {
            UsbAudioPacketizer p_hs;
            const u32 pps_hs = usb_audio_packets_per_sec(UsbSpeed::High, 1u, UsbAudioVersion::Uac2);
            p_hs.configure(rate, pps_hs, 64u);
            u32 sum_hs = 0u;
            for (u32 i = 0u; i < pps_hs; ++i) sum_hs += p_hs.next_packet_frames();
            st.check(pps_hs == 8000u && sum_hs == rate, "uac.packetizer_hs_exact_1s");

            UsbAudioPacketizer p_fs;
            const u32 pps_fs = usb_audio_packets_per_sec(UsbSpeed::Full, 1u, UsbAudioVersion::Uac1);
            p_fs.configure(rate, pps_fs, 256u);
            u32 sum_fs = 0u;
            for (u32 i = 0u; i < pps_fs; ++i) sum_fs += p_fs.next_packet_frames();
            st.check(pps_fs == 1000u && sum_fs == rate, "uac.packetizer_fs_exact_1s");
        }

        // Full-Speed 10.14 LE: 48.000 = 48 << 14 = 0x0C0000 -> Q16.16 = 0x00300000.
        const u8 fb_fs[3] = {0x00u, 0x00u, 0x0Cu};
        st.check(decode_usb_feedback_q16(ByteRef(fb_fs, 3u), UsbSpeed::Full) == (48u << 16),
                 "uac.fb_decode_fs_10_14");
        // High-Speed 16.16 LE: 6.5 frames = 0x00068000.
        const u8 fb_hs[4] = {0x00u, 0x80u, 0x06u, 0x00u};
        st.check(decode_usb_feedback_q16(ByteRef(fb_hs, 4u), UsbSpeed::High) == 0x00068000u,
                 "uac.fb_decode_hs_16_16");
        // UAC 2.0 Full-Speed 4-byte 16.16 LE feedback packet.
        st.check(decode_usb_feedback_q16(ByteRef(fb_hs, 4u), UsbSpeed::Full) == 0x00068000u,
                 "uac.fb_decode_fs_uac2_16_16");

        // Clamping corrupt feedback values.
        UsbAudioPacketizer p_fb;
        p_fb.configure(48000u, 8000u, 16u);
        p_fb.set_explicit_feedback_q16(100u << 16); // Wildly oversized
        st.check(p_fb.next_packet_frames() <= 7u, "uac.fb_clamp_upper");
    }

    // 5. Bit-exact PCM pack/unpack round-trips (S16Le, S24Le3, S24In32Le MSB-aligned, S32Le, F32Le)
    //    with multichannel first_channel offset.
    {
        constexpr u32 kFrames = 8u;
        constexpr u32 kUserCh = 2u;
        constexpr u32 kHwCh = 4u;
        constexpr u32 kFirstCh = 2u;
        f32 src0[kFrames] = {0.0f, 0.25f, -0.5f, 0.75f, -0.9f, 0.5f, -0.25f, 0.125f};
        f32 src1[kFrames] = {-0.125f, 0.5f, -0.75f, 0.25f, 0.0f, -0.9f, 0.75f, -0.5f};
        const f32* src_ptrs[kUserCh] = {src0, src1};

        const UsbAudioPcmFormat fmts[5] = {
            UsbAudioPcmFormat::S16Le,
            UsbAudioPcmFormat::S24Le3,
            UsbAudioPcmFormat::S24In32Le,
            UsbAudioPcmFormat::S32Le,
            UsbAudioPcmFormat::F32Le,
        };
        const f32 tols[5] = {1.0e-4f, 1.0e-6f, 1.0e-6f, 1.0e-7f, 1.0e-7f};

        for (usize fi = 0u; fi < 5u; ++fi) {
            const UsbAudioPcmFormat fmt = fmts[fi];
            const usize sub = as<usize>(usb_audio_subslot_bytes(fmt));
            Array<u8> wire;
            wire.resize(kFrames * kHwCh * sub, u8{0xFF});
            usb_audio_pack_from_f32_planar(
                src_ptrs, kUserCh, kFirstCh, kHwCh, kFrames, fmt, wire.as_mut_ref()
            );

            // Unused lower HW channels (0, 1) must be zeroed.
            bool zeros_ok = true;
            for (usize b = 0u; b < kFirstCh * sub; ++b) {
                if (wire[b] != 0u) zeros_ok = false;
            }
            // S24In32Le must keep LSB byte zeroed.
            if (fmt == UsbAudioPcmFormat::S24In32Le) {
                for (u32 f = 0u; f < kFrames; ++f) {
                    const usize off = (as<usize>(f) * kHwCh + kFirstCh) * 4u;
                    if (wire[off] != 0u) zeros_ok = false;
                }
            }
            st.check(zeros_ok, "uac.pcm_offset_and_lsb_zero");

            f32 dst0[kFrames]{};
            f32 dst1[kFrames]{};
            f32* dst_ptrs[kUserCh] = {dst0, dst1};
            usb_audio_unpack_to_f32_planar(
                wire.as_ref(), fmt, kHwCh, kFirstCh, kUserCh, kFrames, dst_ptrs
            );
            bool rt_ok = true;
            for (u32 f = 0u; f < kFrames; ++f) {
                if (keel::abs(dst0[f] - src0[f]) > tols[fi] ||
                    keel::abs(dst1[f] - src1[f]) > tols[fi]) {
                    rt_ok = false;
                }
            }
            st.check(rt_ok, "uac.pcm_roundtrip_f32");
        }
    }

    keel::println("[PASS] M6.2 Host subsystems (xHCI TBC/TLBPC, MOTU M4 card profile, generic UAC1/UAC2, packetizer, S24In32Le PCM)");
}

struct SyntheticPciSpace {
    keel::u8 cfg[256]{};
};

keel::u32 synth_pci_read32(void* ctx, keel::bare::PcieBdf bdf, keel::u16 reg) noexcept {
    auto* sp = static_cast<const SyntheticPciSpace*>(ctx);
    if (!sp || bdf.bus != 0u || bdf.device != 1u || bdf.function != 0u || reg + 4u > 256u) {
        return 0xFFFFFFFFu;
    }
    return keel::as<keel::u32>(sp->cfg[reg]) |
           (keel::as<keel::u32>(sp->cfg[reg + 1u]) << 8) |
           (keel::as<keel::u32>(sp->cfg[reg + 2u]) << 16) |
           (keel::as<keel::u32>(sp->cfg[reg + 3u]) << 24);
}

void synth_pci_write32(void* ctx, keel::bare::PcieBdf bdf, keel::u16 reg, keel::u32 val) noexcept {
    auto* sp = static_cast<SyntheticPciSpace*>(ctx);
    if (!sp || bdf.bus != 0u || bdf.device != 1u || bdf.function != 0u || reg + 4u > 256u) {
        return;
    }
    sp->cfg[reg] = keel::as<keel::u8>(val & 0xFFu);
    sp->cfg[reg + 1u] = keel::as<keel::u8>((val >> 8) & 0xFFu);
    sp->cfg[reg + 2u] = keel::as<keel::u8>((val >> 16) & 0xFFu);
    sp->cfg[reg + 3u] = keel::as<keel::u8>((val >> 24) & 0xFFu);
}

void dummy_msi_isr(keel::u32 /*irq_num*/, void* /*ctx*/) noexcept {}

void test_m7_1_host_subsystems(keel::bare::tests::TestStats& st) {
    using namespace keel;
    using namespace keel::bare;

    // 1. Multi-span PageBitmapAllocator + gap isolation + max_phys_addr DMA32 ceiling.
    {
        const PhysRange spans[3] = {
            PhysRange{0x10000000ULL, 8ULL * 4096ULL},    // 8 pages < 4 GiB
            PhysRange{0x80000000ULL, 4ULL * 4096ULL},    // 4 pages < 4 GiB (after hole)
            PhysRange{0x100000000ULL, 16ULL * 4096ULL},  // 16 pages >= 4 GiB
        };
        StaticArray<u64, 4> bm{};
        PageBitmapAllocator pa;
        st.check(pa.init_spans(ArrayRef<PhysRange>(spans, 3u), bm.as_mut_ref()).is_ok(),
                 "m7_1.multispan_init");
        st.check(pa.span_count() == 3u && pa.total_pages() == 28u && pa.free_pages() == 28u,
                 "m7_1.multispan_totals");

        // Contiguous 10-page allocation MUST skip the 8-page and 4-page spans (never crossing a hole)
        // and land in the 16-page span at >= 4 GiB.
        const u64 big_hi = pa.alloc_pages(10u, 1u);
        st.check(big_hi == 0x100000000ULL, "m7_1.multispan_no_hole_cross");
        st.check(pa.free_pages(big_hi, 10u).is_ok(), "m7_1.multispan_free_big");

        // DMA32 ceiling (< 4 GiB): allocate all 12 low pages; 13th MUST fail even with 16 high pages free.
        u64 low_addrs[12]{};
        bool all_low_ok = true;
        for (usize i = 0u; i < 12u; ++i) {
            low_addrs[i] = pa.alloc_page(0xFFFFFFFFULL);
            if (low_addrs[i] == 0u || (low_addrs[i] + 4095ULL) > 0xFFFFFFFFULL) {
                all_low_ok = false;
            }
        }
        st.check(all_low_ok, "m7_1.dma32_alloc_below_4g");
        st.check(pa.alloc_page(0xFFFFFFFFULL) == 0u, "m7_1.dma32_ceiling_enforced");

        // High 64-bit allocation must still succeed while DMA32 spans are exhausted.
        const u64 hi_page = pa.alloc_page();
        st.check(hi_page >= 0x100000000ULL, "m7_1.high64_alloc_after_dma32_full");
        st.check(pa.free_pages(hi_page, 1u).is_ok(), "m7_1.high64_free");
        for (usize i = 0u; i < 12u; ++i) {
            st.check(pa.free_pages(low_addrs[i], 1u).is_ok(), "m7_1.dma32_free");
        }
        st.check(pa.free_pages() == pa.total_pages(), "m7_1.multispan_full_reclaim");
    }

    // 2. FDT header memreserve, /reserved-memory child node, root compatible, and arm,gic-v2m-frame.
    {
        Array<u8> strings;
        auto add_str = [&](StringRef s) -> u32 {
            const u32 off = as<u32>(strings.size());
            for (usize i = 0u; i < s.size(); ++i) strings.push_back(as<u8>(s[i]));
            strings.push_back(u8{0});
            return off;
        };
        const u32 s_ac = add_str("#address-cells");
        const u32 s_sc = add_str("#size-cells");
        const u32 s_compat = add_str("compatible");
        const u32 s_reg = add_str("reg");

        Array<u8> structs;
        auto prop_u32 = [&](u32 name_off, u32 val) {
            push_be32(structs, 3u);
            push_be32(structs, 4u);
            push_be32(structs, name_off);
            push_be32(structs, val);
        };
        auto prop_str = [&](u32 name_off, StringRef val) {
            push_be32(structs, 3u);
            push_be32(structs, as<u32>(val.size() + 1u));
            push_be32(structs, name_off);
            push_cstr_padded4(structs, val);
        };
        auto prop_reg2_1 = [&](u64 base, u64 size) {
            push_be32(structs, 3u);
            push_be32(structs, 16u);
            push_be32(structs, s_reg);
            push_be32(structs, as<u32>(base >> 32));
            push_be32(structs, as<u32>(base & 0xFFFFFFFFULL));
            push_be32(structs, as<u32>(size >> 32));
            push_be32(structs, as<u32>(size & 0xFFFFFFFFULL));
        };

        push_be32(structs, 1u);
        push_cstr_padded4(structs, "");
        prop_u32(s_ac, 2u);
        prop_u32(s_sc, 2u);
        prop_str(s_compat, "linux,dummy-virt");

        push_be32(structs, 1u);
        push_cstr_padded4(structs, "reserved-memory");
        prop_u32(s_ac, 2u);
        prop_u32(s_sc, 2u);
        push_be32(structs, 1u);
        push_cstr_padded4(structs, "fw-region@41000000");
        prop_reg2_1(0x41000000ULL, 0x00200000ULL);
        push_be32(structs, 2u);
        push_be32(structs, 2u);

        push_be32(structs, 1u);
        push_cstr_padded4(structs, "intc@8000000");
        prop_u32(s_ac, 2u);
        prop_u32(s_sc, 2u);
        push_be32(structs, 1u);
        push_cstr_padded4(structs, "v2m@8020000");
        prop_str(s_compat, "arm,gic-v2m-frame");
        prop_reg2_1(0x08020000ULL, 0x1000ULL);
        push_be32(structs, 2u);
        push_be32(structs, 2u);

        push_be32(structs, 2u);
        push_be32(structs, 9u);

        // Header (40B) + 8B pad + mem_rsvmap (2 entries * 16B = 32B) + struct + strings.
        const u32 off_rsv = 48u;
        const u32 rsv_bytes = 32u;
        const u32 off_struct = off_rsv + rsv_bytes;
        const u32 off_strings = off_struct + as<u32>(structs.size());
        const u32 total = off_strings + as<u32>(strings.size());

        Array<u8> blob;
        push_be32(blob, 0xD00DFEEDu);
        push_be32(blob, total);
        push_be32(blob, off_struct);
        push_be32(blob, off_strings);
        push_be32(blob, off_rsv);
        push_be32(blob, 17u);
        push_be32(blob, 16u);
        push_be32(blob, 0u);
        push_be32(blob, as<u32>(strings.size()));
        push_be32(blob, as<u32>(structs.size()));
        push_be32(blob, 0u); // align pad to 48
        push_be32(blob, 0u);
        // mem_rsvmap entry 0: 0x40000000, size 0x10000
        push_be32(blob, 0u);
        push_be32(blob, 0x40000000u);
        push_be32(blob, 0u);
        push_be32(blob, 0x00010000u);
        // terminator entry
        push_be32(blob, 0u);
        push_be32(blob, 0u);
        push_be32(blob, 0u);
        push_be32(blob, 0u);
        for (usize i = 0u; i < structs.size(); ++i) blob.push_back(structs[i]);
        for (usize i = 0u; i < strings.size(); ++i) blob.push_back(strings[i]);

        auto res = parse_fdt_summary(blob.as_ref());
        st.check(res.is_ok(), "m7_1.fdt_parse_ok");
        if (res.is_ok()) {
            const FdtSummary& f = res.value();
            st.check(f.root_compatible.as_ref() == "linux,dummy-virt", "m7_1.fdt_root_compat");
            st.check(f.reserved_range_count == 2u, "m7_1.fdt_rsv_count");
            st.check(f.reserved_ranges[0].base == 0x40000000ULL &&
                         f.reserved_ranges[0].size == 0x10000ULL,
                     "m7_1.fdt_memreserve_entry");
            st.check(f.reserved_ranges[1].base == 0x41000000ULL &&
                         f.reserved_ranges[1].size == 0x00200000ULL,
                     "m7_1.fdt_reserved_memory_node");
            st.check(f.gicv2m_base == 0x08020000ULL && f.gicv2m_size == 0x1000ULL,
                     "m7_1.fdt_gicv2m_frame");
            st.check(select_board_for_fdt(f).name == "aarch64-qemu-virt",
                     "m7_1.board_match_fdt_virt");
        }
    }

    // 3. BoardProfile ACPI match + synthetic PCIe 64-bit MSI (0x05) capability programming.
    {
        AcpiInfo acpi{};
        acpi.lapic_phys = 0xFEE00000ULL;
        acpi.cpu_count = 4u;
        const BoardProfile& bp = select_board_for_acpi(acpi);
        st.check(bp.name == "x86_64-uefi-pc", "m7_1.board_match_acpi_x86");

        SyntheticPciSpace sp{};
        sp.cfg[0x00] = 0x86u; sp.cfg[0x01] = 0x80u;
        sp.cfg[0x06] = 0x10u; // Status: Capabilities List bit 4
        sp.cfg[0x34] = 0x50u; // Cap pointer -> MSI at 0x50
        // MSI Cap at 0x50: ID=0x05, Next=0x00, MsgCtrl = 64-bit (bit 7) | PVM (bit 8) = 0x0180
        sp.cfg[0x50] = kPciCapIdMsi;
        sp.cfg[0x51] = 0x00u;
        sp.cfg[0x52] = 0x80u;
        sp.cfg[0x53] = 0x01u;
        // Pre-set mask bit 0 to verify driver clears it.
        sp.cfg[0x60] = 0x01u;

        PcieBus pci;
        st.check(pci.init(PcieConfigOps{&sp, &synth_pci_read32, &synth_pci_write32}, 0u, 0u).is_ok(),
                 "m7_1.synth_pci_init");
        PcieDeviceInfo dev{};
        dev.bdf = PcieBdf{0u, 1u, 0u};
        st.check(pci.find_capability(dev.bdf, kPciCapIdMsi) == 0x50u, "m7_1.pci_find_msi_cap");

        PcieMsiHandle handle{};
        st.check(pci.enable_msi_or_msix(dev, &dummy_msi_isr, nullptr, 2u, handle).is_ok(),
                 "m7_1.pci_enable_msi_64");
        st.check(handle.active && handle.cap_id == kPciCapIdMsi && handle.irq_num >= 48u && handle.irq_num <= 223u,
                 "m7_1.pci_msi_handle_valid");
        st.check(pci.read_cfg32(dev.bdf, 0x54u) == (0xFEE00000u | (2u << 12)), "m7_1.pci_msi_addr_lo");
        st.check(pci.read_cfg32(dev.bdf, 0x58u) == 0u, "m7_1.pci_msi_addr_hi");
        st.check(pci.read_cfg16(dev.bdf, 0x5Cu) == as<u16>(handle.irq_num), "m7_1.pci_msi_data");
        st.check((pci.read_cfg32(dev.bdf, 0x60u) & 1u) == 0u, "m7_1.pci_msi_unmasked");
        st.check((pci.read_cfg16(dev.bdf, 0x52u) & 1u) == 1u, "m7_1.pci_msi_enabled_bit");
        st.check((pci.read_cfg16(dev.bdf, 0x04u) & 0x0400u) != 0u, "m7_1.pci_intx_disabled");

        pci.disable_msi_or_msix(handle);
        st.check(!handle.active && (pci.read_cfg16(dev.bdf, 0x52u) & 1u) == 0u, "m7_1.pci_msi_disabled");
    }

    // 4. Pre-merge coalescing of 64 fragmented adjacent 1-page spans + DMA32 preservation.
    {
        StaticArray<PhysRange, 65> frags{};
        for (usize i = 0u; i < 64u; ++i) {
            frags[i] = PhysRange{0x20000000ULL + as<u64>(i) * 4096ULL, 4096ULL};
        }
        frags[64] = PhysRange{0x120000000ULL, 4ULL * 4096ULL};
        StaticArray<u64, 4> bm{};
        PageBitmapAllocator pa;
        st.check(pa.init_spans(ArrayRef<PhysRange>(frags.data(), 65u), bm.as_mut_ref()).is_ok(),
                 "m7_1.premerge_init");
        st.check(pa.span_count() == 2u && pa.total_pages() == 68u,
                 "m7_1.premerge_coalesced_zero_loss");
    }

    // 5. BoardProfile::match_priority selects specific board (100) over generic arch fallback (10).
    {
        static auto match_rpi5 = [](const FdtSummary& fdt) noexcept -> bool {
            return fdt.root_compatible.as_ref().find("raspberrypi,5") != kInvalidIndex;
        };
        static const BoardProfile kFakeRpi5{
            StringRef("test-rpi5-specific"),
            Limits<u64>::kMax,
            100u,
            match_rpi5,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
        };
        st.check(register_board_profile(kFakeRpi5).is_ok(), "m7_1.board_register_specific");
        FdtSummary fdt{};
        fdt.root_compatible.assign("raspberrypi,5-model-b");
        fdt.gicd_base = 0x107FFF9000ULL;
        fdt.pcie_ecam_base = 0x1F00000000ULL;
        st.check(select_board_for_fdt(fdt).name == "test-rpi5-specific",
                 "m7_1.board_match_priority_wins");
    }

    keel::println("[PASS] M7.1 Host subsystems (multi-span PageBitmapAllocator, pre-merge, DMA32 ceiling, FDT memreserve/gicv2m, BoardProfile prio, PCIe MSI)");
}

void test_m7_2_host_subsystems(keel::bare::tests::TestStats& st) {
    using namespace keel;
    using namespace keel::bare;

    // 1. XhciControllerProfile lookup & Intel PCH quirks.
    {
        const XhciControllerProfile* intel = find_xhci_controller_profile(0x8086u, 0x9D2Fu);
        st.check(intel != nullptr && intel->name == "intel-pch-xhci" && !intel->is_virtualized,
                 "m7_2.xhci_prof_intel");
        const XhciControllerProfile* qemu = find_xhci_controller_profile(0x1B36u, 0x000Du);
        st.check(qemu != nullptr && qemu->name == "qemu-xhci" &&
                     qemu->use_explicit_isoch_frame_id && qemu->is_virtualized,
                 "m7_2.xhci_prof_qemu");
        const XhciControllerProfile* generic = find_xhci_controller_profile(0x1B21u, 0x1242u);
        st.check(generic == nullptr, "m7_2.xhci_prof_generic_null");

        // Adaptive Isochronous queue depth (virtualized vs physical hardware).
        st.check(usb_audio_compute_target_in_flight(1000u, true) == 32u,
                 "m7_2.isoch_depth_virt_fs");
        st.check(usb_audio_compute_target_in_flight(1000u, false) == 8u,
                 "m7_2.isoch_depth_phys_fs");
        st.check(usb_audio_compute_target_in_flight(8000u, false) == 32u,
                 "m7_2.isoch_depth_phys_hs_125us");
        st.check(usb_audio_compute_target_in_flight(4000u, false) == 16u,
                 "m7_2.isoch_depth_phys_hs_250us");

        // Self-healing Isochronous Frame ID scheduler (bypass, seed, wrap guard, stall re-seed).
        {
            bool seeded = false;
            u16 next_fid = 0u;
            const auto b0 = usb_audio_schedule_isoch_frame(
                false, false, UsbSpeed::Full, 1u, 800u, 0u, seeded, next_fid);
            const auto b1 = usb_audio_schedule_isoch_frame(
                true, true, UsbSpeed::Full, 1u, 800u, 0u, seeded, next_fid);
            const auto b2 = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::High, 1u, 800u, 0u, seeded, next_fid);
            st.check(b0.sia && b0.frame_id == 0u &&
                         b1.sia && b1.frame_id == 0u &&
                         b2.sia && b2.frame_id == 0u &&
                         !seeded,
                     "m7_2.isoch_sched_bypass");

            const auto s0 = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::Full, 1u, 800u, 0u, seeded, next_fid);
            const auto s1 = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::Full, 1u, 800u, 1u, seeded, next_fid);
            st.check(!s0.sia && s0.frame_id == 104u &&
                         !s1.sia && s1.frame_id == 105u &&
                         seeded,
                     "m7_2.isoch_sched_seed_and_step");

            // Wrap boundary guard: fid=2000 explicit, 2001..2047 and 0..15 (63 pkts) guarded SIA=1, fid=16 resumes explicit.
            bool wrap_seeded = false;
            u16 wrap_fid = 0u;
            const auto w0 = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::Full, 1u, as<u16>(1996u << 3), 0u, wrap_seeded, wrap_fid);
            bool guard_all_sia = true;
            for (u32 i = 0u; i < 63u; ++i) {
                const u16 mf = as<u16>(((1997u + i) & 0x07FFu) << 3);
                const auto g = usb_audio_schedule_isoch_frame(
                    true, false, UsbSpeed::Full, 1u, mf, 4u, wrap_seeded, wrap_fid);
                if (!g.sia || g.frame_id != 0u) guard_all_sia = false;
            }
            const auto w_resume = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::Full, 1u, as<u16>(12u << 3), 4u, wrap_seeded, wrap_fid);
            st.check(!w0.sia && w0.frame_id == 2000u &&
                         guard_all_sia &&
                         !w_resume.sia && w_resume.frame_id == 16u,
                     "m7_2.isoch_sched_wrap_guard");

            // Host VM stall re-seed: cur_fid jumps 300 ahead of next_fid (200) -> ahead=1748 > 512.
            bool stall_seeded = true;
            u16 stall_fid = 200u;
            const auto r0 = usb_audio_schedule_isoch_frame(
                true, false, UsbSpeed::Full, 1u, as<u16>(500u << 3), 4u, stall_seeded, stall_fid);
            st.check(!r0.sia && r0.frame_id == 504u,
                     "m7_2.isoch_sched_stall_reseed");
        }

        const u16 switchable_ids[] = {0x1E31u, 0x8C31u, 0x8CB1u, 0x9C31u, 0x9CB1u, 0x0F35u, 0x22B5u};
        bool all_sw = true;
        for (u16 id : switchable_ids) {
            if (!intel_xhci_is_switchable_pci_id(id)) all_sw = false;
        }
        st.check(all_sw, "m7_2.intel_switchable_ids");

        const u16 modern_ids[] = {0x9D2Fu, 0xA12Fu, 0xA36Du, 0x98EDu, 0x8A13u, 0xA0EDu, 0x51EDu, 0x7AE0u};
        bool none_mod = true;
        for (u16 id : modern_ids) {
            if (intel_xhci_is_switchable_pci_id(id)) none_mod = false;
        }
        st.check(none_mod, "m7_2.intel_modern_not_switchable");

        // USBLEGCTLSTS sanitization: clear SMI enables, preserve RO [20:16], assert RW1C [31:29].
        const u32 raw = 0x0015E011u;
        const u32 san = intel_xhci_sanitize_usblegctlsts(raw);
        st.check(san == 0xE0150000u, "m7_2.intel_usblegctlsts_sanitize");
    }

    // 2. GOP PixelFormat::BitMask encoding across 8-bit and 10-bit masks.
    {
        FramebufferInfo fb{};
        fb.phys_base = 0xE0000000ULL;
        fb.width = 1920u;
        fb.height = 1080u;
        fb.pitch_bytes = 1920u * 4u;

        // BGRX8888 via BitMask.
        st.check(fb.configure_bitmasks(0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0u) && fb.is_valid(),
                 "m7_2.gop_bitmask_bgrx_valid");
        st.check(fb.encode_rgb(0xAAu, 0xBBu, 0xCCu, 0xFFu) == 0x00AABBCCu,
                 "m7_2.gop_bitmask_bgrx_encode");

        // RGBX8888 via BitMask.
        st.check(fb.configure_bitmasks(0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0u) && fb.is_valid(),
                 "m7_2.gop_bitmask_rgbx_valid");
        st.check(fb.encode_rgb(0x11u, 0x22u, 0x33u, 0xFFu) == 0x00332211u,
                 "m7_2.gop_bitmask_rgbx_encode");

        // 10-bit RGB10A2 via BitMask.
        st.check(fb.configure_bitmasks(0x3FF00000u, 0x000FFC00u, 0x000003FFu, 0xC0000000u) && fb.is_valid(),
                 "m7_2.gop_bitmask_rgb10_valid");
        st.check(fb.encode_rgb(0xFFu, 0x00u, 0xFFu, 0xFFu) == 0xFFF003FFu,
                 "m7_2.gop_bitmask_rgb10_encode");

        // Zero masks rejected.
        st.check(!fb.configure_bitmasks(0u, 0u, 0u, 0u) && !fb.is_valid(),
                 "m7_2.gop_bitmask_zero_rejected");
    }

    // 3. PS/2 Set 1 Scancode Decoder (letters, Shift, CapsLock, E0 extended, Enter/Esc/Backspace).
    {
        Ps2ScancodeDecoder dec;
        Ps2KeyEvent ev{};

        // 'a' make & break
        st.check(dec.feed_byte(0x1Eu, ev) && ev.pressed && ev.ascii == 'a', "m7_2.ps2_a_press");
        st.check(dec.feed_byte(0x9Eu, ev) && !ev.pressed && ev.ascii == '\0', "m7_2.ps2_a_release");

        // Left Shift + 'a' -> 'A', Left Shift + '1' -> '!'
        st.check(dec.feed_byte(0x2Au, ev) && dec.shift_down(), "m7_2.ps2_lshift_down");
        st.check(dec.feed_byte(0x1Eu, ev) && ev.pressed && ev.ascii == 'A', "m7_2.ps2_shift_a");
        st.check(dec.feed_byte(0x02u, ev) && ev.pressed && ev.ascii == '!', "m7_2.ps2_shift_1");
        st.check(dec.feed_byte(0xAAu, ev) && !dec.shift_down(), "m7_2.ps2_lshift_up");

        // CapsLock toggle + Shift inversion
        st.check(dec.feed_byte(0x3Au, ev) && dec.caps_lock(), "m7_2.ps2_caps_on");
        st.check(dec.feed_byte(0x1Eu, ev) && ev.pressed && ev.ascii == 'A', "m7_2.ps2_caps_a");
        st.check(dec.feed_byte(0x36u, ev) && dec.shift_down(), "m7_2.ps2_rshift_down");
        st.check(dec.feed_byte(0x1Eu, ev) && ev.pressed && ev.ascii == 'a', "m7_2.ps2_caps_shift_a");
        st.check(dec.feed_byte(0xB6u, ev) && !dec.shift_down(), "m7_2.ps2_rshift_up");
        st.check(dec.feed_byte(0x3Au, ev) && !dec.caps_lock(), "m7_2.ps2_caps_off");

        // Extended prefix E0: Arrow Up has no ASCII; extended Enter yields '\n'.
        st.check(!dec.feed_byte(0xE0u, ev), "m7_2.ps2_e0_prefix");
        st.check(dec.feed_byte(0x48u, ev) && ev.extended && ev.pressed && ev.ascii == '\0',
                 "m7_2.ps2_arrow_up");
        st.check(!dec.feed_byte(0xE0u, ev), "m7_2.ps2_e0_enter_prefix");
        st.check(dec.feed_byte(0x1Cu, ev) && ev.extended && ev.pressed && ev.ascii == '\n',
                 "m7_2.ps2_ext_enter");

        // Esc & Backspace
        st.check(dec.feed_byte(0x01u, ev) && ev.pressed && ev.ascii == '\x1B', "m7_2.ps2_esc");
        st.check(dec.feed_byte(0x0Eu, ev) && ev.pressed && ev.ascii == '\b', "m7_2.ps2_backspace");

        // Safe Host probe
        Ps2Keyboard kbd;
        st.check(kbd.init().is_err() && !kbd.is_present() && kbd.poll_ascii() == '\0',
                 "m7_2.ps2_host_safe_probe");
    }

    // 4. PcieBus > 32 functions (40 synthetic functions) + non-destructive active Display BAR protection.
    {
        struct FakeLaptopPci {
            u32 regs[2][32][16]{};
            bool display_cmd_disabled = false;
            bool display_bar_probed = false;
        };
        FakeLaptopPci fake{};
        // Fill buses 0..1, devices 0..19 -> 40 valid functions.
        for (u32 b = 0u; b < 2u; ++b) {
            for (u32 d = 0u; d < 20u; ++d) {
                fake.regs[b][d][0] = 0x8086u | ((0x1000u + b * 32u + d) << 16);
                fake.regs[b][d][1] = 0x0002u; // Memory Space enabled
                fake.regs[b][d][2] = 0x08800000u;
                fake.regs[b][d][3] = 0u;
            }
        }
        // Make 00:02.0 an active Display Controller (class 0x03) with a 64-bit BAR0 @ 0x4000000000.
        fake.regs[0][2][1] = 0x0006u; // Memory Space + Bus Master active (UEFI GOP scanout)
        fake.regs[0][2][2] = 0x03000000u;
        fake.regs[0][2][4] = 0x0000000Cu; // 64-bit prefetchable MMIO BAR0 low
        fake.regs[0][2][5] = 0x00000040u; // 64-bit BAR0 high

        auto read32_fn = [](void* ctx, PcieBdf bdf, u16 reg) noexcept -> u32 {
            auto* f = static_cast<FakeLaptopPci*>(ctx);
            if (bdf.bus >= 2u || bdf.device >= 20u || bdf.function != 0u) return 0xFFFFFFFFu;
            const usize idx = as<usize>(reg >> 2);
            if (idx >= 16u) return 0u;
            return f->regs[bdf.bus][bdf.device][idx];
        };
        auto write32_fn = [](void* ctx, PcieBdf bdf, u16 reg, u32 val) noexcept {
            auto* f = static_cast<FakeLaptopPci*>(ctx);
            if (bdf.bus >= 2u || bdf.device >= 20u || bdf.function != 0u) return;
            const usize idx = as<usize>(reg >> 2);
            if (idx >= 16u) return;
            if (bdf.bus == 0u && bdf.device == 2u) {
                if (idx == 1u && (val & 0x0002u) == 0u) f->display_cmd_disabled = true;
                if (idx == 4u && val == 0xFFFFFFFFu) f->display_bar_probed = true;
            }
            f->regs[bdf.bus][bdf.device][idx] = val;
        };

        PcieBus pci;
        st.check(pci.init(PcieConfigOps{&fake, read32_fn, write32_fn}, 0u, 1u).is_ok(),
                 "m7_2.pcie_256_init");
        auto er = pci.enumerate();
        st.check(er.is_ok() && er.value() == 40u, "m7_2.pcie_enumerated_40_funcs");
        const PcieDeviceInfo* gpu = pci.find_by_class(0x03u, 0x00u, 0x00u);
        st.check(gpu != nullptr &&
                     !fake.display_cmd_disabled &&
                     !fake.display_bar_probed &&
                     gpu->bars[0].is_mmio &&
                     gpu->bars[0].is_64bit &&
                     gpu->bars[0].phys_addr == 0x0000004000000000ULL,
                 "m7_2.pcie_active_display_bar_preserved");
        pci.reset();
    }

    keel::println("[PASS] M7.2 Host subsystems (XhciControllerProfile Intel PCH, GOP BitMask, PS/2 Set 1 decoder, PcieBus 256+GPU safe)");
}

void test_virtio_gpu_wire_layout(keel::bare::tests::TestStats& st) {
    using namespace keel::bare;
    st.check(sizeof(VirtioGpuCtrlHdr) == 24u, "vgpu.ctrl_hdr_size");
    st.check(sizeof(VirtioGpuRect) == 16u, "vgpu.rect_size");
    st.check(sizeof(VirtioGpuBox) == 24u, "vgpu.box_size");
    st.check(sizeof(VirtioGpuDisplayOne) == 24u, "vgpu.display_one_size");
    st.check(sizeof(VirtioGpuRespDisplayInfo) == 408u, "vgpu.resp_display_info_size");
    st.check(sizeof(VirtioGpuResourceCreate2d) == 40u, "vgpu.res_create_2d_size");
    st.check(sizeof(VirtioGpuResourceUnref) == 32u, "vgpu.res_unref_size");
    st.check(sizeof(VirtioGpuSetScanout) == 48u, "vgpu.set_scanout_size");
    st.check(sizeof(VirtioGpuResourceFlush) == 48u, "vgpu.res_flush_size");
    st.check(sizeof(VirtioGpuTransferToHost2d) == 56u, "vgpu.transfer_2d_size");
    st.check(sizeof(VirtioGpuMemEntry) == 16u, "vgpu.mem_entry_size");
    st.check(sizeof(VirtioGpuResourceAttachBacking) == 32u, "vgpu.attach_backing_size");
    st.check(sizeof(VirtioGpuResourceDetachBacking) == 32u, "vgpu.detach_backing_size");
    st.check(sizeof(VirtioGpuCursorPos) == 16u, "vgpu.cursor_pos_size");
    st.check(sizeof(VirtioGpuUpdateCursor) == 56u, "vgpu.update_cursor_size");
    st.check(sizeof(VirtioGpuGetCapsetInfo) == 32u, "vgpu.get_capset_info_size");
    st.check(sizeof(VirtioGpuRespCapsetInfo) == 40u, "vgpu.resp_capset_info_size");
    st.check(sizeof(VirtioGpuGetCapset) == 32u, "vgpu.get_capset_size");
    st.check(sizeof(VirtioGpuCtxCreate) == 96u, "vgpu.ctx_create_size");
    st.check(sizeof(VirtioGpuCtxDestroy) == 24u, "vgpu.ctx_destroy_size");
    st.check(sizeof(VirtioGpuCtxResource) == 32u, "vgpu.ctx_resource_size");
    st.check(sizeof(VirtioGpuResourceCreate3d) == 72u, "vgpu.res_create_3d_size");
    st.check(sizeof(VirtioGpuTransferHost3d) == 72u, "vgpu.transfer_3d_size");
    st.check(sizeof(VirtioGpuCmdSubmit) == 32u, "vgpu.cmd_submit_size");
    VirtioGpuDevice dev{};
    st.check(!dev.is_initialized() && !dev.has_virgl() && dev.virgl_glsl_level() == 0u, "vgpu.host_default_uninit");
    keel::println("[PASS] VirtIO-GPU 2D/3D/Cursor wire layout checks");
}

bool check_tgsi_structure(keel::StringRef tgsi, keel::StringRef header) {
    if (!tgsi.starts_with(header)) return false;
    if (tgsi.find("\nEND\n") == keel::StringRef::npos && !tgsi.ends_with("END\n")) return false;
    keel::i32 depth = 0;
    keel::usize pos = 0u;
    while (pos < tgsi.size()) {
        const keel::usize ls = pos;
        while (pos < tgsi.size() && tgsi[pos] != '\n') ++pos;
        const keel::StringRef line(tgsi.data() + ls, pos - ls);
        if (pos < tgsi.size()) ++pos;
        if (line.starts_with("UIF ") || line.starts_with("IF ")) ++depth;
        else if (line == "ENDIF") --depth;
        if (depth < 0) return false;
    }
    return depth == 0;
}

void test_virgl_glsl_to_tgsi(keel::bare::tests::TestStats& st) {
    using namespace keel::bare;
    // 1. Quad-like VS with gl_VertexID, layout(location), ternary, and varying outputs
    const keel::StringRef vs1_src = R"(
#version 300 es
precision highp float;
layout(location = 0) in vec4 a_Rect;
layout(location = 2) in vec4 a_Fill;
layout(location = 4) in vec4 a_Params;
uniform vec2 u_Viewport;
out vec2 v_LocalPx;
out vec4 v_Fill;
void main() {
    vec2 corner;
    if (gl_VertexID == 0)      corner = vec2(0.0, 0.0);
    else if (gl_VertexID == 1) corner = vec2(1.0, 0.0);
    else if (gl_VertexID == 2) corner = vec2(1.0, 1.0);
    else                       corner = vec2(0.0, 1.0);
    float pad = (a_Params.x > 0.0 || a_Params.y > 0.0) ? 1.5 : 0.0;
    vec2 posPx = a_Rect.xy - vec2(pad) + corner * (a_Rect.zw + vec2(pad * 2.0));
    v_LocalPx = posPx - (a_Rect.xy + a_Rect.zw * 0.5);
    v_Fill = a_Fill;
    vec2 ndc = (posPx / max(u_Viewport, vec2(1.0))) * 2.0 - 1.0;
    ndc.y = -ndc.y;
    gl_Position = vec4(ndc, 0.0, 1.0);
}
)";
    // 2. Fragment shader with helper functions, uniform array, unrolled loop + break, discard, early return, texture
    const keel::StringRef fs1_src = R"(
#version 300 es
precision highp float;
in vec2 v_LocalPx;
in vec4 v_Fill;
uniform sampler2D u_Tex;
uniform int u_ClipCount;
uniform vec4 u_ClipRects[4];
uniform vec4 u_ClipRadii;
out vec4 FragColor;
float sdRoundedBox(vec2 p, vec2 b, float r) {
    float rr = min(r, min(b.x, b.y));
    vec2 q = abs(p) - b + vec2(rr);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - rr;
}
float clipRadiusAt(int idx) {
    if (idx == 0) return u_ClipRadii.x;
    if (idx == 1) return u_ClipRadii.y;
    if (idx == 2) return u_ClipRadii.z;
    return u_ClipRadii.w;
}
float computeRoundedClipCov() {
    float cov = 1.0;
    for (int i = 0; i < 4; ++i) {
        if (i >= u_ClipCount) break;
        float d = sdRoundedBox(v_LocalPx - u_ClipRects[i].xy, u_ClipRects[i].zw, clipRadiusAt(i));
        cov = min(cov, 1.0 - smoothstep(-0.65, 0.65, d));
    }
    return cov;
}
void main() {
    float clipCov = 1.0;
    if (u_ClipCount > 0) {
        clipCov = computeRoundedClipCov();
        if (clipCov <= 0.001) discard;
    }
    vec4 t = texture(u_Tex, v_LocalPx * 0.01);
    if (t.a <= 0.001) {
        FragColor = vec4(v_Fill.rgb, v_Fill.a * clipCov);
        return;
    }
    FragColor = vec4(t.rgb * v_Fill.rgb, t.a * v_Fill.a * clipCov);
}
)";
    auto vs1 = glsl_to_tgsi(VirglShaderStage::Vertex, vs1_src);
    auto fs1 = glsl_to_tgsi(VirglShaderStage::Fragment, fs1_src);
    st.check(vs1.is_ok(), "tgsi.vs1_ok");
    st.check(fs1.is_ok(), "tgsi.fs1_ok");
    if (vs1.is_ok() && fs1.is_ok()) {
        st.check(link_tgsi_varyings(vs1.value(), fs1.value()).is_ok(), "tgsi.link1_ok");
        st.check(check_tgsi_structure(vs1.value().tgsi.as_ref(), "VERT\n"), "tgsi.vs1_struct");
        st.check(check_tgsi_structure(fs1.value().tgsi.as_ref(), "FRAG\n"), "tgsi.fs1_struct");
        st.check(vs1.value().uses_vertex_id, "tgsi.vs1_vertex_id");
        st.check(vs1.value().tgsi.as_ref().find("VERTEXID") != keel::StringRef::npos, "tgsi.vs1_dcl_sv");
        st.check(fs1.value().uses_discard, "tgsi.fs1_discard");
        st.check(fs1.value().tgsi.as_ref().find("KILL_IF ") != keel::StringRef::npos, "tgsi.fs1_kill_if");
        st.check(fs1.value().tgsi.as_ref().find("TEX ") != keel::StringRef::npos, "tgsi.fs1_tex");
        st.check(fs1.value().sampler_count == 1u, "tgsi.fs1_samplers");
        st.check(fs1.value().const_vec4_count >= 6u, "tgsi.fs1_consts");
    }

    // 3. Instanced gradient VS/FS with gl_InstanceID, bitops, flat int varying, texelFetch
    const keel::StringRef vs2_src = R"(
#version 300 es
precision highp float;
uniform vec2 u_Viewport;
uniform highp int u_FirstGrad;
uniform highp sampler2D u_GradData;
flat out highp int v_GradIdx;
out vec2 v_ScreenPx;
void main() {
    highp int gradIdx = u_FirstGrad + gl_InstanceID;
    highp int row = gradIdx >> 6;
    highp int baseX = (gradIdx & 63) << 4;
    vec4 rect = texelFetch(u_GradData, ivec2(baseX, row), 0);
    v_GradIdx = gradIdx;
    v_ScreenPx = rect.xy;
    vec2 ndc = (rect.xy / max(u_Viewport, vec2(1.0))) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
}
)";
    const keel::StringRef fs2_src = R"(
#version 300 es
precision highp float;
uniform highp sampler2D u_GradData;
flat in highp int v_GradIdx;
in vec2 v_ScreenPx;
out vec4 FragColor;
vec4 fetchGrad(highp int baseX, highp int row, highp int slot) {
    return texelFetch(u_GradData, ivec2(baseX + slot, row), 0);
}
void main() {
    highp int row = v_GradIdx >> 6;
    highp int baseX = (v_GradIdx & 63) << 4;
    vec4 c0 = fetchGrad(baseX, row, 4);
    bool hasFill = (c0.a > 0.001);
    if (!hasFill) discard;
    FragColor = vec4(pow(max(c0.rgb, vec3(0.0)), vec3(1.0 / 1.8)), c0.a);
}
)";
    auto vs2 = glsl_to_tgsi(VirglShaderStage::Vertex, vs2_src);
    auto fs2 = glsl_to_tgsi(VirglShaderStage::Fragment, fs2_src);
    st.check(vs2.is_ok(), "tgsi.vs2_ok");
    st.check(fs2.is_ok(), "tgsi.fs2_ok");
    if (vs2.is_ok() && fs2.is_ok()) {
        st.check(link_tgsi_varyings(vs2.value(), fs2.value()).is_ok(), "tgsi.link2_ok");
        st.check(check_tgsi_structure(vs2.value().tgsi.as_ref(), "VERT\n"), "tgsi.vs2_struct");
        st.check(check_tgsi_structure(fs2.value().tgsi.as_ref(), "FRAG\n"), "tgsi.fs2_struct");
        st.check(vs2.value().uses_instance_id, "tgsi.vs2_instance_id");
        st.check(vs2.value().tgsi.as_ref().find("TXF ") != keel::StringRef::npos, "tgsi.vs2_txf");
        st.check(fs2.value().tgsi.as_ref().find("TXF ") != keel::StringRef::npos, "tgsi.fs2_txf");
        st.check(fs2.value().tgsi.as_ref().find("CONSTANT\n") != keel::StringRef::npos, "tgsi.fs2_flat_const");
    }

    // 4. Preprocessor #ifdef / #else / #define ES2-compat preamble
    const keel::StringRef fs3_src = R"(
#version 300 es
precision highp float;
#define varying in
#define texture2D texture
#define gl_FragColor frag_OutColor
out vec4 frag_OutColor;
uniform sampler2D u_DataTex;
uniform vec4 u_Params[8];
varying vec2 v_uv;
void main() {
    gl_FragColor = texture2D(u_DataTex, v_uv) + u_Params[0];
}
)";
    auto fs3 = glsl_to_tgsi(VirglShaderStage::Fragment, fs3_src);
    st.check(fs3.is_ok() && check_tgsi_structure(fs3.value().tgsi.as_ref(), "FRAG\n"), "tgsi.fs3_es2_macros");

    // 5. Polar sonar fragment shader with atan(y, x), atan(x), mod, int cast, u_Params[8], early return
    const keel::StringRef fs4_src = R"(
#version 300 es
precision highp float;
#define varying in
#define texture2D texture
#define gl_FragColor frag_OutColor
out vec4 frag_OutColor;
varying vec2 v_uv;
uniform vec4 u_PlotRect;
uniform vec4 u_Params[8];
uniform sampler2D u_DataTex;
uniform sampler2D u_LutTex;
void main() {
    vec2 p = v_uv * 2.0 - 1.0;
    float r = length(p);
    if (r > 1.0) {
        gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    int mode = int(u_Params[0].x + 0.5);
    float ang = mod(atan(p.x, p.y) + atan(r) + 6.2831853, 6.2831853);
    vec4 data = texture2D(u_DataTex, vec2(r, ang * 0.1591549));
    vec4 col = texture2D(u_LutTex, vec2(data.r + float(mode) * 0.0, 0.5));
    gl_FragColor = vec4(col.rgb, 1.0);
}
)";
    auto fs4 = glsl_to_tgsi(VirglShaderStage::Fragment, fs4_src);
    st.check(fs4.is_ok(), "tgsi.fs4_sonar_atan_ok");
    if (fs4.is_ok()) {
        st.check(check_tgsi_structure(fs4.value().tgsi.as_ref(), "FRAG\n"), "tgsi.fs4_sonar_struct");
        st.check(fs4.value().sampler_count == 2u, "tgsi.fs4_sonar_samplers");
    }
    keel::println("[PASS] VirGL GLSL ES 3.0/2.0 -> TGSI compiler tests");
}

void test_edid_and_video_cmdline(keel::bare::tests::TestStats& st) {
    using namespace keel::bare;
    auto make_edid = [](keel::u32 w, keel::u32 h, keel::u32 w_mm, keel::u32 h_mm,
                        keel::u8 cm_w, keel::u8 cm_h) -> keel::StaticArray<keel::u8, 128> {
        keel::StaticArray<keel::u8, 128> b{};
        b[0] = 0x00u; b[1] = 0xFFu; b[2] = 0xFFu; b[3] = 0xFFu;
        b[4] = 0xFFu; b[5] = 0xFFu; b[6] = 0xFFu; b[7] = 0x00u;
        b[21] = cm_w;
        b[22] = cm_h;
        keel::u8* d = b.data() + 54u;
        d[0] = 0x36u; d[1] = 0x74u; // non-zero pixel clock
        d[2] = keel::as<keel::u8>(w & 0xFFu);
        d[4] = keel::as<keel::u8>(((w >> 8u) & 0x0Fu) << 4u);
        d[5] = keel::as<keel::u8>(h & 0xFFu);
        d[7] = keel::as<keel::u8>(((h >> 8u) & 0x0Fu) << 4u);
        d[12] = keel::as<keel::u8>(w_mm & 0xFFu);
        d[13] = keel::as<keel::u8>(h_mm & 0xFFu);
        d[14] = keel::as<keel::u8>((((w_mm >> 8u) & 0x0Fu) << 4u) | ((h_mm >> 8u) & 0x0Fu));
        keel::u32 sum = 0u;
        for (keel::usize i = 0u; i < 127u; ++i) sum += keel::as<keel::u32>(b[i]);
        b[127] = keel::as<keel::u8>((256u - (sum & 0xFFu)) & 0xFFu);
        return b;
    };

    const auto edid2k = make_edid(2560u, 1600u, 344u, 215u, 34u, 22u);
    auto r2k = parse_edid(keel::ByteRef(edid2k.data(), edid2k.size()));
    st.check(r2k.is_ok(), "edid.2k_ok");
    if (r2k.is_ok()) {
        st.check(r2k.value().preferred_width == 2560u && r2k.value().preferred_height == 1600u, "edid.2k_dims");
        st.check(r2k.value().width_mm == 344u && r2k.value().height_mm == 215u, "edid.2k_mm");
        st.check(r2k.value().computed_dpi() == 189u, "edid.2k_dpi_189");
    }

    const auto edid1080 = make_edid(1920u, 1080u, 531u, 299u, 53u, 30u);
    auto r1080 = parse_edid(keel::ByteRef(edid1080.data(), edid1080.size()));
    st.check(r1080.is_ok(), "edid.1080_ok");
    if (r1080.is_ok()) {
        st.check(r1080.value().preferred_width == 1920u && r1080.value().preferred_height == 1080u, "edid.1080_dims");
        st.check(r1080.value().computed_dpi() == 92u, "edid.1080_dpi_92");
    }

    auto bad = edid2k;
    bad[127] ^= 0x55u;
    st.check(parse_edid(keel::ByteRef(bad.data(), bad.size())).is_err(), "edid.bad_checksum");

    // EDID 1.4 aspect ratio encoding: byte[22] == 0 -> must NOT compute cm fallback size.
    const auto edidAspect = make_edid(1920u, 1200u, 0u, 0u, 16u, 0u);
    auto rAspect = parse_edid(keel::ByteRef(edidAspect.data(), edidAspect.size()));
    st.check(rAspect.is_ok(), "edid.aspect_ok");
    if (rAspect.is_ok()) {
        st.check(rAspect.value().width_mm == 0u && rAspect.value().height_mm == 0u, "edid.aspect_zero_mm");
        st.check(rAspect.value().computed_dpi() == 0u, "edid.aspect_zero_dpi");
    }

    const auto ov1 = parse_boot_video_cmdline("video=1920x1200@144");
    st.check(ov1.has_resolution && ov1.width == 1920u && ov1.height == 1200u && ov1.dpi == 144u, "cmdline.video_1920");

    const auto ov2 = parse_boot_video_cmdline("foo=1 keel.video=2560x1600@192dpi bar");
    st.check(ov2.has_resolution && ov2.width == 2560u && ov2.height == 1600u && ov2.dpi == 192u, "cmdline.keel_video_2560");

    const auto ovBad = parse_boot_video_cmdline("video=100x50@999");
    st.check(!ovBad.has_resolution, "cmdline.reject_tiny");

    FramebufferInfo fb{};
    fb.width = 2560u;
    fb.height = 1600u;
    fb.width_mm = 344u;
    fb.height_mm = 215u;
    st.check(fb.effective_dpi() == 189u, "fb.effective_dpi_from_mm");
    fb.dpi_hint = 144u;
    st.check(fb.effective_dpi() == 144u, "fb.effective_dpi_hint_wins");

    keel::println("[PASS] EDID, boot video cmdline, and FramebufferInfo DPI tests");
}

void test_mtrr_wc_planner(keel::bare::tests::TestStats& st, keel::bare::PageBitmapAllocator& pages) {
    using namespace keel::bare;

    // 1. Default UC, target 12 MiB framebuffer -> split into 8 MiB + 4 MiB WC ranges.
    {
        keel::StaticArray<MtrrVarRange, 1> cur{};
        cur[0].phys_base_msr = 0x00000000ULL | kMtrrTypeWb;
        cur[0].phys_mask_msr = (~(0x80000000ULL - 1ULL) & 0x000FFFFFFFFFF000ULL) | (1ULL << 11);
        auto r = plan_mtrr_wc_ranges(keel::ArrayRef<MtrrVarRange>(cur.data(), 1u),
                                     kMtrrTypeUc, 10u, 40u, 0xE0000000ULL, 12ULL * 1024ULL * 1024ULL);
        st.check(r.is_ok(), "mtrr.split_12m_ok");
        if (r.is_ok()) {
            const auto& p = r.value();
            st.check(p.added_wc_ranges == 2u, "mtrr.split_12m_two_ranges");
            st.check(p.covered_bytes == 12ULL * 1024ULL * 1024ULL, "mtrr.split_12m_bytes");
            const auto ref = keel::ArrayRef<MtrrVarRange>(p.ranges, p.count);
            st.check(eval_mtrr_effective_type(ref, kMtrrTypeUc, 0x100000ULL, 40u) == kMtrrTypeWb, "mtrr.ram_stays_wb");
            st.check(eval_mtrr_effective_type(ref, kMtrrTypeUc, 0xE0000000ULL, 40u) == kMtrrTypeWc, "mtrr.fb_start_wc");
            st.check(eval_mtrr_effective_type(ref, kMtrrTypeUc, 0xE0BFF000ULL, 40u) == kMtrrTypeWc, "mtrr.fb_end_wc");
        }
    }

    // 2. Overlapping UC range carved around 8 MiB framebuffer at 0xE0000000.
    {
        keel::StaticArray<MtrrVarRange, 1> cur{};
        cur[0].phys_base_msr = 0xE0000000ULL | kMtrrTypeUc;
        cur[0].phys_mask_msr = (~(0x02000000ULL - 1ULL) & 0x000FFFFFFFFFF000ULL) | (1ULL << 11); // 32 MiB UC
        auto r = plan_mtrr_wc_ranges(keel::ArrayRef<MtrrVarRange>(cur.data(), 1u),
                                     kMtrrTypeWb, 10u, 40u, 0xE0000000ULL, 0x00800000ULL);
        st.check(r.is_ok(), "mtrr.carve_uc_ok");
        if (r.is_ok()) {
            const auto& p = r.value();
            const auto ref = keel::ArrayRef<MtrrVarRange>(p.ranges, p.count);
            const keel::u8 fb_eff = eval_mtrr_effective_type(ref, kMtrrTypeWb, 0xE0000000ULL, 40u);
            st.check(fb_eff == kMtrrTypeWc || fb_eff == kMtrrTypeWb, "mtrr.carve_fb_wc");
            st.check(eval_mtrr_effective_type(ref, kMtrrTypeWb, 0xE0800000ULL, 40u) == kMtrrTypeUc, "mtrr.carve_tail_uc");
            st.check(eval_mtrr_effective_type(ref, kMtrrTypeWb, 0xE1FFF000ULL, 40u) == kMtrrTypeUc, "mtrr.carve_end_uc");
        }
    }

    // 3. Exhausted VCNT rejects cleanly.
    {
        keel::StaticArray<MtrrVarRange, 1> cur{};
        cur[0].phys_base_msr = 0x00000000ULL | kMtrrTypeWb;
        cur[0].phys_mask_msr = (~(0x80000000ULL - 1ULL) & 0x000FFFFFFFFFF000ULL) | (1ULL << 11);
        auto r = plan_mtrr_wc_ranges(keel::ArrayRef<MtrrVarRange>(cur.data(), 1u),
                                     kMtrrTypeUc, 1u, 40u, 0xE0000000ULL, 0x00400000ULL);
        st.check(r.is_err(), "mtrr.vcnt_exhausted");
    }

    // 4. Already WB without UC overlap is a zero-change fast path (PAT(WC) overrides WB -> WC).
    {
        keel::StaticArray<MtrrVarRange, 1> cur{};
        cur[0].phys_base_msr = 0x00000000ULL | kMtrrTypeWb;
        cur[0].phys_mask_msr = (~(0x100000000ULL - 1ULL) & 0x000FFFFFFFFFF000ULL) | (1ULL << 11);
        auto r = plan_mtrr_wc_ranges(keel::ArrayRef<MtrrVarRange>(cur.data(), 1u),
                                     kMtrrTypeUc, 8u, 40u, 0xE0000000ULL, 0x00800000ULL);
        st.check(r.is_ok(), "mtrr.wb_noop_ok");
        if (r.is_ok()) {
            st.check(r.value().added_wc_ranges == 0u, "mtrr.wb_noop_zero_added");
        }
    }

    // 5. Portable host DmaBuffer RAII allocation + zero-init + release.
    {
        const keel::usize free_before = pages.free_pages();
        {
            auto dma_r = DmaBuffer::alloc(pages, 2u, 1u);
            st.check(dma_r.is_ok(), "dma.host_alloc_ok");
            if (dma_r.is_ok()) {
                DmaBuffer& d = dma_r.value();
                st.check(d.size_bytes() == 2u * PageBitmapAllocator::kPageSize, "dma.host_size");
                st.check(d.virt()[0] == 0u && d.virt()[d.size_bytes() - 1u] == 0u, "dma.host_zeroed");
                d.virt()[7] = 0xABu;
            }
        }
        st.check(pages.free_pages() == free_before, "dma.host_freed_cleanly");
    }

    // 6. Unified GPU HAL 76-proc list & UefiGopDisplayDriver sanity.
    {
        st.check(required_gles3_proc_names().size() == 76u, "gpu_hal.76_procs");
        FramebufferInfo fb{};
        fb.width = 1280u;
        fb.height = 800u;
        fb.pitch_bytes = 1280u * 4u;
        UefiGopDisplayDriver gop(fb, {});
        DisplayDriver* dd = &gop;
        st.check(dd->backend_kind() == GpuBackendKind::UefiGop, "gpu_hal.gop_kind");
        st.check(dd->display_width() == 1280u && dd->display_height() == 800u, "gpu_hal.gop_dims");
        st.check(!dd->display_caps().has_3d, "gpu_hal.gop_no_3d");
    }

    keel::println("[PASS] MTRR WC planner, host DmaBuffer, and GPU HAL tests");
}

class MockIntelMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::StaticArray<keel::u8, 128> edid_bytes{};
    bool has_mock_edid = false;
    mutable keel::usize gmbus_off = 0u;
    mutable keel::u32 frm_count = 1u;
    mutable keel::u32 udelay_calls = 0u;
    bool stall_vblank = false;
    keel::u32 forcewake_writes = 0u;
    keel::u32 elsp_writes = 0u;
    keel::u32 execlist_ctrl_writes = 0u;
    keel::u32 guc_dma_starts = 0u;
    keel::u32 last_plane_ctl = 0u;
    keel::u32 last_plane_surf = 0u;
    keel::u32 last_cur_ctl = 0u;
    keel::u32 last_cur_pos = 0u;

    MockIntelMmioIo() {
        regs.resize(0x1000000u, keel::u8{0}); // 16 MiB BAR0 + GGTT
    }

    keel::u32 read32(keel::usize offset) const noexcept override {
        if (offset == 0x0D84u || offset == 0x130044u || offset == 0x0D88u) {
            return 1u; // Forcewake ACK ready
        }
        if (offset == 0xC5108u) { // GMBUS2
            return has_mock_edid ? (1u << 11) : (1u << 10); // HW_RDY or NAK
        }
        if (offset == 0xC510Cu && has_mock_edid) { // GMBUS3
            keel::u32 dw = 0u;
            if (gmbus_off + 4u <= 128u) {
                keel::mem_copy(&dw, edid_bytes.data() + gmbus_off, 4u);
                gmbus_off += 4u;
            }
            return dw;
        }
        if (offset == 0x71040u) { // PIPE_B FRMCOUNT auto-increment unless stalled
            return stall_vblank ? frm_count : ++frm_count;
        }
        if (offset + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + offset, 4u);
        return v;
    }

    void write32(keel::usize offset, keel::u32 value) noexcept override {
        if (offset == 0xA278u || offset == 0xA188u || offset == 0xA270u) ++forcewake_writes;
        if (offset == 0xC5104u) gmbus_off = 0u; // GMBUS1 resets read offset
        if (offset == 0x71180u) last_plane_ctl = value;  // PIPE_B PLANE_CTL_1
        if (offset == 0x7119Cu) last_plane_surf = value; // PIPE_B PLANE_SURF_1
        if (offset == 0x71080u) last_cur_ctl = value;    // PIPE_B CUR_CTL
        if (offset == 0x71088u) last_cur_pos = value;    // PIPE_B CUR_POS
        if (offset == 0xC314u) ++guc_dma_starts;
        if (offset == 0x02230u || offset == 0x22230u) ++elsp_writes;
        if (offset == 0x02550u || offset == 0x22550u) ++execlist_ctrl_writes;
        if (offset + 4u <= regs.size()) {
            keel::mem_copy(regs.data() + offset, &value, 4u);
        }
    }

    void udelay(keel::u32) const noexcept override { ++udelay_calls; }
    keel::usize window_size() const noexcept override { return regs.size(); }
};

void test_intel_eu_7_guikit_shaders(keel::bare::tests::TestStats& st) {
    using namespace keel::bare;

    struct ShaderPair {
        keel::StringRef name;
        keel::StringRef vs;
        keel::StringRef fs;
    };

    static const ShaderPair kShaders[7] = {
        {
            "sdf_roundrect",
            R"(#version 300 es
layout(location=0) in vec4 a_Rect;
layout(location=1) in vec4 a_Fill;
uniform vec2 u_Viewport;
out vec2 v_LocalPx;
out vec4 v_Fill;
void main() {
    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    vec2 p = a_Rect.xy + c * a_Rect.zw;
    v_LocalPx = p - (a_Rect.xy + a_Rect.zw * 0.5);
    v_Fill = a_Fill;
    gl_Position = vec4((p / max(u_Viewport, vec2(1.0))) * 2.0 - 1.0, 0.0, 1.0);
})",
            R"(#version 300 es
in vec2 v_LocalPx;
in vec4 v_Fill;
uniform int u_ClipCount;
uniform vec4 u_ClipRects[4];
out vec4 FragColor;
void main() {
    float cov = 1.0;
    for (int i = 0; i < 4; ++i) {
        if (i >= u_ClipCount) break;
        vec2 q = abs(v_LocalPx - u_ClipRects[i].xy) - u_ClipRects[i].zw;
        float d = min(max(q.x, q.y), 0.0) + length(max(q, 0.0));
        cov = min(cov, 1.0 - smoothstep(-0.5, 0.5, d));
    }
    if (cov <= 0.001) discard;
    FragColor = vec4(v_Fill.rgb, v_Fill.a * cov);
})"
        },
        {
            "instanced_gradient",
            R"(#version 300 es
uniform vec2 u_Viewport;
uniform int u_FirstGrad;
uniform sampler2D u_GradData;
flat out int v_GradIdx;
out vec2 v_Uv;
void main() {
    int idx = u_FirstGrad + gl_InstanceID;
    vec4 rect = texelFetch(u_GradData, ivec2((idx & 63) << 4, idx >> 6), 0);
    v_GradIdx = idx;
    v_Uv = rect.xy / max(u_Viewport, vec2(1.0));
    gl_Position = vec4(v_Uv * 2.0 - 1.0, 0.0, 1.0);
})",
            R"(#version 300 es
uniform sampler2D u_GradData;
flat in int v_GradIdx;
in vec2 v_Uv;
out vec4 FragColor;
void main() {
    vec4 c0 = texelFetch(u_GradData, ivec2((v_GradIdx & 63) << 4, v_GradIdx >> 6), 0);
    vec4 c1 = vec4(1.0, 0.5, 0.25, 1.0);
    FragColor = mix(c0, c1, clamp(v_Uv.x, 0.0, 1.0));
})"
        },
        {
            "glyph_atlas",
            R"(#version 300 es
layout(location=0) in vec4 a_PosUv;
out vec2 v_Uv;
void main() {
    v_Uv = a_PosUv.zw;
    gl_Position = vec4(a_PosUv.xy, 0.0, 1.0);
})",
            R"(#version 300 es
in vec2 v_Uv;
uniform sampler2D u_Atlas;
uniform vec4 u_Tint;
out vec4 FragColor;
void main() {
    float a = texture(u_Atlas, v_Uv).r;
    if (a < 0.004) discard;
    FragColor = vec4(u_Tint.rgb, u_Tint.a * a);
})"
        },
        {
            "gouraud_3d_mat4",
            R"(#version 300 es
layout(location=0) in vec3 a_Pos;
layout(location=1) in vec3 a_Normal;
uniform mat4 u_Mvp;
uniform vec3 u_LightDir;
out vec4 v_Color;
void main() {
    vec3 n = normalize(a_Normal);
    float ndl = max(dot(n, normalize(u_LightDir)), 0.15);
    v_Color = vec4(ndl, ndl * 0.9, ndl * 0.8, 1.0);
    gl_Position = u_Mvp * vec4(a_Pos, 1.0);
})",
            R"(#version 300 es
in vec4 v_Color;
out vec4 FragColor;
void main() {
    FragColor = v_Color;
})"
        },
        {
            "image_view_lut",
            R"(#version 300 es
layout(location=0) in vec2 a_Uv;
out vec2 v_Uv;
void main() {
    v_Uv = a_Uv;
    gl_Position = vec4(a_Uv * 2.0 - 1.0, 0.0, 1.0);
})",
            R"(#version 300 es
in vec2 v_Uv;
uniform sampler2D u_Data;
uniform sampler2D u_Lut;
uniform vec2 u_Range;
out vec4 FragColor;
void main() {
    float v = texture(u_Data, v_Uv).r;
    float t = clamp((v - u_Range.x) / max(u_Range.y - u_Range.x, 0.0001), 0.0, 1.0);
    FragColor = texture(u_Lut, vec2(t, 0.5));
})"
        },
        {
            "waterfall_2d_lut",
            R"(#version 300 es
layout(location=0) in vec2 a_Uv;
out vec2 v_Uv;
void main() {
    v_Uv = a_Uv;
    gl_Position = vec4(a_Uv * 2.0 - 1.0, 0.0, 1.0);
})",
            R"(#version 300 es
in vec2 v_Uv;
uniform sampler2D u_Ring;
uniform sampler2D u_Lut;
uniform float u_Head;
out vec4 FragColor;
void main() {
    vec2 uv = vec2(v_Uv.x, fract(v_Uv.y + u_Head));
    float d = texture(u_Ring, uv).r;
    FragColor = texture(u_Lut, vec2(clamp(d, 0.0, 1.0), 0.5));
})"
        },
        {
            "sonar_polar",
            R"(#version 300 es
layout(location=0) in vec2 a_Uv;
out vec2 v_Uv;
void main() {
    v_Uv = a_Uv;
    gl_Position = vec4(a_Uv * 2.0 - 1.0, 0.0, 1.0);
})",
            R"(#version 300 es
in vec2 v_Uv;
uniform sampler2D u_DataTex;
uniform sampler2D u_LutTex;
uniform vec4 u_Params[8];
out vec4 FragColor;
void main() {
    vec2 p = v_Uv * 2.0 - 1.0;
    float r = length(p);
    if (r > 1.0) {
        FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    float ang = mod(atan(p.x, p.y) + 6.2831853, 6.2831853);
    vec4 data = texture(u_DataTex, vec2(r, ang * 0.1591549));
    FragColor = texture(u_LutTex, vec2(data.r + u_Params[0].x * 0.0, 0.5));
})"
        },
    };

    for (keel::usize i = 0u; i < 7u; ++i) {
        const auto& sp = kShaders[i];
        // TGSI
        auto tvs = glsl_to_tgsi(VirglShaderStage::Vertex, sp.vs);
        auto tfs = glsl_to_tgsi(VirglShaderStage::Fragment, sp.fs);
        st.check(tvs.is_ok() && tfs.is_ok(), "eu7.tgsi_ok");
        if (tvs.is_ok() && tfs.is_ok()) {
            st.check(link_tgsi_varyings(tvs.value(), tfs.value()).is_ok(), "eu7.tgsi_link");
        }

        // KeelGpuIr -> Intel Gen9 & Gen12 Xe EU + V3D 4.2/7.1 QPU + Mali Bifrost/Valhall
        auto ivs = glsl_to_gpu_ir(GpuShaderStage::Vertex, sp.vs);
        auto ifs = glsl_to_gpu_ir(GpuShaderStage::Fragment, sp.fs);
        st.check(ivs.is_ok() && ifs.is_ok(), "eu7.ir_ok");
        if (ivs.is_ok() && ifs.is_ok()) {
            st.check(link_ir_varyings(ivs.value(), ifs.value()).is_ok(), "eu7.ir_link");
            for (IntelGen g : {IntelGen::Gen9, IntelGen::Gen12}) {
                auto kvs = compile_intel_eu_shader(ivs.value(), g);
                auto kfs = compile_intel_eu_shader(ifs.value(), g);
                st.check(kvs.is_ok() && kfs.is_ok(), "eu7.intel_compile");
                if (kvs.is_ok() && kfs.is_ok()) {
                    auto dvs = validate_intel_eu_kernel(kvs.value(), g);
                    auto dfs = validate_intel_eu_kernel(kfs.value(), g);
                    st.check(dvs.is_ok() && dvs.value().has_eot && dvs.value().balanced_cf && dvs.value().jip_uip_valid, "eu7.intel_vs_valid");
                    st.check(dfs.is_ok() && dfs.value().has_eot && dfs.value().balanced_cf && dfs.value().jip_uip_valid, "eu7.intel_fs_valid");
                    if (g == IntelGen::Gen12 && dvs.is_ok() && dfs.is_ok()) {
                        st.check(dvs.value().swsb_annotated_count == dvs.value().inst_count, "eu7.gen12_vs_swsb");
                        st.check(dfs.value().swsb_annotated_count == dfs.value().inst_count, "eu7.gen12_fs_swsb");
                    }
                    if (i == 0u && dfs.is_ok()) {
                        st.check(dfs.value().branch_count >= 2u, "eu7.intel_sdf_branches");
                    }
                }
            }
            for (keel::u32 v3d_ver : {42u, 71u}) {
                auto qvs = compile_v3d_qpu_shader(ivs.value(), v3d_ver);
                auto qfs = compile_v3d_qpu_shader(ifs.value(), v3d_ver);
                st.check(qvs.is_ok() && qfs.is_ok(), "eu7.v3d_compile");
                if (qvs.is_ok() && qfs.is_ok()) {
                    auto dv = validate_v3d_qpu_kernel(qvs.value(), v3d_ver);
                    auto df = validate_v3d_qpu_kernel(qfs.value(), v3d_ver);
                    st.check(dv.is_ok() && dv.value().thrsw_count >= 1u && dv.value().has_delay_slots_after_thrsw, "eu7.v3d_vs_valid");
                    st.check(df.is_ok() && df.value().thrsw_count >= 1u && df.value().has_delay_slots_after_thrsw, "eu7.v3d_fs_valid");
                    // Cross-version validation: shaders with SFU ops (e.g. sonar_polar = index 6) must fail on the opposite V3D version
                    if (i == 6u) {
                        const keel::u32 wrong_ver = (v3d_ver == 42u) ? 71u : 42u;
                        st.check(validate_v3d_qpu_kernel(qfs.value(), wrong_ver).is_err(), "eu7.v3d_cross_ver_reject");
                    }
                }
            }
            for (MaliArch ma : {MaliArch::BifrostG52, MaliArch::ValhallG610}) {
                auto mvs = compile_mali_shader(ivs.value(), ma);
                auto mfs = compile_mali_shader(ifs.value(), ma);
                st.check(mvs.is_ok() && mfs.is_ok(), "eu7.mali_compile");
                if (mvs.is_ok() && mfs.is_ok()) {
                    auto dv = validate_mali_kernel(mvs.value(), ma);
                    auto df = validate_mali_kernel(mfs.value(), ma);
                    st.check(dv.is_ok() && dv.value().inst_count > 0u, "eu7.mali_vs_valid");
                    st.check(df.is_ok() && df.value().blend_count >= 1u, "eu7.mali_fs_valid");
                    if (ma == MaliArch::BifrostG52 && i == 6u && df.is_ok()) {
                        st.check(df.value().clause_count >= 2u, "eu7.mali_bifrost_multiclause");
                    }
                }
            }
        }
    }

    // Register spill diagnostic test (tight max_phys_regs = 2)
    auto spill_ir = glsl_to_gpu_ir(GpuShaderStage::Fragment, kShaders[6].fs);
    st.check(spill_ir.is_ok(), "eu7.spill_ir_ok");
    if (spill_ir.is_ok()) {
        keel::discard(lower_transcendentals(spill_ir.value(), true));
        keel::discard(scalarize_ir(spill_ir.value()));
        auto ra_spill = analyze_liveness_and_alloc_regs(spill_ir.value(), 2u);
        st.check(ra_spill.is_err() && ra_spill.error().code == keel::ErrorCode::OutOfRange, "eu7.spill_detected");
    }

    // Regression: component-by-component vec4 construction & swizzled write (`ndc.y = -ndc.y`)
    // must preserve all 4 distinct lanes in both TGSI output and scalarized KeelGpuIr.
    static constexpr keel::StringRef kVec4PosVs = R"(
#version 300 es
precision highp float;
layout(location = 0) in vec4 a_Rect;
uniform vec2 u_Viewport;
void main() {
    vec2 ndc = (a_Rect.xy / max(u_Viewport, vec2(1.0))) * 2.0 - 1.0;
    ndc.y = -ndc.y;
    gl_Position = vec4(ndc, 0.0, 1.0);
})";
    auto vec_tgsi = glsl_to_tgsi(VirglShaderStage::Vertex, kVec4PosVs);
    st.check(vec_tgsi.is_ok(), "eu7.vec4_tgsi_ok");
    if (vec_tgsi.is_ok()) {
        const keel::StringRef txt = vec_tgsi.value().tgsi.as_ref();
        const keel::usize pos_out = txt.find("MOV OUT[0].xyzw, TEMP[");
        st.check(pos_out != keel::StringRef::npos, "eu7.vec4_tgsi_out_xyzw_present");
        if (pos_out != keel::StringRef::npos) {
            const keel::usize nl = txt.find('\n', pos_out);
            const keel::StringRef line = (nl != keel::StringRef::npos)
                ? keel::StringRef(txt.data() + pos_out, nl - pos_out)
                : keel::StringRef(txt.data() + pos_out, txt.size() - pos_out);
            const keel::usize comma = line.find(", ");
            const keel::StringRef src_part = (comma != keel::StringRef::npos)
                ? keel::StringRef(line.data() + comma + 2u, line.size() - (comma + 2u))
                : keel::StringRef{};
            st.check(src_part.find(".xyzw") != keel::StringRef::npos, "eu7.vec4_tgsi_src_has_xyzw");
            st.check(src_part.find(".xxxx") == keel::StringRef::npos, "eu7.vec4_tgsi_src_not_xxxx");
        }
    }
    auto vec_ir = glsl_to_gpu_ir(GpuShaderStage::Vertex, kVec4PosVs);
    st.check(vec_ir.is_ok(), "eu7.vec4_ir_ok");
    if (vec_ir.is_ok()) {
        keel::discard(lower_transcendentals(vec_ir.value(), true));
        keel::discard(scalarize_ir(vec_ir.value()));
        bool found_store_pos = false;
        bool distinct_lanes = false;
        for (const auto& inst : vec_ir.value().insts) {
            if (inst.op == GpuIrOp::StorePosition) {
                found_store_pos = true;
                const keel::u32 s0 = inst.src[0];
                const keel::u32 s1 = inst.src[1];
                const keel::u32 s2 = inst.src[2];
                const keel::u32 s3 = inst.src[3];
                distinct_lanes = (s0 != kGpuIrNoReg && s1 != kGpuIrNoReg &&
                                  s2 != kGpuIrNoReg && s3 != kGpuIrNoReg &&
                                  s0 != s1 && s1 != s2 && s2 != s3 &&
                                  s0 != s2 && s0 != s3 && s1 != s3);
            }
        }
        st.check(found_store_pos && distinct_lanes, "eu7.vec4_scalarized_distinct_pos_lanes");
    }

    keel::println("[PASS] 7 real guikit shaders x (TGSI, Intel Gen9 EU, Intel Gen12 Xe EU) + spill check");
}

void test_mock_mmio_intel_gpu(keel::bare::tests::TestStats& st, keel::bare::PageBitmapAllocator& pages) {
    using namespace keel::bare;

    // Helper: synthesize valid 128B EDID for 256x160
    auto make_mock_edid = [](keel::StaticArray<keel::u8, 128>& b) {
        b[0] = 0x00u; b[1] = 0xFFu; b[2] = 0xFFu; b[3] = 0xFFu;
        b[4] = 0xFFu; b[5] = 0xFFu; b[6] = 0xFFu; b[7] = 0x00u;
        keel::u8* d = b.data() + 54u;
        d[0] = 0x36u; d[1] = 0x74u;
        d[2] = 0x80u; d[4] = 0x20u; // w = 640 (0x280: upper nibble in byte 4 bits [7:4])
        d[5] = 0xE0u; d[7] = 0x10u; // h = 480 (0x1E0: upper nibble in byte 7 bits [7:4])
        keel::u8 sum = 0u;
        for (keel::usize i = 0u; i < 127u; ++i) sum = keel::as<keel::u8>(sum + b[i]);
        b[127] = keel::as<keel::u8>(0u - sum);
    };

    const keel::usize free_start = pages.free_pages();

    // 1. Gen9 (0x1916 Skylake) — full Display + 3D + 76 GLES3 procs + sign-magnitude cursor + 0 leaks
    {
        MockIntelMmioIo mmio{};
        make_mock_edid(mmio.edid_bytes);
        mmio.has_mock_edid = true;
        // Enable PIPE_B (0x71180) with 256x160 X-TILED plane (tiling bit 10 set) to test untiling + buf[0] commit
        mmio.write32(0x71180u, (1u << 31) | (1u << 10));
        mmio.write32(0x71190u, ((160u - 1u) << 16) | (256u - 1u));
        mmio.write32(0x71188u, (256u * 4u) / 64u);
        mmio.write32(0x7119Cu, 0x00100000u);

        IntelGpuDevice gpu{};
        IntelGpuInitOptions opts{};
        opts.scanout_buffers = 2u;
        opts.enable_3d = true;
        const keel::Error ie = gpu.init_mmio(pages, mmio, {}, 0u, 0x1916u, opts);
        st.check(ie.is_ok(), "intel.gen9_init_ok");
        st.check(gpu.active_pipe() == 1u, "intel.gen9_pipe_b");
        st.check(gpu.display_width() == 256u && gpu.display_height() == 160u, "intel.gen9_dims");
        st.check(gpu.has_3d_engine(), "intel.gen9_3d_ready");
        st.check(mmio.forcewake_writes >= 2u, "intel.gen9_forcewake");
        // Verify untiling cleared bits [12:10] and buf[0] was immediately committed on init_mmio!
        st.check((mmio.last_plane_ctl & (7u << 10)) == 0u, "intel.gen9_untiled_linear");
        st.check(mmio.last_plane_surf == keel::as<keel::u32>(gpu.scanout_ggtt(0u)), "intel.gen9_init_buf0_committed");

        // Verify partial dirty-rect flush copies ONLY the dirty rect to active buf WITHOUT flipping
        {
            const keel::u32 front_i = gpu.active_scanout_index();
            const keel::u32 back_i = gpu.back_scanout_index();
            keel::u32* fp = reinterpret_cast<keel::u32*>(gpu.scanout_bytes(front_i).data());
            keel::u32* bp = reinterpret_cast<keel::u32*>(gpu.scanout_bytes(back_i).data());
            fp[0] = 0x11223344u;
            bp[0] = 0xDEADBEEFu;
            bp[4u * 256u + 4u] = 0xAABBCCDDu;
            gpu.display_flush_rect(4u, 4u, 8u, 8u);
            st.check(gpu.active_scanout_index() == front_i, "intel.flush_rect_no_flip");
            st.check(fp[0] == 0x11223344u && fp[4u * 256u + 4u] == 0xAABBCCDDu, "intel.flush_rect_copied");
        }

        EdidInfo ed{};
        st.check(gpu.read_edid(ed) && ed.preferred_width == 640u && ed.preferred_height == 480u, "intel.gen9_edid");

        // GGTT PTE check
        st.check((gpu.ggtt().read_pte(keel::as<keel::usize>(gpu.scanout_ggtt(0u) >> 12)) & 1ULL) != 0ULL, "intel.gen9_ggtt_pte");

        // 48-bit 4-level PPGTT page walk check
        const keel::u64 test_va = 0x000020000000ULL;
        const keel::u64 test_pa = gpu.scanout_phys(0u);
        st.check(gpu.ppgtt().map_pages(test_va, test_pa, 1u, true).is_ok(), "intel.gen9_ppgtt_map");
        auto walked = gpu.ppgtt().translate(test_va + 0x123ULL);
        st.check(walked.has_value() && walked.value() == test_pa + 0x123ULL, "intel.gen9_ppgtt_walk");
        gpu.ppgtt().unmap_pages(test_va, 1u);

        // VSync page flip check
        const keel::u32 before_idx = gpu.active_scanout_index();
        st.check(gpu.flip_next_buffer(true).is_ok(), "intel.gen9_flip_ok");
        st.check(gpu.active_scanout_index() != before_idx, "intel.gen9_flip_swapped");
        st.check(mmio.last_plane_surf == keel::as<keel::u32>(gpu.scanout_ggtt(gpu.active_scanout_index())), "intel.gen9_plane_surf");

        // Negative-offset sign-magnitude 64x64 cursor check
        keel::StaticArray<keel::u32, 64u * 64u> cur_px{};
        cur_px[0] = 0xFFFFFFFFu;
        gpu.display_set_cursor_image(cur_px.data(), 10u, 20u, 5u, 8u, true);
        st.check(mmio.last_cur_ctl == 0x27u, "intel.gen9_cur_ctl");
        const keel::u32 expected_pos = IntelGpuDevice::encode_cursor_pos_reg(-5, -12);
        st.check(mmio.last_cur_pos == expected_pos, "intel.gen9_cur_pos_sign_mag");
        st.check((mmio.last_cur_pos & (1u << 15)) != 0u && (mmio.last_cur_pos & (1u << 31)) != 0u, "intel.gen9_cur_neg_bits");

        // IntelGlEs3Context + 76 proc table + end-to-end draw + swap
        IntelGlEs3Context ctx{};
        st.check(ctx.init(pages, gpu).is_ok(), "intel.gen9_gles_init");
        keel::StringRef missing{};
        st.check(verify_gles3_proc_table(ctx.gles_proc_address_fn(), &missing), "intel.gen9_76_procs");
        ctx.make_current();
        using CreateShaderFn = keel::u32 (*)(keel::u32);
        using ShaderSrcFn = void (*)(keel::u32, keel::i32, const char* const*, const keel::i32*);
        using CompileShaderFn = void (*)(keel::u32);
        using CreateProgFn = keel::u32 (*)();
        using AttachFn = void (*)(keel::u32, keel::u32);
        using LinkFn = void (*)(keel::u32);
        using UseFn = void (*)(keel::u32);
        using GenVaoFn = void (*)(keel::i32, keel::u32*);
        using BindVaoFn = void (*)(keel::u32);
        using DrawFn = void (*)(keel::u32, keel::i32, keel::i32);

        const auto fn_cs = reinterpret_cast<CreateShaderFn>(ctx.resolve_proc("glCreateShader"));
        const auto fn_ss = reinterpret_cast<ShaderSrcFn>(ctx.resolve_proc("glShaderSource"));
        const auto fn_comp = reinterpret_cast<CompileShaderFn>(ctx.resolve_proc("glCompileShader"));
        const auto fn_cp = reinterpret_cast<CreateProgFn>(ctx.resolve_proc("glCreateProgram"));
        const auto fn_as = reinterpret_cast<AttachFn>(ctx.resolve_proc("glAttachShader"));
        const auto fn_lp = reinterpret_cast<LinkFn>(ctx.resolve_proc("glLinkProgram"));
        const auto fn_up = reinterpret_cast<UseFn>(ctx.resolve_proc("glUseProgram"));
        const auto fn_gvao = reinterpret_cast<GenVaoFn>(ctx.resolve_proc("glGenVertexArrays"));
        const auto fn_bvao = reinterpret_cast<BindVaoFn>(ctx.resolve_proc("glBindVertexArray"));
        const auto fn_draw = reinterpret_cast<DrawFn>(ctx.resolve_proc("glDrawArrays"));

        using ClearColorFn = void (*)(keel::f32, keel::f32, keel::f32, keel::f32);
        using ClearFn = void (*)(keel::u32);
        using GenBufFn = void (*)(keel::i32, keel::u32*);
        using BindBufFn = void (*)(keel::u32, keel::u32);
        using BufDataFn = void (*)(keel::u32, keel::isize, const void*, keel::u32);
        using GenTexFn = void (*)(keel::i32, keel::u32*);
        using BindTexFn = void (*)(keel::u32, keel::u32);
        using TexImgFn = void (*)(keel::u32, keel::i32, keel::i32, keel::i32, keel::i32, keel::i32, keel::u32, keel::u32, const void*);
        using GetUnifFn = keel::i32 (*)(keel::u32, const char*);
        using Unif4fFn = void (*)(keel::i32, keel::f32, keel::f32, keel::f32, keel::f32);
        using GenFboFn = void (*)(keel::i32, keel::u32*);
        using BindFboFn = void (*)(keel::u32, keel::u32);
        using FboTexFn = void (*)(keel::u32, keel::u32, keel::u32, keel::u32, keel::i32);
        using CheckFboFn = keel::u32 (*)(keel::u32);
        using DrawElemFn = void (*)(keel::u32, keel::i32, keel::u32, const void*);

        const char* vs_c = "#version 300 es\nlayout(location=0) in vec4 a_P;\nuniform vec4 u_Scale;\nout vec4 v_C;\nvoid main(){v_C=u_Scale;gl_Position=a_P;}\n";
        const char* fs_c = "#version 300 es\nin vec4 v_C;\nout vec4 FragColor;\nvoid main(){FragColor=v_C;}\n";
        const keel::u32 vs = fn_cs(0x8B31u);
        const keel::u32 fs = fn_cs(0x8B30u);
        fn_ss(vs, 1, &vs_c, nullptr); fn_comp(vs);
        fn_ss(fs, 1, &fs_c, nullptr); fn_comp(fs);
        const keel::u32 prog = fn_cp();
        fn_as(prog, vs); fn_as(prog, fs); fn_lp(prog); fn_up(prog);
        const keel::i32 loc_sc = reinterpret_cast<GetUnifFn>(ctx.resolve_proc("glGetUniformLocation"))(prog, "u_Scale");
        st.check(loc_sc > 0, "intel.gen9_unif_loc");
        reinterpret_cast<Unif4fFn>(ctx.resolve_proc("glUniform4f"))(loc_sc, 1.0f, 0.5f, 0.25f, 1.0f);

        // glClearColor + glClear writes real pixels into back scanout buffer
        reinterpret_cast<ClearColorFn>(ctx.resolve_proc("glClearColor"))(1.0f, 0.0f, 0.0f, 1.0f);
        reinterpret_cast<ClearFn>(ctx.resolve_proc("glClear"))(0x00004000u);
        const keel::u32* clr_px = reinterpret_cast<const keel::u32*>(gpu.scanout_bytes(gpu.back_scanout_index()).data());
        st.check(clr_px[0] == 0xFFFF0000u, "intel.gen9_clear_pixels");

        // VBO + IBO + RGB8 texture upload + FBO completeness + glDrawElements
        keel::u32 vao = 0u, vbo = 0u, ibo = 0u, tex = 0u, fbo = 0u;
        fn_gvao(1, &vao); fn_bvao(vao);
        reinterpret_cast<GenBufFn>(ctx.resolve_proc("glGenBuffers"))(1, &vbo);
        reinterpret_cast<BindBufFn>(ctx.resolve_proc("glBindBuffer"))(0x8892u, vbo);
        const keel::f32 verts[12]{0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f};
        reinterpret_cast<BufDataFn>(ctx.resolve_proc("glBufferData"))(0x8892u, sizeof(verts), verts, 0x88E4u);
        reinterpret_cast<GenBufFn>(ctx.resolve_proc("glGenBuffers"))(1, &ibo);
        reinterpret_cast<BindBufFn>(ctx.resolve_proc("glBindBuffer"))(0x8893u, ibo);
        const keel::u16 idxs[3]{0u, 1u, 2u};
        reinterpret_cast<BufDataFn>(ctx.resolve_proc("glBufferData"))(0x8893u, sizeof(idxs), idxs, 0x88E4u);
        reinterpret_cast<GenTexFn>(ctx.resolve_proc("glGenTextures"))(1, &tex);
        reinterpret_cast<BindTexFn>(ctx.resolve_proc("glBindTexture"))(0x0DE1u, tex);
        const keel::u8 rgb3[12]{255u, 0u, 0u, 0u, 255u, 0u, 0u, 0u, 255u, 255u, 255u, 255u};
        reinterpret_cast<TexImgFn>(ctx.resolve_proc("glTexImage2D"))(0x0DE1u, 0, 0x8051, 2, 2, 0, 0x1907u, 0x1401u, rgb3);
        reinterpret_cast<GenFboFn>(ctx.resolve_proc("glGenFramebuffers"))(1, &fbo);
        reinterpret_cast<BindFboFn>(ctx.resolve_proc("glBindFramebuffer"))(0x8D40u, fbo);
        reinterpret_cast<FboTexFn>(ctx.resolve_proc("glFramebufferTexture2D"))(0x8D40u, 0x8CE0u, 0x0DE1u, tex, 0);
        st.check(reinterpret_cast<CheckFboFn>(ctx.resolve_proc("glCheckFramebufferStatus"))(0x8D40u) == 0x8CD5u, "intel.gen9_fbo_complete");
        reinterpret_cast<BindFboFn>(ctx.resolve_proc("glBindFramebuffer"))(0x8D40u, 0u);

        fn_draw(4u, 0, 6);
        reinterpret_cast<DrawElemFn>(ctx.resolve_proc("glDrawElements"))(4u, 3, 0x1403u, nullptr);
        st.check(ctx.draw_submit_count() == 2u, "intel.gen9_draw_submitted");
        st.check(ctx.last_batch_dword_count() >= 40u, "intel.gen9_batch_nonempty");
        st.check(mmio.elsp_writes == 8u, "intel.gen9_elsp_writes");
        st.check(ctx.gles_readback_scanout().is_ok(), "intel.gen9_readback_ok");
        ctx.gles_flush();
        mmio.stall_vblank = true;
        mmio.udelay_calls = 0u;
        ctx.gles_set_vsync(false);
        ctx.gles_swap_buffers();
        st.check(mmio.udelay_calls == 0u, "intel.gen9_vsync_off_skips_vblank");
        ctx.gles_set_vsync(true);
        ctx.gles_swap_buffers();
        st.check(mmio.udelay_calls > 0u, "intel.gen9_vsync_on_polls_vblank");
        mmio.stall_vblank = false;
        ctx.shutdown();
        gpu.shutdown();
    }
    st.check(pages.free_pages() == free_start, "intel.gen9_zero_page_leaks");

    // 2. Gen12 Xe (0x9A49 Tiger Lake) Execlist submission
    {
        MockIntelMmioIo mmio{};
        IntelGpuDevice gpu{};
        IntelGpuInitOptions opts{};
        opts.pref_width = 128u;
        opts.pref_height = 64u;
        opts.scanout_buffers = 2u;
        opts.enable_3d = true;
        st.check(gpu.init_mmio(pages, mmio, {}, 0u, 0x9A49u, opts).is_ok(), "intel.gen12_init_ok");
        st.check(gpu.gen() == IntelGen::Gen12 && gpu.has_3d_engine(), "intel.gen12_3d_ready");
        st.check(gpu.submit_batch_buffer(0x100000ULL, 64u, false).is_ok(), "intel.gen12_submit_ok");
        st.check(mmio.execlist_ctrl_writes == 1u, "intel.gen12_execlist_ctrl");
        gpu.shutdown();
    }
    st.check(pages.free_pages() == free_start, "intel.gen12_zero_page_leaks");

    // 3. Gen12 GuC-missing fallback (0x46A6 Alder Lake with force_require_guc = true)
    {
        MockIntelMmioIo mmio{};
        IntelGpuDevice gpu{};
        IntelGpuInitOptions opts{};
        opts.pref_width = 128u;
        opts.pref_height = 64u;
        opts.scanout_buffers = 2u;
        opts.enable_3d = true;
        opts.force_require_guc = true;
        st.check(gpu.init_mmio(pages, mmio, {}, 0u, 0x46A6u, opts).is_ok(), "intel.guc_fb_init_ok");
        st.check(gpu.guc_fallback_active(), "intel.guc_fb_flag");
        st.check(!gpu.has_3d_engine(), "intel.guc_fb_no_3d");
        st.check(!gpu.display_caps().has_3d && gpu.display_caps().has_page_flip, "intel.guc_fb_2d_caps");
        gpu.shutdown();
    }
    st.check(pages.free_pages() == free_start, "intel.guc_fb_zero_page_leaks");

    // 4. Gen12 GuC firmware DMA load path
    {
        MockIntelMmioIo mmio{};
        const keel::u8 fake_guc[256]{0x01u, 0x02u, 0x03u, 0x04u};
        IntelGpuDevice gpu{};
        IntelGpuInitOptions opts{};
        opts.pref_width = 128u;
        opts.pref_height = 64u;
        opts.scanout_buffers = 2u;
        opts.enable_3d = true;
        opts.force_require_guc = true;
        opts.guc_firmware_blob = keel::ByteRef(fake_guc, sizeof(fake_guc));
        st.check(gpu.init_mmio(pages, mmio, {}, 0u, 0x46A6u, opts).is_ok(), "intel.guc_fw_init_ok");
        st.check(!gpu.guc_fallback_active() && gpu.has_3d_engine() && mmio.guc_dma_starts == 1u, "intel.guc_fw_loaded");
        gpu.shutdown();
    }
    st.check(pages.free_pages() == free_start, "intel.guc_fw_zero_page_leaks");

    keel::println("[PASS] MockMMIO Intel Gen9/Gen12/GuC-fallback + 76 GLES3 procs + PPGTT48 tests");
}

class GenericMockMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::u32 write_count = 0u;
    keel::u32 bfc_val = 0u;
    keel::u32 rfc_val = 0u;
    keel::u32 vop_cfg_done_writes = 0u;
    keel::u32 mali_js_cmd_writes = 0u;
    keel::u32 mali_csf_db_writes = 0u;
    keel::u32 amd_otg_locks = 0u;
    keel::u32 dcn_frm = 0u;
    keel::u32 dce_frm = 0u;
    mutable keel::u32 udelay_calls = 0u;
    bool stall_vblank = false;

    explicit GenericMockMmioIo(keel::usize sz = 0x10000u) {
        regs.resize(sz, keel::u8{0});
    }

    keel::u32 read32(keel::usize offset) const noexcept override {
        if (offset == 0x0134u) return bfc_val;
        if (offset == 0x0138u) return rfc_val;
        if (offset == 0x0028u) return stall_vblank ? 0u : (1u << 4); // PV VBlank ready
        if (offset == 0x0C40u) return stall_vblank ? 0u : 1u;      // VOP2 VP0 FS_INTR ready
        if (offset == 0x3BA4u || offset == 0xEE04u) return dcn_frm; // DCN OTG_STATUS_FRAME_COUNT
        if (offset == 0x6E58u) return dce_frm;                      // DCE CRTC_STATUS_FRAME_COUNT
        if (offset + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + offset, 4u);
        return v;
    }

    void write32(keel::usize offset, keel::u32 value) noexcept override {
        ++write_count;
        if (offset == 0x0118u) ++bfc_val; // V3D CT0EA triggers BFC
        if (offset == 0x011Cu) ++rfc_val; // V3D CT1EA triggers RFC
        if (offset == 0x0000u) ++vop_cfg_done_writes;
        if (offset == 0x1860u || offset == 0x18E0u) ++mali_js_cmd_writes;
        if (offset == 0x0800u) ++mali_csf_db_writes;
        if (offset == 0x3B30u || offset == 0xEE30u || offset == 0x6844u) ++amd_otg_locks;
        if (offset + 4u <= regs.size()) {
            keel::mem_copy(regs.data() + offset, &value, 4u);
        }
        if (offset == 0x201Cu || offset == 0xD31Cu) ++dcn_frm;
        if (offset == 0x6810u) ++dce_frm;
    }

    void udelay(keel::u32) const noexcept override { ++udelay_calls; }
    keel::usize window_size() const noexcept override { return regs.size(); }
};

void test_mock_mmio_amd_rpi_mali(keel::bare::tests::TestStats& st, keel::bare::PageBitmapAllocator& pages) {
    using namespace keel::bare;
    const keel::usize free_start = pages.free_pages();

    // 1. AMD IP_DISCOVERY ("IPDS") parser + DCN 3.1 + DCE 11 MockMMIO
    {
        keel::Array<keel::u8> ipds;
        ipds.resize(16u + 8u + 4u, keel::u8{0});
        push_le32(ipds, 0u); // ensure helper isn't unused; build exact buffer below
        ipds.clear();
        push_le32(ipds, kAmdIpdsSignature);
        push_le16(ipds, 1u);
        push_le16(ipds, 28u);
        push_le32(ipds, 0x15BFu);
        push_le16(ipds, 0u);
        push_le16(ipds, 1u); // num_ips = 1
        push_le16(ipds, 12u); // hw_id = DCN
        ipds.push_back(0u);
        ipds.push_back(1u); // 1 base addr
        ipds.push_back(3u); // major 3
        ipds.push_back(1u); // minor 1
        ipds.push_back(4u); // rev 4
        ipds.push_back(0u);
        push_le32(ipds, 0x0800u); // dword offset -> byte offset 0x2000

        auto ip_r = parse_amd_ip_discovery(keel::ByteRef(ipds.data(), ipds.size()));
        st.check(ip_r.is_ok() && ip_r.value().arch == AmdDisplayArch::Dcn3_1 && ip_r.value().dce_base_dword_off[0] == 0x0800u, "amd.ipds_parse");

        // DCN 3.1 (0x15BF Phoenix) with IPDS blob (HUBP_BASE=0x2000, OTG_BASE=0x3B00)
        GenericMockMmioIo mmio(0x10000u);
        mmio.write32(0x2000u + 0x004Cu, 0u); // HUBP_BLANK_EN = 0 (active)
        mmio.write32(0x2000u + 0x0014u, (64u << 16) | 128u); // PRI_VIEWPORT_DIMENSION
        mmio.write32(0x2000u + 0x000Cu, 128u); // SURFACE_PITCH (pixels)
        mmio.write32(0x2000u + 0x001Cu, 0x00100000u); // PRIMARY_SURFACE_ADDRESS
        AmdDisplayDevice dcn{};
        st.check(dcn.init_mmio(pages, mmio, {}, 0u, 0x15BFu, keel::ByteRef(ipds.data(), ipds.size()), 2u).is_ok(), "amd.dcn_init");
        st.check(dcn.is_dcn() && dcn.display_width() == 128u && dcn.display_height() == 64u, "amd.dcn_dims");
        st.check(dcn.flip_next_buffer(true).is_ok() && mmio.amd_otg_locks >= 4u, "amd.dcn_flip");
        keel::StaticArray<keel::u32, 64u * 64u> cur{};
        dcn.display_set_cursor_image(cur.data(), 4u, 4u, 20u, 20u, true);
        dcn.shutdown();

        // DCE 11 (0x67DF Polaris) authentic offsets (0x6800..0x6E58)
        GenericMockMmioIo dce_mmio(0x10000u);
        dce_mmio.write32(0x6800u, 1u);
        dce_mmio.write32(0x6834u, 128u);
        dce_mmio.write32(0x6838u, 64u);
        dce_mmio.write32(0x6820u, 128u);
        AmdDisplayDevice dce{};
        st.check(dce.init_mmio(pages, dce_mmio, {}, 0u, 0x67DFu, {}, 2u).is_ok(), "amd.dce_init");
        st.check(!dce.is_dcn() && dce.flip_next_buffer(true).is_ok(), "amd.dce_flip");
        dce.shutdown();
    }
    st.check(pages.free_pages() == free_start, "amd.zero_page_leaks");

    // 2. Raspberry Pi 4/5 Mailbox + HVS Display + V3D 4.2 MMU/CLE/GLES3 (76 procs)
    {
        GenericMockMmioIo mbox_mmio(0x1000u);
        GenericMockMmioIo hvs_mmio(0x10000u);
        GenericMockMmioIo pv_mmio(0x1000u);
        GenericMockMmioIo v3d_hub(0x10000u);
        GenericMockMmioIo v3d_core(0x10000u);

        VcMailbox mbox{};
        st.check(mbox.init(pages, mbox_mmio).is_ok(), "rpi.mbox_init");
        st.check(mbox.set_power_state(VcMailbox::kPowerDeviceV3d, true).is_ok(), "rpi.mbox_pwr");
        st.check(mbox.set_clock_rate(VcMailbox::kClockV3d, 500000000u).is_ok(), "rpi.mbox_clk");
        mbox.shutdown();

        RpiHvsDisplayDevice hvs{};
        st.check(hvs.init_mmio(pages, hvs_mmio, &pv_mmio, 128u, 64u, false, 2u).is_ok(), "rpi.hvs_init");
        st.check(((hvs.dlist_word_at(hvs.current_dlist_head()) >> 24u) & 0xFu) == 7u, "rpi.hvs4_7words");
        keel::StaticArray<keel::u32, 64u * 64u> cur{};
        hvs.display_set_cursor_image(cur.data(), 2u, 2u, 10u, 10u, true);
        st.check(hvs.flip_next_buffer(true).is_ok(), "rpi.hvs_flip");

        // RPi 5 (BCM2712 HVS5 8-word dlist at 0x4000)
        RpiHvsDisplayDevice hvs5{};
        st.check(hvs5.init_mmio(pages, hvs_mmio, &pv_mmio, 128u, 64u, true, 2u).is_ok(), "rpi.hvs5_init");
        st.check(((hvs5.dlist_word_at(hvs5.current_dlist_head()) >> 24u) & 0xFu) == 8u, "rpi.hvs5_8words");
        hvs5.shutdown();

        V3dDevice v3d{};
        st.check(v3d.init_mmio(pages, v3d_hub, v3d_core, 42u).is_ok(), "rpi.v3d_init");
        // Use a realistic 32-bit BCM2711/2712 physical RAM address for V3D 1-level 40-bit PFN MMU walk.
        const keel::u64 v3d_test_pa = 0x0000000020000000ULL;
        st.check(v3d.mmu().map_pages(0x00200000u, v3d_test_pa, 1u, true).is_ok(), "rpi.v3d_mmu_map");
        auto vtr = v3d.mmu().translate(0x00200040u);
        st.check(vtr.has_value() && vtr.value() == v3d_test_pa + 0x40ULL, "rpi.v3d_mmu_walk");
        v3d.mmu().unmap_pages(0x00200000u, 1u);

        V3dGlEs3Context vctx{};
        st.check(vctx.init(pages, v3d, &hvs).is_ok(), "rpi.gles_init");
        keel::StringRef missing{};
        st.check(verify_gles3_proc_table(vctx.gles_proc_address_fn(), &missing), "rpi.76_procs");
        vctx.make_current();
        using DrawFn = void (*)(keel::u32, keel::i32, keel::i32);
        using ClearColorFn = void (*)(keel::f32, keel::f32, keel::f32, keel::f32);
        using ClearFn = void (*)(keel::u32);
        reinterpret_cast<ClearColorFn>(vctx.resolve_proc("glClearColor"))(0.0f, 1.0f, 0.0f, 1.0f);
        reinterpret_cast<ClearFn>(vctx.resolve_proc("glClear"))(0x00004000u);
        const keel::u32* vclr = reinterpret_cast<const keel::u32*>(hvs.scanout_bytes(hvs.back_scanout_index()).data());
        st.check(vclr[0] == 0xFF00FF00u, "rpi.v3d_clear_pixels");
        reinterpret_cast<DrawFn>(vctx.resolve_proc("glDrawArrays"))(4u, 0, 6);
        st.check(vctx.draw_submit_count() == 1u && vctx.last_bcl_bytes() > 0u && vctx.last_rcl_bytes() > 0u, "rpi.v3d_draw");
        st.check(vctx.gles_readback_scanout().is_ok(), "rpi.v3d_readback_ok");
        pv_mmio.stall_vblank = true;
        pv_mmio.udelay_calls = 0u;
        vctx.gles_set_vsync(false);
        vctx.gles_swap_buffers();
        st.check(pv_mmio.udelay_calls == 0u, "rpi.v3d_vsync_off_skips_vblank");
        vctx.gles_set_vsync(true);
        vctx.gles_swap_buffers();
        st.check(pv_mmio.udelay_calls > 0u, "rpi.v3d_vsync_on_polls_vblank");
        pv_mmio.stall_vblank = false;
        vctx.shutdown();
        v3d.shutdown();
        hvs.shutdown();
    }
    st.check(pages.free_pages() == free_start, "rpi.zero_page_leaks");

    // 3. Rockchip VOP2 + ARM Mali Bifrost G52 JM + Valhall G610 CSF (fw present & missing fallback)
    {
        GenericMockMmioIo vop_mmio(0x10000u);
        GenericMockMmioIo mali_mmio(0x10000u);
        vop_mmio.write32(0x0C00u, 1u); // VP0 active

        RkVop2DisplayDevice vop{};
        st.check(vop.init_mmio(pages, vop_mmio, nullptr, nullptr, false, 128u, 64u, 2u).is_ok(), "rk.vop2_init");
        st.check(vop_mmio.read32(0x1810u) == 1u && vop_mmio.read32(0x0604u) != 0u, "rk.vop2_esmart_ovl");
        keel::StaticArray<keel::u32, 64u * 64u> cur{};
        vop.display_set_cursor_image(cur.data(), 1u, 1u, 8u, 8u, true);
        st.check(vop_mmio.read32(0x1A10u) == 1u, "rk.vop2_esmart1_cursor");
        st.check(vop.flip_next_buffer(true).is_ok() && vop.cfg_done_commits() >= 3u, "rk.vop2_flip");

        MaliDevice bifrost{};
        st.check(bifrost.init_mmio(pages, mali_mmio, MaliArch::BifrostG52).is_ok() && bifrost.has_3d_ready(), "mali.bifrost_init");
        st.check(bifrost.mmu().map_pages(0x000020000000ULL, vop.display_fb_info().phys_base, 1u, true).is_ok(), "mali.lpae_map");
        auto mtr = bifrost.mmu().translate(0x000020000080ULL);
        st.check(mtr.has_value() && mtr.value() == vop.display_fb_info().phys_base + 0x80ULL, "mali.lpae_walk");
        bifrost.mmu().unmap_pages(0x000020000000ULL, 1u);

        MaliGlEs3Context mctx{};
        st.check(mctx.init(pages, bifrost, &vop).is_ok(), "mali.gles_init");
        keel::StringRef missing{};
        st.check(verify_gles3_proc_table(mctx.gles_proc_address_fn(), &missing), "mali.76_procs");
        mctx.make_current();
        using DrawFn = void (*)(keel::u32, keel::i32, keel::i32);
        using ClearColorFn = void (*)(keel::f32, keel::f32, keel::f32, keel::f32);
        using ClearFn = void (*)(keel::u32);
        reinterpret_cast<ClearColorFn>(mctx.resolve_proc("glClearColor"))(0.0f, 0.0f, 1.0f, 1.0f);
        reinterpret_cast<ClearFn>(mctx.resolve_proc("glClear"))(0x00004000u);
        const keel::u32* mclr = reinterpret_cast<const keel::u32*>(vop.scanout_bytes(vop.back_scanout_index()).data());
        st.check(mclr[0] == 0xFF0000FFu, "mali.clear_pixels");
        reinterpret_cast<DrawFn>(mctx.resolve_proc("glDrawArrays"))(4u, 0, 6);
        st.check(mctx.draw_submit_count() == 1u && mali_mmio.mali_js_cmd_writes == 2u, "mali.jm_draw");
        st.check(mctx.gles_readback_scanout().is_ok(), "mali.readback_ok");
        vop_mmio.stall_vblank = true;
        vop_mmio.udelay_calls = 0u;
        mctx.gles_set_vsync(false);
        mctx.gles_swap_buffers();
        st.check(vop_mmio.udelay_calls == 0u, "mali.vsync_off_skips_vblank");
        mctx.gles_set_vsync(true);
        mctx.gles_swap_buffers();
        st.check(vop_mmio.udelay_calls > 0u, "mali.vsync_on_polls_vblank");
        vop_mmio.stall_vblank = false;
        mctx.shutdown();
        bifrost.shutdown();

        // Valhall CSF missing firmware -> clean fallback
        MaliDevice valhall_fb{};
        st.check(valhall_fb.init_mmio(pages, mali_mmio, MaliArch::ValhallG610).is_ok(), "mali.valhall_fb_ok");
        st.check(valhall_fb.csf_fallback_active() && !valhall_fb.has_3d_ready(), "mali.valhall_fb_flag");
        valhall_fb.shutdown();

        // Valhall CSF with firmware blob -> active
        const keel::u8 fake_fw[16]{1u, 2u, 3u, 4u};
        MaliDevice valhall{};
        st.check(valhall.init_mmio(pages, mali_mmio, MaliArch::ValhallG610, keel::ByteRef(fake_fw, sizeof(fake_fw))).is_ok(), "mali.valhall_fw_ok");
        st.check(valhall.has_3d_ready() && valhall.submit_csf_ring(0x100000ULL, 256u).is_ok() && mali_mmio.mali_csf_db_writes == 1u, "mali.valhall_csf_db");
        valhall.shutdown();

        vop.shutdown();
    }
    st.check(pages.free_pages() == free_start, "rk_mali.zero_page_leaks");

    // 4. DisplayCaps::has_hw_cursor reflects actual cursor DMA allocation
    {
        auto make_tight_pool = [](keel::Array<keel::u8>& buf, keel::StaticArray<keel::u64, 4>& bm, keel::bare::PageBitmapAllocator& out, keel::usize n_pages) -> bool {
            buf.clear();
            buf.resize((n_pages + 1u) * keel::bare::PageBitmapAllocator::kPageSize, keel::u8{0});
            const keel::u64 raw = keel::as<keel::u64>(reinterpret_cast<keel::usize>(buf.data()));
            const keel::u64 aligned = keel::bare::align_up_page_u64(raw);
            return out.init(aligned, n_pages, bm.as_mut_ref()).is_ok();
        };

        // 64x64x4 = 16384B = 4 pages per scanout; 2 scanouts = 8 pages -> 0 pages left for 4-page cursor DMA
        {
            keel::Array<keel::u8> b{};
            keel::StaticArray<keel::u64, 4> bm{};
            keel::bare::PageBitmapAllocator tight{};
            st.check(make_tight_pool(b, bm, tight, 8u), "caps.tight_pool_ok");

            GenericMockMmioIo hvs_mmio(0x10000u);
            RpiHvsDisplayDevice hvs{};
            st.check(hvs.init_mmio(tight, hvs_mmio, nullptr, 64u, 64u, false, 2u).is_ok(), "caps.rpi_no_cur_init");
            st.check(!hvs.display_caps().has_hw_cursor, "caps.rpi_has_hw_cursor_false");
            hvs.shutdown();

            GenericMockMmioIo vop_mmio(0x10000u);
            vop_mmio.write32(0x0C00u, 1u);
            RkVop2DisplayDevice vop{};
            st.check(vop.init_mmio(tight, vop_mmio, nullptr, nullptr, false, 64u, 64u, 2u).is_ok(), "caps.rk_no_cur_init");
            st.check(!vop.display_caps().has_hw_cursor, "caps.rk_has_hw_cursor_false");
            vop.shutdown();

            GenericMockMmioIo dce_mmio(0x10000u);
            dce_mmio.write32(0x6800u, 1u);
            dce_mmio.write32(0x6834u, 64u);
            dce_mmio.write32(0x6838u, 64u);
            dce_mmio.write32(0x6820u, 64u);
            AmdDisplayDevice dce{};
            st.check(dce.init_mmio(tight, dce_mmio, {}, 0u, 0x67DFu, {}, 2u).is_ok(), "caps.amd_no_cur_init");
            st.check(!dce.display_caps().has_hw_cursor, "caps.amd_has_hw_cursor_false");
            dce.shutdown();

            MockIntelMmioIo immio{};
            IntelGpuDevice igpu{};
            IntelGpuInitOptions iopts{};
            iopts.pref_width = 64u;
            iopts.pref_height = 64u;
            iopts.scanout_buffers = 2u;
            iopts.enable_3d = false;
            st.check(igpu.init_mmio(tight, immio, {}, 0u, 0x1916u, iopts).is_ok(), "caps.intel_no_cur_init");
            st.check(!igpu.display_caps().has_hw_cursor, "caps.intel_has_hw_cursor_false");
            igpu.shutdown();
        }
        // With ample pages, all 4 report has_hw_cursor == true
        {
            GenericMockMmioIo hvs_mmio(0x10000u);
            RpiHvsDisplayDevice hvs{};
            st.check(hvs.init_mmio(pages, hvs_mmio, nullptr, 64u, 64u, false, 2u).is_ok() && hvs.display_caps().has_hw_cursor, "caps.rpi_has_hw_cursor_true");
            hvs.shutdown();

            GenericMockMmioIo vop_mmio(0x10000u);
            vop_mmio.write32(0x0C00u, 1u);
            RkVop2DisplayDevice vop{};
            st.check(vop.init_mmio(pages, vop_mmio, nullptr, nullptr, false, 64u, 64u, 2u).is_ok() && vop.display_caps().has_hw_cursor, "caps.rk_has_hw_cursor_true");
            vop.shutdown();

            GenericMockMmioIo dce_mmio(0x10000u);
            dce_mmio.write32(0x6800u, 1u);
            dce_mmio.write32(0x6834u, 64u);
            dce_mmio.write32(0x6838u, 64u);
            dce_mmio.write32(0x6820u, 64u);
            AmdDisplayDevice dce{};
            st.check(dce.init_mmio(pages, dce_mmio, {}, 0u, 0x67DFu, {}, 2u).is_ok() && dce.display_caps().has_hw_cursor, "caps.amd_has_hw_cursor_true");
            dce.shutdown();

            MockIntelMmioIo immio{};
            IntelGpuDevice igpu{};
            IntelGpuInitOptions iopts{};
            iopts.pref_width = 64u;
            iopts.pref_height = 64u;
            iopts.scanout_buffers = 2u;
            iopts.enable_3d = false;
            st.check(igpu.init_mmio(pages, immio, {}, 0u, 0x1916u, iopts).is_ok() && igpu.display_caps().has_hw_cursor, "caps.intel_has_hw_cursor_true");
            igpu.shutdown();
        }
    }
    st.check(pages.free_pages() == free_start, "caps.zero_page_leaks");

    keel::println("[PASS] MockMMIO AMD (IPDS/DCN/DCE) + RPi (Mbox/HVS/V3D) + Rockchip/Mali (VOP2/LPAE/JM/CSF)");
}

// ============================================================================
// Laptop Driver Suite Host Tests (ACPI S5/ISO/I2C, PS/2 AUX, DW I2C/I2C-HID,
// AMD xHCI, HDA + DSP Bypass + Codec Profiles, NICs, AHCI, SDHCI, Backlight)
// ============================================================================
class MockHdaMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::u32 ppctl_writes = 0u;
    keel::u32 last_ppctl = 0xFFFFFFFFu;
    keel::u32 codec_vid = 0x10EC0256u; // Realtek ALC256
    bool dual_hdmi_and_alc = false;
    keel::u64 corb_pa = 0u;
    keel::u64 rirb_pa = 0u;
    keel::u16 corb_wp = 0u;
    keel::u16 rirb_wp = 0u;
    bool hp_sense = false;

    MockHdaMmioIo() {
        regs.resize(0x4000u, keel::u8{0});
        // GCAP: OSS=1, ISS=1 (offset 0x00)
        const keel::u32 gcap = (1u << 12) | (1u << 8);
        keel::mem_copy(regs.data() + 0x00u, &gcap, 4u);
        // STATESTS = bit 0 (codec 0 present) at 0x0E (high16 of 0x0C)
        const keel::u32 wakes = 1u << 16;
        keel::mem_copy(regs.data() + 0x0Cu, &wakes, 4u);
        // GCAPLL -> ext cap at 0x200 with cap_id=3 (Processing Pipe), GPROCEN bit 30 set
        const keel::u32 gcapll = 0x200u;
        const keel::u32 pp_hdr = (3u << 16);
        const keel::u32 ppctl = (1u << 30);
        keel::mem_copy(regs.data() + 0x10u, &gcapll, 4u);
        keel::mem_copy(regs.data() + 0x200u, &pp_hdr, 4u);
        keel::mem_copy(regs.data() + 0x204u, &ppctl, 4u);
    }

    keel::u16 read16(keel::usize off) const noexcept override {
        if (off == 0x58u) return rirb_wp;
        if (off + 2u > regs.size()) return 0u;
        keel::u16 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 2u);
        return v;
    }

    void write16(keel::usize off, keel::u16 v) noexcept override {
        if (off == 0x58u && (v & 0x8000u) != 0u) { rirb_wp = 0u; return; }
        if (off == 0x48u) { write32(0x48u, keel::as<keel::u32>(v)); return; }
        if (off + 2u <= regs.size()) {
            keel::mem_copy(regs.data() + off, &v, 2u);
        }
    }

    keel::u32 read32(keel::usize off) const noexcept override {
        if (off == 0x58u) return keel::as<keel::u32>(rirb_wp);
        if (off + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 4u);
        return v;
    }

    void write32(keel::usize off, keel::u32 v) noexcept override {
        if (off == 0x204u) { ++ppctl_writes; last_ppctl = v; }
        if (off == 0x40u) corb_pa = (corb_pa & 0xFFFFFFFF00000000ULL) | v;
        if (off == 0x44u) corb_pa = (corb_pa & 0x00000000FFFFFFFFULL) | (keel::as<keel::u64>(v) << 32);
        if (off == 0x50u) rirb_pa = (rirb_pa & 0xFFFFFFFF00000000ULL) | v;
        if (off == 0x54u) rirb_pa = (rirb_pa & 0x00000000FFFFFFFFULL) | (keel::as<keel::u64>(v) << 32);
        if (off == 0x58u && (v & 0x8000u) != 0u) { rirb_wp = 0u; return; }
        if (off == 0x48u && corb_pa != 0u && rirb_pa != 0u) {
            corb_wp = keel::as<keel::u16>(v & 0xFFu);
            const auto* corb = reinterpret_cast<const keel::u32*>(keel::as<keel::usize>(corb_pa));
            auto* rirb = reinterpret_cast<keel::u64*>(keel::as<keel::usize>(rirb_pa));
            const keel::u32 cmd = corb[corb_wp];
            const keel::u8 cad = keel::as<keel::u8>((cmd >> 28) & 0x0Fu);
            const keel::u16 nid = keel::as<keel::u16>((cmd >> 20) & 0x7Fu);
            const keel::u32 verb = cmd & 0xFFFFFu;
            keel::u32 resp = 0u;
            const keel::u32 active_vid = dual_hdmi_and_alc ? ((cad == 0u) ? 0x8086280Bu : ((cad == 2u) ? 0x10EC0256u : 0u)) : codec_vid;
            if (nid == 0u && verb == 0xF0000u) resp = active_vid;
            else if (nid == 0u && verb == 0xF0004u) resp = (1u << 16) | 1u; // AFG = nid 1
            else if (nid == 1u && verb == 0xF0005u) resp = 0x01u;            // AFG type = Audio
            else if (nid == 1u && verb == 0xF0004u) resp = (2u << 16) | 4u; // nodes 2..5
            else if (nid == 2u && verb == 0xF0009u) resp = (0u << 20) | (1u << 2); // DAC + outamp
            else if (nid == 3u && verb == 0xF0009u) resp = (1u << 20) | (1u << 1); // ADC + inamp
            else if (nid == 4u && verb == 0xF0009u) resp = (4u << 20) | (1u << 2); // Speaker Pin
            else if (nid == 4u && verb == 0xF1C00u) resp = (1u << 20);             // DefDev = Speaker
            else if (nid == 4u && verb == 0xF000Eu) resp = 1u;
            else if (nid == 4u && verb == 0xF0200u) resp = 2u;                     // connected to DAC 2
            else if (nid == 4u && verb == 0xF000Cu) resp = 1u << 16;               // EAPD
            else if (nid == 5u && verb == 0xF0009u) resp = (4u << 20) | (1u << 2); // HP Pin
            else if (nid == 5u && verb == 0xF1C00u) resp = (2u << 20);             // DefDev = HP Out
            else if (nid == 5u && verb == 0xF000Eu) resp = 1u;
            else if (nid == 5u && verb == 0xF0200u) resp = 2u;
            else if (nid == 5u && verb == 0xF0900u) resp = hp_sense ? (1u << 31) : 0u;
            rirb_wp = keel::as<keel::u16>((rirb_wp + 1u) & 0xFFu);
            rirb[rirb_wp] = keel::as<keel::u64>(resp);
            return;
        }
        if (off + 4u <= regs.size()) {
            keel::mem_copy(regs.data() + off, &v, 4u);
        }
    }

    keel::usize window_size() const noexcept override { return regs.size(); }
};

class MockAhciMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::StaticArray<keel::u8, 16u * 512u> disk{};

    MockAhciMmioIo() {
        regs.resize(0x1000u, keel::u8{0});
        write32(0x0Cu, 1u);          // PI: port 0 implemented
        write32(0x128u, 0x00000113u); // SSTS: DET=3
        write32(0x124u, 0x00000101u); // SIG: ATA
    }

    keel::u32 read32(keel::usize off) const noexcept override {
        if (off + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 4u);
        return v;
    }

    void write32(keel::usize off, keel::u32 v) noexcept override {
        if (off == 0x110u || off == 0x210u) {
            const keel::u32 zero = 0u;
            keel::mem_copy(regs.data() + off, &zero, 4u); // W1C PxIS
            return;
        }
        if (off == 0x118u || off == 0x218u) {
            // Mirror ST/FRE into CR/FR immediately for deterministic mock
            const keel::u32 nv = (v & 0x0011u) | (((v & 0x01u) ? (1u << 15) : 0u)) | (((v & 0x10u) ? (1u << 14) : 0u));
            keel::mem_copy(regs.data() + off, &nv, 4u);
            return;
        }
        if ((off == 0x138u || off == 0x238u) && (v & 1u) != 0u) {
            const keel::usize po = (off == 0x238u) ? 0x200u : 0x100u;
            const keel::u64 clb = keel::as<keel::u64>(read32(po + 0x00u)) | (keel::as<keel::u64>(read32(po + 0x04u)) << 32);
            const auto* cl = reinterpret_cast<const keel::u8*>(keel::as<keel::usize>(clb));
            keel::u32 ctba = 0u, ctbau = 0u;
            keel::mem_copy(&ctba, cl + 8u, 4u);
            keel::mem_copy(&ctbau, cl + 12u, 4u);
            const auto* tbl = reinterpret_cast<const keel::u8*>(keel::as<keel::usize>(keel::as<keel::u64>(ctba) | (keel::as<keel::u64>(ctbau) << 32)));
            const keel::u8 cmd = tbl[2];
            const keel::u64 lba = keel::as<keel::u64>(tbl[4]) | (keel::as<keel::u64>(tbl[5]) << 8) | (keel::as<keel::u64>(tbl[6]) << 16);
            const keel::usize secs = keel::as<keel::usize>(tbl[12]) | (keel::as<keel::usize>(tbl[13]) << 8);
            keel::u32 dba = 0u, dbau = 0u;
            keel::mem_copy(&dba, tbl + 0x80u, 4u);
            keel::mem_copy(&dbau, tbl + 0x84u, 4u);
            auto* data = reinterpret_cast<keel::u8*>(keel::as<keel::usize>(keel::as<keel::u64>(dba) | (keel::as<keel::u64>(dbau) << 32)));
            if (cmd == 0xECu) {
                keel::u16 id_words[256]{};
                id_words[100] = (po == 0x200u) ? 32u : 16u;
                keel::mem_copy(data, id_words, 512u);
            } else if (cmd == 0x25u && (lba + secs) * 512u <= disk.size()) {
                keel::mem_copy(data, disk.data() + lba * 512u, secs * 512u);
            } else if (cmd == 0x35u && (lba + secs) * 512u <= disk.size()) {
                keel::mem_copy(disk.data() + lba * 512u, data, secs * 512u);
            }
            const keel::u32 zero = 0u;
            keel::mem_copy(regs.data() + off, &zero, 4u);
            return;
        }
        if (off + 4u <= regs.size()) {
            keel::mem_copy(regs.data() + off, &v, 4u);
        }
    }

    keel::usize window_size() const noexcept override { return regs.size(); }
};

class MockSdhciMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::StaticArray<keel::u8, 4u * 512u> card{};
    keel::u32 cur_lba = 0u;
    keel::usize word_idx = 0u;
    bool app_cmd = false;

    MockSdhciMmioIo() {
        regs.resize(0x100u, keel::u8{0});
        write32(0x24u, 1u << 16); // Card inserted
    }

    keel::u16 read16(keel::usize off) const noexcept override {
        if (off == 0x2Cu) return keel::as<keel::u16>(read_raw16(off) | 0x0002u); // Internal clock stable
        return read_raw16(off);
    }

    void write16(keel::usize off, keel::u16 v) noexcept override {
        if (off == 0x30u || off == 0x32u) {
            const keel::u16 cur = read_raw16(off);
            write_raw16(off, keel::as<keel::u16>(cur & ~v)); // W1C
            return;
        }
        if (off == 0x0Eu) {
            const keel::u8 cmd = keel::as<keel::u8>((v >> 8) & 0x3Fu);
            const keel::u32 arg = read_raw(0x08u);
            if (cmd == 55u) app_cmd = true;
            else if (cmd == 41u && app_cmd) {
                app_cmd = false;
                write_raw(0x10u, (1u << 31) | (1u << 30)); // Ready + SDHC
            } else if (cmd == 3u) {
                write_raw(0x10u, 0x12340000u);
            } else if (cmd == 17u || cmd == 24u) {
                cur_lba = arg;
                word_idx = 0u;
            }
            write_raw16(0x30u, 0x0033u); // CC | TC | BWR | BRR
        }
        write_raw16(off, v);
    }

    keel::u32 read32(keel::usize off) const noexcept override {
        if (off == 0x2Cu) return read_raw(off) | 0x02u; // Internal clock stable
        if (off == 0x20u && cur_lba < 4u && word_idx < 128u) {
            keel::u32 w = 0u;
            keel::mem_copy(&w, card.data() + keel::as<keel::usize>(cur_lba) * 512u + word_idx * 4u, 4u);
            const_cast<MockSdhciMmioIo*>(this)->word_idx++;
            return w;
        }
        return read_raw(off);
    }

    void write32(keel::usize off, keel::u32 v) noexcept override {
        if (off == 0x20u && cur_lba < 4u && word_idx < 128u) {
            keel::mem_copy(card.data() + keel::as<keel::usize>(cur_lba) * 512u + word_idx * 4u, &v, 4u);
            ++word_idx;
            return;
        }
        if (off == 0x0Cu) {
            const keel::u8 cmd = keel::as<keel::u8>((v >> 24) & 0x3Fu);
            const keel::u32 arg = read_raw(0x08u);
            if (cmd == 55u) app_cmd = true;
            else if (cmd == 41u && app_cmd) {
                app_cmd = false;
                write_raw(0x10u, (1u << 31) | (1u << 30)); // Ready + SDHC
            } else if (cmd == 3u) {
                write_raw(0x10u, 0x12340000u);
            } else if (cmd == 17u || cmd == 24u) {
                cur_lba = arg;
                word_idx = 0u;
            }
            write_raw(0x30u, 0x01u); // Command complete
        }
        write_raw(off, v);
    }

    keel::usize window_size() const noexcept override { return regs.size(); }

private:
    keel::u32 read_raw(keel::usize off) const noexcept {
        if (off + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 4u);
        return v;
    }
    void write_raw(keel::usize off, keel::u32 v) noexcept {
        if (off + 4u <= regs.size()) keel::mem_copy(regs.data() + off, &v, 4u);
    }
    keel::u16 read_raw16(keel::usize off) const noexcept {
        if (off + 2u > regs.size()) return 0u;
        keel::u16 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 2u);
        return v;
    }
    void write_raw16(keel::usize off, keel::u16 v) noexcept {
        if (off + 2u <= regs.size()) keel::mem_copy(regs.data() + off, &v, 2u);
    }
};

class MockNicMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    bool link_up = true;
    keel::u32 tx_doorbells = 0u;
    bool saw_unaligned_rtl_write = false;
    bool saw_cr_before_rcr = false;
    bool cr_enabled = false;

    explicit MockNicMmioIo(keel::usize sz = 0x10000u) {
        regs.resize(sz, keel::u8{0});
    }

    void write16(keel::usize off, keel::u16 v) noexcept override {
        if (off + 2u <= regs.size()) keel::mem_copy(regs.data() + off, &v, 2u);
    }

    keel::u32 read32(keel::usize off) const noexcept override {
        if (off == 0x08u) return link_up ? 0x02u : 0x00u; // Intel STATUS.LU
        if (off == 0x6Cu) return link_up ? 0x02u : 0x00u; // Realtek PHYstatus
        if (off + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 4u);
        return v;
    }

    void write32(keel::usize off, keel::u32 v) noexcept override {
        if (off == 0x3Eu || off == 0xDAu) saw_unaligned_rtl_write = true;
        if (off == 0x44u && cr_enabled) saw_cr_before_rcr = true;
        if (off == 0x3818u || off == 0xE018u || off == 0x38u || off == 0x90u) ++tx_doorbells;
        if (off + 4u <= regs.size()) keel::mem_copy(regs.data() + off, &v, 4u);
    }

    void write8(keel::usize off, keel::u8 v) noexcept override {
        if (off == 0x38u || off == 0x90u) ++tx_doorbells;
        if (off == 0x37u) {
            v = keel::as<keel::u8>(v & ~0x10u); // Reset auto-completes
            cr_enabled = ((v & 0x0Cu) == 0x0Cu);
        }
        if (off < regs.size()) regs[off] = v;
    }

    keel::usize window_size() const noexcept override { return regs.size(); }
};

class MockDwI2cMmioIo final : public keel::bare::GpuMmioIo {
public:
    keel::Array<keel::u8> regs{};
    keel::u32 lpss_reset = 0u;
    keel::u32 write_cmds = 0u;

    MockDwI2cMmioIo() {
        regs.resize(0x300u, keel::u8{0});
        write32(0xFCu, 0x44570140u); // DW I2C magic
    }

    keel::u32 read32(keel::usize off) const noexcept override {
        if (off == 0x204u) return lpss_reset;
        if (off == 0x9Cu) return 0u; // IC_ENABLE_STATUS disabled when polled
        if (off == 0x70u) return 0x06u; // TFNF | TFE
        if (off + 4u > regs.size()) return 0u;
        keel::u32 v = 0u;
        keel::mem_copy(&v, regs.data() + off, 4u);
        return v;
    }

    void write32(keel::usize off, keel::u32 v) noexcept override {
        if (off == 0x204u) { lpss_reset = v; return; }
        if (off == 0x10u) { ++write_cmds; return; }
        if (off + 4u <= regs.size()) keel::mem_copy(regs.data() + off, &v, 4u);
    }

    keel::usize window_size() const noexcept override { return regs.size(); }
};

void test_laptop_drivers_host(keel::bare::tests::TestStats& st, keel::bare::PageBitmapAllocator& pages) {
    using namespace keel::bare;
    const keel::usize free_start = pages.free_pages();

    // 1. ACPI S5 PM1 encoder + AMD FCH xHCI profile lookup
    st.check(encode_acpi_pm1_s5_control(5u) == 0x3400u, "laptop.acpi_s5_encode");
    const XhciControllerProfile* amd_xhci = find_xhci_controller_profile(0x1022u, 0x1639u);
    st.check(amd_xhci != nullptr && amd_xhci->name == "amd-fch-xhci", "laptop.amd_xhci_profile");

    // 2. ACPI synthetic FADT + DSDT \_S5_ + I2cSerialBusV2 MSFT HID-over-I2C + MADT ISO
    {
        auto finalize_cksum = [](keel::Array<keel::u8>& t) {
            t[9] = 0u;
            keel::u8 s = 0u;
            for (keel::usize i = 0u; i < t.size(); ++i) s = keel::as<keel::u8>(s + t[i]);
            t[9] = keel::as<keel::u8>(0u - s);
        };
        auto init_hdr = [](keel::Array<keel::u8>& t, const char sig[4], keel::usize sz) {
            t.clear();
            t.resize(sz, keel::u8{0});
            keel::mem_copy(t.data(), sig, 4u);
            const keel::u32 len = keel::as<keel::u32>(sz);
            keel::mem_copy(t.data() + 4u, &len, 4u);
        };

        keel::Array<keel::u8> dsdt;
        init_hdr(dsdt, "DSDT", 128u);
        // \_S5_ Package(2) { BytePrefix 5, ZeroOp }
        const keel::u8 s5_aml[] = {'_', 'S', '5', '_', 0x12u, 0x05u, 0x02u, 0x0Au, 0x05u, 0x00u};
        keel::mem_copy(dsdt.data() + 36u, s5_aml, sizeof(s5_aml));
        // I2cSerialBusV2 descriptor (slave_addr = 0x15) + MSFT HID-over-I2C _DSM UUID + Return(0x20)
        dsdt[56] = 0x8Eu; dsdt[57] = 20u; dsdt[58] = 0u; dsdt[61] = 0x01u;
        dsdt[72] = 0x15u; dsdt[73] = 0x00u;
        const keel::u8 uuid[16] = {
            0xF7u, 0xF6u, 0xDFu, 0x3Cu, 0x67u, 0x42u, 0x55u, 0x45u,
            0xADu, 0x05u, 0xB3u, 0x0Au, 0x3Du, 0x89u, 0x38u, 0xDEu,
        };
        keel::mem_copy(dsdt.data() + 84u, uuid, 16u);
        dsdt[100] = 0xA4u; dsdt[101] = 0x0Au; dsdt[102] = 0x20u;
        finalize_cksum(dsdt);

        keel::Array<keel::u8> fadt;
        init_hdr(fadt, "FACP", 160u);
        const keel::u32 dsdt_pa = 0x3000u;
        const keel::u32 pm1a = 0x0604u;
        keel::mem_copy(fadt.data() + 40u, &dsdt_pa, 4u);
        keel::mem_copy(fadt.data() + 64u, &pm1a, 4u);
        finalize_cksum(fadt);

        keel::Array<keel::u8> madt;
        init_hdr(madt, "APIC", 54u);
        // ISO: bus_irq=0 -> gsi=2, flags=0x000F (active low + level triggered)
        madt[44] = 2u; madt[45] = 10u; madt[47] = 0u; madt[48] = 2u;
        madt[52] = 0x0Fu; madt[53] = 0x00u;
        finalize_cksum(madt);

        keel::Array<keel::u8> xsdt;
        init_hdr(xsdt, "XSDT", 52u);
        const keel::u64 p_fadt = 0x2000ULL, p_madt = 0x4000ULL;
        keel::mem_copy(xsdt.data() + 36u, &p_fadt, 8u);
        keel::mem_copy(xsdt.data() + 44u, &p_madt, 8u);
        finalize_cksum(xsdt);

        keel::StaticArray<keel::u8, 36> rsdp{};
        keel::mem_copy(rsdp.data(), "RSD PTR ", 8u);
        rsdp[15] = 2u;
        const keel::u32 ext_len = 36u;
        const keel::u64 p_xsdt = 0x1000ULL;
        keel::mem_copy(rsdp.data() + 20u, &ext_len, 4u);
        keel::mem_copy(rsdp.data() + 24u, &p_xsdt, 8u);
        keel::u8 c1 = 0u;
        for (keel::usize i = 0u; i < 20u; ++i) c1 = keel::as<keel::u8>(c1 + rsdp[i]);
        rsdp[8] = keel::as<keel::u8>(0u - c1);
        keel::u8 c2 = 0u;
        for (keel::usize i = 0u; i < 36u; ++i) c2 = keel::as<keel::u8>(c2 + rsdp[i]);
        rsdp[32] = keel::as<keel::u8>(0u - c2);

        auto reader = [&](keel::u64 pa, keel::usize min_b) -> keel::ByteRef {
            if (pa == 0x500ULL && min_b <= rsdp.size()) return keel::ByteRef(rsdp.data(), rsdp.size());
            if (pa == 0x1000ULL && min_b <= xsdt.size()) return keel::ByteRef(xsdt.data(), xsdt.size());
            if (pa == 0x2000ULL && min_b <= fadt.size()) return keel::ByteRef(fadt.data(), fadt.size());
            if (pa == 0x3000ULL && min_b <= dsdt.size()) return keel::ByteRef(dsdt.data(), dsdt.size());
            if (pa == 0x4000ULL && min_b <= madt.size()) return keel::ByteRef(madt.data(), madt.size());
            return {};
        };
        auto ar = parse_acpi_tables(0x500ULL, reader);
        st.check(ar.is_ok(), "laptop.acpi_parse_ok");
        if (ar.is_ok()) {
            const auto& info = ar.value();
            st.check(info.has_s5 && info.s5_slp_typa == 5u && info.s5_slp_typb == 0u, "laptop.acpi_s5_parsed");
            st.check(info.pm1a_cnt_blk == 0x0604u, "laptop.acpi_pm1a");
            keel::u32 gsi = 0u; bool lvl = false; bool low = false;
            info.resolve_isa_irq(0u, gsi, lvl, low);
            st.check(gsi == 2u && lvl && low, "laptop.acpi_iso_resolve");
            st.check(info.i2c_hid_count == 1u && info.i2c_hid_entries[0].slave_addr == 0x15u && info.i2c_hid_entries[0].hid_desc_reg == 0x20u, "laptop.acpi_i2c_hid");
        }
    }

    // 3. PS/2 Mouse / IntelliMouse decoder
    {
        Ps2MouseDecoder dec;
        Ps2MouseEvent ev{};
        st.check(!dec.feed_byte(0x00u, ev), "laptop.ps2m_reject_desync");
        st.check(!dec.feed_byte(0x29u, ev), "laptop.ps2m_b0"); // btn0=1, sync=1, y_neg=1
        st.check(!dec.feed_byte(0x05u, ev), "laptop.ps2m_b1"); // dx = +5
        st.check(dec.feed_byte(0xFBu, ev), "laptop.ps2m_b2");  // dy_ps2 = -5 -> screen +5
        st.check(ev.buttons == 1u && ev.dx == 5 && ev.dy == 5, "laptop.ps2m_3byte_values");

        // Overflow discard
        st.check(!dec.feed_byte(0x48u, ev) && !dec.feed_byte(1u, ev) && !dec.feed_byte(1u, ev), "laptop.ps2m_overflow_drop");

        // IntelliMouse 4-byte wheel
        dec.set_intellimouse(true, false);
        st.check(!dec.feed_byte(0x08u, ev) && !dec.feed_byte(0u, ev) && !dec.feed_byte(0u, ev), "laptop.ps2m_im_prefix");
        st.check(dec.feed_byte(0xFFu, ev) && ev.wheel == 1, "laptop.ps2m_im_wheel_up");
    }

    // 4. DW I2C LPSS reset wake + I2C-HID descriptor + PTP gestures
    {
        MockDwI2cMmioIo i2c_mmio;
        DwI2cController i2c;
        st.check(i2c.init_mmio(i2c_mmio, true).is_ok() && (i2c_mmio.lpss_reset & 0x07u) == 0x07u, "laptop.dw_i2c_lpss_wake");
        const keel::u8 tx[2]{0x01u, 0x00u};
        st.check(i2c.write(0x15u, keel::ByteRef(tx, 2u)).is_ok() && i2c_mmio.write_cmds == 2u, "laptop.dw_i2c_tx");
        i2c.shutdown();

        keel::u8 raw_desc[30]{};
        raw_desc[0] = 30u; raw_desc[3] = 1u; raw_desc[4] = 64u; raw_desc[10] = 32u;
        I2cHidDescriptor desc{};
        st.check(parse_i2c_hid_descriptor(keel::ByteRef(raw_desc, 30u), desc) && desc.report_desc_length == 64u, "laptop.i2c_hid_desc");

        I2cHidTouchpad tp;
        PtpReportLayout ptp{};
        ptp.valid = true;
        ptp.has_contact_count = true; ptp.contact_count_bit = 0u; ptp.contact_count_bits = 8u;
        ptp.contact_field_count = 2u;
        ptp.contacts[0].valid = true; ptp.contacts[0].tip_bit = 8u; ptp.contacts[0].has_conf = true; ptp.contacts[0].conf_bit = 9u;
        ptp.contacts[0].x_bit = 16u; ptp.contacts[0].x_bits = 16u;
        ptp.contacts[0].y_bit = 32u; ptp.contacts[0].y_bits = 16u;
        ptp.contacts[1].valid = true; ptp.contacts[1].tip_bit = 48u; ptp.contacts[1].has_conf = true; ptp.contacts[1].conf_bit = 49u;
        ptp.contacts[1].y_bit = 64u; ptp.contacts[1].y_bits = 16u;
        tp.set_ptp_layout_for_test(ptp);

        auto make_pkt = [](keel::u8 count, keel::u8 flags0, keel::u16 x0, keel::u16 y0, keel::u16 y1, keel::StaticArray<keel::u8, 12>& p) {
            p = {};
            p[0] = 12u; p[1] = 0u; p[2] = count; p[3] = flags0;
            p[4] = keel::as<keel::u8>(x0 & 0xFFu); p[5] = keel::as<keel::u8>(x0 >> 8);
            p[6] = keel::as<keel::u8>(y0 & 0xFFu); p[7] = keel::as<keel::u8>(y0 >> 8);
            p[8] = 0x03u;
            p[10] = keel::as<keel::u8>(y1 & 0xFFu); p[11] = keel::as<keel::u8>(y1 >> 8);
        };
        keel::StaticArray<keel::u8, 12> pkt{};
        UsbPointerEvent ev{};
        // Palm (tip=1, conf=0) rejected
        make_pkt(1u, 0x01u, 100u, 100u, 0u, pkt);
        st.check(!tp.feed_input_report(keel::ByteRef(pkt.data(), 12u), 1000ULL, ev), "laptop.ptp_palm_reject");
        // Valid 1-finger move
        make_pkt(1u, 0x03u, 100u, 100u, 0u, pkt);
        st.check(!tp.feed_input_report(keel::ByteRef(pkt.data(), 12u), 1000000ULL, ev), "laptop.ptp_down_no_jump");
        make_pkt(1u, 0x03u, 120u, 115u, 0u, pkt);
        st.check(tp.feed_input_report(keel::ByteRef(pkt.data(), 12u), 5000000ULL, ev) && ev.dx == 20 && ev.dy == 15, "laptop.ptp_move");
        // 2-finger scroll
        make_pkt(2u, 0x03u, 120u, 100u, 100u, pkt);
        keel::discard(tp.feed_input_report(keel::ByteRef(pkt.data(), 12u), 10000000ULL, ev));
        make_pkt(2u, 0x03u, 120u, 150u, 150u, pkt);
        st.check(tp.feed_input_report(keel::ByteRef(pkt.data(), 12u), 15000000ULL, ev) && ev.wheel == 2, "laptop.ptp_2finger_scroll");

        // High-res 4000x4000 PTP coordinate normalization + conf_bit==0 palm rejection + tap jitter tolerance
        I2cHidTouchpad tp_hr;
        PtpReportLayout ptp_hr{};
        ptp_hr.valid = true;
        ptp_hr.contact_field_count = 1u;
        ptp_hr.contacts[0].valid = true;
        ptp_hr.contacts[0].has_conf = true; ptp_hr.contacts[0].conf_bit = 0u;
        ptp_hr.contacts[0].tip_bit = 1u;
        ptp_hr.contacts[0].x_bit = 8u; ptp_hr.contacts[0].x_bits = 16u; ptp_hr.contacts[0].x_min = 0; ptp_hr.contacts[0].x_max = 4000;
        ptp_hr.contacts[0].y_bit = 24u; ptp_hr.contacts[0].y_bits = 16u; ptp_hr.contacts[0].y_min = 0; ptp_hr.contacts[0].y_max = 4000;
        tp_hr.set_ptp_layout_for_test(ptp_hr);
        keel::StaticArray<keel::u8, 7> hpkt{};
        auto mk_hr = [&](keel::u8 flags, keel::u16 x, keel::u16 y) {
            hpkt = {};
            hpkt[0] = 7u; hpkt[2] = flags;
            hpkt[3] = keel::as<keel::u8>(x & 0xFFu); hpkt[4] = keel::as<keel::u8>(x >> 8);
            hpkt[5] = keel::as<keel::u8>(y & 0xFFu); hpkt[6] = keel::as<keel::u8>(y >> 8);
        };
        mk_hr(0x02u, 1000u, 1000u); // tip=1, conf_bit0=0 -> palm rejected
        st.check(!tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 1000ULL, ev), "laptop.ptp_conf_bit0_palm");
        mk_hr(0x03u, 1000u, 1000u);
        keel::discard(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 1000000ULL, ev));
        mk_hr(0x03u, 1080u, 1040u); // 80/4000 * 1000 = 20, 40/4000 * 1000 = 10
        st.check(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 5000000ULL, ev) && ev.dx == 20 && ev.dy == 10, "laptop.ptp_hr_normalize");
        mk_hr(0x00u, 1080u, 1040u);
        keel::discard(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 10000000ULL, ev));
        // Micro-jitter tap (20 raw units -> 5 normalized < 12) triggers tap click
        mk_hr(0x03u, 500u, 500u);
        keel::discard(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 20000000ULL, ev));
        mk_hr(0x03u, 520u, 500u);
        keel::discard(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 40000000ULL, ev));
        mk_hr(0x00u, 520u, 500u);
        st.check(tp_hr.feed_input_report(keel::ByteRef(hpkt.data(), 7u), 60000000ULL, ev) && (ev.buttons & 1u) == 1u, "laptop.ptp_hr_tap_jitter");
    }

    // 5. Intel HD Audio + DSP bypass (PPCTL.GPROCEN=0) + Realtek ALC256 + playback DMA
    {
        MockHdaMmioIo hda_mmio;
        HdaAudioDevice hda;
        st.check(hda.init_mmio(pages, hda_mmio).is_ok(), "laptop.hda_init_ok");
        st.check(hda.dsp_bypassed() && hda_mmio.ppctl_writes == 1u && (hda_mmio.last_ppctl & (1u << 30)) == 0u, "laptop.hda_dsp_bypass");
        st.check(hda.codec_name() == "realtek-alc" && hda.route_info().out_dac_nid == 2u && hda.route_info().speaker_pin_nid == 4u, "laptop.hda_alc256_route");
        const keel::f32 tone[4]{1.0f, -1.0f, 0.5f, -0.5f};
        st.check(hda.write_playback_f32(keel::ArrayRef<keel::f32>(tone, 4u)) == 2u, "laptop.hda_write_f32");
        const auto* pcm = reinterpret_cast<const keel::i16*>(hda.playback_dma_bytes().data());
        st.check(pcm[0] == 32767 && pcm[1] == -32767, "laptop.hda_pcm_dma_data");
        hda.shutdown();

        // Dual-codec bus: cad=0 Intel HDMI (0x8086280B) vs cad=2 Realtek ALC256 (0x10EC0256) -> prefer analog!
        MockHdaMmioIo hda_dual;
        hda_dual.dual_hdmi_and_alc = true;
        const keel::u32 dual_wakes = (1u << 16) | (1u << 18); // cad=0 and cad=2
        keel::mem_copy(hda_dual.regs.data() + 0x0Cu, &dual_wakes, 4u);
        HdaAudioDevice hda2;
        st.check(hda2.init_mmio(pages, hda_dual).is_ok() &&
                 hda2.active_codec_addr() == 2u &&
                 hda2.codec_name() == "realtek-alc" &&
                 !hda2.route_info().is_hdmi,
                 "laptop.hda_prefer_analog_over_hdmi");
        hda2.shutdown();
    }

    // 6. NIC drivers (e1000e, igc, r8168, r8125) + CDC-NCM NTB16 + RTL8153 framing
    {
        const keel::u8 eth[60]{0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x02u, 0x11u};

        MockNicMmioIo m_e1000e;
        IntelE1000eDevice n_e1000e;
        st.check(is_intel_e1000e_pci_id(0x8086u, 0x15F9u) || is_intel_e1000e_pci_id(0x8086u, 0x15E3u), "laptop.e1000e_id");
        st.check(n_e1000e.init_mmio(pages, m_e1000e, 0x15E3u).is_ok() && n_e1000e.is_link_up(), "laptop.e1000e_link_up");
        m_e1000e.tx_doorbells = 0u;
        st.check(n_e1000e.send_frame(keel::ByteRef(eth, sizeof(eth))).is_ok() && m_e1000e.tx_doorbells == 1u, "laptop.e1000e_tx");
        m_e1000e.link_up = false;
        st.check(!n_e1000e.is_link_up(), "laptop.e1000e_link_down");
        n_e1000e.shutdown();

        MockNicMmioIo m_igc;
        IntelIgcDevice n_igc;
        st.check(n_igc.init_mmio(pages, m_igc, 0x125Cu).is_ok() && n_igc.send_frame(keel::ByteRef(eth, sizeof(eth))).is_ok(), "laptop.igc_tx");
        n_igc.shutdown();

        MockNicMmioIo m_rtl;
        RealtekR8169Device n_rtl;
        st.check(n_rtl.init_mmio(pages, m_rtl, 0x8125u).is_ok() && n_rtl.is_8125_family() && n_rtl.driver_name() == "realtek-r8125", "laptop.r8125_init");
        m_rtl.tx_doorbells = 0u;
        st.check(n_rtl.send_frame(keel::ByteRef(eth, sizeof(eth))).is_ok() && m_rtl.tx_doorbells == 1u, "laptop.r8125_tx");
        st.check(!m_rtl.saw_unaligned_rtl_write && m_rtl.saw_cr_before_rcr, "laptop.r8125_regs_and_order");
        n_rtl.shutdown();

        MockNicMmioIo m_rtl8168;
        RealtekR8169Device n_rtl8168;
        st.check(n_rtl8168.init_mmio(pages, m_rtl8168, 0x8168u).is_ok() && !n_rtl8168.is_8125_family() &&
                 !m_rtl8168.saw_unaligned_rtl_write && m_rtl8168.saw_cr_before_rcr,
                 "laptop.r8168_16bit_regs");
        n_rtl8168.shutdown();

        MockNicMmioIo m_killer;
        RealtekR8169Device n_killer;
        st.check(n_killer.init_mmio(pages, m_killer, 0x2600u).is_ok() && n_killer.is_8125_family(),
                 "laptop.killer_e2600_is_8125");
        n_killer.shutdown();

        keel::StaticArray<keel::u8, 256> ntb{};
        const keel::usize nlen = ncm_pack_ntb16(keel::ByteRef(eth, sizeof(eth)), 7u, ntb.as_mut_ref());
        keel::usize got_len = 0u;
        const keel::usize got_cnt = ncm_unpack_ntb16(keel::ByteRef(ntb.data(), nlen), [&](keel::ByteRef f) { got_len = f.size(); });
        st.check(got_cnt == 1u && got_len == sizeof(eth), "laptop.ncm_ntb16_roundtrip");

        keel::StaticArray<keel::u8, 128> rtx{};
        st.check(rtl8153_pack_tx(keel::ByteRef(eth, sizeof(eth)), rtx.as_mut_ref()) == 68u, "laptop.rtl8153_pack_tx");
        keel::StaticArray<keel::u8, 128> rrx{};
        const keel::u32 rx_opts = sizeof(eth) + 4u;
        keel::mem_copy(rrx.data(), &rx_opts, 4u);
        keel::mem_copy(rrx.data() + 24u, eth, sizeof(eth));
        keel::usize rlen = 0u;
        st.check(rtl8153_unpack_rx(keel::ByteRef(rrx.data(), 24u + sizeof(eth) + 4u), [&](keel::ByteRef f) { rlen = f.size(); }) == 1u && rlen == sizeof(eth), "laptop.rtl8153_unpack_rx");
    }

    // 7. AHCI & SDHCI block roundtrips
    {
        MockAhciMmioIo ahci_mmio;
        AhciDevice ahci;
        st.check(ahci.init_mmio(pages, ahci_mmio).is_ok() && ahci.block_count() == 16u, "laptop.ahci_init");
        keel::StaticArray<keel::u8, 512> wbuf{};
        keel::StaticArray<keel::u8, 512> rbuf{};
        wbuf[0] = 0x5Au; wbuf[511] = 0xA5u;
        st.check(ahci.write_blocks(2u, keel::ByteRef(wbuf.data(), 512u)).is_ok(), "laptop.ahci_write");
        st.check(ahci.read_blocks(2u, rbuf.as_mut_ref()).is_ok() && rbuf[0] == 0x5Au && rbuf[511] == 0xA5u, "laptop.ahci_read");
        ahci.shutdown();

        // Multi-port AHCI: port 0 + port 2 active; min_port=1 must select port 2 (32 sectors)
        MockAhciMmioIo ahci_mp;
        ahci_mp.write32(0x0Cu, (1u << 0) | (1u << 2));
        ahci_mp.write32(0x228u, 0x00000113u);
        ahci_mp.write32(0x224u, 0x00000101u);
        AhciDevice ahci2;
        st.check(ahci2.init_mmio(pages, ahci_mp, 1u).is_ok() && ahci2.active_port() == 2u && ahci2.block_count() == 32u,
                 "laptop.ahci_multi_port");
        ahci2.shutdown();

        MockSdhciMmioIo sd_mmio;
        SdhciBlockDevice sd;
        st.check(sd.init_mmio(sd_mmio).is_ok() && sd.is_high_capacity(), "laptop.sdhci_init");
        rbuf = {};
        st.check(sd.write_blocks(1u, keel::ByteRef(wbuf.data(), 512u)).is_ok(), "laptop.sdhci_write");
        st.check(sd.read_blocks(1u, rbuf.as_mut_ref()).is_ok() && rbuf[0] == 0x5Au && rbuf[511] == 0xA5u, "laptop.sdhci_read");
        sd.shutdown();
    }

    // 8. Intel Display Backlight PWM scaling
    {
        MockIntelMmioIo immio;
        immio.write32(0xC8254u, 2000u << 16); // Period = 2000
        IntelGpuDevice igpu;
        IntelGpuInitOptions opts{};
        opts.pref_width = 64u;
        opts.pref_height = 64u;
        opts.enable_3d = false;
        st.check(igpu.init_mmio(pages, immio, {}, 0u, 0x1916u, opts).is_ok(), "laptop.intel_bl_init");
        st.check(igpu.display_set_backlight_percent(50u).is_ok() && igpu.display_backlight_percent() == 50u, "laptop.intel_bl_50");
        st.check((immio.read32(0xC8254u) & 0xFFFFu) == 1000u, "laptop.intel_bl_pwm_duty");
        igpu.shutdown();
    }

    st.check(pages.free_pages() == free_start, "laptop.zero_page_leaks");
    keel::println("[PASS] Laptop Driver Suite Host tests (ACPI S5/ISO/I2C, PS/2 AUX, DW I2C/PTP, HDA/ALC256, e1000e/igc/r8125/NCM/RTL8153, AHCI, SDHCI, Backlight)");
}

} // namespace

int main() {
    keel::LeakCheckScope leak_check("test_bare_host");

    constexpr keel::usize kPoolPages = 2048u;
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
    test_m6_host_subsystems(extra);
    test_m6_2_usb_audio_host(extra);
    test_m7_1_host_subsystems(extra);
    test_m7_2_host_subsystems(extra);
    test_virtio_gpu_wire_layout(extra);
    test_virgl_glsl_to_tgsi(extra);
    test_edid_and_video_cmdline(extra);
    test_mtrr_wc_planner(extra, pages);
    test_intel_eu_7_guikit_shaders(extra);
    test_mock_mmio_intel_gpu(extra, pages);
    test_mock_mmio_amd_rpi_mali(extra, pages);
    test_laptop_drivers_host(extra, pages);
    return (base_rc == 0 && extra.failed == 0u) ? 0 : 1;
}
