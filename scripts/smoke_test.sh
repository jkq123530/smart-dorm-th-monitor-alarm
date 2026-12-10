#!/usr/bin/env bash
# 本机冒烟测试：启动网关 + 3 个模拟节点，验证发现、上报、告警、控制、持久化、离线检测。
# 依赖：gcc/make、SQLite 开发库、curl、python3。
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

GW=./build/gateway
SIM=./build/sim_node
CONF=data/gwtest.conf
LOG=data/gwtest.log
SIMLOG=data/sim.log
HTTP=http://127.0.0.1:18080

cleanup() {
    [ -n "${SIM_PID:-}" ] && kill "$SIM_PID" 2>/dev/null
    [ -n "${GW_PID:-}" ] && kill "$GW_PID" 2>/dev/null
    wait 2>/dev/null
}
trap cleanup EXIT

if [ ! -x "$GW" ] || [ ! -x "$SIM" ]; then
    echo "请先执行 make" >&2
    exit 1
fi

pkill -f "build/gateway -c $CONF" 2>/dev/null
pkill -f "build/sim_node" 2>/dev/null
sleep 0.3
rm -f data/gwtest.db data/gwtest.db-wal data/gwtest.db-shm

"$GW" -c "$CONF" > "$LOG" 2>&1 < /dev/null &
GW_PID=$!
sleep 1

"$SIM" -n 3 -g 127.0.0.1 -p 19000 -u 15000 -b 15001 -T 35 > "$SIMLOG" 2>&1 &
SIM_PID=$!
sleep 8

echo "===== 1. 设备列表（发现 + 注册 + 数据）====="
curl -s "$HTTP/api/devices"
echo

echo "===== 2. 历史数据（节点 3）====="
curl -s "$HTTP/api/readings?id=3&limit=5"
echo

echo "===== 3. 告警事件 ====="
curl -s "$HTTP/api/events?limit=5"
echo

echo "===== 4. 远程控制（节点 1 风扇开）====="
curl -s -X POST -H 'Content-Type: application/json' \
    -d '{"id":1,"actuator":"fan","value":1}' "$HTTP/api/control"
echo
sleep 1

echo "===== 5. HTTP 上报通道（节点 9）====="
curl -s -X POST -H 'Content-Type: application/json' \
    -d '{"id":9,"temp":26.5,"hum":55.2,"relay":0,"led":1}' "$HTTP/api/data"
echo

echo "===== 6. 数据库持久化 ====="
python3 - <<'PY'
import sqlite3
db = sqlite3.connect("data/gwtest.db")
print("devices:", db.execute("select count(*) from devices").fetchone()[0])
print("readings:", db.execute("select count(*) from readings").fetchone()[0])
print("events:", db.execute("select count(*) from events").fetchone()[0])
print("commands:", db.execute("select count(*) from commands").fetchone()[0])
for row in db.execute("select id,name,online,temp,hum,ip,mac from devices order by id"):
    print(" ", row)
for row in db.execute("select kind,message from events order by id desc limit 3"):
    print(" event:", row)
db.close()
PY

echo "===== 7. 节点离线检测（杀掉模拟节点，等待心跳超时）====="
kill "$SIM_PID" 2>/dev/null
SIM_PID=""
sleep 7
curl -s "$HTTP/api/devices" | python3 -c 'import json,sys; d=json.load(sys.stdin); print([(x["id"], x["online"]) for x in d["devices"]])'

echo "===== 8. 网关日志（尾部）====="
tail -20 "$LOG"
