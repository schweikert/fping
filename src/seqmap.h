#ifndef SEQMAP_H
#define SEQMAP_H

#include <sys/time.h>
#include <stdint.h>

typedef struct seqmap_value
{
    unsigned int    host_nr;
    int             replied;         /* 1 if reply already processed for this seq */
    unsigned int    ping_count;
    int64_t         ping_ts;

} SEQMAP_VALUE;

#define SEQMAP_MAXSEQ 65535

void seqmap_init(int64_t timeout);
unsigned int seqmap_add(unsigned int host_nr, unsigned int ping_count, int64_t now);
void seqmap_update_timestamp(unsigned int id, int64_t timestamp);
SEQMAP_VALUE *seqmap_fetch(unsigned int id, int64_t now);

#endif
