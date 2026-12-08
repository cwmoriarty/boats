#include "tls_cert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "mbedtls/bignum.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform_util.h"
#else
#include <arpa/inet.h>
#endif

// ── Pure ASN.1 DER + PEM Helpers (no optional mbedtls x509write Kconfig needed) ──

static size_t der_encode_len(size_t len, uint8_t out[4])
{
    if (len < 128) {
        out[0] = (uint8_t)len;
        return 1;
    }
    if (len < 256) {
        out[0] = 0x81;
        out[1] = (uint8_t)len;
        return 2;
    }
    out[0] = 0x82;
    out[1] = (uint8_t)((len >> 8) & 0xFF);
    out[2] = (uint8_t)(len & 0xFF);
    return 3;
}

static size_t der_wrap_tlv(uint8_t tag, const uint8_t *body, size_t blen,
                           uint8_t *out, size_t cap)
{
    uint8_t lbuf[4];
    size_t llen = der_encode_len(blen, lbuf);
    if (1 + llen + blen > cap) return 0;
    if (blen > 0) memmove(out + 1 + llen, body, blen);
    out[0] = tag;
    memcpy(out + 1, lbuf, llen);
    return 1 + llen + blen;
}

static bool der_append_raw(uint8_t *buf, size_t cap, size_t *off,
                           const uint8_t *data, size_t len)
{
    if (*off + len > cap) return false;
    if (len > 0) memcpy(buf + *off, data, len);
    *off += len;
    return true;
}

static bool der_append_tlv(uint8_t *buf, size_t cap, size_t *off,
                           uint8_t tag, const uint8_t *val, size_t vlen)
{
    uint8_t lbuf[4];
    size_t llen = der_encode_len(vlen, lbuf);
    if (*off + 1 + llen + vlen > cap) return false;
    buf[(*off)++] = tag;
    memcpy(buf + *off, lbuf, llen);
    *off += llen;
    if (vlen > 0) memcpy(buf + *off, val, vlen);
    *off += vlen;
    return true;
}

static bool parse_ipv4_bytes(const char *ip_str, uint8_t out[4])
{
    if (!ip_str || !ip_str[0]) return false;
    struct in_addr addr;
    if (inet_pton(AF_INET, ip_str, &addr) != 1) return false;
    uint32_t net = addr.s_addr;
    memcpy(out, &net, 4);
    if (out[0] == 0) return false;
    return true;
}

size_t tls_cert_build_san_der(uint8_t *out, size_t cap, const char *sta_ip)
{
    if (!out || cap < 96) return 0;
    uint8_t body[160];
    size_t n = 0;

    static const char *const dns_names[] = {"sailsight.local", "ais-display.local"};
    for (size_t i = 0; i < sizeof(dns_names) / sizeof(dns_names[0]); i++) {
        size_t dlen = strlen(dns_names[i]);
        if (n + 2 + dlen > sizeof(body)) return 0;
        body[n++] = 0x82; // GeneralName: dNSName [2] IMPLICIT IA5String
        body[n++] = (uint8_t)dlen;
        memcpy(body + n, dns_names[i], dlen);
        n += dlen;
    }

    const uint8_t fixed_ips[][4] = {
        {192, 168, 4, 1},
        {10, 48, 0, 1},
    };
    for (size_t i = 0; i < sizeof(fixed_ips) / sizeof(fixed_ips[0]); i++) {
        if (n + 6 > sizeof(body)) return 0;
        body[n++] = 0x87; // GeneralName: iPAddress [7] IMPLICIT OCTET STRING
        body[n++] = 4;
        memcpy(body + n, fixed_ips[i], 4);
        n += 4;
    }

    uint8_t dyn_ip[4];
    if (parse_ipv4_bytes(sta_ip, dyn_ip)) {
        bool dup = (memcmp(dyn_ip, fixed_ips[0], 4) == 0) || (memcmp(dyn_ip, fixed_ips[1], 4) == 0);
        if (!dup && n + 6 <= sizeof(body)) {
            body[n++] = 0x87;
            body[n++] = 4;
            memcpy(body + n, dyn_ip, 4);
            n += 4;
        }
    }

    return der_wrap_tlv(0x30, body, n, out, cap);
}

// RFC 5915 ECPrivateKey DER for P-256 (secp256r1)
size_t tls_cert_build_ec_privkey_der(const uint8_t priv32[32], const uint8_t pub65[65],
                                     uint8_t *out, size_t cap)
{
    if (!priv32 || !pub65 || pub65[0] != 0x04 || !out || cap < 121) return 0;
    static const uint8_t k_ver[] = {0x02, 0x01, 0x01};
    static const uint8_t k_params[] = {
        0xA0, 0x0A, 0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07
    };
    uint8_t body[128];
    size_t off = 0;
    if (!der_append_raw(body, sizeof(body), &off, k_ver, sizeof(k_ver))) return 0;
    if (!der_append_tlv(body, sizeof(body), &off, 0x04, priv32, 32)) return 0;
    if (!der_append_raw(body, sizeof(body), &off, k_params, sizeof(k_params))) return 0;

    uint8_t bitstr[68];
    bitstr[0] = 0x03;
    bitstr[1] = 0x42;
    bitstr[2] = 0x00;
    memcpy(bitstr + 3, pub65, 65);
    if (!der_append_tlv(body, sizeof(body), &off, 0xA1, bitstr, sizeof(bitstr))) return 0;

    return der_wrap_tlv(0x30, body, off, out, cap);
}

static size_t der_build_rdn(const uint8_t *oid, size_t oid_len, const char *str,
                            uint8_t *out, size_t cap)
{
    uint8_t seq_body[96];
    size_t off = 0;
    if (!der_append_tlv(seq_body, sizeof(seq_body), &off, 0x06, oid, oid_len)) return 0;
    if (!der_append_tlv(seq_body, sizeof(seq_body), &off, 0x0C, (const uint8_t *)str, strlen(str))) return 0;

    uint8_t seq[104];
    size_t slen = der_wrap_tlv(0x30, seq_body, off, seq, sizeof(seq));
    if (slen == 0) return 0;
    return der_wrap_tlv(0x31, seq, slen, out, cap);
}

static size_t der_build_name(const char *org, const char *cn, uint8_t *out, size_t cap)
{
    static const uint8_t k_oid_org[] = {0x55, 0x04, 0x0A}; // 2.5.4.10 (O)
    static const uint8_t k_oid_cn[]  = {0x55, 0x04, 0x03}; // 2.5.4.3  (CN)
    uint8_t body[200];
    size_t n1 = der_build_rdn(k_oid_org, sizeof(k_oid_org), org, body, sizeof(body));
    if (n1 == 0) return 0;
    size_t n2 = der_build_rdn(k_oid_cn, sizeof(k_oid_cn), cn, body + n1, sizeof(body) - n1);
    if (n2 == 0) return 0;
    return der_wrap_tlv(0x30, body, n1 + n2, out, cap);
}

static size_t der_build_time(const char ymdhms[15], uint8_t *out, size_t cap)
{
    if (!ymdhms || strlen(ymdhms) < 14) return 0;
    int year = (ymdhms[0] - '0') * 1000 + (ymdhms[1] - '0') * 100 +
               (ymdhms[2] - '0') * 10 + (ymdhms[3] - '0');
    if (year < 2050) {
        // RFC 5280 §4.1.2.5.1: UTCTime (YYMMDDHHMMSSZ) for years through 2049
        uint8_t utc[13];
        memcpy(utc, ymdhms + 2, 12);
        utc[12] = 'Z';
        return der_wrap_tlv(0x17, utc, sizeof(utc), out, cap);
    }
    uint8_t gen[15];
    memcpy(gen, ymdhms, 14);
    gen[14] = 'Z';
    return der_wrap_tlv(0x18, gen, sizeof(gen), out, cap);
}

static bool der_append_ext(uint8_t *exts, size_t cap, size_t *off,
                           const uint8_t *oid, size_t oid_len, bool critical,
                           const uint8_t *val_der, size_t val_len)
{
    uint8_t body[200];
    size_t boff = 0;
    if (!der_append_tlv(body, sizeof(body), &boff, 0x06, oid, oid_len)) return false;
    if (critical) {
        static const uint8_t k_true[] = {0x01, 0x01, 0xFF};
        if (!der_append_raw(body, sizeof(body), &boff, k_true, sizeof(k_true))) return false;
    }
    if (!der_append_tlv(body, sizeof(body), &boff, 0x04, val_der, val_len)) return false;
    return der_append_tlv(exts, cap, off, 0x30, body, boff);
}

// AlgId: ecdsa-with-SHA256 (1.2.840.10045.4.3.2)
static const uint8_t k_alg_ecdsa_sha256[] = {
    0x30, 0x0A, 0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02
};

// SubjectPublicKeyInfo prefix for uncompressed P-256 point (26 + 65 = 91 bytes)
static const uint8_t k_spki_p256_prefix[26] = {
    0x30, 0x59,
    0x30, 0x13,
    0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
    0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07,
    0x03, 0x42, 0x00
};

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
                                   uint8_t *out, size_t cap)
{
    if (!serial16 || !issuer_cn || !subject_cn || !not_before || !not_after ||
        !subject_pub65 || subject_pub65[0] != 0x04 || !subject_ski20 || !out) {
        return 0;
    }

    typedef struct {
        uint8_t tbs[860];
        uint8_t exts[420];
        uint8_t ext_seq[428];
        uint8_t name_buf[210];
        uint8_t san_der[160];
    } tbs_work_t;

    tbs_work_t *w = (tbs_work_t *)malloc(sizeof(tbs_work_t));
    if (!w) return 0;
    size_t off = 0;
    size_t ret = 0;

    // version [0] EXPLICIT v3 (2)
    static const uint8_t k_v3[] = {0xA0, 0x03, 0x02, 0x01, 0x02};
    if (!der_append_raw(w->tbs, sizeof(w->tbs), &off, k_v3, sizeof(k_v3))) goto out;

    // serialNumber (positive minimal 16-byte INTEGER)
    uint8_t ser[16];
    memcpy(ser, serial16, 16);
    ser[0] &= 0x7Fu;
    if (ser[0] == 0) ser[0] = 0x01u;
    if (!der_append_tlv(w->tbs, sizeof(w->tbs), &off, 0x02, ser, sizeof(ser))) goto out;

    // signature AlgorithmIdentifier
    if (!der_append_raw(w->tbs, sizeof(w->tbs), &off, k_alg_ecdsa_sha256, sizeof(k_alg_ecdsa_sha256))) goto out;

    // issuer Name
    size_t nlen = der_build_name("SailSight", issuer_cn, w->name_buf, sizeof(w->name_buf));
    if (nlen == 0 || !der_append_raw(w->tbs, sizeof(w->tbs), &off, w->name_buf, nlen)) goto out;

    // validity SEQUENCE { notBefore, notAfter }
    uint8_t val_body[40];
    size_t t1 = der_build_time(not_before, val_body, sizeof(val_body));
    size_t t2 = (t1 > 0) ? der_build_time(not_after, val_body + t1, sizeof(val_body) - t1) : 0;
    if (t1 == 0 || t2 == 0 || !der_append_tlv(w->tbs, sizeof(w->tbs), &off, 0x30, val_body, t1 + t2)) goto out;

    // subject Name
    nlen = der_build_name("SailSight", subject_cn, w->name_buf, sizeof(w->name_buf));
    if (nlen == 0 || !der_append_raw(w->tbs, sizeof(w->tbs), &off, w->name_buf, nlen)) goto out;

    // subjectPublicKeyInfo
    if (!der_append_raw(w->tbs, sizeof(w->tbs), &off, k_spki_p256_prefix, sizeof(k_spki_p256_prefix))) goto out;
    if (!der_append_raw(w->tbs, sizeof(w->tbs), &off, subject_pub65, 65)) goto out;

    // X.509 v3 extensions
    static const uint8_t k_oid_ski[] = {0x55, 0x1D, 0x0E}; // 2.5.29.14
    static const uint8_t k_oid_ku[]  = {0x55, 0x1D, 0x0F}; // 2.5.29.15
    static const uint8_t k_oid_san[] = {0x55, 0x1D, 0x11}; // 2.5.29.17
    static const uint8_t k_oid_bc[]  = {0x55, 0x1D, 0x13}; // 2.5.29.19
    static const uint8_t k_oid_nc[]  = {0x55, 0x1D, 0x1E}; // 2.5.29.30 NameConstraints
    static const uint8_t k_oid_aki[] = {0x55, 0x1D, 0x23}; // 2.5.29.35
    static const uint8_t k_oid_eku[] = {0x55, 0x1D, 0x25}; // 2.5.29.37

    size_t eoff = 0;

    uint8_t ski_oct[22];
    ski_oct[0] = 0x04;
    ski_oct[1] = 20;
    memcpy(ski_oct + 2, subject_ski20, 20);

    if (is_ca) {
        // basicConstraints critical: CA=TRUE, pathLenConstraint=0
        static const uint8_t k_bc_ca[] = {0x30, 0x06, 0x01, 0x01, 0xFF, 0x02, 0x01, 0x00};
        // keyUsage critical: keyCertSign (bit 5) | cRLSign (bit 6) -> 0x06, 1 unused bit
        static const uint8_t k_ku_ca[] = {0x03, 0x02, 0x01, 0x06};
        // NameConstraints permittedSubtrees: .local, 192.168.0.0/16, 10.0.0.0/8, 172.16.0.0/12
        static const uint8_t k_nc_local[] = {
            0x30, 0x30, 0xA0, 0x2E,
            0x30, 0x08, 0x82, 0x06, '.', 'l', 'o', 'c', 'a', 'l',
            0x30, 0x0A, 0x87, 0x08, 192, 168, 0, 0, 255, 255, 0, 0,
            0x30, 0x0A, 0x87, 0x08, 10, 0, 0, 0, 255, 0, 0, 0,
            0x30, 0x0A, 0x87, 0x08, 172, 16, 0, 0, 255, 240, 0, 0,
        };
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_bc, sizeof(k_oid_bc), true, k_bc_ca, sizeof(k_bc_ca))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_ku, sizeof(k_oid_ku), true, k_ku_ca, sizeof(k_ku_ca))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_ski, sizeof(k_oid_ski), false, ski_oct, sizeof(ski_oct))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_nc, sizeof(k_oid_nc), false, k_nc_local, sizeof(k_nc_local))) goto out;
    } else {
        if (!issuer_ski20) goto out;
        // basicConstraints critical: CA=FALSE (empty SEQUENCE)
        static const uint8_t k_bc_leaf[] = {0x30, 0x00};
        // keyUsage critical: digitalSignature (bit 0) -> 0x80, 7 unused bits
        static const uint8_t k_ku_leaf[] = {0x03, 0x02, 0x07, 0x80};
        // extKeyUsage: id-kp-serverAuth (1.3.6.1.5.5.7.3.1)
        static const uint8_t k_eku_srv[] = {
            0x30, 0x0A, 0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01
        };
        uint8_t aki_seq[24];
        aki_seq[0] = 0x30;
        aki_seq[1] = 22;
        aki_seq[2] = 0x80; // [0] IMPLICIT KeyIdentifier
        aki_seq[3] = 20;
        memcpy(aki_seq + 4, issuer_ski20, 20);

        size_t san_len = tls_cert_build_san_der(w->san_der, sizeof(w->san_der), sta_ip);
        if (san_len == 0) goto out;

        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_bc, sizeof(k_oid_bc), true, k_bc_leaf, sizeof(k_bc_leaf))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_ku, sizeof(k_oid_ku), true, k_ku_leaf, sizeof(k_ku_leaf))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_eku, sizeof(k_oid_eku), false, k_eku_srv, sizeof(k_eku_srv))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_ski, sizeof(k_oid_ski), false, ski_oct, sizeof(ski_oct))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_aki, sizeof(k_oid_aki), false, aki_seq, sizeof(aki_seq))) goto out;
        if (!der_append_ext(w->exts, sizeof(w->exts), &eoff, k_oid_san, sizeof(k_oid_san), false, w->san_der, san_len)) goto out;
    }

    size_t eslen = der_wrap_tlv(0x30, w->exts, eoff, w->ext_seq, sizeof(w->ext_seq));
    if (eslen == 0 || !der_append_tlv(w->tbs, sizeof(w->tbs), &off, 0xA3, w->ext_seq, eslen)) goto out;

    ret = der_wrap_tlv(0x30, w->tbs, off, out, cap);
out:
    free(w);
    return ret;
}

size_t tls_cert_wrap_x509_cert_der(const uint8_t *tbs_der, size_t tbs_len,
                                   const uint8_t *sig_der, size_t sig_len,
                                   uint8_t *out, size_t cap)
{
    if (!tbs_der || tbs_len == 0 || !sig_der || sig_len == 0 || sig_len > 80 || !out) return 0;
    uint8_t *body = (uint8_t *)malloc(980);
    if (!body) return 0;
    size_t off = 0;
    size_t ret = 0;
    if (!der_append_raw(body, 980, &off, tbs_der, tbs_len)) goto out;
    if (!der_append_raw(body, 980, &off, k_alg_ecdsa_sha256, sizeof(k_alg_ecdsa_sha256))) goto out;

    uint8_t bitstr[84];
    bitstr[0] = 0x00; // 0 unused bits
    memcpy(bitstr + 1, sig_der, sig_len);
    if (!der_append_tlv(body, 980, &off, 0x03, bitstr, sig_len + 1)) goto out;

    ret = der_wrap_tlv(0x30, body, off, out, cap);
out:
    free(body);
    return ret;
}

size_t tls_cert_der_to_pem(const char *label, const uint8_t *der, size_t der_len,
                           char *out, size_t cap)
{
    static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!label || !der || der_len == 0 || !out || cap < 128) return 0;

    int hdr = snprintf(out, cap, "-----BEGIN %s-----\n", label);
    if (hdr <= 0 || (size_t)hdr >= cap) return 0;
    size_t pos = (size_t)hdr;
    size_t col = 0;

    for (size_t i = 0; i < der_len; i += 3) {
        if (pos + 6 >= cap) return 0;
        uint32_t v = ((uint32_t)der[i]) << 16;
        if (i + 1 < der_len) v |= ((uint32_t)der[i + 1]) << 8;
        if (i + 2 < der_len) v |= (uint32_t)der[i + 2];

        out[pos++] = k_b64[(v >> 18) & 0x3F];
        out[pos++] = k_b64[(v >> 12) & 0x3F];
        out[pos++] = (i + 1 < der_len) ? k_b64[(v >> 6) & 0x3F] : '=';
        out[pos++] = (i + 2 < der_len) ? k_b64[v & 0x3F] : '=';
        col += 4;
        if (col == 64 && i + 3 < der_len) {
            out[pos++] = '\n';
            col = 0;
        }
    }
    if (col > 0) {
        if (pos + 2 >= cap) return 0;
        out[pos++] = '\n';
    }
    int ftr = snprintf(out + pos, cap - pos, "-----END %s-----\n", label);
    if (ftr <= 0 || pos + (size_t)ftr >= cap) return 0;
    return pos + (size_t)ftr;
}

#ifdef ESP_PLATFORM

static const char *TAG = "tls_cert";
#define NVS_NS          "tls_pair"
#define KEY_CA_CRT      "ca_crt"
#define KEY_CA_KEY      "ca_key"
#define KEY_CA_CN       "ca_cn"

static char s_ca_crt_pem[1400];
static char s_ca_cn[64];
static char s_srv_crt_pem[1400];
static char s_srv_key_pem[512];
static char s_last_sta_ip[16];
static bool s_ready;

static void fill_serial(uint8_t serial[16])
{
    esp_fill_random(serial, 16);
    serial[0] &= 0x7Fu;
    serial[0] |= 0x01u;
}

static void leaf_validity_strings(char not_before[16], char not_after[16])
{
    // Apple iOS requires TLS leaf certificates to have validity <= 825 days.
    time_t now = time(NULL);
    if (now > 1735689600) { // > 2025-01-01
        time_t nb = now - 7 * 86400;
        time_t na = now + 780 * 86400; // 787 days total (< 825 days)
        struct tm tm_b, tm_a;
        gmtime_r(&nb, &tm_b);
        gmtime_r(&na, &tm_a);
        strftime(not_before, 16, "%Y%m%d%H%M%S", &tm_b);
        strftime(not_after, 16, "%Y%m%d%H%M%S", &tm_a);
    } else {
        strcpy(not_before, "20260101000000");
        strcpy(not_after, "20280225000000"); // 785 days (< 825 days)
    }
}

static bool compute_ski20(const uint8_t pub65[65], uint8_t ski20[20])
{
    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t digest[32];
    if (!md_info || mbedtls_md(md_info, pub65, 65, digest) != 0) return false;
    memcpy(ski20, digest, 20);
    return true;
}

static bool gen_p256_keypair(mbedtls_ctr_drbg_context *drbg,
                             uint8_t priv32[32], uint8_t pub65[65])
{
    mbedtls_ecp_keypair kp;
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_keypair_init(&kp);
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);

    size_t pub_len = 0;
    bool ok = (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, &kp,
                                   mbedtls_ctr_drbg_random, drbg) == 0 &&
               mbedtls_ecp_export(&kp, &grp, &d, &Q) == 0 &&
               mbedtls_mpi_write_binary(&d, priv32, 32) == 0 &&
               mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                              &pub_len, pub65, 65) == 0 &&
               pub_len == 65);

    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    mbedtls_ecp_keypair_free(&kp);
    return ok;
}

static bool extract_pub65_from_key_pem(mbedtls_ctr_drbg_context *drbg,
                                       const char *key_pem, uint8_t pub65[65])
{
    mbedtls_pk_context pk;
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_pk_init(&pk);
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);

    size_t pub_len = 0;
    bool ok = false;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)key_pem,
                             strlen(key_pem) + 1, NULL, 0,
                             mbedtls_ctr_drbg_random, drbg) == 0 &&
        mbedtls_pk_can_do(&pk, MBEDTLS_PK_ECKEY)) {
        const mbedtls_ecp_keypair *kp = mbedtls_pk_ec(pk);
        if (kp &&
            mbedtls_ecp_export(kp, &grp, &d, &Q) == 0 &&
            mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                           &pub_len, pub65, 65) == 0 &&
            pub_len == 65) {
            ok = true;
        }
    }

    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    mbedtls_pk_free(&pk);
    return ok;
}

static bool sign_tbs_ecdsa_sha256(mbedtls_ctr_drbg_context *drbg,
                                  const char *issuer_key_pem,
                                  const uint8_t *tbs_der, size_t tbs_len,
                                  uint8_t *sig_der, size_t sig_cap, size_t *sig_len)
{
    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t hash[32];
    if (!md_info || mbedtls_md(md_info, tbs_der, tbs_len, hash) != 0) return false;

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    bool ok = false;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)issuer_key_pem,
                             strlen(issuer_key_pem) + 1, NULL, 0,
                             mbedtls_ctr_drbg_random, drbg) == 0 &&
        mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                        sig_der, sig_cap, sig_len,
                        mbedtls_ctr_drbg_random, drbg) == 0) {
        ok = true;
    }
    mbedtls_pk_free(&pk);
    return ok;
}

static bool generate_ca(mbedtls_ctr_drbg_context *drbg, char *ca_key_pem_out, size_t ca_key_cap)
{
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    snprintf(s_ca_cn, sizeof(s_ca_cn), "SailSight Boat CA %02X%02X", mac[4], mac[5]);

    uint8_t priv32[32], pub65[65], ski20[20], serial[16], key_der[128], sig_der[80];
    uint8_t *tbs_der = (uint8_t *)malloc(860);
    uint8_t *cert_der = (uint8_t *)malloc(980);
    bool ok = false;
    if (!tbs_der || !cert_der) goto out;

    fill_serial(serial);
    if (!gen_p256_keypair(drbg, priv32, pub65)) goto out;
    if (!compute_ski20(pub65, ski20)) goto out;

    size_t key_der_len = tls_cert_build_ec_privkey_der(priv32, pub65, key_der, sizeof(key_der));
    if (key_der_len == 0) goto out;
    if (tls_cert_der_to_pem("EC PRIVATE KEY", key_der, key_der_len,
                            ca_key_pem_out, ca_key_cap) == 0) {
        goto out;
    }

    size_t tbs_len = tls_cert_build_x509_tbs_der(
        true, serial, s_ca_cn, s_ca_cn,
        "20250101000000", "20360101000000",
        pub65, ski20, NULL, NULL, tbs_der, 860);
    if (tbs_len == 0) goto out;

    size_t sig_len = 0;
    if (!sign_tbs_ecdsa_sha256(drbg, ca_key_pem_out, tbs_der, tbs_len,
                               sig_der, sizeof(sig_der), &sig_len)) {
        goto out;
    }

    size_t cert_len = tls_cert_wrap_x509_cert_der(tbs_der, tbs_len, sig_der, sig_len,
                                                  cert_der, 980);
    if (cert_len == 0) goto out;

    ok = tls_cert_der_to_pem("CERTIFICATE", cert_der, cert_len,
                             s_ca_crt_pem, sizeof(s_ca_crt_pem)) > 0;
out:
    mbedtls_platform_zeroize(priv32, sizeof(priv32));
    mbedtls_platform_zeroize(key_der, sizeof(key_der));
    free(tbs_der);
    free(cert_der);
    return ok;
}

static bool sign_server_leaf(mbedtls_ctr_drbg_context *drbg, const char *ca_key_pem, const char *sta_ip)
{
    uint8_t ca_pub65[65], ca_ski20[20];
    uint8_t srv_priv32[32], srv_pub65[65], srv_ski20[20], serial[16], key_der[128], sig_der[80];
    uint8_t *tbs_der = (uint8_t *)malloc(860);
    uint8_t *cert_der = (uint8_t *)malloc(980);
    bool ok = false;
    if (!ca_key_pem || !ca_key_pem[0] || !tbs_der || !cert_der) goto out;

    if (!extract_pub65_from_key_pem(drbg, ca_key_pem, ca_pub65)) goto out;
    if (!compute_ski20(ca_pub65, ca_ski20)) goto out;

    fill_serial(serial);
    if (!gen_p256_keypair(drbg, srv_priv32, srv_pub65)) goto out;
    if (!compute_ski20(srv_pub65, srv_ski20)) goto out;

    size_t key_der_len = tls_cert_build_ec_privkey_der(srv_priv32, srv_pub65, key_der, sizeof(key_der));
    if (key_der_len == 0) goto out;
    if (tls_cert_der_to_pem("EC PRIVATE KEY", key_der, key_der_len,
                            s_srv_key_pem, sizeof(s_srv_key_pem)) == 0) {
        goto out;
    }

    char nb[16], na[16];
    leaf_validity_strings(nb, na);

    size_t tbs_len = tls_cert_build_x509_tbs_der(
        false, serial, s_ca_cn, "sailsight.local",
        nb, na, srv_pub65, srv_ski20, ca_ski20, sta_ip,
        tbs_der, 860);
    if (tbs_len == 0) goto out;

    size_t sig_len = 0;
    if (!sign_tbs_ecdsa_sha256(drbg, ca_key_pem, tbs_der, tbs_len,
                               sig_der, sizeof(sig_der), &sig_len)) {
        goto out;
    }

    size_t cert_len = tls_cert_wrap_x509_cert_der(tbs_der, tbs_len, sig_der, sig_len,
                                                  cert_der, 980);
    if (cert_len == 0) goto out;
    if (tls_cert_der_to_pem("CERTIFICATE", cert_der, cert_len,
                            s_srv_crt_pem, sizeof(s_srv_crt_pem)) == 0) {
        goto out;
    }

    strlcpy(s_last_sta_ip, sta_ip ? sta_ip : "", sizeof(s_last_sta_ip));
    ok = true;
out:
    mbedtls_platform_zeroize(srv_priv32, sizeof(srv_priv32));
    mbedtls_platform_zeroize(key_der, sizeof(key_der));
    free(tbs_der);
    free(cert_der);
    return ok;
}

static bool load_ca_key_from_nvs(char *out, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    bool ok = (nvs_get_str(h, KEY_CA_KEY, out, &len) == ESP_OK && out[0] != '\0');
    nvs_close(h);
    return ok;
}

bool tls_cert_init(const char *sta_ip)
{
    mbedtls_entropy_context *entropy = (mbedtls_entropy_context *)malloc(sizeof(*entropy));
    mbedtls_ctr_drbg_context *drbg = (mbedtls_ctr_drbg_context *)malloc(sizeof(*drbg));
    char *ca_key_pem = (char *)calloc(1, 512);
    if (!entropy || !drbg || !ca_key_pem) {
        free(entropy);
        free(drbg);
        free(ca_key_pem);
        return false;
    }
    mbedtls_entropy_init(entropy);
    mbedtls_ctr_drbg_init(drbg);
    const char *pers = "sailsight_tls";
    bool ok = false;
    if (mbedtls_ctr_drbg_seed(drbg, mbedtls_entropy_func, entropy,
                              (const unsigned char *)pers, strlen(pers)) != 0) {
        goto out;
    }

    bool loaded = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t l1 = sizeof(s_ca_crt_pem), l2 = 512, l3 = sizeof(s_ca_cn);
        if (nvs_get_str(h, KEY_CA_CRT, s_ca_crt_pem, &l1) == ESP_OK &&
            nvs_get_str(h, KEY_CA_KEY, ca_key_pem, &l2) == ESP_OK &&
            nvs_get_str(h, KEY_CA_CN, s_ca_cn, &l3) == ESP_OK &&
            strstr(s_ca_crt_pem, "BEGIN CERTIFICATE") != NULL) {
            loaded = true;
        }
        nvs_close(h);
    }

    if (!loaded) {
        ESP_LOGI(TAG, "generating per-device ECDSA P-256 Root CA");
        if (!generate_ca(drbg, ca_key_pem, 512)) {
            ESP_LOGE(TAG, "Root CA generation failed");
            goto out;
        }
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, KEY_CA_CRT, s_ca_crt_pem);
            nvs_set_str(h, KEY_CA_KEY, ca_key_pem);
            nvs_set_str(h, KEY_CA_CN, s_ca_cn);
            nvs_commit(h);
            nvs_close(h);
        }
    }

    ok = sign_server_leaf(drbg, ca_key_pem, sta_ip);
    s_ready = ok;
    if (ok) ESP_LOGI(TAG, "HTTPS leaf certificate ready (%s)", s_ca_cn);
out:
    mbedtls_platform_zeroize(ca_key_pem, 512);
    free(ca_key_pem);
    mbedtls_ctr_drbg_free(drbg);
    mbedtls_entropy_free(entropy);
    free(drbg);
    free(entropy);
    return ok;
}

bool tls_cert_update_leaf(const char *sta_ip)
{
    if (!s_ready) return tls_cert_init(sta_ip);
    const char *want = sta_ip ? sta_ip : "";
    if (strcmp(s_last_sta_ip, want) == 0) return true;

    mbedtls_entropy_context *entropy = (mbedtls_entropy_context *)malloc(sizeof(*entropy));
    mbedtls_ctr_drbg_context *drbg = (mbedtls_ctr_drbg_context *)malloc(sizeof(*drbg));
    char *ca_key_pem = (char *)calloc(1, 512);
    if (!entropy || !drbg || !ca_key_pem) {
        free(entropy);
        free(drbg);
        free(ca_key_pem);
        return false;
    }
    mbedtls_entropy_init(entropy);
    mbedtls_ctr_drbg_init(drbg);
    const char *pers = "sailsight_leaf";
    bool ok = false;
    if (load_ca_key_from_nvs(ca_key_pem, 512) &&
        mbedtls_ctr_drbg_seed(drbg, mbedtls_entropy_func, entropy,
                              (const unsigned char *)pers, strlen(pers)) == 0) {
        ok = sign_server_leaf(drbg, ca_key_pem, want);
    }
    mbedtls_platform_zeroize(ca_key_pem, 512);
    free(ca_key_pem);
    mbedtls_ctr_drbg_free(drbg);
    mbedtls_entropy_free(entropy);
    free(drbg);
    free(entropy);
    return ok;
}

const char *tls_cert_get_ca_pem(void) { return s_ready ? s_ca_crt_pem : ""; }
const char *tls_cert_get_server_cert_pem(void) { return s_ready ? s_srv_crt_pem : ""; }
const char *tls_cert_get_server_key_pem(void) { return s_ready ? s_srv_key_pem : ""; }

size_t tls_cert_build_mobileconfig(char *out, size_t cap, const char *ap_ssid)
{
    if (!s_ready || !out || cap < 1800) return 0;
    const char *beg = strstr(s_ca_crt_pem, "-----BEGIN CERTIFICATE-----");
    const char *end = strstr(s_ca_crt_pem, "-----END CERTIFICATE-----");
    if (!beg || !end || end <= beg) return 0;
    beg += strlen("-----BEGIN CERTIFICATE-----");
    while (*beg == '\r' || *beg == '\n') beg++;

    char b64[960];
    size_t bi = 0;
    for (const char *p = beg; p < end && bi + 1 < sizeof(b64); p++) {
        if (*p != '\r' && *p != '\n' && *p != ' ') b64[bi++] = *p;
    }
    b64[bi] = '\0';

    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    char id_hex[16];
    snprintf(id_hex, sizeof(id_hex), "%02X%02X%02X%02X", mac[2], mac[3], mac[4], mac[5]);
    const char *raw_label = (ap_ssid && ap_ssid[0]) ? ap_ssid : "SailSight Display";
    char label[160];
    size_t li = 0;
    for (const char *p = raw_label; *p && li + 7 < sizeof(label); p++) {
        if (*p == '&') { memcpy(label + li, "&amp;", 5); li += 5; }
        else if (*p == '<') { memcpy(label + li, "&lt;", 4); li += 4; }
        else if (*p == '>') { memcpy(label + li, "&gt;", 4); li += 4; }
        else if (*p == '"') { memcpy(label + li, "&quot;", 6); li += 6; }
        else if ((unsigned char)*p >= 0x20) { label[li++] = *p; }
    }
    label[li] = '\0';

    int n = snprintf(
        out, cap,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>PayloadContent</key>\n"
        "  <array>\n"
        "    <dict>\n"
        "      <key>PayloadCertificateFileName</key>\n"
        "      <string>sailsight-ca.cer</string>\n"
        "      <key>PayloadContent</key>\n"
        "      <data>%s</data>\n"
        "      <key>PayloadDescription</key>\n"
        "      <string>Allows https://boatrace.cwmoriarty.com to connect directly to %s over local boat Wi-Fi.</string>\n"
        "      <key>PayloadDisplayName</key>\n"
        "      <string>SailSight Boat CA (%02X%02X)</string>\n"
        "      <key>PayloadIdentifier</key>\n"
        "      <string>com.cwmoriarty.boatrace.ca.%s</string>\n"
        "      <key>PayloadType</key>\n"
        "      <string>com.apple.security.root</string>\n"
        "      <key>PayloadUUID</key>\n"
        "      <string>5341494C-5349-4748-5400-0000%s</string>\n"
        "      <key>PayloadVersion</key>\n"
        "      <integer>1</integer>\n"
        "    </dict>\n"
        "  </array>\n"
        "  <key>PayloadDescription</key>\n"
        "  <string>Pairs your iPhone or iPad with %s (https://sailsight.local) so the offline SailSight PWA receives live AIS and wind on boat Wi-Fi and falls back to Phone GPS if boat power drops.</string>\n"
        "  <key>PayloadDisplayName</key>\n"
        "  <string>SailSight Boat Display Pairing</string>\n"
        "  <key>PayloadIdentifier</key>\n"
        "  <string>com.cwmoriarty.boatrace.profile.%s</string>\n"
        "  <key>PayloadOrganization</key>\n"
        "  <string>SailSight</string>\n"
        "  <key>PayloadRemovalDisallowed</key>\n"
        "  <false/>\n"
        "  <key>PayloadType</key>\n"
        "  <string>Configuration</string>\n"
        "  <key>PayloadUUID</key>\n"
        "  <string>5341494C-5349-4748-5401-0000%s</string>\n"
        "  <key>PayloadVersion</key>\n"
        "  <integer>1</integer>\n"
        "</dict>\n"
        "</plist>\n",
        b64, label, mac[4], mac[5], id_hex, id_hex, label, id_hex, id_hex);

    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

#endif // ESP_PLATFORM
