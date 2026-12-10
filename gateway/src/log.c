/* log.c - 带时间戳的简单日志 */
#include "gw.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/time.h>

static int g_log_level = LOG_LEVEL_INFO;

void log_set_level(int level)
{
    g_log_level = level;
}

void format_ts(time_t t, char *buf, size_t n)
{
    struct tm tm_buf;

    if (localtime_r(&t, &tm_buf) == NULL) {
        snprintf(buf, n, "-");
        return;
    }
    strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tm_buf);
}

void log_msg(int level, const char *fmt, ...)
{
    static const char *names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    char ts[32];
    va_list ap;

    if (level < g_log_level)
        return;

    format_ts(time(NULL), ts, sizeof(ts));
    fprintf(stdout, "[%s] [%s] ", ts,
            (level >= 0 && level <= 3) ? names[level] : "LOG");
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

long now_sec(void)
{
    return (long)time(NULL);
}

void set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int ensure_parent_dir(const char *path)
{
    char tmp[512];
    char *p;
    size_t len;

    len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return -1;
    memcpy(tmp, path, len + 1);

    p = strrchr(tmp, '/');
    if (p == NULL)
        return 0;
    *p = '\0';

    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}
