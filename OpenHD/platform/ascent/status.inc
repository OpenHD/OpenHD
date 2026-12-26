// SPDX-License-Identifier: GPL-3.0-only
// This target is the single-camera Ascent Lite+ 472.
#include <sys/statvfs.h>
#include <limits.h>
#define ASCENT_LITE_PLUS 70

static uint8_t cpu_load(void) {
    static uint64_t prev_total, prev_idle;
    unsigned long long user, nice, sys, idle, wait, irq, soft, steal;
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return UINT8_MAX;
    int n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &user, &nice, &sys, &idle, &wait, &irq, &soft, &steal);
    fclose(f);
    if (n != 8) return UINT8_MAX;
    uint64_t total = user + nice + sys + idle + wait + irq + soft + steal;
    uint64_t dt = total - prev_total, di = idle + wait - prev_idle;
    int valid = prev_total && total > prev_total && di <= dt;
    prev_idle = idle + wait;
    prev_total = total;
    return valid ? (dt - di) * 100 / dt : UINT8_MAX;
}

static void memory_sample(mavlink_onboard_computer_status_t *out) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;
    char line[128];
    unsigned total = 0, available = 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %u", &total) == 1) continue;
        if (sscanf(line, "MemAvailable: %u", &available) == 1) break;
    }
    fclose(f);
    // OpenHD's existing consumer expects KiB and percent.
    if (total && available <= total && available) {
        out->ram_total = total;
        out->ram_usage = (uint64_t)(total - available) * 100 / total;
    }
}

static void send_system(int temp_x100, int mv) {
    int temp = temp_x100 > 0 && temp_x100 < 12700 ? temp_x100 / 100 : -1;
    mavlink_openhd_core_status_t core = {
        .platform_type = ASCENT_LITE_PLUS, .operating_mode = 4,
        .cpu_temp = temp, .wifi0_temp = -1, .wifi1_temp = -1
    };
    mavlink_openhd_power_status_t power = {
        .voltage_mv = mv > 200 && mv < UINT16_MAX ? mv : 0,
        .current_ma = -1, .battery_percent = UINT8_MAX
    };
    mavlink_onboard_computer_status_t cpu;
    memset(&cpu, 255, sizeof(cpu));
    cpu.type = 0;
    cpu.time_usec = mono_us();
    cpu.uptime = cpu.time_usec / 1000;
    cpu.temperature_board = temp > 0 ? temp : INT8_MAX;
    memset(cpu.temperature_core, INT8_MAX, sizeof cpu.temperature_core);
    for (unsigned i = 0; i < 4; ++i) cpu.fan_speed[i] = INT16_MAX;
    cpu.cpu_cores[0] = cpu_load();
    memory_sample(&cpu);
    mavlink_data96_t disk = {.type = 0x47, .len = 76};
    memcpy(disk.data, "OHDG\1", 5);
    struct statvfs fs;
    // /fpv contains the installed application. /record is a separate SD.
    if (!statvfs("/fpv", &fs) && fs.f_blocks && fs.f_frsize && fs.f_bfree <= fs.f_blocks) {
        uint64_t total = (uint64_t)fs.f_blocks * fs.f_frsize;
        uint64_t used = total - (uint64_t)fs.f_bfree * fs.f_frsize;
        disk.data[5] = 1;
        memcpy(disk.data + 12, &used, 8);
        memcpy(disk.data + 20, &total, 8);
    }
    mavlink_message_t msg;
    pthread_mutex_lock(&tx);
    mavlink_msg_openhd_core_status_encode(AIR_ID, COMPONENT, &msg, &core);
    send_message(&msg);
    mavlink_msg_openhd_power_status_encode(AIR_ID, COMPONENT, &msg, &power);
    send_message(&msg);
    mavlink_msg_onboard_computer_status_encode(AIR_ID, COMPONENT, &msg, &cpu);
    send_message(&msg);
    if (disk.data[5]) {
        mavlink_msg_data96_encode(AIR_ID, COMPONENT, &msg, &disk);
        send_message(&msg);
    }
    pthread_mutex_unlock(&tx);
}

// QOpenHD fetches three separate component lists, including an absent CAM2.
// Only report capabilities this endpoint has. Never ACK a write as successful.
typedef struct { char id[16]; const char *text; int32_t number; } ascent_param;
static int params(const mavlink_message_t *in) {
    const ascent_param system[] = {{"PRIMARY_LINK","ARTOSYN",0},
        {"CARD_TYPE_0",NULL,16}, {"WB_N_CARDS",NULL,1}, {"BOARD_NAME","Ascent Lite+ 472",0}};
    const ascent_param camera[] = {{"CAM_NAME","Ascent Lite+ 472",0},
        {"CAM_CODEC","H265",0}, {"CAM_FPS",NULL,video_tgt_fps()}};
    const ascent_param absent[] = {{"CAM_PRESENT",NULL,0}};
    int index = -1;
    uint8_t target, comp;
    char id[16] = {0};
    mavlink_message_t reply;
    if (in->msgid == MAVLINK_MSG_ID_PARAM_EXT_REQUEST_LIST) {
        mavlink_param_ext_request_list_t p;
        mavlink_msg_param_ext_request_list_decode(in,&p);
        target = p.target_system; comp = p.target_component;
    } else if (in->msgid == MAVLINK_MSG_ID_PARAM_EXT_REQUEST_READ) {
        mavlink_param_ext_request_read_t p;
        mavlink_msg_param_ext_request_read_decode(in,&p);
        target = p.target_system; comp = p.target_component;
        index = p.param_index;
        memcpy(id,p.param_id,16);
    } else if (in->msgid == MAVLINK_MSG_ID_PARAM_EXT_SET) {
        mavlink_param_ext_set_t p;
        mavlink_msg_param_ext_set_decode(in,&p);
        if (p.target_system != AIR_ID || (p.target_component != COMPONENT &&
            p.target_component != 100 && p.target_component != 101)) return 1;
        pthread_mutex_lock(&tx);
        mavlink_msg_param_ext_ack_pack(AIR_ID,p.target_component,&reply,p.param_id,
            p.param_value,p.param_type,PARAM_ACK_VALUE_UNSUPPORTED);
        send_message(&reply);
        pthread_mutex_unlock(&tx);
        return 1;
    } else return 0;
    if (target != AIR_ID) return 1;
    const ascent_param *list;
    unsigned count;
    if (comp == COMPONENT) { list = system; count = sizeof system / sizeof *list; }
    else if (comp == 100) { list = camera; count = sizeof camera / sizeof *list; }
    else if (comp == 101) { list = absent; count = 1; }
    else return 1;
    for (unsigned i = 0; i < count; ++i) {
        if (in->msgid == MAVLINK_MSG_ID_PARAM_EXT_REQUEST_READ &&
            (index >= 0 ? i != (unsigned)index : strncmp(id,list[i].id,16) != 0)) continue;
        mavlink_param_ext_value_t value = {.param_count = count, .param_index = i};
        memcpy(value.param_id,list[i].id,16);
        if (list[i].text) {
            value.param_type = MAV_PARAM_EXT_TYPE_CUSTOM;
            snprintf(value.param_value,sizeof value.param_value,"%s",list[i].text);
        } else {
            value.param_type = MAV_PARAM_EXT_TYPE_INT32;
            memcpy(value.param_value,&list[i].number,4);
        }
        pthread_mutex_lock(&tx);
        mavlink_msg_param_ext_value_encode(AIR_ID,comp,&reply,&value);
        send_message(&reply);
        pthread_mutex_unlock(&tx);
    }
    return 1;
}
