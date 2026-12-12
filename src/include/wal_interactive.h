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

#ifndef PGMONETA_WAL_INTERACTIVE_H
#define PGMONETA_WAL_INTERACTIVE_H

#include <pgmoneta.h>
#include <walfile.h>
#include <art.h>

struct wal_record_ui
{
   char filename[512];
   char rmgr[32];
   uint64_t start_lsn;
   uint64_t end_lsn;
   uint32_t rec_len;
   uint32_t tot_len;
   uint32_t xid;
   char timestamp[64];
   char description[512];
   char hex_data[512];
   bool partial;
   bool verified;
   char verification_status[64];
   struct decoded_xlog_record* record; /* Pointer to actual record */
   bool marked;                        /* For YAML file generation */
};

struct wal_filter_criteria
{
   char rmgr[256];
   uint64_t start_lsn;
   uint64_t end_lsn;
   char xid_csv[256];
   char relation[256];
   bool has_rmgr;
   bool has_start_lsn;
   bool has_end_lsn;
   bool has_xid;
   bool has_relation;
};

/* Headless record model; the caller owns the records, WAL file and LSN index. */
struct wal_interactive_model
{
   struct wal_record_ui* records;
   size_t record_count;
   size_t record_count_unfiltered;
   size_t record_capacity;
   struct walfile* wf;
   struct wal_filter_criteria filters;
   struct art* lsn_art;
};

/* Return an allocated description; the caller frees it. */
char* pgmoneta_wal_record_description(struct decoded_xlog_record* record, uint16_t magic_value);
/* Initialize a placeholder using its reader-supplied LSN and record identity. */
void pgmoneta_wal_init_partial_record(struct wal_record_ui* rec_ui, struct decoded_xlog_record* record, uint64_t segment_lsn);
/* Load/reload records. Return 0 on success, -1 on error. */
int pgmoneta_wal_interactive_load_records(struct wal_interactive_model* state, char* wal_filename);
bool pgmoneta_wal_relation_token_matches(struct wal_record_ui* rec, const char* token);
bool pgmoneta_wal_filters_active(struct wal_interactive_model* state);
void pgmoneta_wal_apply_filters(struct wal_interactive_model* state);
int pgmoneta_wal_interactive_verify(struct wal_interactive_model* state);

#endif
