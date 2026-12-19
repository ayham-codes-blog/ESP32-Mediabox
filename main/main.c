#include "app.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_ota_ops.h"

bool boot_menu_select(void)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                        ESP_PARTITION_SUBTYPE_ANY, "boot-menu");
    return p != NULL && esp_ota_set_boot_partition(p) == ESP_OK;
}

void app_main(void)
{
    /* After a crash, fall back to the boot menu instead of boot-looping */
    esp_reset_reason_t why = esp_reset_reason();
    if (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT) {
        if (boot_menu_select()) esp_restart();
    }

    /* Hold the MAX98357A inputs low so the amplifier stays silent */
    const gpio_num_t amp[] = { GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_42 };
    for (int i = 0; i < 3; i++) {
        gpio_reset_pin(amp[i]);
        gpio_set_direction(amp[i], GPIO_MODE_OUTPUT);
        gpio_set_level(amp[i], 0);
    }

    config_init();
    net_init();
    storage_init();
    web_start();
    tft_start();
    hw_start();      /* BOOT button: tap = screen on/off, hold 2.5 s = Boot Menu */
    pad_start();
}
