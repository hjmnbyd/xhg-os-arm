# XHG OS ARM（aarch64 移植战线）

XHG OS 的 ARM64 移植战线。x86 主线见 [hjmnbyd/xhg-os](https://github.com/hjmnbyd/xhg-os)。

## 目标

把 XHG OS 从 x86_64 搬到 aarch64：先在 QEMU virt 机型上裸机点亮（PL011 串口输出），
再定引导与内核适配路线，与 x86 线并行推进。

## 起步路线

1. QEMU aarch64 virt + PL011 裸机 hello world（串口打字）✅ **已完成（2026-12-17）**
2. 引导选型（QEMU -kernel 直启 → 再看 U-Boot/EFI）
3. 内核适配：内存图、异常向量、页表——按 ARM 的规矩来，不照抄 x86 布局

构建与运行见 [docs/BOOTSTRAP.md](docs/BOOTSTRAP.md)。

## 从 x86 线带走的架构级教训（RX DMA 案定谳后迁移）

- DMA 缓冲独立划区，不与内核元数据（free_list/内核栈）同区早分配
- 收包引擎默认不上电，联网显式开启
- DMA 缓冲前后描金丝雀作为标准配置
- x86 特有机制（KPTI 双页表等）不照搬，ARM 侧等价物先验证再武装
