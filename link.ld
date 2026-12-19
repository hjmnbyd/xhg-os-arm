/* XHG OS ARM — 链接脚本（v0.15：内核高地址映射）
 * 引导段 .text.boot 链接在物理地址 0x40080000（QEMU -kernel ELF 直启入口，
 * MMU 关闭下运行）；内核主体链接在高 VA = 0xFFFFFF8000000000 + LMA
 * （TTBR1 范围，T1SZ=25）。该基准保证 PA = VMA - 0xFFFFFF8000000000
 * 恰好成立，且 VMA 与 LMA 模 1GB 同余——boot_l1 的单个 1GB 块
 * [0x201]=0x40000701 即可完成 0xFFFFFF8040xxxxxx -> 0x40xxxxxx 的转换
 * （1GB 块基址必须 1GB 对齐，0x3F800000 不合法，这是 v0.15 设计修订点）。
 * 与 start.S 的 HIGH_BASE、kernel.c 的 KERNEL_VA_BASE 三处必须一致。
 * 栈顶 __stack_top 放在 .bss 之后 16 字节对齐处。
 */
OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

SECTIONS
{
    . = 0x40080000;
    .text.boot : { boot/start.o(.text.boot) }

    /* 每段：LMA 先对齐到 0x800（本映像最大输入对齐，vectors 的 VBAR 要求），
     * 再令 VMA = HIGH_BASE + LMA。两侧同一对齐保证 ld 不再插入错位填充，
     * 恒有 PA = VMA - 0xFFFFFF8000000000（与 start.S/kernel.c 一致）。 */
    __lma_cur = ALIGN(., 0x800);

    . = 0xFFFFFF8000000000 + __lma_cur;
    .text : AT(__lma_cur) { boot/start.o(.text*) *(.text*) }
    __lma_cur = __lma_cur + SIZEOF(.text);

    __lma_cur = ALIGN(__lma_cur, 0x800);
    . = 0xFFFFFF8000000000 + __lma_cur;
    .rodata : AT(__lma_cur) { *(.rodata*) }
    __lma_cur = __lma_cur + SIZEOF(.rodata);

    __lma_cur = ALIGN(__lma_cur, 0x800);
    . = 0xFFFFFF8000000000 + __lma_cur;
    .data : AT(__lma_cur) { *(.data*) *(.got*) *(.eh_frame*) }
    __lma_cur = __lma_cur + SIZEOF(.data);

    __lma_cur = ALIGN(__lma_cur, 0x1000);
    . = 0xFFFFFF8000000000 + __lma_cur;
    .bss (NOLOAD) : AT(__lma_cur) {
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    . = ALIGN(16);
    . = . + 0x4000;          /* 16 KiB 栈 */
    __stack_top = .;
}
