/* Host test of the exact frame codec and MMIO routines used by both endpoints. */
#include <assert.h>
#include <stdio.h>
#include "../qnx_kr260/pty_bridge/spi_stream.h"

static void test_irq_stream(void)
{
    uint32_t regs[PL_MAP_SIZE / 4] = {0};
    spi_stream_t s = { .regs = regs };
    const uint8_t data[] = {0x7e, 0, 0x7d, 0xff, 0x7e};
    regs[PL_STATUS/4] = PL_IRQ_CAPABLE;
    assert(!spi_peek(&s, SLOT_MAX));
    assert(!pl_send(regs, data, sizeof(data)));
    spi_arm(&s, 1, 1);
    assert(regs[PL_IRQ_ENABLE/4] == (PL_HAS_RX | PL_CAN_TX));
    regs[PL_STATUS/4] |= PL_CAN_TX;
    assert(pl_send(regs, data, sizeof(data)) == (int)sizeof(data));
    spi_arm(&s, 1, 0);
    assert(regs[PL_IRQ_ENABLE/4] == PL_HAS_RX);
    memcpy(regs + PL_RX/4, regs + PL_TX/4, SLOT_BYTES);
    regs[PL_STATUS/4] |= PL_HAS_RX;
    assert(!spi_peek(&s, 0) && !regs[PL_POP/4]);
    assert(spi_peek(&s, 2) == 2 && regs[PL_POP/4]);
    assert(!memcmp(s.rx + s.pos, data, 2));
    s.pos += 2;
    regs[PL_POP/4] = 0;
    regs[PL_RX/4 + 1] ^= 1;
    assert(spi_peek(&s, SLOT_MAX) == 3 && !regs[PL_POP/4]);
    assert(!memcmp(s.rx + s.pos, data + 2, 3));
    s.pos += 3;
    assert(!spi_peek(&s, SLOT_MAX) && regs[PL_POP/4] && s.bad_slots == 1);
    spi_arm(&s, 0, 1);
    assert(regs[PL_IRQ_ENABLE/4] == PL_CAN_TX);
    spi_arm(&s, 0, 0);
    assert(!regs[PL_IRQ_ENABLE/4]);
}

int main(void)
{
    uint32_t regs[PL_MAP_SIZE / 4] = {0};
    uint8_t src[SLOT_BYTES], dst[SLOT_BYTES], slot[SLOT_BYTES];
    assert(slot_crc((const uint8_t *)"123456789", 9) == 0x29b1);
    for (int i = 0; i < SLOT_BYTES; ++i) src[i] = (uint8_t)(i * 37);
    assert(slot_seal(slot, 0) == 0 && slot_decode(slot) == 0);
    assert(slot_seal(slot, SLOT_MAX + 1) < 0);
    assert(pl_send(regs, src, sizeof(src)) == 0);
    assert(!regs[PL_PUSH/4] && pl_receive(regs, dst) == 0 && !regs[PL_POP/4]);
    for (int n = 1; n <= SLOT_BYTES; ++n) {
        int count = n > SLOT_MAX ? SLOT_MAX : n;
        regs[PL_STATUS/4] = PL_CAN_TX | PL_HAS_RX;
        regs[PL_PUSH/4] = regs[PL_POP/4] = 0;
        assert(pl_send(regs, src, n) == count);
        assert(regs[PL_PUSH/4] == 1);
        memcpy(slot, regs + PL_TX/4, SLOT_BYTES);
        assert(slot[0] == 'S' && slot[1] == 'P');
        assert(slot_decode(slot) == count);
        for (int i = count + 6; i < SLOT_BYTES; ++i) assert(slot[i] == 0);
        memcpy(regs + PL_RX/4, slot, SLOT_BYTES);
        assert(pl_receive(regs, dst) == count && regs[PL_POP/4] == 1);
        assert(memcmp(src, dst, count) == 0);
        regs[PL_POP/4] = 0;
        regs[PL_RX/4 + 1] ^= 1;
        assert(pl_receive(regs, dst) < 0 && regs[PL_POP/4] == 1);
    }
    slot[2] = slot[3] = 255;
    assert(slot_decode(slot) < 0);
    test_irq_stream();
    puts("PASS CRC, framing, MMIO, flow control, partial reads and IRQ mask");
    return 0;
}
