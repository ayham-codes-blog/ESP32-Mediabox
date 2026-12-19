/* ILI9341 status screen on SPI3 (CS tied to GND).
 *
 * - Every text row is drawn as one full-width 320x23 band in a single window write,
 *   so the whole screen is covered without ever clearing it (no black flash, no gaps).
 * - The backlight stays off until the first complete frame is in the panel's memory.
 * - The screen can be switched off (BOOT button tap or the web page): backlight off and no drawing at all
 *   while it is off. Switching it on redraws the panel from scratch first, so it never shows white.
 * - The panel is re-initialised (no reset pulse, nothing visible) every 10 s and every
 *   second for 3 s after the number of connected clients changes, so a power dip while
 *   a phone joins the hotspot can no longer leave the screen solid white.
 */
#include <assert.h>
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
#define W        320
#define H        240
#define BAND_H   23
#define ROWS     10                     /* 10 * 23 = 230 px of text rows, last 10 px stay black */
#define TAIL_H   (H - ROWS * BAND_H)
#define CHUNK    4000                   /* bytes per SPI transaction (bus limit is 4096) */

#define WHITE  0xFFFF
#define GREEN  0x07E0
#define CYAN   0x07FF
#define YELLOW 0xFFE0
#define RED    0xF800

static spi_device_handle_t spi;
static uint16_t *band_buf;              /* W * BAND_H pixels in internal DMA RAM */
static char want[ROWS][COLS + 1], have[ROWS][COLS + 1];
static uint16_t want_col[ROWS], have_col[ROWS];
static volatile bool screen_on;         /* what the user asked for */
static volatile bool lit;               /* backlight really on */
static volatile bool ready;             /* backlight PWM is configured */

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

static void cmd_data(uint8_t c, const uint8_t *d, size_t n)
{
    cmd(c);
    if (n) send(1, d, n);
}

static void send_big(const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        size_t n = len < CHUNK ? len : CHUNK;
        send(1, p, n);
        p += n;
        len -= n;
    }
}

static void window(int x0, int y0, int x1, int y1)
{
    uint8_t ca[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    uint8_t ra[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    cmd(0x2A); send(1, ca, 4);
    cmd(0x2B); send(1, ra, 4);
    cmd(0x2C);
}

/* Renders one text row (scale-2 5x7 font) into the band buffer */
static void render_band(const char *s, uint16_t fg)
{
    uint16_t on = (fg >> 8) | (fg << 8);
    memset(band_buf, 0, W * BAND_H * sizeof(uint16_t));
    for (int i = 0; i < COLS && s[i]; i++) {
        char c = s[i];
        if (c == ' ') continue;
        if (c < 32 || c > 125) c = '?';
        const uint8_t *g = font5x7[c - 32];
        for (int col = 0; col < 10; col++) {
            for (int row = 0; row < 14; row++) {
                if (g[col / 2] & (1 << (row / 2))) band_buf[(6 + row) * W + 4 + i * 12 + col] = on;
            }
        }
    }
}

static void draw_row(int r)
{
    render_band(want[r], want_col[r]);
    window(0, r * BAND_H, W - 1, r * BAND_H + BAND_H - 1);
    send_big(band_buf, W * BAND_H * sizeof(uint16_t));
    strlcpy(have[r], want[r], sizeof(have[r]));
    have_col[r] = want_col[r];
}

static void flush(bool force)
{
    for (int r = 0; r < ROWS; r++) {
        if (force || strcmp(want[r], have[r]) != 0 || want_col[r] != have_col[r]) draw_row(r);
    }
    if (force) {
        memset(band_buf, 0, W * TAIL_H * sizeof(uint16_t));
        window(0, ROWS * BAND_H, W - 1, H - 1);
        send_big(band_buf, W * TAIL_H * sizeof(uint16_t));
    }
}

static void set_row(int r, uint16_t colour, const char *text)
{
    strlcpy(want[r], text, sizeof(want[r]));
    want_col[r] = colour;
}

static void set_volume(int r, const char *label, const volume_t *v)
{
    char s[40];
    if (v->mounted) {
        snprintf(s, sizeof(s), "%s %.1f/%.1f GB free", label, v->free / 1073741824.0, v->total / 1073741824.0);
    } else {
        snprintf(s, sizeof(s), "%s not inserted", label);
    }
    set_row(r, v->mounted ? GREEN : YELLOW, s);
}

static void backlight(uint32_t duty)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* Called from hw.c (BOOT tap) and the web page. Off is immediate; on is done by tft_task, which redraws
 * the panel before it lights the backlight. */
void tft_power(bool on)
{
    screen_on = on;
    if (!on && ready) {
        backlight(0);
        lit = false;
    }
}

/* Full panel configuration (standard ILI9341 power, timing and gamma setup).
 * Safe to repeat while the screen is on: it is how the panel recovers after a power dip. */
static void panel_setup(void)
{
    static const uint8_t ef[] = { 0x03, 0x80, 0x02 }, cf[] = { 0x00, 0xC1, 0x30 };
    static const uint8_t ed[] = { 0x64, 0x03, 0x12, 0x81 }, e8[] = { 0x85, 0x00, 0x78 };
    static const uint8_t cb[] = { 0x39, 0x2C, 0x00, 0x34, 0x02 }, f7[] = { 0x20 }, ea[] = { 0x00, 0x00 };
    static const uint8_t c0[] = { 0x23 }, c1[] = { 0x10 }, c5[] = { 0x3E, 0x28 }, c7[] = { 0x86 };
    static const uint8_t madctl[] = { 0x28 }, vscr[] = { 0x00 }, pixfmt[] = { 0x55 };
    static const uint8_t b1[] = { 0x00, 0x18 }, b6[] = { 0x08, 0x82, 0x27 }, f2[] = { 0x00 }, g26[] = { 0x01 };
    static const uint8_t e0[] = { 0x0F, 0x31, 0x2B, 0x0C, 0x0E, 0x08, 0x4E, 0xF1, 0x37, 0x07, 0x10, 0x03, 0x0E, 0x09, 0x00 };
    static const uint8_t e1[] = { 0x00, 0x0E, 0x14, 0x03, 0x11, 0x07, 0x31, 0xC1, 0x48, 0x08, 0x0F, 0x0C, 0x31, 0x36, 0x0F };
    cmd_data(0xEF, ef, 3);
    cmd_data(0xCF, cf, 3);
    cmd_data(0xED, ed, 4);
    cmd_data(0xE8, e8, 3);
    cmd_data(0xCB, cb, 5);
    cmd_data(0xF7, f7, 1);
    cmd_data(0xEA, ea, 2);
    cmd_data(0xC0, c0, 1);
    cmd_data(0xC1, c1, 1);
    cmd_data(0xC5, c5, 2);
    cmd_data(0xC7, c7, 1);
    cmd_data(0x36, madctl, 1);
    cmd_data(0x37, vscr, 1);
    cmd_data(0x3A, pixfmt, 1);
    cmd_data(0xB1, b1, 2);
    cmd_data(0xB6, b6, 3);
    cmd_data(0xF2, f2, 1);
    cmd_data(0x26, g26, 1);
    cmd_data(0xE0, e0, 15);
    cmd_data(0xE1, e1, 15);
    cmd(0x11);
    vTaskDelay(pdMS_TO_TICKS(120));
    flush(true);                        /* picture is in memory before the display is switched on */
    cmd(0x29);
}

/* Hard reset of the panel with the light off, so a corrupted panel is never seen. CS is tied to GND, so one
 * noise glitch on SCLK can shift every following byte; only a reset puts the panel back in step. */
static void hard_heal(void)
{
    backlight(0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(150));
    panel_setup();
    vTaskDelay(pdMS_TO_TICKS(50));
    if (screen_on) backlight(160);
}

static void init(void)
{
    gpio_reset_pin(PIN_DC);
    gpio_reset_pin(PIN_RST);
    gpio_set_direction(PIN_DC, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_RST, 1);

    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 44100, .clk_cfg = LEDC_AUTO_CLK
    };
    ledc_timer_config(&timer);
    ledc_channel_config_t ch = {
        .gpio_num = PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0      /* dark until the first frame */
    };
    ledc_channel_config(&ch);
    ready = true;

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_SCLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 20 * 1000 * 1000, .mode = 0, .spics_io_num = -1, .queue_size = 1
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &dev, &spi));

    band_buf = heap_caps_malloc(W * BAND_H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    assert(band_buf);

    gpio_set_level(PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(150));
}

static void build_frame(int clients, int unknown)
{
    char s[64], ip[16];
    set_row(0, CYAN, "ESP32 MediaBox");
    set_row(1, WHITE, cfg.ap_ssid);
    set_row(2, WHITE, "http://" AP_IP);
    if (net_sta_ip(ip, sizeof(ip))) snprintf(s, sizeof(s), "STA: %s", ip);
    else snprintf(s, sizeof(s), "STA: Offline");
    set_row(3, WHITE, s);
    set_row(4, WHITE, "");
    snprintf(s, sizeof(s), "Devices: %d   New: %d", clients, unknown);
    set_row(5, unknown ? RED : GREEN, s);
    set_volume(6, "USB", &vol_usb);
    set_volume(7, "SD ", &vol_sd);
    set_row(8, WHITE, "");
    set_row(9, YELLOW, nvs_ok ? "" : "NVS: flash partitions.bin");
}

static void tft_task(void *arg)
{
    int clients, unknown, last_clients = -1, tick = 0, fast_heals = 0, sub = 0, heal_in = -1, hard_heals = 0;

    init();
    screen_on = cfg.display_on != 0;      /* saved choice; the screen starts off until you switch it on */
    net_counts(&clients, &unknown);
    build_frame(clients, unknown);
    panel_setup();
    vTaskDelay(pdMS_TO_TICKS(50));
    if (screen_on) { backlight(160); lit = true; }

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (!screen_on) {                 /* off: no drawing, no SPI traffic, nothing to glitch */
            if (lit) { backlight(0); lit = false; }
            continue;
        }
        if (!lit) {                       /* just switched on: fresh picture first, then the light */
            net_counts(&clients, &unknown);
            build_frame(clients, unknown);
            panel_setup();
            vTaskDelay(pdMS_TO_TICKS(50));
            backlight(160);
            lit = true;
            last_clients = clients;
            continue;
        }
        if (++sub < 4) continue;          /* the normal update runs once a second */
        sub = 0;
        tick++;
        net_counts(&clients, &unknown);
        build_frame(clients, unknown);
        if (clients != last_clients) {
            last_clients = clients;
            fast_heals = 3;             /* a phone joined or left: re-initialise for the next 3 s */
            hard_heals = 2;             /* and reset the panel with the light off, 2 s and 6 s later */
            heal_in = 2;
        }
        if (heal_in > 0 && --heal_in == 0) {
            hard_heal();
            heal_in = --hard_heals > 0 ? 4 : -1;
        } else if (fast_heals > 0 || tick % 10 == 0) {
            if (fast_heals > 0) fast_heals--;
            panel_setup();              /* redraws everything, recovers a panel that lost its settings */
        } else {
            flush(false);
        }
        if (tick % 30 == 0) storage_refresh();
    }
}

void tft_start(void)
{
    xTaskCreate(tft_task, "tft", 5120, NULL, 2, NULL);
}
