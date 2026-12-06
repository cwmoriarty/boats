// Per-device ECDSA P-256 Root CA and TLS leaf certificate generator.
//
// Generates a unique Root CA once on first boot and saves it in NVS ("tls_pair"),
// then signs a <825-day TLS server leaf certificate covering:
//   - DNS: sailsight.local, ais-display.local
//   - IP:  192.168.4.1, 10.48.0.1, and optional station IPv4
// Exposes the public Root CA as PEM (/ca.crt) and Apple .mobileconfig
// (/sailsight.mobileconfig) so iOS/Android/macOS devices can trust the boat
// display once and connect directly from https://boatrace.cwmoriarty.com.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Initialize or load the device Root CA from NVS and sign a fresh server leaf
// certificate (optionally including sta_ip in SubjectAltName if non-empty).
bool tls_cert_init(const char *sta_ip);

// Re-sign the server leaf certificate when the station IPv4 changes. The Root
// CA in NVS never changes, so paired phones stay trusted.
bool tls_cert_update_leaf(const char *sta_ip);

// NUL-terminated PEM strings (valid after tls_cert_init returns true).
const char *tls_cert_get_ca_pem(void);
const char *tls_cert_get_server_cert_pem(void);
const char *tls_cert_get_server_key_pem(void);

// Format an Apple iOS/macOS Configuration Profile (.mobileconfig XML plist)
// installing the public Root CA. Returns bytes written (excluding NUL), or 0.
size_t tls_cert_build_mobileconfig(char *out, size_t cap, const char *ap_ssid);

// Pure ASN.1 DER / PEM builders (shared between firmware and host unit tests).
size_t tls_cert_build_san_der(uint8_t *out, size_t cap, const char *sta_ip);
size_t tls_cert_build_ec_privkey_der(const uint8_t priv32[32], const uint8_t pub65[65],
                                     uint8_t *out, size_t cap);
size_t tls_cert_build_x509_tbs_der(bool is_ca,
                                   const uint8_t serial16[16],
                                   const char *issuer_cn,
                                   const char *subject_cn,
                                   const char not_before[15],
                                   const char not_after[15],
                                   const uint8_t subject_pub65[65],
                                   const uint8_t subject_ski20[20],
                                   const uint8_t issuer_ski20[20],
                                   const char *sta_ip,
                                   uint8_t *out, size_t cap);
size_t tls_cert_wrap_x509_cert_der(const uint8_t *tbs_der, size_t tbs_len,
                                   const uint8_t *sig_der, size_t sig_len,
                                   uint8_t *out, size_t cap);
size_t tls_cert_der_to_pem(const char *label, const uint8_t *der, size_t der_len,
                           char *out, size_t cap);

#ifdef __cplusplus
}
#endif
