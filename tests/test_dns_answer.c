// tests/test_dns_answer.c — DNS 应答纯函数（main/dns_answer.c）的主机测试
//
// 该函数不依赖任何 IDF 接口，可直接在 PC 上编译验证报文构造与长度校验。
// 编译运行见 tests/run_tests.py。
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "dns_answer.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do {                                  \
    if (cond) { g_pass++; printf("PASS  " fmt "\n", ##__VA_ARGS__); } \
    else      { g_fail++; printf("FAIL  " fmt "  (%s:%d)\n", ##__VA_ARGS__, __FILE__, __LINE__); } \
} while (0)

// 正常 A 查询：ID=0xABCD，RD=1，问题 www.example.com IN A
static const uint8_t k_query_a[] = {
    0xAB, 0xCD,             // 事务 ID
    0x01, 0x00,             // 标志：RD=1
    0x00, 0x01,             // QDCOUNT=1
    0x00, 0x00,             // ANCOUNT=0
    0x00, 0x00,             // NSCOUNT=0
    0x00, 0x00,             // ARCOUNT=0
    0x03, 'w', 'w', 'w',
    0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
    0x03, 'c', 'o', 'm',
    0x00,
    0x00, 0x01,             // QTYPE=A
    0x00, 0x01,             // QCLASS=IN
};

#define QTYPE_OFF  (sizeof(k_query_a) - 4)   // 问题段里 QTYPE 的偏移
#define QCLASS_OFF (sizeof(k_query_a) - 2)

static const uint8_t k_ip[4] = { 192, 168, 4, 1 };

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

// 正常 A 查询：应答、IP 正确、TYPE 与问题一致
static void test_a_query(void)
{
    uint8_t out[512];
    memset(out, 0xA5, sizeof(out));

    size_t n = dns_build_a_answer(k_query_a, sizeof(k_query_a), k_ip, out, sizeof(out));
    CHECK(n == sizeof(k_query_a) + 16,
          "A 查询得到应答，长度 = 查询 %u + 16（实际 %u）",
          (unsigned)sizeof(k_query_a), (unsigned)n);
    if (n != sizeof(k_query_a) + 16) return;   // 长度不对就不看后面的字段

    CHECK(out[0] == 0xAB && out[1] == 0xCD, "事务 ID 原样保留（实际 %02X%02X）",
          (unsigned)out[0], (unsigned)out[1]);
    CHECK((out[2] & 0x80) != 0, "应答 QR=1");
    CHECK((out[2] & 0x01) == (k_query_a[2] & 0x01), "应答保留查询的 RD 位");
    CHECK((out[3] & 0x80) != 0, "应答 RA=1");
    CHECK(be16(&out[6]) == 1, "ANCOUNT=1（实际 %u）", (unsigned)be16(&out[6]));
    CHECK(be16(&out[8]) == 0 && be16(&out[10]) == 0, "NSCOUNT=ARCOUNT=0");
    CHECK(memcmp(&out[12], &k_query_a[12], sizeof(k_query_a) - 12) == 0, "问题段原样保留");

    const uint8_t *rr = &out[sizeof(k_query_a)];
    CHECK(rr[0] == 0xC0 && rr[1] == 0x0C, "应答名指向问题名（实际 %02X%02X）",
          (unsigned)rr[0], (unsigned)rr[1]);
    CHECK(be16(rr + 2) == be16(&k_query_a[QTYPE_OFF]) && be16(rr + 2) == 1,
          "应答 TYPE 与问题 TYPE 一致且为 A（问题 %u，应答 %u）",
          (unsigned)be16(&k_query_a[QTYPE_OFF]), (unsigned)be16(rr + 2));
    CHECK(be16(rr + 4) == be16(&k_query_a[QCLASS_OFF]) && be16(rr + 4) == 1,
          "应答 CLASS 与问题一致且为 IN");
    CHECK(be16(rr + 10) == 4, "RDLENGTH=4（实际 %u）", (unsigned)be16(rr + 10));
    CHECK(memcmp(rr + 12, k_ip, 4) == 0,
          "应答 IP=%u.%u.%u.%u", (unsigned)rr[12], (unsigned)rr[13],
          (unsigned)rr[14], (unsigned)rr[15]);
}

// AAAA 查询：不应答
static void test_aaaa_query(void)
{
    uint8_t q[sizeof(k_query_a)];
    memcpy(q, k_query_a, sizeof(q));
    q[QTYPE_OFF] = 0x00;
    q[QTYPE_OFF + 1] = 0x1C;   // QTYPE=AAAA

    uint8_t out[512];
    size_t n = dns_build_a_answer(q, sizeof(q), k_ip, out, sizeof(out));
    CHECK(n == 0, "AAAA 查询不应答（实际返回 %u）", (unsigned)n);
}

// QR=1 的报文本身就是应答：不应答
static void test_qr_set(void)
{
    uint8_t q[sizeof(k_query_a)];
    memcpy(q, k_query_a, sizeof(q));
    q[2] |= 0x80;

    uint8_t out[512];
    size_t n = dns_build_a_answer(q, sizeof(q), k_ip, out, sizeof(out));
    CHECK(n == 0, "QR=1 的报文不应答（实际返回 %u）", (unsigned)n);
}

// 非零 opcode（如 IQUERY/UPDATE）：不应答
static void test_nonzero_opcode(void)
{
    uint8_t q[sizeof(k_query_a)];
    uint8_t out[512];

    memcpy(q, k_query_a, sizeof(q));
    q[2] = 0x08;   // IQUERY (opcode=1)
    size_t n = dns_build_a_answer(q, sizeof(q), k_ip, out, sizeof(out));
    CHECK(n == 0, "IQUERY (opcode=1) 不应答（实际返回 %u）", (unsigned)n);

    memcpy(q, k_query_a, sizeof(q));
    q[2] = 0x28;   // UPDATE (opcode=5)
    n = dns_build_a_answer(q, sizeof(q), k_ip, out, sizeof(out));
    CHECK(n == 0, "UPDATE (opcode=5) 不应答（实际返回 %u）", (unsigned)n);
}

// 超长查询：丢弃且不写越界；恰好等于「缓冲-16」时仍正常应答
static void test_length_limit(void)
{
    uint8_t q[128];
    memset(q, 0, sizeof(q));
    memcpy(q, k_query_a, sizeof(k_query_a));   // 合法问题段，后续补 0 字节

    uint8_t out[64];
    memset(out, 0x5A, sizeof(out));

    size_t too_long = sizeof(out) - 16 + 1;    // 超过「应答缓冲长度 - 16」1 字节
    size_t n = dns_build_a_answer(q, too_long, k_ip, out, sizeof(out));
    CHECK(n == 0, "查询 %u 字节 > 缓冲 %u - 16 时不应答（实际返回 %u）",
          (unsigned)too_long, (unsigned)sizeof(out), (unsigned)n);

    bool intact = true;
    for (size_t i = 0; i < sizeof(out); i++) {
        if (out[i] != 0x5A) { intact = false; break; }
    }
    CHECK(intact, "超长查询被丢弃时未写应答缓冲（无越界）");

    memset(out, 0x5A, sizeof(out));
    size_t exact = sizeof(out) - 16;           // 边界：正好放得下
    n = dns_build_a_answer(q, exact, k_ip, out, sizeof(out));
    CHECK(n == sizeof(k_query_a) + 16,
          "查询正好等于缓冲 - 16 时仍应答（实际返回 %u）", (unsigned)n);

    bool tail_intact = true;
    for (size_t i = n; i < sizeof(out); i++) {
        if (out[i] != 0x5A) { tail_intact = false; break; }
    }
    CHECK(tail_intact, "应答只写了自己那一段，没有越界写缓冲尾部");
}

int main(void)
{
    printf("=== dns_answer ===\n");
    test_a_query();
    test_aaaa_query();
    test_qr_set();
    test_nonzero_opcode();
    test_length_limit();

    printf("--- dns_answer: %d passed, %d failed ---\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
