#include "app.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include <time.h>

#define CHUNK (16 * 1024)
#define MAX_RULES 300                          /* show/hide rules per drive */
#define GUEST_RESERVE (32ULL * 1024 * 1024)    /* guests can never fill the last 32 MB of a drive */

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
        { "mkv", "video/x-matroska" }, { "avi", "video/x-msvideo" }, { "mov", "video/quicktime" },
        { "ts", "video/mp2t" }, { "3gp", "video/3gpp" },
        { "mp3", "audio/mpeg" }, { "m4a", "audio/mp4" }, { "aac", "audio/aac" },
        { "flac", "audio/flac" }, { "wav", "audio/wav" }, { "ogg", "audio/ogg" }, { "opus", "audio/ogg" },
        { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "png", "image/png" },
        { "gif", "image/gif" }, { "webp", "image/webp" }, { "pdf", "application/pdf" },
        { "txt", "text/plain; charset=utf-8" }, { "srt", "text/plain; charset=utf-8" },
        { "vtt", "text/vtt; charset=utf-8" }, { "epub", "application/epub+zip" },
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

/* =====================================================================================
 *  Guest access control
 *
 *  Rules are lines "+/sd/Movies" (show) and "-/sd/Movies/private" (hide). The longest rule that
 *  covers a path wins, so "show Movies, hide Movies/private" works. With no rule, nothing is shown.
 *  They are kept in a hidden file ".mbshare" on each drive, so a card keeps its own settings.
 *  Fail-closed: anything that does not match a rule exactly stays hidden from guests.
 * ===================================================================================== */
typedef struct { char *path; bool show; } rule_t;
static struct { rule_t r[MAX_RULES]; int n; bool loaded; } rules[2];      /* 0 = usb, 1 = sd */
static SemaphoreHandle_t rules_lock;

/* Normalises in place. Rejects "." and ".." parts, odd characters, and names FAT would silently alter. */
bool path_clean(char *p)
{
    char *r = p, *w = p;
    if (*r != '/') return false;
    while (*r) {
        while (*r == '/') r++;
        if (!*r) break;
        char *seg = r;
        while (*r && *r != '/') {
            unsigned char c = (unsigned char)*r;
            if (c < 32 || strchr("\\:*?\"<>|", c)) return false;
            r++;
        }
        size_t n = (size_t)(r - seg);
        if (n == 1 && seg[0] == '.') return false;
        if (n == 2 && seg[0] == '.' && seg[1] == '.') return false;
        if (seg[n - 1] == '.' || seg[n - 1] == ' ') return false;
        *w++ = '/';
        memmove(w, seg, n);
        w += n;
    }
    *w = 0;
    return w != p;
}

static int drive_of(const char *p)
{
    if (strncasecmp(p, "/usb", 4) == 0 && (p[4] == 0 || p[4] == '/')) return 0;
    if (strncasecmp(p, "/sd", 3) == 0 && (p[3] == 0 || p[3] == '/')) return 1;
    return -1;
}

static bool is_under(const char *p, const char *anc)       /* p is anc, or lives inside it */
{
    size_t n = strlen(anc);
    return strncasecmp(p, anc, n) == 0 && (p[n] == 0 || p[n] == '/');
}

static bool dotted(const char *p)                           /* any part starting with "." is private */
{
    for (; *p; p++) {
        if (*p == '/' && p[1] == '.') return true;
    }
    return false;
}

static void rules_clear(int d)
{
    for (int i = 0; i < rules[d].n; i++) free(rules[d].r[i].path);
    rules[d].n = 0;
}

static bool rule_add(int d, const char *path, bool show)
{
    if (rules[d].n >= MAX_RULES) return false;
    char *s = strdup(path);
    if (!s) return false;
    rules[d].r[rules[d].n].path = s;
    rules[d].r[rules[d].n].show = show;
    rules[d].n++;
    return true;
}

static void rule_del(int d, int i)
{
    free(rules[d].r[i].path);
    memmove(&rules[d].r[i], &rules[d].r[i + 1], (rules[d].n - i - 1) * sizeof(rule_t));
    rules[d].n--;
}

static bool rules_file(int d, char *out, size_t len)
{
    char root[8];
    if (!storage_resolve(d ? "/sd" : "/usb", root, sizeof(root))) return false;
    snprintf(out, len, "%c:/.mbshare", root[0]);
    return true;
}

static void rules_load(int d)
{
    char path[24];
    rules_clear(d);
    rules[d].loaded = true;
    if (!rules_file(d, path, sizeof(path))) return;
    FIL *f = fil_alloc();
    if (!f) { rules[d].loaded = false; return; }
    if (f_open(f, path, FA_READ) == FR_OK) {
        size_t n = f_size(f);
        char *s = (n && n < 65536) ? calloc(1, n + 1) : NULL;
        UINT got = 0;
        if (s && f_read(f, s, n, &got) == FR_OK) {
            char *save = NULL;
            s[got] = 0;
            for (char *line = strtok_r(s, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                line[strcspn(line, "\r")] = 0;
                if ((line[0] == '+' || line[0] == '-') && line[1] == '/') rule_add(d, line + 1, line[0] == '+');
            }
        }
        free(s);
        f_close(f);
    }
    free(f);
}

static void rules_save(int d)
{
    char path[24];
    if (!rules_file(d, path, sizeof(path))) return;
    size_t need = 1;
    for (int i = 0; i < rules[d].n; i++) need += strlen(rules[d].r[i].path) + 3;
    char *buf = malloc(need);
    FIL *f = fil_alloc();
    if (!buf || !f) { free(buf); free(f); return; }
    size_t o = 0;
    for (int i = 0; i < rules[d].n; i++) {
        o += snprintf(buf + o, need - o, "%c%s\n", rules[d].r[i].show ? '+' : '-', rules[d].r[i].path);
    }
    if (f_open(f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
        UINT w;
        f_write(f, buf, o, &w);
        f_close(f);
    }
    free(buf);
    free(f);
}

/* Loads the drive's rules the first time it is needed after being mounted (a swapped card reloads) */
static void rules_ensure(int d)
{
    const volume_t *v = d ? &vol_sd : &vol_usb;
    if (!v->mounted) {
        rules_clear(d);
        rules[d].loaded = false;
    } else if (!rules[d].loaded) {
        rules_load(d);
    }
}

share_t share_state(const char *p)
{
    int d = drive_of(p);
    if (d < 0 || dotted(p)) return SH_HIDDEN;
    share_t st = SH_HIDDEN;
    size_t best = 0;
    bool hit = false, below = false;

    xSemaphoreTake(rules_lock, portMAX_DELAY);
    rules_ensure(d);
    for (int i = 0; i < rules[d].n; i++) {
        const char *r = rules[d].r[i].path;
        if (is_under(p, r)) {
            size_t n = strlen(r);
            if (!hit || n >= best) { best = n; hit = true; st = rules[d].r[i].show ? SH_SHARED : SH_HIDDEN; }
        } else if (rules[d].r[i].show && is_under(r, p)) {
            below = true;                                    /* something shown lives inside this folder */
        }
    }
    xSemaphoreGive(rules_lock);
    return (st == SH_HIDDEN && below) ? SH_PASS : st;
}

/* Admin: show (true) or hide (false) a file or folder. Only stores a rule when it differs from what
 * the parent folders already give, so the list stays short. */
bool share_set(const char *p, bool visible)
{
    int d = drive_of(p);
    if (d < 0) return false;
    bool ok = true, inherited = false, found = false;
    size_t best = 0;

    xSemaphoreTake(rules_lock, portMAX_DELAY);
    rules_ensure(d);
    for (int i = 0; i < rules[d].n; i++) {
        if (strcasecmp(rules[d].r[i].path, p) == 0) { rule_del(d, i); i--; }
    }
    for (int i = 0; i < rules[d].n; i++) {
        size_t n = strlen(rules[d].r[i].path);
        if (is_under(p, rules[d].r[i].path) && (!found || n >= best)) {
            best = n;
            found = true;
            inherited = rules[d].r[i].show;
        }
    }
    if (inherited != visible) ok = rule_add(d, p, visible);
    rules_save(d);
    xSemaphoreGive(rules_lock);
    return ok;
}

void share_forget(const char *p)
{
    int d = drive_of(p);
    if (d < 0) return;
    xSemaphoreTake(rules_lock, portMAX_DELAY);
    rules_ensure(d);
    for (int i = 0; i < rules[d].n; i++) {
        if (is_under(rules[d].r[i].path, p)) { rule_del(d, i); i--; }
    }
    rules_save(d);
    xSemaphoreGive(rules_lock);
}

void share_moved(const char *from, const char *to)
{
    int d = drive_of(from);
    if (d < 0 || d != drive_of(to)) return;
    size_t fl = strlen(from);
    bool changed = false;
    xSemaphoreTake(rules_lock, portMAX_DELAY);
    rules_ensure(d);
    for (int i = 0; i < rules[d].n; i++) {
        char *r = rules[d].r[i].path;
        if (!is_under(r, from)) continue;
        size_t nl = strlen(to) + strlen(r + fl) + 1;
        char *s = malloc(nl);
        if (!s) continue;
        snprintf(s, nl, "%s%s", to, r + fl);
        free(r);
        rules[d].r[i].path = s;
        changed = true;
    }
    if (changed) rules_save(d);
    xSemaphoreGive(rules_lock);
}

/* ---- /f/<usb|sd>/path : stream or download ---- */
static esp_err_t file_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    strlcpy(vpath, req->uri + 2, sizeof(vpath));        /* skip "/f" */
    char *q = strchr(vpath, '?');
    if (q) *q = 0;
    url_decode(vpath, false);
    if (!path_clean(vpath)) return web_error(req, "400 Bad Request", "Bad path");
    /* guests only get what the admin has shown; "not found" so they cannot tell what exists */
    if (!auth_ok_q(req) && share_state(vpath) != SH_SHARED) return web_error(req, "404 Not Found", "File not found");
    return files_send(req, vpath, strstr(req->uri, "dl=1") != NULL);
}

static esp_err_t file_handler(httpd_req_t *req) { return run_async(req, file_job); }

static esp_err_t list_handler(httpd_req_t *req)
{
    char vpath[PATH_LEN], fpath[PATH_LEN], child[PATH_LEN];
    bool admin = auth_ok_q(req);
    if (!query_get(req, "p", vpath, sizeof(vpath)) || !path_clean(vpath) ||
        !storage_resolve(vpath, fpath, sizeof(fpath))) {
        return web_error(req, "404 Not Found", "Drive not inserted");
    }
    bool is_root = strchr(vpath + 1, '/') == NULL;
    share_t here = share_state(vpath);
    if (!admin && here == SH_HIDDEN && !is_root) return web_error(req, "404 Not Found", "Folder not found");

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
    bool more = false;
    size_t base = strlen(vpath);
    while (f_readdir(dir, fi) == FR_OK && fi->fname[0]) {
        if (fi->fattrib & (AM_HID | AM_SYS)) continue;
        if (fi->fname[0] == '.' || base + 1 + strlen(fi->fname) >= sizeof(child)) continue;
        snprintf(child, sizeof(child), "%s/%s", vpath, fi->fname);
        share_t st = share_state(child);
        if (!admin && st == SH_HIDDEN) continue;           /* guests never learn that a hidden item exists */
        if (count >= 1000) { more = true; break; }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "n", fi->fname);
        cJSON_AddBoolToObject(o, "d", (fi->fattrib & AM_DIR) != 0);
        cJSON_AddNumberToObject(o, "s", (double)fi->fsize);
        cJSON_AddNumberToObject(o, "v", st);
        if (fi->fdate) {                                  /* FAT stamps are local time */
            struct tm tm = { .tm_year = (fi->fdate >> 9) + 80, .tm_mon = ((fi->fdate >> 5) & 15) - 1,
                             .tm_mday = fi->fdate & 31, .tm_hour = fi->ftime >> 11,
                             .tm_min = (fi->ftime >> 5) & 63, .tm_sec = (fi->ftime & 31) * 2, .tm_isdst = -1 };
            cJSON_AddNumberToObject(o, "t", (double)mktime(&tm));
        }
        cJSON_AddItemToArray(items, o);
        count++;
    }
    f_closedir(dir);
    free(dir);
    free(fi);
    cJSON_AddBoolToObject(root, "more", more);
    cJSON_AddBoolToObject(root, "admin", admin);
    cJSON_AddNumberToObject(root, "cs", here);
    cJSON_AddBoolToObject(root, "guestUp", cfg.guest_upload != 0);
    return web_json(req, root);
}

static esp_err_t upload_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    if (!query_get(req, "p", vpath, sizeof(vpath)) || !path_clean(vpath)) return ESP_FAIL;
    return files_receive(req, vpath);
}

/* Admin: anywhere. Guest: only when the admin allowed it, only into a folder shown to guests, and only
 * as a NEW file (a guest can never replace or change an existing one). */
static esp_err_t upload_handler(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    bool admin = auth_ok_q(req);
    if (!query_get(req, "p", vpath, sizeof(vpath)) || !path_clean(vpath)) {
        web_error(req, "400 Bad Request", "Bad path");
        return ESP_FAIL;                                  /* drop the unread body */
    }
    if (!admin) {
        char dir[PATH_LEN], fpath[PATH_LEN];
        FILINFO fi;
        int d = drive_of(vpath);
        const volume_t *v = d == 0 ? &vol_usb : &vol_sd;
        strlcpy(dir, vpath, sizeof(dir));
        char *slash = strrchr(dir, '/');
        const char *name = slash ? slash + 1 : "";
        if (!cfg.guest_upload) {
            web_error(req, "403 Forbidden", "Uploads are off. Ask the admin to allow them");
            return ESP_FAIL;
        }
        if (d < 0 || !slash || slash == dir) {
            web_error(req, "403 Forbidden", "Pick a folder first");
            return ESP_FAIL;
        }
        *slash = 0;
        if (name[0] == '.' || share_state(dir) != SH_SHARED) {
            web_error(req, "403 Forbidden", "You can only upload into folders the admin has shown");
            return ESP_FAIL;
        }
        if (!v->mounted || (uint64_t)req->content_len + GUEST_RESERVE > v->free) {
            web_error(req, "507 Insufficient Storage", "Not enough free space for guest uploads");
            return ESP_FAIL;
        }
        if (storage_resolve(vpath, fpath, sizeof(fpath)) && f_stat(fpath, &fi) == FR_OK) {
            web_error(req, "409 Conflict", "A file with that name already exists");
            return ESP_FAIL;
        }
    }
    return run_async(req, upload_job);
}

/* POST /api/fileop?op=mkdir|delete|rename|show|hide&p=...&to=...   (admin only) */
static esp_err_t fileop_handler(httpd_req_t *req)
{
    if (!auth_ok(req)) return web_error(req, "401 Unauthorized", "Unlock with the Admin PIN");
    char op[12], vpath[PATH_LEN], to[PATH_LEN], a[PATH_LEN], b[PATH_LEN];
    if (!query_get(req, "op", op, sizeof(op)) || !query_get(req, "p", vpath, sizeof(vpath)) ||
        !path_clean(vpath)) {
        return web_error(req, "400 Bad Request", "Bad request");
    }
    if (strcmp(op, "show") == 0 || strcmp(op, "hide") == 0) {
        if (drive_of(vpath) < 0) return web_error(req, "400 Bad Request", "Bad request");
        if (!share_set(vpath, op[0] == 's')) {
            return web_error(req, "409 Conflict", "Too many show/hide rules. Show or hide whole folders instead");
        }
        return httpd_resp_sendstr(req, "OK");
    }
    if (!storage_resolve(vpath, a, sizeof(a)) || strlen(a) < 4) return web_error(req, "400 Bad Request", "Bad request");

    FRESULT r = FR_INVALID_PARAMETER;
    if (strcmp(op, "mkdir") == 0) {
        r = f_mkdir(a);
    } else if (strcmp(op, "delete") == 0) {
        r = f_unlink(a);
        if (r == FR_OK) share_forget(vpath);
    } else if (strcmp(op, "rename") == 0 && query_get(req, "to", to, sizeof(to)) && path_clean(to) &&
               storage_resolve(to, b, sizeof(b)) && a[0] == b[0]) {
        r = f_rename(a, b);
        if (r == FR_OK) share_moved(vpath, to);         /* hidden stays hidden, shown stays shown */
    }
    storage_refresh();
    if (r != FR_OK) return web_error(req, "409 Conflict", "Failed (folder not empty, or name in use?)");
    return httpd_resp_sendstr(req, "OK");
}

void files_register(httpd_handle_t server)
{
    rules_lock = xSemaphoreCreateMutex();
    const httpd_uri_t uris[] = {
        { .uri = "/f/*", .method = HTTP_GET, .handler = file_handler },
        { .uri = "/f/*", .method = HTTP_HEAD, .handler = file_handler },
        { .uri = "/api/list", .method = HTTP_GET, .handler = list_handler },
        { .uri = "/api/upload", .method = HTTP_POST, .handler = upload_handler },
        { .uri = "/api/fileop", .method = HTTP_POST, .handler = fileop_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(server, &uris[i]);
}
