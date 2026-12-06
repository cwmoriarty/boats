#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mdns_srv.h"
#include "tls_cert.h"

int main(void)
{
    printf("running mdns_srv & tls_cert X.509/SAN tests...\n");

    // 1. SubjectAltName DER builder: DNS + fixed IPs + dynamic station IP
    uint8_t san[160];
    size_t san_len = tls_cert_build_san_der(san, sizeof(san), "192.168.8.42");
    assert(san_len > 30);
    assert(san[0] == 0x30); // ASN.1 SEQUENCE
    assert((size_t)san[1] + 2 == san_len);
    const uint8_t want_dns[] = {0x82, 15, 's','a','i','l','s','i','g','h','t','.','l','o','c','a','l'};
    const uint8_t want_sta[] = {0x87, 4, 192, 168, 8, 42};
    bool found_dns = false, found_sta = false;
    for (size_t i = 0; i + sizeof(want_dns) <= san_len; i++) {
        if (memcmp(san + i, want_dns, sizeof(want_dns)) == 0) found_dns = true;
    }
    for (size_t i = 0; i + sizeof(want_sta) <= san_len; i++) {
        if (memcmp(san + i, want_sta, sizeof(want_sta)) == 0) found_sta = true;
    }
    assert(found_dns && found_sta);

    // Duplicate AP IP 192.168.4.1 should not be emitted twice
    size_t san_no_sta = tls_cert_build_san_der(san, sizeof(san), "");
    size_t san_dup_ap = tls_cert_build_san_der(san, sizeof(san), "192.168.4.1");
    assert(san_no_sta > 0 && san_no_sta == san_dup_ap);

    // 2. SEC1 ECPrivateKey DER + X.509 v3 TBSCertificate + Certificate + PEM builders
    uint8_t priv32[32];
    uint8_t pub65[65];
    uint8_t ski20[20];
    uint8_t serial[16];
    for (int i = 0; i < 32; i++) priv32[i] = (uint8_t)(i + 1);
    pub65[0] = 0x04;
    for (int i = 1; i < 65; i++) pub65[i] = (uint8_t)(0xA0 + (i & 0x1F));
    for (int i = 0; i < 20; i++) ski20[i] = (uint8_t)(0x30 + i);
    for (int i = 0; i < 16; i++) serial[i] = (uint8_t)(0x11 + i);

    uint8_t key_der[128];
    size_t key_der_len = tls_cert_build_ec_privkey_der(priv32, pub65, key_der, sizeof(key_der));
    assert(key_der_len == 121);
    char key_pem[512];
    size_t key_pem_len = tls_cert_der_to_pem("EC PRIVATE KEY", key_der, key_der_len,
                                             key_pem, sizeof(key_pem));
    assert(key_pem_len > 160);
    assert(strstr(key_pem, "-----BEGIN EC PRIVATE KEY-----\n") == key_pem);
    assert(strstr(key_pem, "-----END EC PRIVATE KEY-----\n") != NULL);

    uint8_t ca_tbs[768], leaf_tbs[860];
    size_t ca_tbs_len = tls_cert_build_x509_tbs_der(
        true, serial, "SailSight Boat CA A1B2", "SailSight Boat CA A1B2",
        "20250101000000", "20360101000000",
        pub65, ski20, NULL, NULL, ca_tbs, sizeof(ca_tbs));
    assert(ca_tbs_len > 200);

    size_t leaf_tbs_len = tls_cert_build_x509_tbs_der(
        false, serial, "SailSight Boat CA A1B2", "sailsight.local",
        "20260101000000", "20280225000000",
        pub65, ski20, ski20, "192.168.8.42", leaf_tbs, sizeof(leaf_tbs));
    assert(leaf_tbs_len > ca_tbs_len);

    // 3. End-to-end OpenSSL cryptographic verification of generated Root CA + Leaf X.509 v3 DER/PEM
    if (system("openssl version >/dev/null 2>&1") == 0) {
        assert(system(
            "rm -rf /tmp/ss_tls_test && mkdir -p /tmp/ss_tls_test && "
            "openssl ecparam -name prime256v1 -genkey -noout -out /tmp/ss_tls_test/ca_ossl.pem >/dev/null 2>&1 && "
            "openssl ec -in /tmp/ss_tls_test/ca_ossl.pem -outform DER 2>/dev/null | tail -c 65 > /tmp/ss_tls_test/ca_pub.bin && "
            "openssl ecparam -name prime256v1 -genkey -noout -out /tmp/ss_tls_test/srv_ossl.pem >/dev/null 2>&1 && "
            "openssl ec -in /tmp/ss_tls_test/srv_ossl.pem -outform DER 2>/dev/null | tail -c 65 > /tmp/ss_tls_test/srv_pub.bin"
        ) == 0);

        uint8_t real_ca_pub[65], real_srv_pub[65];
        FILE *f = fopen("/tmp/ss_tls_test/ca_pub.bin", "rb");
        assert(f && fread(real_ca_pub, 1, 65, f) == 65);
        fclose(f);
        f = fopen("/tmp/ss_tls_test/srv_pub.bin", "rb");
        assert(f && fread(real_srv_pub, 1, 65, f) == 65);
        fclose(f);
        assert(real_ca_pub[0] == 0x04 && real_srv_pub[0] == 0x04);

        uint8_t ca_ski[20], srv_ski[20];
        for (int i = 0; i < 20; i++) { ca_ski[i] = real_ca_pub[1 + i]; srv_ski[i] = real_srv_pub[1 + i]; }

        ca_tbs_len = tls_cert_build_x509_tbs_der(
            true, serial, "SailSight Boat CA A1B2", "SailSight Boat CA A1B2",
            "20250101000000", "20360101000000",
            real_ca_pub, ca_ski, NULL, NULL, ca_tbs, sizeof(ca_tbs));
        f = fopen("/tmp/ss_tls_test/ca_tbs.der", "wb");
        assert(f && fwrite(ca_tbs, 1, ca_tbs_len, f) == ca_tbs_len);
        fclose(f);

        uint8_t leaf_ser[16];
        memcpy(leaf_ser, serial, 16);
        leaf_ser[15] ^= 0x55;
        leaf_tbs_len = tls_cert_build_x509_tbs_der(
            false, leaf_ser, "SailSight Boat CA A1B2", "sailsight.local",
            "20260101000000", "20280225000000",
            real_srv_pub, srv_ski, ca_ski, "192.168.8.42", leaf_tbs, sizeof(leaf_tbs));
        f = fopen("/tmp/ss_tls_test/leaf_tbs.der", "wb");
        assert(f && fwrite(leaf_tbs, 1, leaf_tbs_len, f) == leaf_tbs_len);
        fclose(f);

        assert(system(
            "openssl dgst -sha256 -sign /tmp/ss_tls_test/ca_ossl.pem -out /tmp/ss_tls_test/ca.sig /tmp/ss_tls_test/ca_tbs.der && "
            "openssl dgst -sha256 -sign /tmp/ss_tls_test/ca_ossl.pem -out /tmp/ss_tls_test/leaf.sig /tmp/ss_tls_test/leaf_tbs.der"
        ) == 0);

        uint8_t ca_sig[80], leaf_sig[80];
        f = fopen("/tmp/ss_tls_test/ca.sig", "rb");
        size_t ca_sig_len = f ? fread(ca_sig, 1, sizeof(ca_sig), f) : 0;
        if (f) fclose(f);
        f = fopen("/tmp/ss_tls_test/leaf.sig", "rb");
        size_t leaf_sig_len = f ? fread(leaf_sig, 1, sizeof(leaf_sig), f) : 0;
        if (f) fclose(f);
        assert(ca_sig_len > 60 && leaf_sig_len > 60);

        uint8_t ca_der[900], leaf_der[980];
        size_t ca_der_len = tls_cert_wrap_x509_cert_der(ca_tbs, ca_tbs_len, ca_sig, ca_sig_len, ca_der, sizeof(ca_der));
        size_t leaf_der_len = tls_cert_wrap_x509_cert_der(leaf_tbs, leaf_tbs_len, leaf_sig, leaf_sig_len, leaf_der, sizeof(leaf_der));
        assert(ca_der_len > 250 && leaf_der_len > 300);

        char ca_pem[1200], leaf_pem[1400];
        assert(tls_cert_der_to_pem("CERTIFICATE", ca_der, ca_der_len, ca_pem, sizeof(ca_pem)) > 0);
        assert(tls_cert_der_to_pem("CERTIFICATE", leaf_der, leaf_der_len, leaf_pem, sizeof(leaf_pem)) > 0);

        f = fopen("/tmp/ss_tls_test/ca.crt", "w");
        assert(f && fputs(ca_pem, f) >= 0);
        fclose(f);
        f = fopen("/tmp/ss_tls_test/leaf.crt", "w");
        assert(f && fputs(leaf_pem, f) >= 0);
        fclose(f);

        assert(system("openssl verify -purpose sslserver -CAfile /tmp/ss_tls_test/ca.crt /tmp/ss_tls_test/leaf.crt >/dev/null") == 0);
        assert(system("rm -rf /tmp/ss_tls_test") == 0);
    }

    // 4. mDNS A query for SAILSIGHT.LOCAL (case-insensitive) with QU unicast bit set
    const uint8_t q_pkt[] = {
        0x12, 0x34, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        9, 'S','A','I','L','S','I','G','H','T',
        5, 'l','o','c','a','l',
        0,
        0x00, 0x01, // QTYPE = A
        0x80, 0x01, // QCLASS = IN | QU (unicast response)
    };
    uint8_t resp[256];
    bool unicast = false;
    uint32_t ip_be = inet_addr("192.168.4.1");
    size_t rlen = mdns_build_reply(q_pkt, sizeof(q_pkt), ip_be, resp, sizeof(resp), &unicast);
    assert(rlen > 24);
    assert(unicast == true);
    assert(resp[0] == 0x12 && resp[1] == 0x34);
    assert(resp[2] == 0x84 && resp[3] == 0x00);
    assert(resp[7] == 1);
    assert(memcmp(resp + rlen - 4, &ip_be, 4) == 0);

    // 5. mDNS AAAA query for sailsight.local -> negative NSEC answer (zero IPv6 timeout lag on iOS)
    const uint8_t q_aaaa[] = {
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        9, 's','a','i','l','s','i','g','h','t',
        5, 'l','o','c','a','l',
        0,
        0x00, 28,   // QTYPE = AAAA
        0x00, 0x01, // QCLASS = IN (multicast)
    };
    rlen = mdns_build_reply(q_aaaa, sizeof(q_aaaa), ip_be, resp, sizeof(resp), &unicast);
    assert(rlen > 24);
    assert(unicast == false);
    assert(resp[7] == 1);

    // 6. Unrelated mDNS query (printer.local) -> ignored (returns 0)
    const uint8_t q_other[] = {
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        7, 'p','r','i','n','t','e','r',
        5, 'l','o','c','a','l',
        0,
        0x00, 0x01, 0x00, 0x01,
    };
    assert(mdns_build_reply(q_other, sizeof(q_other), ip_be, resp, sizeof(resp), &unicast) == 0);

    printf("mdns_srv & tls_cert: all X.509 + OpenSSL sslserver verify + mDNS tests passed!\n");
    return 0;
}
