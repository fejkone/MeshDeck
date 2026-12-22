#ifndef MC_PROTO_H
#define MC_PROTO_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define MC_MAX_MESSAGES   80
#define MC_MAX_CONTACTS   64
#define MC_MAX_CHANNELS   24
#define MC_MSG_TEXT_MAX   160

typedef enum {
    MC_MSG_CHANNEL = 0,
    MC_MSG_DM = 1,
    MC_MSG_SYSTEM = 2,
} mc_msg_type_t;

typedef struct {
    uint32_t id;
    mc_msg_type_t type;
    uint8_t  channel_idx;
    char     channel_name[33];
    char     sender[36];
    uint8_t  sender_prefix[6];
    char     text[MC_MSG_TEXT_MAX];
    uint32_t timestamp;
    float    snr;
    bool     has_snr;
    bool     outgoing;
    // v1.2 ACK tracking for outgoing DMs & hop count for incoming messages
    uint32_t ack_crc;
    uint8_t  ack_state;     // 0=none, 1=waiting ACK, 2=confirmed (ACK), 3=failed/timeout
    uint16_t ack_rtt_ms;
    uint8_t  hops;          // 0=direct, 1..63=hop count from MeshCore path_len
    bool     has_hops;
} mc_message_t;

typedef struct {
    uint8_t  prefix[6];
    char     name[36];
    char     last_text[64];
    uint32_t last_ts;
    uint16_t unread;
    uint16_t msg_count;
} mc_dm_thread_t;

typedef struct {
    uint8_t  pubkey[32];
    uint8_t  type;      // 1=Chat, 2=Repeater, 3=Room
    uint8_t  flags;     // bit 0 = MeshCore favourite flag
    bool     favorite;  // effective favorite (Heltec flag or local star)
    char     name[33];
    uint32_t last_seen;
} mc_contact_t;

typedef struct {
    uint8_t  idx;
    char     name[33];
    uint16_t unread;
} mc_channel_info_t;

typedef struct {
    bool     connected;
    char     transport_label[16]; // "BLE" or "WiFi"
    char     status_text[48];
    char     self_name[36];
    char     model[40];
    uint16_t battery_mv;
    float    radio_freq_mhz;
    uint8_t  max_channels;
    uint16_t contact_count;
    uint16_t channel_count;
    uint32_t rx_chan_count;
    uint32_t rx_dm_count;
    uint32_t unread_chan;
    uint32_t unread_dm;
    bool     time_synced;
    bool     ntp_synced;
    // v1.2 diagnostics & ACK state
    uint8_t  fw_ver;
    char     fw_str[24];
    float    last_snr;
    bool     has_last_snr;
    uint32_t ack_rx_count;
    uint32_t ack_version;
    // v1.3 path hash mode (0=1B, 1=2B, 2=3B) & radio default flood scope
    uint8_t  path_hash_mode;
    bool     has_path_hash_mode;
    char     default_scope[32];
} mc_state_t;

typedef bool (*mc_tx_frame_fn)(const uint8_t *data, size_t len);
typedef void (*mc_ui_update_cb_t)(void);

void mc_proto_init(mc_ui_update_cb_t on_ui_update);
void mc_proto_load_history(void);
void mc_proto_clear_history(void);
void mc_proto_set_transport(mc_tx_frame_fn tx_fn, const char *label);
void mc_proto_on_connected(void);
void mc_proto_on_disconnected(const char *reason);
void mc_proto_set_status_text(const char *text);
void mc_proto_on_ntp_synced(void);

// Feed one complete MeshCore frame (payload without TCP '>' header)
void mc_proto_on_frame(const uint8_t *frame, size_t len);

// Periodic maintenance (call every ~250ms from background task)
void mc_proto_tick(void);

// Returns true if connected and no MeshCore frames arrived for > max_idle_ms
bool mc_proto_is_rx_stale(int64_t max_idle_ms);

// Outbound actions
bool mc_proto_send_channel_msg(uint8_t channel_idx, const char *text);
bool mc_proto_send_dm(const uint8_t pubkey_prefix[6], const char *text);
bool mc_proto_send_advert(void);
bool mc_proto_set_path_hash_mode(uint8_t mode); // 0=1B, 1=2B, 2=3B
void mc_proto_inject_test_msg(bool is_dm);

// Per-channel Flood Scope (Region) helpers (v1.3)
#define MC_MAX_REGIONS 16
int  mc_proto_get_regions(char out_arr[][32], int max_out);
void mc_proto_get_channel_region(uint8_t ch_idx, char *out, size_t out_sz);
void mc_proto_set_channel_region(uint8_t ch_idx, const char *region_name);
void mc_proto_cycle_channel_region(uint8_t ch_idx);

// Thread-safe getters & contact favorites for UI
void mc_proto_get_state(mc_state_t *out);
int  mc_proto_get_messages(mc_message_t *out_arr, int max_out);
int  mc_proto_get_channels(mc_channel_info_t *out_arr, int max_out);
int  mc_proto_get_contacts(mc_contact_t *out_arr, int max_out);
int  mc_proto_get_dm_threads(mc_dm_thread_t *out_arr, int max_out);
bool mc_proto_toggle_contact_fav(const uint8_t pubkey_prefix[6]);
void mc_proto_clear_unread(bool clear_chan, bool clear_dm);
void mc_proto_clear_channel_unread(uint8_t ch_idx);
void mc_proto_clear_dm_unread_for(const uint8_t prefix[6]);
int  mc_proto_get_channel_name(uint8_t idx, char *out, size_t out_sz);
bool mc_proto_get_last_dm_sender(uint8_t out_prefix[6], char *out_name, size_t name_sz);

#endif // MC_PROTO_H
