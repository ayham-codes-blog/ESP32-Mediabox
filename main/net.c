#include "app.h"
#include <arpa/inet.h>
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

#define MAX_APS 64

static esp_netif_t *ap_netif, *sta_netif;
static volatile bool sta_connected, sta_connecting;
static wifi_ap_record_t *aps;
static uint16_t ap_count;
static SemaphoreHandle_t scan_lock;
static TaskHandle_t scan_task_handle;

/* Model hint taken from each browser's User-Agent, keyed by MAC */
static struct { uint8_t mac[6]; char hint[48]; } hints[16];
static int next_hint;

static uint8_t *scan_miss;                      /* scans in a row that did not see aps[i] */
static volatile int sta_reason;                 /* why the last upstream attempt ended */
static int fail_count;
static int64_t next_try_us;
static struct { uint8_t mac[6]; uint16_t aid; } aid_tab[16];   /* hotspot clients: MAC -> association id, for kicking */

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        sta_connected = sta_connecting = false;
        if (e->reason != WIFI_REASON_ASSOC_LEAVE) {     /* our own disconnect is not a failure */
            sta_reason = e->reason;
            fail_count++;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        sta_connected = true;
        sta_connecting = false;
        sta_reason = 0;
        fail_count = 0;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *e = data;   /* a blocked device is thrown out again */
        int slot = -1;
        for (int i = 0; i < 16; i++) {
            if (aid_tab[i].aid && memcmp(aid_tab[i].mac, e->mac, 6) == 0) { slot = i; break; }
            if (!aid_tab[i].aid && slot < 0) slot = i;
        }
        if (slot >= 0) { memcpy(aid_tab[slot].mac, e->mac, 6); aid_tab[slot].aid = e->aid; }
        if (blocked_has(e->mac) && e->aid) esp_wifi_deauth_sta(e->aid);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *e = data;
        for (int i = 0; i < 16; i++) {
            if (aid_tab[i].aid && memcmp(aid_tab[i].mac, e->mac, 6) == 0) aid_tab[i].aid = 0;
        }
    }
}

void net_apply_ap(void)
{
    wifi_config_t w = { 0 };
    wifi_config_t cur = { 0 };
    strlcpy((char *)w.ap.ssid, cfg.ap_ssid, sizeof(w.ap.ssid));
    strlcpy((char *)w.ap.password, cfg.ap_pass, sizeof(w.ap.password));
    w.ap.ssid_len = strlen(cfg.ap_ssid);
    w.ap.channel = cfg.ap_channel;
    /* While joined to a router the hotspot must stay on the router's channel */
    if (sta_connected && esp_wifi_get_config(WIFI_IF_AP, &cur) == ESP_OK) w.ap.channel = cur.ap.channel;
    w.ap.max_connection = 10;
    w.ap.authmode = strlen(cfg.ap_pass) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    w.ap.pmf_cfg.required = false;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_AP, &w));
}

void net_sta_connect(void)
{
    esp_wifi_disconnect();
    sta_connected = sta_connecting = false;
    sta_reason = 0;
    fail_count = 0;
    next_try_us = esp_timer_get_time() + 20LL * 1000000;   /* first automatic retry waits 20 s */
    if (!cfg.sta_ssid[0]) return;
    wifi_config_t w = { 0 };
    memcpy(w.sta.ssid, cfg.sta_ssid, strnlen(cfg.sta_ssid, 32));
    memcpy(w.sta.password, cfg.sta_pass, strnlen(cfg.sta_pass, 64));
    w.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    w.sta.threshold.authmode = cfg.sta_pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    w.sta.pmf_cfg.capable = true;                       /* WPA3 and WPA2/WPA3 routers need this */
    w.sta.pmf_cfg.required = false;
    w.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_wifi_set_config(WIFI_IF_STA, &w);
    sta_connecting = esp_wifi_connect() == ESP_OK;
}

static void reason_text(int r, char *out, size_t n)
{
    switch (r) {
    case 0:   snprintf(out, n, "Not connected yet."); break;
    case 201: snprintf(out, n, "Network not found. Check the name, and that it is a 2.4 GHz network in range."); break;
    case 202: case 203: case 204: case 205: case 14: case 15:
              snprintf(out, n, "Wrong password, or the router refused the connection."); break;
    case 200: snprintf(out, n, "Signal lost."); break;
    default:  snprintf(out, n, "Disconnected (code %d).", r); break;
    }
}

void net_sta_status(cJSON *root)
{
    const char *state = !cfg.sta_ssid[0] ? "off" : sta_connected ? "connected" : sta_connecting ? "connecting" : "failed";
    char why[96] = "";
    wifi_ap_record_t ap;
    uint8_t primary = 0;
    wifi_second_chan_t second;
    if (strcmp(state, "failed") == 0) reason_text(sta_reason, why, sizeof(why));
    cJSON_AddStringToObject(root, "staState", state);
    cJSON_AddStringToObject(root, "staWhy", why);
    if (sta_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(root, "staRssi", ap.rssi);
        cJSON_AddNumberToObject(root, "staChannel", ap.primary);
    }
    if (esp_wifi_get_channel(&primary, &second) == ESP_OK) cJSON_AddNumberToObject(root, "apChannel", primary);
}

void net_kick(const uint8_t *mac)
{
    for (int i = 0; i < 16; i++) {                      /* never call deauth with aid 0: that kicks everyone */
        if (aid_tab[i].aid && memcmp(aid_tab[i].mac, mac, 6) == 0) esp_wifi_deauth_sta(aid_tab[i].aid);
    }
}

bool net_mac_online(const uint8_t *mac)
{
    wifi_sta_list_t stas;
    if (esp_wifi_ap_get_sta_list(&stas) != ESP_OK) return false;
    for (int i = 0; i < stas.num; i++) {
        if (memcmp(stas.sta[i].mac, mac, 6) == 0) return true;
    }
    return false;
}

bool net_apply_channel(int channel)
{
    if (channel < 1 || channel > 13 || sta_connected) return false;
    cfg.ap_channel = channel;
    config_save();
    net_apply_ap();
    return true;
}

bool net_sta_ip(char *out, size_t len)
{
    esp_netif_ip_info_t ip;
    if (!sta_connected || esp_netif_get_ip_info(sta_netif, &ip) != ESP_OK) return false;
    snprintf(out, len, IPSTR, IP2STR(&ip.ip));
    return true;
}

/* ---- scanning ---- */
void net_scan_request(void)
{
    xTaskNotifyGive(scan_task_handle);
}

static void scan_task(void *arg)
{
    wifi_ap_record_t *tmp = heap_caps_malloc(MAX_APS * sizeof(*tmp), MALLOC_CAP_SPIRAM);
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        wifi_scan_config_t sc = { .show_hidden = true };
        sc.scan_time.active.max = 120;
        if (!tmp || sta_connecting || esp_wifi_scan_start(&sc, true) != ESP_OK) continue;
        uint16_t n = MAX_APS;
        if (esp_wifi_scan_get_ap_records(&n, tmp) != ESP_OK) continue;
        /* Merge into the list: a network one scan misses stays for 3 scans, so rows and pins do not flicker */
        xSemaphoreTake(scan_lock, portMAX_DELAY);
        for (int i = 0; i < ap_count; i++) scan_miss[i]++;
        for (int j = 0; j < n; j++) {
            int k = 0;
            while (k < ap_count && memcmp(aps[k].bssid, tmp[j].bssid, 6) != 0) k++;
            if (k == ap_count) {
                if (ap_count >= MAX_APS) continue;
                ap_count++;
            }
            aps[k] = tmp[j];
            scan_miss[k] = 0;
        }
        int w = 0;
        for (int i = 0; i < ap_count; i++) {
            if (scan_miss[i] >= 3) continue;
            if (w != i) { aps[w] = aps[i]; scan_miss[w] = scan_miss[i]; }
            w++;
        }
        ap_count = w;
        xSemaphoreGive(scan_lock);
    }
}

static const char *auth_name(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN: return "Open";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    default: return "Enterprise/Other";
    }
}

cJSON *net_scan_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(root, "aps");
    int per_channel[14] = { 0 };

    xSemaphoreTake(scan_lock, portMAX_DELAY);
    for (int i = 0; i < ap_count; i++) {
        if (aps[i].primary <= 13) per_channel[aps[i].primary]++;
    }
    for (int i = 0; i < ap_count; i++) {
        const wifi_ap_record_t *a = &aps[i];
        char mac[18];
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 a->bssid[0], a->bssid[1], a->bssid[2], a->bssid[3], a->bssid[4], a->bssid[5]);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", (const char *)a->ssid);
        cJSON_AddStringToObject(o, "bssid", mac);
        cJSON_AddNumberToObject(o, "ch", a->primary);
        cJSON_AddNumberToObject(o, "rssi", a->rssi);
        cJSON_AddStringToObject(o, "sec", auth_name(a->authmode));
        cJSON_AddNumberToObject(o, "co", a->primary <= 13 ? per_channel[a->primary] - 1 : 0);
        cJSON_AddNumberToObject(o, "miss", scan_miss[i]);
        cJSON_AddItemToArray(list, o);
    }
    /* Score the non-overlapping channels: nearer and stronger networks cost more */
    int best = 1, best_score = 0x7FFFFFFF;
    for (int c = 1; c <= 11; c += 5) {
        int score = 0;
        for (int i = 0; i < ap_count; i++) {
            int d = abs((int)aps[i].primary - c);
            int strength = aps[i].rssi + 100;
            if (d < 5 && strength > 0) score += (5 - d) * strength;
        }
        if (score < best_score) { best = c; best_score = score; }
    }
    xSemaphoreGive(scan_lock);

    cJSON *ch = cJSON_AddArrayToObject(root, "channels");
    for (int c = 1; c <= 13; c++) cJSON_AddItemToArray(ch, cJSON_CreateNumber(per_channel[c]));
    cJSON_AddNumberToObject(root, "best", best);
    cJSON_AddBoolToObject(root, "staConnected", sta_connected);
    return root;
}

/* ---- connected devices ---- */
static int client_list(esp_netif_pair_mac_ip_t *pairs, wifi_sta_list_t *stas)
{
    if (esp_wifi_ap_get_sta_list(stas) != ESP_OK) return 0;
    for (int i = 0; i < stas->num; i++) {
        memset(&pairs[i], 0, sizeof(pairs[i]));
        memcpy(pairs[i].mac, stas->sta[i].mac, 6);
    }
    if (stas->num) esp_netif_dhcps_get_clients_by_mac(ap_netif, stas->num, pairs);
    return stas->num;
}

bool net_mac_for_ip(uint32_t ip, uint8_t *mac)
{
    wifi_sta_list_t stas;
    esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM];
    int n = client_list(pairs, &stas);
    for (int i = 0; i < n; i++) {
        if (ip && pairs[i].ip.addr == ip) { memcpy(mac, pairs[i].mac, 6); return true; }
    }
    return false;
}

void net_note_client(uint32_t ip, const char *ua)
{
    uint8_t mac[6];
    if (!net_mac_for_ip(ip, mac)) return;
    int slot = -1;
    for (int i = 0; i < 16; i++) {
        if (memcmp(hints[i].mac, mac, 6) == 0) slot = i;
    }
    if (slot < 0) slot = next_hint++ % 16;
    memcpy(hints[slot].mac, mac, 6);
    /* Keep the part inside the first brackets, e.g. "Linux; Android 5.1.1; SM-G360H" */
    const char *a = strchr(ua, '(');
    a = a ? a + 1 : ua;
    int len = strcspn(a, ")");
    snprintf(hints[slot].hint, sizeof(hints[slot].hint), "%.*s", len, a);
}

void net_counts(int *clients, int *unknown)
{
    wifi_sta_list_t stas;
    *clients = *unknown = 0;
    if (esp_wifi_ap_get_sta_list(&stas) != ESP_OK) return;
    *clients = stas.num;
    for (int i = 0; i < stas.num; i++) {
        if (!named_find(stas.sta[i].mac)) (*unknown)++;
    }
}

static void add_mac(cJSON *o, const uint8_t *m)
{
    char s[18];
    snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    cJSON_AddStringToObject(o, "mac", s);
}

cJSON *net_devices_json(uint32_t viewer_ip)
{
    wifi_sta_list_t stas;
    esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM];
    int n = client_list(pairs, &stas);

    cJSON *root = cJSON_CreateObject();
    cJSON *live = cJSON_AddArrayToObject(root, "live");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&pairs[i].ip));
        add_mac(o, pairs[i].mac);
        cJSON_AddStringToObject(o, "ip", ip);
        cJSON_AddNumberToObject(o, "rssi", stas.sta[i].rssi);
        const char *name = named_find(pairs[i].mac);
        cJSON_AddStringToObject(o, "name", name ? name : "");
        const char *hint = "";
        for (int h = 0; h < 16; h++) {
            if (memcmp(hints[h].mac, pairs[i].mac, 6) == 0) hint = hints[h].hint;
        }
        cJSON_AddStringToObject(o, "hint", hint);
        cJSON_AddBoolToObject(o, "me", pairs[i].ip.addr == viewer_ip);
        cJSON_AddItemToArray(live, o);
    }
    cJSON *saved = cJSON_AddArrayToObject(root, "saved");
    for (int i = 0; i < named_count; i++) {
        cJSON *o = cJSON_CreateObject();
        bool online = false;
        for (int k = 0; k < n; k++) {
            if (memcmp(pairs[k].mac, named[i].mac, 6) == 0) online = true;
        }
        add_mac(o, named[i].mac);
        cJSON_AddStringToObject(o, "name", named[i].name);
        cJSON_AddBoolToObject(o, "online", online);
        cJSON_AddItemToArray(saved, o);
    }
    cJSON *blk = cJSON_AddArrayToObject(root, "blocked");
    for (int i = 0; i < blocked_count; i++) {
        cJSON *o = cJSON_CreateObject();
        add_mac(o, blocked[i].mac);
        cJSON_AddStringToObject(o, "label", blocked[i].label);
        cJSON_AddItemToArray(blk, o);
    }
    return root;
}

/* ---- captive portal DNS: every name resolves to the hotspot address ---- */
static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53),
                             .sin_addr.s_addr = inet_addr(AP_IP) };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        ESP_LOGE("dns", "cannot start");
        vTaskDelete(NULL);
    }
    uint8_t buf[512];
    while (1) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &flen);
        if (n < 17 || (buf[2] & 0x80)) continue;
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        p += 5;                                   /* zero byte, type, class */
        if (p > n) continue;
        bool is_a = buf[p - 4] == 0 && buf[p - 3] == 1;
        buf[2] = 0x81; buf[3] = 0x80;
        buf[4] = 0; buf[5] = 1;                   /* one question */
        buf[6] = 0; buf[7] = is_a ? 1 : 0;        /* answers */
        memset(buf + 8, 0, 4);
        if (is_a) {
            const uint8_t ans[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1 };
            memcpy(buf + p, ans, sizeof(ans));
            p += sizeof(ans);
        }
        sendto(s, buf, p, 0, (struct sockaddr *)&from, flen);
    }
}

/* Retry the upstream router with a growing pause: every try scans all channels and briefly
 * interrupts the hotspot, so people on the hotspot are not disturbed more than needed. */
static void reconnect_tick(void *arg)
{
    if (!cfg.sta_ssid[0] || sta_connected || sta_connecting) return;
    int64_t now = esp_timer_get_time();
    if (now < next_try_us) return;
    int clients, unknown, wait = 20 << (fail_count > 4 ? 4 : fail_count);
    net_counts(&clients, &unknown);
    if (clients > 0 && wait < 120) wait = 120;
    next_try_us = now + (int64_t)wait * 1000000;
    sta_connecting = esp_wifi_connect() == ESP_OK;
}

void net_init(void)
{
    aps = heap_caps_calloc(MAX_APS, sizeof(*aps), MALLOC_CAP_SPIRAM);
    scan_miss = heap_caps_calloc(MAX_APS, 1, MALLOC_CAP_SPIRAM);
    assert(aps && scan_miss);
    scan_lock = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ap_netif = esp_netif_create_default_wifi_ap();
    sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta_netif, "mediabox");

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;                          /* leave shared NVS alone */
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    net_apply_ap();

    /* Tell clients to use this board for DNS so the captive portal pops up */
    esp_netif_dns_info_t dns = { 0 };
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = inet_addr(AP_IP);
    uint8_t offer = 2;                            /* OFFER_DNS */
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    esp_netif_dhcps_start(ap_netif);

    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);                /* best streaming throughput */
    /* Lower peak radio current (about 11 dBm): the display no longer browns out when a phone joins.
     * Units are 0.25 dBm; raise toward 78 (19.5 dBm) if the range is too short. */
    esp_wifi_set_max_tx_power(44);

    xTaskCreate(scan_task, "scan", 4096, NULL, 3, &scan_task_handle);
    xTaskCreate(dns_task, "dns", 3072, NULL, 3, NULL);
    net_sta_connect();

    const esp_timer_create_args_t t = { .callback = reconnect_tick, .name = "sta" };
    esp_timer_handle_t timer;
    ESP_ERROR_CHECK(esp_timer_create(&t, &timer));
    esp_timer_start_periodic(timer, 5LL * 1000000);
}
