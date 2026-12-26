// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Linux guest test for every static Murus IPC endpoint of this VM.
 *
 * /init runs this test only when the VM has at least one IPC endpoint and the
 * kernel command line carries `murus.ipc_test=1`.  The test discovers all of
 * the VM's senders and receivers from the device tree, opens each driver
 * endpoint, and runs a single-threaded event loop:
 *
 *   - every sender writes "m<vm>-c<channel>\0" and rings HVC #4, then waits
 *     for the receiver to advance the read index;
 *   - every receiver waits for its virtual IRQ, validates that the payload
 *     names this channel and the configured peer, acknowledges it, and only
 *     then reports success.
 *
 * One loop drives all endpoints so a VM can send and receive at the same time
 * without deadlocking on its own acknowledgement.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <linux/murus_ipc.h>

#define RING_READ_WORD     0
#define RING_WRITE_WORD    1
#define RING_DATA_OFFSET   8
#define MAX_ENDPOINTS      8
#define IPC_TEST_TIMEOUT_MS 120000

struct ipc_endpoint {
    unsigned int channel;
    int sender;
    unsigned int peer_vm;
    int fd;
    volatile uint32_t *ring;
    char payload[16];
    size_t payload_len;
    int payload_written;
    int doorbell_sent;
    int done;
};

static long now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int read_property(const char *path, void *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t got;

    if (fd < 0)
        return -1;
    got = read(fd, buf, size);
    close(fd);
    if (got < 0)
        return -1;
    return (int)got;
}

static int read_u32_property(const char *path, uint32_t *value)
{
    unsigned char raw[4];

    if (read_property(path, raw, sizeof(raw)) != (int)sizeof(raw))
        return -1;
    *value = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
             ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
    return 0;
}

static const char *dt_base(void)
{
    if (access("/proc/device-tree", R_OK) == 0)
        return "/proc/device-tree";
    if (access("/sys/firmware/devicetree/base", R_OK) == 0)
        return "/sys/firmware/devicetree/base";
    return NULL;
}

static int discover_endpoints(struct ipc_endpoint *eps, unsigned int *own_vm)
{
    const char *base = dt_base();
    char path[512];
    char name_buf[16];
    DIR *dir;
    struct dirent *entry;
    unsigned int count = 0;

    if (!base) {
        fprintf(stderr, "[ipc-linux] FAIL (no device tree)\n");
        return -1;
    }
    snprintf(path, sizeof(path), "%s/murus,vm-index", base);
    if (read_u32_property(path, own_vm) != 0 || *own_vm >= 8) {
        fprintf(stderr, "[ipc-linux] FAIL (no murus,vm-index)\n");
        return -1;
    }

    dir = opendir(base);
    if (!dir) {
        fprintf(stderr, "[ipc-linux] FAIL (open %s)\n", base);
        return -1;
    }
    while ((entry = readdir(dir)) != NULL) {
        uint32_t channel;
        uint32_t peer_vm;
        int role_len;

        if (strncmp(entry->d_name, "ipc@", 4) != 0)
            continue;
        if (count >= MAX_ENDPOINTS) {
            fprintf(stderr, "[ipc-linux] FAIL (too many endpoints)\n");
            closedir(dir);
            return -1;
        }

        struct ipc_endpoint *ep = &eps[count];
        memset(ep, 0, sizeof(*ep));
        ep->fd = -1;

        snprintf(path, sizeof(path), "%s/%s/murus,channel-id", base,
                 entry->d_name);
        if (read_u32_property(path, &channel) != 0 || channel >= 8) {
            fprintf(stderr, "[ipc-linux] FAIL (bad channel-id in %s)\n",
                    entry->d_name);
            closedir(dir);
            return -1;
        }
        snprintf(path, sizeof(path), "%s/%s/murus,peer-vm", base,
                 entry->d_name);
        if (read_u32_property(path, &peer_vm) != 0 || peer_vm >= 8) {
            fprintf(stderr, "[ipc-linux] FAIL (bad peer-vm in %s)\n",
                    entry->d_name);
            closedir(dir);
            return -1;
        }
        snprintf(path, sizeof(path), "%s/%s/murus,role", base,
                 entry->d_name);
        role_len = read_property(path, name_buf, sizeof(name_buf));
        if (role_len <= 0) {
            fprintf(stderr, "[ipc-linux] FAIL (no role in %s)\n",
                    entry->d_name);
            closedir(dir);
            return -1;
        }
        name_buf[sizeof(name_buf) - 1] = '\0';
        if (strcmp(name_buf, "sender") == 0)
            ep->sender = 1;
        else if (strcmp(name_buf, "receiver") == 0)
            ep->sender = 0;
        else {
            fprintf(stderr, "[ipc-linux] FAIL (bad role in %s)\n",
                    entry->d_name);
            closedir(dir);
            return -1;
        }
        ep->channel = channel;
        ep->peer_vm = peer_vm;
        count++;
    }
    closedir(dir);

    if (count == 0) {
        fprintf(stderr, "[ipc-linux] FAIL (no endpoints in device tree)\n");
        return -1;
    }
    /* Keep output order deterministic regardless of directory order. */
    for (unsigned int i = 1; i < count; i++) {
        struct ipc_endpoint key = eps[i];
        int j = (int)i - 1;

        while (j >= 0 && eps[j].channel > key.channel) {
            eps[j + 1] = eps[j];
            j--;
        }
        eps[j + 1] = key;
    }
    return (int)count;
}

static int open_endpoints(struct ipc_endpoint *eps, unsigned int count)
{
    char path[64];
    unsigned int opened = 0;

    for (int attempt = 0; attempt < 60; attempt++) {
        opened = 0;
        for (unsigned int i = 0; i < count; i++) {
            struct ipc_endpoint *ep = &eps[i];

            if (ep->fd >= 0) {
                opened++;
                continue;
            }
            snprintf(path, sizeof(path), "/dev/murus-ipc%u", ep->channel);
            ep->fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
            if (ep->fd >= 0)
                opened++;
        }
        if (opened == count)
            return 0;
        usleep(250000);
    }
    for (unsigned int i = 0; i < count; i++) {
        if (eps[i].fd < 0) {
            fprintf(stderr, "[ipc-linux] FAIL (no /dev/murus-ipc%u)\n",
                    eps[i].channel);
            return -1;
        }
    }
    return 0;
}

static int map_endpoints(struct ipc_endpoint *eps, unsigned int count)
{
    for (unsigned int i = 0; i < count; i++) {
        struct ipc_endpoint *ep = &eps[i];
        struct murus_ipc_info info;

        if (ioctl(ep->fd, MURUS_IPC_IOC_INFO, &info) != 0) {
            fprintf(stderr, "[ipc-linux] FAIL (info channel=%u: %s)\n",
                    ep->channel, strerror(errno));
            return -1;
        }
        if (info.version != 1 || info.channel != ep->channel ||
            (info.role == MURUS_IPC_ROLE_SENDER) != (ep->sender != 0)) {
            fprintf(stderr, "[ipc-linux] FAIL (bad info channel=%u)\n",
                    ep->channel);
            return -1;
        }
        ep->ring = mmap(NULL, MURUS_IPC_REGION_SIZE, PROT_READ | PROT_WRITE,
                        MAP_SHARED, ep->fd, 0);
        if (ep->ring == MAP_FAILED) {
            fprintf(stderr, "[ipc-linux] FAIL (mmap channel=%u: %s)\n",
                    ep->channel, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static void prepare_sender(struct ipc_endpoint *ep, unsigned int own_vm)
{
    int len;

    len = snprintf(ep->payload, sizeof(ep->payload), "m%u-c%u", own_vm,
                   ep->channel);
    if (len <= 0 || (size_t)len + 1 > sizeof(ep->payload))
        return;
    ep->payload_len = (size_t)len + 1;
    memcpy((void *)((volatile char *)ep->ring + RING_DATA_OFFSET), ep->payload,
           ep->payload_len);
    __sync_synchronize();
    ep->ring[RING_WRITE_WORD] = (uint32_t)ep->payload_len;
    __sync_synchronize();
    ep->payload_written = 1;
}

static int sender_step(struct ipc_endpoint *ep, unsigned int own_vm)
{
    if (!ep->payload_written)
        prepare_sender(ep, own_vm);
    if (!ep->doorbell_sent) {
        if (ioctl(ep->fd, MURUS_IPC_IOC_DOORBELL, 0) == 0) {
            ep->doorbell_sent = 1;
        } else if (errno != ENOTCONN && errno != EAGAIN &&
                   errno != EINTR) {
            fprintf(stderr,
                    "[ipc-linux] send FAIL channel=%u to=%u (doorbell: %s)\n",
                    ep->channel, ep->peer_vm, strerror(errno));
            return -1;
        } else {
            return 0;
        }
    }
    __sync_synchronize();
    if (ep->ring[RING_READ_WORD] >= ep->ring[RING_WRITE_WORD]) {
        ep->done = 1;
        printf("[ipc-linux] send PASS channel=%u to=%u\n", ep->channel,
               ep->peer_vm);
        return 1;
    }
    return 0;
}

static int receiver_step(struct ipc_endpoint *ep)
{
    struct pollfd pfd = { .fd = ep->fd, .events = POLLIN };
    char expected[16];
    const char *data;
    uint32_t write_index;
    uint32_t read_index;
    uint32_t events = 0;
    int expected_len;
    int rc;

    rc = poll(&pfd, 1, 0);
    if (rc < 0) {
        if (errno == EINTR)
            return 0;
        fprintf(stderr, "[ipc-linux] recv FAIL channel=%u (poll: %s)\n",
                ep->channel, strerror(errno));
        return -1;
    }
    if (rc == 0)
        return 0;
    if (read(ep->fd, &events, sizeof(events)) < 0) {
        if (errno == EAGAIN || errno == EINTR)
            return 0;
        fprintf(stderr, "[ipc-linux] recv FAIL channel=%u (read: %s)\n",
                ep->channel, strerror(errno));
        return -1;
    }
    if (events > 1) {
        fprintf(stderr,
                "[ipc-linux] recv FAIL channel=%u (duplicate events=%u)\n",
                ep->channel, events);
        return -1;
    }
    __sync_synchronize();
    write_index = ep->ring[RING_WRITE_WORD];
    read_index = ep->ring[RING_READ_WORD];
    if (write_index == 0 || read_index >= write_index) {
        fprintf(stderr,
                "[ipc-linux] recv FAIL channel=%u (spurious or duplicate event)\n",
                ep->channel);
        return -1;
    }

    expected_len = snprintf(expected, sizeof(expected), "m%u-c%u",
                            ep->peer_vm, ep->channel);
    data = (const char *)((volatile char *)ep->ring + RING_DATA_OFFSET);
    if (expected_len <= 0 ||
        write_index != (uint32_t)expected_len + 1 ||
        memcmp(data, expected, (size_t)expected_len) != 0 ||
        data[expected_len] != '\0') {
        fprintf(stderr,
                "[ipc-linux] recv FAIL channel=%u from=%u (payload mismatch)\n",
                ep->channel, ep->peer_vm);
        return -1;
    }
    ep->ring[RING_READ_WORD] = write_index;
    __sync_synchronize();
    ep->done = 1;
    printf("[ipc-linux] recv PASS channel=%u from=%u\n", ep->channel,
           ep->peer_vm);
    return 1;
}

static int all_done(const struct ipc_endpoint *eps, unsigned int count)
{
    for (unsigned int i = 0; i < count; i++) {
        if (!eps[i].done)
            return 0;
    }
    return 1;
}

int main(void)
{
    struct ipc_endpoint eps[MAX_ENDPOINTS];
    unsigned int own_vm = 0;
    unsigned int count;
    long start;
    int failed = 0;
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    rc = discover_endpoints(eps, &own_vm);
    if (rc < 0)
        return 1;
    count = (unsigned int)rc;
    if (open_endpoints(eps, count) != 0)
        return 1;
    if (map_endpoints(eps, count) != 0)
        return 1;

    start = now_ms();
    {
        long last_hb = start;
        (void)last_hb;
    }
    while (!all_done(eps, count)) {
        if (now_ms() - start > IPC_TEST_TIMEOUT_MS) {
            for (unsigned int i = 0; i < count; i++) {
                if (!eps[i].done) {
                    fprintf(stderr,
                            "[ipc-linux] FAIL timeout channel=%u role=%s peer=%u\n",
                            eps[i].channel,
                            eps[i].sender ? "sender" : "receiver",
                            eps[i].peer_vm);
                }
            }
            failed = 1;
            break;
        }
        for (unsigned int i = 0; i < count; i++) {
            struct ipc_endpoint *ep = &eps[i];

            if (ep->done)
                continue;
            if (ep->sender) {
                if (sender_step(ep, own_vm) < 0)
                    failed = 1;
            } else {
                if (receiver_step(ep) < 0)
                    failed = 1;
            }
        }
        if (failed)
            break;
        usleep(5000);
    }

    for (unsigned int i = 0; i < count; i++) {
        if (eps[i].ring != NULL &&
            eps[i].ring != (void *)MAP_FAILED)
            munmap((void *)eps[i].ring, MURUS_IPC_REGION_SIZE);
        if (eps[i].fd >= 0)
            close(eps[i].fd);
    }
    return failed ? 1 : 0;
}
