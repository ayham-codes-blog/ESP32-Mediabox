/* Keeps the last 8 KB of log output in RAM and serves it at /log?pin=<admin PIN>,
 * so the board can be debugged over Wi-Fi when USB serial is not available. */
#include "app.h"
#include <stdarg.h>
#include "esp_system.h"

#define LOG_SZ 8192

static char ring[LOG_SZ];
static size_t head;
static bool wrapped;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t prev;

static int log_vprintf(const char *fmt, va_list ap)
{
    char line[200];
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(line, sizeof(line), fmt, cp);
    va_end(cp);
    if (n > 0) {
        if (n >= (int)sizeof(line)) n = sizeof(line) - 1;
        portENTER_CRITICAL(&mux);
        for (int i = 0; i < n; i++) {
            ring[head] = line[i];
            head = (head + 1) % LOG_SZ;
            if (head == 0) wrapped = true;
        }
        portEXIT_CRITICAL(&mux);
    }
    return prev ? prev(fmt, ap) : vprintf(fmt, ap);
}

void log_start(void)
{
    prev = esp_log_set_vprintf(log_vprintf);
}

static esp_err_t log_handler(httpd_req_t *req)
{
    char pin[16] = "";
    if (!auth_ok_q(req)) {
        if (!query_get(req, "pin", pin, sizeof(pin)) || !auth_unlock(pin)) {
            return web_error(req, "403 Forbidden", "Use /log?pin=<admin PIN>");
        }
    }
    char *copy = heap_caps_malloc(LOG_SZ + 1, MALLOC_CAP_SPIRAM);
    if (!copy) return web_error(req, "500 Internal Server Error", "No memory");
    size_t n = 0;
    portENTER_CRITICAL(&mux);
    if (wrapped) {
        for (size_t i = 0; i < LOG_SZ; i++) copy[n++] = ring[(head + i) % LOG_SZ];
    } else {
        for (size_t i = 0; i < head; i++) copy[n++] = ring[i];
    }
    portEXIT_CRITICAL(&mux);

    size_t m = 0;                                     /* drop colour codes like ESC[0;32m */
    for (size_t i = 0; i < n; i++) {
        if (copy[i] == 0x1b) {
            while (i < n && copy[i] != 'm') i++;
            continue;
        }
        copy[m++] = copy[i];
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, copy, m);
    free(copy);
    return r;
}

void log_register(httpd_handle_t server)
{
    const httpd_uri_t u = { .uri = "/log", .method = HTTP_GET, .handler = log_handler };
    httpd_register_uri_handler(server, &u);
}
