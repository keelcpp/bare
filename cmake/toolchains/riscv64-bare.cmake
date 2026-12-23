# Toolchain for RISC-V 64-bit freestanding bare-metal targets (QEMU virt + OpenSBI + AIA/PLIC)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR riscv64)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# Official LLVM 23+ is required for the riscv64 backend (VS-bundled Clang omits riscv64).
set(_KEEL_LLVM_HINTS
    "C:/Program Files/LLVM/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/Llvm/x64/bin"
)

find_program(KEEL_CLANGXX NAMES clang++ clang++.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_CLANG NAMES clang clang.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_LLD NAMES ld.lld ld.lld.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_AR NAMES llvm-ar llvm-ar.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_OBJCOPY NAMES llvm-objcopy llvm-objcopy.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)

if(NOT KEEL_CLANGXX)
    find_program(KEEL_CLANGXX NAMES clang++ clang++.exe)
endif()
if(NOT KEEL_CLANG)
    find_program(KEEL_CLANG NAMES clang clang.exe)
endif()
if(NOT KEEL_LLD)
    find_program(KEEL_LLD NAMES ld.lld ld.lld.exe)
endif()
if(NOT KEEL_AR)
    find_program(KEEL_AR NAMES llvm-ar llvm-ar.exe)
endif()
if(NOT KEEL_OBJCOPY)
    find_program(KEEL_OBJCOPY NAMES llvm-objcopy llvm-objcopy.exe)
endif()

if(NOT KEEL_CLANGXX OR NOT KEEL_LLD OR NOT KEEL_OBJCOPY)
    message(FATAL_ERROR "riscv64-bare toolchain requires clang++, ld.lld, and llvm-objcopy (e.g. C:/Program Files/LLVM/bin).")
endif()

set(CMAKE_C_COMPILER "${KEEL_CLANG}")
set(CMAKE_CXX_COMPILER "${KEEL_CLANGXX}")
set(CMAKE_ASM_COMPILER "${KEEL_CLANG}")
if(KEEL_AR)
    set(CMAKE_AR "${KEEL_AR}")
endif()
set(CMAKE_LINKER "${KEEL_LLD}")
set(CMAKE_OBJCOPY "${KEEL_OBJCOPY}")

set(KEEL_RISCV64_TARGET "riscv64-unknown-none-elf")
set(CMAKE_C_COMPILER_TARGET ${KEEL_RISCV64_TARGET})
set(CMAKE_CXX_COMPILER_TARGET ${KEEL_RISCV64_TARGET})
set(CMAKE_ASM_COMPILER_TARGET ${KEEL_RISCV64_TARGET})

# `-mcmodel=medany -mno-relax` avoids GP-relative linker relaxation across Higher-Half VA space.
# `-ffixed-x3` reserves `gp` (x3) for S-mode per-CPU `CpuLocal*` pointer (never clobbered by C++ codegen).
set(_KEEL_RISCV64_COMMON_FLAGS
    "-march=rv64imafdc_zicsr_zifencei_zba_zbb_zbc_zbs -mabi=lp64d -mcmodel=medany -mno-relax -ffixed-x3 -ffreestanding -fno-stack-protector -fno-math-errno"
)
set(CMAKE_C_FLAGS_INIT "${_KEEL_RISCV64_COMMON_FLAGS} -nostdlib")
set(CMAKE_CXX_FLAGS_INIT "${_KEEL_RISCV64_COMMON_FLAGS} -fno-exceptions -fno-rtti -nostdlib -nostdinc++")
set(CMAKE_C_FLAGS_DEBUG_INIT "-O0 -g")
set(CMAKE_CXX_FLAGS_DEBUG_INIT "-O0 -g")
set(CMAKE_C_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_C_FLAGS_RELWITHDEBINFO_INIT "-O2 -g -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO_INIT "-O2 -g -DNDEBUG")
set(CMAKE_C_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_CXX_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_ASM_FLAGS_INIT "-march=rv64imafdc_zicsr_zifencei_zba_zbb_zbc_zbs -mabi=lp64d -mcmodel=medany -mno-relax -ffixed-x3 -ffreestanding -nostdlib")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-nostdlib -fuse-ld=lld -Wl,--build-id=none -Wl,--no-relax")

if(DEFINED CACHE{CMAKE_C_FLAGS_RELEASE} AND "${CMAKE_C_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the C compiler during RELEASE builds." FORCE)
endif()
if(DEFINED CACHE{CMAKE_CXX_FLAGS_RELEASE} AND "${CMAKE_CXX_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the CXX compiler during RELEASE builds." FORCE)
endif()

set(KEEL_BARE_ARCH "riscv64" CACHE INTERNAL "Target bare-metal architecture")
set(KEEL_BARE_FREESTANDING ON CACHE BOOL "Build keel_bare in freestanding mode" FORCE)
