# Reusable helper for building bare-metal AArch64 / RISC-V 64 flat kernel images (.img),
# LoongArch64 direct ELF64 images (.elf), and x86_64 UEFI applications (EFI/BOOT/BOOTX64.EFI).

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|riscv64|loongarch64)$")
    enable_language(ASM)
endif()

function(keel_bare_add_boot_image TARGET_NAME)
    cmake_parse_arguments(ARG "" "OUTPUT_NAME;ESP_DIR;OUTPUT_IMAGE" "SOURCES;LIBRARIES;INCLUDE_DIRS;COMPILE_DEFINITIONS;COMPILE_OPTIONS" ${ARGN})
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "keel_bare_add_boot_image(${TARGET_NAME}) requires SOURCES.")
    endif()
    if(NOT DEFINED KEEL_BARE_SOURCE_DIR OR NOT EXISTS "${KEEL_BARE_SOURCE_DIR}/src/arch")
        message(FATAL_ERROR "KEEL_BARE_SOURCE_DIR is not set or missing src/arch.")
    endif()

    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(_LINKER_SCRIPT "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/linker.ld")
        add_executable(${TARGET_NAME}
            "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/boot.S"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/gic_timer_aarch64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/mmu_aarch64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/platform.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/aarch64/smp_aarch64.cpp"
            ${ARG_SOURCES}
        )
        set_target_properties(${TARGET_NAME} PROPERTIES SUFFIX ".elf")
        if(ARG_OUTPUT_NAME)
            set_target_properties(${TARGET_NAME} PROPERTIES OUTPUT_NAME "${ARG_OUTPUT_NAME}")
        endif()
        if(ARG_INCLUDE_DIRS)
            target_include_directories(${TARGET_NAME} PRIVATE ${ARG_INCLUDE_DIRS})
        endif()
        if(ARG_COMPILE_DEFINITIONS)
            target_compile_definitions(${TARGET_NAME} PRIVATE ${ARG_COMPILE_DEFINITIONS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${TARGET_NAME} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        target_link_libraries(${TARGET_NAME} PRIVATE ${ARG_LIBRARIES} keel_bare keel_bare_runtime)
        target_link_options(${TARGET_NAME} PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.map")
        set_property(TARGET ${TARGET_NAME} APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

        if(ARG_OUTPUT_IMAGE)
            set(_IMG_PATH "${ARG_OUTPUT_IMAGE}")
        else()
            set(_IMG_PATH "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.img")
        endif()
        add_custom_command(
            OUTPUT "${_IMG_PATH}"
            COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:${TARGET_NAME}>" "${_IMG_PATH}"
            DEPENDS ${TARGET_NAME}
            COMMENT "Generating AArch64 flat image ${_IMG_PATH}"
            VERBATIM
        )
        add_custom_target(${TARGET_NAME}_image ALL DEPENDS "${_IMG_PATH}")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(_LINKER_SCRIPT "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/linker.ld")
        add_executable(${TARGET_NAME}
            "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/boot.S"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/plic_timer_riscv64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/mmu_riscv64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/platform.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/riscv64/smp_riscv64.cpp"
            ${ARG_SOURCES}
        )
        set_target_properties(${TARGET_NAME} PROPERTIES SUFFIX ".elf")
        if(ARG_OUTPUT_NAME)
            set_target_properties(${TARGET_NAME} PROPERTIES OUTPUT_NAME "${ARG_OUTPUT_NAME}")
        endif()
        if(ARG_INCLUDE_DIRS)
            target_include_directories(${TARGET_NAME} PRIVATE ${ARG_INCLUDE_DIRS})
        endif()
        if(ARG_COMPILE_DEFINITIONS)
            target_compile_definitions(${TARGET_NAME} PRIVATE ${ARG_COMPILE_DEFINITIONS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${TARGET_NAME} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        target_link_libraries(${TARGET_NAME} PRIVATE ${ARG_LIBRARIES} keel_bare keel_bare_runtime)
        target_link_options(${TARGET_NAME} PRIVATE "-Wl,-T,${_LINKER_SCRIPT}" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.map")
        set_property(TARGET ${TARGET_NAME} APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")

        if(ARG_OUTPUT_IMAGE)
            set(_IMG_PATH "${ARG_OUTPUT_IMAGE}")
        else()
            set(_IMG_PATH "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.img")
        endif()
        add_custom_command(
            OUTPUT "${_IMG_PATH}"
            COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:${TARGET_NAME}>" "${_IMG_PATH}"
            DEPENDS ${TARGET_NAME}
            COMMENT "Generating RISC-V 64 flat image ${_IMG_PATH}"
            VERBATIM
        )
        add_custom_target(${TARGET_NAME}_image ALL DEPENDS "${_IMG_PATH}")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "loongarch64")
        set(_LINKER_SCRIPT "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/linker.ld")
        add_executable(${TARGET_NAME}
            "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/boot.S"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/eiointc_timer_loongarch64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/mmu_loongarch64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/platform.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/loongarch64/smp_loongarch64.cpp"
            ${ARG_SOURCES}
        )
        set_target_properties(${TARGET_NAME} PROPERTIES SUFFIX ".elf")
        if(ARG_OUTPUT_NAME)
            set_target_properties(${TARGET_NAME} PROPERTIES OUTPUT_NAME "${ARG_OUTPUT_NAME}")
        endif()
        if(ARG_INCLUDE_DIRS)
            target_include_directories(${TARGET_NAME} PRIVATE ${ARG_INCLUDE_DIRS})
        endif()
        if(ARG_COMPILE_DEFINITIONS)
            target_compile_definitions(${TARGET_NAME} PRIVATE ${ARG_COMPILE_DEFINITIONS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${TARGET_NAME} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        target_link_libraries(${TARGET_NAME} PRIVATE ${ARG_LIBRARIES} keel_bare keel_bare_runtime)
        # loongarch64-bare.cmake invokes ld.lld directly (no -Wl, prefix).
        target_link_options(${TARGET_NAME} PRIVATE "-T" "${_LINKER_SCRIPT}" "-Map=${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.map")
        set_property(TARGET ${TARGET_NAME} APPEND PROPERTY LINK_DEPENDS "${_LINKER_SCRIPT}")
        add_custom_target(${TARGET_NAME}_image ALL DEPENDS ${TARGET_NAME})
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        add_executable(${TARGET_NAME}
            "${KEEL_BARE_SOURCE_DIR}/src/arch/x86_64/gdt_idt.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/x86_64/lapic_timer_x86_64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/x86_64/mmu_x86_64.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/x86_64/platform_uefi.cpp"
            "${KEEL_BARE_SOURCE_DIR}/src/arch/x86_64/smp_x86_64.cpp"
            ${ARG_SOURCES}
        )
        if(ARG_OUTPUT_NAME)
            set(_OUT_NAME "${ARG_OUTPUT_NAME}")
        else()
            set(_OUT_NAME "${TARGET_NAME}")
        endif()
        set_target_properties(${TARGET_NAME} PROPERTIES
            OUTPUT_NAME "${_OUT_NAME}"
            SUFFIX ".efi"
        )
        if(ARG_INCLUDE_DIRS)
            target_include_directories(${TARGET_NAME} PRIVATE ${ARG_INCLUDE_DIRS})
        endif()
        if(ARG_COMPILE_DEFINITIONS)
            target_compile_definitions(${TARGET_NAME} PRIVATE ${ARG_COMPILE_DEFINITIONS})
        endif()
        if(ARG_COMPILE_OPTIONS)
            target_compile_options(${TARGET_NAME} PRIVATE ${ARG_COMPILE_OPTIONS})
        endif()
        target_link_libraries(${TARGET_NAME} PRIVATE ${ARG_LIBRARIES} keel_bare keel_bare_runtime)

        if(ARG_ESP_DIR)
            set(_ESP_DIR "${ARG_ESP_DIR}")
        else()
            set(_ESP_DIR "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}_esp")
        endif()
        set(_ESP_BOOT_EFI "${_ESP_DIR}/EFI/BOOT/BOOTX64.EFI")
        add_custom_command(
            OUTPUT "${_ESP_BOOT_EFI}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_ESP_DIR}/EFI/BOOT"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:${TARGET_NAME}>" "${_ESP_BOOT_EFI}"
            DEPENDS ${TARGET_NAME}
            COMMENT "Staging UEFI image ${_ESP_BOOT_EFI}"
            VERBATIM
        )
        add_custom_target(${TARGET_NAME}_esp ALL DEPENDS "${_ESP_BOOT_EFI}")
    else()
        message(FATAL_ERROR "Unsupported bare-metal processor: ${CMAKE_SYSTEM_PROCESSOR}")
    endif()
endfunction()
