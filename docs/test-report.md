# 测试与验收报告

测试日期：2026-12-10
测试环境：Windows 11 + WSL2 Ubuntu（gcc 15.2.0，SQLite 3.x，curl，python3）
测试对象：`build/gateway` + `build/sim_node`（3 节点模拟器）
说明：ESP8266 固件需在 Arduino IDE 中编译并烧录到真实硬件验证；本报告覆盖 Linux 网关、协议、Web/API 与模拟节点全链路。

## 1. 构建结果

```
$ make
cc ... gateway/src/*.c -> build/obj/*.o
cc ... -o build/gateway -lsqlite3 -lpthread
cc ... -o build/sim_node -lsqlite3 -lpthread
```

- 无编译错误；修复后无 `-Wall -Wextra` 告警（格式截断告警已消除）。
- 使用 `-fsanitize=address,undefined` 重新编译并运行完整冒烟测试，无内存越界、无未定义行为报告。

## 2. 六项必须要求验收

| # | 要求 | 结果 | 证据 |
| --- | --- | --- | --- |
| 1 | 节点自动发现（UDP），不写死节点 IP | 通过 | 网关日志出现 `设备发现: id=1/2/3 ip=... mac=... fw=1.0`；数据库 `devices.ip` 来自 UDP 源地址；`POST /api/discover` 返回 `{"ok":true,"sent":2}` |
| 2 | epoll 或线程池，支持动态上下线 | 通过 | 单线程 epoll 同时处理 TCP/HTTP/UDP/timerfd/stdin；杀掉模拟节点后 5 秒超时，`/api/devices` 中 3 个节点全部 `online:false`，日志出现 `节点 N 离线 (节点主动断开/心跳超时)` |
| 3 | 至少两种协议 | 通过 | 自定义二进制 TCP（REGISTER/DATA/HEARTBEAT/CONTROL/ACK）+ HTTP REST/Web 面板；另提供 HTTP 上报接口 `/api/data` |
| 4 | 心跳检测与断线重连 | 通过 | 节点 3 秒心跳、5 秒数据；网关 5 秒（测试配置）/15 秒（默认配置）超时；模拟节点每 3 秒重连；固件包含 WiFi 与 TCP 双重自动重连 |
| 5 | 数据持久化 | 通过 | SQLite 实测：`devices=4`、`readings=7`、`events=1`、`commands=1`；重启网关后仍能读取节点名称、MAC、最新值 |
| 6 | 命令行或 Web 查询与控制 | 通过 | 控制台 `list/discover/send/history/events/set/net/quit` 均实测；Web 面板显示 3 张卡片、曲线、告警，并成功切换风扇状态（浏览器控制台无错误） |

## 3. 冒烟测试摘要

命令：`bash scripts/smoke_test.sh`

### 3.1 设备列表

```json
{"gateway":{"uptime":9,"online":3,"total":3,"rx_frames":15,"tx_frames":0,"controls":0},
 "devices":[
  {"id":1,"name":"寝室 1","mac":"02:00:00:00:00:01","fw":"1.0","ip":"127.0.0.1","online":true,"temp":25.9,"hum":51.1,"relay":0,"led":1,"alarms":[]},
  {"id":2,"name":"寝室 2","mac":"02:00:00:00:00:02","fw":"1.0","ip":"127.0.0.1","online":true,"temp":27.5,"hum":54.6,"relay":0,"led":1,"alarms":[]},
  {"id":3,"name":"寝室 3","mac":"02:00:00:00:00:03","fw":"1.0","ip":"127.0.0.1","online":true,"temp":35.4,"hum":60.9,"relay":0,"led":1,"alarms":["temp_high"]}
 ]}
```

### 3.2 历史数据（节点 3）

```json
{"device_id":3,"readings":[
  {"ts":1796905899,"temp":34.7,"hum":60.3,"relay":0,"led":1},
  {"ts":1796905904,"temp":35.4,"hum":60.9,"relay":0,"led":1}
]}
```

### 3.3 告警事件

```json
{"events":[{"ts":1796905899,"device_id":3,"kind":"temp_high","message":"温度过高: 34.7°C (上限 30.0°C)"}]}
```

告警只在状态跳变时记录一次；温度回落后会写入 `recover` 事件。

### 3.4 远程控制

请求：

```bash
curl -X POST -H 'Content-Type: application/json' \
     -d '{"id":1,"actuator":"fan","value":1}' \
     http://127.0.0.1:18080/api/control
```

响应：`{"ok":true,"id":1,"actuator":"fan","value":1}`；网关日志：`下发控制: 节点 1 fan 开`；节点返回 `应答: 帧类型=0x04 结果=0`。

### 3.5 HTTP 上报通道

`POST /api/data {"id":9,"temp":26.5,"hum":55.2,...}` → `{"ok":true}`；数据库中新增节点 9 与一条历史记录；5 秒无后续上报后自动离线。

### 3.6 数据库

```
devices: 4
readings: 7
events: 1
commands: 1
(1, '寝室 1', 1, 25.9, 51.1, '127.0.0.1', '02:00:00:00:00:01')
(2, '寝室 2', 1, 27.5, 54.6, '127.0.0.1', '02:00:00:00:00:02')
(3, '寝室 3', 1, 35.4, 60.9, '127.0.0.1', '02:00:00:00:00:03')
(9, '寝室 9', 1, 26.5, 55.2, '127.0.0.1', '')
```

### 3.7 离线检测

杀掉模拟节点并等待 7 秒（测试配置超时 5 秒）：

```
[(1, False), (2, False), (3, False), (9, False)]
```

## 4. Web 面板验证

通过浏览器访问 `http://<网关IP>:8080/`，实测：

- 3 张设备卡片正常渲染，显示名称、在线徽标、温度/湿度、IP/MAC、最后上报时间。
- 节点 3 显示“温度过高”告警标签；顶部统计显示在线 3、平均温度/湿度、当前告警节点数。
- 历史曲线区域正常显示选中节点的温度（左轴）与湿度（右轴）曲线。
- 告警事件列表显示“寝室 3 · 温度过高: 34.7°C (上限 30.0°C)”。
- 点击风扇按钮后，`POST /api/control` 成功，按钮文案在“风扇 开/关”之间切换，Toast 提示正确，浏览器控制台无未捕获错误。

## 5. 控制台验证

```
$ printf 'list\nnet\nquit\n' | ./build/gateway -c data/gwtest.conf
ID   名称       状态 IP               MAC                温度    湿度
1    寝室 1     离线 127.0.0.1        02:00:00:00:00:01  24.7C   53.2%
2    寝室 2     离线 127.0.0.1        02:00:00:00:00:02  26.1C   55.6%
3    寝室 3     离线 127.0.0.1        02:00:00:00:00:03  35.3C   58.6%
运行 1s, 在线 0, 收帧 0, 发帧 0, 控制 0
```

标准输入被加入 epoll；管道结束后自动从 epoll 移除，网关继续运行（`quit` 时正常退出）。

## 6. 内存与未定义行为检查

```bash
make clean
make CFLAGS="-std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer"
ASAN_OPTIONS=detect_leaks=0 bash scripts/smoke_test.sh
```

结果：完整冒烟流程通过，无 AddressSanitizer / UBSan 报告。

## 7. 未覆盖项与注意事项

- **真实 ESP8266 硬件**：当前环境无 Arduino 工具链与串口设备，固件未在实机编译；需在 Arduino IDE 中按 README 烧录后验证 DHT11 读数与继电器电平。
- **跨网段广播**：测试在单机回环完成；真实环境需关闭路由器 AP 隔离、虚拟机使用桥接网络，并放行 UDP 5000/5001。
- **长时间稳定性**：冒烟测试约 20 秒；建议课堂演示前运行 30 分钟观察内存与数据库增长。
- **并发规模**：客户端连接上限 64、节点上限 128，满足 3~10 个节点的课堂场景；更大规模需调整 `GW_MAX_CLIENTS` 与发送缓冲区策略。
