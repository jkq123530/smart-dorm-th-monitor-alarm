/*
 * 智慧寝室温湿度监测节点（ESP8266 + DHT11）
 *
 * 功能：
 *   1. UDP 5000 端口响应网关 DISCOVER，回复 HERE（含 ID/IP/MAC/固件版本）
 *   2. TCP 连接网关 9000，发送 REGISTER / DATA / HEARTBEAT
 *   3. 接收 CONTROL 帧，控制风扇继电器与板载 LED，并回复 ACK
 *   4. WiFi 断线重连、TCP 断线重连、每 30 秒主动广播 HERE
 *
 * 依赖库（Arduino IDE 库管理器）：
 *   - DHT sensor library (Adafruit) + Adafruit Unified Sensor
 */
#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <DHT.h>
#include <math.h>
#include <stdio.h>

#include "config.h"
#include "protocol.h"

WiFiUDP udp;
WiFiClient client;
DHT dht(DHT_PIN, DHT_TYPE);

static IPAddress gatewayIp;
static bool gatewayKnown = false;
static IPAddress fallbackIp;
static bool fallbackValid = false;

static bool tcpConnected = false;
static bool wifiReady = false;
static uint8_t rxbuf[512];
static size_t rxlen = 0;

static unsigned long lastWifiAttempt = 0;
static unsigned long lastTcpAttempt = 0;
static unsigned long lastHeartbeat = 0;
static unsigned long lastReport = 0;
static unsigned long lastAnnounce = 0;

static int relayState = 0; /* 风扇 */
static int lightState = 0; /* 照明 */

static void applyOutputs()
{
    digitalWrite(RELAY_PIN,
                 RELAY_ACTIVE_LOW ? (relayState ? LOW : HIGH)
                                  : (relayState ? HIGH : LOW));
    digitalWrite(LIGHT_PIN,
                 LIGHT_ACTIVE_LOW ? (lightState ? LOW : HIGH)
                                  : (lightState ? HIGH : LOW));
}

static void parseMac(uint8_t mac[6])
{
    unsigned int v[6] = {0, 0, 0, 0, 0, 0};
    String s = WiFi.macAddress();

    if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
        for (int i = 0; i < 6; i++)
            mac[i] = (uint8_t)v[i];
    } else {
        memset(mac, 0, 6);
    }
}

static bool sendFrame(const uint8_t *data, size_t len)
{
    if (!client.connected())
        return false;
    return client.write(data, len) == len;
}

static void sendHere(const IPAddress &dst, uint16_t port)
{
    char msg[160];
    int n;

    n = snprintf(msg, sizeof(msg),
                 "HERE id=%u ip=%s mac=%s fw=%s",
                 (unsigned)DEVICE_ID, WiFi.localIP().toString().c_str(),
                 WiFi.macAddress().c_str(), FW_VERSION_STR);
    if (n <= 0)
        return;

    udp.beginPacket(dst, port);
    udp.write((const uint8_t *)msg, (size_t)n);
    udp.endPacket();
}

static void sendAnnouncements()
{
    IPAddress bcast(255, 255, 255, 255);

    sendHere(bcast, GATEWAY_DISCOVERY_PORT);
    if (gatewayKnown)
        sendHere(gatewayIp, GATEWAY_DISCOVERY_PORT);
    else if (fallbackValid)
        sendHere(fallbackIp, GATEWAY_DISCOVERY_PORT);

    Serial.printf("[发现] 已广播 HERE (id=%u ip=%s)\n",
                  (unsigned)DEVICE_ID, WiFi.localIP().toString().c_str());
}

static void handleUdp()
{
    int size = udp.parsePacket();

    if (size <= 0)
        return;

    {
        char buf[64];
        int len = udp.read(buf, sizeof(buf) - 1);

        if (len <= 0)
            return;
        buf[len] = '\0';

        if (strncmp(buf, "DISCOVER", 8) == 0) {
            IPAddress sender = udp.remoteIP();
            uint16_t port = udp.remotePort();

            if (sender != IPAddress(0, 0, 0, 0)) {
                if (!gatewayKnown || sender != gatewayIp) {
                    gatewayIp = sender;
                    gatewayKnown = true;
                    Serial.printf("[发现] 学习到网关地址 %s\n",
                                  gatewayIp.toString().c_str());
                }
            }
            sendHere(sender, port);
        }
    }
}

static void sendRegister()
{
    uint8_t mac[6];
    uint8_t frame[32];
    size_t len;

    parseMac(mac);
    len = proto_build_register(frame, DEVICE_ID, mac,
                               FW_VERSION_MAJOR, FW_VERSION_MINOR);
    if (!sendFrame(frame, len)) {
        client.stop();
        tcpConnected = false;
    }
}

static void sendHeartbeat()
{
    uint8_t frame[16];
    size_t len = proto_build_heartbeat(frame, DEVICE_ID);

    if (!sendFrame(frame, len)) {
        client.stop();
        tcpConnected = false;
    }
}

static void sendData()
{
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    uint8_t frame[32];
    size_t len;
    int16_t t10;
    int16_t h10;

    if (isnan(t) || isnan(h)) {
        Serial.println("[DHT] 读取失败，跳过本次上报");
        return;
    }

    t10 = (int16_t)lroundf(t * 10.0f);
    h10 = (int16_t)lroundf(h * 10.0f);
    len = proto_build_data(frame, DEVICE_ID, t10, h10,
                           (uint8_t)relayState, (uint8_t)lightState);
    if (sendFrame(frame, len)) {
        Serial.printf("[上报] %.1f°C %.1f%% 风扇=%d 照明=%d\n",
                      t, h, relayState, lightState);
    } else {
        client.stop();
        tcpConnected = false;
    }
}

static void handleFrame(const proto_frame_t *f)
{
    if (f->type == FRAME_CONTROL && f->payload_len >= PROTO_CONTROL_PAYLOAD_LEN) {
        uint8_t actuator = f->payload[0];
        uint8_t value = f->payload[1] ? 1 : 0;
        uint8_t ack[16];
        size_t ack_len;

        if (actuator == ACTUATOR_FAN) {
            relayState = value;
        } else if (actuator == ACTUATOR_LIGHT) {
            lightState = value;
        } else {
            Serial.printf("[控制] 未知执行器 %u\n", (unsigned)actuator);
            return;
        }
        applyOutputs();
        Serial.printf("[控制] %s -> %s\n",
                      actuator == ACTUATOR_FAN ? "风扇" : "照明",
                      value ? "开" : "关");

        ack_len = proto_build_ack(ack, DEVICE_ID, FRAME_CONTROL, 0);
        if (!sendFrame(ack, ack_len)) {
            client.stop();
            tcpConnected = false;
        }
    }
}

static void processIncoming()
{
    while (client.available() > 0) {
        int b = client.read();

        if (b < 0)
            break;
        if (rxlen >= sizeof(rxbuf))
            rxlen = 0;
        rxbuf[rxlen++] = (uint8_t)b;
    }

    while (rxlen > 0) {
        proto_frame_t f;
        size_t consumed = 0;
        int r = proto_parse(rxbuf, rxlen, &f, &consumed);

        if (r == 0)
            break;
        if (r < 0) {
            if (consumed == 0)
                consumed = 1;
            memmove(rxbuf, rxbuf + consumed, rxlen - consumed);
            rxlen -= consumed;
            continue;
        }
        handleFrame(&f);
        memmove(rxbuf, rxbuf + consumed, rxlen - consumed);
        rxlen -= consumed;
    }
}

static void connectTcp()
{
    IPAddress target;

    if (gatewayKnown)
        target = gatewayIp;
    else if (fallbackValid)
        target = fallbackIp;
    else {
        Serial.println("[TCP] 等待发现网关地址...");
        return;
    }

    client.setTimeout(2000);
    Serial.printf("[TCP] 连接网关 %s:%d ...\n",
                  target.toString().c_str(), GATEWAY_TCP_PORT);

    if (client.connect(target, GATEWAY_TCP_PORT)) {
        tcpConnected = true;
        rxlen = 0;
        sendRegister();
        lastHeartbeat = millis();
        lastReport = millis() - REPORT_INTERVAL_MS + 800;
        Serial.println("[TCP] 已连接并发送注册帧");
    } else {
        Serial.println("[TCP] 连接失败，稍后重试");
    }
}

void setup()
{
    Serial.begin(115200);
    delay(200);

    pinMode(RELAY_PIN, OUTPUT);
    pinMode(LIGHT_PIN, OUTPUT);
    relayState = 0;
    lightState = 0;
    applyOutputs();

    dht.begin();
    udp.begin(DISCOVERY_PORT);

    fallbackValid = fallbackIp.fromString(GATEWAY_IP);

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);

    {
        char hostname[32];

        snprintf(hostname, sizeof(hostname), "dorm-node-%u", (unsigned)DEVICE_ID);
        WiFi.hostname(hostname);
    }

    Serial.println();
    Serial.printf("智慧寝室节点启动: id=%u fw=%s\n",
                  (unsigned)DEVICE_ID, FW_VERSION_STR);
    Serial.printf("WiFi: %s  网关兜底: %s\n", WIFI_SSID, GATEWAY_IP);

    WiFi.begin(WIFI_SSID, WIFI_PASS);
    lastWifiAttempt = millis();
}

void loop()
{
    unsigned long now = millis();

    handleUdp();

    if (WiFi.status() != WL_CONNECTED) {
        if (tcpConnected) {
            client.stop();
            tcpConnected = false;
            rxlen = 0;
        }
        if (wifiReady) {
            wifiReady = false;
            Serial.println("[WiFi] 连接断开，等待重连");
        }
        if (now - lastWifiAttempt >= WIFI_RETRY_MS) {
            lastWifiAttempt = now;
            Serial.println("[WiFi] 重试连接...");
            WiFi.disconnect();
            WiFi.begin(WIFI_SSID, WIFI_PASS);
        }
        delay(10);
        return;
    }

    if (!wifiReady) {
        wifiReady = true;
        sendAnnouncements();
        lastAnnounce = now;
        lastTcpAttempt = now - TCP_RETRY_MS;
        Serial.printf("[WiFi] 已连接 IP=%s RSSI=%d dBm\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }

    if (!tcpConnected || !client.connected()) {
        if (tcpConnected) {
            client.stop();
            tcpConnected = false;
            rxlen = 0;
            Serial.println("[TCP] 连接断开");
        }
        if (now - lastTcpAttempt >= TCP_RETRY_MS) {
            lastTcpAttempt = now;
            connectTcp();
        }
    } else {
        processIncoming();

        if (now - lastHeartbeat >= HEARTBEAT_INTERVAL_MS) {
            lastHeartbeat = now;
            sendHeartbeat();
        }
        if (now - lastReport >= REPORT_INTERVAL_MS) {
            lastReport = now;
            sendData();
        }
    }

    if (now - lastAnnounce >= DISCOVERY_ANNOUNCE_MS) {
        lastAnnounce = now;
        sendAnnouncements();
    }

    delay(5);
}
