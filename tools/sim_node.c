/*
 * sim_node.c - ESP8266 模拟节点
 *
 * 在没有硬件时模拟多个节点：UDP 响应 DISCOVER、TCP 注册/上报/心跳、
 * 接收 CONTROL 命令并回复 ACK。用于网关联调与课堂演示。
 *
 * 示例：
 *   ./build/sim_node -n 3 -g 127.0.0.1 -T 35
 */
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_SIM_NODES 16

typedef struct {
    uint16_t id;
    double temp;
    double hum;
    int relay;
    int led;
    int fixed_temp; /* <0 表示随机游走 */
    unsigned int seed;
} sim_node_t;

static const char *g_gateway_ip = "127.0.0.1";
static int g_gateway_port = 9000;
static int g_udp_port = 5000;
static int g_gw_udp_port = 5001;
static const char *g_advertise_ip = "127.0.0.1";
static sim_node_t g_nodes[MAX_SIM_NODES];
static int g_node_count = 3;

static void on_signal(int sig)
{
    (void)sig;
    printf("\n模拟节点退出\n");
    exit(0);
}

static int send_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static int connect_gateway(void)
{
    int fd;
    struct sockaddr_in addr;
    struct timeval tv;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)g_gateway_port);
    if (inet_pton(AF_INET, g_gateway_ip, &addr.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_register(int fd, sim_node_t *s)
{
    uint8_t mac[6];
    uint8_t frame[32];
    size_t len;

    mac[0] = 0x02;
    mac[1] = 0x00;
    mac[2] = 0x00;
    mac[3] = 0x00;
    mac[4] = 0x00;
    mac[5] = (uint8_t)(s->id & 0xFF);
    len = proto_build_register(frame, s->id, mac, 1, 0);
    return send_all(fd, frame, len);
}

static int send_data(int fd, sim_node_t *s)
{
    uint8_t frame[32];
    size_t len;
    int16_t t10 = (int16_t)(s->temp * 10.0);
    int16_t h10 = (int16_t)(s->hum * 10.0);

    len = proto_build_data(frame, s->id, t10, h10,
                           (uint8_t)s->relay, (uint8_t)s->led);
    return send_all(fd, frame, len);
}

static int send_heartbeat(int fd, sim_node_t *s)
{
    uint8_t frame[16];
    size_t len = proto_build_heartbeat(frame, s->id);

    return send_all(fd, frame, len);
}

static void update_sim_values(sim_node_t *s)
{
    double base = s->fixed_temp >= 0 ? (double)s->fixed_temp : 24.0 + s->id * 1.3;

    s->temp = base + ((double)(rand_r(&s->seed) % 21) - 10.0) / 10.0;
    if (s->fixed_temp < 0)
        s->hum = 48.0 + s->id * 3.0 + (double)(rand_r(&s->seed) % 61) / 10.0;
    else
        s->hum = 58.0 + (double)(rand_r(&s->seed) % 41) / 10.0;
    if (s->hum > 95.0)
        s->hum = 95.0;
}

static void handle_frame(int fd, sim_node_t *s, const proto_frame_t *f)
{
    if (f->type == FRAME_CONTROL && f->payload_len >= PROTO_CONTROL_PAYLOAD_LEN) {
        uint8_t actuator = f->payload[0];
        uint8_t value = f->payload[1] ? 1 : 0;
        uint8_t ack[16];
        size_t ack_len;

        if (actuator == ACTUATOR_FAN)
            s->relay = value;
        else if (actuator == ACTUATOR_LIGHT)
            s->led = value;
        printf("[节点 %u] 收到控制: %s %s\n", (unsigned)s->id,
               actuator == ACTUATOR_FAN ? "fan" : "light", value ? "on" : "off");
        fflush(stdout);

        ack_len = proto_build_ack(ack, s->id, FRAME_CONTROL, 0);
        send_all(fd, ack, ack_len);
    }
}

static void *node_thread(void *arg)
{
    sim_node_t *s = (sim_node_t *)arg;
    int fd = -1;
    time_t last_connect = 0;
    time_t last_hb = 0;
    time_t last_data = 0;
    uint8_t rx[1024];
    size_t rxlen = 0;

    s->seed = (unsigned int)(time(NULL) ^ (s->id * 7919u));
    s->relay = 0;
    s->led = 1;

    for (;;) {
        time_t now;

        if (fd < 0) {
            if (time(NULL) - last_connect < 3) {
                usleep(300000);
                continue;
            }
            last_connect = time(NULL);
            fd = connect_gateway();
            if (fd < 0) {
                fprintf(stderr, "[节点 %u] 连接网关失败，稍后重试\n", (unsigned)s->id);
                continue;
            }
            if (send_register(fd, s) != 0) {
                close(fd);
                fd = -1;
                continue;
            }
            printf("[节点 %u] 已连接网关 %s:%d\n", (unsigned)s->id,
                   g_gateway_ip, g_gateway_port);
            fflush(stdout);
            rxlen = 0;
            last_hb = time(NULL);
            last_data = time(NULL) - 4;
        }

        {
            struct timeval tv;
            fd_set rfds;
            int rc;

            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            rc = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (rc > 0 && FD_ISSET(fd, &rfds)) {
                ssize_t n = recv(fd, rx + rxlen, sizeof(rx) - rxlen, MSG_DONTWAIT);

                if (n > 0) {
                    rxlen += (size_t)n;
                    while (rxlen > 0) {
                        proto_frame_t f;
                        size_t consumed = 0;
                        int r = proto_parse(rx, rxlen, &f, &consumed);

                        if (r == 0)
                            break;
                        if (r < 0) {
                            if (consumed > 0) {
                                memmove(rx, rx + consumed, rxlen - consumed);
                                rxlen -= consumed;
                            }
                            continue;
                        }
                        handle_frame(fd, s, &f);
                        memmove(rx, rx + consumed, rxlen - consumed);
                        rxlen -= consumed;
                    }
                } else if (n == 0) {
                    printf("[节点 %u] 网关关闭连接\n", (unsigned)s->id);
                    close(fd);
                    fd = -1;
                    continue;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK &&
                           errno != EINTR) {
                    close(fd);
                    fd = -1;
                    continue;
                }
            }
        }

        now = time(NULL);
        if (now - last_hb >= 3) {
            if (send_heartbeat(fd, s) != 0) {
                close(fd);
                fd = -1;
                continue;
            }
            last_hb = now;
        }
        if (now - last_data >= 5) {
            update_sim_values(s);
            if (send_data(fd, s) != 0) {
                close(fd);
                fd = -1;
                continue;
            }
            printf("[节点 %u] 上报 %.1f°C %.1f%%\n",
                   (unsigned)s->id, s->temp, s->hum);
            fflush(stdout);
            last_data = now;
        }
    }
    return NULL;
}

static void send_here(int udp_fd, const struct sockaddr_in *dst, int gateway_mode)
{
    char msg[160];
    int i;

    for (i = 0; i < g_node_count; i++) {
        int n = snprintf(msg, sizeof(msg),
                         "HERE id=%u ip=%s mac=02:00:00:00:00:%02X fw=1.0",
                         (unsigned)g_nodes[i].id, g_advertise_ip,
                         (unsigned)(g_nodes[i].id & 0xFF));
        if (sendto(udp_fd, msg, (size_t)n, 0,
                   (const struct sockaddr *)dst, sizeof(*dst)) < 0) {
            if (gateway_mode)
                fprintf(stderr, "发送 HERE 失败: %s\n", strerror(errno));
        }
    }
}

int main(int argc, char **argv)
{
    pthread_t threads[MAX_SIM_NODES];
    int udp_fd;
    int on = 1;
    int opt;
    int base_id = 1;
    int fixed_temp = -1;
    struct sockaddr_in bind_addr;
    time_t last_announce = 0;

    while ((opt = getopt(argc, argv, "n:i:g:p:u:b:a:T:h")) != -1) {
        switch (opt) {
        case 'n': g_node_count = atoi(optarg); break;
        case 'i': base_id = atoi(optarg); break;
        case 'g': g_gateway_ip = optarg; break;
        case 'p': g_gateway_port = atoi(optarg); break;
        case 'u': g_udp_port = atoi(optarg); break;
        case 'b': g_gw_udp_port = atoi(optarg); break;
        case 'a': g_advertise_ip = optarg; break;
        case 'T': fixed_temp = atoi(optarg); break;
        case 'h':
        default:
            printf("用法: %s [-n 节点数] [-i 起始ID] [-g 网关IP] [-p TCP端口]\n"
                   "          [-u 本地UDP端口] [-b 网关发现端口] [-a 宣告IP]\n"
                   "          [-T 最后一个节点固定温度]\n", argv[0]);
            return opt == 'h' ? 0 : 1;
        }
    }

    if (g_node_count < 1 || g_node_count > MAX_SIM_NODES) {
        fprintf(stderr, "节点数必须在 1~%d 之间\n", MAX_SIM_NODES);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    memset(g_nodes, 0, sizeof(g_nodes));
    for (int i = 0; i < g_node_count; i++) {
        g_nodes[i].id = (uint16_t)(base_id + i);
        g_nodes[i].fixed_temp = (i == g_node_count - 1) ? fixed_temp : -1;
    }

    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) {
        perror("socket");
        return 1;
    }
    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(udp_fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons((uint16_t)g_udp_port);
    if (bind(udp_fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        fprintf(stderr, "UDP 绑定 %d 失败: %s\n", g_udp_port, strerror(errno));
        close(udp_fd);
        return 1;
    }

    printf("模拟节点启动: %d 个节点 (ID %d~%d), 网关 %s:%d, UDP %d\n",
           g_node_count, base_id, base_id + g_node_count - 1,
           g_gateway_ip, g_gateway_port, g_udp_port);
    if (fixed_temp >= 0)
        printf("节点 %d 固定温度 %d°C（用于触发告警）\n",
               base_id + g_node_count - 1, fixed_temp);
    fflush(stdout);

    for (int i = 0; i < g_node_count; i++) {
        if (pthread_create(&threads[i], NULL, node_thread, &g_nodes[i]) != 0) {
            fprintf(stderr, "创建节点线程失败\n");
            return 1;
        }
        pthread_detach(threads[i]);
    }

    for (;;) {
        uint8_t buf[512];
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n;

        {
            struct timeval tv;

            tv.tv_sec = 1;
            tv.tv_usec = 0;
            setsockopt(udp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        n = recvfrom(udp_fd, buf, sizeof(buf) - 1, 0,
                     (struct sockaddr *)&src, &slen);
        if (n > 0) {
            buf[n] = '\0';
            if (strncmp((char *)buf, "DISCOVER", 8) == 0)
                send_here(udp_fd, &src, 0);
        }

        if (time(NULL) - last_announce >= 30) {
            struct sockaddr_in dst;

            memset(&dst, 0, sizeof(dst));
            dst.sin_family = AF_INET;
            dst.sin_port = htons((uint16_t)g_gw_udp_port);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            send_here(udp_fd, &dst, 1);
            last_announce = time(NULL);
        }
    }
    return 0;
}
