// LLDB 验证靶子：有真实函数、局部变量、参数、循环、全局变量，
// 用来实证「断点命中 / 单步 / 看变量 / 栈回溯」四件事。
#include <stdio.h>

static int g_counter = 0;

static int add(int a, int b) {
    int s = a + b;          // 断点打这里，应能看到 a、b
    return s;
}

static int scale(int v) {
    int k = g_counter * 10;
    int r = v + k;
    return r;
}

int main(int argc, char **argv) {
    int total = 0;
    for (int i = 0; i < 3; i++) {
        g_counter = i;
        int step = add(total, i * 10);
        total = scale(step);
        printf("i=%d total=%d\n", i, total);
    }
    printf("final total=%d\n", total);
    return 0;
}
