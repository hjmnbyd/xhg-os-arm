# ARM 裸机点灯：构建与运行手册（晚班交接）

## 第九步成果（2026-12-18 晚班，v0.9）

物理页分配器（free_list）+ DMA 独立划区跑通。QEMU 实测（连跑 3 次一致）：

```
v0.9 shell online, type 'help' (timer IRQ on, MMU on, PMM on)
xhg> pmem
RAM     : 0x0000000040000000-0x0000000048000000
DMA pool: 0x0000000047F00000-0x0000000048000000 (separate, x86 DMA lesson)
general : 32310/32310 pages free
dma     : 256/256 pages free
xhg> ptest
ptest: pass1=32310 pass2=32310 canary=OK pool=32310/32310
ptest dma: canary=OK pool=256/256
```

- 内存布局：QEMU virt 默认 128MB RAM（0x40000000-0x48000000）。
  分配器从 `__stack_top` 页对齐处向上；RAM 顶部 1MB（0x47F00000-0x48000000）
  独立划为 DMA 池——**x86 线 DMA 教训落地**：DMA 缓冲独立划区、独立 free_list，
  通用分配器永不触碰；收包引擎默认不上电（本版无网络驱动，仅划区预留）
- 实现：4KB 页，侵入式空闲链表（空闲页头 8 字节存 next，零元数据开销）；
  `page_alloc` 池空返回 NULL；`page_free` 校验页对齐、池边界、
  **双重归还（free_cnt >= total 拒绝）**
- shell 新命令：`pmem`（布局+统计）、`palloc [dma]`、`pfree <hex> [dma]`、
  `ptest`（全池压力测试：拿空→写金丝雀→逆序归还→再拿空→逐页校验；
  金丝雀在页内偏移 8，与 free_list 的页头指针互不踩）
- 坑：归还本就空闲的页会让 free 计数超过 total（首轮实测暴露 32311/32310），
  已加双重归还保护；金丝雀不能写页头 8 字节，那里是 free_list 的 next 指针
- ptest 的 32768 项地址暂存数组放 .bss（256KB），在分配器区域之下，无冲突

## 第八步成果（2026-12-17 晚班，v0.8）

MMU 恒等映射跑通。QEMU 实测（连跑 3 次一致）：

```
v0.8 shell online, type 'help' (timer IRQ on, MMU on)
xhg> mmu
SCTLR.M (MMU) = 1, SCTLR = 0x197
MMU on, identity-mapped: RAM normal, devices device-mem
```

- 页表：L1 一级表（4KB 粒度，1GB 块），恒等映射两块——
  块 0（0-1GB，UART/GIC 设备区）= Device-nGnRE；块 1（1-2GB，RAM）= Normal WB
- 开 MMU 顺序：填表 → MAIR（idx0=0xFF normal，idx1=0x04 device）→
  TCR（T0SZ=25 即 39 位 VA 从 L1 起表、TG0=4KB、WB、内共享、IPS=40 位、EPD1=1）→
  TTBR0 → SCTLR.M=1 → isb
- MMU 开启后 shell 交互、定时器中断全部正常（中断向量表也在恒等映射内）
- 坑预防：块描述符 AF（bit10）必须置 1，否则访问即权限异常；设备区必须标 Device
  属性，否则 WB 缓存会吞掉串口写

## 第七步成果（2026-12-17 晚班，v0.7）

GICv2 + 虚拟定时器中断跑通。QEMU 实测（连跑 3 次一致）：

```
v0.7 shell online, type 'help' (timer IRQ on)
xhg> [tick 5s]
[tick 10s]
uptime
uptime: 11s (ticks 748620951 @ 62500000Hz)
```

- 定时器每 1 秒触发 IRQ，每 5 秒打印 `[tick Ns]`；中断期间 shell 交互正常（异步中断 + eret）
- IRQ 向量项改为完整上下文保存/恢复（x0-x30 + ELR + SPSR，288 字节帧），eret 返回
- GICv2 初始化（C 侧）：GICC_PMR=0xFF → GICD_ISENABLER0 bit27 → GICC_CTLR=1 → GICD_CTLR=1
- **大坑：虚拟定时器 INTID 是 27，不是 43**。PPI 直接占 INTID 16-31，"+16" 是 SPI 的偏移；
  首版按 43 匹配导致 handler 不认识中断、只写 EOIR 不重装 → 中断风暴，系统假死。
  定位手段：关 IRQ 忙等 2 秒后直接读 GICC_IAR，实测返回 27，一锤定音。
- 定时器寄存器：CNTV_TVAL_EL0 一次性（须在 handler 重装），CNTV_CTL_EL0 bit0 使能

## 第六步成果（2026-12-17 晚班，v0.6）

shell 新增 `uptime` 命令，读 ARM 通用定时器。QEMU 实测：

```
xhg> uptime
uptime: 5s (ticks 373658752 @ 62500000Hz)
```

- `read_cntfrq` / `read_cntpct`（start.S）：读 CNTFRQ_EL0 / CNTPCT_EL0，EL1 直读无异常
- QEMU virt 计数器频率 62.5MHz；延时 6 秒喂入，报 5s，计时准确
- `uart_putdec`（C）：64 位十进制打印，aarch64 硬件除法，无需 libgcc
- 连跑 3 次稳定

## 第五步成果（2026-12-17 晚班，v0.5）

迷你 shell 跑通。QEMU 管道喂输入实测（连跑 3 次一致）：

```
xhg> help
commands: help, ver, echo <text>, clear
xhg> ver
XHG OS ARM64 v0.5-shell (aarch64, QEMU virt)
xhg> echo hello arm
hello arm
xhg> foo
unknown: foo  (try 'help')
```

- `readline`：逐字符读行，回显、退格抹字、\r 结束补 \n、缓冲满丢弃
- 命令解析：help / ver / echo <text>（跳过前导空格）/ clear（ANSI 清屏）/ 未知命令提示
- start.S 补 `.global uart_putc/uart_getc`（C 侧链接需要，v0.3 时只被汇编内部调用）
- shell 输入缓冲放在 .bss，顺带验证 v0.4 清零逻辑

## 第四步成果（2026-12-17 晚班，v0.4）

C 环境首个内核函数跑通。QEMU 实测（连跑 3 次一致）：

```
XHG OS ARM64: hello from PL011!
EXC taken, EC=00
C kernel_main entered!
sum(1..100) = 0x000013BA
0xDEADBEEF ^ 0xFFFF = 0xDEAD4110
v0.4 C environment OK
```

- `kernel_main`（kernel.c）：C 循环算 sum(1..100)=0x13BA、异或校验，证明 C 算术与调用链正常
- start.S 新增：`.bss` 逐字节清零后 `bl kernel_main`
- 串口驱动保持汇编（uart_puts/uart_puthex8），已改为 AAPCS 第一参数 w0
  （踩坑：v0.2 版 uart_puthex8 读 w1，是给汇编调用方用的私有约定；C 接入后必须改 w0，
   首版 C 调用打印全 0x56 即此因——w1 残留值恰好是字符串地址低位）

## 第三步成果（2026-12-17 晚班，v0.3）

串口输入回显（RX 路径）跑通，QEMU 管道喂输入实测（连跑 3 次一致）：

```
> hi xhg
> abc Z
```

- `uart_getc`：轮询 FR.RXFE（bit4，0=有数据），读 DR 取低 8 位
- 回显主循环：普通字符直显、\r/\n 换行出提示符、退格（0x08/0x7F）回显 "\b \b" 抹字
- 测试技巧：`printf 'hi\r\n' | qemu-system-aarch64 ... -serial stdio`，输出重定向落文件

## 第一步成果（2026-12-17 晚班）

QEMU aarch64 virt + PL011 裸机 hello world 已跑通，串口稳定输出：

```
XHG OS ARM64: hello from PL011!
```

## 第二步成果（2026-12-17 晚班，v0.2）

异常向量表 + 栈初始化完成，C 环境铺路就绪。QEMU 实测（连跑 3 次一致）：

```
XHG OS ARM64: hello from PL011!
EXC taken, EC=00
vectors + stack OK, C env ready
```

- EC=00 表示未定义指令异常（ESR.EC=0b000000），向量表接住后打印类别并继续
- 栈：`__stack_top` 由链接脚本 `link.ld` 定义（.bss 后 16 字节对齐 + 16 KiB）
- 向量表：EL1 全套 16 项（VBAR_EL1），每项 0x80 字节对齐，宏展开

## 构建（v0.4 起含 C）

```bash
cd /root/workspace/xhg-os-arm
aarch64-linux-gnu-as boot/start.S -o boot/start.o
aarch64-linux-gnu-gcc-13 -ffreestanding -nostdlib -fno-builtin -mgeneral-regs-only -c kernel.c -o kernel.o
aarch64-linux-gnu-ld -T link.ld boot/start.o kernel.o -o boot/xhg-arm-hello.elf
```

- C 编译器：`aarch64-linux-gnu-gcc-13`（deb 直取法安装，见 user-skills/aarch64-dev-kit；
  dpkg 对 zlib1g postinst 报错可忽略，二进制可用）
- `-mgeneral-regs-only`：不用浮点/SIMD，省得碰 FPEN 位；`-fno-builtin` 防止编译器自作主张生成依赖运行时的调用

## 运行

```bash
qemu-system-aarch64 -M virt -cpu cortex-a57 -nographic -monitor none \
  -kernel boot/xhg-arm-hello.elf
```

退出：QEMU 被 timeout 结束（程序本身是 `wfe` 死循环，属预期）。

## 关键参数（勿改）

- 装载点 `-Ttext=0x40080000`（QEMU `-kernel` ELF 直启约定地址）
- PL011 UART 基址 `0x09000000`；`DR`=+0x0，`FR`=+0x18，TXFF=bit5
- QEMU virt 的 PL011 无需初始化波特率即可输出

## 踩坑记录（给下一班）

1. **`ldr x0, =UART_BASE` 是错的**：`=符号` 装载的是**符号的地址**（标签位置），
   不是标签处存的值。想拿常量直接写 `ldr x0, =0x09000000`。
2. **TXFF 判断方向**：FR bit5=1 表示 FIFO **满**（要等），=0 才能写 DR。
   首版写成 `tbz`（=1 才放行）导致死等零输出，已改 `tbnz`。
3. **消息指针必须 `ldr x1, =msg` 显式装载**，`adr` 在这个布局下不可靠。
4. **`-nographic` 时要加 `-monitor none`**，否则 QEMU 监视器抢占 stdio，
   串口输出被吞（表现为"零输出但程序在跑"，用 `-d cpu` 采样 PC 才定位到）。
5. **（v0.2）栈必须最先设**：uart_puts 用 `stp x29,x30,[sp,#-16]!` 压栈，
   栈没设（SP=0）就调用会写 0xFFFFFFF0 附近 → 触发异常但向量表还没装 →
   QEMU 卡死零输出。v0.2 首版就栽在这：先打印后设栈，改先设栈后打印即通。
   定位手段：`-d guest_errors,in_asm -D log` 看 PC 卡在哪。
6. **（v0.2）串口输出建议 `-serial file:xxx`**：`-nographic` 下输出混在
   stdout，QEMU 被杀时缓冲可能丢；落文件最稳。

## 下一步候选（按 README 路线）

- 引导选型确认：`-kernel` 直启已验证可用，U-Boot/EFI 暂缓
- ~~第二步：异常向量表 + 栈初始化~~（v0.2 已完成）
- 第三步候选：串口输入回显（RX 路径）、GIC 中断、C 环境首个内核函数
- 工具链恢复：见 user-skills/aarch64-dev-kit（apt 坏，用 deb 直取法）
