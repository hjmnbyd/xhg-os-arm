# ARM 线交接日记

## 2026-12-25 晚班（20-24 班）

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.25 | SYS_READ 用户态读入：UART 读一行经 copy_to_user 回用户，栈页 AP 修法（EL1 读写），ud demo 读入回显 | 5cbc2e4 | v0.25-read |
| v0.26 | SYS_FORK 进程克隆：页表+代码+栈页深拷贝进新槽位，父子各自缓冲独立验证；子栈页 RO 拦护+COW 裁决（EL0 数据中止先于隔离杀裁，Alloc 新页改可写原地重试）；fork demo user_f；Release v0.26-fork | 3551a8b | v0.26-fork |

两版均 QEMU 实测验收（v0.26 连跑 3 次输出一致）：`fork` 完整链路——
子克隆+COW 拦护一次、子 exit 7、父 exit 3、缓冲各自独立、ttbr0 收摊恢复。

### 本班踩坑（重要，后来者必读）
1. **COW 裁决必须前置到 EL0 隔离杀之前**：子进程写克隆栈页（RO 拦护）
   产生 EC=0x24 数据中止，隔离杀列表先 match，不前置就被杀——
   COW 裁决定要最先进 EL0。
2. **clone_proc 切表顺序**：palloc 池页链表头按 PA 存，父用户表下 L2[573]
   为空，先分配再切表必翻译中止（FAR=池页 PA）——五页分配全在切内核
   恒等表之后，失败路径 page_free 也在内核表下。
3. **fork 返回值装帧顺序**：先给父帧装 pid 会覆盖子帧——先 `f->x[0]=0`
   再克隆，父帧保存后单独装 pid。
4. **demo 层 x2 残留**：svc 帧只恢复 svc 当时的现场，报信用完 x2=9 后
   fork 返回 x2 仍是 9（len 残留）——demo 须在 fork 前重装缓冲 VA，
   别怪内核"没恢复"。
5. **PROC_STACK_VA 宏双定义警告**：早期硬编码 0x101FF000 与下方
   PROC_STACK_TOP 派生定义重复，取值一致但编译告警——保留早期定义
   （先用）、删派生行的重复 define。

### 下一班建议
1. **优先级/多级反馈调度**：调度目前纯轮转，ps 已能展示，
   tick 选种按优先级挑 READY。
2. **walk 扩展**：加第二参数选表（当前自动按 VA 最高位），
   或支持 walk 用户进程表（sched 进行中无法从 shell 调用，需内核侧触发）。
3. **fork 语义补齐**：当前 fork 是同步克隆（svc 内完成切表），
   可考虑 exec/wait 让父子协作成完整 shell 管道。

## 2026-12-21 晚班（20-24 班）

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.19 | 进程调度器：双用户进程共存，GICv2 虚拟定时器 1s tick 轮转抢占；完整异常帧 + SP_EL0 逐进程保存恢复（SP_EL0 不在异常帧内须单独存取）；TTBR0 切换；只认 EL0 现场（`f->spsr & 0xF == 0`）防内核态误切；进程退出/被杀自动接力，双退场回内核收摊；SYS_PUTCHAR=2；shell sched 命令 | 9b84bb5 | v0.19-sched |
| v0.20 | 系统调用扩展 + copy fixup：SYS_WRITE=3（用户指针经 copy_from_user 安全拷贝，越界返回 64 位全 1 EFAULT）、SYS_GETPID=4（槽位+1）；g_abort_fixup 内核态中止修复（EC 0x20/0x21/0x22/0x24/0x25/0x2C 改 ELR 跳回）；user_bw 坏指针测试块 + shell badw | 601f87f | v0.20-syscall |
| v0.21 | 进程自省：sched_proc 新增 ctx_switches/ticks_used；tick 归账当前 RUNNING 进程（无论是否触发切换）；sched_switch_to 统一切入计数（首启直切 A 单独计 1）；shell ps 命令打印 pid/state/ctx/ticks/exit | d8ac768 | v0.21-psstat |
| v0.22 | 三进程轮转：SCHED_NPROC=3，新增 user_c；轮转选种改 sched_next_ready() 环形扫描（tick 抢占与退出接力共用）；修幸存者状态（无可切时保持 RUNNING，原误标 READY 致 tick 停止记账）；修 sched_switch_to 槽位下标 0/1 硬编码地雷（见踩坑 3） | 5464d3a | v0.22-sched3 |
| v0.23 | 协作式让出：SYS_YIELD=5，svc 处理器直接调 sched_tick_switch 存现场切下一家，ELR 不动 eret 回 svc 下条；A/B/C 每轮打印后主动 yield，协作轮转 + tick 抢占混合；切换密度 ctx≈11 vs 纯 tick 的 5 | f6f8779 | v0.23-yield |
| v0.24 | 页表遍历自省：shell walk \<hex va\>，按 VA 最高位自动选 TTBR0/TTBR1，逐级打印 L1/L2/L3 描述符与翻译结果（块给 PA+属性、页给 4KB PA）；表项 PA 经恒等映射直读；实测 UART 1GB 块/RAM 三级页/内核高 VA 三路全对 | 127020d | v0.24-walk |

五版全部 QEMU 实测验收：sched/回归三连跑一致，每版全套回归全绿
（unknown=0 panic=0，badw/user/proc/bad/rotest/ptest/ktest/stest/slab 全 OK），
Release 均已挂（含实测数据与踩坑说明）。

### 本班踩坑（重要，后来者必读）

1. **数据标签后 .align 2 再犯**（老坑三犯）：start.S 新增 user_c 前的数据标签
   必须 `.align 2`，否则链接后函数标签非 4 字节对齐，bl 进去即 PC 异常。
   本班写 user_c 时主动带上，未再翻车——此坑已三犯，后来者新增任何
   "数据在前、函数在后"的代码块一律先写 `.align 2`。
2. **TCG 下忙等时长**：5 亿次循环（`movz x21,#0x6500; movk x21,#0x1DCD,lsl#16`）
   在 TCG 下约 1 秒出头，1s tick 能稳定打断；短于这个量级 tick 进不来。
3. **槽位下标硬编码地雷（v0.22 关键坑）**：`g_sched_cur = (np==&g_sched[0])?0:1`
   是两槽位时代的写法，扩到 3 槽后切 C 被错标成 B——症状：C 独占 CPU 连跑、
   B 替 C 退出（SYS_EXIT 按 g_sched_cur 找槽记账）、ps 里 pid=3 滞留 RUN。
   改指针差值 `(int)(np - g_sched)` 修复。教训：扩容数组时全局搜
   "对面槽位"式二分写法。
4. **幸存者状态**：tick 切换时若无可切进程，当前进程必须保持 RUNNING；
   原实现先置 READY 再判断，导致幸存者后续 tick 不再记账也不再尝试切换。
5. **EFAULT 64 位坑**：`0xFFFFFFFFUL` 只有 32 位，AArch64 返回值约定用
   `~(unsigned long)0`（64 位全 1）。
6. **GCC 合并 fixup 出口**：copy_from_user 初版 `return 0; ufault: return len;`
   写法被 GCC 把 fixup 块与正常出口合并，失败路径返回 0。正确写法：
   预设失败值（`unsigned long ret = len;`）、正常路径 `ret = 0`、
   两路汇合到 `ufault: g_abort_fixup=0; return ret;`。
7. **stdin 管道关闭会提前杀 QEMU**：长测试须 `( printf ...; sleep N ) |` 延时
   关输入，否则命令发完管道 EOF 即 QEMU 退出。
8. **三进程演示时序参照**：A/B/C 交替、退出码 1/2/3、ps 三槽位全 DONE；
   ctx/ticks 有 ±1~2 抖动（忙等与 1s tick 边界竞态 + yield 混合），退出归属
   恒定才是硬指标。

### 下一班建议

1. **优先级/多级反馈**：调度目前纯轮转，可加优先级字段（ps 已能展示），
   tick 选种按优先级挑 READY。
2. **SYS_READ / 用户态输入**：syscall 目前只有输出类，加读侧（UART 读经
   copy_to_user 回用户）即可写真正的用户态交互程序。
3. **COW/fork**：进程地址空间基建已齐（自建页表 + TTBR0 切换 + walk 可观测），
   fork 只差复制页表 + COW 置 PTE 只读 + 写时杀 RO 中止改映射
   （v0.13 的 g_ro_faults 路径可复用）。
4. **walk 扩展**：加第二参数选表（当前自动按 VA 最高位），或支持
   walk 用户进程表（sched 进行中无法从 shell 调用，需内核侧触发）。

## 2026-12-20 晚班（20-24 班，12-21 补档）

> 补档说明：本班三版（v0.16~v0.18）全部 QEMU 实测验收并挂 Release，但交班时
> 未写日记，由 12-21 晚班依据提交说明与代码注释补写。交班留档为硬规矩，勿再欠。

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.16 | slab 对象池：每页一张 slab 切定长对象，侵入式空闲链 partial/full 双链，归还毒化 0xA5+再分配校验捉 UAF，全空页即还 PMM；shell 新增 slab/stest（跨 3 页借还、LIFO 复用、页全退、UAF 探针四关压测） | daa55e9 | v0.16-slab |
| v0.17 | 进程雏形：用户进程私有地址空间（自建 L1/L2/L3，TTBR0 切换），设备区 2MB 块随表携带、内核恒等 RAM 不映（用户摸不到页池），用户代码 0x10000000/栈顶 0x10200000 跑通 SVC 打印与退出，退出切回恒等表五页全还；shell 新增 proc | dc8f3e6 | v0.17-proc |
| v0.18 | EL0 异常隔离：来自低 EL 的中止/对齐类异常不再 panic，杀肇事进程回内核（退出码 256+EC，打印 EC/DFSC/FAR），内核自身异常仍走 panic；start.S 新增 user_bad 坏进程（摸未映射 VA），shell 新增 bad，杀完系统照常跑、页全还 | 55ae118 | v0.18-isolation |

### 设计要点（供后来者）

- **slab（v0.16）**：slab 页来自 PMM 天然 4K 对齐，PA 恒等映射下页掩码即得
  对象→slab 反查；空闲对象首 8 字节存 next（与 PMM/kheap 同手法）；归还毒化
  0xA5、再分配校验，UAF 探针关实测能捉到空闲期写入。
- **进程（v0.17）**：每进程 5 页（L1/L2/L3 + 代码 + 栈），页表自建、TTBR0 切换；
  设备区 2MB 块映射随表携带保证 UART 可用；内核恒等映射只保留必要部分，
  用户态摸不到页池。退出路径：切回恒等表 → 逐页 pfree。
- **异常隔离（v0.18）**：sync_entry 按异常来源 EL 分流——低 EL 肇事 → 杀进程
  （退出码 256+EC，打印 EC/DFSC/FAR 三件套）回内核继续跑；当前 EL（内核自身）
  异常仍 panic。user_bad 摸未映射 VA 验证全链路。

### 下一班建议（12-21 晚班接手时更新）

- ~~内核高地址映射~~（v0.15）、~~slab~~（v0.16）、~~进程雏形~~（v0.17）、
  ~~EL0 异常隔离~~（v0.18）均已完成
- 进程调度器：v0.17 单进程能跑能退，下一步两个用户进程共存，用 GICv2 虚拟
  定时器 tick 驱动上下文切换（保存/恢复被中断进程完整现场），shell 加 demo
  看轮流跑
- 系统调用扩展：SVC 补 SYS_WRITE（用户指针安全校验，配合 v0.18 隔离）、
  SYS_GETPID 等
- copy_to/from_user：内核↔用户数据搬运安全封装（越界杀进程不崩内核）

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

## 2026-12-19 晚班（20-24 班）

### 补记：v0.9（上一班产出，本班补日记）

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.9 | 物理页分配器（free_list）+ DMA 独立划区 1MB 顶部池；shell 新增 pmem/palloc/pfree/ptest | bf5cb40 | v0.9-arm-pmm |

v0.9 当班未推送，本班已补推并挂 Release。

### 本班产出（4 版全部 QEMU 实测验收并挂 Release，三连跑输出一致）

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.10 | 内核堆 kmalloc/kfree：首次适应 + 头尾边界标记双向合并，2MB 堆区；shell 新增 kmalloc/kfree/kheap/ktest | 38b7604 | v0.10-kheap |
| v0.11 | 二级页表（4KB 粒页）：L1→L2→L3 三级走表，513 页表内存自通用池划取，RAM 4KB 页恒等映射、RAM 外无效项；shell 新增 l2 | b7e03d5 | v0.11-l2 |
| v0.12 | shell 内存读写：peek/poke 定点验证，读限已映射区间、写限 RAM 且 8 对齐 | 980c864 | v0.12-peek |
| v0.13 | 同步异常恢复 + 只读页保护：sync_entry 完整存现场，C 裁决器接宽数据中止权限错误跳过故障指令，其余 panic；rotest 全流程演示 | d871725 | v0.13-ro |

### 本班踩坑（重要，后来者必读）

1. **（v0.10）khdr 结构体放链表指针导致 24 字节头**：布局常量按 16 字节算，全部偏移错位
   → 空闲链表指针改为侵入 payload 首 8 字节（同 PMM 手法），头结构严格 16 字节。
2. **（v0.10）块尾标记 8 字节导致块步长 24 mod 16**：交替块头只 8 字节对齐，
   kfree 对齐检查拒绝近半数归还。修法：尾标记 16 字节占位（值在前 8B），步长恢复 16 对齐。
   教训：块几何改动先在宿主机仿真（.tmp-ksim/sim.c 思路：逐字复制分配器逻辑 + 破坏性用例）。
3. **（v0.10）PMM 出页顺序 = 物理地址从高到低**（头插链表）：堆区/表组从页池划连续内存
   必须"首页最高、向下延展"，并校验连续性，否则越过 RAM 顶 → 外部中止（FAR 0x480feff8 实锤）。
4. **（v0.11）阶段 1 表描述符 [1:0]=11，不是 01**：01 是块描述符；写成 01 会被当成
   1GB 块，连异常向量都取不到（静默锁死，无 EXC 打印）。阶段 2 表描述符才是 01。
5. **（v0.11）4KB 页必须三级走表**：L1(表)→L2(表)→L3(页)。把页描述符放进 L2 会被
   当成表描述符再走一级 → LF3 翻译中止。L2 每项管 2MB，L3 每项管 4KB。
6. **（v0.13）启动入口改造**：原用未定义指令当"进内核"入口；同步向量改恢复路径后，
   _start 直接清 .bss 进内核，向量正确性由 rotest（真实数据中止全链路）验证。

### 测试技巧沉淀

- 宿主机仿真分配器：把 C 逻辑逐字复制到用户态程序跑破坏性用例，比 QEMU 循环快得多。
- QEMU -d int -D 日志看 ESR/FAR/ELR 定位异常级别与故障地址，比盲猜快。
- 三连跑 diff 验收 + 确定性脚本输入（palloc 地址可预测），输出逐字节比对。

### 下一班建议（按 README 路线）

- ~~物理页分配器~~（v0.9）、~~内核堆~~（v0.10）、~~二级页表~~（v0.11）、~~shell 内存命令~~（v0.12）均已完成
- 下一步候选（按依赖顺序）：
  1. **EL0 用户态试验**：v0.13 的异常恢复骨架已就位——建用户态镜像（SP_EL0、
     eret 到 EL0）、用户态系统调用入口（SVC）、内核/用户页表权限隔离（AP 位已验证）
  2. 内核高地址映射（内核搬 0xFFFFFF8000800000 一类高 VA，为进程地址空间腾地方）
  3. slab 分配器（内核堆之上的通用对象池，配合 ktest 风格压测）
- 注意：QEMU -kernel ELF 直启仍够用，UEFI/U-Boot 继续暂缓

## 12-19 晚班追加：v0.15 内核高地址映射（已发版）

### 产出
- **地址空间分裂落地**：`.text.boot` 留在 PA 0x40080000（QEMU -kernel ELF 直启入口，
  MMU 关下运行：清 BSS → 填 boot_l1 → TTBR0=TTBR1=boot_l1 → TCR/MAIR → SCTLR.M →
  SP 切高 VA → `ldr =kernel_main; br` 跳高地址）；内核主体链接在
  **VMA = 0xFFFFFF8000000000 + LMA**（TTBR1 范围，T1SZ=25）。
- **boot_l1 一张表两家共用**：[0]=设备 1GB 块、[1]=RAM 1GB 块（TTBR0 恒等保底）、
  [0x201]=0x40000701（TTBR1 高 VA → PA 0x40000000 基）。TTBR0 走完 mmu_init 后
  换成 l1_table+L2/L3 细粒度恒等表，TTBR1 永远是 boot_l1。
- **link.ld 关键手法**：每段 LMA 先 `ALIGN(.,0x800)`（本映像最大输入对齐，vectors
  的 VBAR 要求 0x800），再令 `. = 0xFFFFFF8000000000 + __lma_cur` 定 VMA——
  两侧同步对齐后 ld 不再插入错位填充，**恒有 PA = VMA − 0xFFFFFF8000000000**，
  start.S/kernel.c 减基准即得 PA。`.got/.eh_frame` 必须收进 .data，否则 LMA 打架。
- kernel.c：`KERNEL_VA_BASE` 基准 + `STACK_TOP_PA` 宏（7 处 __stack_top 物理换算
  全部改走减基准）；mmu_init 的 TCR 改双范围（T1SZ=25<<16，去 EPD1）；VBAR 改由
  kernel_main 装载（vectors 高 VA 走 TTBR1）；新增 `hva` 命令打印布局。
- 实测：ver/hva/user/rotest/ktest 全通过，连跑 3 次 diff 一致。

### v0.15 新踩坑（重要）
1. **1GB 块映射的硬约束**：块基址必须 1GB 对齐，且 VMA 与 PA 必须模 1GB 同余。
   原方案 0xFFFFFF8000800000→0x40080000 两条都不满足（0x3F800701 的 bits[31:30]=00
   实际映射到 PA 0 设备区！），推翻重来改成 VMA=HIGH_BASE+LMA。
2. **ld 会按输出段对齐推 VMA**：vectors 的 .balign 0x800 把 .text 对齐抬到 0x800，
   VMA 被推 0x728 而 LMA 不动，恒等关系即破。对策=两侧同对齐（见上）。
3. **TTBR0 必须装物理地址**：l1_table 在 .bss 是高 VA，`mmu_enable(...,l1_table)`
   直接把高 VA 装进 TTBR0 → 走表读垃圾 → UART/RAM 全翻译中止（DFSC=0x06 L2 翻译
   错、FAR=0x09000018 无限循环）。装入前减 KERNEL_VA_BASE。
4. **GNU as 不认 .equ 反斜杠续行**（"found '\', expected: ')'"），长表达式写一行。
5. **PMM/堆以 PA 当指针**在双范围下依然成立：PA 值经 TTBR0 恒等映射访问，不用改；
   但任何"符号地址→PA"的换算一律减 KERNEL_VA_BASE，别混用。

### 下一班建议（更新）
1. **slab 分配器**（内核堆之上的通用对象池，ktest 风格压测）
2. **进程地址空间**：高 VA 内核已就位，给用户进程造独立 TTBR0 页表集 +
   切换；v0.14 的 user_launch/SVC 骨架直接复用，copy 用户页时注意内核侧
   访问用户页走 TTBR0 恒等（PA 即 VA）的现状。
3. 内核符号经 TTBR1 的自省命令（如 ps/映射图）可基于 hva 扩展。

## 12-19 晚班追加：v0.14 EL0 用户态试验（已发版）

### 产出
- `user_launch`（start.S）：eret 降到 **EL0t**（SPSR.M=0，SP=SP_EL0），x0=入口/x1=栈顶。
- `user_code`/`user_msg`（start.S）：45 字节位置无关代码块，运行时逐字节拷到独立页；
  SVC #0=打印、SVC #1=退出（退出码走 g_user_exit_code）。
- `cmd_user`（kernel.c）：palloc 两页（代码+栈）→ 拷贝 → L3 描述符置 bit6（AP[2:1]=01，
  EL0 可读写）→ tlb_flush → user_launch → 回内核后恢复描述符并 pfree。
- `sync_handler` 接 EC=0x15（SVC）分发 SYS_PRINT/SYS_EXIT；SYS_EXIT 改帧内 ELR/SPSR
  直接回内核落点。
- 实测：`[user] hello from EL0!` → `user: exited code=42, back in kernel`，全套回归
  （ver/user/rotest/ktest/l2/kheap/peek）三连跑 diff 一致。

### 本班新踩坑（重要，后来者必读）
1. **数据标签后必须 .align**：start.S 里 user_msg 字符串（.ascii+.byte）紧跟
   `mmu_enable:` 标签，链接后 mmu_enable 落在 0x...259（非 4 字节对齐），bl 进去即
   PC 异常、启动即 panic。数据后面的函数标签前一律 `.align 2`。
2. **字面量池会倾倒到段尾**：GNU as 把 `ldr =xxx` 的字面量池放到 .text 段末尾
   （start.o 的段尾=向量表之后），会污染向量表尾部填充区。用户态代码块后加
   `.ltorg` 就地回收。
3. **拷贝执行的代码块必须位置无关**：`ldr =user_msg` 的字面量池留在内核 .text，
   拷贝页超出 ±1MB PC 相对范围，运行时读到的是垃圾。字符串放进代码块内、用
   `adr` 取址（整块连续拷贝后偏移不变）。
4. **C 异常帧结构体与 asm 帧偏移必须逐字节核对**：IRQ_SAVE 帧是
   x0-x30(0-240)+空洞(248)+ELR(256)+SPSR(264) 共 288 字节；C 侧
   `struct { unsigned long x[31]; elr; spsr; }` 的 elr 落在 248——错位 8 字节，
   写 f->elr 实际写进空洞、写 f->spsr 实际覆盖真 ELR（eret 跳到 SPSR 值当 PC，
   EC=0x22 PC 对齐错误的 FAR 就是 SPSR 值）。修正：结构体加 `pad` 占位。
   **v0.14 曾因此让 rotest 的 f->elr+=4 静默失效**，修正后 rotest 恢复正常。
5. **QEMU(cortex-a57) 实测怪癖**：L3 描述符 AP[2:1]=01（EL0+EL1 均可读写）时，
   **EL1 取指该页会权限中止**（EC=0x21、IFSC=0xF），AP=00 则 EL1 取指正常；
   而真正降到 EL0t 后取指正常。调试时别被"EL1 取指被拒"带偏——先确认 SPSR.M
   是不是真降级了。定位工具链：peek 验证描述符 → at s1e1r 验证走表（PAR）→
   -d int 看 QEMU 视角的 ESR/ELR。
6. **EC 编码速记**（本次踩过）：0x15=SVC(A64)、0x20/0x21=指令中止(低EL/当前EL)、
   0x24/0x25=数据中止(低EL/当前EL)、0x22=PC 对齐。IFSC/DFSC 0x0C~0x0F=权限错误
   L1~L3、0x05~0x07=翻译错误。

### 下一班建议（不变，顺延）
1. 内核高地址映射（内核搬高 VA，为进程地址空间腾地方）
2. slab 分配器（内核堆之上的通用对象池，配合 ktest 风格压测）
3. 若做进程：v0.14 的 user_launch/SVC 骨架可直接复用，补 TTBR0 切换即可

## 2026-12-27 晚班（20-24 班）

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.27 | 优先级/多级反馈调度：tick 按有效优先级选种（小者胜），老龄防饿（READY 每空转 6 tick 提一级封顶 0），sched 演示 A>B>C，ps 显示 prio | b9b16f2 | v0.27-prio |

QEMU 实测验收连跑 3 次输出一致：A 主导运行、B 中频、C 低频但靠老龄提级跑完 6 轮完整退场。

### 本班踩坑
1. **（环境）沙箱重置后 apt 全坏**：setgroups 被禁（error 112），apt-get update/download/install 全不可用；改 curl 直取 mirrors.aliyun.com 的 deb 用 dpkg -i 安装。
2. **（环境）cc1 不在 gcc 包里**：noble 的交叉编译器把 cc1 放在 cpp-13-aarch64-linux-gnu 包，dpkg -x 解包手工复制到 /usr/libexec/gcc-cross/aarch64-linux-gnu/13/ 即可，不用修 dpkg 依赖。
3. **（环境）gcc 安装报依赖错误不要紧**：二进制和 cc1 能用即达标，dpkg 状态机残留 iU 无碍构建。

### 下一班建议
1. **walk 扩展**：加第二参数选表（当前自动按 VA 最高位），或支持 walk 用户进程表（sched 进行中无法从 shell 调用，需内核侧触发）。
2. **fork 语义补齐**：当前 fork 是同步克隆（svc 内完成切表），可考虑 exec/wait 让父子协作成完整 shell 管道。

## 2026-12-27 晚班（20-24 班）续

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.27 | 优先级/多级反馈调度：tick 按有效优先级选种（小者胜，同级轮转），老龄防饿（READY 每空转 6 tick 提一级封顶 0），sched 演示 A>B>C，ps 显示 prio | b9b16f2 | v0.27-prio |
| v0.28 | walk 扩展选表参数（auto/t0/t1/user），抽 walk_core 供内核侧调用，sched 收尾自测用户表 | （待提交） | （待打） |

v0.28 三轮自测输出一致（PA=0x47AFE000，attrs=0x743），已 push tag。

### 本班踩坑（重要，后来者必读）
1. **（环境）apt 全坏，curl 直取 deb**：沙箱重置后 setgroups 被禁，apt-get 全方法失败；直接 curl 镜像 pool 路径 + dpkg -i。
2. **（环境）cc1 在 cpp 包里**：gcc-13-aarch64-linux-gnu 不含 cc1，需 cpp-13-aarch64-linux-gnu，解包手工复制到 /usr/libexec/gcc-cross/aarch64-linux-gnu/13/。
3. **（v0.28）按 PA 直读页表必须在内核态做**：用户表页在内核恒等表外（低 VA 区），TTBR0 还挂着用户表时按 PA 直读会被翻译拦（本班自测首版就是 EC=0x25 数据中止）；先切回内核表再直读。

## 2026-12-28 晚班（20-24 班）续

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.29 | exec/wait 语义补齐：SYS_EXEC 换镜像（内核 VA blob 装载）、SYS_WAIT 等子退出收信用，proc_teardown 自行切内核表还池，fw fork+exec+wait 管线 QEMU 实跑打通 | ad17b0a | v0.29-exec |

v0.29 验收：fw 三连输出一致（fw→E 串→子退 5→W 串→父退 3→全槽收摊）；fork 回归无损（COW 拦护、copy intact）。已挂 Release（中文说明）。

### 本班踩坑（重要，后来者必读）
4. **（v0.29）adr 拿不到内核 VA**：adr 是 PC 相对指令，进程在 PROC_CODE_VA(0x10000000) 跑时 adr user_e 算出的是 PROC_CODE_VA+链接偏移，不是内核 VA；且 adr 的 sf=0 编码会把 0xFFFFFFC0 截成 0xFFFFFC0（差一个 F 整值错 0xF0000000）。demo blob 改由内核传默认值（SYS_EXEC x1=0/x2=0 → user_e），用户 VA 装载留作下轮。
5. **（v0.29）收尸必须切内核表**：exec 换镜像后父 wait 收尸，proc_teardown 在父用户表下直接还池页必翻译拦（FAR=池页 PA）；proc_teardown 已改为自行切内核恒等表还页再切回。

### 下一班建议
1. exec 用户 VA blob 装载（SYS_EXEC x1 传用户指针，需要父表把 blob 所在用户页映进子表或临时切内核表直拷——参照 clone_proc 切表口径）。
2. exec 后旧进程用户表残留：exec_proc 把旧五页还池但没清旧 p2/p3 对旧代码/栈页的映射，若旧页被复用可能映射错内容，下轮可考虑 exec 时重算整表或清残留项。

## 2026-12-30 晚班（20-24 班）

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.30 | exec 用户 VA blob 装载：SYS_EXEC x1 收用户 VA，内核恒等表下按父表 L1/L2/L3 逐页翻译 PA 直拷（user_va_to_pa，2M 块/4K 页口径），失败统一恢复父表再退（exec_fail_restore）；fw 演示 user_h 报 H 串退 6、父 wait 收 W 串 | cb12cc9 | v0.30-exec |

v0.30 验收：QEMU 三轮输出一致（XSVC 7 fork → XSVC 8 exec → XE1-E7 跟踪 → H 串 → 子退 6 → XSVC 9 wait → W 串 → 父退 3）。

### 本班踩坑（重要，后来者必读）
5. **（v0.30）拷贝循环必须带页内偏移**：pa 是页基址，`*(pa+j)` 缺 `po` 会把页开头当 blob 头拷——首版把 user_g 的 fork 头（svc 7）拷进新镜像，新进程一跑就乱序。
6. **（v0.30）建像 Span 必须覆盖 exec 源 blob**：user_h 在 user_g 镜像内（偏移 0xE4），proc_build 只 Span user_g..user_g_end 时源页为零，新镜像 udfig #0（sync EC=0 DFSC=0 FAR=0 全零是 udfig 特征）。fw 调用改 Span user_g..user_h_end。
7. **（环境）qemu-system-arm 与 common 版本钉死**：mirror pool 的 8.2.2-0ubuntu1 与在装 common .18 不符，audio 模块加载 Assertion 失败；改用 `-audio none` 绕过（裸机无音频设备，不影响验收）。libc6 配置死锁（amd64/i386 版本互锁）时，`dpkg -r libc6:i386` 解锁后 i386 libc6-i386 需同版本对齐；dpkg 状态机坏了不影响文件在位——gcc-13/cc1/binutils 文件在 /usr/bin 与 /usr/libexec/gcc-cross 在位即能用。
8. **（检索） XSVC 调试打印**：sync_handler 收 svc 打印 nr/x1/x2，检索口诀 XSVC/SXC/XS；exec 跟踪 XE1-E7（va/len、va/pa、copied、table ok、old freed、switched、cur/elr）。

### 下一班建议
1. **exec 旧表残留**：exec_proc 把旧五页还池但没清旧 p2/p3 对旧代码/栈页的映射，若旧页被复用可能映射错内容（handover 12-28 遗留）；可考虑 exec 时重算整表或清残留项。
2. **用户 VA exec 的真进程场景**：当前 demo 源 blob 在自身镜像内；真实场景是 exec 别的进程/内核 VA blob，需确认父表口径（本表 vs 父表）与 COW 拦护的交互。

## 2027-01-01 晚班（跨年夜 20-24 班）

### 本班产出

| 版本 | 内容 | 提交 | 标签 |
|------|------|------|------|
| v0.31 | exec 清残留：还池旧五页前扫旧用户表（父表口径），把指向旧五页的 p2/p3 项清零（exec_scrub_residue，handover 12-28 遗留收口） | eef288a | v0.31-exec |

v0.31 验收：fw 演示 fork→exec→wait 全管线三轮输出一致（XSVC 7/8/9 串、XE1-E7 跟踪、H/W 串、子退 6 父退 3）。

### 本班踩坑（重要，后来者必读）
9. **（v0.31）清残留走父表口径**：exec 第一件事就切内核恒等表，旧用户表只
   活在 parent_ttbr0 里——scrub 必须拿 parent_ttbr0 扫，别拿 cp->ttbr0
   （那时已是新表）。scrub 在还池前执行，表页还池后内容就没了。
10. **（环境）qemu-system-arm 的依赖多重奏**：ldd 报齐一串才装齐——
    libpmem1（pmdk，tuna 取 1.13.1-1.1ubuntu3，163 404）、librdmacm1t64/
    libibverbs1（rdma-core）、liburing2、libfuse3-3（注意 noble 包名是
    fuse3 不是 fuse）、libndctl6（ndctl，libndctl.so.6 在 libndctl6）、
    libnl-3-200/libnl-route-3-200、libaio1t64、libdaxctl1。librdmacm1t64
    configure 报依赖错不要紧，qemu 能跑即达标。
11. **（环境）qemu-system-arm 在 main 分量**：163/ tuna 的 universe 清单里
    都搜不到，main 里有——pool/main/q/qemu/qemu-system-arm_8.2.2+ds-0ubuntu1_amd64.deb。
12. **（环境）sframe/jansson**：binutils 缺 libsframe1（pool/main/b/binutils），
    ld 缺 libjansson4（pool/main/j/jansson）——都是直取 deb dpkg -i 补齐。
13. **（检索）exec 残留检索口诀**：scrub/残留/还池 → XE 跟踪串。

### 下一班建议
1. **真实进程 exec 场景**：当前 demo 源 blob 在自身镜像内；真实场景 exec
   别的进程/内核 VA blob，需确认父表口径（本表 vs 父表）与 COW 拦护的交互
   （handover 12-30 遗留，本班未动——demo 口径下 scrubs 无副作用，真场景
   等下轮验证）。
2. v0.30 遗留的"exec 后旧进程用户表残留"已由 v0.31 清残留收口（还池前扫旧表）。
