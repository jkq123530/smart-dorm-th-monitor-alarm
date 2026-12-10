/*
 * config.h - 每个节点烧录前需要修改的配置
 *
 * 三块 NodeMCU 分别把 DEVICE_ID 设为 1、2、3。
 * GATEWAY_IP 是网关地址的兜底值；节点收到网关的 DISCOVER 广播后会自动学习。
 */
#ifndef SMART_CONFIG_H
#define SMART_CONFIG_H

/* ---------- WiFi（必须是 2.4 GHz、英文 SSID） ---------- */
#define WIFI_SSID       "your_wifi_ssid"
#define WIFI_PASS       "your_wifi_password"

/* ---------- 节点身份 ---------- */
#define DEVICE_ID       1
#define FW_VERSION_MAJOR 1
#define FW_VERSION_MINOR 0
#define FW_VERSION_STR  "1.0"

/* ---------- 网关 ---------- */
#define GATEWAY_IP          "192.168.1.100"  /* 兜底 IP，建议改为实际网关地址 */
#define GATEWAY_TCP_PORT    9000
#define GATEWAY_DISCOVERY_PORT 5001          /* 网关接收 HERE 的本地端口 */
#define DISCOVERY_PORT      5000             /* 节点监听 DISCOVER 的端口 */

/* ---------- 引脚（NodeMCU 丝印） ---------- */
#define DHT_PIN             4      /* D2 = GPIO4 */
#define DHT_TYPE            DHT11
#define RELAY_PIN           5      /* D1 = GPIO5，接继电器/风扇 */
#define RELAY_ACTIVE_LOW    1      /* 常见继电器模块低电平吸合；按实际修改 */
#define LIGHT_PIN           2      /* 板载 LED = GPIO2，作为“照明”执行器 */
#define LIGHT_ACTIVE_LOW    1      /* 板载 LED 低电平点亮 */

/* ---------- 时间参数（毫秒） ---------- */
#define REPORT_INTERVAL_MS        5000
#define HEARTBEAT_INTERVAL_MS     3000
#define WIFI_RETRY_MS             5000
#define TCP_RETRY_MS              3000
#define DISCOVERY_ANNOUNCE_MS     30000

#endif /* SMART_CONFIG_H */
