/* config.c - 读取 key=value 配置文件 */
#include "gw.h"

#include <ctype.h>
#include <errno.h>

static char *trim(char *s)
{
    char *end;

    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    end = s + strlen(s);
    while (end > s &&
           (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';
    return s;
}

void config_defaults(gw_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->tcp_port = 9000;
    cfg->http_port = 8080;
    cfg->udp_local_port = 5001;
    cfg->udp_target_port = 5000;
    snprintf(cfg->udp_broadcast, sizeof(cfg->udp_broadcast), "255.255.255.255");
    cfg->discovery_interval = 20;
    cfg->discovery_subnet = 1;
    cfg->discovery_loopback = 1;
    cfg->heartbeat_timeout = 15;
    snprintf(cfg->db_path, sizeof(cfg->db_path), "data/gateway.db");
    snprintf(cfg->web_root, sizeof(cfg->web_root), "gateway/web");
    cfg->temp_high = 30.0;
    cfg->temp_low = 10.0;
    cfg->hum_high = 80.0;
    cfg->hum_low = 20.0;
}

static void set_string(char *dst, size_t n, const char *value)
{
    snprintf(dst, n, "%s", value);
}

int config_load(gw_config_t *cfg, const char *path)
{
    FILE *fp;
    char line[512];
    int lineno = 0;
    int loaded = 0;

    fp = fopen(path, "r");
    if (fp == NULL) {
        log_error("打开配置文件失败: %s (%s)", path, strerror(errno));
        return -1;
    }

    while (fgets(line, sizeof(line), fp) != NULL) {
        char *s;
        char *eq;
        char *key;
        char *val;

        lineno++;
        s = trim(line);
        if (*s == '\0' || *s == '#' || *s == ';')
            continue;

        eq = strchr(s, '=');
        if (eq == NULL) {
            log_warn("配置第 %d 行缺少 '=', 已忽略", lineno);
            continue;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);

        if (strcmp(key, "tcp_port") == 0) {
            cfg->tcp_port = atoi(val);
        } else if (strcmp(key, "http_port") == 0) {
            cfg->http_port = atoi(val);
        } else if (strcmp(key, "udp_local_port") == 0) {
            cfg->udp_local_port = atoi(val);
        } else if (strcmp(key, "udp_target_port") == 0) {
            cfg->udp_target_port = atoi(val);
        } else if (strcmp(key, "udp_broadcast") == 0) {
            set_string(cfg->udp_broadcast, sizeof(cfg->udp_broadcast), val);
        } else if (strcmp(key, "discovery_interval") == 0) {
            cfg->discovery_interval = atoi(val);
        } else if (strcmp(key, "discovery_subnet") == 0) {
            cfg->discovery_subnet = atoi(val);
        } else if (strcmp(key, "discovery_loopback") == 0) {
            cfg->discovery_loopback = atoi(val);
        } else if (strcmp(key, "heartbeat_timeout") == 0) {
            cfg->heartbeat_timeout = atoi(val);
        } else if (strcmp(key, "db_path") == 0) {
            set_string(cfg->db_path, sizeof(cfg->db_path), val);
        } else if (strcmp(key, "web_root") == 0) {
            set_string(cfg->web_root, sizeof(cfg->web_root), val);
        } else if (strcmp(key, "temp_high") == 0) {
            cfg->temp_high = atof(val);
        } else if (strcmp(key, "temp_low") == 0) {
            cfg->temp_low = atof(val);
        } else if (strcmp(key, "hum_high") == 0) {
            cfg->hum_high = atof(val);
        } else if (strcmp(key, "hum_low") == 0) {
            cfg->hum_low = atof(val);
        } else {
            log_warn("未知配置项: %s", key);
            continue;
        }
        loaded++;
    }
    fclose(fp);

    if (cfg->tcp_port <= 0 || cfg->tcp_port > 65535 ||
        cfg->http_port <= 0 || cfg->http_port > 65535 ||
        cfg->udp_local_port <= 0 || cfg->udp_local_port > 65535 ||
        cfg->udp_target_port <= 0 || cfg->udp_target_port > 65535) {
        log_error("端口配置非法");
        return -1;
    }
    if (cfg->heartbeat_timeout < 3)
        cfg->heartbeat_timeout = 3;
    if (cfg->discovery_interval < 5)
        cfg->discovery_interval = 5;

    log_info("已加载配置 %s (%d 项)", path, loaded);
    return 0;
}

void config_print(const gw_config_t *cfg)
{
    log_info("TCP=%d HTTP=%d UDP本地=%d UDP节点=%d 心跳超时=%ds 发现间隔=%ds",
             cfg->tcp_port, cfg->http_port, cfg->udp_local_port,
             cfg->udp_target_port, cfg->heartbeat_timeout,
             cfg->discovery_interval);
    log_info("数据库=%s 前端目录=%s", cfg->db_path, cfg->web_root);
    log_info("阈值: 温度 %.1f~%.1f°C, 湿度 %.1f~%.1f%%",
             cfg->temp_low, cfg->temp_high, cfg->hum_low, cfg->hum_high);
}
