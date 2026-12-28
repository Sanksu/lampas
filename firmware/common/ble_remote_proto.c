// ble_remote_proto.c — Lampas 无线旋钮 BLE 广播协议实现（零外部依赖，可复用至 CH592F）
#include "ble_remote_proto.h"
#include <string.h>

// 128-bit 协议认证密钥（SipHash-2-4），发射端与接收端需使用同一组密钥。
// 仓库默认为公开占位值，量产/安全部署请在编译期通过 -DBLE_REMOTE_SIP_K0 / -DBLE_REMOTE_SIP_K1 覆盖。
#ifndef BLE_REMOTE_SIP_K0
#define BLE_REMOTE_SIP_K0 0x4C616D7061735245ULL   // "LampasRE"
#endif
#ifndef BLE_REMOTE_SIP_K1
#define BLE_REMOTE_SIP_K1 0x4348353932463031ULL   // "CH592F01"
#endif
static const uint64_t SIP_K0 = BLE_REMOTE_SIP_K0;
static const uint64_t SIP_K1 = BLE_REMOTE_SIP_K1;

static inline uint64_t rotl64(uint64_t x, int b)
{
    return (x << b) | (x >> (64 - b));
}

#define SIPROUND do { \
    v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32); \
    v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32); \
} while (0)

// 标准 SipHash-2-4（输入固定 11 字节报头，输出 64-bit，截断低 24-bit 作 MIC）
static uint32_t compute_mic24(const uint8_t msg[11])
{
    uint64_t v0 = SIP_K0 ^ 0x736f6d6570736575ULL;
    uint64_t v1 = SIP_K1 ^ 0x646f72616e646f6dULL;
    uint64_t v2 = SIP_K0 ^ 0x6c7967656e657261ULL;
    uint64_t v3 = SIP_K1 ^ 0x7465646279746573ULL;

    // 前 8 字节（小端）
    uint64_t m0 = 0;
    for (int i = 0; i < 8; i++) m0 |= ((uint64_t)msg[i]) << (i * 8);
    v3 ^= m0;
    SIPROUND; SIPROUND;
    v0 ^= m0;

    // 剩余 3 字节 + 长度字节 (11 << 56)
    uint64_t b = ((uint64_t)11u << 56)
               | ((uint64_t)msg[8])
               | ((uint64_t)msg[9] << 8)
               | ((uint64_t)msg[10] << 16);
    v3 ^= b;
    SIPROUND; SIPROUND;
    v0 ^= b;

    v2 ^= 0xffULL;
    SIPROUND; SIPROUND; SIPROUND; SIPROUND;

    return (uint32_t)((v0 ^ v1 ^ v2 ^ v3) & 0x00FFFFFFu);
}

void ble_remote_encode(const ble_remote_frame_t *f, uint8_t out14[BLE_REMOTE_PAYLOAD_LEN])
{
    out14[0]  = (uint8_t)(BLE_REMOTE_COMPANY_ID & 0xFFu);
    out14[1]  = (uint8_t)(BLE_REMOTE_COMPANY_ID >> 8);
    out14[2]  = BLE_REMOTE_PROTO_VER;
    out14[3]  = (uint8_t)(f->dev_id & 0xFFu);
    out14[4]  = (uint8_t)((f->dev_id >> 8) & 0xFFu);
    out14[5]  = (uint8_t)((f->dev_id >> 16) & 0xFFu);
    out14[6]  = (uint8_t)((f->dev_id >> 24) & 0xFFu);
    out14[7]  = (uint8_t)(f->seq & 0xFFu);
    out14[8]  = (uint8_t)(f->seq >> 8);
    out14[9]  = f->cmd;
    out14[10] = (uint8_t)f->arg;

    uint32_t mic = compute_mic24(out14);
    out14[11] = (uint8_t)(mic & 0xFFu);
    out14[12] = (uint8_t)((mic >> 8) & 0xFFu);
    out14[13] = (uint8_t)((mic >> 16) & 0xFFu);
}

bool ble_remote_decode(const uint8_t *mfg, size_t mfg_len, ble_remote_frame_t *out)
{
    if (!mfg || mfg_len != BLE_REMOTE_PAYLOAD_LEN) return false;

    uint16_t cid = (uint16_t)mfg[0] | ((uint16_t)mfg[1] << 8);
    if (cid != BLE_REMOTE_COMPANY_ID) return false;
    if (mfg[2] != BLE_REMOTE_PROTO_VER) return false;

    uint32_t dev_id = (uint32_t)mfg[3]
                    | ((uint32_t)mfg[4] << 8)
                    | ((uint32_t)mfg[5] << 16)
                    | ((uint32_t)mfg[6] << 24);
    if (dev_id == 0) return false;

    uint32_t got_mic = (uint32_t)mfg[11]
                     | ((uint32_t)mfg[12] << 8)
                     | ((uint32_t)mfg[13] << 16);
    if (got_mic != compute_mic24(mfg)) return false;

    if (out) {
        out->dev_id = dev_id;
        out->seq    = (uint16_t)mfg[7] | ((uint16_t)mfg[8] << 8);
        out->cmd    = mfg[9];
        out->arg    = (int8_t)mfg[10];
    }
    return true;
}

bool ble_remote_extract_mfg(const uint8_t *adv, size_t adv_len,
                            const uint8_t **out_mfg, size_t *out_len)
{
    if (!adv || adv_len < 2) return false;
    size_t pos = 0;
    while (pos < adv_len) {
        uint8_t len = adv[pos];
        if (len == 0) break;
        if (pos + 1u + len > adv_len) break;
        uint8_t type = adv[pos + 1u];
        if (type == 0xFFu && len >= 1u) {
            if (out_mfg) *out_mfg = &adv[pos + 2u];
            if (out_len) *out_len = (size_t)(len - 1u);
            return true;
        }
        pos += 1u + len;
    }
    return false;
}

static int find_slot(const ble_remote_rx_t *rx, uint32_t dev_id)
{
    if (dev_id == 0) return -1;
    for (size_t i = 0; i < BLE_REMOTE_MAX_BOUND; i++) {
        if (rx->slots[i].dev_id == dev_id) return (int)i;
    }
    return -1;
}

void ble_remote_rx_init_list(ble_remote_rx_t *rx, const uint32_t *ids, size_t count)
{
    memset(rx, 0, sizeof(*rx));
    if (!ids) return;
    size_t dst = 0;
    for (size_t i = 0; i < count && dst < BLE_REMOTE_MAX_BOUND; i++) {
        uint32_t id = ids[i];
        if (id == 0 || find_slot(rx, id) >= 0) continue;
        rx->slots[dst++].dev_id = id;
    }
}

void ble_remote_rx_init(ble_remote_rx_t *rx, uint32_t bound_id)
{
    if (bound_id != 0) ble_remote_rx_init_list(rx, &bound_id, 1);
    else               memset(rx, 0, sizeof(*rx));
}

size_t ble_remote_rx_count(const ble_remote_rx_t *rx)
{
    size_t n = 0;
    for (size_t i = 0; i < BLE_REMOTE_MAX_BOUND; i++) {
        if (rx->slots[i].dev_id != 0) n++;
    }
    return n;
}

size_t ble_remote_rx_get_ids(const ble_remote_rx_t *rx, uint32_t *out_ids, size_t max_count)
{
    size_t n = 0;
    for (size_t i = 0; i < BLE_REMOTE_MAX_BOUND && n < max_count; i++) {
        if (rx->slots[i].dev_id != 0) {
            if (out_ids) out_ids[n] = rx->slots[i].dev_id;
            n++;
        }
    }
    return n;
}

uint32_t ble_remote_rx_first_id(const ble_remote_rx_t *rx)
{
    for (size_t i = 0; i < BLE_REMOTE_MAX_BOUND; i++) {
        if (rx->slots[i].dev_id != 0) return rx->slots[i].dev_id;
    }
    return 0;
}

void ble_remote_rx_start_pairing(ble_remote_rx_t *rx, int64_t now_ms, int duration_sec)
{
    if (duration_sec < 1) duration_sec = 1;
    rx->pairing_active = true;
    rx->pairing_end_ms = now_ms + (int64_t)duration_sec * 1000;
}

bool ble_remote_rx_is_pairing(ble_remote_rx_t *rx, int64_t now_ms)
{
    if (!rx->pairing_active) return false;
    if (now_ms >= rx->pairing_end_ms) {
        rx->pairing_active = false;
        return false;
    }
    return true;
}

int ble_remote_rx_pairing_remain_sec(ble_remote_rx_t *rx, int64_t now_ms)
{
    if (!ble_remote_rx_is_pairing(rx, now_ms)) return 0;
    int64_t rem = (rx->pairing_end_ms - now_ms + 999) / 1000;
    return rem > 0 ? (int)rem : 0;
}

bool ble_remote_rx_unbind_id(ble_remote_rx_t *rx, uint32_t dev_id)
{
    int idx = find_slot(rx, dev_id);
    if (idx < 0) return false;
    // 紧凑前移，保持列表顺序稳定
    for (size_t i = (size_t)idx; i + 1u < BLE_REMOTE_MAX_BOUND; i++) {
        rx->slots[i] = rx->slots[i + 1u];
    }
    memset(&rx->slots[BLE_REMOTE_MAX_BOUND - 1u], 0, sizeof(rx->slots[0]));
    return true;
}

void ble_remote_rx_unbind(ble_remote_rx_t *rx)
{
    memset(rx->slots, 0, sizeof(rx->slots));
    rx->pairing_active = false;
}

ble_remote_res_t ble_remote_rx_process(ble_remote_rx_t *rx,
                                       const uint8_t *mfg, size_t mfg_len,
                                       int64_t now_ms,
                                       ble_remote_frame_t *out_frame)
{
    ble_remote_frame_t f;
    if (!ble_remote_decode(mfg, mfg_len, &f)) return BLE_REMOTE_RES_IGNORE;

    // 1) 配对窗口中收到 PAIR 指令 → 加入或刷新绑定表并关闭窗口
    if (f.cmd == BLE_REMOTE_CMD_PAIR) {
        if (!ble_remote_rx_is_pairing(rx, now_ms)) return BLE_REMOTE_RES_IGNORE;
        int idx = find_slot(rx, f.dev_id);
        if (idx < 0) {
            for (size_t i = 0; i < BLE_REMOTE_MAX_BOUND; i++) {
                if (rx->slots[i].dev_id == 0) {
                    idx = (int)i;
                    break;
                }
            }
        }
        if (idx < 0) {
            if (out_frame) *out_frame = f;
            return BLE_REMOTE_RES_FULL;
        }
        rx->slots[idx].dev_id = f.dev_id;
        rx->slots[idx].has_last_seq = true;
        rx->slots[idx].last_seq = f.seq;
        rx->slots[idx].last_rx_ms = now_ms;
        rx->pairing_active = false;
        if (out_frame) *out_frame = f;
        return BLE_REMOTE_RES_PAIRED;
    }

    // 2) 非配对指令：必须命中已绑定设备
    int idx = find_slot(rx, f.dev_id);
    if (idx < 0) return BLE_REMOTE_RES_IGNORE;

    // 3) 每设备独立 16-bit 滑动窗口去重（支持 65535 -> 0 回绕，并兼容遥控器换电/重启后 seq 从 1 重计）
    //    注：diff == 0 必须同样走 reboot_resync 判断，否则刚以 seq=1 配对后重启首帧会被提前吞掉
    ble_remote_slot_t *slot = &rx->slots[idx];
    if (slot->has_last_seq) {
        uint16_t diff = (uint16_t)(f.seq - slot->last_seq);
        if (diff == 0u || diff >= 0x8000u) {
            bool reboot_resync = ((now_ms - slot->last_rx_ms) >= 2000)
                              && (f.seq >= 1u && f.seq <= 32u);
            if (!reboot_resync) return BLE_REMOTE_RES_IGNORE;
        }
    }
    slot->has_last_seq = true;
    slot->last_seq = f.seq;
    slot->last_rx_ms = now_ms;

    if (out_frame) *out_frame = f;
    return BLE_REMOTE_RES_CMD;
}
