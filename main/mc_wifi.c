#include "mc_wifi.h"
#include "mc_proto.h"
#include "app_config.h"
#include "notify.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_sntp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "MC_WIFI";

static bool s_wifi_inited = false;
static bool s_sntp_started = false;
static volatile bool s_running = false;
static volatile bool s_portal_active = false;
static volatile bool s_portal_starting = false;
static volatile bool s_got_ip = false;
static volatile bool s_reconn_paused = false;
static volatile bool s_wifi_need_connect = false;
static volatile int64_t s_next_reconn_ms = 0;
static volatile uint32_t s_wifi_fail_cnt = 0;
static int s_sock = -1;
static int s_dns_sock = -1;
static SemaphoreHandle_t s_tx_mtx = NULL;
static TaskHandle_t s_tcp_task = NULL;
static TaskHandle_t s_dns_task = NULL;
static httpd_handle_t s_httpd = NULL;
static esp_netif_t *s_netif_sta = NULL;
static esp_netif_t *s_netif_ap = NULL;

#define MAX_PORTAL_APS 10
typedef struct {
    char   ssid[33];
    int8_t rssi;
} portal_ap_t;
static portal_ap_t s_portal_aps[MAX_PORTAL_APS];
static int s_portal_ap_cnt = 0;

static void sntp_time_sync_cb(struct timeval *tv)
{
    (void)tv;
    mc_proto_on_ntp_synced();
}

static void start_sntp_once(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    sntp_set_time_sync_notification_cb(sntp_time_sync_cb);
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started (pool.ntp.org / time.google.com)");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_portal_active && s_running) {
            s_wifi_fail_cnt = 0;
            s_next_reconn_ms = 0;
            s_wifi_need_connect = true;
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        uint8_t reason = ev ? ev->reason : 0;
        s_got_ip = false;
        if (s_sock >= 0) {
            shutdown(s_sock, SHUT_RDWR);
        }
        if (s_running && !s_portal_active) {
            s_wifi_fail_cnt++;
            // Back off reconnect scans (4s -> 8s -> 12s -> 15s) so single-core ESP32-C5
            // stays 100% responsive for LVGL touch/CFG when outside Wi-Fi range!
            uint32_t backoff_ms = 4000;
            if (s_wifi_fail_cnt == 2) backoff_ms = 8000;
            else if (s_wifi_fail_cnt == 3) backoff_ms = 12000;
            else if (s_wifi_fail_cnt >= 4) backoff_ms = 15000;
            s_next_reconn_ms = (esp_timer_get_time() / 1000) + backoff_ms;
            s_wifi_need_connect = true;

            ESP_LOGW(TAG, "WiFi disconnected reason=%u (retry #%lu in %lus)",
                     (unsigned)reason, (unsigned long)s_wifi_fail_cnt, (unsigned long)(backoff_ms / 1000));
            const char *msg = "WiFi Retry...";
            if (reason == WIFI_REASON_NO_AP_FOUND || reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY) {
                msg = "WiFi: No AP";
            } else if (reason == WIFI_REASON_AUTH_FAIL ||
                       reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                       reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
                       reason == WIFI_REASON_MIC_FAILURE ||
                       reason == WIFI_REASON_AUTH_EXPIRE) {
                msg = "WiFi: Bad Pass";
            }
            mc_proto_on_disconnected(msg);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        s_wifi_fail_cnt = 0;
        s_wifi_need_connect = false;
        s_got_ip = true;
        start_sntp_once();
        mc_proto_set_status_text("TCP Connecting...");
    }
}

static void ensure_wifi_base_init(void)
{
    if (s_wifi_inited) return;
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);

    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    if (!s_tx_mtx) s_tx_mtx = xSemaphoreCreateMutex();
    s_wifi_inited = true;
}

static void tcp_client_task(void *arg)
{
    (void)arg;
    uint8_t rx_frame[512];

    while (s_running && !s_portal_active) {
        if (!s_got_ip) {
            int64_t now_ms = esp_timer_get_time() / 1000;
            if (s_wifi_need_connect && !s_reconn_paused && now_ms >= s_next_reconn_ms) {
                s_wifi_need_connect = false;
                ESP_LOGI(TAG, "Attempting Wi-Fi connect to '%s'...", g_cfg.wifi_ssid);
                esp_err_t cerr = esp_wifi_connect();
                if (cerr != ESP_OK) {
                    s_next_reconn_ms = now_ms + 5000;
                    s_wifi_need_connect = true;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        if (!g_cfg.tcp_host[0]) {
            mc_proto_set_status_text("Set Heltec IP!");
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        struct sockaddr_in dest = {0};
        dest.sin_family = AF_INET;
        dest.sin_port = htons(g_cfg.tcp_port ? g_cfg.tcp_port : 5000);
        if (inet_pton(AF_INET, g_cfg.tcp_host, &dest.sin_addr) <= 0) {
            struct hostent *he = gethostbyname(g_cfg.tcp_host);
            if (!he || !he->h_addr_list[0]) {
                mc_proto_set_status_text("DNS Error");
                vTaskDelay(pdMS_TO_TICKS(3000));
                continue;
            }
            memcpy(&dest.sin_addr, he->h_addr_list[0], sizeof(dest.sin_addr));
        }

        int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        // Enable TCP Keepalive for fast half-open dead-peer detection (e.g. Heltec reboot/switch)
        int keepalive = 1;
        int keepidle  = 10;
        int keepintvl = 4;
        int keepcnt   = 2;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));

        ESP_LOGI(TAG, "Connecting TCP to %s:%u...", g_cfg.tcp_host, g_cfg.tcp_port);
        if (connect(sock, (struct sockaddr *)&dest, sizeof(dest)) != 0) {
            close(sock);
            mc_proto_on_disconnected("TCP Retry...");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        s_sock = sock;
        mc_proto_on_connected();

        // Read MeshCore TCP frames: '>' (0x3E) + uint16 LE length + payload
        int state = 0; // 0=idle, 1=len_lo, 2=len_hi, 3=payload
        uint16_t flen = 0, rpos = 0;
        uint8_t chunk[256];

        while (s_running && !s_portal_active && s_got_ip) {
            int n = recv(sock, chunk, sizeof(chunk), 0);
            if (n > 0) {
                for (int i = 0; i < n; i++) {
                    uint8_t b = chunk[i];
                    if (state == 0) {
                        if (b == '>') state = 1;
                    } else if (state == 1) {
                        flen = b;
                        state = 2;
                    } else if (state == 2) {
                        flen |= ((uint16_t)b << 8);
                        rpos = 0;
                        state = (flen > 0 && flen <= sizeof(rx_frame)) ? 3 : 0;
                    } else {
                        rx_frame[rpos++] = b;
                        if (rpos >= flen) {
                            mc_proto_on_frame(rx_frame, flen);
                            state = 0;
                        }
                    }
                }
            } else if (n == 0) {
                ESP_LOGW(TAG, "TCP peer closed connection cleanly");
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // Application-level RX heartbeat check (poll runs every 8s -> 20s silent = dead peer!)
                    if (mc_proto_is_rx_stale(20000)) {
                        ESP_LOGW(TAG, "TCP peer silent >20s (Heltec offline/switched?) — closing socket");
                        break;
                    }
                    continue;
                }
                ESP_LOGW(TAG, "TCP recv error errno=%d", errno);
                break;
            }
        }

        s_sock = -1;
        close(sock);
        if (s_running && !s_portal_active) {
            mc_proto_on_disconnected("TCP Lost");
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }

    s_tcp_task = NULL;
    vTaskDelete(NULL);
}

bool mc_wifi_send_frame(const uint8_t *data, size_t len)
{
    if (s_sock < 0 || !data || len == 0 || len > 512) return false;
    if (xSemaphoreTake(s_tx_mtx, pdMS_TO_TICKS(200)) != pdTRUE) return false;

    uint8_t hdr[3] = { '<', (uint8_t)(len & 0xFF), (uint8_t)((len >> 8) & 0xFF) };
    bool ok = (send(s_sock, hdr, 3, 0) == 3) && (send(s_sock, data, len, 0) == (int)len);
    xSemaphoreGive(s_tx_mtx);
    return ok;
}

void mc_wifi_start_sta_tcp(void)
{
    ensure_wifi_base_init();
    mc_wifi_stop();

    s_portal_active = false;
    s_running = true;
    s_got_ip = false;

    mc_proto_set_transport(mc_wifi_send_frame, "WiFi");
    notify_set_status(NOTIFY_STATUS_CONNECTING);

    if (!g_cfg.wifi_ssid[0]) {
        mc_proto_set_status_text("No WiFi! Open Setup");
        return;
    }

    wifi_config_t wcfg = {0};
    strncpy((char *)wcfg.sta.ssid, g_cfg.wifi_ssid, sizeof(wcfg.sta.ssid) - 1);
    strncpy((char *)wcfg.sta.password, g_cfg.wifi_pass, sizeof(wcfg.sta.password) - 1);
    wcfg.sta.threshold.authmode = g_cfg.wifi_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
    mc_proto_set_status_text("WiFi Connecting...");

    xTaskCreate(tcp_client_task, "mc_tcp", 6144, NULL, 3, &s_tcp_task);
}

// ============================================================================
// Captive Portal DNS Server (UDP 53 -> 192.168.4.1) for auto-popup on Phones!
// ============================================================================

static void captive_dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_dns_sock = sock;

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        s_dns_sock = -1;
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[256];
    struct sockaddr_in cli;
    socklen_t clilen = sizeof(cli);

    while (s_portal_active) {
        clilen = sizeof(cli);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&cli, &clilen);
        if (len < 12) continue;

        // Build DNS A-record response pointing any domain to 192.168.4.1
        buf[2] = 0x81; // QR=1 (Response), RD=1
        buf[3] = 0x80; // RA=1, RCODE=0
        buf[6] = 0x00; // ANCOUNT = 1
        buf[7] = 0x01;
        buf[8] = 0x00; buf[9] = 0x00;   // NSCOUNT = 0
        buf[10] = 0x00; buf[11] = 0x00; // ARCOUNT = 0

        // Append answer: pointer to QNAME (0xC00C), Type A, Class IN, TTL 60s, 192.168.4.1
        static const uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + len, ans, sizeof(ans));
        sendto(sock, buf, len + sizeof(ans), 0, (struct sockaddr *)&cli, clilen);
    }

    close(sock);
    s_dns_sock = -1;
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

// ============================================================================
// Web Config Portal (AP: "MeshDeck-Setup", http://192.168.4.1)
// ============================================================================

static void url_decode(char *dst, const char *src, size_t max_len)
{
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 1 < max_len; si++) {
        if (src[si] == '+') {
            dst[di++] = ' ';
        } else if (src[si] == '%' && src[si + 1] && src[si + 2]) {
            char hex[3] = { src[si + 1], src[si + 2], 0 };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 2;
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

static bool form_get_field(const char *body, const char *key, char *out, size_t out_sz)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            const char *amp = strchr(val, '&');
            size_t vlen = amp ? (size_t)(amp - val) : strlen(val);
            char raw[128];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, val, vlen);
            raw[vlen] = '\0';
            url_decode(out, raw, out_sz);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static void trim_whitespace(char *s)
{
    if (!s || !s[0]) return;
    char *start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

static void html_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t o = 0;
    for (size_t i = 0; src && src[i] && o + 6 < dst_sz; i++) {
        if (src[i] == '\'')      { memcpy(dst + o, "&#39;", 5); o += 5; }
        else if (src[i] == '"')  { memcpy(dst + o, "&quot;", 6); o += 6; }
        else if (src[i] == '<')  { memcpy(dst + o, "&lt;", 4); o += 4; }
        else if (src[i] == '>')  { memcpy(dst + o, "&gt;", 4); o += 4; }
        else if (src[i] == '&')  { memcpy(dst + o, "&amp;", 5); o += 5; }
        else                     { dst[o++] = src[i]; }
    }
    dst[o] = '\0';
}

static esp_err_t portal_get_root(httpd_req_t *req)
{
    bool pl = (g_cfg.lang == 1);
    char chips[1400];
    chips[0] = '\0';
    if (s_portal_ap_cnt > 0) {
        size_t pos = 0;
        pos += (size_t)snprintf(chips + pos, sizeof(chips) - pos,
                                "<div class='aps'><div class='albl'>%s</div>",
                                pl ? "Wykryte sieci Wi-Fi (kliknij aby wybrać):"
                                   : "Detected Wi-Fi networks (tap to fill):");
        for (int i = 0; i < s_portal_ap_cnt && pos + 140 < sizeof(chips); i++) {
            char esc[96];
            html_escape(s_portal_aps[i].ssid, esc, sizeof(esc));
            pos += (size_t)snprintf(chips + pos, sizeof(chips) - pos,
                                    "<span class='chip' onclick=\"pick('%s')\">%s (%d)</span>",
                                    esc, esc, (int)s_portal_aps[i].rssi);
        }
        snprintf(chips + pos, sizeof(chips) - pos, "</div>");
    }

    char esc_ssid[96], esc_pass[140], esc_host[96], esc_regs[192];
    char esc_q[4][64];
    html_escape(g_cfg.wifi_ssid, esc_ssid, sizeof(esc_ssid));
    html_escape(g_cfg.wifi_pass, esc_pass, sizeof(esc_pass));
    html_escape(g_cfg.tcp_host,  esc_host, sizeof(esc_host));
    html_escape(g_cfg.regions_csv[0] ? g_cfg.regions_csv : "europe,pl,pl-ds,wro,zachod", esc_regs, sizeof(esc_regs));
    for (int i = 0; i < 4; i++) {
        html_escape(g_cfg.quick_replies[i], esc_q[i], sizeof(esc_q[i]));
    }

    char *html = (char *)malloc(7200);
    if (!html) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    snprintf(html, 7200,
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>MeshDeck Setup</title>"
        "<style>body{font-family:sans-serif;background:#0b1220;color:#e8f0ff;margin:16px;max-width:420px}"
        "h2{color:#52b6ff;margin-bottom:4px}.sub{color:#8ea3bc;font-size:13px;margin-bottom:12px}"
        "label{display:block;margin-top:10px;font-size:14px;color:#9bb0c9}"
        "input,select{width:100%%;padding:10px;margin-top:4px;border-radius:8px;border:1px solid #2b4260;"
        "background:#132033;color:#fff;box-sizing:border-box}"
        ".qgrid{display:grid;grid-template-columns:1fr 1fr;gap:6px;margin-top:4px}"
        ".aps{margin-top:10px}.albl{font-size:12px;color:#8ea3bc;margin-bottom:4px}"
        ".chip{display:inline-block;padding:6px 10px;margin:3px 4px 3px 0;border-radius:14px;"
        "background:#172a45;border:1px solid #2b6cb0;color:#d6ecff;font-size:13px;cursor:pointer}"
        ".chk{display:flex;align-items:center;gap:8px;margin-top:6px;font-size:13px;color:#9bb0c9}"
        ".chk input{width:auto;margin:0}"
        "button{margin-top:18px;width:100%%;padding:12px;border:0;border-radius:8px;background:#2196f3;"
        "color:#fff;font-size:16px;font-weight:bold}</style></head><body>"
        "<h2>MeshDeck v1.3</h2><div class='sub'>MeshCore Desktop Companion (NM-CYD-C5)</div>"
        "<form method='POST' action='/save' onsubmit=\"['ssid','host','regs'].forEach(function(id){var e=document.getElementById(id);if(e)e.value=e.value.trim();});document.getElementById('epoch').value=Math.floor(Date.now()/1000);\">"
        "<input type='hidden' id='epoch' name='epoch' value='0'>"
        "<label>%s</label>"
        "<select name='lang'><option value='0'%s>English (EN)</option>"
        "<option value='1'%s>Polski (PL)</option></select>"
        "<label>%s</label>"
        "<select name='mode'><option value='0'%s>BLE (MeshCore Companion BLE)</option>"
        "<option value='1'%s>Wi-Fi TCP (port 5000)</option></select>"
        "%s"
        "<label>Wi-Fi SSID</label>"
        "<input id='ssid' name='ssid' value='%s' autocapitalize='none' autocorrect='off' autocomplete='off' spellcheck='false'>"
        "<label>%s</label>"
        "<input id='pass' name='pass' type='password' value='%s' autocapitalize='none' autocorrect='off' autocomplete='off' spellcheck='false'>"
        "<label class='chk'><input type='checkbox' onclick=\"document.getElementById('pass').type=this.checked?'text':'password'\"> %s</label>"
        "<label>%s</label>"
        "<input id='host' name='host' placeholder='192.168.1.50' value='%s' autocapitalize='none' autocorrect='off' spellcheck='false'>"
        "<label>TCP Port</label><input name='port' type='number' value='%u'>"
        "<label>%s</label>"
        "<input name='tz' type='number' min='-12' max='14' value='%d'>"
        "<label>%s</label>"
        "<input id='regs' name='regs' maxlength='127' placeholder='europe,pl,pl-ds,wro,zachod' value='%s' autocapitalize='none' autocorrect='off' spellcheck='false'>"
        "<label>%s</label>"
        "<div class='qgrid'>"
        "<input name='q1' maxlength='23' placeholder='OK' value='%s'>"
        "<input name='q2' maxlength='23' placeholder='Ping!' value='%s'>"
        "<input name='q3' maxlength='23' placeholder='%s' value='%s'>"
        "<input name='q4' maxlength='23' placeholder='73!' value='%s'>"
        "</div>"
        "<button type='submit'>%s</button></form>"
        "<script>function pick(s){document.getElementById('ssid').value=s;}</script></body></html>",
        pl ? "Język / Language" : "Language / Język",
        !pl ? " selected" : "",
        pl  ? " selected" : "",
        pl ? "Tryb połączenia" : "Connection Mode",
        (g_cfg.mode == MC_TRANSPORT_BLE) ? " selected" : "",
        (g_cfg.mode == MC_TRANSPORT_WIFI_TCP) ? " selected" : "",
        chips,
        esc_ssid,
        pl ? "Wi-Fi Hasło" : "Wi-Fi Password", esc_pass,
        pl ? "Pokaż hasło" : "Show password",
        pl ? "Adres IP Helteca (dla Wi-Fi TCP)" : "MeshCore Radio IP (for Wi-Fi TCP)", esc_host,
        (unsigned)(g_cfg.tcp_port ? g_cfg.tcp_port : 5000),
        pl ? "Strefa czasowa (UTC +/- godz., np. 1 lub 2)" : "Timezone (UTC offset hours, e.g. 1 or 2)",
        (int)g_cfg.tz_offset_h,
        pl ? "Regiony kanałów (po przecinku, np. europe,pl,pl-ds,wro,zachod)" : "Channel Regions (comma-separated, e.g. europe,pl,pl-ds,wro,zachod)",
        esc_regs,
        pl ? "Szybkie odpowiedzi (opcjonalnie, 4 przyciski)" : "Quick Replies (optional, 4 buttons)",
        esc_q[0], esc_q[1], pl ? "Jestem" : "Online", esc_q[2], esc_q[3],
        pl ? "Zapisz i uruchom ponownie" : "Save & Reboot");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

static esp_err_t portal_404_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting to MeshDeck Setup...", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void reboot_delayed_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
}

static esp_err_t portal_post_save(httpd_req_t *req)
{
    char body[1024];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) return ESP_FAIL;
    body[r] = '\0';

    char val[140];
    if (form_get_field(body, "lang", val, sizeof(val))) g_cfg.lang = (uint8_t)(atoi(val) ? 1 : 0);
    if (form_get_field(body, "mode", val, sizeof(val))) g_cfg.mode = (uint8_t)atoi(val);
    if (form_get_field(body, "ssid", val, sizeof(val))) {
        trim_whitespace(val);
        strncpy(g_cfg.wifi_ssid, val, sizeof(g_cfg.wifi_ssid) - 1);
        g_cfg.wifi_ssid[sizeof(g_cfg.wifi_ssid) - 1] = '\0';
    }
    if (form_get_field(body, "pass", val, sizeof(val))) {
        strncpy(g_cfg.wifi_pass, val, sizeof(g_cfg.wifi_pass) - 1);
        g_cfg.wifi_pass[sizeof(g_cfg.wifi_pass) - 1] = '\0';
    }
    if (form_get_field(body, "host", val, sizeof(val))) {
        trim_whitespace(val);
        strncpy(g_cfg.tcp_host, val, sizeof(g_cfg.tcp_host) - 1);
        g_cfg.tcp_host[sizeof(g_cfg.tcp_host) - 1] = '\0';
    }
    if (form_get_field(body, "port", val, sizeof(val))) {
        int p = atoi(val);
        g_cfg.tcp_port = (p > 0 && p < 65536) ? (uint16_t)p : 5000;
    }
    if (form_get_field(body, "tz", val, sizeof(val))) {
        int tz = atoi(val);
        if (tz >= -12 && tz <= 14) g_cfg.tz_offset_h = (int8_t)tz;
    }
    if (form_get_field(body, "epoch", val, sizeof(val))) {
        unsigned long ep = strtoul(val, NULL, 10);
        if (ep > 1700000000UL) {
            struct timeval tv = { .tv_sec = (time_t)ep, .tv_usec = 0 };
            settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "Synced RTC from browser clock: epoch=%lu", ep);
        }
    }
    if (form_get_field(body, "regs", val, sizeof(val))) {
        trim_whitespace(val);
        strncpy(g_cfg.regions_csv, val, sizeof(g_cfg.regions_csv) - 1);
        g_cfg.regions_csv[sizeof(g_cfg.regions_csv) - 1] = '\0';
    }
    const char *qkeys[4] = { "q1", "q2", "q3", "q4" };
    for (int i = 0; i < 4; i++) {
        if (form_get_field(body, qkeys[i], val, sizeof(val))) {
            trim_whitespace(val);
            strncpy(g_cfg.quick_replies[i], val, sizeof(g_cfg.quick_replies[i]) - 1);
            g_cfg.quick_replies[i][sizeof(g_cfg.quick_replies[i]) - 1] = '\0';
        }
    }

    app_config_save();

    const char *ok_html = "<!DOCTYPE html><html><meta charset='utf-8'>"
                          "<body style='background:#0b1220;color:#4caf50;font-family:sans-serif;padding:24px'>"
                          "<h2>Zapisano! Restart MeshDeck...</h2></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, ok_html, HTTPD_RESP_USE_STRLEN);

    xTaskCreate(reboot_delayed_task, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static void scan_nearby_wifi_for_portal(void)
{
    s_portal_ap_cnt = 0;
    wifi_scan_config_t scfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&scfg, true) != ESP_OK) return;

    uint16_t num = 20;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(num, sizeof(wifi_ap_record_t));
    if (!recs) return;
    if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
        for (uint16_t i = 0; i < num && s_portal_ap_cnt < MAX_PORTAL_APS; i++) {
            const char *ss = (const char *)recs[i].ssid;
            if (!ss[0]) continue;
            bool dup = false;
            for (int j = 0; j < s_portal_ap_cnt; j++) {
                if (strcmp(s_portal_aps[j].ssid, ss) == 0) { dup = true; break; }
            }
            if (dup) continue;
            strncpy(s_portal_aps[s_portal_ap_cnt].ssid, ss, 32);
            s_portal_aps[s_portal_ap_cnt].ssid[32] = '\0';
            s_portal_aps[s_portal_ap_cnt].rssi = recs[i].rssi;
            s_portal_ap_cnt++;
        }
    }
    free(recs);
    ESP_LOGI(TAG, "Portal Wi-Fi scan found %d unique SSIDs", s_portal_ap_cnt);
}

void mc_wifi_start_config_portal(void)
{
    ensure_wifi_base_init();
    mc_wifi_stop();

    s_portal_active = true;
    s_running = true;

    wifi_config_t ap_cfg = {0};
    strcpy((char *)ap_cfg.ap.ssid, "MeshDeck-Setup");
    ap_cfg.ap.ssid_len = strlen("MeshDeck-Setup");
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.channel = 6;

    // Start in APSTA so we can scan nearby SSIDs for one-tap selection in the Web Portal!
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    scan_nearby_wifi_for_portal();

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.stack_size = 6144;
    if (httpd_start(&s_httpd, &hcfg) == ESP_OK) {
        httpd_uri_t u_root = { .uri = "/",     .method = HTTP_GET,  .handler = portal_get_root };
        httpd_uri_t u_save = { .uri = "/save", .method = HTTP_POST, .handler = portal_post_save };
        httpd_register_uri_handler(s_httpd, &u_root);
        httpd_register_uri_handler(s_httpd, &u_save);
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, portal_404_redirect);
    }

    xTaskCreate(captive_dns_task, "cap_dns", 3072, NULL, 3, &s_dns_task);

    notify_set_status(NOTIFY_STATUS_PORTAL);
    mc_proto_set_status_text("AP: MeshDeck-Setup");
    ESP_LOGI(TAG, "Captive Portal started: SSID=MeshDeck-Setup URL=http://192.168.4.1");
}

static void portal_start_worker(void *arg)
{
    (void)arg;
    mc_wifi_start_config_portal();
    s_portal_starting = false;
    vTaskDelete(NULL);
}

void mc_wifi_start_config_portal_async(void)
{
    if (s_portal_active || s_portal_starting) return;
    s_portal_starting = true;
    s_reconn_paused = true;
    mc_proto_set_status_text("Starting Portal...");
    xTaskCreate(portal_start_worker, "portal_init", 4096, NULL, 3, NULL);
}

void mc_wifi_set_reconnect_paused(bool paused)
{
    s_reconn_paused = paused;
    if (paused && s_wifi_inited && s_running && !s_portal_active && !s_got_ip) {
        // Cancel any in-flight scan/connect attempt so UI is instantly responsive
        esp_wifi_disconnect();
    } else if (!paused && s_running && !s_portal_active && !s_got_ip) {
        s_next_reconn_ms = (esp_timer_get_time() / 1000) + 1500;
        s_wifi_need_connect = true;
    }
}

void mc_wifi_stop(void)
{
    s_running = false;
    s_portal_active = false;
    s_wifi_need_connect = false;
    s_got_ip = false;
    if (s_sock >= 0) {
        shutdown(s_sock, SHUT_RDWR);
        close(s_sock);
        s_sock = -1;
    }
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_wifi_inited) {
        esp_wifi_stop();
    }
}

bool mc_wifi_is_portal_active(void)
{
    return s_portal_active;
}
