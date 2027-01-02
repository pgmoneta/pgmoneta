/*
 * Copyright (C) 2027 The pgmoneta community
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
#include <aes.h>
#include <brt.h>
#include <compression.h>
#include <files.h>
#include <json.h>
#include <logging.h>
#include <utils.h>
#include <wal.h>
#include <walfile.h>
#include <walfile/pg_control.h>
#include <walfile/rmgr.h>
#include <walfile/rm.h>
#include <walfile/rm_database.h>
#include <walfile/rm_storage.h>
#include <walfile/rm_xact.h>
#include <walfile/wal_reader.h>
#include <walbridge/wal_store.h>

/* system */
#include <assert.h>
#include <inttypes.h>
#include <libgen.h>
#include <stdint.h>
#include <string.h>

struct server* server_config;
static uint16_t current_wal_magic = 0;

void
pgmoneta_wal_set_current_magic(uint16_t magic_value)
{
   current_wal_magic = magic_value;
}

uint16_t
pgmoneta_wal_get_current_magic(void)
{
   return current_wal_magic;
}

static int decode_xlog_record(char* buffer, struct decoded_xlog_record* decoded, struct xlog_record* record, uint32_t block_size, uint16_t magic_value, xlog_rec_ptr lsn);
static void record_json(struct decoded_xlog_record* record, uint16_t magic_value, struct xid_timestamp_map* xid_ts_map, struct value** value);
static bool get_record_block_tag_extended(struct decoded_xlog_record* pRecord, int id, struct rel_file_locator* pLocator, enum fork_number* pNumber, block_number* pInt, buffer* pVoid);
static int magic_value_to_postgres_version(uint16_t magic_value);
static int compare_xid_timestamp_entries(struct value* a, struct value* b);
static void xid_timestamp_entry_destroy(uintptr_t data);
static void pgmoneta_xid_timestamp_map_sort(struct xid_timestamp_map* map);
static int add_xid_and_subxacts_to_map(transaction_id main_xid, transaction_id* subxacts, int nsubxacts, timestamp_tz timestamp, struct xid_timestamp_map* map);
static int process_commit_record(struct xl_xact_commit* xlrec, uint8_t xl_info, transaction_id xid, bool use_v15_parser, struct xid_timestamp_map* map);
static int process_abort_record(struct xl_xact_abort* xlrec, uint8_t xl_info, transaction_id xid, bool use_v15_parser, struct xid_timestamp_map* map);

static bool is_included(char* rm, struct deque* rms, uint64_t s_lsn, uint64_t start_lsn, uint64_t e_lsn, uint64_t end_lsn,
                        uint32_t xid, struct deque* xids, char** included_objects, char* rm_desc, uint32_t xl_info, rmgr_id rm_id);

static bool xlog_record_get_block_tag(struct decoded_xlog_record* record, int block_id,
                                      struct rel_file_locator* rlocator, enum fork_number* frk,
                                      block_number* blkno);

static bool summarize_xlog_record(uint8_t info);
static void summarize_xact_record_l15(struct decoded_xlog_record* record, block_ref_table* brt);
static void summarize_xact_record_ge15(struct decoded_xlog_record* record, block_ref_table* brt);
static void summarize_smgr_record(struct decoded_xlog_record* record, block_ref_table* brt);
static void summarize_dbase_record(struct decoded_xlog_record* record, block_ref_table* brt);

/*
 * Return the file offset immediately following continuation data that starts
 * after first_header_size bytes in a WAL page.  xlp_rem_len counts record
 * bytes, not the short page headers inserted between those bytes.
 */
static uint32_t
continuation_end_offset(uint32_t rem_len, uint32_t block_size, uint32_t first_header_size)
{
   uint64_t offset = first_header_size;
   uint32_t remaining = rem_len;

   while (remaining > 0)
   {
      uint32_t in_page = offset % block_size;
      uint32_t available = block_size - in_page;
      uint32_t consumed = MIN(remaining, available);

      offset += consumed;
      remaining -= consumed;
      if (remaining > 0)
      {
         offset += SIZE_OF_XLOG_SHORT_PHD;
      }
   }

   return MAXALIGN(offset);
}

/*
 * A page that is expected to carry the rest of a record is valid only when it
 * is flagged XLP_FIRST_IS_CONTRECORD and has a non-zero xlp_rem_len.
 *
 * After a crash in the middle of a record that spans pages, PostgreSQL
 * abandons that record: the next page is written with
 * XLP_FIRST_IS_OVERWRITE_CONTRECORD (and no XLP_FIRST_IS_CONTRECORD) and
 * starts with an XLOG_OVERWRITE_CONTRECORD record. A never-written, zeroed
 * page fails the check as well. can_skip_abandoned_record() then decides
 * whether the caller may drop the incomplete record and resume after that
 * page's header, or must fail because the WAL is damaged.
 */
static bool
is_continuation_page(uint16_t xlp_info, uint32_t xlp_rem_len)
{
   return (xlp_info & XLP_FIRST_IS_CONTRECORD) != 0 && xlp_rem_len > 0;
}

/*
 * The overwrite-contrecord bit is 0x0008 up to PostgreSQL 18 (0x0004 was
 * XLP_BKP_REMOVABLE there) and 0x0004 from PostgreSQL 19 on.
 */
static bool
is_overwrite_contrecord_page(uint16_t xlp_info, int pg_version)
{
   uint16_t flag = (pg_version >= 19) ? XLP_FIRST_IS_OVERWRITE_CONTRECORD : XLP_FIRST_IS_OVERWRITE_CONTRECORD_V18;

   return (xlp_info & flag) != 0;
}

/*
 * Read the short page header at the current file position and leave the
 * cursor right after it (at SIZE_OF_XLOG_SHORT_PHD). Returns 0 on success.
 */
static int
read_short_page_header(FILE* file, struct xlog_page_header_data* header)
{
   if (fread(header, sizeof(struct xlog_page_header_data), 1, file) != 1)
   {
      return 1;
   }

   if (SIZE_OF_XLOG_SHORT_PHD > sizeof(struct xlog_page_header_data))
   {
      fseek(file, SIZE_OF_XLOG_SHORT_PHD - sizeof(struct xlog_page_header_data), SEEK_CUR);
   }

   return 0;
}

static void
log_abandoned_record(xlog_rec_ptr lsn, uint16_t xlp_info, int pg_version, char* path)
{
   pgmoneta_log_debug("wal_reader: record at %X/%X in %s is not continued on the next page (%s); skipping it",
                      LSN_FORMAT_ARGS(lsn), path,
                      is_overwrite_contrecord_page(xlp_info, pg_version) ? "overwrite contrecord" : "no contrecord flag");
}

/*
 * A record ran past the end of its page and the next page does not continue
 * it. PostgreSQL only writes new WAL after such a record when the primary
 * crashed mid-record, and then sets the overwrite-contrecord flag on that
 * page. A never-written, zeroed page (for example in a *.partial segment)
 * means the WAL ends here. In both cases the incomplete record is dropped.
 * Anything else is a damaged record: report it so the caller fails instead
 * of silently skipping every record that follows.
 */
static bool
can_skip_abandoned_record(xlog_rec_ptr lsn, struct xlog_page_header_data* header, int pg_version, char* path)
{
   if (header->xlp_magic == 0 || is_overwrite_contrecord_page(header->xlp_info, pg_version))
   {
      log_abandoned_record(lsn, header->xlp_info, pg_version, path);
      return true;
   }

   pgmoneta_log_error("wal_reader: record at %X/%X in %s is not continued on the next page, and that page is not an overwrite contrecord",
                      LSN_FORMAT_ARGS(lsn), path);
   return false;
}

bool
is_bimg_apply(uint8_t bimg_info)
{
   int BKPIMAGE_APPLY = 0x04;
   if (server_config->version >= 15)
   {
      BKPIMAGE_APPLY = 0x02;
   }
   return (bimg_info & BKPIMAGE_APPLY) != 0;
}

static int
magic_value_to_postgres_version(uint16_t magic_value)
{
   switch (magic_value)
   {
      case WAL_MAGIC_V13:
         return 13;
      case WAL_MAGIC_V14:
         return 14;
      case WAL_MAGIC_V15:
         return 15;
      case WAL_MAGIC_V16:
         return 16;
      case WAL_MAGIC_V17:
         return 17;
      case WAL_MAGIC_V18:
         return 18;
      case WAL_MAGIC_V19:
         return 19;
      default:
         return -1;
   }
}

bool
pgmoneta_wal_is_bkp_image_compressed(uint16_t magic_value, uint8_t bimg_info)
{
   if (magic_value_to_postgres_version(magic_value) >= 15)
   {
      return (bimg_info & (BKPIMAGE_COMPRESS_PGLZ | BKPIMAGE_COMPRESS_LZ4 | BKPIMAGE_COMPRESS_ZSTD)) != 0;
   }
   else
   {
      return ((bimg_info & BKPIMAGE_IS_COMPRESSED) != 0);
   }
}

static inline int
xlog_from_file_name(char* fname, timeline_id* tli, xlog_seg_no* logSegNo, int wal_segsz_bytes)
{
#define XLogSegmentsPerXLogId(wal_segsz_bytes) \
   (0x100000000UL / (wal_segsz_bytes))
   uint32_t log;
   uint32_t seg;
   int items_scanned;

   items_scanned = sscanf(fname, "%08X%08X%08X", tli, &log, &seg);
   if (items_scanned != 3)
   {
      return 1;
   }

   *logSegNo = (uint64_t)log * XLogSegmentsPerXLogId(wal_segsz_bytes) + seg;
   return 0;
}

char*
pgmoneta_wal_array_desc(char* buf, void* array, size_t elem_size, int count)
{
   if (count == 0)
   {
      buf = pgmoneta_format_and_append(buf, " []");
      return buf;
   }
   buf = pgmoneta_format_and_append(buf, " [");
   for (int i = 0; i < count; i++)
   {
      buf = pgmoneta_format_and_append(buf, "%u", *(offset_number*)((char*)array + elem_size * i));
      if (i < count - 1)
      {
         buf = pgmoneta_format_and_append(buf, ", ");
      }
   }
   buf = pgmoneta_format_and_append(buf, "]");
   return buf;
}

static void
read_all_page_headers(FILE* file, struct xlog_long_page_header_data* long_header, struct walfile* wal_file)
{
   int page_number = 1;
   while (true)
   {
      fseek(file, page_number * long_header->xlp_xlog_blcksz, SEEK_SET);
      struct xlog_page_header_data* page_header = NULL;
      page_header = malloc(SIZE_OF_XLOG_SHORT_PHD);
      size_t bytes_read = fread(page_header, SIZE_OF_XLOG_SHORT_PHD, 1, file);
      if (feof(file))
      {
         free(page_header);
         goto finish;
      }
      if (bytes_read != 1)
      {
         pgmoneta_log_error("Error: Failed to read the complete data");
         goto error;
      }
      pgmoneta_deque_add(wal_file->page_headers, NULL, (uintptr_t)page_header, ValueRef);
      page_number++;
   }
finish:
   return;
error:
   pgmoneta_log_fatal("Error: Could not read all page headers");
   return;
}

int
pgmoneta_validate_wal_filename(char* path, char** base_filename, xlog_seg_no* segno, int wal_size)
{
   char* wal_filename = NULL;
   char* temp = NULL;
   timeline_id test_tli = 0;
   xlog_seg_no test_logSegNo = 0;
   int seg_size = (wal_size > 0) ? wal_size : DEFAULT_WAL_SEGZ_BYTES;

   wal_filename = NULL;
   if (pgmoneta_copy_string(basename(path), &wal_filename))
   {
      return 1;
   }

   if (pgmoneta_ends_with(wal_filename, ".partial"))
   {
      temp = pgmoneta_remove_suffix(wal_filename, ".partial");
      free(wal_filename);
      wal_filename = temp;
   }

   uint32_t file_type = pgmoneta_extraction_get_file_type(wal_filename);
   if (file_type & (PGMONETA_FILE_TYPE_ENCRYPTED | PGMONETA_FILE_TYPE_COMPRESSED))
   {
      if (pgmoneta_extraction_strip_suffix(wal_filename, file_type, &temp))
      {
         free(wal_filename);
         return 1;
      }

      free(wal_filename);
      wal_filename = temp;
      temp = NULL;
   }

   if (xlog_from_file_name(wal_filename, &test_tli, &test_logSegNo, seg_size))
   {
      pgmoneta_log_trace("Invalid WAL file name: %s", path);
      free(wal_filename);
      return 1;
   }

   pgmoneta_log_trace("Valid WAL file name: %s (timeline: %u, segment: %" PRIu64 ")",
                      wal_filename, test_tli, test_logSegNo);

   if (segno != NULL)
   {
      *segno = test_logSegNo;
   }

   if (base_filename != NULL)
   {
      *base_filename = wal_filename;
   }
   else
   {
      free(wal_filename);
   }

   return 0;
}

int
pgmoneta_wal_parse_wal_file(char* path, int server, struct walfile* wal_file)
{
#define MALLOC(pointer, size)                                                  \
   pointer = malloc(size);                                                     \
   if (pointer == NULL)                                                        \
   {                                                                           \
      pgmoneta_log_fatal("Error: Could not allocate memory for %s", #pointer); \
      goto error;                                                              \
   }

   struct xlog_record* record = NULL;
   struct xlog_long_page_header_data* long_header = NULL;
   char* buffer = NULL;
   struct decoded_xlog_record* decoded = NULL;
   struct xlog_page_header_data* page_header = NULL;
   struct walinfo_configuration* config = NULL;
   timeline_id tli = 0;
   xlog_seg_no logSegNo = 0;
   xlog_rec_ptr base;
   int wal_segz_bytes = DEFAULT_WAL_SEGZ_BYTES;
   char* temp_buffer = NULL;
   bool initialized = false;
   int idx = 0;
   struct deque_iterator* iter = NULL;
   xlog_rec_ptr* lsn_array = NULL;
   size_t lsn_array_size = 0;
   size_t lsn_array_capacity = 100;
   FILE* file = NULL;
   struct xlog_page_header_data cont_header;
   bool abandoned = false;

   /* Allocate partial_record if not already allocated */
   if (partial_record == NULL)
   {
      partial_record = calloc(1, sizeof(struct partial_xlog_record));
      if (partial_record == NULL)
      {
         pgmoneta_log_fatal("Error: Could not allocate memory for partial_record");
         goto error;
      }
   }

   lsn_array = malloc(lsn_array_capacity * sizeof(xlog_rec_ptr));
   if (lsn_array == NULL)
   {
      pgmoneta_log_error("Error: Could not allocate memory for LSN array");
      goto error;
   }

   config = (struct walinfo_configuration*)shmem;

   if (pgmoneta_validate_wal_filename(path, NULL, NULL, 0))
   {
      pgmoneta_log_error("Error: Invalid WAL file name: %s", path);
      goto error;
   }

   file = fopen(path, "rb");
   if (file == NULL)
   {
      pgmoneta_log_fatal("Error: Could not open file %s", path);
      goto error;
   }

   // calculate the size of the file
   fseek(file, 0, SEEK_END);
   wal_segz_bytes = ftell(file);
   fseek(file, 0, SEEK_SET);

   MALLOC(long_header, SIZE_OF_XLOG_LONG_PHD);
   size_t bytes_read = fread(long_header, SIZE_OF_XLOG_LONG_PHD, 1, file);

   if (bytes_read < 1)
   {
      pgmoneta_log_error("Error: Failed to read the complete data");
      goto error;
   }

   int pg_version = magic_value_to_postgres_version(long_header->std.xlp_magic);

   if (pg_version == -1)
   {
      pgmoneta_log_error("Invalid PostgreSQL WAL magic number: 0x%04X in file %s",
                         long_header->std.xlp_magic, path);

      goto error;
   }

   if (long_header->xlp_xlog_blcksz < SIZE_OF_XLOG_LONG_PHD ||
       (long_header->xlp_xlog_blcksz & (long_header->xlp_xlog_blcksz - 1)) != 0)
   {
      pgmoneta_log_error("Invalid WAL block size (%u) in file %s",
                         long_header->xlp_xlog_blcksz, path);
      goto error;
   }

   if (long_header->xlp_seg_size < long_header->xlp_xlog_blcksz ||
       (long_header->xlp_seg_size & (long_header->xlp_seg_size - 1)) != 0 ||
       long_header->xlp_seg_size % long_header->xlp_xlog_blcksz != 0)
   {
      pgmoneta_log_error("Invalid WAL segment size (%u) for block size (%u) in file %s",
                         long_header->xlp_seg_size, long_header->xlp_xlog_blcksz, path);
      goto error;
   }

   /*
    * The segment size in the long page header is authoritative. The file
    * itself may be a partial (still-growing) segment.
    */
   wal_segz_bytes = long_header->xlp_seg_size;

   pgmoneta_log_trace("Valid PostgreSQL WAL magic number: 0x%04X (PostgreSQL %d) in file %s",
                      long_header->std.xlp_magic, pg_version, path);

   if (server == -1)
   {
      config->common.servers[0].version = pg_version;
      server_config = &config->common.servers[0];
   }
   else if (server >= 0 && server < NUMBER_OF_SERVERS)
   {
      server_config = &config->common.servers[server];
      if (server_config->version == 0)
      {
         server_config->version = pg_version;
      }
   }
   else
   {
      pgmoneta_log_error("Invalid server index: %d", server);
      goto error;
   }

   uint32_t next_record;
   xlog_rec_ptr rec_start = 0;
   xlog_rec_ptr partial_lsn = 0;
   int page_number = 0;
   unsigned long iter_count = 0;
   wal_file->long_phd = long_header;
   read_all_page_headers(file, wal_file->long_phd, wal_file);

   if (xlog_from_file_name(basename(path), &tli, &logSegNo, wal_segz_bytes))
   {
      pgmoneta_log_fatal("Failed to extract LSN from the filename");
      goto error;
   }
   XLOG_SEG_NO_OFFEST_TO_REC_PTR(logSegNo, 0, wal_segz_bytes, base);

   /*
    * A single XLOG record can physically span a segment boundary: PostgreSQL
    * writes the tail of such a record at the end of segment N and continues it
    * on the first page of segment N+1 (XLP_FIRST_IS_CONTRECORD). The previous
    * parse call saved that torn tail in partial_record so the immediate
    * successor segment can reconstruct the record. Consume the saved bytes only
    * when parsing the successor; anything else is stale state from a different
    * stream (or a torn, still-growing segment) and must be discarded.
    */
   if (partial_record->xlog_record != NULL || partial_record->data_buffer != NULL)
   {
      if (logSegNo == 0 || partial_record->from_seg != (logSegNo - 1))
      {
         free(partial_record->data_buffer);
         free(partial_record->xlog_record);
         partial_record->data_buffer = NULL;
         partial_record->xlog_record = NULL;
         partial_record->data_buffer_bytes_read = 0;
         partial_record->xlog_record_bytes_read = 0;
      }
   }

   /*
    * The saved tail can only be completed if this segment starts with its
    * continuation. If the primary crashed mid-record, this page instead
    * carries an overwrite contrecord (xlp_rem_len 0, no contrecord flag), and
    * gluing the saved bytes onto it would corrupt the first record here.
    */
   if ((partial_record->xlog_record != NULL || partial_record->data_buffer != NULL) &&
       !is_continuation_page(long_header->std.xlp_info, long_header->std.xlp_rem_len))
   {
      if (!can_skip_abandoned_record(partial_record->lsn, &long_header->std, pg_version, path))
      {
         goto error;
      }
      free(partial_record->data_buffer);
      free(partial_record->xlog_record);
      partial_record->data_buffer = NULL;
      partial_record->xlog_record = NULL;
      partial_record->data_buffer_bytes_read = 0;
      partial_record->xlog_record_bytes_read = 0;
      partial_record->from_seg = 0;
      partial_record->lsn = 0;
   }

   /*
    * A record header saved from the previous segment says how many bytes are
    * still missing, and the continuation must say the same (PostgreSQL's
    * "invalid contrecord length" check). A header that is itself split
    * across the segments is checked once it has been put back together.
    */
   if (partial_record->xlog_record != NULL && partial_record->xlog_record_bytes_read == SIZE_OF_XLOG_RECORD)
   {
      struct xlog_record* saved = (struct xlog_record*)partial_record->xlog_record;
      uint32_t got = SIZE_OF_XLOG_RECORD + (uint32_t)partial_record->data_buffer_bytes_read;

      if (saved->xl_tot_len != got + long_header->std.xlp_rem_len)
      {
         pgmoneta_log_error("wal_reader: invalid contrecord length %u (expected %u) for record at %X/%X in %s",
                            long_header->std.xlp_rem_len, saved->xl_tot_len - got,
                            LSN_FORMAT_ARGS(partial_record->lsn), path);
         goto error;
      }
   }

   if (long_header->std.xlp_rem_len > 0)
   {
      next_record = continuation_end_offset(long_header->std.xlp_rem_len,
                                            long_header->xlp_xlog_blcksz,
                                            SIZE_OF_XLOG_LONG_PHD);
      /*
       * The continuation data of a record from the previous segment starts
       * right after this segment's long page header, i.e. at file offset
       * SIZE_OF_XLOG_LONG_PHD, NOT at ftell(): read_all_page_headers() has
       * already moved the file cursor (to the segment end when a torn page is
       * present), so a cursor-relative offset would skip every record that
       * follows the continuation on page 0.
       */
      if (partial_record->xlog_record_bytes_read == 0)
      {
         decoded = malloc(sizeof(struct decoded_xlog_record));
         if (decoded == NULL)
         {
            pgmoneta_log_fatal("Error: Could not allocate memory for decoded");
            goto error;
         }
         decoded->partial = true;
         if (pgmoneta_deque_add(wal_file->records, NULL, (uintptr_t)decoded, ValueRef))
         {
            free(decoded);
            decoded = NULL;
            goto error;
         }
         decoded = NULL;
      }
      else
      {
         next_record = SIZE_OF_XLOG_LONG_PHD;
      }
   }
   else
   {
      next_record = SIZE_OF_XLOG_LONG_PHD;
   }
   long_header = NULL;
   fseek(file, next_record, SEEK_SET);
   while (true)
   {
      /*
       * Safety valve: a well-formed segment has far fewer than 1M records; an
       * infinite loop here is a parse bug, so log the last position and bail.
       */
      if (++iter_count > 1000000)
      {
         pgmoneta_log_error("wal_reader: parse loop detected after %lu iterations "
                            "next_record=%X page_number=%d feof=%d ferror=%d ftell=%ld",
                            (unsigned long)iter_count, next_record, page_number,
                            feof(file), ferror(file), ftell(file));
         goto finish;
      }
      // Check if next record is beyond the current page
      if (next_record >= (wal_file->long_phd->xlp_xlog_blcksz * (page_number + 1)))
      {
         page_number++;
         fseek(file, page_number * wal_file->long_phd->xlp_xlog_blcksz, SEEK_SET);
         MALLOC(page_header, SIZE_OF_XLOG_SHORT_PHD);
         bytes_read = fread(page_header, SIZE_OF_XLOG_SHORT_PHD, 1, file);
         if (feof(file))
         {
            decoded = calloc(1, sizeof(struct decoded_xlog_record));
            if (decoded == NULL)
            {
               pgmoneta_log_fatal("Error: Could not allocate memory for decoded");
               free(page_header);
               page_header = NULL;
               goto error;
            }
            decoded->partial = true;
            if (pgmoneta_deque_add(wal_file->records, NULL, (uintptr_t)decoded, ValueRef))
            {
               free(decoded);
               decoded = NULL;
               free(page_header);
               page_header = NULL;
               goto error;
            }
            decoded = NULL;
            free(page_header);
            page_header = NULL;
            goto finish;
         }
         if (bytes_read < 1)
         {
            pgmoneta_log_error("Error: Failed to read the complete data");
            free(page_header);
            page_header = NULL;
            goto error;
         }
         next_record = MAXALIGN(ftell(file) + page_header->xlp_rem_len);
         free(page_header);
         page_header = NULL;
         continue;
      }
      fseek(file, next_record, SEEK_SET);
      rec_start = next_record;

      // Check if record crosses the page boundary
      if (ftell(file) + SIZE_OF_XLOG_RECORD > wal_file->long_phd->xlp_xlog_blcksz * (page_number + 1))
      {
         MALLOC(temp_buffer, SIZE_OF_XLOG_RECORD);
         uint32_t end_of_page = (page_number + 1) * wal_file->long_phd->xlp_xlog_blcksz;
         bytes_read = fread(temp_buffer, 1, end_of_page - ftell(file), file);
         uint32_t header_bytes_on_page = (uint32_t)bytes_read;

         /* At the segment end this read hits EOF and the tail is saved below */
         if (read_short_page_header(file, &cont_header) == 0)
         {
            if (!is_continuation_page(cont_header.xlp_info, cont_header.xlp_rem_len))
            {
               if (!can_skip_abandoned_record(rec_start + base, &cont_header, pg_version, path))
               {
                  free(temp_buffer);
                  temp_buffer = NULL;
                  goto error;
               }
               free(temp_buffer);
               temp_buffer = NULL;
               page_number++;
               next_record = end_of_page + SIZE_OF_XLOG_SHORT_PHD;
               continue;
            }
            bytes_read += fread(temp_buffer + bytes_read, 1, SIZE_OF_XLOG_RECORD - bytes_read, file);
         }

         if (feof(file) && bytes_read != SIZE_OF_XLOG_RECORD)
         {
            /*
             * A segment that was switched early (XLOG_SWITCH) ends with zeros.
             * A zeroed tail is not the start of a record, so stop without
             * saving it, as for a full header with xl_tot_len 0.
             */
            if (bytes_read >= sizeof(uint32_t) && ((struct xlog_record*)temp_buffer)->xl_tot_len == 0)
            {
               free(temp_buffer);
               temp_buffer = NULL;
               decoded = NULL;
               goto finish;
            }

            /* Save split header */
            MALLOC(partial_record->xlog_record, SIZE_OF_XLOG_RECORD);
            memcpy(partial_record->xlog_record, temp_buffer, bytes_read);
            partial_record->xlog_record_bytes_read = bytes_read;
            partial_record->from_seg = logSegNo;
            partial_record->lsn = rec_start + base;
            free(temp_buffer);
            temp_buffer = NULL;
            decoded = NULL;
            goto finish;
         }

         assert(bytes_read == SIZE_OF_XLOG_RECORD);
         record = (struct xlog_record*)temp_buffer;
         temp_buffer = NULL;

         if (record->xl_tot_len != header_bytes_on_page + cont_header.xlp_rem_len)
         {
            pgmoneta_log_error("wal_reader: invalid contrecord length %u (expected %u) for record at %X/%X in %s",
                               cont_header.xlp_rem_len, record->xl_tot_len - header_bytes_on_page,
                               LSN_FORMAT_ARGS(rec_start + base), path);
            goto error;
         }
         page_number++;
      }
      else
      {
         if (partial_record->xlog_record != NULL)
         {
            MALLOC(record, SIZE_OF_XLOG_RECORD);
            if (partial_record->xlog_record_bytes_read != 0)
            {
               bytes_read = fread(partial_record->xlog_record + partial_record->xlog_record_bytes_read, 1, SIZE_OF_XLOG_RECORD - partial_record->xlog_record_bytes_read, file);
            }
            memcpy(record, partial_record->xlog_record, SIZE_OF_XLOG_RECORD);
            if (partial_record->xlog_record_bytes_read > 0 &&
                partial_record->xlog_record_bytes_read < SIZE_OF_XLOG_RECORD &&
                record->xl_tot_len != partial_record->xlog_record_bytes_read + wal_file->long_phd->std.xlp_rem_len)
            {
               pgmoneta_log_error("wal_reader: invalid contrecord length %u (expected %u) for record at %X/%X in %s",
                                  wal_file->long_phd->std.xlp_rem_len,
                                  record->xl_tot_len - (uint32_t)partial_record->xlog_record_bytes_read,
                                  LSN_FORMAT_ARGS(partial_record->lsn), path);
               goto error;
            }
            free(partial_record->xlog_record);
            partial_record->xlog_record = NULL;
            partial_record->xlog_record_bytes_read = 0;
            /*
             * The record began in the previous segment; use its true absolute
             * start LSN (saved when the tail was found) rather than deriving
             * one from this segment's offset.
             */
            partial_lsn = partial_record->lsn;
            partial_record->from_seg = 0;
            partial_record->lsn = 0;
            initialized = true;
         }
         else
         {
            MALLOC(record, SIZE_OF_XLOG_RECORD);
            bytes_read = fread(record, SIZE_OF_XLOG_RECORD, 1, file);
            if (bytes_read < 1)
            {
               /*
                * Not enough bytes remain for a complete record header: this is
                * the tail of a partial/incomplete segment (still being written),
                * so stop gracefully rather than failing the whole parse.
                */
               free(record);
               record = NULL;
               if (feof(file))
               {
                  goto finish;
               }
               pgmoneta_log_error("Error: Failed to read the complete data");
               goto error;
            }
         }
      }

      if (record->xl_tot_len == 0)
      {
         free(record);
         record = NULL;
         break;
      }
      if (record->xl_tot_len < SIZE_OF_XLOG_RECORD)
      {
         /*
          * A record can not be shorter than its own header. A smaller value is
          * corruption; computing the data length from it would underflow the
          * unsigned subtraction below and drive a multi-gigabyte allocation and
          * read. Stop the parse here, as with a zero-length record.
          */
         pgmoneta_log_error("Invalid WAL record length %u (expected at least %zu); stopping parse",
                            record->xl_tot_len, (size_t)SIZE_OF_XLOG_RECORD);
         free(record);
         record = NULL;
         break;
      }
      uint32_t data_length = record->xl_tot_len - SIZE_OF_XLOG_RECORD;
      next_record = ftell(file) + MAXALIGN(record->xl_tot_len - SIZE_OF_XLOG_RECORD);
      xlog_rec_ptr lsn = initialized ? partial_lsn : rec_start + base;
      uint32_t end_of_page = (page_number + 1) * wal_file->long_phd->xlp_xlog_blcksz;

      MALLOC(buffer, data_length);

      // Read record data, possibly across page boundaries
      {
         size_t bytes_read = 0;
         size_t total_bytes_read = 0;
         uint32_t remaining_data_length = data_length;

         /* The start of a record continued from the previous segment */
         if (partial_record->data_buffer_bytes_read != 0)
         {
            if (partial_record->data_buffer_bytes_read <= data_length)
            {
               memcpy(buffer, partial_record->data_buffer, partial_record->data_buffer_bytes_read);
               total_bytes_read = partial_record->data_buffer_bytes_read;
               remaining_data_length -= partial_record->data_buffer_bytes_read;
            }
            free(partial_record->data_buffer);
            partial_record->data_buffer = NULL;
            partial_record->data_buffer_bytes_read = 0;
         }

         bytes_read = fread(buffer + total_bytes_read, 1, MIN(remaining_data_length, end_of_page - ftell(file)), file);
         total_bytes_read += bytes_read;
         remaining_data_length -= bytes_read;
         while (remaining_data_length != 0)
         {
            if (feof(file))
            {
               /* Save xlog_record and any remaining split data */
               MALLOC(partial_record->xlog_record, SIZE_OF_XLOG_RECORD);
               memcpy(partial_record->xlog_record, record, SIZE_OF_XLOG_RECORD);
               partial_record->xlog_record_bytes_read = SIZE_OF_XLOG_RECORD;
               if (total_bytes_read != 0)
               {
                  MALLOC(partial_record->data_buffer, total_bytes_read);
                  memcpy(partial_record->data_buffer, buffer, total_bytes_read);
                  partial_record->data_buffer_bytes_read = total_bytes_read;
               }
               partial_record->from_seg = logSegNo;
               partial_record->lsn = rec_start + base;
               free(record);
               record = NULL;
               decoded = NULL;
               free(buffer);
               buffer = NULL;
               goto finish;
            }
            if (read_short_page_header(file, &cont_header))
            {
               if (feof(file))
               {
                  /* End of segment: the loop head saves the torn tail */
                  continue;
               }
               pgmoneta_log_error("Error: Failed to read the complete data");
               goto error;
            }
            page_number++;
            if (!is_continuation_page(cont_header.xlp_info, cont_header.xlp_rem_len))
            {
               if (!can_skip_abandoned_record(lsn, &cont_header, pg_version, path))
               {
                  goto error;
               }
               next_record = page_number * wal_file->long_phd->xlp_xlog_blcksz + SIZE_OF_XLOG_SHORT_PHD;
               abandoned = true;
               break;
            }
            if (cont_header.xlp_rem_len != remaining_data_length)
            {
               pgmoneta_log_error("wal_reader: invalid contrecord length %u (expected %u) for record at %X/%X in %s",
                                  cont_header.xlp_rem_len, remaining_data_length, LSN_FORMAT_ARGS(lsn), path);
               goto error;
            }
            bytes_read = fread(buffer + total_bytes_read, 1,
                               MIN(remaining_data_length, wal_file->long_phd->xlp_xlog_blcksz - SIZE_OF_XLOG_SHORT_PHD), file);
            remaining_data_length -= bytes_read;
            total_bytes_read += bytes_read;
         }
         assert(abandoned || total_bytes_read == data_length);
      }

      if (abandoned)
      {
         /* The record was cut short by a crash; resume after the page header */
         abandoned = false;
         initialized = false;
         free(record);
         record = NULL;
         free(buffer);
         buffer = NULL;
         continue;
      }

      /*
       * Validate the record's CRC before accepting it. PostgreSQL pre-extends
       * new WAL segments to their full size, so a segment that is still being
       * written (parsed as *.partial) reads back as zeros, not EOF, beyond the
       * live write position. A record whose data reaches into that unwritten
       * region decodes "successfully" here with zeroed bytes, gets fed
       * downstream with corrupt content, and is then never re-read because
       * consumed-LSN tracking skips its corrected copy from the sealed
       * re-parse. For a *.partial segment a CRC mismatch identifies exactly
       * that case: stop the parse so the sealed segment supplies the real
       * record instead.
       *
       * Any other segment is complete, so a mismatch there is corruption.
       * Fail the parse rather than return a silently truncated record list:
       * callers such as wal_summary and walfilter would otherwise miss every
       * record after the damaged one.
       */
      {
         char* crc_buf = NULL;
         uint32_t total_len = record->xl_tot_len;

         MALLOC(crc_buf, total_len);
         memcpy(crc_buf, record, SIZE_OF_XLOG_RECORD);
         memcpy(crc_buf + SIZE_OF_XLOG_RECORD, buffer, data_length);
         uint32_t computed_crc = pgmoneta_wal_store_compute_crc(crc_buf, total_len);
         free(crc_buf);

         if (computed_crc != record->xl_crc)
         {
            if (pgmoneta_ends_with(path, ".partial"))
            {
               pgmoneta_log_warn("wal_reader: record at %X/%X in %s failed CRC validation (stored %08X, computed %08X); unwritten tail of a growing segment, deferring to a later parse",
                                 LSN_FORMAT_ARGS(lsn), path, record->xl_crc, computed_crc);
               free(record);
               record = NULL;
               free(buffer);
               buffer = NULL;
               decoded = NULL;
               goto finish;
            }

            pgmoneta_log_error("wal_reader: record at %X/%X in %s failed CRC validation (stored %08X, computed %08X)",
                               LSN_FORMAT_ARGS(lsn), path, record->xl_crc, computed_crc);
            goto error;
         }
      }

      /*
       * The next record starts at the 8-byte aligned position following the
       * record data. For a record that crosses a page boundary this differs
       * from lsn + MAXALIGN(total_len) because each continuation page header
       * occupies LSNs of its own; MAXALIGN(ftell) accounts for those headers
       * since ftell is the physical end of the record data.
       */
      next_record = MAXALIGN(ftell(file));
      initialized = false;

      /*
       * Reading a record can traverse several continuation pages.  Keep the
       * page cursor in lockstep with its physical end; otherwise the next
       * iteration re-enters a page already consumed as record data and treats
       * its continuation header as the start of another record.
       *
       * A record positioned exactly at a page boundary needs one special
       * case: leave page_number on the preceding page so the normal page
       * transition below consumes that page's short header first.
       */
      page_number = next_record / wal_file->long_phd->xlp_xlog_blcksz;
      if (next_record > 0 && next_record % wal_file->long_phd->xlp_xlog_blcksz == 0)
      {
         page_number--;
      }

      decoded = calloc(1, sizeof(struct decoded_xlog_record));
      if (decoded == NULL)
      {
         pgmoneta_log_fatal("Error: Could not allocate memory for decoded");
         goto error;
      }

      decoded->segment_size = wal_file->long_phd->xlp_seg_size;
      if (decode_xlog_record(buffer, decoded, record, wal_file->long_phd->xlp_xlog_blcksz, wal_file->long_phd->std.xlp_magic, lsn))
      {
         goto error;
      }
      else
      {
         if (lsn_array_size >= lsn_array_capacity)
         {
            lsn_array_capacity *= 2;
            xlog_rec_ptr* temp_array = realloc(lsn_array, lsn_array_capacity * sizeof(xlog_rec_ptr));
            if (temp_array == NULL)
            {
               pgmoneta_log_error("Error: Could not reallocate LSN array");
               goto error;
            }
            lsn_array = temp_array;
         }

         lsn_array[lsn_array_size] = lsn;
         lsn_array_size++;

         if (pgmoneta_deque_add(wal_file->records, NULL, (uintptr_t)decoded, ValueRef))
         {
            free(decoded);
            decoded = NULL;
            goto error;
         }
         decoded = NULL;
      }
      free(buffer);
      buffer = NULL;
      free(record);
      record = NULL;
   }

finish:
   if (pgmoneta_deque_iterator_create(wal_file->records, &iter))
   {
      pgmoneta_log_error("Failed to create deque iterator");
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      decoded = (struct decoded_xlog_record*)iter->value->data;
      if (decoded == NULL || decoded->partial)
      {
         continue;
      }
      decoded->next_lsn = (idx + 1 < (int)lsn_array_size) ? lsn_array[idx + 1] : 0;
      idx++;
   }

   pgmoneta_deque_iterator_destroy(iter);

   free(lsn_array);
   lsn_array = NULL;

   fclose(file);
   return 0;

error:
   // Cleanup all allocated resources
   if (wal_file != NULL && wal_file->long_phd == long_header)
   {
      wal_file->long_phd = NULL;
   }
   free(long_header);
   long_header = NULL;
   free(page_header);
   free(temp_buffer);
   free(buffer);
   free(record);
   free(decoded);
   decoded = NULL;

   free(lsn_array);
   lsn_array = NULL;

   if (file != NULL)
   {
      fclose(file);
   }
   pgmoneta_log_fatal("Error: Could not parse WAL file");
   return 1;
}

static int
decode_xlog_record(char* buffer, struct decoded_xlog_record* decoded, struct xlog_record* record, uint32_t block_size, uint16_t magic_value, xlog_rec_ptr lsn)
{
#define COPY_HEADER_FIELD(_dst, _size) \
   do                                  \
   {                                   \
      if (remaining < _size)           \
         goto shortdata_err;           \
      memcpy(_dst, ptr, _size);        \
      ptr += _size;                    \
      remaining -= _size;              \
   }                                   \
   while (0)

   decoded->header = *record;
   decoded->lsn = lsn;
   decoded->next = NULL;
   decoded->record_origin = INVALID_REP_ORIGIN_ID;
   decoded->toplevel_xid = INVALID_TRANSACTION_ID;
   decoded->xact_timestamp = 0;
   decoded->has_xact_timestamp = false;
   decoded->main_data = NULL;
   decoded->main_data_len = 0;
   decoded->block_size = block_size;
   decoded->max_block_id = -1;

   // read id
   uint32_t remaining = 0;
   uint64_t datatotal = 0;
   bool has_main_data = false;
   char* ptr = NULL;
   struct rel_file_locator* rlocator = NULL;
   uint8_t block_id;

   remaining = record->xl_tot_len - SIZE_OF_XLOG_RECORD;
   ptr = buffer;

   while ((uint64_t)remaining > datatotal)
   {
      COPY_HEADER_FIELD(&block_id, sizeof(uint8_t));

      if (block_id == XLR_BLOCK_ID_DATA_SHORT)
      {
         /* xlog_record_data_header_short */
         uint8_t main_data_len;
         if (has_main_data)
         {
            goto err;
         }
         has_main_data = true;
         COPY_HEADER_FIELD(&main_data_len, sizeof(uint8_t));
         decoded->main_data_len = main_data_len;
         datatotal += main_data_len;
      }
      else if (block_id == XLR_BLOCK_ID_DATA_LONG)
      {
         /* xlog_record_data_header_long */
         uint32_t main_data_len;
         if (has_main_data)
         {
            goto err;
         }
         has_main_data = true;
         COPY_HEADER_FIELD(&main_data_len, sizeof(uint32_t));
         decoded->main_data_len = main_data_len;
         datatotal += main_data_len;
      }
      else if (block_id == XLR_BLOCK_ID_ORIGIN)
      {
         COPY_HEADER_FIELD(&decoded->record_origin, sizeof(rep_origin_id));
      }
      else if (block_id == XLR_BLOCK_ID_TOPLEVEL_XID)
      {
         COPY_HEADER_FIELD(&decoded->toplevel_xid, sizeof(transaction_id));
      }
      else if (block_id <= XLR_MAX_BLOCK_ID)
      {
         /* xlog_record_bloch_header */
         struct decoded_bkp_block* blk;
         uint8_t fork_flags;

         /* mark any intervening block IDs as not in use */
         for (int i = decoded->max_block_id + 1; i < block_id; ++i)
         {
            decoded->blocks[i].in_use = false;
         }

         if (block_id <= decoded->max_block_id)
         {
            goto err;
         }
         decoded->max_block_id = block_id;

         blk = &decoded->blocks[block_id];
         blk->in_use = true;
         blk->apply_image = false;

         COPY_HEADER_FIELD(&fork_flags, sizeof(uint8_t));
         blk->forknum = fork_flags & BKPBLOCK_FORK_MASK;
         blk->flags = fork_flags;
         blk->has_image = ((fork_flags & BKPBLOCK_HAS_IMAGE) != 0);
         blk->has_data = ((fork_flags & BKPBLOCK_HAS_DATA) != 0);

         blk->prefetch_buffer = InvalidBuffer;
         COPY_HEADER_FIELD(&blk->data_len, sizeof(uint16_t));
         /* cross-check that the HAS_DATA flag is set iff data_length > 0 */
         if (blk->has_data && blk->data_len == 0)
         {
            pgmoneta_log_fatal("BKPBLOCK_HAS_DATA set, but no data included");
            goto err;
         }
         if (!blk->has_data && blk->data_len != 0)
         {
            pgmoneta_log_fatal("BKPBLOCK_HAS_DATA not set, but data length is not zero");
            goto err;
         }
         datatotal += blk->data_len;

         if (blk->has_image)
         {
            COPY_HEADER_FIELD(&blk->bimg_len, sizeof(uint16_t));
            COPY_HEADER_FIELD(&blk->hole_offset, sizeof(uint16_t));
            COPY_HEADER_FIELD(&blk->bimg_info, sizeof(uint8_t));

            blk->apply_image = is_bimg_apply(blk->bimg_info);

            if (pgmoneta_wal_is_bkp_image_compressed(magic_value, blk->bimg_info))
            {
               if (blk->bimg_info & BKPIMAGE_HAS_HOLE)
               {
                  COPY_HEADER_FIELD(&blk->hole_length, sizeof(uint16_t));
               }
               else
               {
                  blk->hole_length = 0;
               }
            }
            else
            {
               blk->hole_length = block_size - blk->bimg_len;
            }
            datatotal += blk->bimg_len;

            /*
             * cross-check that hole_offset > 0, hole_length > 0 and
             * bimg_len < BLCKSZ if the HAS_HOLE flag is set.
             */
            if ((blk->bimg_info & BKPIMAGE_HAS_HOLE) &&
                (blk->hole_offset == 0 ||
                 blk->hole_length == 0 ||
                 blk->bimg_len == block_size))
            {
               pgmoneta_log_fatal(
                  "BKPIMAGE_HAS_HOLE set, but hole offset %u length %u block image length %u at %X/%X",
                  blk->hole_offset, blk->hole_length, blk->bimg_len, LSN_FORMAT_ARGS(lsn));
               goto err;
            }

            /*
             * cross-check that hole_offset == 0 and hole_length == 0 if
             * the HAS_HOLE flag is not set.
             */
            if (!(blk->bimg_info & BKPIMAGE_HAS_HOLE) &&
                (blk->hole_offset != 0 || blk->hole_length != 0))
            {
               pgmoneta_log_fatal("BKPIMAGE_HAS_HOLE not set, but hole offset %u length %u at %X/%X",
                                  blk->hole_offset, blk->hole_length, LSN_FORMAT_ARGS(lsn));
               goto err;
            }

            /*
             * Cross-check that bimg_len < BLCKSZ if it is compressed.
             */
            if (pgmoneta_wal_is_bkp_image_compressed(magic_value, blk->bimg_info) &&
                blk->bimg_len == block_size)
            {
               pgmoneta_log_fatal("BKPIMAGE_COMPRESSED set, but block image length %u at %X/%X",
                                  blk->bimg_len, LSN_FORMAT_ARGS(lsn));
               goto err;
            }

            /*
             * cross-check that bimg_len = BLCKSZ if neither HAS_HOLE is
             * set nor COMPRESSED().
             */
            if (!(blk->bimg_info & BKPIMAGE_HAS_HOLE) &&
                !pgmoneta_wal_is_bkp_image_compressed(magic_value, blk->bimg_info) &&
                blk->bimg_len != block_size)
            {
               pgmoneta_log_fatal(
                  "neither BKPIMAGE_HAS_HOLE nor BKPIMAGE_COMPRESSED set, but block image length is %u at %X/%X",
                  blk->bimg_len, LSN_FORMAT_ARGS(lsn));
               goto err;
            }
         }
         if (!(fork_flags & BKPBLOCK_SAME_REL))
         {
            COPY_HEADER_FIELD(&blk->rlocator, sizeof(struct rel_file_locator));
            rlocator = &blk->rlocator;
         }
         else
         {
            if (rlocator == NULL)
            {
               pgmoneta_log_fatal("BKPBLOCK_SAME_REL set but no previous rel at %X/%X",
                                  LSN_FORMAT_ARGS(lsn));
               goto err;
            }

            blk->rlocator = *rlocator;
         }
         COPY_HEADER_FIELD(&blk->blkno, sizeof(block_number));
      }
      else
      {
         pgmoneta_log_fatal("Invalid block_id %u at %X/%X",
                            block_id, LSN_FORMAT_ARGS(lsn));
         goto err;
      }
   }
   if ((uint64_t)remaining != datatotal)
   {
      goto shortdata_err;
   }

   for (block_id = 0; block_id <= decoded->max_block_id; block_id++)
   {
      struct decoded_bkp_block* blk = &decoded->blocks[block_id];

      if (!blk->in_use)
      {
         continue;
      }

      assert(blk->has_image || !blk->apply_image);

      if (blk->has_image)
      {
         /* no need to align image */
         blk->bkp_image = malloc(blk->bimg_len);
         memcpy(blk->bkp_image, ptr, blk->bimg_len);
         ptr += blk->bimg_len;
      }
      if (blk->has_data)
      {
         blk->data = malloc(blk->data_len);
         memcpy(blk->data, ptr, blk->data_len);
         ptr += blk->data_len;
      }
   }

   if (decoded->main_data_len > 0)
   {
      decoded->main_data = malloc(decoded->main_data_len);
      if (decoded->main_data == NULL)
      {
         goto shortdata_err;
      }
      memcpy(decoded->main_data, ptr, decoded->main_data_len);
      ptr += decoded->main_data_len;
   }

   if (record->xl_rmid == RM_XACT_ID && decoded->main_data != NULL)
   {
      if (server_config != NULL && server_config->valid && !server_config->track_commit_timestamp)
      {
         decoded->has_xact_timestamp = false;
      }
      else
      {
         uint8_t op = record->xl_info & XLOG_XACT_OPMASK;

         if (op == XLOG_XACT_COMMIT || op == XLOG_XACT_ABORT)
         {
            if (decoded->main_data_len >= sizeof(timestamp_tz))
            {
               memcpy(&decoded->xact_timestamp, decoded->main_data, sizeof(timestamp_tz));
               decoded->has_xact_timestamp = true;
            }
         }
         else if (op == XLOG_XACT_COMMIT_PREPARED || op == XLOG_XACT_ABORT_PREPARED)
         {
            if (decoded->main_data_len >= sizeof(timestamp_tz))
            {
               memcpy(&decoded->xact_timestamp, decoded->main_data, sizeof(timestamp_tz));
               decoded->has_xact_timestamp = true;
            }
         }
      }
   }
   decoded->partial = false;

   return 0;

shortdata_err:
   pgmoneta_log_fatal("shortdata error");
   return 1;

err:
   return 1;
}

char*
pgmoneta_wal_get_record_block_data(struct decoded_xlog_record* record, uint8_t block_id, size_t* len)
{
   struct decoded_bkp_block* bkpb;

   if (block_id > record->max_block_id ||
       !record->blocks[block_id].in_use)
   {
      return NULL;
   }

   bkpb = &record->blocks[block_id];

   if (!bkpb->has_data)
   {
      if (len)
      {
         *len = 0;
      }
      return NULL;
   }
   else
   {
      if (len)
      {
         *len = bkpb->data_len;
      }
      return bkpb->data;
   }
}

static void
get_record_length(struct decoded_xlog_record* record, uint32_t* rec_len, uint32_t* fpi_len)
{
   int block_id;

   *fpi_len = 0;
   for (block_id = 0; block_id <= record->max_block_id; block_id++)
   {
      if (!XLogRecHasBlockRef(record, block_id))
      {
         continue;
      }

      if (XLogRecHasBlockImage(record, block_id))
      {
         *fpi_len += record->blocks[block_id].bimg_len;
      }
   }

   /*
 * Calculate the length of the record as the total length - the length of
 * all the block images.
 */
   *rec_len = record->header.xl_tot_len - *fpi_len;
}

char*
get_record_block_ref_info(char* buf, struct decoded_xlog_record* record, bool pretty, bool detailed_format, uint32_t* fpi_len, uint16_t magic_value)
{
   int block_id;

   assert(record != NULL);
   buf = pgmoneta_append(buf, "");

   if (detailed_format && pretty)
   {
      buf = pgmoneta_format_and_append(buf, "\n");
   }

   char* dbname = NULL;
   char* relname = NULL;
   char* spcname = NULL;

   for (block_id = 0; block_id <= record->max_block_id; block_id++)
   {
      struct rel_file_locator rlocator;
      enum fork_number forknum;
      block_number blk;

      if (!get_record_block_tag_extended(record, block_id, &rlocator, &forknum, &blk, NULL))
      {
         continue;
      }

      if (detailed_format)
      {
         /* Get block references in detailed format. */

         if (pretty)
         {
            buf = pgmoneta_format_and_append(buf, "\t");
         }
         else if (block_id > 0)
         {
            buf = pgmoneta_format_and_append(buf, " ");
         }

         if (pgmoneta_get_database_name(rlocator.dbOid, &dbname))
         {
            goto error;
         }

         if (pgmoneta_get_relation_name(rlocator.relNumber, &relname))
         {
            goto error;
         }

         if (pgmoneta_get_tablespace_name(rlocator.spcOid, &spcname))
         {
            goto error;
         }

         buf = pgmoneta_format_and_append(buf, "blkref #%d: rel %s/%s/%s forknum %d blk %u",
                                          block_id,
                                          spcname, dbname, relname,
                                          forknum,
                                          blk);

         if (XLogRecHasBlockImage(record, block_id))
         {
            uint8_t bimg_info = record->blocks[block_id].bimg_info;

            /* Calculate the amount of FPI data in the record. */
            if (fpi_len)
            {
               *fpi_len += record->blocks[block_id].bimg_len;
            }

            if (pgmoneta_wal_is_bkp_image_compressed(magic_value, bimg_info))
            {
               char* method;

               if ((bimg_info & BKPIMAGE_COMPRESS_PGLZ) != 0)
               {
                  method = "pglz";
               }
               else if ((bimg_info & BKPIMAGE_COMPRESS_LZ4) != 0)
               {
                  method = "lz4";
               }
               else if ((bimg_info & BKPIMAGE_COMPRESS_ZSTD) != 0)
               {
                  method = "zstd";
               }
               else
               {
                  method = "unknown";
               }

               buf = pgmoneta_format_and_append(buf,
                                                " (FPW%s); hole: offset: %u, length: %u, "
                                                "compression saved: %u, method: %s",
                                                record->blocks[block_id].apply_image ? "" : " for WAL verification",
                                                record->blocks[block_id].hole_offset,
                                                record->blocks[block_id].hole_length,
                                                record->block_size -
                                                   record->blocks[block_id].hole_length -
                                                   record->blocks[block_id].bimg_len,
                                                method);
            }
            else
            {
               buf = pgmoneta_format_and_append(buf,
                                                " (FPW%s); hole: offset: %u, length: %u",
                                                XLOG_REC_BLOCK_IMAGE_APPLY(record, block_id) ? "" : " for WAL verification",
                                                XLOG_REC_GET_BLOCK(record, block_id)->hole_offset,
                                                XLOG_REC_GET_BLOCK(record, block_id)->hole_length);
            }
         }

         if (pretty)
         {
            buf = pgmoneta_format_and_append(buf, "\n");
         }
      }
      else
      {
         /* Get block references in short format. */

         if (pgmoneta_get_database_name(rlocator.dbOid, &dbname))
         {
            goto error;
         }

         if (pgmoneta_get_relation_name(rlocator.relNumber, &relname))
         {
            goto error;
         }

         if (pgmoneta_get_tablespace_name(rlocator.spcOid, &spcname))
         {
            goto error;
         }

         if (forknum != MAIN_FORKNUM)
         {
            buf = pgmoneta_format_and_append(buf,
                                             ", blkref #%d: rel %s/%s/%s fork %d blk %u",
                                             block_id,
                                             spcname, dbname, relname,
                                             forknum,
                                             blk);
         }
         else
         {
            buf = pgmoneta_format_and_append(buf,
                                             ", blkref #%d: rel %s/%s/%s blk %u",
                                             block_id,
                                             spcname, dbname, relname,
                                             blk);
         }

         if (XLogRecHasBlockImage(record, block_id))
         {
            /* Calculate the amount of FPI data in the record. */
            if (fpi_len)
            {
               *fpi_len += XLOG_REC_GET_BLOCK(record, block_id)->bimg_len;
            }

            if (XLOG_REC_BLOCK_IMAGE_APPLY(record, block_id))
            {
               buf = pgmoneta_format_and_append(buf, " FPW");
            }
            else
            {
               buf = pgmoneta_format_and_append(buf, " FPW for WAL verification");
            }
         }
      }

      if (!detailed_format && pretty)
      {
         buf = pgmoneta_format_and_append(buf, "\n");
      }

      free(dbname);
      dbname = NULL;
      free(spcname);
      spcname = NULL;
      free(relname);
      relname = NULL;
   }

   return buf;

error:
   free(dbname);
   free(spcname);
   free(relname);
   free(buf);
   return NULL;
}

static bool
get_record_block_tag_extended(struct decoded_xlog_record* pRecord, int id, struct rel_file_locator* pLocator, enum fork_number* pNumber,
                              block_number* pInt, buffer* pVoid)
{
   struct decoded_bkp_block* bkpb;

   if (!XLogRecHasBlockRef(pRecord, id))
   {
      return false;
   }

   bkpb = XLOG_REC_GET_BLOCK(pRecord, id);
   if (pLocator)
   {
      *pLocator = bkpb->rlocator;
   }
   if (pNumber)
   {
      *pNumber = bkpb->forknum;
   }
   if (pInt)
   {
      *pInt = bkpb->blkno;
   }
   if (pVoid)
   {
      *pVoid = bkpb->prefetch_buffer;
   }
   return true;
}

char*
enhance_description(char* record_desc, uint8_t rmid, uint8_t info)
{
   if (!record_desc)
   {
      return NULL;
   }

   char* operation_desc = NULL;

   switch (rmid)
   {
      case RM_HEAP_ID:
      {
         uint8_t heap_info = info & XLOG_HEAP_OPMASK;
         switch (heap_info)
         {
            case XLOG_HEAP_INSERT:
               operation_desc = pgmoneta_format_and_append(NULL, "INSERT %s", record_desc);
               break;
            case XLOG_HEAP_DELETE:
               operation_desc = pgmoneta_format_and_append(NULL, "DELETE %s", record_desc);
               break;
            case XLOG_HEAP_UPDATE:
               operation_desc = pgmoneta_format_and_append(NULL, "UPDATE %s", record_desc);
               break;
            case XLOG_HEAP_HOT_UPDATE:
               operation_desc = pgmoneta_format_and_append(NULL, "HOT_UPDATE %s", record_desc);
               break;
            case XLOG_HEAP_TRUNCATE:
               operation_desc = pgmoneta_format_and_append(NULL, "TRUNCATE %s", record_desc);
               break;
            case XLOG_HEAP_INPLACE:
               operation_desc = pgmoneta_format_and_append(NULL, "INPLACE %s", record_desc);
               break;
            default:
               pgmoneta_copy_string(record_desc, &operation_desc);
               break;
         }
         break;
      }
      case RM_BTREE_ID:
      {
         uint8_t btree_info = info & ~XLR_INFO_MASK;
         switch (btree_info)
         {
            case XLOG_BTREE_INSERT_LEAF:
               operation_desc = pgmoneta_format_and_append(NULL, "INSERT_LEAF %s", record_desc);
               break;
            case XLOG_BTREE_INSERT_UPPER:
               operation_desc = pgmoneta_format_and_append(NULL, "INSERT_UPPER %s", record_desc);
               break;
            case XLOG_BTREE_SPLIT_L:
               operation_desc = pgmoneta_format_and_append(NULL, "SPLIT_L %s", record_desc);
               break;
            case XLOG_BTREE_SPLIT_R:
               operation_desc = pgmoneta_format_and_append(NULL, "SPLIT_R %s", record_desc);
               break;
            case XLOG_BTREE_DELETE:
               operation_desc = pgmoneta_format_and_append(NULL, "DELETE %s", record_desc);
               break;
            default:
               pgmoneta_copy_string(record_desc, &operation_desc);
               break;
         }
         break;
      }
      case RM_XACT_ID:
      {
         uint8_t xact_info = info & XLOG_XACT_OPMASK;
         switch (xact_info)
         {
            case XLOG_XACT_COMMIT:
               operation_desc = pgmoneta_format_and_append(NULL, "COMMIT %s", record_desc);
               break;
            case XLOG_XACT_ABORT:
               operation_desc = pgmoneta_format_and_append(NULL, "ABORT %s", record_desc);
               break;
            case XLOG_XACT_PREPARE:
               operation_desc = pgmoneta_format_and_append(NULL, "PREPARE %s", record_desc);
               break;
            case XLOG_XACT_COMMIT_PREPARED:
               operation_desc = pgmoneta_format_and_append(NULL, "COMMIT_PREPARED %s", record_desc);
               break;
            case XLOG_XACT_ABORT_PREPARED:
               operation_desc = pgmoneta_format_and_append(NULL, "ABORT_PREPARED %s", record_desc);
               break;
            default:
               pgmoneta_copy_string(record_desc, &operation_desc);
               break;
         }
         break;
      }
      case RM_STANDBY_ID:
      {
         uint8_t standby_info = info & ~XLR_INFO_MASK;
         switch (standby_info)
         {
            case XLOG_STANDBY_LOCK:
               operation_desc = pgmoneta_format_and_append(NULL, "LOCK %s", record_desc);
               break;
            case XLOG_RUNNING_XACTS:
               operation_desc = pgmoneta_format_and_append(NULL, "RUNNING_XACTS %s", record_desc);
               break;
            default:
               pgmoneta_copy_string(record_desc, &operation_desc);
               break;
         }
         break;
      }
      case RM_XLOG_ID:
      {
         uint8_t xlog_info = info & ~XLR_INFO_MASK;
         switch (xlog_info)
         {
            case XLOG_CHECKPOINT_SHUTDOWN:
               operation_desc = pgmoneta_format_and_append(NULL, "CHECKPOINT_SHUTDOWN %s", record_desc);
               break;
            case XLOG_CHECKPOINT_ONLINE:
               operation_desc = pgmoneta_format_and_append(NULL, "CHECKPOINT_ONLINE %s", record_desc);
               break;
            case XLOG_NOOP:
               operation_desc = pgmoneta_format_and_append(NULL, "NOOP %s", record_desc);
               break;
            case XLOG_NEXTOID:
               operation_desc = pgmoneta_format_and_append(NULL, "NEXTOID %s", record_desc);
               break;
            case XLOG_SWITCH:
               operation_desc = pgmoneta_format_and_append(NULL, "SWITCH %s", record_desc);
               break;
            case XLOG_BACKUP_END:
               operation_desc = pgmoneta_format_and_append(NULL, "BACKUP_END %s", record_desc);
               break;
            case XLOG_PARAMETER_CHANGE:
               operation_desc = pgmoneta_format_and_append(NULL, "PARAMETER_CHANGE %s", record_desc);
               break;
            case XLOG_RESTORE_POINT:
               operation_desc = pgmoneta_format_and_append(NULL, "RESTORE_POINT %s", record_desc);
               break;
            case XLOG_FPW_CHANGE:
               operation_desc = pgmoneta_format_and_append(NULL, "FPW_CHANGE %s", record_desc);
               break;
            case XLOG_END_OF_RECOVERY:
               operation_desc = pgmoneta_format_and_append(NULL, "END_OF_RECOVERY %s", record_desc);
               break;
            case XLOG_FPI_FOR_HINT:
               operation_desc = pgmoneta_format_and_append(NULL, "FPI_FOR_HINT %s", record_desc);
               break;
            case XLOG_FPI:
               operation_desc = pgmoneta_format_and_append(NULL, "FPI %s", record_desc);
               break;
            case XLOG_CHECKPOINT_REDO:
               operation_desc = pgmoneta_format_and_append(NULL, "CHECKPOINT_REDO %s", record_desc);
               break;
            case XLOG_LOGICAL_DECODING_STATUS_CHANGE:
               if (server_config->version >= 19)
               {
                  operation_desc = pgmoneta_format_and_append(NULL, "LOGICAL_DECODING_STATUS_CHANGE %s", record_desc);
               }
               else
               {
                  pgmoneta_copy_string(record_desc, &operation_desc);
               }
               break;
            default:
               pgmoneta_copy_string(record_desc, &operation_desc);
               break;
         }
         break;
      }
      default:
         // For other resource managers, just use the original description
         pgmoneta_copy_string(record_desc, &operation_desc);
         break;
   }

   return operation_desc;
}

void
pgmoneta_calculate_column_widths(struct walfile* wf, uint64_t start_lsn, uint64_t end_lsn,
                                 struct deque* rms, struct deque* xids, char** included_objects,
                                 struct column_widths* widths)
{
   struct deque_iterator* record_iterator = NULL;
   struct decoded_xlog_record* record = NULL;
   char* start_lsn_string = NULL;
   char* end_lsn_string = NULL;
   uint32_t rec_len = 0;
   uint32_t fpi_len = 0;
   int temp_width;

   if (pgmoneta_deque_iterator_create(wf->records, &record_iterator))
   {
      return;
   }

   while (pgmoneta_deque_iterator_next(record_iterator))
   {
      record = (struct decoded_xlog_record*)record_iterator->value->data;

      if (record->partial)
      {
         continue;
      }

      if (!is_included(pgmoneta_rmgr_get_name(record->header.xl_rmid), rms, record->lsn,
                       start_lsn, pgmoneta_wal_record_end_lsn(record), end_lsn, record->header.xl_xid, xids, included_objects,
                       NULL, record->header.xl_info, record->header.xl_rmid))
      {
         continue;
      }

      // Calculate Resource Manager width
      temp_width = strlen(pgmoneta_rmgr_get_name(record->header.xl_rmid));
      if (temp_width > widths->rm_width)
      {
         widths->rm_width = temp_width;
      }

      // Calculate LSN widths
      start_lsn_string = pgmoneta_lsn_to_string(record->header.xl_prev);
      end_lsn_string = pgmoneta_lsn_to_string(record->lsn);

      temp_width = strlen(start_lsn_string);
      if (temp_width > widths->lsn_width)
      {
         widths->lsn_width = temp_width;
      }

      temp_width = strlen(end_lsn_string);
      if (temp_width > widths->lsn_width)
      {
         widths->lsn_width = temp_width;
      }

      // Calculate record length width
      get_record_length(record, &rec_len, &fpi_len);
      temp_width = pgmoneta_snprintf(NULL, 0, "%d", rec_len);
      if (temp_width > widths->rec_width)
      {
         widths->rec_width = temp_width;
      }

      // Calculate total length width
      temp_width = pgmoneta_snprintf(NULL, 0, "%d", record->header.xl_tot_len);
      if (temp_width > widths->tot_width)
      {
         widths->tot_width = temp_width;
      }

      // Calculate XID width
      temp_width = pgmoneta_snprintf(NULL, 0, "%u", record->header.xl_xid);
      if (temp_width > widths->xid_width)
      {
         widths->xid_width = temp_width;
      }

      if (record->has_xact_timestamp)
      {
         char* ts = pgmoneta_wal_timestamptz_to_str(record->xact_timestamp);
         temp_width = strlen(ts);
         if (temp_width > widths->ts_width)
         {
            widths->ts_width = temp_width;
         }
      }
      else if (wf->xid_ts_map != NULL && record->header.xl_xid != INVALID_TRANSACTION_ID)
      {
         timestamp_tz ts;
         if (pgmoneta_xid_timestamp_map_get(wf->xid_ts_map, record->header.xl_xid, &ts) == 0)
         {
            char* ts_str = pgmoneta_wal_timestamptz_to_str(ts);
            temp_width = strlen(ts_str);
            if (temp_width > widths->ts_width)
            {
               widths->ts_width = temp_width;
            }
         }
      }

      free(start_lsn_string);
      free(end_lsn_string);
      start_lsn_string = NULL;
      end_lsn_string = NULL;
   }

   pgmoneta_deque_iterator_destroy(record_iterator);
}

void
pgmoneta_wal_record_display(struct decoded_xlog_record* record, uint16_t magic_value, enum value_type type, FILE* out,
                            bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn,
                            struct deque* xids, uint32_t limit, char** included_objects, struct column_widths* widths,
                            struct xid_timestamp_map* xid_ts_map)
{
   static uint32_t current_limit = 0;
   char* header_str = NULL;
   char* rm_desc = NULL;
   char* backup_str = NULL;
   char* start_lsn_string = NULL;
   char* end_lsn_string = NULL;
   char* enhanced_desc = NULL;
   char* timestamp_str = NULL;
   struct value* record_serialized = NULL;
   char* value_str = NULL;
   uint32_t rec_len = 0;
   uint32_t fpi_len = 0;

   if (!record->partial)
   {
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

      pgmoneta_wal_set_current_magic(magic_value);
      if (rmgr_table[record->header.xl_rmid].rm_desc != NULL)
      {
         rm_desc = rmgr_table[record->header.xl_rmid].rm_desc(rm_desc, record);
      }
      backup_str = get_record_block_ref_info(backup_str, record, false, true, &fpi_len, magic_value);
      char* record_desc = pgmoneta_format_and_append(NULL, "%s %s", rm_desc, backup_str);

      if (rm_desc == NULL || pgmoneta_compare_string(rm_desc, ""))
      {
         enhanced_desc = enhance_description(backup_str, record->header.xl_rmid, record->header.xl_info);
      }
      else
      {
         enhanced_desc = enhance_description(record_desc, record->header.xl_rmid, record->header.xl_info);
      }

      if (!is_included(pgmoneta_rmgr_get_name(record->header.xl_rmid), rms, record->lsn,
                       start_lsn, pgmoneta_wal_record_end_lsn(record), end_lsn, record->header.xl_xid, xids, included_objects,
                       record_desc, record->header.xl_info, record->header.xl_rmid))
      {
         free(record_desc);
         goto cleanup;
      }
      free(record_desc);
   }

   current_limit++;
   if (limit > 0 && current_limit > limit)
   {
      goto cleanup;
   }

   if (type == ValueJSON)
   {
      if (!quiet)
      {
         if (current_limit == 1)
         {
            fprintf(out, "{\"Record\": ");
         }
         else
         {
            fprintf(out, ",\n{\"Record\": ");
         }
         record_json(record, magic_value, xid_ts_map, &record_serialized);
         value_str = pgmoneta_value_to_string(record_serialized, FORMAT_JSON_COMPACT, NULL, 0);
         fprintf(out, "%s}", value_str);
         pgmoneta_value_destroy(record_serialized);
         record_serialized = NULL;
         free(value_str);
         value_str = NULL;
      }
      goto cleanup;
   }
   else if (type == ValueString)
   {
      if (!quiet)
      {
         if (record->partial)
         {
            if (color)
            {
               fprintf(out, "%sIncomplete%s | | | | | %sSkipped%s\n",
                       COLOR_RED, COLOR_WHITE, COLOR_GREEN, COLOR_RESET);
            }
            else
            {
               fprintf(out, "Incomplete | | | | | Skipped\n");
            }
            goto cleanup;
         }

         get_record_length(record, &rec_len, &fpi_len);
         start_lsn_string = pgmoneta_lsn_to_string(record->header.xl_prev);
         end_lsn_string = pgmoneta_lsn_to_string(record->lsn);

         if (record->has_xact_timestamp)
         {
            timestamp_str = pgmoneta_wal_timestamptz_to_str(record->xact_timestamp);
         }
         else if (xid_ts_map != NULL && record->header.xl_xid != INVALID_TRANSACTION_ID)
         {
            timestamp_tz ts;
            if (pgmoneta_xid_timestamp_map_get(xid_ts_map, record->header.xl_xid, &ts) == 0)
            {
               timestamp_str = pgmoneta_wal_timestamptz_to_str(ts);
            }
         }

         bool has_desc = enhanced_desc && strlen(enhanced_desc) > 0;
         bool has_backup = backup_str && strlen(backup_str) > 0;
         bool both_empty = !has_desc && !has_backup;

         if (color)
         {
            fprintf(out, "%s%-*s%s | %s%-*s%s | %s%-*s%s | %s%-*d%s | %s%-*d%s | %s%-*u%s | %s%-*s%s | %s%s%s\n",
                    COLOR_RED, widths->rm_width, pgmoneta_rmgr_get_name(record->header.xl_rmid), COLOR_RESET,
                    COLOR_MAGENTA, widths->lsn_width, start_lsn_string, COLOR_RESET,
                    COLOR_MAGENTA, widths->lsn_width, end_lsn_string, COLOR_RESET,
                    COLOR_BLUE, widths->rec_width, rec_len, COLOR_RESET,
                    COLOR_YELLOW, widths->tot_width, record->header.xl_tot_len, COLOR_RESET,
                    COLOR_CYAN, widths->xid_width, record->header.xl_xid, COLOR_RESET,
                    COLOR_MAGENTA, widths->ts_width, timestamp_str ? timestamp_str : "", COLOR_RESET,
                    COLOR_GREEN, both_empty ? "<empty>" : (has_desc ? enhanced_desc : backup_str), COLOR_RESET);
         }
         else
         {
            fprintf(out, "%-*s | %-*s | %-*s | %-*d | %-*d | %-*u | %-*s | %s\n",
                    widths->rm_width, pgmoneta_rmgr_get_name(record->header.xl_rmid),
                    widths->lsn_width, start_lsn_string,
                    widths->lsn_width, end_lsn_string,
                    widths->rec_width, rec_len,
                    widths->tot_width, record->header.xl_tot_len,
                    widths->xid_width, record->header.xl_xid,
                    widths->ts_width, timestamp_str ? timestamp_str : "",
                    both_empty ? "<empty>" : (has_desc ? enhanced_desc : backup_str));
         }
      }
      goto cleanup;
   }

cleanup:
   free(header_str);
   free(rm_desc);
   free(backup_str);
   free(start_lsn_string);
   free(end_lsn_string);
   free(enhanced_desc);
   free(value_str);
   if (record_serialized != NULL)
   {
      pgmoneta_value_destroy(record_serialized);
   }
}

void
pgmoneta_wal_record_modify_rmgr_occurance(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn)
{
   if (record->partial || !is_included(pgmoneta_rmgr_get_name(record->header.xl_rmid), NULL, record->lsn,
                                       start_lsn, pgmoneta_wal_record_end_lsn(record), end_lsn, record->header.xl_xid, NULL, NULL, NULL,
                                       record->header.xl_info, record->header.xl_rmid))
   {
      return;
   }
   /* Increment the resource manager count */
   rmgr_summary_table[record->header.xl_rmid].number_of_records++;
}

void
pgmoneta_wal_record_collect_stats(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn)
{
   uint64_t rec_len;
   uint64_t fpi_len = 0;

   if (record->partial || !is_included(pgmoneta_rmgr_get_name(record->header.xl_rmid), NULL, record->lsn,
                                       start_lsn, pgmoneta_wal_record_end_lsn(record), end_lsn, record->header.xl_xid, NULL, NULL, NULL,
                                       record->header.xl_info, record->header.xl_rmid))
   {
      return;
   }

   rec_len = record->header.xl_tot_len;

   for (int block_id = 0; block_id <= record->max_block_id; block_id++)
   {
      if (record->blocks[block_id].in_use && record->blocks[block_id].has_image)
      {
         fpi_len += record->blocks[block_id].bimg_len;
      }
   }

   rmgr_stats_table[record->header.xl_rmid].count++;
   rmgr_stats_table[record->header.xl_rmid].record_size += (rec_len - fpi_len);
   rmgr_stats_table[record->header.xl_rmid].fpi_size += fpi_len;
   rmgr_stats_table[record->header.xl_rmid].combined_size += rec_len;
}

int
pgmoneta_wal_record_summary(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn, struct block_ref_table* brt)
{
   struct rel_file_locator rlocator;
   enum fork_number forknum;
   block_number blocknum;
   uint8_t info;

   /* Simply return if record is partial or not in range */
   if (record->partial || !(record->lsn >= start_lsn && record->lsn < end_lsn))
   {
      return 0;
   }

   /**  Summarize depending on different resource managers **/

   /**
    * Special handeling for the resource manager whose id is RM_XLOG_ID.
    *
    * In cases where info is REDO, CHECKPOINT SHUTDOWN, PARAMETER_CHANGE skip those records as you will
    * not get any block modification related information from there.
    */
   if (record->header.xl_rmid == 0)
   {
      info = record->header.xl_info & ~XLR_INFO_MASK;
      if (summarize_xlog_record(info))
      {
         pgmoneta_log_debug("XLOG record of RM_XLOG_ID encountered");
         return 0;
      }
   }

   /**
    * Some records like TRUNCATE changes the limit block of the relation file, To take in account
    * such cases, we again do special handeling
    */
   switch (record->header.xl_rmid)
   {
      /* Special handling for WAL records with RM_XACT_ID. */
      case 1:
         if (server_config->version >= 15)
         {
            summarize_xact_record_ge15(record, brt);
         }
         else
         {
            summarize_xact_record_l15(record, brt);
         }
         break;
      /* Special handling for WAL records with RM_SMGR_ID. */
      case 2:
         summarize_smgr_record(record, brt);
         break;
      /* Special handling for WAL records with RM_DBASE_ID. */
      case 4:
         summarize_dbase_record(record, brt);
         break;
   }

   /**
    * Now its time to get the modified blocks from the records
    */
   for (int block_id = 0; block_id <= record->max_block_id; block_id++)
   {
      if (!xlog_record_get_block_tag(record, block_id, &rlocator, &forknum, &blocknum))
      {
         continue;
      }

      /*
       * We ignore the FSM fork, because it's not completely WAL-logged.
       */
      if (forknum != FSM_FORKNUM)
      {
         if (pgmoneta_brt_mark_block_modified(brt, &rlocator, forknum, blocknum))
         {
            pgmoneta_log_fatal("Cannot set block_number:%d in block reference table", blocknum);
            goto error;
         }

         /*
          * A heap insert/update/delete can clear a page's all-visible bit in the
          * visibility map without that VM page being registered as a block in the
          * record: the clear is driven by a flag and applied during replay, so it is
          * not seen in this loop. The summarizer would then miss it and an incremental
          * restore would keep the stale all-visible VM page from the full backup, which
          * makes index-only scans return dead tuples. Mark the corresponding VM block
          * modified for every heap main-fork change so the incremental captures the
          * current VM page. HEAPBLOCKS_PER_PAGE is (BLCKSZ - MAXALIGN(SizeOfPageHeaderData)) * 4,
          * i.e. 32672 for the standard 8 KiB page.
          */
         if ((record->header.xl_rmid == RM_HEAP_ID || record->header.xl_rmid == RM_HEAP2_ID) &&
             forknum == MAIN_FORKNUM)
         {
            if (pgmoneta_brt_mark_block_modified(brt, &rlocator, VISIBILITYMAP_FORKNUM, blocknum / 32672))
            {
               pgmoneta_log_fatal("Cannot set visibility map block for block_number:%d", blocknum);
               goto error;
            }
         }
      }
   }

   return 0;
error:
   return 1;
}

/**
 * Get the end of a record: its start plus its length, plus the
 * page headers it crosses
 *
 * @param record The record
 * @return The end of the record
 */
uint64_t
pgmoneta_wal_record_end_lsn(struct decoded_xlog_record* record)
{
   uint64_t page_size = record->block_size > 0 ? record->block_size : 8192;
   uint64_t segment_size = record->segment_size > 0 ? record->segment_size : DEFAULT_WAL_SEGZ_BYTES;
   uint64_t pos = record->lsn;
   uint64_t left = record->header.xl_tot_len;

   while (left > 0)
   {
      uint64_t in_page;

      if (pos % page_size == 0)
      {
         pos += (pos % segment_size == 0) ? SIZE_OF_XLOG_LONG_PHD : SIZE_OF_XLOG_SHORT_PHD;
      }

      in_page = page_size - (pos % page_size);
      if (in_page > left)
      {
         in_page = left;
      }

      pos += in_page;
      left -= in_page;
   }

   return pos;
}

static bool
is_included(char* rm, struct deque* rms, uint64_t s_lsn, uint64_t start_lsn, uint64_t e_lsn, uint64_t end_lsn,
            uint32_t xid, struct deque* xids, char** included_objects, char* rm_desc, uint32_t xl_info, rmgr_id rm_id)
{
   struct deque_iterator* rms_iter = NULL;
   struct deque_iterator* xids_iter = NULL;
   uint8_t info = xl_info & ~XLR_INFO_MASK;

   if (rm_id == RM_XLOG_ID && info == XLOG_NOOP)
   {
      return false;
   }

   if (start_lsn > 0 && s_lsn < start_lsn)
   {
      goto no;
   }

   if (end_lsn > 0 && e_lsn > end_lsn)
   {
      goto no;
   }

   if (rms != NULL && rm != NULL)
   {
      bool found = false;

      if (pgmoneta_deque_iterator_create(rms, &rms_iter))
      {
         pgmoneta_log_error("Failed to create RMS deque iterator");
         goto no;
      }

      while (!found && pgmoneta_deque_iterator_next(rms_iter))
      {
         char* v = NULL;

         v = (char*)pgmoneta_value_data(rms_iter->value);

         if (pgmoneta_compare_string(rm, v))
         {
            found = true;
         }
      }

      if (!found)
      {
         goto no;
      }
   }

   if (xids != NULL)
   {
      bool found = false;

      if (pgmoneta_deque_iterator_create(xids, &xids_iter))
      {
         pgmoneta_log_error("Failed to create XID deque iterator");
         goto no;
      }

      while (!found && pgmoneta_deque_iterator_next(xids_iter))
      {
         uint32_t v;

         v = (uint32_t)pgmoneta_value_data(xids_iter->value);

         if (xid == v)
         {
            found = true;
         }
      }

      if (!found)
      {
         goto no;
      }
   }

   if (included_objects != NULL && rm_desc != NULL)
   {
      char* oid = NULL;
      bool included = false;

      for (int i = 0; included_objects[i] != NULL; i++)
      {
         // If the object name is already there
         if (pgmoneta_is_substring(included_objects[i], rm_desc))
         {
            included = true;
            free(oid);
            break;
         }

         // If the object name is not in rm_desc, then we need to get its oid
         // and try to find it in the rm_desc again

         // 1. The object maybe a relation
         if (!pgmoneta_get_relation_oid(included_objects[i], &oid))
         {
            // If oid == included_objects[i], then the object was not found
            // and we don't need to check for substring
            if (oid != included_objects[i] && pgmoneta_is_substring(rm_desc, oid))
            {
               included = true;
               free(oid);
               break;
            }
         }

         // 2. The object maybe a database
         if (!pgmoneta_get_database_oid(included_objects[i], &oid))
         {
            // If oid == included_objects[i], then the object was not found
            // and we don't need to check for substring
            if (oid != included_objects[i] && pgmoneta_is_substring(rm_desc, oid))
            {
               included = true;
               free(oid);
               break;
            }
         }

         // 3. The object maybe a tablespace
         if (!pgmoneta_get_tablespace_oid(included_objects[i], &oid))
         {
            // If oid == included_objects[i], then the object was not found
            // and we don't need to check for substring
            if (oid != included_objects[i] && pgmoneta_is_substring(rm_desc, oid))
            {
               included = true;
               free(oid);
               break;
            }
         }

         if (!included)
         {
            free(oid);
            goto no;
         }
      }
   }

   pgmoneta_deque_iterator_destroy(rms_iter);
   pgmoneta_deque_iterator_destroy(xids_iter);

   return true;

no:
   pgmoneta_deque_iterator_destroy(rms_iter);
   pgmoneta_deque_iterator_destroy(xids_iter);

   return false;
}

static void
record_json(struct decoded_xlog_record* record, uint16_t magic_value, struct xid_timestamp_map* xid_ts_map, struct value** value)
{
   char* rm_desc = NULL;
   char* backup_str = NULL;
   struct json* record_json = NULL;
   uint32_t rec_len;
   uint32_t fpi_len;

   pgmoneta_json_create(&record_json);

   if (record->partial)
   {
      pgmoneta_json_put(record_json, "Partial", true, ValueBool);
      goto finish;
   }

   get_record_length(record, &rec_len, &fpi_len);

   if (rmgr_table[record->header.xl_rmid].rm_desc != NULL)
   {
      rm_desc = rmgr_table[record->header.xl_rmid].rm_desc(rm_desc, record);
   }
   if (rm_desc == NULL)
   {
      rm_desc = pgmoneta_append(NULL, "");
   }
   backup_str = get_record_block_ref_info(backup_str, record, false, true, &fpi_len, magic_value);

   // Header serialization
   pgmoneta_json_put(record_json, "ResourceManager", (uintptr_t)pgmoneta_rmgr_get_name(record->header.xl_rmid), ValueString);
   pgmoneta_json_put(record_json, "RecordLength", rec_len, ValueUInt32);
   pgmoneta_json_put(record_json, "TotalLength", record->header.xl_tot_len, ValueUInt32);
   pgmoneta_json_put(record_json, "Xid", record->header.xl_xid, ValueUInt32);
   pgmoneta_json_put(record_json, "Info", record->header.xl_info, ValueUInt8);
   if (record->has_xact_timestamp)
   {
      char* ts_str = pgmoneta_wal_timestamptz_to_str(record->xact_timestamp);
      pgmoneta_json_put(record_json, "Timestamp", (uintptr_t)ts_str, ValueString);
   }
   else if (xid_ts_map != NULL && record->header.xl_xid != INVALID_TRANSACTION_ID)
   {
      timestamp_tz ts;
      if (pgmoneta_xid_timestamp_map_get(xid_ts_map, record->header.xl_xid, &ts) == 0)
      {
         char* ts_str = pgmoneta_wal_timestamptz_to_str(ts);
         pgmoneta_json_put(record_json, "Timestamp", (uintptr_t)ts_str, ValueString);
      }
   }
   pgmoneta_json_put(record_json, "StartLSN", record->header.xl_prev, ValueUInt64);
   pgmoneta_json_put(record_json, "EndLSN", record->lsn, ValueUInt64);
   pgmoneta_json_put(record_json, "ResourceManagerId", record->header.xl_rmid, ValueUInt8);
   pgmoneta_json_put(record_json, "Crc", record->header.xl_crc, ValueUInt32);

   // Data serialization
   pgmoneta_json_put(record_json, "Data", (uintptr_t)rm_desc, ValueString);

   // Backup serialization
   get_record_length(record, &rec_len, &fpi_len);
   pgmoneta_json_put(record_json, "Description", (uintptr_t)backup_str, ValueString);

finish:
   pgmoneta_value_create(ValueJSON, (uintptr_t)record_json, value);
   free(rm_desc);
   free(backup_str);
}

static bool
summarize_xlog_record(uint8_t info)
{
   switch (info)
   {
      case XLOG_CHECKPOINT_REDO:
      case XLOG_CHECKPOINT_SHUTDOWN:
      case XLOG_END_OF_RECOVERY:
      case XLOG_PARAMETER_CHANGE:
         return true;
      default:
         break;
   }

   return false;
}

/* summarize an xact record for postgres versions less than 15 */
static void
summarize_xact_record_l15(struct decoded_xlog_record* record, block_ref_table* brt)
{
   uint8_t info;
   char* rec = NULL;
   uint8_t xact_info;
   struct rel_file_locator rlocator;

   info = XLOG_REC_GET_INFO(record) & ~XLR_INFO_MASK;
   rec = XLOG_REC_GET_DATA(record);
   xact_info = info & XLOG_XACT_OPMASK;

   if (xact_info == XLOG_XACT_COMMIT || xact_info == XLOG_XACT_COMMIT_PREPARED)
   {
      struct xl_xact_commit* xlrec = (struct xl_xact_commit*)rec;

      struct xl_xact_parsed_commit_v14 parsed;
      pgmoneta_wal_parse_commit_record_l15(info, xlrec, &parsed);
      for (int i = 0; i < parsed.nrels; ++i)
      {
         enum fork_number forknum;
         rlocator.spcOid = parsed.xnodes[i].spcNode;
         rlocator.dbOid = parsed.xnodes[i].dbNode;
         rlocator.relNumber = parsed.xnodes[i].relNode;

         for (forknum = 0; forknum <= INIT_FORKNUM; ++forknum)
         {
            if (forknum != FSM_FORKNUM)
            {
               pgmoneta_brt_set_limit_block(brt, &rlocator, forknum, 0);
            }
         }
      }
      free(parsed.twophase_gid);
   }
   else if (xact_info == XLOG_XACT_ABORT || xact_info == XLOG_XACT_ABORT_PREPARED)
   {
      struct xl_xact_abort* xlrec = (struct xl_xact_abort*)rec;

      struct xl_xact_parsed_abort_v14 parsed;
      pgmoneta_wal_parse_abort_record_l15(info, xlrec, &parsed);
      for (int i = 0; i < parsed.nrels; ++i)
      {
         enum fork_number forknum;
         rlocator.spcOid = parsed.xnodes[i].spcNode;
         rlocator.dbOid = parsed.xnodes[i].dbNode;
         rlocator.relNumber = parsed.xnodes[i].relNode;

         for (forknum = 0; forknum <= INIT_FORKNUM; ++forknum)
         {
            if (forknum != FSM_FORKNUM)
            {
               pgmoneta_brt_set_limit_block(brt, &rlocator, forknum, 0);
            }
         }
      }
      free(parsed.twophase_gid);
   }
}

/* summarize an xact record for postgres versions greater than or equal to 15 */
static void
summarize_xact_record_ge15(struct decoded_xlog_record* record, block_ref_table* brt)
{
   uint8_t info;
   char* rec = NULL;
   uint8_t xact_info;
   struct rel_file_locator rlocator;

   info = XLOG_REC_GET_INFO(record) & ~XLR_INFO_MASK;
   rec = XLOG_REC_GET_DATA(record);
   xact_info = info & XLOG_XACT_OPMASK;

   if (xact_info == XLOG_XACT_COMMIT || xact_info == XLOG_XACT_COMMIT_PREPARED)
   {
      struct xl_xact_commit* xlrec = (struct xl_xact_commit*)rec;

      struct xl_xact_parsed_commit_v15 parsed;
      pgmoneta_wal_parse_commit_record_ge15(info, xlrec, &parsed);
      for (int i = 0; i < parsed.nrels; ++i)
      {
         enum fork_number forknum;
         rlocator.spcOid = parsed.xnodes[i].spcNode;
         rlocator.dbOid = parsed.xnodes[i].dbNode;
         rlocator.relNumber = parsed.xnodes[i].relNode;

         for (forknum = 0; forknum <= INIT_FORKNUM; ++forknum)
         {
            if (forknum != FSM_FORKNUM)
            {
               pgmoneta_brt_set_limit_block(brt, &rlocator, forknum, 0);
            }
         }
      }
      free(parsed.twophase_gid);
   }
   else if (xact_info == XLOG_XACT_ABORT || xact_info == XLOG_XACT_ABORT_PREPARED)
   {
      struct xl_xact_abort* xlrec = (struct xl_xact_abort*)rec;
      struct xl_xact_parsed_abort_v15 parsed;

      pgmoneta_wal_parse_abort_record_ge15(info, xlrec, &parsed);
      for (int i = 0; i < parsed.nrels; ++i)
      {
         enum fork_number forknum;
         rlocator.spcOid = parsed.xnodes[i].spcNode;
         rlocator.dbOid = parsed.xnodes[i].dbNode;
         rlocator.relNumber = parsed.xnodes[i].relNode;

         for (forknum = 0; forknum <= INIT_FORKNUM; ++forknum)
         {
            if (forknum != FSM_FORKNUM)
            {
               pgmoneta_brt_set_limit_block(brt, &rlocator, forknum, 0);
            }
         }
      }
      free(parsed.twophase_gid);
   }
}

static void
summarize_dbase_record(struct decoded_xlog_record* record, block_ref_table* brt)
{
   uint8_t info;
   char* rec;
   uint32_t rec_len;
   struct rel_file_locator rlocator = {0};
   bool is_v15_plus;

   info = XLOG_REC_GET_INFO(record) & ~XLR_INFO_MASK;
   rec = XLOG_REC_GET_DATA(record);
   rec_len = XLOG_REC_GET_DATA_LEN(record);

   if (rec == NULL)
   {
      return;
   }

   is_v15_plus = (server_config == NULL || server_config->version >= 15);

   if ((!is_v15_plus && info == XLOG_DBASE_DROP) ||
       (is_v15_plus && info == XLOG_DBASE_DROP_V17))
   {
      struct xl_dbase_drop_rec* xlrec;
      size_t hdr_size = offsetof(struct xl_dbase_drop_rec, tablespace_ids);

      if (rec_len < hdr_size)
      {
         return;
      }
      xlrec = (struct xl_dbase_drop_rec*)rec;
      rlocator.dbOid = xlrec->db_id;
      rlocator.relNumber = 0;
      for (int i = 0; i < xlrec->ntablespaces &&
                      hdr_size + ((size_t)i + 1) * sizeof(oid) <= rec_len;
           ++i)
      {
         rlocator.spcOid = xlrec->tablespace_ids[i];
         pgmoneta_brt_set_limit_block(brt, &rlocator, MAIN_FORKNUM, 0);
      }
   }
   else if (is_v15_plus && info == XLOG_DBASE_CREATE_FILE_COPY)
   {
      struct xl_dbase_create_file_copy_rec* xlrec;

      if (rec_len < sizeof(*xlrec))
      {
         return;
      }
      xlrec = (struct xl_dbase_create_file_copy_rec*)rec;
      rlocator.spcOid = xlrec->tablespace_id;
      rlocator.dbOid = xlrec->db_id;
      rlocator.relNumber = 0;
      pgmoneta_brt_set_limit_block(brt, &rlocator, MAIN_FORKNUM, 0);
   }
   else if (is_v15_plus && info == XLOG_DBASE_CREATE_WAL_LOG)
   {
      struct xl_dbase_create_wal_log_rec* xlrec;

      if (rec_len < sizeof(*xlrec))
      {
         return;
      }
      xlrec = (struct xl_dbase_create_wal_log_rec*)rec;
      rlocator.spcOid = xlrec->tablespace_id;
      rlocator.dbOid = xlrec->db_id;
      rlocator.relNumber = 0;
      pgmoneta_brt_set_limit_block(brt, &rlocator, MAIN_FORKNUM, 0);
   }
   else if (!is_v15_plus && info == XLOG_DBASE_CREATE)
   {
      struct xl_dbase_create_rec* xlrec;

      if (rec_len < sizeof(*xlrec))
      {
         return;
      }
      xlrec = (struct xl_dbase_create_rec*)rec;
      rlocator.spcOid = xlrec->tablespace_id;
      rlocator.dbOid = xlrec->db_id;
      rlocator.relNumber = 0;
      pgmoneta_brt_set_limit_block(brt, &rlocator, MAIN_FORKNUM, 0);
   }
}

static void
summarize_smgr_record(struct decoded_xlog_record* record, block_ref_table* brt)
{
   uint8_t info;
   struct rel_file_locator rlocator;

   info = XLOG_REC_GET_INFO(record) & ~XLR_INFO_MASK;

   if (info == XLOG_SMGR_CREATE)
   {
      struct xl_smgr_create* xlrec;

      /**
       * When a new relation fork is created on disk, there's no need to track which blocks were
       * changed — the entire fork is considered new. So, we set its limit block to 0. The FSM
       * (Free Space Map) fork is skipped here since it's not fully logged in WAL.
       */
      xlrec = (struct xl_smgr_create*)XLOG_REC_GET_DATA(record);

      rlocator.spcOid = xlrec->rnode.spcNode;
      rlocator.dbOid = xlrec->rnode.dbNode;
      rlocator.relNumber = xlrec->rnode.relNode;

      if (xlrec->forkNum != FSM_FORKNUM)
      {
         pgmoneta_brt_set_limit_block(brt, &rlocator,
                                      xlrec->forkNum, 0);
      }
   }
   else if (info == XLOG_SMGR_TRUNCATE)
   {
      struct xl_smgr_truncate* xlrec;

      xlrec = (struct xl_smgr_truncate*)XLOG_REC_GET_DATA(record);

      rlocator.spcOid = xlrec->rnode.spcNode;
      rlocator.dbOid = xlrec->rnode.dbNode;
      rlocator.relNumber = xlrec->rnode.relNode;
      /**
       * When a new relation fork is initialized on disk, tracking modified blocks is unnecessary
       * since the entire fork starts out empty. Therefore, we set its block limit to 0. The FSM fork
       * is excluded from this process because it isn't completely logged in WAL.
       */
      if ((xlrec->flags & SMGR_TRUNCATE_HEAP) != 0)
      {
         pgmoneta_brt_set_limit_block(brt, &rlocator,
                                      MAIN_FORKNUM, xlrec->blkno);
      }
      if ((xlrec->flags & SMGR_TRUNCATE_VM) != 0)
      {
         /*
          * xlrec->blkno is a heap block count; the visibility map fork is
          * indexed by VM page, so convert it (visibilitymap_truncation_length):
          * one VM page covers HEAPBLOCKS_PER_PAGE = 32672 heap blocks for an
          * 8 KiB page. Using the raw heap block count would leave the VM fork
          * at the wrong length.
          */
         block_number vmlimit = xlrec->blkno / 32672 +
                                ((xlrec->blkno % 32672) != 0 ? 1 : 0);

         pgmoneta_brt_set_limit_block(brt, &rlocator,
                                      VISIBILITYMAP_FORKNUM, vmlimit);

         /*
          * Truncation may clear trailing bits in the last remaining VM page
          * without WAL-logging the page (data checksums and wal_log_hints
          * disabled). Mark it modified so the incremental backup includes its
          * current contents; do this even at a VM page boundary where no bits
          * need clearing. Mirrors the PostgreSQL core fix for bug #19775.
          */
         if (vmlimit > 0)
         {
            if (pgmoneta_brt_mark_block_modified(brt, &rlocator,
                                                 VISIBILITYMAP_FORKNUM, vmlimit - 1))
            {
               pgmoneta_log_error("summarize_smgr_record: cannot mark visibility map block %u modified",
                                  vmlimit - 1);
            }
         }
      }
   }
}

static bool
xlog_record_get_block_tag(struct decoded_xlog_record* record, int block_id,
                          struct rel_file_locator* rlocator, enum fork_number* frk, block_number* blkno)
{
   struct decoded_bkp_block* bkpb;
   /* Check if this record has a specific block reference, basically check the status of a block, modified or not */
   if (!XLOG_REC_HAS_BLOCK_REF(record, block_id))
   {
      return false;
   }

   bkpb = &record->blocks[block_id];

   if (rlocator)
   {
      *rlocator = bkpb->rlocator;
   }
   if (frk)
   {
      *frk = bkpb->forknum;
   }
   if (blkno)
   {
      *blkno = bkpb->blkno;
   }
   return true;
}

char*
pgmoneta_wal_encode_xlog_record(struct decoded_xlog_record* decoded, uint16_t magic_value, char* buffer)
{
   uint32_t total_length = 0;
   uint8_t block_id = 0;
   char* ptr = NULL;
   struct xlog_record record;
   uint16_t data_len = 0;
   uint16_t bimg_len = 0;
   uint16_t hole_offset = 0;
   uint8_t bimg_info = 0;
   uint16_t hole_length = 0;
   int block_data_short = 0;
   int block_data_long = 0;
   int main_data_len = 0;
   struct decoded_bkp_block* blk = NULL;

   record = decoded->header;
   record.xl_pad[0] = 0;
   record.xl_pad[1] = 0;
   record.xl_crc = 0;
   total_length = SIZE_OF_XLOG_RECORD;

   if (decoded->record_origin != INVALID_REP_ORIGIN_ID)
   {
      total_length += sizeof(uint8_t);
      total_length += sizeof(rep_origin_id);
   }

   if (decoded->toplevel_xid != INVALID_TRANSACTION_ID)
   {
      total_length += sizeof(uint8_t);
      total_length += sizeof(transaction_id);
   }

   for (block_id = 0; block_id <= decoded->max_block_id; block_id++)
   {
      blk = &decoded->blocks[block_id];

      if (!blk->in_use)
      {
         continue;
      }

      total_length += sizeof(uint8_t);
      total_length += sizeof(uint8_t);
      total_length += sizeof(uint16_t);

      if (blk->has_image)
      {
         total_length += sizeof(uint16_t);
         total_length += sizeof(uint16_t);
         total_length += sizeof(uint8_t);

         if (pgmoneta_wal_is_bkp_image_compressed(magic_value, blk->bimg_info))
         {
            if (blk->bimg_info & BKPIMAGE_HAS_HOLE)
            {
               total_length += sizeof(uint16_t);
            }
         }
      }

      if (!(blk->flags & BKPBLOCK_SAME_REL))
      {
         total_length += sizeof(struct rel_file_locator);
      }

      total_length += sizeof(block_number);

      if (blk->has_data)
      {
         total_length += blk->data_len;
      }
      if (blk->has_image)
      {
         total_length += blk->bimg_len;
      }
   }

   if (decoded->main_data_len > 0)
   {
      total_length += sizeof(uint8_t);
      if (decoded->main_data_len <= UINT8_MAX)
      {
         total_length += sizeof(uint8_t);
      }
      else
      {
         total_length += sizeof(uint32_t);
      }
   }

   if (decoded->main_data_len > 0)
   {
      total_length += decoded->main_data_len;
   }

   record.xl_tot_len = total_length;

   buffer = malloc(total_length);
   if (!buffer)
   {
      pgmoneta_log_error("Failed to allocate memory for xlog record encoding");
      return NULL;
   }
   ptr = buffer;

   /* Write header */
   memcpy(ptr, &record, SIZE_OF_XLOG_RECORD);
   ptr += SIZE_OF_XLOG_RECORD;

   assert(ptr - buffer == SIZE_OF_XLOG_RECORD);

   /* Write record_origin */
   if (decoded->record_origin != INVALID_REP_ORIGIN_ID)
   {
      /* Write block_id */
      *ptr = (uint8_t)XLR_BLOCK_ID_ORIGIN;
      ptr += sizeof(uint8_t);

      /* Write record_origin */
      memcpy(ptr, &decoded->record_origin, sizeof(rep_origin_id));
      ptr += sizeof(rep_origin_id);
   }

   /* Write toplevel_xid */
   if (decoded->toplevel_xid != INVALID_TRANSACTION_ID)
   {
      /* Write block_id */
      *ptr = (uint8_t)XLR_BLOCK_ID_TOPLEVEL_XID;
      ptr += sizeof(uint8_t);

      /* Write toplevel_xid */
      memcpy(ptr, &decoded->toplevel_xid, sizeof(transaction_id));
      ptr += sizeof(transaction_id);
   }

   /* Write blocks */
   for (block_id = 0; block_id <= decoded->max_block_id; block_id++)
   {
      blk = &decoded->blocks[block_id];

      if (!blk->in_use)
      {
         continue;
      }

      /* Write block_id */
      memcpy(ptr, &block_id, sizeof(uint8_t));
      ptr += sizeof(uint8_t);

      /* Write fork_flags */
      memcpy(ptr, &blk->flags, sizeof(uint8_t));
      ptr += sizeof(uint8_t);

      /* Write data_len */
      data_len = blk->data_len;
      memcpy(ptr, &data_len, sizeof(uint16_t));
      ptr += sizeof(uint16_t);

      /* Write image data if present */
      if (blk->has_image)
      {
         /* Write bimg_len */
         bimg_len = blk->bimg_len;
         memcpy(ptr, &bimg_len, sizeof(uint16_t));
         ptr += sizeof(uint16_t);

         /* Write hole_offset */
         hole_offset = blk->hole_offset;
         memcpy(ptr, &hole_offset, sizeof(uint16_t));
         ptr += sizeof(uint16_t);

         /* Write bimg_info */
         bimg_info = blk->bimg_info;
         memcpy(ptr, &bimg_info, sizeof(uint8_t));
         ptr += sizeof(uint8_t);

         if (pgmoneta_wal_is_bkp_image_compressed(magic_value, blk->bimg_info))
         {
            if (blk->bimg_info & BKPIMAGE_HAS_HOLE)
            {
               hole_length = blk->hole_length;
               memcpy(ptr, &hole_length, sizeof(uint16_t));
               ptr += sizeof(uint16_t);
            }
         }
      }

      /* Write rlocator if not SAME_REL */
      if (!(blk->flags & BKPBLOCK_SAME_REL))
      {
         memcpy(ptr, &blk->rlocator, sizeof(struct rel_file_locator));
         ptr += sizeof(struct rel_file_locator);
      }

      /* Write blkno */
      memcpy(ptr, &blk->blkno, sizeof(block_number));
      ptr += sizeof(block_number);
   }

   /* Write main data block header */
   if (decoded->main_data_len > 0)
   {
      if (decoded->main_data_len <= UINT8_MAX)
      {
         /* Write block_id */
         block_data_short = XLR_BLOCK_ID_DATA_SHORT;
         memcpy(ptr, &block_data_short, sizeof(uint8_t));
         ptr += sizeof(uint8_t);

         /* Write main_data_len (uint8_t) */
         main_data_len = decoded->main_data_len;
         memcpy(ptr, &main_data_len, sizeof(uint8_t));
         ptr += sizeof(uint8_t);
      }
      else
      {
         /* Write block_id */
         block_data_long = XLR_BLOCK_ID_DATA_LONG;
         memcpy(ptr, &block_data_long, sizeof(uint8_t));
         ptr += sizeof(uint8_t);

         /* Write main_data_len (uint32_t) */
         main_data_len = decoded->main_data_len;
         memcpy(ptr, &main_data_len, sizeof(uint32_t));
         ptr += sizeof(uint32_t);
      }
   }

   /* Write actual block images and data */
   for (block_id = 0; block_id <= decoded->max_block_id; block_id++)
   {
      blk = &decoded->blocks[block_id];
      if (!blk->in_use)
      {
         continue;
      }
      /* Write backup image if present */
      if (blk->has_image)
      {
         memcpy(ptr, blk->bkp_image, blk->bimg_len);
         ptr += blk->bimg_len;
      }
      if (blk->has_data)
      {
         memcpy(ptr, blk->data, blk->data_len);
         ptr += blk->data_len;
      }
   }

   /* Write main data */
   if (decoded->main_data_len > 0)
   {
      memcpy(ptr, decoded->main_data, decoded->main_data_len);
      ptr += decoded->main_data_len;
   }

   /* Ensure we've written the correct amount of data */
   assert(ptr - buffer == total_length);

   return buffer;
}

int
pgmoneta_xid_timestamp_map_create(struct xid_timestamp_map** map)
{
   if (map == NULL)
   {
      pgmoneta_log_error("Invalid parameter: map is NULL");
      return 1;
   }

   struct xid_timestamp_map* m = malloc(sizeof(struct xid_timestamp_map));
   if (m == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for XID timestamp map");
      return 1;
   }

   if (pgmoneta_deque_create(false, &m->entries))
   {
      pgmoneta_log_error("Failed to create deque for XID timestamp map");
      free(m);
      return 1;
   }

   m->sorted = false;
   *map = m;
   return 0;
}

void
pgmoneta_xid_timestamp_map_destroy(struct xid_timestamp_map* map)
{
   if (map == NULL)
   {
      return;
   }

   if (map->entries != NULL)
   {
      pgmoneta_deque_destroy(map->entries);
   }
   free(map);
}

int
pgmoneta_xid_timestamp_map_put(struct xid_timestamp_map* map, transaction_id xid, timestamp_tz timestamp)
{
   if (map == NULL)
   {
      pgmoneta_log_error("Invalid parameter: map is NULL");
      return 1;
   }

   map->sorted = false;

   struct xid_timestamp_entry* entry = malloc(sizeof(struct xid_timestamp_entry));
   if (entry == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for XID timestamp entry");
      return 1;
   }

   entry->xid = xid;
   entry->timestamp = timestamp;

   struct value_config config;
   memset(&config, 0, sizeof(struct value_config));
   config.destroy_data = xid_timestamp_entry_destroy;

   pgmoneta_deque_add_with_config(map->entries, NULL, (uintptr_t)entry, &config);

   return 0;
}

int
pgmoneta_xid_timestamp_map_get(struct xid_timestamp_map* map, transaction_id xid, timestamp_tz* timestamp)
{
   if (map == NULL || timestamp == NULL)
   {
      pgmoneta_log_error("Invalid parameter: map or timestamp is NULL");
      return 1;
   }

   if (!map->sorted)
   {
      pgmoneta_xid_timestamp_map_sort(map);
   }

   struct deque_iterator* iter = NULL;
   if (pgmoneta_deque_iterator_create(map->entries, &iter))
   {
      pgmoneta_log_error("Failed to create iterator for XID timestamp map");
      return 1;
   }

   int result = 1;

   while (pgmoneta_deque_iterator_next(iter))
   {
      struct xid_timestamp_entry* entry = (struct xid_timestamp_entry*)pgmoneta_value_data(iter->value);
      if (entry == NULL)
      {
         continue;
      }

      if (entry->xid == xid)
      {
         *timestamp = entry->timestamp;
         result = 0;
         break;
      }
      else if (entry->xid > xid)
      {
         break;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   return result;
}

size_t
pgmoneta_xid_timestamp_map_size(struct xid_timestamp_map* map)
{
   if (map == NULL)
   {
      return 0;
   }

   return pgmoneta_deque_size(map->entries);
}

static void
pgmoneta_xid_timestamp_map_sort(struct xid_timestamp_map* map)
{
   if (map == NULL || map->entries == NULL)
   {
      return;
   }

   if (pgmoneta_deque_size(map->entries) <= 1)
   {
      map->sorted = true;
      return;
   }

   pgmoneta_deque_sort(map->entries, compare_xid_timestamp_entries);
   map->sorted = true;
}

static int
compare_xid_timestamp_entries(struct value* a, struct value* b)
{
   if (a == NULL || b == NULL)
   {
      return 0;
   }

   const struct xid_timestamp_entry* entry_a = (const struct xid_timestamp_entry*)pgmoneta_value_data(a);
   const struct xid_timestamp_entry* entry_b = (const struct xid_timestamp_entry*)pgmoneta_value_data(b);

   if (entry_a == NULL || entry_b == NULL)
   {
      return 0;
   }

   if (entry_a->xid < entry_b->xid)
   {
      return -1;
   }
   if (entry_a->xid > entry_b->xid)
   {
      return 1;
   }
   return 0;
}

static void
xid_timestamp_entry_destroy(uintptr_t data)
{
   free((void*)data);
}

static int
process_commit_record(struct xl_xact_commit* xlrec, uint8_t xl_info, transaction_id xid,
                      bool use_v15_parser, struct xid_timestamp_map* map)
{
   int res;

   if (use_v15_parser)
   {
      struct xl_xact_parsed_commit_v15 parsed;
      pgmoneta_wal_parse_commit_record_ge15(xl_info, xlrec, &parsed);
      res = add_xid_and_subxacts_to_map(xid, parsed.subxacts, parsed.nsubxacts, parsed.xact_time, map);
      free(parsed.twophase_gid);
      return res;
   }
   else
   {
      struct xl_xact_parsed_commit_v14 parsed;
      pgmoneta_wal_parse_commit_record_l15(xl_info, xlrec, &parsed);
      res = add_xid_and_subxacts_to_map(xid, parsed.subxacts, parsed.nsubxacts, parsed.xact_time, map);
      free(parsed.twophase_gid);
      return res;
   }
}

static int
process_abort_record(struct xl_xact_abort* xlrec, uint8_t xl_info, transaction_id xid,
                     bool use_v15_parser, struct xid_timestamp_map* map)
{
   int res;

   if (use_v15_parser)
   {
      struct xl_xact_parsed_abort_v15 parsed;
      pgmoneta_wal_parse_abort_record_ge15(xl_info, xlrec, &parsed);
      res = add_xid_and_subxacts_to_map(xid, parsed.subxacts, parsed.nsubxacts, parsed.xact_time, map);
      free(parsed.twophase_gid);
      return res;
   }
   else
   {
      struct xl_xact_parsed_abort_v14 parsed;
      pgmoneta_wal_parse_abort_record_l15(xl_info, xlrec, &parsed);
      res = add_xid_and_subxacts_to_map(xid, parsed.subxacts, parsed.nsubxacts, parsed.xact_time, map);
      free(parsed.twophase_gid);
      return res;
   }
}

static int
add_xid_and_subxacts_to_map(transaction_id main_xid, transaction_id* subxacts, int nsubxacts,
                            timestamp_tz timestamp, struct xid_timestamp_map* map)
{
   if (pgmoneta_xid_timestamp_map_put(map, main_xid, timestamp))
   {
      pgmoneta_log_error("Failed to add XID %u to timestamp map", main_xid);
      return 1;
   }

   for (int i = 0; i < nsubxacts; i++)
   {
      if (pgmoneta_xid_timestamp_map_put(map, subxacts[i], timestamp))
      {
         pgmoneta_log_warn("Failed to add subXID %u to timestamp map", subxacts[i]);
      }
      else
      {
         pgmoneta_log_trace("Added subXID %u -> timestamp %" PRId64 " to map", subxacts[i], timestamp);
      }
   }

   pgmoneta_log_trace("Added XID %u -> timestamp %" PRId64 " to map with %d subxacts", main_xid, timestamp, nsubxacts);
   return 0;
}

int
pgmoneta_process_xid_timestamp(struct decoded_xlog_record* record, struct xid_timestamp_map* map)
{
   if (record == NULL || map == NULL)
   {
      pgmoneta_log_error("Invalid parameter: record or map is NULL");
      return 1;
   }

   /* Server startup enforces track_commit_timestamp. If server_config exists and is valid,
    * this code path is only reached when commit timestamp tracking is enabled.
    */
   if (server_config != NULL && server_config->valid && !server_config->track_commit_timestamp)
   {
      return 0;
   }

   if (record->header.xl_rmid != RM_XACT_ID || !record->has_xact_timestamp)
   {
      return 0;
   }

   transaction_id xid = record->header.xl_xid;
   if (xid == INVALID_TRANSACTION_ID)
   {
      return 0;
   }

   uint8_t op = record->header.xl_info & XLOG_XACT_OPMASK;

   if (op == XLOG_XACT_COMMIT || op == XLOG_XACT_ABORT)
   {
      bool use_v15_parser = (server_config == NULL || server_config->version == 0 || server_config->version >= 15);

      if (op == XLOG_XACT_COMMIT)
      {
         struct xl_xact_commit* xlrec = (struct xl_xact_commit*)record->main_data;
         if (process_commit_record(xlrec, record->header.xl_info, xid, use_v15_parser, map))
         {
            return 1;
         }
      }
      else /* XLOG_XACT_ABORT */
      {
         struct xl_xact_abort* xlrec = (struct xl_xact_abort*)record->main_data;
         if (process_abort_record(xlrec, record->header.xl_info, xid, use_v15_parser, map))
         {
            return 1;
         }
      }
   }
   else if (op == XLOG_XACT_COMMIT_PREPARED || op == XLOG_XACT_ABORT_PREPARED)
   {
      if (pgmoneta_xid_timestamp_map_put(map, xid, record->xact_timestamp))
      {
         pgmoneta_log_error("Failed to add XID %u to timestamp map", xid);
         return 1;
      }
      pgmoneta_log_trace("Added XID %u -> timestamp %" PRId64 " to map (prepared transaction)", xid, record->xact_timestamp);
   }

   return 0;
}
