#ifndef MC_WIFI_H
#define MC_WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

void mc_wifi_start_sta_tcp(void);
void mc_wifi_start_config_portal(void);
void mc_wifi_start_config_portal_async(void);
void mc_wifi_set_reconnect_paused(bool paused);
void mc_wifi_stop(void);
bool mc_wifi_send_frame(const uint8_t *data, size_t len);
bool mc_wifi_is_portal_active(void);

#endif // MC_WIFI_H
