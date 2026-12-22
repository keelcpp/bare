# `keel::bare` Design & Roadmap

## Purpose

`keel::bare` is a single-address-space Unikernel / Library OS designed specifically for the `keelcpp` C++20 ecosystem (`keel`, `net`, `ftp`, `http`, `crypto`, `font`, `imagefile`, `audiodevice`, and `guikit`). Every subsystem is built from scratch with zero third-party runtime dependencies.

## Target Platforms

| Target | Boot Path | Console / Display | Key Hardware |
| :--- | :--- | :--- | :--- |
| **QEMU `aarch64` (`-M virt`)** | Raw ELF binary (`kernel8.img`) at `0x40080000`, `EL2 -> EL1` | `PL011` UART (`0x09000000`), `ramfb` / `virtio-gpu` | `virtio-blk`, `virtio-net`, `qemu-xhci`, `GICv2`, Generic Timer |
| **Raspberry Pi 4 (BCM2711)** | Firmware loads `kernel8.img` at `0x80000` | `PL011` UART, VideoCore Mailbox FB | `EMMC2`, `BCM GENET v5`, PCIe `VL805` `xHCI`, `V3D 4.2` |
| **QEMU `x86_64` (UEFI OVMF)** | `EFI/BOOT/BOOTX64.EFI` (PE/COFF via `lld-link`) | `COM1` (`0x3F8`), UEFI GOP FB | `virtio-blk`/`nvme`, `virtio-net`/`e1000`, `qemu-xhci`, `LAPIC`/`TSC` |
| **Modern `x86_64` PCs / Mini-PCs** | `EFI/BOOT/BOOTX64.EFI` on FAT32 ESP | UEFI GOP FB (Write-Combining) | `NVMe`, `xHCI`, `Intel e1000e`/`igc`, `Realtek RTL8168`/`8125` |

## Layer Architecture

1. **`src/arch/{aarch64,x86_64}/`**: Minimal assembly and hardware bootstrap (~2,000 LOC per arch) — early boot, MMU (`W^X` + Guard Pages), interrupt controllers (`GICv2` / `LAPIC`), monotonic timers (`CNTVCT_EL0` / `RDTSC`), SMP bring-up (`PSCI`/spin-table & `INIT-SIPI-SIPI`), and TLS registers (`TPIDR_EL0` / `FS_BASE`).
2. **`src/kernel/`**: Architecture-independent core — `PageBitmapAllocator`, future slab/virtual allocator integration, preemptive SMP scheduler, and intrusively-queued `Mutex`/`SharedMutex`/`CondVar`.
3. **`src/fs/`** *(planned)*: Pure `keel` C++ storage stack — `MBR`/`GPT`, `LruCache`-backed block cache, VFS mount table, **FAT32** (Pi boot partition), and **exFAT** (`NoFatChain`, `NameHash`, `ValidDataLength`, 64-bit file sizes).
4. **`src/net_stack/`** *(planned)*: Pure `keel` C++ TCP/IP stack — Ethernet II, ARP, IPv4, ICMP, UDP, DHCP, DNS, RFC 9293 TCP, and TLS 1.3 over `keel::crypto`.
   - Target NIC driver set (6 drivers): `virtio-net`, USB `CDC-ECM/NCM` + `RTL8152/8153/8156`, `Broadcom GENET v5`, `Intel e1000/e1000e`, `Realtek RTL8168/8125`, `Intel I225/I226 (igc)`.
5. **`src/usb/`** *(planned)*: `PCIe ECAM`, `xHCI` (USB 3.0 ring controller), USB Core enumeration, Hub class (required for RPi 4 internal `VL817` USB 2.0 hub), `Mass Storage (BOT/SCSI)`, `HID`, `CDC-ACM`, `CDC-ECM/NCM`, and `USB Audio (UAC 1.0/2.0)`.
6. **`src/elf/`** *(planned)*: `ELF64` shared object (`.so`) dynamic loader backing `keel::DynLib` with `W^X` protection, AArch64 `I-Cache` invalidation (`dc cvau` / `ic ivau`), and signature verification via `keel::crypto`.
7. **`include/keel/bare/framebuffer.h` & `DisplayDevice`** *(planned)*: Linear framebuffer (`UEFI GOP` / VideoCore Mailbox) mapped Write-Combining with RAM backbuffer, dirty rects, and SIMD multi-threaded rendering for `guikit`; optional `virtio-gpu`, RPi4 page-flip/VSync, and hardware 3D backends (`V3D 4.2`, `Intel Gen9/Gen12`).
8. **`src/pal/` & `src/freestanding_cxx/`**: Platform abstraction layer implementing `keel` core/allocator/arena/console hooks and minimal freestanding C++ headers without external libc/libstdc++.

## Milestones

- **M0 (Current)**: Repo layout, dual-mode CMake (Host + AArch64 bare + x86_64 UEFI), freestanding `keel` runtime (`core`, `format`, `number`, `utf8`, `atomic`, `math`, `complex`, `calendar`, `tensor_layout`), `PageBitmapAllocator`, `BlockDevice`/`RamBlockDevice`, `NetDevice`/`LoopbackNetDevice`, `FramebufferInfo`, automated QEMU `ctest` runner on both architectures.
- **M1**: Physical memory map ingestion (UEFI / DTB), 4-level MMU (`W^X` + Guard Pages for `KEEL_MEM_DIAG=guard`), hardware RNG (`RDRAND` / `RNDR`), full `keel` core test suite in QEMU.
- **M2**: Interrupt controllers (`GICv2` / `LAPIC`), timer preemption, SMP bring-up, TLS (`TPIDR_EL0` / `FS_BASE` + `__cxa_thread_atexit`), `Mutex`/`SharedMutex`/`CondVar`, `keel::Thread` & `keel::ThreadPool`.
- **M3**: `MBR`/`GPT`, `BlockCache`, `FAT32` + `exFAT`, `virtio-blk`, `NVMe`, `keel::File` & `keel::fs_*` PAL binding.
- **M4**: Host-tested TCP/IP stack (Ethernet/ARP/IPv4/ICMP/UDP/DHCP/DNS/TCP), `virtio-net` + `e1000`, `keel::net` + `keel::ftp` server running in QEMU.
- **M5**: `ELF64` dynamic module loader (`keel::DynLib`) with `keel::crypto` signature verification and live download/load over network.
- **M6**: `PCIe ECAM` + `xHCI` USB 3.0 stack, Hub, Mass Storage, HID, CDC Ethernet, optional USB Audio, framebuffer console via `keel::font`.
- **M7**: Real hardware bring-up — `x86_64` PC boot via `BOOTX64.EFI` (`NVMe` / `xHCI` / `e1000e` / `RTL8168` / `igc`) and Raspberry Pi 4 (`VL805` mailbox firmware init, `EMMC2`, `BCM GENET v5`).
