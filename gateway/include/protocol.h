/*
 * protocol.h - 智能寝室网关自定义二进制协议（网关 / 模拟节点共用）
 *
 * 帧格式（网络字节序）：
 *   +--------+--------+-----+------+--------+--------+---------+------+
 *   | 0xAA   | 0x55   | ver | type | dev_id | length | payload | xor  |
 *   | 1B     | 1B     | 1B  | 1B   | 2B     | 2B     | length B| 1B   |
 *   +--------+--------+-----+------+--------+--------+---------+------+
 *   xor = 帧头 8 字节 + 负载所有字节逐字节异或
 */
#ifndef SMART_PROTOCOL_H
#define SMART_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PROTO_MAGIC0 0xAAu
#define PROTO_MAGIC1 0x55u
#define PROTO_VERSION 0x01u

#define PROTO_HEADER_LEN 8u
#define PROTO_MAX_PAYLOAD 512u
#define PROTO_MAX_FRAME (PROTO_HEADER_LEN + PROTO_MAX_PAYLOAD + 1u)

/* 帧类型 */
enum {
    FRAME_REGISTER = 0x01, /* 节点 -> 网关：注册 */
    FRAME_DATA = 0x02,     /* 节点 -> 网关：温湿度数据 */
    FRAME_HEARTBEAT = 0x03,/* 节点 -> 网关：心跳 */
    FRAME_CONTROL = 0x04,  /* 网关 -> 节点：控制命令 */
    FRAME_ACK = 0x05       /* 节点 -> 网关：命令应答 */
};

/* 执行器编号 */
enum {
    ACTUATOR_FAN = 1,
    ACTUATOR_LIGHT = 2
};

/* REGISTER 负载：6 字节 MAC + 主版本 + 次版本 */
#define PROTO_REGISTER_PAYLOAD_LEN 8u
/* DATA 负载：温度 x10 (int16) + 湿度 x10 (int16) + 风扇 + 照明 */
#define PROTO_DATA_PAYLOAD_LEN 6u
/* CONTROL 负载：执行器 + 数值 */
#define PROTO_CONTROL_PAYLOAD_LEN 2u
/* ACK 负载：被应答帧类型 + 结果（0 成功） */
#define PROTO_ACK_PAYLOAD_LEN 2u

static inline void proto_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline uint16_t proto_get_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline int16_t proto_get_i16(const uint8_t *p)
{
    return (int16_t)proto_get_u16(p);
}

static inline uint8_t proto_xor(const uint8_t *p, size_t n)
{
    uint8_t x = 0;
    while (n-- > 0)
        x ^= *p++;
    return x;
}

/* 组帧，返回总长度（含校验字节）；失败返回 0 */
static inline size_t proto_pack(uint8_t *out, uint8_t type, uint16_t dev_id,
                                const void *payload, uint16_t payload_len)
{
    size_t total;

    if (payload_len > PROTO_MAX_PAYLOAD)
        return 0;

    out[0] = PROTO_MAGIC0;
    out[1] = PROTO_MAGIC1;
    out[2] = PROTO_VERSION;
    out[3] = type;
    proto_put_u16(out + 4, dev_id);
    proto_put_u16(out + 6, payload_len);
    if (payload_len > 0 && payload != NULL)
        memcpy(out + PROTO_HEADER_LEN, payload, payload_len);

    total = PROTO_HEADER_LEN + payload_len;
    out[total] = proto_xor(out, total);
    return total + 1;
}

static inline size_t proto_build_register(uint8_t *out, uint16_t dev_id,
                                          const uint8_t mac[6],
                                          uint8_t fw_major, uint8_t fw_minor)
{
    uint8_t p[PROTO_REGISTER_PAYLOAD_LEN];
    memcpy(p, mac, 6);
    p[6] = fw_major;
    p[7] = fw_minor;
    return proto_pack(out, FRAME_REGISTER, dev_id, p, sizeof(p));
}

static inline size_t proto_build_data(uint8_t *out, uint16_t dev_id,
                                      int16_t temp_x10, int16_t hum_x10,
                                      uint8_t relay, uint8_t led)
{
    uint8_t p[PROTO_DATA_PAYLOAD_LEN];
    proto_put_u16(p, (uint16_t)temp_x10);
    proto_put_u16(p + 2, (uint16_t)hum_x10);
    p[4] = relay ? 1 : 0;
    p[5] = led ? 1 : 0;
    return proto_pack(out, FRAME_DATA, dev_id, p, sizeof(p));
}

static inline size_t proto_build_heartbeat(uint8_t *out, uint16_t dev_id)
{
    return proto_pack(out, FRAME_HEARTBEAT, dev_id, NULL, 0);
}

static inline size_t proto_build_control(uint8_t *out, uint16_t dev_id,
                                         uint8_t actuator, uint8_t value)
{
    uint8_t p[PROTO_CONTROL_PAYLOAD_LEN];
    p[0] = actuator;
    p[1] = value ? 1 : 0;
    return proto_pack(out, FRAME_CONTROL, dev_id, p, sizeof(p));
}

static inline size_t proto_build_ack(uint8_t *out, uint16_t dev_id,
                                     uint8_t acked_type, uint8_t result)
{
    uint8_t p[PROTO_ACK_PAYLOAD_LEN];
    p[0] = acked_type;
    p[1] = result;
    return proto_pack(out, FRAME_ACK, dev_id, p, sizeof(p));
}

typedef struct {
    uint8_t type;
    uint16_t dev_id;
    uint16_t payload_len;
    const uint8_t *payload;
    size_t frame_len; /* 含校验字节 */
} proto_frame_t;

/*
 * 解析一帧。
 * 返回值： 1 = 成功；0 = 数据不完整，需要继续收；-1 = 非法数据（已给出应丢弃的字节数）
 * consumed 表示从缓冲区头部应移除的字节数。
 */
static inline int proto_parse(const uint8_t *buf, size_t len,
                              proto_frame_t *frame, size_t *consumed)
{
    size_t need;
    size_t i;
    uint16_t plen;

    *consumed = 0;
    if (len < 2)
        return 0;

    if (buf[0] != PROTO_MAGIC0 || buf[1] != PROTO_MAGIC1) {
        /* 帧同步：寻找下一个可能的魔数对，最多保留 1 字节 */
        for (i = 1; i + 1 < len; i++) {
            if (buf[i] == PROTO_MAGIC0 && buf[i + 1] == PROTO_MAGIC1)
                break;
        }
        if (i + 1 < len) {
            *consumed = i;
        } else {
            *consumed = (buf[len - 1] == PROTO_MAGIC0) ? len - 1 : len;
        }
        return -1;
    }

    if (len < PROTO_HEADER_LEN)
        return 0;

    if (buf[2] != PROTO_VERSION) {
        *consumed = 1;
        return -1;
    }

    plen = proto_get_u16(buf + 6);
    if (plen > PROTO_MAX_PAYLOAD) {
        *consumed = 2;
        return -1;
    }

    need = PROTO_HEADER_LEN + plen + 1u;
    if (len < need)
        return 0;

    if (proto_xor(buf, PROTO_HEADER_LEN + plen) != buf[PROTO_HEADER_LEN + plen]) {
        *consumed = 2;
        return -1;
    }

    frame->type = buf[3];
    frame->dev_id = proto_get_u16(buf + 4);
    frame->payload_len = plen;
    frame->payload = buf + PROTO_HEADER_LEN;
    frame->frame_len = need;
    *consumed = need;
    return 1;
}

#endif /* SMART_PROTOCOL_H */
