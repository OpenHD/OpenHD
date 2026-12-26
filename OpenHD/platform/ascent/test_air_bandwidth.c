// Exercise the patched Kestrel TX controller without a radio or camera.
#include "radio/internal.h"
#include <assert.h>
#include <stdio.h>

atomic_int r_bw_cur = 2;
volatile int r_bw_prev = -1, r_mcs = 10, r_connected = 1, r_max_kbps;
volatile uint64_t r_bw_at;
static int calls, last, error;

int r_set(uint16_t id, const void *input, uint32_t length) {
    const uint8_t *cmd = input;
    assert(id == 22 && length == 3 && cmd[0] == 0 && cmd[1] == 0);
    calls++;
    last = cmd[2];
    return error;
}

int main(void) {
    assert(!radio_bw40_enabled());
    error = -7;
    radio_bandwidth_request(5);
    assert(calls == 1 && last == 5 && r_bw_cur == 2 && r_bw_prev == -1);
    error = 0;
    radio_bandwidth_request(5);
    assert(calls == 2 && last == 5 && r_bw_cur == 2 && r_bw_prev == 2);
    // Receiving an acknowledgement does not update the measured gear.
    r_bw_cur = 5;  // simulated TX bandwidth event
    r_connected = 0;
    r_bw_tick(r_bw_at + 2999);
    assert(calls == 2);
    r_bw_tick(r_bw_at + 3000);
    assert(calls == 3 && last == 2 && r_bw_prev == -1);
    r_bw_cur = 2;
    r_connected = 1;
    radio_bandwidth_request(4);
    assert(calls == 4 && last == 4);
    r_bw_cur = 4;
    r_bw_tick(r_bw_at + 3000);
    r_bw_tick(r_bw_at + 120000);
    assert(calls == 4 && r_bw_cur == 4 && r_bw_prev == -1);
    puts("PASS TX direction, early rejection, event confirmation and lost-link rollback");
}
