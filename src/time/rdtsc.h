#ifndef RDTSC_TIMER_H
#define RDTSC_TIMER_H

#include <stdint.h>
#include <time.h>
#include <stdio.h>

// =============================
// 1. CPU 屏障 + RDTSC
// =============================

// 轻量但可靠：lfence + rdtsc
static inline uint64_t rdtsc_lfence(void)
{
    unsigned lo, hi;
    __asm__ __volatile__ (
        "lfence\n\t"
        "rdtsc"
        : "=a"(lo), "=d"(hi)
        :
        : "memory"
    );
    return ((uint64_t)hi << 32) | lo;
}

// 更安全：RDTSCP（自动序列化 + 获取 CPU ID）
static inline uint64_t rdtscp() {
    unsigned lo, hi, aux;
    __asm__ __volatile__ (
        "rdtscp\n"
        : "=a"(lo), "=d"(hi), "=c"(aux)
        :
        : "memory"
    );
    __asm__ __volatile__ ("lfence");
    return ((uint64_t)hi << 32) | lo;
}


// =============================
// 2. 获取 CPU 频率（GHz）
// =============================
static inline double get_cpu_ghz() {
    struct timespec t1, t2;
    uint64_t c1, c2;

    clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
    c1 = rdtsc_lfence();

    // sleep 20ms
    struct timespec req = {0, 20 * 1000 * 1000};
    nanosleep(&req, NULL);

    clock_gettime(CLOCK_MONOTONIC_RAW, &t2);
    c2 = rdtsc_lfence();

    double ns = (t2.tv_sec - t1.tv_sec) * 1e9 +
                (t2.tv_nsec - t1.tv_nsec);
    double cycles = (double)(c2 - c1);

    return (cycles / ns);   // GHz = (cycles / ns)
}


// =============================
// 3. cycle → ns 转换
// =============================
static inline double cycles_to_ns(uint64_t cycles, double ghz) {
    return cycles / ghz;  // (cycles / GHz) = ns
}


// =============================
// 4. 简易计时宏
// =============================
#define TSC_START(var) \
    uint64_t var = rdtsc_lfence()

#define TSC_END(var, out_cycles) do {  \
    uint64_t __t = rdtsc_lfence();      \
    out_cycles = __t - (var);           \
} while(0)


// // =============================
// // 5. Thread-local 统计（可选）
// // =============================
// #ifdef __GNUC__
// __thread uint64_t tl_total_cycles = 0;
// __thread uint64_t tl_count_cycles = 0;
// __thread uint64_t tl_max_cycles   = 0;
// #endif

// #define TSC_SCOPE(var) \
//     uint64_t var = rdtsc_lfence(); \
//     for (int _once = 1; _once; _once = 0, ({                 \
//         uint64_t __e = rdtsc_lfence();                       \
//         uint64_t __c = __e - (var);                          \
//         tl_total_cycles += __c;                              \
//         tl_count_cycles++;                                   \
//         if (__c > tl_max_cycles) tl_max_cycles = __c;        \
//     }))

// static inline void print_tsc_stats(double ghz) {
//     printf("count=%llu avg=%.2f ns max=%.2f ns\n",
//         (unsigned long long)tl_count_cycles,
//         tl_count_cycles ? cycles_to_ns(tl_total_cycles / tl_count_cycles, ghz) : 0,
//         cycles_to_ns(tl_max_cycles, ghz));
// }

#endif // RDTSC_TIMER_H
