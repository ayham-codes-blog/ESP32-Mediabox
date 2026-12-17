/* Software router control. Paths and bodies differ per router, so they are settings. */
#include "app.h"
#include "esp_http_client.h"

static char cookie[256];

static esp_err_t on_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_HEADER && strcasecmp(e->header_key, "Set-Cookie") == 0) {
        size_t used = strlen(cookie);
        int n = strcspn(e->header_value, ";");
        snprintf(cookie + used, sizeof(cookie) - used, "%s%.*s", used ? "; " : "", n, e->header_value);
    }
    return ESP_OK;
}

/* Replaces {user} and {pass} with the URL-encoded credentials */
static void fill(const char *tpl, char *out, size_t len)
{
    char user[100], pass[200];
    url_encode(cfg.r_user, user, sizeof(user));
    url_encode(cfg.r_pass, pass, sizeof(pass));
    size_t o = 0;
    while (*tpl && o + 1 < len) {
        const char *sub = NULL;
        if (strncmp(tpl, "{user}", 6) == 0) sub = user;
        else if (strncmp(tpl, "{pass}", 6) == 0) sub = pass;
        if (sub) {
            o += strlcpy(out + o, sub, len - o);
            if (o >= len) o = len - 1;
            tpl += 6;
        } else {
            out[o++] = *tpl++;
        }
    }
    out[o] = 0;
}

static int request(const char *path, const char *body_tpl)
{
    char url[160], body[512];
    snprintf(url, sizeof(url), "http://%s%s%s", cfg.r_ip, path[0] == '/' ? "" : "/", path);
    fill(body_tpl, body, sizeof(body));
    esp_http_client_config_t c = {
        .url = url, .event_handler = on_event, .timeout_ms = 8000,
        .username = cfg.r_user, .password = cfg.r_pass,
        .auth_type = cfg.r_user[0] ? HTTP_AUTH_TYPE_BASIC : HTTP_AUTH_TYPE_NONE,
        .method = body[0] ? HTTP_METHOD_POST : HTTP_METHOD_GET,
    };
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) return -1;
    if (cookie[0]) esp_http_client_set_header(h, "Cookie", cookie);
    if (body[0]) {
        esp_http_client_set_header(h, "Content-Type", "application/x-www-form-urlencoded");
        esp_http_client_set_post_field(h, body, strlen(body));
    }
    int code = esp_http_client_perform(h) == ESP_OK ? esp_http_client_get_status_code(h) : -1;
    esp_http_client_cleanup(h);
    return code;
}

int router_action(bool wifi_toggle)
{
    const char *path = wifi_toggle ? cfg.r_wifi_path : cfg.r_reboot_path;
    const char *body = wifi_toggle ? cfg.r_wifi_body : cfg.r_reboot_body;
    char ip[16];
    if (!path[0] || !net_sta_ip(ip, sizeof(ip))) return -1;
    cookie[0] = 0;
    if (cfg.r_login_path[0] && request(cfg.r_login_path, cfg.r_login_body) < 0) return -1;
    return request(path, body);
}
