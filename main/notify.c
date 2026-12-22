#include "notify.h"
#include "app_config.h"
#include "led_strip.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"

static const char *TAG = "NOTIFY";

static led_strip_handle_t s_led = NULL;
static QueueHandle_t s_ev_queue = NULL;
static volatile notify_status_t s_status = NOTIFY_STATUS_DISCONNECTED;

static void led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led) return;
    if (!g_cfg.led_enabled) {
        r = g = b = 0;
    }
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
}

static void led_show_idle_status(void)
{
    switch (s_status) {
        case NOTIFY_STATUS_CONNECTED:    led_set_rgb(0, 14, 4);   break; // subtle green
        case NOTIFY_STATUS_CONNECTING:   led_set_rgb(16, 10, 0);  break; // subtle amber
        case NOTIFY_STATUS_PORTAL:       led_set_rgb(0, 8, 20);   break; // subtle blue
        case NOTIFY_STATUS_DISCONNECTED:
        default:                         led_set_rgb(14, 0, 0);   break; // subtle red
    }
}

static uint32_t volume_to_duty(uint8_t vol)
{
    switch (vol) {
        case 1:  return 10;   // LOW  (~4% duty — gentle desk level on SC8002B)
        case 2:  return 44;   // MED  (~17% duty)
        case 3:  return 128;  // HIGH (50% duty — max loudness)
        default: return 0;    // OFF
    }
}

static void play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    uint32_t duty = g_cfg.sound_enabled ? volume_to_duty(g_cfg.sound_vol) : 0;
    if (duty == 0) {
        vTaskDelay(pdMS_TO_TICKS(duration_ms));
        return;
    }
    if (freq_hz == 0) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        vTaskDelay(pdMS_TO_TICKS(duration_ms));
        return;
    }
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq_hz);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void notify_task(void *arg)
{
    (void)arg;
    notify_event_t ev;
    while (1) {
        if (xQueueReceive(s_ev_queue, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (ev == NOTIFY_EVENT_CHANNEL_MSG) {
                // Bright Cyan double pulse + pleasant 2-tone chime
                for (int i = 0; i < 2; i++) {
                    led_set_rgb(0, 110, 140);
                    play_tone(i == 0 ? 880 : 1175, 95);
                    led_set_rgb(0, 15, 25);
                    vTaskDelay(pdMS_TO_TICKS(65));
                }
            } else if (ev == NOTIFY_EVENT_DM_MSG) {
                // Bright Magenta/Gold triple pulse + distinct 3-tone chime
                const uint32_t notes[3] = { 1047, 1319, 1568 };
                for (int i = 0; i < 3; i++) {
                    led_set_rgb(140, 20, 110);
                    play_tone(notes[i], 85);
                    led_set_rgb(20, 0, 20);
                    vTaskDelay(pdMS_TO_TICKS(55));
                }
            } else if (ev == NOTIFY_EVENT_CONNECTED) {
                led_set_rgb(0, 120, 30);
                play_tone(784, 70);
                play_tone(1047, 100);
            } else if (ev == NOTIFY_EVENT_ACK) {
                // Crisp high single confirmation blip + brief green pulse
                led_set_rgb(0, 140, 45);
                play_tone(1760, 55);
                vTaskDelay(pdMS_TO_TICKS(50));
            } else if (ev == NOTIFY_EVENT_DISCONNECTED) {
                // Gentle descending 2-tone disconnect alert
                led_set_rgb(130, 15, 0);
                play_tone(523, 70);
                vTaskDelay(pdMS_TO_TICKS(35));
                play_tone(392, 110);
            } else if (ev == NOTIFY_EVENT_VOL_BEEP) {
                play_tone(1047, 65);
            } else if (ev == NOTIFY_EVENT_ADVERT) {
                led_set_rgb(40, 90, 0);
                vTaskDelay(pdMS_TO_TICKS(150));
            }
            led_show_idle_status();
        } else {
            led_show_idle_status();
        }
    }
}

void notify_init(void)
{
    // WS2812 RGB LED on IO27
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_RGB_LED,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags = { .with_dma = false },
    };
    if (led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led) != ESP_OK) {
        ESP_LOGW(TAG, "WS2812 init failed");
        s_led = NULL;
    }

    // Speaker PWM on IO26 (SC8002B amplifier input)
    ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 1000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tcfg);
    ledc_channel_config_t ccfg = {
        .gpio_num = PIN_SPEAKER,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ledc_channel_config(&ccfg);

    s_ev_queue = xQueueCreate(8, sizeof(notify_event_t));
    xTaskCreate(notify_task, "notify_task", 3072, NULL, 3, NULL);
    led_show_idle_status();
}

void notify_set_status(notify_status_t st)
{
    s_status = st;
    if (s_ev_queue) {
        // Wake task gently only via timeout or next event; immediate update safe if idle
    }
}

void notify_trigger(notify_event_t ev)
{
    if (s_ev_queue) {
        xQueueSend(s_ev_queue, &ev, 0);
    }
}
