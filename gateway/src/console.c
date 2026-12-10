/* console.c - 把标准输入加入 epoll，提供命令行运维入口 */
#include "gw.h"

#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/epoll.h>

static char g_line[1024];
static size_t g_line_len = 0;

static void print_help(void)
{
    printf(
        "\n可用命令:\n"
        "  list                              列出所有节点\n"
        "  discover                          立即发送 UDP 发现广播\n"
        "  send <id> <fan|light> <on|off>    下发控制命令\n"
        "  history <id> [条数]               查看历史数据(默认 10 条)\n"
        "  events [条数]                     查看告警事件(默认 10 条)\n"
        "  set <temp_high|temp_low|hum_high|hum_low> <值>  修改阈值\n"
        "  net                               查看网关运行统计\n"
        "  quit                              退出\n\n");
    fflush(stdout);
}

static void cmd_list(gw_server_t *gw)
{
    int i;
    int shown = 0;

    printf("\n%-4s %-12s %-6s %-16s %-18s %-9s %-9s\n",
           "ID", "名称", "状态", "IP", "MAC", "温度", "湿度");
    for (i = 0; i < GW_MAX_NODES; i++) {
        gw_node_t *n = &gw->nodes[i];
        char t[16];
        char h[16];

        if (!n->used)
            continue;
        if (n->has_data) {
            snprintf(t, sizeof(t), "%.1fC", n->temp);
            snprintf(h, sizeof(h), "%.1f%%", n->hum);
        } else {
            snprintf(t, sizeof(t), "-");
            snprintf(h, sizeof(h), "-");
        }
        printf("%-4u %-12s %-6s %-16s %-18s %-9s %-9s",
               (unsigned)n->id, n->name,
               n->online ? "在线" : "离线",
               n->ip[0] ? n->ip : "-",
               n->mac[0] ? n->mac : "-", t, h);
        if (n->alarms) {
            unsigned bit;

            printf(" 告警:");
            for (bit = ALARM_TEMP_HIGH; bit <= ALARM_HUM_LOW; bit <<= 1) {
                if (n->alarms & bit)
                    printf(" %s", gw_alarm_name(bit));
            }
        }
        printf("\n");
        shown++;
    }
    if (shown == 0)
        printf("(暂无节点，请执行 discover 或等待节点接入)\n");
    printf("\n");
    fflush(stdout);
}

static void cmd_history(uint16_t id, int limit)
{
    char *buf = malloc(32768);

    if (buf == NULL)
        return;
    if (storage_query_readings(id, limit, buf, 32768) < 0)
        printf("查询历史失败\n");
    else
        printf("节点 %u 历史数据: %s\n", (unsigned)id, buf);
    free(buf);
    fflush(stdout);
}

static void cmd_events(int limit)
{
    char *buf = malloc(32768);

    if (buf == NULL)
        return;
    if (storage_query_events(limit, buf, 32768) < 0)
        printf("查询事件失败\n");
    else
        printf("最近告警事件: %s\n", buf);
    free(buf);
    fflush(stdout);
}

static void cmd_send(gw_server_t *gw, uint16_t id, const char *act, const char *val)
{
    uint8_t actuator;
    uint8_t value;

    if (strcasecmp(act, "fan") == 0)
        actuator = ACTUATOR_FAN;
    else if (strcasecmp(act, "light") == 0)
        actuator = ACTUATOR_LIGHT;
    else {
        printf("执行器必须是 fan 或 light\n");
        return;
    }
    if (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0)
        value = 1;
    else if (strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0)
        value = 0;
    else {
        printf("状态必须是 on/off 或 1/0\n");
        return;
    }
    if (gw_send_control(gw, id, actuator, value) == 0)
        printf("已下发: 节点 %u %s %s\n", (unsigned)id, act, value ? "开" : "关");
    else
        printf("下发失败: 节点 %u 不在线\n", (unsigned)id);
    fflush(stdout);
}

static void cmd_set(gw_server_t *gw, const char *key, double value)
{
    double th = gw->cfg.temp_high;
    double tl = gw->cfg.temp_low;
    double hh = gw->cfg.hum_high;
    double hl = gw->cfg.hum_low;

    if (strcmp(key, "temp_high") == 0 && value > -40 && value <= 80)
        th = value;
    else if (strcmp(key, "temp_low") == 0 && value >= -40 && value < 80)
        tl = value;
    else if (strcmp(key, "hum_high") == 0 && value > 0 && value <= 100)
        hh = value;
    else if (strcmp(key, "hum_low") == 0 && value >= 0 && value < 100)
        hl = value;
    else {
        printf("阈值键或数值非法\n");
        return;
    }
    if (tl >= th || hl >= hh) {
        printf("下限必须小于上限\n");
        return;
    }
    gw->cfg.temp_high = th;
    gw->cfg.temp_low = tl;
    gw->cfg.hum_high = hh;
    gw->cfg.hum_low = hl;
    storage_set_setting(key, value);
    printf("阈值已更新: 温度 %.1f~%.1f°C, 湿度 %.1f~%.1f%%\n",
           gw->cfg.temp_low, gw->cfg.temp_high, gw->cfg.hum_low, gw->cfg.hum_high);
    fflush(stdout);
}

static int count_online(gw_server_t *gw)
{
    int i;
    int n = 0;

    for (i = 0; i < GW_MAX_NODES; i++) {
        if (gw->nodes[i].used && gw->nodes[i].online)
            n++;
    }
    return n;
}

void console_handle_line(gw_server_t *gw, char *line)
{
    char cmd[32];
    char a[64];
    char b[64];
    char c[64];
    int fields;

    fields = sscanf(line, "%31s %63s %63s %63s", cmd, a, b, c);
    if (fields <= 0)
        return;

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        print_help();
    } else if (strcmp(cmd, "list") == 0) {
        cmd_list(gw);
    } else if (strcmp(cmd, "discover") == 0) {
        int sent = discovery_send(gw);
        printf("已向 %d 个地址发送 DISCOVER\n", sent);
        fflush(stdout);
    } else if (strcmp(cmd, "send") == 0) {
        if (fields < 4) {
            printf("用法: send <id> <fan|light> <on|off>\n");
        } else {
            cmd_send(gw, (uint16_t)atoi(a), b, c);
        }
    } else if (strcmp(cmd, "history") == 0) {
        int limit = (fields >= 3) ? atoi(b) : 10;

        if (fields < 2)
            printf("用法: history <id> [条数]\n");
        else
            cmd_history((uint16_t)atoi(a), limit > 0 ? limit : 10);
    } else if (strcmp(cmd, "events") == 0) {
        int limit = (fields >= 2) ? atoi(a) : 10;

        cmd_events(limit > 0 ? limit : 10);
    } else if (strcmp(cmd, "set") == 0) {
        if (fields < 3)
            printf("用法: set <temp_high|temp_low|hum_high|hum_low> <值>\n");
        else
            cmd_set(gw, a, atof(b));
    } else if (strcmp(cmd, "net") == 0) {
        printf("运行 %lds, 在线 %d, 收帧 %lu, 发帧 %lu, 控制 %lu\n",
               (long)(time(NULL) - gw->started_at), count_online(gw),
               gw->rx_frames, gw->tx_frames, gw->controls);
        fflush(stdout);
    } else if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
        gw_request_stop();
    } else {
        printf("未知命令: %s (输入 help 查看帮助)\n", cmd);
        fflush(stdout);
    }
}

static void remove_stdin(gw_server_t *gw)
{
    if (!gw->stdin_added)
        return;
    epoll_ctl(gw->epoll_fd, EPOLL_CTL_DEL, gw->stdin_fd, NULL);
    gw->stdin_added = 0;
    log_info("标准输入已关闭，控制台停用");
}

int console_init(gw_server_t *gw)
{
    struct epoll_event ev;

    gw->stdin_fd = STDIN_FILENO;
    gw->stdin_added = 0;

    if (fcntl(gw->stdin_fd, F_GETFD) < 0)
        return 0;
    set_nonblock(gw->stdin_fd);

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = &gw->stdin_fd;
    if (epoll_ctl(gw->epoll_fd, EPOLL_CTL_ADD, gw->stdin_fd, &ev) < 0) {
        log_debug("标准输入无法加入 epoll: %s", strerror(errno));
        return 0;
    }
    gw->stdin_added = 1;
    log_info("控制台就绪: 输入 help 查看命令");
    return 0;
}

void console_handle_readable(gw_server_t *gw)
{
    char buf[256];

    for (;;) {
        ssize_t n = read(gw->stdin_fd, buf, sizeof(buf));
        ssize_t i;

        if (n > 0) {
            for (i = 0; i < n; i++) {
                char ch = buf[i];

                if (ch == '\n') {
                    g_line[g_line_len] = '\0';
                    console_handle_line(gw, g_line);
                    g_line_len = 0;
                } else if (ch != '\r') {
                    if (g_line_len + 1 < sizeof(g_line))
                        g_line[g_line_len++] = ch;
                }
            }
        } else if (n == 0) {
            remove_stdin(gw);
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            remove_stdin(gw);
            return;
        }
    }
}
