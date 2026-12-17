# ARM 线交接日记

## 2026-12-17 晚班（20-24 班）

### 本班产出（6 版全部 QEMU 实测验收并挂 Release）

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.3 | 串口输入回显（RX 路径）：uart_getc 轮询 RXFE，回显含换行/退格 | 26cdf95 | v0.3-arm-echo |
| v0.4 | C 环境首个内核函数：.bss 清零 + kernel_main，算术自检通过 | 26fcacb | v0.4-arm-cenv |
| v0.5 | 迷你 shell：C 读行 + 命令解析（help/ver/echo/clear） | d4a6ac0 | v0.5-arm-shell |
| v0.6 | shell 新增 uptime：读通用定时器（CNTFRQ/CNTPCT），62.5MHz | ead925a | v0.6-arm-uptime |
| v0.7 | GICv2 + 虚拟定时器中断：完整上下文保存/eret，每秒 IRQ，tick 打印 | 6b71cc9 | v0.7-arm-gic-timer |
| v0.8 | MMU 恒等映射：L1 页表（设备/内存分属性），SCTLR.M=1，shell 验证 | 本班末次提交 | v0.8-arm-mmu |

### 本班踩坑（已记入 docs/BOOTSTRAP.md 对应小节）

1. **（v0.4）uart_puthex8 传参约定**：原汇编版读 w1（给汇编调用方的私有约定），
   C 接入后必须改 AAPCS 第一参数 w0。症状：C 调用打印全 0x56（w1 残留的字符串地址低位）。
2. **（v0.5）uart_getc/uart_putc 要 .global**：v0.3 时只被汇编内部调用，C 链接时
   undefined reference，补 .global 即可。
3. **（v0.7）虚拟定时器 INTID=27，不是 43**：PPI 直接占 INTID 16-31，"+16" 是 SPI 偏移。
   按 43 匹配 → handler 不认中断、只 EOIR 不重装 → 中断风暴假死。
   定位：关 IRQ 忙等后直接读 GICC_IAR，实测 27。
4. **（环境）aarch64 gcc 安装**：apt 解析器坏，deb 直取法装 gcc-13-aarch64-linux-gnu +
   cpp-13-aarch64-linux-gnu；dpkg 对 zlib1g postinst 报错可忽略，二进制可用。
   编译参数：`-ffreestanding -nostdlib -fno-builtin -mgeneral-regs-only`。

### 测试技巧沉淀

- 管道喂输入：`printf 'cmd\r\n' | timeout N qemu-system-aarch64 ... -serial stdio`，
  输出重定向落文件，`cat -v` 看控制字符；延时喂入用 `( sleep N; printf ... ) |`。
- 每版验收连跑 3 次比对输出一致。

### 下一班建议（按 README 路线）

- ~~GIC 中断 + 定时器中断~~（v0.7 已完成）
- ~~页表 + MMU 恒等映射~~（v0.8 已完成）
- 下一步：MMU 之上的内存管理——物理页分配器（free_list，注意 x86 线 DMA 教训）、
  二级页表（4KB 粒页）支持、内核堆
- 或：shell 加内存读写命令（配合页表验证）
- 注意：QEMU -kernel ELF 直启仍够用，UEFI/U-Boot 继续暂缓
