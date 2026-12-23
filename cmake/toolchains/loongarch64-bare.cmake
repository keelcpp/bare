# Toolchain for LoongArch64 freestanding bare-metal targets (QEMU virt + direct ELF64 + eiointc/pch-msi)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR loongarch64)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(_KEEL_LLVM_HINTS
    "C:/Program Files/LLVM/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin"
    "C:/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/Llvm/x64/bin"
)

find_program(KEEL_LLD NAMES ld.lld ld.lld.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_AR NAMES llvm-ar llvm-ar.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_RANLIB NAMES llvm-ranlib llvm-ranlib.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_OBJCOPY NAMES llvm-objcopy llvm-objcopy.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
if(NOT KEEL_LLD)
    find_program(KEEL_LLD NAMES ld.lld ld.lld.exe)
endif()
if(NOT KEEL_AR)
    find_program(KEEL_AR NAMES llvm-ar llvm-ar.exe)
endif()
if(NOT KEEL_RANLIB)
    find_program(KEEL_RANLIB NAMES llvm-ranlib llvm-ranlib.exe)
endif()
if(NOT KEEL_OBJCOPY)
    find_program(KEEL_OBJCOPY NAMES llvm-objcopy llvm-objcopy.exe)
endif()

# Prefer native clang++ if it supports loongarch64; otherwise use Zig's bundled Clang 18 (all LLVM targets enabled).
find_program(KEEL_CLANGXX NAMES clang++ clang++.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
find_program(KEEL_CLANG NAMES clang clang.exe HINTS ${_KEEL_LLVM_HINTS} NO_DEFAULT_PATH)
set(_KEEL_NATIVE_LA64 OFF)
if(KEEL_CLANGXX)
    set(_LA64_PROBE_SRC "")
    execute_process(
        COMMAND "${KEEL_CLANGXX}" --target=loongarch64-unknown-none-elf -x c - -c -o NUL
        INPUT_VARIABLE _LA64_PROBE_SRC
        RESULT_VARIABLE _LA64_PROBE_RC
        OUTPUT_QUIET ERROR_QUIET
        TIMEOUT 5
    )
    if(_LA64_PROBE_RC EQUAL 0)
        set(_KEEL_NATIVE_LA64 ON)
    endif()
endif()

if(_KEEL_NATIVE_LA64)
    set(CMAKE_C_COMPILER "${KEEL_CLANG}")
    set(CMAKE_CXX_COMPILER "${KEEL_CLANGXX}")
    set(CMAKE_ASM_COMPILER "${KEEL_CLANG}")
    set(KEEL_CXX_SUBCMD "" CACHE INTERNAL "Optional compiler subcommand for custom commands")
    set(KEEL_LOONGARCH64_TARGET "loongarch64-unknown-none-elf" CACHE INTERNAL "LoongArch64 target triple")
    set(_KEEL_LOONGARCH64_COMMON_FLAGS "--target=${KEEL_LOONGARCH64_TARGET} -g0 -ffreestanding -fno-stack-protector -fno-math-errno")
else()
    find_program(KEEL_ZIG NAMES zig zig.exe HINTS "C:/Users/User/.numkit/toolchain/zig")
    if(NOT KEEL_ZIG OR NOT KEEL_LLD OR NOT KEEL_OBJCOPY)
        message(FATAL_ERROR "loongarch64-bare toolchain requires clang++ with LoongArch64 or zig.exe + ld.lld + llvm-objcopy.")
    endif()
    set(CMAKE_C_COMPILER "${KEEL_ZIG}")
    set(CMAKE_C_COMPILER_ARG1 "cc")
    set(CMAKE_CXX_COMPILER "${KEEL_ZIG}")
    set(CMAKE_CXX_COMPILER_ARG1 "c++")
    set(CMAKE_ASM_COMPILER "${KEEL_ZIG}")
    set(CMAKE_ASM_COMPILER_ARG1 "cc")
    set(KEEL_CXX_SUBCMD "c++" CACHE INTERNAL "Optional compiler subcommand for custom commands")
    set(KEEL_LOONGARCH64_TARGET "loongarch64-freestanding-none" CACHE INTERNAL "LoongArch64 target triple")
    set(_KEEL_LOONGARCH64_COMMON_FLAGS "-target ${KEEL_LOONGARCH64_TARGET} -g0 -ffreestanding -fno-stack-protector -fno-math-errno -fno-sanitize=undefined")
endif()

if(KEEL_AR)
    set(CMAKE_AR "${KEEL_AR}")
endif()
if(KEEL_RANLIB)
    set(CMAKE_RANLIB "${KEEL_RANLIB}")
endif()
set(CMAKE_LINKER "${KEEL_LLD}")
set(CMAKE_OBJCOPY "${KEEL_OBJCOPY}")

set(CMAKE_C_FLAGS_INIT "${_KEEL_LOONGARCH64_COMMON_FLAGS} -nostdlib")
set(CMAKE_CXX_FLAGS_INIT "${_KEEL_LOONGARCH64_COMMON_FLAGS} -fno-exceptions -fno-rtti -nostdlib -nostdinc++")
set(CMAKE_C_FLAGS_DEBUG_INIT "-O0 -g0")
set(CMAKE_CXX_FLAGS_DEBUG_INIT "-O0 -g0")
set(CMAKE_C_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE_INIT "-O3 -DNDEBUG")
set(CMAKE_C_FLAGS_RELWITHDEBINFO_INIT "-O2 -g0 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO_INIT "-O2 -g0 -DNDEBUG")
set(CMAKE_C_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_CXX_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_ASM_FLAGS_INIT "${_KEEL_LOONGARCH64_COMMON_FLAGS} -nostdlib")
set(CMAKE_EXE_LINKER_FLAGS_INIT "--build-id=none")

if(DEFINED CACHE{CMAKE_C_FLAGS_RELEASE} AND "${CMAKE_C_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the C compiler during RELEASE builds." FORCE)
endif()
if(DEFINED CACHE{CMAKE_CXX_FLAGS_RELEASE} AND "${CMAKE_CXX_FLAGS_RELEASE}" STREQUAL "")
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING "Flags used by the CXX compiler during RELEASE builds." FORCE)
endif()

# Invoke ld.lld directly because `zig c++` rejects `-Wl,-Map=...` linker flags.
set(CMAKE_C_LINK_EXECUTABLE "\"${KEEL_LLD}\" <CMAKE_C_LINK_FLAGS> <LINK_FLAGS> <OBJECTS> -o <TARGET> <LINK_LIBRARIES>")
set(CMAKE_CXX_LINK_EXECUTABLE "\"${KEEL_LLD}\" <CMAKE_CXX_LINK_FLAGS> <LINK_FLAGS> <OBJECTS> -o <TARGET> <LINK_LIBRARIES>")

set(KEEL_BARE_ARCH "loongarch64" CACHE INTERNAL "Target bare-metal architecture")
set(KEEL_BARE_FREESTANDING ON CACHE BOOL "Build keel_bare in freestanding mode" FORCE)
