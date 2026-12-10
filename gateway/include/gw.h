/* gw.h - 网关公共类型、配置与模块接口 */
#ifndef SMART_GW_H
#define SMART_GW_H

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "protocol.h"

#define GW_MAX_NODES 128
#define GW_MAX_CLIENTS 64
#define GW_IP_LEN 16
#define GW_MAC_LEN 18
#define GW_FW_LEN 16
#define GW_NAME_LEN 48
#define GW_RXBUF 8192
#define GW_TXBUF 65536

/* 告警位 */
#define ALARM_TEMP_HIGH 0x01u
#define ALARM_TEMP_LOW 0x02u
#define ALARM_HUM_HIGH 0x04u
#define ALARM_HUM_LOW 0x08u

typedef struct {
    int tcp_port;
    int http_port;
    int udp_local_port;  /* 网关接收 HERE 的本地端口 */
    int udp_target_port; /* 节点监听的发现端口 */
    char udp_broadcast[32];
    int discovery_interval;
    int discovery_subnet;
    int discovery_loopback;
    int heartbeat_timeout;
    char db_path[256];
    char web_root[256];
    double temp_high;
    double temp_low;
    double hum_high;
    double hum_low;
} gw_config_t;

typedef struct {
    int used;
    uint16_t id;
    char name[GW_NAME_LEN];
    char mac[GW_MAC_LEN];
    char fw[GW_FW_LEN];
    char ip[GW_IP_LEN];
    int fd; /* TCP 连接 fd，-1 表示未连接 */
    int online;
    time_t last_seen;
    double temp;
    double hum;
    int has_data;
    int relay;
    int led;
    unsigned alarms; /* ALARM_* 位掩码 */
} gw_node_t;

enum {
    CLIENT_NODE = 1,
    CLIENT_HTTP = 2
};

typedef struct {
    int used;
    int fd;
    int kind;
    uint16_t node_id; /* REGISTER 之前的连接为 0 */
    char ip[GW_IP_LEN];
    time_t connected_at;
    uint8_t rx[GW_RXBUF];
    size_t rxlen;
    uint8_t tx[GW_TXBUF];
    size_t txlen;
    size_t txoff;
    int close_after_flush;
} gw_client_t;

typedef struct {
    gw_config_t cfg;
    int epoll_fd;
    int tcp_fd;
    int http_fd;
    int udp_fd;
    int timer_fd;
    int stdin_fd;
    int stdin_added;
    gw_client_t clients[GW_MAX_CLIENTS];
    gw_node_t nodes[GW_MAX_NODES];
    time_t started_at;
    time_t last_discovery;
    unsigned long rx_frames;
    unsigned long tx_frames;
    unsigned long controls;
} gw_server_t;

/* ---------- log.c ---------- */
enum {
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO = 1,
    LOG_LEVEL_WARN = 2,
    LOG_LEVEL_ERROR = 3
};

void log_set_level(int level);
void log_msg(int level, const char *fmt, ...);
#define log_debug(...) log_msg(LOG_LEVEL_DEBUG, __VA_ARGS__)
#define log_info(...) log_msg(LOG_LEVEL_INFO, __VA_ARGS__)
#define log_warn(...) log_msg(LOG_LEVEL_WARN, __VA_ARGS__)
#define log_error(...) log_msg(LOG_LEVEL_ERROR, __VA_ARGS__)

void format_ts(time_t t, char *buf, size_t n);

/* ---------- config.c ---------- */
void config_defaults(gw_config_t *cfg);
int config_load(gw_config_t *cfg, const char *path);
void config_print(const gw_config_t *cfg);

/* ---------- gateway.c ---------- */
int gw_init(gw_server_t *gw, const gw_config_t *cfg);
int gw_run(gw_server_t *gw);
void gw_shutdown(gw_server_t *gw);
void gw_request_stop(void);
gw_node_t *gw_node_find(gw_server_t *gw, uint16_t id);
gw_node_t *gw_node_get(gw_server_t *gw, uint16_t id);
void gw_node_mark_offline(gw_server_t *gw, gw_node_t *n, const char *reason);
void gw_handle_node_data(gw_server_t *gw, gw_node_t *n, double temp, double hum,
                         int relay, int led, time_t now);
int gw_send_control(gw_server_t *gw, uint16_t id, uint8_t actuator, uint8_t value);
void gw_queue_write(gw_client_t *c, const void *data, size_t len);
void gw_close_client(gw_server_t *gw, gw_client_t *c, const char *reason);
void gw_check_timeouts(gw_server_t *gw, time_t now);
const char *gw_alarm_name(unsigned bit);
void gw_handle_node_frame(gw_server_t *gw, gw_client_t *c, const proto_frame_t *f);

/* ---------- net.c ---------- */
int net_create_listener(int port);
int net_add_client(gw_server_t *gw, int fd, int kind, const char *ip);
void net_handle_node_readable(gw_server_t *gw, gw_client_t *c);
void net_handle_http_readable(gw_server_t *gw, gw_client_t *c);
void net_handle_writable(gw_server_t *gw, gw_client_t *c);

/* ---------- discovery.c ---------- */
int discovery_init(gw_server_t *gw);
void discovery_shutdown(gw_server_t *gw);
int discovery_send(gw_server_t *gw);
void discovery_handle_readable(gw_server_t *gw);

/* ---------- storage.c ---------- */
int storage_open(const char *path, gw_config_t *cfg);
void storage_close(void);
void storage_load_nodes(gw_server_t *gw);
void storage_save_node(const gw_node_t *n);
void storage_add_reading(const gw_node_t *n, time_t ts);
void storage_add_event(time_t ts, int dev_id, const char *kind, const char *msg);
void storage_add_command(time_t ts, int dev_id, const char *actuator, int value,
                         const char *result);
int storage_query_readings(int dev_id, int limit, char *out, size_t outsz);
int storage_query_events(int limit, char *out, size_t outsz);
void storage_set_setting(const char *key, double value);
void storage_load_settings(gw_config_t *cfg);

/* ---------- http.c ---------- */
void http_handle_request(gw_server_t *gw, gw_client_t *c, const char *method,
                         const char *path, const char *query, const char *body,
                         size_t body_len);

/* ---------- console.c ---------- */
int console_init(gw_server_t *gw);
void console_handle_readable(gw_server_t *gw);

/* ---------- util ---------- */
long now_sec(void);
void set_nonblock(int fd);
int ensure_parent_dir(const char *path);

#endif /* SMART_GW_H */
