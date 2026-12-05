// dns_answer.h — DNS 应答报文构造（纯函数，不依赖 ESP-IDF，可在主机上测试）
#pragma once

#include <stddef.h>
#include <stdint.h>

// 从收到的 DNS 查询构造 A 记录应答。
//   query/query_len：UDP 收到的原始查询报文
//   ip             ：要应答的 IPv4 地址，4 字节网络字节序（如 192.168.4.1 → {192,168,4,1}）
//   answer/answer_cap：输出缓冲与容量
// 返回应答长度；返回 0 表示不应答（报文残缺、非 A 查询、QR=1 本身是应答、长度放不下）。
// 需要的空间是「查询长度 + 16」（应答记录 16 字节），所以 query_len > answer_cap - 16 直接丢弃。
size_t dns_build_a_answer(const uint8_t *query, size_t query_len,
                          const uint8_t ip[4], uint8_t *answer, size_t answer_cap);
