// Lightweight RFC 6762 IPv4 mDNS responder for sailsight.local & ais-display.local.
// Answers A queries with the interface IP matching the querier's subnet (or active
// AP/STA fallback) and returns negative NSEC records for AAAA so iOS/macOS clients
// do not wait for an IPv6 timeout before connecting over IPv4.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Parse an incoming mDNS query packet and build a DNS response for sailsight.local
// or ais-display.local using ip_be (network byte order IPv4 address).
// Sets *unicast_reply = true if the querier set the QU unicast-response bit.
// Returns response byte length (> 0) when matched, or 0 to ignore.
size_t mdns_build_reply(const uint8_t *pkt, size_t pkt_len, uint32_t ip_be,
                        uint8_t *out, size_t out_cap, bool *unicast_reply);

#ifdef ESP_PLATFORM
void mdns_srv_start(void);
void mdns_srv_notify_network_changed(void);
#endif

#ifdef __cplusplus
}
#endif
