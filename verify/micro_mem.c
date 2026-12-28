// 微基准：给 P1 的 J2 定一个物理下限，并比较三种"逐字节相等"实现的代价。
//
// 必须防止编译器把比对消除掉：
//   - 缓冲内容在运行时用 rand 填，且 a/b 不完全相同（只是"大部分相同"）；
//   - memcmp/memcpy 走函数指针调用，无法被内联折叠；
//   - 结果累加进 volatile，避免整段被判定为死代码。
//
// Build:
//   zig cc -O2 -o build\micro_mem.exe verify\micro_mem.c

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>

static double qpc_us(LARGE_INTEGER *f) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000000.0 / (double)f->QuadPart;
}

// 8 字节一步：跨平台基线，任何目标 CPU 都能编译
static int eq_u64(const void *pa, const void *pb, size_t n) {
    const uint8_t *a = pa, *b = pb;
    size_t i = 0u;
    for (; i + 8u <= n; i += 8u) {
        uint64_t x, y;
        memcpy(&x, a + i, 8u);
        memcpy(&y, b + i, 8u);
        if (x != y) return 1;
    }
    for (; i < n; i++) if (a[i] != b[i]) return 1;
    return 0;
}

// 16 字节一步（SSE2，x86-64 的底线指令集，A4-5300 原生支持）
static int eq_sse2(const void *pa, const void *pb, size_t n) {
    const uint8_t *a = pa, *b = pb;
    size_t i = 0u;
    for (; i + 16u <= n; i += 16u) {
        __m128i va = _mm_loadu_si128((const __m128i *)(a + i));
        __m128i vb = _mm_loadu_si128((const __m128i *)(b + i));
        int m = _mm_movemask_epi8(_mm_cmpeq_epi8(va, vb));
        if (m != 0xFFFF) return 1;
    }
    for (; i < n; i++) if (a[i] != b[i]) return 1;
    return 0;
}

int main(void)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const size_t N = 1200u * 80u;   // 与 P1 场景的 QuadInst 数组等大：96,000 B
    uint8_t *a = malloc(N), *b = malloc(N);
    if (!a || !b) return 1;
    for (size_t i = 0; i < N; i++) { uint8_t v = (uint8_t)(rand() & 0xff); a[i] = v; b[i] = v; }
    // 只改最后一个字节，让三种实现都必须读满整段才能判"不相等"
    b[N - 1] ^= 0xff;
    int (*fn_memcmp)(const void *, const void *, size_t) = memcmp;
    void *(*fn_memcpy)(void *, const void *, size_t) = memcpy;
    volatile long long sink = 0;

    const int REP = 300;

    {
        double t0 = qpc_us(&f);
        for (int i = 0; i < REP; i++) sink += fn_memcmp(a, b, N);
        double t1 = qpc_us(&f);
        printf("memcmp  96KB (diff at tail): %6.1f us/call\n", (t1 - t0) / (double)REP);
    }
    {
        double t0 = qpc_us(&f);
        for (int i = 0; i < REP; i++) sink += eq_u64(a, b, N);
        double t1 = qpc_us(&f);
        printf("eq_u64  96KB              : %6.1f us/call\n", (t1 - t0) / (double)REP);
    }
    {
        double t0 = qpc_us(&f);
        for (int i = 0; i < REP; i++) sink += eq_sse2(a, b, N);
        double t1 = qpc_us(&f);
        printf("eq_sse2 96KB              : %6.1f us/call\n", (t1 - t0) / (double)REP);
    }
    {
        double t0 = qpc_us(&f);
        for (int i = 0; i < REP; i++) { fn_memcpy(b, a, N); sink += b[0]; }
        double t1 = qpc_us(&f);
        printf("memcpy  96KB              : %6.1f us/call\n", (t1 - t0) / (double)REP);
    }
    {
        double t0 = qpc_us(&f);
        for (int i = 0; i < 10000; i++) { LARGE_INTEGER x; QueryPerformanceCounter(&x); sink += x.QuadPart; }
        double t1 = qpc_us(&f);
        printf("qpc pair per frame        : %6.3f us\n", (t1 - t0) / 10000.0);
    }
    printf("(sink=%lld)\n", (long long)sink);

    free(a); free(b);
    return 0;
}
