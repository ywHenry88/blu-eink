#include "discovery.h"
#include <string.h>
#include <stdio.h>
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

// BEK1 + random nonce. Replies append HTTP port and publication time in network order.
bool studio_discover(char *url, size_t size)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (!sta || esp_netif_get_ip_info(sta, &info) != ESP_OK || !info.ip.addr) return false;

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return false;
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on)) != 0) {
        close(fd);
        return false;
    }
    struct sockaddr_in dst = {
        .sin_family = AF_INET, .sin_port = htons(50505),
        .sin_addr.s_addr = info.ip.addr | ~info.netmask.addr
    };
    uint8_t query[8] = {'B', 'E', 'K', '1'};
    esp_fill_random(query + 4, 4);
    uint32_t newest = 0, best_ip = 0;
    uint16_t best_port = 0;
    for (int attempt = 0; attempt < 2 && !best_port; ++attempt) {
        if (sendto(fd, query, sizeof(query), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) break;
        int64_t deadline = esp_timer_get_time() + 550000;
        for (;;) {
            int64_t left = deadline - esp_timer_get_time();
            if (left <= 0) break;
            struct timeval timeout = { .tv_usec = (long)left };
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(fd, &reads);
            if (select(fd + 1, &reads, NULL, NULL, &timeout) <= 0) break;
            struct sockaddr_in peer;
            socklen_t len = sizeof(peer);
            uint8_t reply[15];
            int n = recvfrom(fd, reply, sizeof(reply), 0, (struct sockaddr *)&peer, &len);
            if (n != 14 || memcmp(reply, query, sizeof(query)) != 0 ||
                peer.sin_port != dst.sin_port ||
                ((peer.sin_addr.s_addr ^ info.ip.addr) & info.netmask.addr)) continue;
            uint16_t port;
            uint32_t stamp;
            memcpy(&port, reply + 8, sizeof(port));
            memcpy(&stamp, reply + 10, sizeof(stamp));
            stamp = ntohl(stamp);
            if (port && (!best_port || stamp > newest ||
                         (stamp == newest && ntohl(peer.sin_addr.s_addr) < ntohl(best_ip)))) {
                newest = stamp;
                best_ip = peer.sin_addr.s_addr;
                best_port = ntohs(port);
            }
        }
    }
    close(fd);
    if (!best_port) return false;
    char host[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &best_ip, host, sizeof(host))) return false;
    int used = snprintf(url, size, "http://%s:%u", host, (unsigned)best_port);
    return used > 0 && (size_t)used < size;
}
