/* ILI9341 dashboard on SPI3 (CS tied to GND), using the init sequence proven on this board */
#include "app.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"

#define PIN_MOSI 12
#define PIN_SCLK 48
#define PIN_DC   47
#define PIN_RST  3
#define PIN_BL   39
#define COLS     26

#define WHITE  0xFFFF
#define GREEN  0x07E0
#define CYAN   0x07FF
#define YELLOW 0xFFE0
#define RED    0xF800

static spi_device_handle_t spi;

static const uint8_t font5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},{0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {127,9,9,9,6},{62,65,81,33,94},{127,9,25,41,70},
    {70,73,73,73,49},{1,1,127,1,1},{63,64,64,64,63},
    {31,32,64,32,31},{63,64,56,64,63},{99,20,8,20,99},
    {7,8,112,8,7},{97,81,73,69,67},{0,127,65,65,0},
    {2,4,8,16,32},{0,65,65,127,0},{4,2,1,2,4},
    {64,64,64,64,64},{0,1,2,4,0},{32,84,84,84,120},
    {127,72,68,68,56},{56,68,68,68,32},{56,68,68,72,127},
    {56,84,84,84,24},{8,126,9,1,2},{12,82,82,82,62},
    {127,8,4,4,120},{0,68,125,64,0},{32,64,68,61,0},
    {127,16,40,68,0},{0,65,127,64,0},{124,4,24,4,120},
    {124,8,4,4,120},{56,68,68,68,56},{124,20,20,20,8},
    {8,20,20,24,124},{124,8,4,4,8},{72,84,84,84,32},
    {4,63,68,64,32},{60,64,64,32,124},{28,32,64,32,28},
    {60,64,48,64,60},{68,40,16,40,68},{12,80,80,80,60},
    {68,100,84,76,68},{0,8,54,65,0},{0,0,127,0,0},
    {0,65,54,8,0}
};
static void send(int dc, const void *data, size_t len)
{
    gpio_set_level(PIN_DC, dc);
    spi_transaction_t t = { .length = len * 8, .tx_buffer = data };
    spi_device_polling_transmit(spi, &t);
}

static void cmd(uint8_t c) { send(0, &c, 1); }

static void window(int x0, int y0, int x1, int y1)
{
    uint8_t ca[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    uint8_t ra[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    cmd(0x2A); send(1, ca, 4);
    cmd(0x2B); send(1, ra, 4);
    cmd(0x2C);
}

static void draw_char(int x, int y, char c, uint16_t fg)
{
    static uint16_t px[12 * 14];                  /* scale 2 glyph */
    if (c < 32 || c > 125) c = '?';
    const uint8_t *g = font5x7[c - 32];
    uint16_t on = (fg >> 8) | (fg << 8);
    for (int row = 0; row < 14; row++) {
        for (int col = 0; col < 12; col++) {
            px[row * 12 + col] = (col < 10 && (g[col / 2] & (1 << (row / 2)))) ? on : 0;
        }
    }
    window(x, y, x + 11, y + 13);
    send(1, px, sizeof(px));
}

/* Padded to full width, so a redraw overwrites the old text without flicker */
static void line(int row, uint16_t colour, const char *text)
{
    size_t n = strlen(text);
    for (int i = 0; i < COLS; i++) draw_char(4 + i * 12, 6 + row * 23, i < (int)n ? text[i] : ' ', colour);
}

static void volume_line(int row, const char *label, const volume_t *v)
{
    char s[40];
    if (v->mounted) {
        snprintf(s, sizeof(s), "%s %.1f/%.1f GB free", label, v->free / 1073741824.0, v->total / 1073741824.0);
    } else {
        snprintf(s, sizeof(s), "%s not inserted", label);
    }
    line(row, v->mounted ? GREEN : YELLOW, s);
}

static void clear(void)
{
    static uint16_t black[320];
    window(0, 0, 319, 239);
    for (int y = 0; y < 240; y++) send(1, black, sizeof(black));
}

static void init(void)
{
    gpio_set_direction(PIN_DC, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);

    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 44100, .clk_cfg = LEDC_AUTO_CLK
    };
    ledc_timer_config(&timer);
    ledc_channel_config_t ch = {
        .gpio_num = PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 160
    };
    ledc_channel_config(&ch);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_SCLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 40 * 1000 * 1000, .mode = 0, .spics_io_num = -1, .queue_size = 1
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &dev, &spi));

    gpio_set_level(PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(120));
    cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120));
    uint8_t madctl = 0x28, pixfmt = 0x55;
    cmd(0x36); send(1, &madctl, 1);
    cmd(0x3A); send(1, &pixfmt, 1);
    cmd(0x29);
    clear();
}

static void tft_task(void *arg)
{
    init();
    int tick = 0;
    while (1) {
        char s[64], ip[16];
        int clients, unknown;
        net_counts(&clients, &unknown);
        line(0, CYAN, "ESP32 MediaBox");
        line(1, WHITE, cfg.ap_ssid);
        line(2, WHITE, "http://" AP_IP);
        if (net_sta_ip(ip, sizeof(ip))) snprintf(s, sizeof(s), "STA: %s", ip);
        else snprintf(s, sizeof(s), "STA: Offline");
        line(3, WHITE, s);
        snprintf(s, sizeof(s), "Devices: %d   New: %d", clients, unknown);
        line(5, unknown ? RED : GREEN, s);
        volume_line(6, "USB", &vol_usb);
        volume_line(7, "SD ", &vol_sd);
        line(9, YELLOW, nvs_ok ? "" : "NVS error: not saving");
        if (++tick % 15 == 0) storage_refresh();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void tft_start(void)
{
    xTaskCreate(tft_task, "tft", 4096, NULL, 2, NULL);
}
