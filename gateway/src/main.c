/* main.c - 程序入口 */
#include "gw.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>

static void on_signal(int sig)
{
    (void)sig;
    gw_request_stop();
}

static void usage(const char *prog)
{
    printf("用法: %s [-c 配置文件] [-v]\n", prog);
    printf("  -c  配置文件路径，默认 config/gateway.conf\n");
    printf("  -v  输出调试日志\n");
    printf("  -h  显示帮助\n");
}

int main(int argc, char **argv)
{
    const char *config_path = "config/gateway.conf";
    gw_config_t cfg;
    gw_server_t *gw;
    int opt;
    int rc;

    while ((opt = getopt(argc, argv, "c:vh")) != -1) {
        switch (opt) {
        case 'c':
            config_path = optarg;
            break;
        case 'v':
            log_set_level(LOG_LEVEL_DEBUG);
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    config_defaults(&cfg);
    if (config_load(&cfg, config_path) != 0)
        return 1;
    config_print(&cfg);

    gw = calloc(1, sizeof(*gw));
    if (gw == NULL) {
        log_error("内存不足");
        return 1;
    }

    if (gw_init(gw, &cfg) != 0) {
        log_error("网关初始化失败");
        gw_shutdown(gw);
        free(gw);
        return 1;
    }

    rc = gw_run(gw);
    gw_shutdown(gw);
    free(gw);
    return rc == 0 ? 0 : 1;
}
