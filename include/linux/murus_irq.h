/* SPDX-FileCopyrightText: 2026 Murus contributors */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _MURUS_IRQ_UAPI_H
#define _MURUS_IRQ_UAPI_H

#include <stdint.h>
#include <sys/ioctl.h>

#define MURUS_IRQ_IO_MAGIC 0xB8

/* HVC #6 status values (same-VM SGI injection). */
#define MURUS_IRQ_SGI_OK        0ULL
#define MURUS_IRQ_SGI_INVALID   (~0ULL)
#define MURUS_IRQ_SGI_NOT_READY (~0ULL - 1ULL)

struct murus_irq_hvc {
    uint32_t target_vcpu;
    uint32_t intid;
    uint64_t status;
};

struct murus_irq_info {
    uint32_t version;
    uint32_t vcpus;
    uint32_t early_ok;
    uint32_t reserved;
};

struct murus_irq_exchange {
    uint32_t target_vcpu;
    uint32_t send_intid;
    uint32_t recv_intid;
    uint32_t reserved;
    uint64_t send_status;
    uint32_t recv_count;
    uint32_t reserved2;
};

#define MURUS_IRQ_IOC_HVC      _IOWR(MURUS_IRQ_IO_MAGIC, 1, struct murus_irq_hvc)
#define MURUS_IRQ_IOC_INFO     _IOR(MURUS_IRQ_IO_MAGIC, 2, struct murus_irq_info)
#define MURUS_IRQ_IOC_PRIORITY _IO(MURUS_IRQ_IO_MAGIC, 3)
#define MURUS_IRQ_IOC_EXCHANGE _IOWR(MURUS_IRQ_IO_MAGIC, 4, struct murus_irq_exchange)
#define MURUS_IRQ_IOC_RESET    _IO(MURUS_IRQ_IO_MAGIC, 5)
#define MURUS_IRQ_IOC_GROUP1   _IO(MURUS_IRQ_IO_MAGIC, 6)

#endif
