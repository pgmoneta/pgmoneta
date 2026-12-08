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

/** A record or continuation row displayed in the interactive WAL viewer. */
struct wal_record_ui
{
   char filename[512];                 /**< Source segment filename. */
   char rmgr[32];                      /**< Resource manager name. */
   uint64_t start_lsn;                 /**< Start LSN displayed for this row. */
   uint64_t end_lsn;                   /**< End LSN displayed for this row. */
   uint32_t rec_len;                   /**< Record size excluding full-page images. */
   uint32_t tot_len;                   /**< Total record size in bytes. */
   uint32_t xid;                       /**< Transaction ID. */
   char timestamp[64];                 /**< Formatted transaction timestamp. */
   char description[512];              /**< Human-readable record or continuation description. */
   char hex_data[512];                 /**< Hex preview of the record data. */
   bool partial;                       /**< Whether the row describes a continuation. */
   bool verified;                      /**< Whether verification succeeded. */
   char verification_status[64];       /**< Formatted verification status. */
   struct decoded_xlog_record* record; /**< Borrowed decoded record, or NULL for a trailing row. */
   bool marked;                        /**< Whether the row is selected for YAML output. */
};

/** Filters applied to rows in the interactive WAL viewer. */
struct wal_filter_criteria
{
   char rmgr[256];     /**< Resource manager filter. */
   uint64_t start_lsn; /**< Lower LSN bound. */
   uint64_t end_lsn;   /**< Upper LSN bound. */
   char xid_csv[256];  /**< Comma-separated transaction IDs. */
   char relation[256]; /**< Relation filter. */
   bool has_rmgr;      /**< Whether the resource manager filter is set. */
   bool has_start_lsn; /**< Whether the lower LSN bound is set. */
   bool has_end_lsn;   /**< Whether the upper LSN bound is set. */
   bool has_xid;       /**< Whether the transaction ID filter is set. */
   bool has_relation;  /**< Whether the relation filter is set. */
};

/** WAL viewer state. The caller owns the rows, WAL file, and LSN index. */
struct wal_interactive_model
{
   struct wal_record_ui* records;      /**< Rows in the current view. */
   size_t record_count;                /**< Number of visible rows. */
   size_t record_count_unfiltered;     /**< Number of rows before filtering. */
   size_t record_capacity;             /**< Allocated row capacity. */
   struct walfile* wf;                 /**< WAL file backing the rows. */
   struct wal_filter_criteria filters; /**< Current filter criteria. */
   struct art* lsn_art;                /**< Index of rows by LSN. */
};

/**
 * Describe a WAL record.
 * @param record The decoded record.
 * @param magic_value The WAL format magic value.
 * @return An allocated description to be freed by the caller, or NULL on failure.
 */
char* pgmoneta_wal_record_description(struct decoded_xlog_record* record, uint16_t magic_value);

/**
 * Initialize an interactive continuation row.
 * @param rec_ui The row to populate.
 * @param record The leading continuation placeholder, or NULL for a trailing row.
 * @param lsn The segment start for a leading row or the record start for a trailing row.
 */
void pgmoneta_wal_init_partial_record(struct wal_record_ui* rec_ui, struct decoded_xlog_record* record, uint64_t lsn);

/**
 * Load or reload WAL records into the viewer model.
 * @param state The viewer model.
 * @param wal_filename The path to the WAL segment.
 * @return 0 on success, or -1 on error.
 */
int pgmoneta_wal_interactive_load_records(struct wal_interactive_model* state, char* wal_filename);

/**
 * Check whether a record matches a relation filter token.
 * @param rec The viewer row.
 * @param token The relation filter token.
 * @return Whether the token matches the record.
 */
bool pgmoneta_wal_relation_token_matches(struct wal_record_ui* rec, const char* token);

/**
 * Check whether any viewer filter is set.
 * @param state The viewer model.
 * @return Whether at least one filter is active.
 */
bool pgmoneta_wal_filters_active(struct wal_interactive_model* state);

/**
 * Apply the current filters to the viewer rows and rebuild the LSN index.
 * @param state The viewer model.
 */
void pgmoneta_wal_apply_filters(struct wal_interactive_model* state);

/**
 * Update verification status for complete records.
 * @param state The viewer model.
 * @return 0 on success.
 */
int pgmoneta_wal_interactive_verify(struct wal_interactive_model* state);

#endif
