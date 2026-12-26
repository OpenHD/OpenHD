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
    assert(valid == 1 && m.sysid == AIR_ID);
    if (count < 12 || count >= 20) assert(m.compid == COMPONENT);
    if (count == 0) assert(m.msgid == MAVLINK_MSG_ID_HEARTBEAT);
    else if (count == 1) {
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_VERSION_MESSAGE);
        const uint8_t version[] = {OHD_FIELDS};
        assert(!memcmp(_MAV_PAYLOAD(&m), version, sizeof version));
    } else if (count == 5) {
        mavlink_openhd_stats_monitor_mode_wifi_link_t l;
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_STATS_MONITOR_MODE_WIFI_LINK);
        mavlink_msg_openhd_stats_monitor_mode_wifi_link_decode(&m, &l);
        assert(l.curr_rate_kbits == 34509 && l.curr_tx_channel_w_mhz == 40 &&
               l.curr_tx_mcs_index == 10 && l.bitfield == 24);
    } else if (count == 6) {
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_STATS_MONITOR_MODE_WIFI_CARD);
    } else if (count == 7) {
        mavlink_openhd_stats_wb_video_air_t v;
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_STATS_WB_VIDEO_AIR);
        mavlink_msg_openhd_stats_wb_video_air_decode(&m, &v);
        assert(v.curr_measured_encoder_bitrate == 24000000 && v.curr_injected_pps == 2000);
    } else if (count == 8) {
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_STATS_TELEMETRY);
    } else if (count == 9) {
        mavlink_openhd_core_status_t core;
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_CORE_STATUS);
        mavlink_msg_openhd_core_status_decode(&m,&core);
        assert(core.cpu_temp == 65 && core.platform_type == 70 && core.operating_mode == 4);
    } else if (count == 10) {
        mavlink_openhd_power_status_t power;
        assert(m.msgid == MAVLINK_MSG_ID_OPENHD_POWER_STATUS);
        mavlink_msg_openhd_power_status_decode(&m,&power);
        assert(power.voltage_mv == 12345 && power.battery_percent == 255);
    } else if (count == 11) {
        mavlink_onboard_computer_status_t cpu;
        assert(m.msgid == MAVLINK_MSG_ID_ONBOARD_COMPUTER_STATUS);
        mavlink_msg_onboard_computer_status_decode(&m,&cpu);
        assert(cpu.ram_usage <= 100 && cpu.ram_total && cpu.temperature_board == 65);
    } else if (count >= 12 && count < 20) {
        mavlink_param_ext_value_t v;
        assert(m.msgid == MAVLINK_MSG_ID_PARAM_EXT_VALUE);
        mavlink_msg_param_ext_value_decode(&m,&v);
        int start = count < 16 ? 12 : count < 19 ? 16 : 19;
        assert(v.param_index == count - start);
        assert(v.param_count == (start == 12 ? 4 : start == 16 ? 3 : 1));
        assert(m.compid == (start == 12 ? COMPONENT : start == 16 ? 100 : 101));
    } else if (count == 20) {
        mavlink_timesync_t t;
        assert(m.msgid == MAVLINK_MSG_ID_TIMESYNC);
        mavlink_msg_timesync_decode(&m,&t);
        assert(t.ts1 == 24680 && t.target_system == 255 && t.target_component == 190);
    } else if (count >= 21) {
        assert(m.msgid == MAVLINK_MSG_ID_STATUSTEXT);
        mavlink_statustext_t info;
        mavlink_msg_statustext_decode(&m, &info);
        assert(info.severity == (count == 23 ? MAV_SEVERITY_INFO : MAV_SEVERITY_WARNING));
        assert(strstr(info.text, count == 23 ? "cleared" : "overheat"));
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

#include "refresh.h"
int openhd_test(void) {
    ascent_refresh s = ascent_start(UINT32_MAX - 100);
    for (unsigned i = 1; i <= 900; ++i) {
        int due = ascent_request_due(&s, UINT32_MAX - 100 + i * 1000 / 60, 15, 0);
        assert(due == (i % 300 == 0));
        if (due) s.frames = 0;
    }
    assert(!s.bootstrap_left);
    s = ascent_start(0);
    for (unsigned i = 1; i <= 400; ++i)
        assert(!ascent_request_due(&s, i, 400, 0));
    assert(ascent_request_due(&s, 401, 400, 0));
    s = ascent_start(0);
    for (unsigned i = 1; i <= 400; ++i)
        assert(!ascent_request_due(&s, i, 0, 0));
    assert(ascent_request_due(&s, 450, 0, 1));
    assert(ascent_request_due(&s, 5000, 0, 0));
    puts("PASS refresh cadence, bootstrap, forced IDR and timer wrap");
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
    assert(openhd_take_keyframe() && !openhd_take_keyframe());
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
    uint8_t width[] = {'P','4','0','1',3,0,6,'O','H','D',2,5,250};
    for (size_t i = 0; i < sizeof width; ++i) receive(width+i, 1, NULL);
    assert(take_width(1) == 5 && !take_width(1) && !max_mbps);
    receive(width, sizeof width, NULL);
    assert(!take_width(0) && !take_width(1));
    receive(width, sizeof width, NULL);
    width[11] = 4; width[12] = 251;
    receive(width, sizeof width, NULL);
    assert(take_width(1) == 4);
    width[11] = 5; // bad complement
    receive(width, sizeof width, NULL);
    assert(!take_width(1));
    for (int gear = 0; gear < 256; ++gear) {
        width[11] = gear;
        width[12] = 255 - gear;
        receive(width, sizeof width, NULL);
        assert(take_width(1) == (gear >= 2 && gear <= 5 ? gear : 0));
    }
    puts("PASS ArtLink split width commands, coalescing, disconnect and gear validation");
    encoded = 1500000;
    video_packets = 1000;
    report_stats(500, 10, 5, 34509, 14, 24156);
    assert(count == 9);
    send_system(6500,12345);
    assert(count == 12);
    uint8_t comps[] = {COMPONENT,100,101};
    for (unsigned i = 0; i < 3; ++i) {
        mavlink_msg_param_ext_request_list_pack(255,190,&request,AIR_ID,comps[i]);
        n = frame(buf,&request);
        receive(buf,n,NULL);
    }
    assert(count == 20);
    mavlink_msg_timesync_pack(255,190,&request,0,24680,0,0);
    n = frame(buf,&request);
    receive(buf,n,NULL);
    assert(count == 21);
    report_camera_heat(0, 0);
    report_camera_heat(1, 200);
    report_camera_heat(1, 400);
    assert(count == 22);
    report_camera_heat(1, 15200);
    report_camera_heat(0, 15400);
    report_camera_heat(0, 15600);
    assert(count == 24);
    puts("PASS camera thermal pause, reminder and recovery telemetry");
    puts("PASS Lite+ health, power, resources, client ping and three parameter lists");
    puts("PASS ArtLink link, card, video and telemetry MAVLink reports");
    puts("PASS split P401 bitrate caps, invalid values and AUTO");
    puts("PASS OpenHD " OHD_RELEASE " heartbeat, version, CRC, split and batched TIMESYNC");
    return 0;
}
