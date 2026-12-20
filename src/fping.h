#ifndef _FPING_H
#define _FPING_H

#define __APPLE_USE_RFC_3542 1

#include "flags.h"
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <inttypes.h>
#include <sys/time.h>
#include <netdb.h>

/* ICMP Timestamp has a fixed payload size of 12 bytes */
#define ICMP_TIMESTAMP_DATA_SIZE 12

/* macOS defines IP_PKTINFO, but XNU ignores it on ICMP IPv4 sockets
 * (both SOCK_RAW and SOCK_DGRAM delegate to rip_send() in raw_ip.c;
 * only UDP honors IP_PKTINFO in udp_usrreq.c). */
#if defined(IP_PKTINFO) && !defined(__APPLE__)
#define HAVE_OIFACE_IPV4 1
#else
#define HAVE_OIFACE_IPV4 0
#endif

/* Structure definitions */
typedef struct ip_header_result {
    int tos;
    int ttl;
    uint32_t otime_ms;
    uint32_t rtime_ms;
    uint32_t ttime_ms;
    char reply_dst_addr[INET6_ADDRSTRLEN];
} IP_HEADER_RESULT;

typedef enum icmp_decode_status {
    ICMP_DECODE_VALID_REPLY = 0,  /* Echo Reply or Timestamp Reply */
    ICMP_DECODE_VALID_ERROR,      /* recognized ICMP / ICMPv6 error quoting our request type */
    ICMP_DECODE_INVALID,          /* malformed, unrelated, or non-matching packet */
    ICMP_DECODE_TOO_SHORT,        /* packet shorter than ICMP / ICMPv6 header */
    ICMP_DECODE_TOO_SHORT_TSTAMP  /* IPv4 Timestamp Reply ICMP message shorter than 20B */
} ICMP_DECODE_STATUS;

#define ICMP_DECODE_STRIPPED_IP_HDR (1u << 0) /* kernel stripped outer IPv4 header (DGRAM) */
#define ICMP_DECODE_TIMESTAMP       (1u << 1) /* expect ICMP Timestamp Reply/Request */

typedef struct icmp_decode_result {
    uint16_t id;                  /* network byte order (matches ident4 / ident6) */
    uint16_t seq;                 /* host byte order (matches seqmap) */
    uint8_t icmp_type;            /* outer ICMP / ICMPv6 type */
    uint8_t icmp_code;            /* outer ICMP / ICMPv6 code */
    uint8_t ip_hlen;              /* outer IPv4 header length in bytes (0 if stripped or IPv6) */
    uint8_t ip_tos;               /* outer IPv4 ip_tos (ICMP_DECODE_VALID_REPLY only, iff ip_hlen > 0) */
    uint8_t ip_ttl;               /* outer IPv4 ip_ttl (ICMP_DECODE_VALID_REPLY only, iff ip_hlen > 0) */
    uint8_t has_tstamp;           /* 1 iff otime_ms/rtime_ms/ttime_ms are populated */
    struct in_addr ipv4_dst;      /* outer IPv4 ip_dst (ICMP_DECODE_VALID_REPLY only, iff ip_hlen > 0) */
    uint32_t otime_ms;            /* ICMP Timestamp originate time, host byte order */
    uint32_t rtime_ms;            /* ICMP Timestamp receive time, host byte order */
    uint32_t ttime_ms;            /* ICMP Timestamp transmit time, host byte order */
} ICMP_DECODE_RESULT;

typedef struct host_entry {
    int i; /* index into array */
    char *name; /* name as given by user */
    char *host; /* text description of host */
    struct sockaddr_storage saddr; /* internet address */
    socklen_t saddr_len;
    int64_t timeout; /* time to wait for response */
    int64_t last_send_time; /* time of last packet sent */
    int num_sent; /* number of ping packets sent (for statistics) */
    int num_recv; /* number of pings received (duplicates ignored) */
    int64_t max_reply; /* longest response time */
    int64_t min_reply; /* shortest response time */
    int64_t total_time; /* sum of response times */
    /* _i -> splits (reset on every report interval) */
    int num_sent_i; /* number of ping packets sent */
    int num_recv_i; /* number of pings received */
    int64_t max_reply_i; /* longest response time */
    int64_t min_reply_i; /* shortest response time */
    int64_t total_time_i; /* sum of response times */
    int64_t *resp_times; /* individual response times */

    /* Preallocated event storage for this host: one ping event (at most one is
     * queued at a time) and a ring buffer of timeout events for in-flight pings. */
    struct event *event_storage_ping;
    struct event *event_storage_timeout;
} HOST_ENTRY;

struct event {
    HOST_ENTRY *host; /* pointer to associated host */
    int ping_index; /* index/sequence for this ping within the host */
    int64_t ev_time; /* time of the event */
    struct event *ev_next; /* next event in linked list */
    struct event *ev_prev; /* previous event in linked list */
};

struct event_queue {
    struct event *first;
    struct event *last;
};

/* Global variables */
extern HOST_ENTRY **table;
extern int num_hosts;
extern int max_hostname_len;
extern int64_t current_time_ns;
extern int64_t start_time;
extern int64_t end_time;
extern int64_t report_interval;

// Stats globals
extern int num_alive, num_unreachable, num_noaddress, num_timeout;
extern int num_pingsent, num_pingreceived, num_othericmprcvd;
extern int64_t max_reply, min_reply, total_replies, sum_replies;

#if defined(__GNUC__) || defined(__clang__)
#define FPING_MAYBE_UNUSED __attribute__((__unused__))
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#define FPING_MAYBE_UNUSED [[maybe_unused]]
#else
#define FPING_MAYBE_UNUSED
#endif

/* this requires variadic macros, part of C99 */
#if (defined(DEBUG) || defined(_DEBUG))
#define dbg_printf(fmt, ...) do { if (dbg_opt.trace_on) { fprintf(stderr, "[%10.5f] ", (double)(current_time_ns / 1000)/1000000); fprintf(stderr, fmt, __VA_ARGS__); } } while (0)
            
#else
#define dbg_printf(fmt, ...)
#endif

#if defined(__GNUC__) || defined(__clang__)
#define FPING_NORETURN __attribute__((__noreturn__))
#define FPING_PRINTF(fmt, args) __attribute__((__format__(__printf__, fmt, args)))
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#define FPING_NORETURN [[noreturn]]
#define FPING_PRINTF(fmt, args)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define FPING_NORETURN _Noreturn
#define FPING_PRINTF(fmt, args)
#else
#define FPING_NORETURN
#define FPING_PRINTF(fmt, args)
#endif

/* fping.c */
int fping_main(int argc, char **argv);
int calc_loop_event_storage_count(int64_t timeout, int64_t perhost_interval, int64_t interval);
ICMP_DECODE_STATUS decode_icmp_ipv4(
    const void *reply_buf,
    size_t reply_buf_len,
    unsigned int flags,
    ICMP_DECODE_RESULT *res);
const char *icmp_error_desc_ipv4(uint8_t icmp_type, uint8_t icmp_code);
#ifdef IPV6
ICMP_DECODE_STATUS decode_icmp_ipv6(
    const void *reply_buf,
    size_t reply_buf_len,
    ICMP_DECODE_RESULT *res);
void format_icmp_error_ipv6(uint8_t icmp_type, uint8_t icmp_code, char *buf, size_t buflen);
#endif
void add_name(char *name);
void add_addr(char *name, char *host, struct sockaddr *ipaddr, socklen_t ipaddr_len);
int send_ping(HOST_ENTRY *h, int index);
FPING_NORETURN void usage(int);
int wait_for_reply(int64_t);
void stats_reset_interval(HOST_ENTRY *h);
void main_loop(void);
void signal_handler(int);
FPING_NORETURN void finish(void);
void ev_enqueue(struct event_queue *queue, struct event *event);
struct event *ev_dequeue(struct event_queue *queue);
int ev_remove(struct event_queue *queue, struct event *event);
void add_cidr(char *);
void add_cidr_ipv4(unsigned long, unsigned long);
void add_range(char *, char *);
void add_addr_range_ipv4(unsigned long, unsigned long);
#ifdef IPV6
uint64_t be_octets_to_uint64(uint8_t*);
void uint64_to_be_octets(uint64_t, uint8_t*);
void add_cidr_ipv6(uint64_t, uint64_t, unsigned long, const char *);
void add_addr_range_ipv6(uint64_t, uint64_t, uint64_t, uint64_t, const char *);
#endif
void print_warning(const char *fmt, ...) FPING_PRINTF(1, 2);
int addr_cmp(struct sockaddr *a, struct sockaddr *b);
void host_add_ping_event(HOST_ENTRY *h, int index, int64_t ev_time);
void host_add_timeout_event(HOST_ENTRY *h, int index, int64_t ev_time);
struct event *host_get_timeout_event(HOST_ENTRY *h, int index);
#ifdef IPV6
void close_unused_sockets(HOST_ENTRY **hosts, int host_count, int *sock4, int *sock6);
#endif
void stats_add(HOST_ENTRY *h, int index, int success, int64_t latency);
void update_current_time(void);
int64_t get_wallclock_ns(int64_t timestamp_ns);
FPING_NORETURN void crash_and_burn( char *message );
FPING_NORETURN void errno_crash_and_burn( char *message );

/* socket.c */
extern char *ping_buffer_ipv4;
extern size_t ping_pkt_size_ipv4;
unsigned short calcsum(unsigned short *buffer, int length);
int  open_ping_socket_ipv4(int *socktype);
void socket_set_outgoing_iface_ipv4(unsigned int ifindex);
void init_ping_buffer_ipv4(size_t ping_data_size);
void socket_set_src_addr_ipv4(int s, struct in_addr *src_addr, int *ident);
int  socket_sendto_ping_ipv4(int s, struct sockaddr *saddr, socklen_t saddr_len, uint16_t icmp_seq, uint16_t icmp_id, uint8_t icmp_proto);
#ifdef IPV6
int  open_ping_socket_ipv6(int *socktype);
void socket_set_outgoing_iface_ipv6(unsigned int ifindex);
void init_ping_buffer_ipv6(size_t ping_data_size);
void socket_set_src_addr_ipv6(int s, struct in6_addr *src_addr, int *ident);
int  socket_sendto_ping_ipv6(int s, struct sockaddr *saddr, socklen_t saddr_len, uint16_t icmp_seq, uint16_t icmp_id);
#endif

#endif
