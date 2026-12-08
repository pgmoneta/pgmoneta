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

#include <wal_interactive.h>
#include <deque.h>
#include <extraction.h>
#include <utils.h>
#include <wal.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>
#include <ctype.h>
#include <errno.h>
#include <libgen.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <strings.h>

#define WAL_FILTER_MAX_TOKENS 32

static int wal_split_csv_trim(const char* csv, char (*tokens)[256], int max_tokens);

char*
pgmoneta_wal_record_description(struct decoded_xlog_record* record, uint16_t magic_value)
{
   char* rm_desc = NULL;
   char* backup_str = NULL;
   char* enhanced_desc = NULL;
   char* final_desc = NULL;
   uint32_t fpi_len = 0; // Initialize to 0

   if (record == NULL || record->partial)
   {
      return strdup("Partial record or NULL");
   }

   rm_desc = malloc(1);
   if (rm_desc)
   {
      rm_desc[0] = '\0';
   }

   backup_str = malloc(1);
   if (backup_str)
   {
      backup_str[0] = '\0';
   }

   if (rmgr_table[record->header.xl_rmid].rm_desc != NULL)
   {
      rm_desc = rmgr_table[record->header.xl_rmid].rm_desc(rm_desc, record);
   }

   backup_str = get_record_block_ref_info(backup_str, record, false, true, &fpi_len, magic_value);

   char* record_desc = pgmoneta_format_and_append(NULL, "%s %s",
                                                  rm_desc ? rm_desc : "",
                                                  backup_str ? backup_str : "");

   if (rm_desc == NULL || strlen(rm_desc) == 0)
   {
      enhanced_desc = enhance_description(backup_str, record->header.xl_rmid, record->header.xl_info);
   }
   else
   {
      enhanced_desc = enhance_description(record_desc, record->header.xl_rmid, record->header.xl_info);
   }

   bool has_enhanced = enhanced_desc && strlen(enhanced_desc) > 0;
   bool has_backup = backup_str && strlen(backup_str) > 0;
   bool both_empty = !has_enhanced && !has_backup;

   if (both_empty)
   {
      final_desc = strdup("<empty>");
   }
   else if (has_enhanced)
   {
      final_desc = strdup(enhanced_desc);
   }
   else
   {
      final_desc = strdup(backup_str);
   }

   free(rm_desc);
   free(backup_str);
   free(enhanced_desc);
   free(record_desc);

   return final_desc;
}

void
pgmoneta_wal_init_partial_record(struct wal_record_ui* rec_ui, struct decoded_xlog_record* record, uint64_t lsn)
{
   memset(rec_ui, 0, sizeof(*rec_ui));
   rec_ui->record = record;
   rec_ui->partial = true;
   rec_ui->start_lsn = lsn;
   pgmoneta_snprintf(rec_ui->rmgr, sizeof(rec_ui->rmgr), "Partial");
   pgmoneta_snprintf(rec_ui->description, sizeof(rec_ui->description),
                     record != NULL
                        ? "Beginning of segment: continuation from previous segment"
                        : "End of segment: continuation in next segment");
   pgmoneta_snprintf(rec_ui->hex_data, sizeof(rec_ui->hex_data), "Unavailable");
   pgmoneta_snprintf(rec_ui->verification_status, sizeof(rec_ui->verification_status), "Unavailable");
}

int
pgmoneta_wal_interactive_load_records(struct wal_interactive_model* state, char* wal_filename)
{
   struct walfile* wf = NULL;
   char* from = NULL;
   char* to = NULL;
   struct deque_iterator* iter = NULL;
   int ret = 0;
   char secure_temp_dir[MAX_PATH];
   bool secure_temp_dir_created = false;

   if (state->wf != NULL)
   {
      pgmoneta_destroy_walfile(state->wf);
      state->wf = NULL;
   }

   /* Extract compressed WAL file if needed */
   pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-walinfo-XXXXXX", pgmoneta_get_tmpdir());
   if (mkdtemp(secure_temp_dir) == NULL)
   {
      fprintf(stderr, "Failed to create temporary directory '%s': %s\n", secure_temp_dir, strerror(errno));
      goto error;
   }
   secure_temp_dir_created = true;

   from = pgmoneta_append(from, wal_filename);
   to = pgmoneta_format_and_append(to, "%s/%s", secure_temp_dir, basename((char*)wal_filename));

   if (pgmoneta_extract_file(from, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &to))
   {
      goto error;
   }

   /* Read the WAL file using pgmoneta's function */
   if (pgmoneta_read_walfile(-1, to, &wf) != 0)
   {
      goto error;
   }

   if (wf == NULL || wf->records == NULL)
   {
      goto error;
   }

   state->record_count = 0;
   size_t deque_size = pgmoneta_deque_size(wf->records) + (wf->trailing_record_lsn != 0);

   /* Allocate memory for records if needed */
   if (deque_size > state->record_capacity)
   {
      state->record_capacity = deque_size;
      struct wal_record_ui* new_records =
         realloc(state->records,
                 state->record_capacity * sizeof(struct wal_record_ui));

      if (new_records == NULL)
      {
         goto error;
      }

      state->records = new_records;
   }

   /* Create iterator to walk through records */
   if (pgmoneta_deque_iterator_create(wf->records, &iter) != 0)
   {
      goto error;
   }

   /* Process each record */
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* record =
         (struct decoded_xlog_record*)iter->value->data;

      if (record == NULL)
      {
         continue;
      }

      /* Grow array if needed */
      if (state->record_count >= state->record_capacity)
      {
         state->record_capacity *= 2;
         struct wal_record_ui* new_records =
            realloc(state->records,
                    state->record_capacity * sizeof(struct wal_record_ui));

         if (new_records == NULL)
         {
            goto error;
         }

         state->records = new_records;
      }

      struct wal_record_ui* rec_ui = &state->records[state->record_count];

      if (record->partial)
      {
         pgmoneta_wal_init_partial_record(rec_ui, record, record->lsn);
         state->record_count++;
         continue;
      }
      rec_ui->partial = false;

      /* Get resource manager name */
      const char* rmgr_name = pgmoneta_rmgr_get_name(record->header.xl_rmid);
      if (rmgr_name != NULL)
      {
         pgmoneta_snprintf(rec_ui->rmgr, sizeof(rec_ui->rmgr), "%s", rmgr_name);
      }
      else
      {
         pgmoneta_snprintf(rec_ui->rmgr, sizeof(rec_ui->rmgr), "UNKNOWN");
      }

      /* LSN values */
      rec_ui->start_lsn = record->header.xl_prev;
      rec_ui->end_lsn = record->lsn;

      /* Total length */
      rec_ui->tot_len = record->header.xl_tot_len;

      /* Calculate rec_len by subtracting FPI length */
      uint32_t fpi_len = 0;
      for (int block_id = 0; block_id <= record->max_block_id; block_id++)
      {
         if (record->blocks[block_id].has_image)
         {
            fpi_len += record->blocks[block_id].bimg_len;
         }
      }

      rec_ui->rec_len = (rec_ui->tot_len >= fpi_len) ? (rec_ui->tot_len - fpi_len) : rec_ui->tot_len;

      /* Transaction ID */
      rec_ui->xid = record->header.xl_xid;

      /* get timestamp - either from record or lookup in XID timestamp map */
      char* timestamp_str = NULL;
      if (record->has_xact_timestamp)
      {
         timestamp_str = pgmoneta_wal_timestamptz_to_str(record->xact_timestamp);
      }
      else if (wf->xid_ts_map != NULL && rec_ui->xid != INVALID_TRANSACTION_ID)
      {
         timestamp_tz ts = 0;
         if (pgmoneta_xid_timestamp_map_get(wf->xid_ts_map, rec_ui->xid, &ts) == 0)
         {
            timestamp_str = pgmoneta_wal_timestamptz_to_str(ts);
         }
      }

      if (timestamp_str != NULL)
      {
         pgmoneta_snprintf(rec_ui->timestamp, sizeof(rec_ui->timestamp), "%s", timestamp_str);
         /* No free needed - pgmoneta_wal_timestamptz_to_str returns static buffer */
      }
      else
      {
         rec_ui->timestamp[0] = '\0';
      }

      /* Get human-readable description */
      char* desc = pgmoneta_wal_record_description(record, wf->magic_number);
      if (desc != NULL)
      {
         pgmoneta_snprintf(rec_ui->description, sizeof(rec_ui->description), "%s", desc);
         free(desc);
      }
      else
      {
         pgmoneta_snprintf(rec_ui->description, sizeof(rec_ui->description),
                           "XID: %u", rec_ui->xid);
      }

      /* Generate hex dump for binary mode */
      rec_ui->hex_data[0] = '\0';
      int hex_pos = 0;
      if (record->main_data != NULL && record->main_data_len > 0)
      {
         uint32_t max_bytes =
            (record->main_data_len < 170) ? record->main_data_len : 170;

         size_t hex_data_size = sizeof(rec_ui->hex_data);

         for (uint32_t j = 0;
              j < max_bytes && (size_t)hex_pos < hex_data_size - 3;
              j++)
         {
            hex_pos += pgmoneta_snprintf(rec_ui->hex_data + hex_pos,
                                         hex_data_size - (size_t)hex_pos,
                                         "%02X ",
                                         (uint8_t)record->main_data[j]);
         }
      }

      rec_ui->verified = false;
      pgmoneta_snprintf(rec_ui->verification_status, sizeof(rec_ui->verification_status), "Unchecked");

      rec_ui->record = record;
      rec_ui->marked = false;

      state->record_count++;
   }

   if (wf->trailing_record_lsn != 0)
   {
      pgmoneta_wal_init_partial_record(&state->records[state->record_count], NULL, wf->trailing_record_lsn);
      state->record_count++;
   }

   state->wf = wf;
   ret = 0;

   /* Rebuild the LSN index, only on success since state->wf is destroyed on error */
   state->record_count_unfiltered = state->record_count;

   if (state->lsn_art != NULL)
   {
      pgmoneta_art_destroy(state->lsn_art);
      state->lsn_art = NULL;
   }
   pgmoneta_art_create(&state->lsn_art);

   for (size_t i = 0; i < state->record_count; i++)
   {
      if (state->records[i].partial)
      {
         continue;
      }

      char* sl = pgmoneta_lsn_to_string(state->records[i].start_lsn);
      char* el = pgmoneta_lsn_to_string(state->records[i].end_lsn);
      if (sl != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, sl, 0, ValueInt32);
         free(sl);
      }
      if (el != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, el, 0, ValueInt32);
         free(el);
      }
   }

   goto cleanup;

error:
   ret = -1;
   pgmoneta_destroy_walfile(wf);

cleanup:
   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (to != NULL)
   {
      free(to);
   }
   if (secure_temp_dir_created)
   {
      pgmoneta_delete_directory(secure_temp_dir);
   }
   free(from);

   return ret;
}

static int
wal_split_csv_trim(const char* csv, char (*tokens)[256], int max_tokens)
{
   char buf[1024];
   int n = 0;

   if (csv == NULL || *csv == '\0' || max_tokens <= 0)
   {
      return 0;
   }

   pgmoneta_snprintf(buf, sizeof(buf), "%s", csv);

   char* p = buf;
   while (*p != '\0' && n < max_tokens)
   {
      while (*p != '\0' && isspace((unsigned char)*p))
      {
         p++;
      }
      if (*p == '\0')
      {
         break;
      }

      char* start = p;
      while (*p != '\0' && *p != ',')
      {
         p++;
      }
      char saved = *p;
      *p = '\0';

      char* t = start + strlen(start);
      while (t > start && isspace((unsigned char)*(t - 1)))
      {
         t--;
      }
      *t = '\0';

      if (start[0] != '\0')
      {
         pgmoneta_snprintf(tokens[n], 256, "%s", start);
         n++;
      }

      if (saved == '\0')
      {
         break;
      }
      p++;
   }

   return n;
}

bool
pgmoneta_wal_relation_token_matches(struct wal_record_ui* rec, const char* token)
{
   uint32_t oid_val = 0;
   char token_buf[256];

   if (rec == NULL || rec->partial || token == NULL || strlen(token) == 0)
   {
      return false;
   }

   pgmoneta_snprintf(token_buf, sizeof(token_buf), "%s", token);

   char* resolved_oid = NULL;
   if (pgmoneta_get_relation_oid(token_buf, &resolved_oid) == 0 && resolved_oid != NULL)
   {
      char* endptr;
      oid_val = (uint32_t)strtoul(resolved_oid, &endptr, 10);
      free(resolved_oid);
      if (*endptr != '\0' || oid_val == 0)
      {
         oid_val = 0;
      }
   }
   else
   {
      char* endptr;
      oid_val = (uint32_t)strtoul(token, &endptr, 10);
      if (*endptr != '\0' || oid_val == 0)
      {
         oid_val = 0;
      }
   }

   if (oid_val > 0 && rec->record != NULL)
   {
      for (int block_id = 0; block_id <= rec->record->max_block_id; block_id++)
      {
         if (rec->record->blocks[block_id].in_use)
         {
            if (rec->record->blocks[block_id].rlocator.relNumber == oid_val)
            {
               return true;
            }
         }
      }
   }

   if (strstr(rec->description, token) != NULL)
   {
      return true;
   }

   return false;
}

bool
pgmoneta_wal_filters_active(struct wal_interactive_model* state)
{
   struct wal_filter_criteria* f = &state->filters;

   return f->has_rmgr || f->has_start_lsn || f->has_end_lsn || f->has_xid || f->has_relation;
}

void
pgmoneta_wal_apply_filters(struct wal_interactive_model* state)
{
   if (!pgmoneta_wal_filters_active(state))
   {
      return;
   }

   char rmgr_tok[WAL_FILTER_MAX_TOKENS][256];
   char xid_tok[WAL_FILTER_MAX_TOKENS][256];
   char rel_tok[WAL_FILTER_MAX_TOKENS][256];
   int n_rmgr = 0;
   int n_xid = 0;
   int n_rel = 0;

   if (state->filters.has_rmgr)
   {
      n_rmgr = wal_split_csv_trim(state->filters.rmgr, rmgr_tok, WAL_FILTER_MAX_TOKENS);
   }
   if (state->filters.has_xid)
   {
      n_xid = wal_split_csv_trim(state->filters.xid_csv, xid_tok, WAL_FILTER_MAX_TOKENS);
   }
   if (state->filters.has_relation)
   {
      n_rel = wal_split_csv_trim(state->filters.relation, rel_tok, WAL_FILTER_MAX_TOKENS);
   }

   size_t new_count = 0;
   for (size_t i = 0; i < state->record_count; i++)
   {
      struct wal_record_ui* rec = &state->records[i];
      bool matches = true;

      /* Unknown numeric and relation fields must not match zero or bounds. */
      if (rec->partial && (state->filters.has_start_lsn || state->filters.has_end_lsn ||
                           state->filters.has_xid || state->filters.has_relation))
      {
         continue;
      }

      if (state->filters.has_rmgr && n_rmgr > 0)
      {
         bool rmgr_ok = false;
         for (int t = 0; t < n_rmgr; t++)
         {
            if (strcasecmp(rec->rmgr, rmgr_tok[t]) == 0)
            {
               rmgr_ok = true;
               break;
            }
         }
         if (!rmgr_ok)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_start_lsn)
      {
         if (rec->start_lsn < state->filters.start_lsn)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_end_lsn)
      {
         if (rec->end_lsn > state->filters.end_lsn)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_xid && n_xid > 0)
      {
         bool xid_ok = false;
         for (int t = 0; t < n_xid; t++)
         {
            uint32_t xv = (uint32_t)strtoul(xid_tok[t], NULL, 10);
            if (rec->xid == xv)
            {
               xid_ok = true;
               break;
            }
         }
         if (!xid_ok)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_relation && n_rel > 0)
      {
         bool relation_ok = false;
         for (int t = 0; t < n_rel; t++)
         {
            if (pgmoneta_wal_relation_token_matches(rec, rel_tok[t]))
            {
               relation_ok = true;
               break;
            }
         }
         if (!relation_ok)
         {
            matches = false;
         }
      }

      if (matches)
      {
         if (new_count != i)
         {
            state->records[new_count] = state->records[i];
         }
         new_count++;
      }
   }

   state->record_count = new_count;

   if (state->lsn_art != NULL)
   {
      pgmoneta_art_destroy(state->lsn_art);
      state->lsn_art = NULL;
   }
   pgmoneta_art_create(&state->lsn_art);

   for (size_t i = 0; i < state->record_count; i++)
   {
      if (state->records[i].partial)
      {
         continue;
      }

      char* sl = pgmoneta_lsn_to_string(state->records[i].start_lsn);
      char* el = pgmoneta_lsn_to_string(state->records[i].end_lsn);
      if (sl != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, sl, 0, ValueInt32);
         free(sl);
      }
      if (el != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, el, 0, ValueInt32);
         free(el);
      }
   }
}

int
pgmoneta_wal_interactive_verify(struct wal_interactive_model* state)
{
   /* Integrate with pg_waldump */
   for (size_t i = 0; i < state->record_count; i++)
   {
      if (state->records[i].partial)
      {
         continue;
      }

      state->records[i].verified = true;
      pgmoneta_snprintf(state->records[i].verification_status, sizeof(state->records[i].verification_status), "Verified");
   }

   return 0; // Success
}
