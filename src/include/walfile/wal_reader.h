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
#ifndef PGMONETA_WAL_READER_H
#define PGMONETA_WAL_READER_H

#ifdef __cplusplus
extern "C" {
#endif

/* pgmoneta-related includes */
#include <pgmoneta.h>
#include <deque.h>
#include <value.h>
#include <walfile/transaction.h>

#include <stdio.h>
#include <stdlib.h>

/* Typedefs */
typedef uint32_t timeline_id;
typedef uint64_t xlog_rec_ptr;
typedef uint32_t pg_crc32c;
typedef uint8_t rmgr_id;
typedef uint64_t xlog_seg_no;
typedef uint16_t rep_origin_id;
typedef int64_t timestamp_tz;

typedef int buffer;
typedef uint32_t block_number;
typedef unsigned int oid;
typedef oid rel_file_number;

/* Typedefs */
typedef int64_t timestamp_tz;

/* #define variables */
#define MAXIMUM_ALIGNOF    8 // TODO: double check this value
#define ALIGNOF_SHORT      2 // TODO: double check this value
#define InvalidXLogRecPtr  0
#define InvalidBlockNumber ((uint32_t)0xFFFFFFFF)
#define InvalidBuffer      0
#define XLOG_PAGE_MAGIC    WAL_MAGIC_V14 /**< WAL version indicator */

/* WAL Magic Numbers */
#define WAL_MAGIC_V13             0xD106 /**< PostgreSQL 13 WAL magic number */
#define WAL_MAGIC_V14             0xD10D /**< PostgreSQL 14 WAL magic number */
#define WAL_MAGIC_V15             0xD110 /**< PostgreSQL 15 WAL magic number */
#define WAL_MAGIC_V16             0xD113 /**< PostgreSQL 16 WAL magic number */
#define WAL_MAGIC_V17             0xD116 /**< PostgreSQL 17 WAL magic number */
#define WAL_MAGIC_V18             0xD118 /**< PostgreSQL 18 WAL magic number */
#define WAL_MAGIC_V19             0xD122 /**< PostgreSQL 19 WAL magic number */
#define InvalidOid                ((oid)0)
#define FLEXIBLE_ARRAY_MEMBER     /* empty */
#define INVALID_REP_ORIGIN_ID     0
#define XLR_MAX_BLOCK_ID          32
#define XLR_BLOCK_ID_DATA_SHORT   255
#define XLR_BLOCK_ID_DATA_LONG    254
#define XLR_BLOCK_ID_ORIGIN       253
#define XLR_BLOCK_ID_TOPLEVEL_XID 252
#define BKPBLOCK_FORK_MASK        0x0F
#define BKPBLOCK_FLAG_MASK        0xF0
#define BKPBLOCK_HAS_IMAGE        0x10 /* Block data is an XLogRecordBlockImage */
#define BKPBLOCK_HAS_DATA         0x20
#define BKPBLOCK_WILL_INIT        0x40 /* Redo will re-init the page */
#define BKPBLOCK_SAME_REL         0x80 /* rel_file_locator omitted, same as previous */
#define BKPIMAGE_HAS_HOLE         0x01 /* Page image has a "hole" */
#define BKPIMAGE_IS_COMPRESSED    0x02 /* Page image is compressed */
#define BKPIMAGE_COMPRESS_PGLZ    0x04
#define BKPIMAGE_COMPRESS_LZ4     0x08
#define BKPIMAGE_COMPRESS_ZSTD    0x10

#define SIZE_OF_XLOG_LONG_PHD     MAXALIGN(sizeof(struct xlog_long_page_header_data))
#define SIZE_OF_XLOG_SHORT_PHD    MAXALIGN(sizeof(struct xlog_page_header_data))
#define SIZE_OF_XLOG_RECORD       (offsetof(struct xlog_record, xl_crc) + sizeof(pg_crc32c))

#define DEFAULT_WAL_SEGZ_BYTES    (16 * 1024 * 1024)

/* #define macros */
#define MAXALIGN(x)              (((x) + (sizeof(void*) - 1)) & ~(sizeof(void*) - 1))
#define TYPEALIGN(ALIGNVAL, LEN) (((uintptr_t)(LEN) + ((ALIGNVAL) - 1)) & ~((uintptr_t)((ALIGNVAL) - 1)))
#define MAXALIGNTYPE(LEN)        TYPEALIGN(MAXIMUM_ALIGNOF, (LEN))
#define SHORTALIGN(LEN)          TYPEALIGN(ALIGNOF_SHORT, (LEN))

/* When record crosses page boundary, set this flag in new page's header */
#define XLP_FIRST_IS_CONTRECORD 0x0001

/* This flag indicates a "long" page header */
#define XLP_LONG_HEADER 0x0002

/* Replaces a missing contrecord; see CreateOverwriteContrecordRecord.
 * Note: in PostgreSQL 18 this bit was 0x0008; PostgreSQL 19 reused 0x0004.
 * The macros directly below (without a suffix) describe the PostgreSQL 19
 * wiring, i.e. the encoding the walbridge emits downstream. */
#define XLP_FIRST_IS_OVERWRITE_CONTRECORD 0x0004

/* All defined flag bits in xlp_info (used for validity checking of header) */
#define XLP_ALL_FLAGS 0x0007

/* PostgreSQL 18 (host input side of the walbridge):
 * - XLP_BKP_REMOVABLE (0x0004) existed in 18 and was removed in 19.
 * - XLP_FIRST_IS_OVERWRITE_CONTRECORD lived at 0x0008 in 18.
 * Store/encode build fresh page headers, so upstream page flags never reach
 * the downstream stream; these constants exist for the explicit remap used
 * when inspecting/forwarding upstream page headers. */
#define XLP_BKP_REMOVABLE_V18                 0x0004
#define XLP_FIRST_IS_OVERWRITE_CONTRECORD_V18 0x0008
#define XLP_ALL_FLAGS_V18                     0x000F

#define XLogRecHasBlockRef(record, block_id) \
   ((record->max_block_id >= (block_id)) &&  \
    (record->blocks[block_id].in_use))

#define XLogRecHasBlockImage(record, block_id) \
   (record->blocks[block_id].has_image)

#define XLogRecHasBlockData(record, block_id) \
   (record->blocks[block_id].has_data)

#define LSN_FORMAT_ARGS(lsn)                         ((uint32_t)((lsn) >> 32)), ((uint32_t)(lsn))
#define XLOG_REC_GET_DATA(record)                    ((record)->main_data)
#define XLOG_REC_GET_INFO(record)                    ((record)->header.xl_info)
#define XLOG_REC_GET_BLOCK(record, i)                (&record->blocks[(i)])
#define XLOG_REC_BLOCK_IMAGE_APPLY(record, block_id) (record->blocks[block_id].apply_image)
#define XLOG_REC_GET_ORIGIN(record)                  (record->record_origin)
#define XLOG_REC_GET_DATA_LEN(record)                (record->main_data_len)

#define XLOG_SEG_NO_OFFEST_TO_REC_PTR(segno, offset, wal_segsz_bytes, dest) \
   (dest) = (segno) * (wal_segsz_bytes) + (offset)
#define XLOG_REC_HAS_BLOCK_REF(record, block_id) \
   ((record->max_block_id >= (block_id)) && (record->blocks[block_id].in_use))
/* Enums */

/**
 * @enum fork_number
 * @brief Enumeration of different fork numbers.
 *
 * This enum represents various fork types used in PostgreSQL.
 */
enum fork_number {
   InvalidForkNumber = -1, /**< Invalid fork number. */
   MAIN_FORKNUM = 0,       /**< Main fork. */
   FSM_FORKNUM,            /**< Free space map fork. */
   VISIBILITYMAP_FORKNUM,  /**< Visibility map fork. */
   INIT_FORKNUM,           /**< Initialization fork. */

   /*
    * NOTE: if you add a new fork, change MAX_FORKNUM and possibly
    * FORKNAMECHARS below, and update the forkNames array in
    * src/common/relpath.c
    */
};

/**
 * @enum wal_level
 * @brief Enumeration of WAL levels.
 *
 * Represents the various levels of WAL (Write-Ahead Logging).
 */
enum wal_level {
   WAL_LEVEL_MINIMAL = 0, /**< Minimal WAL logging. */
   WAL_LEVEL_REPLICA,     /**< WAL logging for replication. */
   WAL_LEVEL_LOGICAL      /**< Logical WAL logging. */
};

/* Structs */

struct walfile;                    /* Forward declaration of walfile, defined in walfile.h. */
struct xlog_long_page_header_data; /* Forward declaration of xlog_long_page_header_data, defined in walfile.h */
struct block_ref_table;            /* Forward declaration of block reference table structure, defined in brt.h */
/**
 * @struct xlog_page_header_data
 * @brief Represents the header of an XLOG page.
 *
 * Contains metadata for an XLOG page including magic value,
 * timeline ID, and page address.
 *
 * Fields:
 * - xlp_magic: Magic value for correctness checks.
 * - xlp_info: Flag bits for the page.
 * - xlp_tli: Timeline ID of the first record on the page.
 * - xlp_pageaddr: XLOG address of this page.
 * - xlp_rem_len: Remaining length of data for the record.
 */
struct xlog_page_header_data
{
   uint16_t xlp_magic;        /**< Magic value for correctness checks. */
   uint16_t xlp_info;         /**< Flag bits for the page. */
   timeline_id xlp_tli;       /**< Timeline ID of the first record on the page. */
   xlog_rec_ptr xlp_pageaddr; /**< XLOG address of this page. */
   uint32_t xlp_rem_len;      /**< Remaining length of data for the record. */
};

/**
 * @struct xlog_record
 * @brief Represents an XLOG record.
 *
 * Contains metadata for an XLOG record, including transaction ID,
 * previous record pointer, and CRC.
 *
 * Fields:
 * - xl_tot_len: Total length of the entire record.
 * - xl_xid: Transaction ID associated with the record.
 * - xl_prev: Pointer to the previous record in the log.
 * - xl_info: Flag bits for the record.
 * - xl_rmid: Resource manager ID for this record.
 * - xl_crc: CRC for this record.
 */
struct xlog_record
{
   uint32_t xl_tot_len;   /**< Total length of the entire record. */
   transaction_id xl_xid; /**< Transaction ID associated with the record. */
   xlog_rec_ptr xl_prev;  /**< Pointer to the previous record in the log. */
   uint8_t xl_info;       /**< Flag bits for the record. */
   rmgr_id xl_rmid;       /**< Resource manager ID for this record. */
   uint8_t xl_pad[2];     /**< 2 bytes of padding to match PostgreSQL's layout. */
   pg_crc32c xl_crc;      /**< CRC for this record. */
};

/**
 * @struct partial_xlog_record
 * @brief Represents a partial xlog record.
 *
 * Contains both header and data portions, along with tracking information
 * for proper record reconstruction.
 *
 * Fields:
 * - data_buffer: Buffer containing the record's data portion
 * - xlog_record: Pointer to the record's header structure
 * - data_buffer_bytes_read: Total Number of bytes read for the data portion
 * - xlog_record_bytes_read: Number of bytes read for the header portion
 */

struct partial_xlog_record
{
   char* data_buffer;               /**< Data portion of the record. */
   char* xlog_record;               /**< Pointer to the xlog record. */
   uint32_t data_buffer_bytes_read; /**< Length of the total data read in data_buffer. */
   uint32_t xlog_record_bytes_read; /**< Length of the total data read in xlog_record buffer. */
   xlog_seg_no from_seg;            /**< Segment whose parse produced this partial record. */
   xlog_rec_ptr lsn;                /**< Absolute LSN (record start) of the partial record. */
};

/**
 * @struct rel_file_locator
 * @brief Identifies a relation file.
 *
 * Used to locate a relation file by tablespace, database, and relation ID.
 *
 * Fields:
 * - spcOid: Tablespace OID.
 * - dbOid: Database OID.
 * - relNumber: Relation file number.
 */
struct rel_file_locator
{
   oid spcOid;                /**< Tablespace OID. */
   oid dbOid;                 /**< Database OID. */
   rel_file_number relNumber; /**< Relation file number. */
};

/**
 * @struct decoded_bkp_block
 * @brief Represents a decoded backup block.
 *
 * Contains information about a block reference, including whether
 * it is in use, has an image, and related data.
 *
 * Fields:
 * - in_use: Indicates if this block reference is in use.
 * - rlocator: Locator for the referenced block.
 * - forknum: Fork number of the block.
 * - blkno: Block number.
 * - prefetch_buffer: Prefetching workspace.
 * - flags: Copy of the fork_flags field from the block header.
 * - has_image: Indicates if the block has an image.
 * - apply_image: Indicates if the image should be applied.
 * - bkp_image: Backup image of the block.
 * - hole_offset: Offset of the hole in the image.
 * - hole_length: Length of the hole in the image.
 * - bimg_len: Length of the backup image.
 * - bimg_info: Additional information about the backup image.
 * - has_data: Indicates if the block has associated data.
 * - data: Data associated with the block.
 * - data_len: Length of the data.
 * - data_bufsz: Buffer size for the data.
 */
struct decoded_bkp_block
{
   bool in_use;                      /**< Indicates if this block reference is in use. */
   struct rel_file_locator rlocator; /**< Locator for the referenced block. */
   enum fork_number forknum;         /**< Fork number of the block. */
   block_number blkno;               /**< Block number. */
   buffer prefetch_buffer;           /**< Prefetching workspace. */
   uint8_t flags;                    /**< Copy of the fork_flags field from the block header. */
   bool has_image;                   /**< Indicates if the block has an image. */
   bool apply_image;                 /**< Indicates if the image should be applied. */
   char* bkp_image;                  /**< Backup image of the block. */
   uint16_t hole_offset;             /**< Offset of the hole in the image. */
   uint16_t hole_length;             /**< Length of the hole in the image. */
   uint16_t bimg_len;                /**< Length of the backup image. */
   uint8_t bimg_info;                /**< Additional information about the backup image. */
   bool has_data;                    /**< Indicates if the block has associated data. */
   char* data;                       /**< Data associated with the block. */
   uint16_t data_len;                /**< Length of the data. */
   uint16_t data_bufsz;              /**< Buffer size for the data. */
};

/**
 * @struct decoded_xlog_record
 * @brief Represents a decoded XLOG record.
 *
 * Contains the decoded contents of an XLOG record, including
 * block references, main data, and transaction information.
 *
 * Fields:
 * - size: Total size of the decoded record.
 * - oversized: Indicates if the record is outside the regular decode buffer.
 * - next: Link to the next decoded record in the queue.
 * - lsn: Location of the record.
 * - next_lsn: Location of the next record.
 * - header: Header of the record.
 * - record_origin: Origin ID of the record.
 * - toplevel_xid: Top-level transaction ID.
 * - main_data: Main data portion of the record.
 * - main_data_len: Length of the main data portion.
 * - max_block_id: Highest block ID in use (-1 if none).
 * - blocks: Array of decoded backup blocks.
 * - partial: Indicates if the record is partial.
 * - segment_size: WAL segment size in bytes.
 */
struct decoded_xlog_record
{
   size_t size;                                           /**< Total size of the decoded record. */
   bool oversized;                                        /**< Indicates if the record is outside the regular decode buffer. */
   struct decoded_xlog_record* next;                      /**< Link to the next decoded record in the queue. */
   xlog_rec_ptr lsn;                                      /**< Location of the record. */
   xlog_rec_ptr next_lsn;                                 /**< Location of the next record. */
   struct xlog_record header;                             /**< Header of the record. */
   rep_origin_id record_origin;                           /**< Origin ID of the record. */
   transaction_id toplevel_xid;                           /**< Top-level transaction ID. */
   timestamp_tz xact_timestamp;                           /**< Commit or abort timestamp, when available. */
   bool has_xact_timestamp;                               /**< Indicates if xact_timestamp is available. */
   char* main_data;                                       /**< Main data portion of the record. */
   uint32_t main_data_len;                                /**< Length of the main data portion. */
   uint32_t block_size;                                   /**< Block size. */
   int max_block_id;                                      /**< Highest block ID in use (-1 if none). */
   struct decoded_bkp_block blocks[XLR_MAX_BLOCK_ID + 1]; /**< Array of decoded backup blocks. */
   bool partial;                                          /**< Indicates if the record is partial. */
   uint32_t segment_size;                                 /**< WAL segment size in bytes. */
};

/**
 * @struct rel_file_node
 * @brief Identifies a relation file node.
 *
 * Used to locate a relation file by tablespace, database, and relation ID.
 *
 * Fields:
 * - spcNode: Tablespace OID.
 * - dbNode: Database OID.
 * - relNode: Relation OID.
 */
struct rel_file_node
{
   oid spcNode; /**< Tablespace OID. */
   oid dbNode;  /**< Database OID. */
   oid relNode; /**< Relation OID. */
};

/**
 * @struct column_widths
 * @brief Stores the widths of various columns for display formatting.
 *
 * This structure holds the widths of different columns used in displaying
 * WAL record information, ensuring consistent formatting.
 *
 * Fields:
 * - rm_width: Width of the resource manager column.
 * - lsn_width: Width of the LSN column.
 * - rec_width: Width of the record type column.
 * - tot_width: Width of the total length column.
 * - xid_width: Width of the transaction ID column.
 */
struct column_widths
{
   int rm_width;  /**< Width of the resource manager column. */
   int lsn_width; /**< Width of the LSN column. */
   int rec_width; /**< Width of the record type column. */
   int tot_width; /**< Width of the total length column. */
   int xid_width; /**< Width of the transaction ID column. */
   int ts_width;  /**< Width of the timestamp column. */
};

/**
 * @struct xid_timestamp_entry
 * @brief Represents a single XID to timestamp mapping entry.
 *
 * This structure maps a transaction ID to its commit timestamp.
 *
 * Fields:
 * - xid: The transaction ID.
 * - timestamp: The commit/abort timestamp for the transaction.
 */
struct xid_timestamp_entry
{
   transaction_id xid;     /**< The transaction ID. */
   timestamp_tz timestamp; /**< The commit/abort timestamp. */
};

/**
 * @struct xid_timestamp_map
 * @brief A mapping from transaction IDs to their timestamps.
 *
 * This structure maintains a collection of XID -> timestamp mappings,
 * allowing efficient lookup of transaction commit times.
 *
 * This subsystem requires PostgreSQL track_commit_timestamp to be enabled.
 * If track_commit_timestamp is disabled, WAL transaction timestamp handling is
 * unsupported and startup will fail.
 *
 * Fields:
 * - entries: Deque of XID timestamp entries.
 * - sorted: Whether deque entries are sorted and ready for sequential lookup.
 */
struct xid_timestamp_map
{
   struct deque* entries; /**< Deque of XID timestamp entries. */
   bool sorted;           /**< Whether deque entries are sorted and ready for sequential lookup. */
};

/* External variables */
extern struct server* server_config;

/**
 * Track the WAL magic value currently being displayed/decoded.
 * This is used for version-gated decode/format logic in RMGR descriptions,
 * especially for intra-major WAL format bumps like PostgreSQL 19.
 */
void pgmoneta_wal_set_current_magic(uint16_t magic_value);
uint16_t pgmoneta_wal_get_current_magic(void);

/* Function definitions */

/**
 * Validate and extract base WAL filename from path
 * @param path The full path to the WAL file
 * @param base_filename Output parameter for the base WAL filename (optional, can be NULL)
 * @param segno Output parameter for segment number (optional, can be NULL)
 * @param wal_size The WAL segment size in bytes (use 0 for default)
 * @return 0 on success, 1 on error
 */
int
pgmoneta_validate_wal_filename(char* path, char** base_filename, xlog_seg_no* segno, int wal_size);

/**
 * Parses a WAL file and populates server information.
 *
 * @param path The file path of the WAL file.
 * @param server The index of the server structure, if -1, config.servers[0] will be initialized based on magic value.
 * @param wal_file The WAL file structure to be populated with parsed data.
 * @return 0 on success, otherwise 1.
 */
int
pgmoneta_wal_parse_wal_file(char* path, int server, struct walfile* wal_file);

/**
 * Parses a WAL file from a record boundary. A .partial file may still be
 * growing: parsing stops quietly at the first record that is not written
 * completely or fails its CRC.
 *
 * @param path The file path of the WAL file.
 * @param server The index of the server structure, see pgmoneta_wal_parse_wal_file().
 * @param start 0, or the end offset returned by an earlier parse of the same segment.
 * @param end The offset after the last complete record, or start if there is none.
 * @param wal_file The WAL file structure to be populated with parsed data.
 * @return 0 on success, otherwise 1.
 */
int
pgmoneta_wal_parse_wal_file_from(char* path, int server, uint32_t start, uint32_t* end, struct walfile* wal_file);

/**
 * Retrieves block data from the decoded XLOG record.
 *
 * @param record The decoded XLOG record.
 * @param block_id The block ID to retrieve data from.
 * @param len Pointer to store the length of the retrieved data.
 * @return The block data.
 */
char*
pgmoneta_wal_get_record_block_data(struct decoded_xlog_record* record, uint8_t block_id, size_t* len);

/**
 * Get block reference information for a WAL record
 * 
 * @param buf Buffer to append to (can be NULL)
 * @param record The decoded WAL record
 * @param pretty Whether to format prettily
 * @param detailed_format Whether to use detailed format
 * @param fpi_len Pointer to store FPI length
 * @param magic_value WAL magic value
 * @return Updated buffer with block reference info
 */
char*
get_record_block_ref_info(char* buf, struct decoded_xlog_record* record,
                          bool pretty, bool detailed_format,
                          uint32_t* fpi_len, uint16_t magic_value);

/**
 * Enhance WAL record description with operation context
 * 
 * @param record_desc Base record description
 * @param rmid Resource manager ID
 * @param info xl_info flags
 * @return Enhanced description string
 */
char*
enhance_description(char* record_desc, uint8_t rmid, uint8_t info);

/**
 * Checks if the backup image is compressed.
 *
 * @param server_info The server structure for context.
 * @param bimg_info The backup image information to check.
 * @return true if the image is compressed, false otherwise.
 */
bool
pgmoneta_wal_is_bkp_image_compressed(uint16_t magic_value, uint8_t bimg_info);

/**
 * Describes an array in a formatted string.
 *
 * This function formats an array into a readable string description.
 * It appends the description to the provided buffer.
 *
 * @param buf The buffer to append the array description to.
 * @param array The array to describe.
 * @param elem_size The size of each element in the array.
 * @param count The number of elements in the array.
 * @return A pointer to the updated buffer containing the array description.
 */
char*
pgmoneta_wal_array_desc(char* buf, void* array, size_t elem_size, int count);

/**
 * Displays the contents of a decoded WAL record.
 *
 * This function prints the contents of a decoded Write-Ahead Log (WAL) record
 * for debugging or inspection purposes.
 *
 * @param record The decoded WAL record to display.
 * @param magic_value The magic value associated with the WAL record.
 * @param type The type of value to display.
 * @param out The output descriptor
 * @param quiet Is the WAL file printed
 * @param color Are colors used
 * @param rms The resource managers
 * @param start_lsn The start LSN
 * @param end_lsn The end LSN
 * @param xids The XIDs
 * @param limit The limit
 * @param included_objects Objects that will include wal records that reference them
 * @param widths The column widths for consistent formatting
 * @param xid_ts_map The XID to timestamp mapping for looking up timestamps
 */
void
pgmoneta_wal_record_display(struct decoded_xlog_record* record, uint16_t magic_value, enum value_type type, FILE* out,
                            bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn,
                            struct deque* xids, uint32_t limit, char** included_objects, struct column_widths* widths,
                            struct xid_timestamp_map* xid_ts_map);

/**
 * Display the ocuurance of resource manager in WAL records
 * @param record The decoded WAL record to display.
 * @param start_lsn The start LSN
 * @param end_lsn The end LSN
 * @param limit The limit
 */
void
pgmoneta_wal_record_modify_rmgr_occurance(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn);

/**
 * Collect detailed WAL statistics for resource managers
 * @param record The decoded WAL record to analyze
 * @param start_lsn The start LSN
 * @param end_lsn The end LSN
 */
void
pgmoneta_wal_record_collect_stats(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn);

/**
 * Summarizes the contents of a decoded WAL record
 *
 * @param record The decoded WAL record to summarize.
 * @param start_lsn The start LSN
 * @param end_lsn The end LSN
 * @param brt The block reference table
 * @return 0 is success, otherwise failure
 */
int
pgmoneta_wal_record_summary(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn, struct block_ref_table* brt);

/**
 * Encodes a WAL record into a buffer.
 *
 * This function encodes a WAL record into a buffer (reverse of decoding).
 *
 * @param decoded The decoded WAL record to encode.
 * @param magic_value The magic value associated with the WAL record.
 * @param buffer The buffer to store the encoded record.
 * @return A pointer to the buffer containing the encoded record.
 */
char*
pgmoneta_wal_encode_xlog_record(struct decoded_xlog_record* decoded, uint16_t magic_value, char* buffer);

/**
 * This function tracks the number of WAL records for each resource manager
 *
 * @param decoded The decoded WAL record to encode.
 * @param start_lsn The start LSN
 * @param end_lsn The end LSN
 */
void
pgmoneta_wal_record_modify_rmgr_occurance(struct decoded_xlog_record* record, uint64_t start_lsn, uint64_t end_lsn);

/**
 * Calculates the widths of various columns for display formatting.
 *
 * This function calculates the widths of different columns used in displaying
 * WAL record information, ensuring consistent formatting.
 *
 * @param wf The WAL file structure containing records to analyze.
 * @param start_lsn The start LSN for filtering records.
 * @param end_lsn The end LSN for filtering records.
 * @param rms Deque of resource managers to consider.
 * @param xids Deque of transaction IDs to consider.
 * @param included_objects Objects that will include wal records that reference them
 * @param widths Pointer to the column_widths structure to populate with calculated widths.
 */
void
pgmoneta_calculate_column_widths(struct walfile* wf, uint64_t start_lsn, uint64_t end_lsn,
                                 struct deque* rms, struct deque* xids, char** included_objects,
                                 struct column_widths* widths);

/**
 * Create a new deque-backed XID timestamp map
 *
 * @param initial_capacity Initial capacity hint for the map
 * @param map Output parameter for the created map
 * @return 0 on success, 1 on error
 */
int
pgmoneta_xid_timestamp_map_create(struct xid_timestamp_map** map);

/**
 * Destroy an XID timestamp map
 *
 * @param map The map to destroy
 */
void
pgmoneta_xid_timestamp_map_destroy(struct xid_timestamp_map* map);

/**
 * Add or update an XID -> timestamp mapping
 *
 * @param map The XID timestamp map
 * @param xid The transaction ID
 * @param timestamp The commit/abort timestamp
 * @return 0 on success, 1 on error
 */
int
pgmoneta_xid_timestamp_map_put(struct xid_timestamp_map* map, transaction_id xid, timestamp_tz timestamp);

/**
 * Get the timestamp for a given XID
 *
 * @param map The XID timestamp map
 * @param xid The transaction ID to look up
 * @param timestamp Output parameter for the timestamp
 * @return 0 if found, 1 if not found
 */
int
pgmoneta_xid_timestamp_map_get(struct xid_timestamp_map* map, transaction_id xid, timestamp_tz* timestamp);

/**
 * Get the size of the XID timestamp map
 *
 * @param map The XID timestamp map
 * @return The number of entries in the map
 */
size_t
pgmoneta_xid_timestamp_map_size(struct xid_timestamp_map* map);

/**
 * Process a WAL record and extract XID -> timestamp mapping
 *
 * This function examines a decoded WAL record and extracts transaction
 * commit/abort timestamps, adding them to the XID timestamp map.
 *
 * @param record The decoded WAL record to process
 * @param map The XID timestamp map to populate
 * @return 0 on success, 1 on error
 */
int
pgmoneta_process_xid_timestamp(struct decoded_xlog_record* record, struct xid_timestamp_map* map);

/**
 * Get the end of a record: its start plus its length, plus the
 * page headers it crosses
 *
 * @param record The record
 * @return The end of the record
 */
uint64_t
pgmoneta_wal_record_end_lsn(struct decoded_xlog_record* record);

#ifdef __cplusplus
}
#endif

#endif // PGMONETA_WAL_READER_H
