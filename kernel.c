/* XHG OS ARM — v0.4：C 环境首个内核函数
 * kernel_main 由 start.S 在向量表自检通过后调用
 * 串口输出复用 start.S 的 uart_puts / uart_puthex8（extern 声明）
 */

extern void uart_puts(const char *s);
extern void uart_puthex8(unsigned int v);   /* 打印 2 个十六进制字符 */
extern void hang(void);

/* 简易 32 位十六进制打印：uart_puthex8 一次打 2 字符，这里打满 8 位 */
static void uart_puthex32(unsigned int v)
{
    uart_puthex8(v >> 24);
    uart_puthex8(v >> 16);
    uart_puthex8(v >> 8);
    uart_puthex8(v);
}

void kernel_main(void)
{
    uart_puts("C kernel_main entered!\n");

    /* 证明 C 环境真的能算：小循环累加 1+2+...+100 = 5050 = 0x13BA */
    unsigned int sum = 0;
    for (unsigned int i = 1; i <= 100; i++)
        sum += i;

    uart_puts("sum(1..100) = 0x");
    uart_puthex32(sum);
    uart_puts("\n");

    /* 栈上变量 + 函数调用都活着：再算一个异或校验 */
    unsigned int check = 0xDEADBEEFu ^ 0x0000FFFFu;
    uart_puts("0xDEADBEEF ^ 0xFFFF = 0x");
    uart_puthex32(check);
    uart_puts("\n");

    uart_puts("v0.4 C environment OK\n");
    hang();
}
