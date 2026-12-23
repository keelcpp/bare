# `keel::bare` Design & Roadmap

## Purpose

`keel::bare` is a **Higher-Half Hybrid Operating System** designed natively for the `keelcpp` C++20 ecosystem (`keel`, `net`, `ftp`, `http`, `crypto`, `ipc`, `font`, `imagefile`, `audiodevice`, and `guikit`). Every subsystem is built from scratch with zero third-party runtime dependencies.

## Architecture: Higher-Half Hybrid OS

- **Kernel space (`0xFFFF_8000_0000_0000+`, `EL1` / `Ring 0`)**:
  - **HHDM (`0xFFFF_8000_0000_0000 .. 0xFFFF_BFFF_FFFF_FFFF`)**: linear direct map of physical RAM (`Normal Write-Back, Inner Shareable`), MMIO (`Device-nGnRnE` / `UC`), and framebuffers (`Write-Combining`).
  - **KernelVM (`0xFFFF_C000_0000_0000 .. 0xFFFF_DFFF_FFFF_FFFF`)**: dynamic 4 KiB virtual mapping window for `GuardedAllocation` (`KEEL_MEM_DIAG=guard`), dynamic MMIO/DMA buffers, and signed `.kdrv`/`.so` kernel driver modules (`keel::DynLib`).
  - **Shared across all address spaces**: `TTBR1_EL1` on AArch64, global upper `PML4[256..511]` entries on x86_64.
- **User space (`0x0000_0000_0000_0000 .. 0x0000_7FFF_FFFF_FFFF`, `EL0` / `Ring 3`, reserved for M5)**:
  - Per-process lower-half page tables (`TTBR0_EL1` / `PML4[0..255]`) with Page `0x0` permanently unmapped so `nullptr` always traps in hardware.
  - Native `ChildProcess::spawn` model (no POSIX `fork()`), narrow capability-scoped syscall ABI matching `keel/pal.h`, and zero-copy graphics/audio via `keel::ipc` (`ShmRegion` + `KIPC`).

## Target Platforms

| Target | Boot Path | Console / Display | Key Hardware |
| :--- | :--- | :--- | :--- |
| **QEMU `aarch64` (`-M virt`)** | ARM64 Image header (`kernel8.img`) + DTB in `x0`, `EL2 -> EL1` | `PL011` UART, `ramfb` / `virtio-gpu` | `virtio-rng`, `virtio-blk`, `virtio-net`, `qemu-xhci`, `GICv2`, Generic Timer |
| **Raspberry Pi 4 (BCM2711)** | Firmware loads `kernel8.img` at `0x80000` + DTB | `PL011` UART, VideoCore Mailbox FB | `EMMC2`, `BCM GENET v5`, PCIe `VL805` `xHCI`, `V3D 4.2` |
| **QEMU `x86_64` (UEFI OVMF)** | `EFI/BOOT/BOOTX64.EFI` (PE/COFF via `lld-link`) | `COM1` (`0x3F8`), UEFI GOP FB | `ACPI` (`MADT`/`MCFG`/`HPET`), `RDRAND`/`RDSEED`, `virtio-blk`/`nvme`, `virtio-net`/`e1000`, `qemu-xhci` |
| **Modern `x86_64` PCs / Mini-PCs** | `EFI/BOOT/BOOTX64.EFI` on FAT32 ESP | UEFI GOP FB (Write-Combining) | `NVMe`, `xHCI`, `Intel e1000e`/`igc`, `Realtek RTL8168`/`8125` |

## Layer Architecture

1. **`src/arch/{aarch64,x86_64}/`**: Minimal assembly and hardware bootstrap — early boot, `VBAR_EL1` / `GDT`+`TSS`+`IDT`, 4-level higher-half MMU (`W^X`, `HHDM`, `Write-Combining`, Guard Pages), hardware fault probes, `TSC`/`Generic Timer`, hardware RNG, future `GICv2`/`LAPIC`, SMP (`PSCI` / `INIT-SIPI-SIPI`), and TLS (`TPIDR_EL0` / `FS_BASE`).
2. **`src/kernel/`**: Architecture-independent core — `PageBitmapAllocator`, `FDT/DTB` parser, `ACPI` flat table parser (`RSDP`, `RSDT`/`XSDT`, `MADT`, `MCFG`, `HPET`), `MMU` guarded allocation helpers, future SMP scheduler and `Mutex`/`SharedMutex`/`CondVar`.
3. **`src/fs/`** *(planned M3)*: Pure `keel` C++ storage stack — `MBR`/`GPT`, `LruCache`-backed block cache, VFS mount table, **FAT32**, and **exFAT**.
4. **`src/net_stack/`** *(planned M4)*: Pure `keel` C++ TCP/IP stack — Ethernet II, ARP, IPv4, ICMP, UDP, DHCP, DNS, RFC 9293 TCP, TLS 1.3 over `keel::crypto`.
   - Target NIC driver set (6 drivers): `virtio-net`, USB `CDC-ECM/NCM` + `RTL8152/8153/8156`, `Broadcom GENET v5`, `Intel e1000/e1000e`, `Realtek RTL8168/8125`, `Intel I225/I226 (igc)`.
5. **`src/elf/` & `Process`** *(planned M5)*: `ELF64` dynamic loader (`keel::DynLib`) for signed `.kdrv`/`.so` kernel drivers and isolated `EL0`/`Ring 3` `.kapp` user processes (`ChildProcess::spawn` + `keel::ipc`).
6. **`src/usb/`** *(planned M6)*: `PCIe ECAM`, `xHCI` USB 3.0 ring controller, USB Core, Hub, `Mass Storage (BOT/SCSI)`, `HID`, `CDC-ACM`, `CDC-ECM/NCM`, and `USB Audio (UAC 1.0/2.0)`.
7. **`src/pal/` & `src/freestanding_cxx/`**: Freestanding `keel` runtime adapter and minimal C++ headers without external libc/libstdc++.

## Milestones

- **M0 (Done)**: Repo layout, dual-mode CMake (Host + AArch64 bare + x86_64 UEFI), freestanding `keel` runtime, `PageBitmapAllocator`, `BlockDevice`/`RamBlockDevice`, `NetDevice`/`LoopbackNetDevice`, `FramebufferInfo`, automated QEMU `ctest` runner on both architectures, `VBAR_EL1` early panic handler, global C++ ctor verification.
- **M1 (Done)**: Portable `FDT/DTB` (multi-bank RAM + GICv2) and `ACPI` (`MADT`/`MCFG`/`HPET`) parsers, `x86_64` `GDT`/`TSS`/`IDT` exception handlers, 4-level **Higher-Half MMU** (`HHDM`, `KernelVM`, `W^X`, UEFI memory-map `DeviceMmio` vs `WriteBack`, PE/COFF section `W^X`, `Write-Combining` PAT, unmapped Null Page, `GuardedAllocation` with live hardware fault probes on both architectures, `O(1)` AArch64 page table scaling, `-mstrict-align` removed), calibrated `TSC` frequency on `x86_64`, and hardware RNG (`RDRAND`/`RNDR`/`virtio-rng`).
- **M2 (Done)**:
  - **M2.1 (Done)**: Per-CPU `CpuLocal` (`TPIDR_EL1` / `IA32_GS_BASE`), `TicketSpinLock` / `IrqSpinLock`, SMP-safe heap/console/per-CPU scratch arenas, `GICv2` + ARM Generic Virtual Timer (`CNTV`) with full GPR+NEON TrapFrame on AArch64, 256-vector IDT (`IST1`/`IST2` + `fxsave64`/`fxrstor64`) + `8259 PIC` disable + `Local APIC` (xAPIC/x2APIC) + `LAPIC Timer` on `x86_64`, `monotonic_ns()`, and `wfi`/`hlt`-based `sleep_us()`.
  - **M2.2 (Done)**: 4-core SMP bring-up (`PSCI CPU_ON` / `spin-table` / `INIT-SIPI-SIPI` real-to-long-mode trampoline with Guard-Paged stacks), per-CPU `GDT`/`TSS`, thread-safe `PageBitmapAllocator`, `GICv2` SGI & `LAPIC` IPIs (`Reschedule` / deadlock-free `CallFunction`), and synchronous `x86_64` SMP TLB shootdown verified in QEMU `-smp 4`.
  - **M2.3 (Done)**: Preemptive SMP scheduler with Guard-Page kernel stacks, hardware `thread_local` (`TPIDR_EL0` / PE-COFF `%gs:0x58` + `IA32_FS_BASE` + `__cxa_thread_atexit`/`__tlregdtor`), SMP-safe magic statics, per-thread scratch arenas, `WaitQueue`/`Mutex`/`SharedMutex`/`CondVar`/`OnceFlag`, `keel::Thread`, `keel::ThreadPool`, and `keel::parallel_team`.
- **M3 (Done)**: `PCIe ECAM` scanner + BAR aperture allocator, `DmaBuffer` + `mmu_map_mmio`, `virtio-blk` (MMIO v1/v2 + Modern PCI), `NVMe 1.4` (Admin + I/O queues + PRP lists), `CRC32`, `MBR`/`GPT` (with backup header recovery), thread-safe LRU write-back `BlockCache` (LBA-sorted coalesced flush), `FAT32` (mirrored FATs, FSInfo, VFAT LFN UTF-16LE/surrogates), `exFAT` (Main+Backup VBR checksums, Allocation Bitmap, Up-case Table, `NoFatChain` fast-path with automatic FAT materialization), `Vfs` (longest-prefix mounts, synthetic parent dirs, advisory `Shared`/`Exclusive` locks), and freestanding `<keel/io.h>` & `<keel/fs.h>` PAL.
- **M4 (Done)**: Zero-dependency TCP/IP stack (`Ethernet II`, `ARP` pending queue, `IPv4`, `ICMP`, `UDP`, `DHCPv4`, `DNS`, RFC 9293 `TCP` with in-place OOO reassembly & RTO/Fast-Retransmit, `WakePipe`, `poll`), `virtio-net` (MMIO v1/v2 + Modern PCI) and `Intel e1000` (82540EM/82574L) drivers, freestanding `keel::net` PAL, and unmodified `keel::ftp` server/client running over NVMe `exFAT` on QEMU `aarch64` & `x86_64` UEFI.
- **M4.5 (Done)**: Hardware-accelerated `AES-GCM` (`AES-NI`/`PCLMULQDQ` on `x86_64`, `ARMv8 Crypto AESE/PMULL` on `AArch64`), `NIST P-256` (`secp256r1`) ECDH/ECDSA in `keel::crypto`, native zero-dependency RFC 8446 TLS 1.3 + X.509v3 backend in `keel::net`, pure-`keel::net` `HttpClient` / `WebSocketClient` / `HttpServer` in `keel::http`, and live bare-metal Explicit FTPS (`AUTH TLS` + `PROT P` + TLS 1.3 PSK session reuse) and HTTPS over NVMe `exFAT`.
- **M5 (Done)**: `ELF64` dynamic module loader (signed `.kmod` with `KMODSIG1` Ed25519 verification, strict `W^X` + `PT_GNU_RELRO` + unmapped head/tail guard pages in `KernelVM`, `DT_INIT_ARRAY`/`DT_FINI_ARRAY`, `vm_release_range` recycling, `keel::DynLib` PAL) and isolated `EL0`/`Ring 3` user processes (`.kapp` `ELF64` `ET_DYN` PIE, per-process lower-half `TTBR0_EL1` / `PML4[1..255]`, `svc #0` / `syscall`/`sysretq` + `swapgs`, `CR4.SMEP` / `PXN`, fault-safe `copy_from_user`/`copy_to_user`, capability `HandleTable`, `ShmObject`, bidirectional `'KIPC'` `IpcChannel`, `keel::ChildProcess` PAL).
- **M6**: `PCIe ECAM` + `xHCI` USB 3.0 stack, Hub, Mass Storage, HID, CDC Ethernet, optional USB Audio, framebuffer console via `keel::font`.
- **M7**: Real hardware bring-up — `x86_64` PC boot via `BOOTX64.EFI` and Raspberry Pi 4 (`VL805` mailbox firmware init, `EMMC2`, `BCM GENET v5`).
