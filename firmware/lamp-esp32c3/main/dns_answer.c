// dns_answer.c — DNS 应答报文构造（纯函数：只依赖 string.h，便于主机测试）
#include "dns_answer.h"

#include <string.h>

#define DNS_HDR_LEN       12   // 事务 ID/标志/四个计数字段
#define DNS_ANSWER_EXTRA  16   // 一条 A 记录的固定开销：名指针 2 + TYPE 2 + CLASS 2 + TTL 4 + RDLEN 2 + RDATA 4
#define DNS_TYPE_A         1

size_t dns_build_a_answer(const uint8_t *query, size_t query_len,
                          const uint8_t ip[4], uint8_t *answer, size_t answer_cap)
{
    if (!query || !ip || !answer) return 0;
    if (query_len < DNS_HDR_LEN) return 0;
    if (query[2] & 0x80) return 0;                 // QR=1：这本身就是应答，不再应答
    if (query[2] & 0x78) return 0;                 // 仅应答标准查询 (opcode == 0)
    if (answer_cap < DNS_ANSWER_EXTRA) return 0;
    if (query_len > answer_cap - DNS_ANSWER_EXTRA) return 0;   // 放不下就丢弃，避免写越界
    if (query[4] != 0 || query[5] != 1) return 0;  // 只处理恰好一个问题的查询

    // 跳过问题名：若干「长度字节 + 标签」，以 0 结尾。
    // 压缩指针（高两位为 1）在问题段里不应出现，遇到就当作无法解析直接丢弃。
    size_t p = DNS_HDR_LEN;
    while (p < query_len && query[p] != 0) {
        if ((query[p] & 0xC0) != 0) return 0;
        p += 1u + query[p];
    }
    if (p >= query_len) return 0;                  // 名字没有结束符
    p++;                                           // 越过结束符
    if (p + 4 > query_len) return 0;               // QTYPE/QCLASS 残缺

    const uint8_t *qtype = &query[p];
    const uint8_t *qclass = &query[p + 2];
    if ((((uint16_t)qtype[0] << 8) | qtype[1]) != DNS_TYPE_A) return 0;   // AAAA/MX/... 一律不应答
    if ((((uint16_t)qclass[0] << 8) | qclass[1]) != 1) return 0;          // 只应答 IN 类

    size_t q_end = p + 4;

    // 应答 = 原样保留的头部与问题段 + 一条 A 记录
    memcpy(answer, query, q_end);
    answer[2] = 0x80 | (query[2] & 0x01);   // QR=1、opcode=0、保留查询的 RD 位
    answer[3] = 0x80;                       // RA=1、RCODE=0
    answer[6] = 0; answer[7] = 1;           // ANCOUNT=1
    answer[8] = answer[9] = answer[10] = answer[11] = 0;   // NSCOUNT=ARCOUNT=0

    uint8_t *a = answer + q_end;
    *a++ = 0xC0; *a++ = 0x0C;               // 名字指针 → 问题名（偏移 12）
    *a++ = qtype[0]; *a++ = qtype[1];       // TYPE 与问题一致
    *a++ = qclass[0]; *a++ = qclass[1];
    *a++ = 0; *a++ = 0; *a++ = 0; *a++ = 60; // TTL 60s
    *a++ = 0; *a++ = 4;                      // RDLENGTH
    memcpy(a, ip, 4);
    a += 4;

    return (size_t)(a - answer);
}
