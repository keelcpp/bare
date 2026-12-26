#include "keel/bare/nic_drivers.h"
#include "keel/bare/e1000.h"
#include "keel/bare/irq.h"
#include "keel/bare/usb_net.h"
#include "keel/bare/virtio_net.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

UniquePtr<NetDevice> probe_best_nic(PageBitmapAllocator& pages,
                                    PcieBus* pci,
                                    ArrayRef<UsbBus*> usb_buses,
                                    const FdtSummary* fdt) noexcept {
    UniquePtr<NetDevice> fallback{};

    auto consider = [&](UniquePtr<NetDevice> dev) noexcept -> UniquePtr<NetDevice> {
        if (!dev) return {};
        if (dev->is_link_up()) {
            return dev;
        }
        if (!fallback) {
            fallback = keel::move(dev);
        }
        return {};
    };

    if (pci && pci->is_initialized()) {
        for (usize i = 0u; i < pci->devices().size(); ++i) {
            const PcieDeviceInfo& pd = pci->devices()[i];
            if (is_intel_e1000e_pci_id(pd.vendor_id, pd.device_id)) {
                auto d = make_unique<IntelE1000eDevice>();
                if (d && d->init_pci(pages, *pci, pd).is_ok()) {
                    if (auto win = consider(keel::move(d))) return win;
                }
            } else if (is_intel_igc_pci_id(pd.vendor_id, pd.device_id)) {
                auto d = make_unique<IntelIgcDevice>();
                if (d && d->init_pci(pages, *pci, pd).is_ok()) {
                    if (auto win = consider(keel::move(d))) return win;
                }
            } else if (is_realtek_r8169_pci_id(pd.vendor_id, pd.device_id)) {
                auto d = make_unique<RealtekR8169Device>();
                if (d && d->init_pci(pages, *pci, pd).is_ok()) {
                    if (auto win = consider(keel::move(d))) return win;
                }
            } else if (pd.vendor_id == 0x8086u &&
                       (pd.device_id == 0x100Eu || pd.device_id == 0x100Fu ||
                        pd.device_id == 0x1004u || pd.device_id == 0x107Cu)) {
                auto d = make_unique<E1000Device>();
                if (d && d->init_pci(pages, *pci, pd).is_ok()) {
                    if (auto win = consider(keel::move(d))) return win;
                }
            } else if (pd.vendor_id == 0x1AF4u && (pd.device_id == 0x1041u || pd.device_id == 0x1000u)) {
                auto d = make_unique<VirtioNetDevice>();
                if (d && d->init_pci(pages, *pci, pd).is_ok()) {
                    if (auto win = consider(keel::move(d))) return win;
                }
            }
        }
    }

#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    if (fdt) {
        for (usize i = 0u; i < fdt->virtio_mmio_count; ++i) {
            auto d = make_unique<VirtioNetDevice>();
            if (d && d->init_mmio(pages, fdt->virtio_mmio_bases[i]).is_ok()) {
                if (auto win = consider(keel::move(d))) return win;
            }
        }
    }
#else
    keel::discard(fdt);
#endif

    // Check USB NICs (CDC-NCM smartphone tether, RTL8153 dongles, CDC-ECM) — prefer active USB over unplugged RJ-45!
    for (usize bi = 0u; bi < usb_buses.size(); ++bi) {
        UsbBus* bus = usb_buses[bi];
        if (!bus) continue;
        for (usize di = 0u; di < bus->devices().size(); ++di) {
            const UsbDeviceRecord& udev = bus->devices()[di];
            if (udev.slot_id == 0u) continue;
            if (is_usb_rtl8153_id(udev.dev_desc.vendor_id, udev.dev_desc.product_id)) {
                auto d = make_unique<UsbRtl8153Device>();
                if (d && d->init(pages, *bus, udev).is_ok()) {
                    return d;
                }
            }
            for (usize ai = 0u; ai < udev.active_config.alt_count; ++ai) {
                const auto& alt = udev.active_config.alts[ai];
                if (alt.class_code == 0x02u && alt.subclass == 0x0Du) {
                    auto d = make_unique<UsbCdcNcmDevice>();
                    if (d && d->init(pages, *bus, udev).is_ok()) {
                        return d;
                    }
                } else if (alt.class_code == 0x02u && alt.subclass == 0x06u) {
                    auto d = make_unique<UsbCdcEcmDevice>();
                    if (d && d->init(pages, *bus, udev).is_ok()) {
                        return d;
                    }
                }
            }
        }
    }

    // If only an unplugged PCI NIC exists, wait briefly for PHY auto-negotiation before returning it.
    if (fallback && !fallback->is_link_up()) {
        for (u32 w = 0u; w < 16u; ++w) {
            sleep_us(50000u);
            if (fallback->is_link_up()) break;
        }
    }
    return fallback;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
