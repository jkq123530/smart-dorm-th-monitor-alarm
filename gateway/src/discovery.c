/* discovery.c - UDP 广播设备发现（网关侧） */
#include "gw.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>

#define DISCOVER_MSG "DISCOVER"

int discovery_init(gw_server_t *gw)
{
    int fd;
    int on = 1;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        log_error("创建 UDP socket 失败: %s", strerror(errno));
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    set_nonblock(fd);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)gw->cfg.udp_local_port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_error("UDP bind %d 失败: %s", gw->cfg.udp_local_port, strerror(errno));
        close(fd);
        return -1;
    }

    gw->udp_fd = fd;
    log_info("UDP 发现服务监听 %d，广播目标端口 %d",
             gw->cfg.udp_local_port, gw->cfg.udp_target_port);
    return 0;
}

void discovery_shutdown(gw_server_t *gw)
{
    if (gw->udp_fd >= 0) {
        close(gw->udp_fd);
        gw->udp_fd = -1;
    }
}

static int send_discover(gw_server_t *gw, const char *ip)
{
    struct sockaddr_in dst;
    ssize_t n;

    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)gw->cfg.udp_target_port);
    if (inet_pton(AF_INET, ip, &dst.sin_addr) != 1)
        return -1;

    n = sendto(gw->udp_fd, DISCOVER_MSG, strlen(DISCOVER_MSG), 0,
               (struct sockaddr *)&dst, sizeof(dst));
    if (n < 0) {
        log_debug("向 %s:%d 发送 DISCOVER 失败: %s",
                  ip, gw->cfg.udp_target_port, strerror(errno));
        return -1;
    }
    return 0;
}

static int send_subnet_broadcasts(gw_server_t *gw, char seen[][32], int seen_n)
{
    struct ifaddrs *ifa_list = NULL;
    struct ifaddrs *ifa;
    int sent = 0;

    if (getifaddrs(&ifa_list) != 0) {
        log_debug("getifaddrs 失败: %s", strerror(errno));
        return 0;
    }

    for (ifa = ifa_list; ifa != NULL; ifa = ifa->ifa_next) {
        char ip[GW_IP_LEN];
        int dup = 0;
        int i;

        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (ifa->ifa_broadaddr == NULL)
            continue;
        if (!(ifa->ifa_flags & IFF_BROADCAST) || !(ifa->ifa_flags & IFF_UP))
            continue;

        if (inet_ntop(AF_INET,
                      &((struct sockaddr_in *)ifa->ifa_broadaddr)->sin_addr,
                      ip, sizeof(ip)) == NULL)
            continue;

        for (i = 0; i < seen_n; i++) {
            if (strcmp(seen[i], ip) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup)
            continue;

        if (seen_n < 16)
            snprintf(seen[seen_n++], 32, "%s", ip);
        if (send_discover(gw, ip) == 0)
            sent++;
    }
    freeifaddrs(ifa_list);
    return sent;
}

int discovery_send(gw_server_t *gw)
{
    char seen[16][32];
    int seen_n = 0;
    int sent = 0;

    if (gw->udp_fd < 0)
        return 0;

    if (send_discover(gw, gw->cfg.udp_broadcast) == 0) {
        snprintf(seen[seen_n++], 32, "%s", gw->cfg.udp_broadcast);
        sent++;
    }

    if (gw->cfg.discovery_subnet)
        sent += send_subnet_broadcasts(gw, seen, seen_n);

    if (gw->cfg.discovery_loopback && send_discover(gw, "127.0.0.1") == 0)
        sent++;

    log_debug("已发送 DISCOVER 到 %d 个广播地址", sent);
    return sent;
}

static void update_node_from_here(gw_server_t *gw, const char *msg, const char *peer_ip)
{
    unsigned id = 0;
    char ip_field[GW_IP_LEN] = "";
    char mac[GW_MAC_LEN] = "";
    char fw[GW_FW_LEN] = "";
    int matched;
    gw_node_t *n;
    int existed;
    int changed = 0;

    matched = sscanf(msg, "HERE id=%u ip=%15s mac=%17s fw=%15s",
                     &id, ip_field, mac, fw);
    if (matched < 1 || id == 0 || id > 65535)
        return;

    existed = (gw_node_find(gw, (uint16_t)id) != NULL);
    n = gw_node_get(gw, (uint16_t)id);
    if (n == NULL)
        return;

    if (mac[0] != '\0' && strcmp(n->mac, mac) != 0) {
        snprintf(n->mac, sizeof(n->mac), "%s", mac);
        changed = 1;
    }
    if (fw[0] != '\0' && strcmp(n->fw, fw) != 0) {
        snprintf(n->fw, sizeof(n->fw), "%s", fw);
        changed = 1;
    }
    /* 已建立 TCP 连接时以 TCP 对端地址为准，避免多网卡/广播路径导致 IP 抖动 */
    if (n->fd < 0 && peer_ip[0] != '\0' && strcmp(n->ip, peer_ip) != 0) {
        snprintf(n->ip, sizeof(n->ip), "%s", peer_ip);
        changed = 1;
    }

    if (changed) {
        storage_save_node(n);
        if (!existed || !n->online) {
            log_info("设备发现: id=%u ip=%s mac=%s fw=%s",
                     (unsigned)n->id, n->ip, n->mac, n->fw);
        } else {
            log_debug("设备信息更新: id=%u ip=%s mac=%s fw=%s",
                      (unsigned)n->id, n->ip, n->mac, n->fw);
        }
    } else {
        log_debug("收到节点 %u 的 HERE 应答", (unsigned)n->id);
    }
}

void discovery_handle_readable(gw_server_t *gw)
{
    for (;;) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        char buf[512];
        char peer[GW_IP_LEN];
        ssize_t n;

        n = recvfrom(gw->udp_fd, buf, sizeof(buf) - 1, 0,
                     (struct sockaddr *)&src, &slen);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            log_debug("recvfrom 失败: %s", strerror(errno));
            break;
        }
        buf[n] = '\0';
        if (inet_ntop(AF_INET, &src.sin_addr, peer, sizeof(peer)) == NULL)
            snprintf(peer, sizeof(peer), "0.0.0.0");

        if (strncmp(buf, "HERE", 4) == 0)
            update_node_from_here(gw, buf, peer);
        else if (strncmp(buf, "DISCOVER", 8) == 0)
            log_debug("忽略来自 %s 的 DISCOVER", peer);
    }
}
