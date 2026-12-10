# 智慧寝室温湿度监测与告警系统

面向《Linux 网络编程》ESP8266 实训六（综合项目）的完整实现：3 个 ESP8266 节点采集温湿度，通过 UDP 自动发现、TCP 自定义二进制协议接入 Linux 网关；网关用单线程 epoll 管理全部连接，提供 HTTP/Web 监控面板、阈值告警、SQLite 持久化、心跳检测与远程控制。

## 1. 功能与验收对照

| 综合项目必须要求 | 实现方式 |
| --- | --- |
| 节点自动发现（UDP），不写死节点 IP | 网关周期广播 `DISCOVER`，节点回复 `HERE id/ip/mac/fw`；网关按设备 ID 维护节点表，IP 全部来自报文源地址 |
| 网关采用 epoll 或线程池，支持动态上下线 | 单线程 epoll（LT）同时管理 TCP 节点、HTTP、UDP、timerfd、标准输入；注册即上线，心跳超时自动离线并关闭连接 |
| 至少两种协议：自定义 TCP + HTTP/MQTT | 自定义二进制 TCP 协议（0xAA55 帧）+ 内置 HTTP 服务器/Web API |
| 心跳检测与断线重连 | 节点每 3 s 心跳、每 5 s 数据；网关 15 s 未收到任何帧判离线；节点 WiFi/TCP 断线均自动重连 |
| 数据持久化 | SQLite：设备表、历史数据表、告警事件表、控制记录表、阈值设置表 |
| 命令行或 Web 查询与控制 | Web 面板（设备卡片、曲线、告警、阈值、风扇/照明控制）+ epoll 控制台（`list/discover/send/history/events/set`） |

加分项预留：协议校验位可替换为 CRC16；告警事件可对接 MQTT；守护进程化可配合 systemd（见 `docs/architecture.md`）。

## 2. 系统架构

```
 DHT11 + ESP8266 节点 1/2/3
   │  UDP 5000  ← DISCOVER / HERE →
   │  TCP 9000  ← REGISTER/DATA/HEARTBEAT | CONTROL/ACK →
   ▼
 2.4 GHz 路由器
   ▼
 Linux 网关（单进程 epoll）
   ├── UDP 发现模块（5001 收 HERE，向 5000 广播 DISCOVER）
   ├── TCP 节点服务（自定义帧、粘包/半包处理、心跳超时）
   ├── 告警引擎（温度/湿度上下限，状态跳变才记事件）
   ├── SQLite 持久化（devices/readings/events/commands/settings）
   ├── HTTP 服务（8080：静态页面 + REST API）
   └── 控制台（stdin 加入 epoll）
   ▼
 浏览器监控面板 / curl / 控制台
```

详细设计见 [docs/architecture.md](docs/architecture.md)，协议见 [docs/protocol.md](docs/protocol.md)。

## 3. 目录结构

```
.
├── Makefile                    # 构建网关与模拟节点
├── config/gateway.conf         # 网关配置（端口、阈值、数据库、前端目录）
├── gateway/
│   ├── include/
│   │   ├── gw.h                # 公共类型与模块接口
│   │   └── protocol.h          # 自定义二进制协议（网关/模拟节点共用）
│   ├── src/
│   │   ├── main.c              # 入口、信号处理
│   │   ├── gateway.c           # 节点表、告警、epoll 主循环
│   │   ├── net.c               # TCP/HTTP 监听、收发、HTTP 拆包
│   │   ├── discovery.c         # UDP 广播发现
│   │   ├── storage.c           # SQLite
│   │   ├── http.c              # REST API 与静态文件
│   │   ├── console.c           # 命令行
│   │   ├── config.c            # 配置文件解析
│   │   └── log.c               # 日志与工具函数
│   └── web/                    # 无外部依赖的监控面板
├── firmware/smart_dorm/        # Arduino IDE 工程（.ino + config.h + protocol.h）
├── tools/sim_node.c            # 多节点模拟器（无硬件联调/演示）
├── scripts/smoke_test.sh       # 一键冒烟测试
├── docs/                       # 架构、协议、测试报告
└── data/                       # 运行时数据库（自动创建，勿提交）
```

## 4. 环境与构建

目标环境：Ubuntu 22.04 / 24.04（实体机或桥接模式虚拟机）。

```bash
sudo apt update
sudo apt install -y build-essential libsqlite3-dev

cd SMART
make            # 生成 build/gateway 与 build/sim_node
```

依赖说明：网关只依赖 libc、pthread、SQLite3；HTTP 服务器为手写实现，不依赖第三方 Web 框架。

## 5. 运行

```bash
# 终端 1：启动网关（前台运行，日志直接输出）
./build/gateway -c config/gateway.conf

# 终端 2（可选）：没有硬件时启动 3 个模拟节点
./build/sim_node -n 3 -g 127.0.0.1 -p 9000 -u 5000 -b 5001 -T 35
```

浏览器打开 `http://<网关IP>:8080/`。

- `-T 35` 让 3 号模拟节点固定 35°C，用于触发温度过高告警。
- 网关控制台可直接输入 `help`、`list`、`discover`、`send 1 fan on`、`history 3 20`、`set temp_high 28`。
- 单机联调时 `config/gateway.conf` 中 `discovery_loopback=1` 会让网关额外向 `127.0.0.1:5000` 发送发现报文。

### 5.1 一键冒烟测试

```bash
bash scripts/smoke_test.sh
```

脚本会自动启动网关与模拟节点，验证：设备发现、TCP 上报、温度告警、远程控制、HTTP 上报、SQLite 落库、心跳超时离线。测试使用 `data/gwtest.conf` 与 19000/18080/15000 端口，不影响正式配置。

## 6. ESP8266 固件

### 6.1 硬件接线（每块 NodeMCU）

| 器件 | 引脚 | NodeMCU |
| --- | --- | --- |
| DHT11 数据 | DATA | D2（GPIO4） |
| DHT11 电源 | VCC / GND | 3V3 / GND |
| 继电器/风扇 | IN | D1（GPIO5） |
| 继电器电源 | VCC / GND | 3V3 或 5V / GND |
| 照明 | 板载 LED | GPIO2（D4） |

注意：

- DHT11 数据脚建议加 10 kΩ 上拉，读数失败时先检查供电与接触。
- 常见继电器模块低电平吸合，保持 `config.h` 中 `RELAY_ACTIVE_LOW=1`；若相反改为 0。
- GPIO2 同时是板载 LED，本工程把它作为“照明”执行器；不要再用 D4 接 DHT11。

### 6.2 编译与烧录

1. Arduino IDE 安装 ESP8266 开发板支持（Boards Manager 搜索 `esp8266`，建议 3.x）。
2. 库管理器安装 `DHT sensor library`（Adafruit）和 `Adafruit Unified Sensor`。
3. 打开 `firmware/smart_dorm/smart_dorm.ino`，修改 `config.h`：
   - `WIFI_SSID` / `WIFI_PASS`（2.4 GHz、英文 SSID）；
   - `DEVICE_ID`：三块板分别设为 1、2、3；
   - `GATEWAY_IP`：网关实际 IP（兜底值，节点收到 DISCOVER 后会自动学习）。
4. 开发板选择 `NodeMCU 1.0 (ESP-12E Module)`，串口 115200，分别烧录三块板。
5. 串口监视器可看到注册、上报、控制日志。

节点行为：上电广播 `HERE` → 收到 `DISCOVER` 学习网关地址并应答 → TCP 注册 → 每 3 s 心跳、每 5 s 上报 → 断线自动重连。

## 7. 配置说明（config/gateway.conf）

| 配置项 | 默认值 | 说明 |
| --- | --- | --- |
| `tcp_port` | 9000 | 节点自定义协议端口 |
| `http_port` | 8080 | Web/API 端口 |
| `udp_local_port` | 5001 | 网关接收 HERE 的本地端口 |
| `udp_target_port` | 5000 | 节点监听 DISCOVER 的端口 |
| `udp_broadcast` | 255.255.255.255 | 受限广播地址；跨子网可改为子网广播 |
| `discovery_interval` | 20 | 自动发现间隔（秒） |
| `discovery_subnet` | 1 | 同时向各网卡子网广播地址发送 |
| `discovery_loopback` | 1 | 额外向 127.0.0.1 发送，便于单机联调 |
| `heartbeat_timeout` | 15 | 心跳超时（秒） |
| `db_path` | data/gateway.db | SQLite 文件 |
| `web_root` | gateway/web | 前端目录（相对仓库根目录） |
| `temp_high/temp_low` | 30 / 10 | 温度上下限（°C），可被数据库中的动态设置覆盖 |
| `hum_high/hum_low` | 80 / 20 | 湿度上下限（%） |

## 8. HTTP API

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/api/devices` | 网关状态与全部节点最新数据、告警、在线状态 |
| GET | `/api/readings?id=1&limit=120` | 指定节点历史数据（升序，limit ≤ 300） |
| GET | `/api/events?limit=50` | 最近告警/离线/恢复事件 |
| GET | `/api/settings` | 当前阈值 |
| POST | `/api/settings` | 修改阈值，JSON：`{"temp_high":30,"temp_low":10,"hum_high":80,"hum_low":20}` |
| POST | `/api/control` | 控制执行器：`{"id":1,"actuator":"fan","value":1}`，`actuator` 为 `fan/light` |
| POST | `/api/data` | HTTP 上报通道：`{"id":9,"temp":26.5,"hum":55.2,"relay":0,"led":1}` |
| POST | `/api/rename` | 修改节点名称：`{"id":1,"name":"401 寝室"}` |
| POST | `/api/discover` | 立即触发一次 UDP 发现 |
| GET | `/api/health` | 健康检查 |

示例：

```bash
curl http://127.0.0.1:8080/api/devices
curl -X POST -H 'Content-Type: application/json' \
     -d '{"id":1,"actuator":"fan","value":1}' \
     http://127.0.0.1:8080/api/control
```

## 9. 控制台命令

```
list                              列出所有节点
discover                          立即发送 UDP 发现广播
send <id> <fan|light> <on|off>    下发控制命令
history <id> [条数]               查看历史数据
events [条数]                     查看告警事件
set <temp_high|temp_low|hum_high|hum_low> <值>
net                               查看运行统计
quit                              退出
```

## 10. 常见问题

| 现象 | 排查方向 |
| --- | --- |
| 收不到 UDP 广播 / 节点不出现 | 路由器 AP 隔离；虚拟机 NAT 模式需改桥接；`sudo ufw allow 5000:5001/udp` |
| 节点连不上网关 | 确认网关 IP、9000/TCP 放行、节点与网关同一网段；串口查看连接日志 |
| 面板能打开但节点全离线 | 节点未注册成功；检查 WiFi 是否 2.4 GHz、SSID 是否含中文 |
| 继电器逻辑相反 | 修改 `RELAY_ACTIVE_LOW` |
| DHT11 读数 NaN | 检查 3V3 供电、数据脚上拉、采样间隔（≥ 1 s） |
| `bind: Address already in use` | 网关已设置 `SO_REUSEADDR`；仍冲突则换端口或结束旧进程 |
| 数据库写入失败 | 确认 `libsqlite3-dev` 已安装、`data/` 可写 |
| 编译提示找不到 `sqlite3.h` | `sudo apt install libsqlite3-dev` |
| 浏览器访问不了 8080 | 检查防火墙；虚拟机用桥接并访问虚拟机 IP |

## 11. 演示与答辩建议

### 11.1 3 分钟演示流程

1. 0:00–0:30：展示架构图，说明 3 个节点、UDP 发现、TCP 协议、epoll 网关、Web 面板。
2. 0:30–1:30：上电 3 个节点，Web 面板出现 3 张卡片；关闭一个节点电源，说明心跳超时与离线检测。
3. 1:30–2:15：用热源或模拟器让温度超过阈值，展示告警标签、告警事件与历史曲线。
4. 2:15–2:45：点击风扇/照明按钮，节点执行并回复 ACK；展示控制记录。
5. 2:45–3:00：展示 SQLite 中的数据表与网关控制台命令。

### 11.2 常见答辩问题

| 问题 | 回答要点 |
| --- | --- |
| 为什么设置 `SO_REUSEADDR`？ | 服务器重启时旧连接处于 `TIME_WAIT`，端口仍被占用；`SO_REUSEADDR` 允许立即重新绑定。 |
| epoll 为什么适合网关？ | 单线程管理大量连接，无需为每个连接创建线程/进程；事件就绪才处理，内存与上下文切换开销小。 |
| LT 和 ET 的区别？ | LT 只要缓冲区有数据就会持续通知，编程简单；ET 只在状态变化时通知，必须循环读到 `EAGAIN`。本工程默认 LT。 |
| 对端突然断电，服务器何时发现？ | 没有 FIN，只能靠应用层心跳；节点 3 秒心跳，网关 15 秒未收到任何帧即判离线并关闭连接。TCP Keepalive 默认时间太长，不作为主手段。 |
| 一次 `recv` 收到半条或多条消息怎么办？ | TCP 是字节流，没有消息边界；每连接维护接收缓冲区，按魔数、长度、校验循环分帧，半包等待下次数据。 |
| 为什么用两种协议？ | 自定义二进制协议开销小、适合节点上报；HTTP 便于浏览器/第三方系统查询与控制，二者互补。 |
| 数据会丢吗？ | TCP 保证字节流可靠；节点断线期间数据不补传，属于本设计取舍，可在扩展中用本地缓存或 MQTT QoS1 解决。 |

## 12. 文档

- [docs/architecture.md](docs/architecture.md)：架构、epoll 事件矩阵、数据库表、告警状态机
- [docs/protocol.md](docs/protocol.md)：帧格式、字段、交互时序、发现报文、调试方法
- [docs/test-report.md](docs/test-report.md)：六项验收要求的实测记录
