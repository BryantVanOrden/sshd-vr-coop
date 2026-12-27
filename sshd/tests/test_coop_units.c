/* Transport units (no sockets): SipHash vectors, the datagram frame and its tag, names, invite codes, the join-code key. */
#include "../coop/coop_net.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    /* SipHash-2-4 reference vectors (key 00..0f, input 00..len-1) */
    uint8_t in[16];
    for (int i = 0; i < 16; i++) in[i] = (uint8_t)i;
    uint64_t k0 = 0x0706050403020100ull, k1 = 0x0f0e0d0c0b0a0908ull;
    CHECK(coop_siphash24(k0, k1, in, 0) == 0x726fdb47dd0e0e31ull);
    CHECK(coop_siphash24(k0, k1, in, 15) == 0xa129ca6149be45e5ull);
    CHECK(coop_siphash24(k0, k1, in, 8) != coop_siphash24(k0, k1, in, 9));

    /* constants: ports, magics, game tag differ from the sister Breath of the Wild project's and the stream layer's */
    CHECK(COOP_PORT_SESSION == 47800 && COOP_PORT_PRESENCE == 47801 && COOP_PROTOCOL == 1);
    CHECK(!memcmp(COOP_GAME_TAG, "SSHD", 4));
    CHECK(COOP_MAGIC_SESSION == (uint32_t)('S' | 'S' << 8 | 'C' << 16 | (uint32_t)'O' << 24));
    CHECK(COOP_MAGIC_SESSION != 0x4f435753u /* sister project "SWCO" */ && COOP_MAGIC_PRESENCE != 0x50435753u /* sister project "SWCP" */);

    /* frames */
    uint64_t a0, a1, b0, b1, o0, o1;
    coop_key_from_code("", &o0, &o1);
    coop_key_from_code("ABCD2345", &a0, &a1);
    coop_key_from_code("  abcd2345 \r\n", &b0, &b1);
    CHECK(a0 == b0 && a1 == b1);                         /* case and spaces do not matter */
    CHECK(a0 != o0 && (a1 != o1));
    uint8_t buf[600], pl[100];
    for (int i = 0; i < 100; i++) pl[i] = (uint8_t)(i * 7);
    CoopHdr h = {.version = COOP_PROTOCOL, .kind = COOP_K_STATE, .flags = 0x1234, .session = 0x1122334455667788ull, .echo = 0x99aabbccddeeff00ull, .seq = 0xdeadbeefu}, g;
    const uint8_t *p;
    int n = coop_frame_pack(buf, sizeof buf, &h, pl, 100, a0, a1);
    CHECK(n == COOP_HEADER_LEN + 100 + COOP_TAG_LEN);
    CHECK(buf[0] == 'S' && buf[1] == 'S' && buf[2] == 'C' && buf[3] == 'O' && buf[4] == 1 && buf[5] == COOP_K_STATE);
    CHECK(buf[8] == 0x88 && buf[15] == 0x11 && buf[24] == 0xef && buf[27] == 0xde);   /* little endian */
    CHECK(coop_frame_unpack(buf, n, a0, a1, &g, &p) == 100 && !memcmp(p, pl, 100));
    CHECK(g.version == 1 && g.kind == COOP_K_STATE && g.flags == 0x1234 && g.session == h.session && g.echo == h.echo && g.seq == h.seq);
    CHECK(coop_frame_unpack(buf, n, o0, o1, &g, &p) < 0);   /* another join code */
    CHECK(coop_frame_unpack(buf, n, 1, 2, &g, &p) < 0);
    for (int i = 0; i < n; i++) {                           /* any flipped byte (header, payload or tag) is rejected */
        buf[i] ^= 0x40;
        CHECK(coop_frame_unpack(buf, n, a0, a1, &g, &p) < 0);
        buf[i] ^= 0x40;
    }
    CHECK(coop_frame_unpack(buf, n - 1, a0, a1, &g, &p) < 0 && coop_frame_unpack(buf, 10, a0, a1, &g, &p) < 0);
    CHECK(coop_frame_pack(buf, 30, &h, pl, 100, a0, a1) < 0);   /* does not fit */
    /* a datagram shaped as the sister project's: its magic is "SWCO" and its tag is SipHash under that key: dropped by magic alone */
    n = coop_frame_pack(buf, sizeof buf, &h, pl, 100, a0, a1);
    buf[1] = 'W';
    CHECK(coop_frame_unpack(buf, n, a0, a1, &g, &p) < 0);
    CHECK(coop_frame_pack(buf, sizeof buf, &h, NULL, 0, o0, o1) == COOP_HEADER_LEN + COOP_TAG_LEN);

    /* names */
    CHECK(coop_name_ok("Link") && coop_name_ok("Zo\xc3\xab") && !coop_name_ok("bad\x01") && !coop_name_ok("\xc0\xaf") && !coop_name_ok("\xed\xa0\x80"));
    char nm[COOP_NAME_LEN];
    coop_name_clean("  Zelda  ", nm);
    CHECK(!strcmp(nm, "Zelda"));
    coop_name_clean("ab\x01" "cd", nm);
    CHECK(!strcmp(nm, "ab?cd") && coop_name_ok(nm));
    coop_name_clean("0123456789012345678901234567890123456789", nm);
    CHECK(strlen(nm) == COOP_NAME_LEN - 1 && coop_name_ok(nm));
    coop_name_clean("0123456789012345678901\xc3\xab" "x", nm);   /* cut at a character boundary */
    CHECK(coop_name_ok(nm));
    char full[COOP_NAME_LEN];
    memset(full, 'a', sizeof full);
    CHECK(!coop_name_ok(full));                                /* not terminated */

    /* codes and invites */
    char code[COOP_CODE_LEN], code2[COOP_CODE_LEN], inv[COOP_INVITE_LEN];
    coop_net_make_code(code);
    CHECK(strlen(code) == 8);
    coop_net_make_code(code2);
    CHECK(strcmp(code, code2) != 0);
    uint32_t ip = (192u << 24) | (168u << 16) | (1u << 8) | 77u;
    uint32_t ip2;
    uint16_t port2;
    char c2[COOP_CODE_LEN];
    CHECK(coop_net_invite_make(ip, 47800, "AB3D7XYZ", inv));
    CHECK(strlen(inv) == 29 && !strncmp(inv, "SSHD-", 5) && inv[9] == '-' && inv[14] == '-' && inv[19] == '-' && inv[24] == '-');
    CHECK(coop_net_is_invite(inv) && !coop_net_is_invite("192.168.1.77:47800") && !coop_net_is_invite("BOTW-ABCD-EFGH"));
    CHECK(coop_net_invite_parse(inv, &ip2, &port2, c2) && ip2 == ip && port2 == 47800 && !strcmp(c2, "AB3D7XYZ"));
    char low[COOP_INVITE_LEN];
    for (int i = 0; i < COOP_INVITE_LEN; i++) low[i] = inv[i] >= 'A' && inv[i] <= 'Z' ? (char)(inv[i] + 32) : inv[i];
    CHECK(coop_net_invite_parse(low, &ip2, &port2, c2) && ip2 == ip);
    for (int i = 5; i < 29; i++) {                              /* one symbol changed: the check byte catches it */
        if (inv[i] == '-') continue;
        char bad[COOP_INVITE_LEN];
        memcpy(bad, inv, sizeof bad);
        bad[i] = bad[i] == '2' ? '3' : '2';
        CHECK(!coop_net_invite_parse(bad, &ip2, &port2, c2));
    }
    CHECK(!coop_net_invite_parse("SSHD-AAAA", &ip2, &port2, c2) && !coop_net_invite_parse("BOTW-ABCD-EFGH-JKMN-PQRS-TVWX", &ip2, &port2, c2));
    CHECK(!coop_net_invite_make(ip, 47800, "short", inv) && !coop_net_invite_make(ip, 47800, "ABCDEFGU", inv));   /* U is not in the alphabet */
    for (int i = 0; i < 200; i++) {                             /* random round trips */
        char cc[COOP_CODE_LEN];
        coop_net_make_code(cc);
        uint32_t rip = (uint32_t)(i * 2654435761u);
        uint16_t rp = (uint16_t)(1024 + i * 37);
        CHECK(coop_net_invite_make(rip, rp, cc, inv) && coop_net_invite_parse(inv, &ip2, &port2, c2) && ip2 == rip && port2 == rp && !strcmp(c2, cc));
    }

    /* LAN addresses (the pair room admits only these) */
    CHECK(coop_net_lan_address(0x7f000001u) && coop_net_lan_address(0x0a000001u) && coop_net_lan_address(0xc0a80105u) && coop_net_lan_address(0xac100001u) &&
          coop_net_lan_address(0xa9fe0001u));
    CHECK(!coop_net_lan_address(0x08080808u) && !coop_net_lan_address(0xac200001u) && !coop_net_lan_address(0x64400001u));

    printf("%s: test_coop_units (%d checks, %d failed)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
