// Run before hardware initialization under qemu-arm.
#include <assert.h>
static int count;
static int capture(const uint8_t *p, size_t n) {
    assert(n >= 14 && p[0] == 0xab && p[n-1] == 0xbc);
    assert(p[1] + (256u * p[2]) == n - 7 && !p[3] && !p[4]);
    assert((p[0] ^ p[1] ^ p[2] ^ p[5]) == 255);
    assert(!memcmp(p+6, "P401\1", 5) && 256u*p[11]+p[12] == n-14);
    mavlink_message_t m;
    mavlink_status_t status;
    int valid = 0;
    for (size_t i = 13; i < n-1; ++i)
        valid += mavlink_parse_char(2, p[i], &m, &status);
    assert(valid == 1 && m.sysid == AIR_ID && m.compid == COMPONENT);
    if (count == 0) assert(m.msgid == MAVLINK_MSG_ID_HEARTBEAT);
    else if (count == 1) {
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_VERSION_MESSAGE);
        const uint8_t version[] = {OHD_FIELDS};
        assert(!memcmp(_MAV_PAYLOAD(&m), version, sizeof version));
    } else {
        assert(m.msgid == MAVLINK_MSG_ID_TIMESYNC);
        mavlink_timesync_t s;
        mavlink_msg_timesync_decode(&m, &s);
        assert(s.tc1 > 0 && s.ts1 == 123456 && s.target_system == GROUND_ID &&
               s.target_component == COMPONENT);
    }
    ++count;
    return 0;
}

int openhd_test(void) {
    atomic_store(&shared.stream_pause, 1);
    output = capture;
    announce(1);
    assert(count == 2);
    mavlink_message_t request;
    uint8_t buf[2*(MAVLINK_MAX_PACKET_LEN + 14)];
    mavlink_msg_timesync_pack(GROUND_ID, COMPONENT, &request, 0, 123456, AIR_ID, COMPONENT);
    size_t n = frame(buf, &request);
    buf[n-2] ^= 1;
    receive(buf, n, NULL);
    assert(count == 2 && atomic_load(&shared.stream_pause));
    buf[n-2] ^= 1;
    memcpy(buf+n, buf, n);
    for (size_t i = 0; i < n; ++i) receive(buf+i, 1, NULL);
    receive(buf, n*2, NULL);
    assert(count == 5 && !atomic_load(&shared.stream_pause));
    uint8_t cap[] = {'P','4','0','1',3,0,6,'O','H','D',1,20,235};
    for (size_t i = 0; i < sizeof cap; ++i) receive(cap+i, 1, NULL);
    assert(max_mbps == 20);
    cap[11] = 30; // corrupt complement
    receive(cap, sizeof cap, NULL);
    assert(max_mbps == 20);
    cap[11] = 41; cap[12] = 214;
    receive(cap, sizeof cap, NULL);
    assert(max_mbps == 20);
    cap[11] = 0; cap[12] = 255;
    receive(cap, sizeof cap, NULL);
    assert(!max_mbps);
    puts("PASS split P401 bitrate caps, invalid values and AUTO");
    puts("PASS OpenHD " OHD_RELEASE " heartbeat, version, CRC, split and batched TIMESYNC");
    return 0;
}
