// font6x8.h — 6x8 ASCII 点阵字体（列式，每字符 6 字节，LSB 在上）
#pragma once
#include <stdint.h>

// 覆盖 0x20..0x7E。返回指向 6 字节字形（列优先，每列 1 字节，bit0=顶行）
const uint8_t *font6x8_get(char c);
