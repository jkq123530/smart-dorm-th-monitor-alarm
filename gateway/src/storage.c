/* storage.c - SQLite 持久化：设备、历史数据、告警事件、控制记录、阈值 */
#include "gw.h"

#include <errno.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <sys/stat.h>

static sqlite3 *g_db = NULL;

static int db_exec(const char *sql)
{
    char *err = NULL;

    if (sqlite3_exec(g_db, sql, NULL, NULL, &err) != SQLITE_OK) {
        log_error("SQL 执行失败: %s (%s)", sql, err ? err : "?");
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

int storage_open(const char *path, gw_config_t *cfg)
{
    static const char *schema =
        "CREATE TABLE IF NOT EXISTS devices("
        " id INTEGER PRIMARY KEY,"
        " mac TEXT DEFAULT '',"
        " fw TEXT DEFAULT '',"
        " ip TEXT DEFAULT '',"
        " name TEXT DEFAULT '',"
        " online INTEGER DEFAULT 0,"
        " last_seen INTEGER DEFAULT 0,"
        " temp REAL DEFAULT 0,"
        " hum REAL DEFAULT 0,"
        " relay INTEGER DEFAULT 0,"
        " led INTEGER DEFAULT 0);"
        "CREATE TABLE IF NOT EXISTS readings("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " device_id INTEGER NOT NULL,"
        " ts INTEGER NOT NULL,"
        " temp REAL NOT NULL,"
        " hum REAL NOT NULL,"
        " relay INTEGER DEFAULT 0,"
        " led INTEGER DEFAULT 0);"
        "CREATE INDEX IF NOT EXISTS idx_readings_dev_ts ON readings(device_id, ts);"
        "CREATE TABLE IF NOT EXISTS events("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " ts INTEGER NOT NULL,"
        " device_id INTEGER,"
        " kind TEXT NOT NULL,"
        " message TEXT NOT NULL);"
        "CREATE INDEX IF NOT EXISTS idx_events_ts ON events(ts);"
        "CREATE TABLE IF NOT EXISTS commands("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " ts INTEGER NOT NULL,"
        " device_id INTEGER,"
        " actuator TEXT,"
        " value INTEGER,"
        " result TEXT);"
        "CREATE TABLE IF NOT EXISTS settings("
        " key TEXT PRIMARY KEY,"
        " value TEXT NOT NULL);";

    if (sqlite3_open(path, &g_db) != SQLITE_OK) {
        log_error("打开数据库 %s 失败: %s", path,
                  g_db ? sqlite3_errmsg(g_db) : "?");
        if (g_db != NULL) {
            sqlite3_close(g_db);
            g_db = NULL;
        }
        return -1;
    }
    sqlite3_busy_timeout(g_db, 3000);
    db_exec("PRAGMA journal_mode=WAL;");
    db_exec("PRAGMA synchronous=NORMAL;");
    if (db_exec(schema) != 0) {
        sqlite3_close(g_db);
        g_db = NULL;
        return -1;
    }
    storage_load_settings(cfg);
    log_info("数据库就绪: %s", path);
    return 0;
}

void storage_close(void)
{
    if (g_db != NULL) {
        sqlite3_close(g_db);
        g_db = NULL;
    }
}

static int setting_double(const char *key, double *out)
{
    sqlite3_stmt *st = NULL;
    int found = 0;

    if (g_db == NULL)
        return -1;
    if (sqlite3_prepare_v2(g_db, "SELECT value FROM settings WHERE key=?1", -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *v = sqlite3_column_text(st, 0);
        if (v != NULL) {
            *out = atof((const char *)v);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found ? 0 : -1;
}

void storage_load_settings(gw_config_t *cfg)
{
    if (cfg == NULL)
        return;
    setting_double("temp_high", &cfg->temp_high);
    setting_double("temp_low", &cfg->temp_low);
    setting_double("hum_high", &cfg->hum_high);
    setting_double("hum_low", &cfg->hum_low);
}

void storage_set_setting(const char *key, double value)
{
    sqlite3_stmt *st = NULL;
    char buf[64];

    if (g_db == NULL)
        return;
    snprintf(buf, sizeof(buf), "%.2f", value);
    if (sqlite3_prepare_v2(g_db,
                           "INSERT INTO settings(key,value) VALUES(?1,?2) "
                           "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                           -1, &st, NULL) != SQLITE_OK) {
        log_error("保存设置失败: %s", sqlite3_errmsg(g_db));
        return;
    }
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, buf, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE)
        log_error("保存设置失败: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
}

void storage_load_nodes(gw_server_t *gw)
{
    sqlite3_stmt *st = NULL;
    int rc;

    if (g_db == NULL)
        return;
    rc = sqlite3_prepare_v2(g_db,
        "SELECT id,mac,fw,ip,name,temp,hum,relay,led FROM devices ORDER BY id",
        -1, &st, NULL);
    if (rc != SQLITE_OK)
        return;

    while (sqlite3_step(st) == SQLITE_ROW) {
        uint16_t id = (uint16_t)sqlite3_column_int(st, 0);
        gw_node_t *n = gw_node_get(gw, id);
        const unsigned char *s;

        if (n == NULL)
            continue;
        s = sqlite3_column_text(st, 1);
        if (s) snprintf(n->mac, sizeof(n->mac), "%s", (const char *)s);
        s = sqlite3_column_text(st, 2);
        if (s) snprintf(n->fw, sizeof(n->fw), "%s", (const char *)s);
        s = sqlite3_column_text(st, 3);
        if (s) snprintf(n->ip, sizeof(n->ip), "%s", (const char *)s);
        s = sqlite3_column_text(st, 4);
        if (s && s[0]) snprintf(n->name, sizeof(n->name), "%s", (const char *)s);
        n->temp = sqlite3_column_double(st, 5);
        n->hum = sqlite3_column_double(st, 6);
        n->relay = sqlite3_column_int(st, 7);
        n->led = sqlite3_column_int(st, 8);
        n->has_data = (n->temp != 0.0 || n->hum != 0.0);
        n->online = 0;
        n->fd = -1;
    }
    sqlite3_finalize(st);
}

void storage_save_node(const gw_node_t *n)
{
    sqlite3_stmt *st = NULL;

    if (g_db == NULL || n == NULL || !n->used)
        return;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO devices(id,mac,fw,ip,name,online,last_seen,temp,hum,relay,led)"
            " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)"
            " ON CONFLICT(id) DO UPDATE SET"
            " mac=excluded.mac, fw=excluded.fw, ip=excluded.ip,"
            " name=CASE WHEN excluded.name<>'' THEN excluded.name ELSE devices.name END,"
            " online=excluded.online, last_seen=excluded.last_seen,"
            " temp=excluded.temp, hum=excluded.hum,"
            " relay=excluded.relay, led=excluded.led",
            -1, &st, NULL) != SQLITE_OK) {
        log_error("保存设备失败: %s", sqlite3_errmsg(g_db));
        return;
    }
    sqlite3_bind_int(st, 1, n->id);
    sqlite3_bind_text(st, 2, n->mac, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, n->fw, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, n->ip, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, n->name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, n->online ? 1 : 0);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)n->last_seen);
    sqlite3_bind_double(st, 8, n->temp);
    sqlite3_bind_double(st, 9, n->hum);
    sqlite3_bind_int(st, 10, n->relay);
    sqlite3_bind_int(st, 11, n->led);
    if (sqlite3_step(st) != SQLITE_DONE)
        log_error("保存设备失败: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
}

void storage_add_reading(const gw_node_t *n, time_t ts)
{
    sqlite3_stmt *st = NULL;

    if (g_db == NULL || n == NULL)
        return;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO readings(device_id,ts,temp,hum,relay,led)"
            " VALUES(?1,?2,?3,?4,?5,?6)",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int(st, 1, n->id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
    sqlite3_bind_double(st, 3, n->temp);
    sqlite3_bind_double(st, 4, n->hum);
    sqlite3_bind_int(st, 5, n->relay);
    sqlite3_bind_int(st, 6, n->led);
    if (sqlite3_step(st) != SQLITE_DONE)
        log_error("写入历史数据失败: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
}

void storage_add_event(time_t ts, int dev_id, const char *kind, const char *msg)
{
    sqlite3_stmt *st = NULL;

    if (g_db == NULL)
        return;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO events(ts,device_id,kind,message) VALUES(?1,?2,?3,?4)",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
    sqlite3_bind_int(st, 2, dev_id);
    sqlite3_bind_text(st, 3, kind ? kind : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, msg ? msg : "", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE)
        log_error("写入事件失败: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
}

void storage_add_command(time_t ts, int dev_id, const char *actuator, int value,
                         const char *result)
{
    sqlite3_stmt *st = NULL;

    if (g_db == NULL)
        return;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO commands(ts,device_id,actuator,value,result)"
            " VALUES(?1,?2,?3,?4,?5)",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
    sqlite3_bind_int(st, 2, dev_id);
    sqlite3_bind_text(st, 3, actuator ? actuator : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, value);
    sqlite3_bind_text(st, 5, result ? result : "", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE)
        log_error("写入控制记录失败: %s", sqlite3_errmsg(g_db));
    sqlite3_finalize(st);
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

static int append_json_string(char *out, size_t outsz, size_t *used,
                              const char *s)
{
    if (appendf(out, outsz, used, "\"") != 0)
        return -1;
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;

        if (ch == '"' || ch == '\\') {
            if (appendf(out, outsz, used, "\\%c", ch) != 0)
                return -1;
        } else if (ch == '\n') {
            if (appendf(out, outsz, used, "\\n") != 0)
                return -1;
        } else if (ch < 0x20) {
            if (appendf(out, outsz, used, "\\u%04x", ch) != 0)
                return -1;
        } else {
            if (appendf(out, outsz, used, "%c", ch) != 0)
                return -1;
        }
    }
    return appendf(out, outsz, used, "\"");
}

int storage_query_readings(int dev_id, int limit, char *out, size_t outsz)
{
    sqlite3_stmt *st = NULL;
    size_t used = 0;
    int count = 0;

    if (g_db == NULL || out == NULL || outsz == 0)
        return -1;
    if (limit < 1)
        limit = 1;
    if (limit > 300)
        limit = 300;

    if (sqlite3_prepare_v2(g_db,
            "SELECT ts,temp,hum,relay,led FROM ("
            " SELECT ts,temp,hum,relay,led FROM readings"
            " WHERE device_id=?1 ORDER BY ts DESC LIMIT ?2"
            ") ORDER BY ts ASC",
            -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int(st, 1, dev_id);
    sqlite3_bind_int(st, 2, limit);

    if (appendf(out, outsz, &used, "[") != 0) {
        sqlite3_finalize(st);
        return -1;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (count > 0 && appendf(out, outsz, &used, ",") != 0)
            break;
        if (appendf(out, outsz, &used,
                    "{\"ts\":%lld,\"temp\":%.1f,\"hum\":%.1f,\"relay\":%d,\"led\":%d}",
                    (long long)sqlite3_column_int64(st, 0),
                    sqlite3_column_double(st, 1),
                    sqlite3_column_double(st, 2),
                    sqlite3_column_int(st, 3),
                    sqlite3_column_int(st, 4)) != 0)
            break;
        count++;
    }
    sqlite3_finalize(st);
    if (appendf(out, outsz, &used, "]") != 0)
        return -1;
    return (int)used;
}

int storage_query_events(int limit, char *out, size_t outsz)
{
    sqlite3_stmt *st = NULL;
    size_t used = 0;
    int count = 0;

    if (g_db == NULL || out == NULL || outsz == 0)
        return -1;
    if (limit < 1)
        limit = 1;
    if (limit > 100)
        limit = 100;

    if (sqlite3_prepare_v2(g_db,
            "SELECT ts,device_id,kind,message FROM events ORDER BY ts DESC, id DESC LIMIT ?1",
            -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int(st, 1, limit);

    if (appendf(out, outsz, &used, "[") != 0) {
        sqlite3_finalize(st);
        return -1;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *kind = sqlite3_column_text(st, 2);
        const unsigned char *msg = sqlite3_column_text(st, 3);

        if (count > 0 && appendf(out, outsz, &used, ",") != 0)
            break;
        if (appendf(out, outsz, &used,
                    "{\"ts\":%lld,\"device_id\":%d,\"kind\":",
                    (long long)sqlite3_column_int64(st, 0),
                    sqlite3_column_int(st, 1)) != 0)
            break;
        if (append_json_string(out, outsz, &used, (const char *)(kind ? kind : (const unsigned char *)"")) != 0)
            break;
        if (appendf(out, outsz, &used, ",\"message\":") != 0)
            break;
        if (append_json_string(out, outsz, &used, (const char *)(msg ? msg : (const unsigned char *)"")) != 0)
            break;
        if (appendf(out, outsz, &used, "}") != 0)
            break;
        count++;
    }
    sqlite3_finalize(st);
    if (appendf(out, outsz, &used, "]") != 0)
        return -1;
    return (int)used;
}
