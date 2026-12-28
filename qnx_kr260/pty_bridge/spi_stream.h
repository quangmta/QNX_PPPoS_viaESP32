#ifndef SPI_STREAM_H
#define SPI_STREAM_H

#include "pl_spi.h"

/* One reader, one writer. The dispatch thread owns both directions.
 * Never pop a second RX slot while the first has unread bytes. */
typedef struct {
    volatile uint32_t *regs;
    uint8_t rx[SLOT_MAX];
    size_t pos, end;
    uint64_t bad_slots;
} spi_stream_t;

static inline size_t spi_peek(spi_stream_t *s, size_t limit)
{
    if (!limit) return 0;
    if (s->pos == s->end) {
        int n = pl_receive(s->regs, s->rx);
        if (n < 0) ++s->bad_slots;
        if (n <= 0) return 0;
        s->pos = 0;
        s->end = (size_t)n;
    }
    size_t left = s->end - s->pos;
    return left < limit ? left : limit;
}

/* A level IRQ also fires if a condition became true before we armed it.
 * Flush the AXI write before unmasking the interrupt at the GIC. */
static inline void spi_arm(spi_stream_t *s, int wait_read, int wait_write)
{
    s->regs[PL_IRQ_ENABLE / 4] = (wait_read ? PL_HAS_RX : 0) |
                                 (wait_write ? PL_CAN_TX : 0);
    pl_barrier();
    (void)s->regs[PL_IRQ_ENABLE / 4];
    pl_barrier();
}

#endif
