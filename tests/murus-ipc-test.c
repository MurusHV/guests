// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Small Linux guest test for a Murus static IPC endpoint.
 *
 * The kernel driver's DT node tells it whether this endpoint is the sender or
 * receiver.  The sender writes "ping" into the shared ring, rings HVC #4 and
 * waits until the receiver advances the read index.  The receiver waits for
 * the virtual IRQ, validates the ring and acknowledges it.  The test is run
 * by /init only when the test configuration sets `ipc_test = true`.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/murus_ipc.h>

#define RING_READ_INDEX  0
#define RING_WRITE_INDEX 4
#define RING_DATA        8
#define TEST_MESSAGE     "ping"

static int open_endpoint(char *path, size_t path_len)
{
    for (int attempt = 0; attempt < 60; attempt++) {
        for (unsigned int channel = 0; channel < 8; channel++) {
            snprintf(path, path_len, "/dev/murus-ipc%u", channel);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd >= 0)
                return fd;
        }
        usleep(500000);
    }
    return -1;
}

static int run_sender(int fd)
{
    volatile uint32_t *ring;
    int ret = -1;

    ring = mmap(NULL, MURUS_IPC_REGION_SIZE, PROT_READ | PROT_WRITE,
                MAP_SHARED, fd, 0);
    if (ring == MAP_FAILED) {
        perror("[ipc-linux] mmap");
        return 1;
    }

    memcpy((void *)((volatile char *)ring + RING_DATA), TEST_MESSAGE,
           strlen(TEST_MESSAGE));
    __sync_synchronize();
    ring[RING_WRITE_INDEX] = (uint32_t)strlen(TEST_MESSAGE);
    __sync_synchronize();

    for (int attempt = 0; attempt < 120; attempt++) {
        if (ioctl(fd, MURUS_IPC_IOC_DOORBELL, 0) == 0) {
            ret = 0;
            break;
        }
        if (errno != ENOTCONN && errno != EAGAIN) {
            perror("[ipc-linux] doorbell");
            break;
        }
        usleep(250000);
    }
    if (ret != 0) {
        fprintf(stderr, "[ipc-linux] send FAIL (doorbell)\n");
        munmap((void *)ring, MURUS_IPC_REGION_SIZE);
        return 1;
    }

    for (int attempt = 0; attempt < 120; attempt++) {
        if (ring[RING_READ_INDEX] >= ring[RING_WRITE_INDEX])
            break;
        usleep(100000);
    }
    if (ring[RING_READ_INDEX] < ring[RING_WRITE_INDEX]) {
        fprintf(stderr, "[ipc-linux] send FAIL (no acknowledgement)\n");
        munmap((void *)ring, MURUS_IPC_REGION_SIZE);
        return 1;
    }

    printf("[ipc-linux] send PASS\n");
    munmap((void *)ring, MURUS_IPC_REGION_SIZE);
    return 0;
}

static int run_receiver(int fd)
{
    volatile uint32_t *ring;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    uint32_t events = 0;

    ring = mmap(NULL, MURUS_IPC_REGION_SIZE, PROT_READ | PROT_WRITE,
                MAP_SHARED, fd, 0);
    if (ring == MAP_FAILED) {
        perror("[ipc-linux] mmap");
        return 1;
    }

    for (int attempt = 0; attempt < 120; attempt++) {
        int ready = poll(&pfd, 1, 5000);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            perror("[ipc-linux] poll");
            break;
        }
        if (ready == 0)
            continue;
        if (read(fd, &events, sizeof(events)) < 0 && errno != EINTR)
            perror("[ipc-linux] read");
        if (ring[RING_WRITE_INDEX] >= (uint32_t)strlen(TEST_MESSAGE) &&
            memcmp((const void *)((volatile char *)ring + RING_DATA),
                   TEST_MESSAGE, strlen(TEST_MESSAGE)) == 0) {
            ring[RING_READ_INDEX] = ring[RING_WRITE_INDEX];
            __sync_synchronize();
            printf("[ipc-linux] recv PASS\n");
            munmap((void *)ring, MURUS_IPC_REGION_SIZE);
            return 0;
        }
    }

    fprintf(stderr, "[ipc-linux] recv FAIL\n");
    munmap((void *)ring, MURUS_IPC_REGION_SIZE);
    return 1;
}

int main(void)
{
    char path[64];
    struct murus_ipc_info info;
    int fd;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    fd = open_endpoint(path, sizeof(path));
    if (fd < 0) {
        fprintf(stderr, "[ipc-linux] FAIL (no /dev/murus-ipcN)\n");
        return 1;
    }
    if (ioctl(fd, MURUS_IPC_IOC_INFO, &info) != 0) {
        perror("[ipc-linux] info");
        close(fd);
        return 1;
    }
    if (info.version != 1 || info.channel >= 8) {
        fprintf(stderr, "[ipc-linux] FAIL (bad info)\n");
        close(fd);
        return 1;
    }

    int rc;
    if (info.role == MURUS_IPC_ROLE_SENDER)
        rc = run_sender(fd);
    else if (info.role == MURUS_IPC_ROLE_RECEIVER)
        rc = run_receiver(fd);
    else {
        fprintf(stderr, "[ipc-linux] FAIL (bad role)\n");
        rc = 1;
    }
    close(fd);
    return rc;
}
