/* Minimal WebDAV (class 1) under /webdav with /usb and /sd as top folders */
#include "app.h"
#include <time.h>

#define PREFIX "/webdav"

static void dav_path(const char *uri, char *out, size_t len)
{
    const char *p = strstr(uri, PREFIX);
    strlcpy(out, p ? p + strlen(PREFIX) : "", len);
    char *q = strchr(out, '?');
    if (q) *q = 0;
    url_decode(out, false);
    size_t n = strlen(out);
    while (n && out[n - 1] == '/') out[--n] = 0;
    if (!n) strlcpy(out, "/", len);
}

static void xml_escape(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (; *in && o + 7 < len; in++) {
        if (*in == '&') o += sprintf(out + o, "&amp;");
        else if (*in == '<') o += sprintf(out + o, "&lt;");
        else if (*in == '>') o += sprintf(out + o, "&gt;");
        else out[o++] = *in;
    }
    out[o] = 0;
}

static void prop(httpd_req_t *req, const char *vpath, const char *name, bool dir,
                 uint64_t size, WORD fdate, WORD ftime)
{
    char href[PATH_LEN * 2], safe[600], date[40] = "Thu, 01 Jan 2026 00:00:00 GMT";
    url_encode(vpath, href, sizeof(href));
    xml_escape(name, safe, sizeof(safe));
    if (fdate) {
        struct tm t = { .tm_year = (fdate >> 9) + 80, .tm_mon = ((fdate >> 5) & 15) - 1,
                        .tm_mday = fdate & 31, .tm_hour = ftime >> 11,
                        .tm_min = (ftime >> 5) & 63, .tm_sec = (ftime & 31) * 2 };
        mktime(&t);
        strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &t);
    }
    const char *slash = (dir && strcmp(vpath, "/") != 0) ? "/" : "";
    httpd_resp_sendstr_chunk(req, "<D:response><D:href>" PREFIX);
    httpd_resp_sendstr_chunk(req, href);
    httpd_resp_sendstr_chunk(req, slash);
    httpd_resp_sendstr_chunk(req, "</D:href><D:propstat><D:prop><D:displayname>");
    if (safe[0]) httpd_resp_sendstr_chunk(req, safe);
    httpd_resp_sendstr_chunk(req, "</D:displayname>");
    char tail[240];
    if (dir) {
        snprintf(tail, sizeof(tail), "<D:resourcetype><D:collection/></D:resourcetype>");
    } else {
        snprintf(tail, sizeof(tail), "<D:resourcetype/><D:getcontentlength>%llu</D:getcontentlength>",
                 (unsigned long long)size);
    }
    httpd_resp_sendstr_chunk(req, tail);
    snprintf(tail, sizeof(tail), "<D:getlastmodified>%s</D:getlastmodified></D:prop>"
             "<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>", date);
    httpd_resp_sendstr_chunk(req, tail);
}

static esp_err_t propfind(httpd_req_t *req)
{
    char vpath[PATH_LEN], fpath[PATH_LEN], child[PATH_LEN], depth[12] = "1";
    dav_path(req->uri, vpath, sizeof(vpath));
    httpd_req_get_hdr_value_str(req, "Depth", depth, sizeof(depth));
    bool root = strcmp(vpath, "/") == 0;

    FILINFO *fi = calloc(1, sizeof(FILINFO));
    if (!fi) return ESP_FAIL;
    bool is_dir = true;
    uint64_t size = 0;
    WORD date = 0, tim = 0;
    if (!root) {
        if (!storage_resolve(vpath, fpath, sizeof(fpath))) { free(fi); return web_error(req, "404 Not Found", "Not found"); }
        if (strlen(fpath) > 3) {                      /* not a drive root */
            if (f_stat(fpath, fi) != FR_OK) { free(fi); return web_error(req, "404 Not Found", "Not found"); }
            is_dir = (fi->fattrib & AM_DIR) != 0;
            size = fi->fsize; date = fi->fdate; tim = fi->ftime;
        }
    }
    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    const char *base = strrchr(vpath, '/');
    prop(req, vpath, base ? base + 1 : "", is_dir, size, date, tim);

    if (is_dir && strcmp(depth, "0") != 0) {
        if (root) {
            if (vol_usb.mounted) prop(req, "/usb", "usb", true, 0, 0, 0);
            if (vol_sd.mounted) prop(req, "/sd", "sd", true, 0, 0, 0);
        } else {
            FF_DIR *dir = calloc(1, sizeof(FF_DIR));
            if (dir && f_opendir(dir, fpath) == FR_OK) {
                while (f_readdir(dir, fi) == FR_OK && fi->fname[0]) {
                    if (fi->fattrib & (AM_HID | AM_SYS)) continue;
                    snprintf(child, sizeof(child), "%s/%s", vpath, fi->fname);
                    prop(req, child, fi->fname, (fi->fattrib & AM_DIR) != 0, fi->fsize, fi->fdate, fi->ftime);
                }
                f_closedir(dir);
            }
            free(dir);
        }
    }
    free(fi);
    httpd_resp_sendstr_chunk(req, "</D:multistatus>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t options(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "DAV", "1");
    httpd_resp_set_hdr(req, "Allow", "OPTIONS, PROPFIND, GET, HEAD, PUT, DELETE, MKCOL, MOVE");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t get_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    dav_path(req->uri, vpath, sizeof(vpath));
    return files_send(req, vpath, false);
}

static esp_err_t get_handler(httpd_req_t *req) { return run_async(req, get_job); }

static esp_err_t need_pin(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"MediaBox\"");
    httpd_resp_sendstr(req, "Use the Admin PIN as the password");
    return ESP_FAIL;                                      /* drop any unread body */
}

static esp_err_t put_job(httpd_req_t *req)
{
    char vpath[PATH_LEN];
    dav_path(req->uri, vpath, sizeof(vpath));
    return files_receive(req, vpath);
}

static esp_err_t put_handler(httpd_req_t *req)
{
    if (!auth_ok(req)) return need_pin(req);
    return run_async(req, put_job);
}

static esp_err_t change(httpd_req_t *req)                 /* DELETE, MKCOL, MOVE */
{
    if (!auth_ok(req)) return need_pin(req);
    char vpath[PATH_LEN], a[PATH_LEN], b[PATH_LEN], dest[PATH_LEN];
    dav_path(req->uri, vpath, sizeof(vpath));
    if (!storage_resolve(vpath, a, sizeof(a)) || strlen(a) < 4) return web_error(req, "403 Forbidden", "Not allowed");

    FRESULT r = FR_INVALID_PARAMETER;
    if (req->method == HTTP_DELETE) {
        r = f_unlink(a);
    } else if (req->method == HTTP_MKCOL) {
        r = f_mkdir(a);
    } else if (httpd_req_get_hdr_value_str(req, "Destination", dest, sizeof(dest)) == ESP_OK) {
        char target[PATH_LEN];
        dav_path(dest, target, sizeof(target));
        if (storage_resolve(target, b, sizeof(b)) && a[0] == b[0]) r = f_rename(a, b);
    }
    storage_refresh();
    if (r != FR_OK) return web_error(req, "409 Conflict", "Failed");
    httpd_resp_set_status(req, req->method == HTTP_DELETE ? "204 No Content" : "201 Created");
    return httpd_resp_send(req, NULL, 0);
}

void dav_register(httpd_handle_t server)
{
    const struct { httpd_method_t m; esp_err_t (*h)(httpd_req_t *); } map[] = {
        { HTTP_OPTIONS, options }, { HTTP_PROPFIND, propfind }, { HTTP_GET, get_handler },
        { HTTP_HEAD, get_handler }, { HTTP_PUT, put_handler }, { HTTP_DELETE, change },
        { HTTP_MKCOL, change }, { HTTP_MOVE, change },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        httpd_uri_t u = { .uri = PREFIX "*", .method = map[i].m, .handler = map[i].h };
        httpd_register_uri_handler(server, &u);
    }
}
