/* XHG OS ARM — 链接脚本
 * 装载点 0x40080000（QEMU -kernel ELF 直启约定）
 * 栈顶 __stack_top 放在 .bss 之后 16 字节对齐处
 */
OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

SECTIONS
{
    . = 0x40080000;
    .text : { boot/start.o(.text*) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : {
        __bss_start = .;
        *(.bss*) *(COMMON)
        __bss_end = .;
    }
    . = ALIGN(16);
    . = . + 0x4000;          /* 16 KiB 栈 */
    __stack_top = .;
}
