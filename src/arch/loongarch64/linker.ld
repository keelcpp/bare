OUTPUT_ARCH(loongarch)
ENTRY(_start)

SECTIONS
{
    /* Load kernel at 2 MiB so low EFI/FDT tables [0x10000 .. 0x100000+) stay untouched. */
    . = 0x00200000;
    __image_start = .;

    .text : ALIGN(4096) {
        __text_start = .;
        KEEP(*(.text.boot))
        KEEP(*(.text.vectors))
        *(.text .text.*)
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : ALIGN(4096) {
        __rodata_start = .;
        *(.rodata .rodata.* .srodata .srodata.*)
        . = ALIGN(8);
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    }

    .tdata : ALIGN(64) {
        __tdata_start = .;
        *(.tdata .tdata.*)
        __tdata_end = .;
    }

    .tbss (NOLOAD) : ALIGN(64) {
        __tbss_start = .;
        *(.tbss .tbss.*)
        *(.tcommon)
        __tbss_end = .;
    }

    . = ALIGN(4096);
    __rodata_end = .;

    .data : ALIGN(4096) {
        __data_start = .;
        *(.data .data.* .sdata .sdata.*)
        . = ALIGN(4096);
        __data_end = .;
    }

    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    __stack_bottom = .;
    . += 0x40000; /* 256 KiB boot stack */
    __stack_top = .;

    . = ALIGN(4096);
    __heap_start = .;
    __image_size = __heap_start - __image_start;
}
