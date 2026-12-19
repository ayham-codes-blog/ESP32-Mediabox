#include "app.h"
#include "esp_vfs_fat.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "usb/usb_host.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"

static const char *TAG = "storage";
volume_t vol_usb, vol_sd;

static sdmmc_card_t *card;
static msc_host_device_handle_t msc_dev;
static msc_host_vfs_handle_t msc_vfs;
static QueueHandle_t events;
static volatile bool refresh_wanted;

void storage_refresh(void) { refresh_wanted = true; }

static void measure(volume_t *v)
{
    if (!v->mounted) return;
    char drive[4] = { (char)('0' + v->pdrv), ':', 0 };
    FATFS *fs;
    DWORD clusters;
    if (f_getfree(drive, &clusters, &fs) != FR_OK) return;
#if FF_MAX_SS != FF_MIN_SS
    uint32_t sector = fs->ssize;
#else
    uint32_t sector = FF_MIN_SS;
#endif
    v->total = (uint64_t)(fs->n_fatent - 2) * fs->csize * sector;
    v->free = (uint64_t)clusters * fs->csize * sector;
}

static void sd_mount(void)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = GPIO_NUM_10;
    slot.host_id = SPI2_HOST;
    esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false, .max_files = 4, .allocation_unit_size = 16 * 1024
    };
    if (esp_vfs_fat_sdspi_mount("/sd", &host, &slot, &mc, &card) != ESP_OK) return;
    vol_sd.pdrv = ff_diskio_get_pdrv_card(card);
    vol_sd.mounted = true;
    measure(&vol_sd);
    ESP_LOGI(TAG, "SD mounted");
}

static void usb_attach(uint8_t address)
{
    if (msc_dev) return;                       /* one flash drive at a time */
    if (msc_host_install_device(address, &msc_dev) != ESP_OK) { msc_dev = NULL; return; }
    esp_vfs_fat_mount_config_t mc = {
        .format_if_mount_failed = false, .max_files = 4, .allocation_unit_size = 16 * 1024
    };
    BYTE pdrv = 0xFF;
    /* All mounting happens in this task, so this is the slot the register call takes */
    if (ff_diskio_get_drive(&pdrv) != ESP_OK ||
        msc_host_vfs_register(msc_dev, "/usb", &mc, &msc_vfs) != ESP_OK) {
        ESP_LOGE(TAG, "USB drive could not be mounted (FAT32/exFAT with MBR expected)");
        msc_host_uninstall_device(msc_dev);
        msc_dev = NULL;
        return;
    }
    vol_usb.pdrv = pdrv;
    vol_usb.mounted = true;
    measure(&vol_usb);
}

static void usb_detach(void)
{
    vol_usb.mounted = false;
    if (msc_vfs) msc_host_vfs_unregister(msc_vfs);
    if (msc_dev) msc_host_uninstall_device(msc_dev);
    msc_vfs = NULL;
    msc_dev = NULL;
}

static void msc_event(const msc_host_event_t *event, void *arg)
{
    msc_host_event_t copy = *event;
    xQueueSend(events, &copy, 0);
}

static void usb_lib_task(void *arg)
{
    while (1) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
}

static void storage_task(void *arg)
{
    int ticks = 0;
    while (1) {
        msc_host_event_t e;
        if (xQueueReceive(events, &e, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (e.event == MSC_DEVICE_CONNECTED) usb_attach(e.device.address);
            else if (e.event == MSC_DEVICE_DISCONNECTED) usb_detach();
        }
        ticks++;
        if (ticks % 10 == 0) {                 /* SD insert / removal */
            if (!vol_sd.mounted) {
                sd_mount();
            } else if (sdmmc_get_status(card) != ESP_OK) {
                vol_sd.mounted = false;
                esp_vfs_fat_sdcard_unmount("/sd", card);
            }
        }
        if (refresh_wanted) {
            refresh_wanted = false;
            measure(&vol_usb);
            measure(&vol_sd);
        }
    }
}

static void storage_setup(void *arg)
{
    spi_bus_config_t bus = {
        .mosi_io_num = 11, .miso_io_num = 9, .sclk_io_num = 13,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 32 * 1024
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err == ESP_OK) sd_mount();
    else ESP_LOGE(TAG, "SD bus: %s", esp_err_to_name(err));

    events = xQueueCreate(8, sizeof(msc_host_event_t));
    const usb_host_config_t host_cfg = { .skip_phy_setup = false, .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    err = usb_host_install(&host_cfg);
    if (err == ESP_OK) {
        xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 5, NULL, 1);
        const msc_host_driver_config_t msc_cfg = {
            .create_backround_task = true,         /* spelled this way in the driver */
            .task_priority = 5, .stack_size = 4096, .core_id = 1, .callback = msc_event
        };
        err = msc_host_install(&msc_cfg);
        if (err != ESP_OK) ESP_LOGE(TAG, "USB MSC: %s", esp_err_to_name(err));
    } else {
        ESP_LOGE(TAG, "USB host: %s", esp_err_to_name(err));
    }
    xTaskCreatePinnedToCore(storage_task, "storage", 6144, NULL, 4, NULL, 1);
    ESP_LOGI(TAG, "storage ready");
    vTaskDelete(NULL);
}

void storage_init(void)
{
    xTaskCreate(storage_setup, "storage_init", 6144, NULL, 4, NULL);
}

bool storage_resolve(const char *vpath, char *out, size_t len)
{
    volume_t *v;
    const char *rest;
    if (strncmp(vpath, "/usb", 4) == 0 && (vpath[4] == '/' || vpath[4] == 0)) { v = &vol_usb; rest = vpath + 4; }
    else if (strncmp(vpath, "/sd", 3) == 0 && (vpath[3] == '/' || vpath[3] == 0)) { v = &vol_sd; rest = vpath + 3; }
    else return false;
    if (!v->mounted || strchr(rest, '\\') || strchr(rest, ':')) return false;
    for (const char *p = rest; (p = strstr(p, "/..")) != NULL; p += 3) {
        if (p[3] == '/' || p[3] == 0) return false;
    }
    int n = snprintf(out, len, "%c:%s", '0' + v->pdrv, rest[0] ? rest : "/");
    if (n < 0 || n >= (int)len) return false;
    if (n > 3 && out[n - 1] == '/') out[n - 1] = 0;
    return true;
}
