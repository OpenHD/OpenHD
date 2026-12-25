// SPDX-License-Identifier: GPL-3.0-only
// One encoder sender thread. Each SDK datagram holds complete P401 records.
// RFC 7798 single NAL and FU payloads, with no decoding order numbers.
#include "hevc.h"
#include <arpa/inet.h>
#include <string.h>

enum { PAYLOAD = 1200, PREFIX = 6, RECORD = 7, RTP = 12 };
static uint8_t batch[16384];
static size_t used;
static uint16_t seq;

static int flush(batch_writer emit) {
    if (used == PREFIX) return 0;
    size_t n = used - PREFIX;
    batch[0] = 0xab;
    batch[1] = n;
    batch[2] = n >> 8;
    batch[3] = batch[4] = 0;
    batch[5] = 0xff ^ batch[0] ^ batch[1] ^ batch[2];
    batch[used++] = 0xbc;
    int rc = emit(batch, used);
    used = PREFIX;
    return rc;
}

static int nal(const uint8_t *p, size_t n, uint32_t timestamp, int last,
               batch_writer emit) {
    if (n < 2) return -1;
    int fu = n > PAYLOAD;
    const uint8_t *header = p;
    if (fu) { p += 2; n -= 2; }
    int first = 1;
    while (n) {
        size_t limit = fu ? PAYLOAD - 3 : PAYLOAD;
        size_t take = n < limit ? n : limit;
        size_t size = RTP + take + (fu ? 3 : 0);
        if (used + RECORD + size + 1 > sizeof(batch) && flush(emit)) return -1;
        uint8_t *r = batch + used;
        memcpy(r, "P401\2", 5);
        r[5] = size >> 8;
        r[6] = size;
        r += RECORD;
        r[0] = 0x80;
        r[1] = 96 | (last && take == n ? 0x80 : 0);
        uint16_t s = htons(seq++);
        memcpy(r + 2, &s, 2);
        memcpy(r + 4, &timestamp, 4);
        memcpy(r + 8, "OHD1", 4);
        r += RTP;
        if (fu) {
            *r++ = (header[0] & 0x81) | (49 << 1);
            *r++ = header[1];
            *r++ = ((header[0] >> 1) & 63) | (first ? 128 : 0) | (take == n ? 64 : 0);
        }
        memcpy(r, p, take);
        used += RECORD + size;
        first = 0;
        p += take;
        n -= take;
    }
    return 0;
}

int hevc_slice(const uint8_t *p, size_t n, uint64_t pts_us, int last,
               batch_writer emit) {
    uint32_t timestamp = htonl((uint32_t)(pts_us * 9 / 100));
    used = PREFIX;
    size_t start = 0;
    for (size_t i = 2; i < n; ++i) {
        if (p[i] != 1 || p[i-1] || p[i-2]) continue;
        size_t end = i - 2;
        while (end > start && !p[end-1]) --end;
        if (end > start && nal(p + start, end - start, timestamp, 0, emit)) return -1;
        start = i + 1;
        i += 2;
    }
    if (nal(p + start, n - start, timestamp, last, emit)) return -1;
    return flush(emit);
}
