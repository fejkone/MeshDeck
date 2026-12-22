#ifndef NOTIFY_H
#define NOTIFY_H

#include <stdbool.h>

typedef enum {
    NOTIFY_STATUS_DISCONNECTED = 0,
    NOTIFY_STATUS_CONNECTING,
    NOTIFY_STATUS_CONNECTED,
    NOTIFY_STATUS_PORTAL,
} notify_status_t;

typedef enum {
    NOTIFY_EVENT_CHANNEL_MSG = 0,
    NOTIFY_EVENT_DM_MSG,
    NOTIFY_EVENT_CONNECTED,
    NOTIFY_EVENT_ADVERT,
    NOTIFY_EVENT_ACK,
    NOTIFY_EVENT_DISCONNECTED,
    NOTIFY_EVENT_VOL_BEEP,
} notify_event_t;

void notify_init(void);
void notify_set_status(notify_status_t st);
void notify_trigger(notify_event_t ev);

#endif // NOTIFY_H
