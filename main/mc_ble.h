#ifndef MC_BLE_H
#define MC_BLE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define MC_BLE_MAX_SCAN 16

typedef struct {
    uint8_t addr[6];
    uint8_t addr_type;
    int8_t  rssi;
    char    name[32];
    bool    has_nus_uuid;
} mc_ble_dev_t;

typedef void (*mc_ble_scan_cb_t)(void);
// active=true: open PIN modal (if numcmp_code != 0, confirm numeric comparison; else user enters 6-digit PIN)
// active=false: close PIN modal
typedef void (*mc_ble_passkey_cb_t)(bool active, uint32_t numcmp_code);

void mc_ble_start(mc_ble_scan_cb_t on_scan_update, mc_ble_passkey_cb_t on_passkey_req);
void mc_ble_stop(void);
void mc_ble_start_scan(void);
void mc_ble_connect_to(const uint8_t addr[6], uint8_t addr_type, const char *name);
void mc_ble_submit_passkey(uint32_t pin);
void mc_ble_cancel_passkey(void);
void mc_ble_forget_bonds(void);
bool mc_ble_send_frame(const uint8_t *data, size_t len);
int  mc_ble_get_scan_results(mc_ble_dev_t *out, int max_out);
bool mc_ble_is_scanning(void);

#endif // MC_BLE_H
