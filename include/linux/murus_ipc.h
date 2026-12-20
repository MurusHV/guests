/* SPDX-FileCopyrightText: 2026 Murus contributors */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _MURUS_IPC_UAPI_H
#define _MURUS_IPC_UAPI_H

#include <stdint.h>
#include <sys/ioctl.h>

/* The region is two pages: read index, write index, then a 4096-byte ring. */
#define MURUS_IPC_REGION_SIZE 8192

#define MURUS_IPC_ROLE_SENDER   0
#define MURUS_IPC_ROLE_RECEIVER 1

struct murus_ipc_info {
    uint32_t version;
    uint32_t channel;
    uint32_t role;
    uint32_t reserved;
};

#define MURUS_IPC_IO_MAGIC 0xB7
#define MURUS_IPC_IOC_DOORBELL _IO(MURUS_IPC_IO_MAGIC, 0)
#define MURUS_IPC_IOC_INFO     _IOR(MURUS_IPC_IO_MAGIC, 1, struct murus_ipc_info)
#define MURUS_IPC_IOC_ACK      _IO(MURUS_IPC_IO_MAGIC, 2)

#endif
