# ARM 线交接日记

## 2026-12-18 晚班（20-24 班）

### 本班产出

| 版本 | 内容 | 标签 |
|------|------|------|
| v0.9 | 物理页分配器（free_list）+ DMA 独立划区（1MB 顶部池）+ pmem/palloc/pfree/ptest | v0.9-arm-pmm |

### 环境恢复记录（沙箱重置后）

- 本班开场沙箱被重置，工具链全丢。apt 的 http/https method 在沙箱内都会
  死掉（setgroups 被禁，error 112），**apt-get update/install/download 全不可用**，
  只能从 mirrors.aliyun.com 的 pool 直抓 deb（注意 URL 里版本号的 `+` 在目录
  页面 HTML 里是 `&#43;`，直接拼 URL 要先还原）。
- 版本必须配 noble（glibc 2.39）：qemu-system-arm 8.2.2+ds-0ubuntu1.20、
  qemu-system-data 同版、libglib2.0-0t64 2.80.0-6ubuntu3.10、libpixman-1-0
  0.42.2-1build1、libslirp0 4.7.0-1ubuntu3.1、libusbredirparser1t64
  0.13.0-2.1build1、libfdt1 1.7.0-2build1、seabios 1.16.3-2、ipxe-qemu
  1.21.1+git-20220113.fbbdc3926-0ubuntu2、libfuse3-3 3.14.0-10。
  **不要装 qemu 10.x/11.x**（要 GLIBC_2.42+ 和 libfuse3.so.4，跑不起来）；
  binutils-aarch64 用 2.42-4ubuntu2.12（2.47 需要 libsframe.so.3，noble 没有）。
- gcc-13-aarch64-linux-gnu / cpp-13-aarch64-linux-gnu 13.3.0cross1 可用，
  dpkg postinst 报错照旧忽略。
- 恢复后 v0.8 冒烟通过，本班 v0.9 验收连跑 3 次一致。

### v0.9 设计要点与坑

- 通用池从 `__stack_top` 页对齐处到 DMA 池底（0x47F00000），32310 页；
  DMA 池 1MB = 256 页，独立链表。x86 线 DMA 教训三条全部落地：
  独立划区、独立分配路径、收包引擎默认不上电（无网络驱动，仅预留）。
- 侵入式 free_list：空闲页头 8 字节存 next。**金丝雀要写页内偏移 8**，
  写页头会被链表指针覆盖。
- 双重归还保护：free_cnt >= total 时拒绝归还。首轮实测暴露过
  free=32311 > total=32310（归还了本就空闲的页），加保护后 pfree 返回错误。
- ptest 压力测试：全池拿空→写金丝雀→逆序归还→再拿空→逐页校验。
  逆序归还是关键——保证第二轮分配顺序与第一轮一致，金丝雀才能逐页比对。

### 下一班建议

- 内核堆（kmalloc/kfree，基于 v0.9 页分配器，任意大小分配）
- shell 加内存读写命令（peek/poke，配合页表验证）
- 二级页表（4KB 粒页 L2/L3），为按需映射和内核态/用户态分离铺路
- QEMU -kernel ELF 直启继续够用，UEFI/U-Boot 暂缓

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
