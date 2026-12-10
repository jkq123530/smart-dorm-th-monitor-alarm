/* gateway.c - 节点表、告警判定、epoll 主循环 */
#include "gw.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

static volatile sig_atomic_t g_stop = 0;

void gw_request_stop(void)
{
    g_stop = 1;
}

static int epoll_add_fd(gw_server_t *gw, int fd, uint32_t events, void *ptr)
{
    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = ptr;
    return epoll_ctl(gw->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
}

gw_node_t *gw_node_find(gw_server_t *gw, uint16_t id)
{
    int i;

    for (i = 0; i < GW_MAX_NODES; i++) {
        if (gw->nodes[i].used && gw->nodes[i].id == id)
            return &gw->nodes[i];
    }
    return NULL;
}

gw_node_t *gw_node_get(gw_server_t *gw, uint16_t id)
{
    gw_node_t *n;
    int i;

    n = gw_node_find(gw, id);
    if (n != NULL)
        return n;

    for (i = 0; i < GW_MAX_NODES; i++) {
        if (!gw->nodes[i].used) {
            n = &gw->nodes[i];
            memset(n, 0, sizeof(*n));
            n->used = 1;
            n->id = id;
            n->fd = -1;
            snprintf(n->name, sizeof(n->name), "寝室 %u", (unsigned)id);
            return n;
        }
    }
    log_error("节点表已满，无法加入节点 %u", (unsigned)id);
    return NULL;
}

const char *gw_alarm_name(unsigned bit)
{
    switch (bit) {
    case ALARM_TEMP_HIGH: return "temp_high";
    case ALARM_TEMP_LOW: return "temp_low";
    case ALARM_HUM_HIGH: return "hum_high";
    case ALARM_HUM_LOW: return "hum_low";
    default: return "unknown";
    }
}

static const char *actuator_name(uint8_t actuator)
{
    return actuator == ACTUATOR_FAN ? "fan" : (actuator == ACTUATOR_LIGHT ? "light" : "?");
}

void gw_queue_write(gw_client_t *c, const void *data, size_t len)
{
    if (!c->used || c->fd < 0)
        return;
    if (c->txoff > 0 && c->txoff == c->txlen) {
        c->txlen = 0;
        c->txoff = 0;
    }
    if (c->txlen + len > sizeof(c->tx)) {
        log_warn("客户端 %s 发送缓冲区已满，丢弃连接", c->ip);
        c->close_after_flush = 1;
        c->txlen = 0;
        c->txoff = 0;
        return;
    }
    memcpy(c->tx + c->txlen, data, len);
    c->txlen += len;
}

static gw_client_t *find_client_by_fd(gw_server_t *gw, int fd)
{
    int i;

    for (i = 0; i < GW_MAX_CLIENTS; i++) {
        if (gw->clients[i].used && gw->clients[i].fd == fd)
            return &gw->clients[i];
    }
    return NULL;
}

void gw_close_client(gw_server_t *gw, gw_client_t *c, const char *reason)
{
    gw_node_t *n;

    if (c == NULL || !c->used)
        return;

    if (c->node_id != 0) {
        n = gw_node_find(gw, c->node_id);
        if (n != NULL && n->fd == c->fd) {
            n->fd = -1;
            gw_node_mark_offline(gw, n, reason);
        }
    }

    epoll_ctl(gw->epoll_fd, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    if (c->kind == CLIENT_HTTP)
        log_debug("关闭 HTTP 连接 %s: %s", c->ip, reason);
    else
        log_info("关闭连接 %s (#%u): %s", c->ip, (unsigned)c->node_id, reason);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

void gw_node_mark_offline(gw_server_t *gw, gw_node_t *n, const char *reason)
{
    char msg[128];

    (void)gw;
    if (n == NULL || !n->online)
        return;

    n->online = 0;
    n->alarms = 0;
    snprintf(msg, sizeof(msg), "节点离线: %s", reason);
    storage_add_event(time(NULL), n->id, "offline", msg);
    storage_save_node(n);
    log_warn("节点 %u 离线 (%s)", (unsigned)n->id, reason);
}

static void emit_alarm_event(uint16_t id, const char *kind, const char *msg)
{
    time_t now = time(NULL);

    storage_add_event(now, id, kind, msg);
    log_warn("节点 %u 告警 [%s] %s", (unsigned)id, kind, msg);
}

void gw_handle_node_data(gw_server_t *gw, gw_node_t *n, double temp, double hum,
                         int relay, int led, time_t now)
{
    unsigned old_bits;
    unsigned bits = 0;
    unsigned bit;
    char msg[160];

    old_bits = n->alarms;
    n->temp = temp;
    n->hum = hum;
    n->relay = relay ? 1 : 0;
    n->led = led ? 1 : 0;
    n->has_data = 1;
    n->last_seen = now;
    if (!n->online) {
        n->online = 1;
        log_info("节点 %u 上线", (unsigned)n->id);
    }

    if (temp > gw->cfg.temp_high)
        bits |= ALARM_TEMP_HIGH;
    if (temp < gw->cfg.temp_low)
        bits |= ALARM_TEMP_LOW;
    if (hum > gw->cfg.hum_high)
        bits |= ALARM_HUM_HIGH;
    if (hum < gw->cfg.hum_low)
        bits |= ALARM_HUM_LOW;

    for (bit = ALARM_TEMP_HIGH; bit <= ALARM_HUM_LOW; bit <<= 1) {
        if ((bits & bit) && !(old_bits & bit)) {
            switch (bit) {
            case ALARM_TEMP_HIGH:
                snprintf(msg, sizeof(msg), "温度过高: %.1f°C (上限 %.1f°C)",
                         temp, gw->cfg.temp_high);
                break;
            case ALARM_TEMP_LOW:
                snprintf(msg, sizeof(msg), "温度过低: %.1f°C (下限 %.1f°C)",
                         temp, gw->cfg.temp_low);
                break;
            case ALARM_HUM_HIGH:
                snprintf(msg, sizeof(msg), "湿度过高: %.1f%% (上限 %.1f%%)",
                         hum, gw->cfg.hum_high);
                break;
            default:
                snprintf(msg, sizeof(msg), "湿度过低: %.1f%% (下限 %.1f%%)",
                         hum, gw->cfg.hum_low);
                break;
            }
            emit_alarm_event(n->id, gw_alarm_name(bit), msg);
        } else if (!(bits & bit) && (old_bits & bit)) {
            snprintf(msg, sizeof(msg), "告警恢复: %s", gw_alarm_name(bit));
            storage_add_event(now, n->id, "recover", msg);
            log_info("节点 %u 告警恢复 [%s]", (unsigned)n->id, gw_alarm_name(bit));
        }
    }
    n->alarms = bits;

    storage_add_reading(n, now);
    storage_save_node(n);

    log_debug("节点 %u 数据: %.1f°C %.1f%% 风扇=%d 照明=%d",
              (unsigned)n->id, temp, hum, n->relay, n->led);
}

static void bind_node_to_client(gw_server_t *gw, gw_client_t *c, gw_node_t *n)
{
    int i;

    for (i = 0; i < GW_MAX_CLIENTS; i++) {
        gw_client_t *other = &gw->clients[i];

        if (other == c || !other->used || other->node_id != n->id)
            continue;
        /* 重复注册：直接关闭旧连接，不触发离线事件 */
        epoll_ctl(gw->epoll_fd, EPOLL_CTL_DEL, other->fd, NULL);
        close(other->fd);
        log_warn("节点 %u 重复注册，关闭旧连接 %s", (unsigned)n->id, other->ip);
        memset(other, 0, sizeof(*other));
        other->fd = -1;
    }

    c->node_id = n->id;
    n->fd = c->fd;
    n->online = 1;
    n->last_seen = time(NULL);
}

void gw_handle_node_frame(gw_server_t *gw, gw_client_t *c, const proto_frame_t *f)
{
    gw_node_t *n;
    uint8_t ack[16];
    size_t ack_len;

    gw->rx_frames++;

    switch (f->type) {
    case FRAME_REGISTER: {
        char mac[GW_MAC_LEN];
        char fw[GW_FW_LEN];

        if (f->payload_len != PROTO_REGISTER_PAYLOAD_LEN) {
            log_warn("节点 %u 注册帧长度非法: %u", (unsigned)f->dev_id, f->payload_len);
            return;
        }
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 f->payload[0], f->payload[1], f->payload[2],
                 f->payload[3], f->payload[4], f->payload[5]);
        snprintf(fw, sizeof(fw), "%u.%u", f->payload[6], f->payload[7]);

        n = gw_node_get(gw, f->dev_id);
        if (n == NULL)
            return;

        bind_node_to_client(gw, c, n);
        snprintf(n->mac, sizeof(n->mac), "%s", mac);
        snprintf(n->fw, sizeof(n->fw), "%s", fw);
        snprintf(n->ip, sizeof(n->ip), "%s", c->ip);
        storage_save_node(n);

        log_info("节点 %u 注册成功: ip=%s mac=%s fw=%s",
                 (unsigned)n->id, n->ip, n->mac, n->fw);

        ack_len = proto_build_ack(ack, n->id, FRAME_REGISTER, 0);
        gw_queue_write(c, ack, ack_len);
        break;
    }
    case FRAME_DATA: {
        int16_t t10;
        int16_t h10;

        if (c->node_id == 0 || f->dev_id != c->node_id) {
            log_warn("未注册/ID 不匹配的数据帧 from %s (id=%u)",
                     c->ip, (unsigned)f->dev_id);
            return;
        }
        if (f->payload_len != PROTO_DATA_PAYLOAD_LEN) {
            log_warn("节点 %u 数据帧长度非法: %u", (unsigned)f->dev_id, f->payload_len);
            return;
        }
        n = gw_node_find(gw, c->node_id);
        if (n == NULL)
            return;
        t10 = proto_get_i16(f->payload);
        h10 = proto_get_i16(f->payload + 2);
        gw_handle_node_data(gw, n, t10 / 10.0, h10 / 10.0,
                            f->payload[4], f->payload[5], time(NULL));
        break;
    }
    case FRAME_HEARTBEAT: {
        if (c->node_id != 0) {
            n = gw_node_find(gw, c->node_id);
            if (n != NULL) {
                n->last_seen = time(NULL);
                n->online = 1;
            }
        }
        break;
    }
    case FRAME_ACK: {
        if (f->payload_len >= PROTO_ACK_PAYLOAD_LEN) {
            log_info("节点 %u 应答: 帧类型=0x%02X 结果=%u",
                     (unsigned)f->dev_id, f->payload[0], f->payload[1]);
        }
        break;
    }
    case FRAME_CONTROL:
        log_warn("节点 %u 不应发送控制帧", (unsigned)f->dev_id);
        break;
    default:
        log_warn("未知帧类型 0x%02X (节点 %u)", f->type, (unsigned)f->dev_id);
        break;
    }
}

int gw_send_control(gw_server_t *gw, uint16_t id, uint8_t actuator, uint8_t value)
{
    gw_node_t *n;
    gw_client_t *c;
    uint8_t frame[16];
    size_t len;

    n = gw_node_find(gw, id);
    if (n == NULL || !n->online || n->fd < 0) {
        log_warn("控制失败：节点 %u 不在线", (unsigned)id);
        return -1;
    }
    c = find_client_by_fd(gw, n->fd);
    if (c == NULL || !c->used) {
        log_warn("控制失败：找不到节点 %u 的连接", (unsigned)id);
        return -1;
    }

    len = proto_build_control(frame, id, actuator, value);
    gw_queue_write(c, frame, len);
    {
        struct epoll_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
        ev.data.ptr = c;
        epoll_ctl(gw->epoll_fd, EPOLL_CTL_MOD, c->fd, &ev);
    }
    gw->tx_frames++;
    gw->controls++;
    storage_add_command(time(NULL), id, actuator_name(actuator), value ? 1 : 0, "sent");
    log_info("下发控制: 节点 %u %s %s", (unsigned)id,
             actuator_name(actuator), value ? "开" : "关");
    return 0;
}

void gw_check_timeouts(gw_server_t *gw, time_t now)
{
    int i;

    for (i = 0; i < GW_MAX_NODES; i++) {
        gw_node_t *n = &gw->nodes[i];
        gw_client_t *c;

        if (!n->used || !n->online)
            continue;
        if (now - n->last_seen <= gw->cfg.heartbeat_timeout)
            continue;

        if (n->fd >= 0) {
            c = find_client_by_fd(gw, n->fd);
            if (c != NULL) {
                gw_close_client(gw, c, "心跳超时");
                continue;
            }
            n->fd = -1;
        }
        gw_node_mark_offline(gw, n, "心跳超时");
    }
}

static void handle_timer(gw_server_t *gw)
{
    uint64_t expirations;
    time_t now;

    if (read(gw->timer_fd, &expirations, sizeof(expirations)) < 0 &&
        errno != EAGAIN) {
        log_error("读取 timerfd 失败: %s", strerror(errno));
        return;
    }

    now = time(NULL);
    gw_check_timeouts(gw, now);

    if (now - gw->last_discovery >= gw->cfg.discovery_interval) {
        discovery_send(gw);
        gw->last_discovery = now;
    }
}

static void handle_events(gw_server_t *gw, struct epoll_event *evs, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        void *ptr = evs[i].data.ptr;
        uint32_t events = evs[i].events;
        gw_client_t *c;

        if (ptr == &gw->tcp_fd || ptr == &gw->http_fd) {
            int fd = (ptr == &gw->tcp_fd) ? gw->tcp_fd : gw->http_fd;
            int kind = (ptr == &gw->tcp_fd) ? CLIENT_NODE : CLIENT_HTTP;

            for (;;) {
                struct sockaddr_in addr;
                socklen_t alen = sizeof(addr);
                char ip[GW_IP_LEN];
                int cfd = accept(fd, (struct sockaddr *)&addr, &alen);

                if (cfd < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK)
                        log_warn("accept 失败: %s", strerror(errno));
                    break;
                }
                set_nonblock(cfd);
                inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
                if (net_add_client(gw, cfd, kind, ip) < 0) {
                    close(cfd);
                    log_warn("客户端表已满，拒绝 %s", ip);
                }
            }
            continue;
        }
        if (ptr == &gw->udp_fd) {
            discovery_handle_readable(gw);
            continue;
        }
        if (ptr == &gw->timer_fd) {
            handle_timer(gw);
            continue;
        }
        if (gw->stdin_added && ptr == &gw->stdin_fd) {
            console_handle_readable(gw);
            continue;
        }

        c = (gw_client_t *)ptr;
        if (c == NULL || !c->used)
            continue;

        if (events & EPOLLIN) {
            if (c->kind == CLIENT_NODE)
                net_handle_node_readable(gw, c);
            else
                net_handle_http_readable(gw, c);
        }
        if (!c->used)
            continue;

        if (events & EPOLLOUT)
            net_handle_writable(gw, c);
        if (!c->used)
            continue;

        if (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP))
            gw_close_client(gw, c, "对端关闭");
    }
}

int gw_init(gw_server_t *gw, const gw_config_t *cfg)
{
    struct itimerspec its;

    memset(gw, 0, sizeof(*gw));
    gw->cfg = *cfg;
    gw->epoll_fd = -1;
    gw->tcp_fd = gw->http_fd = gw->udp_fd = gw->timer_fd = gw->stdin_fd = -1;
    gw->started_at = time(NULL);

    if (ensure_parent_dir(gw->cfg.db_path) != 0)
        log_warn("无法创建数据库目录: %s", gw->cfg.db_path);
    if (storage_open(gw->cfg.db_path, &gw->cfg) != 0)
        return -1;

    gw->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (gw->epoll_fd < 0) {
        log_error("epoll_create1 失败: %s", strerror(errno));
        return -1;
    }

    gw->tcp_fd = net_create_listener(gw->cfg.tcp_port);
    if (gw->tcp_fd < 0)
        return -1;
    gw->http_fd = net_create_listener(gw->cfg.http_port);
    if (gw->http_fd < 0)
        return -1;

    if (epoll_add_fd(gw, gw->tcp_fd, EPOLLIN, &gw->tcp_fd) < 0 ||
        epoll_add_fd(gw, gw->http_fd, EPOLLIN, &gw->http_fd) < 0) {
        log_error("注册监听 fd 到 epoll 失败: %s", strerror(errno));
        return -1;
    }

    if (discovery_init(gw) < 0)
        return -1;
    if (epoll_add_fd(gw, gw->udp_fd, EPOLLIN, &gw->udp_fd) < 0) {
        log_error("注册 UDP fd 到 epoll 失败: %s", strerror(errno));
        return -1;
    }

    gw->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (gw->timer_fd < 0) {
        log_error("timerfd_create 失败: %s", strerror(errno));
        return -1;
    }
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = 1;
    its.it_interval.tv_sec = 1;
    if (timerfd_settime(gw->timer_fd, 0, &its, NULL) < 0) {
        log_error("timerfd_settime 失败: %s", strerror(errno));
        return -1;
    }
    if (epoll_add_fd(gw, gw->timer_fd, EPOLLIN, &gw->timer_fd) < 0) {
        log_error("注册 timerfd 失败: %s", strerror(errno));
        return -1;
    }

    storage_load_nodes(gw);
    console_init(gw);

    log_info("网关已启动: TCP %d / HTTP %d / 发现 %d->%d",
             gw->cfg.tcp_port, gw->cfg.http_port,
             gw->cfg.udp_local_port, gw->cfg.udp_target_port);
    gw->last_discovery = time(NULL) - gw->cfg.discovery_interval + 2;
    return 0;
}

int gw_run(gw_server_t *gw)
{
    struct epoll_event evs[64];

    while (!g_stop) {
        int n = epoll_wait(gw->epoll_fd, evs, (int)(sizeof(evs) / sizeof(evs[0])), 1000);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            log_error("epoll_wait 失败: %s", strerror(errno));
            return -1;
        }
        if (n > 0)
            handle_events(gw, evs, n);
    }
    log_info("收到退出信号，正在停止网关...");
    return 0;
}

void gw_shutdown(gw_server_t *gw)
{
    int i;

    for (i = 0; i < GW_MAX_CLIENTS; i++) {
        if (gw->clients[i].used) {
            epoll_ctl(gw->epoll_fd, EPOLL_CTL_DEL, gw->clients[i].fd, NULL);
            close(gw->clients[i].fd);
            gw->clients[i].used = 0;
        }
    }
    if (gw->tcp_fd >= 0)
        close(gw->tcp_fd);
    if (gw->http_fd >= 0)
        close(gw->http_fd);
    if (gw->timer_fd >= 0)
        close(gw->timer_fd);
    discovery_shutdown(gw);
    if (gw->epoll_fd >= 0)
        close(gw->epoll_fd);
    storage_close();
    log_info("网关已停止");
}
