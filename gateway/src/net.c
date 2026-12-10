/* net.c - TCP/HTTP 监听、连接收发与 HTTP 请求拆包 */
#include "gw.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>

int net_create_listener(int port)
{
    int fd;
    int on = 1;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_error("socket 失败: %s", strerror(errno));
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    set_nonblock(fd);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_error("bind 端口 %d 失败: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 128) < 0) {
        log_error("listen 端口 %d 失败: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void set_client_events(gw_server_t *gw, gw_client_t *c, uint32_t events)
{
    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = c;
    epoll_ctl(gw->epoll_fd, EPOLL_CTL_MOD, c->fd, &ev);
}

int net_add_client(gw_server_t *gw, int fd, int kind, const char *ip)
{
    int i;
    gw_client_t *c = NULL;
    struct epoll_event ev;

    for (i = 0; i < GW_MAX_CLIENTS; i++) {
        if (!gw->clients[i].used) {
            c = &gw->clients[i];
            break;
        }
    }
    if (c == NULL)
        return -1;

    memset(c, 0, sizeof(*c));
    c->used = 1;
    c->fd = fd;
    c->kind = kind;
    c->node_id = 0;
    c->connected_at = time(NULL);
    snprintf(c->ip, sizeof(c->ip), "%s", ip);

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.ptr = c;
    if (epoll_ctl(gw->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        log_error("加入 epoll 失败: %s", strerror(errno));
        c->used = 0;
        c->fd = -1;
        return -1;
    }
    log_debug("新连接 %s fd=%d (%s)", ip, fd,
              kind == CLIENT_NODE ? "节点" : "HTTP");
    return 0;
}

void net_handle_node_readable(gw_server_t *gw, gw_client_t *c)
{
    for (;;) {
        ssize_t n;

        if (c->rxlen >= sizeof(c->rx)) {
            log_warn("节点 %s 接收缓冲区溢出，关闭连接", c->ip);
            gw_close_client(gw, c, "接收缓冲区溢出");
            return;
        }
        n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - c->rxlen, 0);
        if (n > 0) {
            c->rxlen += (size_t)n;
        } else if (n == 0) {
            gw_close_client(gw, c, "节点主动断开");
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            log_warn("recv 失败 %s: %s", c->ip, strerror(errno));
            gw_close_client(gw, c, "recv 错误");
            return;
        }
    }

    while (c->rxlen > 0) {
        proto_frame_t f;
        size_t consumed = 0;
        int r = proto_parse(c->rx, c->rxlen, &f, &consumed);

        if (r == 0)
            break;
        if (r < 0) {
            if (consumed > 0) {
                log_debug("丢弃 %zu 字节非法数据 (%s)", consumed, c->ip);
                memmove(c->rx, c->rx + consumed, c->rxlen - consumed);
                c->rxlen -= consumed;
            }
            continue;
        }

        gw_handle_node_frame(gw, c, &f);
        if (!c->used)
            return;
        memmove(c->rx, c->rx + consumed, c->rxlen - consumed);
        c->rxlen -= consumed;
    }
}

static const char *find_bytes(const char *buf, size_t len, const char *needle)
{
    size_t nlen = strlen(needle);
    size_t i;

    if (nlen == 0 || len < nlen)
        return NULL;
    for (i = 0; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0)
            return buf + i;
    }
    return NULL;
}

static int content_length(const char *header)
{
    const char *p = header;

    while (*p) {
        const char *eol = strstr(p, "\r\n");

        if (strncasecmp(p, "Content-Length:", 15) == 0) {
            long v = strtol(p + 15, NULL, 10);
            if (v < 0 || v > 65536)
                return -1;
            return (int)v;
        }
        if (eol == NULL)
            break;
        p = eol + 2;
    }
    return 0;
}

void net_handle_http_readable(gw_server_t *gw, gw_client_t *c)
{
    for (;;) {
        ssize_t n;

        if (c->rxlen >= sizeof(c->rx)) {
            log_warn("HTTP 请求过大，关闭连接 %s", c->ip);
            gw_close_client(gw, c, "HTTP 请求过大");
            return;
        }
        n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - c->rxlen, 0);
        if (n > 0) {
            c->rxlen += (size_t)n;
        } else if (n == 0) {
            gw_close_client(gw, c, "HTTP 对端关闭");
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            gw_close_client(gw, c, "HTTP recv 错误");
            return;
        }
    }

    {
        char *hdr_end = (char *)find_bytes((const char *)c->rx, c->rxlen, "\r\n\r\n");
        size_t header_len;
        size_t body_got;
        int clen;
        char header[4096];
        char method[16];
        char target[1024];
        char path[512];
        char query[512];
        char *body;
        char *qmark;
        int parsed;

        if (hdr_end == NULL) {
            if (c->rxlen > 4096) {
                log_warn("HTTP 请求头过长 %s", c->ip);
                gw_close_client(gw, c, "HTTP 头过长");
            }
            return;
        }

        header_len = (size_t)(hdr_end - (char *)c->rx) + 4;
        if (header_len >= sizeof(header)) {
            gw_close_client(gw, c, "HTTP 头过长");
            return;
        }
        memcpy(header, c->rx, header_len);
        header[header_len] = '\0';

        clen = content_length(header);
        if (clen < 0) {
            static const char resp[] =
                "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            gw_queue_write(c, resp, sizeof(resp) - 1);
            c->close_after_flush = 1;
            set_client_events(gw, c, EPOLLOUT);
            return;
        }
        body_got = c->rxlen - header_len;
        if (body_got < (size_t)clen) {
            if (c->rxlen >= sizeof(c->rx)) {
                gw_close_client(gw, c, "HTTP 请求体过大");
            }
            return;
        }

        memset(method, 0, sizeof(method));
        memset(target, 0, sizeof(target));
        parsed = sscanf(header, "%15s %1023s", method, target);
        if (parsed != 2) {
            static const char resp[] =
                "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            gw_queue_write(c, resp, sizeof(resp) - 1);
            c->close_after_flush = 1;
            set_client_events(gw, c, EPOLLOUT);
            return;
        }

        qmark = strchr(target, '?');
        if (qmark != NULL) {
            *qmark = '\0';
            snprintf(query, sizeof(query), "%s", qmark + 1);
        } else {
            query[0] = '\0';
        }
        snprintf(path, sizeof(path), "%s", target);

        body = malloc((size_t)clen + 1);
        if (body == NULL) {
            gw_close_client(gw, c, "内存不足");
            return;
        }
        memcpy(body, c->rx + header_len, (size_t)clen);
        body[clen] = '\0';

        c->rxlen = 0;
        http_handle_request(gw, c, method, path, query, body, (size_t)clen);
        free(body);

        if (!c->used)
            return;
        c->close_after_flush = 1;
        set_client_events(gw, c, EPOLLOUT);
    }
}

void net_handle_writable(gw_server_t *gw, gw_client_t *c)
{
    while (c->txoff < c->txlen) {
        ssize_t n = send(c->fd, c->tx + c->txoff, c->txlen - c->txoff, MSG_NOSIGNAL);

        if (n > 0) {
            c->txoff += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            gw_close_client(gw, c, "send 失败");
            return;
        }
    }

    c->txlen = 0;
    c->txoff = 0;
    if (c->close_after_flush) {
        gw_close_client(gw, c, "响应完成");
        return;
    }
    set_client_events(gw, c, EPOLLIN | EPOLLRDHUP);
}
