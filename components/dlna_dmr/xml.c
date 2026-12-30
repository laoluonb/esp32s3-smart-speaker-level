#include "internal.h"
#include <ctype.h>
static const char *codes[] = {"&amp;", "&lt;", "&gt;", "&quot;", "&apos;"};
static const char special[] = "&<>\"'";
char *escape(const char *s) {
  size_t size = 1;
  for (const char *p = s; *p; p++)
    size += strchr(special, *p) ? 6 : 1;
  char *result = malloc(size);
  if (!result)
    return NULL;
  char *o = result;
  while (*s) {
    const char *q = strchr(special, *s);
    if (q) {
      const char *c = codes[q - special];
      while (*c)
        *o++ = *c++;
    } else
      *o++ = *s;
    s++;
  }
  *o = 0;
  return result;
}
static void unescape(char *s) {
  char *out = s;
  while (*s) {
    if (*s == '&') {
      unsigned i = 0;
      while (i < 5 && strncmp(s, codes[i], strlen(codes[i])))
        i++;
      if (i < 5) {
        *out++ = special[i];
        s += strlen(codes[i]);
        continue;
      }
      if (s[1] == '#') {
        char *end;
        bool hex = s[2] == 'x' || s[2] == 'X';
        unsigned long n = strtoul(s + 2 + hex, &end, hex ? 16 : 10);
        if (*end == ';' && n && n <= 0x10ffff &&
            !(n >= 0xd800 && n <= 0xdfff)) {
          if (n < 128)
            *out++ = n;
          else {
            int k = n < 2048 ? 1 : n < 65536 ? 2 : 3;
            *out++ = (k == 1 ? 192 : k == 2 ? 224 : 240) | (n >> (6 * k));
            while (k) {
              k--;
              *out++ = 128 | ((n >> (6 * k)) & 63);
            }
          }
          s = end + 1;
          continue;
        }
      }
    }
    *out++ = *s++;
  }
  *out = 0;
}
static const char *tag(const char *xml, const char *name, bool close) {
  const char *p = xml;
  while ((p = strchr(p, '<'))) {
    p++;
    if ((*p == '/') != close)
      continue;
    p += close;
    const char *q = p;
    while (*q && *q != '>' && *q != '/' && !isspace((unsigned char)*q)) {
      if (*q == ':')
        p = q + 1;
      q++;
    }
    if (q - p == strlen(name) && !memcmp(p, name, q - p))
      return q;
    p = q;
  }
  return NULL;
}
int field(const char *xml, const char *name, char *out, size_t cap) {
  *out = 0;
  const char *p = tag(xml, name, false);
  if (!p || !(p = strchr(p, '>')))
    return 0;
  if (p[-1] == '/')
    return 1;
  p++;
  const char *q = tag(p, name, true);
  if (!q)
    return 0;
  while (q > p && *q != '<')
    q--;
  while (p < q && isspace((unsigned char)*p))
    p++;
  while (q > p && isspace((unsigned char)q[-1]))
    q--;
  bool cd =
      q - p >= 12 && !memcmp(p, "<![CDATA[", 9) && !memcmp(q - 3, "]]>", 3);
  if (cd) {
    p += 9;
    q -= 3;
  }
  size_t n = q - p;
  char *buf = n >= cap ? malloc(n + 1) : out;
  if (!buf)
    return -1;
  memcpy(buf, p, n);
  buf[n] = 0;
  if (!cd && buf[0] != '<')
    unescape(buf);
  if (buf == out)
    return 1;
  n = strlcpy(out, buf, cap);
  free(buf);
  return n >= cap ? -1 : 1;
}
uint32_t parse_clock(const char *s) {
  unsigned h, m, x;
  int used = 0;
  if (sscanf(s, "%u:%u:%u%n", &h, &m, &x, &used) != 3 || h > 1192 || m >= 60 ||
      x >= 60)
    return UINT32_MAX;
  unsigned ms = 0;
  if (s[used] == '.') {
    used++;
    for (int k = 100; k && isdigit((unsigned char)s[used]); k /= 10)
      ms += (s[used++] - '0') * k;
  }
  return ((h * 60 + m) * 60 + x) * 1000 + ms;
}
void metadata(char *xml, player_info_t *p) {
  if (!strncmp(xml, "&lt;", 4))
    unescape(xml);
  field(xml, "title", p->title, sizeof p->title);
  field(xml, "artist", p->artist, sizeof p->artist);
  if (!*p->artist)
    field(xml, "creator", p->artist, sizeof p->artist);
  field(xml, "album", p->album, sizeof p->album);
  const char *r = tag(xml, "res", false);
  if (!r)
    return;
  const char *end = strchr(r, '>');
  const char *a = strstr(r, "duration");
  if (!end || !a || a >= end)
    return;
  a += 8;
  while (a < end && strchr(" =\t\"'", *a))
    a++;
  uint32_t dur = parse_clock(a);
  if (dur != UINT32_MAX)
    p->duration_ms = dur;
}
