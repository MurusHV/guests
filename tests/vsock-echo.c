// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Minimal ADAS guest vsock smoke test for the Murus M3 service VM.
 *
 * Default mode: echo test against the internal host endpoint (CID 2, port
 * 1234). A failed or timed-out attempt is retried until the bounded total
 * budget expires, because the service backend may still be coming up when
 * the guest boots. Prints "vsock ok" only after a successful echo.
 *
 * --halt mode: send the test-only service halt request to CID 2, port 1235.
 * The service VM accepts this port only when it was booted with
 * murus.sa004_test=halt. This is the explicit guest1 -> service stop
 * handshake used by the service-fault-isolation scenario.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <linux/vm_sockets.h>

#define TEST_CID 2u
#define TEST_PORT 1234u
#define HALT_PORT 1235u
#define ATTEMPT_TIMEOUT_MS 5000
#define TOTAL_TIMEOUT_MS 25000

#ifndef SO_VM_SOCKETS_CONNECT_TIMEOUT
#define SO_VM_SOCKETS_CONNECT_TIMEOUT 6
#endif

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int fatal_errno(int err)
{
    return err == EAFNOSUPPORT || err == ENODEV || err == ENOSYS ||
           err == EPROTONOSUPPORT || err == EPERM;
}

static int set_attempt_timeout(int fd, long long deadline)
{
    long long left = deadline - now_ms();
    if (left <= 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    struct timeval tv;
    tv.tv_sec = left / 1000;
    tv.tv_usec = (left % 1000) * 1000;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0 ||
        setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_CONNECT_TIMEOUT, &tv,
                   sizeof(tv)) != 0) {
        return -1;
    }
    return 0;
}

static int connect_vsock(unsigned port, long long deadline, int *fatal)
{
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) {
        if (fatal_errno(errno)) {
            *fatal = 1;
        }
        return -1;
    }
    if (set_attempt_timeout(fd, deadline) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = TEST_CID;
    addr.svm_port = port;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        if (fatal_errno(err)) {
            *fatal = 1;
        }
        close(fd);
        errno = err;
        return -1;
    }
    if (set_attempt_timeout(fd, deadline) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return -1;
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = recv(fd, p + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n == 0) {
            errno = ECONNRESET;
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
    return 0;
}

static int attempt(unsigned port, const char *payload, int expect_echo,
                   long long deadline, int *fatal)
{
    int fd = connect_vsock(port, deadline, fatal);
    if (fd < 0) {
        return -1;
    }
    if (send_all(fd, payload, 4) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (expect_echo) {
        char reply[4];
        if (recv_exact(fd, reply, sizeof(reply)) != 0 ||
            memcmp(reply, payload, sizeof(reply)) != 0) {
            int err = errno;
            close(fd);
            errno = err ? err : EPROTO;
            return -1;
        }
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    int halt = 0;
    if (argc == 2 && strcmp(argv[1], "--halt") == 0) {
        halt = 1;
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--halt]\n", argv[0]);
        return 2;
    }

    const unsigned port = halt ? HALT_PORT : TEST_PORT;
    const char *payload = halt ? "halt" : "ping";
    const char *success = halt ? "vsock halt request ok" : "vsock ok";
    long long total_deadline = now_ms() + TOTAL_TIMEOUT_MS;
    int attempts = 0;
    int fatal = 0;
    int last_err = ETIMEDOUT;

    for (;;) {
        attempts++;
        long long attempt_deadline = now_ms() + ATTEMPT_TIMEOUT_MS;
        if (attempt_deadline > total_deadline) {
            attempt_deadline = total_deadline;
        }
        if (attempt(port, payload, !halt, attempt_deadline, &fatal) == 0) {
            puts(success);
            return 0;
        }
        last_err = errno;
        if (fatal || now_ms() >= total_deadline) {
            break;
        }
        long long left = total_deadline - now_ms();
        usleep(left < 500 ? (useconds_t)left * 1000 : 500000);
    }

    fprintf(stderr, "vsock %s failed after %d attempt(s): %s\n",
            halt ? "halt request" : "echo", attempts, strerror(last_err));
    return 1;
}
