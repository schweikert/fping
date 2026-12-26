/*
 * fping: fast-ping, file-ping, favorite-ping, funky-ping
 *
 *   Ping a list of target hosts in a round robin fashion.
 *   A better ping overall.
 *
 * fping website:  http://www.fping.org
 *
 * Current maintainer of fping: David Schweikert
 * Please send suggestions and patches to: david@schweikert.ch
 *
 *
 * Original author:  Roland Schemers  <schemers@stanford.edu>
 * IPv6 Support:     Jeroen Massar    <jeroen@unfix.org / jeroen@ipng.nl>
 * Improved main loop: David Schweikert <david@schweikert.ch>
 * Debian Merge, TOS settings: Tobi Oetiker <tobi@oetiker.ch>
 * Bugfixes, byte order & senseful seq.-numbers: Stephan Fuhrmann (stephan.fuhrmann AT 1und1.de)
 *
 *
 * Redistribution and use in source and binary forms are permitted
 * provided that the above copyright notice and this paragraph are
 * duplicated in all such forms and that any documentation,
 * advertising materials, and other materials related to such
 * distribution and use acknowledge that the software was developed
 * by Stanford University.  The name of the University may not be used
 * to endorse or promote products derived from this software without
 * specific prior written permission.
 * THIS SOFTWARE IS PROVIDED ``AS IS'' AND WITHOUT ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, WITHOUT LIMITATION, THE IMPLIED
 * WARRANTIES OF MERCHANTIBILITY AND FITNESS FOR A PARTICULAR PURPOSE.
 */

#include "config.h"
#include "fping.h"
#include "flags.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <netinet/icmp6.h>

char* ping_buffer_ipv6 = 0;
size_t ping_pkt_size_ipv6;

#ifdef IPV6_PKTINFO
/* Interface index for outgoing packets (0 = not set, use routing table) */
static unsigned int outgoing_iface_idx_ipv6 = 0;

/* Source address for outgoing packets (used to populate ipi6_addr) */
static struct in6_addr outgoing_src_addr_ipv6;
static int outgoing_src_addr_set_ipv6 = 0;
#endif

/*
 * Open a non-blocking ICMPv6 socket, falling back from SOCK_RAW to
 * unprivileged SOCK_DGRAM.
 *
 * Outputs:
 *   socktype: set to SOCK_RAW or fallback SOCK_DGRAM.
 *
 * Returns:
 *   Open socket file descriptor (>= 0), or -1 on error (with errno set).
 *
 * Side effects:
 *   On SOCK_RAW sockets, installs an ICMP6_FILTER for echo replies and
 *   handled ICMPv6 errors (exiting with status 4 if setsockopt() fails).
 */
int open_ping_socket_ipv6(int *socktype)
{
    int s;

    /* create raw socket for ICMP6 calls (ping) */
    *socktype = SOCK_RAW;
    s = socket(AF_INET6, *socktype, IPPROTO_ICMPV6);
    if (s < 0) {
        /* try non-privileged icmp6 (works on Mac OSX without privileges, for example) */
        *socktype = SOCK_DGRAM;
        s = socket(AF_INET6, *socktype, IPPROTO_ICMPV6);
        if (s < 0) {
            return -1;
        }
    } else {
        /* receive only ICMP6 messages relevant for fping on raw socket */
        struct icmp6_filter recv_filter;

        ICMP6_FILTER_SETBLOCKALL(&recv_filter);
        ICMP6_FILTER_SETPASS(ICMP6_ECHO_REPLY, &recv_filter);
        ICMP6_FILTER_SETPASS(ICMP6_DST_UNREACH, &recv_filter);
        ICMP6_FILTER_SETPASS(ICMP6_PACKET_TOO_BIG, &recv_filter);
        ICMP6_FILTER_SETPASS(ICMP6_TIME_EXCEEDED, &recv_filter);
        ICMP6_FILTER_SETPASS(ICMP6_PARAM_PROB, &recv_filter);

        if (setsockopt(s, IPPROTO_ICMPV6, ICMP6_FILTER, &recv_filter, sizeof(recv_filter))) {
            errno_crash_and_burn("cannot set icmp6 message type filter"); /* LCOV_EXCL_LINE */
        }
    }

    /* Make sure that we use non-blocking IO */
    {
        int flags;

        if ((flags = fcntl(s, F_GETFL, 0)) < 0)
            perror("fcntl"); /* LCOV_EXCL_LINE */
        else if (fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0)
            perror("fcntl"); /* LCOV_EXCL_LINE */
    }

    return s;
}

/*
 * Set the outgoing interface index for IPv6 IPV6_PKTINFO sends (or 0 to use
 * normal routing); no-op when IPV6_PKTINFO is not defined.
 */
void socket_set_outgoing_iface_ipv6(unsigned int ifindex)
{
#ifdef IPV6_PKTINFO
    outgoing_iface_idx_ipv6 = ifindex;
#else
    (void)ifindex;
#endif
}

/* Allocate the IPv6 ICMP send buffer for ping_data_size payload bytes. */
void init_ping_buffer_ipv6(size_t ping_data_size)
{
    /* allocate ping buffer */
    ping_pkt_size_ipv6 = ping_data_size + sizeof(struct icmp6_hdr);
    ping_buffer_ipv6 = (char*)calloc(1, ping_pkt_size_ipv6);
    if (!ping_buffer_ipv6)
        crash_and_burn("can't malloc ping packet"); /* LCOV_EXCL_LINE */
}

/*
 * Bind an ICMPv6 socket to a source address and optionally query its
 * kernel-assigned ICMPv6 identifier.
 *
 * Inputs:
 *   s: open ICMPv6 socket file descriptor.
 *   src_addr: source IPv6 address to bind (in6addr_any for kernel default).
 *   ident: optional ICMPv6 identifier pointer (NULL to skip lookup).
 *
 * Outputs:
 *   ident: updated to the kernel-assigned ICMPv6 identifier (network byte
 *       order) when non-NULL and non-zero (SOCK_DGRAM sockets).
 *
 * Side effects:
 *   Binds socket s (and records *src_addr for outgoing-interface sends),
 *   exiting on failure.
 */
void socket_set_src_addr_ipv6(int s, struct in6_addr* src_addr, int *ident)
{
    struct sockaddr_in6 sa;
    socklen_t len = sizeof(sa);

#ifdef IPV6_PKTINFO
    /* Remember source address so we can set ipi6_addr in sendmsg() */
    outgoing_src_addr_ipv6 = *src_addr;
    outgoing_src_addr_set_ipv6 = 1;
#endif

    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_addr = *src_addr;
    if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) < 0)
        errno_crash_and_burn("cannot bind source address");

    if (ident) {
        memset(&sa, 0, len);
        if (getsockname(s, (struct sockaddr *)&sa, &len) < 0)
            errno_crash_and_burn("can't get ICMP6 socket identity"); /* LCOV_EXCL_LINE */

        if (sa.sin6_port)
            *ident = sa.sin6_port;
    }
}

/*
 * Build and send an ICMPv6 Echo Request packet to saddr.
 *
 * Inputs:
 *   s: open ICMPv6 socket file descriptor.
 *   saddr: destination IPv6 socket address.
 *   saddr_len: size of *saddr in bytes.
 *   icmp_seq_nr: ICMPv6 sequence number in host byte order.
 *   icmp_id_nr: ICMPv6 identifier in network byte order.
 *
 * Returns:
 *   Bytes sent on success, or -1 on error (with errno set).
 *
 * Side effects:
 *   Updates current_time_ns right before sending.
 */
int socket_sendto_ping_ipv6(int s, struct sockaddr* saddr, socklen_t saddr_len, uint16_t icmp_seq_nr, uint16_t icmp_id_nr)
{
    struct icmp6_hdr* icp;
#ifndef HAVE_ARC4RANDOM_BUF
    int n;
#endif

    icp = (struct icmp6_hdr*)ping_buffer_ipv6;
    icp->icmp6_type = ICMP6_ECHO_REQUEST;
    icp->icmp6_code = 0;
    icp->icmp6_seq = htons(icmp_seq_nr);
    icp->icmp6_id = icmp_id_nr;

    if (opt.random_data_on) {
#ifdef HAVE_ARC4RANDOM_BUF
        arc4random_buf(ping_buffer_ipv6 + sizeof(struct icmp6_hdr), ping_pkt_size_ipv6 - sizeof(struct icmp6_hdr));
#else
        for (n = sizeof(struct icmp6_hdr); n < ping_pkt_size_ipv6; ++n) {
            ping_buffer_ipv6[n] = random() & 0xFF;
        }
#endif
    }

    icp->icmp6_cksum = 0; /* The IPv6 stack calculates the checksum for us... */

#ifdef IPV6_PKTINFO
    if (outgoing_iface_idx_ipv6 != 0) {
        struct iovec iov = {
            .iov_base = icp,
            .iov_len  = ping_pkt_size_ipv6
        };

        union {
            char buf[CMSG_SPACE(sizeof(struct in6_pktinfo))];
            struct cmsghdr align;
        } cmsg_un;
        memset(&cmsg_un, 0, sizeof(cmsg_un));

        struct msghdr msg = {
            .msg_name       = saddr,
            .msg_namelen    = saddr_len,
            .msg_iov        = &iov,
            .msg_iovlen     = 1,
            .msg_control    = cmsg_un.buf,
            .msg_controllen = sizeof(cmsg_un.buf),
            .msg_flags      = 0
        };

        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = IPPROTO_IPV6;
        cmsg->cmsg_type  = IPV6_PKTINFO;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(struct in6_pktinfo));

        struct in6_pktinfo *pktinfo = (struct in6_pktinfo *)CMSG_DATA(cmsg);
        memset(pktinfo, 0, sizeof(*pktinfo));
        pktinfo->ipi6_ifindex = outgoing_iface_idx_ipv6;
        if (outgoing_src_addr_set_ipv6) {
            pktinfo->ipi6_addr = outgoing_src_addr_ipv6;
        }

        /* Refresh send timestamp right before sendmsg() to exclude -R payload fill and cmsg setup from RTT */
        update_current_time();
        return sendmsg(s, &msg, 0);
    }
#endif

    /* Refresh send timestamp right before sendto() to exclude -R payload fill from RTT */
    update_current_time();
    return sendto(s, icp, ping_pkt_size_ipv6, 0, saddr, saddr_len);
}
