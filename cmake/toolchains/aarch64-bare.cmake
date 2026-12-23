# Toolchain for AArch64 freestanding bare-metal targets (QEMU virt, Raspberry Pi 4)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(_KEEL_LLVM_HINTS
    "C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/LLVM/bin"
)

find_program(KEEL_CLANGXX NAMES clang++ clang++.exe HINTS ${_KEEL_LLVM_HINTS})
find_program(KEEL_CLANG NAMES clang clang.exe HINTS ${_KEEL_LLVM_HINTS})
find_program(KEEL_LLD NAMES ld.lld ld.lld.exe HINTS ${_KEEL_LLVM_HINTS})
find_program(KEEL_AR NAMES llvm-ar llvm-ar.exe HINTS ${_KEEL_LLVM_HINTS})
find_program(KEEL_OBJCOPY NAMES llvm-objcopy llvm-objcopy.exe HINTS ${_KEEL_LLVM_HINTS})

if(NOT KEEL_CLANGXX OR NOT KEEL_LLD OR NOT KEEL_OBJCOPY)
    message(FATAL_ERROR "aarch64-bare toolchain requires clang++, ld.lld, and llvm-objcopy.")
endif()

set(CMAKE_C_COMPILER "${KEEL_CLANG}")
set(CMAKE_CXX_COMPILER "${KEEL_CLANGXX}")
set(CMAKE_ASM_COMPILER "${KEEL_CLANG}")
if(KEEL_AR)
    set(CMAKE_AR "${KEEL_AR}")
endif()
set(CMAKE_LINKER "${KEEL_LLD}")
set(CMAKE_OBJCOPY "${KEEL_OBJCOPY}")

set(CMAKE_C_COMPILER_TARGET aarch64-none-elf)
set(CMAKE_CXX_COMPILER_TARGET aarch64-none-elf)
set(CMAKE_ASM_COMPILER_TARGET aarch64-none-elf)

# MMU is enabled in boot.S with Normal Write-Back Inner-Shareable RAM, so unaligned/NEON accesses work natively.
set(_KEEL_AARCH64_COMMON_FLAGS
    "-ffreestanding -fno-stack-protector -fno-math-errno -mcpu=cortex-a72"
)
set(CMAKE_C_FLAGS_INIT "${_KEEL_AARCH64_COMMON_FLAGS} -nostdlib")
set(CMAKE_CXX_FLAGS_INIT "${_KEEL_AARCH64_COMMON_FLAGS} -fno-exceptions -fno-rtti -nostdlib -nostdinc++")
set(CMAKE_C_FLAGS_DEBUG_INIT "-O0 -g")
set(CMAKE_CXX_FLAGS_DEBUG_INIT "-O0 -g")
set(CMAKE_C_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_C_FLAGS_RELWITHDEBINFO_INIT "-O2 -g -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO_INIT "-O2 -g -DNDEBUG")
set(CMAKE_C_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_CXX_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_ASM_FLAGS_INIT "-ffreestanding -mcpu=cortex-a72 -nostdlib")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-nostdlib -fuse-ld=lld -Wl,--build-id=none")

if(DEFINED CACHE{CMAKE_C_FLAGS_RELEASE} AND "${CMAKE_C_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the C compiler during RELEASE builds." FORCE)
endif()
if(DEFINED CACHE{CMAKE_CXX_FLAGS_RELEASE} AND "${CMAKE_CXX_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the CXX compiler during RELEASE builds." FORCE)
endif()

set(KEEL_BARE_ARCH "aarch64" CACHE INTERNAL "Target bare-metal architecture")
set(KEEL_BARE_FREESTANDING ON CACHE BOOL "Build keel_bare in freestanding mode" FORCE)
