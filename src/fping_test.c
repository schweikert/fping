#include "config.h"

#include "fping.h"
#include "greatest.h"
#include "seqmap.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/in_systm.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#ifdef IPV6
#include <fcntl.h>
#include <netinet/icmp6.h>
#include <netinet/ip6.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

TEST calc_loop_event_storage_count_normal_cases(void)
{
    /* perhost_interval > timeout or interval > timeout */
    ASSERT_EQ(1, calc_loop_event_storage_count(500000000, 1000000000, 10000000));
    ASSERT_EQ(1, calc_loop_event_storage_count(500000000, 10000000, 1000000000));

    /* timeout == min_interval */
    ASSERT_EQ(2, calc_loop_event_storage_count(500000000, 500000000, 10000000));

    /* perhost_interval >= interval */
    ASSERT_EQ(6, calc_loop_event_storage_count(500000000, 100000000, 10000000));

    /* perhost_interval < interval: min_interval is bounded by interval */
    ASSERT_EQ(51, calc_loop_event_storage_count(500000000, 1000000, 10000000));

    /* perhost_interval == 0, interval > 0 */
    ASSERT_EQ(51, calc_loop_event_storage_count(500000000, 0, 10000000));

    PASS();
}

TEST calc_loop_event_storage_count_zero_and_negative(void)
{
    /* Non-positive timeout */
    ASSERT_EQ(1, calc_loop_event_storage_count(0, 10000000, 1000000));
    ASSERT_EQ(1, calc_loop_event_storage_count(-1, 10000000, 1000000));
    ASSERT_EQ(1, calc_loop_event_storage_count(INT64_MIN, 0, 0));

    /* Non-positive effective interval (-l -p 0 -i 0 must not divide by zero) */
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(500000000, 0, 0));
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(500000000, -1, -1));

    PASS();
}

TEST calc_loop_event_storage_count_seqmap_cap_and_overflow(void)
{
    /* Boundary values around SEQMAP_MAXSEQ */
    ASSERT_EQ(SEQMAP_MAXSEQ - 1, calc_loop_event_storage_count(SEQMAP_MAXSEQ - 2, 1, 0));
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(SEQMAP_MAXSEQ - 1, 1, 0));
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(SEQMAP_MAXSEQ, 1, 0));

    /* Large timeout with perhost_interval == 0, interval > 0 */
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(1000000000000LL, 0, 1000000));

    /* Non-root SIGFPE reproducer (-l -p 10 -t 42949672950): 1 + timeout/p == 0x100000000LL */
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(42949672950000000LL, 10000000LL, 1000000LL));

    /* Extreme overflow check */
    ASSERT_EQ(SEQMAP_MAXSEQ, calc_loop_event_storage_count(INT64_MAX, 1, 0));

    PASS();
}

TEST stats_add_preserves_zero_min_reply(void)
{
    HOST_ENTRY h;
    int64_t resp_times[4];

    memset(&opt, 0, sizeof(opt));
    memset(&h, 0, sizeof(h));
    h.resp_times = resp_times;

    /* First reply has 0 ns RTT: subsequent larger RTT must not overwrite min */
    stats_add(&h, 0, 1, 0);
    stats_add(&h, 1, 1, 5000);
    ASSERT_EQ(2, h.num_recv);
    ASSERT_EQ(0, h.min_reply);
    ASSERT_EQ(0, h.min_reply_i);
    ASSERT_EQ(5000, h.max_reply);
    ASSERT_EQ(5000, h.max_reply_i);

    /* Same behavior after resetting interval stats */
    stats_reset_interval(&h);
    stats_add(&h, 2, 1, 0);
    stats_add(&h, 3, 1, 8000);
    ASSERT_EQ(0, h.min_reply_i);
    ASSERT_EQ(8000, h.max_reply_i);

    /* Descending non-zero -> smaller -> zero updates min properly */
    memset(&h, 0, sizeof(h));
    h.resp_times = resp_times;
    stats_add(&h, 0, 1, 5000);
    ASSERT_EQ(5000, h.min_reply);
    stats_add(&h, 1, 1, 1000);
    ASSERT_EQ(1000, h.min_reply);
    stats_add(&h, 2, 1, 0);
    ASSERT_EQ(0, h.min_reply);

    PASS();
}

#ifdef IPV6
static int make_dummy_fd(void)
{
    int p[2];
    if (pipe(p) != 0)
        return -1;
    close(p[1]);
    return p[0];
}

static int fd_is_open(int fd)
{
    return fcntl(fd, F_GETFD) != -1;
}

TEST close_unused_sockets_cases(void)
{
    HOST_ENTRY h4 = { 0 }, h6 = { 0 };
    HOST_ENTRY *v4_only[] = { &h4 };
    HOST_ENTRY *v6_only[] = { &h6 };
    HOST_ENTRY *both[] = { &h4, &h6 };
    int s4, s6, orig;

    h4.saddr.ss_family = AF_INET;
    h6.saddr.ss_family = AF_INET6;

    /* IPv4-only: closes sock6, keeps sock4 */
    s4 = make_dummy_fd();
    s6 = orig = make_dummy_fd();
    ASSERT(s4 >= 0 && s6 >= 0);
    close_unused_sockets(v4_only, 1, &s4, &s6);
    ASSERT(s4 >= 0 && fd_is_open(s4));
    ASSERT_EQ(-1, s6);
    ASSERT(!fd_is_open(orig));
    close(s4);

    /* IPv6-only: closes sock4, keeps sock6 */
    s4 = orig = make_dummy_fd();
    s6 = make_dummy_fd();
    ASSERT(s4 >= 0 && s6 >= 0);
    close_unused_sockets(v6_only, 1, &s4, &s6);
    ASSERT_EQ(-1, s4);
    ASSERT(!fd_is_open(orig));
    ASSERT(s6 >= 0 && fd_is_open(s6));
    close(s6);

    /* Dual-stack: keeps both open */
    s4 = make_dummy_fd();
    s6 = make_dummy_fd();
    ASSERT(s4 >= 0 && s6 >= 0);
    close_unused_sockets(both, 2, &s4, &s6);
    ASSERT(s4 >= 0 && fd_is_open(s4));
    ASSERT(s6 >= 0 && fd_is_open(s6));
    close(s4);
    close(s6);

    /* Already-closed sockets and NULL pointers */
    s4 = -1;
    s6 = -1;
    close_unused_sockets(v4_only, 1, &s4, &s6);
    ASSERT_EQ(-1, s4);
    ASSERT_EQ(-1, s6);
    close_unused_sockets(NULL, 0, NULL, NULL);

    PASS();
}
#endif

enum { MAX_IPV4_HLEN = 15 * 4 };

/* Write a 20-byte IPv4 header (caller must zero any option bytes past +20):
 *  - dst:    output buffer (>= 20 bytes, unaligned ok).
 *  - hl:     IHL in 32-bit words (0..15).
 *  - tos:    Type of Service.
 *  - ttl:    Time to Live.
 *  - proto:  protocol (e.g. IPPROTO_ICMP).
 *  - dst_ip: destination IPv4 address (network byte order). */
static void write_ip4(char *dst, unsigned int hl, uint8_t tos, uint8_t ttl, uint8_t proto, uint32_t dst_ip)
{
    struct ip ip;
    memset(&ip, 0, sizeof(ip));
    ip.ip_tos = tos;
    ip.ip_ttl = ttl;
    ip.ip_p = proto;
    ip.ip_dst.s_addr = dst_ip;
    memcpy(dst, &ip, sizeof(ip));
    /* Write wire byte 0 (version 4 in high nibble, IHL in low nibble) directly
     * to avoid endian and Alpha (ip_vhl) bitfield layout differences. */
    ((unsigned char *)dst)[0] = (unsigned char)(0x40 | (hl & 0x0F));
}

/* Write an 8-byte (ICMP_MINLEN) ICMPv4 header:
 *  - dst:  output buffer (>= ICMP_MINLEN bytes, unaligned ok).
 *  - type: ICMP type.
 *  - code: ICMP code.
 *  - id:   identifier (network byte order).
 *  - seq:  sequence number (network byte order). */
static void write_icmp4(char *dst, uint8_t type, uint8_t code, uint16_t id, uint16_t seq)
{
    struct icmp hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.icmp_type = type;
    hdr.icmp_code = code;
    hdr.icmp_id = id;
    hdr.icmp_seq = seq;
    memcpy(dst, &hdr, ICMP_MINLEN);
}

/* Build an IPv4 ICMP error packet and return its wire length:
 *   [outer IP (outer_hl*4)] [outer ICMP (8B)] [quoted IP (sent_hl*4)] [quoted ICMP (8B)]
 *  - buf:        output buffer (zeroed up to buf_sz).
 *  - buf_sz:     capacity of buf in bytes.
 *  - outer_hl:   outer IHL in 32-bit words (0 omits outer IP for DGRAM mode).
 *  - outer_type: outer ICMP error type.
 *  - code:       outer ICMP error code.
 *  - sent_hl:    quoted IHL in 32-bit words (4 places quoted ICMP at +16 over
 *                ip_dst, leaving ip_p at +9 intact to test sent_hlen < 20).
 *  - sent_proto: quoted IPv4 protocol.
 *  - sent_type:  quoted ICMP type.
 *  - sent_id:    quoted ICMP identifier (network byte order).
 *  - sent_seq:   quoted ICMP sequence number (network byte order). */
static size_t build_v4_err(
    char *buf, size_t buf_sz, unsigned int outer_hl, uint8_t outer_type, uint8_t code,
    unsigned int sent_hl, uint8_t sent_proto, uint8_t sent_type, uint16_t sent_id, uint16_t sent_seq)
{
    size_t outer_len = outer_hl * 4;
    size_t sent_off = outer_len + ICMP_MINLEN;
    size_t sent_len = sent_hl * 4;

    memset(buf, 0, buf_sz);
    if (outer_hl > 0) {
        write_ip4(buf, outer_hl, 0, 64, IPPROTO_ICMP, 0);
    }
    write_icmp4(buf + outer_len, outer_type, code, 0, 0);
    write_ip4(buf + sent_off, sent_hl, 0, 64, sent_proto, 0);
    write_icmp4(buf + sent_off + sent_len, sent_type, 0, sent_id, sent_seq);
    return sent_off + sent_len + ICMP_MINLEN;
}

/* Copy pkt into malloc(len + 1) at odd offset buf + 1 (verifying unaligned
 * reads under UBSan while keeping the end flush against ASan's right-redzone)
 * and poison *res with 0xAA to verify full initialization. */
static ICMP_DECODE_STATUS call_decode_v4(const void *pkt, size_t len, unsigned int flags, ICMP_DECODE_RESULT *res)
{
    char *buf = malloc(len + 1);
    ICMP_DECODE_STATUS st;

    if (buf == NULL)
        abort();
    if (len > 0)
        memcpy(buf + 1, pkt, len);
    memset(res, 0xAA, sizeof(*res));
    st = decode_icmp_ipv4(buf + 1, len, flags, res);
    free(buf);
    return st;
}

#ifdef IPV6
/* Same ASan right-redzone, unaligned-input, and *res-poisoning wrapper as call_decode_v4(). */
static ICMP_DECODE_STATUS call_decode_v6(const void *pkt, size_t len, ICMP_DECODE_RESULT *res)
{
    char *buf = malloc(len + 1);
    ICMP_DECODE_STATUS st;

    if (buf == NULL)
        abort();
    if (len > 0)
        memcpy(buf + 1, pkt, len);
    memset(res, 0xAA, sizeof(*res));
    st = decode_icmp_ipv6(buf + 1, len, res);
    free(buf);
    return st;
}
#endif

TEST decode_ipv4_reply_bounds(void)
{
    ICMP_DECODE_RESULT res;
    char pkt[MAX_IPV4_HLEN + ICMP_MINLEN + ICMP_TIMESTAMP_DATA_SIZE];
    const size_t max_echo_len = MAX_IPV4_HLEN + ICMP_MINLEN;
    uint32_t dst_ip = htonl(0x0A141E28U); /* 10.20.30.40 */

    /* Max IPv4 options (ip_hl = 15 -> 60B): verifies all 4 ip_hl bits, header fields, and 60+8 = 68B vs 67B */
    memset(pkt, 0, sizeof(pkt));
    write_ip4(pkt, 15, 0x20, 64, IPPROTO_ICMP, dst_ip);
    write_icmp4(pkt + MAX_IPV4_HLEN, ICMP_ECHOREPLY, 0, htons(0x4321), htons(0x0102));
    ASSERT_EQ(ICMP_DECODE_VALID_REPLY, call_decode_v4(pkt, max_echo_len, 0, &res));
    ASSERT_EQ(MAX_IPV4_HLEN, res.ip_hlen);
    ASSERT_EQ(ICMP_ECHOREPLY, res.icmp_type);
    ASSERT_EQ(0, res.icmp_code);
    /* Non-palindromic values verify byte order: res.id stays net-order, res.seq is host-order. */
    ASSERT_EQ(htons(0x4321), res.id);
    ASSERT_EQ(0x0102, res.seq);
    ASSERT_EQ(0x20, res.ip_tos);
    ASSERT_EQ(64, res.ip_ttl);
    ASSERT_EQ(dst_ip, res.ipv4_dst.s_addr);
    ASSERT_EQ(0, res.has_tstamp);
    ASSERT_EQ(ICMP_DECODE_TOO_SHORT, call_decode_v4(pkt, max_echo_len - 1, 0, &res));

    /* Malformed outer headers: 19B (truncated IPv4 hdr) -> INVALID,
     * 20B (valid IPv4 hdr, 0B ICMP) -> TOO_SHORT, and invalid ip_hl = 4 (< 5). */
    memset(pkt, 0, sizeof(pkt));
    write_ip4(pkt, 5, 0, 64, IPPROTO_ICMP, 0);
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, sizeof(struct ip) - 1, 0, &res));
    ASSERT_EQ(ICMP_DECODE_TOO_SHORT, call_decode_v4(pkt, sizeof(struct ip), 0, &res));
    write_ip4(pkt, 4, 0, 64, IPPROTO_ICMP, 0);
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, sizeof(struct ip) + ICMP_MINLEN, 0, &res));

    /* DGRAM stripped IP header (8B ok with ip_hlen == 0 and zeroed IP fields, 7B TOO_SHORT) */
    memset(pkt, 0, sizeof(pkt));
    write_icmp4(pkt, ICMP_ECHOREPLY, 0, htons(0x1357), htons(0x0203));
    ASSERT_EQ(ICMP_DECODE_VALID_REPLY, call_decode_v4(pkt, ICMP_MINLEN, ICMP_DECODE_STRIPPED_IP_HDR, &res));
    ASSERT_EQ(0, res.ip_hlen);
    ASSERT_EQ(ICMP_ECHOREPLY, res.icmp_type);
    ASSERT_EQ(htons(0x1357), res.id);
    ASSERT_EQ(0x0203, res.seq);
    ASSERT_EQ(0, res.ip_tos);
    ASSERT_EQ(0, res.ip_ttl);
    ASSERT_EQ(0U, res.ipv4_dst.s_addr);
    ASSERT_EQ(ICMP_DECODE_TOO_SHORT, call_decode_v4(pkt, ICMP_MINLEN - 1, ICMP_DECODE_STRIPPED_IP_HDR, &res));

    /* Timestamp Reply with max IPv4 options (60+8+12 = 80B vs 79B) and mode mismatches */
    uint32_t ts_net[3] = { htonl(0x01020304U), htonl(0x11223344U), htonl(0x21222324U) };
    const size_t raw_ts_len = MAX_IPV4_HLEN + ICMP_MINLEN + ICMP_TIMESTAMP_DATA_SIZE;
    memset(pkt, 0, sizeof(pkt));
    write_ip4(pkt, 15, 0, 64, IPPROTO_ICMP, dst_ip);
    write_icmp4(pkt + MAX_IPV4_HLEN, ICMP_TSTAMPREPLY, 0, htons(0x2345), htons(0x0304));
    memcpy(pkt + MAX_IPV4_HLEN + ICMP_MINLEN, ts_net, sizeof(ts_net));
    ASSERT_EQ(ICMP_DECODE_VALID_REPLY, call_decode_v4(pkt, raw_ts_len, ICMP_DECODE_TIMESTAMP, &res));
    ASSERT_EQ(MAX_IPV4_HLEN, res.ip_hlen);
    ASSERT_EQ(ICMP_TSTAMPREPLY, res.icmp_type);
    ASSERT_EQ(1, res.has_tstamp);
    ASSERT_EQ(0x01020304U, res.otime_ms);
    ASSERT_EQ(0x11223344U, res.rtime_ms);
    ASSERT_EQ(0x21222324U, res.ttime_ms);
    ASSERT_EQ(ICMP_DECODE_TOO_SHORT_TSTAMP, call_decode_v4(pkt, raw_ts_len - 1, ICMP_DECODE_TIMESTAMP, &res));
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, raw_ts_len, 0, &res));

    memset(pkt, 0, sizeof(pkt));
    write_ip4(pkt, 5, 0, 64, IPPROTO_ICMP, 0);
    write_icmp4(pkt + sizeof(struct ip), ICMP_ECHOREPLY, 0, htons(0x2345), htons(1));
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, sizeof(struct ip) + ICMP_MINLEN, ICMP_DECODE_TIMESTAMP, &res));

    PASS();
}

TEST decode_ipv4_error_bounds(void)
{
    ICMP_DECODE_RESULT res;
    char pkt[MAX_IPV4_HLEN + ICMP_MINLEN + MAX_IPV4_HLEN + ICMP_MINLEN];
    const size_t min_err = sizeof(struct ip) + ICMP_MINLEN + sizeof(struct ip) + ICMP_MINLEN;

    /* Minimum 56B error accepted; 55B rejected */
    size_t len = build_v4_err(pkt, sizeof(pkt), 5, ICMP_UNREACH, 4, 5, IPPROTO_ICMP, ICMP_ECHO, htons(0x1234), htons(0x0102));
    ASSERT_EQ(ICMP_DECODE_VALID_ERROR, call_decode_v4(pkt, len, 0, &res));
    ASSERT_EQ(ICMP_UNREACH, res.icmp_type);
    ASSERT_EQ(4, res.icmp_code);
    ASSERT_EQ(htons(0x1234), res.id);
    ASSERT_EQ(0x0102, res.seq);
    ASSERT_EQ(20, res.ip_hlen);
    ASSERT_EQ(0, res.has_tstamp);
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, len - 1, 0, &res));

    /* Stripped DGRAM 36B error accepted; 35B rejected */
    len = build_v4_err(pkt, sizeof(pkt), 0, ICMP_TIMXCEED, 0, 5, IPPROTO_ICMP, ICMP_ECHO, htons(0x1234), htons(0x0102));
    ASSERT_EQ(ICMP_DECODE_VALID_ERROR, call_decode_v4(pkt, len, ICMP_DECODE_STRIPPED_IP_HDR, &res));
    ASSERT_EQ(0, res.ip_hlen);
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, len - 1, ICMP_DECODE_STRIPPED_IP_HDR, &res));

    /* Asymmetric 14/15 options (56B outer, 60B quoted -> 132B ok, 131B invalid):
     * distinct IHLs catch outer/quoted hlen mixups; out-of-range code 255 is still valid. */
    len = build_v4_err(pkt, sizeof(pkt), 14, ICMP_UNREACH, 255, 15, IPPROTO_ICMP, ICMP_ECHO, htons(0x5678), htons(0x0304));
    ASSERT_EQ(ICMP_DECODE_VALID_ERROR, call_decode_v4(pkt, len, 0, &res));
    ASSERT_EQ(56, res.ip_hlen);
    ASSERT_EQ(255, res.icmp_code);
    ASSERT_EQ(htons(0x5678), res.id);
    ASSERT_EQ(0x0304, res.seq);
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, len - 1, 0, &res));
    /* 83B (56+8+19) truncates inside sent_ip with outer options, catching hardcoded sizeof(struct ip). */
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, 56 + ICMP_MINLEN + sizeof(struct ip) - 1, 0, &res));

    /* Timestamp mode error: quoting ICMP_TSTAMP accepted, quoting ICMP_ECHO rejected */
    len = build_v4_err(pkt, sizeof(pkt), 5, ICMP_UNREACH, 0, 5, IPPROTO_ICMP, ICMP_TSTAMP, htons(0x1234), htons(5));
    ASSERT_EQ(ICMP_DECODE_VALID_ERROR, call_decode_v4(pkt, len, ICMP_DECODE_TIMESTAMP, &res));
    len = build_v4_err(pkt, sizeof(pkt), 5, ICMP_UNREACH, 0, 5, IPPROTO_ICMP, ICMP_ECHO, htons(0x1234), htons(5));
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v4(pkt, len, ICMP_DECODE_TIMESTAMP, &res));

    /* Single-field rejections at min_err (56B clears the outer length guard even
     * when sent_hl = 4 builds 52B, isolating sent_hlen < 20). */
    const struct {
        const char *name;
        uint8_t outer_type;
        unsigned int sent_hl;
        uint8_t proto;
        uint8_t sent_type;
    } bad_err[] = {
        { "non_icmp_proto",       ICMP_UNREACH, 5, IPPROTO_TCP,  ICMP_ECHO },
        { "sent_hl_4",            ICMP_UNREACH, 4, IPPROTO_ICMP, ICMP_ECHO },
        { "wrong_inner_type",     ICMP_UNREACH, 5, IPPROTO_ICMP, ICMP_ECHOREPLY },
        { "non_error_outer_type", ICMP_ECHO,    5, IPPROTO_ICMP, ICMP_ECHO },
    };
    for (size_t i = 0; i < sizeof(bad_err) / sizeof(bad_err[0]); i++) {
        build_v4_err(pkt, sizeof(pkt), 5, bad_err[i].outer_type, 0, bad_err[i].sent_hl,
            bad_err[i].proto, bad_err[i].sent_type, htons(0x1234), htons(1));
        ASSERT_EQm(bad_err[i].name, ICMP_DECODE_INVALID, call_decode_v4(pkt, min_err, 0, &res));
    }

    PASS();
}

#ifdef IPV6
TEST decode_ipv6_bounds(void)
{
    ICMP_DECODE_RESULT res;
    struct {
        struct icmp6_hdr icp;
        struct ip6_hdr sent_ip;
        struct icmp6_hdr sent_icmp;
    } base, pkt;

    /* Ensure zero struct padding (8 + 40 + 8 = 56B) so &base matches wire layout. */
    ASSERT_EQ(56, (int)sizeof(base));

    /* Valid 8B Echo Reply; 7B TOO_SHORT */
    memset(&base, 0, sizeof(base));
    base.icp.icmp6_type = ICMP6_ECHO_REPLY;
    base.icp.icmp6_id = htons(0x5678);
    base.icp.icmp6_seq = htons(0x0102);
    ASSERT_EQ(ICMP_DECODE_VALID_REPLY, call_decode_v6(&base, sizeof(base.icp), &res));
    ASSERT_EQ(ICMP6_ECHO_REPLY, res.icmp_type);
    ASSERT_EQ(0, res.icmp_code);
    ASSERT_EQ(htons(0x5678), res.id);
    ASSERT_EQ(0x0102, res.seq);
    ASSERT_EQ(0, res.ip_hlen);
    ASSERT_EQ(0, res.has_tstamp);
    ASSERT_EQ(ICMP_DECODE_TOO_SHORT, call_decode_v6(&base, sizeof(base.icp) - 1, &res));

    /* Valid 56B ICMPv6 error; 55B, non-ICMPv6 next header, and wrong inner type rejected */
    memset(&base, 0, sizeof(base));
    base.icp.icmp6_type = ICMP6_PARAM_PROB;
    base.icp.icmp6_code = 255;
    base.sent_ip.ip6_nxt = IPPROTO_ICMPV6;
    base.sent_icmp.icmp6_type = ICMP6_ECHO_REQUEST;
    base.sent_icmp.icmp6_id = htons(0xABCD);
    base.sent_icmp.icmp6_seq = htons(0x0304);
    ASSERT_EQ(ICMP_DECODE_VALID_ERROR, call_decode_v6(&base, sizeof(base), &res));
    ASSERT_EQ(ICMP6_PARAM_PROB, res.icmp_type);
    ASSERT_EQ(255, res.icmp_code);
    ASSERT_EQ(htons(0xABCD), res.id);
    ASSERT_EQ(0x0304, res.seq);
    ASSERT_EQ(0, res.ip_hlen);
    ASSERT_EQ(0, res.has_tstamp);

    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v6(&base, sizeof(base) - 1, &res));
    pkt = base;
    pkt.sent_ip.ip6_nxt = IPPROTO_TCP;
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v6(&pkt, sizeof(pkt), &res));
    pkt = base;
    pkt.sent_icmp.icmp6_type = ICMP6_ECHO_REPLY;
    ASSERT_EQ(ICMP_DECODE_INVALID, call_decode_v6(&pkt, sizeof(pkt), &res));

    PASS();
}
#endif

TEST icmp_error_formatting(void)
{
    /* IPv4: decode_icmp_ipv4() classifies errors via non-NULL return from icmp_error_desc_ipv4() */
    ASSERT_STR_EQ("ICMP Network Unreachable", icmp_error_desc_ipv4(ICMP_UNREACH, 0));
    ASSERT_STR_EQ("ICMP Unreachable (Invalid Code)", icmp_error_desc_ipv4(ICMP_UNREACH, 255));
    ASSERT(icmp_error_desc_ipv4(ICMP_SOURCEQUENCH, 0) != NULL);
    ASSERT(icmp_error_desc_ipv4(ICMP_REDIRECT, 0) != NULL);
    ASSERT_STR_EQ("ICMP Time Exceeded", icmp_error_desc_ipv4(ICMP_TIMXCEED, 0));
    ASSERT(icmp_error_desc_ipv4(ICMP_PARAMPROB, 0) != NULL);
    ASSERT_EQ(NULL, icmp_error_desc_ipv4(ICMP_ECHO, 0));
    ASSERT_EQ(NULL, icmp_error_desc_ipv4(200, 0));
    for (int c = 0; c <= 255; c++) {
        const char *desc = icmp_error_desc_ipv4(ICMP_UNREACH, (uint8_t)c);
        ASSERT(desc != NULL && desc[0] != '\0');
    }

#ifdef IPV6
    char buf[128];
    format_icmp_error_ipv6(ICMP6_DST_UNREACH, 0, buf, sizeof(buf));
    ASSERT_STR_EQ("ICMPv6 Destination Unreachable (No route to destination)", buf);
    format_icmp_error_ipv6(ICMP6_DST_UNREACH, 255, buf, sizeof(buf));
    ASSERT_STR_EQ("ICMPv6 Destination Unreachable (Code 255)", buf);
    format_icmp_error_ipv6(ICMP6_PACKET_TOO_BIG, 0, buf, sizeof(buf));
    ASSERT_STR_EQ("ICMPv6 Packet Too Big", buf);
    format_icmp_error_ipv6(200, 255, buf, sizeof(buf));
    ASSERT_STR_EQ("ICMPv6 Type 200 Code 255", buf);

    /* Sweep 0..255 across coded ICMPv6 types under ASan without pinning MAXCODE */
    const uint8_t v6_types[] = { ICMP6_DST_UNREACH, ICMP6_TIME_EXCEEDED, ICMP6_PARAM_PROB };
    for (size_t i = 0; i < sizeof(v6_types) / sizeof(v6_types[0]); i++) {
        for (int c = 0; c <= 255; c++) {
            buf[0] = '\0';
            format_icmp_error_ipv6(v6_types[i], (uint8_t)c, buf, sizeof(buf));
            ASSERT(buf[0] != '\0');
            ASSERT_EQ(NULL, strstr(buf, "(null)"));
        }
    }

    /* Small buffer truncates cleanly with NUL termination */
    char small[16];
    memset(small, 0xAA, sizeof(small));
    format_icmp_error_ipv6(ICMP6_PACKET_TOO_BIG, 0, small, sizeof(small));
    ASSERT_STR_EQ("ICMPv6 Packet T", small);
#endif

    PASS();
}

SUITE(fping_suite)
{
    RUN_TEST(calc_loop_event_storage_count_normal_cases);
    RUN_TEST(calc_loop_event_storage_count_zero_and_negative);
    RUN_TEST(calc_loop_event_storage_count_seqmap_cap_and_overflow);
    RUN_TEST(stats_add_preserves_zero_min_reply);
#ifdef IPV6
    RUN_TEST(close_unused_sockets_cases);
#endif
}

SUITE(decode_icmp_suite)
{
    RUN_TEST(decode_ipv4_reply_bounds);
    RUN_TEST(decode_ipv4_error_bounds);
#ifdef IPV6
    RUN_TEST(decode_ipv6_bounds);
#endif
    RUN_TEST(icmp_error_formatting);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fping_suite);
    RUN_SUITE(decode_icmp_suite);
    GREATEST_MAIN_END();
}
