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

/* pgmoneta */
#include <pgmoneta.h>
#include <achv.h>
#include <backup.h>
#include <extension.h>
#include <extraction.h>
#include <json.h>
#include <logging.h>
#include <manifest.h>
#include <memory.h>
#include <message.h>
#include <network.h>
#include <security.h>
#include <server.h>
#include <storage.h>
#include <tablespace.h>
#include <utils.h>
#include <walfile/wal_reader.h>
#include <walfile/wal_summary.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Number of blocks fetched with one pgmoneta_ext_get_blocks() call */
#define GET_BLOCKS_BATCH  128

#define SPCOID_PG_DEFAULT 1663
#define SPCOID_PG_GLOBAL  1664

/* fetch/compute these from server configuration inside create workflow */
size_t block_size;       // size of each block (default 8KB)
size_t segment_size;     // segment size
size_t rel_seg_size;     // number of blocks in a segment
size_t wal_segment_size; // wal segment size

static int send_upload_manifest(SSL* ssl, int socket);
static int upload_manifest(SSL* ssl, int socket, char* path);
/**
 * Handle incremental backup for PostgreSQL version 17+
 */
static int incr_backup_execute_17_plus(char* name __attribute__((unused)), struct art* nodes);
/**
 * Handle incremental backup for PostgreSQL version 14-16
 */
static int incr_backup_execute_14_to_16(char* name __attribute__((unused)), struct art* nodes);
/**
 * Get the size of the incremental file
 */
static size_t get_incremental_file_size(uint32_t num_incr_blocks);
/**
 * Get the size of the header of incremental file
 */
static size_t get_incremental_header_size(uint32_t num_incr_blocks);
/**
 * Comparator for block number
 */
static int compare_block_numbers(const void* a, const void* b);
/**
 * Given a relative file path, derive the rlocator, fork number and segment number, also create
 * necessary directories
 */
static int parse_relation_file(char* backup_data, char* rel_file_path, struct rel_file_locator* rlocator, enum fork_number* frk, int* segno);
/**
 * Create standard directories inside data directory of backup, returns a set of paths of all the files
 * inside server data directory
 */
static int create_standard_directories(SSL* ssl, int socket, char* backup_base, struct tablespace* tb, char*** paths, size_t** sizes, int* count);
static char** get_paths(char* backup_base, struct tablespace* tb, struct query_response* data, size_t** sizes, int* count);
/**
 * Is the path one that a base backup leaves out (see pg_basebackup's exclude lists)
 * @param path The path relative to the data directory
 * @param is_dir Whether the path is a directory
 * @return true if excluded
 */
static bool is_excluded_path(char* path, bool is_dir);
/**
 * Is the file a fork of an unlogged relation other than its init fork
 */
static bool is_unlogged_fork(char* path, struct art* init_forks);
/**
 * free an array of string
 */
static void free_string_array(char** arr, int count);
/**
 * add additional fields for incremental backup in backup_label
 */
static int add_incremental_label_fields(char* label_file_path, char* prev_data);

/**
 * Load the relative paths of all files in a backup, with any INCREMENTAL. prefix removed
 * @param backup_base The backup directory
 * @param files The resulting set of paths
 * @return 0 upon success, otherwise 1
 */
static int load_backup_files(char* backup_base, struct art** files);
/**
 * Serialize the incremental blocks for a relation file
 */
static int write_incremental_file(SSL* ssl, int socket, char* base,
                                  char* relative_filename, uint32_t num_incr_blocks,
                                  block_number* incr_blocks, uint32_t truncation_block_length, bool empty);
/**
 * Serialize all the blocks for a relation file
 */
static int write_full_file(SSL* ssl, int socket, char* base,
                           char* relative_filename, size_t expected_size);

/**
 * Returns the actual backup file path in the base directory
 */
static int get_backup_file_path(char* basedir, char* rel_file_name, bool incremental, char** fp);

/**
 * Append padding (0 bytes) to the file stream
 */
static int write_padding(FILE* file, size_t padding_length, size_t* bytes_written);
/**
 * Fetch blocks of a file with pgmoneta_ext_get_blocks() and append them to the file stream,
 * stopping early when the relation was truncated
 */
static int write_blocks(SSL* ssl, int socket, FILE* file, char* relative_filename,
                        block_number* blocks, uint32_t num_blocks, size_t* bytes_written);
/**
 * Create an empty file in the backup
 */
static int write_empty_file(char* base, char* relative_filename);
/**
 * Check that the server has pgmoneta_ext_get_blocks() and that the user may execute it
 */
static bool has_get_blocks(SSL* ssl, int socket);
/**
 * copy the wal files from the archive, the idea is copy only wal files that are generated between
 * the backup was started and ended
 */
static int copy_wal_from_archive(char* start_wal_file, char* wal_dir, char* backup_data);
/*
 * Wait until the WAL segment file appears in the wal archive directory
 */
static int wait_for_wal_switch(int server, char* wal_dir, char* wal_file);
/*
 * Find a WAL segment under its current name (plain, compressed or encrypted, not .partial)
 */
static int find_wal_segment(char* wal_dir, char* wal_file, char** current);
static char* incr_backup_name(void);
static int incr_backup_execute(char*, struct art*);

struct workflow*
pgmoneta_create_incremental_backup(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &incr_backup_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &incr_backup_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

static char*
incr_backup_name(void)
{
   return WORKFLOW_NAME_INCREMENTAL_BACKUP;
}

static int
incr_backup_execute_14_to_16(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct timespec start_t;
   struct timespec end_t;
   char* backup_base = NULL;
   char* backup_data = NULL;
   char* backup_label = NULL;
   char* server_backup = NULL;
   char* incremental = NULL;
   char* incremental_label = NULL;
   int usr;
   char* tag = NULL;
   char* wal = NULL;
   SSL* ssl = NULL;
   int socket = -1;
   double incr_backup_elapsed_time;
   int hours;
   int minutes;
   double seconds;
   char elapsed[128];
   char version[10];
   char minor_version[10];
   unsigned int size;
   uint64_t biggest_file_size;
   char* prev_backup_data = NULL;
   char* staged_prev_dir = NULL;
   char* wal_dir = NULL;
   char* prev_start_lsn_str = NULL;
   uint64_t prev_start_lsn = 0;
   uint64_t start_backup_lsn = 0;
   uint64_t stop_backup_lsn = 0;
   char* start_backup_xlog = NULL;
   char* stop_backup_xlog = NULL;
   struct label_file_contents lf = {0};
   uint32_t stop_tli = 0;
   block_ref_table* summarized_brt = NULL;
   char* start_wal_filename = NULL;
   char* stop_wal_filename = NULL;
   int num_incr_blocks = 0;
   block_number* incr_blocks = NULL;
   uint32_t truncation_block_length = 0;

   block_ref_table_entry* brtentry = NULL;
   block_number start_blk = 0;
   block_number end_blk = 0;

   int segno = 0;
   struct rel_file_locator rlocator = {0};
   enum fork_number frk = MAIN_FORKNUM;
   size_t file_size = 0;

   struct backup* backup = NULL;
   struct main_configuration* config;

   struct tablespace* tablespaces = NULL;
   struct tablespace* current_tablespace = NULL;

   struct message* msg = NULL;
   struct tuple* tup = NULL;
   struct query_response* response = NULL;
   char** server_files = NULL;
   int num_of_server_files = 0;
   size_t* server_file_sizes = NULL;
   struct art* prior_files = NULL;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP_BASE));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP_DATA));
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_BACKUP));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);
   backup_base = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_BASE);
   backup_data = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA);
   server_backup = (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP);

   pgmoneta_log_debug("Incremental backup (execute): %s/%s", config->common.servers[server].name, label);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   incremental = (char*)pgmoneta_art_search(nodes, NODE_INCREMENTAL_BASE);
   incremental_label = (char*)pgmoneta_art_search(nodes, NODE_INCREMENTAL_LABEL);

   if (incremental == NULL || incremental_label == NULL)
   {
      pgmoneta_log_error("Incremental label is required for incremental backup");
      goto error;
   }

   pgmoneta_memory_init();

   usr = -1;
   // find the corresponding user's index of the given server
   for (int i = 0; usr == -1 && i < config->common.number_of_users; i++)
   {
      if (pgmoneta_compare_string(config->common.servers[server].username, config->common.users[i].username))
      {
         usr = i;
      }
   }

   if (usr == -1)
   {
      pgmoneta_log_error("User not found for server: %d", server);
      goto error;
   }

   // establish a connection, with replication flag set
   if (pgmoneta_server_authenticate(server, "postgres", config->common.users[usr].username, config->common.users[usr].password, false, &ssl, &socket) != AUTH_SUCCESS)
   {
      pgmoneta_log_info("Invalid credentials for %s", config->common.users[usr].username);
      goto error;
   }

   if (!pgmoneta_server_valid(server))
   {
      pgmoneta_server_info(server, ssl, socket);

      if (!pgmoneta_server_valid(server))
      {
         goto error;
      }
   }

   if (!has_get_blocks(ssl, socket))
   {
      pgmoneta_log_error("Incremental backup: pgmoneta_ext 0.1.2 or later, and EXECUTE on pgmoneta_ext_get_blocks() for the replication user, is required for %s", config->common.servers[server].name);
      goto error;
   }

   memset(version, 0, sizeof(version));
   pgmoneta_snprintf(version, sizeof(version), "%d", config->common.servers[server].version);
   memset(minor_version, 0, sizeof(minor_version));
   pgmoneta_snprintf(minor_version, sizeof(minor_version), "%d", config->common.servers[server].minor_version);

   block_size = config->common.servers[server].block_size;
   segment_size = config->common.servers[server].segment_size;
   rel_seg_size = config->common.servers[server].relseg_size;
   wal_segment_size = config->common.servers[server].wal_size;

   /* Get the metadata of all the tablespace from the cluster like oid, name and absolute path */
   pgmoneta_create_query_message("SELECT oid, spcname, pg_tablespace_location(oid) FROM pg_tablespace;", &msg);
   if (pgmoneta_query_execute(ssl, socket, msg, &response) || response == NULL)
   {
      pgmoneta_log_error("Failed to execute the query to get tablespace information");
      goto error;
   }

   tup = response->tuples;
   while (tup != NULL)
   {
      char* tablespace_name = tup->data[1];
      char* tablespace_path = tup->data[2];

      if (tablespace_name != NULL && tablespace_path != NULL)
      {
         if (tablespaces == NULL)
         {
            pgmoneta_create_tablespace(tablespace_name, tablespace_path, &tablespaces);
            tablespaces->oid = pgmoneta_atoi(tup->data[0]);
         }
         else
         {
            struct tablespace* append = NULL;

            pgmoneta_create_tablespace(tablespace_name, tablespace_path, &append);
            append->oid = pgmoneta_atoi(tup->data[0]);
            pgmoneta_append_tablespace(&tablespaces, append);
         }
      }
      tup = tup->next;
   }
   pgmoneta_free_message(msg);
   pgmoneta_free_query_response(response);
   msg = NULL;
   response = NULL;

   /* Changes since the preceding backup start at its redo point, not its checkpoint record */
   prev_backup_data = pgmoneta_get_server_backup_identifier_data(server, incremental_label);
   {
      char* prev_label_check = pgmoneta_format_and_append(NULL, "%s/backup_label", prev_backup_data);
      if (prev_label_check != NULL && !pgmoneta_exists(prev_label_check))
      {
         char* ws = pgmoneta_get_server_workspace(server);
         if (ws != NULL)
         {
            char tmp_dir[MAX_PATH];
            pgmoneta_snprintf(tmp_dir, sizeof(tmp_dir), "%s.tmp_parent_%s_XXXXXX", ws, config->common.servers[server].name);
            free(ws);
            if (mkdtemp(tmp_dir) != NULL)
            {
               char* tmp_label = pgmoneta_format_and_append(NULL, "%s/backup_label", tmp_dir);
               if (tmp_label != NULL &&
                   pgmoneta_storage_remote_download_file(server, incremental_label, "data/backup_label", tmp_label) == 0)
               {
                  staged_prev_dir = pgmoneta_append(NULL, tmp_dir);
                  free(prev_backup_data);
                  prev_backup_data = pgmoneta_append(pgmoneta_append(NULL, tmp_dir), "/");
               }
               else
               {
                  pgmoneta_delete_directory(tmp_dir);
               }
               free(tmp_label);
            }
         }
      }
      free(prev_label_check);
   }
   if (pgmoneta_read_start_wal_location(prev_backup_data, &prev_start_lsn_str))
   {
      pgmoneta_log_error("Unable to read the start WAL location of the preceding backup");
      goto error;
   }

   if (pgmoneta_string_to_lsn(prev_start_lsn_str, &prev_start_lsn))
   {
      pgmoneta_log_error("Unable to parse the start WAL location of the preceding backup");
      goto error;
   }

   tag = pgmoneta_append(tag, "pgmoneta_");
   tag = pgmoneta_append(tag, label);

   /* Start Backup */
   if (pgmoneta_server_start_backup(server, ssl, socket, tag, &start_backup_xlog))
   {
      pgmoneta_log_error("Incremental backup couldn't start");
      goto error;
   }
   if (pgmoneta_string_to_lsn(start_backup_xlog, &start_backup_lsn))
   {
      pgmoneta_log_error("Unable to parse start backup LSN");
      goto error;
   }

   wal_dir = pgmoneta_get_server_wal(server);

   /* Do WAL Summarization */
   if (pgmoneta_summarize_wal(server, wal_dir, prev_start_lsn, start_backup_lsn, &summarized_brt))
   {
      pgmoneta_log_error("WAL summation for incremental backup failed");
      goto error;
   }

   if (create_standard_directories(ssl, socket, backup_base, tablespaces, &server_files, &server_file_sizes, &num_of_server_files))
   {
      pgmoneta_log_error("Incremental backup: Failed to creating standard directories");
      goto error;
   }

   /* Without the parent's file list every file is copied in full */
   if (load_backup_files(incremental, &prior_files))
   {
      pgmoneta_log_warn("Incremental backup: Unable to read the manifest of %s, copying all relation files in full", incremental_label);
   }

   for (int i = 0; i < num_of_server_files; i++)
   {
      block_number limit_block = InvalidBlockNumber;

      if (pgmoneta_starts_with(server_files[i], "pg_wal"))
      {
         continue;
      }

      /* handle other files and directories */
      if (!pgmoneta_starts_with(server_files[i], "base") && !pgmoneta_starts_with(server_files[i], "global") && !pgmoneta_starts_with(server_files[i], "pg_tblspc"))
      {
         // full backup
         if (write_full_file(ssl, socket, backup_base, server_files[i], 0))
         {
            pgmoneta_log_error("Incremental backup: Error during backup of: %s", server_files[i]);
            goto error;
         }
         continue;
      }

      /* handle base, global or tablespace directories */
      if (pgmoneta_ends_with(server_files[i], "pg_internal.init")) // ignore this file for backup
      {
         continue;
      }

      if (pgmoneta_ends_with(server_files[i], "pg_filenode.map") || pgmoneta_ends_with(server_files[i], "PG_VERSION") || pgmoneta_ends_with(server_files[i], "pg_control"))
      {
         /* undergo full backup */
         if (write_full_file(ssl, socket, backup_base, server_files[i], 0))
         {
            pgmoneta_log_error("Incremental backup: Error during backup of: %s", server_files[i]);
            goto error;
         }
         continue;
      }

      /* parse the relation file */
      if (parse_relation_file(backup_data, server_files[i], &rlocator, &frk, &segno))
      {
         pgmoneta_log_error("Incremental backup: Unable to parse: %s", server_files[i]);
         goto error;
      }

      /* find the file stat */
      file_size = server_file_sizes[i];

      /* file size is not multiple of block size */
      if (file_size % block_size != 0)
      {
         if (write_full_file(ssl, socket, backup_base, server_files[i], file_size))
         {
            pgmoneta_log_error("Incremental backup: Error doing backup of %s", server_files[i]);
            goto error;
         }
         continue;
      }

      /*
          The free-space map fork is not properly WAL-logged,  so we need to backup the
          entire file every time.
       */
      if (frk == FSM_FORKNUM)
      {
         if (write_full_file(ssl, socket, backup_base, server_files[i], file_size))
         {
            pgmoneta_log_error("Incremental backup: Error during backup of %s", server_files[i]);
            goto error;
         }
         continue;
      }

      /* A file that is not in the parent backup has no blocks to combine with */
      if (!pgmoneta_art_contains_key(prior_files, server_files[i]))
      {
         if (write_full_file(ssl, socket, backup_base, server_files[i], file_size))
         {
            pgmoneta_log_error("Incremental backup: Error during backup of %s", server_files[i]);
            goto error;
         }
         continue;
      }

      /* check if the brtentry for this path is available */
      brtentry = pgmoneta_brt_get_entry(summarized_brt, &rlocator, frk, &limit_block);

      /*
          If no entry exists, it means the relation hasn’t had any WAL-recorded
          modifications since the previous backup. In that case, we can include it
          as part of the incremental backup without copying any changed blocks.

          However, if the file’s size is zero, we should perform a full backup
          instead. Incremental files are never empty, and creating an incremental
          backup would actually be larger than a full one in this scenario.
       */
      if (brtentry == NULL)
      {
         if (file_size == 0)
         {
            if (write_empty_file(backup_base, server_files[i]))
            {
               pgmoneta_log_error("Incremental backup: Error during backup of %s", server_files[i]);
               goto error;
            }
            continue;
         }

         num_incr_blocks = 0;
         truncation_block_length = file_size / block_size;
         if (write_incremental_file(ssl, socket, backup_base, server_files[i],
                                    num_incr_blocks, NULL, truncation_block_length, true))
         {
            goto error;
         }

         continue;
      }

      /*
          Sometimes the smgr manager cuts the relation file to a block boundary, which means
          all the blocks beyond that cut are truncated/chopped. If that cut lies in a segment
          backup it fully
       */
      if (limit_block <= segno * rel_seg_size)
      {
         if (write_full_file(ssl, socket, backup_base, server_files[i], file_size))
         {
            pgmoneta_log_error("Incremental backup: Error during backup of %s", server_files[i]);
            goto error;
         }
         continue;
      }

      start_blk = segno * rel_seg_size;
      end_blk = start_blk + rel_seg_size;

      if (start_blk / rel_seg_size != (size_t)segno || end_blk < start_blk)
      {
         pgmoneta_log_error("Incremental backup: Overflow computing block number bounds for segment %u with size %zu", segno, file_size);
         goto error;
      }

      incr_blocks = (block_number*)malloc(rel_seg_size * sizeof(block_number));
      if (pgmoneta_brt_entry_get_blocks(brtentry, start_blk, end_blk, incr_blocks, rel_seg_size, &num_incr_blocks))
      {
         pgmoneta_log_error("Incremental backup: Error getting modified blocks from BRT entry");
         goto error;
      }

      /*
          sort the blocks numbers and translate the absolute block numbers to relative
       */
      qsort(incr_blocks, num_incr_blocks, sizeof(block_number), compare_block_numbers);
      if (start_blk != 0)
      {
         for (int i = 0; i < num_incr_blocks; i++)
         {
            incr_blocks[i] -= start_blk;
         }
      }

      /*
          Calculate truncation length which is minimum length of the reconstructed file. Any
          block numbers below this threshold that are not present in the backup need to be
          fetched from the prior backup.
       */
      truncation_block_length = file_size / block_size;
      if (brtentry->limit_block != InvalidBlockNumber)
      {
         uint32_t relative_limit = brtentry->limit_block - segno * rel_seg_size;
         if (truncation_block_length < relative_limit)
         {
            truncation_block_length = relative_limit;
         }
      }

      /*
       * The reconstructed file can't be larger than a segment, so the
       * truncation block length must not exceed the segment size. When the
       * relation was truncated to a point in a higher segment, relative_limit
       * (limit_block relative to this segment) can exceed rel_seg_size; left
       * unclamped it would be written into the incremental file and then
       * rejected by rfile initialization on restore, making the backup
       * unrestorable. Mirrors the PostgreSQL core fix in commit ecd275718be.
       */
      if (truncation_block_length > rel_seg_size)
      {
         truncation_block_length = rel_seg_size;
      }

      /* serialize the incremental changes */
      if (write_incremental_file(ssl, socket, backup_base, server_files[i],
                                 num_incr_blocks, incr_blocks, truncation_block_length, false))
      {
         goto error;
      }
      free(incr_blocks);
      incr_blocks = NULL;
   }

   /* Stop Backup */
   if (pgmoneta_server_stop_backup(server, ssl, socket, backup_data, &stop_backup_xlog, &lf))
   {
      pgmoneta_log_error("Incremental backup: Couldn't stop backup because checkpoint failed");
      goto error;
   }

   /* Get stop timeline id */
   pgmoneta_create_query_message("SELECT timeline_id FROM pg_control_checkpoint();", &msg);
   if (pgmoneta_query_execute(ssl, socket, msg, &response) || response == NULL || response->number_of_columns != 1)
   {
      goto error;
   }

   stop_tli = pgmoneta_atoi(pgmoneta_query_response_get_data(response, 0));

   /* copy wal */
   start_wal_filename = pgmoneta_wal_file_name(lf.start_tli, start_backup_lsn / wal_segment_size, wal_segment_size);

   if (pgmoneta_string_to_lsn(stop_backup_xlog, &stop_backup_lsn) || stop_backup_lsn == 0)
   {
      pgmoneta_log_error("Incremental backup: Invalid stop WAL location %s", stop_backup_xlog);
      goto error;
   }

   /* the restore needs every segment up to the one holding the stop record */
   stop_wal_filename = pgmoneta_wal_file_name(stop_tli, (stop_backup_lsn - 1) / wal_segment_size, wal_segment_size);

   if (wait_for_wal_switch(server, wal_dir, stop_wal_filename))
   {
      pgmoneta_log_error("Error during WAL switch for %s", stop_wal_filename);
      goto error;
   }

   if (copy_wal_from_archive(start_wal_filename, wal_dir, backup_data))
   {
      pgmoneta_log_error("Incremental backup: Error copying WAL from archive");
      goto error;
   }

   /* add additional fields to backup_label */
   backup_label = pgmoneta_append(backup_label, backup_data);
   backup_label = pgmoneta_append(backup_label, "backup_label");

   if (add_incremental_label_fields(backup_label, prev_backup_data))
   {
      goto error;
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   incr_backup_elapsed_time = pgmoneta_compute_duration(start_t, end_t);
   hours = (int)incr_backup_elapsed_time / 3600;
   minutes = ((int)incr_backup_elapsed_time % 3600) / 60;
   seconds = (int)incr_backup_elapsed_time % 60 + (incr_backup_elapsed_time - ((long)incr_backup_elapsed_time));

   memset(&elapsed[0], 0, sizeof(elapsed));
   sprintf(&elapsed[0], "%02i:%02i:%.4f", hours, minutes, seconds);

   size = pgmoneta_directory_size(backup_base);
   biggest_file_size = pgmoneta_biggest_file(backup_base);

   pgmoneta_log_debug("Incremental: %s/%s (Elapsed: %s)", config->common.servers[server].name, label, &elapsed[0]);

   pgmoneta_read_wal(backup_data, &wal);

   backup->valid = VALID_TRUE;
   pgmoneta_snprintf(backup->label, sizeof(backup->label), "%s", label);
   backup->number_of_tablespaces = 0;
   backup->compression = config->compression_type;
   backup->encryption = config->common.encryption;
   pgmoneta_snprintf(backup->wal, sizeof(backup->wal), "%s", wal);
   backup->restore_size = size;
   backup->biggest_file_size = biggest_file_size;
   backup->major_version = atoi(version);
   backup->minor_version = atoi(minor_version);
   backup->keep = false;

   sscanf(start_backup_xlog, "%X/%X", &backup->start_lsn_hi32, &backup->start_lsn_lo32);
   sscanf(stop_backup_xlog, "%X/%X", &backup->end_lsn_hi32, &backup->end_lsn_lo32);
   backup->start_timeline = lf.start_tli;
   backup->end_timeline = stop_tli;
   backup->basebackup_elapsed_time = incr_backup_elapsed_time;
   backup->type = TYPE_INCREMENTAL;
   pgmoneta_snprintf(backup->parent_label, sizeof(backup->parent_label), "%s", incremental_label);
   sscanf(lf.checkpoint_lsn, "%X/%X", &backup->checkpoint_lsn_hi32, &backup->checkpoint_lsn_lo32);

   current_tablespace = tablespaces;
   while (current_tablespace != NULL && backup->number_of_tablespaces < MAX_NUMBER_OF_TABLESPACES)
   {
      int i = backup->number_of_tablespaces;

      pgmoneta_snprintf(backup->tablespaces[i], sizeof(backup->tablespaces[i]), "tblspc_%s", current_tablespace->name);
      pgmoneta_snprintf(backup->tablespaces_oids[i], sizeof(backup->tablespaces_oids[i]), "%u", current_tablespace->oid);
      pgmoneta_snprintf(backup->tablespaces_paths[i], sizeof(backup->tablespaces_paths[i]), "%s", current_tablespace->path);

      backup->number_of_tablespaces++;
      current_tablespace = current_tablespace->next;
   }

   if (pgmoneta_save_info(server_backup, backup))
   {
      pgmoneta_log_error("Incremental backup: Could not save backup %s", label);
      goto error;
   }

   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   free_string_array(server_files, num_of_server_files);
   free(server_file_sizes);

   free(prev_start_lsn_str);
   free(backup_label);
   free(start_backup_xlog);
   free(stop_backup_xlog);
   free(wal_dir);
   free(wal);
   free(tag);
   free(start_wal_filename);
   free(stop_wal_filename);
   free(prev_backup_data);
   if (staged_prev_dir != NULL)
   {
      pgmoneta_delete_directory(staged_prev_dir);
      free(staged_prev_dir);
   }
   pgmoneta_free_message(msg);
   pgmoneta_free_query_response(response);
   pgmoneta_free_tablespaces(tablespaces);
   pgmoneta_brt_destroy(summarized_brt);
   pgmoneta_art_destroy(prior_files);
   pgmoneta_memory_destroy();
   return 0;

error:
   if (backup_base == NULL)
   {
      backup_base = pgmoneta_get_server_backup_identifier(server, label);
   }

   if (pgmoneta_exists(backup_base))
   {
      pgmoneta_delete_directory(backup_base);
   }

   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   free_string_array(server_files, num_of_server_files);
   free(server_file_sizes);

   free(prev_start_lsn_str);
   free(backup_label);
   free(start_backup_xlog);
   free(stop_backup_xlog);
   free(incr_blocks);
   free(wal_dir);
   free(wal);
   free(tag);
   free(start_wal_filename);
   free(stop_wal_filename);
   free(prev_backup_data);
   if (staged_prev_dir != NULL)
   {
      pgmoneta_delete_directory(staged_prev_dir);
      free(staged_prev_dir);
   }
   pgmoneta_free_message(msg);
   pgmoneta_free_query_response(response);
   pgmoneta_free_tablespaces(tablespaces);
   pgmoneta_brt_destroy(summarized_brt);
   pgmoneta_art_destroy(prior_files);
   pgmoneta_memory_destroy();
   return 1;
}

static int
incr_backup_execute_17_plus(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct timespec start_t;
   struct timespec end_t;
   int status;
   char* backup_base = NULL;
   char* backup_data = NULL;
   char* server_backup = NULL;
   unsigned long size = 0;
   int usr;
   SSL* ssl = NULL;
   int socket = -1;
   double basebackup_elapsed_time;
   int hours;
   int minutes;
   double seconds;
   char elapsed[128];
   char* tag = NULL;
   char* incremental = NULL;
   char* incremental_label = NULL;
   char* manifest_path = NULL;
   char* staged_manifest_dir = NULL;
   char version[10];
   char minor_version[10];
   char* wal = NULL;
   char startpos[20];
   char endpos[20];
   char* chkptpos = NULL;
   uint32_t start_timeline = 0;
   uint32_t end_timeline = 0;
   char old_label_path[MAX_PATH];
   int max_rate;
   uint64_t biggest_file_size;
   struct main_configuration* config;
   struct message* basebackup_msg = NULL;
   struct message* tablespace_msg = NULL;
   struct stream_buffer* buffer = NULL;
   struct query_response* response = NULL;
   struct tablespace* tablespaces = NULL;
   struct tablespace* current_tablespace = NULL;
   struct tuple* tup = NULL;
   struct backup* backup = NULL;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP_BASE));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP_DATA));
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_BACKUP));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);
   backup_base = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_BASE);
   backup_data = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA);
   server_backup = (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP);

   pgmoneta_log_debug("Incremental backup (execute): %s/%s", config->common.servers[server].name, label);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   incremental = (char*)pgmoneta_art_search(nodes, NODE_INCREMENTAL_BASE);
   incremental_label = (char*)pgmoneta_art_search(nodes, NODE_INCREMENTAL_LABEL);

   if (incremental == NULL || incremental_label == NULL)
   {
      pgmoneta_log_error("Incremental label is required for incremental backup");
      goto error;
   }

   pgmoneta_memory_init();

   max_rate = pgmoneta_get_max_rate(server);
   usr = -1;
   // find the corresponding user's index of the given server
   for (int i = 0; usr == -1 && i < config->common.number_of_users; i++)
   {
      if (pgmoneta_compare_string(config->common.servers[server].username, config->common.users[i].username))
      {
         usr = i;
      }
   }

   if (usr == -1)
   {
      pgmoneta_log_error("User not found for server: %d", server);
      goto error;
   }

   // establish a connection, with replication flag set
   if (pgmoneta_server_authenticate(server, "postgres", config->common.users[usr].username, config->common.users[usr].password, false, &ssl, &socket) != AUTH_SUCCESS)
   {
      pgmoneta_log_info("Invalid credentials for %s", config->common.users[usr].username);
      goto error;
   }

   if (!pgmoneta_server_valid(server))
   {
      pgmoneta_server_info(server, ssl, socket);

      if (!pgmoneta_server_valid(server))
      {
         goto error;
      }
   }
   memset(version, 0, sizeof(version));
   pgmoneta_snprintf(version, sizeof(version), "%d", config->common.servers[server].version);
   memset(minor_version, 0, sizeof(minor_version));
   pgmoneta_snprintf(minor_version, sizeof(minor_version), "%d", config->common.servers[server].minor_version);

   pgmoneta_create_query_message("SELECT spcname, pg_tablespace_location(oid) FROM pg_tablespace;", &tablespace_msg);
   if (pgmoneta_query_execute(ssl, socket, tablespace_msg, &response) || response == NULL)
   {
      goto error;
   }

   tup = response->tuples;
   while (tup != NULL)
   {
      char* tablespace_name = tup->data[0];
      char* tablespace_path = tup->data[1];

      if (tablespace_name != NULL && tablespace_path != NULL)
      {
         pgmoneta_log_debug("tablespace_name: %s", tablespace_name);
         pgmoneta_log_debug("tablespace_path: %s", tablespace_path);

         if (tablespaces == NULL)
         {
            pgmoneta_create_tablespace(tablespace_name, tablespace_path, &tablespaces);
         }
         else
         {
            struct tablespace* append = NULL;

            pgmoneta_create_tablespace(tablespace_name, tablespace_path, &append);
            pgmoneta_append_tablespace(&tablespaces, append);
         }
      }
      tup = tup->next;
   }
   pgmoneta_free_query_response(response);
   response = NULL;
   pgmoneta_close_ssl(ssl);
   pgmoneta_disconnect(socket);

   if (pgmoneta_server_authenticate(server, "postgres", config->common.users[usr].username, config->common.users[usr].password, true, &ssl, &socket) != AUTH_SUCCESS)
   {
      pgmoneta_log_info("Invalid credentials for %s", config->common.users[usr].username);
      goto error;
   }

   pgmoneta_memory_stream_buffer_init(&buffer);

   // send UPLOAD_MANIFEST
   if (send_upload_manifest(ssl, socket))
   {
      pgmoneta_log_error("Fail to send UPLOAD_MANIFEST to server %s", config->common.servers[server].name);
      goto error;
   }
   manifest_path = pgmoneta_append(NULL, incremental);
   manifest_path = pgmoneta_append(manifest_path, "data/backup_manifest");
   if (!pgmoneta_exists(manifest_path))
   {
      char* ws = pgmoneta_get_server_workspace(server);
      if (ws != NULL)
      {
         char tmp_dir[MAX_PATH];
         pgmoneta_snprintf(tmp_dir, sizeof(tmp_dir), "%s.tmp_manifest_%s_XXXXXX", ws, config->common.servers[server].name);
         free(ws);
         if (mkdtemp(tmp_dir) != NULL)
         {
            char* tmp_manifest = pgmoneta_format_and_append(NULL, "%s/backup_manifest", tmp_dir);
            if (tmp_manifest != NULL &&
                pgmoneta_storage_remote_download_file(server, incremental_label, "data/backup_manifest", tmp_manifest) == 0)
            {
               staged_manifest_dir = pgmoneta_append(NULL, tmp_dir);
               free(manifest_path);
               manifest_path = tmp_manifest;
               tmp_manifest = NULL;
            }
            else
            {
               pgmoneta_delete_directory(tmp_dir);
            }
            free(tmp_manifest);
         }
      }
   }
   if (upload_manifest(ssl, socket, manifest_path))
   {
      pgmoneta_log_error("Fail to upload manifest to server %s", config->common.servers[server].name);
      goto error;
   }
   // receive and ignore the result set for UPLOAD_MANIFEST
   if (pgmoneta_consume_data_row_messages(server, ssl, socket, buffer, &response))
   {
      goto error;
   }
   pgmoneta_free_query_response(response);
   response = NULL;

   tag = pgmoneta_append(tag, "pgmoneta_");
   tag = pgmoneta_append(tag, label);

   pgmoneta_create_base_backup_message(config->common.servers[server].version, true, tag, true,
                                       max_rate,
                                       config->compression_type, config->compression_level,
                                       pgmoneta_is_progress_enabled(server), &basebackup_msg);

   status = pgmoneta_write_message(ssl, socket, basebackup_msg);
   if (status != MESSAGE_STATUS_OK)
   {
      goto error;
   }

   // Receive the first result set, which contains the WAL starting point
   if (pgmoneta_consume_data_row_messages(server, ssl, socket, buffer, &response))
   {
      goto error;
   }
   if (response == NULL || response->tuples == NULL)
   {
      pgmoneta_log_error("Backup: No WAL start position was returned for %s", config->common.servers[server].name);
      goto error;
   }
   memset(startpos, 0, sizeof(startpos));
   memcpy(startpos, response->tuples[0].data[0], strlen(response->tuples[0].data[0]));
   start_timeline = atoi(response->tuples[0].data[1]);
   pgmoneta_free_query_response(response);
   response = NULL;

   pgmoneta_mkdir(backup_base);

   if (pgmoneta_receive_archive_stream(server, ssl, socket, buffer, backup_base, tablespaces))
   {
      pgmoneta_log_error("Incremental backup: Could not backup %s", config->common.servers[server].name);

      backup->valid = VALID_FALSE;
      pgmoneta_snprintf(backup->label, sizeof(backup->label), "%s", label);
      if (pgmoneta_save_info(server_backup, backup))
      {
         pgmoneta_log_error("Incremental backup: Could not save backup %s", label);
         goto error;
      }

      goto error;
   }

   // Receive the final result set, which contains the WAL ending point
   if (pgmoneta_consume_data_row_messages(server, ssl, socket, buffer, &response))
   {
      goto error;
   }
   if (response == NULL || response->tuples == NULL)
   {
      pgmoneta_log_error("Backup: No WAL end position was returned for %s", config->common.servers[server].name);
      goto error;
   }
   memset(endpos, 0, sizeof(endpos));
   memcpy(endpos, response->tuples[0].data[0], strlen(response->tuples[0].data[0]));
   end_timeline = atoi(response->tuples[0].data[1]);
   pgmoneta_free_query_response(response);
   response = NULL;

   // remove backup_label.old if it exists
   memset(old_label_path, 0, MAX_PATH);
   if (pgmoneta_ends_with(backup_base, "/"))
   {
      pgmoneta_snprintf(old_label_path, MAX_PATH, "%sdata/%s", backup_base, "backup_label.old");
   }
   else
   {
      pgmoneta_snprintf(old_label_path, MAX_PATH, "%s/data/%s", backup_base, "backup_label.old");
   }

   if (pgmoneta_exists(old_label_path))
   {
      if (pgmoneta_exists(old_label_path))
      {
         pgmoneta_delete_file(old_label_path, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", old_label_path);
      }
   }

   // receive and ignore the last result set, it's just a summary
   pgmoneta_consume_data_row_messages(server, ssl, socket, buffer, &response);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   basebackup_elapsed_time = pgmoneta_compute_duration(start_t, end_t);
   hours = (int)basebackup_elapsed_time / 3600;
   minutes = ((int)basebackup_elapsed_time % 3600) / 60;
   seconds = (int)basebackup_elapsed_time % 60 + (basebackup_elapsed_time - ((long)basebackup_elapsed_time));

   memset(&elapsed[0], 0, sizeof(elapsed));
   sprintf(&elapsed[0], "%02i:%02i:%.4f", hours, minutes, seconds);

   pgmoneta_log_debug("Incremental Backup: %s/%s (Elapsed: %s)", config->common.servers[server].name, label, &elapsed[0]);

   if (pgmoneta_backup_size(server, label, incremental_label, &size, &biggest_file_size))
   {
      pgmoneta_log_error("Incremental Backup: Could not get incremental size for %s", config->common.servers[server].name);
      goto error;
   }
   pgmoneta_read_wal(backup_data, &wal);
   pgmoneta_read_checkpoint_info(backup_data, &chkptpos);

   backup->valid = VALID_TRUE;
   pgmoneta_snprintf(backup->label, sizeof(backup->label), "%s", label);
   backup->number_of_tablespaces = 0;
   backup->compression = config->compression_type;
   backup->encryption = config->common.encryption;
   pgmoneta_snprintf(backup->wal, sizeof(backup->wal), "%s", wal);
   backup->restore_size = size;
   backup->biggest_file_size = biggest_file_size;
   backup->major_version = atoi(version);
   backup->minor_version = atoi(minor_version);
   backup->keep = false;
   sscanf(startpos, "%X/%X", &backup->start_lsn_hi32, &backup->start_lsn_lo32);
   sscanf(endpos, "%X/%X", &backup->end_lsn_hi32, &backup->end_lsn_lo32);
   backup->start_timeline = start_timeline;
   backup->end_timeline = end_timeline;
   backup->basebackup_elapsed_time = basebackup_elapsed_time;

   backup->type = TYPE_INCREMENTAL;
   pgmoneta_snprintf(backup->parent_label, sizeof(backup->parent_label), "%s", incremental_label);

   // in case of parsing error
   if (chkptpos != NULL)
   {
      sscanf(chkptpos, "%X/%X", &backup->checkpoint_lsn_hi32, &backup->checkpoint_lsn_lo32);
   }

   current_tablespace = tablespaces;
   backup->number_of_tablespaces = 0;

   while (current_tablespace != NULL && backup->number_of_tablespaces < MAX_NUMBER_OF_TABLESPACES)
   {
      int i = backup->number_of_tablespaces;

      pgmoneta_snprintf(backup->tablespaces[i], sizeof(backup->tablespaces[i]), "tblspc_%s", current_tablespace->name);
      pgmoneta_snprintf(backup->tablespaces_oids[i], sizeof(backup->tablespaces_oids[i]), "%u", current_tablespace->oid);
      pgmoneta_snprintf(backup->tablespaces_paths[i], sizeof(backup->tablespaces_paths[i]), "%s", current_tablespace->path);

      backup->number_of_tablespaces++;
      current_tablespace = current_tablespace->next;
   }

   if (pgmoneta_save_info(server_backup, backup))
   {
      pgmoneta_log_error("Backup: Could not save backup %s", label);
      goto error;
   }
   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   pgmoneta_memory_destroy();
   pgmoneta_memory_stream_buffer_free(buffer);
   pgmoneta_free_tablespaces(tablespaces);
   pgmoneta_free_message(basebackup_msg);
   pgmoneta_free_message(tablespace_msg);
   pgmoneta_free_query_response(response);
   free(manifest_path);
   if (staged_manifest_dir != NULL)
   {
      pgmoneta_delete_directory(staged_manifest_dir);
      free(staged_manifest_dir);
   }
   free(chkptpos);
   free(tag);
   free(wal);

   return 0;

error:

   if (backup_base == NULL)
   {
      backup_base = pgmoneta_get_server_backup_identifier(server, label);
   }

   if (pgmoneta_exists(backup_base))
   {
      pgmoneta_delete_directory(backup_base);
   }

   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   pgmoneta_memory_destroy();
   pgmoneta_memory_stream_buffer_free(buffer);
   pgmoneta_free_message(tablespace_msg);
   pgmoneta_free_tablespaces(tablespaces);
   pgmoneta_free_message(basebackup_msg);
   pgmoneta_free_query_response(response);
   free(manifest_path);
   if (staged_manifest_dir != NULL)
   {
      pgmoneta_delete_directory(staged_manifest_dir);
      free(staged_manifest_dir);
   }
   free(chkptpos);
   free(tag);
   free(wal);

   return 1;
}

static int
incr_backup_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;
   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);

   if (config->common.servers[server].version < 17)
   {
      return incr_backup_execute_14_to_16(name, nodes);
   }
   else
   {
      return incr_backup_execute_17_plus(name, nodes);
   }
}

static size_t
get_incremental_header_size(uint32_t num_incr_blocks)
{
   size_t result;

   /*
      compute header size
      (magic_number, truncation block length, block count) followed by block numbers
    */
   result = 3 * sizeof(uint32_t) + (sizeof(block_number) * num_incr_blocks);
   /* round the header to a multiple of Block Size */
   if ((num_incr_blocks > 0) && (result % block_size != 0))
   {
      result += block_size - (result % block_size);
   }

   return result;
}

static size_t
get_incremental_file_size(uint32_t num_incr_blocks)
{
   size_t result;

   result = get_incremental_header_size(num_incr_blocks);
   result += block_size * num_incr_blocks;

   return result;
}

static int
compare_block_numbers(const void* a, const void* b)
{
   block_number aa = *(block_number*)a;
   block_number bb = *(block_number*)b;

   if (aa < bb)
   {
      return -1;
   }
   else if (aa > bb)
   {
      return 1;
   }
   return 0;
}

static int
create_standard_directories(SSL* ssl, int socket, char* backup_base, struct tablespace* tb, char*** p, size_t** s, int* c)
{
   struct query_response* qr = NULL;
   struct tablespace* tblspc = NULL;
   char link_path[MAX_PATH];
   char directory[MAX_PATH];
   char** paths = NULL;
   size_t* sizes = NULL;
   int count = 0;

   /* get all the paths */
   pgmoneta_ext_get_files(ssl, socket, ".", &qr);
   if (qr != NULL && qr->number_of_columns == 3)
   {
      paths = get_paths(backup_base, tb, qr, &sizes, &count);
      if (paths == NULL)
      {
         pgmoneta_log_error("Incremental backup: Failed to list the files of the data directory");
         goto error;
      }
   }
   else
   {
      pgmoneta_log_warn("Retrieving extra files: Query failed");
      goto error;
   }

   /* create symlinks for tablespaces */
   tblspc = tb;
   while (tblspc != NULL)
   {
      memset(link_path, 0, sizeof(link_path));
      memset(directory, 0, sizeof(directory));

      if (pgmoneta_ends_with(backup_base, "/"))
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%sdata/pg_tblspc/%d", backup_base, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%stblspc_%s/", backup_base, tblspc->name);
      }
      else
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%s/data/pg_tblspc/%d", backup_base, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%s/tblspc_%s/", backup_base, tblspc->name);
      }
      unlink(link_path);
      pgmoneta_symlink_file(link_path, directory);
      tblspc = tblspc->next;
   }

   *p = paths;
   *s = sizes;
   *c = count;

   pgmoneta_free_query_response(qr);
   return 0;
error:
   if (paths)
   {
      for (int i = 0; i < count; i++)
      {
         free(paths[i]);
      }
      free(paths);
   }
   free(sizes);
   pgmoneta_free_query_response(qr);
   return 1;
}

static void
free_string_array(char** arr, int count)
{
   if (arr)
   {
      for (int i = 0; i < count; i++)
      {
         free(arr[i]);
      }
      free(arr);
      arr = NULL;
   }
}

static int
add_incremental_label_fields(char* label_file_path, char* prev_data)
{
   char label[MAX_PATH];
   char read_buffer[MAX_PATH];
   char* write_buffer = NULL;
   FILE* label_file = NULL;
   FILE* prev_label_file = NULL;

   memset(label, 0, MAX_PATH);
   pgmoneta_snprintf(label, MAX_PATH, "%s/backup_label", prev_data);

   if (pgmoneta_fopen_secure(label_file_path, "a", &label_file))
   {
      pgmoneta_log_error("Unable to open backup_label file: %s", label_file_path);
      goto error;
   }

   if (pgmoneta_fopen_secure(label, "r", &prev_label_file))
   {
      pgmoneta_log_error("Unable to open backup_label file: %s", label);
      goto error;
   }
   while (fgets(read_buffer, sizeof(read_buffer), prev_label_file) != NULL)
   {
      if (pgmoneta_starts_with(read_buffer, "START WAL LOCATION"))
      {
         char buf[MAX_PATH];

         memset(buf, 0, sizeof(buf));
         /* buf holds MAX_PATH bytes */
         if (sscanf(read_buffer, "START WAL LOCATION: %1023s\n", buf) != 1)
         {
            pgmoneta_log_error("Error parsing start wal location");
            goto error;
         }

         write_buffer = pgmoneta_append(write_buffer, "INCREMENTAL FROM LSN: ");
         write_buffer = pgmoneta_append(write_buffer, buf);
         write_buffer = pgmoneta_append(write_buffer, "\n");

         if (fwrite(write_buffer, 1, strlen(write_buffer), label_file) != strlen(write_buffer))
         {
            pgmoneta_log_error("Error writing line to: %s", label_file_path);
            goto error;
         }
         free(write_buffer);
         write_buffer = NULL;
      }
      if (pgmoneta_starts_with(read_buffer, "START TIMELINE"))
      {
         char buf[MAX_PATH];

         memset(buf, 0, sizeof(buf));
         /* buf holds MAX_PATH bytes */
         if (sscanf(read_buffer, "START TIMELINE: %1023s\n", buf) != 1)
         {
            pgmoneta_log_error("Error parsing start timeline");
            goto error;
         }

         write_buffer = pgmoneta_append(write_buffer, "INCREMENTAL FROM TLI: ");
         write_buffer = pgmoneta_append(write_buffer, buf);
         write_buffer = pgmoneta_append(write_buffer, "\n");

         if (fwrite(write_buffer, 1, strlen(write_buffer), label_file) != strlen(write_buffer))
         {
            pgmoneta_log_error("Error writing line to: %s", label_file_path);
            goto error;
         }
         free(write_buffer);
         write_buffer = NULL;
      }
      memset(read_buffer, 0, sizeof(read_buffer));
   }

   fclose(prev_label_file);
   prev_label_file = NULL;
   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(label_file) != 0)
   {
      pgmoneta_log_error("Incremental backup: could not write %s: %s", label_file_path, strerror(errno));
      label_file = NULL;
      goto error;
   }
   return 0;
error:
   if (label_file)
   {
      fflush(label_file);
      fclose(label_file);
   }
   if (prev_label_file)
   {
      fclose(prev_label_file);
   }
   free(write_buffer);
   return 1;
}

static int
parse_relation_file(char* backup_data, char* rel_file_path, struct rel_file_locator* r, enum fork_number* f, int* s)
{
   char** results = NULL;
   int count = 0;
   char* base_directory_path = NULL;
   char* relation_file = NULL;
   struct rel_file_locator rlocator = {0};
   enum fork_number frk = MAIN_FORKNUM;
   int segno = 0;

   /* split the file path */
   if (pgmoneta_split(rel_file_path, &results, &count, '/'))
   {
      pgmoneta_log_error("Cannot split the file: %s with delimiter '/'", rel_file_path);
      goto error;
   }

   if (count < 2)
   {
      pgmoneta_log_error("Invalid relation path: %s", rel_file_path);
      goto error;
   }

   if (pgmoneta_compare_string(results[0], "base"))
   {
      /*
          Parse the database path

          file_format: base/<dboid>/<relation_file_format>
       */
      if (count < 3)
      {
         pgmoneta_log_error("Invalid base relation path: %s", rel_file_path);
         goto error;
      }

      rlocator.spcOid = SPCOID_PG_DEFAULT;
      rlocator.dbOid = pgmoneta_atoi(results[1]);
      relation_file = pgmoneta_append(relation_file, results[2]);

      /* create directory */
      base_directory_path = pgmoneta_append(base_directory_path, backup_data);
      base_directory_path = pgmoneta_append(base_directory_path, "/base/");
      base_directory_path = pgmoneta_append(base_directory_path, results[1]);

      pgmoneta_mkdir(base_directory_path);
   }
   else if (pgmoneta_compare_string(results[0], "global"))
   {
      rlocator.spcOid = SPCOID_PG_GLOBAL;
      rlocator.dbOid = 0;
      relation_file = pgmoneta_append(relation_file, results[1]);
   }
   else if (pgmoneta_compare_string(results[0], "pg_tblspc"))
   {
      if (count < 5)
      {
         pgmoneta_log_error("Invalid tablespace relation path: %s", rel_file_path);
         goto error;
      }

      rlocator.spcOid = pgmoneta_atoi(results[1]);
      rlocator.dbOid = pgmoneta_atoi(results[3]);
      relation_file = pgmoneta_append(relation_file, results[4]);

      /* create directory */
      base_directory_path = pgmoneta_format_and_append(base_directory_path, "%s%spg_tblspc/%s/%s/%s",
                                                       backup_data,
                                                       pgmoneta_ends_with(backup_data, "/") ? "" : "/",
                                                       results[1], results[2], results[3]);
      if (pgmoneta_mkdir(base_directory_path))
      {
         pgmoneta_log_error("Incremental backup: Failed to create tablespace directory: %s", base_directory_path);
         goto error;
      }
   }
   else
   {
      // do nothing
      goto done;
   }

   free_string_array(results, count);
   /*
       Parse the relation file

       relation_file_format: <relation_file_oid>_<fork_identifier>.<segment_number>

       - fork_identifier: tells us about the variant of the relation file (heap/index)
           - main data file
           - free space map file (`_fsm`)
           - visibility map file (`_vm`)
           - init file (`_init`)

       - segment_number: When a table or index exceeds 1 GB, it is divided into
       gigabyte-sized segments. The first segment's file name is the same as the filenode;
       subsequent segments are named filenode.1, filenode.2, etc. This arrangement avoids
       problems on platforms that have file size limitations.
    */

   /* parse seg number */
   if (pgmoneta_split(relation_file, &results, &count, '.'))
   {
      pgmoneta_log_error("Cannot split the file: %s with delimiter '.'", rel_file_path);
      goto error;
   }

   if (count == 2)
   {
      segno = pgmoneta_atoi(results[1]);
   }
   free(relation_file);
   relation_file = NULL;

   relation_file = pgmoneta_append(relation_file, results[0]);

   /* parse forknumber */
   free_string_array(results, count);

   if (pgmoneta_split(relation_file, &results, &count, '_'))
   {
      pgmoneta_log_error("Cannot split the file: %s with delimiter '_'", rel_file_path);
      goto error;
   }

   if (count == 2)
   {
      if (pgmoneta_compare_string(results[1], "fsm"))
      {
         frk = FSM_FORKNUM;
      }
      else if (pgmoneta_compare_string(results[1], "vm"))
      {
         frk = VISIBILITYMAP_FORKNUM;
      }
      else if (pgmoneta_compare_string(results[1], "init"))
      {
         frk = INIT_FORKNUM;
      }
      else
      {
         pgmoneta_log_error("Invalid fork number: %s encountered", results[1]);
         goto error;
      }
   }

   rlocator.relNumber = pgmoneta_atoi(results[0]);

   *r = rlocator;
   *f = frk;
   *s = segno;
done:
   free_string_array(results, count);
   free(relation_file);
   free(base_directory_path);
   return 0;
error:
   free_string_array(results, count);
   free(relation_file);
   free(base_directory_path);
   return 1;
}

static int
write_incremental_file(SSL* ssl, int socket, char* base,
                       char* relative_filename, uint32_t num_incr_blocks,
                       block_number* incr_blocks, uint32_t truncation_block_length, bool empty)
{
   FILE* file = NULL;
   size_t expected_file_size;
   uint32_t magic = INCREMENTAL_MAGIC;
   char* filepath = NULL;
   size_t padding_length = 0;
   size_t padding_bytes = 0;
   size_t bytes_written = 0;

   if (get_backup_file_path(base, relative_filename, true, &filepath))
   {
      pgmoneta_log_error("Couldn't get backup file path corresponding to the relative file: %s", relative_filename);
      goto error;
   }

   /* Open the file in write mode, if not present create one */
   if (pgmoneta_fopen_secure(filepath, "w+", &file))
   {
      pgmoneta_log_error("Write incremental file: failed to open the file at %s", relative_filename);
      goto error;
   }

   /* Write the file header */
   bytes_written += fwrite(&magic, 1, sizeof(magic), file);
   bytes_written += fwrite(&num_incr_blocks, 1, sizeof(num_incr_blocks), file);
   bytes_written += fwrite(&truncation_block_length, 1, sizeof(truncation_block_length), file);

   if (empty)
   {
      goto done;
   }

   bytes_written += fwrite(incr_blocks, 1, sizeof(block_number) * num_incr_blocks, file);

   if ((num_incr_blocks > 0) && (bytes_written % block_size != 0))
   {
      padding_length = (block_size - (bytes_written % block_size));
      if (write_padding(file, padding_length, &padding_bytes))
      {
         goto error;
      }
      bytes_written += padding_bytes;
   }

   if (bytes_written != get_incremental_header_size(num_incr_blocks))
   {
      pgmoneta_log_error("Write incremental file: failed to open the file at %s", relative_filename);
      goto error;
   }

   expected_file_size = get_incremental_file_size(num_incr_blocks);

   /*
       Request the blocks from the server. If the relation was truncated after the incremental
       workflow started we get fewer blocks than requested; the rest is padded with 0 below and
       WAL replay takes care of it later.
    */
   if (write_blocks(ssl, socket, file, relative_filename, incr_blocks, num_incr_blocks, &bytes_written))
   {
      goto error;
   }

   /* Handle truncation, by padding with 0 */
   padding_length = expected_file_size - bytes_written;
   if (write_padding(file, padding_length, &padding_bytes))
   {
      goto error;
   }
   bytes_written += padding_bytes;

done:
   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(file) != 0)
   {
      pgmoneta_log_error("Write incremental file: could not write %s: %s", filepath, strerror(errno));
      file = NULL;
      goto error;
   }
   free(filepath);
   return 0;

error:
   free(filepath);
   if (file != NULL)
   {
      fflush(file);
      fclose(file);
   }
   return 1;
}

static int
write_full_file(SSL* ssl, int socket, char* base,
                char* relative_filename, size_t expected_size)
{
   FILE* file = NULL;
   char* filepath = NULL;
   block_number* blocks = NULL;
   uint32_t num_blocks = 0;
   size_t bytes_written = 0;
   struct query_response* qr = NULL;
   void* data = NULL;
   size_t data_length = 0;

   if (expected_size % block_size)
   {
      pgmoneta_log_error("expected size: %ld is not block aligned for file: %s", expected_size, relative_filename);
      goto error;
   }

   if (get_backup_file_path(base, relative_filename, false, &filepath))
   {
      pgmoneta_log_error("Couldn't get backup file path corresponding to the relative file: %s", relative_filename);
      goto error;
   }

   /* Open the file in write mode, if not present create one */
   if (pgmoneta_fopen_secure(filepath, "w+", &file))
   {
      pgmoneta_log_error("Write full file: failed to open the file at %s", filepath);
      goto error;
   }

   if (expected_size > 0)
   {
      /* A relation file: copy the blocks it had when the directory was listed */
      num_blocks = expected_size / block_size;
      blocks = (block_number*)malloc(sizeof(block_number) * num_blocks);
      if (blocks == NULL)
      {
         goto error;
      }
      for (uint32_t i = 0; i < num_blocks; i++)
      {
         blocks[i] = i;
      }

      if (write_blocks(ssl, socket, file, relative_filename, blocks, num_blocks, &bytes_written))
      {
         goto error;
      }
   }
   else
   {
      /* Other files are small, copy them whole */
      if (pgmoneta_ext_get_file(ssl, socket, relative_filename, &qr) || qr == NULL || qr->tuples == NULL)
      {
         pgmoneta_log_error("Write full file: error fetching %s from the server", relative_filename);
         goto error;
      }

      if (qr->tuples->data[0] != NULL && strlen(qr->tuples->data[0]) > 0)
      {
         if (pgmoneta_base64_decode(qr->tuples->data[0], strlen(qr->tuples->data[0]), &data, &data_length))
         {
            pgmoneta_log_error("Write full file: invalid data for %s", relative_filename);
            goto error;
         }

         if (fwrite(data, 1, data_length, file) != data_length)
         {
            pgmoneta_log_error("Write full file: failed to write %s", relative_filename);
            goto error;
         }
      }
   }

   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(file) != 0)
   {
      pgmoneta_log_error("Write full file: could not write %s: %s", relative_filename, strerror(errno));
      file = NULL;
      goto error;
   }
   free(blocks);
   free(data);
   pgmoneta_free_query_response(qr);
   free(filepath);
   return 0;
error:
   free(blocks);
   free(data);
   pgmoneta_free_query_response(qr);
   free(filepath);
   if (file != NULL)
   {
      fflush(file);
      fclose(file);
   }
   return 1;
}

static int
get_backup_file_path(char* basedir, char* rel_file_name, bool incremental, char** fp)
{
   char* filepath = NULL;
   char* target_dir = NULL;
   char** results = NULL;
   char* rel_path = NULL;
   char* file_name = NULL;
   int count = 0;
   int oid = 0;

   rel_path = pgmoneta_get_parent_dir(rel_file_name);
   if (rel_path == NULL)
   {
      goto error;
   }

   if (pgmoneta_compare_string(rel_path, "."))
   {
      filepath = pgmoneta_append(filepath, basedir);
      if (!pgmoneta_ends_with(filepath, "/"))
      {
         filepath = pgmoneta_append_char(filepath, '/');
      }
      filepath = pgmoneta_append(filepath, "data");
      filepath = pgmoneta_append_char(filepath, '/');
      filepath = pgmoneta_append(filepath, rel_file_name);
      goto done;
   }

   file_name = pgmoneta_append(file_name, strrchr(rel_file_name, '/') + 1);

   if (pgmoneta_starts_with(rel_path, "pg_tblspc"))
   {
      if (pgmoneta_split(rel_path, &results, &count, '/'))
      {
         pgmoneta_log_error("Failed to split the string: %s", rel_file_name);
         goto error;
      }

      oid = pgmoneta_atoi(results[1]);
      filepath = pgmoneta_append(filepath, basedir);
      if (!pgmoneta_ends_with(filepath, "/"))
      {
         filepath = pgmoneta_append_char(filepath, '/');
      }
      filepath = pgmoneta_append(filepath, "data");
      filepath = pgmoneta_append_char(filepath, '/');
      filepath = pgmoneta_append(filepath, "pg_tblspc");
      filepath = pgmoneta_append_char(filepath, '/');
      filepath = pgmoneta_append_int(filepath, oid);

      if (!pgmoneta_is_symlink_valid(filepath))
      {
         pgmoneta_log_error("Encountered an invalid symlink in pg_tblspc: %s", filepath);
         goto error;
      }

      target_dir = pgmoneta_get_symlink(filepath);

      free(filepath);
      filepath = NULL;

      filepath = pgmoneta_append(filepath, target_dir);
      for (int i = 2; i < count; i++)
      {
         filepath = pgmoneta_append_char(filepath, '/');
         filepath = pgmoneta_append(filepath, results[i]);
      }
      free(target_dir);
      free_string_array(results, count);
   }
   else
   {
      filepath = pgmoneta_append(filepath, basedir);
      if (!pgmoneta_ends_with(filepath, "/"))
      {
         filepath = pgmoneta_append_char(filepath, '/');
      }
      filepath = pgmoneta_append(filepath, "data");
      filepath = pgmoneta_append_char(filepath, '/');
      filepath = pgmoneta_append(filepath, rel_path);
   }

   filepath = pgmoneta_append_char(filepath, '/');
   if (incremental)
   {
      filepath = pgmoneta_append(filepath, INCREMENTAL_PREFIX);
   }

   filepath = pgmoneta_append(filepath, file_name);

done:
   *fp = filepath;

   free(file_name);
   free(rel_path);
   return 0;
error:
   free(filepath);
   free(file_name);
   free(rel_path);
   free_string_array(results, count);
   return 1;
}

static int
write_padding(FILE* file, size_t padding_length, size_t* bw)
{
   size_t bytes_written = 0;
   size_t chunk;
   size_t written;

   /* Use a fixed-size zero buffer to minimize syscalls */
   char zero_byte_buf[DEFAULT_BURST] = {0};

   while (padding_length > 0)
   {
      chunk = padding_length < DEFAULT_BURST ? padding_length : DEFAULT_BURST;

      written = fwrite(zero_byte_buf, 1, chunk, file);
      if (written != chunk)
      {
         pgmoneta_log_error("Write incremental file: failed to write padding to file");
         goto error;
      }

      bytes_written += written;
      padding_length -= written;
   }

   *bw = bytes_written;

   return 0;
error:
   return 1;
}

static char**
get_paths(char* backup_base, struct tablespace* tb, struct query_response* response, size_t** s, int* c)
{
   char** paths = NULL;
   size_t* sizes = NULL;
   int count = 0;
   int idx = 0;
   char* dest_path = NULL;
   char* rel_path = NULL;
   struct tuple* tuple = NULL;
   struct art* init_forks = NULL;
   struct tablespace* tblspc = NULL;
   char** path_split_results = NULL;
   int path_split_count = 0;

   if (response == NULL || response->number_of_columns != 3)
   {
      goto error;
   }

   /* unlogged relations, recognised by their init fork: only the init fork is needed */
   if (pgmoneta_art_create(&init_forks))
   {
      goto error;
   }
   tuple = response->tuples;
   while (tuple != NULL)
   {
      if (pgmoneta_compare_string(tuple->data[1], "f") && pgmoneta_ends_with(tuple->data[0], "_init"))
      {
         dest_path = pgmoneta_append(dest_path, pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0]);
         dest_path[strlen(dest_path) - strlen("_init")] = '\0';
         pgmoneta_art_insert(init_forks, dest_path, (uintptr_t)true, ValueBool);
         free(dest_path);
         dest_path = NULL;
      }
      tuple = tuple->next;
   }

   /* count the number of server file and create any directory along the way */
   tuple = response->tuples;
   while (tuple != NULL)
   {
      if (is_excluded_path(pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0],
                           !pgmoneta_compare_string(tuple->data[1], "f")) ||
          (pgmoneta_compare_string(tuple->data[1], "f") &&
           is_unlogged_fork(pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0], init_forks)))
      {
         tuple = tuple->next;
         continue;
      }

      if (pgmoneta_compare_string(tuple->data[1], "f"))
      {
         count++;
         tuple = tuple->next;
         continue;
      }

      /* create the directory: tablespace directories go to tblspc_<name>, the rest to data */
      rel_path = pgmoneta_append(rel_path, pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0]);
      dest_path = pgmoneta_append(dest_path, backup_base);

      if (pgmoneta_starts_with(rel_path, "pg_tblspc/"))
      {
         if (pgmoneta_split(rel_path, &path_split_results, &path_split_count, '/'))
         {
            pgmoneta_log_error("Cannot split the file: %s with delimiter '/'", rel_path);
            goto error;
         }

         tblspc = tb;
         while (tblspc != NULL)
         {
            if ((unsigned int)pgmoneta_atoi(path_split_results[1]) == tblspc->oid)
            {
               dest_path = pgmoneta_append_char(dest_path, '/');
               dest_path = pgmoneta_append(dest_path, "tblspc_");
               dest_path = pgmoneta_append(dest_path, tblspc->name);
               break;
            }
            tblspc = tblspc->next;
         }

         for (int i = 2; i < path_split_count; i++)
         {
            dest_path = pgmoneta_append_char(dest_path, '/');
            dest_path = pgmoneta_append(dest_path, path_split_results[i]);
         }

         free_string_array(path_split_results, path_split_count);
         path_split_results = NULL;
         path_split_count = 0;
      }
      else
      {
         dest_path = pgmoneta_append(dest_path, "/data/");
         dest_path = pgmoneta_append(dest_path, rel_path);
      }

      if (pgmoneta_mkdir(dest_path))
      {
         pgmoneta_log_error("error creating directory: %s", dest_path);
         goto error;
      }

      free(dest_path);
      dest_path = NULL;
      free(rel_path);
      rel_path = NULL;
      tuple = tuple->next;
   }

   paths = (char**)calloc(count + 1, sizeof(char*));
   sizes = (size_t*)calloc(count + 1, sizeof(size_t));
   if (paths == NULL || sizes == NULL)
   {
      goto error;
   }

   /* get the server files */
   tuple = response->tuples;
   while (tuple != NULL && idx < count)
   {
      if (pgmoneta_compare_string(tuple->data[1], "f") &&
          !is_excluded_path(pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0], false) &&
          !is_unlogged_fork(pgmoneta_starts_with(tuple->data[0], "./") ? tuple->data[0] + 2 : tuple->data[0], init_forks))
      {
         if (pgmoneta_starts_with(tuple->data[0], "./"))
         {
            dest_path = pgmoneta_append(dest_path, tuple->data[0] + 2);
         }
         else
         {
            dest_path = pgmoneta_append(dest_path, tuple->data[0]);
         }

         sizes[idx] = strtoull(tuple->data[2], NULL, 10);
         paths[idx++] = dest_path;
         dest_path = NULL;
      }
      tuple = tuple->next;
   }

   *s = sizes;
   *c = count;

   pgmoneta_art_destroy(init_forks);
   return paths;
error:
   free(dest_path);
   free(rel_path);
   free_string_array(path_split_results, path_split_count);
   pgmoneta_art_destroy(init_forks);
   free(paths);
   free(sizes);
   return NULL;
}

static int
copy_wal_from_archive(char* start_wal_file, char* wal_dir, char* backup_data)
{
   char* pg_wal_dir = NULL;
   char* dst_file = NULL;
   char* src_file = NULL;
   /* bool active = false; */
   /* struct main_configuration* config; */

   /* config = (struct main_configuration*)shmem; */

   pg_wal_dir = pgmoneta_append(pg_wal_dir, backup_data);
   if (!pgmoneta_ends_with(pg_wal_dir, "/"))
   {
      pg_wal_dir = pgmoneta_append_char(pg_wal_dir, '/');
   }
   pg_wal_dir = pgmoneta_append(pg_wal_dir, "pg_wal/");

   struct deque* files = NULL;
   struct deque_iterator* it = NULL;

   /* if (atomic_compare_exchange_strong(&config->common.servers[srv].wal_repository, &active, true)) */
   /* { */
   if (pgmoneta_get_wal_files(wal_dir, &files))
   {
      pgmoneta_log_warn("Unable to get WAL segments under %s", wal_dir);
      /* atomic_store(&config->common.servers[srv].wal_repository, false); */
      goto error;
   }
   /*    atomic_store(&config->common.servers[srv].wal_repository, false); */
   /* } */
   /* else */
   /* { */
   /*    pgmoneta_log_debug("WAL: Did not get WAL repository lock for server %s", config->common.servers[srv].name); */
   /*    goto error; */
   /* } */

   pgmoneta_deque_iterator_create(files, &it);
   while (pgmoneta_deque_iterator_next(it))
   {
      char* file_name = (char*)it->value->data;
      if (strcmp(file_name, start_wal_file) >= 0)
      {
         dst_file = pgmoneta_append(dst_file, pg_wal_dir);
         dst_file = pgmoneta_append(dst_file, file_name);
         src_file = pgmoneta_append(src_file, wal_dir);
         src_file = pgmoneta_append(src_file, file_name);

         if (!pgmoneta_is_file(src_file))
         {
            char* current = NULL;

            /* compressed or encrypted since the directory was listed */
            if (find_wal_segment(wal_dir, file_name, &current))
            {
               pgmoneta_log_warn("WAL segment %s does not exist in source", file_name);
               goto error;
            }

            free(dst_file);
            free(src_file);
            dst_file = NULL;
            src_file = NULL;
            dst_file = pgmoneta_append(dst_file, pg_wal_dir);
            dst_file = pgmoneta_append(dst_file, current);
            src_file = pgmoneta_append(src_file, wal_dir);
            src_file = pgmoneta_append(src_file, current);
            free(current);
         }

         // copy and extract
         if (pgmoneta_extract_file(src_file, 0, true, NULL, &dst_file))
         {
            goto error;
         }

         free(dst_file);
         free(src_file);
         dst_file = NULL;
         src_file = NULL;
      }
   }
   pgmoneta_deque_iterator_destroy(it);
   it = NULL;

   pgmoneta_deque_destroy(files);
   free(pg_wal_dir);
   return 0;
error:
   pgmoneta_deque_destroy(files);
   pgmoneta_deque_iterator_destroy(it);
   free(dst_file);
   free(src_file);
   free(pg_wal_dir);
   return 1;
}

static int
wait_for_wal_switch(int server, char* wal_dir, char* wal_file)
{
   int loop = 1;
   struct deque* files = NULL;
   struct deque_iterator* it = NULL;
   /* bool active = false; */
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   while (loop)
   {
      files = NULL;
      /* if (atomic_compare_exchange_strong(&config->common.servers[srv].wal_repository, &active, true)) */
      /* { */
      if (pgmoneta_get_wal_files(wal_dir, &files))
      {
         pgmoneta_log_warn("Unable to get WAL segments under %s", wal_dir);
         /* atomic_store(&config->common.servers[srv].wal_repository, false); */
         goto error;
      }
      /*    atomic_store(&config->common.servers[srv].wal_repository, false); */
      /* } */
      /* else */
      /* { */
      /*    pgmoneta_log_debug("WAL: Did not get WAL repository lock for server %s", config->common.servers[srv].name); */
      /*    goto error; */
      /* } */

      pgmoneta_deque_iterator_create(files, &it);
      while (pgmoneta_deque_iterator_next(it))
      {
         char* file_name = (char*)it->value->data;
         /* the segment may already be compressed or encrypted */
         if (pgmoneta_starts_with(file_name, wal_file) && !pgmoneta_ends_with(file_name, ".partial"))
         {
            loop = 0;
         }
      }
      pgmoneta_deque_iterator_destroy(it);
      it = NULL;

      pgmoneta_deque_destroy(files);
      files = NULL;

      if (loop)
      {
         /* the segment can only arrive through WAL streaming */
         if (!config->running || config->common.servers[server].wal_streaming <= 0 ||
             (kill(config->common.servers[server].wal_streaming, 0) == -1 && errno == ESRCH))
         {
            pgmoneta_log_error("WAL streaming is not running for %s", config->common.servers[server].name);
            goto error;
         }
         SLEEP(100000000L);
      }
   }

   return 0;
error:
   pgmoneta_deque_destroy(files);
   pgmoneta_deque_iterator_destroy(it);
   return 1;
}

static int
send_upload_manifest(SSL* ssl, int socket)
{
   struct message* msg = NULL;
   int status;
   pgmoneta_create_query_message("UPLOAD_MANIFEST", &msg);
   status = pgmoneta_write_message(ssl, socket, msg);
   if (status != MESSAGE_STATUS_OK)
   {
      goto error;
   }

   pgmoneta_free_message(msg);
   return 0;

error:
   pgmoneta_free_message(msg);
   return 1;
}

static int
upload_manifest(SSL* ssl, int socket, char* path)
{
   FILE* manifest = NULL;
   size_t nbytes = 0;
   char buffer[65536];

   manifest = fopen(path, "r");
   if (manifest == NULL)
   {
      pgmoneta_log_error("Upload manifest: failed to open manifest file at %s", path);
      goto error;
   }
   while ((nbytes = fread(buffer, 1, sizeof(buffer), manifest)) > 0)
   {
      if (pgmoneta_send_copy_data(ssl, socket, buffer, nbytes))
      {
         pgmoneta_log_error("Upload manifest: failed to send copy data");
         goto error;
      }
   }
   if (pgmoneta_send_copy_done_message(ssl, socket))
   {
      goto error;
   }

   if (manifest != NULL)
   {
      fclose(manifest);
   }
   return 0;

error:
   if (manifest != NULL)
   {
      fclose(manifest);
   }
   return 1;
}

static bool
is_excluded_path(char* path, bool is_dir)
{
   /* directories whose contents are not needed: the directory itself is kept */
   char* dirs[] = {"pg_stat_tmp/", "pg_replslot/", "pg_dynshmem/", "pg_notify/",
                   "pg_serial/", "pg_snapshots/", "pg_subtrans/", NULL};
   /* files left out wherever they are */
   char* files[] = {"postgresql.auto.conf.tmp", "current_logfiles.tmp", "backup_label",
                    "tablespace_map", "backup_manifest", "postmaster.pid", "postmaster.opts", NULL};
   char* name = strrchr(path, '/');

   name = name != NULL ? name + 1 : path;

   for (int i = 0; dirs[i] != NULL; i++)
   {
      if (pgmoneta_starts_with(path, dirs[i]))
      {
         return true;
      }
   }

   if (is_dir)
   {
      return false;
   }

   for (int i = 0; files[i] != NULL; i++)
   {
      if (pgmoneta_compare_string(name, files[i]))
      {
         return true;
      }
   }

   return pgmoneta_starts_with(name, "pg_internal.init");
}

static bool
is_unlogged_fork(char* path, struct art* init_forks)
{
   char* name = strrchr(path, '/');
   char* rest = NULL;
   char* key = NULL;
   size_t digits;
   bool found;

   name = name != NULL ? name + 1 : path;
   digits = strspn(name, "0123456789");
   if (digits == 0)
   {
      return false;
   }

   rest = name + digits;
   if (pgmoneta_starts_with(rest, "_fsm"))
   {
      rest += 4;
   }
   else if (pgmoneta_starts_with(rest, "_vm"))
   {
      rest += 3;
   }
   if (*rest == '.' && strlen(rest) > 1 && strspn(rest + 1, "0123456789") == strlen(rest + 1))
   {
      rest += strlen(rest);
   }
   if (*rest != '\0')
   {
      return false;
   }

   key = pgmoneta_append(key, path);
   key[(name - path) + digits] = '\0';
   found = pgmoneta_art_contains_key(init_forks, key);
   free(key);

   return found;
}

static int
find_wal_segment(char* wal_dir, char* wal_file, char** current)
{
   char segment[25];
   struct deque* files = NULL;
   struct deque_iterator* it = NULL;

   *current = NULL;

   memset(segment, 0, sizeof(segment));
   memcpy(segment, wal_file, strlen(wal_file) < 24 ? strlen(wal_file) : 24);

   if (pgmoneta_get_wal_files(wal_dir, &files))
   {
      goto error;
   }

   pgmoneta_deque_iterator_create(files, &it);
   while (*current == NULL && pgmoneta_deque_iterator_next(it))
   {
      char* name = (char*)it->value->data;

      if (pgmoneta_starts_with(name, segment) && !pgmoneta_ends_with(name, ".partial"))
      {
         *current = pgmoneta_append(*current, name);
      }
   }
   pgmoneta_deque_iterator_destroy(it);
   pgmoneta_deque_destroy(files);

   return *current == NULL ? 1 : 0;

error:
   pgmoneta_deque_destroy(files);
   return 1;
}

static int
load_backup_files(char* backup_base, struct art** files)
{
   char* manifest = NULL;
   char* key = NULL;
   char* name = NULL;
   struct deque* paths = NULL;
   struct deque_iterator* iter = NULL;
   struct art* f = NULL;

   *files = NULL;

   manifest = pgmoneta_append(manifest, backup_base);
   if (!pgmoneta_ends_with(manifest, "/"))
   {
      manifest = pgmoneta_append_char(manifest, '/');
   }
   manifest = pgmoneta_append(manifest, "backup.manifest");

   if (pgmoneta_manifest_get_paths(manifest, &paths))
   {
      goto error;
   }

   if (pgmoneta_art_create(&f))
   {
      goto error;
   }

   if (pgmoneta_deque_iterator_create(paths, &iter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      name = strrchr(iter->tag, '/');
      name = name != NULL ? name + 1 : iter->tag;

      if (pgmoneta_starts_with(name, INCREMENTAL_PREFIX))
      {
         key = pgmoneta_append_bytes(key, iter->tag, name - iter->tag, 0);
         key = pgmoneta_append(key, name + strlen(INCREMENTAL_PREFIX));
      }
      else
      {
         key = pgmoneta_append(key, iter->tag);
      }

      pgmoneta_art_insert(f, key, (uintptr_t)true, ValueBool);
      free(key);
      key = NULL;
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   free(manifest);

   *files = f;

   return 0;

error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   pgmoneta_art_destroy(f);
   free(manifest);

   return 1;
}

static int
write_blocks(SSL* ssl, int socket, FILE* file, char* relative_filename,
             block_number* blocks, uint32_t num_blocks, size_t* bytes_written)
{
   struct query_response* qr = NULL;
   void* data = NULL;
   size_t data_length = 0;
   uint32_t n = 0;

   for (uint32_t i = 0; i < num_blocks; i += n)
   {
      n = num_blocks - i < GET_BLOCKS_BATCH ? num_blocks - i : GET_BLOCKS_BATCH;

      if (pgmoneta_ext_get_blocks(ssl, socket, relative_filename, blocks + i, n, block_size, &qr) ||
          qr == NULL || qr->tuples == NULL)
      {
         pgmoneta_log_error("Write blocks: error fetching blocks of %s from the server", relative_filename);
         goto error;
      }

      data = NULL;
      data_length = 0;
      if (qr->tuples->data[0] != NULL && strlen(qr->tuples->data[0]) > 0 &&
          pgmoneta_base64_decode(qr->tuples->data[0], strlen(qr->tuples->data[0]), &data, &data_length))
      {
         pgmoneta_log_error("Write blocks: invalid block data for %s", relative_filename);
         goto error;
      }
      pgmoneta_free_query_response(qr);
      qr = NULL;

      if (data_length % block_size != 0)
      {
         pgmoneta_log_error("Write blocks: partial block in %s", relative_filename);
         goto error;
      }

      if (data_length > 0 && fwrite(data, 1, data_length, file) != data_length)
      {
         pgmoneta_log_error("Write blocks: failed to write %s", relative_filename);
         goto error;
      }
      *bytes_written += data_length;
      free(data);
      data = NULL;

      /* Fewer blocks than requested: the relation was truncated */
      if (data_length < (size_t)n * block_size)
      {
         break;
      }
   }

   return 0;

error:
   free(data);
   pgmoneta_free_query_response(qr);
   return 1;
}

static int
write_empty_file(char* base, char* relative_filename)
{
   char* filepath = NULL;
   FILE* file = NULL;

   if (get_backup_file_path(base, relative_filename, false, &filepath))
   {
      pgmoneta_log_error("Write empty file: failed to get the path of %s", relative_filename);
      return 1;
   }

   if (pgmoneta_fopen_secure(filepath, "w", &file))
   {
      pgmoneta_log_error("Write empty file: failed to create %s", relative_filename);
      free(filepath);
      return 1;
   }

   fclose(file);
   free(filepath);
   return 0;
}

static bool
has_get_blocks(SSL* ssl, int socket)
{
   struct message* msg = NULL;
   struct query_response* qr = NULL;
   bool found = false;

   pgmoneta_create_query_message("SELECT 1 FROM pg_proc WHERE proname = 'pgmoneta_ext_get_blocks' AND has_function_privilege(oid, 'EXECUTE');", &msg);
   if (msg != NULL && !pgmoneta_query_execute(ssl, socket, msg, &qr) && qr != NULL && qr->tuples != NULL)
   {
      found = true;
   }

   pgmoneta_free_message(msg);
   pgmoneta_free_query_response(qr);
   return found;
}
