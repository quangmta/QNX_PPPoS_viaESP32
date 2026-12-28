#ifndef PL_SPI_H
#define PL_SPI_H

#include "../../shared/spi_frame.h"

/* Replace this example with the PS physical base in Vivado Address Editor. */
#define PL_SPI_AXI_BASE 0xA0000000ULL
/* Example for pl_ps_irq0[0]. Verify the interrupt vector in the QNX BSP. */
#define PL_SPI_IRQ 121
#define PL_SPI_PATH "/dev/fifo_spi"
#define PL_IRQ_CAPABLE UINT32_C(0x80000000)

/* QNX AArch64 little-endian. Each aperture is stable until POP/PUSH.
 * One RX reader, one TX writer. No byte accesses to the AXI slave. */
enum {
    PL_MAP_SIZE = 4096, PL_ID = 0x53504931,
    PL_STATUS = 0x04, PL_POP = 0x08, PL_PUSH = 0x0c, PL_ERRORS = 0x10,
    PL_IRQ_ENABLE = 0x14,
    PL_RX = 0x400, PL_TX = 0x800, PL_HAS_RX = 1, PL_CAN_TX = 2
};

_Static_assert(PL_SPI_AXI_BASE > 0 && PL_SPI_AXI_BASE <= INT64_MAX &&
               PL_SPI_AXI_BASE % PL_MAP_SIZE == 0,
               "PL_SPI_AXI_BASE must be a nonzero, 4 KiB aligned physical address");

static inline void pl_barrier(void)
{
#ifdef __aarch64__
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* 0 if empty, -1 if an invalid slot was discarded, otherwise payload length. */
static inline int pl_receive(volatile uint32_t *regs, uint8_t *dst)
{
    if (!(regs[PL_STATUS / 4] & PL_HAS_RX)) return 0;
    pl_barrier();
    uint32_t words[SLOT_BYTES / 4];
    for (unsigned i = 0; i < SLOT_BYTES / 4; ++i)
        words[i] = regs[PL_RX / 4 + i];
    pl_barrier();
    regs[PL_POP / 4] = 1;
    pl_barrier();
    const uint8_t *slot = (const uint8_t *)words;
    int n = slot_decode(slot);
    if (n <= 0) return -1;
    memcpy(dst, slot + SLOT_HEADER, (size_t)n);
    return n;
}

/* 0 means backpressure. Caller retains the unsent suffix. */
static inline int pl_send(volatile uint32_t *regs, const uint8_t *src, size_t n)
{
    if (!n || !(regs[PL_STATUS / 4] & PL_CAN_TX)) return 0;
    pl_barrier();
    if (n > SLOT_MAX) n = SLOT_MAX;
    uint32_t words[SLOT_BYTES / 4];
    uint8_t *slot = (uint8_t *)words;
    memcpy(slot + SLOT_HEADER, src, n);
    slot_seal(slot, n);
    for (unsigned i = 0; i < SLOT_BYTES / 4; ++i)
        regs[PL_TX / 4 + i] = words[i];
    pl_barrier();
    regs[PL_PUSH / 4] = 1;
    pl_barrier();
    return (int)n;
}
#endif
