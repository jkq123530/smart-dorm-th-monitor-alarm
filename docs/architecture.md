# 系统设计文档

## 1. 设计目标

- **网络编程教学重点在 Linux 端**：ESP8266 只做采集、上报、执行与重连；网关完整展示 socket、epoll、协议分帧、持久化与 HTTP。
- **单进程事件驱动**：一个 epoll 实例同时管理节点 TCP、HTTP、UDP、定时器与控制台，避免多线程共享状态与锁竞争。
- **可复现**：无硬件时用 `tools/sim_node.c` 模拟 3 个节点，全部功能可在单机验证。
- **可验收**：六项必须要求逐项有对应实现与测试记录（见 `docs/test-report.md`）。

## 2. 总体架构

```mermaid
flowchart LR
    subgraph Nodes[节点层 3 x ESP8266]
        N1[节点1 DHT11 + 风扇/照明]
        N2[节点2 DHT11 + 风扇/照明]
        N3[节点3 DHT11 + 风扇/照明]
    end

    R[2.4GHz 路由器<br/>关闭 AP 隔离]

    subgraph GW[Linux 网关 单进程 epoll]
        U[UDP 发现<br/>5001/5000]
        T[TCP 节点服务<br/>9000]
        H[HTTP 服务<br/>8080]
        C[控制台 stdin]
        M[节点表 / 告警引擎]
        DB[(SQLite)]
        W[Web 静态页面]
    end

    B[浏览器 / curl]

    N1 <--> R
    N2 <--> R
    N3 <--> R
    R <--> U
    R <--> T
    U --> M
    T --> M
    M --> DB
    H --> M
    H --> DB
    H --> W
    B <--> H
    C --> M
```

## 3. 模块划分

| 模块 | 文件 | 职责 |
| --- | --- | --- |
| 入口 | `gateway/src/main.c` | 参数解析、信号处理、初始化/退出 |
| 配置 | `gateway/src/config.c` | `key=value` 配置加载与校验 |
| 日志 | `gateway/src/log.c` | 时间戳日志、非阻塞、目录创建 |
| 核心 | `gateway/src/gateway.c` | 节点表、告警判定、epoll 主循环、控制下发、超时检测 |
| 网络 | `gateway/src/net.c` | TCP/HTTP 监听、客户端收发、HTTP 请求拆包 |
| 发现 | `gateway/src/discovery.c` | UDP 广播/子网广播、HERE 解析、节点 IP/MAC 更新 |
| 持久化 | `gateway/src/storage.c` | SQLite 建表、设备/历史/事件/命令/设置读写、JSON 查询 |
| HTTP | `gateway/src/http.c` | REST API、静态文件、JSON 解析与响应 |
| 控制台 | `gateway/src/console.c` | stdin 加入 epoll、命令解析 |
| 协议 | `gateway/include/protocol.h` | 帧结构、组帧、解析、重同步 |
| 模拟器 | `tools/sim_node.c` | 多节点线程模拟、UDP 应答、控制 ACK |

## 4. epoll 事件矩阵

| fd | 注册事件 | 处理函数 | 说明 |
| --- | --- | --- | --- |
| TCP 监听 9000 | `EPOLLIN` | `accept` 循环 | 非阻塞 accept，客户端加入 epoll |
| HTTP 监听 8080 | `EPOLLIN` | `accept` 循环 | 同上 |
| UDP 5001 | `EPOLLIN` | `discovery_handle_readable` | 循环 `recvfrom` 直到 `EAGAIN` |
| timerfd | `EPOLLIN` | `handle_timer` | 每秒一次：超时检测 + 周期发现 |
| stdin | `EPOLLIN` | `console_handle_readable` | 行缓冲；EOF 时从 epoll 移除 |
| 节点连接 | `EPOLLIN | EPOLLRDHUP` | `net_handle_node_readable` | 收字节流、循环分帧 |
| 节点连接（有下发） | `EPOLLIN | EPOLLOUT | EPOLLRDHUP` | `net_handle_writable` | 写完后恢复 `EPOLLIN` |
| HTTP 连接 | `EPOLLIN | EPOLLRDHUP` | `net_handle_http_readable` | 解析请求行/头/Content-Length |
| HTTP 响应 | `EPOLLOUT` | `net_handle_writable` | 响应完成后关闭（Connection: close） |

事件分派使用 `epoll_event.data.ptr`：

- 监听 fd / UDP / timer / stdin 注册为**指向 `gw_server_t` 内对应 fd 字段的指针**；
- 客户端注册为 `gw_client_t *`。

这样避免 `data.fd` 与 `data.ptr` 共用联合体导致的悬空指针问题。

## 5. 关键流程

### 5.1 节点上线

1. 节点广播 `HERE`，网关 UDP 模块创建/更新节点条目（IP 取源地址）。
2. 节点 TCP 连接 9000，发送 REGISTER。
3. 网关解析 MAC/固件版本，绑定连接到设备 ID，写入数据库，回复 ACK。
4. 后续 DATA/HEARTBEAT 刷新 `last_seen`，节点状态置为在线。

### 5.2 数据上报与告警

`gw_handle_node_data()`：

1. 更新温度、湿度、执行器状态、`last_seen`。
2. 计算告警位：`temp_high/temp_low/hum_high/hum_low`。
3. **仅在状态跳变时**写事件：新越界 → 告警事件；恢复 → `recover` 事件，避免每 5 秒刷屏。
4. 写入 `readings` 历史表，更新 `devices` 最新值。

### 5.3 远程控制

1. Web/控制台调用 `gw_send_control(id, actuator, value)`。
2. 网关查找在线节点与对应连接，组 CONTROL 帧写入发送缓冲区，注册 `EPOLLOUT`。
3. 节点执行 GPIO 动作，回复 ACK；网关记录控制日志。

### 5.4 离线检测

timerfd 每秒触发：

- `now - last_seen > heartbeat_timeout`：
  - 有连接 → 关闭连接（触发离线事件与数据库更新）；
  - 无连接（仅 HTTP 上报节点）→ 直接标记离线。
- 离线时清空告警位并写入 `offline` 事件。

## 6. 节点状态机

```mermaid
stateDiagram-v2
    [*] --> 未注册
    未注册 --> 在线: REGISTER 成功
    在线 --> 在线: DATA / HEARTBEAT
    在线 --> 离线: 心跳超时 / 对端关闭
    离线 --> 在线: 重新 REGISTER
    离线 --> [*]: 网关退出
```

## 7. 数据库设计

数据库文件默认 `data/gateway.db`，启动时自动建表并创建索引，开启 WAL 与 `busy_timeout=3000`。

```sql
devices(id PK, mac, fw, ip, name, online, last_seen, temp, hum, relay, led)
readings(id PK AUTOINCREMENT, device_id, ts, temp, hum, relay, led)
events(id PK AUTOINCREMENT, ts, device_id, kind, message)
commands(id PK AUTOINCREMENT, ts, device_id, actuator, value, result)
settings(key PK, value)
```

- `readings` 建立 `(device_id, ts)` 索引，历史查询按设备倒序取 N 条后再正序返回给前端绘图。
- `settings` 保存动态阈值，重启后覆盖配置文件中的默认值。
- 数据库只在 epoll 线程内访问，无跨线程锁。

## 8. HTTP 服务设计

- 手写 HTTP/1.1，解析请求行、`Content-Length`，按长度读取完整请求体。
- 响应统一 `Connection: close`，发送完成后关闭连接，避免 keep-alive 状态机复杂度。
- 静态文件白名单：`/`、`/index.html`、`/app.js`、`/style.css`，防止路径穿越。
- API 返回 JSON；前端每 3 秒轮询 `/api/devices`、`/api/events` 与选中节点的历史数据。
- 单条响应使用连接级发送缓冲区（64 KB），小规模课堂场景足够。

## 9. 并发与资源管理

- **单线程事件循环**：节点表、告警状态、SQLite 句柄均无并发访问，避免锁与竞态。
- 所有监听 socket 设置 `SO_REUSEADDR`，客户端 socket 非阻塞。
- 每个连接独立接收缓冲区，解析后 `memmove` 移除已消费字节；缓冲区上限 8 KB，超限断开。
- 客户端断开、重复注册、心跳超时、发送失败均统一走 `gw_close_client()`，确保 `epoll_ctl(DEL)` 与 `close()` 配对。
- 关闭顺序：先关闭客户端，再关闭监听/UDP/timer/epoll，最后关闭数据库。
- 可用 `valgrind --leak-check=full ./build/gateway -c config/gateway.conf` 检查泄漏。

## 10. 部署与扩展

### 10.1 systemd 守护进程（加分项）

```ini
[Unit]
Description=Smart Dorm Gateway
After=network.target

[Service]
Type=simple
WorkingDirectory=/opt/smart-dorm
ExecStart=/opt/smart-dorm/build/gateway -c config/gateway.conf
Restart=on-failure
RestartSec=3
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
```

### 10.2 可选扩展

- **MQTT**：在节点侧 PubSubClient 发布 `iot/<id>/data`、订阅 `iot/<id>/cmd`；网关侧 libmosquitto 订阅 `iot/+/data` 入库，形成第三种协议。
- **TLS**：在 HTTP 前加 stunnel/OpenSSL，或使用 libevent-openssl；注意 ESP8266 资源限制。
- **OTA**：ArduinoOTA，需在固件中加入 `ArduinoOTA.begin()` 与密码。
- **CRC16**：替换 1 字节异或校验，提高弱网可靠性。
- **多网关/跨子网**：将 `udp_broadcast` 改为子网广播地址，或在路由器上配置 UDP 转发。

## 11. 与实训知识点的对应

| 实训 | 在本项目中的体现 |
| --- | --- |
| 一 串口/AT | 固件通过 USB 串口输出调试日志；AT 版可替换为串口网关 |
| 二 TCP 与并发 | TCP 监听、粘包处理、断线重连；对比多进程/多线程模型 |
| 三 UDP 发现 | DISCOVER/HERE、`SO_BROADCAST`、子网广播、超时接收 |
| 四 epoll 与协议 | 单线程 epoll、非阻塞、每连接缓冲、二进制帧、timerfd 心跳 |
| 五 HTTP/MQTT | 手写 HTTP 服务器、JSON API、Web 面板；MQTT 为可选扩展 |
| 六 综合项目 | 三节点组网、动态上下线、持久化、查询与控制 |
