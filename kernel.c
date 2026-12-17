/* XHG OS ARM — v0.5：迷你 shell（C 环境读行 + 命令解析）
 * kernel_main 打印横幅后进入 shell 主循环
 * 串口收发复用 start.S 的 uart_getc / uart_puts / uart_putc（AAPCS）
 *
 * 支持命令：
 *   help        — 列出命令
 *   ver         — 打印版本
 *   echo <...>  — 原样回显参数
 *   clear       — 清屏（ANSI）
 *   其他        — 提示未知命令
 */

#define BUF_LEN 128

extern void uart_puts(const char *s);
extern void uart_putc(unsigned int c);
extern unsigned int uart_getc(void);
extern void hang(void);

static char buf[BUF_LEN];   /* 故意放 .bss，顺带验证 v0.4 的清零逻辑 */

/* 逐字符读一行：回显、退格抹字、\r 结束并补 \n；返回行长度 */
static unsigned int readline(void)
{
    unsigned int len = 0;
    for (;;) {
        unsigned int c = uart_getc() & 0xFF;
        if (c == '\r' || c == '\n') {
            uart_puts("\r\n");
            buf[len] = '\0';
            return len;
        }
        if (c == 0x08 || c == 0x7F) {           /* 退格 */
            if (len > 0) {
                len--;
                uart_puts("\b \b");
            }
            continue;
        }
        if (len < BUF_LEN - 1) {                 /* 缓冲满则丢弃 */
            buf[len++] = (char)c;
            uart_putc(c);                        /* 回显 */
        }
    }
}

/* 跳过前导空格，返回剩余串 */
static const char *skip_spaces(const char *s)
{
    while (*s == ' ')
        s++;
    return s;
}

static void cmd_help(void)
{
    uart_puts("commands: help, ver, echo <text>, clear\n");
}

static void cmd_ver(void)
{
    uart_puts("XHG OS ARM64 v0.5-shell (aarch64, QEMU virt)\n");
}

static void cmd_echo(const char *args)
{
    uart_puts(args);
    uart_puts("\r\n");
}

static void cmd_clear(void)
{
    uart_puts("\x1b[2J\x1b[H");   /* ANSI：清屏 + 光标回原点 */
}

static void exec_line(const char *line)
{
    line = skip_spaces(line);
    if (*line == '\0')
        return;

    if (line[0] == 'h' && line[1] == 'e' && line[2] == 'l' && line[3] == 'p'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_help();
        return;
    }
    if (line[0] == 'v' && line[1] == 'e' && line[2] == 'r'
        && (line[3] == '\0' || line[3] == ' ')) {
        cmd_ver();
        return;
    }
    if (line[0] == 'c' && line[1] == 'l' && line[2] == 'e' && line[3] == 'a' && line[4] == 'r'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_clear();
        return;
    }
    if (line[0] == 'e' && line[1] == 'c' && line[2] == 'h' && line[3] == 'o'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_echo(skip_spaces(line + 4));
        return;
    }
    uart_puts("unknown: ");
    uart_puts(line);
    uart_puts("  (try 'help')\r\n");
}

void kernel_main(void)
{
    uart_puts("C kernel_main entered!\n");
    uart_puts("v0.5 shell online, type 'help'\n");

    for (;;) {
        uart_puts("xhg> ");
        unsigned int len = readline();
        exec_line(buf);
        (void)len;
    }
}
