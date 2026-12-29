/* Passive PPPoS diagnostics. Only the main thread decodes captured reads. */
#ifndef PPP_TRACE_H
#define PPP_TRACE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    bool synced, escaped;
    uint8_t header[8]; /* ff 03 c0 21, code, ID, length */
    size_t decoded;
    uint16_t fcs;
} ppp_trace_t;

static void trace_frame(FILE *out, const char *dir, const ppp_trace_t *p)
{
    const char *status = p->escaped ? "ABORT" :
                         p->decoded < 4 ? "SHORT" :
                         p->fcs == 0xf0b8 ? "OK" : "BAD";
    const uint8_t *h = p->header;
    if (p->decoded >= 8 && memcmp(h, "\xff\x03\xc0\x21", 4) == 0) {
        unsigned length = ((unsigned)h[6] << 8) | h[7];
        /* LCP Length excludes address, control, protocol and FCS-16. */
        unsigned minimum = 4 + length + 2;
        fprintf(out, "[PPP %s] LCP code=%02x id=%02x decoded=%zu min=%u FCS=%s%s\n",
                dir, h[4], h[5], p->decoded, minimum, status,
                p->decoded < minimum ? " TRUNCATED" : "");
    } else {
        fprintf(out, "[PPP %s] decoded=%zu FCS=%s\n", dir, p->decoded, status);
    }
}

static void trace_read(FILE *out, const char *dir, ppp_trace_t *p,
                       const uint8_t *buf, size_t len)
{
    static const char digits[] = "0123456789abcdef";
    char hex[64 * 3 + 1] = {0};
    for (size_t i = 0; i < len && i < 64; ++i) {
        hex[3*i] = ' ';
        hex[3*i+1] = digits[buf[i] >> 4];
        hex[3*i+2] = digits[buf[i] & 15];
    }
    fprintf(out, "[%s %zu B]%s%s\n", dir, len, hex, len > 64 ? " ..." : "");

    /* RFC 1662: a flag can both close one frame and open the next.
     * Preserve escape and FCS state across reads, even past the hex preview. */
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = buf[i];
        if (b == 0x7e) {
            if (p->decoded || p->escaped) trace_frame(out, dir, p);
            *p = (ppp_trace_t){ .synced = true, .fcs = 0xffff };
            continue;
        }
        if (!p->synced) continue;
        if (p->escaped) {
            b ^= 0x20;
            p->escaped = false;
        } else if (b == 0x7d) {
            p->escaped = true;
            continue;
        }
        if (p->decoded < sizeof(p->header)) p->header[p->decoded] = b;
        ++p->decoded;
        p->fcs ^= b;
        for (int bit = 0; bit < 8; ++bit)
            p->fcs = (p->fcs >> 1) ^ ((p->fcs & 1) ? 0x8408 : 0);
    }
}

#endif
