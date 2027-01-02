/* SPDX-FileCopyrightText: 2026 Murus contributors */
/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Murus virtual interrupt test program.
 *
 * Single-vCPU guests check priority order and preemption through the kernel
 * driver's raw IAR/EOI path.  The two-vCPU guest runs one pinned child
 * process per vCPU and exchanges one SGI in each direction (HVC #6).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/murus_irq.h>

static void pin_cpu(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        printf("[irq] pin cpu=%d state=fail errno=%d\n", cpu, errno);
}

static pid_t spawn_exchange(int fd, int cpu, uint32_t target,
                            uint32_t send_intid, uint32_t recv_intid)
{
    struct murus_irq_exchange x;
    pid_t pid = fork();

    if (pid != 0)
        return pid;
    pin_cpu(cpu);
    memset(&x, 0, sizeof(x));
    x.target_vcpu = target;
    x.send_intid = send_intid;
    x.recv_intid = recv_intid;
    if (ioctl(fd, MURUS_IRQ_IOC_EXCHANGE, &x) != 0) {
        printf("[irq] exchange target=%u send=%u recv=%u state=fail errno=%d\n",
               target, send_intid, recv_intid, errno);
        fflush(stdout);
        _exit(1);
    }
    if (x.send_status != MURUS_IRQ_SGI_OK || x.recv_count != 1) {
        printf("[irq] exchange target=%u send=%u recv=%u state=fail send_status=0x%llx count=%u\n",
               target, send_intid, recv_intid,
               (unsigned long long)x.send_status, x.recv_count);
        fflush(stdout);
        _exit(1);
    }
    printf("[irq] sgi send from_vcpu=%d to_vcpu=%u intid=%u status=OK\n",
           cpu, target, send_intid);
    printf("[irq] sgi recv vcpu=%d intid=%u count=%u\n",
           cpu, recv_intid, x.recv_count);
    fflush(stdout);
    _exit(0);
}

static int exchange_pair(int fd)
{
    pid_t pids[2];
    int status, ret = 0;

    pids[0] = spawn_exchange(fd, 0, 1, 8, 9);
    pids[1] = spawn_exchange(fd, 1, 0, 9, 8);
    if (pids[0] < 0 || pids[1] < 0)
        return -1;
    if (waitpid(pids[0], &status, 0) < 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        ret = -1;
    if (waitpid(pids[1], &status, 0) < 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        ret = -1;
    return ret;
}

int main(void)
{
    struct murus_irq_info info;
    int fd, ret = 0, online;

    fd = open("/dev/murus-irq", O_RDWR);
    if (fd < 0) {
        printf("[irq] open state=fail errno=%d\n", errno);
        printf("RESULT: FAIL\n");
        return 1;
    }
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, MURUS_IRQ_IOC_INFO, &info) != 0) {
        printf("[irq] info state=fail errno=%d\n", errno);
        printf("RESULT: FAIL\n");
        close(fd);
        return 1;
    }
    printf("[irq] info version=%u vcpus=%u early_ok=%u\n",
           info.version, info.vcpus, info.early_ok);
    if (info.version != 1 || info.early_ok != 1)
        ret = -1;

    if (ret == 0) {
        if (ioctl(fd, MURUS_IRQ_IOC_GROUP1) != 0) {
            printf("[irq] group1 disable state=fail errno=%d\n", errno);
            ret = -1;
        } else {
            printf("[irq] group1 disable state=ok\n");
        }
    }

    online = (int)info.vcpus;
    if (ret == 0 && online == 1) {
        if (ioctl(fd, MURUS_IRQ_IOC_PRIORITY) != 0) {
            printf("[irq] priority state=fail errno=%d\n", errno);
            ret = -1;
        }
    } else if (ret == 0 && online == 2) {
        if (ioctl(fd, MURUS_IRQ_IOC_RESET) != 0) {
            printf("[irq] reset state=fail errno=%d\n", errno);
            ret = -1;
        }
        /* Child 0 runs on vCPU0 and targets vCPU1; child 1 runs on vCPU1
         * and targets vCPU0.  Separate processes avoid relying on the
         * guest's pthread/futex path while the exchange is in flight. */
        if (ret == 0 && exchange_pair(fd) != 0)
            ret = -1;
    } else if (ret == 0) {
        printf("[irq] unexpected online cpus=%d\n", online);
        ret = -1;
    }

    close(fd);
    if (ret == 0) {
        printf("RESULT: PASS\n");
        return 0;
    }
    printf("RESULT: FAIL\n");
    return 1;
}
