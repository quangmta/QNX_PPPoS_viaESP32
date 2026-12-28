#ifndef BRIDGE_SPI_FRAME_H
#define BRIDGE_SPI_FRAME_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* One CS assertion = one slot in each direction. All-zero slot = idle.
 * Wire order: 'S', 'P', length LE, payload, CRC16 LE, zero padding.
 * Payload is a fragment of the escaped PPP stream, not an IP packet. */
enum { SLOT_BYTES = 1024, SLOT_HEADER = 4, SLOT_MAX = SLOT_BYTES - 6 };

static inline uint16_t slot_crc(const uint8_t *p, size_t n)
{
    /* CRC-16/CCITT-FALSE, poly 0x1021, initial 0xffff. */
    static const uint16_t tab[16] = {
        0, 0x1021, 0x2042, 0x3063, 0x4084, 0x50a5, 0x60c6, 0x70e7,
        0x8108, 0x9129, 0xa14a, 0xb16b, 0xc18c, 0xd1ad, 0xe1ce, 0xf1ef
    };
    uint16_t crc = 0xffff;
    while (n--) {
        crc ^= (uint16_t)*p++ << 8;
        crc = (uint16_t)((crc << 4) ^ tab[crc >> 12]);
        crc = (uint16_t)((crc << 4) ^ tab[crc >> 12]);
    }
    return crc;
}

/* Caller fills payload at offset SLOT_HEADER before calling. */
static inline int slot_seal(uint8_t *p, size_t n)
{
    if (n > SLOT_MAX) return -1;
    if (!n) {
        memset(p, 0, SLOT_BYTES);
        return 0;
    }
    p[0] = 'S';
    p[1] = 'P';
    p[2] = (uint8_t)n;
    p[3] = (uint8_t)(n >> 8);
    size_t end = SLOT_HEADER + n;
    uint16_t crc = slot_crc(p, end);
    p[end] = (uint8_t)crc;
    p[end + 1] = (uint8_t)(crc >> 8);
    memset(p + end + 2, 0, SLOT_BYTES - end - 2);
    return 0;
}

static inline int slot_decode(const uint8_t *p)
{
    if (!(p[0] | p[1] | p[2] | p[3])) {
        for (size_t i = SLOT_HEADER; i < SLOT_BYTES; i++)
            if (p[i]) return -1;
        return 0;
    }
    unsigned n = p[2] | (unsigned)p[3] << 8;
    if (p[0] != 'S' || p[1] != 'P' || !n || n > SLOT_MAX) return -1;
    unsigned end = SLOT_HEADER + n;
    if (slot_crc(p, end) != (p[end] | (unsigned)p[end + 1] << 8)) return -1;
    return (int)n;
}
#endif
