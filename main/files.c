#include "app.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

#define CHUNK (16 * 1024)

FIL *fil_alloc(void)
{
    return heap_caps_calloc(1, sizeof(FIL), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* Internal DMA memory reads far faster from SD than PSRAM does */
static char *io_buffer(void)
{
    char *b = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    return b ? b : heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
}

static const char *mime_of(const char *path)
{
    static const char *const types[][2] = {
        { "mp4", "video/mp4" }, { "m4v", "video/mp4" }, { "webm", "video/webm" },
        { "mkv", "video/x-matroska" }, { "avi", "video/x-msvideo" }, { "mp3", "audio/mpeg" },
        { "m4a", "audio/mp4" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
        { "png", "image/png" }, { "gif", "image/gif" }, { "pdf", "application/pdf" },
        { "txt", "text/plain; charset=utf-8" }, { "srt", "text/plain; charset=utf-8" },
        { "epub", "application/epub+zip" },
    };
    const char *dot = strrchr(path, '.');
    if (dot) {
        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
            if (strcasecmp(dot + 1, types[i][0]) == 0) return types[i][1];
        }
    }
    /* HTML and unknown types are downloaded, never run as a page */
    return "application/octet-stream";
}

static esp_err_t send_all(httpd_req_t *req, const char *p, size_t n)
{
    while (n) {
        int sent = httpd_send(req, p, n);
        if (sent <= 0) return ESP_FAIL;
        p += sent;
        n -= sent;
    }
    return ESP_OK;
}

esp_err_t files_send(httpd_req_t *req, const char *vpath, bool download)
{
    char fpath[PATH_LEN];
    FIL *f = fil_alloc();
    if (!f) return web_error(req, "503 Service Unavailable", "Out of memory");
    if (!storage_resolve(vpath, fpath, sizeof(fpath)) || f_open(f, fpath, FA_READ) != FR_OK) {
        free(f);
        return web_error(req, "404 Not Found", "File not found");
    }

    uint64_t size = f_size(f), start = 0, end = size ? size - 1 : 0;
    bool partial = false;
    char range[64];
    if (httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK &&
        strncmp(range, "bytes=", 6) == 0) {
        char *p = range + 6, *rest;
        if (*p == '-') {                                  /* last N bytes */
            uint64_t n = strtoull(p + 1, NULL, 10);
            start = n < size ? size - n : 0;
        } else {
            start = strtoull(p, &rest, 10);
            if (*rest == '-' && rest[1]) end = strtoull(rest + 1, NULL, 10);
        }
        if (size && end >= size) end = size - 1;
        partial = true;
        if (start >= size || start > end) {
            f_close(f);
            free(f);
            return web_error(req, "416 Range Not Satisfiable", "Bad range");
        }
    }
    uint64_t left = size ? end - start + 1 : 0;

    char hdr[384];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\nAccept-Ranges: bytes\r\n%s",
                     partial ? "206 Partial Content" : "200 OK", mime_of(fpath), (unsigned long long)left,
                     download ? "Content-Disposition: attachment\r\n" : "");
    if (partial) {
        n += snprintf(hdr + n, sizeof(hdr) - n, "Content-Range: bytes %llu-%llu/%llu\r\n",
                      (unsigned long long)start, (unsigned long long)end, (unsigned long long)size);
    }
    n += snprintf(hdr + n, sizeof(hdr) - n, "\r\n");

    int fd = httpd_req_to_sockfd(req), one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    esp_err_t res = send_all(req, hdr, n);
    char *buf = NULL;
    if (res == ESP_OK && req->method != HTTP_HEAD && left) {
        buf = io_buffer();
        if (!buf || f_lseek(f, start) != FR_OK) res = ESP_FAIL;
        while (res == ESP_OK && left) {
            UINT got = 0;
            UINT want = left < CHUNK ? (UINT)left : CHUNK;
            if (f_read(f, buf, want, &got) != FR_OK || got == 0) { res = ESP_FAIL; break; }
            res = send_all(req, buf, got);
            left -= got;
            httpd_sess_update_lru_counter(req->handle, fd);
        }
    }
    free(buf);
    f_close(f);
    free(f);
    return res;
}

/* Streams the request body into a temporary file, then renames it into place */
esp_err_t files_receive(httpd_req_t *req, const char *vpath)
{
    char fpath[PATH_LEN], tmp[PATH_LEN + 8];
    if (!storage_resolve(vpath, fpath, sizeof(fpath)) || strlen(fpath) < 4) {
        web_error(req, "400 Bad Request", "Bad path");
        return ESP_FAIL;
    }
    snprintf(tmp, sizeof(tmp), "%s.part", fpath);
    FIL *f = fil_alloc();
    char *buf = io_buffer();
    if (!f || !buf || f_open(f, tmp, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) {
        free(f);
        free(buf);
        web_error(req, "500 Internal Server Error", "Cannot create file");
        return ESP_FAIL;
    }
    size_t left = req->content_len;
    bool ok = true;
    int timeouts = 0;
    while (ok && left) {
        int got = httpd_req_recv(req, buf, left < CHUNK ? left : CHUNK);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
        if (got <= 0) { ok = false; break; }
        timeouts = 0;
        UINT wrote = 0;
        ok = f_write(f, buf, got, &wrote) == FR_OK && wrote == (UINT)got;
        left -= got;
        httpd_sess_update_lru_counter(req->handle, httpd_req_to_sockfd(req));
    }
    ok = (f_close(f) == FR_OK) && ok;
    free(f);
    free(buf);
    if (ok) {
        f_unlink(fpath);
        ok = f_rename(tmp, fpath) == FR_OK;
    }
    storage_refresh();
    if (!ok) {
        f_unlink(tmp);
        web_error(req, "500 Internal Server Error", "Upload failed (disk full?)");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

/* ---- /f/<usb|sd>/path : stream or download ---- */
static esp_err_t file_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    strlcpy(vpath, req->uri + 2, sizeof(vpath));        /* skip "/f" */
    char *q = strchr(vpath, '?');
    if (q) *q = 0;
    url_decode(vpath, false);
    return files_send(req, vpath, strstr(req->uri, "?dl=1") != NULL);
}

static esp_err_t file_handler(httpd_req_t *req) { return run_async(req, file_job); }

static esp_err_t list_handler(httpd_req_t *req)
{
    char vpath[PATH_LEN], fpath[PATH_LEN];
    if (!query_get(req, "p", vpath, sizeof(vpath)) || !storage_resolve(vpath, fpath, sizeof(fpath))) {
        return web_error(req, "404 Not Found", "Drive not inserted");
    }
    FF_DIR *dir = calloc(1, sizeof(FF_DIR));
    FILINFO *fi = calloc(1, sizeof(FILINFO));
    if (!dir || !fi || f_opendir(dir, fpath) != FR_OK) {
        free(dir);
        free(fi);
        return web_error(req, "404 Not Found", "Folder not found");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(root, "items");
    int count = 0;
    while (count < 1000 && f_readdir(dir, fi) == FR_OK && fi->fname[0]) {
        if (fi->fattrib & (AM_HID | AM_SYS)) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "n", fi->fname);
        cJSON_AddBoolToObject(o, "d", (fi->fattrib & AM_DIR) != 0);
        cJSON_AddNumberToObject(o, "s", (double)fi->fsize);
        cJSON_AddItemToArray(items, o);
        count++;
    }
    f_closedir(dir);
    free(dir);
    free(fi);
    return web_json(req, root);
}

static esp_err_t upload_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    if (!query_get(req, "p", vpath, sizeof(vpath))) return ESP_FAIL;
    return files_receive(req, vpath);
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    if (!auth_ok(req)) {
        web_error(req, "401 Unauthorized", "Unlock with the Admin PIN");
        return ESP_FAIL;                                  /* drop the unread body */
    }
    return run_async(req, upload_job);
}

/* POST /api/fileop?op=mkdir|delete|rename&p=...&to=... */
static esp_err_t fileop_handler(httpd_req_t *req)
{
    if (!auth_ok(req)) return web_error(req, "401 Unauthorized", "Unlock with the Admin PIN");
    char op[12], vpath[PATH_LEN], to[PATH_LEN], a[PATH_LEN], b[PATH_LEN];
    if (!query_get(req, "op", op, sizeof(op)) || !query_get(req, "p", vpath, sizeof(vpath)) ||
        !storage_resolve(vpath, a, sizeof(a)) || strlen(a) < 4) {
        return web_error(req, "400 Bad Request", "Bad request");
    }
    FRESULT r = FR_INVALID_PARAMETER;
    if (strcmp(op, "mkdir") == 0) {
        r = f_mkdir(a);
    } else if (strcmp(op, "delete") == 0) {
        r = f_unlink(a);
    } else if (strcmp(op, "rename") == 0 && query_get(req, "to", to, sizeof(to)) &&
               storage_resolve(to, b, sizeof(b)) && a[0] == b[0]) {
        r = f_rename(a, b);
    }
    storage_refresh();
    if (r != FR_OK) return web_error(req, "409 Conflict", "Failed (folder not empty, or name in use?)");
    return httpd_resp_sendstr(req, "OK");
}

void files_register(httpd_handle_t server)
{
    const httpd_uri_t uris[] = {
        { .uri = "/f/*", .method = HTTP_GET, .handler = file_handler },
        { .uri = "/f/*", .method = HTTP_HEAD, .handler = file_handler },
        { .uri = "/api/list", .method = HTTP_GET, .handler = list_handler },
        { .uri = "/api/upload", .method = HTTP_POST, .handler = upload_handler },
        { .uri = "/api/fileop", .method = HTTP_POST, .handler = fileop_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(server, &uris[i]);
}
