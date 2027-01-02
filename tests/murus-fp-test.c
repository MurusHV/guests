// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
//
// Linux FP/SIMD register-state acceptance test for a 2-vCPU guest under TDM.
//
// A TDM slot switch between two vCPUs must preserve each vCPU's q0-q31,
// FPCR and FPSR even while the Linux task is running inside a busy FP-spin
// loop. This program forks one child per vCPU, pins each child to its vCPU,
// writes distinguishable q/FPCR/FPSR values, busy-spins across many TDM
// switches, then reads the state back and reports the exact register or
// control field that differs.

#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define QR_REGS 32
#define ITERATIONS 4
#define SPIN_US 50000ULL
#define RENDEZVOUS_US 2000000ULL

static uint64_t read_cntfrq(void)
{
    uint64_t v;

    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static uint64_t read_cntvct(void)
{
    uint64_t v;

    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static void make_pattern(unsigned vcpu, unsigned q, uint64_t *lo, uint64_t *hi)
{
    uint64_t seed = ((uint64_t)vcpu << 32) | (uint64_t)(q + 1);

    *lo = splitmix64(seed ^ 0x9E3779B97F4A7C15ULL);
    *hi = splitmix64(seed ^ 0xD1B54A32D192ED03ULL);
}

static uint64_t fpcr_for(unsigned vcpu)
{
    return vcpu == 0 ? 0x00400000ULL : 0x00C00000ULL;
}

static uint64_t fpsr_for(unsigned vcpu)
{
    return vcpu == 0 ? 0x00000011ULL : 0x0000000AULL;
}

// Load q0-q31 from src, program FPCR/FPSR, spin for `ticks` counter ticks,
// then store q0-q31 and read FPCR/FPSR back into dst.
static void fp_round(const uint64_t *src, uint64_t *dst, uint64_t fpcr,
                     uint64_t fpsr, uint64_t ticks)
{
    __asm__ __volatile__(
        "ldp q0, q1, [%[src], #0]\n\t"
        "ldp q2, q3, [%[src], #32]\n\t"
        "ldp q4, q5, [%[src], #64]\n\t"
        "ldp q6, q7, [%[src], #96]\n\t"
        "ldp q8, q9, [%[src], #128]\n\t"
        "ldp q10, q11, [%[src], #160]\n\t"
        "ldp q12, q13, [%[src], #192]\n\t"
        "ldp q14, q15, [%[src], #224]\n\t"
        "ldp q16, q17, [%[src], #256]\n\t"
        "ldp q18, q19, [%[src], #288]\n\t"
        "ldp q20, q21, [%[src], #320]\n\t"
        "ldp q22, q23, [%[src], #352]\n\t"
        "ldp q24, q25, [%[src], #384]\n\t"
        "ldp q26, q27, [%[src], #416]\n\t"
        "ldp q28, q29, [%[src], #448]\n\t"
        "ldp q30, q31, [%[src], #480]\n\t"
        "msr fpcr, %[fpcr]\n\t"
        "msr fpsr, %[fpsr]\n\t"
        "mrs x4, cntvct_el0\n\t"
        "add x5, x4, %[ticks]\n\t"
        ".Lfp_spin_%=:\n\t"
        "mrs x7, cntvct_el0\n\t"
        "cmp x7, x5\n\t"
        "b.lo .Lfp_spin_%=\n\t"
        "stp q0, q1, [%[dst], #0]\n\t"
        "stp q2, q3, [%[dst], #32]\n\t"
        "stp q4, q5, [%[dst], #64]\n\t"
        "stp q6, q7, [%[dst], #96]\n\t"
        "stp q8, q9, [%[dst], #128]\n\t"
        "stp q10, q11, [%[dst], #160]\n\t"
        "stp q12, q13, [%[dst], #192]\n\t"
        "stp q14, q15, [%[dst], #224]\n\t"
        "stp q16, q17, [%[dst], #256]\n\t"
        "stp q18, q19, [%[dst], #288]\n\t"
        "stp q20, q21, [%[dst], #320]\n\t"
        "stp q22, q23, [%[dst], #352]\n\t"
        "stp q24, q25, [%[dst], #384]\n\t"
        "stp q26, q27, [%[dst], #416]\n\t"
        "stp q28, q29, [%[dst], #448]\n\t"
        "stp q30, q31, [%[dst], #480]\n\t"
        "mrs x4, fpcr\n\t"
        "str x4, [%[dst], #512]\n\t"
        "mrs x4, fpsr\n\t"
        "str x4, [%[dst], #520]\n\t"
        :
        : [src] "r"(src), [dst] "r"(dst), [fpcr] "r"(fpcr),
          [fpsr] "r"(fpsr), [ticks] "r"(ticks)
        : "x4", "x5", "x7", "memory",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
}

static int wait_for_other(volatile int *started, int vcpu, uint64_t ticks)
{
    uint64_t deadline = read_cntvct() + ticks;

    while (started[vcpu ^ 1] == 0) {
        if ((int64_t)(read_cntvct() - deadline) >= 0) {
            return 0;
        }
    }
    return 1;
}

static int child_run(unsigned vcpu, volatile int *started, uint64_t cntfrq)
{
    uint64_t src[QR_REGS * 2] __attribute__((aligned(16)));
    uint64_t dst[QR_REGS * 2 + 2] __attribute__((aligned(16)));
    uint64_t fpcr = fpcr_for(vcpu);
    uint64_t fpsr = fpsr_for(vcpu);
    uint64_t spin_ticks = cntfrq * SPIN_US / 1000000ULL;
    uint64_t wait_ticks = cntfrq * RENDEZVOUS_US / 1000000ULL;
    cpu_set_t set;

    if (spin_ticks == 0) {
        spin_ticks = 1;
    }

    CPU_ZERO(&set);
    CPU_SET(vcpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        fprintf(stderr, "[fp-linux] vcpu=%u affinity to cpu%u failed: %s\n",
                vcpu, vcpu, strerror(errno));
        return 1;
    }

    __sync_synchronize();
    started[vcpu] = 1;
    if (!wait_for_other(started, (int)vcpu, wait_ticks)) {
        fprintf(stderr, "[fp-linux] vcpu=%u timed out waiting for vcpu%u\n",
                vcpu, vcpu ^ 1);
        return 1;
    }

    for (unsigned iter = 0; iter < ITERATIONS; iter++) {
        unsigned bad = 0;

        for (unsigned q = 0; q < QR_REGS; q++) {
            make_pattern(vcpu, q, &src[q * 2], &src[q * 2 + 1]);
        }
        memset(dst, 0, sizeof(dst));

        fp_round(src, dst, fpcr, fpsr, spin_ticks);

        for (unsigned q = 0; q < QR_REGS; q++) {
            if (dst[q * 2] != src[q * 2] || dst[q * 2 + 1] != src[q * 2 + 1]) {
                fprintf(stderr,
                        "[fp-linux] vcpu=%u iter=%u q%u expected=0x%016" PRIx64
                        "%016" PRIx64 " actual=0x%016" PRIx64 "%016" PRIx64 "\n",
                        vcpu, iter, q, src[q * 2 + 1], src[q * 2],
                        dst[q * 2 + 1], dst[q * 2]);
                bad = 1;
            }
        }
        if (dst[QR_REGS * 2] != fpcr) {
            fprintf(stderr,
                    "[fp-linux] vcpu=%u iter=%u fpcr expected=0x%016" PRIx64
                    " actual=0x%016" PRIx64 "\n",
                    vcpu, iter, fpcr, dst[QR_REGS * 2]);
            bad = 1;
        }
        if (dst[QR_REGS * 2 + 1] != fpsr) {
            fprintf(stderr,
                    "[fp-linux] vcpu=%u iter=%u fpsr expected=0x%016" PRIx64
                    " actual=0x%016" PRIx64 "\n",
                    vcpu, iter, fpsr, dst[QR_REGS * 2 + 1]);
            bad = 1;
        }
        if (bad) {
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    volatile int *started;
    pid_t pids[2];
    uint64_t cntfrq;
    long online;
    int failed = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 2) {
        printf("[fp-linux] need 2 online CPUs, found %ld\n", online);
        printf("fp test: FAIL\n");
        return 1;
    }

    cntfrq = read_cntfrq();
    if (cntfrq == 0) {
        printf("[fp-linux] CNTFRQ_EL0 is zero\n");
        printf("fp test: FAIL\n");
        return 1;
    }

    started = mmap(NULL, 2 * sizeof(int), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (started == MAP_FAILED) {
        perror("[fp-linux] mmap");
        printf("fp test: FAIL\n");
        return 1;
    }
    started[0] = 0;
    started[1] = 0;

    for (unsigned vcpu = 0; vcpu < 2; vcpu++) {
        pids[vcpu] = fork();
        if (pids[vcpu] < 0) {
            perror("[fp-linux] fork");
            failed = 1;
            pids[vcpu] = -1;
            continue;
        }
        if (pids[vcpu] == 0) {
            _exit(child_run(vcpu, started, cntfrq));
        }
    }

    for (unsigned vcpu = 0; vcpu < 2; vcpu++) {
        int status;

        if (pids[vcpu] < 0) {
            continue;
        }
        if (waitpid(pids[vcpu], &status, 0) < 0) {
            perror("[fp-linux] waitpid");
            failed = 1;
            continue;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            failed = 1;
        }
    }

    munmap((void *)started, 2 * sizeof(int));
    if (failed) {
        printf("fp test: FAIL\n");
        return 1;
    }
    printf("fp test: PASS\n");
    return 0;
}
