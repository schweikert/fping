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

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

#include "config.h"
#include "fping.h"
#include "flags.h"
#include "options.h"
#include "optparse.h"

#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "seqmap.h"
#include "output.h"
#include "stats.h"

#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif /* HAVE_UNISTD_H */

#ifdef HAVE_STDLIB_H
#include <stdlib.h>
#endif /* HAVE_STDLIB_H */

#include <stddef.h>
#include <string.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#ifdef HAVE_SYS_FILE_H
#include <sys/file.h>
#endif /* HAVE_SYS_FILE_H */

#ifdef IPV6
#include <netinet/icmp6.h>
#include <netinet/ip6.h>
#endif
#include <netinet/in_systm.h>

#include <netinet/ip.h>
#include <netinet/ip_icmp.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <netdb.h>

#include <sys/select.h>

/*** compatibility ***/

/* Mac OS X's getaddrinfo() does not fail if we use an invalid combination,
 * e.g. AF_INET6 with "127.0.0.1". If we pass AI_UNUSABLE to flags, it behaves
 * like other platforms. But AI_UNUSABLE isn't available on other platforms,
 * and we can safely use 0 for flags instead.
 */
#ifndef AI_UNUSABLE
#define AI_UNUSABLE 0
#endif

/* On Linux, MSG_TRUNC makes recvmsg() return the full packet length even if
 * the buffer is smaller. On other platforms, use a 4096-byte buffer. */
#if defined(__linux__) && defined(MSG_TRUNC)
#define RECV_BUFSIZE 160
#else
#undef MSG_TRUNC
#define MSG_TRUNC 0
#define RECV_BUFSIZE 4096
#endif

#if defined(IPV6) && defined(IPV6_PKTINFO)
#define HAVE_OIFACE_IPV6 1
#else
#define HAVE_OIFACE_IPV6 0
#endif

#define HAVE_OIFACE (HAVE_OIFACE_IPV4 || HAVE_OIFACE_IPV6)

#if HAVE_OIFACE
#include <net/if.h>
#endif

/*** externals ***/

#ifndef h_errno
extern int h_errno;
#endif

#ifdef __cplusplus
}
#endif /* __cplusplus */

/*** Constants ***/

/* When kernel packet timestamps (SO_TIMESTAMPNS) are enabled, CLOCK_REALTIME
 * must be used so send timestamps match kernel receive timestamps. Otherwise,
 * prefer CLOCK_MONOTONIC for scheduling and RTT measurement, and convert to
 * CLOCK_REALTIME on demand via get_wallclock_ns() for wall-clock output.
 */
#ifdef HAVE_SO_TIMESTAMPNS
#define CLOCKID CLOCK_REALTIME
#define CLOCKID_IS_REALTIME 1
#elif defined(CLOCK_MONOTONIC)
#define CLOCKID CLOCK_MONOTONIC
#define CLOCKID_IS_REALTIME 0
#else
#define CLOCKID CLOCK_REALTIME
#define CLOCKID_IS_REALTIME 1
#endif

/*** Ping packet defines ***/

#define MAX_IP_PACKET 65535 /* (theoretical) max IPv4 packet size */
#define SIZE_IP_HDR 20 /* min IPv4 header size */
#define SIZE_ICMP_HDR 8 /* from ip_icmp.h */
#define MAX_PING_DATA (MAX_IP_PACKET - SIZE_IP_HDR - SIZE_ICMP_HDR)

#define MAX_GENERATE 131072 /* maximum number of hosts that -g can generate */
#define MAX_TARGET_NAME_LEN 255 /* maximum target name length read from file */

#ifdef FPING_SAFE_LIMITS
#define MIN_INTERVAL_MS 1 /* in millisec */
#define MIN_PERHOST_INTERVAL_MS 10 /* in millisec */
#else
#define MIN_INTERVAL_MS 0
/* Set a very low limit for the per-host interval, even if safe limits are
 * disabled, so that the memory allocation of the event storage is not
 * unreasonably high. 0.001 ms would mean in theory at least 592 mbps of data
 * sent to a single host, which probably doesn't make sense in any scenario. */
#define MIN_PERHOST_INTERVAL_MS 0.001
#endif

/* response time array flags */
#define RESP_WAITING -1
#define RESP_UNUSED -2
#define RESP_ERROR -3
#define RESP_TIMEOUT -4

/* debugging flags */
#if defined(DEBUG) || defined(_DEBUG)
#define DBG_TRACE 1
#define DBG_SENT_TIMES 2
#define DBG_RANDOM_LOSE_FEW 4
#define DBG_RANDOM_LOSE_MANY 8
#define DBG_PRINT_PER_SYSTEM 16
#define DBG_REPORT_ALL_RTTS 32
#endif /* DEBUG || _DEBUG */

/* Long names for ICMP packet types */
char *icmp_type_str[19] = {
    "ICMP Echo Reply", /* 0 */
    "",
    "",
    "ICMP Unreachable", /* 3 */
    "ICMP Source Quench", /* 4 */
    "ICMP Redirect", /* 5 */
    "",
    "",
    "ICMP Echo", /* 8 */
    "",
    "",
    "ICMP Time Exceeded", /* 11 */
    "ICMP Parameter Problem", /* 12 */
    "ICMP Timestamp Request", /* 13 */
    "ICMP Timestamp Reply", /* 14 */
    "ICMP Information Request", /* 15 */
    "ICMP Information Reply", /* 16 */
    "ICMP Mask Request", /* 17 */
    "ICMP Mask Reply" /* 18 */
};

char *icmp_unreach_str[16] = {
    "ICMP Network Unreachable", /* 0 */
    "ICMP Host Unreachable", /* 1 */
    "ICMP Protocol Unreachable", /* 2 */
    "ICMP Port Unreachable", /* 3 */
    "ICMP Unreachable (Fragmentation Needed)", /* 4 */
    "ICMP Unreachable (Source Route Failed)", /* 5 */
    "ICMP Unreachable (Destination Network Unknown)", /* 6 */
    "ICMP Unreachable (Destination Host Unknown)", /* 7 */
    "ICMP Unreachable (Source Host Isolated)", /* 8 */
    "ICMP Unreachable (Communication with Network Prohibited)", /* 9 */
    "ICMP Unreachable (Communication with Host Prohibited)", /* 10 */
    "ICMP Unreachable (Network Unreachable For Type Of Service)", /* 11 */
    "ICMP Unreachable (Host Unreachable For Type Of Service)", /* 12 */
    "ICMP Unreachable (Communication Administratively Prohibited)", /* 13 */
    "ICMP Unreachable (Host Precedence Violation)", /* 14 */
    "ICMP Unreachable (Precedence cutoff in effect)" /* 15 */
};

#define ICMP_UNREACH_MAXTYPE 15

#ifdef IPV6
/* Long names for ICMPv6 unreachable codes */
#define ICMP6_UNREACH_MAXCODE 9
char *icmp6_unreach_str[ICMP6_UNREACH_MAXCODE + 1] = {
    "No route to destination", /* 0 */
    "Communication with destination administratively prohibited", /* 1 */
    "Beyond scope of source address", /* 2 */
    "Address unreachable", /* 3 */
    "Port unreachable", /* 4 */
    "Source address failed ingress/egress policy", /* 5 */
    "Reject route to destination", /* 6 */
    "Error in Source Routing Header", /* 7 */
    "Headers too long", /* 8 */
    "Error in P-Route", /* 9 */
};

/* Long names for ICMPv6 time exceeded codes */
#define ICMP6_TIME_EXCEEDED_MAXCODE 1
char *icmp6_time_exceeded_str[ICMP6_TIME_EXCEEDED_MAXCODE + 1] = {
    "Hop limit exceeded in transit", /* 0 */
    "Fragment reassembly time exceeded", /* 1 */
};

/* Long names for ICMPv6 parameter problem codes */
#define ICMP6_PARAM_PROB_MAXCODE 10
char *icmp6_param_prob_str[ICMP6_PARAM_PROB_MAXCODE + 1] = {
    "Erroneous header field encountered", /* 0 */
    "Unrecognized Next Header type encountered", /* 1 */
    "Unrecognized IPv6 option encountered", /* 2 */
    "IPv6 First Fragment has incomplete IPv6 Header Chain", /* 3 */
    "SR Upper-layer Header Error", /* 4 */
    "Unrecognized Next Header type encountered by intermediate node", /* 5 */
    "Extension header too big", /* 6 */
    "Extension header chain too long", /* 7 */
    "Too many extension headers", /* 8 */
    "Too many options in extension header", /* 9 */
    "Option too big", /* 10 */
};
#endif

static IP_HEADER_RESULT default_ip_header_result(void) {
    IP_HEADER_RESULT res;
    res.tos = -1;
    res.ttl = -1;
    res.otime_ms = 0x80000000U;
    res.rtime_ms = 0x80000000U;
    res.ttime_ms = 0x80000000U;
    res.reply_dst_addr[0] = '\0';
    return res;
}

int event_storage_count;

/*** globals ***/

HOST_ENTRY **table = NULL; /* array of pointers to items in the list */

/* we keep two separate queues: a ping queue, for when the next ping should be
 * sent, and a timeout queue. the reason for having two separate queues is that
 * the ping period and the timeout value are different, so if we put them in
 * the same event queue, we would need to scan many more entries when inserting
 * into the sorted list.
 */
struct event_queue event_queue_ping;
struct event_queue event_queue_timeout;

char *prog;
int ident4 = 0; /* our icmp identity field */
int ident6 = 0;
const int sock_opt_on = 1; /* to activate a socket option */
int socket4 = -1;
int socktype4 = -1;
int socket4_strips_ip_header = 0;
#ifndef IPV6
int hints_ai_family = AF_INET;
#else
int socket6 = -1;
int socktype6 = -1;
int hints_ai_family = AF_UNSPEC;
#endif

volatile sig_atomic_t status_snapshot = 0;
volatile sig_atomic_t finish_requested = 0;

#if defined(DEBUG) || defined(_DEBUG)
unsigned int debugging = 0;
#endif

unsigned int trials;
int64_t report_interval = 0;
int src_addr_set = 0;
struct in_addr src_addr;
#ifdef IPV6
int src_addr6_set = 0;
struct in6_addr src_addr6;
#endif

/* global stats */
int64_t max_reply = 0;
int64_t min_reply = 0;
int64_t total_replies = 0;
int64_t sum_replies = 0;
int max_hostname_len = 0;
int num_hosts = 0; /* total number of hosts */
int num_alive = 0, /* total number alive */
    num_unreachable = 0, /* total number unreachable */
    num_noaddress = 0; /* total number of addresses not found */
int num_timeout = 0, /* number of times select timed out */
    num_pingsent = 0, /* total pings sent */
    num_pingreceived = 0, /* total pings received */
    num_othericmprcvd = 0; /* total non-echo-reply ICMP received */

int64_t current_time_ns;
int64_t start_time;
int64_t end_time;
int64_t last_send_time; /* time last ping was sent */
int64_t next_report_time; /* time next -Q report is expected */

unsigned int fwmark = 0;

char *filename = NULL; /* file containing hosts to ping */

#if defined(SO_MARK) || defined(SO_BINDTODEVICE)
/************************************************************

  Function: p_setsockopt

*************************************************************

  Inputs:  p_uid: privileged uid. Others as per setsockopt(2)

  Description:

  Elevates privileges to p_uid when required, calls
  setsockopt, and drops privileges back.

************************************************************/

static int p_setsockopt(uid_t p_uid, int sockfd, int level, int optname,
    const void *optval, socklen_t optlen)
{
    const uid_t saved_uid = geteuid();
    int res;

    if (p_uid != saved_uid && seteuid(p_uid)) {
        perror("cannot elevate privileges for setsockopt"); /* LCOV_EXCL_LINE */
    }

    res = setsockopt(sockfd, level, optname, optval, optlen);

    if (p_uid != saved_uid && seteuid(saved_uid)) {
        /* LCOV_EXCL_START */
        perror("fatal error: could not drop privileges after setsockopt");
        /* continuing would be a security hole */
        exit(4);
        /* LCOV_EXCL_STOP */
    }

    return res;
}
#endif

/* Maximum option time value in seconds (-Q) so multiplying by 1e9 ns cannot overflow int64_t */
#define MAX_OPT_TIME_VAL ((double)(INT64_MAX / 2000000000ULL))
/* Maximum option time value in milliseconds so multiplying by 1e6 ns cannot overflow int64_t */
#define MAX_OPT_TIME_VAL_MS ((double)(INT64_MAX / 2000000ULL))

static unsigned long strtoul_strict(const char *arg, int base)
{
    char *endptr;
    unsigned long val;

    /* Skip leading whitespace before checking for '-' because strtoul() wraps negatives */
    while (isspace((unsigned char)*arg))
        arg++;

    if (arg[0] == '-')
        usage(1);

    errno = 0;
    val = strtoul(arg, &endptr, base);
    if (errno != 0 || arg == endptr || *endptr != '\0' || val > UINT_MAX)
        usage(1);

    return val;
}

static double strtod_strict(const char *arg, double max_val)
{
    char *endptr;
    double val;

    while (isspace((unsigned char)*arg))
        arg++;

    if (arg[0] == '-')
        usage(1);

    errno = 0;
    val = strtod(arg, &endptr);
    /* Negated comparison also rejects NaN; max_val prevents int64_t overflow */
    if (errno != 0 || arg == endptr || *endptr != '\0' || !(val >= 0.0 && val <= max_val))
        usage(1);

    return val;
}

int calc_loop_event_storage_count(int64_t timeout, int64_t perhost_interval, int64_t interval)
{
    int64_t min_interval = perhost_interval > interval ? perhost_interval : interval;
    if (timeout <= 0) {
        return 1;
    }
    if (min_interval <= 0) {
        return SEQMAP_MAXSEQ;
    }
    int64_t in_flight = timeout / min_interval;
    return (in_flight >= SEQMAP_MAXSEQ) ? SEQMAP_MAXSEQ : (int)(1 + in_flight);
}

static void check_oiface_family(int family)
{
#if !HAVE_OIFACE_IPV4
    if (family == AF_INET) {
        fprintf(stderr, "%s: --oiface is not supported for IPv4 on this platform (IP_PKTINFO unavailable)\n", prog);
        exit(1);
    }
#endif
/* Guard AF_INET6 with defined(IPV6) since !HAVE_OIFACE_IPV6 holds when !IPV6. */
#if defined(IPV6) && !HAVE_OIFACE_IPV6
    if (family == AF_INET6) {
        fprintf(stderr, "%s: --oiface is not supported for IPv6 on this platform (IPV6_PKTINFO unavailable)\n", prog);
        exit(1);
    }
#endif
    (void)family;
}

/* Socket-availability normalization in fping_main() pins hints_ai_family when
 * only one socket family is open; we keep AF_UNSPEC un-narrowed so add_addr()
 * fails closed with a clear error on unsupported or mixed/-m targets. */
static void configure_oiface(const char *iface)
{
#if !HAVE_OIFACE
    (void)iface;
    fprintf(stderr, "%s: --oiface is not supported on this platform\n", prog);
    exit(1);
#else
    check_oiface_family(hints_ai_family);

    unsigned int ifindex = if_nametoindex(iface);
    if (ifindex == 0) {
        fprintf(stderr, "%s: unknown interface '%s'\n", prog, iface);
        exit(1);
    }
    socket_set_outgoing_iface_ipv4(ifindex);
#ifdef IPV6
    socket_set_outgoing_iface_ipv6(ifindex);
#endif
#endif
}

/************************************************************

  Function: fping_main

*************************************************************

  Inputs:  int argc, char** argv

  Description:

  Main program entry point

************************************************************/

int fping_main(int argc, char **argv)
{
/* Debug: debug_options_init() and CPU Performance */
#if defined(DEBUG) || defined(_DEBUG)
    clock_t perf_cpu_start, perf_cpu_end;
    double perf_cpu_time_used;
    perf_cpu_start = clock();

    dbg_opt = debug_options_init();
#endif /* DEBUG || _DEBUG */

    int c;
    char *endptr;
    const uid_t suid = geteuid();
    int tos = 0;
    struct optparse optparse_state;
#ifdef USE_SIGACTION
    struct sigaction act;
#endif
    opt = options_init();

    /* pre-parse -h/--help, so that we also can output help information
     * without trying to open the socket, which might fail */
    prog = argv[0];
    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        usage(0);
    }

    socket4 = open_ping_socket_ipv4(&socktype4);
#ifdef __linux__
    /* On Linux, unprivileged SOCK_DGRAM ICMP sockets strip the IPv4 header
     * from received packets (whereas SOCK_RAW and macOS SOCK_DGRAM include it).
     */
    if (socktype4 == SOCK_DGRAM) {
        socket4_strips_ip_header = 1;
    }
#endif

#ifdef IPV6
    socket6 = open_ping_socket_ipv6(&socktype6);
    /* if called (sym-linked) via 'fping6', imply '-6'
     * for backward compatibility */
    if (strstr(prog, "fping6")) {
        hints_ai_family = AF_INET6;
    }
#endif

    memset(&src_addr, 0, sizeof(src_addr));
#ifdef IPV6
    memset(&src_addr6, 0, sizeof(src_addr6));
#endif

    if (suid == 0 && getuid() != 0) {
        /* *temporarily* drop privileges */
        if (seteuid(getuid()) == -1) {
            /* LCOV_EXCL_START */
            perror("cannot setuid");
            exit(4);
            /* LCOV_EXCL_STOP */
        }
    }

    optparse_init(&optparse_state, argv);
    ident4 = ident6 = htons(getpid() & 0xFFFF);

    /* get command line options */

    struct optparse_long longopts[] = {
        { "ipv4", '4', OPTPARSE_NONE },
        { "ipv6", '6', OPTPARSE_NONE },
        { "alive", 'a', OPTPARSE_NONE },
        { "addr", 'A', OPTPARSE_NONE },
        { "size", 'b', OPTPARSE_REQUIRED },
        { "backoff", 'B', OPTPARSE_REQUIRED },
        { "count", 'c', OPTPARSE_REQUIRED },
        { "vcount", 'C', OPTPARSE_REQUIRED },
        { "rdns", 'd', OPTPARSE_NONE },
        { "timestamp", 'D', OPTPARSE_NONE },
        { "timestamp-format", 0, OPTPARSE_REQUIRED },
        { "elapsed", 'e', OPTPARSE_NONE },
        { "file", 'f', OPTPARSE_REQUIRED },
        { "generate", 'g', OPTPARSE_NONE },
        { "help", 'h', OPTPARSE_NONE },
        { "ttl", 'H', OPTPARSE_REQUIRED },
        { "interval", 'i', OPTPARSE_REQUIRED },
        { "iface", 'I', OPTPARSE_REQUIRED },
        { "oiface", 0, OPTPARSE_REQUIRED },
        { "json", 'J', OPTPARSE_NONE },
        { "icmp-timestamp", 0, OPTPARSE_NONE },
#ifdef SO_MARK
        { "fwmark", 'k', OPTPARSE_REQUIRED },
#endif
        { "loop", 'l', OPTPARSE_NONE },
        { "all", 'm', OPTPARSE_NONE },
        { "dontfrag", 'M', OPTPARSE_NONE },
        { "frag", 0, OPTPARSE_NONE },
        { "name", 'n', OPTPARSE_NONE },
        { "netdata", 'N', OPTPARSE_NONE },
        { "outage", 'o', OPTPARSE_NONE },
        { "tos", 'O', OPTPARSE_REQUIRED },
        { "period", 'p', OPTPARSE_REQUIRED },
        { "quiet", 'q', OPTPARSE_NONE },
        { "squiet", 'Q', OPTPARSE_REQUIRED },
        { "retry", 'r', OPTPARSE_REQUIRED },
        { "random", 'R', OPTPARSE_NONE },
        { "stats", 's', OPTPARSE_NONE },
        { "src", 'S', OPTPARSE_REQUIRED },
        { "timeout", 't', OPTPARSE_REQUIRED },
        { NULL, 'T', OPTPARSE_REQUIRED },
        { "unreach", 'u', OPTPARSE_NONE },
        { "version", 'v', OPTPARSE_NONE },
        { "reachable", 'x', OPTPARSE_REQUIRED },
        { "fast-reachable", 'X', OPTPARSE_REQUIRED },
        { "check-source", 0, OPTPARSE_NONE },
        { "print-tos", 0, OPTPARSE_NONE },
        { "print-ttl", 0, OPTPARSE_NONE },
        { "print-reply-dst", 0, OPTPARSE_NONE },
        { "seqmap-timeout", 0, OPTPARSE_REQUIRED },
#if defined(DEBUG) || defined(_DEBUG)
        { NULL, 'z', OPTPARSE_REQUIRED },
#endif
        { 0, 0, 0 }
    };

    double opt_val_double;
    int longindex = -1;
    while ((c = optparse_long(&optparse_state, longopts, &longindex)) != EOF) {
        switch (c) {
        case 0:
            if (longindex >= 0 && strcmp(longopts[longindex].longname, "timestamp-format") == 0) {
                if(strcmp(optparse_state.optarg, "ctime") == 0) {
                    opt.timestamp_format = TIMESTAMP_FORMAT_CTIME;
                }else if(strcmp(optparse_state.optarg, "iso") == 0) {
                    opt.timestamp_format = TIMESTAMP_FORMAT_ISO;
                }else if(strcmp(optparse_state.optarg, "rfc3339") == 0) {
                    opt.timestamp_format = TIMESTAMP_FORMAT_RFC3339;
                }else{
                    usage(1);
                }
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "check-source") == 0) {
                opt.check_source_on = 1;
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "icmp-timestamp") == 0) {
#ifdef IPV6
                if (hints_ai_family != AF_UNSPEC && hints_ai_family != AF_INET) {
                    fprintf(stderr, "%s: ICMP Timestamp is IPv4 only\n", prog);
                    exit(1);
                }
                hints_ai_family = AF_INET;
#endif
                opt.icmp_request_typ = 13;
                opt.ping_data_size = ICMP_TIMESTAMP_DATA_SIZE;
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "print-tos") == 0) {
                opt.print_tos_on = 1;
#if defined(HAVE_IP_RECVTOS)
                if (socket4 >= 0 && socket4_strips_ip_header) {
                    if (setsockopt(socket4, IPPROTO_IP, IP_RECVTOS, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IP_RECVTOS"); /* LCOV_EXCL_LINE */
                    }
                }
#endif
#if defined(IPV6) && defined(IPV6_RECVTCLASS)
                if (socket6 >= 0) {
                    if (setsockopt(socket6, IPPROTO_IPV6, IPV6_RECVTCLASS, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IPV6_RECVTCLASS"); /* LCOV_EXCL_LINE */
                    }
                }
#endif
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "print-ttl") == 0) {
                opt.print_ttl_on = 1;
#ifdef IP_RECVTTL
                if (socket4 >= 0 && socket4_strips_ip_header) {
                    if (setsockopt(socket4, IPPROTO_IP, IP_RECVTTL, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IP_RECVTTL"); /* LCOV_EXCL_LINE */
                    }
                }
#endif
#if defined(IPV6) && defined(IPV6_RECVHOPLIMIT)
                if (socket6 >= 0) {
                    if (setsockopt(socket6, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IPV6_RECVHOPLIMIT"); /* LCOV_EXCL_LINE */
                    }
                }
#endif
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "print-reply-dst") == 0) {
                opt.print_reply_dst_on = 1;
#if defined(IPV6) && defined(IPV6_PKTINFO)
                /* RFC 3542 uses IPV6_RECVPKTINFO for setsockopt(); RFC 2292 reused IPV6_PKTINFO. */
                if (socket6 >= 0) {
#if defined(IPV6_RECVPKTINFO)
                    if (setsockopt(socket6, IPPROTO_IPV6, IPV6_RECVPKTINFO, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IPV6_RECVPKTINFO"); /* LCOV_EXCL_LINE */
                    }
#else
                    if (setsockopt(socket6, IPPROTO_IPV6, IPV6_PKTINFO, &sock_opt_on, sizeof(sock_opt_on))) {
                        perror("setsockopt IPV6_PKTINFO"); /* LCOV_EXCL_LINE */
                    }
#endif
                }
#endif
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "seqmap-timeout") == 0) {
                opt.seqmap_timeout = strtod_strict(optparse_state.optarg, MAX_OPT_TIME_VAL_MS) * 1000000;
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "oiface") == 0) {
                opt.oiface = optparse_state.optarg;
            } else if (longindex >= 0 && strcmp(longopts[longindex].longname, "frag") == 0) {
#if defined(IP_MTU_DISCOVER) || defined(IP_DONTFRAG)
                opt.frag_on = 1;
#else
                fprintf(stderr, "%s: --frag option not supported on this platform\n", prog);
                exit(1);
#endif

            } else {
                usage(1); /* LCOV_EXCL_LINE */
            }
            break;
        case '4':
#ifdef IPV6
            if (hints_ai_family != AF_UNSPEC && hints_ai_family != AF_INET) {
                fprintf(stderr, "%s: can't specify both -4 and -6\n", prog);
                exit(1);
            }
            hints_ai_family = AF_INET;
#endif
            break;
        case '6':
#ifdef IPV6
            if (hints_ai_family != AF_UNSPEC && hints_ai_family != AF_INET6) {
                fprintf(stderr, "%s: can't specify both -4 and -6\n", prog);
                exit(1);
            }
            hints_ai_family = AF_INET6;
#else
            fprintf(stderr, "%s: IPv6 not supported by this binary\n", prog);
            exit(1);
#endif
            break;
        case 'M':
#if defined(IP_MTU_DISCOVER) || defined(IP_DONTFRAG)
            opt.dontfrag_on = 1;
#else
            fprintf(stderr, "%s, -M option not supported on this platform\n", prog);
            exit(1);
#endif
            break;

        case 't':
            opt.timeout = strtod_strict(optparse_state.optarg, MAX_OPT_TIME_VAL_MS) * 1000000;
            opt.timeout_on = 1;
            break;

        case 'r':
            opt.retry = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            /* Reject >= INT_MAX so opt.retry + 1 and signed int comparisons do not overflow */
            if (opt.retry >= (unsigned int)INT_MAX)
                usage(1);
            break;

        case 'i':
            opt.interval = strtod_strict(optparse_state.optarg, MAX_OPT_TIME_VAL_MS) * 1000000;
            break;

        case 'p':
            opt.perhost_interval = strtod_strict(optparse_state.optarg, MAX_OPT_TIME_VAL_MS) * 1000000;
            break;

        case 'c':
            opt.count = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!opt.count || opt.count > (unsigned int)INT_MAX)
                usage(1);

            opt.count_on = 1;
            break;

        case 'C':
            opt.count = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!opt.count || opt.count > (unsigned int)INT_MAX)
                usage(1);

            opt.count_on = 1;
            opt.report_all_rtts_on = 1;
            break;

        case 'b':
            opt.ping_data_size = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            opt.size_on = 1;
            break;

        case 'h':
            usage(0);

        case 'q':
            opt.verbose_on = 0;
            opt.quiet_on = 1;
            break;

        case 'Q':
            opt.verbose_on = 0;
            opt.quiet_on = 1;
            errno = 0;
            opt_val_double = strtod(optparse_state.optarg, &endptr);
            if (errno != 0 || optparse_state.optarg == endptr || (*endptr != '\0' && *endptr != ','))
                usage(1);
            if (!(opt_val_double > 0.0 && opt_val_double <= MAX_OPT_TIME_VAL) || (report_interval = opt_val_double * 1e9) <= 0) {
                usage(1);
            }

            /* recognize keyword(s) after number, ignore everything else */
            {
                char *comma = strchr(optparse_state.optarg, ',');
                if ((comma != NULL) && (strcmp(++comma, "cumulative") == 0)) {
                    opt.cumulative_stats_on = 1;
                }
            }

            break;

        case 'e':
            opt.elapsed_on = 1;
            break;

        case 'm':
            opt.multif_on = 1;
            break;

        case 'N':
            opt.print_netdata_on = 1;
            break;

        case 'n':
            opt.name_on = 1;
            if (opt.rdns_on) {
                fprintf(stderr, "%s: use either one of -d or -n\n", prog);
                exit(1);
            }
            break;

        case 'd':
            opt.rdns_on = 1;
            if (opt.name_on) {
                fprintf(stderr, "%s: use either one of -d or -n\n", prog);
                exit(1);
            }
            break;

        case 'A':
            opt.addr_on = 1;
            break;

        case 'B':
            opt.backoff = (float)strtod_strict(optparse_state.optarg, FLT_MAX);
            break;

        case 's':
            opt.stats_on = 1;
            break;

        case 'D':
            opt.timestamp_on = 1;
            break;

        case 'R':
            opt.random_data_on = 1;
            break;

        case 'l':
            opt.loop_on = 1;
            opt.backoff_on = 0;
            break;

        case 'u':
            opt.unreachable_on = 1;
            break;

        case 'a':
            opt.alive_on = 1;
            break;

        case 'H':
            opt.ttl = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!opt.ttl)
                usage(1);
            break;

#if defined(DEBUG) || defined(_DEBUG)
        case 'z':
            debugging = (unsigned int)strtoul_strict(optparse_state.optarg, 0);
            break;
#endif /* DEBUG || _DEBUG */

        case 'v':
            printf("%s: Version %s\n", prog, VERSION);
            exit(0);

        case 'x':
            opt.min_reachable = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!opt.min_reachable)
                usage(1);
            break;

        case 'X':
            opt.min_reachable = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!opt.min_reachable)
                usage(1);
            opt.fast_reachable_on = 1;
            break;

        case 'f':
            filename = optparse_state.optarg;
            break;
#ifdef SO_MARK
        case 'k':
            fwmark = (unsigned int)strtoul_strict(optparse_state.optarg, 10);
            if (!fwmark)
                usage(1);

            if (socket4 >= 0)
                if(-1 == p_setsockopt(suid, socket4, SOL_SOCKET, SO_MARK, &fwmark, sizeof fwmark))
                    perror("fwmark ipv4");

#ifdef IPV6
            if (socket6 >= 0)
                if(-1 == p_setsockopt(suid, socket6, SOL_SOCKET, SO_MARK, &fwmark, sizeof fwmark))
                    perror("fwmark ipv6");
#endif

            break;
#endif

        case 'g':
            /* use IP list generation */
            /* mutually exclusive with using file input or command line targets */
            opt.generate_on = 1;
            break;

        case 'S':
            if (inet_pton(AF_INET, optparse_state.optarg, &src_addr)) {
                src_addr_set = 1;
                break;
            }
#ifdef IPV6
            if (inet_pton(AF_INET6, optparse_state.optarg, &src_addr6)) {
                src_addr6_set = 1;
                break;
            }
#endif
            fprintf(stderr, "%s: can't parse source address: %s\n", prog, optparse_state.optarg);
            exit(1);

        case 'I':
            opt.bindiface_on = 1;
#ifdef SO_BINDTODEVICE
            if (socket4 >= 0) {
                if (p_setsockopt(suid, socket4, SOL_SOCKET, SO_BINDTODEVICE, optparse_state.optarg, strlen(optparse_state.optarg))) {
                    perror("binding to specific interface (SO_BINDTODEVICE)");
                    exit(1);
                }
            }
#ifdef IPV6
            if (socket6 >= 0) {
                if (p_setsockopt(suid, socket6, SOL_SOCKET, SO_BINDTODEVICE, optparse_state.optarg, strlen(optparse_state.optarg))) {
                    perror("binding to specific interface (SO_BINDTODEVICE), IPV6");
                    exit(1);
                }
            }
#endif
#else
            fprintf(stderr, "%s: cant bind to a particular net interface since SO_BINDTODEVICE is not supported on your os.\n", prog);
            exit(3);
#endif
            break;

        case 'J':
            opt.print_json_on = 1;
            break;

        case 'T':
            /* This option is ignored for compatibility reasons ("select timeout" is not meaningful anymore) */
            break;

        case 'O':
            {
                unsigned long val = strtoul_strict(optparse_state.optarg, 0);
                if (val > 255)
                    usage(1);
                tos = (int)val;
            }
            if (socket4 >= 0) {
                if (setsockopt(socket4, IPPROTO_IP, IP_TOS, &tos, sizeof(tos))) {
                    perror("setting type of service octet IP_TOS"); /* LCOV_EXCL_LINE */
                }
            }
#if defined(IPV6) && defined(IPV6_TCLASS)
            if (socket6 >= 0) {
                if (setsockopt(socket6, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof(tos))) {
                    perror("setting type of service octet IPV6_TCLASS"); /* LCOV_EXCL_LINE */
                }
            }
#endif
            break;

        case 'o':
            opt.outage_on = 1;
            break;

        case '?':
            fprintf(stderr, "%s: %s\n", argv[0], optparse_state.errmsg);
            fprintf(stderr, "see 'fping -h' for usage information\n");
            exit(1);
        }
    }

    /* permanently drop privileges */
    if (suid == 0 && getuid() != 0) {
        /* Restore root euid first so setuid() also clears the saved set-user-ID */
        if (seteuid(suid) == -1 || setuid(getuid()) == -1) {
            /* LCOV_EXCL_START */
            perror("fatal: failed to permanently drop privileges");
            /* continuing would be a security hole */
            exit(4);
            /* LCOV_EXCL_STOP */
        }
    }

    /* validate various option settings */

#ifndef IPV6
    if (socket4 < 0) {
        crash_and_burn("can't create socket (must run as root?)");
    }
#else
    if ((socket4 < 0 && socket6 < 0) ||
        (hints_ai_family == AF_INET6 && socket6 < 0) ||
        (hints_ai_family == AF_INET && socket4 < 0)) {
        crash_and_burn("can't create socket (must run as root?)");
    }
    if (hints_ai_family == AF_UNSPEC) {
        if (socket4 < 0) {
            hints_ai_family = AF_INET6;
        } else if (socket6 < 0) {
            hints_ai_family = AF_INET;
        }
    }
#endif

    if ((socket4 >= 0 && socket4 >= (int)FD_SETSIZE)
#ifdef IPV6
        || (socket6 >= 0 && socket6 >= (int)FD_SETSIZE)
#endif
    ) {
        crash_and_burn("socket descriptor exceeds FD_SETSIZE");
    }

    if (opt.ttl > 255) {
        fprintf(stderr, "%s: ttl %u out of range\n", prog, opt.ttl);
        exit(1);
    }

    if (opt.unreachable_on && opt.alive_on) {
        fprintf(stderr, "%s: specify only one of a, u\n", prog);
        exit(1);
    }

    if (opt.oiface && opt.bindiface_on) {
        fprintf(stderr, "%s: specify only --oiface or -I, --iface\n", prog);
        exit(1);
    }

    if (opt.oiface) {
        configure_oiface(opt.oiface);
    }

    if (opt.count_on && opt.loop_on) {
        fprintf(stderr, "%s: specify only one of c, l\n", prog);
        exit(1);
    }

    if (opt.print_json_on && opt.print_netdata_on) {
        fprintf(stderr, "%s: specify only one of -J, -N\n", prog);
        exit(1);
    }

    if (opt.print_json_on && opt.min_reachable) {
        fprintf(stderr, "%s: option -J, --json cannot be used with -x or -X\n", prog);
        exit(1);
    }

    if (opt.print_json_on && !opt.count_on && !opt.loop_on) {
        fprintf(stderr, "%s: option -J, --json requires -c, -C, or -l\n", prog);
        exit(1);
    }

    if (opt.interval < (float)MIN_INTERVAL_MS * 1000000 && getuid()) {
        fprintf(stderr, "%s: -i must be >= %g\n", prog, (float)MIN_INTERVAL_MS);
        exit(1);
    }

    if (opt.perhost_interval < (float)MIN_PERHOST_INTERVAL_MS * 1000000 && getuid()) {
        fprintf(stderr, "%s: -p must be >= %g\n", prog, (float)MIN_PERHOST_INTERVAL_MS);
        exit(1);
    }

    if (opt.perhost_interval < 1000) {
        fprintf(stderr, "%s: -p must be >= 0.001\n", prog);
        exit(1);
    }

    if (opt.ping_data_size > MAX_PING_DATA) {
        fprintf(stderr, "%s: data size %u not valid, must not be larger than %u\n",
            prog, opt.ping_data_size, (unsigned int)MAX_PING_DATA);
        exit(1);
    }

    if ((opt.backoff > MAX_BACKOFF_FACTOR) || (opt.backoff < MIN_BACKOFF_FACTOR)) {
        fprintf(stderr, "%s: backoff factor %.1f not valid, must be between %.1f and %.1f\n",
            prog, opt.backoff, MIN_BACKOFF_FACTOR, MAX_BACKOFF_FACTOR);
        exit(1);
    }

    if (opt.icmp_request_typ == 13 && opt.size_on != 0) {
        fprintf(stderr, "%s: cannot change ICMP Timestamp size\n", prog);
        exit(1);
    }

    if (opt.dontfrag_on && opt.frag_on) {
        fprintf(stderr, "%s: --dontfrag (-M) and --frag cannot be used together\n", prog);
        exit(1);
    }

    if (opt.count_on) {
        if (opt.verbose_on)
            opt.per_recv_on = 1;

        opt.alive_on = opt.unreachable_on = opt.verbose_on = 0;
    }

    if (opt.loop_on) {
        if (!report_interval)
            opt.per_recv_on = 1;

        opt.alive_on = opt.unreachable_on = opt.verbose_on = 0;
    }

    if (opt.alive_on || opt.unreachable_on || opt.min_reachable)
        opt.verbose_on = 0;

    trials = (opt.count > opt.retry + 1) ? opt.count : opt.retry + 1;

    /* auto-tune default timeout for count/loop modes
     * see also github #32 */
    if (opt.loop_on || opt.count_on) {
        if (!opt.timeout_on) {
            opt.timeout = opt.perhost_interval;
            if (opt.timeout > (int64_t)AUTOTUNE_TIMEOUT_MAX * 1000000) {
                opt.timeout = (int64_t)AUTOTUNE_TIMEOUT_MAX * 1000000;
            }
        }
    }

#if defined(DEBUG) || defined(_DEBUG)
    if (debugging & DBG_TRACE)
        dbg_opt.trace_on = 1;

    if (debugging & DBG_RANDOM_LOSE_FEW) {
        dbg_opt.randomly_lose_on = 1;
        dbg_opt.lose_factor = 1; /* ie, 1/4 */
    }

    if (debugging & DBG_RANDOM_LOSE_MANY) {
        dbg_opt.randomly_lose_on = 1;
        dbg_opt.lose_factor = 5; /* ie, 3/4 */
    }

    if (debugging & DBG_PRINT_PER_SYSTEM)
        dbg_opt.print_per_system_on = 1;

    if ((debugging & DBG_REPORT_ALL_RTTS) && !opt.loop_on)
        opt.report_all_rtts_on = 1;

    if (dbg_opt.trace_on) {
        fprintf(stderr, "%s:\n  opt.count: %u, opt.retry: %u, opt.interval: %.0f ms\n",
            prog, opt.count, opt.retry, opt.interval / 1e6);
        fprintf(stderr, "  opt.perhost_interval: %.0f ms, opt.timeout: %.0f\n",
            opt.perhost_interval / 1e6, opt.timeout / 1e6);
        fprintf(stderr, "  opt.seqmap_timeout: %.0f\n", opt.seqmap_timeout / 1e6);
        fprintf(stderr, "  opt.ping_data_size = %u, trials = %u\n",
            opt.ping_data_size, trials);

        if (opt.verbose_on)
            fprintf(stderr, "  opt.verbose_on set\n");
        if (opt.multif_on)
            fprintf(stderr, "  opt.multif_on set\n");
        if (opt.name_on)
            fprintf(stderr, "  opt.name_on set\n");
        if (opt.addr_on)
            fprintf(stderr, "  opt.addr_on set\n");
        if (opt.stats_on)
            fprintf(stderr, "  opt.stats_on set\n");
        if (opt.unreachable_on)
            fprintf(stderr, "  opt.unreachable_on set\n");
        if (opt.alive_on)
            fprintf(stderr, "  opt.alive_on set\n");
        if (opt.elapsed_on)
            fprintf(stderr, "  opt.elapsed_on set\n");
        if (opt.version_on)
            fprintf(stderr, "  opt.version_on set\n");
        if (opt.count_on)
            fprintf(stderr, "  opt.count_on set\n");
        if (opt.loop_on)
            fprintf(stderr, "  opt.loop_on set\n");
        if (opt.backoff_on)
            fprintf(stderr, "  opt.backoff_on set\n");
        if (opt.per_recv_on)
            fprintf(stderr, "  opt.per_recv_on set\n");
        if (opt.report_all_rtts_on)
            fprintf(stderr, "  opt.report_all_rtts_on set\n");
        if (dbg_opt.randomly_lose_on)
            fprintf(stderr, "  dbg_opt.randomly_lose_on set\n");
        if (dbg_opt.print_per_system_on)
            fprintf(stderr, "  dbg_opt.print_per_system_on set\n");
        if (opt.outage_on)
            fprintf(stderr, "  opt.outage_on set\n");
        if (opt.print_netdata_on)
            fprintf(stderr, "  opt.print_netdata_on set\n");
        if (opt.print_json_on)
            fprintf(stderr, "  opt.print_json_on set\n");
    }
#endif /* DEBUG || _DEBUG */

    /* set the TTL, if the -H option was set (otherwise ttl will be = 0) */
    if (opt.ttl > 0) {
        if (socket4 >= 0) {
            if (setsockopt(socket4, IPPROTO_IP, IP_TTL, &opt.ttl, sizeof(opt.ttl))) {
                perror("setting time to live"); /* LCOV_EXCL_LINE */
            }
        }
#ifdef IPV6
        if (socket6 >= 0) {
            if (setsockopt(socket6, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &opt.ttl, sizeof(opt.ttl))) {
                perror("setting time to live"); /* LCOV_EXCL_LINE */
            }
        }
#endif
    }

    if (opt.dontfrag_on || opt.frag_on) {
        if (socket4 >= 0) {
#if defined(IP_MTU_DISCOVER)
            int pmtu = opt.dontfrag_on ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
            if (setsockopt(socket4, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof(pmtu))) {
                perror("setsockopt IP_MTU_DISCOVER (pmtu)"); /* LCOV_EXCL_LINE */
            }
#elif defined(IP_DONTFRAG)
            int pmtu = opt.dontfrag_on ? 1 : 0;
            if (setsockopt(socket4, IPPROTO_IP, IP_DONTFRAG, &pmtu, sizeof(pmtu))) {
                perror("setsockopt IP_DONTFRAG"); /* LCOV_EXCL_LINE */
            }
#else
            fprintf(stderr, "%s: -M/--frag option not supported on this platform\n", prog);
            exit(1);
#endif
        }
#ifdef IPV6
        if (socket6 >= 0) {
#if defined(IPV6_MTU_DISCOVER)
            int pmtu6 = opt.dontfrag_on ? IPV6_PMTUDISC_DO : IPV6_PMTUDISC_DONT;
            if (setsockopt(socket6, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &pmtu6, sizeof(pmtu6))) {
                perror("setsockopt IPV6_MTU_DISCOVER (pmtu)"); /* LCOV_EXCL_LINE */
            }
#elif defined(IPV6_DONTFRAG)
            int pmtu6 = opt.dontfrag_on ? 1 : 0;
            if (setsockopt(socket6, IPPROTO_IPV6, IPV6_DONTFRAG, &pmtu6, sizeof(pmtu6))) {
                perror("setsockopt IPV6_DONTFRAG"); /* LCOV_EXCL_LINE */
            }
#else
            fprintf(stderr, "%s: -M/--frag option not supported on this platform\n", prog);
            exit(1);
#endif
        }
#endif
    }

#ifdef HAVE_SO_TIMESTAMPNS
    {
        int sock_opt = 1;
        if (socket4 >= 0) {
            if (setsockopt(socket4, SOL_SOCKET, SO_TIMESTAMPNS, &sock_opt, sizeof(sock_opt))) {
                if (setsockopt(socket4, SOL_SOCKET, SO_TIMESTAMP, &sock_opt, sizeof(sock_opt))) {
                    perror("setting SO_TIMESTAMPNS and SO_TIMESTAMP option");
                }
            }
        }
#ifdef IPV6
        if (socket6 >= 0) {
            if (setsockopt(socket6, SOL_SOCKET, SO_TIMESTAMPNS, &sock_opt, sizeof(sock_opt))) {
                if (setsockopt(socket6, SOL_SOCKET, SO_TIMESTAMP, &sock_opt, sizeof(sock_opt))) {
                    perror("setting SO_TIMESTAMPNS and SO_TIMESTAMP option (IPv6)");
                }
            }
        }
#endif
    }
#endif

    update_current_time();
    start_time = current_time_ns;

    /* handle host names supplied on command line or in a file */
    /* if the opt.generate_on is on, then generate the IP list */

    argv = &argv[optparse_state.optind];
    argc -= optparse_state.optind;

    /* calculate how many ping can be in-flight per host */
    if (opt.count_on) {
        event_storage_count = opt.count;
    }
    else if (opt.loop_on) {
        event_storage_count = calc_loop_event_storage_count(opt.timeout, opt.perhost_interval, opt.interval);
    }
    else {
        event_storage_count = 1;
    }

    /* file and generate are mutually exclusive */
    /* file and command line are mutually exclusive */
    /* generate requires command line parameters beyond the switches */
    if ((*argv && filename) || (filename && opt.generate_on) || (opt.generate_on && !*argv))
        usage(1);

    /* if no conditions are specified, then assume input from stdin */
    if (!*argv && !filename && !opt.generate_on)
        filename = "-";

    if (*argv && !opt.generate_on) {
        while (*argv) {
            add_name(*argv);
            ++argv;
        }
    }
    else if (filename) {
        FILE *ping_file;
        char line[MAX_TARGET_NAME_LEN + 1];
        char host[MAX_TARGET_NAME_LEN + 1];
        char scratch[MAX_TARGET_NAME_LEN + 1];
        int skip, non_empty;

        if (strcmp(filename, "-") == 0)
            ping_file = fdopen(0, "r");
        else
            ping_file = fopen(filename, "r");

        if (!ping_file)
            errno_crash_and_burn("fopen");

        /*
         * Read the first word of every non-comment line, skip everything else.
         * (Empty and blank lines are ignored.  Lines where the first non-blank
         * character is a '#' are interpreted as comments and ignored.)
        */
        while (fgets(line, sizeof(line), ping_file)) {
            skip = non_empty = 0;

            /* skip over a prefix of the line where sscanf finds nothing */
            if ((sscanf(line, "%s", host) != 1) || (!*host)) {
                continue;
            }

            /* the first word of the line can indicate a comment line */
            if (host[0] == '#') {
                skip = 1; /* skip remainder of line */
            } else {
                non_empty = 1; /* we have something to add as a target name */
                /*
                 * We have found the start of a word.
                 * This part of the line may contain all of the first word.
                 */
                if (!strchr(line, '\n') && (strlen(line) == sizeof(line) - 1)) {
                    char discard1[MAX_TARGET_NAME_LEN + 1];
                    char discard2[MAX_TARGET_NAME_LEN + 1];
                    if (sscanf(line, "%s%s", discard1, discard2) == 2) {
                        skip = 1; /* a second word starts in this part */
                    }
                    if (isspace((unsigned char)line[sizeof(line) - 2])) {
                        skip = 1; /* the first word ends in this part */
                    }
                }
            }
            /* read remainder of this input line */
            while (!strchr(line, '\n') && fgets(line, sizeof(line), ping_file)) {
                if (skip) {
                    continue; /* skip rest of data in this input line */
                }
                if (isspace((unsigned char)line[0])) {
                    skip = 1; /* first word ended in previous part */
                    continue;
                }
                if ((sscanf(line, "%s", scratch) != 1) || (!*scratch)) {
                    skip = 1; /* empty or blank part of line, skip the rest */
                    continue;
                }
                if (sizeof(host) - strlen(host) < strlen(scratch) + 1) {
                    fprintf(stderr, "%s: target name too long\n", prog);
                    exit(1);
                }
                /* append remainder of word started in previous line part */
                strncat(host, scratch, sizeof(host) - strlen(host) - 1);
                /*
                 * Since the "host" buffer is the same size as the "line"
                 * buffer, a target name that fits into the "host" buffer
                 * cannot use more than two consecutive line parts.
                 * A target name that uses two consecutive line parts
                 * and fits into the "host" buffer must end before the
                 * end of the second "line" buffer.  Thus the rest of
                 * the line can be skipped.
                 */
                skip = 1;
            }

            if (non_empty)
                add_name(host);
        }

        fclose(ping_file);
    }
    else if (*argv && opt.generate_on) {
        if (argc == 1) {
            /* one target: we expect a cidr range (n.n.n.n/m) */
            add_cidr(argv[0]);
        }
        else if (argc == 2) {
            add_range(argv[0], argv[1]);
        }
        else {
            usage(1);
        }
    }
    else {
        usage(1); /* LCOV_EXCL_LINE */
    }

    if (!num_hosts) {
        exit(num_noaddress ? 2 : 1);
    }

    if (socket4 >= 0 && (src_addr_set || socktype4 == SOCK_DGRAM)) {
        socket_set_src_addr_ipv4(socket4, &src_addr, (socktype4 == SOCK_DGRAM) ? &ident4 : NULL);
    }
#ifdef IPV6
    if (socket6 >= 0 && (src_addr6_set || socktype6 == SOCK_DGRAM)) {
        socket_set_src_addr_ipv6(socket6, &src_addr6, (socktype6 == SOCK_DGRAM) ? &ident6 : NULL);
    }
#endif

    /* allocate and initialize array to map host nr to host_entry */
    {
        struct event *cursor = event_queue_ping.first;
        int i = 0;
        table = (HOST_ENTRY **)calloc(num_hosts, sizeof(HOST_ENTRY *));
        if (!table)
            crash_and_burn("Can't malloc array of hosts"); /* LCOV_EXCL_LINE */
        /* initialize table of hosts. we know that we have ping events scheduled
         * for each of them */
        for (cursor = event_queue_ping.first; cursor; cursor = cursor->ev_next) {
            table[i] = cursor->host;
            cursor->host->i = i;
            i++;
        }
    }

#ifdef IPV6
    /* Close any address-family socket that has no targets so main_loop() does
     * not poll or probe an unused socket on every receive drain. */
    close_unused_sockets(table, num_hosts, &socket4, &socket6);

    if (socket4 >= 0) {
        init_ping_buffer_ipv4(opt.ping_data_size);
    }
    if (socket6 >= 0) {
        init_ping_buffer_ipv6(opt.ping_data_size);
    }
#else
    init_ping_buffer_ipv4(opt.ping_data_size);
#endif

#ifdef USE_SIGACTION
    memset(&act, 0, sizeof(act));
    act.sa_handler = signal_handler;
    sigemptyset(&act.sa_mask);
    sigaddset(&act.sa_mask, SIGINT);
    sigaddset(&act.sa_mask, SIGQUIT);
    act.sa_flags = SA_RESTART;
    if (sigaction(SIGQUIT, &act, NULL) || sigaction(SIGINT, &act, NULL)) {
        crash_and_burn("failure to set signal handler"); /* LCOV_EXCL_LINE */
    }
#else
    signal(SIGINT, signal_handler);
    signal(SIGQUIT, signal_handler);
#endif
    setlinebuf(stdout);

    // Last time we updated current_time_ns was before adding the hosts and
    // possibly doing DNS resolution, which means that it isn't accurate
    // anymore.
    update_current_time();
    if (report_interval) {
        next_report_time = current_time_ns + report_interval;
    }

    last_send_time = 0;

    seqmap_init(opt.seqmap_timeout);

    /* main loop */
    main_loop();

/* Debug: CPU Performance */
#if defined(DEBUG) || defined(_DEBUG)
    perf_cpu_end = clock();
    perf_cpu_time_used = ((double) (perf_cpu_end - perf_cpu_start)) / CLOCKS_PER_SEC;
    fprintf(stderr, "[DEBUG] CPU time used: %f sec\n", perf_cpu_time_used);
#endif /* DEBUG || _DEBUG */

    finish();
    return 0;
}

static inline int64_t timespec_ns(struct timespec *a)
{
    return ((int64_t)a->tv_sec * 1000000000) + a->tv_nsec;
}

/* Convert a CLOCKID timestamp (ns) to CLOCK_REALTIME wall-clock time (ns). */
int64_t get_wallclock_ns(int64_t timestamp_ns)
{
#if CLOCKID_IS_REALTIME
    return timestamp_ns;
#else
    struct timespec ts_real = { 0 }, ts_mono = { 0 };
    clock_gettime(CLOCK_REALTIME, &ts_real);
    clock_gettime(CLOCKID, &ts_mono);
    return timespec_ns(&ts_real) + (timestamp_ns - timespec_ns(&ts_mono));
#endif
}

#ifdef HAVE_SO_TIMESTAMPNS
/* convert a struct timeval to nanoseconds */
static inline int64_t timeval_ns(struct timeval *a)
{
    return ((int64_t)a->tv_sec * 1000000000) + ((int64_t)a->tv_usec * 1000);
}
#endif /* HAVE_SO_TIMESTAMPNS */

void add_cidr(char *addr)
{
    char *addr_end;
    char *mask_str;
    unsigned long mask;
    int ret;
    struct addrinfo addr_hints;
    struct addrinfo *addr_res;
    unsigned long net_addr;
#ifdef IPV6
    uint64_t net_upper, net_lower;
    char *scope_str;
#endif /* IPV6 */

    /* Split address from mask */
    addr_end = strrchr(addr, '/');
    if (addr_end == NULL) {
        usage(1);
    }
    mask_str = addr_end + 1;

#ifdef IPV6
    /* IPv6 addresses can have a scope */
    scope_str = strchr(addr, '%');
    if (scope_str && mask_str < scope_str) {
        fprintf(stderr, "%s: address scope must precede prefix length\n", prog);
        exit(1);
    }
#endif /*IPV6 */

    *addr_end = '\0';
    mask = strtoul_strict(mask_str, 10);

    /* parse address */
    memset(&addr_hints, 0, sizeof(struct addrinfo));
    addr_hints.ai_family = hints_ai_family;
    addr_hints.ai_flags = AI_NUMERICHOST;
    ret = getaddrinfo(addr, NULL, &addr_hints, &addr_res);
    if (ret) {
        fprintf(stderr, "%s, can't parse address %s: %s\n", prog, addr, gai_strerror(ret));
        exit(1);
    }
    if (opt.oiface) {
        check_oiface_family(addr_res->ai_family);
    }
    if (addr_res->ai_family == AF_INET) {
        net_addr = ntohl(((struct sockaddr_in*)addr_res->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(addr_res);
        add_cidr_ipv4(net_addr, mask);
#ifdef IPV6
    } else if (addr_res->ai_family == AF_INET6) {
        uint8_t *ipv6_addr = ((struct sockaddr_in6*)addr_res->ai_addr)->sin6_addr.s6_addr;
        net_upper = be_octets_to_uint64(ipv6_addr);
        net_lower = be_octets_to_uint64(ipv6_addr + 8);
        freeaddrinfo(addr_res);
        add_cidr_ipv6(net_upper, net_lower, mask, scope_str);
#endif /* IPV6 */
    } else {
        /* LCOV_EXCL_START */
        freeaddrinfo(addr_res);
        fprintf(stderr, "%s: -g does not support this address family\n", prog);
        exit(1);
        /* LCOV_EXCL_STOP */
    }
}

void add_cidr_ipv4(unsigned long net_addr, unsigned long mask)
{
    unsigned long bitmask;
    unsigned long net_last;

    /* check mask */
    if (mask < 1 || mask > 32) {
        fprintf(stderr, "%s: netmask must be between 1 and 32 (is: %lu)\n", prog, mask);
        exit(1);
    }

    /* convert mask integer from 1 to 32 to a bitmask */
    bitmask = ((unsigned long)0xFFFFFFFF) << (32 - mask);

    /* calculate network range */
    net_addr &= bitmask;
    net_last = net_addr + ((unsigned long)0x1 << (32 - mask)) - 1;

    /* exclude network and broadcast address for regular prefixes */
    if (mask < 31) {
        net_last--;
        net_addr++;
    }

    /* add all hosts in that network (net_addr and net_last inclusive) */
    add_addr_range_ipv4(net_addr, net_last);
}

#ifdef IPV6
void add_cidr_ipv6(uint64_t net_upper, uint64_t net_lower, unsigned long mask, const char *scope_str)
{
    uint64_t bitmask_lower;
    uint64_t last_lower;

    /* check mask -- 2^63 addresses should suffice for now */
    if (mask < 65 || mask > 128) {
        fprintf(stderr, "%s: netmask must be between 65 and 128 (is: %lu)\n", prog, mask);
        exit(1);
    }

    /* convert mask integer from 65 to 128 to the lower part of a bitmask */
    bitmask_lower = ((uint64_t)-1) << (128 - mask);

    /* calculate network range */
    net_lower &= bitmask_lower;
    last_lower = net_lower + ((uint64_t)1 << (128 - mask)) - 1;

    add_addr_range_ipv6(net_upper, net_lower, net_upper, last_lower, scope_str);
}
#endif /* IPV6 */

void add_range(char *start, char *end)
{
    struct addrinfo addr_hints;
    struct addrinfo *addr_res;
    unsigned long start_long;
    unsigned long end_long;
    int ret;
#ifdef IPV6
    uint64_t start_upper, start_lower;
    uint64_t end_upper, end_lower;
    char *start_scope_str, *end_scope_str;

    /*
     * The compiler does not know that setting the address family hint to
     * ensure that start and end are from the same address family also
     * ensures that either start_long and end_long are initialized and used,
     * or start_upper, start_lower, end_upper, and end_lower are initialized
     * and used.  Thus initialize all variables when both IPv4 and IPv6 are
     * supported to suppress compiler warnings.
     */
    start_long = -1;
    end_long = 0;
    start_upper = start_lower = -1;
    end_upper = end_lower = 0;
    start_scope_str = end_scope_str = NULL;
#endif /* IPV6 */

    /* parse start address */
    memset(&addr_hints, 0, sizeof(struct addrinfo));
    addr_hints.ai_family = hints_ai_family;
    addr_hints.ai_flags = AI_NUMERICHOST;
    ret = getaddrinfo(start, NULL, &addr_hints, &addr_res);
    if (ret) {
        fprintf(stderr, "%s: can't parse address %s: %s\n", prog, start, gai_strerror(ret));
        exit(1);
    }
    /* start and end must be from the same address family */
    hints_ai_family = addr_res->ai_family;
    if (opt.oiface) {
        check_oiface_family(addr_res->ai_family);
    }
    if (addr_res->ai_family == AF_INET) {
        start_long = ntohl(((struct sockaddr_in*)addr_res->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(addr_res);
#ifdef IPV6
    } else if (addr_res->ai_family == AF_INET6) {
        uint8_t *ipv6_addr = ((struct sockaddr_in6*)addr_res->ai_addr)->sin6_addr.s6_addr;
        start_upper = be_octets_to_uint64(ipv6_addr);
        start_lower = be_octets_to_uint64(ipv6_addr + 8);
        freeaddrinfo(addr_res);
#endif /* IPV6 */
    } else {
        /* LCOV_EXCL_START */
        freeaddrinfo(addr_res);
        fprintf(stderr, "%s: -g does not support this address family\n", prog);
        exit(1);
        /* LCOV_EXCL_STOP */
    }

#ifdef IPV6
    /* IPv6 addresses can have a scope */
    if (hints_ai_family == AF_INET6) {
        start_scope_str = strchr(start, '%');
        end_scope_str = strchr(end, '%');
        if ((!start_scope_str && end_scope_str) ||
            (start_scope_str && !end_scope_str) ||
            (start_scope_str && end_scope_str && strcmp(start_scope_str, end_scope_str) != 0)) {
                fprintf(stderr, "%s: different scopes for start and end addresses\n", prog);
                exit(1);
        }
    }
#endif

    /* parse end address */
    memset(&addr_hints, 0, sizeof(struct addrinfo));
    addr_hints.ai_family = hints_ai_family;
    addr_hints.ai_flags = AI_NUMERICHOST;
    ret = getaddrinfo(end, NULL, &addr_hints, &addr_res);
    if (ret) {
        fprintf(stderr, "%s: can't parse address %s: %s\n", prog, end, gai_strerror(ret));
        exit(1);
    }
    if (addr_res->ai_family == AF_INET) {
        end_long = ntohl(((struct sockaddr_in*)addr_res->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(addr_res);
        add_addr_range_ipv4(start_long, end_long);
#ifdef IPV6
    } else if (addr_res->ai_family == AF_INET6) {
        uint8_t *ipv6_addr = ((struct sockaddr_in6*)addr_res->ai_addr)->sin6_addr.s6_addr;
        end_upper = be_octets_to_uint64(ipv6_addr);
        end_lower = be_octets_to_uint64(ipv6_addr + 8);
        freeaddrinfo(addr_res);
        add_addr_range_ipv6(start_upper, start_lower, end_upper, end_lower, start_scope_str);
#endif /* IPV6 */
    } else {
        /* LCOV_EXCL_START */
        freeaddrinfo(addr_res);
        fprintf(stderr, "%s: -g does not support this address family\n", prog);
        exit(1);
        /* LCOV_EXCL_STOP */
    }
}

void add_addr_range_ipv4(unsigned long start_long, unsigned long end_long)
{
    if (end_long < start_long) {
        return;
    }

    /* check if generator limit is exceeded */
    if (end_long - start_long >= MAX_GENERATE) {
        fprintf(stderr, "%s: -g parameter generates too many addresses\n", prog);
        exit(1);
    }

    /* generate */
    do {
        struct in_addr in_addr_tmp;
        char buffer[20];
        in_addr_tmp.s_addr = htonl(start_long);
        inet_ntop(AF_INET, &in_addr_tmp, buffer, sizeof(buffer));
        add_name(buffer);
    } while (start_long++ != end_long);
}

#ifdef IPV6
uint64_t be_octets_to_uint64(uint8_t *be_octets)
{
    int i;
    uint64_t ret = 0;
    for (i = 0; i < 8; i++) {
        ret |= (uint64_t)be_octets[7 - i] << (i * 8);
    }
    return ret;
}

void uint64_to_be_octets(uint64_t num, uint8_t *be_octets)
{
    int i;
    for (i = 0; i < 8; i++) {
        be_octets[7 - i] = (uint8_t)((num >> (i * 8)) & 0xff);
    }
}

void add_addr_range_ipv6(uint64_t start_upper, uint64_t start_lower,
                         uint64_t end_upper, uint64_t end_lower,
                         const char *scope_str)
{
    struct in6_addr in6_addr_tmp;
    char buffer[100];

    if (end_upper < start_upper ||
        (end_upper == start_upper && end_lower < start_lower)) {
        return;
    }

    /* prevent generating too many addresses; when end_upper - start_upper == 1
     * and end_lower < start_lower, uint64_t subtraction wraps to the exact distance */
    if (end_upper - start_upper > 1 ||
        (end_upper - start_upper == 1 && end_lower >= start_lower) ||
        end_lower - start_lower >= MAX_GENERATE) {
        fprintf(stderr, "%s: -g parameter generates too many addresses\n", prog);
        exit(1);
    }

    while (1) {
        uint64_to_be_octets(start_upper, in6_addr_tmp.s6_addr);
        uint64_to_be_octets(start_lower, in6_addr_tmp.s6_addr + 8);
        inet_ntop(AF_INET6, &in6_addr_tmp, buffer, sizeof(buffer));
        if (scope_str) {
	    if (strlen(buffer) + strlen(scope_str) + 1 > sizeof(buffer)) {
                fprintf(stderr, "%s: scope identifier is too long\n", prog);
                exit(1);
            }
            strncat(buffer, scope_str, sizeof(buffer) - strlen(buffer) - 1);
        }
        add_name(buffer);
        if (start_upper == end_upper && start_lower == end_lower) {
            break;
        }
        start_lower++;
        if (start_lower == 0) {
            start_upper++;
        }
    }
}
#endif /* IPv6 */

void main_loop(void)
{
    int64_t lt;
    int64_t wait_time_ns;
    struct event *event;
    struct host_entry *h;

    while (event_queue_ping.first || event_queue_timeout.first) {
        /* Exit immediately if SIGINT was received or fast_reachable condition
         * was met during wait_for_reply() in the previous iteration. */
        if (finish_requested)
            break;

        dbg_printf("%s", "# main_loop\n");

        /* timeout event ? */
        if (event_queue_timeout.first && event_queue_timeout.first->ev_time - current_time_ns <= 0) {
            event = ev_dequeue(&event_queue_timeout);
            h = event->host;

            dbg_printf("%s [%d]: timeout event\n", h->host, event->ping_index);

            stats_add(h, event->ping_index, 0, -1);

            if (opt.per_recv_on) {
                print_timeout(h, event->ping_index);
            }

            /* do we need to send a retry? */
            if (!opt.loop_on && !opt.count_on) {
                if (h->num_sent < opt.retry + 1) {
                    if (opt.backoff_on) {
                        h->timeout *= opt.backoff;
                    }
                    send_ping(h, event->ping_index);
                }
            }

            /* note: we process first timeout events, because we might need to
             * wait to process ping events, while we for sure never need to
             * wait for timeout events.
             */
            continue;
        }

        /* ping event ? */
        if (event_queue_ping.first && event_queue_ping.first->ev_time - current_time_ns <= 0) {
            /* Make sure that we don't ping more than once every "interval"
             * (skip before the first ping is sent, when last_send_time is 0) */
            if (num_pingsent > 0) {
                lt = current_time_ns - last_send_time;
                if (lt < opt.interval)
                    goto wait_for_reply;
            }

            /* Dequeue the event */
            event = ev_dequeue(&event_queue_ping);
            h = event->host;

            dbg_printf("%s [%d]: ping event\n", h->host, event->ping_index);

            /* Send the ping */
            send_ping(h, event->ping_index);

            /* Loop and count mode: schedule next ping */
            if (opt.loop_on || (opt.count_on && event->ping_index + 1 < opt.count)) {
                /* Schedule the second ping relative to when the first ping was
                 * actually sent (after DNS resolution); for subsequent pings,
                 * use the scheduled time (event->ev_time) to avoid drift. */
                int64_t base_time = event->ping_index == 0 ? h->last_send_time : event->ev_time;
                host_add_ping_event(h, event->ping_index + 1, base_time + opt.perhost_interval);
            }
        }

    wait_for_reply:

        /* When is the next ping next event? */
        wait_time_ns = -1;
        if (event_queue_ping.first) {
            wait_time_ns = event_queue_ping.first->ev_time - current_time_ns;
            if (wait_time_ns < 0)
                wait_time_ns = 0;
            /* make sure that we wait enough, so that the inter-ping delay is
             * bigger than 'interval' (once at least one ping was sent) */
            if (num_pingsent > 0 && wait_time_ns < opt.interval) {
                lt = current_time_ns - last_send_time;
                if (lt < opt.interval) {
                    wait_time_ns = opt.interval - lt;
                }
            }

            dbg_printf("next ping event in %.0f ms (%s)\n", wait_time_ns / 1e6, event_queue_ping.first->host->host);
        }

        /* When is the next timeout event? */
        if (event_queue_timeout.first) {
            int64_t wait_time_timeout = event_queue_timeout.first->ev_time - current_time_ns;
            if (wait_time_ns < 0 || wait_time_timeout < wait_time_ns) {
                wait_time_ns = wait_time_timeout;
                if (wait_time_ns < 0) {
                    wait_time_ns = 0;
                }
            }

            dbg_printf("next timeout event in %.0f ms (%s)\n", wait_time_timeout / 1e6, event_queue_timeout.first->host->host);
        }

        /* When is the next report due? */
        if (report_interval && (opt.loop_on || opt.count_on)) {
            int64_t wait_time_next_report = next_report_time - current_time_ns;
            if (wait_time_next_report < wait_time_ns) {
                wait_time_ns = wait_time_next_report;
                if (wait_time_ns < 0) {
                    wait_time_ns = 0;
                }
            }

            dbg_printf("next report  event in %0.f ms\n", wait_time_next_report / 1e6);
        }

        /* if wait_time is still -1, it means that we are waiting for nothing... */
        if (wait_time_ns == -1) {
            break;
        }

        /* end of loop was requested by interrupt signal handler */
        if (finish_requested) {
            break;
        }

        /* Receive replies */
        /* (this is what sleeps during each loop iteration) */
        dbg_printf("waiting up to %.0f ms\n", wait_time_ns / 1e6);
        if (wait_for_reply(wait_time_ns)) {
            while (!finish_requested && wait_for_reply(0))
                ; /* process other replies in the queue */
        }

        update_current_time();

        if (status_snapshot) {
            int reset_interval = (report_interval == 0);
            status_snapshot = 0;
            if (opt.print_json_on)
                print_per_system_splits_json(reset_interval);
            else
                print_per_system_splits(reset_interval);
            /* Refresh after potentially slow SIGQUIT snapshot I/O before checking next_report_time / timers */
            update_current_time();
        }

        /* Print report */
        if (report_interval && (opt.loop_on || opt.count_on) && (current_time_ns >= next_report_time)) {
            if (opt.print_netdata_on) {
                print_netdata();
            }
            else if (opt.print_json_on) {
                print_per_system_splits_json(1);
            }
            else {
                print_per_system_splits(1);
            }

            /* Refresh after potentially slow report I/O before advancing next_report_time and next loop timers */
            update_current_time();

            while (current_time_ns >= next_report_time) {
                next_report_time += report_interval;
            }
        }
    }
}

/************************************************************

  Function: signal_handler

*************************************************************

  Inputs:  int signum

  Description:

  SIGQUIT signal handler - set flag and return
  SIGINT signal handler - set flag and return

************************************************************/

void signal_handler(int signum)
{
    switch (signum) {
    case SIGINT:
        finish_requested = 1;
        break;

    case SIGQUIT:
        status_snapshot = 1;
        break;
    }
}

/************************************************************

  Function: update_current_time

*************************************************************/

void update_current_time(void)
{
    struct timespec ts = { 0 };
    clock_gettime(CLOCKID, &ts);
    current_time_ns = timespec_ns(&ts);
}

/************************************************************

  Function: finish

*************************************************************

  Inputs:  void (none)

  Description:

  Main program clean up and exit point

************************************************************/

FPING_NORETURN void finish(void)
{
    int i;
    HOST_ENTRY *h;

    update_current_time();
    end_time = current_time_ns;

    /* tot up unreachables */
    for (i = 0; i < num_hosts; i++) {
        h = table[i];

        if (!h->num_recv) {
            num_unreachable++;

            if (opt.verbose_on || opt.unreachable_on) {
                printf("%s", h->host);

                if (opt.verbose_on)
                    printf(" is unreachable");

                printf("\n");
            }
        }
    }

    if (opt.count_on || opt.loop_on) {
        if (opt.print_json_on)
            print_per_system_stats_json();
        else
            print_per_system_stats();
    }
#if defined(DEBUG) || defined(_DEBUG)
    else if (dbg_opt.print_per_system_on) {
        if (opt.print_json_on)
            print_per_system_stats_json();
        else
            print_per_system_stats();
    }
#endif /* DEBUG || _DEBUG */

    if (opt.stats_on) {
        if (opt.print_json_on)
            print_global_stats_json();
        else
            print_global_stats();
    }

    if (opt.min_reachable) {
        if ((num_hosts - num_unreachable) >= opt.min_reachable) {
            printf("Enough hosts reachable (required: %u, reachable: %d)\n", opt.min_reachable, num_hosts - num_unreachable);
            exit(0);
        }
        else {
            printf("Not enough hosts reachable (required: %u, reachable: %d)\n", opt.min_reachable, num_hosts - num_unreachable);
            exit(1);
        }
    }

    if (num_noaddress)
        exit(2);
    else if (num_alive != num_hosts)
        exit(1);

    exit(0);
}

/************************************************************

  Function: send_ping

*************************************************************

  Inputs:  int s, HOST_ENTRY *h

  Description:

  Compose and transmit an ICMP_ECHO REQUEST packet.  The IP packet
  will be added on by the kernel.  The ID field is our UNIX process ID,
  and the sequence number is an index into an array of outstanding
  ping requests. The sequence number will later be used to quickly
  figure out who the ping reply came from.

************************************************************/

int send_ping(HOST_ENTRY *h, int index)
{
    int n;
    int myseq;
    int ret = 1;
    uint8_t proto = ICMP_ECHO;

    /* Allocate icmp_seq before packet construction (needed for calcsum()), using
     * main_loop()'s current_time_ns for wraparound expiry checks; the exact send
     * timestamp is captured inside socket_sendto_ping_ipv{4,6}() before sendto(). */
    myseq = seqmap_add(h->i, index, current_time_ns);

    dbg_printf("%s [%d]: send ping\n", h->host, index);

    if (h->saddr.ss_family == AF_INET && socket4 >= 0) {
        if(opt.icmp_request_typ == 13)
            proto = ICMP_TSTAMP;
        n = socket_sendto_ping_ipv4(socket4, (struct sockaddr *)&h->saddr, h->saddr_len, myseq, ident4, proto);
    }
#ifdef IPV6
    else if (h->saddr.ss_family == AF_INET6 && socket6 >= 0) {
        n = socket_sendto_ping_ipv6(socket6, (struct sockaddr *)&h->saddr, h->saddr_len, myseq, ident6);
    }
#endif
    else {
        return 0;
    }

    /* socket_sendto_ping_ipv{4,6}() refreshed current_time_ns right before send (preserving errno) */
    h->last_send_time = current_time_ns;
    seqmap_update_timestamp(myseq, current_time_ns);

    /* error sending? */
    if (
        (n < 0)
#if defined(EHOSTDOWN)
        && errno != EHOSTDOWN
#endif
    ) {
        if (opt.verbose_on) {
            print_warning("%s: error while sending ping: %s\n", h->host, strerror(errno));
        }
        else {
            dbg_printf("%s: error while sending ping: %s\n", h->host, strerror(errno));
        }

        h->num_sent++;
        h->num_sent_i++;
        if (!opt.loop_on)
            h->resp_times[index] = RESP_ERROR;

        ret = 0;
    }
    else {
        /* schedule timeout */
        host_add_timeout_event(h, index, current_time_ns + h->timeout);

        /* mark this trial as outstanding */
        if (!opt.loop_on) {
            h->resp_times[index] = RESP_WAITING;
        }
    }

    num_pingsent++;
    last_send_time = h->last_send_time;

    return (ret);
}

static int socket_can_read(struct timeval *timeout)
{
    int nfound;
    fd_set readset;
    int socketmax;

#ifndef IPV6
    socketmax = socket4;
#else
    socketmax = socket4 > socket6 ? socket4 : socket6;
#endif

    /* FD_SET() has undefined behavior (buffer overflow) if fd >= FD_SETSIZE. */
    if (socketmax < 0) {
        return -1; /* LCOV_EXCL_LINE */
    }
    if (socketmax >= (int)FD_SETSIZE) {
        crash_and_burn("socket descriptor exceeds FD_SETSIZE"); /* LCOV_EXCL_LINE */
    }

    FD_ZERO(&readset);
    if (socket4 >= 0)
        FD_SET(socket4, &readset);
#ifdef IPV6
    if (socket6 >= 0)
        FD_SET(socket6, &readset);
#endif

    nfound = select(socketmax + 1, &readset, NULL, NULL, timeout);
    if (nfound < 0) {
        if (errno == EINTR) {
            /* Interrupted by signal: return so main_loop() can process flags */
            return -1;
        }
        else {
            perror("select"); /* LCOV_EXCL_LINE */
        }
    }

    if (nfound > 0) {
        if (socket4 >= 0 && FD_ISSET(socket4, &readset)) {
            return socket4;
        }
#ifdef IPV6
        if (socket6 >= 0 && FD_ISSET(socket6, &readset)) {
            return socket6;
        }
#endif
    }

    return -1;
}

/* Kernels pass TOS/TTL/TCLASS/HOPLIMIT cmsgs in host byte order either widened
 * to C `int` (RFC 3542, Linux IP_TTL) or as a single `uint8_t` byte (Linux
 * IP_TOS, BSD IP_RECVTTL/IP_RECVTOS).
 */
static void cmsg_extract_int_or_byte(struct cmsghdr *cmsg, int *out)
{
    if (cmsg->cmsg_len == CMSG_LEN(sizeof(int))) {
        int val;
        memcpy(&val, CMSG_DATA(cmsg), sizeof(val));
        *out = val;
    } else if (cmsg->cmsg_len == CMSG_LEN(sizeof(uint8_t))) {
        *out = *(uint8_t *)CMSG_DATA(cmsg);
    }
}

static int receive_packet(int64_t wait_time,
    FPING_MAYBE_UNUSED int64_t *reply_timestamp,
    struct sockaddr *reply_src_addr,
    size_t reply_src_addr_len,
    char *reply_buf,
    size_t reply_buf_len,
    FPING_MAYBE_UNUSED int *ip_header_tos,
    int *ip_header_ttl
#ifdef IPV6
    , FPING_MAYBE_UNUSED struct in6_addr *recv_dst_addr_ipv6
#endif
)
{
    struct timeval to;
    int s = 0;
    int recv_len;
    /* Room for concurrent timestamp + TOS/TCLASS + TTL/HOPLIMIT + IPV6_PKTINFO cmsgs */
    static union {
        unsigned char buf[256];
        struct cmsghdr align;
    } msg_control;
    struct iovec msg_iov = {
        reply_buf,
        reply_buf_len
    };
    struct msghdr recv_msghdr = {0};
    recv_msghdr.msg_name = reply_src_addr;
    recv_msghdr.msg_namelen = reply_src_addr_len;
    recv_msghdr.msg_iov = &msg_iov;
    recv_msghdr.msg_iovlen = 1;
    recv_msghdr.msg_control = msg_control.buf;
    recv_msghdr.msg_controllen = sizeof(msg_control.buf);
    struct cmsghdr *cmsg;

    /* Wait for a socket to become ready */
#ifdef HAVE_MSG_DONTWAIT
    if (wait_time == 0) {
        /* Optimization: if wait_time is 0, we can skip select() and just try to
         * read from the sockets with MSG_DONTWAIT */
        recv_len = (socket4 >= 0) ? recvmsg(socket4, &recv_msghdr, MSG_TRUNC | MSG_DONTWAIT) : -1;
#ifdef IPV6
        if (recv_len <= 0 && socket6 >= 0) {
            /* Reset fields potentially modified by failed recvmsg */
            recv_msghdr.msg_namelen = reply_src_addr_len;
            recv_msghdr.msg_controllen = sizeof(msg_control.buf);
            recv_len = recvmsg(socket6, &recv_msghdr, MSG_TRUNC | MSG_DONTWAIT);
        }
#endif
        if (recv_len > 0) {
            goto packet_received;
        }
        return 0;
    }
#endif

    int64_t wait_us = (wait_time + 999) / 1000; // round up (1 ns -> 1 us)
    to.tv_sec = wait_us / 1000000;
    to.tv_usec = wait_us % 1000000;

    s = socket_can_read(&to);
    if (s == -1 || (recv_len = recvmsg(s, &recv_msghdr, MSG_TRUNC)) <= 0) {
        return 0;
    }

#ifdef HAVE_MSG_DONTWAIT
packet_received:
#endif
    /* ancilliary data */
    {
#ifdef HAVE_SO_TIMESTAMPNS
        struct timespec reply_timestamp_ts;
        struct timeval reply_timestamp_tv;
#endif
        for (cmsg = CMSG_FIRSTHDR(&recv_msghdr);
             cmsg != NULL;
             cmsg = CMSG_NXTHDR(&recv_msghdr, cmsg)) {
#ifdef HAVE_SO_TIMESTAMPNS
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_TIMESTAMPNS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(reply_timestamp_ts))) {
                memcpy(&reply_timestamp_ts, CMSG_DATA(cmsg), sizeof(reply_timestamp_ts));
                *reply_timestamp = timespec_ns(&reply_timestamp_ts);
            }
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_TIMESTAMP &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(reply_timestamp_tv))) {
                memcpy(&reply_timestamp_tv, CMSG_DATA(cmsg), sizeof(reply_timestamp_tv));
                *reply_timestamp = timeval_ns(&reply_timestamp_tv);
            }
#endif
#if defined(HAVE_IP_RECVTOS)
            if (cmsg->cmsg_level == IPPROTO_IP &&
                (cmsg->cmsg_type == IP_TOS || cmsg->cmsg_type == IP_RECVTOS)) {
                cmsg_extract_int_or_byte(cmsg, ip_header_tos);
            }
#endif
            if (cmsg->cmsg_level == IPPROTO_IP &&
                (cmsg->cmsg_type == IP_TTL
#ifdef IP_RECVTTL
                 || cmsg->cmsg_type == IP_RECVTTL
#endif
                )) {
                cmsg_extract_int_or_byte(cmsg, ip_header_ttl);
            }
#ifdef IPV6
#ifdef IPV6_TCLASS
            if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_TCLASS) {
                cmsg_extract_int_or_byte(cmsg, ip_header_tos);
            }
#endif
#ifdef IPV6_HOPLIMIT
            if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_HOPLIMIT) {
                cmsg_extract_int_or_byte(cmsg, ip_header_ttl);
            }
#endif
#ifdef IPV6_PKTINFO
            if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_PKTINFO &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in6_pktinfo))) {
                struct in6_pktinfo pktinfo;
                memcpy(&pktinfo, CMSG_DATA(cmsg), sizeof(pktinfo));
                if (recv_dst_addr_ipv6)
                    *recv_dst_addr_ipv6 = pktinfo.ipi6_addr;
            }
#endif
#endif
        }
    }

#if defined(DEBUG) || defined(_DEBUG)
    if (dbg_opt.randomly_lose_on) {
        if ((random() & 0x07) <= dbg_opt.lose_factor)
            return 0;
    }
#endif

    return recv_len;
}

/* stats_add: update host statistics for a single packet that was received (or timed out)
 * h: host entry to update
 * index: if in count mode: index number for this ping packet (-1 otherwise)
 * success: 1 if response received, 0 otherwise
 * latency: response time, in ns
 */
void stats_add(HOST_ENTRY *h, int index, int success, int64_t latency)
{
    /* sent count - we update only on receive/timeout, so that we don't get
     * weird loss percentage, just because a packet was note recived yet.
     */
    h->num_sent++;
    h->num_sent_i++;

    if (!success) {
        if (!opt.loop_on && index >= 0) {
            h->resp_times[index] = RESP_TIMEOUT;
        }
        num_timeout++;
        return;
    }

    /* received count */
    h->num_recv++;
    h->num_recv_i++;

    /* maximum */
    if (!h->max_reply || latency > h->max_reply) {
        h->max_reply = latency;
    }
    if (!h->max_reply_i || latency > h->max_reply_i) {
        h->max_reply_i = latency;
    }

    /* minimum */
    if (h->num_recv == 1 || latency < h->min_reply) {
        h->min_reply = latency;
    }
    if (h->num_recv_i == 1 || latency < h->min_reply_i) {
        h->min_reply_i = latency;
    }

    /* total time (for average) */
    h->total_time += latency;
    h->total_time_i += latency;

    /* response time per-packet (count mode) */
    if (!opt.loop_on && index >= 0) {
        h->resp_times[index] = latency;
    }
}

/* stats_reset_interval: reset interval statistics
 * h: host entry to update
 */
void stats_reset_interval(HOST_ENTRY *h)
{
    h->num_sent_i = 0;
    h->num_recv_i = 0;
    h->max_reply_i = 0;
    h->min_reply_i = 0;
    h->total_time_i = 0;
}

static void format_numeric_addr(struct sockaddr *addr, char *buf, socklen_t buflen)
{
    socklen_t salen = (addr->sa_family == AF_INET) ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    if (getnameinfo(addr, salen, buf, buflen, NULL, 0, NI_NUMERICHOST) != 0)
        snprintf(buf, buflen, "unknown");
}

static inline int ipv4_header_len(const struct ip *ip)
{
#if defined(__alpha__) && __STDC__ && !defined(__GLIBC__) && !defined(__NetBSD__) && !defined(__OpenBSD__)
    return (ip->ip_vhl & 0x0F) << 2;
#else
    return ip->ip_hl << 2;
#endif
}

/*
 * Return a static description string for a handled IPv4 ICMP error type/code.
 *
 * Inputs:
 *   icmp_type - Outer IPv4 ICMP type.
 *   icmp_code - Outer IPv4 ICMP code.
 * Returns:
 *   Static description string for the 5 handled RFC 792 error types
 *   (ICMP_UNREACH, ICMP_SOURCEQUENCH, ICMP_REDIRECT, ICMP_TIMXCEED,
 *   ICMP_PARAMPROB), or NULL for any other type.
 * Side effects:
 *   None (pure lookup).
 */
const char *icmp_error_desc_ipv4(uint8_t icmp_type, uint8_t icmp_code)
{
    switch (icmp_type) {
    case ICMP_UNREACH:
        if (icmp_code > ICMP_UNREACH_MAXTYPE) {
            return "ICMP Unreachable (Invalid Code)";
        }
        return icmp_unreach_str[icmp_code];

    case ICMP_SOURCEQUENCH:
    case ICMP_REDIRECT:
    case ICMP_TIMXCEED:
    case ICMP_PARAMPROB:
        return icmp_type_str[icmp_type];

    default:
        return NULL;
    }
}

/*
 * Decode a raw IPv4 ICMP packet into *res.
 *
 * Inputs:
 *   reply_buf     - Received packet bytes (need not be struct-aligned).
 *   reply_buf_len - Length of reply_buf in bytes.
 *   flags         - Bitmask of ICMP_DECODE_STRIPPED_IP_HDR and/or
 *                   ICMP_DECODE_TIMESTAMP.
 * Outputs:
 *   res           - Non-NULL; zero-initialized on entry. On
 *                   ICMP_DECODE_VALID_REPLY, populates id (net order),
 *                   seq (host order), icmp_type, icmp_code, ip_hlen,
 *                   has_tstamp, plus ip_tos/ip_ttl/ipv4_dst (if ip_hlen > 0)
 *                   and otime_ms/rtime_ms/ttime_ms (if has_tstamp).
 *                   On ICMP_DECODE_VALID_ERROR, populates quoted id/seq,
 *                   outer icmp_type/icmp_code, and ip_hlen.
 * Returns:
 *   ICMP_DECODE_STATUS (see fping.h). When not stripped, truncated (< 20B) or
 *   invalid (ip_hl < 5) outer IPv4 header returns ICMP_DECODE_INVALID;
 *   short ICMP/Timestamp returns ICMP_DECODE_TOO_SHORT / ICMP_DECODE_TOO_SHORT_TSTAMP.
 * Side effects:
 *   None (pure function; does not read or modify global state or perform I/O).
 */
ICMP_DECODE_STATUS decode_icmp_ipv4(
    const void *reply_buf,
    size_t reply_buf_len,
    unsigned int flags,
    ICMP_DECODE_RESULT *res)
{
    const unsigned char *bytes = (const unsigned char *)reply_buf;
    int stripped = (flags & ICMP_DECODE_STRIPPED_IP_HDR) != 0;
    int is_tstamp = (flags & ICMP_DECODE_TIMESTAMP) != 0;
    uint8_t expected_reply = is_tstamp ? ICMP_TSTAMPREPLY : ICMP_ECHOREPLY;
    uint8_t expected_req = is_tstamp ? ICMP_TSTAMP : ICMP_ECHO;
    struct ip ip;
    struct icmp icp;
    int hlen = 0;

    memset(res, 0, sizeof(*res));

    if (!stripped) {
        if (reply_buf_len < sizeof(struct ip)) {
            return ICMP_DECODE_INVALID;
        }
        memcpy(&ip, bytes, sizeof(ip));
        hlen = ipv4_header_len(&ip);
        if (hlen < (int)sizeof(struct ip)) {
            return ICMP_DECODE_INVALID;
        }
    }

    if (reply_buf_len < (size_t)hlen + ICMP_MINLEN) {
        return ICMP_DECODE_TOO_SHORT;
    }

    memcpy(&icp, bytes + hlen, ICMP_MINLEN);

    if (icp.icmp_type != expected_reply) {
        struct ip sent_ip;
        struct icmp sent_icmp;
        int sent_hlen;

        if (icmp_error_desc_ipv4(icp.icmp_type, icp.icmp_code) == NULL) {
            return ICMP_DECODE_INVALID;
        }

        /* reply icmp packet (hlen + ICMP_MINLEN) followed by "sent packet" (ip + icmp headers) */
        if (reply_buf_len < (size_t)hlen + ICMP_MINLEN + sizeof(struct ip) + ICMP_MINLEN) {
            return ICMP_DECODE_INVALID;
        }

        memcpy(&sent_ip, bytes + hlen + ICMP_MINLEN, sizeof(sent_ip));
        sent_hlen = ipv4_header_len(&sent_ip);
        if (sent_ip.ip_p != IPPROTO_ICMP || sent_hlen < (int)sizeof(struct ip) ||
            reply_buf_len < (size_t)hlen + ICMP_MINLEN + (size_t)sent_hlen + ICMP_MINLEN) {
            return ICMP_DECODE_INVALID;
        }

        memcpy(&sent_icmp, bytes + hlen + ICMP_MINLEN + sent_hlen, ICMP_MINLEN);
        if (sent_icmp.icmp_type != expected_req) {
            return ICMP_DECODE_INVALID;
        }

        res->id = sent_icmp.icmp_id;
        res->seq = ntohs(sent_icmp.icmp_seq);
        res->icmp_type = icp.icmp_type;
        res->icmp_code = icp.icmp_code;
        res->ip_hlen = (uint8_t)hlen;
        return ICMP_DECODE_VALID_ERROR;
    }

    if (icp.icmp_type == ICMP_TSTAMPREPLY) {
        uint32_t ts[3];

        if (reply_buf_len < (size_t)hlen + ICMP_MINLEN + ICMP_TIMESTAMP_DATA_SIZE) {
            return ICMP_DECODE_TOO_SHORT_TSTAMP;
        }
        memcpy(ts, bytes + hlen + ICMP_MINLEN, sizeof(ts));
        res->otime_ms = ntohl(ts[0]);
        res->rtime_ms = ntohl(ts[1]);
        res->ttime_ms = ntohl(ts[2]);
        res->has_tstamp = 1;
    }

    res->id = icp.icmp_id;
    res->seq = ntohs(icp.icmp_seq);
    res->icmp_type = icp.icmp_type;
    res->icmp_code = icp.icmp_code;
    res->ip_hlen = (uint8_t)hlen;
    if (!stripped) {
        res->ip_tos = ip.ip_tos;
        res->ip_ttl = ip.ip_ttl;
        res->ipv4_dst = ip.ip_dst;
    }

    return ICMP_DECODE_VALID_REPLY;
}

#ifdef IPV6
/*
 * Format a human-readable description for an ICMPv6 error type/code into buf.
 *
 * Inputs:
 *   icmp_type - Outer ICMPv6 type.
 *   icmp_code - Outer ICMPv6 code.
 *   buflen    - Capacity of buf in bytes.
 * Outputs:
 *   buf       - Receives NUL-terminated description when buflen > 0 (truncated
 *               if buflen is smaller than the formatted string).
 * Side effects:
 *   None (pure formatting into caller buffer).
 */
void format_icmp_error_ipv6(uint8_t icmp_type, uint8_t icmp_code, char *buf, size_t buflen)
{
    switch (icmp_type) {
    case ICMP6_DST_UNREACH:
        if (icmp_code > ICMP6_UNREACH_MAXCODE) {
            snprintf(buf, buflen, "ICMPv6 Destination Unreachable (Code %u)", (unsigned int)icmp_code);
        }
        else {
            snprintf(buf, buflen, "ICMPv6 Destination Unreachable (%s)", icmp6_unreach_str[icmp_code]);
        }
        break;

    case ICMP6_PACKET_TOO_BIG:
        snprintf(buf, buflen, "ICMPv6 Packet Too Big");
        break;

    case ICMP6_TIME_EXCEEDED:
        if (icmp_code > ICMP6_TIME_EXCEEDED_MAXCODE) {
            snprintf(buf, buflen, "ICMPv6 Time Exceeded (Code %u)", (unsigned int)icmp_code);
        }
        else {
            snprintf(buf, buflen, "ICMPv6 Time Exceeded (%s)", icmp6_time_exceeded_str[icmp_code]);
        }
        break;

    case ICMP6_PARAM_PROB:
        if (icmp_code > ICMP6_PARAM_PROB_MAXCODE) {
            snprintf(buf, buflen, "ICMPv6 Parameter Problem (Code %u)", (unsigned int)icmp_code);
        }
        else {
            snprintf(buf, buflen, "ICMPv6 Parameter Problem (%s)", icmp6_param_prob_str[icmp_code]);
        }
        break;

    default:
        snprintf(buf, buflen, "ICMPv6 Type %u Code %u", (unsigned int)icmp_type, (unsigned int)icmp_code);
        break;
    }
}

/*
 * Decode a raw ICMPv6 packet (outer IPv6 header already stripped by kernel).
 *
 * Inputs:
 *   reply_buf     - Received ICMPv6 bytes (need not be struct-aligned).
 *   reply_buf_len - Length of reply_buf in bytes.
 * Outputs:
 *   res           - Non-NULL; zero-initialized on entry. On
 *                   ICMP_DECODE_VALID_REPLY, populates id (net order),
 *                   seq (host order), icmp_type, and icmp_code.
 *                   On ICMP_DECODE_VALID_ERROR, populates quoted id/seq and
 *                   outer icmp_type/icmp_code.
 * Returns:
 *   ICMP_DECODE_STATUS (see fping.h). Any non-Echo-Reply ICMPv6 packet
 *   quoting an ICMP6_ECHO_REQUEST returns ICMP_DECODE_VALID_ERROR.
 * Side effects:
 *   Does not modify global state; under DEBUG builds with dbg_opt.trace_on,
 *   may log a trace line via dbg_printf() when quoted ip6_nxt != IPPROTO_ICMPV6.
 */
ICMP_DECODE_STATUS decode_icmp_ipv6(
    const void *reply_buf,
    size_t reply_buf_len,
    ICMP_DECODE_RESULT *res)
{
    const unsigned char *bytes = (const unsigned char *)reply_buf;
    struct icmp6_hdr icp;

    memset(res, 0, sizeof(*res));

    if (reply_buf_len < sizeof(struct icmp6_hdr)) {
        return ICMP_DECODE_TOO_SHORT;
    }

    memcpy(&icp, bytes, sizeof(icp));

    if (icp.icmp6_type != ICMP6_ECHO_REPLY) {
        struct ip6_hdr sent_ipv6;
        struct icmp6_hdr sent_icmp;

        /* reply icmp packet (ICMPv6 header) followed by "sent packet" (IPv6 + ICMPv6 header) */
        if (reply_buf_len < sizeof(struct icmp6_hdr) + sizeof(struct ip6_hdr) + sizeof(struct icmp6_hdr)) {
            return ICMP_DECODE_INVALID;
        }

        memcpy(&sent_ipv6, bytes + sizeof(struct icmp6_hdr), sizeof(sent_ipv6));
        if (sent_ipv6.ip6_nxt != IPPROTO_ICMPV6) {
            dbg_printf("invoking packet next header is %d\n", sent_ipv6.ip6_nxt);
            return ICMP_DECODE_INVALID;
        }

        memcpy(&sent_icmp, bytes + sizeof(struct icmp6_hdr) + sizeof(struct ip6_hdr), sizeof(sent_icmp));
        if (sent_icmp.icmp6_type != ICMP6_ECHO_REQUEST) {
            return ICMP_DECODE_INVALID;
        }

        res->id = sent_icmp.icmp6_id;
        res->seq = ntohs(sent_icmp.icmp6_seq);
        res->icmp_type = icp.icmp6_type;
        res->icmp_code = icp.icmp6_code;
        return ICMP_DECODE_VALID_ERROR;
    }

    res->id = icp.icmp6_id;
    res->seq = ntohs(icp.icmp6_seq);
    res->icmp_type = icp.icmp6_type;
    res->icmp_code = icp.icmp6_code;
    return ICMP_DECODE_VALID_REPLY;
}
#endif

/*
 * Print a diagnostic line to stdout for a truncated ICMP / ICMPv6 packet.
 *
 * Inputs:
 *   status        - ICMP_DECODE_TOO_SHORT or ICMP_DECODE_TOO_SHORT_TSTAMP.
 *   len           - Received packet length in bytes.
 *   response_addr - Source address of the received packet.
 * Side effects:
 *   Calls format_numeric_addr() (getnameinfo) and writes to stdout.
 *   Caller is responsible for gating on opt.verbose_on.
 */
static void print_packet_too_short(
    ICMP_DECODE_STATUS status,
    size_t len,
    struct sockaddr *response_addr)
{
    char buf[64];
    const char *kind = "ICMP";

    if (status == ICMP_DECODE_TOO_SHORT_TSTAMP) {
        kind = "ICMP Timestamp Reply";
    }
#ifdef IPV6
    else if (response_addr->sa_family == AF_INET6) {
        kind = "ICMPv6";
    }
#endif
    format_numeric_addr(response_addr, buf, sizeof(buf));
    printf("received packet too short for %s (%d bytes from %s)\n", kind, (int)len, buf);
}

/*
 * Record and optionally report an ICMP / ICMPv6 error referencing our ping.
 *
 * Inputs:
 *   icmp_type     - Outer ICMP / ICMPv6 error type.
 *   icmp_code     - Outer ICMP / ICMPv6 error code.
 *   response_addr - Source address of the router/host that sent the error.
 *   host          - Target hostname from HOST_ENTRY.
 * Side effects:
 *   Increments num_othericmprcvd for recognized IPv4 errors and all IPv6
 *   errors. When !opt.quiet_on, calls format_numeric_addr() (getnameinfo)
 *   and writes a warning to stderr via print_warning().
 */
static void handle_icmp_error(
    uint8_t icmp_type,
    uint8_t icmp_code,
    struct sockaddr *response_addr,
    const char *host)
{
    char addr_ascii[64];

    if (response_addr->sa_family == AF_INET) {
        const char *desc = icmp_error_desc_ipv4(icmp_type, icmp_code);
        if (desc == NULL) {
            return; /* LCOV_EXCL_LINE */
        }
        if (!opt.quiet_on) {
            format_numeric_addr(response_addr, addr_ascii, sizeof(addr_ascii));
            print_warning("%s from %s for ICMP Echo sent to %s\n", desc, addr_ascii, host);
        }
        num_othericmprcvd++;
    }
#ifdef IPV6
    else if (response_addr->sa_family == AF_INET6) {
        if (!opt.quiet_on) {
            char desc[128];
            format_icmp_error_ipv6(icmp_type, icmp_code, desc, sizeof(desc));
            format_numeric_addr(response_addr, addr_ascii, sizeof(addr_ascii));
            print_warning("%s from %s for ICMPv6 Echo Request sent to %s\n", desc, addr_ascii, host);
        }
        num_othericmprcvd++;
    }
#endif
}

/*
 * Format the reply destination address into ip_header_res->reply_dst_addr.
 *
 * Inputs:
 *   dec           - Decoded reply fields (ipv4_dst valid iff ip_hlen > 0).
 *   family        - Address family of response_addr (AF_INET / AF_INET6).
 *   local_addr_v6 - (IPV6 only) Local destination address from IPV6_PKTINFO.
 * Outputs:
 *   ip_header_res - Populates reply_dst_addr with the numeric address or
 *                   "unknown" if unavailable or inet_ntop() fails.
 * Side effects:
 *   None.
 */
static void format_reply_dst(
    const ICMP_DECODE_RESULT *dec,
    int family,
#ifdef IPV6
    const struct in6_addr *local_addr_v6,
#endif
    IP_HEADER_RESULT *ip_header_res)
{
    const char *dst_str = NULL;

    if (family == AF_INET) {
        if (dec->ip_hlen > 0) {
            dst_str = inet_ntop(AF_INET, &dec->ipv4_dst,
                ip_header_res->reply_dst_addr, sizeof(ip_header_res->reply_dst_addr));
        }
    }
#ifdef IPV6
    else if (family == AF_INET6) {
        if (local_addr_v6 != NULL && !IN6_IS_ADDR_UNSPECIFIED(local_addr_v6)) {
            dst_str = inet_ntop(AF_INET6, local_addr_v6,
                ip_header_res->reply_dst_addr, sizeof(ip_header_res->reply_dst_addr));
        }
    }
#endif
    if (dst_str == NULL) {
        snprintf(ip_header_res->reply_dst_addr, sizeof(ip_header_res->reply_dst_addr), "unknown");
    }
}

int wait_for_reply(int64_t wait_time)
{
    int result;
    static union {
        char buf[RECV_BUFSIZE];
        uint64_t align; /* portable C99 8-byte alignment for struct ip/icmp casts */
    } recv_buf;
    size_t recv_buf_len;
    struct sockaddr_storage response_addr = { 0 };
    int n;
    int64_t avg;
    HOST_ENTRY *h;
    int64_t this_reply;
    int this_count;
    int64_t recv_time = 0;
    SEQMAP_VALUE *seqmap_value;
    ICMP_DECODE_STATUS decode_status;
    ICMP_DECODE_RESULT decode_res;
    int expected_ident;
    IP_HEADER_RESULT ip_header_res = default_ip_header_result();

#ifdef IPV6
    struct in6_addr recv_dst_addr_ipv6;
    memset(&recv_dst_addr_ipv6, 0, sizeof(recv_dst_addr_ipv6));
#endif

    /* Receive packet */
    result = receive_packet(wait_time, /* max. wait time, in ns */
        &recv_time, /* reply_timestamp */
        (struct sockaddr *)&response_addr, /* reply_src_addr */
        sizeof(response_addr), /* reply_src_addr_len */
        recv_buf.buf, /* reply_buf */
        sizeof(recv_buf.buf), /* reply_buf_len */
        &ip_header_res.tos, /* TOS resp. TC byte */
        &ip_header_res.ttl /* TTL resp. hop limit */
#ifdef IPV6
        , &recv_dst_addr_ipv6
#endif
    );

    if (result <= 0) {
        return 0;
    }

    recv_buf_len = (size_t)result < sizeof(recv_buf.buf) ? (size_t)result : sizeof(recv_buf.buf);

    update_current_time();
    if (recv_time == 0)
        recv_time = current_time_ns;

    /* Decode ICMP packet (pure parsing; no seqmap, ident, or I/O side effects) */
    if (response_addr.ss_family == AF_INET) {
        unsigned int v4_flags = (socket4_strips_ip_header ? ICMP_DECODE_STRIPPED_IP_HDR : 0u) |
            (opt.icmp_request_typ == 13 ? ICMP_DECODE_TIMESTAMP : 0u);
        decode_status = decode_icmp_ipv4(recv_buf.buf, recv_buf_len, v4_flags, &decode_res);
        expected_ident = ident4;
    }
#ifdef IPV6
    else if (response_addr.ss_family == AF_INET6) {
        decode_status = decode_icmp_ipv6(recv_buf.buf, recv_buf_len, &decode_res);
        expected_ident = ident6;
    }
#endif
    else {
        return 1; /* LCOV_EXCL_LINE */
    }

    switch (decode_status) {
    case ICMP_DECODE_VALID_REPLY:
    case ICMP_DECODE_VALID_ERROR:
        break;
    case ICMP_DECODE_TOO_SHORT:
    case ICMP_DECODE_TOO_SHORT_TSTAMP:
        if (opt.verbose_on) {
            print_packet_too_short(decode_status, recv_buf_len, (struct sockaddr *)&response_addr);
        }
        return 1;
    case ICMP_DECODE_INVALID:
        return 1;
    /* Intentionally no default: rely on -Wswitch to catch new ICMP_DECODE_STATUS values. */
    }

    /* Single ident check + seqmap lookup for both replies and ICMP errors */
    if (decode_res.id != expected_ident) {
        return 1; /* packet received, but not the one we are looking for! */
    }

    seqmap_value = seqmap_fetch(decode_res.seq, current_time_ns);
    if (seqmap_value == NULL) {
        return 1;
    }

    /* find corresponding host_entry */
    n = seqmap_value->host_nr;
    h = table[n];

    if (decode_status == ICMP_DECODE_VALID_ERROR) {
        handle_icmp_error(decode_res.icmp_type, decode_res.icmp_code,
            (struct sockaddr *)&response_addr, h->host);
        return 1;
    }

    /* do not include IP header in returned size, to be consistent with ping(8) and IPv6 */
    result -= decode_res.ip_hlen;
    if (decode_res.ip_hlen > 0) {
        ip_header_res.tos = decode_res.ip_tos;
        ip_header_res.ttl = decode_res.ip_ttl;
    }
    if (decode_res.has_tstamp) {
        ip_header_res.otime_ms = decode_res.otime_ms;
        ip_header_res.rtime_ms = decode_res.rtime_ms;
        ip_header_res.ttime_ms = decode_res.ttime_ms;
    }
    this_count = seqmap_value->ping_count;
    this_reply = recv_time - seqmap_value->ping_ts;
    /* Clamp to 0 in case of backward CLOCK_REALTIME adjustments or timestamp skew */
    if (this_reply < 0)
        this_reply = 0;

    /* update stats that include invalid replies */
    num_pingreceived++;

    dbg_printf("received [%d] from %s\n", this_count, h->host);

    /* optionally require reply source equal to target address */
    if (opt.check_source_on && addr_cmp((struct sockaddr *)&response_addr, (struct sockaddr *)&h->saddr)) {
        dbg_printf("%s\n", "discarding reply from wrong source address");
        return 1;
    }

    /* discard duplicates */
    if (seqmap_value->replied) {
        if (!opt.per_recv_on && !opt.quiet_on) {
            fprintf(stderr, "%s : duplicate for [%d], %d bytes, %s ms",
                h->host, this_count, result, sprint_tm(this_reply));

            if (addr_cmp((struct sockaddr *)&response_addr, (struct sockaddr *)&h->saddr)) {
                char buf[64];
                format_numeric_addr((struct sockaddr *)&response_addr, buf, sizeof(buf));
                fprintf(stderr, " [<- %s]", buf);
            }
            fprintf(stderr, "\n");
        }
        return 1;
    }

    /* In default retry mode, retries share ping_index 0; silently ignore
     * replies to other retries once this trial has already been answered. */
    if (!opt.loop_on && h->resp_times[this_count] >= 0) {
        seqmap_value->replied = 1;
        return 1;
    }

    /* discard reply if delay is larger than timeout
     * (see also: github #32) */
    if (this_reply > h->timeout) {
        return 1;
    }

    /* remove timeout event (or ignore if timeout already fired) */
    struct event *timeout_event = host_get_timeout_event(h, this_count);
    if (timeout_event == NULL) {
        return 1;
    }
    seqmap_value->replied = 1;
    ev_remove(&event_queue_timeout, timeout_event);

    /* update stats */
    stats_add(h, this_count, 1, this_reply);
    // TODO: move to stats_add?
    if (!max_reply || this_reply > max_reply)
        max_reply = this_reply;
    if (total_replies == 0 || this_reply < min_reply)
        min_reply = this_reply;
    sum_replies += this_reply;
    total_replies++;

    /* initialize timeout to initial timeout (without backoff) */
    h->timeout = opt.timeout;

    /* print "is alive" */
    if (h->num_recv == 1) {
        num_alive++;
        if (opt.fast_reachable_on && num_alive >= opt.min_reachable)
            finish_requested = 1;

        if (opt.verbose_on || opt.alive_on) {
            printf("%s", h->host);

            if (opt.verbose_on)
                printf(" is alive");
        }
    }

    /* print received ping (unless --quiet) */
    if (opt.per_recv_on) {
        avg = h->total_time / h->num_recv;
        print_recv(h,
            recv_time,
            result,
            this_count,
            this_reply,
            avg);
    }

    if (opt.verbose_on || opt.alive_on || opt.per_recv_on) {
        if (addr_cmp((struct sockaddr *)&response_addr, (struct sockaddr *)&h->saddr)) {
            char buf[64];
            format_numeric_addr((struct sockaddr *)&response_addr, buf, sizeof(buf));
            fprintf(stderr, " [<- %s]", buf);
        }
        if (opt.print_reply_dst_on) {
            format_reply_dst(&decode_res, response_addr.ss_family,
#ifdef IPV6
                &recv_dst_addr_ipv6,
#endif
                &ip_header_res);
        }
        print_recv_ext(&ip_header_res,
            recv_time,
            this_reply);
    }
    return 1;
}

/************************************************************

  Function: add_name

*************************************************************

  Inputs:  char* name

  Description:

  process input name for addition to target list
  name can turn into multiple targets via multiple interfaces (-m)
  or via NIS groups

************************************************************/

void add_name(char *name)
{
    struct addrinfo *res0, *res, hints;
    int ret_ga;
    char *printname;
    char namebuf[256];
    char addrbuf[256];

    /* getaddrinfo */
    memset(&hints, 0, sizeof(struct addrinfo));
    hints.ai_flags = AI_UNUSABLE;
    hints.ai_socktype = SOCK_RAW;
    hints.ai_family = hints_ai_family;
    if (hints_ai_family == AF_INET) {
        hints.ai_protocol = IPPROTO_ICMP;
    }
#ifdef IPV6
    else if (hints_ai_family == AF_INET6) {
        hints.ai_protocol = IPPROTO_ICMPV6;
    }
#endif
    else {
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = 0;
    }
    ret_ga = getaddrinfo(name, NULL, &hints, &res0);
    if (ret_ga) {
        if (!opt.quiet_on)
            print_warning("%s: %s\n", name, gai_strerror(ret_ga));
        num_noaddress++;

        // Handle JSON output for invalid hosts
        if (opt.print_json_on) {
            fprintf(stdout, "{\"warning\": {\"host\": ");
            print_json_string(stdout, name);
            fprintf(stdout, ", \"message\": ");
            print_json_string(stdout, gai_strerror(ret_ga));
            fprintf(stdout, "}}\n");
            return;
        }

        return;
    }

    /* NOTE: we could/should loop with res on all addresses like this:
     * for (res = res0; res; res = res->ai_next) {
     * We don't do it yet, however, because is is an incompatible change
     * (need to implement a separate option for this)
     */
    for (res = res0; res; res = res->ai_next) {
        if (opt.oiface) {
            check_oiface_family(res->ai_family);
        }

        /* opt.name_on: addr -> name lookup requested) */
        if (opt.name_on || opt.rdns_on) {
            int do_rdns = opt.rdns_on ? 1 : 0;
            if (opt.name_on) {
                /* Was it a numerical address? Only then do a rdns-query */
                struct addrinfo *nres;
                hints.ai_flags = AI_NUMERICHOST;
                if (getaddrinfo(name, NULL, &hints, &nres) == 0) {
                    do_rdns = 1;
                    freeaddrinfo(nres);
                }
            }

            if (do_rdns && getnameinfo(res->ai_addr, res->ai_addrlen, namebuf, sizeof(namebuf) / sizeof(char), NULL, 0, 0) == 0) {
                printname = namebuf;
            }
            else {
                printname = name;
            }
        }
        else {
            printname = name;
        }

        /* opt.addr_on: name -> addr lookup requested */
        if (opt.addr_on) {
            int ret;
            ret = getnameinfo(res->ai_addr, res->ai_addrlen, addrbuf,
                sizeof(addrbuf) / sizeof(char), NULL, 0, NI_NUMERICHOST);
            if (ret) {
                /* LCOV_EXCL_START */
                if (!opt.quiet_on) {
                    print_warning("%s: can't forward-lookup address (%s)\n", name, gai_strerror(ret));
                }
                continue;
                /* LCOV_EXCL_STOP */
            }

            if (opt.name_on || opt.rdns_on) {
                char nameaddrbuf[512 + 3];
                snprintf(nameaddrbuf, sizeof(nameaddrbuf) / sizeof(char), "%s (%s)", printname, addrbuf);
                add_addr(name, nameaddrbuf, res->ai_addr, res->ai_addrlen);
            }
            else {
                add_addr(name, addrbuf, res->ai_addr, res->ai_addrlen);
            }
        }
        else {
            add_addr(name, printname, res->ai_addr, res->ai_addrlen);
        }

        if (!opt.multif_on) {
            break;
        }
    }

    freeaddrinfo(res0);
}

/************************************************************

  Function: add_addr

*************************************************************

  Description:

  add single address to list of hosts to be pinged

************************************************************/

void add_addr(char *name, char *host, struct sockaddr *ipaddr, socklen_t ipaddr_len)
{
    HOST_ENTRY *p;
    int n;
    int64_t *i;

    if (opt.oiface) {
        check_oiface_family(ipaddr->sa_family);
    }

    p = (HOST_ENTRY *)calloc(1, sizeof(HOST_ENTRY));
    if (!p)
        crash_and_burn("can't allocate HOST_ENTRY"); /* LCOV_EXCL_LINE */

    p->name = strdup(name);
    p->host = strdup(host);
    if (!p->name || !p->host)
        crash_and_burn("can't allocate memory"); /* LCOV_EXCL_LINE */
    if (ipaddr_len > (socklen_t)sizeof(p->saddr))
        crash_and_burn("sockaddr too large"); /* LCOV_EXCL_LINE */
    memcpy(&p->saddr, ipaddr, ipaddr_len);
    p->saddr_len = ipaddr_len;
    p->timeout = opt.timeout;
    p->min_reply = 0;

    if (opt.print_netdata_on) {
        char *s = p->name;
        while (*s) {
            if (!isalnum((unsigned char)*s))
                *s = '_';
            s++;
        }
    }

    if (strlen(p->host) > max_hostname_len)
        max_hostname_len = strlen(p->host);

    /* array for response time results */
    if (!opt.loop_on) {
#if SIZE_MAX <= UINT_MAX
        if (trials > (SIZE_MAX / sizeof(int64_t)))
            crash_and_burn("resp_times array too large for memory");
#endif
        i = (int64_t *)malloc(trials * sizeof(int64_t));
        if (!i)
            crash_and_burn("can't allocate resp_times array"); /* LCOV_EXCL_LINE */

        for (n = 0; n < trials; n++)
            i[n] = RESP_UNUSED;

        p->resp_times = i;
    }

    /* allocate event storage */
    p->event_storage_ping = (struct event *)calloc(1, sizeof(struct event));
    if (!p->event_storage_ping) {
        errno_crash_and_burn("can't allocate event_storage_ping"); /* LCOV_EXCL_LINE */
    }
    p->event_storage_timeout = (struct event *)calloc(event_storage_count, sizeof(struct event));
    if (!p->event_storage_timeout) {
        errno_crash_and_burn("can't allocate event_storage_timeout"); /* LCOV_EXCL_LINE */
    }

    /* schedule first ping */
    host_add_ping_event(p, 0, current_time_ns);

    num_hosts++;
}

/************************************************************

  Function: crash_and_burn

*************************************************************

  Inputs:  char* message

  Description:

************************************************************/

FPING_NORETURN void crash_and_burn(char *message)
{
    fprintf(stderr, "%s: %s\n", prog, message);
    exit(4);
}

/************************************************************

  Function: errno_crash_and_burn

*************************************************************

  Inputs:  char* message

  Description:

************************************************************/

FPING_NORETURN void errno_crash_and_burn(char *message)
{
    fprintf(stderr, "%s: %s : %s\n", prog, message, strerror(errno));
    exit(4);
}

/************************************************************

  Function: print_warning

  Description: fprintf(stderr, ...), unless running with -q

*************************************************************/

void print_warning(const char *format, ...)
{
    va_list args;
    if (!opt.quiet_on) {
        va_start(args, format);
        vfprintf(stderr, format, args);
        va_end(args);
    }
}



/************************************************************

  Function: addr_cmp

*************************************************************/
int addr_cmp(struct sockaddr *a, struct sockaddr *b)
{
    if (a->sa_family != b->sa_family) {
        return a->sa_family - b->sa_family;
    }
    else {
        if (a->sa_family == AF_INET) {
            uint32_t addr_a = ntohl(((struct sockaddr_in *)a)->sin_addr.s_addr);
            uint32_t addr_b = ntohl(((struct sockaddr_in *)b)->sin_addr.s_addr);
            return (addr_a > addr_b) - (addr_a < addr_b);
        }
        else if (a->sa_family == AF_INET6) {
            return memcmp(&((struct sockaddr_in6 *)a)->sin6_addr,
                &((struct sockaddr_in6 *)b)->sin6_addr,
                sizeof(((struct sockaddr_in6 *)a)->sin6_addr));
        }
    }

    return 0; /* LCOV_EXCL_LINE */
}

static int ev_is_enqueued(const struct event_queue *queue, const struct event *event)
{
    return event->ev_prev != NULL || event->ev_next != NULL || queue->first == event;
}

void host_add_ping_event(HOST_ENTRY *h, int index, int64_t ev_time)
{
    struct event *event = h->event_storage_ping;
    event->host = h;
    event->ping_index = index;
    event->ev_time = ev_time;
    ev_enqueue(&event_queue_ping, event);

    dbg_printf("%s [%d]: add ping event in %.0f ms\n",
        event->host->host, index, (ev_time - current_time_ns) / 1e6);
}

void host_add_timeout_event(HOST_ENTRY *h, int index, int64_t ev_time)
{
    struct event *event = &h->event_storage_timeout[index % event_storage_count];
    /* Expire any older ping still occupying this ring-buffer slot before reusing it */
    if (ev_remove(&event_queue_timeout, event)) {
        stats_add(h, event->ping_index, 0, -1);
        if (opt.per_recv_on) {
            print_timeout(h, event->ping_index);
        }
    }
    event->host = h;
    event->ping_index = index;
    event->ev_time = ev_time;
    ev_enqueue(&event_queue_timeout, event);

    dbg_printf("%s [%d]: add timeout event in %.0f ms\n",
        event->host->host, index, (ev_time - current_time_ns) / 1e6);
}

struct event *host_get_timeout_event(HOST_ENTRY *h, int index)
{
    struct event *event = &h->event_storage_timeout[index % event_storage_count];
    if (!ev_is_enqueued(&event_queue_timeout, event) || event->ping_index != index) {
        return NULL;
    }
    return event;
}

#ifdef IPV6
void close_unused_sockets(HOST_ENTRY **hosts, int host_count, int *sock4, int *sock6)
{
    int close_ipv4 = (sock4 && *sock4 >= 0);
    int close_ipv6 = (sock6 && *sock6 >= 0);
    int i;

    for (i = 0; i < host_count && (close_ipv4 || close_ipv6); i++) {
        if (hosts[i]->saddr.ss_family == AF_INET) {
            close_ipv4 = 0;
        }
        else if (hosts[i]->saddr.ss_family == AF_INET6) {
            close_ipv6 = 0;
        }
    }

    if (close_ipv4) {
        close(*sock4);
        *sock4 = -1;
    }
    if (close_ipv6) {
        close(*sock6);
        *sock6 = -1;
    }
}
#endif

/************************************************************

  Function: ev_enqueue

  Enqueue an event

  The queue is sorted by event->ev_time, so that queue->first always points to
  the earliest event.

  We start scanning the queue from the tail, because we assume
  that new events mostly get inserted with a event time higher
  than the others.

*************************************************************/
void ev_enqueue(struct event_queue *queue, struct event *event)
{
    struct event *i;
    struct event *i_prev;

    if (ev_is_enqueued(queue, event)) {
        crash_and_burn("ev_enqueue: event is already enqueued"); /* LCOV_EXCL_LINE */
    }

    /* Empty list */
    if (queue->last == NULL) {
        event->ev_next = NULL;
        event->ev_prev = NULL;
        queue->first = event;
        queue->last = event;
        return;
    }

    /* Insert on tail? */
    if (event->ev_time - queue->last->ev_time >= 0) {
        event->ev_next = NULL;
        event->ev_prev = queue->last;
        queue->last->ev_next = event;
        queue->last = event;
        return;
    }

    /* Find insertion point */
    i = queue->last;
    while (1) {
        i_prev = i->ev_prev;
        if (i_prev == NULL || event->ev_time - i_prev->ev_time >= 0) {
            event->ev_prev = i_prev;
            event->ev_next = i;
            i->ev_prev = event;
            if (i_prev != NULL) {
                i_prev->ev_next = event;
            }
            else {
                queue->first = event;
            }
            return;
        }
        i = i_prev;
    }
}

/************************************************************

  Function: ev_dequeue

*************************************************************/
struct event *ev_dequeue(struct event_queue *queue)
{
    struct event *dequeued;

    if (queue->first == NULL) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    dequeued = queue->first;
    ev_remove(queue, dequeued);

    return dequeued;
}

/************************************************************

  Function: ev_remove

*************************************************************/
int ev_remove(struct event_queue *queue, struct event *event)
{
    if (!ev_is_enqueued(queue, event)) {
        return 0;
    }
    if (queue->first == event) {
        queue->first = event->ev_next;
    }
    if (queue->last == event) {
        queue->last = event->ev_prev;
    }
    if (event->ev_prev) {
        event->ev_prev->ev_next = event->ev_next;
    }
    if (event->ev_next) {
        event->ev_next->ev_prev = event->ev_prev;
    }
    event->ev_prev = NULL;
    event->ev_next = NULL;
    return 1;
}



/************************************************************

  Function: usage

*************************************************************

  Inputs:  int: 0 if output on request, 1 if output because of wrong argument

  Description:

************************************************************/

FPING_NORETURN void usage(int is_error)
{
    FILE *out = is_error ? stderr : stdout;
    fprintf(out, "Usage: %s [options] [targets...]\n", prog);
    fprintf(out, "\n");
    fprintf(out, "Probing options:\n");
    fprintf(out, "   -4, --ipv4         only ping IPv4 addresses\n");
    fprintf(out, "   -6, --ipv6         only ping IPv6 addresses\n");
    fprintf(out, "   -b, --size=BYTES   amount of ping data to send, in bytes (default: %d)\n", DEFAULT_PING_DATA_SIZE);
    fprintf(out, "   -B, --backoff=N    set exponential backoff factor to N (default: 1.5)\n");
    fprintf(out, "   -c, --count=N      count mode: send N pings to each target and report stats\n");
    fprintf(out, "   -f, --file=FILE    read list of targets from a file ( - means stdin)\n");
    fprintf(out, "   -g, --generate     generate target list (only if no -f specified),\n");
    fprintf(out, "                      limited to at most %d targets\n", MAX_GENERATE);
    fprintf(out, "                      (give start and end IP in the target list, or a CIDR address)\n");
    fprintf(out, "                      (ex. %s -g 192.168.1.0 192.168.1.255 or %s -g 192.168.1.0/24)\n", prog, prog);
    fprintf(out, "   -H, --ttl=N        set the IP TTL value (Time To Live hops)\n");
    fprintf(out, "   -i, --interval=MSEC  interval between sending ping packets (default: %d ms)\n", DEFAULT_INTERVAL);
#ifdef SO_BINDTODEVICE
    fprintf(out, "   -I, --iface=IFACE  bind to a particular interface\n");
#endif
#if HAVE_OIFACE_IPV4 && HAVE_OIFACE_IPV6
    fprintf(out, "       --oiface=IFACE  send pings via a specific outgoing interface (receive from any)\n");
#elif HAVE_OIFACE_IPV6
    fprintf(out, "       --oiface=IFACE  send pings via a specific outgoing interface (receive from any, IPv6 only)\n");
#elif HAVE_OIFACE_IPV4
    fprintf(out, "       --oiface=IFACE  send pings via a specific outgoing interface (receive from any, IPv4 only)\n");
#endif
#ifdef SO_MARK
    fprintf(out, "   -k, --fwmark=FWMARK set the routing mark\n");
#endif
    fprintf(out, "   -l, --loop         loop mode: send pings forever\n");
    fprintf(out, "   -m, --all          use all IPs of provided hostnames (e.g. IPv4 and IPv6), use with -A\n");
    fprintf(out, "   -M, --dontfrag     set the Don't Fragment flag\n");
    fprintf(out, "       --frag         set the Fragment flag\n");
    fprintf(out, "   -O, --tos=N        set the type of service (tos) flag on the ICMP packets\n");
    fprintf(out, "   -p, --period=MSEC  interval between ping packets to one target (in ms)\n");
    fprintf(out, "                      (in loop and count modes, default: %d ms)\n", DEFAULT_PERHOST_INTERVAL);
    fprintf(out, "   -r, --retry=N      number of retries (default: %d)\n", DEFAULT_RETRY);
    fprintf(out, "   -R, --random       random packet data (to foil link data compression)\n");
    fprintf(out, "   -S, --src=IP       set source address\n");
    fprintf(out, "       --seqmap-timeout=MSEC sequence number mapping timeout (default: %d ms)\n", DEFAULT_SEQMAP_TIMEOUT);
    fprintf(out, "   -t, --timeout=MSEC individual target initial timeout (default: %d ms,\n", DEFAULT_TIMEOUT);
    fprintf(out, "                      except with -l/-c/-C, where it's the -p period up to 2000 ms)\n");
    fprintf(out, "       --check-source discard replies not from target address\n");
    fprintf(out, "       --icmp-timestamp use ICMP Timestamp instead of ICMP Echo\n");
    fprintf(out, "\n");
    fprintf(out, "Output options:\n");
    fprintf(out, "   -a, --alive        show targets that are alive\n");
    fprintf(out, "   -A, --addr         show targets by address\n");
    fprintf(out, "   -C, --vcount=N     same as -c, report results (not stats) in verbose format\n");
    fprintf(out, "   -d, --rdns         show targets by name (force reverse-DNS lookup)\n");
    fprintf(out, "   -D, --timestamp    print timestamp before each output line\n");
    fprintf(out, "       --timestamp-format=FORMAT  show timestamp in the given format (-D required): ctime|iso|rfc3339\n");
    fprintf(out, "   -e, --elapsed      show elapsed time on return packets\n");
    fprintf(out, "   -J, --json         output in JSON format (-c, -C, or -l required)\n");
    fprintf(out, "   -n, --name         show targets by name (reverse-DNS lookup for target IPs)\n");
    fprintf(out, "   -N, --netdata      output compatible for netdata (-l -Q are required)\n");
    fprintf(out, "   -o, --outage       show the accumulated outage time (lost packets * packet interval)\n");
    fprintf(out, "   -q, --quiet        quiet (don't show per-target/per-ping results)\n");
    fprintf(out, "   -Q, --squiet=SECS[,cumulative]  same as -q, but add interval summary every SECS seconds,\n");
    fprintf(out, "                                   with 'cumulative', print stats since beginning\n");
    fprintf(out, "   -s, --stats        print final stats\n");
    fprintf(out, "   -u, --unreach      show targets that are unreachable\n");
    fprintf(out, "   -v, --version      show version\n");
    fprintf(out, "   -x, --reachable=N  shows if >=N hosts are reachable or not\n");
    fprintf(out, "   -X, --fast-reachable=N exits true immediately when N hosts are found\n");
    fprintf(out, "       --print-tos    show received TOS value\n");
    fprintf(out, "       --print-ttl    show IP TTL value\n");
    fprintf(out, "       --print-reply-dst show the destination address of the received reply packet\n");
    exit(is_error);
}
