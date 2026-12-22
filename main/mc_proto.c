#include "mc_proto.h"
#include "app_config.h"
#include "notify.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "psa/crypto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <sys/time.h>
#include <sys/stat.h>
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

static const char *TAG = "MC_PROTO";

// MeshCore Companion Radio Command Codes (from meshcore-dev/MeshCore MyMesh.cpp)
#define CMD_APP_START              0x01
#define CMD_SEND_TXT_MSG           0x02
#define CMD_SEND_CHANNEL_TXT_MSG   0x03
#define CMD_GET_CONTACTS           0x04
#define CMD_GET_DEVICE_TIME        0x05
#define CMD_SET_DEVICE_TIME        0x06
#define CMD_SEND_SELF_ADVERT       0x07
#define CMD_SYNC_NEXT_MESSAGE      0x0A
#define CMD_GET_BATT_AND_STORAGE   0x14
#define CMD_DEVICE_QUERY           0x16
#define CMD_GET_CHANNEL            0x1F
#define CMD_SET_FLOOD_SCOPE_KEY    0x36 // 54: v8+
#define CMD_SET_PATH_HASH_MODE     0x3D // 61: v10+ (0=1B, 1=2B, 2=3B)
#define CMD_SET_DEFAULT_FLOOD_SCOPE 0x3F // 63
#define CMD_GET_DEFAULT_FLOOD_SCOPE 0x40 // 64

// MeshCore Response & Push Codes
#define RESP_OK                    0x00
#define RESP_ERR                   0x01
#define RESP_CONTACTS_START        0x02
#define RESP_CONTACT               0x03
#define RESP_END_OF_CONTACTS       0x04
#define RESP_SELF_INFO             0x05
#define RESP_SENT                  0x06
#define RESP_CONTACT_MSG_RECV      0x07
#define RESP_CHANNEL_MSG_RECV      0x08
#define RESP_CURR_TIME             0x09
#define RESP_NO_MORE_MESSAGES      0x0A
#define RESP_BATT_AND_STORAGE      0x0C
#define RESP_DEVICE_INFO           0x0D
#define RESP_CONTACT_MSG_RECV_V3   0x10
#define RESP_CHANNEL_MSG_RECV_V3   0x11
#define RESP_CHANNEL_INFO          0x12
#define RESP_DEFAULT_FLOOD_SCOPE   0x1C // 28
#define PUSH_ADVERT                0x80
#define PUSH_SEND_CONFIRMED        0x82
#define PUSH_MSG_WAITING           0x83
#define PUSH_NEW_ADVERT            0x8A

#define HIST_MAGIC                 0x4D434833UL // "MCH3" (v1.2 with ACK + hops)
#define HIST_MAGIC_V1              0x4D434831UL // "MCH1" (legacy v1.1)
#define CHANS_MAGIC                0x4D434331UL // "MCC1"
#define FAVS_MAGIC                 0x4D444631UL // "MDF1"
#define CHREGS_MAGIC               0x4D435231UL // "MCR1"
#define SD_DATA_DIR                "/sdcard/meshdeck"
#define SD_HIST_PATH               "/sdcard/meshdeck/history.dat"
#define SD_CHANS_PATH              "/sdcard/meshdeck/chans.dat"
#define SD_FAVS_PATH               "/sdcard/meshdeck/favs.dat"
#define SD_CHREGS_PATH             "/sdcard/meshdeck/ch_regions.dat"
#define SD_REGIONS_TXT             "/sdcard/meshdeck/regions.txt"
#define SD_LOG_PATH                "/sdcard/meshdeck/chat.log"
// Legacy root paths (auto-migrated into /sdcard/meshdeck/ so M5Launcher's SD list stays clean!)
#define LEGACY_HIST_PATH           "/sdcard/meshcore_history.bin"
#define LEGACY_CHANS_PATH          "/sdcard/meshcore_chans.bin"
#define LEGACY_FAVS_PATH           "/sdcard/meshdeck_favs.bin"
#define LEGACY_LOG_PATH            "/sdcard/meshcore_chat.log"

#define MAX_LOCAL_FAVS             32

typedef struct {
    uint32_t magic;
    mc_message_t msg;
} mc_hist_rec_t;

typedef struct {
    uint32_t magic;
    uint8_t  count;
    char     names[MC_MAX_CHANNELS][33];
    bool     valid[MC_MAX_CHANNELS];
} mc_chans_file_t;

typedef struct {
    uint8_t prefix[6];
    int8_t  state; // +1 = force favorite, -1 = force un-favorite
} fav_override_t;

typedef struct {
    uint32_t magic;
    uint8_t  count;
    fav_override_t items[MAX_LOCAL_FAVS];
} mc_favs_file_t;

typedef struct {
    uint32_t magic;
    char     regions[MC_MAX_CHANNELS][32];
} mc_chregs_file_t;

static SemaphoreHandle_t s_mtx = NULL;
static mc_tx_frame_fn s_tx_fn = NULL;
static mc_ui_update_cb_t s_ui_cb = NULL;

static mc_state_t s_state;
static mc_message_t *s_msgs = NULL; // Allocated in PSRAM via calloc
static int s_msg_count = 0;
static uint32_t s_next_msg_id = 1;

static mc_contact_t s_contacts[MC_MAX_CONTACTS];
static int s_contact_count = 0;

static fav_override_t s_fav_ov[MAX_LOCAL_FAVS];
static int s_fav_ov_cnt = 0;

static char s_channels[MC_MAX_CHANNELS][33];
static bool s_channel_valid[MC_MAX_CHANNELS];
static uint16_t s_chan_unread[MC_MAX_CHANNELS];
static char s_chan_regions[MC_MAX_CHANNELS][32]; // "" = Global (unscoped), "#pl-ds" = region scope

#define MAX_DM_UNREAD_TRACK 32
typedef struct {
    uint8_t  prefix[6];
    uint16_t unread;
} dm_unread_entry_t;
static dm_unread_entry_t s_dm_unread[MAX_DM_UNREAD_TRACK];
static int s_dm_unread_cnt = 0;
static uint32_t s_pending_ack_msg_id = 0;
static int64_t s_pending_ack_deadlines[MC_MAX_MESSAGES];
static bool s_ntp_synced = false;
static bool s_need_push_time = false;

// Handshake & sync state machine
typedef enum {
    SYNC_IDLE = 0,
    SYNC_SEND_APP_START,
    SYNC_WAIT_SELF_INFO,
    SYNC_SEND_DEVICE_QUERY,
    SYNC_WAIT_DEVICE_INFO,
    SYNC_SEND_GET_SCOPE,
    SYNC_WAIT_SCOPE,
    SYNC_SEND_GET_TIME,
    SYNC_WAIT_TIME,
    SYNC_SEND_GET_CONTACTS,
    SYNC_WAIT_CONTACTS,
    SYNC_SEND_GET_CHANNELS,
    SYNC_WAIT_CHANNEL_INFO,
    SYNC_SEND_GET_BATT,
    SYNC_WAIT_BATT,
    SYNC_POLL_MESSAGES,
    SYNC_WAIT_MESSAGE,
    SYNC_READY,
} sync_stage_t;

static sync_stage_t s_stage = SYNC_IDLE;
static uint8_t s_chan_query_idx = 0;
static int64_t s_stage_ts_ms = 0;
static int64_t s_last_rx_ms = 0;
static int64_t s_last_batt_ms = 0;
static int64_t s_last_poll_ms = 0;
static bool s_msg_waiting_flag = false;

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static bool compute_fav_locked(const uint8_t prefix[6], uint8_t flags)
{
    for (int i = 0; i < s_fav_ov_cnt; i++) {
        if (memcmp(s_fav_ov[i].prefix, prefix, 6) == 0) {
            return (s_fav_ov[i].state > 0);
        }
    }
    return (flags & 0x01) != 0;
}

static void save_favs_to_sd(void)
{
    if (!g_sd_mounted || !g_spi_mutex) return;
    mc_favs_file_t ff;
    memset(&ff, 0, sizeof(ff));
    ff.magic = FAVS_MAGIC;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        ff.count = (uint8_t)s_fav_ov_cnt;
        memcpy(ff.items, s_fav_ov, sizeof(fav_override_t) * s_fav_ov_cnt);
        xSemaphoreGive(s_mtx);
    } else {
        return;
    }

    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        FILE *f = fopen(SD_FAVS_PATH, "wb");
        if (f) {
            fwrite(&ff, sizeof(ff), 1, f);
            fclose(f);
        }
        xSemaphoreGive(g_spi_mutex);
    }
}

static void save_chregs_to_sd(void)
{
    if (!g_sd_mounted || !g_spi_mutex) return;
    mc_chregs_file_t rf;
    memset(&rf, 0, sizeof(rf));
    rf.magic = CHREGS_MAGIC;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        memcpy(rf.regions, s_chan_regions, sizeof(rf.regions));
        xSemaphoreGive(s_mtx);
    } else {
        return;
    }
    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        FILE *f = fopen(SD_CHREGS_PATH, "wb");
        if (f) {
            fwrite(&rf, sizeof(rf), 1, f);
            fclose(f);
        }
        xSemaphoreGive(g_spi_mutex);
    }
}

static void normalize_region_name(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz < 2) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    if (!*src) return;
    // Treat "global" / "none" / "brak" as empty (unscoped)
    if (strcasecmp(src, "global") == 0 || strcasecmp(src, "none") == 0 || strcasecmp(src, "brak") == 0) {
        return;
    }
    size_t o = 0;
    if (*src != '#') {
        dst[o++] = '#';
    }
    while (*src && o + 1 < dst_sz) {
        unsigned char c = (unsigned char)*src++;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') break;
        dst[o++] = (char)tolower(c);
    }
    dst[o] = '\0';
    if (o <= 1) dst[0] = '\0';
}

static void save_channels_to_sd(void)
{
    if (!g_sd_mounted || !g_spi_mutex) return;
    mc_chans_file_t cf;
    memset(&cf, 0, sizeof(cf));
    cf.magic = CHANS_MAGIC;
    cf.count = MC_MAX_CHANNELS;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        memcpy(cf.names, s_channels, sizeof(cf.names));
        memcpy(cf.valid, s_channel_valid, sizeof(cf.valid));
        xSemaphoreGive(s_mtx);
    } else {
        return;
    }

    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        FILE *f = fopen(SD_CHANS_PATH, "wb");
        if (f) {
            fwrite(&cf, sizeof(cf), 1, f);
            fclose(f);
        }
        xSemaphoreGive(g_spi_mutex);
    }
}

static void log_msg_to_sd(const mc_message_t *m)
{
    if (!g_sd_mounted || !g_spi_mutex || !m) return;
    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(200)) != pdTRUE) return;

    FILE *fb = fopen(SD_HIST_PATH, "ab");
    if (fb) {
        mc_hist_rec_t rec;
        rec.magic = HIST_MAGIC;
        rec.msg = *m;
        fwrite(&rec, sizeof(rec), 1, fb);
        fclose(fb);
    }

    FILE *f = fopen(SD_LOG_PATH, "a");
    if (f) {
        const char *kind = (m->type == MC_MSG_DM) ? "DM" :
                           (m->type == MC_MSG_CHANNEL) ? m->channel_name : "SYS";
        fprintf(f, "[%lu] [%s] %s: %s (SNR=%.1f)\n",
                (unsigned long)m->timestamp, kind, m->sender, m->text,
                m->has_snr ? m->snr : 0.0f);
        fclose(f);
    }
    xSemaphoreGive(g_spi_mutex);
}

static void push_message_locked(const mc_message_t *m)
{
    if (!s_msgs) return;
    if (s_msg_count < MC_MAX_MESSAGES) {
        s_pending_ack_deadlines[s_msg_count] = 0;
        s_msgs[s_msg_count++] = *m;
    } else {
        memmove(&s_msgs[0], &s_msgs[1], sizeof(mc_message_t) * (MC_MAX_MESSAGES - 1));
        memmove(&s_pending_ack_deadlines[0], &s_pending_ack_deadlines[1], sizeof(int64_t) * (MC_MAX_MESSAGES - 1));
        s_pending_ack_deadlines[MC_MAX_MESSAGES - 1] = 0;
        s_msgs[MC_MAX_MESSAGES - 1] = *m;
    }
}

static void add_system_msg(const char *text)
{
    mc_message_t m;
    memset(&m, 0, sizeof(m));
    m.id = s_next_msg_id++;
    m.type = MC_MSG_SYSTEM;
    strncpy(m.sender, "System", sizeof(m.sender) - 1);
    strncpy(m.text, text, sizeof(m.text) - 1);
    uint32_t now_s = (uint32_t)time(NULL);
    m.timestamp = (now_s > 1700000000UL) ? now_s : 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        push_message_locked(&m);
        xSemaphoreGive(s_mtx);
    }
    if (s_ui_cb) s_ui_cb();
}

static void lookup_contact_name_locked(const uint8_t prefix[6], char *out, size_t out_sz)
{
    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pubkey, prefix, 6) == 0 && s_contacts[i].name[0]) {
            strncpy(out, s_contacts[i].name, out_sz - 1);
            out[out_sz - 1] = '\0';
            return;
        }
    }
    snprintf(out, out_sz, "%02X%02X%02X", prefix[0], prefix[1], prefix[2]);
}

static void upsert_contact_locked(const uint8_t *frame, size_t len)
{
    if (len < 132) return;
    const uint8_t *pub = frame + 1;
    uint8_t ctype = frame[33];
    uint8_t cflags = frame[34]; // LSB (0x01) = MeshCore favourite flag
    char cname[33];
    memcpy(cname, frame + 100, 32);
    cname[32] = '\0';
    uint32_t last_ts = (len >= 136) ? read_u32_le(frame + 132) : 0;

    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pubkey, pub, 32) == 0) {
            s_contacts[i].type = ctype;
            s_contacts[i].flags = cflags;
            s_contacts[i].favorite = compute_fav_locked(pub, cflags);
            strncpy(s_contacts[i].name, cname, sizeof(s_contacts[i].name) - 1);
            s_contacts[i].last_seen = last_ts;
            return;
        }
    }
    if (s_contact_count < MC_MAX_CONTACTS) {
        mc_contact_t *c = &s_contacts[s_contact_count++];
        memcpy(c->pubkey, pub, 32);
        c->type = ctype;
        c->flags = cflags;
        c->favorite = compute_fav_locked(pub, cflags);
        strncpy(c->name, cname, sizeof(c->name) - 1);
        c->name[32] = '\0';
        c->last_seen = last_ts;
        s_state.contact_count = (uint16_t)s_contact_count;
    }
}

static void update_channel_count_locked(void)
{
    int cnt = 0;
    for (int i = 0; i < MC_MAX_CHANNELS; i++) {
        if (s_channel_valid[i] && s_channels[i][0]) cnt++;
    }
    s_state.channel_count = (uint16_t)cnt;
}

static bool send_raw(const uint8_t *buf, size_t len)
{
    if (!s_tx_fn) return false;
    return s_tx_fn(buf, len);
}

void mc_proto_init(mc_ui_update_cb_t on_ui_update)
{
    s_mtx = xSemaphoreCreateMutex();
    s_ui_cb = on_ui_update;
    s_msgs = (mc_message_t *)calloc(MC_MAX_MESSAGES, sizeof(mc_message_t));
    memset(&s_state, 0, sizeof(s_state));
    memset(s_channels, 0, sizeof(s_channels));
    memset(s_channel_valid, 0, sizeof(s_channel_valid));
    memset(s_chan_unread, 0, sizeof(s_chan_unread));
    memset(s_chan_regions, 0, sizeof(s_chan_regions));
    memset(s_dm_unread, 0, sizeof(s_dm_unread));
    s_dm_unread_cnt = 0;
    s_pending_ack_msg_id = 0;
    strcpy(s_channels[0], "Public");
    s_channel_valid[0] = true;
    s_state.max_channels = 16;
    s_state.channel_count = 1;
    strncpy(s_state.status_text, "Idle", sizeof(s_state.status_text) - 1);
}

static void import_legacy_text_log_locked(FILE *f)
{
    char line[280];
    while (fgets(line, sizeof(line), f)) {
        char *p = strchr(line, '[');
        if (!p) continue;
        unsigned long ts = strtoul(p + 1, &p, 10);
        char *ch_s = strstr(p, "] [");
        if (!ch_s) continue;
        ch_s += 3;
        char *ch_e = strchr(ch_s, ']');
        if (!ch_e || ch_e - ch_s >= 32) continue;
        char chan[33] = {0};
        memcpy(chan, ch_s, (size_t)(ch_e - ch_s));

        char *snd_s = ch_e + 1;
        while (*snd_s == ' ') snd_s++;
        char *col = strstr(snd_s, ": ");
        if (!col || col - snd_s >= 35) continue;
        char sender[36] = {0};
        memcpy(sender, snd_s, (size_t)(col - snd_s));

        char *txt_s = col + 2;
        char *nl = strpbrk(txt_s, "\r\n");
        if (nl) *nl = '\0';

        float snr = 0.0f;
        bool has_snr = false;
        char *snr_p = strstr(txt_s, " (SNR=");
        if (snr_p) {
            snr = strtof(snr_p + 6, NULL);
            has_snr = (snr != 0.0f);
            *snr_p = '\0';
        }

        mc_message_t m;
        memset(&m, 0, sizeof(m));
        m.id = s_next_msg_id++;
        m.timestamp = (uint32_t)ts;
        m.has_snr = has_snr;
        m.snr = snr;
        if (strcmp(chan, "DM") == 0) {
            m.type = MC_MSG_DM;
            strcpy(m.channel_name, "DM");
        } else {
            m.type = MC_MSG_CHANNEL;
            strncpy(m.channel_name, chan, sizeof(m.channel_name) - 1);
            for (int i = 0; i < MC_MAX_CHANNELS; i++) {
                if (s_channel_valid[i] && strcmp(s_channels[i], chan) == 0) {
                    m.channel_idx = (uint8_t)i;
                    break;
                }
            }
        }
        strncpy(m.sender, sender, sizeof(m.sender) - 1);
        strncpy(m.text, txt_s, sizeof(m.text) - 1);
        push_message_locked(&m);
    }
}

void mc_proto_load_history(void)
{
    if (!g_sd_mounted || !g_spi_mutex || !s_msgs) return;
    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;

    // Ensure /sdcard/meshdeck directory exists and auto-migrate any legacy root files
    mkdir(SD_DATA_DIR, 0755);
    rename(LEGACY_HIST_PATH,  SD_HIST_PATH);
    rename(LEGACY_CHANS_PATH, SD_CHANS_PATH);
    rename(LEGACY_FAVS_PATH,  SD_FAVS_PATH);
    rename(LEGACY_LOG_PATH,   SD_LOG_PATH);

    int loaded_ch = 0;
    int loaded_msgs = 0;

    // 1. Load cached channel names
    FILE *fc = fopen(SD_CHANS_PATH, "rb");
    if (fc) {
        mc_chans_file_t cf;
        if (fread(&cf, sizeof(cf), 1, fc) == 1 && cf.magic == CHANS_MAGIC) {
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                for (int i = 0; i < MC_MAX_CHANNELS; i++) {
                    if (cf.valid[i] && cf.names[i][0]) {
                        strncpy(s_channels[i], cf.names[i], 32);
                        s_channels[i][32] = '\0';
                        s_channel_valid[i] = true;
                        loaded_ch++;
                    }
                }
                update_channel_count_locked();
                xSemaphoreGive(s_mtx);
            }
        }
        fclose(fc);
    }

    // 2. Load local favorite contact overrides
    FILE *ff = fopen(SD_FAVS_PATH, "rb");
    if (ff) {
        mc_favs_file_t favs;
        if (fread(&favs, sizeof(favs), 1, ff) == 1 && favs.magic == FAVS_MAGIC) {
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                int cnt = (favs.count <= MAX_LOCAL_FAVS) ? favs.count : MAX_LOCAL_FAVS;
                s_fav_ov_cnt = cnt;
                memcpy(s_fav_ov, favs.items, sizeof(fav_override_t) * cnt);
                xSemaphoreGive(s_mtx);
            }
        }
        fclose(ff);
    }

    // 2b. Load saved per-channel region assignments
    FILE *fr = fopen(SD_CHREGS_PATH, "rb");
    if (fr) {
        mc_chregs_file_t rf;
        if (fread(&rf, sizeof(rf), 1, fr) == 1 && rf.magic == CHREGS_MAGIC) {
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
                memcpy(s_chan_regions, rf.regions, sizeof(s_chan_regions));
                for (int i = 0; i < MC_MAX_CHANNELS; i++) s_chan_regions[i][31] = '\0';
                xSemaphoreGive(s_mtx);
            }
        }
        fclose(fr);
    }

    // 3. Load recent binary history records
    FILE *fb = fopen(SD_HIST_PATH, "rb");
    if (fb) {
        fseek(fb, 0, SEEK_END);
        long fsz = ftell(fb);
        long total_recs = fsz / (long)sizeof(mc_hist_rec_t);
        long skip = (total_recs > MC_MAX_MESSAGES) ? (total_recs - MC_MAX_MESSAGES) : 0;
        fseek(fb, skip * (long)sizeof(mc_hist_rec_t), SEEK_SET);

        mc_hist_rec_t rec;
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
            while (fread(&rec, sizeof(rec), 1, fb) == 1) {
                if (rec.magic == HIST_MAGIC) {
                    rec.msg.id = s_next_msg_id++;
                    push_message_locked(&rec.msg);
                    loaded_msgs++;
                }
            }
            xSemaphoreGive(s_mtx);
        }
        fclose(fb);
    } else {
        FILE *ft = fopen(SD_LOG_PATH, "r");
        if (ft) {
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
                import_legacy_text_log_locked(ft);
                loaded_msgs = s_msg_count;
                xSemaphoreGive(s_mtx);
            }
            fclose(ft);
        }
    }

    xSemaphoreGive(g_spi_mutex);
    ESP_LOGI(TAG, "Loaded SD history: %d channels, %d messages, %d fav overrides", loaded_ch, loaded_msgs, s_fav_ov_cnt);
    if (loaded_msgs > 0 && s_ui_cb) s_ui_cb();
}

void mc_proto_clear_history(void)
{
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_msg_count = 0;
        s_state.unread_chan = 0;
        s_state.unread_dm = 0;
        memset(s_chan_unread, 0, sizeof(s_chan_unread));
        memset(s_dm_unread, 0, sizeof(s_dm_unread));
        s_dm_unread_cnt = 0;
        xSemaphoreGive(s_mtx);
    }
    if (g_sd_mounted && g_spi_mutex && xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(300)) == pdTRUE) {
        remove(SD_HIST_PATH);
        remove(SD_LOG_PATH);
        xSemaphoreGive(g_spi_mutex);
    }
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_set_transport(mc_tx_frame_fn tx_fn, const char *label)
{
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_tx_fn = tx_fn;
        strncpy(s_state.transport_label, label ? label : "", sizeof(s_state.transport_label) - 1);
        xSemaphoreGive(s_mtx);
    }
}

void mc_proto_set_status_text(const char *text)
{
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        strncpy(s_state.status_text, text, sizeof(s_state.status_text) - 1);
        xSemaphoreGive(s_mtx);
    }
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_on_connected(void)
{
    ESP_LOGI(TAG, "Transport connected, starting MeshCore handshake");
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_state.connected = true;
        strncpy(s_state.status_text, "Syncing...", sizeof(s_state.status_text) - 1);
        s_stage = SYNC_SEND_APP_START;
        s_stage_ts_ms = now_ms;
        s_last_rx_ms = now_ms;
        s_chan_query_idx = 0;
        s_msg_waiting_flag = true;
        xSemaphoreGive(s_mtx);
    }
    notify_set_status(NOTIFY_STATUS_CONNECTED);
    notify_trigger(NOTIFY_EVENT_CONNECTED);
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_on_ntp_synced(void)
{
    uint32_t now_s = (uint32_t)time(NULL);
    if (now_s < 1700000000UL) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ntp_synced = true;
        s_state.time_synced = true;
        s_state.ntp_synced = true;
        if (s_state.connected) {
            s_need_push_time = true; // Push exact NTP clock to MeshCore radio on next tick
        }
        xSemaphoreGive(s_mtx);
    }
    ESP_LOGI(TAG, "NTP time synced: epoch=%lu", (unsigned long)now_s);
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_on_disconnected(const char *reason)
{
    ESP_LOGW(TAG, "Transport disconnected: %s", reason ? reason : "?");
    bool was_connected = false;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        was_connected = s_state.connected;
        s_state.connected = false;
        s_stage = SYNC_IDLE;
        snprintf(s_state.status_text, sizeof(s_state.status_text), "%s", reason ? reason : "Disconnected");
        xSemaphoreGive(s_mtx);
    }
    notify_set_status(NOTIFY_STATUS_DISCONNECTED);
    if (was_connected) notify_trigger(NOTIFY_EVENT_DISCONNECTED);
    if (s_ui_cb) s_ui_cb();
}

bool mc_proto_is_rx_stale(int64_t max_idle_ms)
{
    bool stale = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_state.connected && (now_ms - s_last_rx_ms > max_idle_ms)) {
            stale = true;
        }
        xSemaphoreGive(s_mtx);
    }
    return stale;
}

void mc_proto_on_frame(const uint8_t *frame, size_t len)
{
    if (!frame || len == 0) return;
    uint8_t code = frame[0];
    bool trigger_ui = false;
    bool save_chans = false;
    mc_message_t log_copy;
    bool do_sd_log = false;
    int notify_ev = -1;

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) != pdTRUE) return;

    int64_t now_ms = esp_timer_get_time() / 1000;
    s_last_rx_ms = now_ms; // Heartbeat: peer is alive!

    switch (code) {
        case RESP_SELF_INFO: {
            if (len >= 58) {
                uint32_t freq_khz = read_u32_le(frame + 48);
                s_state.radio_freq_mhz = (float)freq_khz / 1000.0f;
                size_t nlen = len - 58;
                if (nlen >= sizeof(s_state.self_name)) nlen = sizeof(s_state.self_name) - 1;
                memcpy(s_state.self_name, frame + 58, nlen);
                s_state.self_name[nlen] = '\0';
            }
            ESP_LOGI(TAG, "SELF_INFO: name='%s' freq=%.3f MHz", s_state.self_name, s_state.radio_freq_mhz);
            snprintf(s_state.status_text, sizeof(s_state.status_text), "Online");
            if (s_stage == SYNC_WAIT_SELF_INFO) {
                s_stage = SYNC_SEND_DEVICE_QUERY;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_DEVICE_INFO: {
            if (len >= 4) {
                uint8_t fw_ver = frame[1];
                s_state.fw_ver = fw_ver;
                if (fw_ver >= 3) {
                    uint8_t max_ch = frame[3];
                    if (max_ch > 0 && max_ch <= MC_MAX_CHANNELS) {
                        s_state.max_channels = max_ch;
                    } else if (max_ch > MC_MAX_CHANNELS) {
                        s_state.max_channels = MC_MAX_CHANNELS;
                    }
                    if (len >= 60) {
                        memcpy(s_state.model, frame + 20, 39);
                        s_state.model[39] = '\0';
                    }
                    if (len >= 80) {
                        memcpy(s_state.fw_str, frame + 60, 20);
                        s_state.fw_str[20] = '\0';
                    }
                    if (fw_ver >= 10 && len >= 82 && frame[81] <= 2) {
                        s_state.path_hash_mode = frame[81];
                        s_state.has_path_hash_mode = true;
                    }
                }
            }
            ESP_LOGI(TAG, "DEVICE_INFO: model='%s' fw='%s'(v%u) hash=%uB max_ch=%u",
                     s_state.model, s_state.fw_str, (unsigned)s_state.fw_ver,
                     (unsigned)(s_state.path_hash_mode + 1), s_state.max_channels);
            if (s_stage == SYNC_WAIT_DEVICE_INFO) {
                s_stage = (s_state.fw_ver >= 10) ? SYNC_SEND_GET_SCOPE : SYNC_SEND_GET_TIME;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_DEFAULT_FLOOD_SCOPE: {
            if (len >= 2) {
                char raw_sc[32];
                size_t slen = (len - 1 < 31) ? (len - 1) : 31;
                memcpy(raw_sc, frame + 1, slen);
                raw_sc[slen] = '\0';
                normalize_region_name(raw_sc, s_state.default_scope, sizeof(s_state.default_scope));
            } else {
                s_state.default_scope[0] = '\0';
            }
            ESP_LOGI(TAG, "Radio default flood scope: '%s'",
                     s_state.default_scope[0] ? s_state.default_scope : "Global");
            if (s_stage == SYNC_WAIT_SCOPE) {
                s_stage = SYNC_SEND_GET_TIME;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_CURR_TIME: {
            if (len >= 5) {
                uint32_t epoch = read_u32_le(frame + 1);
                uint32_t now_s = (uint32_t)time(NULL);
                if (s_ntp_synced && now_s > 1700000000UL) {
                    // MeshDeck has authoritative NTP time: if radio drifted >5s, push exact time to radio!
                    int64_t diff = (int64_t)now_s - (int64_t)epoch;
                    if (diff < 0) diff = -diff;
                    if (diff > 5) {
                        s_need_push_time = true;
                        ESP_LOGI(TAG, "Radio clock off by %llds (radio=%lu vs NTP=%lu) -> pushing exact time to radio",
                                 (long long)diff, (unsigned long)epoch, (unsigned long)now_s);
                    }
                } else if (now_s > 1700000000UL && epoch > 1700000000UL && (int64_t)now_s - (int64_t)epoch > 30) {
                    // Browser/RTC time set recently via Web Portal is ahead of drifted radio -> push to radio!
                    s_need_push_time = true;
                    s_state.time_synced = true;
                    ESP_LOGI(TAG, "Local RTC (%lu) ahead of radio (%lu) -> syncing radio clock",
                             (unsigned long)now_s, (unsigned long)epoch);
                } else if (epoch > 1700000000UL) {
                    struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
                    settimeofday(&tv, NULL);
                    s_state.time_synced = true;
                    ESP_LOGI(TAG, "Synced RTC clock from radio: epoch=%lu", (unsigned long)epoch);
                }
            }
            if (s_stage == SYNC_WAIT_TIME) {
                s_stage = SYNC_SEND_GET_CONTACTS;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_CONTACTS_START:
            s_stage_ts_ms = now_ms;
            break;

        case RESP_CONTACT:
            upsert_contact_locked(frame, len);
            s_stage_ts_ms = now_ms;
            break;

        case RESP_END_OF_CONTACTS:
            ESP_LOGI(TAG, "Contacts synced: %d", s_contact_count);
            if (s_stage == SYNC_WAIT_CONTACTS) {
                s_chan_query_idx = 0;
                s_stage = SYNC_SEND_GET_CHANNELS;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;

        case RESP_CHANNEL_INFO: {
            if (len >= 34) {
                uint8_t ch = frame[1];
                if (ch < MC_MAX_CHANNELS) {
                    memcpy(s_channels[ch], frame + 2, 32);
                    s_channels[ch][32] = '\0';
                    s_channel_valid[ch] = (s_channels[ch][0] != '\0');
                    if (s_channel_valid[ch]) {
                        ESP_LOGI(TAG, "Channel[%u]: '%s'", ch, s_channels[ch]);
                        for (int m = 0; m < s_msg_count; m++) {
                            if (s_msgs[m].type == MC_MSG_CHANNEL && s_msgs[m].channel_idx == ch) {
                                strncpy(s_msgs[m].channel_name, s_channels[ch], sizeof(s_msgs[m].channel_name) - 1);
                            }
                        }
                    }
                    update_channel_count_locked();
                }
            }
            if (s_stage == SYNC_WAIT_SCOPE) {
                s_stage = SYNC_SEND_GET_TIME;
                s_stage_ts_ms = now_ms;
            } else if (s_stage == SYNC_WAIT_CHANNEL_INFO) {
                s_chan_query_idx++;
                if (s_chan_query_idx < s_state.max_channels && s_chan_query_idx < MC_MAX_CHANNELS) {
                    s_stage = SYNC_SEND_GET_CHANNELS;
                } else {
                    s_stage = SYNC_SEND_GET_BATT;
                    save_chans = true;
                }
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_BATT_AND_STORAGE: {
            if (len >= 3) {
                s_state.battery_mv = read_u16_le(frame + 1);
                s_last_batt_ms = now_ms;
                ESP_LOGI(TAG, "Battery: %u mV", s_state.battery_mv);
            }
            if (s_stage == SYNC_WAIT_BATT) {
                s_stage = SYNC_POLL_MESSAGES;
                s_stage_ts_ms = now_ms;
            }
            trigger_ui = true;
            break;
        }

        case RESP_CHANNEL_MSG_RECV:
        case RESP_CHANNEL_MSG_RECV_V3: {
            size_t off = 1;
            bool has_snr = false;
            float snr = 0.0f;
            if (code == RESP_CHANNEL_MSG_RECV_V3) {
                if (len < 12) break;
                snr = (float)((int8_t)frame[off]) / 4.0f;
                has_snr = true;
                off += 3;
            }
            if (len < off + 7) break;
            uint8_t ch_idx = frame[off];
            uint8_t path_len = frame[off + 1];
            uint32_t ts = read_u32_le(frame + off + 3);
            const char *raw_txt = (const char *)(frame + off + 7);
            size_t raw_len = len - (off + 7);

            mc_message_t m;
            memset(&m, 0, sizeof(m));
            m.id = s_next_msg_id++;
            m.type = MC_MSG_CHANNEL;
            m.channel_idx = ch_idx;
            m.has_hops = true;
            m.hops = (path_len == 0xFF) ? 0 : (uint8_t)(path_len & 0x3F);
            if (ch_idx < MC_MAX_CHANNELS && s_channels[ch_idx][0]) {
                strncpy(m.channel_name, s_channels[ch_idx], sizeof(m.channel_name) - 1);
            } else {
                snprintf(m.channel_name, sizeof(m.channel_name), "Ch#%u", ch_idx);
            }
            m.timestamp = ts;
            m.snr = snr;
            m.has_snr = has_snr;

            char tmp[MC_MSG_TEXT_MAX];
            size_t clen = (raw_len < sizeof(tmp) - 1) ? raw_len : (sizeof(tmp) - 1);
            memcpy(tmp, raw_txt, clen);
            tmp[clen] = '\0';
            char *colon = strstr(tmp, ": ");
            if (colon && (colon - tmp) < 35) {
                size_t slen = (size_t)(colon - tmp);
                memcpy(m.sender, tmp, slen);
                m.sender[slen] = '\0';
                strncpy(m.text, colon + 2, sizeof(m.text) - 1);
            } else {
                strncpy(m.sender, m.channel_name, sizeof(m.sender) - 1);
                strncpy(m.text, tmp, sizeof(m.text) - 1);
            }

            push_message_locked(&m);
            s_state.rx_chan_count++;
            s_state.unread_chan++;
            if (has_snr) { s_state.last_snr = snr; s_state.has_last_snr = true; }
            if (ch_idx < MC_MAX_CHANNELS) s_chan_unread[ch_idx]++;
            log_copy = m;
            do_sd_log = true;
            notify_ev = NOTIFY_EVENT_CHANNEL_MSG;
            trigger_ui = true;
            ESP_LOGI(TAG, "[%s] %s: %s (SNR=%.1f)", m.channel_name, m.sender, m.text, snr);

            s_stage = SYNC_POLL_MESSAGES;
            s_stage_ts_ms = now_ms;
            break;
        }

        case RESP_CONTACT_MSG_RECV:
        case RESP_CONTACT_MSG_RECV_V3: {
            size_t off = 1;
            bool has_snr = false;
            float snr = 0.0f;
            if (code == RESP_CONTACT_MSG_RECV_V3) {
                if (len < 17) break;
                snr = (float)((int8_t)frame[off]) / 4.0f;
                has_snr = true;
                off += 3;
            }
            if (len < off + 12) break;
            const uint8_t *prefix = frame + off;
            uint8_t path_len = frame[off + 6];
            uint8_t txt_type = frame[off + 7];
            uint32_t ts = read_u32_le(frame + off + 8);
            size_t text_off = off + 12 + ((txt_type == 2) ? 4 : 0);
            if (text_off > len) break;

            mc_message_t m;
            memset(&m, 0, sizeof(m));
            m.id = s_next_msg_id++;
            m.type = MC_MSG_DM;
            memcpy(m.sender_prefix, prefix, 6);
            m.has_hops = true;
            m.hops = (path_len == 0xFF) ? 0 : (uint8_t)(path_len & 0x3F);
            lookup_contact_name_locked(prefix, m.sender, sizeof(m.sender));
            strncpy(m.channel_name, "DM", sizeof(m.channel_name) - 1);
            m.timestamp = ts;
            m.snr = snr;
            m.has_snr = has_snr;
            size_t tlen = len - text_off;
            if (tlen >= sizeof(m.text)) tlen = sizeof(m.text) - 1;
            memcpy(m.text, frame + text_off, tlen);
            m.text[tlen] = '\0';

            push_message_locked(&m);
            s_state.rx_dm_count++;
            s_state.unread_dm++;
            if (has_snr) { s_state.last_snr = snr; s_state.has_last_snr = true; }
            {
                int slot = -1;
                for (int u = 0; u < s_dm_unread_cnt; u++) {
                    if (memcmp(s_dm_unread[u].prefix, prefix, 6) == 0) { slot = u; break; }
                }
                if (slot < 0 && s_dm_unread_cnt < MAX_DM_UNREAD_TRACK) {
                    slot = s_dm_unread_cnt++;
                    memcpy(s_dm_unread[slot].prefix, prefix, 6);
                    s_dm_unread[slot].unread = 0;
                }
                if (slot >= 0) s_dm_unread[slot].unread++;
            }
            log_copy = m;
            do_sd_log = true;
            notify_ev = NOTIFY_EVENT_DM_MSG;
            trigger_ui = true;
            ESP_LOGI(TAG, "[DM] %s: %s (SNR=%.1f)", m.sender, m.text, snr);

            s_stage = SYNC_POLL_MESSAGES;
            s_stage_ts_ms = now_ms;
            break;
        }

        case RESP_NO_MORE_MESSAGES:
            s_msg_waiting_flag = false;
            s_stage = SYNC_READY;
            s_last_poll_ms = now_ms;
            break;

        case PUSH_MSG_WAITING:
            ESP_LOGI(TAG, "PUSH_MSG_WAITING received!");
            s_msg_waiting_flag = true;
            if (s_stage == SYNC_READY) {
                s_stage = SYNC_POLL_MESSAGES;
                s_stage_ts_ms = now_ms;
            }
            break;

        case PUSH_NEW_ADVERT:
            upsert_contact_locked(frame, len);
            notify_ev = NOTIFY_EVENT_ADVERT;
            trigger_ui = true;
            break;

        case RESP_SENT: {
            if (len >= 6 && s_pending_ack_msg_id != 0 && s_msgs) {
                uint32_t expected_crc = read_u32_le(frame + 2);
                uint32_t est_ms = (len >= 10) ? read_u32_le(frame + 6) : 12000;
                if (est_ms < 10000) est_ms = 10000;
                if (est_ms > 30000) est_ms = 30000;
                for (int i = s_msg_count - 1; i >= 0; i--) {
                    if (s_msgs[i].id == s_pending_ack_msg_id) {
                        s_msgs[i].ack_crc = expected_crc;
                        s_msgs[i].ack_state = 1;
                        s_pending_ack_deadlines[i] = now_ms + (int64_t)est_ms + 3000;
                        ESP_LOGI(TAG, "DM #%lu sent, waiting ACK crc=0x%08lX timeout=%lums",
                                 (unsigned long)s_msgs[i].id, (unsigned long)expected_crc, (unsigned long)est_ms);
                        break;
                    }
                }
                s_pending_ack_msg_id = 0;
            } else {
                ESP_LOGI(TAG, "Message sent OK");
            }
            break;
        }

        case PUSH_SEND_CONFIRMED: {
            if (len >= 5 && s_msgs) {
                uint32_t ack_crc = read_u32_le(frame + 1);
                uint32_t rtt_ms = (len >= 9) ? read_u32_le(frame + 5) : 0;
                bool matched = false;
                for (int i = s_msg_count - 1; i >= 0; i--) {
                    if (s_msgs[i].outgoing && s_msgs[i].type == MC_MSG_DM &&
                        s_msgs[i].ack_state == 1 && s_msgs[i].ack_crc == ack_crc) {
                        s_msgs[i].ack_state = 2;
                        s_msgs[i].ack_rtt_ms = (rtt_ms > 65535UL) ? 65535U : (uint16_t)rtt_ms;
                        s_pending_ack_deadlines[i] = 0;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    // Fallback: confirm most recent unconfirmed outgoing DM
                    for (int i = s_msg_count - 1; i >= 0; i--) {
                        if (s_msgs[i].outgoing && s_msgs[i].type == MC_MSG_DM &&
                            (s_msgs[i].ack_state == 1 || s_msgs[i].ack_state == 3)) {
                            s_msgs[i].ack_state = 2;
                            s_msgs[i].ack_rtt_ms = (rtt_ms > 65535UL) ? 65535U : (uint16_t)rtt_ms;
                            s_pending_ack_deadlines[i] = 0;
                            matched = true;
                            break;
                        }
                    }
                }
                if (matched) {
                    s_state.ack_rx_count++;
                    s_state.ack_version++;
                    notify_ev = NOTIFY_EVENT_ACK;
                    trigger_ui = true;
                    ESP_LOGI(TAG, "DM ACK confirmed! crc=0x%08lX rtt=%lums",
                             (unsigned long)ack_crc, (unsigned long)rtt_ms);
                }
            }
            break;
        }

        case RESP_ERR:
            ESP_LOGW(TAG, "MeshCore ERR code=%u in stage=%d", (len > 1) ? frame[1] : 0, (int)s_stage);
            if (s_pending_ack_msg_id != 0 && s_msgs) {
                for (int i = s_msg_count - 1; i >= 0; i--) {
                    if (s_msgs[i].id == s_pending_ack_msg_id) {
                        s_msgs[i].ack_state = 3;
                        s_pending_ack_deadlines[i] = 0;
                        s_state.ack_version++;
                        trigger_ui = true;
                        break;
                    }
                }
                s_pending_ack_msg_id = 0;
            }
            if (s_stage == SYNC_WAIT_SCOPE) {
                s_stage = SYNC_SEND_GET_TIME;
                s_stage_ts_ms = now_ms;
            } else if (s_stage == SYNC_WAIT_CHANNEL_INFO) {
                s_stage = SYNC_SEND_GET_BATT;
                save_chans = true;
                s_stage_ts_ms = now_ms;
            }
            break;

        default:
            break;
    }

    xSemaphoreGive(s_mtx);

    if (save_chans) save_channels_to_sd();
    if (do_sd_log) log_msg_to_sd(&log_copy);
    if (notify_ev >= 0) notify_trigger((notify_event_t)notify_ev);
    if (trigger_ui && s_ui_cb) s_ui_cb();
}

void mc_proto_tick(void)
{
    uint8_t pkt[32];
    size_t plen = 0;

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    if (!s_state.connected || !s_tx_fn) {
        xSemaphoreGive(s_mtx);
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000;
    bool ack_timed_out = false;
    if (s_msgs) {
        for (int i = 0; i < s_msg_count; i++) {
            if (s_msgs[i].outgoing && s_msgs[i].type == MC_MSG_DM && s_msgs[i].ack_state == 1 &&
                s_pending_ack_deadlines[i] > 0 && now_ms > s_pending_ack_deadlines[i]) {
                s_msgs[i].ack_state = 3; // No ACK received within timeout
                s_pending_ack_deadlines[i] = 0;
                if (s_pending_ack_msg_id == s_msgs[i].id) s_pending_ack_msg_id = 0;
                s_state.ack_version++;
                ack_timed_out = true;
                ESP_LOGW(TAG, "DM #%lu ACK timeout (no confirmation)", (unsigned long)s_msgs[i].id);
            }
        }
    }

    if ((s_stage == SYNC_WAIT_SELF_INFO || s_stage == SYNC_WAIT_DEVICE_INFO ||
         s_stage == SYNC_WAIT_SCOPE || s_stage == SYNC_WAIT_TIME ||
         s_stage == SYNC_WAIT_CONTACTS || s_stage == SYNC_WAIT_CHANNEL_INFO ||
         s_stage == SYNC_WAIT_BATT || s_stage == SYNC_WAIT_MESSAGE) &&
        (now_ms - s_stage_ts_ms > 4000)) {
        ESP_LOGW(TAG, "Stage %d timeout, advancing", (int)s_stage);
        if (s_stage == SYNC_WAIT_SELF_INFO) s_stage = SYNC_SEND_DEVICE_QUERY;
        else if (s_stage == SYNC_WAIT_DEVICE_INFO) s_stage = SYNC_SEND_GET_TIME;
        else if (s_stage == SYNC_WAIT_SCOPE) s_stage = SYNC_SEND_GET_TIME;
        else if (s_stage == SYNC_WAIT_TIME) s_stage = SYNC_SEND_GET_CONTACTS;
        else if (s_stage == SYNC_WAIT_CONTACTS) { s_chan_query_idx = 0; s_stage = SYNC_SEND_GET_CHANNELS; }
        else if (s_stage == SYNC_WAIT_CHANNEL_INFO) s_stage = SYNC_SEND_GET_BATT;
        else if (s_stage == SYNC_WAIT_BATT) s_stage = SYNC_POLL_MESSAGES;
        else s_stage = SYNC_READY;
        s_stage_ts_ms = now_ms;
    }

    switch (s_stage) {
        case SYNC_SEND_APP_START: {
            memset(pkt, 0, sizeof(pkt));
            pkt[0] = CMD_APP_START;
            memcpy(pkt + 8, "MeshDeck", 8);
            plen = 16;
            s_stage = SYNC_WAIT_SELF_INFO;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_DEVICE_QUERY: {
            pkt[0] = CMD_DEVICE_QUERY;
            pkt[1] = 0x0A; // v10: request firmware version string + path_hash_mode
            plen = 2;
            s_stage = SYNC_WAIT_DEVICE_INFO;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_GET_SCOPE: {
            pkt[0] = CMD_GET_DEFAULT_FLOOD_SCOPE;
            plen = 1;
            s_stage = SYNC_WAIT_SCOPE;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_GET_TIME: {
            pkt[0] = CMD_GET_DEVICE_TIME;
            plen = 1;
            s_stage = SYNC_WAIT_TIME;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_GET_CONTACTS: {
            pkt[0] = CMD_GET_CONTACTS;
            plen = 1;
            s_stage = SYNC_WAIT_CONTACTS;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_GET_CHANNELS: {
            pkt[0] = CMD_GET_CHANNEL;
            pkt[1] = s_chan_query_idx;
            plen = 2;
            s_stage = SYNC_WAIT_CHANNEL_INFO;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_SEND_GET_BATT: {
            pkt[0] = CMD_GET_BATT_AND_STORAGE;
            plen = 1;
            s_stage = SYNC_WAIT_BATT;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_POLL_MESSAGES: {
            pkt[0] = CMD_SYNC_NEXT_MESSAGE;
            plen = 1;
            s_stage = SYNC_WAIT_MESSAGE;
            s_stage_ts_ms = now_ms;
            break;
        }
        case SYNC_READY: {
            if (s_need_push_time) {
                s_need_push_time = false;
                uint32_t ts = (uint32_t)time(NULL);
                if (ts > 1700000000UL) {
                    pkt[0] = CMD_SET_DEVICE_TIME;
                    pkt[1] = (uint8_t)(ts & 0xFF);
                    pkt[2] = (uint8_t)((ts >> 8) & 0xFF);
                    pkt[3] = (uint8_t)((ts >> 16) & 0xFF);
                    pkt[4] = (uint8_t)((ts >> 24) & 0xFF);
                    plen = 5;
                    ESP_LOGI(TAG, "Sent CMD_SET_DEVICE_TIME (%lu) to MeshCore radio", (unsigned long)ts);
                }
            } else if (s_msg_waiting_flag || (now_ms - s_last_poll_ms > 8000)) {
                s_msg_waiting_flag = false;
                s_last_poll_ms = now_ms;
                pkt[0] = CMD_SYNC_NEXT_MESSAGE;
                plen = 1;
                s_stage = SYNC_WAIT_MESSAGE;
                s_stage_ts_ms = now_ms;
            } else if (now_ms - s_last_batt_ms > 60000) {
                s_last_batt_ms = now_ms;
                pkt[0] = CMD_GET_BATT_AND_STORAGE;
                plen = 1;
                s_stage = SYNC_WAIT_BATT;
                s_stage_ts_ms = now_ms;
            }
            break;
        }
        default:
            break;
    }

    xSemaphoreGive(s_mtx);

    if (ack_timed_out && s_ui_cb) s_ui_cb();
    if (plen > 0) {
        send_raw(pkt, plen);
    }
}

bool mc_proto_send_channel_msg(uint8_t channel_idx, const char *text)
{
    if (!text || !text[0]) return false;
    size_t tlen = strlen(text);
    if (tlen > 130) tlen = 130;

    // Apply per-channel Flood Scope (Region) before sending (MeshCore v8+ protocol)
    char reg[32] = {0};
    uint8_t fw_ver = 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        fw_ver = s_state.fw_ver;
        if (channel_idx < MC_MAX_CHANNELS) {
            strncpy(reg, s_chan_regions[channel_idx], sizeof(reg) - 1);
        }
        xSemaphoreGive(s_mtx);
    }
    if (fw_ver >= 8) {
        if (reg[0]) {
            uint8_t hash[32] = {0};
            size_t hash_len = 0;
            psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)reg, strlen(reg), hash, sizeof(hash), &hash_len);
            uint8_t spkt[18];
            spkt[0] = CMD_SET_FLOOD_SCOPE_KEY;
            spkt[1] = 0x00;
            memcpy(spkt + 2, hash, 16);
            send_raw(spkt, sizeof(spkt));
            ESP_LOGI(TAG, "Set flood scope '%s' for ch#%u", reg, (unsigned)channel_idx);
            vTaskDelay(pdMS_TO_TICKS(25));
        } else {
            uint8_t spkt[2] = { CMD_SET_FLOOD_SCOPE_KEY, (uint8_t)(fw_ver >= 12 ? 0x01 : 0x00) };
            send_raw(spkt, sizeof(spkt));
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }

    uint8_t buf[7 + 132];
    buf[0] = CMD_SEND_CHANNEL_TXT_MSG;
    buf[1] = 0x00;
    buf[2] = channel_idx;
    uint32_t ts = (uint32_t)time(NULL);
    if (ts < 1700000000UL) ts = 1765300000UL + (uint32_t)(esp_timer_get_time() / 1000000ULL);
    buf[3] = (uint8_t)(ts & 0xFF);
    buf[4] = (uint8_t)((ts >> 8) & 0xFF);
    buf[5] = (uint8_t)((ts >> 16) & 0xFF);
    buf[6] = (uint8_t)((ts >> 24) & 0xFF);
    memcpy(buf + 7, text, tlen);

    if (!send_raw(buf, 7 + tlen)) return false;

    mc_message_t m;
    memset(&m, 0, sizeof(m));
    m.id = s_next_msg_id++;
    m.type = MC_MSG_CHANNEL;
    m.channel_idx = channel_idx;
    m.outgoing = true;
    m.timestamp = ts;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        strncpy(m.sender, s_state.self_name[0] ? s_state.self_name : "Ty", sizeof(m.sender) - 1);
        if (channel_idx < MC_MAX_CHANNELS && s_channels[channel_idx][0]) {
            strncpy(m.channel_name, s_channels[channel_idx], sizeof(m.channel_name) - 1);
        } else {
            snprintf(m.channel_name, sizeof(m.channel_name), "Ch#%u", channel_idx);
        }
        strncpy(m.text, text, sizeof(m.text) - 1);
        push_message_locked(&m);
        xSemaphoreGive(s_mtx);
    }
    log_msg_to_sd(&m);
    if (s_ui_cb) s_ui_cb();
    return true;
}

bool mc_proto_send_dm(const uint8_t pubkey_prefix[6], const char *text)
{
    if (!pubkey_prefix || !text || !text[0]) return false;
    size_t tlen = strlen(text);
    if (tlen > 130) tlen = 130;

    uint8_t buf[13 + 132];
    buf[0] = CMD_SEND_TXT_MSG;
    buf[1] = 0x00;
    buf[2] = 0x00;
    uint32_t ts = (uint32_t)time(NULL);
    if (ts < 1700000000UL) ts = 1765300000UL + (uint32_t)(esp_timer_get_time() / 1000000ULL);
    buf[3] = (uint8_t)(ts & 0xFF);
    buf[4] = (uint8_t)((ts >> 8) & 0xFF);
    buf[5] = (uint8_t)((ts >> 16) & 0xFF);
    buf[6] = (uint8_t)((ts >> 24) & 0xFF);
    memcpy(buf + 7, pubkey_prefix, 6);
    memcpy(buf + 13, text, tlen);

    mc_message_t m;
    memset(&m, 0, sizeof(m));
    m.id = s_next_msg_id++;
    m.type = MC_MSG_DM;
    m.outgoing = true;
    m.ack_state = 1; // waiting for PUSH_SEND_CONFIRMED
    m.timestamp = ts;
    memcpy(m.sender_prefix, pubkey_prefix, 6);
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        char to_name[28];
        lookup_contact_name_locked(pubkey_prefix, to_name, sizeof(to_name));
        snprintf(m.sender, sizeof(m.sender), "-> %s", to_name);
        strncpy(m.channel_name, "DM", sizeof(m.channel_name) - 1);
        strncpy(m.text, text, sizeof(m.text) - 1);
        push_message_locked(&m);
        if (s_msg_count > 0) s_pending_ack_deadlines[s_msg_count - 1] = now_ms + 16000;
        s_pending_ack_msg_id = m.id;
        xSemaphoreGive(s_mtx);
    }

    bool tx_ok = send_raw(buf, 13 + tlen);
    if (!tx_ok) {
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            for (int i = s_msg_count - 1; i >= 0; i--) {
                if (s_msgs[i].id == m.id) {
                    s_msgs[i].ack_state = 3; // Transport send error
                    s_pending_ack_deadlines[i] = 0;
                    break;
                }
            }
            if (s_pending_ack_msg_id == m.id) s_pending_ack_msg_id = 0;
            s_state.ack_version++;
            xSemaphoreGive(s_mtx);
        }
        if (s_ui_cb) s_ui_cb();
        return false;
    }

    log_msg_to_sd(&m);
    if (s_ui_cb) s_ui_cb();
    return true;
}

bool mc_proto_send_advert(void)
{
    uint8_t pkt[2] = { CMD_SEND_SELF_ADVERT, 0x01 };
    bool ok = send_raw(pkt, sizeof(pkt));
    if (ok) {
        add_system_msg("Flood Advert wysłany!");
        notify_trigger(NOTIFY_EVENT_ADVERT);
    }
    return ok;
}

bool mc_proto_set_path_hash_mode(uint8_t mode)
{
    if (mode > 2) return false;
    uint8_t pkt[3] = { CMD_SET_PATH_HASH_MODE, 0x00, mode };
    bool ok = send_raw(pkt, sizeof(pkt));
    if (ok) {
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_state.path_hash_mode = mode;
            s_state.has_path_hash_mode = true;
            xSemaphoreGive(s_mtx);
        }
        ESP_LOGI(TAG, "Set path_hash_mode=%u (%uB)", (unsigned)mode, (unsigned)(mode + 1));
        if (s_ui_cb) s_ui_cb();
    }
    return ok;
}

static bool append_unique_region(char out_arr[][32], int *cnt, int max_out, const char *raw)
{
    if (*cnt >= max_out) return false;
    char norm[32];
    normalize_region_name(raw, norm, sizeof(norm));
    if (!norm[0]) return false;
    for (int i = 0; i < *cnt; i++) {
        if (strcasecmp(out_arr[i], norm) == 0) return false;
    }
    strncpy(out_arr[*cnt], norm, 31);
    out_arr[*cnt][31] = '\0';
    (*cnt)++;
    return true;
}

int mc_proto_get_regions(char out_arr[][32], int max_out)
{
    if (!out_arr || max_out <= 0) return 0;
    int cnt = 0;
    // Index 0 is always "" -> Global (unscoped)
    out_arr[cnt++][0] = '\0';

    // Include auto-detected radio default scope first if set
    char def_sc[32] = {0};
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        strncpy(def_sc, s_state.default_scope, sizeof(def_sc) - 1);
        xSemaphoreGive(s_mtx);
    }
    if (def_sc[0]) append_unique_region(out_arr, &cnt, max_out, def_sc);

    // 1. Check /sdcard/meshdeck/regions.txt (one region per line; lines starting with // or ; are comments)
    bool loaded_sd = false;
    if (g_sd_mounted && g_spi_mutex && xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(150)) == pdTRUE) {
        FILE *f = fopen(SD_REGIONS_TXT, "r");
        if (f) {
            char line[64];
            while (cnt < max_out && fgets(line, sizeof(line), f)) {
                char *p = line;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '\0' || *p == '\r' || *p == '\n' || *p == ';' || (p[0] == '/' && p[1] == '/')) continue;
                append_unique_region(out_arr, &cnt, max_out, p);
                loaded_sd = true;
            }
            fclose(f);
        }
        xSemaphoreGive(g_spi_mutex);
    }

    // 2. Fallback to NVS regions_csv (editable in Web Setup Portal 192.168.4.1)
    if (!loaded_sd) {
        char csv[128];
        strncpy(csv, g_cfg.regions_csv[0] ? g_cfg.regions_csv : "europe,pl,pl-ds,wro,zachod", sizeof(csv) - 1);
        csv[sizeof(csv) - 1] = '\0';
        char *tok = strtok(csv, ",;\r\n");
        while (tok && cnt < max_out) {
            append_unique_region(out_arr, &cnt, max_out, tok);
            tok = strtok(NULL, ",;\r\n");
        }
    }
    return cnt;
}

void mc_proto_get_channel_region(uint8_t ch_idx, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (ch_idx >= MC_MAX_CHANNELS) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        strncpy(out, s_chan_regions[ch_idx], out_sz - 1);
        out[out_sz - 1] = '\0';
        xSemaphoreGive(s_mtx);
    }
}

void mc_proto_set_channel_region(uint8_t ch_idx, const char *region_name)
{
    if (ch_idx >= MC_MAX_CHANNELS) return;
    char norm[32];
    normalize_region_name(region_name, norm, sizeof(norm));
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        strncpy(s_chan_regions[ch_idx], norm, sizeof(s_chan_regions[ch_idx]) - 1);
        s_chan_regions[ch_idx][sizeof(s_chan_regions[ch_idx]) - 1] = '\0';
        xSemaphoreGive(s_mtx);
    }
    save_chregs_to_sd();
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_cycle_channel_region(uint8_t ch_idx)
{
    if (ch_idx >= MC_MAX_CHANNELS) return;
    char regs[MC_MAX_REGIONS][32];
    int n = mc_proto_get_regions(regs, MC_MAX_REGIONS);
    if (n <= 0) return;

    char cur[32];
    mc_proto_get_channel_region(ch_idx, cur, sizeof(cur));
    int pos = 0;
    for (int i = 0; i < n; i++) {
        if (strcasecmp(regs[i], cur) == 0) { pos = i; break; }
    }
    int next = (pos + 1) % n;
    mc_proto_set_channel_region(ch_idx, regs[next]);
}

void mc_proto_inject_test_msg(bool is_dm)
{
    mc_message_t m;
    memset(&m, 0, sizeof(m));
    m.id = s_next_msg_id++;
    uint32_t now_s = (uint32_t)time(NULL);
    m.timestamp = (now_s > 1700000000UL) ? now_s : 0;
    m.has_snr = true;
    m.snr = is_dm ? 9.5f : 6.25f;
    m.has_hops = true;
    m.hops = is_dm ? 1 : 3;
    if (is_dm) {
        m.type = MC_MSG_DM;
        strncpy(m.channel_name, "DM", sizeof(m.channel_name) - 1);
        strncpy(m.sender, "Heltec-V4", sizeof(m.sender) - 1);
        strncpy(m.text, "Test DM! LED + dźwięk OK.", sizeof(m.text) - 1);
    } else {
        m.type = MC_MSG_CHANNEL;
        m.channel_idx = 0;
        strncpy(m.channel_name, "Public", sizeof(m.channel_name) - 1);
        strncpy(m.sender, "MeshNode-PL", sizeof(m.sender) - 1);
        strncpy(m.text, "Test kanału Public – żółć ąćęłńóśźż!", sizeof(m.text) - 1);
    }
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        push_message_locked(&m);
        if (is_dm) { s_state.rx_dm_count++; s_state.unread_dm++; }
        else { s_state.rx_chan_count++; s_state.unread_chan++; s_chan_unread[0]++; }
        xSemaphoreGive(s_mtx);
    }
    log_msg_to_sd(&m);
    notify_trigger(is_dm ? NOTIFY_EVENT_DM_MSG : NOTIFY_EVENT_CHANNEL_MSG);
    if (s_ui_cb) s_ui_cb();
}

void mc_proto_get_state(mc_state_t *out)
{
    if (!out) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_state;
        xSemaphoreGive(s_mtx);
    }
}

int mc_proto_get_messages(mc_message_t *out_arr, int max_out)
{
    int n = 0;
    if (!s_msgs || !out_arr || max_out <= 0) return 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        n = (s_msg_count < max_out) ? s_msg_count : max_out;
        int start = s_msg_count - n;
        for (int i = 0; i < n; i++) {
            out_arr[i] = s_msgs[start + i];
        }
        xSemaphoreGive(s_mtx);
    }
    return n;
}

int mc_proto_get_channels(mc_channel_info_t *out_arr, int max_out)
{
    int n = 0;
    if (!out_arr || max_out <= 0) return 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < MC_MAX_CHANNELS && n < max_out; i++) {
            if (s_channel_valid[i] && s_channels[i][0]) {
                out_arr[n].idx = (uint8_t)i;
                strncpy(out_arr[n].name, s_channels[i], sizeof(out_arr[n].name) - 1);
                out_arr[n].name[sizeof(out_arr[n].name) - 1] = '\0';
                out_arr[n].unread = s_chan_unread[i];
                n++;
            }
        }
        xSemaphoreGive(s_mtx);
    }
    return n;
}

static int contact_cmp(const void *a, const void *b)
{
    const mc_contact_t *ca = (const mc_contact_t *)a;
    const mc_contact_t *cb = (const mc_contact_t *)b;
    // 1. Favorites first!
    if (ca->favorite != cb->favorite) return cb->favorite ? 1 : -1;
    // 2. Chat contacts (1) before Room (3) and Repeater (2)
    int pa = (ca->type == 1) ? 0 : (ca->type == 3 ? 1 : 2);
    int pb = (cb->type == 1) ? 0 : (cb->type == 3 ? 1 : 2);
    if (pa != pb) return pa - pb;
    // 3. Most recently seen first
    if (ca->last_seen != cb->last_seen) return (cb->last_seen > ca->last_seen) ? 1 : -1;
    return strcasecmp(ca->name, cb->name);
}

int mc_proto_get_contacts(mc_contact_t *out_arr, int max_out)
{
    int n = 0;
    if (!out_arr || max_out <= 0) return 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        n = (s_contact_count < max_out) ? s_contact_count : max_out;
        memcpy(out_arr, s_contacts, sizeof(mc_contact_t) * n);
        xSemaphoreGive(s_mtx);
    }
    if (n > 1) {
        qsort(out_arr, (size_t)n, sizeof(mc_contact_t), contact_cmp);
    }
    return n;
}

bool mc_proto_toggle_contact_fav(const uint8_t pubkey_prefix[6])
{
    if (!pubkey_prefix) return false;
    bool new_fav = false;
    bool changed = false;

    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < s_contact_count; i++) {
            if (memcmp(s_contacts[i].pubkey, pubkey_prefix, 6) == 0) {
                new_fav = !s_contacts[i].favorite;
                s_contacts[i].favorite = new_fav;
                changed = true;
                // Record override
                int ov = -1;
                for (int j = 0; j < s_fav_ov_cnt; j++) {
                    if (memcmp(s_fav_ov[j].prefix, pubkey_prefix, 6) == 0) { ov = j; break; }
                }
                if (ov < 0 && s_fav_ov_cnt < MAX_LOCAL_FAVS) {
                    ov = s_fav_ov_cnt++;
                    memcpy(s_fav_ov[ov].prefix, pubkey_prefix, 6);
                }
                if (ov >= 0) {
                    s_fav_ov[ov].state = new_fav ? 1 : -1;
                }
                break;
            }
        }
        xSemaphoreGive(s_mtx);
    }

    if (changed) {
        save_favs_to_sd();
        if (s_ui_cb) s_ui_cb();
    }
    return new_fav;
}

void mc_proto_clear_unread(bool clear_chan, bool clear_dm)
{
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (clear_chan) {
            s_state.unread_chan = 0;
            memset(s_chan_unread, 0, sizeof(s_chan_unread));
        }
        if (clear_dm) {
            s_state.unread_dm = 0;
            memset(s_dm_unread, 0, sizeof(s_dm_unread));
            s_dm_unread_cnt = 0;
        }
        xSemaphoreGive(s_mtx);
    }
}

void mc_proto_clear_dm_unread_for(const uint8_t prefix[6])
{
    if (!prefix) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int u = 0; u < s_dm_unread_cnt; u++) {
            if (memcmp(s_dm_unread[u].prefix, prefix, 6) == 0) {
                uint16_t c = s_dm_unread[u].unread;
                s_dm_unread[u].unread = 0;
                if (s_state.unread_dm >= c) s_state.unread_dm -= c;
                else s_state.unread_dm = 0;
                break;
            }
        }
        xSemaphoreGive(s_mtx);
    }
}

static int dm_thread_cmp(const void *a, const void *b)
{
    const mc_dm_thread_t *ta = (const mc_dm_thread_t *)a;
    const mc_dm_thread_t *tb = (const mc_dm_thread_t *)b;
    if ((ta->unread > 0) != (tb->unread > 0)) return (tb->unread > 0) ? 1 : -1;
    if (ta->last_ts != tb->last_ts) return (tb->last_ts > ta->last_ts) ? 1 : -1;
    return strcasecmp(ta->name, tb->name);
}

int mc_proto_get_dm_threads(mc_dm_thread_t *out_arr, int max_out)
{
    int n = 0;
    if (!s_msgs || !out_arr || max_out <= 0) return 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < s_msg_count; i++) {
            const mc_message_t *m = &s_msgs[i];
            if (m->type != MC_MSG_DM) continue;
            int found = -1;
            for (int j = 0; j < n; j++) {
                if (memcmp(out_arr[j].prefix, m->sender_prefix, 6) == 0) {
                    found = j;
                    break;
                }
            }
            if (found < 0) {
                if (n >= max_out) continue;
                found = n++;
                memset(&out_arr[found], 0, sizeof(mc_dm_thread_t));
                memcpy(out_arr[found].prefix, m->sender_prefix, 6);
                lookup_contact_name_locked(m->sender_prefix, out_arr[found].name, sizeof(out_arr[found].name));
                // Check unread for this prefix
                for (int u = 0; u < s_dm_unread_cnt; u++) {
                    if (memcmp(s_dm_unread[u].prefix, m->sender_prefix, 6) == 0) {
                        out_arr[found].unread = s_dm_unread[u].unread;
                        break;
                    }
                }
            }
            out_arr[found].msg_count++;
            out_arr[found].last_ts = m->timestamp;
            snprintf(out_arr[found].last_text, sizeof(out_arr[found].last_text), "%s%.60s",
                     m->outgoing ? "> " : "", m->text);
        }
        xSemaphoreGive(s_mtx);
    }
    if (n > 1) {
        qsort(out_arr, (size_t)n, sizeof(mc_dm_thread_t), dm_thread_cmp);
    }
    return n;
}

void mc_proto_clear_channel_unread(uint8_t ch_idx)
{
    if (ch_idx >= MC_MAX_CHANNELS) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        uint16_t u = s_chan_unread[ch_idx];
        s_chan_unread[ch_idx] = 0;
        if (s_state.unread_chan >= u) s_state.unread_chan -= u;
        else s_state.unread_chan = 0;
        xSemaphoreGive(s_mtx);
    }
}

int mc_proto_get_channel_name(uint8_t idx, char *out, size_t out_sz)
{
    if (idx >= MC_MAX_CHANNELS || !out || out_sz == 0) return 0;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_channels[idx][0]) {
            strncpy(out, s_channels[idx], out_sz - 1);
            out[out_sz - 1] = '\0';
        } else {
            snprintf(out, out_sz, "Ch#%u", idx);
        }
        xSemaphoreGive(s_mtx);
    }
    return (int)strlen(out);
}

bool mc_proto_get_last_dm_sender(uint8_t out_prefix[6], char *out_name, size_t name_sz)
{
    bool found = false;
    if (!s_msgs) return false;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        for (int i = s_msg_count - 1; i >= 0; i--) {
            if (s_msgs[i].type == MC_MSG_DM && !s_msgs[i].outgoing) {
                memcpy(out_prefix, s_msgs[i].sender_prefix, 6);
                strncpy(out_name, s_msgs[i].sender, name_sz - 1);
                out_name[name_sz - 1] = '\0';
                found = true;
                break;
            }
        }
        xSemaphoreGive(s_mtx);
    }
    return found;
}
