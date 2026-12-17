# ARM 裸机点灯：构建与运行手册（晚班交接）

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

## 构建（v0.2 起用链接脚本）

```bash
cd /root/workspace/xhg-os-arm
aarch64-linux-gnu-as boot/start.S -o boot/start.o
aarch64-linux-gnu-ld -T link.ld boot/start.o -o boot/xhg-arm-hello.elf
```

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
