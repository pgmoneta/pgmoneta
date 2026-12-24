/*
 * Copyright (C) 2026 The pgmoneta community
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this list
 * of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice, this
 * list of conditions and the following disclaimer in the documentation and/or other
 * materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors may
 * be used to endorse or promote products derived from this software without specific
 * prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR
 * TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/* walbridge downstream replication server (PostgreSQL physical walsender) */
#ifndef PGMONETA_WALBRIDGE_WAL_SENDER_H
#define PGMONETA_WALBRIDGE_WAL_SENDER_H

#include <stdbool.h>
#include <stdint.h>

struct lsn_map;

int
pgmoneta_walbridge_run_sender(int srv, char* downstream_dir, char* map_path);

/* A standby acknowledgement can advance retention only after this sender has
 * emitted the acknowledged downstream byte range on the current connection. */
bool
pgmoneta_wal_sender_accepts_flush_lsn(uint64_t flush_lsn, uint64_t sent_lsn);

/* How long a segment may stay unsealed or absent once a later one exists */
#define WALBRIDGE_UP_SEAL_GRACE_USEC (10LL * 1000000LL)

/* Re-read a .partial at least this often even if the WAL client's write position looks unchanged */
#define WALBRIDGE_UP_REPARSE_USEC (1000000LL)

struct walbridge_up_seg
{
   uint64_t segno;
   bool active;     /**< .partial */
   bool unreadable; /**< Only archived in a form the sender cannot read */
};

/* Segments are served strictly in order: no later segment is fed before segno is sealed */
struct walbridge_up_progress
{
   uint64_t segno;
   uint64_t fed_lsn; /**< Upstream LSN of the last record fed */
   int64_t blocked_since;
   bool origin; /**< No LSN map yet: start at the oldest archived segment */
};

enum walbridge_up_action {
   WALBRIDGE_UP_WAIT = 0,
   WALBRIDGE_UP_PARSE,
   WALBRIDGE_UP_MISSING,
   WALBRIDGE_UP_STALE,
};

/**
 * Decide what to do with the segment being served.
 * @param segs The segments, sorted ascending, one entry each
 * @param count The number of segments
 * @param progress The progress, updated
 * @param now The current time in microseconds
 * @param grace How long a segment may block a later one
 * @return The action
 */
enum walbridge_up_action
pgmoneta_walbridge_up_next(struct walbridge_up_seg* segs, int count,
                           struct walbridge_up_progress* progress, int64_t now, int64_t grace);

/**
 * Move to the next segment once progress->segno is sealed and fully fed.
 * @param progress The progress
 */
void
pgmoneta_walbridge_up_sealed(struct walbridge_up_progress* progress);

#endif
