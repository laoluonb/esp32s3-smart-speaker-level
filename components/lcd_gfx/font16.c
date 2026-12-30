#include "font16.h"
extern const uint16_t data[] asm("_binary_font16_bin_start");
extern const uint8_t end[] asm("_binary_font16_bin_end");
size_t font16_count(void) {
  size_t n = data[0] | ((uint32_t)data[1] << 16);
  return n <= 65536 && (size_t)(end - (const uint8_t *)data) == 4 + 34 * n ? n
                                                                           : 0;
}
const uint16_t *font16_lookup(uint32_t cp, int *width) {
  static const uint16_t box[16] = {
      0,      0x7ffe, 0x4002, 0x4002, 0x4002, 0x4002, 0x4002, 0x4002,
      0x4002, 0x4002, 0x4002, 0x4002, 0x4002, 0x4002, 0x7ffe, 0};
  if (width)
    *width = cp >= 32 && cp <= 126 ? 8 : 16;
  const uint16_t *codes = data + 2;
  size_t count = font16_count(), lo = 0, hi = count;
  while (lo < hi) {
    size_t m = (lo + hi) / 2;
    if (codes[m] < cp)
      lo = m + 1;
    else
      hi = m;
  }
  return lo < count && codes[lo] == cp ? codes + count + 16 * lo : box;
}
