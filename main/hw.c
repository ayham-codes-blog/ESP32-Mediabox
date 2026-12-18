#include "app.h"
#include "driver/gpio.h"
#include "esp_system.h"

/* ---- set these for your board (or define them in the build flags) ---- */
#ifndef BOOT_BTN_GPIO
#define BOOT_BTN_GPIO 0          /* the BOOT button; this is GPIO0 on almost every ESP32 / ESP32-S3 board */
#endif

#define HOLD_MS    2500          /* hold BOOT this long: Boot Menu */
#define TAP_MAX_MS 800           /* a press shorter than this: screen on/off */
#define POLL_MS    50

static volatile bool lit;

void display_set(bool on)
{
    lit = on;
    tft_power(on);
    if ((cfg.display_on != 0) != on) {
        cfg.display_on = on;
        config_save();
    }
}

bool display_get(void) { return lit; }

static void button_task(void *arg)
{
    int held = 0;
    bool fired = false;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        if (gpio_get_level(BOOT_BTN_GPIO) == 0) {
            held += POLL_MS;
            if (held >= HOLD_MS && !fired) {
                fired = true;
                if (boot_menu_select()) {
                    vTaskDelay(pdMS_TO_TICKS(200));
                    esp_restart();
                }
            }
        } else {
            if (!fired && held >= 100 && held < TAP_MAX_MS) display_set(!lit);   /* a short tap */
            held = 0;
            fired = false;
        }
    }
}

void hw_start(void)
{
    gpio_config_t in = { .pin_bit_mask = 1ULL << BOOT_BTN_GPIO, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&in);
    lit = cfg.display_on != 0;
    xTaskCreate(button_task, "hw_button", 3072, NULL, 4, NULL);
}
