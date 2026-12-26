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
 *
 * seqmap.c: implementation of a mapping between sequence number and (host, ping_nr)
 *           we can't just use ping_nr*host_count + host_nr, because it can
 *           overflow the 16 bit of the icmp header field. See also:
 *           https://github.com/schweikert/fping/issues/48
 */

#include "config.h"
#include "seqmap.h"
#include "limits.h"
#include "options.h"
#include "fping.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* description of the data structure used:
 *
 * - we assume that no more than SEQMAP_MAXSEQ (65535) pings are sent in
 *   the timeout interval (seqmap_timeout_in_ns)
 * - we store the values in an array with SEQMAP_MAXSEQ elements
 * - current sequence number % SEQMAP_MAXSEQ gives the current index
 * - when entering a value, we check that the current entry is expired
 */

static SEQMAP_VALUE* seqmap_map = NULL;
static unsigned int seqmap_next_id = 0;
static int64_t seqmap_timeout_in_ns;

#define SEQMAP_UNASSIGNED_HOST_NR UINT_MAX

/* Initialize the sequence map table with the given expiration timeout (ns). */
void seqmap_init(int64_t timeout)
{
    seqmap_timeout_in_ns = timeout;
    seqmap_map = calloc(SEQMAP_MAXSEQ, sizeof(SEQMAP_VALUE));
    if (seqmap_map == NULL) {
        /* LCOV_EXCL_START */
        perror("malloc error (can't allocate seqmap_map)");
        exit(4);
        /* LCOV_EXCL_STOP */
    }
}

/*
 * Allocate a sequence number for a host and ping index.
 *
 * Inputs:
 *   host_nr: target host index in table (HOST_ENTRY.i).
 *   ping_count: per-host 0-based ping index.
 *   timestamp: send timestamp in nanoseconds (0 is reserved for unused slots).
 *
 * Returns:
 *   Allocated sequence number in [0, SEQMAP_MAXSEQ - 1].
 *
 * Side effects:
 *   Records the (host_nr, ping_count, timestamp) mapping; writes an error to
 *   stderr and exits if uninitialized or all sequence numbers are unexpired.
 */
unsigned int seqmap_add(unsigned int host_nr, unsigned int ping_count, int64_t timestamp)
{
    unsigned int current_id;
    SEQMAP_VALUE* next_value;

    if (!seqmap_map) {
        /* LCOV_EXCL_START */
        fprintf(stderr, "fping internal error: seqmap not initialized.\n");
        exit(4);
        /* LCOV_EXCL_STOP */
    }

    /* check if expired (note that unused seqmap values will have fields set to
     * 0, so will be seen as expired */
    next_value = &seqmap_map[seqmap_next_id];
    if (next_value->ping_ts != 0 && timestamp - next_value->ping_ts < seqmap_timeout_in_ns) {
        fprintf(stderr, "fping error: not enough sequence numbers available! (expire_timeout=%" PRId64 ", host_nr=%u, ping_count=%u, seqmap_next_id=%u)\n",
            seqmap_timeout_in_ns, host_nr, ping_count, seqmap_next_id);
        exit(4);
    }

    /* store the value */
    next_value->host_nr = host_nr;
    next_value->ping_count = ping_count;
    next_value->replied = 0;
    next_value->ping_ts = timestamp;

    /* increase next id */
    current_id = seqmap_next_id;
    seqmap_next_id = (seqmap_next_id + 1) % SEQMAP_MAXSEQ;

    dbg_printf("seqmap_add(host: %u, index: %u) -> %u\n", host_nr, ping_count, current_id);

    return current_id;
}

/*
 * Update slot id's send timestamp in place to timestamp (nanoseconds),
 * preserving errno. Out-of-range id (>= SEQMAP_MAXSEQ) and timestamp == 0
 * are ignored.
 */
void seqmap_update_timestamp(unsigned int id, int64_t timestamp)
{
    if (id >= SEQMAP_MAXSEQ || timestamp == 0) {
        return;
    }

    seqmap_map[id].ping_ts = timestamp;
}

/*
 * Look up an unexpired sequence map entry by id (at timestamp now in ns),
 * or return NULL if unused, expired, or out of range.
 */
SEQMAP_VALUE* seqmap_fetch(unsigned int id, int64_t now)
{
    SEQMAP_VALUE* value;

    if (id >= SEQMAP_MAXSEQ) {
        return NULL;
    }

    value = &seqmap_map[id];

    /* verify that value is allocated (ping_ts != 0; otherwise an unused
     * zero-initialized slot would look unexpired when now < seqmap_timeout_in_ns)
     * and not expired */
    if (value->ping_ts == 0 || now - value->ping_ts >= seqmap_timeout_in_ns) {
        dbg_printf("seqmap_fetch(%u) -> host: %u, index: %u -> DISCARDED %" PRId64 "\n", id, value->host_nr, value->ping_count,
                now - value->ping_ts);
        return NULL;
    }

    dbg_printf("seqmap_fetch(%u) -> host: %u, index: %u\n", id, value->host_nr, value->ping_count);

    return value;
}
