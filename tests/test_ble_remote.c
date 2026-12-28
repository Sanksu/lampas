// test_ble_remote.c — CH592F 无线旋钮 BLE 广播协议与接收状态机主机测试
#include <stdio.h>
#include <string.h>
#include "ble_remote_proto.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

static void test_encode_decode_and_tamper(void)
{
    ble_remote_frame_t in = {
        .dev_id = 0x1234ABCDu,
        .seq    = 42,
        .cmd    = BLE_REMOTE_CMD_ROTATE,
        .arg    = -3,
    };
    uint8_t buf[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_encode(&in, buf);

    ble_remote_frame_t out;
    CHECK(ble_remote_decode(buf, sizeof(buf), &out), "正常帧解码通过");
    CHECK(out.dev_id == in.dev_id && out.seq == in.seq &&
          out.cmd == in.cmd && out.arg == -3,
          "解码字段与有符号 arg 完全一致（arg=%d）", out.arg);

    // 任意篡改 1 字节必须触发 MIC/头校验失败
    int rejected = 0;
    for (size_t i = 0; i < sizeof(buf); i++) {
        uint8_t bad[BLE_REMOTE_PAYLOAD_LEN];
        memcpy(bad, buf, sizeof(buf));
        bad[i] ^= 0x01u;
        if (!ble_remote_decode(bad, sizeof(bad), &out)) rejected++;
    }
    CHECK(rejected == (int)sizeof(buf),
          "任意单字节篡改全部被拒（%d/%d）", rejected, (int)sizeof(buf));

    // dev_id = 0 非法
    ble_remote_frame_t zero_id = in;
    zero_id.dev_id = 0;
    ble_remote_encode(&zero_id, buf);
    CHECK(!ble_remote_decode(buf, sizeof(buf), &out), "dev_id=0 被拒绝");
}

static void test_extract_mfg_from_adv(void)
{
    ble_remote_frame_t in = { 0xCAFEBABEu, 1, BLE_REMOTE_CMD_SHORT_PRESS, 0 };
    uint8_t mfg[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_encode(&in, mfg);

    // 构造标准 BLE 广播包：Flags AD (3B) + Manufacturer AD (16B)
    uint8_t adv[19];
    adv[0] = 2; adv[1] = 0x01; adv[2] = 0x06;
    adv[3] = (uint8_t)(1 + BLE_REMOTE_PAYLOAD_LEN);
    adv[4] = 0xFF;
    memcpy(&adv[5], mfg, BLE_REMOTE_PAYLOAD_LEN);

    const uint8_t *p = NULL;
    size_t len = 0;
    CHECK(ble_remote_extract_mfg(adv, sizeof(adv), &p, &len), "成功从广播包提取 0xFF 段");
    CHECK(len == BLE_REMOTE_PAYLOAD_LEN, "提取长度等于 14 字节（实际 %u）", (unsigned)len);

    ble_remote_frame_t out;
    CHECK(ble_remote_decode(p, len, &out) && out.dev_id == 0xCAFEBABEu,
          "提取出的净荷可直接通过协议解码");
}

static void test_pairing_and_binding(void)
{
    ble_remote_rx_t rx;
    ble_remote_rx_init(&rx, 0);

    uint8_t buf[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_frame_t out;

    // 未绑定时普通控制帧被忽略
    ble_remote_frame_t f_cmd = { 0x11223344u, 1, BLE_REMOTE_CMD_LONG_PRESS, 0 };
    ble_remote_encode(&f_cmd, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 1000, &out) == BLE_REMOTE_RES_IGNORE,
          "未绑定时忽略普通指令");

    // 未开配对窗口时 PAIR 帧被忽略
    ble_remote_frame_t f_pair = { 0x11223344u, 2, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&f_pair, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 1000, &out) == BLE_REMOTE_RES_IGNORE,
          "未开配对窗口时忽略 PAIR");

    // 开启 30s 配对窗口后接受 PAIR 并自动关闭窗口
    ble_remote_rx_start_pairing(&rx, 1000, 30);
    CHECK(ble_remote_rx_is_pairing(&rx, 5000), "配对窗口 5s 时仍开启");
    CHECK(ble_remote_rx_pairing_remain_sec(&rx, 5000) == 26, "剩余秒数计算准确（26s）");
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 5000, &out) == BLE_REMOTE_RES_PAIRED,
          "配对窗口内收到 PAIR 返回 PAIRED");
    CHECK(ble_remote_rx_first_id(&rx) == 0x11223344u && ble_remote_rx_count(&rx) == 1,
          "首个绑定 ID 已更新为 0x11223344 且数量为 1");
    CHECK(!ble_remote_rx_is_pairing(&rx, 5001), "配对成功后自动关闭配对窗口");

    // 另一设备 ID 的帧被拒绝
    ble_remote_frame_t f_other = { 0x99887766u, 10, BLE_REMOTE_CMD_LONG_PRESS, 0 };
    ble_remote_encode(&f_other, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 6000, &out) == BLE_REMOTE_RES_IGNORE,
          "未绑定的陌生设备 ID 被拒绝");

    // 解绑后恢复忽略
    ble_remote_rx_unbind(&rx);
    ble_remote_frame_t f_after = { 0x11223344u, 10, BLE_REMOTE_CMD_LONG_PRESS, 0 };
    ble_remote_encode(&f_after, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 7000, &out) == BLE_REMOTE_RES_IGNORE,
          "解绑后不再响应旧设备");
}

static void test_multi_remote_and_extended_cmds(void)
{
    ble_remote_rx_t rx;
    ble_remote_rx_init(&rx, 0);

    uint8_t buf[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_frame_t out;
    const uint32_t dev_knob = 0x11111111u;
    const uint32_t dev_wand = 0x22222222u;
    const uint32_t dev_3    = 0x33333333u;
    const uint32_t dev_4    = 0x44444444u;
    const uint32_t dev_5    = 0x55555555u;

    // 依次配对 2 个设备（旋钮 + 手势魔杖）
    ble_remote_rx_start_pairing(&rx, 1000, 30);
    ble_remote_frame_t p1 = { dev_knob, 1, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p1, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 1100, &out) == BLE_REMOTE_RES_PAIRED,
          "配对第 1 个设备（旋钮）成功");

    ble_remote_rx_start_pairing(&rx, 2000, 30);
    ble_remote_frame_t p2 = { dev_wand, 50, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p2, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 2100, &out) == BLE_REMOTE_RES_PAIRED,
          "配对第 2 个设备（魔杖）成功");
    CHECK(ble_remote_rx_count(&rx) == 2, "已绑定 2 个设备（实际 %u）",
          (unsigned)ble_remote_rx_count(&rx));

    // 重复配对已存在的设备不占新槽
    ble_remote_rx_start_pairing(&rx, 2500, 30);
    ble_remote_frame_t p2_again = { dev_wand, 51, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p2_again, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 2600, &out) == BLE_REMOTE_RES_PAIRED
          && ble_remote_rx_count(&rx) == 2,
          "重复配对同设备不增加槽位");

    // 两个设备各自独立维护 seq，互不干扰
    ble_remote_frame_t c_wand = { dev_wand, 52, BLE_REMOTE_CMD_POWER_ON, 0 };
    ble_remote_encode(&c_wand, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 3000, &out) == BLE_REMOTE_RES_CMD
          && out.cmd == BLE_REMOTE_CMD_POWER_ON,
          "魔杖 POWER_ON 指令被正确接受");

    ble_remote_frame_t c_knob = { dev_knob, 2, BLE_REMOTE_CMD_ROTATE, 1 };
    ble_remote_encode(&c_knob, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 3020, &out) == BLE_REMOTE_RES_CMD
          && out.dev_id == dev_knob && out.seq == 2,
          "旋钮低 seq=2 不受魔杖高 seq=52 影响");

    // 扩展手势指令编解码与带符号参数校验
    const struct { uint8_t cmd; int8_t arg; } ext_cases[] = {
        { BLE_REMOTE_CMD_POWER_OFF,  0 },
        { BLE_REMOTE_CMD_PRESET_IDX, 3 },
        { BLE_REMOTE_CMD_BRIGHT_ALL, -4 },
        { BLE_REMOTE_CMD_WARM_SHIFT, 2 },
        { BLE_REMOTE_CMD_SET_PCT_Y,  80 },
        { BLE_REMOTE_CMD_SET_PCT_W,  15 },
    };
    int ext_ok = 0;
    for (size_t i = 0; i < sizeof(ext_cases) / sizeof(ext_cases[0]); i++) {
        ble_remote_frame_t f = { dev_wand, (uint16_t)(60 + i), ext_cases[i].cmd, ext_cases[i].arg };
        ble_remote_encode(&f, buf);
        if (ble_remote_rx_process(&rx, buf, sizeof(buf), 4000 + (int64_t)i * 50, &out) == BLE_REMOTE_RES_CMD
            && out.cmd == ext_cases[i].cmd && out.arg == ext_cases[i].arg) {
            ext_ok++;
        }
    }
    CHECK(ext_ok == 6, "全部 6 种扩展手势指令码与参数正确通过（%d/6）", ext_ok);

    // 填满 4 个槽后，第 5 个新设备被拒并返回 FULL（不覆盖旧设备）
    ble_remote_rx_start_pairing(&rx, 5000, 30);
    ble_remote_frame_t p3 = { dev_3, 1, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p3, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 5100, &out) == BLE_REMOTE_RES_PAIRED, "配对第 3 个设备成功");

    ble_remote_rx_start_pairing(&rx, 5200, 30);
    ble_remote_frame_t p4 = { dev_4, 1, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p4, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 5300, &out) == BLE_REMOTE_RES_PAIRED, "配对第 4 个设备成功");

    ble_remote_rx_start_pairing(&rx, 5400, 30);
    ble_remote_frame_t p5 = { dev_5, 1, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p5, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 5500, &out) == BLE_REMOTE_RES_FULL,
          "满 4 个设备后第 5 个返回 FULL");
    CHECK(ble_remote_rx_count(&rx) == BLE_REMOTE_MAX_BOUND, "满槽时未覆盖已有设备");

    // 精准解绑单个设备后，保留其余设备并释放空槽
    CHECK(ble_remote_rx_unbind_id(&rx, dev_knob), "精准解绑 dev_knob 成功");
    CHECK(!ble_remote_rx_unbind_id(&rx, dev_knob), "重复解绑不存在设备返回 false");
    CHECK(ble_remote_rx_count(&rx) == 3, "精准解绑后剩余 3 个设备");

    ble_remote_frame_t c_knob_dead = { dev_knob, 3, BLE_REMOTE_CMD_ROTATE, 1 };
    ble_remote_encode(&c_knob_dead, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 6000, &out) == BLE_REMOTE_RES_IGNORE,
          "被解绑的旋钮不再响应");

    ble_remote_frame_t c_wand_alive = { dev_wand, 100, BLE_REMOTE_CMD_POWER_OFF, 0 };
    ble_remote_encode(&c_wand_alive, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 6020, &out) == BLE_REMOTE_RES_CMD,
          "未被解绑的魔杖继续正常响应");
}

static void test_seq_dedup_and_wraparound(void)
{
    ble_remote_rx_t rx;
    ble_remote_rx_init(&rx, 0xAABBCCDDu);

    uint8_t buf[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_frame_t out;

    // 同一动作连发 6 帧相同 seq=65534：仅首帧生效，其余 5 帧去重
    ble_remote_frame_t f = { 0xAABBCCDDu, 65534, BLE_REMOTE_CMD_ROTATE, 2 };
    ble_remote_encode(&f, buf);
    int accepted = 0;
    for (int i = 0; i < 6; i++) {
        if (ble_remote_rx_process(&rx, buf, sizeof(buf), 1000 + i * 20, &out) == BLE_REMOTE_RES_CMD) {
            accepted++;
        }
    }
    CHECK(accepted == 1, "同 seq 连发 6 帧只执行 1 次（实际 %d）", accepted);

    // 16-bit 回绕：65534 -> 65535 -> 0 -> 1 均应视为新帧
    uint16_t seqs[3] = { 65535, 0, 1 };
    int wrap_ok = 0;
    for (int i = 0; i < 3; i++) {
        f.seq = seqs[i];
        ble_remote_encode(&f, buf);
        if (ble_remote_rx_process(&rx, buf, sizeof(buf), 2000 + i * 100, &out) == BLE_REMOTE_RES_CMD) {
            wrap_ok++;
        }
    }
    CHECK(wrap_ok == 3, "16-bit seq 回绕 65535->0->1 全部正确接受（%d/3）", wrap_ok);

    // 旧 seq（如 65535）在回绕后被拒绝
    f.seq = 65535;
    ble_remote_encode(&f, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 3000, &out) == BLE_REMOTE_RES_IGNORE,
          "回绕后的旧 seq=65535 被丢弃");

    // 遥控器运行到高 seq=500 后换电/重启（seq 从 1 重新计数）：
    // 500ms 内仍防重放，静默 >=2s 后自动重同步接受 seq=1
    f.seq = 500;
    ble_remote_encode(&f, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 4000, &out) == BLE_REMOTE_RES_CMD,
          "高 seq=500 正常接收");
    f.seq = 1;
    ble_remote_encode(&f, buf);
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 4500, &out) == BLE_REMOTE_RES_IGNORE,
          "2 秒内低 seq=1 仍按旧包拦截");
    CHECK(ble_remote_rx_process(&rx, buf, sizeof(buf), 6500, &out) == BLE_REMOTE_RES_CMD
          && out.seq == 1,
          "静默超过 2 秒后遥控器重启 seq=1 自动重同步生效");

    // R-05: 刚以 seq=1 配对完成后换电重启再发 seq=1：2 秒内忽略，>=2 秒必须重同步接受
    ble_remote_rx_t rx2;
    ble_remote_rx_init(&rx2, 0);
    ble_remote_rx_start_pairing(&rx2, 1000, 30);
    ble_remote_frame_t p_seq1 = { 0x12345678u, 1, BLE_REMOTE_CMD_PAIR, 0 };
    ble_remote_encode(&p_seq1, buf);
    CHECK(ble_remote_rx_process(&rx2, buf, sizeof(buf), 1100, &out) == BLE_REMOTE_RES_PAIRED,
          "以 seq=1 完成配对");
    ble_remote_frame_t c_seq1 = { 0x12345678u, 1, BLE_REMOTE_CMD_LONG_PRESS, 0 };
    ble_remote_encode(&c_seq1, buf);
    CHECK(ble_remote_rx_process(&rx2, buf, sizeof(buf), 2000, &out) == BLE_REMOTE_RES_IGNORE,
          "seq=1 配对后 2 秒内同 seq=1 仍被去重忽略");
    CHECK(ble_remote_rx_process(&rx2, buf, sizeof(buf), 3200, &out) == BLE_REMOTE_RES_CMD
          && out.seq == 1 && out.cmd == BLE_REMOTE_CMD_LONG_PRESS,
          "seq=1 配对后静默 >=2 秒，重启首帧 seq=1 自动重同步生效");

    // 无符号差半窗口边界：diff == 0x8000u 拒收，diff == 0x7FFFu 接受
    ble_remote_rx_t rx3;
    ble_remote_rx_init(&rx3, 0xCAFE0001u);
    ble_remote_frame_t fb = { 0xCAFE0001u, 1000, BLE_REMOTE_CMD_ROTATE, 1 };
    ble_remote_encode(&fb, buf);
    CHECK(ble_remote_rx_process(&rx3, buf, sizeof(buf), 1000, &out) == BLE_REMOTE_RES_CMD,
          "半窗口边界基准帧 seq=1000 接受");
    fb.seq = (uint16_t)(1000u + 0x8000u);
    ble_remote_encode(&fb, buf);
    CHECK(ble_remote_rx_process(&rx3, buf, sizeof(buf), 1100, &out) == BLE_REMOTE_RES_IGNORE,
          "半窗口边界 diff=0x8000 被拒收");
    fb.seq = (uint16_t)(1000u + 0x7FFFu);
    ble_remote_encode(&fb, buf);
    CHECK(ble_remote_rx_process(&rx3, buf, sizeof(buf), 1200, &out) == BLE_REMOTE_RES_CMD
          && out.seq == (uint16_t)(1000u + 0x7FFFu),
          "半窗口边界 diff=0x7FFF 被接受");
}

int main(void)
{
    printf("=== ble_remote_proto 主机测试 ===\n\n");
    test_encode_decode_and_tamper();
    test_extract_mfg_from_adv();
    test_pairing_and_binding();
    test_multi_remote_and_extended_cmds();
    test_seq_dedup_and_wraparound();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
