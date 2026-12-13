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

#include <pgmoneta.h>
#include <brt.h>
#include <deque.h>
#include <extraction.h>
#include <files.h>
#include <logging.h>
#include <server.h>
#include <utils.h>
#include <wal.h>
#include <walfile.h>
#include <walfile/wal_reader.h>
#include <walfile/wal_summary.h>

#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#define WAL_SUMMARY_WAIT_TIMEOUT_MS 60000
#define WAL_SUMMARY_WAIT_POLL_NS    50000000L

static char* summary_file_name(uint64_t s_lsn, uint64_t e_lsn);
static void cleanup_partial_record(void);
static int summarize_walfile(int srv, char* path, uint64_t start_lsn, uint64_t end_lsn, block_ref_table* brt);
static int summarize_walfiles(int srv, char* dir_path, uint64_t start_lsn, uint64_t end_lsn, block_ref_table* brt);
static int check_wal_segments(struct deque* files, uint64_t start_lsn, uint64_t end_lsn, int wal_size);
static char* get_wal_file_name(char* dir_path, char* file);

static void
cleanup_partial_record(void)
{
   if (partial_record == NULL)
   {
      return;
   }

   if (partial_record->xlog_record != NULL)
   {
      free(partial_record->xlog_record);
   }
   if (partial_record->data_buffer != NULL)
   {
      free(partial_record->data_buffer);
   }
   free(partial_record);
   partial_record = NULL;
}

/**
 * Handles summarization of arbitary range in a timeline only
 * (It is the job of upper layers to keep the timeline intact)
 *
 * Assumptions this function makes:
 * - The WAL records from start_lsn to end_lsn is present in WAL archive
 * - wal_level is greater than WAL_LEVEL_MINIMAL
 * - start_lsn and end_lsn are always the starting of a WAL record and not the middle of WAL record
 */
int
pgmoneta_summarize_wal(int srv, char* dir, uint64_t start_lsn, uint64_t end_lsn, block_ref_table** b)
{
   char* wal_dir = NULL;
   block_ref_table* brt = NULL;
   int ret = 0;

   /**
    * Iterate through the wal directory and check against start_lsn and end_lsn
    */
   if (dir == NULL)
   {
      wal_dir = pgmoneta_get_server_wal(srv);
   }
   else
   {
      wal_dir = pgmoneta_append(wal_dir, dir);
   }
   pgmoneta_log_debug("pgmoneta_summarize_wal: %s is the corresponding wal directory", wal_dir);
   if (!pgmoneta_is_directory(wal_dir))
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: %s is not a directory", wal_dir);
      goto error;
   }

   if (pgmoneta_brt_create_empty(&brt))
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: failed to create an empty block reference table");
      goto error;
   }

   cleanup_partial_record();
   partial_record = calloc(1, sizeof(struct partial_xlog_record));
   if (partial_record == NULL)
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: failed to allocate the partial record");
      goto error;
   }
   /* Look upon the WAL archive directory and summarize the WAL records in the range [start_lsn, end_lsn) */
   if (summarize_walfiles(srv, wal_dir, start_lsn, end_lsn, brt))
   {
      pgmoneta_log_error("Error while reading/describing WAL directory");
      goto error;
   }

   *b = brt;
   brt = NULL;
   goto cleanup;

error:
   ret = 1;

cleanup:
   cleanup_partial_record();
   free(wal_dir);
   pgmoneta_brt_destroy(brt);
   return ret;
}

int
pgmoneta_wal_summary_save(int srv, uint64_t s_lsn, uint64_t e_lsn, block_ref_table* brt)
{
   char* summary_dir = NULL;
   char* summary_filename = NULL;

   char tmp_file[MAX_PATH] = {0};
   char file[MAX_PATH] = {0};

   summary_dir = pgmoneta_get_server_summary(srv);
   if (!pgmoneta_ends_with(summary_dir, "/"))
   {
      summary_dir = pgmoneta_append_char(summary_dir, '/');
   }
   pgmoneta_log_debug("summary dir: %s", summary_dir);
   /* Assuming the directory is created beforehand, just check */
   if (!pgmoneta_is_directory(summary_dir))
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: %s is not a directory", summary_dir);
      goto error;
   }

   summary_filename = summary_file_name(s_lsn, e_lsn);

   if (pgmoneta_ends_with(summary_dir, "/"))
   {
      pgmoneta_snprintf(tmp_file, sizeof(tmp_file), "%s%s.partial", summary_dir, summary_filename);
      pgmoneta_snprintf(file, sizeof(file), "%s%s", summary_dir, summary_filename);
   }
   else
   {
      pgmoneta_snprintf(tmp_file, sizeof(tmp_file), "%s/%s.partial", summary_dir, summary_filename);
      pgmoneta_snprintf(file, sizeof(file), "%s/%s", summary_dir, summary_filename);
   }

   if (pgmoneta_brt_write(brt, tmp_file))
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: unable to generate summary for [%X/%X, %X/%X)", LSN_FORMAT_ARGS(s_lsn), LSN_FORMAT_ARGS(e_lsn));
      goto error;
   }

   if (rename(tmp_file, file) != 0)
   {
      pgmoneta_log_error("pgmoneta_summarize_wal: could not rename file %s to %s", tmp_file, file);
      goto error;
   }

   free(summary_dir);
   free(summary_filename);
   return 0;

error:
   free(summary_dir);
   free(summary_filename);
   return 1;
}

static char*
summary_file_name(uint64_t s_lsn, uint64_t e_lsn)
{
   char hex[128];
   char* f = NULL;
   memset(&hex[0], 0, sizeof(hex));
   pgmoneta_snprintf(&hex[0], sizeof(hex), "%08X%08X%08X%08X", (uint32_t)(s_lsn >> 32), (uint32_t)s_lsn, (uint32_t)(e_lsn >> 32), (uint32_t)e_lsn);
   f = pgmoneta_append(f, hex);
   return f;
}

static int
summarize_walfile(int srv, char* path, uint64_t start_lsn, uint64_t end_lsn, block_ref_table* brt)
{
   struct walfile* wf = NULL;
   struct deque_iterator* record_iterator = NULL;
   struct decoded_xlog_record* record = NULL;
   char* from = NULL;
   char* to = NULL;
   int ret = 0;
   char secure_temp_dir[MAX_PATH];
   bool secure_temp_dir_created = false;

   from = pgmoneta_append(from, path);

   pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-wal-summary-XXXXXX", pgmoneta_get_tmpdir());
   if (mkdtemp(secure_temp_dir) == NULL)
   {
      pgmoneta_log_error("Failed to create secure temporary directory: %s", strerror(errno));
      goto error;
   }
   secure_temp_dir_created = true;

   to = pgmoneta_format_and_append(to, "%s/%s", secure_temp_dir, basename(path));

   if (pgmoneta_extract_file(from, 0, true, NULL, &to))
   {
      pgmoneta_log_error("Failed to extract WAL file from %s to %s", from, to);
      goto error;
   }

   /* Read and Parse the WAL records of this WAL file */
   if (pgmoneta_read_walfile(srv, to, &wf))
   {
      pgmoneta_log_error("Failed to read WAL file at %s", path);
      goto error;
   }

   if (pgmoneta_deque_iterator_create(wf->records, &record_iterator))
   {
      pgmoneta_log_error("Failed to create deque iterator");
      goto error;
   }

   /* Iterate each record */
   while (pgmoneta_deque_iterator_next(record_iterator))
   {
      record = (struct decoded_xlog_record*)record_iterator->value->data;
      if (pgmoneta_wal_record_summary(record, start_lsn, end_lsn, brt))
      {
         pgmoneta_log_error("Failed to summarize the WAL record at %s", pgmoneta_lsn_to_string(record->lsn));
         goto error;
      }
   }

   goto cleanup;

error:
   ret = 1;

cleanup:
   free(from);
   pgmoneta_deque_iterator_destroy(record_iterator);
   pgmoneta_destroy_walfile(wf);

   if (to != NULL)
   {
      free(to);
   }

   if (secure_temp_dir_created)
   {
      pgmoneta_delete_directory(secure_temp_dir);
   }

   return ret;
}

int
pgmoneta_wal_summary_wait(int srv, uint64_t target_lsn, int timeout_ms)
{
   struct main_configuration* config;
   struct timespec start_t;
   struct timespec now_t;
   int64_t elapsed_ms;
   pid_t wal_pid;
   uint64_t current_lsn;

   config = (struct main_configuration*)shmem;
   /* Only wait when an active WAL receiver is attached to this shared configuration */
   if (config == NULL || target_lsn == 0 || config->common.servers[srv].wal_streaming <= 0)
   {
      return 0;
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   while (true)
   {
      current_lsn = (uint64_t)atomic_load(&config->common.servers[srv].wal_lsn);
      if (current_lsn >= target_lsn)
      {
         return 0;
      }

      if (!config->running)
      {
         pgmoneta_log_error("WAL summary: aborting wait for server %s due to shutdown (target %X/%X, current %X/%X)",
                            config->common.servers[srv].name,
                            LSN_FORMAT_ARGS(target_lsn),
                            LSN_FORMAT_ARGS(current_lsn));
         return 1;
      }

      wal_pid = config->common.servers[srv].wal_streaming;
      if (!pgmoneta_server_is_online(srv) || wal_pid <= 0 || (kill(wal_pid, 0) == -1 && errno == ESRCH))
      {
         pgmoneta_log_error("WAL summary: WAL streaming is not running for server %s while waiting for LSN %X/%X (current %X/%X)",
                            config->common.servers[srv].name,
                            LSN_FORMAT_ARGS(target_lsn),
                            LSN_FORMAT_ARGS(current_lsn));
         return 1;
      }

#ifdef HAVE_FREEBSD
      clock_gettime(CLOCK_MONOTONIC_FAST, &now_t);
#else
      clock_gettime(CLOCK_MONOTONIC_RAW, &now_t);
#endif
      elapsed_ms = (int64_t)(now_t.tv_sec - start_t.tv_sec) * 1000LL +
                   (int64_t)(now_t.tv_nsec - start_t.tv_nsec) / 1000000LL;
      if (timeout_ms <= 0 || elapsed_ms >= timeout_ms)
      {
         pgmoneta_log_error("WAL summary: timed out waiting for WAL receiver on server %s to flush LSN %X/%X (current %X/%X)",
                            config->common.servers[srv].name,
                            LSN_FORMAT_ARGS(target_lsn),
                            LSN_FORMAT_ARGS(current_lsn));
         return 1;
      }

      SLEEP(WAL_SUMMARY_WAIT_POLL_NS);
   }
}

static int
summarize_walfiles(int srv, char* dir_path, uint64_t start_lsn, uint64_t end_lsn, block_ref_table* brt)
{
   struct deque* files = NULL;
   struct deque_iterator* file_iterator = NULL;
   char* file_path = NULL;
   char* dlog = NULL;
   int retry_count = 0;
   bool active = false;
   int ret = 0;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (end_lsn > start_lsn && pgmoneta_wal_summary_wait(srv, end_lsn, WAL_SUMMARY_WAIT_TIMEOUT_MS))
   {
      goto error;
   }

   file_path = malloc(MAX_PATH);
   if (file_path == NULL)
   {
      pgmoneta_log_error("WAL summary: failed to allocate file_path buffer");
      goto error;
   }

retry1:
   if (atomic_compare_exchange_strong(&config->common.servers[srv].wal_repository, &active, true))
   {
      if (pgmoneta_get_wal_files(dir_path, &files))
      {
         atomic_store(&config->common.servers[srv].wal_repository, false);
         goto error;
      }
      atomic_store(&config->common.servers[srv].wal_repository, false);
   }
   else
   {
      pgmoneta_log_debug("WAL: Did not get WAL repository lock for server %s - retrying", config->common.servers[srv].name);
      retry_count++;
      active = false;

      if (retry_count < 10)
      {
         SLEEP_AND_GOTO(500000000L, retry1);
      }
      else
      {
         pgmoneta_log_error("WAL: Did not get WAL repository lock for server %s", config->common.servers[srv].name);
         goto error;
      }
   }

   dlog = pgmoneta_deque_to_string(files, FORMAT_TEXT, NULL, 0);
   pgmoneta_log_debug("WAL files: %s", dlog);

   if (check_wal_segments(files, start_lsn, end_lsn, config->common.servers[srv].wal_size))
   {
      goto error;
   }

   if (pgmoneta_deque_iterator_create(files, &file_iterator))
   {
      pgmoneta_log_error("WAL summary: failed to create file deque iterator");
      goto error;
   }
   while (pgmoneta_deque_iterator_next(file_iterator))
   {
      char* file = (char*)file_iterator->value->data;
      char* fn = NULL;
      xlog_seg_no seg_no = 0;
      uint64_t seg_start_lsn = 0;
      int wal_size = config->common.servers[srv].wal_size;

      /* Check if file is beyond end_lsn - skip if so */
      if (pgmoneta_validate_wal_filename(file, NULL, &seg_no, wal_size) == 0)
      {
         XLOG_SEG_NO_OFFEST_TO_REC_PTR(seg_no, 0, wal_size, seg_start_lsn);
         if (seg_start_lsn > end_lsn)
         {
            pgmoneta_log_debug("WAL summary: skipping %s (segment starts at %" PRIX64 ", beyond end_lsn %" PRIX64 ")",
                               file, seg_start_lsn, end_lsn);
            continue;
         }
      }

      fn = get_wal_file_name(dir_path, file);

      /* File needed but not available - error out */
      if (fn == NULL)
      {
         pgmoneta_log_error("WAL summary: %s not available after waiting", file);
         goto error;
      }

      memset(file_path, 0, MAX_PATH);
      if (!pgmoneta_ends_with(dir_path, "/"))
      {
         pgmoneta_snprintf(file_path, MAX_PATH, "%s/%s", dir_path, fn);
      }
      else
      {
         pgmoneta_snprintf(file_path, MAX_PATH, "%s%s", dir_path, fn);
      }

      free(fn);
      fn = NULL;

      pgmoneta_log_debug("WAL file at %s", file_path);

      if (summarize_walfile(srv, file_path, start_lsn, end_lsn, brt))
      {
         pgmoneta_log_error("Summarize WAL error: %s (start: %" PRIX64 ", end: %" PRIX64 ")",
                            file_path, start_lsn, end_lsn);
         goto error;
      }
   }

   goto cleanup;

error:
   ret = 1;

cleanup:
   free(file_path);
   free(dlog);
   pgmoneta_deque_iterator_destroy(file_iterator);
   pgmoneta_deque_destroy(files);

   return ret;
}

static char*
get_wal_file_name(char* dir_path, char* file)
{
   char* fn = NULL;
   char* base = NULL;
   char* suffix = NULL;
   char compressed_path[MAX_PATH];
   char uncompressed_path[MAX_PATH];
   char partial_path[MAX_PATH];
   int retry_count = 0;
   long sleep_ms = 500;       /* 500ms */
   long max_sleep_ms = 30000; /* 30s cap */
   int max_retries = 10;
   int orig_priority = 0;
   char* sep = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   sep = pgmoneta_ends_with(dir_path, "/") ? "" : "/";

   /* Strip .partial if present to get base name */
   if (pgmoneta_ends_with(file, ".partial"))
   {
      base = pgmoneta_remove_suffix(file, ".partial");
   }
   else
   {
      base = pgmoneta_append(NULL, file);
   }

   /* Build expected compression/encryption suffix */
   if (pgmoneta_extraction_get_suffix(config->compression_type, config->common.encryption, &suffix))
   {
      pgmoneta_log_error("WAL: failed to build suffix for %s", file);
      free(base);
      return NULL;
   }

   /* Build paths for all three file forms */
   memset(compressed_path, 0, MAX_PATH);
   memset(uncompressed_path, 0, MAX_PATH);
   memset(partial_path, 0, MAX_PATH);

   pgmoneta_snprintf(uncompressed_path, MAX_PATH, "%s%s%s", dir_path, sep, base);

   if (suffix != NULL)
   {
      pgmoneta_snprintf(compressed_path, MAX_PATH, "%s%s%s%s", dir_path, sep, base, suffix);
   }
   else
   {
      pgmoneta_snprintf(compressed_path, MAX_PATH, "%s%s%s", dir_path, sep, base);
   }

   pgmoneta_snprintf(partial_path, MAX_PATH, "%s%s%s.partial", dir_path, sep, base);

   /* Lower priority while waiting to give compression more CPU (works without root) */
   orig_priority = pgmoneta_get_priority();
   if (pgmoneta_set_priority(PRIORITY_LOW) == 0)
   {
      pgmoneta_log_debug("WAL: lowered priority to PRIORITY_LOW while waiting for compression");
   }

   /*
    * Three-tier file resolution with exponential backoff:
    * 1. Compressed file (e.g., .zstd) - fully processed
    * 2. Uncompressed file - renamed but not yet compressed
    * 3. .partial file - still active segment (may contain needed records)
    */
   while (retry_count < max_retries)
   {
      /* Tier 1: compressed file */
      if (pgmoneta_exists(compressed_path))
      {
         fn = pgmoneta_append(NULL, base);
         if (suffix != NULL)
         {
            fn = pgmoneta_append(fn, suffix);
         }
         break;
      }

      /* Tier 2: uncompressed file */
      if (suffix != NULL && pgmoneta_exists(uncompressed_path))
      {
         fn = pgmoneta_append(NULL, base);
         break;
      }

      /* Tier 3: .partial file */
      if (pgmoneta_exists(partial_path))
      {
         fn = pgmoneta_append(NULL, base);
         fn = pgmoneta_append(fn, ".partial");
         pgmoneta_log_debug("WAL: using .partial file %s (active segment)", partial_path);
         break;
      }

      struct timespec ts;

      pgmoneta_log_debug("WAL: waiting for %s (retry %d/%d, wait %ldms)",
                         compressed_path, retry_count + 1, max_retries, sleep_ms);

      ts.tv_sec = sleep_ms / 1000;
      ts.tv_nsec = (sleep_ms % 1000) * 1000000L;
      nanosleep(&ts, NULL);

      /* Yield CPU to give compression fork a chance to run */
      pgmoneta_cpu_yield();

      retry_count++;

      /* Exponential backoff: double the sleep time, up to max */
      if (sleep_ms < max_sleep_ms)
      {
         sleep_ms *= 2;
         if (sleep_ms > max_sleep_ms)
         {
            sleep_ms = max_sleep_ms;
         }
      }
   }

   /* Restore original priority */
   pgmoneta_set_priority(orig_priority);

   if (fn == NULL)
   {
      pgmoneta_log_error("WAL: %s not available after retries", compressed_path);
   }

   free(base);
   free(suffix);

   return fn;
}

/* Every segment with records in [start_lsn, end_lsn) must be there (on any timeline), or the summary misses the changes in it */
static int
check_wal_segments(struct deque* files, uint64_t start_lsn, uint64_t end_lsn, int wal_size)
{
   struct deque_iterator* iter = NULL;
   xlog_seg_no first = 0;
   xlog_seg_no last = 0;

   if (wal_size <= 0 || end_lsn <= start_lsn || end_lsn <= SIZE_OF_XLOG_LONG_PHD)
   {
      return 0;
   }

   first = start_lsn / wal_size;
   /* The segment of end_lsn is only needed when records start before end_lsn in it, not just its page header */
   last = (end_lsn - SIZE_OF_XLOG_LONG_PHD - 1) / wal_size;

   for (xlog_seg_no seg = first; seg <= last; seg++)
   {
      bool found = false;

      if (pgmoneta_deque_iterator_create(files, &iter))
      {
         return 1;
      }
      while (!found && pgmoneta_deque_iterator_next(iter))
      {
         xlog_seg_no seg_no = 0;

         if (pgmoneta_validate_wal_filename((char*)iter->value->data, NULL, &seg_no, wal_size) == 0 && seg_no == seg)
         {
            found = true;
         }
      }
      pgmoneta_deque_iterator_destroy(iter);
      iter = NULL;

      if (!found)
      {
         pgmoneta_log_error("WAL summary: no WAL segment %08X%08X in the archive (needed for %X/%X - %X/%X)",
                            (uint32_t)(seg / (0x100000000ULL / wal_size)), (uint32_t)(seg % (0x100000000ULL / wal_size)),
                            LSN_FORMAT_ARGS(start_lsn), LSN_FORMAT_ARGS(end_lsn));
         return 1;
      }
   }

   return 0;
}
