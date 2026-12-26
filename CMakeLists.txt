cmake_minimum_required(VERSION 3.21)
project(keel_bare VERSION 0.1.0 LANGUAGES CXX)

option(KEEL_BARE_FREESTANDING "Build keel_bare without host OS/CRT/STL" OFF)
option(KEEL_BARE_NO_EXCEPTIONS_RTTI "Compile keel_bare without C++ exceptions and RTTI" OFF)
option(KEEL_BARE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in keel_bare" ${PROJECT_IS_TOP_LEVEL})
option(KEEL_BARE_BUILD_TESTS "Build keel_bare unit/QEMU tests" ${PROJECT_IS_TOP_LEVEL})

if(CMAKE_SYSTEM_NAME STREQUAL "Generic")
    set(KEEL_BARE_FREESTANDING ON)
endif()

if(KEEL_BARE_FREESTANDING AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT CMAKE_DEPFILE_FLAGS_CXX)
    set(CMAKE_DEPFILE_FLAGS_CXX "-MD -MT <OBJECT> -MF <DEP_FILE>")
    set(CMAKE_CXX_DEPENDS_USE_COMPILER TRUE)
endif()

set(KEEL_BARE_PORTABLE_SOURCES
    src/arch/x86_64/mtrr.cpp
    src/kernel/acpi.cpp
    src/kernel/cpu.cpp
    src/kernel/dma.cpp
    src/kernel/fdt.cpp
    src/kernel/ipc_kernel.cpp
    src/kernel/irq.cpp
    src/kernel/laptop_power.cpp
    src/kernel/mmu_common.cpp
    src/kernel/page_alloc.cpp
    src/kernel/process.cpp
    src/kernel/sched.cpp
    src/kernel/smp.cpp
    src/kernel/system_session.cpp
    src/kernel/tls.cpp
    src/boards/board_registry.cpp
    src/boards/board_x86_64_uefi_pc.cpp
    src/boards/board_qemu_virt_aarch64.cpp
    src/boards/board_qemu_virt_riscv64.cpp
    src/boards/board_qemu_virt_loongarch64.cpp
    src/elf/elf_format.cpp
    src/elf/kmod_loader.cpp
    src/drivers/e1000.cpp
    src/drivers/input/dw_i2c.cpp
    src/drivers/input/i2c_hid.cpp
    src/drivers/input/ps2_kbd_x86.cpp
    src/drivers/net/nic_intel_e1000e.cpp
    src/drivers/net/nic_intel_igc.cpp
    src/drivers/net/nic_realtek_r8169.cpp
    src/drivers/net/nic_registry.cpp
    src/drivers/nvme.cpp
    src/drivers/pcie.cpp
    src/drivers/ram_block_device.cpp
    src/drivers/storage/ahci.cpp
    src/drivers/storage/sdhci_pci.cpp
    src/drivers/storage/vmd_pci.cpp
    src/drivers/loopback_net_device.cpp
    src/drivers/virtio_blk.cpp
    src/drivers/virtio_net.cpp
    src/audio/hda_codec_registry.cpp
    src/audio/hda_controller.cpp
    src/audio/usb_audio_adapter.cpp
    src/audio/codecs/hda_codec_generic.cpp
    src/audio/codecs/hda_codec_realtek_alc.cpp
    src/audio/codecs/hda_codec_hdmi.cpp
    src/net_stack/net_core.cpp
    src/net_stack/tcp.cpp
    src/net_stack/udp_dhcp_dns.cpp
    src/fs/block_cache.cpp
    src/fs/exfat.cpp
    src/fs/fat32.cpp
    src/fs/partition.cpp
    src/fs/vfs.cpp
    src/video/ramfb.cpp
    src/video/edid.cpp
    src/video/gpu_hal.cpp
    src/video/gpu_ir.cpp
    src/video/intel/intel_gtt.cpp
    src/video/intel/intel_display.cpp
    src/video/intel/intel_eu_codegen.cpp
    src/video/intel/intel_ring_3d.cpp
    src/video/intel/intel_gles3.cpp
    src/video/amd/amd_ip_discovery.cpp
    src/video/amd/amd_display.cpp
    src/video/rpi/vc_mailbox.cpp
    src/video/rpi/bcm_hvs_display.cpp
    src/video/rpi/v3d_mmu_cle.cpp
    src/video/rpi/v3d_qpu_codegen.cpp
    src/video/rpi/v3d_gles3.cpp
    src/video/rockchip/rk_vop2_display.cpp
    src/video/mali/mali_mmu.cpp
    src/video/mali/mali_jm_csf.cpp
    src/video/mali/mali_codegen.cpp
    src/video/mali/mali_gles3.cpp
    src/video/virtio_gpu.cpp
    src/video/virgl_glsl_tgsi.cpp
    src/video/virgl_gles3.cpp
    src/video/builtin_mono_ttf.cpp
    src/video/fb_console.cpp
    src/usb/xhci.cpp
    src/usb/xhci_controller_registry.cpp
    src/usb/controllers/xhci_intel_pch.cpp
    src/usb/controllers/xhci_amd_fch.cpp
    src/usb/controllers/xhci_qemu.cpp
    src/usb/usb_core.cpp
    src/usb/usb_hub.cpp
    src/usb/usb_hid.cpp
    src/usb/usb_msc.cpp
    src/usb/usb_net.cpp
    src/usb/net/usb_net_cdc_ncm.cpp
    src/usb/net/usb_net_rtl8153.cpp
    src/usb/usb_audio_card_registry.cpp
    src/usb/cards/card_motu_m_series.cpp
    src/usb/usb_audio_desc.cpp
    src/usb/usb_audio_pcm.cpp
    src/usb/usb_audio.cpp
)

if(NOT KEEL_BARE_FREESTANDING)
    # =========================================================================
    # Host mode (Windows / Linux / macOS) — links keel::keel & runs unit tests
    # =========================================================================
    if(NOT TARGET keel::keel)
        if(KEEL_BARE_NO_EXCEPTIONS_RTTI)
            set(KEEL_NO_EXCEPTIONS_RTTI ON CACHE BOOL "" FORCE)
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/keel/CMakeLists.txt")
            add_subdirectory(third_party/keel EXCLUDE_FROM_ALL)
        elseif(DEFINED KEEL_ROOT_DIR AND EXISTS "${KEEL_ROOT_DIR}/CMakeLists.txt")
            add_subdirectory("${KEEL_ROOT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/keel" EXCLUDE_FROM_ALL)
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../keel/CMakeLists.txt")
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../keel" "${CMAKE_CURRENT_BINARY_DIR}/keel" EXCLUDE_FROM_ALL)
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../guikit/third_party/keel/CMakeLists.txt")
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../guikit/third_party/keel" "${CMAKE_CURRENT_BINARY_DIR}/keel" EXCLUDE_FROM_ALL)
        else()
            find_package(keel REQUIRED CONFIG)
        endif()
    endif()

    add_library(keel_bare STATIC ${KEEL_BARE_PORTABLE_SOURCES} src/drivers/host_random.cpp)
    add_library(keel::bare ALIAS keel_bare)
    target_compile_features(keel_bare PUBLIC cxx_std_20)
    set_target_properties(keel_bare PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(keel_bare PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )
    target_link_libraries(keel_bare PUBLIC keel::keel)

    if(MSVC)
        if(KEEL_BARE_NO_EXCEPTIONS_RTTI)
            string(REGEX REPLACE "/EH[a-z]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
            string(REGEX REPLACE "/GR" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
            target_compile_options(keel_bare PUBLIC /EHs-c- /GR-)
            target_compile_definitions(keel_bare PUBLIC _HAS_EXCEPTIONS=0)
        endif()
    else()
        if(KEEL_BARE_NO_EXCEPTIONS_RTTI)
            target_compile_options(keel_bare PUBLIC -fno-exceptions -fno-rtti)
        endif()
    endif()

    if(KEEL_BARE_BUILD_TESTS)
        enable_testing()
    endif()

    if(COMMAND keel_enforce_guidelines)
        keel_enforce_guidelines(keel_bare
            SCOPE ALL
            BAN_STL ON
            BAN_RAW_INTS ALL
            BAN_RAW_FLOATS ALL
            BAN_ARITHMETIC_STATIC_CAST ALL
            BAN_VOID_CAST ALL
            ALLOW_STDEXCEPT OFF
            HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include"
            SCAN_DIRS
                "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/boards"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/drivers"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/drivers/input"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/drivers/net"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/drivers/storage"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/audio"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/audio/codecs"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/elf"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/fs"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/net_stack"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/user"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video/intel"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video/amd"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video/rpi"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video/rockchip"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/video/mali"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/usb"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/usb/controllers"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/usb/cards"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/usb/net"
                "${CMAKE_CURRENT_SOURCE_DIR}/apps/live"
            STANDALONE_HEADERS ${KEEL_BARE_BUILD_TESTS}
            TEST_NAME test_guidelines_headers
            WARNINGS ON
            WARNINGS_AS_ERRORS ${KEEL_BARE_WARNINGS_AS_ERRORS}
        )
    endif()

    include(CMakePackageConfigHelpers)
    install(TARGETS keel_bare EXPORT keel_bareTargets
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
    )
    install(DIRECTORY include/keel DESTINATION include)
    install(EXPORT keel_bareTargets
        FILE keel_bareTargets.cmake
        NAMESPACE keel::
        DESTINATION lib/cmake/keel_bare
    )
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/keel_bareConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/keel_bareConfig.cmake"
        INSTALL_DESTINATION lib/cmake/keel_bare
    )
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/keel_bareConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion
    )
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/keel_bareConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/keel_bareConfigVersion.cmake"
        DESTINATION lib/cmake/keel_bare
    )

    if(KEEL_BARE_BUILD_TESTS)
        add_executable(test_bare_host tests/host/test_bare_host.cpp)
        target_link_libraries(test_bare_host PRIVATE keel::bare)
        target_include_directories(test_bare_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/font/CMakeLists.txt")
            set(KEEL_FONT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory(third_party/font "${CMAKE_CURRENT_BINARY_DIR}/font" EXCLUDE_FROM_ALL)
            target_link_libraries(test_bare_host PRIVATE keel::font)
            target_compile_definitions(test_bare_host PRIVATE KEEL_BARE_HAS_KEEL_FONT=1)
        elseif(DEFINED KEEL_FONT_ROOT_DIR AND EXISTS "${KEEL_FONT_ROOT_DIR}/CMakeLists.txt")
            set(KEEL_FONT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${KEEL_FONT_ROOT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/font" EXCLUDE_FROM_ALL)
            target_link_libraries(test_bare_host PRIVATE keel::font)
            target_compile_definitions(test_bare_host PRIVATE KEEL_BARE_HAS_KEEL_FONT=1)
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../font/CMakeLists.txt")
            set(KEEL_FONT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../font" "${CMAKE_CURRENT_BINARY_DIR}/font" EXCLUDE_FROM_ALL)
            target_link_libraries(test_bare_host PRIVATE keel::font)
            target_compile_definitions(test_bare_host PRIVATE KEEL_BARE_HAS_KEEL_FONT=1)
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../text/third_party/font/CMakeLists.txt")
            set(KEEL_FONT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../text/third_party/font" "${CMAKE_CURRENT_BINARY_DIR}/font" EXCLUDE_FROM_ALL)
            target_link_libraries(test_bare_host PRIVATE keel::font)
            target_compile_definitions(test_bare_host PRIVATE KEEL_BARE_HAS_KEEL_FONT=1)
        endif()
        if(COMMAND keel_enforce_guidelines)
            keel_enforce_guidelines(test_bare_host
                SCOPE ALL
                BAN_STL ON
                BAN_RAW_INTS ALL
                BAN_RAW_FLOATS ALL
                BAN_ARITHMETIC_STATIC_CAST ALL
                BAN_VOID_CAST ALL
                ALLOW_STDEXCEPT OFF
                SCAN_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                WARNINGS ON
                WARNINGS_AS_ERRORS ${KEEL_BARE_WARNINGS_AS_ERRORS}
            )
        endif()
        add_test(NAME test_bare_host COMMAND test_bare_host)

        get_target_property(KEEL_CORE_INC_DIRS keel::keel INTERFACE_INCLUDE_DIRECTORIES)
        set(KEEL_CORE_INC_CLEAN "")
        foreach(IDIR IN LISTS KEEL_CORE_INC_DIRS)
            string(REGEX REPLACE "\\$<BUILD_INTERFACE:([^>]+)>" "\\1" IDIR_STRIPPED "${IDIR}")
            if(NOT IDIR_STRIPPED MATCHES "\\$<INSTALL_INTERFACE:" AND EXISTS "${IDIR_STRIPPED}")
                list(APPEND KEEL_CORE_INC_CLEAN "${IDIR_STRIPPED}")
            endif()
        endforeach()
        string(REPLACE ";" "|" KEEL_DEP_INC_JOINED "${KEEL_CORE_INC_CLEAN}")
        string(REPLACE ";" "|" KEEL_STD_INC_JOINED "${CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES}")

        add_test(
            NAME test_header_purity
            COMMAND ${CMAKE_COMMAND}
                "-DKEEL_INCLUDE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include"
                "-DKEEL_DEP_INC_DIRS=${KEEL_DEP_INC_JOINED}"
                "-DCOMPILER_PATH=${CMAKE_CXX_COMPILER}"
                "-DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
                "-DSTD_INC_DIRS=${KEEL_STD_INC_JOINED}"
                "-DCMAKE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckHeaderPurity.cmake"
        )
    endif()

else()
    # =========================================================================
    # Freestanding Bare-Metal mode (AArch64 ELF / x86_64 UEFI PE/COFF)
    # =========================================================================
    set(KEEL_BARE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "Root directory of keelcpp/bare")
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/KeelBareImage.cmake")

    if(DEFINED KEEL_ROOT_DIR AND EXISTS "${KEEL_ROOT_DIR}/include/keel/core.h")
        set(_KEEL_RESOLVED_ROOT "${KEEL_ROOT_DIR}")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/keel/include/keel/core.h")
        set(_KEEL_RESOLVED_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/keel")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../keel/include/keel/core.h")
        set(_KEEL_RESOLVED_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../keel")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../guikit/third_party/keel/include/keel/core.h")
        set(_KEEL_RESOLVED_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../guikit/third_party/keel")
    else()
        message(FATAL_ERROR "Could not locate keel sources (expected KEEL_ROOT_DIR, ../keel, or third_party/keel).")
    endif()
    set(KEEL_ROOT_DIR "${_KEEL_RESOLVED_ROOT}" CACHE PATH "Resolved keel source directory" FORCE)

    if(NOT COMMAND keel_enforce_guidelines AND EXISTS "${KEEL_ROOT_DIR}/cmake/KeelGuidelines.cmake")
        include("${KEEL_ROOT_DIR}/cmake/KeelGuidelines.cmake")
    endif()

    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" ${KEEL_CXX_SUBCMD} -print-resource-dir
        OUTPUT_VARIABLE _CLANG_RESOURCE_DIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _RES_RC
    )
    get_filename_component(_CXX_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    if(_RES_RC EQUAL 0 AND EXISTS "${_CLANG_RESOURCE_DIR}/include")
        set(_CLANG_BUILTIN_INC "${_CLANG_RESOURCE_DIR}/include")
    elseif(EXISTS "${_CXX_COMPILER_DIR}/lib/include/stddef.h")
        set(_CLANG_BUILTIN_INC "${_CXX_COMPILER_DIR}/lib/include")
    else()
        message(FATAL_ERROR "Failed to query Clang resource include directory.")
    endif()

    set(_FREESTANDING_SYS_INCS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/freestanding_cxx"
        "${_CLANG_BUILTIN_INC}"
    )

    set(_KEEL_CORE_SOURCES
        "${KEEL_ROOT_DIR}/src/atomic.cpp"
        "${KEEL_ROOT_DIR}/src/calendar.cpp"
        "${KEEL_ROOT_DIR}/src/complex.cpp"
        "${KEEL_ROOT_DIR}/src/core.cpp"
        "${KEEL_ROOT_DIR}/src/format.cpp"
        "${KEEL_ROOT_DIR}/src/math.cpp"
        "${KEEL_ROOT_DIR}/src/number.cpp"
        "${KEEL_ROOT_DIR}/src/tensor_layout.cpp"
        "${KEEL_ROOT_DIR}/src/utf8.cpp"
    )

    add_library(keel_bare_runtime STATIC
        ${_KEEL_CORE_SOURCES}
        src/pal/cxx_abi.cpp
        src/pal/freestanding_math.cpp
        src/pal/keel_dynlib_pal.cpp
        src/pal/keel_freestanding.cpp
        src/pal/keel_fs_io_pal.cpp
        src/pal/keel_process_pal.cpp
        src/pal/keel_sync_thread_pal.cpp
    )
    set_source_files_properties(
        src/pal/cxx_abi.cpp
        src/pal/freestanding_math.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-builtin;-Wall;-Wextra;-Wpedantic"
    )
    if(KEEL_BARE_WARNINGS_AS_ERRORS)
        set_source_files_properties(
            src/pal/freestanding_math.cpp
            PROPERTIES COMPILE_OPTIONS "-fno-builtin;-Wall;-Wextra;-Wpedantic;-Werror"
        )
    endif()
    target_compile_features(keel_bare_runtime PUBLIC cxx_std_20)
    target_include_directories(keel_bare_runtime PUBLIC
        "$<BUILD_INTERFACE:${KEEL_ROOT_DIR}/include>"
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        $<INSTALL_INTERFACE:include>
    )
    foreach(_SYS_INC IN LISTS _FREESTANDING_SYS_INCS)
        target_include_directories(keel_bare_runtime SYSTEM PUBLIC "$<BUILD_INTERFACE:${_SYS_INC}>")
    endforeach()
    target_compile_definitions(keel_bare_runtime PUBLIC KEEL_FREESTANDING=1)
    target_compile_options(keel_bare_runtime PRIVATE -Wall -Wextra)
    if(NOT TARGET keel::keel)
        add_library(keel::keel ALIAS keel_bare_runtime)
    endif()

    add_library(keel_bare STATIC ${KEEL_BARE_PORTABLE_SOURCES} src/drivers/host_random.cpp)
    add_library(keel::bare ALIAS keel_bare)
    target_compile_features(keel_bare PUBLIC cxx_std_20)
    target_include_directories(keel_bare PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<BUILD_INTERFACE:${KEEL_ROOT_DIR}/include>"
        $<INSTALL_INTERFACE:include>
    )
    target_link_libraries(keel_bare PUBLIC keel_bare_runtime)
    target_compile_options(keel_bare PRIVATE -Wall -Wextra -Wpedantic)
    if(KEEL_BARE_WARNINGS_AS_ERRORS)
        target_compile_options(keel_bare PRIVATE -Werror)
    endif()

    # Optional freestanding Google Highway runtime dispatch target (`hwy`) for SIMD kernels.
    set(_KEEL_HWY_SRC_DIR "")
    if(DEFINED FETCHCONTENT_SOURCE_DIR_HIGHWAY AND EXISTS "${FETCHCONTENT_SOURCE_DIR_HIGHWAY}/hwy/highway.h")
        set(_KEEL_HWY_SRC_DIR "${FETCHCONTENT_SOURCE_DIR_HIGHWAY}")
    else()
        foreach(_HWY_CAND
            "${CMAKE_CURRENT_SOURCE_DIR}/../../../build/_deps/highway-src"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../../../keelcpp/fft/build/_deps/highway-src"
            "${CMAKE_CURRENT_SOURCE_DIR}/../fft/build/_deps/highway-src"
            "${CMAKE_CURRENT_SOURCE_DIR}/../image/build/_deps/highway-src"
            "${CMAKE_CURRENT_SOURCE_DIR}/../vmath/build/_deps/highway-src"
        )
            if(EXISTS "${_HWY_CAND}/hwy/highway.h")
                get_filename_component(_KEEL_HWY_SRC_DIR "${_HWY_CAND}" ABSOLUTE)
                break()
            endif()
        endforeach()
    endif()
    if(_KEEL_HWY_SRC_DIR AND NOT TARGET hwy)
        add_library(keel_bare_hwy STATIC src/pal/hwy_freestanding.cpp)
        add_library(hwy ALIAS keel_bare_hwy)
        target_compile_features(keel_bare_hwy PUBLIC cxx_std_20)
        target_include_directories(keel_bare_hwy SYSTEM PUBLIC
            "$<BUILD_INTERFACE:${_KEEL_HWY_SRC_DIR}>"
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/freestanding_hwy_inc>"
        )
        foreach(_SYS_INC IN LISTS _FREESTANDING_SYS_INCS)
            target_include_directories(keel_bare_hwy SYSTEM PUBLIC "$<BUILD_INTERFACE:${_SYS_INC}>")
        endforeach()
        target_include_directories(keel_bare_hwy PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${KEEL_ROOT_DIR}/include"
        )
        target_compile_definitions(keel_bare_hwy PUBLIC HWY_NO_LIBCXX=1 HWY_STATIC_DEFINE=1 PRIVATE KEEL_FREESTANDING=1)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(keel_bare_hwy PUBLIC -Wno-gnu-zero-variadic-macro-arguments)
        endif()
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
            # Match x86_64 kernel XSAVE/XRSTOR state area (XCR0 = 0x7: X87 | SSE | AVX/YMM).
            target_compile_definitions(keel_bare_hwy PUBLIC
                "HWY_DISABLED_TARGETS=(HWY_AVX3|HWY_AVX3_DL|HWY_AVX3_ZEN4|HWY_AVX3_SPR)"
            )
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
            target_compile_definitions(keel_bare_hwy PUBLIC HWY_HAVE_RUNTIME_DISPATCH=0 HWY_COMPILE_ONLY_STATIC=1)
        else()
            target_compile_definitions(keel_bare_hwy PUBLIC HWY_HAVE_RUNTIME_DISPATCH=0 HWY_COMPILE_ONLY_EMU128=1)
        endif()
    endif()

    set(KEEL_NET_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/net/include/keel/net.h")
        set(KEEL_NET_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/net")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../net/include/keel/net.h")
        set(KEEL_NET_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../net")
    endif()

    set(KEEL_FTP_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ftp/include/keel/ftp.h")
        set(KEEL_FTP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ftp")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../ftp/include/keel/ftp.h")
        set(KEEL_FTP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ftp")
    endif()

    set(KEEL_CRYPTO_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/crypto/include/keel/crypto.h")
        set(KEEL_CRYPTO_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/crypto")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../crypto/include/keel/crypto.h")
        set(KEEL_CRYPTO_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../crypto")
    endif()

    set(KEEL_BIGNUM_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bignum/include/keel/bignum.h")
        set(KEEL_BIGNUM_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bignum")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../bignum/include/keel/bignum.h")
        set(KEEL_BIGNUM_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../bignum")
    endif()

    set(KEEL_HTTP_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/http/include/keel/http.h")
        set(KEEL_HTTP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/http")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../http/include/keel/http.h")
        set(KEEL_HTTP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../http")
    endif()

    if(NOT KEEL_FONT_ROOT_DIR)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/font/include/keel/font.h")
            set(KEEL_FONT_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/font")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../font/include/keel/font.h")
            set(KEEL_FONT_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../font")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../text/third_party/font/include/keel/font.h")
            set(KEEL_FONT_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../text/third_party/font")
        endif()
    endif()

    set(KEEL_AUDIODEVICE_ROOT_DIR "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/audiodevice/include/keel/audiodevice.h")
        set(KEEL_AUDIODEVICE_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/audiodevice")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../audiodevice/include/keel/audiodevice.h")
        set(KEEL_AUDIODEVICE_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../audiodevice")
    endif()

    set(_KEEL_BARE_EXTRA_LIBS "")
    if(KEEL_FONT_ROOT_DIR AND NOT TARGET keel::font)
        add_library(keel_bare_font STATIC "${KEEL_FONT_ROOT_DIR}/src/font.cpp")
        add_library(keel::font ALIAS keel_bare_font)
        target_compile_features(keel_bare_font PUBLIC cxx_std_20)
        target_include_directories(keel_bare_font PUBLIC
            "$<BUILD_INTERFACE:${KEEL_FONT_ROOT_DIR}/include>"
            $<INSTALL_INTERFACE:include>
        )
        target_link_libraries(keel_bare_font PUBLIC keel_bare_runtime)
        target_compile_options(keel_bare_font PRIVATE -Wall -Wextra)
        target_compile_definitions(keel_bare_font PUBLIC KEEL_BARE_HAS_KEEL_FONT=1)
        list(APPEND _KEEL_BARE_EXTRA_LIBS keel_bare_font)
    endif()
    set(_KEEL_BARE_EXPORT_TARGETS keel_bare_runtime keel_bare)
    if(TARGET keel_bare_font)
        list(APPEND _KEEL_BARE_EXPORT_TARGETS keel_bare_font)
    endif()
    install(TARGETS ${_KEEL_BARE_EXPORT_TARGETS}
        EXPORT keel_bareTargets
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
    )
    install(EXPORT keel_bareTargets
        FILE keel_bareTargets.cmake
        NAMESPACE keel::
        DESTINATION lib/cmake/keel_bare
    )
    if(KEEL_NET_ROOT_DIR)
        set(_ECO_SOURCES
            src/pal/keel_net_pal.cpp
            "${KEEL_NET_ROOT_DIR}/src/uri.cpp"
            "${KEEL_NET_ROOT_DIR}/src/tls_common.cpp"
        )
        set(_ECO_INCS
            "${KEEL_NET_ROOT_DIR}/include"
            "${KEEL_NET_ROOT_DIR}/src"
        )
        set(_HAS_NATIVE_TLS OFF)
        if(KEEL_CRYPTO_ROOT_DIR AND KEEL_BIGNUM_ROOT_DIR)
            set(_HAS_NATIVE_TLS ON)
            list(APPEND _ECO_SOURCES
                "${KEEL_CRYPTO_ROOT_DIR}/src/aes.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/argon2.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/blake.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/box.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/chacha20.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/ct.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/curve25519.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/digest.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/hmac.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/kdf.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/p256.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/random.cpp"
                "${KEEL_CRYPTO_ROOT_DIR}/src/sha3.cpp"
                "${KEEL_BIGNUM_ROOT_DIR}/src/bigint.cpp"
                "${KEEL_BIGNUM_ROOT_DIR}/src/rational.cpp"
                "${KEEL_NET_ROOT_DIR}/src/x509.cpp"
                "${KEEL_NET_ROOT_DIR}/src/tls_native.cpp"
            )
            list(APPEND _ECO_INCS
                "${KEEL_CRYPTO_ROOT_DIR}/include"
                "${KEEL_BIGNUM_ROOT_DIR}/include"
            )
        endif()
        if(KEEL_FTP_ROOT_DIR)
            list(APPEND _ECO_SOURCES
                "${KEEL_FTP_ROOT_DIR}/src/protocol.cpp"
                "${KEEL_FTP_ROOT_DIR}/src/vfs.cpp"
                "${KEEL_FTP_ROOT_DIR}/src/client.cpp"
                "${KEEL_FTP_ROOT_DIR}/src/server.cpp"
                "${KEEL_FTP_ROOT_DIR}/src/server_session.cpp"
            )
            list(APPEND _ECO_INCS
                "${KEEL_FTP_ROOT_DIR}/include"
                "${KEEL_FTP_ROOT_DIR}/src"
            )
        endif()
        if(KEEL_HTTP_ROOT_DIR)
            list(APPEND _ECO_SOURCES
                "${KEEL_HTTP_ROOT_DIR}/src/http.cpp"
            )
            list(APPEND _ECO_INCS
                "${KEEL_HTTP_ROOT_DIR}/include"
            )
        endif()
        if(KEEL_FONT_ROOT_DIR AND NOT TARGET keel_bare_font)
            list(APPEND _ECO_SOURCES
                "${KEEL_FONT_ROOT_DIR}/src/font.cpp"
            )
            list(APPEND _ECO_INCS
                "${KEEL_FONT_ROOT_DIR}/include"
            )
        endif()
        if(KEEL_AUDIODEVICE_ROOT_DIR)
            list(APPEND _ECO_SOURCES
                src/pal/keel_audiodevice_pal.cpp
                "${KEEL_AUDIODEVICE_ROOT_DIR}/src/audiodevice.cpp"
                "${KEEL_AUDIODEVICE_ROOT_DIR}/src/backend_dummy.cpp"
            )
            list(APPEND _ECO_INCS
                "${KEEL_AUDIODEVICE_ROOT_DIR}/include"
                "${KEEL_AUDIODEVICE_ROOT_DIR}/src"
            )
        endif()
        add_library(keel_bare_ecosystem STATIC ${_ECO_SOURCES})
        target_compile_features(keel_bare_ecosystem PUBLIC cxx_std_20)
        target_include_directories(keel_bare_ecosystem PUBLIC ${_ECO_INCS})
        target_link_libraries(keel_bare_ecosystem PUBLIC keel_bare)
        target_compile_options(keel_bare_ecosystem PRIVATE -Wall -Wextra)
        target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_NET=1)
        if(_HAS_NATIVE_TLS)
            target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_CRYPTO=1)
        endif()
        if(KEEL_FTP_ROOT_DIR)
            target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_FTP=1)
        endif()
        if(KEEL_HTTP_ROOT_DIR)
            target_compile_definitions(keel_bare_ecosystem PRIVATE KEEL_HTTP_USE_KEEL_NET=1)
            target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_HTTP=1)
        endif()
        if(KEEL_FONT_ROOT_DIR AND NOT TARGET keel_bare_font)
            target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_FONT=1)
        endif()
        if(TARGET keel_bare_font)
            target_link_libraries(keel_bare_ecosystem PUBLIC keel_bare_font)
        endif()
        if(KEEL_AUDIODEVICE_ROOT_DIR)
            target_compile_definitions(keel_bare_ecosystem PRIVATE KEEL_AUDIODEVICE_HAS_USBAUDIO=1)
            target_compile_definitions(keel_bare_ecosystem PUBLIC KEEL_BARE_HAS_KEEL_AUDIODEVICE=1)
        endif()
        set(_KEEL_BARE_EXTRA_LIBS keel_bare_ecosystem ${_KEEL_BARE_EXTRA_LIBS})
    endif()

    if(KEEL_BARE_BUILD_TESTS)
        enable_testing()

        set(_KEEL_ELF_LLVM_HINTS
            "C:/Program Files/LLVM/bin"
            "C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/x64/bin"
            "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin"
            "C:/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/Llvm/x64/bin"
        )
        find_program(KEEL_ELF_LLD NAMES ld.lld ld.lld.exe HINTS ${_KEEL_ELF_LLVM_HINTS})
        if(NOT KEEL_ELF_LLD)
            message(FATAL_ERROR "M5 ELF64 payload build requires ld.lld.")
        endif()

        set(_M5_LLD_EXTRA_FLAGS "")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
            set(_M5_TARGET_FLAGS --target=aarch64-none-elf -mcpu=cortex-a72)
        elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
            set(_M5_TARGET_FLAGS --target=riscv64-unknown-none-elf -march=rv64imafdc_zicsr_zifencei_zba_zbb_zbc_zbs -mabi=lp64d -mcmodel=medany -mno-relax -ffixed-x3)
            set(_M5_LLD_EXTRA_FLAGS --no-relax)
        elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "loongarch64")
            set(_M5_TARGET_FLAGS -target ${KEEL_LOONGARCH64_TARGET} -g0)
        else()
            set(_M5_TARGET_FLAGS --target=x86_64-unknown-none-elf -mno-red-zone)
        endif()

        set(_M5_COMMON_CXX_FLAGS
            ${_M5_TARGET_FLAGS}
            -ffreestanding -fno-exceptions -fno-rtti -nostdlib -nostdinc++ -fno-stack-protector
            -O2 -std=c++20 -DKEEL_FREESTANDING=1
            "-I${CMAKE_CURRENT_SOURCE_DIR}/include"
            "-I${KEEL_ROOT_DIR}/include"
            "-isystem${CMAKE_CURRENT_SOURCE_DIR}/src/freestanding_cxx"
            "-isystem${_CLANG_BUILTIN_INC}"
        )

        set(_M5_KMOD_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/payloads/test_plugin.cpp")
        set(_M5_KMOD_OBJ "${CMAKE_CURRENT_BINARY_DIR}/test_plugin.o")
        set(_M5_KMOD_ELF "${CMAKE_CURRENT_BINARY_DIR}/test_plugin.elf")

        set(_M5_USER_RT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/user/user_rt.cpp")
        set(_M5_USER_RT_OBJ "${CMAKE_CURRENT_BINARY_DIR}/user_rt.o")
        set(_M5_KAPP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/payloads/user_worker.cpp")
        set(_M5_KAPP_OBJ "${CMAKE_CURRENT_BINARY_DIR}/user_worker.o")
        set(_M5_KAPP_BIN "${CMAKE_CURRENT_BINARY_DIR}/user_worker.kapp")

        set(_M5_PAYLOAD_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated_m5_payloads.h")

        add_custom_command(
            OUTPUT "${_M5_KMOD_OBJ}"
            COMMAND "${CMAKE_CXX_COMPILER}" ${KEEL_CXX_SUBCMD} ${_M5_COMMON_CXX_FLAGS} -fPIC -c "${_M5_KMOD_SRC}" -o "${_M5_KMOD_OBJ}"
            DEPENDS "${_M5_KMOD_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/bare/kmod.h"
            COMMENT "Compiling M5 ELF64 kernel module test_plugin.o"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_M5_KMOD_ELF}"
            COMMAND "${KEEL_ELF_LLD}" -shared -z max-page-size=4096 -z separate-code -z now -z noexecstack ${_M5_LLD_EXTRA_FLAGS}
                "${_M5_KMOD_OBJ}" -o "${_M5_KMOD_ELF}"
            DEPENDS "${_M5_KMOD_OBJ}"
            COMMENT "Linking M5 ELF64 kernel module test_plugin.elf"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_M5_USER_RT_OBJ}"
            COMMAND "${CMAKE_CXX_COMPILER}" ${KEEL_CXX_SUBCMD} ${_M5_COMMON_CXX_FLAGS} -fPIE -c "${_M5_USER_RT_SRC}" -o "${_M5_USER_RT_OBJ}"
            DEPENDS "${_M5_USER_RT_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/bare/user_sdk.h"
                    "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/bare/syscall_abi.h"
            COMMENT "Compiling M5 user runtime user_rt.o"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_M5_KAPP_OBJ}"
            COMMAND "${CMAKE_CXX_COMPILER}" ${KEEL_CXX_SUBCMD} ${_M5_COMMON_CXX_FLAGS} -fPIE -c "${_M5_KAPP_SRC}" -o "${_M5_KAPP_OBJ}"
            DEPENDS "${_M5_KAPP_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/bare/user_sdk.h"
            COMMENT "Compiling M5 user worker user_worker.o"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_M5_KAPP_BIN}"
            COMMAND "${KEEL_ELF_LLD}" -pie -e _start -z max-page-size=4096 -z separate-code -z now -z noexecstack ${_M5_LLD_EXTRA_FLAGS}
                "${_M5_USER_RT_OBJ}" "${_M5_KAPP_OBJ}" -o "${_M5_KAPP_BIN}"
            DEPENDS "${_M5_USER_RT_OBJ}" "${_M5_KAPP_OBJ}"
            COMMENT "Linking M5 user app user_worker.kapp"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_M5_PAYLOAD_HDR}"
            COMMAND "${CMAKE_COMMAND}"
                "-DKMOD_BIN=${_M5_KMOD_ELF}"
                "-DKMOD_SYM=kTestPluginElf"
                "-DKAPP_BIN=${_M5_KAPP_BIN}"
                "-DKAPP_SYM=kUserWorkerKapp"
                "-DOUT_HEADER=${_M5_PAYLOAD_HDR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BinToHeader.cmake"
            DEPENDS "${_M5_KMOD_ELF}" "${_M5_KAPP_BIN}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BinToHeader.cmake"
            COMMENT "Generating embedded M5 payload header"
            VERBATIM
        )

        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
            enable_language(ASM)
            set(_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/arch/aarch64/linker.ld")
            add_executable(bare_boot_test
                src/arch/aarch64/boot.S
                src/arch/aarch64/gic_timer_aarch64.cpp
                src/arch/aarch64/mmu_aarch64.cpp
                src/arch/aarch64/platform.cpp
                src/arch/aarch64/smp_aarch64.cpp
                tests/qemu/kernel_selftest.cpp
                "${_M5_PAYLOAD_HDR}"
            )
            set_target_properties(bare_boot_test PROPERTIES SUFFIX ".elf")
            target_include_directories(bare_boot_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                "${CMAKE_CURRENT_BINARY_DIR}"
            )
            target_link_libraries(bare_boot_test PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            target_link_options(bare_boot_test PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/bare_boot_test.map")
            set_property(TARGET bare_boot_test APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            set(_KERNEL_IMG "${CMAKE_CURRENT_BINARY_DIR}/kernel8.img")
            add_custom_command(
                OUTPUT "${_KERNEL_IMG}"
                COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:bare_boot_test>" "${_KERNEL_IMG}"
                DEPENDS bare_boot_test
                COMMENT "Generating AArch64 flat image kernel8.img"
                VERBATIM
            )
            add_custom_target(bare_kernel_image ALL DEPENDS "${_KERNEL_IMG}")

            # Standalone interactive live boot image (does not disturb bare_boot_test / ctest).
            add_executable(keel_bare_live
                src/arch/aarch64/boot.S
                src/arch/aarch64/gic_timer_aarch64.cpp
                src/arch/aarch64/mmu_aarch64.cpp
                src/arch/aarch64/platform.cpp
                src/arch/aarch64/smp_aarch64.cpp
                apps/live/live_main.cpp
            )
            set_target_properties(keel_bare_live PROPERTIES SUFFIX ".elf")
            target_link_libraries(keel_bare_live PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            if(NOT TARGET keel_bare_ecosystem)
                target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wno-unused-function -Wno-unused-const-variable>)
            endif()
            target_link_options(keel_bare_live PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/keel_bare_live.map")
            set_property(TARGET keel_bare_live APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            set(_LIVE_KERNEL_IMG "${CMAKE_CURRENT_BINARY_DIR}/keel_bare_live.img")
            add_custom_command(
                OUTPUT "${_LIVE_KERNEL_IMG}"
                COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:keel_bare_live>" "${_LIVE_KERNEL_IMG}"
                DEPENDS keel_bare_live
                COMMENT "Generating AArch64 live image keel_bare_live.img"
                VERBATIM
            )
            add_custom_target(bare_live_kernel_image ALL DEPENDS "${_LIVE_KERNEL_IMG}")

            find_program(QEMU_AARCH64_EXE NAMES qemu-system-aarch64 qemu-system-aarch64.exe HINTS "C:/Program Files/qemu")
            if(QEMU_AARCH64_EXE)
                set(_AARCH64_VIRTIO_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_virtio.img")
                set(_AARCH64_NVME_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_nvme.img")
                set(_AARCH64_USB_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_usb.img")
                set(_QEMU_ARGS "-M|virt|-cpu|cortex-a72|-smp|4|-m|1G|-display|none|-serial|stdio|-no-reboot|-device|ramfb|-device|virtio-rng-device|-drive|if=none,id=vdisk0,format=raw,file=${_AARCH64_VIRTIO_IMG}|-device|virtio-blk-device,drive=vdisk0|-drive|if=none,id=nvmedisk0,format=raw,file=${_AARCH64_NVME_IMG}|-device|nvme,serial=KEELNVME0,drive=nvmedisk0|-device|qemu-xhci,id=xhci0,p2=8,p3=8|-device|usb-hub,bus=xhci0.0,port=1|-device|usb-kbd,bus=xhci0.0,port=1.1|-device|usb-tablet,bus=xhci0.0,port=1.2|-drive|if=none,id=usbdisk0,format=raw,file=${_AARCH64_USB_IMG}|-device|usb-storage,bus=xhci0.0,port=2,drive=usbdisk0|-audiodev|none,id=snd0|-device|usb-audio,bus=xhci0.0,port=4,audiodev=snd0,multi=on|-netdev|user,id=slirp0,restrict=on|-netdev|hubport,id=hp_slirp,hubid=0,netdev=slirp0|-netdev|hubport,id=hp0,hubid=0|-device|virtio-net-device,netdev=hp0,mac=52:54:00:12:34:56|-netdev|hubport,id=hp1,hubid=0|-device|e1000,netdev=hp1,mac=52:54:00:12:34:57|-netdev|hubport,id=hp2,hubid=0|-device|usb-net,bus=xhci0.0,port=3,netdev=hp2,mac=52:54:00:12:34:58|-semihosting-config|enable=on,target=native|-kernel|${_KERNEL_IMG}")
                add_test(
                    NAME qemu_aarch64_selftest
                    COMMAND "${CMAKE_COMMAND}"
                        "-DQEMU_EXE=${QEMU_AARCH64_EXE}"
                        "-DQEMU_ARGS=${_QEMU_ARGS}"
                        "-DDISK_IMAGES=${_AARCH64_VIRTIO_IMG}|${_AARCH64_NVME_IMG}|${_AARCH64_USB_IMG}"
                        "-DDISK_SIZE_MB=16"
                        "-DEXPECTED_SUBSTRING=[KEEL-BARE] ALL TESTS PASSED"
                        "-DEXPECTED_EXIT_CODE=0"
                        "-P" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunQemuTest.cmake"
                )
            endif()

        elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
            enable_language(ASM)
            set(_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/arch/riscv64/linker.ld")
            add_executable(bare_boot_test
                src/arch/riscv64/boot.S
                src/arch/riscv64/plic_timer_riscv64.cpp
                src/arch/riscv64/mmu_riscv64.cpp
                src/arch/riscv64/platform.cpp
                src/arch/riscv64/smp_riscv64.cpp
                tests/qemu/kernel_selftest.cpp
                "${_M5_PAYLOAD_HDR}"
            )
            set_target_properties(bare_boot_test PROPERTIES SUFFIX ".elf")
            target_include_directories(bare_boot_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                "${CMAKE_CURRENT_BINARY_DIR}"
            )
            target_link_libraries(bare_boot_test PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            target_link_options(bare_boot_test PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/bare_boot_test.map")
            set_property(TARGET bare_boot_test APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            set(_KERNEL_IMG "${CMAKE_CURRENT_BINARY_DIR}/kernel_rv64.img")
            add_custom_command(
                OUTPUT "${_KERNEL_IMG}"
                COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:bare_boot_test>" "${_KERNEL_IMG}"
                DEPENDS bare_boot_test
                COMMENT "Generating RISC-V 64 flat image kernel_rv64.img"
                VERBATIM
            )
            add_custom_target(bare_kernel_image ALL DEPENDS "${_KERNEL_IMG}")

            # Standalone interactive live boot image (does not disturb bare_boot_test / ctest).
            add_executable(keel_bare_live
                src/arch/riscv64/boot.S
                src/arch/riscv64/plic_timer_riscv64.cpp
                src/arch/riscv64/mmu_riscv64.cpp
                src/arch/riscv64/platform.cpp
                src/arch/riscv64/smp_riscv64.cpp
                apps/live/live_main.cpp
            )
            set_target_properties(keel_bare_live PROPERTIES SUFFIX ".elf")
            target_link_libraries(keel_bare_live PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            target_link_options(keel_bare_live PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/keel_bare_live.map")
            set_property(TARGET keel_bare_live APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            set(_LIVE_KERNEL_IMG "${CMAKE_CURRENT_BINARY_DIR}/keel_bare_live_rv64.img")
            add_custom_command(
                OUTPUT "${_LIVE_KERNEL_IMG}"
                COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:keel_bare_live>" "${_LIVE_KERNEL_IMG}"
                DEPENDS keel_bare_live
                COMMENT "Generating RISC-V 64 live image keel_bare_live_rv64.img"
                VERBATIM
            )
            add_custom_target(bare_live_kernel_image ALL DEPENDS "${_LIVE_KERNEL_IMG}")

            find_program(QEMU_RISCV64_EXE NAMES qemu-system-riscv64 qemu-system-riscv64.exe HINTS "C:/Program Files/qemu")
            if(QEMU_RISCV64_EXE)
                set(_RV64_VIRTIO_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_virtio.img")
                set(_RV64_NVME_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_nvme.img")
                set(_RV64_USB_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_usb.img")
                set(_QEMU_ARGS "-M|virt,aia=aplic-imsic|-cpu|rv64|-smp|4|-m|1G|-display|none|-serial|stdio|-no-reboot|-device|ramfb|-device|virtio-rng-device|-drive|if=none,id=vdisk0,format=raw,file=${_RV64_VIRTIO_IMG}|-device|virtio-blk-device,drive=vdisk0|-drive|if=none,id=nvmedisk0,format=raw,file=${_RV64_NVME_IMG}|-device|nvme,serial=KEELNVME0,drive=nvmedisk0|-device|qemu-xhci,id=xhci0,p2=8,p3=8|-device|usb-hub,bus=xhci0.0,port=1|-device|usb-kbd,bus=xhci0.0,port=1.1|-device|usb-tablet,bus=xhci0.0,port=1.2|-drive|if=none,id=usbdisk0,format=raw,file=${_RV64_USB_IMG}|-device|usb-storage,bus=xhci0.0,port=2,drive=usbdisk0|-audiodev|none,id=snd0|-device|usb-audio,bus=xhci0.0,port=4,audiodev=snd0,multi=on|-netdev|user,id=slirp0,restrict=on|-netdev|hubport,id=hp_slirp,hubid=0,netdev=slirp0|-netdev|hubport,id=hp0,hubid=0|-device|virtio-net-device,netdev=hp0,mac=52:54:00:12:34:56|-netdev|hubport,id=hp1,hubid=0|-device|e1000,netdev=hp1,mac=52:54:00:12:34:57|-netdev|hubport,id=hp2,hubid=0|-device|usb-net,bus=xhci0.0,port=3,netdev=hp2,mac=52:54:00:12:34:58|-kernel|${_KERNEL_IMG}")
                add_test(
                    NAME qemu_riscv64_selftest
                    COMMAND "${CMAKE_COMMAND}"
                        "-DQEMU_EXE=${QEMU_RISCV64_EXE}"
                        "-DQEMU_ARGS=${_QEMU_ARGS}"
                        "-DDISK_IMAGES=${_RV64_VIRTIO_IMG}|${_RV64_NVME_IMG}|${_RV64_USB_IMG}"
                        "-DDISK_SIZE_MB=16"
                        "-DQEMU_TIMEOUT_SECONDS=60"
                        "-DEXPECTED_SUBSTRING=[KEEL-BARE] ALL TESTS PASSED"
                        "-DEXPECTED_EXIT_CODE=0"
                        "-P" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunQemuTest.cmake"
                )
            endif()

        elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "loongarch64")
            enable_language(ASM)
            set(_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/src/arch/loongarch64/linker.ld")
            add_executable(bare_boot_test
                src/arch/loongarch64/boot.S
                src/arch/loongarch64/eiointc_timer_loongarch64.cpp
                src/arch/loongarch64/mmu_loongarch64.cpp
                src/arch/loongarch64/platform.cpp
                src/arch/loongarch64/smp_loongarch64.cpp
                tests/qemu/kernel_selftest.cpp
                "${_M5_PAYLOAD_HDR}"
            )
            set_target_properties(bare_boot_test PROPERTIES SUFFIX ".elf")
            target_include_directories(bare_boot_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                "${CMAKE_CURRENT_BINARY_DIR}"
            )
            target_link_libraries(bare_boot_test PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(bare_boot_test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            target_link_options(bare_boot_test PRIVATE "-T" "${_LINKER_SCRIPT}" "-Map=${CMAKE_CURRENT_BINARY_DIR}/bare_boot_test.map")
            set_property(TARGET bare_boot_test APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            # Standalone interactive live boot ELF image (does not disturb bare_boot_test / ctest).
            add_executable(keel_bare_live
                src/arch/loongarch64/boot.S
                src/arch/loongarch64/eiointc_timer_loongarch64.cpp
                src/arch/loongarch64/mmu_loongarch64.cpp
                src/arch/loongarch64/platform.cpp
                src/arch/loongarch64/smp_loongarch64.cpp
                apps/live/live_main.cpp
            )
            set_target_properties(keel_bare_live PROPERTIES SUFFIX ".elf")
            target_link_libraries(keel_bare_live PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(keel_bare_live PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror>)
            endif()
            target_link_options(keel_bare_live PRIVATE "-T" "${_LINKER_SCRIPT}" "-Map=${CMAKE_CURRENT_BINARY_DIR}/keel_bare_live.map")
            set_property(TARGET keel_bare_live APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

            find_program(QEMU_LOONGARCH64_EXE NAMES qemu-system-loongarch64 qemu-system-loongarch64.exe HINTS "C:/Program Files/qemu")
            if(QEMU_LOONGARCH64_EXE)
                set(_LA64_VIRTIO_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_virtio.img")
                set(_LA64_NVME_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_nvme.img")
                set(_LA64_USB_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_usb.img")
                set(_QEMU_ARGS "-M|virt|-cpu|la464|-smp|4|-m|1G|-display|none|-serial|stdio|-no-reboot|-device|ramfb|-device|virtio-rng-pci,disable-legacy=on|-drive|if=none,id=vdisk0,format=raw,file=${_LA64_VIRTIO_IMG}|-device|virtio-blk-pci,drive=vdisk0,disable-legacy=on|-drive|if=none,id=nvmedisk0,format=raw,file=${_LA64_NVME_IMG}|-device|nvme,serial=KEELNVME0,drive=nvmedisk0|-device|qemu-xhci,id=xhci0,p2=8,p3=8|-device|usb-hub,bus=xhci0.0,port=1|-device|usb-kbd,bus=xhci0.0,port=1.1|-device|usb-tablet,bus=xhci0.0,port=1.2|-drive|if=none,id=usbdisk0,format=raw,file=${_LA64_USB_IMG}|-device|usb-storage,bus=xhci0.0,port=2,drive=usbdisk0|-audiodev|none,id=snd0|-device|usb-audio,bus=xhci0.0,port=4,audiodev=snd0,multi=on|-netdev|user,id=slirp0,restrict=on|-netdev|hubport,id=hp_slirp,hubid=0,netdev=slirp0|-netdev|hubport,id=hp0,hubid=0|-device|virtio-net-pci,netdev=hp0,disable-legacy=on,mac=52:54:00:12:34:56|-netdev|hubport,id=hp1,hubid=0|-device|e1000,netdev=hp1,mac=52:54:00:12:34:57|-netdev|hubport,id=hp2,hubid=0|-device|usb-net,bus=xhci0.0,port=3,netdev=hp2,mac=52:54:00:12:34:58|-kernel|$<TARGET_FILE:bare_boot_test>")
                add_test(
                    NAME qemu_loongarch64_selftest
                    COMMAND "${CMAKE_COMMAND}"
                        "-DQEMU_EXE=${QEMU_LOONGARCH64_EXE}"
                        "-DQEMU_ARGS=${_QEMU_ARGS}"
                        "-DDISK_IMAGES=${_LA64_VIRTIO_IMG}|${_LA64_NVME_IMG}|${_LA64_USB_IMG}"
                        "-DDISK_SIZE_MB=16"
                        "-DQEMU_TIMEOUT_SECONDS=60"
                        "-DEXPECTED_SUBSTRING=[KEEL-BARE] ALL TESTS PASSED"
                        "-DEXPECTED_EXIT_CODE=0"
                        "-P" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunQemuTest.cmake"
                )
            endif()

        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
            add_executable(bare_boot_test
                src/arch/x86_64/gdt_idt.cpp
                src/arch/x86_64/lapic_timer_x86_64.cpp
                src/arch/x86_64/mmu_x86_64.cpp
                src/arch/x86_64/platform_uefi.cpp
                src/arch/x86_64/smp_x86_64.cpp
                tests/qemu/kernel_selftest.cpp
                "${_M5_PAYLOAD_HDR}"
            )
            set_target_properties(bare_boot_test PROPERTIES
                OUTPUT_NAME "BOOTX64"
                SUFFIX ".efi"
            )
            target_include_directories(bare_boot_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                "${CMAKE_CURRENT_BINARY_DIR}"
            )
            target_link_libraries(bare_boot_test PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(bare_boot_test PRIVATE -Wall -Wextra -Wpedantic)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(bare_boot_test PRIVATE -Werror)
            endif()

            set(_ESP_DIR "${CMAKE_CURRENT_BINARY_DIR}/esp")
            set(_ESP_BOOT_EFI "${_ESP_DIR}/EFI/BOOT/BOOTX64.EFI")
            add_custom_command(
                OUTPUT "${_ESP_BOOT_EFI}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${_ESP_DIR}/EFI/BOOT"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:bare_boot_test>" "${_ESP_BOOT_EFI}"
                DEPENDS bare_boot_test
                COMMENT "Staging UEFI image EFI/BOOT/BOOTX64.EFI"
                VERBATIM
            )
            add_custom_target(bare_esp_image ALL DEPENDS "${_ESP_BOOT_EFI}")

            # Standalone interactive UEFI live boot image ready for FAT32 USB flash drive on real x86_64 laptops.
            add_executable(keel_bare_live
                src/arch/x86_64/gdt_idt.cpp
                src/arch/x86_64/lapic_timer_x86_64.cpp
                src/arch/x86_64/mmu_x86_64.cpp
                src/arch/x86_64/platform_uefi.cpp
                src/arch/x86_64/smp_x86_64.cpp
                apps/live/live_main.cpp
            )
            set_target_properties(keel_bare_live PROPERTIES
                OUTPUT_NAME "KEEL_BARE_LIVE"
                SUFFIX ".efi"
            )
            target_link_libraries(keel_bare_live PRIVATE ${_KEEL_BARE_EXTRA_LIBS} keel_bare keel_bare_runtime)
            target_compile_options(keel_bare_live PRIVATE -Wall -Wextra -Wpedantic)
            if(KEEL_BARE_WARNINGS_AS_ERRORS)
                target_compile_options(keel_bare_live PRIVATE -Werror)
            endif()
            if(NOT TARGET keel_bare_ecosystem)
                target_compile_options(keel_bare_live PRIVATE -Wno-unused-function -Wno-unused-const-variable)
            endif()

            set(_LIVE_ESP_DIR "${CMAKE_CURRENT_BINARY_DIR}/live_esp")
            set(_LIVE_ESP_BOOT_EFI "${_LIVE_ESP_DIR}/EFI/BOOT/BOOTX64.EFI")
            add_custom_command(
                OUTPUT "${_LIVE_ESP_BOOT_EFI}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${_LIVE_ESP_DIR}/EFI/BOOT"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:keel_bare_live>" "${_LIVE_ESP_BOOT_EFI}"
                DEPENDS keel_bare_live
                COMMENT "Staging live UEFI image live_esp/EFI/BOOT/BOOTX64.EFI"
                VERBATIM
            )
            add_custom_target(bare_live_esp_image ALL DEPENDS "${_LIVE_ESP_BOOT_EFI}")

            find_program(QEMU_X86_64_EXE NAMES qemu-system-x86_64 qemu-system-x86_64.exe HINTS "C:/Program Files/qemu")
            set(_OVMF_CODE "C:/Program Files/qemu/share/edk2-x86_64-code.fd")
            if(QEMU_X86_64_EXE AND EXISTS "${_OVMF_CODE}")
                set(_X64_VIRTIO_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_virtio.img")
                set(_X64_NVME_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_nvme.img")
                set(_X64_USB_IMG "${CMAKE_CURRENT_BINARY_DIR}/disk_usb.img")
                set(_QEMU_ARGS "-machine|q35|-cpu|max|-smp|4|-m|256M|-display|none|-serial|stdio|-no-reboot|-device|isa-debug-exit,iobase=0xf4,iosize=0x04|-drive|if=pflash,format=raw,readonly=on,file=${_OVMF_CODE}|-drive|format=raw,file=fat:rw:${_ESP_DIR}|-drive|if=none,id=vdisk0,format=raw,file=${_X64_VIRTIO_IMG}|-device|virtio-blk-pci,drive=vdisk0,disable-legacy=on|-drive|if=none,id=nvmedisk0,format=raw,file=${_X64_NVME_IMG}|-device|nvme,serial=KEELNVME0,drive=nvmedisk0|-device|qemu-xhci,id=xhci0,p2=8,p3=8|-device|usb-hub,bus=xhci0.0,port=1|-device|usb-kbd,bus=xhci0.0,port=1.1|-device|usb-tablet,bus=xhci0.0,port=1.2|-drive|if=none,id=usbdisk0,format=raw,file=${_X64_USB_IMG}|-device|usb-storage,bus=xhci0.0,port=2,drive=usbdisk0|-audiodev|none,id=snd0|-device|usb-audio,bus=xhci0.0,port=4,audiodev=snd0,multi=on|-netdev|user,id=slirp0,restrict=on|-netdev|hubport,id=hp_slirp,hubid=0,netdev=slirp0|-netdev|hubport,id=hp0,hubid=0|-device|virtio-net-pci,netdev=hp0,disable-legacy=on,mac=52:54:00:12:34:56|-netdev|hubport,id=hp1,hubid=0|-device|e1000,netdev=hp1,mac=52:54:00:12:34:57|-netdev|hubport,id=hp2,hubid=0|-device|usb-net,bus=xhci0.0,port=3,netdev=hp2,mac=52:54:00:12:34:58")
                add_test(
                    NAME qemu_x86_64_uefi_selftest
                    COMMAND "${CMAKE_COMMAND}"
                        "-DQEMU_EXE=${QEMU_X86_64_EXE}"
                        "-DQEMU_ARGS=${_QEMU_ARGS}"
                        "-DDISK_IMAGES=${_X64_VIRTIO_IMG}|${_X64_NVME_IMG}|${_X64_USB_IMG}"
                        "-DDISK_SIZE_MB=16"
                        "-DEXPECTED_SUBSTRING=[KEEL-BARE] ALL TESTS PASSED"
                        "-DEXPECTED_EXIT_CODE=33"
                        "-P" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunQemuTest.cmake"
                )
            endif()
        else()
            message(FATAL_ERROR "Unsupported bare-metal processor: ${CMAKE_SYSTEM_PROCESSOR}")
        endif()
    endif()
endif()
