#include "esp_heap_caps.h"
#include "esp_log.h"
#include "internal.h"
#include "lwip/sockets.h"
#include "wifi_manager.h"
#include <ctype.h>
#include <strings.h>
#define GROUP "239.255.255.250"
typedef struct {
  char packet[800], buf[1536];
} ssdp_buffers;
static ssdp_buffers *mem;
static const char *targets[] = {"upnp:rootdevice",
                                uuid,
                                DMR,
                                URN "AVTransport:1",
                                URN "RenderingControl:1",
                                URN "ConnectionManager:1"};
static void send_one(int fd, struct sockaddr_in *to, int i, const char *ip,
                     bool alive) {
  char *packet = mem->packet;
  int n = snprintf(packet, sizeof mem->packet,
                   "%sCACHE-CONTROL: max-age=1800\r\nLOCATION: "
                   "http://%s:8080/description.xml\r\nSERVER: ESP32/1.0 "
                   "UPnP/1.0 S3-DMR/1.0\r\n%s: %s\r\nUSN: %s%s%s\r\n\r\n",
                   alive ? "NOTIFY * HTTP/1.1\r\nHOST: " GROUP
                           ":1900\r\nNTS: ssdp:alive\r\n"
                         : "HTTP/1.1 200 OK\r\nEXT:\r\n",
                   ip, alive ? "NT" : "ST", targets[i], uuid,
                   i == 1 ? "" : "::", i == 1 ? "" : targets[i]);
  sendto(fd, packet, n, 0, (struct sockaddr *)to, sizeof *to);
}
void ssdp(void *arg) {
  while (!(mem = heap_caps_malloc(sizeof(*mem),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)))
    vTaskDelay(pdMS_TO_TICKS(1000));
  struct sockaddr_in group = {.sin_family = AF_INET,
                              .sin_port = htons(1900),
                              .sin_addr.s_addr = inet_addr(GROUP)},
                     local = group;
  local.sin_addr.s_addr = INADDR_ANY;
  for (;;) {
    vTaskDelay(300);
    esp_netif_ip_info_t ip = wifi_manager_ip();
    if (!ip.ip.addr)
      continue;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0)
      continue;
    int reuse = 1;
    uint8_t ttl = 2;
    struct in_addr iface = {.s_addr = ip.ip.addr};
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof iface);
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    struct timeval tv = {.tv_usec = 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct ip_mreq m = {.imr_multiaddr = group.sin_addr,
                        .imr_interface.s_addr = ip.ip.addr};
    if (bind(fd, (struct sockaddr *)&local, sizeof local) ||
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m)) {
      close(fd);
      continue;
    }
    char addr[20];
    snprintf(addr, sizeof addr, IPSTR, IP2STR(&ip.ip));
    ESP_LOGI("ssdp", "joined %s on %s", GROUP, addr);
    int64_t next = 0;
    while (wifi_manager_ip().ip.addr == ip.ip.addr) {
      int64_t now = esp_timer_get_time();
      if (now >= next) {
        for (int i = 0; i < 6; i++)
          send_one(fd, &group, i, addr, true);
        next = now + (next ? 600000000 : 2000000);
      }
      struct sockaddr_in remote;
      socklen_t len = sizeof remote;
      char *buf = mem->buf;
      int n = recvfrom(fd, buf, sizeof mem->buf - 1, 0,
                       (struct sockaddr *)&remote, &len);
      if (n < 10)
        continue;
      buf[n] = 0;
      if (strncasecmp(buf, "M-SEARCH ", 9))
        continue;
      char *save = NULL;
      for (char *l = strtok_r(buf, "\r\n", &save); l;
           l = strtok_r(NULL, "\r\n", &save)) {
        if (strncasecmp(l, "ST:", 3))
          continue;
        l += 3;
        while (isspace((unsigned char)*l))
          l++;
        l[strcspn(l, " \t")] = 0;
        for (int i = 0; i < 6; i++)
          if (!strcasecmp(l, "ssdp:all") || !strcasecmp(l, targets[i]))
            send_one(fd, &remote, i, addr, false);
        break;
      }
    }
    close(fd);
  }
}
