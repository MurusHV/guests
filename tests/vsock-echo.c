// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Minimal ADAS guest vsock smoke test for the Murus M3 service VM.
 *
 * Connects to the internal host endpoint (CID 2, port 1234), sends "ping"
 * and expects the same bytes back. Prints "vsock ok" on success.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/vm_sockets.h>

#define TEST_CID 2u
#define TEST_PORT 1234u
#define TEST_TIMEOUT 10u

static void timeout_handler(int signo)
{
    (void)signo;
    _exit(2);
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = timeout_handler;
    sigaction(SIGALRM, &sa, NULL);
    alarm(TEST_TIMEOUT);

    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("vsock socket");
        return 1;
    }

    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = TEST_CID;
    addr.svm_port = TEST_PORT;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "vsock connect (cid %u port %u): %s\n",
                TEST_CID, TEST_PORT, strerror(errno));
        close(fd);
        return 1;
    }

    const char ping[] = "ping";
    size_t sent = 0;
    while (sent < sizeof(ping) - 1) {
        ssize_t n = send(fd, ping + sent, sizeof(ping) - 1 - sent, 0);
        if (n <= 0) {
            fprintf(stderr, "vsock send: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
        sent += (size_t)n;
    }

    char reply[sizeof(ping)];
    ssize_t got = recv(fd, reply, sizeof(reply), 0);
    close(fd);
    if (got != (ssize_t)(sizeof(ping) - 1) ||
        memcmp(reply, ping, sizeof(ping) - 1) != 0) {
        fprintf(stderr, "vsock echo mismatch (got %zd bytes)\n", got);
        return 1;
    }

    puts("vsock ok");
    return 0;
}
