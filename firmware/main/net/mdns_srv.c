#include "mdns_srv.h"

#include <ctype.h>
#include <string.h>

// Decode one DNS name from pkt[offset..pkt_len) into dot-separated lowercase ascii.
// Advances *next_off past the name field in the question section.
static bool decode_qname(const uint8_t *pkt, size_t pkt_len, size_t offset,
                         char *name_out, size_t name_cap, size_t *next_off)
{
    size_t pos = offset;
    size_t out_i = 0;
    bool jumped = false;
    size_t end_pos = 0;
    int hops = 0;

    while (pos < pkt_len && hops < 12) {
        uint8_t len = pkt[pos];
        if (len == 0) {
            if (!jumped) end_pos = pos + 1;
            if (out_i < name_cap) name_out[out_i] = '\0';
            else return false;
            if (next_off) *next_off = end_pos;
            return out_i > 0;
        }
        if ((len & 0xC0u) == 0xC0u) {
            if (pos + 1 >= pkt_len) return false;
            if (!jumped) end_pos = pos + 2;
            jumped = true;
            pos = ((size_t)(len & 0x3Fu) << 8) | pkt[pos + 1];
            hops++;
            continue;
        }
        if (len > 63 || pos + 1 + len > pkt_len) return false;
        if (out_i > 0) {
            if (out_i + 1 >= name_cap) return false;
            name_out[out_i++] = '.';
        }
        if (out_i + len >= name_cap) return false;
        for (uint8_t i = 0; i < len; i++) {
            name_out[out_i++] = (char)tolower((unsigned char)pkt[pos + 1 + i]);
        }
        pos += 1 + len;
    }
    return false;
}

static bool is_our_hostname(const char *qname, const uint8_t **wire_out, size_t *wire_len)
{
    static const uint8_t k_sailsight_wire[] = "\x09sailsight\x05local\x00";
    static const uint8_t k_aisdisplay_wire[] = "\x0bais-display\x05local\x00";
    if (strcmp(qname, "sailsight.local") == 0) {
        *wire_out = k_sailsight_wire;
        *wire_len = sizeof(k_sailsight_wire) - 1;
        return true;
    }
    if (strcmp(qname, "ais-display.local") == 0) {
        *wire_out = k_aisdisplay_wire;
        *wire_len = sizeof(k_aisdisplay_wire) - 1;
        return true;
    }
    return false;
}

size_t mdns_build_reply(const uint8_t *pkt, size_t pkt_len, uint32_t ip_be,
                        uint8_t *out, size_t out_cap, bool *unicast_reply)
{
    if (unicast_reply) *unicast_reply = false;
    if (!pkt || !out || pkt_len < 12 || out_cap < 128 || ip_be == 0) return 0;

    uint16_t flags = ((uint16_t)pkt[2] << 8) | pkt[3];
    if (flags & 0x8000u) return 0; // ignore responses

    uint16_t qdcount = ((uint16_t)pkt[4] << 8) | pkt[5];
    if (qdcount == 0 || qdcount > 16) return 0;

    size_t off = 12;
    bool want_a = false, want_nsec = false, qu = false;
    const uint8_t *matched_wire = NULL;
    size_t matched_len = 0;

    for (uint16_t q = 0; q < qdcount; q++) {
        char qname[128];
        size_t next_off = 0;
        if (!decode_qname(pkt, pkt_len, off, qname, sizeof(qname), &next_off)) return 0;
        if (next_off + 4 > pkt_len) return 0;
        uint16_t qtype = ((uint16_t)pkt[next_off] << 8) | pkt[next_off + 1];
        uint16_t qclass = ((uint16_t)pkt[next_off + 2] << 8) | pkt[next_off + 3];
        off = next_off + 4;

        if ((qclass & 0x7FFFu) != 1u) continue; // IN class only
        const uint8_t *wire = NULL;
        size_t wlen = 0;
        if (!is_our_hostname(qname, &wire, &wlen)) continue;

        matched_wire = wire;
        matched_len = wlen;
        if (qclass & 0x8000u) qu = true;
        if (qtype == 1u || qtype == 255u) want_a = true;       // A or ANY
        else if (qtype == 28u) want_nsec = true;               // AAAA -> NSEC (no IPv6)
    }

    if (!matched_wire || (!want_a && !want_nsec)) return 0;
    if (unicast_reply) *unicast_reply = qu;

    // DNS header: QR=1, AA=1 (0x8400); preserve ID if unicast reply, 0 for multicast per RFC 6762
    memset(out, 0, 12);
    if (qu) {
        out[0] = pkt[0];
        out[1] = pkt[1];
    }
    out[2] = 0x84;
    out[3] = 0x00;

    uint16_t ancount = 0;
    size_t n = 12;

    if (want_a) {
        if (n + matched_len + 14 > out_cap) return 0;
        memcpy(out + n, matched_wire, matched_len);
        n += matched_len;
        // TYPE A (1), CLASS IN | cache-flush (0x8001), TTL 120s, RDLENGTH 4
        out[n++] = 0x00; out[n++] = 0x01;
        out[n++] = 0x80; out[n++] = 0x01;
        out[n++] = 0x00; out[n++] = 0x00; out[n++] = 0x00; out[n++] = 120;
        out[n++] = 0x00; out[n++] = 0x04;
        memcpy(out + n, &ip_be, 4);
        n += 4;
        ancount++;
    }

    if (want_nsec) {
        // RFC 6762 6.2 negative NSEC record: Next Domain = matched_wire, Type Bit Map = Window 0, len 1, bit 1 (A=0x40)
        size_t rdata_len = matched_len + 3;
        if (n + matched_len + 10 + rdata_len > out_cap) return 0;
        memcpy(out + n, matched_wire, matched_len);
        n += matched_len;
        out[n++] = 0x00; out[n++] = 47;   // TYPE NSEC (47)
        out[n++] = 0x80; out[n++] = 0x01; // CLASS IN | cache-flush
        out[n++] = 0x00; out[n++] = 0x00; out[n++] = 0x00; out[n++] = 120;
        out[n++] = (uint8_t)(rdata_len >> 8);
        out[n++] = (uint8_t)(rdata_len & 0xFFu);
        memcpy(out + n, matched_wire, matched_len);
        n += matched_len;
        out[n++] = 0x00; // Window block 0
        out[n++] = 0x01; // Bitmap length 1
        out[n++] = 0x40; // Bit 1 = TYPE A exists (AAAA does not)
        ancount++;
    }

    out[6] = (uint8_t)(ancount >> 8);
    out[7] = (uint8_t)(ancount & 0xFFu);
    return n;
}

#ifdef ESP_PLATFORM

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "wifi_mgr.h"

static const char *TAG = "mdns";
static volatile bool s_rejoin = true;

void mdns_srv_notify_network_changed(void)
{
    s_rejoin = true;
}

static void join_group_on_ip(int sock, const char *if_ip)
{
    if (!if_ip || !if_ip[0]) return;
    struct ip_mreq mreq = {0};
    mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
    mreq.imr_interface.s_addr = inet_addr(if_ip);
    if (mreq.imr_interface.s_addr == INADDR_NONE || mreq.imr_interface.s_addr == 0) return;
    setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
}

static uint32_t pick_reply_ip(const wifi_mgr_status_t *w, uint32_t peer_be)
{
    uint32_t ap_ip = w->ap_active && w->ap_ip[0] ? inet_addr(w->ap_ip) : 0;
    uint32_t sta_ip = w->sta_ip[0] ? inet_addr(w->sta_ip) : 0;
    uint32_t sta_mask = w->sta_netmask[0] ? inet_addr(w->sta_netmask) : htonl(0xFFFFFF00u);

    if (ap_ip && ((peer_be ^ ap_ip) & htonl(0xFFFFFF00u)) == 0) return ap_ip;
    if (sta_ip && ((peer_be ^ sta_ip) & sta_mask) == 0) return sta_ip;
    return sta_ip ? sta_ip : ap_ip;
}

static void mdns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "mDNS socket failed");
        vTaskDelete(NULL);
        return;
    }
    int yes = 1;
    uint8_t ttl = 255;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(5353),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "mDNS bind 5353 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in mcast_dst = {
        .sin_family = AF_INET,
        .sin_port = htons(5353),
        .sin_addr.s_addr = inet_addr("224.0.0.251"),
    };

    uint8_t rx[512], tx[256];
    for (;;) {
        if (s_rejoin) {
            s_rejoin = false;
            wifi_mgr_status_t w;
            wifi_mgr_get_status(&w);
            if (w.ap_active && w.ap_ip[0]) join_group_on_ip(sock, w.ap_ip);
            if (w.sta_ip[0]) join_group_on_ip(sock, w.sta_ip);
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {.tv_sec = 2};
        int r = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) continue;

        struct sockaddr_in from = {0};
        socklen_t fromlen = sizeof(from);
        int n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fromlen);
        if (n < 12) continue;

        wifi_mgr_status_t w;
        wifi_mgr_get_status(&w);
        uint32_t ip_be = pick_reply_ip(&w, from.sin_addr.s_addr);
        if (!ip_be) continue;

        bool unicast = false;
        size_t rlen = mdns_build_reply(rx, (size_t)n, ip_be, tx, sizeof(tx), &unicast);
        if (rlen > 0) {
            bool is_mcast = !(unicast || ntohs(from.sin_port) != 5353);
            if (is_mcast) {
                struct in_addr if_addr = {.s_addr = ip_be};
                setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &if_addr, sizeof(if_addr));
            }
            const struct sockaddr_in *dst = is_mcast ? &mcast_dst : &from;
            sendto(sock, tx, rlen, 0, (const struct sockaddr *)dst, sizeof(*dst));
        }
    }
}

void mdns_srv_start(void)
{
    xTaskCreateWithCaps(mdns_task, "mdns", 4096, NULL, 3, NULL, MALLOC_CAP_SPIRAM);
}

#endif // ESP_PLATFORM
