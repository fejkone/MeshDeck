#include "ui_desk.h"
#include "app_config.h"
#include "mc_proto.h"
#include "mc_ble.h"
#include "mc_wifi.h"
#include "notify.h"
#include "lvgl.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

static const char *TAG = "MESHDECK_UI";

// Custom anti-aliased Segoe UI fonts (Polish UTF-8 + ★/☆ stars + 48px/72px bold clock)
LV_FONT_DECLARE(font_pl_12);
LV_FONT_DECLARE(font_pl_14);
LV_FONT_DECLARE(font_pl_16);
LV_FONT_DECLARE(font_clock_48);
LV_FONT_DECLARE(font_clock_72);

#define FONT_SM       (&font_pl_12)
#define FONT_MD       (&font_pl_14)
#define FONT_LG       (&font_pl_16)
#define FONT_CLOCK    (&font_clock_48)
#define FONT_CLOCK_LG (&font_clock_72)

// Bilingual EN (0) / PL (1) live translation helper
#define TR(en, pl)  ((g_cfg.lang == 1) ? (pl) : (en))

#define COL_BG         lv_color_hex(0x060B14)
#define COL_BAR        lv_color_hex(0x0C1726)
#define COL_CARD_CHAN  lv_color_hex(0x0F1E32)
#define COL_CARD_DM    lv_color_hex(0x22122A)
#define COL_CARD_OUT   lv_color_hex(0x0E241E)
#define COL_CARD_SYS   lv_color_hex(0x131B26)
#define COL_BORDER     lv_color_hex(0x263B54)
#define COL_TEXT       lv_color_hex(0xEAF3FF)
#define COL_MUTED      lv_color_hex(0x8EA3BC)
#define COL_CYAN       lv_color_hex(0x00BCD4)
#define COL_MAGENTA    lv_color_hex(0xFF4081)
#define COL_GREEN      lv_color_hex(0x4CAF50)
#define COL_AMBER      lv_color_hex(0xFFC107)
#define COL_AMBER_BTN  lv_color_hex(0xB45309) // High-contrast dark amber for white button labels
#define COL_RED        lv_color_hex(0xF44336)
#define COL_BLUE       lv_color_hex(0x2196F3)
#define COL_PURPLE     lv_color_hex(0xBA68C8)

typedef enum {
    VIEW_ALL = 0,
    VIEW_CHATS = 1,     // Android-style list of channels & DMs
    VIEW_ONE_CHAN = 2,  // Messages filtered to s_selected_chan_idx
    VIEW_DM = 3,        // Per-contact DM threads list (v1.2)
    VIEW_CONTACTS = 4,  // Contacts & Favorites list (replaces Adv on bottom bar!)
    VIEW_ONE_DM = 5,    // Messages filtered to s_selected_dm_prefix (v1.2)
} chat_view_t;

typedef enum {
    CFILT_ALL = 0,
    CFILT_FAV = 1,
    CFILT_CHAT = 2,
    CFILT_REP = 3,
} contact_filter_t;

static volatile bool s_dirty_chat = false;
static volatile bool s_dirty_scan = false;
static volatile bool s_dirty_pin = false;
static volatile bool s_pin_want_open = false;
static volatile uint32_t s_pin_numcmp_code = 0;

static chat_view_t s_view = VIEW_ALL;
static contact_filter_t s_cfilt = CFILT_ALL;
static int s_contact_page = 0;
static uint8_t s_selected_chan_idx = 0;
static char s_selected_chan_name[33] = "Public";
static uint8_t s_selected_dm_prefix[6] = {0};
static char s_selected_dm_name[36] = {0};
static uint32_t s_last_rendered_msg_id = 0;
static uint32_t s_last_rendered_ack_ver = 0;
static uint16_t s_last_rendered_ch_cnt = 0;
static uint16_t s_last_rendered_contact_cnt = 0;
static chat_view_t s_last_rendered_view = VIEW_ALL;
static char s_last_empty_status[48] = {0};
static uint32_t s_last_rx_total = 0;

// Screensaver / Desk Clock standby state
static volatile int64_t s_last_activity_ms = 0;
static volatile bool s_clock_active = false;
static volatile bool s_want_wake_clock = false;
static int64_t s_last_clock_tick_ms = 0;
static lv_obj_t *s_clock_scr = NULL;
static lv_obj_t *s_clock_time_lbl = NULL;
static lv_obj_t *s_clock_sec_lbl = NULL;
static lv_obj_t *s_clock_sub_lbl = NULL;
static lv_obj_t *s_clock_msg_lbl = NULL;
static lv_obj_t *s_clock_dot = NULL;
static lv_obj_t *s_clock_hand_h = NULL;
static lv_obj_t *s_clock_hand_m = NULL;
static lv_obj_t *s_clock_hand_s = NULL;
static lv_point_t s_pts_h[2];
static lv_point_t s_pts_m[2];
static lv_point_t s_pts_s[2];
static lv_coord_t s_dial_r = 74;

// Main screen widgets
static lv_obj_t *s_status_dot = NULL;
static lv_obj_t *s_title_lbl = NULL;
static lv_obj_t *s_batt_lbl = NULL;
static lv_obj_t *s_chat_list = NULL;
static lv_obj_t *s_btn_all = NULL;
static lv_obj_t *s_btn_chats = NULL;
static lv_obj_t *s_btn_dm = NULL;
static lv_obj_t *s_btn_nodes = NULL;
static lv_obj_t *s_lbl_chats = NULL;
static lv_obj_t *s_lbl_dm = NULL;
static lv_obj_t *s_lbl_nodes = NULL;

// Settings & Info overlay widgets
static lv_obj_t *s_settings_scr = NULL;
static lv_obj_t *s_info_scr = NULL;
static lv_obj_t *s_ble_list_box = NULL;
static lv_obj_t *s_led_btn_lbl = NULL;
static lv_obj_t *s_snd_btn_lbl = NULL;
static lv_obj_t *s_br_btn_lbl = NULL;
static lv_obj_t *s_ss_btn_lbl = NULL;
static lv_obj_t *s_clk_btn_lbl = NULL;
static lv_obj_t *s_hash_btn_lbl = NULL;
static lv_obj_t *s_tz_btn_lbl = NULL;
static lv_obj_t *s_scan_btn_lbl = NULL;

// Reply modal widgets
static lv_obj_t *s_reply_scr = NULL;
static lv_obj_t *s_reply_ta = NULL;
static lv_obj_t *s_reply_kb = NULL;
static lv_obj_t *s_reply_tgt_btn = NULL;
static lv_obj_t *s_reply_tgt_lbl = NULL;
static lv_obj_t *s_reply_reg_btn = NULL;
static lv_obj_t *s_reply_reg_lbl = NULL;
static lv_obj_t *s_reply_pl_btn = NULL;
static bool s_reply_kb_pl = false;
static lv_font_t s_kb_font_pl;
static bool s_kb_font_inited = false;
static bool s_reply_to_dm = false;
static bool s_reply_has_custom_dm = false;
static uint8_t s_reply_dm_prefix[6];
static char s_reply_dm_name[36] = {0};
static uint8_t s_reply_chan_idx = 0;
static int s_reply_chan_pos = 0;
static mc_channel_info_t s_reply_chans[MC_MAX_CHANNELS];
static int s_reply_chan_cnt = 0;

// BLE Dynamic PIN Pairing Modal widgets
static lv_obj_t *s_pin_scr = NULL;
static lv_obj_t *s_pin_disp_lbl = NULL;
static lv_obj_t *s_pin_ok_btn = NULL;
static char s_pin_digits[8] = {0};
static int s_pin_len = 0;
static uint32_t s_pin_modal_numcmp = 0;

// Scratch buffers (s_msg_buf & s_contact_buf allocated in PSRAM)
static mc_message_t *s_msg_buf = NULL;
static mc_contact_t *s_contact_buf = NULL;
static int s_contact_buf_cnt = 0;
static mc_channel_info_t s_chan_buf[MC_MAX_CHANNELS];
static mc_dm_thread_t s_dm_threads[32];
static int s_dm_thread_cnt = 0;
static mc_ble_dev_t s_scan_buf[MC_BLE_MAX_SCAN];
static char s_qreplies[4][28];

static void refresh_chat_ui(void);
static void refresh_ble_scan_list(void);
static void open_settings_screen(void);
static void open_info_screen(void);
static void open_reply_modal(void);
static void open_reply_for_dm(const uint8_t prefix[6], const char *name);
static void open_pin_modal(uint32_t numcmp_code);
static void close_pin_modal(void);
static void open_clock_screensaver(void);
static void close_clock_screensaver(void);
static void update_clock_screensaver(void);

static lv_color_t channel_accent_color(uint8_t ch_idx)
{
    static const uint32_t pal[7] = {
        0x00BCD4, // 0: Public (Cyan)
        0x00E676, // 1: Emerald
        0xFFB300, // 2: Amber
        0x42A5F5, // 3: Sky Blue
        0xBA68C8, // 4: Purple
        0xFF7043, // 5: Coral
        0x26A69A, // 6: Teal
    };
    return lv_color_hex(pal[ch_idx % 7]);
}

static bool format_hhmm(uint32_t unix_ts, char out[8])
{
    if (unix_ts < 1700000000UL) {
        out[0] = '\0';
        return false;
    }
    int64_t local_s = (int64_t)unix_ts + (int64_t)g_cfg.tz_offset_h * 3600LL;
    if (local_s < 0) local_s = 0;
    uint32_t day_s = (uint32_t)(local_s % 86400LL);
    uint32_t hh = day_s / 3600U;
    uint32_t mm = (day_s % 3600U) / 60U;
    snprintf(out, 8, "%02u:%02u", (unsigned)hh, (unsigned)mm);
    return true;
}

// Keeps ASCII, '\n', Latin-1 + Latin-Extended-A (Polish), punctuation (U+2013..U+2026, €), and ★/☆ (U+2605/2606).
static void sanitize_utf8_for_font(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0, o = 0;
    while (src[i] && o + 1 < dst_sz) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            if (c == '\n' || (c >= 0x20 && c <= 0x7E)) {
                dst[o++] = (char)c;
            }
            i++;
        } else if ((c & 0xE0) == 0xC0 && src[i + 1]) {
            uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)src[i + 1] & 0x3F);
            if (cp >= 0x00A0 && cp <= 0x017F && o + 2 < dst_sz) {
                dst[o++] = src[i];
                dst[o++] = src[i + 1];
            }
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && src[i + 1] && src[i + 2]) {
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                          (((uint32_t)((unsigned char)src[i + 1] & 0x3F)) << 6) |
                          ((unsigned char)src[i + 2] & 0x3F);
            if (((cp >= 0x2013 && cp <= 0x2026) || cp == 0x20AC || cp == 0x2605 || cp == 0x2606) && o + 3 < dst_sz) {
                dst[o++] = src[i];
                dst[o++] = src[i + 1];
                dst[o++] = src[i + 2];
            }
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && src[i + 1] && src[i + 2] && src[i + 3]) {
            i += 4;
        } else {
            i++;
        }
    }
    dst[o] = '\0';
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *text, lv_coord_t w, lv_coord_t h,
                          lv_color_t bg, lv_event_cb_t cb, void *ud, lv_obj_t **out_lbl)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, COL_BORDER, 0);
    lv_obj_set_style_radius(b, 6, 0);
    lv_obj_set_style_pad_all(b, 2, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, COL_TEXT, 0);
    lv_obj_set_style_text_font(l, FONT_SM, 0);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    if (out_lbl) *out_lbl = l;
    return b;
}

static void update_view_styles(void)
{
    if (!s_btn_all) return;
    lv_obj_set_style_bg_color(s_btn_all,   s_view == VIEW_ALL ? COL_BLUE : COL_CARD_SYS, 0);
    lv_obj_set_style_bg_color(s_btn_chats, (s_view == VIEW_CHATS || s_view == VIEW_ONE_CHAN) ? COL_CYAN : COL_CARD_SYS, 0);
    lv_obj_set_style_bg_color(s_btn_dm,    (s_view == VIEW_DM || s_view == VIEW_ONE_DM) ? COL_MAGENTA : COL_CARD_SYS, 0);
    lv_obj_set_style_bg_color(s_btn_nodes, s_view == VIEW_CONTACTS ? COL_AMBER_BTN : COL_CARD_SYS, 0);
}

static void force_redraw_chat(void)
{
    s_last_rendered_msg_id = 0xFFFFFFFFUL;
    refresh_chat_ui();
}

static void on_view_click(lv_event_t *e)
{
    chat_view_t nv = (chat_view_t)(intptr_t)lv_event_get_user_data(e);
    s_view = nv;
    if (s_view == VIEW_ALL) mc_proto_clear_unread(true, true);
    update_view_styles();
    force_redraw_chat();
}

static void on_open_channel_click(lv_event_t *e)
{
    uint8_t ch_idx = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    s_selected_chan_idx = ch_idx;
    mc_proto_get_channel_name(ch_idx, s_selected_chan_name, sizeof(s_selected_chan_name));
    mc_proto_clear_channel_unread(ch_idx);
    s_view = VIEW_ONE_CHAN;
    update_view_styles();
    force_redraw_chat();
}

static void on_open_dm_click(lv_event_t *e)
{
    (void)e;
    s_view = VIEW_DM;
    update_view_styles();
    force_redraw_chat();
}

static void on_open_dm_thread_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_dm_thread_cnt) return;
    memcpy(s_selected_dm_prefix, s_dm_threads[idx].prefix, 6);
    strncpy(s_selected_dm_name, s_dm_threads[idx].name, sizeof(s_selected_dm_name) - 1);
    s_selected_dm_name[sizeof(s_selected_dm_name) - 1] = '\0';
    mc_proto_clear_dm_unread_for(s_selected_dm_prefix);
    s_view = VIEW_ONE_DM;
    update_view_styles();
    force_redraw_chat();
}

static void on_back_to_dm_list_click(lv_event_t *e)
{
    (void)e;
    s_view = VIEW_DM;
    update_view_styles();
    force_redraw_chat();
}

static void on_back_to_chats_click(lv_event_t *e)
{
    (void)e;
    s_view = VIEW_CHATS;
    update_view_styles();
    force_redraw_chat();
}

static void on_cfilt_click(lv_event_t *e)
{
    s_cfilt = (contact_filter_t)(intptr_t)lv_event_get_user_data(e);
    s_contact_page = 0;
    force_redraw_chat();
}

static void on_cpage_click(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    s_contact_page += delta;
    if (s_contact_page < 0) s_contact_page = 0;
    force_redraw_chat();
}

static void on_contact_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_contact_buf || idx < 0 || idx >= s_contact_buf_cnt) return;
    open_reply_for_dm(s_contact_buf[idx].pubkey, s_contact_buf[idx].name);
}

static void on_contact_star_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_contact_buf || idx < 0 || idx >= s_contact_buf_cnt) return;
    mc_proto_toggle_contact_fav(s_contact_buf[idx].pubkey);
    force_redraw_chat();
}

static void on_cfg_click(lv_event_t *e)
{
    (void)e;
    open_settings_screen();
}

static void on_reply_open_click(lv_event_t *e)
{
    (void)e;
    s_reply_has_custom_dm = false;
    open_reply_modal();
}

// ============================================================================
// Desk Clock Screensaver (Standby HUD + Auto-Dim PWM Backlight)
// ============================================================================

static void update_clock_screensaver(void)
{
    if (!s_clock_scr) return;

    mc_state_t st;
    mc_proto_get_state(&st);

    if (s_clock_dot) {
        lv_obj_set_style_bg_color(s_clock_dot, st.connected ? COL_GREEN : COL_RED, 0);
    }

    uint32_t now_s = (uint32_t)time(NULL);
    bool has_time = (now_s >= 1700000000UL);
    uint32_t hh = 0, mm = 0, ss = 0;
    if (has_time) {
        int64_t local_s = (int64_t)now_s + (int64_t)g_cfg.tz_offset_h * 3600LL;
        if (local_s < 0) local_s = 0;
        uint32_t day_s = (uint32_t)(local_s % 86400LL);
        hh = day_s / 3600U;
        mm = (day_s % 3600U) / 60U;
        ss = day_s % 60U;
    }

    if (g_cfg.clock_style == 2 && s_clock_hand_h && s_clock_hand_m && s_clock_hand_s) {
        // Analog watch face: update hands
        const float PI = 3.14159265f;
        float ah = (((float)(hh % 12U) + (float)mm / 60.0f) * 30.0f - 90.0f) * PI / 180.0f;
        float am = (((float)mm + (float)ss / 60.0f) * 6.0f - 90.0f) * PI / 180.0f;
        float as = ((float)ss * 6.0f - 90.0f) * PI / 180.0f;
        lv_coord_t c = s_dial_r;

        s_pts_h[0].x = c; s_pts_h[0].y = c;
        s_pts_h[1].x = c + (lv_coord_t)(cosf(ah) * (s_dial_r * 0.52f));
        s_pts_h[1].y = c + (lv_coord_t)(sinf(ah) * (s_dial_r * 0.52f));
        lv_line_set_points(s_clock_hand_h, s_pts_h, 2);

        s_pts_m[0].x = c; s_pts_m[0].y = c;
        s_pts_m[1].x = c + (lv_coord_t)(cosf(am) * (s_dial_r * 0.74f));
        s_pts_m[1].y = c + (lv_coord_t)(sinf(am) * (s_dial_r * 0.74f));
        lv_line_set_points(s_clock_hand_m, s_pts_m, 2);

        s_pts_s[0].x = c; s_pts_s[0].y = c;
        s_pts_s[1].x = c + (lv_coord_t)(cosf(as) * (s_dial_r * 0.84f));
        s_pts_s[1].y = c + (lv_coord_t)(sinf(as) * (s_dial_r * 0.84f));
        lv_line_set_points(s_clock_hand_s, s_pts_s, 2);

        if (s_clock_time_lbl) {
            char tbuf[12];
            if (has_time) snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", (unsigned)hh, (unsigned)mm, (unsigned)ss);
            else strcpy(tbuf, "--:--:--");
            lv_label_set_text(s_clock_time_lbl, tbuf);
        }
    } else if (s_clock_time_lbl) {
        char hhmm[8];
        if (has_time) snprintf(hhmm, sizeof(hhmm), "%02u:%02u", (unsigned)hh, (unsigned)mm);
        else strcpy(hhmm, "--:--");
        lv_label_set_text(s_clock_time_lbl, hhmm);

        if (s_clock_sec_lbl) {
            char sbuf[8];
            if (has_time) snprintf(sbuf, sizeof(sbuf), ":%02u", (unsigned)ss);
            else strcpy(sbuf, ":--");
            lv_label_set_text(s_clock_sec_lbl, sbuf);
        }
    }

    if (s_clock_sub_lbl) {
        char sub[112];
        char clean_self[32];
        sanitize_utf8_for_font(st.self_name[0] ? st.self_name : "MeshDeck", clean_self, sizeof(clean_self));
        if (st.battery_mv > 0) {
            int pct = ((int)st.battery_mv - 3300) * 100 / 900;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            if (g_cfg.clock_style == 2 && g_scr_w >= 300) {
                snprintf(sub, sizeof(sub), "%s\n%.2fV (%d%%)\nCh:%lu  DM:%lu",
                         clean_self, (float)st.battery_mv / 1000.0f, pct,
                         (unsigned long)st.unread_chan, (unsigned long)st.unread_dm);
            } else {
                snprintf(sub, sizeof(sub), "%s  %.2fV (%d%%)  |  Ch:%lu DM:%lu",
                         clean_self, (float)st.battery_mv / 1000.0f, pct,
                         (unsigned long)st.unread_chan, (unsigned long)st.unread_dm);
            }
        } else {
            snprintf(sub, sizeof(sub), "%s  |  %s", clean_self, st.status_text);
        }
        lv_label_set_text(s_clock_sub_lbl, sub);
    }

    if (s_clock_msg_lbl) {
        int n = mc_proto_get_messages(s_msg_buf, MC_MAX_MESSAGES);
        if (n > 0) {
            const mc_message_t *last = &s_msg_buf[n - 1];
            char csnd[36], ctxt[64], prev[160];
            sanitize_utf8_for_font(last->sender, csnd, sizeof(csnd));
            sanitize_utf8_for_font(last->text, ctxt, sizeof(ctxt));
            snprintf(prev, sizeof(prev), "[%s] %s: %s",
                     last->type == MC_MSG_DM ? "DM" : last->channel_name, csnd, ctxt);
            lv_label_set_text(s_clock_msg_lbl, prev);
        } else {
            lv_label_set_text(s_clock_msg_lbl, TR("Tap screen to wake", "Dotknij ekranu aby wybudzić"));
        }
    }
}

static void open_clock_screensaver(void)
{
    if (s_clock_scr || s_pin_scr || s_reply_scr || s_settings_scr || mc_wifi_is_portal_active()) return;

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;

    s_clock_scr = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_clock_scr, sw, sh);
    lv_obj_set_pos(s_clock_scr, 0, 0);
    lv_obj_set_style_bg_color(s_clock_scr, lv_color_black(), 0);
    lv_obj_set_style_border_width(s_clock_scr, 0, 0);
    lv_obj_set_style_pad_all(s_clock_scr, 10, 0);
    lv_obj_clear_flag(s_clock_scr, LV_OBJ_FLAG_SCROLLABLE);

    bool dark_off = (g_cfg.screensaver_s >= 1000);
    if (!dark_off) {
        // Top row: status dot + MeshDeck brand
        s_clock_dot = lv_obj_create(s_clock_scr);
        lv_obj_set_size(s_clock_dot, 10, 10);
        lv_obj_set_style_radius(s_clock_dot, 5, 0);
        lv_obj_set_style_border_width(s_clock_dot, 0, 0);
        lv_obj_set_style_bg_color(s_clock_dot, COL_GREEN, 0);
        lv_obj_align(s_clock_dot, LV_ALIGN_TOP_LEFT, 4, 4);

        lv_obj_t *brand = lv_label_create(s_clock_scr);
        lv_label_set_text(brand, "MeshDeck");
        lv_obj_set_style_text_color(brand, COL_MUTED, 0);
        lv_obj_set_style_text_font(brand, FONT_MD, 0);
        lv_obj_align(brand, LV_ALIGN_TOP_LEFT, 20, 0);

        if (g_cfg.clock_style == 2) {
            // === ANALOG WATCH FACE ===
            bool land = (sw >= 300);
            s_dial_r = land ? 72 : 80;
            lv_coord_t dsz = s_dial_r * 2;

            lv_obj_t *dial = lv_obj_create(s_clock_scr);
            lv_obj_set_size(dial, dsz, dsz);
            lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(dial, lv_color_hex(0x09111E), 0);
            lv_obj_set_style_border_color(dial, COL_CYAN, 0);
            lv_obj_set_style_border_width(dial, 2, 0);
            lv_obj_set_style_pad_all(dial, 0, 0);
            lv_obj_clear_flag(dial, LV_OBJ_FLAG_SCROLLABLE);
            if (land) lv_obj_align(dial, LV_ALIGN_LEFT_MID, 6, 2);
            else      lv_obj_align(dial, LV_ALIGN_TOP_MID, 0, 26);

            // 12 crisp hour markers
            const float PI = 3.14159265f;
            for (int h = 0; h < 12; h++) {
                float a = ((float)h * 30.0f - 90.0f) * PI / 180.0f;
                bool major = (h % 3 == 0);
                lv_coord_t msz = major ? 6 : 3;
                lv_coord_t mr = s_dial_r - 9;
                lv_coord_t mx = s_dial_r + (lv_coord_t)(cosf(a) * mr) - msz / 2;
                lv_coord_t my = s_dial_r + (lv_coord_t)(sinf(a) * mr) - msz / 2;
                lv_obj_t *tk = lv_obj_create(dial);
                lv_obj_set_size(tk, msz, msz);
                lv_obj_set_pos(tk, mx, my);
                lv_obj_set_style_radius(tk, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_border_width(tk, 0, 0);
                lv_obj_set_style_bg_color(tk, major ? COL_CYAN : COL_MUTED, 0);
                lv_obj_clear_flag(tk, LV_OBJ_FLAG_SCROLLABLE);
            }

            // Hour, Minute, Second hands
            s_clock_hand_h = lv_line_create(dial);
            lv_obj_set_style_line_color(s_clock_hand_h, COL_TEXT, 0);
            lv_obj_set_style_line_width(s_clock_hand_h, 4, 0);
            lv_obj_set_style_line_rounded(s_clock_hand_h, true, 0);

            s_clock_hand_m = lv_line_create(dial);
            lv_obj_set_style_line_color(s_clock_hand_m, COL_CYAN, 0);
            lv_obj_set_style_line_width(s_clock_hand_m, 3, 0);
            lv_obj_set_style_line_rounded(s_clock_hand_m, true, 0);

            s_clock_hand_s = lv_line_create(dial);
            lv_obj_set_style_line_color(s_clock_hand_s, COL_MAGENTA, 0);
            lv_obj_set_style_line_width(s_clock_hand_s, 1, 0);
            lv_obj_set_style_line_rounded(s_clock_hand_s, true, 0);

            // Center hub pin
            lv_obj_t *hub = lv_obj_create(dial);
            lv_obj_set_size(hub, 8, 8);
            lv_obj_set_style_radius(hub, 4, 0);
            lv_obj_set_style_border_width(hub, 0, 0);
            lv_obj_set_style_bg_color(hub, COL_MAGENTA, 0);
            lv_obj_center(hub);

            // Small digital readout + status/battery info
            s_clock_time_lbl = lv_label_create(s_clock_scr);
            lv_label_set_text(s_clock_time_lbl, "--:--:--");
            lv_obj_set_style_text_color(s_clock_time_lbl, COL_CYAN, 0);
            lv_obj_set_style_text_font(s_clock_time_lbl, FONT_LG, 0);

            s_clock_sub_lbl = lv_label_create(s_clock_scr);
            lv_label_set_text(s_clock_sub_lbl, "");
            lv_obj_set_style_text_color(s_clock_sub_lbl, COL_TEXT, 0);
            lv_obj_set_style_text_font(s_clock_sub_lbl, FONT_SM, 0);

            if (land) {
                lv_obj_align(s_clock_time_lbl, LV_ALIGN_RIGHT_MID, -10, -28);
                lv_obj_set_style_text_align(s_clock_sub_lbl, LV_TEXT_ALIGN_RIGHT, 0);
                lv_obj_align(s_clock_sub_lbl, LV_ALIGN_RIGHT_MID, -10, 18);
            } else {
                lv_obj_align(s_clock_time_lbl, LV_ALIGN_TOP_MID, 0, 198);
                lv_obj_set_style_text_align(s_clock_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_align(s_clock_sub_lbl, LV_ALIGN_TOP_MID, 0, 224);
            }
        } else {
            // === BIG 72px DIGITAL (Style 0) OR DIGITAL + SECONDS (Style 1) ===
            lv_obj_t *trow = lv_obj_create(s_clock_scr);
            lv_obj_set_size(trow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(trow, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(trow, 0, 0);
            lv_obj_set_style_pad_all(trow, 0, 0);
            lv_obj_set_style_pad_gap(trow, 4, 0);
            lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
            lv_obj_clear_flag(trow, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_align(trow, LV_ALIGN_CENTER, 0, -20);

            s_clock_time_lbl = lv_label_create(trow);
            lv_label_set_text(s_clock_time_lbl, "--:--");
            lv_obj_set_style_text_color(s_clock_time_lbl, COL_CYAN, 0);
            lv_obj_set_style_text_font(s_clock_time_lbl, FONT_CLOCK_LG, 0);

            if (g_cfg.clock_style == 1) {
                s_clock_sec_lbl = lv_label_create(trow);
                lv_label_set_text(s_clock_sec_lbl, ":--");
                lv_obj_set_style_text_color(s_clock_sec_lbl, COL_MUTED, 0);
                lv_obj_set_style_text_font(s_clock_sec_lbl, (sw >= 300) ? FONT_CLOCK : FONT_LG, 0);
                lv_obj_set_style_pad_bottom(s_clock_sec_lbl, (sw >= 300) ? 4 : 8, 0);
            }

            // Status & radio battery line
            s_clock_sub_lbl = lv_label_create(s_clock_scr);
            lv_label_set_text(s_clock_sub_lbl, "");
            lv_obj_set_style_text_color(s_clock_sub_lbl, COL_TEXT, 0);
            lv_obj_set_style_text_font(s_clock_sub_lbl, FONT_MD, 0);
            lv_obj_align(s_clock_sub_lbl, LV_ALIGN_CENTER, 0, 42);
        }

        // Last message line at bottom
        s_clock_msg_lbl = lv_label_create(s_clock_scr);
        lv_label_set_text(s_clock_msg_lbl, "");
        lv_obj_set_style_text_color(s_clock_msg_lbl, COL_MUTED, 0);
        lv_obj_set_style_text_font(s_clock_msg_lbl, FONT_SM, 0);
        lv_label_set_long_mode(s_clock_msg_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(s_clock_msg_lbl, sw - 24, 16);
        lv_obj_set_style_text_align(s_clock_msg_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s_clock_msg_lbl, LV_ALIGN_BOTTOM_MID, 0, -2);
    }

    s_clock_active = true;
    app_set_backlight(dark_off ? 0 : 18); // 0% = dark screen, 18% = dimmed Desk Clock
    if (!dark_off) update_clock_screensaver();
}

static void close_clock_screensaver(void)
{
    if (s_clock_scr) {
        lv_obj_del(s_clock_scr);
        s_clock_scr = NULL;
        s_clock_time_lbl = NULL;
        s_clock_sec_lbl = NULL;
        s_clock_sub_lbl = NULL;
        s_clock_msg_lbl = NULL;
        s_clock_dot = NULL;
        s_clock_hand_h = NULL;
        s_clock_hand_m = NULL;
        s_clock_hand_s = NULL;
    }
    s_clock_active = false;
    s_want_wake_clock = false;
    s_last_activity_ms = esp_timer_get_time() / 1000;
    app_set_backlight(g_cfg.brightness);
}

bool ui_desk_on_touch_activity(void)
{
    s_last_activity_ms = esp_timer_get_time() / 1000;
    if (s_clock_active) {
        s_want_wake_clock = true;
        return true; // Swallow wake tap
    }
    return false;
}

// ============================================================================
// Reply Modal (Quick Replies + QWERTY Keyboard + Channel / Contact DM Target)
// ============================================================================

static void close_reply_modal(lv_event_t *e)
{
    (void)e;
    if (s_reply_scr) {
        lv_obj_del(s_reply_scr);
        s_reply_scr = NULL;
        s_reply_ta = NULL;
        s_reply_kb = NULL;
        s_reply_tgt_btn = NULL;
        s_reply_tgt_lbl = NULL;
        s_reply_reg_btn = NULL;
        s_reply_reg_lbl = NULL;
        s_reply_pl_btn = NULL;
        s_reply_kb_pl = false;
    }
}

static void update_reply_region_btn(void)
{
    if (!s_reply_reg_btn || !s_reply_reg_lbl) return;
    const lv_coord_t sw = g_scr_w;
    if (s_reply_to_dm) {
        lv_obj_add_flag(s_reply_reg_btn, LV_OBJ_FLAG_HIDDEN);
        if (s_reply_tgt_btn) lv_obj_set_width(s_reply_tgt_btn, sw - 88);
    } else {
        lv_obj_clear_flag(s_reply_reg_btn, LV_OBJ_FLAG_HIDDEN);
        lv_coord_t rw = (sw >= 300) ? 74 : 62;
        if (s_reply_tgt_btn) lv_obj_set_width(s_reply_tgt_btn, sw - 92 - rw);
        char reg[32] = {0};
        mc_proto_get_channel_region(s_reply_chan_idx, reg, sizeof(reg));
        lv_label_set_text(s_reply_reg_lbl, reg[0] ? reg : "Global");
        lv_obj_set_style_bg_color(s_reply_reg_btn, reg[0] ? COL_CARD_DM : COL_CARD_SYS, 0);
        lv_obj_set_style_border_color(s_reply_reg_btn, reg[0] ? COL_PURPLE : COL_BORDER, 0);
    }
}

static void on_reply_region_cycle(lv_event_t *e)
{
    (void)e;
    if (s_reply_to_dm) return;
    mc_proto_cycle_channel_region(s_reply_chan_idx);
    update_reply_region_btn();
}

static void update_reply_target_label(void)
{
    if (!s_reply_tgt_lbl) return;
    char buf[64];
    if (s_reply_to_dm) {
        if (s_reply_has_custom_dm && s_reply_dm_name[0]) {
            char clean[36];
            sanitize_utf8_for_font(s_reply_dm_name, clean, sizeof(clean));
            snprintf(buf, sizeof(buf), "%s DM %s", TR("To:", "Do:"), clean[0] ? clean : s_reply_dm_name);
            lv_label_set_text(s_reply_tgt_lbl, buf);
            update_reply_region_btn();
            return;
        }
        uint8_t prefix[6];
        char name[36] = {0};
        if (mc_proto_get_last_dm_sender(prefix, name, sizeof(name))) {
            memcpy(s_reply_dm_prefix, prefix, 6);
            strncpy(s_reply_dm_name, name, sizeof(s_reply_dm_name) - 1);
            char clean[36];
            sanitize_utf8_for_font(name, clean, sizeof(clean));
            snprintf(buf, sizeof(buf), "%s DM %s", TR("To:", "Do:"), clean[0] ? clean : name);
            lv_label_set_text(s_reply_tgt_lbl, buf);
            update_reply_region_btn();
            return;
        }
        s_reply_to_dm = false;
    }
    char cname[33] = {0};
    mc_proto_get_channel_name(s_reply_chan_idx, cname, sizeof(cname));
    char clean[33];
    sanitize_utf8_for_font(cname, clean, sizeof(clean));
    snprintf(buf, sizeof(buf), "%s %s", TR("To:", "Do:"), clean[0] ? clean : "Public");
    lv_label_set_text(s_reply_tgt_lbl, buf);
    update_reply_region_btn();
}

static void send_reply_text(const char *txt)
{
    if (!txt || !txt[0]) return;
    if (s_reply_to_dm) {
        if (s_reply_has_custom_dm) {
            mc_proto_send_dm(s_reply_dm_prefix, txt);
        } else {
            uint8_t prefix[6];
            char name[36];
            if (mc_proto_get_last_dm_sender(prefix, name, sizeof(name))) {
                mc_proto_send_dm(prefix, txt);
            } else {
                mc_proto_send_channel_msg(s_reply_chan_idx, txt);
            }
        }
    } else {
        mc_proto_send_channel_msg(s_reply_chan_idx, txt);
    }
    close_reply_modal(NULL);
}

static void on_quick_reply_click(lv_event_t *e)
{
    const char *msg = (const char *)lv_event_get_user_data(e);
    send_reply_text(msg);
}

static void on_reply_toggle_tgt(lv_event_t *e)
{
    (void)e;
    uint8_t prefix[6];
    char dm_name[36] = {0};
    bool has_dm = s_reply_has_custom_dm || mc_proto_get_last_dm_sender(prefix, dm_name, sizeof(dm_name));

    if (s_reply_to_dm) {
        s_reply_to_dm = false;
        s_reply_chan_pos = 0;
        s_reply_chan_idx = (s_reply_chan_cnt > 0) ? s_reply_chans[0].idx : 0;
    } else {
        s_reply_chan_pos++;
        if (s_reply_chan_pos < s_reply_chan_cnt) {
            s_reply_chan_idx = s_reply_chans[s_reply_chan_pos].idx;
        } else if (has_dm) {
            s_reply_to_dm = true;
        } else {
            s_reply_chan_pos = 0;
            s_reply_chan_idx = (s_reply_chan_cnt > 0) ? s_reply_chans[0].idx : 0;
        }
    }
    update_reply_target_label();
}

// Custom Polish diacritics + common symbols keyboard layout (LV_KEYBOARD_MODE_USER_1)
static const char *const s_kb_map_pl[] = {
    "ą", "ć", "ę", "ł", "ń", "ó", "ś", "ź", "ż", LV_SYMBOL_BACKSPACE, "\n",
    "Ą", "Ć", "Ę", "Ł", "Ń", "Ó", "Ś", "Ź", "Ż", ":", "\n",
    "#", "@", "?", "!", "-", "_", "/", "(", ")", ".", "\n",
    "abc", ",", " ", LV_SYMBOL_OK, ""
};

static const lv_btnmatrix_ctrl_t s_kb_ctrl_pl[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, LV_KEYBOARD_CTRL_BTN_FLAGS | 2,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    LV_KEYBOARD_CTRL_BTN_FLAGS | 2, 1, 5, LV_KEYBOARD_CTRL_BTN_FLAGS | 2
};

static void on_reply_pl_toggle(lv_event_t *e)
{
    (void)e;
    if (!s_reply_kb) return;
    s_reply_kb_pl = !s_reply_kb_pl;
    lv_keyboard_set_mode(s_reply_kb, s_reply_kb_pl ? LV_KEYBOARD_MODE_USER_1 : LV_KEYBOARD_MODE_TEXT_LOWER);
    if (s_reply_pl_btn) {
        lv_obj_set_style_bg_color(s_reply_pl_btn, s_reply_kb_pl ? COL_CYAN : COL_CARD_SYS, 0);
    }
}

static void on_kb_ready(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        const char *txt = lv_textarea_get_text(s_reply_ta);
        send_reply_text(txt);
    } else if (code == LV_EVENT_CANCEL) {
        close_reply_modal(NULL);
    } else if (code == LV_EVENT_VALUE_CHANGED && s_reply_kb_pl) {
        uint16_t btn_id = lv_btnmatrix_get_selected_btn(s_reply_kb);
        const char *txt = lv_btnmatrix_get_btn_text(s_reply_kb, btn_id);
        if (txt && strcmp(txt, "abc") == 0) {
            s_reply_kb_pl = false;
            lv_keyboard_set_mode(s_reply_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
            if (s_reply_pl_btn) lv_obj_set_style_bg_color(s_reply_pl_btn, COL_CARD_SYS, 0);
        }
    }
}

static void open_reply_for_dm(const uint8_t prefix[6], const char *name)
{
    memcpy(s_reply_dm_prefix, prefix, 6);
    strncpy(s_reply_dm_name, name ? name : "Kontakt", sizeof(s_reply_dm_name) - 1);
    s_reply_dm_name[sizeof(s_reply_dm_name) - 1] = '\0';
    s_reply_has_custom_dm = true;
    s_reply_to_dm = true;
    open_reply_modal();
}

static void load_quick_replies(void)
{
    strncpy(s_qreplies[0], "OK", sizeof(s_qreplies[0]) - 1);
    strncpy(s_qreplies[1], "Ping!", sizeof(s_qreplies[1]) - 1);
    strncpy(s_qreplies[2], TR("Online", "Jestem"), sizeof(s_qreplies[2]) - 1);
    strncpy(s_qreplies[3], "73!", sizeof(s_qreplies[3]) - 1);

    // 1. Apply custom replies saved via Web Setup Portal (NVS)
    for (int i = 0; i < 4; i++) {
        if (g_cfg.quick_replies[i][0]) {
            strncpy(s_qreplies[i], g_cfg.quick_replies[i], sizeof(s_qreplies[i]) - 1);
            s_qreplies[i][sizeof(s_qreplies[i]) - 1] = '\0';
        }
    }

    // 2. Optional override from microSD /sdcard/meshdeck/replies.txt
    if (!g_sd_mounted || !g_spi_mutex) return;
    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(150)) != pdTRUE) return;
    FILE *f = fopen("/sdcard/meshdeck/replies.txt", "r");
    if (f) {
        char line[64];
        int idx = 0;
        while (idx < 4 && fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0' || *p == '#') continue;
            strncpy(s_qreplies[idx], p, sizeof(s_qreplies[idx]) - 1);
            s_qreplies[idx][sizeof(s_qreplies[idx]) - 1] = '\0';
            idx++;
        }
        fclose(f);
    }
    xSemaphoreGive(g_spi_mutex);
}

static void open_reply_modal(void)
{
    if (s_reply_scr) return;
    load_quick_replies();

    s_reply_chan_cnt = mc_proto_get_channels(s_reply_chans, MC_MAX_CHANNELS);
    if (s_reply_has_custom_dm) {
        s_reply_to_dm = true;
        s_reply_chan_pos = 0;
        s_reply_chan_idx = 0;
    } else if (s_view == VIEW_ONE_DM) {
        memcpy(s_reply_dm_prefix, s_selected_dm_prefix, 6);
        strncpy(s_reply_dm_name, s_selected_dm_name[0] ? s_selected_dm_name : "DM", sizeof(s_reply_dm_name) - 1);
        s_reply_has_custom_dm = true;
        s_reply_to_dm = true;
        s_reply_chan_pos = 0;
        s_reply_chan_idx = 0;
    } else if (s_view == VIEW_DM) {
        s_reply_to_dm = true;
        s_reply_chan_pos = 0;
        s_reply_chan_idx = 0;
    } else if (s_view == VIEW_ONE_CHAN) {
        s_reply_to_dm = false;
        s_reply_chan_idx = s_selected_chan_idx;
        s_reply_chan_pos = 0;
        for (int i = 0; i < s_reply_chan_cnt; i++) {
            if (s_reply_chans[i].idx == s_selected_chan_idx) { s_reply_chan_pos = i; break; }
        }
    } else {
        s_reply_to_dm = false;
        s_reply_chan_pos = 0;
        s_reply_chan_idx = (s_reply_chan_cnt > 0) ? s_reply_chans[0].idx : 0;
    }

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;

    s_reply_scr = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_reply_scr, sw, sh);
    lv_obj_set_pos(s_reply_scr, 0, 0);
    lv_obj_set_style_bg_color(s_reply_scr, COL_BG, 0);
    lv_obj_set_style_border_width(s_reply_scr, 0, 0);
    lv_obj_set_style_pad_all(s_reply_scr, 4, 0);
    lv_obj_clear_flag(s_reply_scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_obj_create(s_reply_scr);
    lv_obj_set_size(hdr, sw - 8, 28);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t reg_w = (sw >= 300) ? 74 : 62;
    s_reply_tgt_btn = make_btn(hdr, "Do: Public", sw - 92 - reg_w, 26, s_reply_to_dm ? COL_CARD_DM : COL_CARD_CHAN,
             on_reply_toggle_tgt, NULL, &s_reply_tgt_lbl);
    s_reply_reg_btn = make_btn(hdr, "Global", reg_w, 26, COL_CARD_SYS, on_reply_region_cycle, NULL, &s_reply_reg_lbl);
    lv_obj_align(s_reply_reg_btn, LV_ALIGN_RIGHT_MID, -76, 0);
    s_reply_kb_pl = false;
    s_reply_pl_btn = make_btn(hdr, "PL", 34, 26, COL_CARD_SYS, on_reply_pl_toggle, NULL, NULL);
    lv_obj_align(s_reply_pl_btn, LV_ALIGN_RIGHT_MID, -38, 0);
    lv_obj_t *close_b = make_btn(hdr, "X", 34, 26, COL_RED, close_reply_modal, NULL, NULL);
    lv_obj_align(close_b, LV_ALIGN_RIGHT_MID, 0, 0);
    update_reply_target_label();

    lv_obj_t *qrow = lv_obj_create(s_reply_scr);
    lv_obj_set_size(qrow, sw - 8, 30);
    lv_obj_align(qrow, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_set_style_bg_opa(qrow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(qrow, 0, 0);
    lv_obj_set_style_pad_all(qrow, 0, 0);
    lv_obj_set_style_pad_gap(qrow, 4, 0);
    lv_obj_set_flex_flow(qrow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(qrow, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t qw = (sw - 8 - 12) / 4;
    for (int qi = 0; qi < 4; qi++) {
        make_btn(qrow, s_qreplies[qi], qw, 26, COL_CARD_OUT, on_quick_reply_click, (void *)s_qreplies[qi], NULL);
    }

    s_reply_ta = lv_textarea_create(s_reply_scr);
    lv_obj_set_size(s_reply_ta, sw - 8, 34);
    lv_obj_align(s_reply_ta, LV_ALIGN_TOP_MID, 0, 62);
    lv_textarea_set_one_line(s_reply_ta, true);
    lv_textarea_set_max_length(s_reply_ta, 120);
    lv_textarea_set_placeholder_text(s_reply_ta, TR("Type message...", "Wpisz wiadomość..."));
    lv_obj_set_style_bg_color(s_reply_ta, COL_BAR, 0);
    lv_obj_set_style_text_color(s_reply_ta, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_reply_ta, FONT_MD, 0);
    lv_obj_set_style_border_color(s_reply_ta, COL_CYAN, 0);

    s_reply_kb = lv_keyboard_create(s_reply_scr);
    lv_obj_set_size(s_reply_kb, sw - 4, (sh >= 300) ? 175 : 134);
    lv_obj_align(s_reply_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    if (!s_kb_font_inited) {
        s_kb_font_pl = font_pl_14;
        s_kb_font_pl.fallback = LV_FONT_DEFAULT;
        s_kb_font_inited = true;
    }
    lv_obj_set_style_text_font(s_reply_kb, &s_kb_font_pl, LV_PART_ITEMS);
    lv_keyboard_set_map(s_reply_kb, LV_KEYBOARD_MODE_USER_1, (const char **)s_kb_map_pl, s_kb_ctrl_pl);
    lv_keyboard_set_textarea(s_reply_kb, s_reply_ta);
    lv_obj_add_event_cb(s_reply_kb, on_kb_ready, LV_EVENT_ALL, NULL);
}

// ============================================================================
// BLE Dynamic 6-Digit PIN Pairing Modal
// ============================================================================

static void update_pin_display(void)
{
    if (!s_pin_disp_lbl) return;
    if (s_pin_modal_numcmp != 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "KOD: %06lu", (unsigned long)s_pin_modal_numcmp);
        lv_label_set_text(s_pin_disp_lbl, buf);
        return;
    }
    char disp[32];
    int p = 0;
    for (int i = 0; i < 6; i++) {
        disp[p++] = (i < s_pin_len) ? s_pin_digits[i] : '_';
        if (i < 5) disp[p++] = ' ';
    }
    disp[p] = '\0';
    lv_label_set_text(s_pin_disp_lbl, disp);
    if (s_pin_ok_btn) {
        lv_obj_set_style_bg_color(s_pin_ok_btn, (s_pin_len == 6) ? COL_GREEN : COL_CARD_SYS, 0);
    }
}

static void close_pin_modal(void)
{
    if (s_pin_scr) {
        lv_obj_del(s_pin_scr);
        s_pin_scr = NULL;
        s_pin_disp_lbl = NULL;
        s_pin_ok_btn = NULL;
    }
}

static void on_pin_cancel_click(lv_event_t *e)
{
    (void)e;
    close_pin_modal();
    mc_ble_cancel_passkey();
}

static void on_pin_digit_click(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    if (d >= 0 && d <= 9) {
        if (s_pin_len < 6) {
            s_pin_digits[s_pin_len++] = (char)('0' + d);
            s_pin_digits[s_pin_len] = '\0';
            update_pin_display();
        }
    } else if (d == -1) {
        if (s_pin_len > 0) {
            s_pin_digits[--s_pin_len] = '\0';
            update_pin_display();
        }
    } else if (d == -2) {
        s_pin_len = 0;
        s_pin_digits[0] = '\0';
        update_pin_display();
    }
}

static void on_pin_ok_click(lv_event_t *e)
{
    (void)e;
    if (s_pin_modal_numcmp != 0) {
        close_pin_modal();
        mc_ble_submit_passkey(s_pin_modal_numcmp);
        return;
    }
    if (s_pin_len != 6) return;
    uint32_t pin = 0;
    for (int i = 0; i < 6; i++) {
        pin = pin * 10 + (uint32_t)(s_pin_digits[i] - '0');
    }
    close_pin_modal();
    mc_ble_submit_passkey(pin);
}

static void open_pin_modal(uint32_t numcmp_code)
{
    close_clock_screensaver();
    if (s_pin_scr) close_pin_modal();
    s_pin_modal_numcmp = numcmp_code;
    s_pin_len = 0;
    s_pin_digits[0] = '\0';

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;

    s_pin_scr = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_pin_scr, sw, sh);
    lv_obj_set_pos(s_pin_scr, 0, 0);
    lv_obj_set_style_bg_color(s_pin_scr, COL_BG, 0);
    lv_obj_set_style_border_width(s_pin_scr, 0, 0);
    lv_obj_set_style_pad_all(s_pin_scr, 4, 0);
    lv_obj_clear_flag(s_pin_scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_obj_create(s_pin_scr);
    lv_obj_set_size(hdr, sw - 8, 26);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(hdr, COL_BAR, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_radius(hdr, 4, 0);
    lv_obj_set_style_pad_all(hdr, 2, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *tl = lv_label_create(hdr);
    lv_label_set_text(tl, numcmp_code
        ? TR("Confirm radio PIN", "Potwierdź PIN z Helteca")
        : TR("Enter 6-digit radio PIN", "PIN z ekranu Helteca"));
    lv_obj_set_style_text_color(tl, COL_AMBER, 0);
    lv_obj_set_style_text_font(tl, FONT_SM, 0);
    lv_obj_align(tl, LV_ALIGN_LEFT_MID, 6, 0);

    lv_obj_t *xb = make_btn(hdr, "X", 30, 22, COL_RED, on_pin_cancel_click, NULL, NULL);
    lv_obj_align(xb, LV_ALIGN_RIGHT_MID, -2, 0);

    lv_obj_t *pbox = lv_obj_create(s_pin_scr);
    lv_obj_set_size(pbox, sw - 8, 38);
    lv_obj_align(pbox, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_set_style_bg_color(pbox, COL_BAR, 0);
    lv_obj_set_style_border_color(pbox, COL_CYAN, 0);
    lv_obj_set_style_border_width(pbox, 2, 0);
    lv_obj_set_style_radius(pbox, 6, 0);
    lv_obj_set_style_pad_all(pbox, 2, 0);
    lv_obj_clear_flag(pbox, LV_OBJ_FLAG_SCROLLABLE);

    s_pin_disp_lbl = lv_label_create(pbox);
    lv_obj_set_style_text_color(s_pin_disp_lbl, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_pin_disp_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(s_pin_disp_lbl);

    if (numcmp_code != 0) {
        s_pin_ok_btn = make_btn(s_pin_scr, TR("CONFIRM PAIRING", "POTWIERDŹ PAROWANIE"), sw - 24, 48, COL_GREEN, on_pin_ok_click, NULL, NULL);
        lv_obj_align(s_pin_ok_btn, LV_ALIGN_CENTER, 0, 30);
        update_pin_display();
        return;
    }

    static const char *klabels[3][4] = {
        { "1", "2", "3", "DEL" },
        { "4", "5", "6", "CLR" },
        { "7", "8", "9", "0"   },
    };
    static const int kvals[3][4] = {
        { 1, 2, 3, -1 },
        { 4, 5, 6, -2 },
        { 7, 8, 9,  0 },
    };

    const lv_coord_t kw = (sw - 8 - 12) / 4;
    const lv_coord_t kh = (sh >= 300) ? 54 : 36;
    const lv_coord_t step_y = kh + 5;

    for (int r = 0; r < 3; r++) {
        lv_obj_t *row = lv_obj_create(s_pin_scr);
        lv_obj_set_size(row, sw - 8, kh + 2);
        lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 74 + r * step_y);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_pad_gap(row, 4, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        for (int c = 0; c < 4; c++) {
            lv_color_t bg = (kvals[r][c] < 0) ? COL_CARD_DM : COL_CARD_CHAN;
            lv_obj_t *lbl = NULL;
            make_btn(row, klabels[r][c], kw, kh, bg, on_pin_digit_click, (void *)(intptr_t)kvals[r][c], &lbl);
            if (lbl) lv_obj_set_style_text_font(lbl, FONT_LG, 0);
        }
    }

    lv_obj_t *ok_lbl = NULL;
    s_pin_ok_btn = make_btn(s_pin_scr, TR("PAIR (OK)", "PARUJ (OK)"), sw - 8, (sh >= 300) ? 46 : 38, COL_CARD_SYS, on_pin_ok_click, NULL, &ok_lbl);
    lv_obj_align(s_pin_ok_btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    if (ok_lbl) lv_obj_set_style_text_font(ok_lbl, FONT_LG, 0);

    update_pin_display();
}

// ============================================================================
// Settings & Connection Screen (MeshDeck – Setup)
// ============================================================================

static void close_settings_screen(lv_event_t *e)
{
    (void)e;
    if (s_settings_scr) {
        lv_obj_del(s_settings_scr);
        s_settings_scr = NULL;
        s_ble_list_box = NULL;
        s_led_btn_lbl = NULL;
        s_snd_btn_lbl = NULL;
        s_br_btn_lbl = NULL;
        s_ss_btn_lbl = NULL;
        s_clk_btn_lbl = NULL;
        s_hash_btn_lbl = NULL;
        s_tz_btn_lbl = NULL;
        s_scan_btn_lbl = NULL;
    }
    mc_wifi_set_reconnect_paused(false);
}

static void on_mode_switch_click(lv_event_t *e)
{
    uint8_t new_mode = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (g_cfg.mode != new_mode) {
        g_cfg.mode = new_mode;
        app_config_save();
        esp_restart();
    }
}

static void on_rotation_click(lv_event_t *e)
{
    uint8_t new_rot = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (g_cfg.rotation != new_rot) {
        g_cfg.rotation = new_rot;
        app_config_save();
        esp_restart();
    }
}

static void on_toggle_lang(lv_event_t *e)
{
    (void)e;
    g_cfg.lang = (g_cfg.lang == 1) ? 0 : 1;
    app_config_save();
    if (s_lbl_nodes) lv_label_set_text(s_lbl_nodes, TR("Nodes", "Węzły"));
    force_redraw_chat();
    // Instant live reload of Settings screen in new language (no reboot!)
    close_settings_screen(NULL);
    open_settings_screen();
}

static void on_cycle_brightness(lv_event_t *e)
{
    (void)e;
    if (g_cfg.brightness >= 90) g_cfg.brightness = 60;
    else if (g_cfg.brightness >= 45) g_cfg.brightness = 25;
    else g_cfg.brightness = 100;
    app_set_backlight(g_cfg.brightness);
    app_config_save();
    if (s_br_btn_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%s:%u%%", TR("Br", "Jas"), (unsigned)g_cfg.brightness);
        lv_label_set_text(s_br_btn_lbl, buf);
    }
}

static const char *screensaver_label_text(uint16_t val)
{
    if (val == 0)    return TR("Idle:OFF", "Wyg:OFF");
    if (val == 60)   return TR("Clk:60s",  "Zeg:60s");
    if (val == 180)  return TR("Clk:3m",   "Zeg:3m");
    if (val == 1060) return TR("Off:60s",  "Ciem:60s");
    if (val == 1180) return TR("Off:3m",   "Ciem:3m");
    return TR("Idle:OFF", "Wyg:OFF");
}

static void on_cycle_screensaver(lv_event_t *e)
{
    (void)e;
    if (g_cfg.screensaver_s == 0)         g_cfg.screensaver_s = 60;
    else if (g_cfg.screensaver_s == 60)   g_cfg.screensaver_s = 180;
    else if (g_cfg.screensaver_s == 180)  g_cfg.screensaver_s = 1060;
    else if (g_cfg.screensaver_s == 1060) g_cfg.screensaver_s = 1180;
    else                                  g_cfg.screensaver_s = 0;
    app_config_save();
    if (s_ss_btn_lbl) {
        lv_label_set_text(s_ss_btn_lbl, screensaver_label_text(g_cfg.screensaver_s));
    }
}

static const char *clock_style_label(uint8_t st)
{
    if (st == 1) return TR("Clk:Sec", "Zeg:Sek");
    if (st == 2) return TR("Clk:Ana", "Zeg:Ana");
    return TR("Clk:Big", "Zeg:Duży");
}

static void on_cycle_clock_style(lv_event_t *e)
{
    (void)e;
    g_cfg.clock_style = (uint8_t)((g_cfg.clock_style + 1) % 3);
    app_config_save();
    if (s_clk_btn_lbl) lv_label_set_text(s_clk_btn_lbl, clock_style_label(g_cfg.clock_style));
}

static void on_cycle_tz(lv_event_t *e)
{
    (void)e;
    // Cycle common European/UTC offsets: +1 (CET) -> +2 (CEST) -> +0 (UTC) -> +3 -> -5 -> +1
    if (g_cfg.tz_offset_h == 1) g_cfg.tz_offset_h = 2;
    else if (g_cfg.tz_offset_h == 2) g_cfg.tz_offset_h = 0;
    else if (g_cfg.tz_offset_h == 0) g_cfg.tz_offset_h = 3;
    else if (g_cfg.tz_offset_h == 3) g_cfg.tz_offset_h = -5;
    else g_cfg.tz_offset_h = 1;
    app_config_save();
    if (s_tz_btn_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "UTC%+d", (int)g_cfg.tz_offset_h);
        lv_label_set_text(s_tz_btn_lbl, buf);
    }
    force_redraw_chat();
}

static void on_ble_scan_click(lv_event_t *e)
{
    (void)e;
    if (g_cfg.mode != MC_TRANSPORT_BLE) {
        g_cfg.mode = MC_TRANSPORT_BLE;
        app_config_save();
        esp_restart();
        return;
    }
    mc_ble_start_scan();
    refresh_ble_scan_list();
}

static void on_ble_dev_select(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    int n = mc_ble_get_scan_results(s_scan_buf, MC_BLE_MAX_SCAN);
    if (idx < 0 || idx >= n) return;

    memcpy(g_cfg.ble_addr, s_scan_buf[idx].addr, 6);
    g_cfg.ble_addr_type = s_scan_buf[idx].addr_type;
    g_cfg.ble_has_target = true;
    strncpy(g_cfg.ble_target_name, s_scan_buf[idx].name, sizeof(g_cfg.ble_target_name) - 1);
    app_config_save();

    mc_ble_connect_to(g_cfg.ble_addr, g_cfg.ble_addr_type, g_cfg.ble_target_name);
    close_settings_screen(NULL);
}

static void on_portal_click(lv_event_t *e)
{
    (void)e;
    if (g_cfg.mode == MC_TRANSPORT_BLE) {
        mc_ble_stop();
    }
    close_settings_screen(NULL);
    mc_wifi_start_config_portal_async();
}

static void on_toggle_led(lv_event_t *e)
{
    (void)e;
    g_cfg.led_enabled = !g_cfg.led_enabled;
    app_config_save();
    if (s_led_btn_lbl) lv_label_set_text(s_led_btn_lbl, g_cfg.led_enabled ? "LED:ON" : "LED:OFF");
}

static const char *sound_vol_label(uint8_t vol)
{
    switch (vol) {
        case 1:  return "Snd:LO";
        case 2:  return "Snd:MED";
        case 3:  return "Snd:HI";
        default: return "Snd:OFF";
    }
}

static void on_toggle_sound(lv_event_t *e)
{
    (void)e;
    g_cfg.sound_vol = (uint8_t)((g_cfg.sound_vol + 1) % 4);
    g_cfg.sound_enabled = (g_cfg.sound_vol > 0);
    app_config_save();
    if (s_snd_btn_lbl) lv_label_set_text(s_snd_btn_lbl, sound_vol_label(g_cfg.sound_vol));
    if (g_cfg.sound_vol > 0) notify_trigger(NOTIFY_EVENT_VOL_BEEP);
}

static void close_info_screen(lv_event_t *e)
{
    (void)e;
    if (s_info_scr) {
        lv_obj_del(s_info_scr);
        s_info_scr = NULL;
    }
}

static void on_cycle_hash_mode(lv_event_t *e)
{
    (void)e;
    mc_state_t st;
    mc_proto_get_state(&st);
    uint8_t next = (uint8_t)((st.path_hash_mode + 1) % 3);
    mc_proto_set_path_hash_mode(next);
    if (s_hash_btn_lbl) {
        char hb[16];
        snprintf(hb, sizeof(hb), "Hash:%uB", (unsigned)(next + 1));
        lv_label_set_text(s_hash_btn_lbl, hb);
    }
}

static void on_open_info_click(lv_event_t *e)
{
    (void)e;
    open_info_screen();
}

static void open_info_screen(void)
{
    if (s_info_scr) return;
    mc_state_t st;
    mc_proto_get_state(&st);

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;

    s_info_scr = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_info_scr, sw, sh);
    lv_obj_set_pos(s_info_scr, 0, 0);
    lv_obj_set_style_bg_color(s_info_scr, COL_BG, 0);
    lv_obj_set_style_border_width(s_info_scr, 0, 0);
    lv_obj_set_style_pad_all(s_info_scr, 0, 0);
    lv_obj_clear_flag(s_info_scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *bar = lv_obj_create(s_info_scr);
    lv_obj_set_size(bar, sw, 30);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, COL_BAR, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(bar);
    lv_label_set_text(t, TR("MeshDeck v1.3 – Radio & Info", "MeshDeck v1.3 – Radio i Info"));
    lv_obj_set_style_text_color(t, COL_CYAN, 0);
    lv_obj_set_style_text_font(t, FONT_MD, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 6, 0);

    lv_obj_t *back = make_btn(bar, TR("Back", "Wróć"), 52, 24, COL_BLUE, close_info_screen, NULL, NULL);
    lv_obj_align(back, LV_ALIGN_RIGHT_MID, -4, 0);

    lv_obj_t *body = lv_obj_create(s_info_scr);
    lv_obj_set_size(body, sw, sh - 30);
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(body, COL_BG, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 8, 0);

    // Estimate LiPo % from radio battery mV (3300mV=0% .. 4200mV=100%)
    char batt_str[32] = "--";
    if (st.battery_mv > 0) {
        int pct = ((int)st.battery_mv - 3300) * 100 / 900;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        snprintf(batt_str, sizeof(batt_str), "%.2fV (%d%%)", (float)st.battery_mv / 1000.0f, pct);
    }

    char snr_str[20] = "--";
    if (st.has_last_snr) {
        snprintf(snr_str, sizeof(snr_str), "%.1f dB", st.last_snr);
    }

    char sd_str[36] = "OFF";
    if (g_sd_mounted) {
        uint64_t total_b = 0, free_b = 0;
        if (g_spi_mutex && xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(150)) == pdTRUE) {
            if (esp_vfs_fat_info("/sdcard", &total_b, &free_b) == ESP_OK && total_b > 0) {
                snprintf(sd_str, sizeof(sd_str), "ON (%lu / %lu MB)",
                         (unsigned long)(free_b / (1024ULL * 1024ULL)),
                         (unsigned long)(total_b / (1024ULL * 1024ULL)));
            } else {
                strcpy(sd_str, "ON");
            }
            xSemaphoreGive(g_spi_mutex);
        } else {
            strcpy(sd_str, "ON");
        }
    }

    uint64_t up_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    unsigned up_h = (unsigned)(up_s / 3600ULL);
    unsigned up_m = (unsigned)((up_s % 3600ULL) / 60ULL);
    unsigned up_sec = (unsigned)(up_s % 60ULL);
    size_t free_heap_kb = esp_get_free_heap_size() / 1024U;
    size_t free_psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U;

    char clean_self[36], clean_model[40];
    sanitize_utf8_for_font(st.self_name, clean_self, sizeof(clean_self));
    sanitize_utf8_for_font(st.model, clean_model, sizeof(clean_model));

    char info[620];
    snprintf(info, sizeof(info),
             "%s: %s (%s)\n"
             "%s: %s  |  %s\n"
             "%s: %.3f MHz  |  Hash: %uB\n"
             "%s: %s  |  %s: %s\n"
             "%s: %s (%s)\n"
             "%s: %s  |  ACK: %lu\n"
             "%s: %u  |  %s: %u  |  RX: %lu/%lu\n"
             "%s: %s  |  Uptime: %02u:%02u:%02u\n"
             "RAM: %u KB  |  PSRAM: %u KB\n"
             "microSD: %s",
             TR("Node", "Węzeł"), clean_self[0] ? clean_self : "--", st.connected ? "Online" : st.status_text,
             TR("Radio", "Radio"), clean_model[0] ? clean_model : "--",
             st.fw_str[0] ? st.fw_str : "FW",
             TR("Freq", "Częst."), st.radio_freq_mhz, (unsigned)(st.path_hash_mode + 1),
             TR("Batt", "Bat."), batt_str,
             TR("Def.Reg", "Dom.Reg"), st.default_scope[0] ? st.default_scope : "Global",
             TR("Link", "Łącze"), st.transport_label, g_cfg.mode == MC_TRANSPORT_BLE ? "BLE" : g_cfg.tcp_host,
             TR("Last SNR", "Ost. SNR"), snr_str, (unsigned long)st.ack_rx_count,
             TR("Nodes", "Węzły"), (unsigned)st.contact_count,
             TR("Ch", "Kan"), (unsigned)st.channel_count,
             (unsigned long)st.rx_chan_count, (unsigned long)st.rx_dm_count,
             TR("Clock", "Zegar"), st.ntp_synced ? "NTP" : (st.time_synced ? "Radio" : "--"),
             up_h, up_m, up_sec,
             (unsigned)free_heap_kb, (unsigned)free_psram_kb,
             sd_str);

    lv_obj_t *card = lv_obj_create(body);
    lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, COL_BAR, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 10, 0);

    lv_obj_t *lbl = lv_label_create(card);
    lv_label_set_text(lbl, info);
    lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
    lv_obj_set_style_text_font(lbl, FONT_SM, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, sw - 38);
}

static void on_send_advert_cfg(lv_event_t *e)
{
    (void)e;
    mc_proto_send_advert();
    close_settings_screen(NULL);
}

static void on_test_alert_cfg(lv_event_t *e)
{
    (void)e;
    static bool alt = false;
    alt = !alt;
    mc_proto_inject_test_msg(alt);
}

static void on_ble_forget_click(lv_event_t *e)
{
    (void)e;
    if (g_cfg.mode == MC_TRANSPORT_BLE) {
        mc_ble_forget_bonds();
    } else {
        g_cfg.ble_has_target = false;
        g_cfg.ble_target_name[0] = '\0';
        app_config_save();
    }
    refresh_ble_scan_list();
}

static void on_clear_history_click(lv_event_t *e)
{
    (void)e;
    mc_proto_clear_history();
    close_settings_screen(NULL);
}

static void refresh_ble_scan_list(void)
{
    if (!s_ble_list_box) return;
    lv_obj_clean(s_ble_list_box);

    if (s_scan_btn_lbl) {
        lv_label_set_text(s_scan_btn_lbl, mc_ble_is_scanning()
            ? TR("Scanning BLE...", "Skanuję BLE...")
            : TR("Scan BLE", "Skanuj BLE"));
    }

    int n = mc_ble_get_scan_results(s_scan_buf, MC_BLE_MAX_SCAN);
    if (n == 0) {
        char msg[112];
        if (mc_ble_is_scanning()) {
            snprintf(msg, sizeof(msg), "%s", TR("Searching MeshCore BLE...", "Szukam Helteca / MeshCore BLE..."));
        } else if (g_cfg.ble_has_target && g_cfg.ble_target_name[0]) {
            char clean[32];
            sanitize_utf8_for_font(g_cfg.ble_target_name, clean, sizeof(clean));
            snprintf(msg, sizeof(msg), "%s: %s\n%s",
                     TR("Saved", "Zapisany"), clean[0] ? clean : "MeshCore",
                     TR("Tap Scan or Forget.", "Kliknij Skanuj lub Forget."));
        } else {
            snprintf(msg, sizeof(msg), "%s", TR("No devices. Tap Scan above.", "Brak urządzeń. Kliknij Skanuj powyżej."));
        }
        lv_obj_t *l = lv_label_create(s_ble_list_box);
        lv_label_set_text(l, msg);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_obj_set_style_text_font(l, FONT_SM, 0);
        return;
    }

    for (int i = 0; i < n; i++) {
        char clean[32];
        sanitize_utf8_for_font(s_scan_buf[i].name, clean, sizeof(clean));
        char label[64];
        snprintf(label, sizeof(label), "%s  (%ddBm)", clean[0] ? clean : "MeshCore", (int)s_scan_buf[i].rssi);
        lv_obj_t *btn = make_btn(s_ble_list_box, label, lv_pct(100), 30, COL_CARD_CHAN,
                                 on_ble_dev_select, (void *)(intptr_t)i, NULL);
        lv_obj_set_style_border_color(btn, COL_CYAN, 0);
    }
}

static void open_settings_screen(void)
{
    if (s_settings_scr) return;
    mc_wifi_set_reconnect_paused(true);

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;
    const lv_coord_t cw = sw - 12;

    s_settings_scr = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_settings_scr, sw, sh);
    lv_obj_set_pos(s_settings_scr, 0, 0);
    lv_obj_set_style_bg_color(s_settings_scr, COL_BG, 0);
    lv_obj_set_style_border_width(s_settings_scr, 0, 0);
    lv_obj_set_style_pad_all(s_settings_scr, 0, 0);
    lv_obj_clear_flag(s_settings_scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *bar = lv_obj_create(s_settings_scr);
    lv_obj_set_size(bar, sw, 30);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, COL_BAR, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(bar);
    lv_label_set_text(t, "MeshDeck – Setup");
    lv_obj_set_style_text_color(t, COL_TEXT, 0);
    lv_obj_set_style_text_font(t, FONT_MD, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 6, 0);

    lv_obj_t *back = make_btn(bar, TR("Back", "Wróć"), 52, 24, COL_BLUE, close_settings_screen, NULL, NULL);
    lv_obj_align(back, LV_ALIGN_RIGHT_MID, -4, 0);

    lv_obj_t *lang_b = make_btn(bar, g_cfg.lang ? "PL" : "EN", 36, 24, COL_CARD_OUT, on_toggle_lang, NULL, NULL);
    lv_obj_align(lang_b, LV_ALIGN_RIGHT_MID, -60, 0);

    lv_obj_t *body = lv_obj_create(s_settings_scr);
    lv_obj_set_size(body, sw, sh - 30);
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(body, COL_BG, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 6, 0);
    lv_obj_set_style_pad_row(body, 6, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);

    // 1. Mode switch row
    lv_obj_t *mrow = lv_obj_create(body);
    lv_obj_set_size(mrow, lv_pct(100), 32);
    lv_obj_set_style_bg_opa(mrow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mrow, 0, 0);
    lv_obj_set_style_pad_all(mrow, 0, 0);
    lv_obj_set_style_pad_gap(mrow, 6, 0);
    lv_obj_set_flex_flow(mrow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(mrow, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t mw = (cw - 6) / 2;
    make_btn(mrow, TR("Mode: BLE", "Tryb: BLE"), mw, 30,
             g_cfg.mode == MC_TRANSPORT_BLE ? COL_BLUE : COL_CARD_SYS,
             on_mode_switch_click, (void *)(intptr_t)MC_TRANSPORT_BLE, NULL);
    make_btn(mrow, TR("Mode: Wi-Fi TCP", "Tryb: Wi-Fi TCP"), mw, 30,
             g_cfg.mode == MC_TRANSPORT_WIFI_TCP ? COL_BLUE : COL_CARD_SYS,
             on_mode_switch_click, (void *)(intptr_t)MC_TRANSPORT_WIFI_TCP, NULL);

    // 2. Screen Orientation row
    lv_obj_t *rrow = lv_obj_create(body);
    lv_obj_set_size(rrow, lv_pct(100), 30);
    lv_obj_set_style_bg_opa(rrow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(rrow, 0, 0);
    lv_obj_set_style_pad_all(rrow, 0, 0);
    lv_obj_set_style_pad_gap(rrow, 4, 0);
    lv_obj_set_flex_flow(rrow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(rrow, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t rw = (cw - 12) / 4;
    static const char *rot_pl[4] = { "Poz P", "Pion D", "Poz L", "Pion G" };
    static const char *rot_en[4] = { "Land R", "Port D", "Land L", "Port U" };
    for (int r = 0; r < 4; r++) {
        make_btn(rrow, g_cfg.lang ? rot_pl[r] : rot_en[r], rw, 28,
                 (g_cfg.rotation == r) ? COL_BLUE : COL_CARD_SYS,
                 on_rotation_click, (void *)(intptr_t)r, NULL);
    }

    // 3. Display Brightness + Screensaver + Clock Style + Timezone row
    lv_obj_t *drow = lv_obj_create(body);
    lv_obj_set_size(drow, lv_pct(100), 30);
    lv_obj_set_style_bg_opa(drow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(drow, 0, 0);
    lv_obj_set_style_pad_all(drow, 0, 0);
    lv_obj_set_style_pad_gap(drow, 4, 0);
    lv_obj_set_flex_flow(drow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(drow, LV_OBJ_FLAG_SCROLLABLE);

    char br_buf[16], tz_buf[16];
    snprintf(br_buf, sizeof(br_buf), "%s:%u%%", TR("Br", "Jas"), (unsigned)g_cfg.brightness);
    snprintf(tz_buf, sizeof(tz_buf), "UTC%+d", (int)g_cfg.tz_offset_h);
    const char *ss_txt = screensaver_label_text(g_cfg.screensaver_s);
    make_btn(drow, br_buf, rw, 28, COL_CARD_SYS, on_cycle_brightness, NULL, &s_br_btn_lbl);
    make_btn(drow, ss_txt, rw, 28, COL_CARD_SYS, on_cycle_screensaver, NULL, &s_ss_btn_lbl);
    make_btn(drow, clock_style_label(g_cfg.clock_style), rw, 28, COL_CARD_SYS, on_cycle_clock_style, NULL, &s_clk_btn_lbl);
    make_btn(drow, tz_buf, rw, 28, COL_CARD_SYS, on_cycle_tz, NULL, &s_tz_btn_lbl);

    // 4. Alerts + Advert (moved safely from bottom bar!) + Test row
    lv_obj_t *arow = lv_obj_create(body);
    lv_obj_set_size(arow, lv_pct(100), 30);
    lv_obj_set_style_bg_opa(arow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(arow, 0, 0);
    lv_obj_set_style_pad_all(arow, 0, 0);
    lv_obj_set_style_pad_gap(arow, 4, 0);
    lv_obj_set_flex_flow(arow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(arow, LV_OBJ_FLAG_SCROLLABLE);

    make_btn(arow, g_cfg.led_enabled ? "LED:ON" : "LED:OFF", rw, 28, COL_CARD_SYS, on_toggle_led, NULL, &s_led_btn_lbl);
    make_btn(arow, sound_vol_label(g_cfg.sound_vol), rw, 28, COL_CARD_SYS, on_toggle_sound, NULL, &s_snd_btn_lbl);
    make_btn(arow, "Advert", rw, 28, COL_CARD_OUT, on_send_advert_cfg, NULL, NULL);
    make_btn(arow, "Test",   rw, 28, COL_CARD_DM,  on_test_alert_cfg,  NULL, NULL);

    // 5. Web Config Portal button
    char ptxt[128];
    snprintf(ptxt, sizeof(ptxt), "Web Setup AP (%s:%u)",
             g_cfg.tcp_host[0] ? g_cfg.tcp_host : "Wi-Fi/IP",
             (unsigned)(g_cfg.tcp_port ? g_cfg.tcp_port : 5000));
    make_btn(body, ptxt, lv_pct(100), 28, COL_CARD_OUT, on_portal_click, NULL, NULL);

    // 6. BLE Scan + Forget row
    lv_obj_t *brow = lv_obj_create(body);
    lv_obj_set_size(brow, lv_pct(100), 32);
    lv_obj_set_style_bg_opa(brow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(brow, 0, 0);
    lv_obj_set_style_pad_all(brow, 0, 0);
    lv_obj_set_style_pad_gap(brow, 6, 0);
    lv_obj_set_flex_flow(brow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(brow, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t fw = (sw >= 300) ? 82 : 68;
    make_btn(brow, TR("Scan BLE", "Skanuj BLE"), cw - fw - 6, 30, COL_CYAN, on_ble_scan_click, NULL, &s_scan_btn_lbl);
    make_btn(brow, "Forget", fw, 30, COL_CARD_DM, on_ble_forget_click, NULL, NULL);

    // 7. BLE scan list box
    s_ble_list_box = lv_obj_create(body);
    lv_obj_set_size(s_ble_list_box, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(s_ble_list_box, COL_BAR, 0);
    lv_obj_set_style_border_color(s_ble_list_box, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ble_list_box, 1, 0);
    lv_obj_set_style_radius(s_ble_list_box, 8, 0);
    lv_obj_set_style_pad_all(s_ble_list_box, 6, 0);
    lv_obj_set_style_pad_row(s_ble_list_box, 4, 0);
    lv_obj_set_flex_flow(s_ble_list_box, LV_FLEX_FLOW_COLUMN);

    // 8. Radio Info + Path Hash (1B/2B/3B) + Clear SD history row
    lv_obj_t *irow = lv_obj_create(body);
    lv_obj_set_size(irow, lv_pct(100), 30);
    lv_obj_set_style_bg_opa(irow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(irow, 0, 0);
    lv_obj_set_style_pad_all(irow, 0, 0);
    lv_obj_set_style_pad_gap(irow, 4, 0);
    lv_obj_set_flex_flow(irow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(irow, LV_OBJ_FLAG_SCROLLABLE);

    mc_state_t hst;
    mc_proto_get_state(&hst);
    char hbuf[16];
    snprintf(hbuf, sizeof(hbuf), "Hash:%uB", (unsigned)(hst.path_hash_mode + 1));
    lv_coord_t iw = (cw - 8) / 3;
    make_btn(irow, TR("Radio Info", "Radio Info"), iw, 28, COL_CARD_CHAN, on_open_info_click, NULL, NULL);
    make_btn(irow, hbuf, iw, 28, COL_CARD_OUT, on_cycle_hash_mode, NULL, &s_hash_btn_lbl);
    make_btn(irow, TR("Clear SD", "Wyczyść SD"), iw, 28, COL_CARD_SYS, on_clear_history_click, NULL, NULL);

    refresh_ble_scan_list();
}

// ============================================================================
// Per-Contact DM Threads Overview Renderer (VIEW_DM)
// ============================================================================

static void render_dm_overview(void)
{
    const lv_coord_t cw = g_scr_w - 12;
    s_dm_thread_cnt = mc_proto_get_dm_threads(s_dm_threads, 32);

    if (s_dm_thread_cnt == 0) {
        lv_obj_t *empty = lv_obj_create(s_chat_list);
        lv_obj_set_size(empty, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(empty, COL_BAR, 0);
        lv_obj_set_style_border_color(empty, COL_BORDER, 0);
        lv_obj_set_style_border_width(empty, 1, 0);
        lv_obj_set_style_radius(empty, 8, 0);
        lv_obj_set_style_pad_all(empty, 10, 0);

        lv_obj_t *l = lv_label_create(empty);
        lv_label_set_text(l, TR(
            "No Direct Messages yet.\n\nOpen [Nodes] and tap any contact to start a DM thread!",
            "Brak wątków prywatnych (DM).\n\nWejdź w [Węzły] i kliknij kontakt, aby rozpocząć DM!"));
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_obj_set_style_text_font(l, FONT_SM, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, cw - 20);
        return;
    }

    for (int i = 0; i < s_dm_thread_cnt; i++) {
        const mc_dm_thread_t *th = &s_dm_threads[i];
        lv_obj_t *row = lv_obj_create(s_chat_list);
        lv_obj_set_size(row, lv_pct(100), 46);
        lv_obj_set_style_bg_color(row, th->unread ? COL_CARD_DM : COL_BAR, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, th->unread ? COL_MAGENTA : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 5, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_open_dm_thread_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        // Contact initial circle badge
        lv_obj_t *ico = lv_obj_create(row);
        lv_obj_set_size(ico, 28, 28);
        lv_obj_set_style_radius(ico, 14, 0);
        lv_obj_set_style_bg_color(ico, COL_MAGENTA, 0);
        lv_obj_set_style_bg_opa(ico, LV_OPA_30, 0);
        lv_obj_set_style_border_color(ico, COL_MAGENTA, 0);
        lv_obj_set_style_border_width(ico, 1, 0);
        lv_obj_set_style_pad_all(ico, 0, 0);
        lv_obj_align(ico, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_CLICKABLE);

        char init_ch[2] = { (th->name[0] >= 0x20 && th->name[0] <= 0x7E) ? th->name[0] : 'D', '\0' };
        lv_obj_t *il = lv_label_create(ico);
        lv_label_set_text(il, init_ch);
        lv_obj_set_style_text_color(il, COL_MAGENTA, 0);
        lv_obj_set_style_text_font(il, FONT_MD, 0);
        lv_obj_center(il);

        char cname[36], cprev[64], hhmm[8] = {0};
        sanitize_utf8_for_font(th->name, cname, sizeof(cname));
        sanitize_utf8_for_font(th->last_text, cprev, sizeof(cprev));
        format_hhmm(th->last_ts, hhmm);

        lv_obj_t *nl = lv_label_create(row);
        lv_label_set_text(nl, cname[0] ? cname : "DM");
        lv_obj_set_style_text_color(nl, COL_TEXT, 0);
        lv_obj_set_style_text_font(nl, FONT_MD, 0);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(nl, cw - 92, 17);
        lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 34, 0);

        lv_obj_t *sl = lv_label_create(row);
        lv_label_set_text(sl, cprev[0] ? cprev : "...");
        lv_obj_set_style_text_color(sl, COL_MUTED, 0);
        lv_obj_set_style_text_font(sl, FONT_SM, 0);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(sl, cw - 92, 15);
        lv_obj_align(sl, LV_ALIGN_TOP_LEFT, 34, 19);

        if (th->unread > 0) {
            char ubuf[12];
            snprintf(ubuf, sizeof(ubuf), "%u", (unsigned)th->unread);
            lv_obj_t *ul = lv_label_create(row);
            lv_label_set_text(ul, ubuf);
            lv_obj_set_style_text_color(ul, COL_MAGENTA, 0);
            lv_obj_set_style_text_font(ul, FONT_MD, 0);
            lv_obj_align(ul, LV_ALIGN_RIGHT_MID, -4, 0);
        } else if (hhmm[0]) {
            lv_obj_t *tl = lv_label_create(row);
            lv_label_set_text(tl, hhmm);
            lv_obj_set_style_text_color(tl, COL_MUTED, 0);
            lv_obj_set_style_text_font(tl, FONT_SM, 0);
            lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -2, 0);
        }
    }
}

// ============================================================================
// Contacts & Favorites View Renderer (VIEW_CONTACTS)
// ============================================================================

static void render_contacts_view(void)
{
    const lv_coord_t sw = g_scr_w;
    const lv_coord_t cw = sw - 12;

    // Filter pill bar: ★ Ulub. | Wszyscy | Chat | Rep
    lv_obj_t *frow = lv_obj_create(s_chat_list);
    lv_obj_set_size(frow, lv_pct(100), 28);
    lv_obj_set_style_bg_opa(frow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(frow, 0, 0);
    lv_obj_set_style_pad_all(frow, 0, 0);
    lv_obj_set_style_pad_gap(frow, 4, 0);
    lv_obj_set_flex_flow(frow, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(frow, LV_OBJ_FLAG_SCROLLABLE);

    lv_coord_t pw = (cw - 12) / 4;
    make_btn(frow, TR("★ Favs", "★ Ulub."), pw, 25, s_cfilt == CFILT_FAV  ? COL_AMBER_BTN : COL_CARD_SYS, on_cfilt_click, (void *)(intptr_t)CFILT_FAV,  NULL);
    make_btn(frow, TR("All",    "Wszyscy"), pw, 25, s_cfilt == CFILT_ALL  ? COL_BLUE      : COL_CARD_SYS, on_cfilt_click, (void *)(intptr_t)CFILT_ALL,  NULL);
    make_btn(frow, "Chat",                  pw, 25, s_cfilt == CFILT_CHAT ? COL_GREEN     : COL_CARD_SYS, on_cfilt_click, (void *)(intptr_t)CFILT_CHAT, NULL);
    make_btn(frow, "Rep",                   pw, 25, s_cfilt == CFILT_REP  ? COL_CYAN      : COL_CARD_SYS, on_cfilt_click, (void *)(intptr_t)CFILT_REP,  NULL);

    s_contact_buf_cnt = mc_proto_get_contacts(s_contact_buf, MC_MAX_CONTACTS);

    // Filter matching indices first so we can paginate smoothly (10 per page -> fast & zero lag!)
    int match_idx[MC_MAX_CONTACTS];
    int match_cnt = 0;
    for (int i = 0; i < s_contact_buf_cnt; i++) {
        const mc_contact_t *c = &s_contact_buf[i];
        if (s_cfilt == CFILT_FAV  && !c->favorite) continue;
        if (s_cfilt == CFILT_CHAT && c->type != 1) continue;
        if (s_cfilt == CFILT_REP  && c->type != 2 && c->type != 3) continue;
        match_idx[match_cnt++] = i;
    }

    const int per_page = 10;
    int total_pages = (match_cnt + per_page - 1) / per_page;
    if (total_pages < 1) total_pages = 1;
    if (s_contact_page >= total_pages) s_contact_page = total_pages - 1;
    if (s_contact_page < 0) s_contact_page = 0;

    int start_k = s_contact_page * per_page;
    int end_k = start_k + per_page;
    if (end_k > match_cnt) end_k = match_cnt;

    int shown = 0;
    for (int k = start_k; k < end_k; k++) {
        int i = match_idx[k];
        const mc_contact_t *c = &s_contact_buf[i];

        lv_color_t tcol = (c->type == 1) ? COL_GREEN : (c->type == 3 ? COL_PURPLE : COL_BLUE);
        const char *tchr = (c->type == 1) ? "C" : (c->type == 3 ? "S" : "R");
        const char *tlbl = (c->type == 1) ? "Chat  •  DM" :
                           (c->type == 3 ? "Room Server" : "Repeater");

        lv_obj_t *row = lv_obj_create(s_chat_list);
        lv_obj_set_size(row, lv_pct(100), 46);
        lv_obj_set_style_bg_color(row, c->favorite ? lv_color_hex(0x161D29) : COL_BAR, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, c->favorite ? COL_AMBER : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 5, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_contact_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        // Type circle badge
        lv_obj_t *ico = lv_obj_create(row);
        lv_obj_set_size(ico, 28, 28);
        lv_obj_set_style_radius(ico, 14, 0);
        lv_obj_set_style_bg_color(ico, tcol, 0);
        lv_obj_set_style_bg_opa(ico, LV_OPA_30, 0);
        lv_obj_set_style_border_color(ico, tcol, 0);
        lv_obj_set_style_border_width(ico, 1, 0);
        lv_obj_set_style_pad_all(ico, 0, 0);
        lv_obj_align(ico, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *il = lv_label_create(ico);
        lv_label_set_text(il, tchr);
        lv_obj_set_style_text_color(il, tcol, 0);
        lv_obj_set_style_text_font(il, FONT_MD, 0);
        lv_obj_center(il);

        // Contact name (explicit single-line height prevents wrap/overlap!)
        char cname[36];
        sanitize_utf8_for_font(c->name, cname, sizeof(cname));
        lv_obj_t *nl = lv_label_create(row);
        lv_label_set_text(nl, cname[0] ? cname : "(Bez nazwy)");
        lv_obj_set_style_text_color(nl, COL_TEXT, 0);
        lv_obj_set_style_text_font(nl, FONT_MD, 0);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(nl, cw - 86, 17);
        lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 34, 0);

        // Subtitle (explicit single-line height placed cleanly below name)
        lv_obj_t *sl = lv_label_create(row);
        lv_label_set_text(sl, tlbl);
        lv_obj_set_style_text_color(sl, COL_MUTED, 0);
        lv_obj_set_style_text_font(sl, FONT_SM, 0);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(sl, cw - 86, 15);
        lv_obj_align(sl, LV_ALIGN_TOP_LEFT, 34, 19);

        // Favorite star toggle button on right
        lv_obj_t *star_lbl = NULL;
        lv_obj_t *sb = make_btn(row, c->favorite ? "★" : "☆", 32, 30,
                                c->favorite ? lv_color_hex(0x2B220B) : COL_CARD_SYS,
                                on_contact_star_click, (void *)(intptr_t)i, &star_lbl);
        lv_obj_set_style_border_color(sb, c->favorite ? COL_AMBER : COL_BORDER, 0);
        if (star_lbl) {
            lv_obj_set_style_text_color(star_lbl, c->favorite ? COL_AMBER : COL_MUTED, 0);
            lv_obj_set_style_text_font(star_lbl, FONT_LG, 0);
        }
        lv_obj_align(sb, LV_ALIGN_RIGHT_MID, 0, 0);

        shown++;
    }

    // Pagination footer when > 1 page
    if (total_pages > 1) {
        lv_obj_t *prow = lv_obj_create(s_chat_list);
        lv_obj_set_size(prow, lv_pct(100), 30);
        lv_obj_set_style_bg_opa(prow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(prow, 0, 0);
        lv_obj_set_style_pad_all(prow, 0, 0);
        lv_obj_set_flex_flow(prow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(prow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_clear_flag(prow, LV_OBJ_FLAG_SCROLLABLE);

        make_btn(prow, TR("< Prev", "< Poprz."), 74, 26, s_contact_page > 0 ? COL_BLUE : COL_CARD_SYS,
                 on_cpage_click, (void *)(intptr_t)-1, NULL);

        char pinfo[44];
        snprintf(pinfo, sizeof(pinfo), "%d / %d (%d)", s_contact_page + 1, total_pages, match_cnt);
        lv_obj_t *pl = lv_label_create(prow);
        lv_label_set_text(pl, pinfo);
        lv_obj_set_style_text_color(pl, COL_MUTED, 0);
        lv_obj_set_style_text_font(pl, FONT_SM, 0);

        make_btn(prow, TR("Next >", "Nast. >"), 74, 26, (s_contact_page + 1 < total_pages) ? COL_BLUE : COL_CARD_SYS,
                 on_cpage_click, (void *)(intptr_t)1, NULL);
    }

    if (shown == 0) {
        lv_obj_t *empty = lv_obj_create(s_chat_list);
        lv_obj_set_size(empty, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(empty, COL_BAR, 0);
        lv_obj_set_style_border_color(empty, COL_BORDER, 0);
        lv_obj_set_style_border_width(empty, 1, 0);
        lv_obj_set_style_radius(empty, 8, 0);
        lv_obj_set_style_pad_all(empty, 10, 0);

        lv_obj_t *l = lv_label_create(empty);
        lv_label_set_text(l,
            s_cfilt == CFILT_FAV
                ? TR("No favorite contacts.\nTap ☆ next to a contact in [All].",
                     "Brak ulubionych kontaktów.\nKliknij ☆ obok kontaktu w zakładce [Wszyscy].")
                : TR("No synced contacts yet.\nConnect to your MeshCore radio to sync nodes.",
                     "Brak zsynchronizowanych kontaktów.\nPołącz się z Heltekiem aby pobrać listę węzłów."));
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_obj_set_style_text_font(l, FONT_SM, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, sw - 40);
    }

    lv_obj_scroll_to_y(s_chat_list, 0, LV_ANIM_OFF);
}

// ============================================================================
// Android-Style Chats Overview Renderer (VIEW_CHATS)
// ============================================================================

static void render_chats_overview(int msg_n, const mc_state_t *st)
{
    int ch_n = mc_proto_get_channels(s_chan_buf, MC_MAX_CHANNELS);
    const lv_coord_t sw = g_scr_w;
    const lv_coord_t row_w = sw - 12;

    uint32_t last_id_for_ch[MC_MAX_CHANNELS] = {0};
    int last_msg_idx_for_ch[MC_MAX_CHANNELS];
    int order[MC_MAX_CHANNELS];

    for (int i = 0; i < ch_n; i++) {
        order[i] = i;
        last_msg_idx_for_ch[i] = -1;
        for (int m = msg_n - 1; m >= 0; m--) {
            if (s_msg_buf[m].type == MC_MSG_CHANNEL &&
                (s_msg_buf[m].channel_idx == s_chan_buf[i].idx ||
                 strcmp(s_msg_buf[m].channel_name, s_chan_buf[i].name) == 0)) {
                last_msg_idx_for_ch[i] = m;
                last_id_for_ch[i] = s_msg_buf[m].id;
                break;
            }
        }
    }

    for (int i = 1; i < ch_n; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0 && last_id_for_ch[order[j]] < last_id_for_ch[key]) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    for (int k = 0; k < ch_n; k++) {
        int i = order[k];
        const mc_channel_info_t *ch = &s_chan_buf[i];
        lv_color_t accent = channel_accent_color(ch->idx);

        lv_obj_t *row = lv_obj_create(s_chat_list);
        lv_obj_set_size(row, lv_pct(100), 48);
        lv_obj_set_style_bg_color(row, COL_BAR, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, ch->unread > 0 ? accent : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 6, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_open_channel_click, LV_EVENT_CLICKED, (void *)(intptr_t)ch->idx);

        lv_obj_t *ico = lv_obj_create(row);
        lv_obj_set_size(ico, 30, 30);
        lv_obj_set_style_radius(ico, 15, 0);
        lv_obj_set_style_bg_color(ico, accent, 0);
        lv_obj_set_style_bg_opa(ico, LV_OPA_30, 0);
        lv_obj_set_style_border_color(ico, accent, 0);
        lv_obj_set_style_border_width(ico, 1, 0);
        lv_obj_set_style_pad_all(ico, 0, 0);
        lv_obj_align(ico, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *il = lv_label_create(ico);
        lv_label_set_text(il, (ch->idx == 0) ? "P" : "#");
        lv_obj_set_style_text_color(il, accent, 0);
        lv_obj_set_style_text_font(il, FONT_MD, 0);
        lv_obj_center(il);

        char clean_name[36];
        sanitize_utf8_for_font(ch->name, clean_name, sizeof(clean_name));
        lv_obj_t *nl = lv_label_create(row);
        lv_label_set_text(nl, clean_name[0] ? clean_name : "Public");
        lv_obj_set_style_text_color(nl, COL_TEXT, 0);
        lv_obj_set_style_text_font(nl, FONT_MD, 0);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(nl, row_w - (ch->unread > 0 ? 84 : 56), 17);
        lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 38, 0);

        char prev[120];
        int lm = last_msg_idx_for_ch[i];
        if (lm >= 0) {
            char csnd[36], ctxt[64];
            sanitize_utf8_for_font(s_msg_buf[lm].sender, csnd, sizeof(csnd));
            sanitize_utf8_for_font(s_msg_buf[lm].text, ctxt, sizeof(ctxt));
            snprintf(prev, sizeof(prev), "%s: %s", csnd, ctxt);
        } else {
            snprintf(prev, sizeof(prev), "%s", TR("No messages", "Brak wiadomości"));
        }
        lv_obj_t *pl = lv_label_create(row);
        lv_label_set_text(pl, prev);
        lv_obj_set_style_text_color(pl, lm >= 0 ? COL_MUTED : lv_color_hex(0x55687F), 0);
        lv_obj_set_style_text_font(pl, FONT_SM, 0);
        lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(pl, row_w - (ch->unread > 0 ? 84 : 56), 15);
        lv_obj_align(pl, LV_ALIGN_TOP_LEFT, 38, 20);

        if (ch->unread > 0) {
            lv_obj_t *badge = lv_obj_create(row);
            lv_obj_set_size(badge, 24, 20);
            lv_obj_set_style_radius(badge, 10, 0);
            lv_obj_set_style_bg_color(badge, COL_RED, 0);
            lv_obj_set_style_border_width(badge, 0, 0);
            lv_obj_set_style_pad_all(badge, 0, 0);
            lv_obj_align(badge, LV_ALIGN_RIGHT_MID, -2, 0);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);

            char ubuf[12];
            snprintf(ubuf, sizeof(ubuf), "%u", (unsigned)ch->unread);
            lv_obj_t *ul = lv_label_create(badge);
            lv_label_set_text(ul, ubuf);
            lv_obj_set_style_text_color(ul, COL_TEXT, 0);
            lv_obj_set_style_text_font(ul, FONT_SM, 0);
            lv_obj_center(ul);
        }
    }

    int last_dm = -1;
    for (int m = msg_n - 1; m >= 0; m--) {
        if (s_msg_buf[m].type == MC_MSG_DM) { last_dm = m; break; }
    }
    if (last_dm >= 0 || st->unread_dm > 0) {
        lv_obj_t *row = lv_obj_create(s_chat_list);
        lv_obj_set_size(row, lv_pct(100), 48);
        lv_obj_set_style_bg_color(row, COL_CARD_DM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_MAGENTA, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 6, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_open_dm_click, LV_EVENT_CLICKED, NULL);

        lv_obj_t *ico = lv_obj_create(row);
        lv_obj_set_size(ico, 30, 30);
        lv_obj_set_style_radius(ico, 15, 0);
        lv_obj_set_style_bg_color(ico, COL_MAGENTA, 0);
        lv_obj_set_style_bg_opa(ico, LV_OPA_30, 0);
        lv_obj_set_style_border_color(ico, COL_MAGENTA, 0);
        lv_obj_set_style_border_width(ico, 1, 0);
        lv_obj_set_style_pad_all(ico, 0, 0);
        lv_obj_align(ico, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *il = lv_label_create(ico);
        lv_label_set_text(il, "DM");
        lv_obj_set_style_text_color(il, COL_MAGENTA, 0);
        lv_obj_set_style_text_font(il, FONT_SM, 0);
        lv_obj_center(il);

        lv_obj_t *nl = lv_label_create(row);
        lv_label_set_text(nl, TR("Direct Messages (DM)", "Wiadomości prywatne (DM)"));
        lv_obj_set_style_text_color(nl, COL_TEXT, 0);
        lv_obj_set_style_text_font(nl, FONT_MD, 0);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(nl, row_w - 84, 17);
        lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 38, 0);

        char prev[120];
        if (last_dm >= 0) {
            char csnd[36], ctxt[64];
            sanitize_utf8_for_font(s_msg_buf[last_dm].sender, csnd, sizeof(csnd));
            sanitize_utf8_for_font(s_msg_buf[last_dm].text, ctxt, sizeof(ctxt));
            snprintf(prev, sizeof(prev), "%s: %s", csnd, ctxt);
        } else {
            snprintf(prev, sizeof(prev), "Brak DM");
        }
        lv_obj_t *pl = lv_label_create(row);
        lv_label_set_text(pl, prev);
        lv_obj_set_style_text_color(pl, COL_MUTED, 0);
        lv_obj_set_style_text_font(pl, FONT_SM, 0);
        lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
        lv_obj_set_size(pl, row_w - 84, 15);
        lv_obj_align(pl, LV_ALIGN_TOP_LEFT, 38, 20);
    }

    lv_obj_scroll_to_y(s_chat_list, 0, LV_ANIM_OFF);
}

// ============================================================================
// Main Screen Rendering
// ============================================================================

static void refresh_chat_ui(void)
{
    if (!s_chat_list || !s_msg_buf) return;

    mc_state_t st;
    mc_proto_get_state(&st);

    // Auto-wake Desk Clock screensaver on any new incoming message!
    uint32_t rx_total = st.rx_chan_count + st.rx_dm_count;
    if (rx_total > s_last_rx_total) {
        s_last_rx_total = rx_total;
        s_last_activity_ms = esp_timer_get_time() / 1000;
        if (s_clock_active) close_clock_screensaver();
    }

    // Update top status bar
    if (mc_wifi_is_portal_active()) {
        lv_obj_set_style_bg_color(s_status_dot, COL_BLUE, 0);
    } else if (st.connected) {
        lv_obj_set_style_bg_color(s_status_dot, COL_GREEN, 0);
    } else if (strstr(st.status_text, "Scan") || strstr(st.status_text, "Conn") ||
               strstr(st.status_text, "Sync") || strstr(st.status_text, "Pair") ||
               strstr(st.status_text, "PIN")) {
        lv_obj_set_style_bg_color(s_status_dot, COL_AMBER, 0);
    } else {
        lv_obj_set_style_bg_color(s_status_dot, COL_RED, 0);
    }

    char title_buf[64];
    if (st.connected && st.self_name[0]) {
        char clean_self[36];
        sanitize_utf8_for_font(st.self_name, clean_self, sizeof(clean_self));
        snprintf(title_buf, sizeof(title_buf), "%s: %s", st.transport_label, clean_self[0] ? clean_self : st.self_name);
    } else {
        snprintf(title_buf, sizeof(title_buf), "%s %s", st.transport_label, st.status_text);
    }
    lv_label_set_text(s_title_lbl, title_buf);

    if (st.battery_mv > 0) {
        char bbuf[16];
        snprintf(bbuf, sizeof(bbuf), "%.2fV", (float)st.battery_mv / 1000.0f);
        lv_label_set_text(s_batt_lbl, bbuf);
    } else {
        lv_label_set_text(s_batt_lbl, "");
    }

    // Update bottom filter badges
    char cbuf[20], dbuf[20];
    if (st.unread_chan > 0) snprintf(cbuf, sizeof(cbuf), "Ch(%lu)", (unsigned long)st.unread_chan);
    else snprintf(cbuf, sizeof(cbuf), "%s", TR("Chats", "Czaty"));
    if (st.unread_dm > 0) snprintf(dbuf, sizeof(dbuf), "DM(%lu)", (unsigned long)st.unread_dm);
    else snprintf(dbuf, sizeof(dbuf), "DM");
    lv_label_set_text(s_lbl_chats, cbuf);
    lv_label_set_text(s_lbl_dm, dbuf);
    if (s_lbl_nodes) lv_label_set_text(s_lbl_nodes, TR("Nodes", "Węzły"));

    int n = mc_proto_get_messages(s_msg_buf, MC_MAX_MESSAGES);
    uint32_t latest_id = (n > 0) ? s_msg_buf[n - 1].id : 0;

    bool empty_changed = (n == 0) && (strcmp(s_last_empty_status, st.status_text) != 0);
    bool need_redraw = (latest_id != s_last_rendered_msg_id) ||
                       (st.ack_version != s_last_rendered_ack_ver) ||
                       (st.channel_count != s_last_rendered_ch_cnt) ||
                       (st.contact_count != s_last_rendered_contact_cnt && s_view == VIEW_CONTACTS) ||
                       (s_view != s_last_rendered_view) ||
                       empty_changed ||
                       mc_wifi_is_portal_active();

    if (!need_redraw) return;

    s_last_rendered_msg_id = latest_id;
    s_last_rendered_ack_ver = st.ack_version;
    s_last_rendered_ch_cnt = st.channel_count;
    s_last_rendered_contact_cnt = st.contact_count;
    s_last_rendered_view = s_view;
    strncpy(s_last_empty_status, st.status_text, sizeof(s_last_empty_status) - 1);
    s_last_empty_status[sizeof(s_last_empty_status) - 1] = '\0';
    lv_obj_clean(s_chat_list);

    const lv_coord_t text_w = g_scr_w - 30;

    if (mc_wifi_is_portal_active()) {
        lv_obj_t *card = lv_obj_create(s_chat_list);
        lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(card, COL_CARD_CHAN, 0);
        lv_obj_set_style_border_color(card, COL_BLUE, 0);
        lv_obj_set_style_border_width(card, 2, 0);
        lv_obj_set_style_radius(card, 8, 0);
        lv_obj_set_style_pad_all(card, 10, 0);

        lv_obj_t *lbl = lv_label_create(card);
        lv_label_set_text(lbl, TR(
            "MESHDECK – WEB CONFIG PORTAL\n\n"
            "1. Connect phone/PC to Wi-Fi:\n"
            "   SSID: MeshDeck-Setup (open)\n"
            "2. Captive portal opens automatically,\n"
            "   or browse to: http://192.168.4.1\n"
            "3. Set Wi-Fi, radio IP, timezone & lang.",
            "MESHDECK – PORTAL KONFIGURACJI\n\n"
            "1. Połącz telefon/PC z Wi-Fi:\n"
            "   SSID: MeshDeck-Setup (otwarta)\n"
            "2. Strona wyskoczy sama, lub wpisz:\n"
            "   http://192.168.4.1\n"
            "3. Ustaw Wi-Fi, IP Helteca i strefę UTC."));
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, FONT_SM, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lbl, text_w - 8);
        return;
    }

    if (s_view == VIEW_CHATS) {
        render_chats_overview(n, &st);
        return;
    }

    if (s_view == VIEW_DM) {
        render_dm_overview();
        return;
    }

    if (s_view == VIEW_CONTACTS) {
        render_contacts_view();
        return;
    }

    if (s_view == VIEW_ONE_CHAN) {
        char clean_ch[36], ch_reg[32] = {0};
        sanitize_utf8_for_font(s_selected_chan_name, clean_ch, sizeof(clean_ch));
        mc_proto_get_channel_region(s_selected_chan_idx, ch_reg, sizeof(ch_reg));
        char banner[96];
        if (ch_reg[0]) {
            snprintf(banner, sizeof(banner), "< %s | %s (%s)", TR("Chats", "Czaty"), clean_ch[0] ? clean_ch : "Public", ch_reg);
        } else {
            snprintf(banner, sizeof(banner), "< %s | %s (Global)", TR("Chats", "Czaty"), clean_ch[0] ? clean_ch : "Public");
        }
        lv_obj_t *hdr_btn = make_btn(s_chat_list, banner, lv_pct(100), 26, COL_BAR, on_back_to_chats_click, NULL, NULL);
        lv_obj_set_style_border_color(hdr_btn, channel_accent_color(s_selected_chan_idx), 0);
    } else if (s_view == VIEW_ONE_DM) {
        char clean_dm[40];
        sanitize_utf8_for_font(s_selected_dm_name, clean_dm, sizeof(clean_dm));
        char banner[64];
        snprintf(banner, sizeof(banner), "< DM  |  %s", clean_dm[0] ? clean_dm : "Kontakt");
        lv_obj_t *hdr_btn = make_btn(s_chat_list, banner, lv_pct(100), 26, COL_BAR, on_back_to_dm_list_click, NULL, NULL);
        lv_obj_set_style_border_color(hdr_btn, COL_MAGENTA, 0);
    }

    int shown = 0;
    for (int i = 0; i < n; i++) {
        const mc_message_t *m = &s_msg_buf[i];
        if (s_view == VIEW_ONE_DM) {
            if (m->type != MC_MSG_DM || memcmp(m->sender_prefix, s_selected_dm_prefix, 6) != 0) continue;
        }
        if (s_view == VIEW_ONE_CHAN) {
            if (m->type != MC_MSG_CHANNEL) continue;
            bool match = (m->channel_idx == s_selected_chan_idx) ||
                         (s_selected_chan_name[0] && strcmp(m->channel_name, s_selected_chan_name) == 0);
            if (!match) continue;
        }

        lv_color_t card_bg = COL_CARD_SYS;
        lv_color_t accent  = COL_MUTED;
        if (m->outgoing) {
            card_bg = COL_CARD_OUT; accent = COL_GREEN;
        } else if (m->type == MC_MSG_DM) {
            card_bg = COL_CARD_DM; accent = COL_MAGENTA;
        } else if (m->type == MC_MSG_CHANNEL) {
            card_bg = COL_CARD_CHAN; accent = channel_accent_color(m->channel_idx);
        }

        lv_obj_t *card = lv_obj_create(s_chat_list);
        lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(card, card_bg, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, accent, 0);
        lv_obj_set_style_border_opa(card, LV_OPA_70, 0);
        lv_obj_set_style_radius(card, 7, 0);
        lv_obj_set_style_pad_top(card, 4, 0);
        lv_obj_set_style_pad_bottom(card, 5, 0);
        lv_obj_set_style_pad_left(card, 7, 0);
        lv_obj_set_style_pad_right(card, 7, 0);
        lv_obj_set_style_pad_row(card, 2, 0);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        if (s_view == VIEW_ALL) {
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            if (m->type == MC_MSG_CHANNEL) {
                lv_obj_add_event_cb(card, on_open_channel_click, LV_EVENT_CLICKED, (void *)(intptr_t)m->channel_idx);
            } else if (m->type == MC_MSG_DM) {
                lv_obj_add_event_cb(card, on_open_dm_click, LV_EVENT_CLICKED, NULL);
            }
        }

        char clean_sender[44];
        char clean_chan[36];
        char clean_body[MC_MSG_TEXT_MAX];
        char hhmm[8] = {0};
        sanitize_utf8_for_font(m->sender, clean_sender, sizeof(clean_sender));
        sanitize_utf8_for_font(m->channel_name, clean_chan, sizeof(clean_chan));
        sanitize_utf8_for_font(m->text, clean_body, sizeof(clean_body));
        bool has_time = format_hhmm(m->timestamp, hhmm);

        const char *snd_ptr = clean_sender[0] ? clean_sender : m->sender;
        const char *ch_ptr  = clean_chan[0] ? clean_chan : "Public";
        const char *tag_ptr = (m->type == MC_MSG_DM) ? "DM" :
                              (m->type == MC_MSG_SYSTEM ? "SYS" : ch_ptr);

        char hop_str[10] = {0};
        if (!m->outgoing && m->has_hops) {
            snprintf(hop_str, sizeof(hop_str), " %uh", (unsigned)m->hops);
        }

        char hdr_str[144];
        if (has_time) {
            snprintf(hdr_str, sizeof(hdr_str), "[%s] %s  %s%s", tag_ptr, snd_ptr, hhmm, hop_str);
        } else {
            snprintf(hdr_str, sizeof(hdr_str), "[%s] %s%s", tag_ptr, snd_ptr, hop_str);
        }

        lv_obj_t *hl = lv_label_create(card);
        lv_label_set_text(hl, hdr_str);
        lv_obj_set_style_text_color(hl, accent, 0);
        lv_obj_set_style_text_font(hl, FONT_SM, 0);
        lv_label_set_long_mode(hl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(hl, text_w);

        lv_obj_t *bl = lv_label_create(card);
        lv_label_set_text(bl, clean_body[0] ? clean_body : m->text);
        lv_obj_set_style_text_color(bl, COL_TEXT, 0);
        lv_obj_set_style_text_font(bl, FONT_MD, 0);
        lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(bl, text_w);

        // Dedicated, never-truncated delivery status footer for outgoing DMs
        if (m->outgoing && m->type == MC_MSG_DM && m->ack_state != 0) {
            char ack_line[48];
            lv_color_t ack_col = COL_AMBER;
            if (m->ack_state == 2) {
                ack_col = COL_GREEN;
                if (m->ack_rtt_ms > 0) {
                    snprintf(ack_line, sizeof(ack_line), "%s (%ums)",
                             TR("Delivered [ACK]", "Dostarczono [ACK]"), (unsigned)m->ack_rtt_ms);
                } else {
                    snprintf(ack_line, sizeof(ack_line), "%s", TR("Delivered [ACK]", "Dostarczono [ACK]"));
                }
            } else if (m->ack_state == 3) {
                ack_col = COL_RED;
                snprintf(ack_line, sizeof(ack_line), "%s", TR("Not delivered / No ACK", "Błąd / Brak ACK"));
            } else {
                ack_col = COL_AMBER;
                snprintf(ack_line, sizeof(ack_line), "%s", TR("Sending... (waiting ACK)", "Wysyłanie... (czekam na ACK)"));
            }
            lv_obj_t *al = lv_label_create(card);
            lv_label_set_text(al, ack_line);
            lv_obj_set_style_text_color(al, ack_col, 0);
            lv_obj_set_style_text_font(al, FONT_SM, 0);
            lv_obj_set_width(al, text_w);
            lv_obj_set_style_text_align(al, LV_TEXT_ALIGN_RIGHT, 0);
        }

        shown++;
    }

    if (shown == 0) {
        lv_obj_t *empty = lv_obj_create(s_chat_list);
        lv_obj_set_size(empty, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(empty, COL_BAR, 0);
        lv_obj_set_style_border_color(empty, COL_BORDER, 0);
        lv_obj_set_style_border_width(empty, 1, 0);
        lv_obj_set_style_radius(empty, 8, 0);
        lv_obj_set_style_pad_all(empty, 10, 0);

        char hint[360];
        if (s_view == VIEW_ONE_CHAN) {
            snprintf(hint, sizeof(hint),
                TR("No messages in %s.\n\nTap [Reply] below to send a message.",
                   "Brak wiadomości na kanale %s.\n\nKliknij [Reply] na dole aby napisać na ten kanał."),
                s_selected_chan_name);
        } else if (s_view == VIEW_ONE_DM) {
            snprintf(hint, sizeof(hint),
                TR("No messages with %s yet.\n\nTap [Reply] below to send a DM.",
                   "Brak wiadomości z %s.\n\nKliknij [Reply] na dole aby wysłać DM."),
                s_selected_dm_name[0] ? s_selected_dm_name : "DM");
        } else {
            snprintf(hint, sizeof(hint),
                TR("MeshDeck v1.3 – Ready!\n\n"
                   "Mode: %s | Status: %s\n"
                   "Channels: %u | Nodes: %u | SD: %s\n\n"
                   "[Chats] – channels | [DM] – threads | [Nodes] – ★\n"
                   "[CFG] – Hash 1B/2B/3B, volume, Info, EN/PL.",
                   "MeshDeck v1.3 – gotowy!\n\n"
                   "Tryb: %s | Status: %s\n"
                   "Kanały: %u | Węzły: %u | SD: %s\n\n"
                   "[Czaty] – kanały | [DM] – wątki | [Węzły] – ★\n"
                   "[CFG] – Hash 1B/2B/3B, głośność, Info, EN/PL."),
                st.transport_label, st.status_text,
                (unsigned)st.channel_count, (unsigned)st.contact_count,
                g_sd_mounted ? "ON" : "OFF");
        }
        lv_obj_t *l = lv_label_create(empty);
        lv_label_set_text(l, hint);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_obj_set_style_text_font(l, FONT_SM, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, text_w - 10);
    } else {
        lv_obj_scroll_to_y(s_chat_list, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

void ui_desk_init(void)
{
    s_msg_buf = (mc_message_t *)calloc(MC_MAX_MESSAGES, sizeof(mc_message_t));
    s_contact_buf = (mc_contact_t *)calloc(MC_MAX_CONTACTS, sizeof(mc_contact_t));
    s_last_activity_ms = esp_timer_get_time() / 1000;

    const lv_coord_t sw = g_scr_w;
    const lv_coord_t sh = g_scr_h;

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // 1. Top Status Bar (sw x 30) — tapping anywhere on status bar also opens Setup!
    lv_obj_t *top = lv_obj_create(scr);
    lv_obj_set_size(top, sw, 30);
    lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(top, COL_BAR, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_radius(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(top, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(top, on_cfg_click, LV_EVENT_CLICKED, NULL);

    s_status_dot = lv_obj_create(top);
    lv_obj_set_size(s_status_dot, 10, 10);
    lv_obj_set_style_radius(s_status_dot, 5, 0);
    lv_obj_set_style_border_width(s_status_dot, 0, 0);
    lv_obj_set_style_bg_color(s_status_dot, COL_AMBER, 0);
    lv_obj_align(s_status_dot, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_clear_flag(s_status_dot, LV_OBJ_FLAG_CLICKABLE);

    s_title_lbl = lv_label_create(top);
    lv_label_set_text(s_title_lbl, "MeshDeck");
    lv_obj_set_style_text_color(s_title_lbl, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_title_lbl, FONT_MD, 0);
    lv_label_set_long_mode(s_title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_title_lbl, sw - 122);
    lv_obj_align(s_title_lbl, LV_ALIGN_LEFT_MID, 23, 0);

    s_batt_lbl = lv_label_create(top);
    lv_label_set_text(s_batt_lbl, "");
    lv_obj_set_style_text_color(s_batt_lbl, COL_GREEN, 0);
    lv_obj_set_style_text_font(s_batt_lbl, FONT_SM, 0);
    lv_obj_align(s_batt_lbl, LV_ALIGN_RIGHT_MID, -54, 0);

    lv_obj_t *cfg_btn = make_btn(top, "CFG", 46, 26, COL_CARD_SYS, on_cfg_click, NULL, NULL);
    lv_obj_align(cfg_btn, LV_ALIGN_RIGHT_MID, -3, 0);

    // 2. Scrollable Live Chat / Chats / Contacts List
    s_chat_list = lv_obj_create(scr);
    lv_obj_set_size(s_chat_list, sw, sh - 30 - 36);
    lv_obj_align(s_chat_list, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_set_style_bg_color(s_chat_list, COL_BG, 0);
    lv_obj_set_style_border_width(s_chat_list, 0, 0);
    lv_obj_set_style_radius(s_chat_list, 0, 0);
    lv_obj_set_style_pad_all(s_chat_list, 6, 0);
    lv_obj_set_style_pad_row(s_chat_list, 5, 0);
    lv_obj_set_flex_flow(s_chat_list, LV_FLEX_FLOW_COLUMN);

    // 3. Bottom Action Bar (sw x 36): All | Czaty | DM | Reply | Węzły
    lv_obj_t *bot = lv_obj_create(scr);
    lv_obj_set_size(bot, sw, 36);
    lv_obj_align(bot, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(bot, COL_BAR, 0);
    lv_obj_set_style_border_width(bot, 0, 0);
    lv_obj_set_style_radius(bot, 0, 0);
    lv_obj_set_style_pad_all(bot, 4, 0);
    lv_obj_set_style_pad_gap(bot, 3, 0);
    lv_obj_set_flex_flow(bot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bot, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(bot, LV_OBJ_FLAG_SCROLLABLE);

    bool wide = (sw >= 300);
    s_btn_all   = make_btn(bot, "All",                   wide ? 44 : 32, 28, COL_BLUE,     on_view_click, (void *)(intptr_t)VIEW_ALL,      NULL);
    s_btn_chats = make_btn(bot, TR("Chats", "Czaty"),    wide ? 64 : 48, 28, COL_CARD_SYS, on_view_click, (void *)(intptr_t)VIEW_CHATS,    &s_lbl_chats);
    s_btn_dm    = make_btn(bot, "DM",                    wide ? 54 : 38, 28, COL_CARD_SYS, on_view_click, (void *)(intptr_t)VIEW_DM,       &s_lbl_dm);
    make_btn(bot, "Reply",                               wide ? 64 : 48, 28, COL_CARD_OUT, on_reply_open_click, NULL, NULL);
    s_btn_nodes = make_btn(bot, TR("Nodes", "Węzły"),    wide ? 66 : 50, 28, COL_CARD_SYS, on_view_click, (void *)(intptr_t)VIEW_CONTACTS, &s_lbl_nodes);

    update_view_styles();
    force_redraw_chat();
    ESP_LOGI(TAG, "MeshDeck UI initialized (%ux%u, rot=%u)", (unsigned)sw, (unsigned)sh, (unsigned)g_cfg.rotation);
}

void ui_desk_request_refresh(void)
{
    s_dirty_chat = true;
}

void ui_desk_request_scan_refresh(void)
{
    s_dirty_scan = true;
}

void ui_desk_request_passkey(bool active, uint32_t numcmp_code)
{
    s_pin_want_open = active;
    s_pin_numcmp_code = numcmp_code;
    s_dirty_pin = true;
}

void ui_desk_process_pending(void)
{
    if (s_want_wake_clock) {
        close_clock_screensaver();
    }
    if (s_dirty_chat) {
        s_dirty_chat = false;
        refresh_chat_ui();
    }
    if (s_dirty_scan) {
        s_dirty_scan = false;
        refresh_ble_scan_list();
    }
    if (s_dirty_pin) {
        s_dirty_pin = false;
        if (s_pin_want_open) {
            open_pin_modal(s_pin_numcmp_code);
        } else {
            close_pin_modal();
        }
    }

    // 1-second Desk Clock / Screen-Off screensaver watchdog & clock update
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (now_ms - s_last_clock_tick_ms >= 1000) {
        s_last_clock_tick_ms = now_ms;
        if (s_clock_active) {
            if (g_cfg.screensaver_s < 1000) update_clock_screensaver();
        } else if (g_cfg.screensaver_s > 0) {
            uint16_t timeout_s = (g_cfg.screensaver_s >= 1000) ? (g_cfg.screensaver_s - 1000) : g_cfg.screensaver_s;
            if (timeout_s > 0 && (now_ms - s_last_activity_ms >= (int64_t)timeout_s * 1000LL)) {
                open_clock_screensaver();
            }
        }
    }
}

void ui_desk_on_boot_short(void)
{
    s_last_activity_ms = esp_timer_get_time() / 1000;
    if (s_clock_active) {
        close_clock_screensaver();
        return;
    }
    if (s_settings_scr) {
        close_settings_screen(NULL);
    } else if (!s_pin_scr && !s_reply_scr) {
        open_settings_screen();
    }
}

void ui_desk_on_boot_long(void)
{
    // Instant field toggle: Wi-Fi TCP <-> BLE without needing touchscreen!
    g_cfg.mode = (g_cfg.mode == MC_TRANSPORT_BLE) ? MC_TRANSPORT_WIFI_TCP : MC_TRANSPORT_BLE;
    app_config_save();
    ESP_LOGI(TAG, "BOOT long-press -> switching mode to %s & rebooting",
             g_cfg.mode == MC_TRANSPORT_BLE ? "BLE" : "Wi-Fi TCP");
    esp_restart();
}
