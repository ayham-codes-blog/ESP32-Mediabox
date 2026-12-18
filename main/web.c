#include "app.h"
#include "lwip/sockets.h"
#include "esp_timer.h"
#include "esp_system.h"
#include <time.h>
#include <sys/time.h>

#define WORKERS  3
#define BODY_MAX 2048
#define CHAT_N   30

extern const char index_start[] asm("_binary_index_html_start");

typedef struct { httpd_req_t *req; job_fn fn; } job_t;
static QueueHandle_t jobs;
static char *clip;                                  /* 4 KB in PSRAM */
static char (*chat)[240];
static int chat_total;
static SemaphoreHandle_t progress_lock;

/* ---- helpers ---- */
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

void url_decode(char *s, bool plus_is_space)
{
    char *w = s;
    for (; *s; s++) {
        if (*s == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            *w++ = (char)(hexval(s[1]) * 16 + hexval(s[2]));
            s += 2;
        } else {
            *w++ = (plus_is_space && *s == '+') ? ' ' : *s;
        }
    }
    *w = 0;
}

void url_encode(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (; *in && o + 4 < len; in++) {
        unsigned char c = *in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("/-_.~", c)) {
            out[o++] = c;
        } else {
            o += sprintf(out + o, "%%%02X", c);
        }
    }
    out[o] = 0;
}

/* The encoded value (%3A, %D8%A7 ...) is up to 3x longer than the text, so it is read into a
 * bigger buffer first. Reading it straight into "out" cut MACs, SSIDs and passwords short. */
bool form_get(const char *body, const char *key, char *out, size_t len)
{
    out[0] = 0;
    size_t cap = len * 3 + 1;
    char *raw = malloc(cap);
    if (!raw) return false;
    bool ok = httpd_query_key_value(body, key, raw, cap) == ESP_OK;
    if (ok) {
        url_decode(raw, true);
        ok = strlcpy(out, raw, len) < len;
    }
    free(raw);
    return ok;
}

bool query_get(httpd_req_t *req, const char *key, char *out, size_t len)
{
    char *q = malloc(CONFIG_HTTPD_MAX_URI_LEN + 1);
    char *raw = malloc(PATH_LEN * 3);
    bool ok = q && raw &&
              httpd_req_get_url_query_str(req, q, CONFIG_HTTPD_MAX_URI_LEN + 1) == ESP_OK &&
              httpd_query_key_value(q, key, raw, PATH_LEN * 3) == ESP_OK;
    if (ok) {
        url_decode(raw, false);                     /* the page uses encodeURIComponent */
        ok = strlcpy(out, raw, len) < len;
    }
    free(q);
    free(raw);
    return ok;
}

static char *read_body(httpd_req_t *req)
{
    if (req->content_len >= BODY_MAX) return NULL;
    char *b = calloc(1, req->content_len + 1);
    size_t got = 0;
    while (b && got < req->content_len) {
        int n = httpd_req_recv(req, b + got, req->content_len - got);
        if (n <= 0) { free(b); return NULL; }
        got += n;
    }
    return b;
}

esp_err_t web_json(httpd_req_t *req, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_sendstr(req, s);
    cJSON_free(s);
    return r;
}

esp_err_t web_error(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

uint32_t web_peer_ip(httpd_req_t *req)
{
    struct sockaddr_in6 a = { 0 };
    socklen_t len = sizeof(a);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&a, &len) != 0) return 0;
    if (((struct sockaddr *)&a)->sa_family == AF_INET) return ((struct sockaddr_in *)&a)->sin_addr.s_addr;
    return a.sin6_addr.un.u32_addr[3];
}

/* ---- background workers so long transfers do not block the page ---- */
static void worker(void *arg)
{
    job_t j;
    while (1) {
        if (xQueueReceive(jobs, &j, portMAX_DELAY) != pdTRUE) continue;
        if (j.fn(j.req) != ESP_OK) httpd_sess_trigger_close(j.req->handle, httpd_req_to_sockfd(j.req));
        httpd_req_async_handler_complete(j.req);
    }
}

esp_err_t run_async(httpd_req_t *req, job_fn fn)
{
    job_t j = { .fn = fn };
    if (httpd_req_async_handler_begin(req, &j.req) != ESP_OK) return ESP_FAIL;
    if (xQueueSend(jobs, &j, 0) != pdTRUE) {
        web_error(j.req, "503 Service Unavailable", "Busy, try again");
        httpd_sess_trigger_close(j.req->handle, httpd_req_to_sockfd(j.req));
        httpd_req_async_handler_complete(j.req);
    }
    return ESP_OK;
}

/* ---- pages and API ---- */
static esp_err_t index_handler(httpd_req_t *req)
{
    char ua[200] = "";
    httpd_req_get_hdr_value_str(req, "User-Agent", ua, sizeof(ua));
    net_note_client(web_peer_ip(req), ua);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_sendstr(req, index_start);
}

static esp_err_t redirect_404(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" AP_IP "/");
    httpd_resp_sendstr(req, "Open http://" AP_IP "/");
    return ESP_OK;
}

static void add_volume(cJSON *root, const char *key, const volume_t *v)
{
    cJSON *o = cJSON_AddObjectToObject(root, key);
    cJSON_AddBoolToObject(o, "mounted", v->mounted);
    cJSON_AddNumberToObject(o, "total", (double)v->total);
    cJSON_AddNumberToObject(o, "free", (double)v->free);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    char ip[16] = "";
    int clients, unknown;
    net_counts(&clients, &unknown);
    net_sta_ip(ip, sizeof(ip));
    add_volume(r, "usb", &vol_usb);
    add_volume(r, "sd", &vol_sd);
    cJSON_AddNumberToObject(r, "clients", clients);
    cJSON_AddNumberToObject(r, "unknown", unknown);
    cJSON_AddStringToObject(r, "staIp", ip);
    cJSON_AddStringToObject(r, "staSsid", cfg.sta_ssid);
    bool admin = auth_ok(req);
    cJSON_AddBoolToObject(r, "unlocked", admin);
    cJSON_AddBoolToObject(r, "guestUpload", cfg.guest_upload != 0);
    cJSON_AddBoolToObject(r, "display", display_get());
    if (admin) cJSON_AddBoolToObject(r, "defaultPin", strcmp(cfg.pin, "1234") == 0);
    cJSON_AddBoolToObject(r, "nvsOk", nvs_ok);
    cJSON_AddNumberToObject(r, "heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(r, "psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(r, "heapMin", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(r, "uptime", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(r, "time", (double)time(NULL));
    cJSON_AddStringToObject(r, "build", __DATE__ " " __TIME__);
    net_sta_status(r);
    return web_json(req, r);
}

static esp_err_t unlock_handler(httpd_req_t *req)
{
    char *body = read_body(req);
    char pin[16];
    const char *token = (body && form_get(body, "pin", pin, sizeof(pin))) ? auth_unlock(pin) : NULL;
    free(body);
    if (!token) return web_error(req, "403 Forbidden", "Wrong PIN (5 wrong tries lock it for 1 minute)");
    return httpd_resp_sendstr(req, token);
}

static esp_err_t devices_handler(httpd_req_t *req)
{
    return web_json(req, net_devices_json(web_peer_ip(req)));
}

static bool parse_mac(const char *s, uint8_t *m)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) m[i] = v[i];
    return true;
}

/* op=name (mac,name) | relink (mac = old, to = new) | forget (mac) | kick (mac) | block (mac,name) | unblock (mac) */
static void device_op(const char *body, httpd_req_t *req)
{
    char op[10], mac_s[20], to_s[20], name[32];
    uint8_t mac[6], to[6];
    form_get(body, "op", op, sizeof(op));
    form_get(body, "mac", mac_s, sizeof(mac_s));
    if (!parse_mac(mac_s, mac)) { web_error(req, "400 Bad Request", "Bad MAC"); return; }
    int i = 0;
    while (i < named_count && memcmp(named[i].mac, mac, 6) != 0) i++;

    if (strcmp(op, "kick") == 0) {
        net_kick(mac);
        httpd_resp_sendstr(req, "Disconnected. It may rejoin by itself.");
        return;
    } else if (strcmp(op, "block") == 0) {
        if (!blocked_has(mac)) {
            if (blocked_count >= MAX_BLOCKED) { web_error(req, "409 Conflict", "Block list is full: unblock one first"); return; }
            memcpy(blocked[blocked_count].mac, mac, 6);
            blocked[blocked_count].label[0] = 0;
            if (!form_get(body, "name", blocked[blocked_count].label, sizeof(blocked[0].label)) && i < named_count) {
                strlcpy(blocked[blocked_count].label, named[i].name, sizeof(blocked[0].label));
            }
            blocked_count++;
            blocked_save();
        }
        net_kick(mac);
        httpd_resp_sendstr(req, "Blocked");
        return;
    } else if (strcmp(op, "unblock") == 0) {
        for (int k = 0; k < blocked_count; k++) {
            if (memcmp(blocked[k].mac, mac, 6) != 0) continue;
            memmove(&blocked[k], &blocked[k + 1], (blocked_count - k - 1) * sizeof(blocked_t));
            blocked_count--;
            blocked_save();
            break;
        }
        httpd_resp_sendstr(req, "Unblocked");
        return;
    }

    if (strcmp(op, "name") == 0 && form_get(body, "name", name, sizeof(name)) && name[0]) {
        for (int k = 0; k < named_count; k++) {
            if (k != i && strcasecmp(named[k].name, name) == 0) {
                web_error(req, "409 Conflict", "That name is already saved. Use Re-link MAC to move it to the new device.");
                return;
            }
        }
        if (i == named_count) {
            if (named_count >= MAX_NAMED) { web_error(req, "409 Conflict", "20 saved devices: forget one first"); return; }
            memcpy(named[named_count++].mac, mac, 6);
        }
        strlcpy(named[i].name, name, sizeof(named[i].name));
    } else if (strcmp(op, "relink") == 0 && i < named_count &&
               form_get(body, "to", to_s, sizeof(to_s)) && parse_mac(to_s, to)) {
        for (int k = 0; k < named_count; k++) {
            if (k != i && memcmp(named[k].mac, to, 6) == 0) {      /* the target already has its own name */
                web_error(req, "409 Conflict", "That device is already saved under another name. Forget it first.");
                return;
            }
        }
        memcpy(named[i].mac, to, 6);
    } else if (strcmp(op, "forget") == 0 && i < named_count) {
        memmove(&named[i], &named[i + 1], (named_count - i - 1) * sizeof(named_t));
        named_count--;
    } else {
        web_error(req, "400 Bad Request", "Bad request");
        return;
    }
    named_save();
    httpd_resp_sendstr(req, "OK");
}

/* POST /api/claim  name=...  : a device saves ITSELF (its own MAC only), no PIN needed.
 * Phones change their private MAC now and then. If the name is already saved under a MAC that is
 * not connected, that saved entry moves to this device instead of creating a second one. */
static esp_err_t claim_handler(httpd_req_t *req)
{
    char *body = read_body(req);
    char name[32] = "";
    uint8_t mac[6];
    bool got = body && form_get(body, "name", name, sizeof(name));
    free(body);
    char *p = name;
    while (*p == ' ') p++;
    size_t n = strlen(p);
    while (n && p[n - 1] == ' ') p[--n] = 0;
    if (!got || !n) return web_error(req, "400 Bad Request", "Enter a name (up to 30 letters)");
    if (!net_mac_for_ip(web_peer_ip(req), mac)) {
        return web_error(req, "400 Bad Request", "Cannot identify this device. Is it on the hotspot?");
    }
    const char *cur = named_find(mac);
    if (cur) return web_error(req, "409 Conflict", "This device is already saved. Use Rename (needs PIN)");
    for (int i = 0; i < named_count; i++) {
        if (strcasecmp(named[i].name, p) != 0) continue;
        if (net_mac_online(named[i].mac)) {
            return web_error(req, "409 Conflict", "A connected device already uses that name");
        }
        memcpy(named[i].mac, mac, 6);                      /* same person, new MAC */
        named_save();
        return httpd_resp_sendstr(req, "Updated: that name now follows this device");
    }
    if (named_count >= MAX_NAMED) return web_error(req, "409 Conflict", "20 saved devices: forget one first");
    memcpy(named[named_count].mac, mac, 6);
    strlcpy(named[named_count].name, p, sizeof(named[named_count].name));
    named_count++;
    named_save();
    return httpd_resp_sendstr(req, "Saved");
}

/* POST /api/clock  t=<unix seconds>&off=<minutes west of UTC> : phones set the time, so files get real dates */
static esp_err_t clock_handler(httpd_req_t *req)
{
    char *body = read_body(req);
    char t[16] = "", off[8] = "";
    bool got = body && form_get(body, "t", t, sizeof(t));
    if (got) form_get(body, "off", off, sizeof(off));
    free(body);
    if (!got) return web_error(req, "400 Bad Request", "Bad request");
    time_t want = (time_t)strtoll(t, NULL, 10), now = time(NULL);
    int o = atoi(off), a = abs(o);
    char tz[24];
    snprintf(tz, sizeof(tz), "UTC%c%d:%02d", o > 0 ? '+' : '-', a / 60, a % 60);
    setenv("TZ", tz, 1);
    tzset();
    if (want > 1700000000 && (now < 1700000000 || llabs((long long)(want - now)) > 120)) {
        struct timeval tv = { .tv_sec = want, .tv_usec = 0 };
        settimeofday(&tv, NULL);
    }
    return httpd_resp_sendstr(req, "OK");
}

static const struct { const char *key; char *dst; size_t len; bool secret; } fields[] = {
#define F(k, m, s) { k, cfg.m, sizeof(cfg.m), s }
    F("apSsid", ap_ssid, false), F("apPass", ap_pass, true), F("pin", pin, true),
    F("rIp", r_ip, false), F("rUser", r_user, false), F("rPass", r_pass, true),
    F("loginPath", r_login_path, false), F("loginBody", r_login_body, false),
    F("rebootPath", r_reboot_path, false), F("rebootBody", r_reboot_body, false),
    F("wifiPath", r_wifi_path, false), F("wifiBody", r_wifi_body, false),
#undef F
};

static esp_err_t settings_get(httpd_req_t *req)
{
    if (!auth_ok(req)) return web_error(req, "401 Unauthorized", "Unlock with the Admin PIN");
    cJSON *r = cJSON_CreateObject();
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (!fields[i].secret) cJSON_AddStringToObject(r, fields[i].key, fields[i].dst);
    }
    return web_json(req, r);
}

static void settings_set(const char *body, httpd_req_t *req)
{
    char v[200];
    bool ap_changed = false;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (!form_get(body, fields[i].key, v, sizeof(v))) continue;
        if (fields[i].secret && !v[0]) continue;              /* blank = keep */
        if (strcmp(fields[i].key, "pin") == 0 && strlen(v) < 4) continue;
        if (strcmp(fields[i].key, "apPass") == 0 && strlen(v) < 8) continue;
        if (strncmp(fields[i].key, "ap", 2) == 0 && v[0] && strcmp(v, fields[i].dst) != 0) ap_changed = true;
        if (strcmp(fields[i].key, "apSsid") == 0 && !v[0]) continue;
        strlcpy(fields[i].dst, v, fields[i].len);
    }
    config_save();
    httpd_resp_sendstr(req, "Saved");
    if (ap_changed) net_apply_ap();
}

/* All PIN-protected actions: POST /api/admin with do=... */
static esp_err_t admin_job(httpd_req_t *req)
{
    char *body = read_body(req);
    char what[16] = "", ssid[33], pass[65], num[8];
    if (!body) { web_error(req, "400 Bad Request", "Bad request"); return ESP_FAIL; }
    form_get(body, "do", what, sizeof(what));

    if (strcmp(what, "device") == 0) {
        device_op(body, req);
    } else if (strcmp(what, "settings") == 0) {
        settings_set(body, req);
    } else if (strcmp(what, "connect") == 0) {
        bool got_ssid = form_get(body, "ssid", ssid, sizeof(ssid));
        bool got_pass = form_get(body, "pass", pass, sizeof(pass));
        if (!got_ssid || !got_pass) {                      /* too long: never mistake it for "forget" */
            web_error(req, "400 Bad Request", "Network name (32 bytes) or password (63) is too long");
            free(body);
            return ESP_OK;
        }
        if (ssid[0] && pass[0] && (strlen(pass) < 8 || strlen(pass) > 63)) {
            web_error(req, "400 Bad Request", "A Wi-Fi password is 8 to 63 characters");
            free(body);
            return ESP_OK;
        }
        strlcpy(cfg.sta_ssid, ssid, sizeof(cfg.sta_ssid));
        strlcpy(cfg.sta_pass, pass, sizeof(cfg.sta_pass));
        config_save();
        httpd_resp_sendstr(req, ssid[0] ? "Connecting. If the hotspot drops, rejoin it: the result shows in the Wi-Fi tab." : "Forgotten");
        vTaskDelay(pdMS_TO_TICKS(500));
        net_sta_connect();
    } else if (strcmp(what, "channel") == 0) {
        char ipb[16];
        form_get(body, "ch", num, sizeof(num));
        if (net_sta_ip(ipb, sizeof(ipb))) {
            web_error(req, "409 Conflict", "Disconnect from the home router first: the channel follows it");
        } else {
            httpd_resp_sendstr(req, "Channel changed. Reconnect if the hotspot drops.");
            vTaskDelay(pdMS_TO_TICKS(500));
            if (!net_apply_channel(atoi(num))) ESP_LOGW("web", "channel not applied");
        }
    } else if (strcmp(what, "reboot") == 0 || strcmp(what, "wifi") == 0) {
        int code = router_action(what[0] == 'w');
        char msg[96];
        if (code < 0) snprintf(msg, sizeof(msg), "Not sent: check router connection and action path");
        else snprintf(msg, sizeof(msg), "Router answered HTTP %d. Check that it really acted.", code);
        httpd_resp_sendstr(req, msg);
    } else if (strcmp(what, "guestup") == 0) {
        form_get(body, "on", num, sizeof(num));
        cfg.guest_upload = num[0] == '1';
        config_save();
        httpd_resp_sendstr(req, cfg.guest_upload ? "Guests can now upload new files" : "Guest uploads are off");
    } else if (strcmp(what, "display") == 0) {
        form_get(body, "on", num, sizeof(num));
        display_set(num[0] == '1');
        httpd_resp_sendstr(req, display_get() ? "Screen on" : "Screen off");
    } else if (strcmp(what, "bootmenu") == 0) {
        if (boot_menu_select()) {
            httpd_resp_sendstr(req, "Restarting into the Boot Menu");
            vTaskDelay(pdMS_TO_TICKS(800));
            esp_restart();
        }
        web_error(req, "500 Internal Server Error", "boot-menu partition has no valid app");
    } else {
        web_error(req, "400 Bad Request", "Unknown action");
    }
    free(body);
    return ESP_OK;
}

static esp_err_t admin_handler(httpd_req_t *req)
{
    if (!auth_ok(req)) {
        web_error(req, "401 Unauthorized", "Unlock with the Admin PIN");
        return ESP_FAIL;
    }
    return run_async(req, admin_job);
}

static esp_err_t scan_handler(httpd_req_t *req)
{
    char start[4];
    if (query_get(req, "start", start, sizeof(start))) net_scan_request();
    return web_json(req, net_scan_json());
}

/* ---- clipboard and chat (RAM only) ---- */
static esp_err_t share_get(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "clip", clip);
    cJSON *a = cJSON_AddArrayToObject(r, "chat");
    for (int i = chat_total > CHAT_N ? chat_total - CHAT_N : 0; i < chat_total; i++) {
        cJSON_AddItemToArray(a, cJSON_CreateString(chat[i % CHAT_N]));
    }
    return web_json(req, r);
}

static esp_err_t share_post(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) return web_error(req, "400 Bad Request", "Text too long");
    char *text = calloc(1, BODY_MAX);
    if (text && form_get(body, "clip", text, BODY_MAX)) {
        strlcpy(clip, text, 4096);
    } else if (text && form_get(body, "msg", text, 200) && text[0]) {
        uint8_t mac[6];
        char nick[24] = "";
        const char *name = net_mac_for_ip(web_peer_ip(req), mac) ? named_find(mac) : NULL;
        /* a saved device keeps its saved name; others may type a nickname */
        if (!name && form_get(body, "name", nick, sizeof(nick)) && nick[0]) {
            for (char *c = nick; *c; c++) if (*c == ':' || *c < 32) *c = ' ';
            name = nick;
        }
        snprintf(chat[chat_total % CHAT_N], sizeof(chat[0]), "%s: %s", name ? name : "Guest", text);
        chat_total++;
    }
    free(text);
    free(body);
    return httpd_resp_sendstr(req, "OK");
}

/* ---- watch progress, stored as .progress.json on each drive ---- */
static cJSON *progress_load(const char *path, FIL *f)
{
    cJSON *j = NULL;
    if (f_open(f, path, FA_READ) == FR_OK) {
        size_t n = f_size(f);
        char *s = n < 131072 ? heap_caps_calloc(1, n + 1, MALLOC_CAP_SPIRAM) : NULL;
        UINT got = 0;
        if (s && f_read(f, s, n, &got) == FR_OK) j = cJSON_Parse(s);
        free(s);
        f_close(f);
    }
    return j ? j : cJSON_CreateObject();
}

/* GET ?drive=sd  |  POST drive=sd&p=/sd/a.mp4&t=12&w=0
 * The admin's resume points are stored under the plain path. Each guest device keeps its own under
 * "@<mac>@<path>", so two people never overwrite each other's place, and a guest is only ever told
 * about files that are shown to guests. */
static esp_err_t progress_handler(httpd_req_t *req)
{
    char drive[8] = "", vpath[16], path[32], key[PATH_LEN], skey[PATH_LEN + 16], t[12], w[4], who[16] = "@0@";
    char *body = NULL;
    bool admin = auth_ok_q(req);
    uint8_t mac[6];
    if (!admin && net_mac_for_ip(web_peer_ip(req), mac)) {
        snprintf(who, sizeof(who), "@%02x%02x%02x%02x%02x%02x@", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    if (req->method == HTTP_POST) {
        body = read_body(req);
        if (!body) return web_error(req, "400 Bad Request", "Bad request");
        form_get(body, "drive", drive, sizeof(drive));
    } else {
        query_get(req, "drive", drive, sizeof(drive));
    }
    snprintf(vpath, sizeof(vpath), "/%s", strcmp(drive, "usb") == 0 ? "usb" : "sd");
    char root[8];
    FIL *f = fil_alloc();
    if (!f || !storage_resolve(vpath, root, sizeof(root))) {
        free(f);
        free(body);
        return web_error(req, "404 Not Found", "Drive not inserted");
    }
    snprintf(path, sizeof(path), "%c:/.progress.json", root[0]);

    xSemaphoreTake(progress_lock, portMAX_DELAY);
    cJSON *j = progress_load(path, f);
    if (body && form_get(body, "p", key, sizeof(key)) && path_clean(key) &&
        (admin || share_state(key) == SH_SHARED)) {
        snprintf(skey, sizeof(skey), "%s%s", admin ? "" : who, key);
        form_get(body, "t", t, sizeof(t));
        form_get(body, "w", w, sizeof(w));
        cJSON *entry = cJSON_CreateArray();
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(atoi(t)));
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(atoi(w)));
        cJSON_DeleteItemFromObjectCaseSensitive(j, skey);
        cJSON_AddItemToObject(j, skey, entry);
        while (cJSON_GetArraySize(j) > 300) cJSON_DeleteItemFromArray(j, 0);
        char *s = cJSON_PrintUnformatted(j);
        UINT wrote;
        if (s && f_open(f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
            f_write(f, s, strlen(s), &wrote);
            f_close(f);
        }
        cJSON_free(s);
    }
    xSemaphoreGive(progress_lock);
    free(f);
    free(body);

    cJSON *out = cJSON_CreateObject();
    size_t wl = admin ? 0 : strlen(who);
    for (cJSON *it = j->child; it; it = it->next) {
        const char *k = it->string;
        if (!k) continue;
        if (admin) {
            if (k[0] != '/') continue;                         /* skip the guests' entries */
        } else if (strncmp(k, who, wl) != 0 || k[wl] != '/' || share_state(k + wl) != SH_SHARED) {
            continue;
        }
        cJSON_AddItemToObject(out, k + wl, cJSON_Duplicate(it, true));
    }
    cJSON_Delete(j);
    return web_json(req, out);
}

void web_start(void)
{
    clip = heap_caps_calloc(1, 4096, MALLOC_CAP_SPIRAM);
    chat = heap_caps_calloc(CHAT_N, sizeof(*chat), MALLOC_CAP_SPIRAM);
    assert(clip && chat);
    progress_lock = xSemaphoreCreateMutex();
    jobs = xQueueCreate(3, sizeof(job_t));
    for (int i = 0; i < WORKERS; i++) xTaskCreate(worker, "web_worker", 8192, NULL, 5, NULL);

    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 8192;
    c.max_uri_handlers = 32;
    c.max_open_sockets = 13;
    c.lru_purge_enable = true;
    c.send_wait_timeout = 20;
    c.recv_wait_timeout = 20;
    c.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &c));

    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_handler },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status_handler },
        { .uri = "/api/unlock", .method = HTTP_POST, .handler = unlock_handler },
        { .uri = "/api/devices", .method = HTTP_GET, .handler = devices_handler },
        { .uri = "/api/claim", .method = HTTP_POST, .handler = claim_handler },
        { .uri = "/api/clock", .method = HTTP_POST, .handler = clock_handler },
        { .uri = "/api/settings", .method = HTTP_GET, .handler = settings_get },
        { .uri = "/api/admin", .method = HTTP_POST, .handler = admin_handler },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = scan_handler },
        { .uri = "/api/share", .method = HTTP_GET, .handler = share_get },
        { .uri = "/api/share", .method = HTTP_POST, .handler = share_post },
        { .uri = "/api/progress", .method = HTTP_GET, .handler = progress_handler },
        { .uri = "/api/progress", .method = HTTP_POST, .handler = progress_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(server, &uris[i]);
    files_register(server);
    dav_register(server);
    hw_start();                                           /* BOOT button + screen switch (hw.c) */
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, redirect_404);
}
