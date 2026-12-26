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

static void send_message(mavlink_message_t *msg) {
    uint8_t wire[MAVLINK_MAX_PACKET_LEN + 14];
    size_t n = frame(wire, msg);
    output(wire, n);
}

static uint32_t last_camera;
static int max_mbps;
static uint32_t last_cap;

static void set_cap(int mbps) {
    if (mbps != max_mbps) {
        max_mbps = mbps;
        radio_set_max_kbps(mbps * 1000);
    }
}

static int video_batch(const uint8_t *p, size_t n) {
    pthread_mutex_lock(&tx);
    int rc = output(p, n);
    pthread_mutex_unlock(&tx);
    return rc;
}

int openhd_video(const uint8_t *data, size_t size, const uint8_t *h) {
    if (!radio_connected()) return -1;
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

static void handle(const mavlink_message_t *msg) {
    if (msg->sysid != GROUND_ID || msg->compid != COMPONENT) return;
    if (msg->msgid == MAVLINK_MSG_ID_HEARTBEAT) {
        atomic_store(&shared.stream_pause, 0);
        return;
    }
    if (msg->msgid != MAVLINK_MSG_ID_TIMESYNC) return;
    mavlink_timesync_t sync;
    mavlink_msg_timesync_decode(msg, &sync);
    if (sync.tc1 || (sync.target_system && sync.target_system != AIR_ID) ||
        (sync.target_component && sync.target_component != COMPONENT)) return;
    atomic_store(&shared.stream_pause, 0);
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
                if (remaining == 1 && !memcmp(control, "OHD\1", 4) &&
                    control[4] <= 40 && (control[4] ^ control[5]) == 255) {
                    set_cap(control[4]);
                    last_cap = now;
                }
            } else if (mavlink_parse_char(1, b, &msg, &status)) handle(&msg);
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

static void *periodic(void *unused) {
    (void)unused;
    unsigned tick = 0;
    for (;;) {
        if (radio_connected()) announce(tick++ % 4 == 0);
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
