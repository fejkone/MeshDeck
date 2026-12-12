#ifndef UI_DESK_H
#define UI_DESK_H

#include <stdbool.h>
#include <stdint.h>

void ui_desk_init(void);
void ui_desk_request_refresh(void);
void ui_desk_request_scan_refresh(void);
void ui_desk_request_passkey(bool active, uint32_t numcmp_code);
void ui_desk_process_pending(void);
// Returns true if tap woke screensaver (caller should swallow the wake tap)
bool ui_desk_on_touch_activity(void);
// Physical BOOT button (IO28): short press toggles Settings, long press switches BLE <-> Wi-Fi
void ui_desk_on_boot_short(void);
void ui_desk_on_boot_long(void);

#endif // UI_DESK_H
