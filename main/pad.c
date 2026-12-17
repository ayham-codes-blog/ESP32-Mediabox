/* PS1 pad watcher: hold SELECT + START + L1 + R1 for one second to return to the Boot Menu.
 * Same pins and protocol as the Boot Menu sketch (DAT 15, CMD 16, ATT 17, CLK 18). */
#include "app.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_system.h"

#define P_DAT 15
#define P_CMD 16
#define P_ATT 17
#define P_CLK 18

#define BTN_SELECT (1 << 0)
#define BTN_START  (1 << 3)
#define BTN_L1     (1 << 10)
#define BTN_R1     (1 << 11)
#define COMBO      (BTN_SELECT | BTN_START | BTN_L1 | BTN_R1)

#define POLL_MS    50
#define HOLD_MS    1000

static uint8_t xfer(uint8_t out)
{
    uint8_t in = 0;
    for (int i = 0; i < 8; i++) {
        gpio_set_level(P_CMD, (out >> i) & 1);
        gpio_set_level(P_CLK, 0);
        esp_rom_delay_us(12);
        if (gpio_get_level(P_DAT)) in |= (1 << i);
        gpio_set_level(P_CLK, 1);
        esp_rom_delay_us(12);
    }
    esp_rom_delay_us(20);
    return in;
}

/* true when a pad answered; buttons are returned with 1 = pressed */
static bool poll_pad(uint16_t *buttons)
{
    gpio_set_level(P_ATT, 0);
    esp_rom_delay_us(20);
    xfer(0x01);
    uint8_t id = xfer(0x42);
    uint8_t ack = xfer(0x00);
    uint8_t b0 = xfer(0x00);
    uint8_t b1 = xfer(0x00);
    gpio_set_level(P_ATT, 1);
    gpio_set_level(P_CMD, 1);
    if (ack != 0x5A || id == 0xFF) return false;
    *buttons = (uint16_t)~((uint16_t)b0 | ((uint16_t)b1 << 8));
    return true;
}

static void pad_task(void *arg)
{
    gpio_config_t in = { .pin_bit_mask = 1ULL << P_DAT, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&in);
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << P_CMD) | (1ULL << P_ATT) | (1ULL << P_CLK),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);
    gpio_set_level(P_ATT, 1);
    gpio_set_level(P_CLK, 1);
    gpio_set_level(P_CMD, 1);

    int held = 0;
    while (1) {
        uint16_t b = 0;
        if (poll_pad(&b) && (b & COMBO) == COMBO) held += POLL_MS;
        else held = 0;

        if (held >= HOLD_MS) {
            ESP_LOGI("pad", "combo held: returning to the Boot Menu");
            if (boot_menu_select()) {
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
            held = 0;
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void pad_start(void)
{
    xTaskCreate(pad_task, "pad", 3072, NULL, 2, NULL);
}
