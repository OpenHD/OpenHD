// OpenHD Ascent Lite+ telemetry target. One receiver and one periodic sender.
// Port 3 is shared by P401 records inside the Artosyn SDK datagram envelope.
#include "release.h"
#include "hevc.h"
#include "kestrel_air.h"
#include "app/state.h"
#include "video/video.h"
#include "common/clock.h"
#include "radio/radio.h"
#include <openhd/mavlink.h>
#include "ohd_wire.h"
#include <arlink.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define COMPONENT MAV_COMP_ID_ONBOARD_COMPUTER
static pthread_mutex_t tx = PTHREAD_MUTEX_INITIALIZER;
static int (*output)(const uint8_t *, size_t);

static void write_result(int fd, uint32_t len, int32_t taken, uint64_t ns, void *user) {
    (void)fd;
    (void)user;
    static unsigned errors;
    if (taken <= 0 && errors++ % 32 == 0)
        fprintf(stderr, "OpenHD: port 3 write size=%u status=%d elapsed_us=%u\n",
                len, taken, (unsigned)(ns / 1000));
}

static int write_radio(const uint8_t *p, size_t n) {
    return bbc_write_async(&radio_video, p, n, 1, 100);
}

static size_t frame(uint8_t *p, const mavlink_message_t *msg) {
    uint16_t n = mavlink_msg_to_send_buffer(p + 13, msg);
    unsigned len = n + 7;
    p[0] = 0xab;
    p[1] = len;
    p[2] = len >> 8;
    p[3] = p[4] = 0;
    p[5] = 0xff ^ p[0] ^ p[1] ^ p[2];
    memcpy(p + 6, "P401", 4);
    p[10] = 1;
    p[11] = n >> 8;
    p[12] = n;
    p[13 + n] = 0xbc;
    return n + 14;
}

// Sender counters are protected by tx. Only the radio reader writes RX.
static uint32_t encoded, injected, video_packets, tele_bytes, tele_packets;
static atomic_uint rx_bytes, rx_packets, write_errors;

static void send_message(mavlink_message_t *msg) {
    uint8_t wire[MAVLINK_MAX_PACKET_LEN + 14];
    size_t n = frame(wire, msg);
    if (output(wire, n) == 0) {
        tele_bytes += n - 14;
        ++tele_packets;
    } else ++write_errors;
}

static uint32_t last_camera;
static int max_mbps;
static uint32_t last_cap;

// P401 type 2 asks for the AP video TX gear, not a bitrate. The radio
// timer drains this mailbox so the SDK receive callback never waits for
// an ioctl on the same connection. Coalesce successive menu updates.
static atomic_int pending_width;
static int take_width(int connected) {
    int gear = atomic_exchange(&pending_width, 0);
    return connected ? gear : 0;
}

void openhd_width_tick(int connected) {
    int gear = take_width(connected);
    if (gear) radio_bandwidth_request(gear);
}

static void set_cap(int mbps) {
    if (mbps != max_mbps) {
        max_mbps = mbps;
        radio_set_max_kbps(mbps * 1000);
    }
}

static int video_batch(const uint8_t *p, size_t n) {
    pthread_mutex_lock(&tx);
    int rc = output(p, n);
    if (!rc) {
        // Count RTP records, not the SDK envelopes which batch them.
        for (size_t i = 6; i + 7 < n; ) {
            unsigned len = 256u * p[i+5] + p[i+6];
            if (i + 7 + len >= n) break;
            injected += len;
            ++video_packets;
            i += 7 + len;
        }
    } else ++write_errors;
    pthread_mutex_unlock(&tx);
    return rc;
}

int openhd_video(const uint8_t *data, size_t size, const uint8_t *h) {
    if (!radio_connected()) return -1;
    pthread_mutex_lock(&tx);
    encoded += size;
    pthread_mutex_unlock(&tx);
    uint64_t pts;
    memcpy(&pts, h + KA_H_PTS, sizeof pts);
    uint32_t now = mono_ms32();
    if (!last_camera || now - last_camera >= 1000) {
        uint16_t w, height;
        memcpy(&w, h + KA_H_WIDTH, 2);
        memcpy(&height, h + KA_H_HEIGHT, 2);
        mavlink_message_t m;
        pthread_mutex_lock(&tx);
        mavlink_msg_openhd_camera_status_air_pack(AIR_ID, MAV_COMP_ID_CAMERA, &m,
            0, 1, 1, 0, 1, video_kbps(), 0, w, height, h[KA_H_FPS], 0, 0, 0);
        send_message(&m);
        pthread_mutex_unlock(&tx);
        last_camera = now;
    }
    return hevc_slice(data, size, pts, h[KA_H_SLICE] & KA_SLICE_LAST, video_batch);
}

// The radio stays up when Kestrel stops an overheated camera. Report the
// actual protection state, including to a ground that joined during a pause.
static void report_camera_heat(int hot, uint32_t now) {
    static int paused;
    static uint32_t last;
    if (paused == hot && (!hot || now - last < 15000)) return;
    paused = hot;
    last = now;
    mavlink_statustext_t status = {
        .severity = hot ? MAV_SEVERITY_WARNING : MAV_SEVERITY_INFO
    };
    snprintf(status.text, sizeof status.text, "%s",
             hot ? "Lite+ camera paused: overheat. Check cooling."
                 : "Lite+ camera thermal pause cleared.");
    mavlink_message_t m;
    pthread_mutex_lock(&tx);
    mavlink_msg_statustext_encode(AIR_ID, COMPONENT, &m, &status);
    send_message(&m);
    pthread_mutex_unlock(&tx);
}

static void announce(int version) {
    mavlink_message_t m;
    pthread_mutex_lock(&tx);
    ohd_heartbeat(AIR_ID, COMPONENT, &m, MAV_TYPE_GENERIC);
    send_message(&m);
    if (version) {
        mavlink_msg_openhd_version_message_pack(AIR_ID, COMPONENT, &m, OHD_FIELDS);
        send_message(&m);
    }
    pthread_mutex_unlock(&tx);
}

// Only the encoder thread touches VENC. Coalesce renewed ground contact.
static atomic_int keyframe_pending;
int openhd_take_keyframe(void) {
    return atomic_exchange(&keyframe_pending, 0);
}

static void ground_seen(void) {
    static uint32_t last;
    uint32_t now = mono_ms32();
    if (!last || now - last > 3000) atomic_store(&keyframe_pending, 1);
    last = now;
    atomic_store(&shared.stream_pause, 0);
}

#include "status.inc"

static void handle(const mavlink_message_t *msg) {
    const int ground = msg->sysid == GROUND_ID && msg->compid == COMPONENT;
    const int client = msg->compid == MAV_COMP_ID_MISSIONPLANNER && msg->sysid != AIR_ID;
    if (!ground && !client) return;
    if (msg->msgid != MAVLINK_MSG_ID_TIMESYNC && params(msg)) return;
    if (msg->msgid == MAVLINK_MSG_ID_HEARTBEAT) {
        ground_seen();
        return;
    }
    if (msg->msgid != MAVLINK_MSG_ID_TIMESYNC) return;
    mavlink_timesync_t sync;
    mavlink_msg_timesync_decode(msg, &sync);
    if (sync.tc1 || (sync.target_system && sync.target_system != AIR_ID) ||
        (sync.target_component && sync.target_component != COMPONENT)) return;
    ground_seen();
    mavlink_message_t reply;
    pthread_mutex_lock(&tx);
    ohd_timesync_reply(AIR_ID, COMPONENT, &reply, msg, mono_us() * 1000, sync.ts1);
    send_message(&reply);
    pthread_mutex_unlock(&tx);
}

// Datagram boundaries need not match SDIO reads. Resync on P401 and accept
// only telemetry payloads containing complete CRC-checked MAVLink messages.
static void receive(const uint8_t *p, uint32_t n, void *arg) {
    (void)arg;
    static uint8_t header[7];
    static unsigned used, remaining;
    static uint8_t control[6];
    static int is_control;
    static uint32_t last;
    mavlink_message_t msg;
    mavlink_status_t status;
    uint32_t now = mono_ms32();
    // A replacement ground without cap support must not inherit a stale cap.
    if (max_mbps && now - last_cap > 10000) set_cap(0);
    if (now - last > 1000) used = remaining = 0;
    last = now;
    while (n--) {
        uint8_t b = *p++;
        if (remaining) {
            if (is_control) {
                control[sizeof control - remaining] = b;
                if (remaining == 1 && !memcmp(control, "OHD", 3) &&
                    (control[4] ^ control[5]) == 255) {
                    if (control[3] == 1 && control[4] <= 40) {
                        set_cap(control[4]);
                        last_cap = now;
                    } else if (control[3] == 2 && control[4] >= 2 && control[4] <= 5) {
                        atomic_store(&pending_width, control[4]);
                    }
                }
            } else if (mavlink_parse_char(1, b, &msg, &status)) {
                rx_bytes += mavlink_msg_get_send_buffer_length(&msg);
                ++rx_packets;
                handle(&msg);
            }
            --remaining;
            continue;
        }
        if ((used < 4 && b != "P401"[used]) || (used == 4 && b != 1 && b != 3)) {
            used = b == 'P';
            continue;
        }
        header[used++] = b;
        if (used == sizeof header) {
            used = 0;
            remaining = (header[5] << 8) | header[6];
            is_control = header[4] == 3;
            if (remaining > 16384 || (is_control && remaining != sizeof control)) remaining = 0;
            mavlink_reset_channel_status(1);
        }
    }
}

extern atomic_int r_bw_cur; // Kestrel's BB bandwidth event, gears 0..5
static uint32_t per_second(uint32_t count, uint32_t ms) {
    return (uint64_t)count * 1000 / ms;
}

static void put16le(uint8_t *b, uint16_t value) {
    b[0] = value;
    b[1] = value >> 8;
}
static void put32le(uint8_t *b, uint32_t value) {
    put16le(b, value);
    put16le(b+2, value >> 16);
}
static void report_stats(uint32_t ms, int mcs, int gear, int capacity,
                         int power, int target) {
    static uint32_t sent, received;
    mavlink_message_t msg;
    pthread_mutex_lock(&tx);
    unsigned bytes = atomic_exchange(&rx_bytes, 0);
    unsigned packets = atomic_exchange(&rx_packets, 0);
    received += packets;
    sent += video_packets + tele_packets;
    // OHL1 independent radio status, also consumed by the Ground width tracker.
    mavlink_data96_t status = {.type = 0x41, .len = 96, .data = {'O','H','L','1',16,0x18}};
    uint8_t *b = status.data;
    b[6] = gear >= 2 && gear <= 5 ? 5 << (gear - 2) : 0;
    b[7] = mcs >= 0 && mcs < 255 ? mcs : 255;
    put16le(b+10, capacity > 0 && capacity <= 65535 ? capacity : 0);
    put32le(b+12, per_second((injected + tele_bytes) * 8, ms));
    put32le(b+16, per_second(bytes * 8, ms));
    put16le(b+20, per_second(video_packets + tele_packets, ms));
    put16le(b+22, per_second(packets, ms));
    put32le(b+24, atomic_load(&write_errors));
    b[28] = b[39] = b[65] = 255;
    b[36] = 129;
    b[37] = b[38] = 128;
    put16le(b+40, power);
    put32le(b+44, received);
    put32le(b+48, sent);
    put32le(b+52, per_second(tele_bytes * 8, ms));
    put32le(b+56, per_second(bytes * 8, ms));
    put16le(b+60, per_second(tele_packets, ms));
    put16le(b+62, per_second(packets, ms));
    b[64] = b[72] = 1;
    put16le(b+74, target > 32767 ? 32767 : target);
    put32le(b+76, per_second(encoded * 8, ms));
    put32le(b+80, per_second(injected * 8, ms));
    put32le(b+84, per_second(video_packets, ms));
    encoded = injected = video_packets = tele_bytes = tele_packets = 0;
    mavlink_msg_data96_encode(AIR_ID, COMPONENT, &msg, &status);
    send_message(&msg);
    pthread_mutex_unlock(&tx);
}

static void *periodic(void *unused) {
    (void)unused;
    unsigned tick = 0;
    uint32_t last = mono_ms32();
    for (;;) {
        if (radio_connected()) {
            uint32_t now = mono_ms32();
            if (now != last) {
                report_stats(now - last, radio_mcs(), r_bw_cur, radio_throughput(),
                             radio_tx_dbm(), video_kbps());
                last = now;
            }
            if (tick % 2 == 0) send_system(atomic_load(&shared.cpu_temp_x100), radio_batt_mv());
            report_camera_heat(atomic_load(&shared.camera_hot), now);
            announce(tick++ % 4 == 0);
        }
        else tick = 0;
        usleep(500000);
    }
    return NULL;
}

int openhd_start(void) {
    pthread_t thread;
    output = write_radio;
    arlink_socket_on_write(radio_video.fd, write_result, NULL);
    bbc_set_rx(&radio_video, receive, NULL);
    if (pthread_create(&thread, NULL, periodic, NULL)) return -1;
    pthread_detach(thread);
    puts("OpenHD " OHD_RELEASE " ArtLink telemetry");
    return 0;
}

#include "endpoint_test.inc"
