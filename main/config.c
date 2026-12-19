#include "app.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"

#define CFG_VERSION 2
#define CFG_V1_SIZE offsetof(settings_t, guest_upload)   /* an old save ends right here */
#define SESSIONS    8

settings_t cfg;
named_t named[MAX_NAMED];
int named_count;
blocked_t blocked[MAX_BLOCKED];
int blocked_count;
bool nvs_ok;

static char tokens[SESSIONS][33];
static int next_token, failures;
static int64_t locked_until;

static void defaults(void)
{
    memset(&cfg, 0, sizeof(cfg));
    cfg.version = CFG_VERSION;
    strcpy(cfg.ap_ssid, "ESP32-MediaBox");
    strcpy(cfg.ap_pass, "mediabox123");
    cfg.ap_channel = 1;
    strcpy(cfg.pin, "1234");
    strcpy(cfg.r_ip, "192.168.1.1");
    cfg.display_on = 1;
}

/* MediaBox keeps its settings in the private "nvs_apps" partition (0xFF0000).
 * The shared "nvs" partition (Hub pairings, other apps) is never written, never erased. */
#define STORE "nvs_apps"
#define NS    "mediabox"

static bool load_all(nvs_handle_t h)
{
    /* Start from the defaults: a version 1 save is shorter, so the new fields simply keep their defaults
     * and nobody loses their Wi-Fi, router or PIN settings when updating the firmware. */
    settings_t tmp = cfg;
    size_t len = sizeof(tmp);
    bool found = false;
    if (nvs_get_blob(h, "cfg", &tmp, &len) == ESP_OK && len >= CFG_V1_SIZE &&
        tmp.version >= 1 && tmp.version <= CFG_VERSION) {
        tmp.version = CFG_VERSION;
        cfg = tmp;
        found = true;
    }
    len = sizeof(named);
    if (nvs_get_blob(h, "named", named, &len) == ESP_OK) named_count = len / sizeof(named_t);
    len = sizeof(blocked);
    if (nvs_get_blob(h, "blocked", blocked, &len) == ESP_OK) blocked_count = len / sizeof(blocked_t);
    return found;
}

void config_init(void)
{
    defaults();
    nvs_handle_t h;
    esp_err_t err = nvs_flash_init_partition(STORE);       /* never erased, even on error */
    nvs_ok = err == ESP_OK;
    if (!nvs_ok) ESP_LOGE("cfg", "partition %s: %s (flash partitions.bin)", STORE, esp_err_to_name(err));

    bool found = false;
    if (nvs_ok && nvs_open_from_partition(STORE, NS, NVS_READONLY, &h) == ESP_OK) {
        found = load_all(h);
        nvs_close(h);
    }
    if (!found) {
        /* First start with the private partition: copy the old settings out of the shared "nvs"
         * (read only) so Wi-Fi name, PIN and router settings survive the move. */
        if (nvs_flash_init() == ESP_OK && nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
            found = load_all(h);
            nvs_close(h);
            if (found && nvs_ok) {
                ESP_LOGI("cfg", "settings copied from shared nvs to %s", STORE);
                config_save();
                if (named_count) named_save();
                if (blocked_count) blocked_save();
            }
        }
    }
    cfg.display_on = 1;     /* the screen always starts lit; BOOT tap or the web page switches it off */
}

static void blob_save(const char *key, const void *data, size_t len)
{
    nvs_handle_t h;
    if (!nvs_ok || nvs_open_from_partition(STORE, NS, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = len ? nvs_set_blob(h, key, data, len) : nvs_erase_key(h, key);
    if (err == ESP_OK) nvs_commit(h);
    else ESP_LOGW("cfg", "save %s: %s", key, esp_err_to_name(err));
    nvs_close(h);
}

void config_save(void) { blob_save("cfg", &cfg, sizeof(cfg)); }
void named_save(void)  { blob_save("named", named, named_count * sizeof(named_t)); }
void blocked_save(void) { blob_save("blocked", blocked, blocked_count * sizeof(blocked_t)); }

bool blocked_has(const uint8_t *mac)
{
    for (int i = 0; i < blocked_count; i++) {
        if (memcmp(blocked[i].mac, mac, 6) == 0) return true;
    }
    return false;
}

const char *named_find(const uint8_t *mac)
{
    for (int i = 0; i < named_count; i++) {
        if (memcmp(named[i].mac, mac, 6) == 0) return named[i].name;
    }
    return NULL;
}

static bool pin_check(const char *pin)
{
    if (esp_timer_get_time() < locked_until) return false;
    if (strcmp(pin, cfg.pin) == 0) { failures = 0; return true; }
    if (++failures >= 5) {
        failures = 0;
        locked_until = esp_timer_get_time() + 60LL * 1000000;
    }
    return false;
}

const char *auth_unlock(const char *pin)
{
    if (!pin_check(pin)) return NULL;
    uint8_t raw[16];
    esp_fill_random(raw, sizeof(raw));
    char *t = tokens[next_token++ % SESSIONS];
    for (int i = 0; i < 16; i++) sprintf(t + i * 2, "%02x", raw[i]);
    return t;
}

/* Web UI sends X-Token; WebDAV clients send Basic auth with the PIN as password */
bool auth_ok(httpd_req_t *req)
{
    char hdr[128];
    if (httpd_req_get_hdr_value_str(req, "X-Token", hdr, sizeof(hdr)) == ESP_OK && strlen(hdr) == 32) {
        for (int i = 0; i < SESSIONS; i++) {
            if (strcmp(tokens[i], hdr) == 0) return true;
        }
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncmp(hdr, "Basic ", 6) == 0) {
        unsigned char plain[96];
        size_t n = 0;
        if (mbedtls_base64_decode(plain, sizeof(plain) - 1, &n, (unsigned char *)hdr + 6, strlen(hdr + 6)) == 0) {
            plain[n] = 0;
            char *colon = strchr((char *)plain, ':');
            if (colon) return pin_check(colon + 1);
        }
    }
    return false;
}

/* The page puts the token in the URL for <video>/<audio>/download links, which cannot send headers */
bool auth_ok_q(httpd_req_t *req)
{
    char q[160], t[40];
    if (auth_ok(req)) return true;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return false;
    if (httpd_query_key_value(q, "t", t, sizeof(t)) != ESP_OK || strlen(t) != 32) return false;
    for (int i = 0; i < SESSIONS; i++) {
        if (strcmp(tokens[i], t) == 0) return true;
    }
    return false;
}
