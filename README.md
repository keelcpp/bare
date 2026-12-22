# `keel::bare`

Zero-dependency C++20 Unikernel / Library OS built on top of `keelcpp` targeting **AArch64** (QEMU `virt`, Raspberry Pi 4) and **x86_64** (QEMU UEFI, modern PCs/mini-PCs).

## Architecture Overview

- **Dual-mode design**: portable kernel/protocol logic (`page_alloc`, `BlockDevice`, `NetDevice`, future `fs/`, `net_stack/`, `usb/`, `elf/`) builds and runs both on a desktop host under `KEEL_MEM_DIAG=full` and on bare metal inside QEMU.
- **No external runtime or STL**: cross-compiles directly with Clang/LLVM using `-ffreestanding -fno-exceptions -fno-rtti -nostdlib -nostdinc++` and a minimal freestanding C++ header shim in `src/freestanding_cxx/`.
- **Strict `keel` guidelines**: all portable headers and sources follow `keel_enforce_guidelines` (`BAN_STL ON`, fixed-width integer/float aliases, explicit `keel::as<T>`, zero raw `new`/`delete`).

## Quickstart (Windows + VS 2022 LLVM + QEMU)

### 1. Host Build & Tests (`KEEL_MEM_DIAG=full`)

```powershell
cmake -S . -B build
cmake --build build
$env:KEEL_MEM_DIAG = 'full'
ctest --test-dir build --output-on-failure
```

### 2. AArch64 Bare-Metal QEMU Build & Test

```powershell
$ninja = 'C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
cmake -S . -B build-aarch64 -G Ninja -DCMAKE_MAKE_PROGRAM="$ninja" -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/aarch64-bare.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-aarch64
ctest --test-dir build-aarch64 --output-on-failure -V
```

### 3. x86_64 UEFI Bare-Metal QEMU Build & Test

```powershell
$ninja = 'C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
cmake -S . -B build-x86_64 -G Ninja -DCMAKE_MAKE_PROGRAM="$ninja" -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/x86_64-uefi.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-x86_64
ctest --test-dir build-x86_64 --output-on-failure -V
```

See [DESIGN.md](DESIGN.md) for the full architecture and M0–M7 milestone roadmap.
