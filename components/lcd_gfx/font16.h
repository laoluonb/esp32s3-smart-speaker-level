#pragma once
#include <stddef.h>
#include <stdint.h>

// LCD Han 16：每一行 uint16_t，bit15 对应最左侧像素。
// 可见 ASCII 8×16，其他字符 16×16。未收录字符显示方框。
const uint16_t *font16_lookup(uint32_t codepoint, int *width);
size_t font16_count(void);
