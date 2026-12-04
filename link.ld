/*
 * Linker script for the Atari PRG image.
 * The image is linked twice at two different text addresses; tools/mkprg.py
 * diffs both images to build the TOS relocation table.
 *
 * User-mode code (.text.user) and data (.bss.user) are surrounded by 8 KiB
 * of padding (the MMU page size). TOS only guarantees an even load address,
 * so pages cannot be aligned at link time; with the padding, every 8 KiB
 * page that overlaps user content holds only user content or padding,
 * never kernel code or data.
 */
ENTRY(_start)

PAGE_PAD = 8192;

SECTIONS
{
    .text : {
        __text_start = .;
        *(.text.start)
        *(.text .text.startup .text.unlikely .text.hot .text.exit)
        *(.rodata .rodata.*)
        . = ALIGN(4);
        . += PAGE_PAD;
        __utext_start = .;
        *(.text.user)
        . = ALIGN(4);
        __utext_end = .;
        . += PAGE_PAD;
        *(.text.*)
        . = ALIGN(4);
        __text_end = .;
    }

    .data : {
        __data_start = .;
        *(.data .data.*)
        . = ALIGN(4);
        __data_end = .;
    }

    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss)
        *(COMMON)
        . = ALIGN(4);
        . += PAGE_PAD;
        __ubss_start = .;
        *(.bss.user)
        . = ALIGN(4);
        __ubss_end = .;
        . += PAGE_PAD;
        *(.bss.*)
        . = ALIGN(4);
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.comment) *(.note*) *(.eh_frame*) *(.gnu.attributes)
    }
}
