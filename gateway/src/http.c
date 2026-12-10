/* http.c - 内置 HTTP 服务器：静态页面 + REST API */
#include "gw.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

static void reply(gw_client_t *c, int code, const char *ctype,
                  const char *body, size_t len)
{
    char head[512];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n"
                     "\r\n",
                     code, status_text(code), ctype, len);

    if (n < 0 || (size_t)n >= sizeof(head))
        return;
    gw_queue_write(c, head, (size_t)n);
    if (len > 0)
        gw_queue_write(c, body, len);
}

static void reply_json(gw_client_t *c, int code, const char *json)
{
    reply(c, code, "application/json; charset=utf-8", json, strlen(json));
}

static void reply_error(gw_client_t *c, int code, const char *message)
{
    char buf[512];

    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", message);
    reply_json(c, code, buf);
}

static int appendf(char *out, size_t outsz, size_t *used, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (*used >= outsz)
        return -1;
    va_start(ap, fmt);
    n = vsnprintf(out + *used, outsz - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= outsz - *used)
        return -1;
    *used += (size_t)n;
    return 0;
}

static void json_escape(const char *in, char *out, size_t outsz)
{
    size_t used = 0;

    while (*in && used + 2 < outsz) {
        unsigned char ch = (unsigned char)*in++;

        switch (ch) {
        case '"':
        case '\\':
            out[used++] = '\\';
            out[used++] = (char)ch;
            break;
        case '\n':
            out[used++] = '\\';
            out[used++] = 'n';
            break;
        case '\r':
            out[used++] = '\\';
            out[used++] = 'r';
            break;
        case '\t':
            out[used++] = '\\';
            out[used++] = 't';
            break;
        default:
            out[used++] = (char)ch;
            break;
        }
    }
    out[used] = '\0';
}

static const char *json_value(const char *json, const char *key)
{
    char pat[64];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (p == NULL)
        return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p))
        p++;
    if (*p != ':')
        return NULL;
    p++;
    while (*p && isspace((unsigned char)*p))
        p++;
    return p;
}

static int json_get_double(const char *json, const char *key, double *out)
{
    const char *p = json_value(json, key);
    char *end = NULL;
    double v;

    if (p == NULL)
        return 0;
    v = strtod(p, &end);
    if (end == p)
        return 0;
    *out = v;
    return 1;
}

static int json_get_int(const char *json, const char *key, int *out)
{
    const char *p = json_value(json, key);
    char *end = NULL;
    long v;

    if (p == NULL)
        return 0;
    v = strtol(p, &end, 10);
    if (end == p)
        return 0;
    *out = (int)v;
    return 1;
}

static int json_get_string(const char *json, const char *key, char *out,
                           size_t outsz)
{
    const char *p = json_value(json, key);
    size_t i = 0;

    if (p == NULL || *p != '"')
        return 0;
    p++;
    while (*p && *p != '"') {
        char ch = *p++;

        if (ch == '\\' && *p) {
            char esc = *p++;

            switch (esc) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            default: ch = esc; break;
            }
        }
        if (i + 1 < outsz)
            out[i++] = ch;
    }
    out[i] = '\0';
    return 1;
}

static int query_int(const char *query, const char *key, int def, int *out)
{
    char pat[64];
    const char *p;
    char *end = NULL;
    long v;

    if (query == NULL || *query == '\0')
        return def;
    snprintf(pat, sizeof(pat), "%s=", key);
    p = strstr(query, pat);
    if (p == NULL)
        return def;
    if (p != query && p[-1] != '&')
        return def;
    v = strtol(p + strlen(pat), &end, 10);
    if (end == p + strlen(pat))
        return def;
    *out = (int)v;
    return 1;
}

static int node_ptr_cmp(const void *a, const void *b)
{
    const gw_node_t *na = *(const gw_node_t *const *)a;
    const gw_node_t *nb = *(const gw_node_t *const *)b;

    return (na->id > nb->id) - (na->id < nb->id);
}

static void serve_static(gw_server_t *gw, gw_client_t *c, const char *path)
{
    const char *file = NULL;
    const char *ctype = "application/octet-stream";
    char full[512];
    int fd;
    struct stat st;
    char *buf;
    ssize_t n;

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        file = "index.html";
        ctype = "text/html; charset=utf-8";
    } else if (strcmp(path, "/app.js") == 0) {
        file = "app.js";
        ctype = "application/javascript; charset=utf-8";
    } else if (strcmp(path, "/style.css") == 0) {
        file = "style.css";
        ctype = "text/css; charset=utf-8";
    } else {
        reply_error(c, 404, "not found");
        return;
    }

    snprintf(full, sizeof(full), "%s/%s", gw->cfg.web_root, file);
    fd = open(full, O_RDONLY);
    if (fd < 0) {
        log_error("打开前端文件失败: %s (%s)", full, strerror(errno));
        reply_error(c, 404, "web asset missing");
        return;
    }
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 60000) {
        close(fd);
        reply_error(c, 500, "invalid asset");
        return;
    }
    buf = malloc((size_t)st.st_size);
    if (buf == NULL) {
        close(fd);
        reply_error(c, 500, "out of memory");
        return;
    }
    n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n != st.st_size) {
        free(buf);
        reply_error(c, 500, "read asset failed");
        return;
    }
    reply(c, 200, ctype, buf, (size_t)n);
    free(buf);
}

static void api_devices(gw_server_t *gw, gw_client_t *c)
{
    gw_node_t *list[GW_MAX_NODES];
    int count = 0;
    int online = 0;
    int i;
    size_t used = 0;
    size_t cap = 65536;
    char *buf = malloc(cap);
    time_t now = time(NULL);

    if (buf == NULL) {
        reply_error(c, 500, "out of memory");
        return;
    }

    for (i = 0; i < GW_MAX_NODES; i++) {
        if (gw->nodes[i].used) {
            list[count++] = &gw->nodes[i];
            if (gw->nodes[i].online)
                online++;
        }
    }
    qsort(list, (size_t)count, sizeof(list[0]), node_ptr_cmp);

    if (appendf(buf, cap, &used,
                "{\"gateway\":{\"uptime\":%ld,\"online\":%d,\"total\":%d,"
                "\"rx_frames\":%lu,\"tx_frames\":%lu,\"controls\":%lu},"
                "\"devices\":[",
                (long)(now - gw->started_at), online, count,
                gw->rx_frames, gw->tx_frames, gw->controls) != 0) {
        free(buf);
        reply_error(c, 500, "json overflow");
        return;
    }

    for (i = 0; i < count; i++) {
        gw_node_t *n = list[i];
        unsigned bit;
        char ename[GW_NAME_LEN * 2 + 4];

        json_escape(n->name, ename, sizeof(ename));
        if (i > 0)
            appendf(buf, cap, &used, ",");
        appendf(buf, cap, &used,
                "{\"id\":%u,\"name\":\"%s\",\"mac\":\"%s\",\"fw\":\"%s\","
                "\"ip\":\"%s\",\"online\":%s,\"last_seen\":%ld,\"has_data\":%s",
                (unsigned)n->id, ename, n->mac, n->fw, n->ip,
                n->online ? "true" : "false", (long)n->last_seen,
                n->has_data ? "true" : "false");
        if (n->has_data) {
            appendf(buf, cap, &used, ",\"temp\":%.1f,\"hum\":%.1f,\"relay\":%d,\"led\":%d",
                    n->temp, n->hum, n->relay, n->led);
        } else {
            appendf(buf, cap, &used, ",\"temp\":null,\"hum\":null,\"relay\":%d,\"led\":%d",
                    n->relay, n->led);
        }
        appendf(buf, cap, &used, ",\"alarms\":[");
        for (bit = ALARM_TEMP_HIGH; bit <= ALARM_HUM_LOW; bit <<= 1) {
            if (n->alarms & bit)
                appendf(buf, cap, &used, "\"%s\",", gw_alarm_name(bit));
        }
        if (used > 0 && buf[used - 1] == ',')
            buf[--used] = '\0';
        appendf(buf, cap, &used, "]}");
    }
    appendf(buf, cap, &used, "]}");

    reply(c, 200, "application/json; charset=utf-8", buf, used);
    free(buf);
}

static void api_readings(gw_server_t *gw, gw_client_t *c, const char *query)
{
    int id = 0;
    int limit = 120;
    int n;
    char *hist;
    char *body;

    (void)gw;
    if (query_int(query, "id", 0, &id) != 1 || id <= 0 || id > 65535) {
        reply_error(c, 400, "invalid or missing id");
        return;
    }
    query_int(query, "limit", 120, &limit);
    if (limit < 1)
        limit = 1;
    if (limit > 300)
        limit = 300;

    hist = malloc(32768);
    body = malloc(32768);
    if (hist == NULL || body == NULL) {
        free(hist);
        free(body);
        reply_error(c, 500, "out of memory");
        return;
    }
    n = storage_query_readings(id, limit, hist, 32768);
    if (n < 0) {
        free(hist);
        free(body);
        reply_error(c, 500, "query failed");
        return;
    }
    n = snprintf(body, 32768, "{\"device_id\":%d,\"readings\":%s}", id, hist);
    reply(c, 200, "application/json; charset=utf-8", body, (size_t)n);
    free(hist);
    free(body);
}

static void api_events(gw_client_t *c, const char *query)
{
    int limit = 50;
    int n;
    char *events = malloc(65536);
    char *body = malloc(65536);

    if (events == NULL || body == NULL) {
        free(events);
        free(body);
        reply_error(c, 500, "out of memory");
        return;
    }
    query_int(query, "limit", 50, &limit);
    n = storage_query_events(limit, events, 65536);
    if (n < 0) {
        free(events);
        free(body);
        reply_error(c, 500, "query failed");
        return;
    }
    n = snprintf(body, 65536, "{\"events\":%s}", events);
    reply(c, 200, "application/json; charset=utf-8", body, (size_t)n);
    free(events);
    free(body);
}

static void api_settings_get(gw_server_t *gw, gw_client_t *c)
{
    char buf[256];

    snprintf(buf, sizeof(buf),
             "{\"temp_high\":%.1f,\"temp_low\":%.1f,"
             "\"hum_high\":%.1f,\"hum_low\":%.1f,"
             "\"heartbeat_timeout\":%d}",
             gw->cfg.temp_high, gw->cfg.temp_low,
             gw->cfg.hum_high, gw->cfg.hum_low,
             gw->cfg.heartbeat_timeout);
    reply_json(c, 200, buf);
}

static void api_settings_post(gw_server_t *gw, gw_client_t *c, const char *body)
{
    double th = gw->cfg.temp_high;
    double tl = gw->cfg.temp_low;
    double hh = gw->cfg.hum_high;
    double hl = gw->cfg.hum_low;
    int found_th, found_tl, found_hh, found_hl;

    found_th = json_get_double(body, "temp_high", &th);
    found_tl = json_get_double(body, "temp_low", &tl);
    found_hh = json_get_double(body, "hum_high", &hh);
    found_hl = json_get_double(body, "hum_low", &hl);

    if (!found_th && !found_tl && !found_hh && !found_hl) {
        reply_error(c, 400, "no valid threshold field");
        return;
    }
    if (tl < -40 || tl > 80 || th < -40 || th > 80 ||
        hl < 0 || hl > 100 || hh < 0 || hh > 100) {
        reply_error(c, 400, "threshold out of range");
        return;
    }
    if (tl >= th) {
        reply_error(c, 400, "temp_low must be lower than temp_high");
        return;
    }
    if (hl >= hh) {
        reply_error(c, 400, "hum_low must be lower than hum_high");
        return;
    }

    if (found_th) {
        gw->cfg.temp_high = th;
        storage_set_setting("temp_high", th);
    }
    if (found_tl) {
        gw->cfg.temp_low = tl;
        storage_set_setting("temp_low", tl);
    }
    if (found_hh) {
        gw->cfg.hum_high = hh;
        storage_set_setting("hum_high", hh);
    }
    if (found_hl) {
        gw->cfg.hum_low = hl;
        storage_set_setting("hum_low", hl);
    }
    log_info("阈值已更新: 温度 %.1f~%.1f°C, 湿度 %.1f~%.1f%%",
             gw->cfg.temp_low, gw->cfg.temp_high, gw->cfg.hum_low, gw->cfg.hum_high);
    api_settings_get(gw, c);
}

static void api_control(gw_server_t *gw, gw_client_t *c, const char *body)
{
    int id = 0;
    int value = 0;
    int actuator = 0;
    char act_str[16] = "";

    if (!json_get_int(body, "id", &id) || id <= 0 || id > 65535) {
        reply_error(c, 400, "invalid or missing id");
        return;
    }
    if (json_get_string(body, "actuator", act_str, sizeof(act_str))) {
        if (strcmp(act_str, "fan") == 0)
            actuator = ACTUATOR_FAN;
        else if (strcmp(act_str, "light") == 0)
            actuator = ACTUATOR_LIGHT;
    } else {
        json_get_int(body, "actuator", &actuator);
    }
    if (actuator != ACTUATOR_FAN && actuator != ACTUATOR_LIGHT) {
        reply_error(c, 400, "actuator must be fan or light");
        return;
    }
    if (!json_get_int(body, "value", &value)) {
        char val_str[16] = "";

        if (json_get_string(body, "value", val_str, sizeof(val_str)))
            value = (strcmp(val_str, "on") == 0 || strcmp(val_str, "1") == 0);
        else {
            reply_error(c, 400, "missing value");
            return;
        }
    }

    if (gw_send_control(gw, (uint16_t)id, (uint8_t)actuator, value ? 1 : 0) != 0) {
        reply_error(c, 409, "node offline or not connected");
        return;
    }

    {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "{\"ok\":true,\"id\":%d,\"actuator\":\"%s\",\"value\":%d}",
                 id, actuator == ACTUATOR_FAN ? "fan" : "light", value ? 1 : 0);
        reply_json(c, 200, buf);
    }
}

static void api_data(gw_server_t *gw, gw_client_t *c, const char *body)
{
    int id = 0;
    int relay = 0;
    int led = 0;
    double temp = 0;
    double hum = 0;
    gw_node_t *n;

    if (!json_get_int(body, "id", &id) || id <= 0 || id > 65535) {
        reply_error(c, 400, "invalid or missing id");
        return;
    }
    if (!json_get_double(body, "temp", &temp) ||
        !json_get_double(body, "hum", &hum)) {
        reply_error(c, 400, "temp and hum are required");
        return;
    }
    if (temp < -40 || temp > 100 || hum < 0 || hum > 100) {
        reply_error(c, 400, "value out of range");
        return;
    }
    json_get_int(body, "relay", &relay);
    json_get_int(body, "led", &led);

    n = gw_node_get(gw, (uint16_t)id);
    if (n == NULL) {
        reply_error(c, 500, "node table full");
        return;
    }
    if (n->ip[0] == '\0')
        snprintf(n->ip, sizeof(n->ip), "%s", c->ip);
    gw_handle_node_data(gw, n, temp, hum, relay, led, time(NULL));
    log_info("HTTP 上报: 节点 %u %.1f°C %.1f%%", (unsigned)id, temp, hum);
    reply_json(c, 200, "{\"ok\":true}");
}

static void api_rename(gw_server_t *gw, gw_client_t *c, const char *body)
{
    int id = 0;
    char name[GW_NAME_LEN] = "";
    gw_node_t *n;

    if (!json_get_int(body, "id", &id) || id <= 0 || id > 65535) {
        reply_error(c, 400, "invalid or missing id");
        return;
    }
    if (!json_get_string(body, "name", name, sizeof(name)) || name[0] == '\0') {
        reply_error(c, 400, "missing name");
        return;
    }
    n = gw_node_find(gw, (uint16_t)id);
    if (n == NULL) {
        reply_error(c, 404, "node not found");
        return;
    }
    snprintf(n->name, sizeof(n->name), "%s", name);
    storage_save_node(n);
    reply_json(c, 200, "{\"ok\":true}");
}

void http_handle_request(gw_server_t *gw, gw_client_t *c, const char *method,
                         const char *path, const char *query, const char *body,
                         size_t body_len)
{
    (void)body_len;

    log_debug("HTTP %s %s%s%s", method, path,
              (query && query[0]) ? "?" : "", query ? query : "");

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/api/devices") == 0) {
            api_devices(gw, c);
        } else if (strcmp(path, "/api/readings") == 0) {
            api_readings(gw, c, query);
        } else if (strcmp(path, "/api/events") == 0) {
            api_events(c, query);
        } else if (strcmp(path, "/api/settings") == 0) {
            api_settings_get(gw, c);
        } else if (strcmp(path, "/api/health") == 0) {
            reply_json(c, 200, "{\"ok\":true}");
        } else {
            serve_static(gw, c, path);
        }
        return;
    }

    if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/control") == 0) {
            api_control(gw, c, body);
        } else if (strcmp(path, "/api/data") == 0) {
            api_data(gw, c, body);
        } else if (strcmp(path, "/api/settings") == 0) {
            api_settings_post(gw, c, body);
        } else if (strcmp(path, "/api/rename") == 0) {
            api_rename(gw, c, body);
        } else if (strcmp(path, "/api/discover") == 0) {
            int sent = discovery_send(gw);
            char buf[128];

            snprintf(buf, sizeof(buf), "{\"ok\":true,\"sent\":%d}", sent);
            reply_json(c, 200, buf);
        } else {
            reply_error(c, 404, "unknown api");
        }
        return;
    }

    reply_error(c, 405, "method not allowed");
}
