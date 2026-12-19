#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "ff.h"

#define PATH_LEN   512
#define MAX_NAMED  20
#define MAX_BLOCKED 20
#define AP_IP      "192.168.4.1"

/* ---- settings (config.c) ---- */
typedef struct {
    uint32_t version;
    char ap_ssid[33], ap_pass[65];
    uint8_t ap_channel;
    char sta_ssid[33], sta_pass[65];
    char pin[13];
    char r_ip[40], r_user[33], r_pass[65];
    char r_login_path[96], r_login_body[160];
    char r_reboot_path[96], r_reboot_body[160];
    char r_wifi_path[96], r_wifi_body[160];
    /* added in version 2: new fields always go at the END so older saves still load */
    uint8_t guest_upload;      /* 1 = guests may add new files to folders shown to them */
    uint8_t display_on;        /* screen backlight, remembered across restarts */
    uint8_t spare[2];
} settings_t;

typedef struct { uint8_t mac[6]; char name[32]; } named_t;
typedef struct { uint8_t mac[6]; char label[24]; } blocked_t;

extern settings_t cfg;
extern named_t named[MAX_NAMED];
extern int named_count;
extern blocked_t blocked[MAX_BLOCKED];
extern int blocked_count;
extern bool nvs_ok;

void config_init(void);
void config_save(void);
void named_save(void);
void blocked_save(void);
bool blocked_has(const uint8_t *mac);
const char *named_find(const uint8_t *mac);
const char *auth_unlock(const char *pin);     /* token, or NULL */
bool auth_ok(httpd_req_t *req);
bool auth_ok_q(httpd_req_t *req);             /* like auth_ok, but also accepts ?t=<token> (media tags cannot send headers) */
bool boot_menu_select(void);

/* ---- storage (storage.c) ---- */
typedef struct { bool mounted; uint8_t pdrv; uint64_t total, free; } volume_t;
extern volume_t vol_usb, vol_sd;
void storage_init(void);
void storage_refresh(void);
bool storage_resolve(const char *vpath, char *out, size_t len);   /* "/sd/a" -> "0:/a" */

/* ---- guest access control (files.c) ----
 * Admin sees everything. A guest sees only what the admin has shown (a folder shows everything in it
 * unless a deeper rule hides it). Guests can read, play and download, never change or delete. */
typedef enum { SH_HIDDEN = 0, SH_PASS = 1, SH_SHARED = 2 } share_t;   /* PASS = hidden, but something inside is shown */
bool path_clean(char *vpath);                  /* normalise "/sd/a//b/" in place; false if unsafe ("..", odd characters) */
share_t share_state(const char *vpath);        /* what a guest gets for this path */
bool share_set(const char *vpath, bool visible);
void share_forget(const char *vpath);          /* after delete */
void share_moved(const char *from, const char *to);   /* after rename */

/* ---- log (log.c): last 8 KB of log output, read at http://192.168.4.1/log?pin=YOURPIN ---- */
void log_start(void);
void log_register(httpd_handle_t server);

/* ---- hardware extras (hw.c) ---- */
void hw_start(void);                           /* BOOT button: tap = screen on/off, hold = Boot Menu */
void display_set(bool on);                     /* remembered across restarts */
bool display_get(void);

/* ---- network (net.c) ---- */
void net_init(void);
void net_scan_request(void);
cJSON *net_scan_json(void);
cJSON *net_devices_json(uint32_t viewer_ip);
void net_note_client(uint32_t ip, const char *user_agent);
bool net_mac_for_ip(uint32_t ip, uint8_t *mac);
void net_counts(int *clients, int *unknown);
bool net_sta_ip(char *out, size_t len);
void net_sta_connect(void);
bool net_apply_channel(int channel);
void net_apply_ap(void);
void net_sta_status(cJSON *root);                          /* staState, staWhy, staRssi, staChannel, apChannel */
void net_kick(const uint8_t *mac);                         /* disconnect one hotspot client */
bool net_mac_online(const uint8_t *mac);

/* ---- web (web.c, files.c, dav.c, router.c, tft.c) ---- */
typedef esp_err_t (*job_fn)(httpd_req_t *req);
void web_start(void);
esp_err_t run_async(httpd_req_t *req, job_fn fn);
uint32_t web_peer_ip(httpd_req_t *req);
esp_err_t web_json(httpd_req_t *req, cJSON *root);          /* frees root */
esp_err_t web_error(httpd_req_t *req, const char *status, const char *msg);
void url_decode(char *s, bool plus_is_space);
void url_encode(const char *in, char *out, size_t len);
bool query_get(httpd_req_t *req, const char *key, char *out, size_t len);
bool form_get(const char *body, const char *key, char *out, size_t len);
void files_register(httpd_handle_t server);
esp_err_t files_send(httpd_req_t *req, const char *vpath, bool download);
esp_err_t files_receive(httpd_req_t *req, const char *vpath);
FIL *fil_alloc(void);
void dav_register(httpd_handle_t server);
int router_action(bool wifi_toggle);                         /* HTTP status, or -1 */
void tft_start(void);
void tft_power(bool on);                                     /* screen backlight on/off (tft.c) */
void pad_start(void);                                        /* PS1 pad: Select+Start+L1+R1 = Boot Menu */
