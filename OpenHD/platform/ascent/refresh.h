// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>

// Match RockchipMppStream. VENC supplies the first IDR when the channel
// starts. Count complete pictures, never SDK reads, slices or RTP packets.
typedef struct {
    uint32_t bootstrap_ms;
    unsigned bootstrap_left;
    unsigned frames;
} ascent_refresh;

static inline ascent_refresh ascent_start(uint32_t now) {
    return (ascent_refresh){now, 2, 0};
}

// Called after the last slice. A successful request targets the next picture.
static inline int ascent_request_due(ascent_refresh *s, uint32_t now,
                                     unsigned sweep, int force) {
    unsigned period = sweep >= 300 ? sweep + 1 : 300;
    ++s->frames;
    if (s->bootstrap_left && now - s->bootstrap_ms >= 5000) {
        --s->bootstrap_left;
        s->bootstrap_ms = now;
        force = 1;
    }
    return force || (sweep && s->frames >= period);
}
