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
#include <compression.h>
#include <extraction.h>
#include <lz4_compression.h>
#include <unistd.h>
#include <files.h>
#include <logging.h>
#include <storage.h>
#include <stream.h>
#include <tar.h>
#include <utils.h>
#include <vfile.h>
#include <workers.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct bounded_vfile
{
   struct vfile super;
   struct vfile* destination;
   uint64_t written;
   uint64_t limit;
};
static int bounded_vfile_write(struct vfile* vfile, void* buffer, size_t size, bool last_chunk);
static int bounded_vfile_close(struct vfile* vfile);
static struct vfile* bounded_vfile_create(struct vfile* destination, uint64_t limit);

static uint32_t
normalize_file_type(uint32_t type)
{
   uint32_t normalized = type;

   if ((normalized & (PGMONETA_FILE_TYPE_GZIP |
                      PGMONETA_FILE_TYPE_LZ4 |
                      PGMONETA_FILE_TYPE_ZSTD |
                      PGMONETA_FILE_TYPE_BZ2)) != 0)
   {
      normalized |= PGMONETA_FILE_TYPE_COMPRESSED;
   }

   return normalized;
}

/**
 * Map a file type bitmask to the compression enum for the streamer.
 * Derives the compression method from the file suffix, not global config.
 */
static int
bitmask_to_compression(uint32_t file_type)
{
   if (file_type & PGMONETA_FILE_TYPE_GZIP)
   {
      return COMPRESSION_CLIENT_GZIP;
   }
   if (file_type & PGMONETA_FILE_TYPE_ZSTD)
   {
      return COMPRESSION_CLIENT_ZSTD;
   }
   if (file_type & PGMONETA_FILE_TYPE_LZ4)
   {
      return COMPRESSION_CLIENT_LZ4;
   }
   if (file_type & PGMONETA_FILE_TYPE_BZ2)
   {
      return COMPRESSION_CLIENT_BZIP2;
   }
   return COMPRESSION_NONE;
}

/**
 * Determine the encryption type for a file from its bitmask.
 * The .aes suffix doesn't distinguish AES variants; the decryptor takes
 * the actual mode from the format byte in the file header.
 */
static int
bitmask_to_encryption(uint32_t file_type)
{
   struct common_configuration* config = NULL;

   if (file_type & PGMONETA_FILE_TYPE_ENCRYPTED)
   {
      config = (struct common_configuration*)shmem;

      if (config != NULL)
      {
         switch (config->encryption)
         {
            case ENCRYPTION_AES_256_GCM:
            case ENCRYPTION_AES_192_GCM:
            case ENCRYPTION_AES_128_GCM:
               return config->encryption;
            default:
               break;
         }
      }

      return ENCRYPTION_AES_256_GCM;
   }

   return ENCRYPTION_NONE;
}

/**
 * Stream-restore a file: reads src, decrypts+decompresses via streamer(RESTORE),
 * writes the result to dst. All processing happens in memory — no temp files.
 *
 * @param src The source file path (e.g. "file.zstd.aes")
 * @param dst The destination file path (e.g. "file")
 * @param encryption The encryption type (ENCRYPTION_* constant)
 * @param compression The compression type (COMPRESSION_* constant)
 * @param failures The failure deque
 * @return 0 upon success, otherwise 1
 */
static int
stream_restore_file(char* src, char* dst, int encryption, int compression, struct deque* failures)
{
   struct streamer* strm = NULL;
   struct vfile* reader = NULL;
   struct vfile* writer = NULL;
   bool writer_added = false;
   char* buf = NULL;
   size_t num_read = 0;
   bool last_chunk = false;
   char* dir_path = NULL;

   /* Ensure parent directory exists */
   dir_path = pgmoneta_append(dir_path, dst);
   if (dir_path != NULL)
   {
      /* Not dirname(): on macOS all threads share its result buffer */
      char* slash = strrchr(dir_path, '/');

      if (slash != NULL && slash != dir_path)
      {
         *slash = '\0';

         if (pgmoneta_mkdir(dir_path))
         {
            pgmoneta_log_error("extraction: failed to create parent directory for %s", dst);
            free(dir_path);
            goto error;
         }
      }
      free(dir_path);
      dir_path = NULL;
   }

   /* Too big for the stack of a worker thread on macOS */
   buf = malloc(BUFFER_SIZE);
   if (buf == NULL)
   {
      pgmoneta_log_error("extraction: failed to allocate buffer for %s", src);
      goto error;
   }

   if (pgmoneta_vfile_create_local(src, "r", &reader))
   {
      pgmoneta_log_error("extraction: failed to create reader for %s", src);
      goto error;
   }

   if (pgmoneta_streamer_create(STREAMER_MODE_RESTORE, encryption, compression, &strm))
   {
      pgmoneta_log_error("extraction: failed to create restore streamer");
      goto error;
   }

   if (pgmoneta_vfile_create_local(dst, "wb", &writer))
   {
      pgmoneta_log_error("extraction: failed to create writer for %s", dst);
      goto error;
   }

   if (pgmoneta_streamer_add_destination(strm, writer))
   {
      pgmoneta_log_error("extraction: failed to add destination");
      goto error;
   }
   writer_added = true;

   do
   {
      if (reader->read(reader, buf, BUFFER_SIZE, &num_read, &last_chunk))
      {
         pgmoneta_log_error("extraction: failed to read from %s", src);
         goto error;
      }

      if (pgmoneta_streamer_write(strm, buf, num_read, last_chunk))
      {
         pgmoneta_log_error("extraction: failed to stream data");
         goto error;
      }
   }
   while (!last_chunk);

   pgmoneta_vfile_destroy(reader);
   pgmoneta_streamer_destroy(strm);
   free(buf);

   return 0;

error:
   pgmoneta_record_failure(failures, "extraction: failed to restore %s", src);
   pgmoneta_vfile_destroy(reader);
   if (!writer_added)
   {
      pgmoneta_vfile_destroy(writer);
   }
   pgmoneta_streamer_destroy(strm);
   free(buf);
   return 1;
}

/**
 * Extract a file to a target path (copy=true path).
 *
 * Uses streamer(RESTORE) for in-memory decryption and decompression.
 * No intermediate files are created.
 *
 * For encrypted and/or compressed files:
 *   Stream-restore (decrypt+decompress) directly to destination.
 *
 * For plain files:
 *   Simple file copy.
 */
static int
extract_file_to_path(char* file_path, uint32_t type, struct deque* failures, char** destination)
{
   char* dest_name = NULL;
   uint32_t file_type = type;
   int compression = COMPRESSION_NONE;
   int encryption = ENCRYPTION_NONE;

   if (file_path == NULL || destination == NULL || *destination == NULL)
   {
      goto error;
   }

   if (file_type == PGMONETA_FILE_TYPE_UNKNOWN)
   {
      file_type = pgmoneta_extraction_get_file_type(file_path);
   }
   file_type = normalize_file_type(file_type);

   if ((file_type & (PGMONETA_FILE_TYPE_ENCRYPTED | PGMONETA_FILE_TYPE_COMPRESSION_MASK)) == 0)
   {
      /* No encryption or compression — just copy */
      if (pgmoneta_copy_file(file_path, *destination, NULL))
      {
         goto error;
      }
      return 0;
   }

   /* Derive compression and encryption from file bitmask */
   compression = bitmask_to_compression(file_type);
   encryption = bitmask_to_encryption(file_type);

   /* Determine destination name by stripping encryption+compression suffixes */
   if (pgmoneta_extraction_strip_suffix(*destination, file_type & ~PGMONETA_FILE_TYPE_TAR, &dest_name))
   {
      goto error;
   }

   /* Handle .tgz: strip_suffix removes .tgz entirely, re-add .tar */
   if (pgmoneta_ends_with(*destination, ".tgz") || pgmoneta_ends_with(*destination, ".tgz.aes"))
   {
      dest_name = pgmoneta_append(dest_name, ".tar");
   }

   /* Stream-restore: decrypt+decompress in one pass, no temp files */
   if (stream_restore_file(file_path, dest_name, encryption, compression, failures))
   {
      goto error;
   }

   free(*destination);
   *destination = dest_name;

   return 0;

error:
   free(dest_name);
   return 1;
}

/**
 * Extract a tar archive to a directory (copy=false path).
 *
 * Uses streamer(RESTORE) for in-memory decryption and decompression.
 * For encrypted+compressed tar:
 *   1. Stream-restore to a temp tar file (decrypt+decompress in one pass)
 *   2. Untar to destination
 *   3. Clean up temp tar
 */
static int
extract_archive_to_directory(char* file_path, uint32_t type, struct deque* failures, char* destination)
{
   char* archive_path = NULL;
   bool is_generated_archive = false;
   uint32_t file_type = type;
   uint32_t final_type = 0;
   int compression = COMPRESSION_NONE;
   int encryption = ENCRYPTION_NONE;

   if (file_path == NULL || destination == NULL)
   {
      goto error;
   }

   if (file_type == PGMONETA_FILE_TYPE_UNKNOWN)
   {
      file_type = pgmoneta_extraction_get_file_type(file_path);
   }
   file_type = normalize_file_type(file_type);

   if ((file_type & (PGMONETA_FILE_TYPE_ENCRYPTED | PGMONETA_FILE_TYPE_COMPRESSION_MASK)) != 0)
   {
      /* Derive compression and encryption from file bitmask */
      compression = bitmask_to_compression(file_type);
      encryption = bitmask_to_encryption(file_type);

      /* Determine the archive path by stripping encryption+compression suffixes */
      if (pgmoneta_extraction_strip_suffix(file_path, file_type & ~PGMONETA_FILE_TYPE_TAR, &archive_path))
      {
         goto error;
      }

      /* Handle .tgz: strip_suffix removes .tgz, re-add .tar */
      if (pgmoneta_ends_with(file_path, ".tgz") || pgmoneta_ends_with(file_path, ".tgz.aes"))
      {
         archive_path = pgmoneta_append(archive_path, ".tar");
      }

      is_generated_archive = true;

      /* Stream-restore: decrypt+decompress in one pass to temp tar */
      if (stream_restore_file(file_path, archive_path, encryption, compression, failures))
      {
         goto error;
      }
   }
   else
   {
      archive_path = pgmoneta_append(archive_path, file_path);
      if (archive_path == NULL)
      {
         goto error;
      }
   }

   /* Verify it's a tar and extract */
   final_type = normalize_file_type(pgmoneta_extraction_get_file_type(archive_path));
   if (!(final_type & PGMONETA_FILE_TYPE_TAR))
   {
      pgmoneta_log_error("pgmoneta_extract_file: file is not a TAR archive: %s", file_path);
      goto error;
   }

   if (pgmoneta_untar(archive_path, destination, NULL))
   {
      goto error;
   }

   if (is_generated_archive)
   {
      remove(archive_path);
   }
   free(archive_path);

   return 0;

error:
   if (is_generated_archive && archive_path != NULL)
   {
      remove(archive_path);
   }
   free(archive_path);
   return 1;
}

int
pgmoneta_extract_file(char* file_path, uint32_t type, bool copy, struct deque* failures, char** destination)
{
   if (copy)
   {
      return extract_file_to_path(file_path, type, failures, destination);
   }

   if (destination == NULL || *destination == NULL)
   {
      return 1;
   }

   return extract_archive_to_directory(file_path, type, failures, *destination);
}

int
pgmoneta_extract_backup_file(int server, const char* staged_root, char* label, char* relative_file_path, struct deque* failures, char** target_file)
{
   char* rel = NULL;
   char* from = NULL;
   char* to = NULL;
   char* to_dir = NULL;
   char* slash = NULL;

   if (target_file == NULL || label == NULL || relative_file_path == NULL)
   {
      goto error;
   }

   *target_file = NULL;

   rel = pgmoneta_format_and_append(NULL, "data/%s", relative_file_path);
   if (rel == NULL || pgmoneta_storage_remote_resolve_backup_path(server, staged_root, label, rel, NULL, &from))
   {
      goto error;
   }

   if (!pgmoneta_exists(from))
   {
      goto error;
   }

   to = pgmoneta_get_server_workspace(server);
   to = pgmoneta_append(to, label);
   to = pgmoneta_append(to, "/");

   if (!pgmoneta_ends_with(to, "/"))
   {
      to = pgmoneta_append_char(to, '/');
   }
   to = pgmoneta_append(to, relative_file_path);

   to_dir = strdup(to);
   if (to_dir != NULL)
   {
      slash = strrchr(to_dir, '/');
      if (slash != NULL && slash != to_dir)
      {
         *slash = '\0';
         pgmoneta_mkdir(to_dir);
      }
      free(to_dir);
      to_dir = NULL;
   }

   if (pgmoneta_extract_file(from, 0, true, failures, &to))
   {
      pgmoneta_record_failure(failures, "extract_backup_file: failed to extract %s from label %s", relative_file_path, label);
      goto error;
   }

   *target_file = to;
   free(rel);
   free(from);

   return 0;

error:
   free(rel);
   free(from);
   free(to);
   free(to_dir);
   return 1;
}

/* Enforce the decompressed WAL size limit before forwarding each chunk. */
static int
bounded_vfile_write(struct vfile* vfile, void* buffer, size_t size, bool last_chunk)
{
   struct bounded_vfile* bounded = (struct bounded_vfile*)vfile;
   if (!bounded || !bounded->destination)
   {
      goto error;
   }
   if (bounded->written > bounded->limit || size > bounded->limit - bounded->written)
   {
      goto error;
   }
   if (bounded->destination->write(bounded->destination, buffer, size, last_chunk))
   {
      goto error;
   }
   bounded->written += size;
   return 0;
error:
   return 1;
}

static int
bounded_vfile_close(struct vfile* vfile)
{
   struct bounded_vfile* bounded = (struct bounded_vfile*)vfile;
   int result = 0;
   if (bounded && bounded->destination)
   {
      result = bounded->destination->close(bounded->destination);
      free(bounded->destination);
      bounded->destination = NULL;
   }
   return result;
}

static struct vfile*
bounded_vfile_create(struct vfile* destination, uint64_t limit)
{
   struct bounded_vfile* bounded = calloc(1, sizeof(struct bounded_vfile));
   if (!bounded)
   {
      return NULL;
   }
   bounded->super.type = destination->type;
   memcpy(bounded->super.name, destination->name, sizeof(bounded->super.name));
   bounded->super.write = bounded_vfile_write;
   bounded->super.close = bounded_vfile_close;
   bounded->destination = destination;
   bounded->limit = limit;
   return (struct vfile*)bounded;
}

int
pgmoneta_extract_file_bounded(char* source, char* destination, int compression, uint64_t output_limit)
{
   struct vfile* reader = NULL;
   struct vfile* writer = NULL;
   struct vfile* bounded_writer = NULL;
   struct streamer* streamer = NULL;
   char buffer[32768];
   size_t size;
   bool last_chunk = false;
   int type = COMPRESSION_NONE;
   int result = 1;

   if (compression == COMPRESSION_CLIENT_LZ4)
   {
      type = COMPRESSION_SERVER_LZ4;
   }
   else if (compression == COMPRESSION_CLIENT_ZSTD)
   {
      type = COMPRESSION_SERVER_ZSTD;
   }
   if (type == COMPRESSION_NONE || pgmoneta_vfile_create_local(source, "r", &reader))
   {
      goto error;
   }
   if (pgmoneta_vfile_create_local(destination, "wb", &writer) || pgmoneta_streamer_create(STREAMER_MODE_RESTORE, ENCRYPTION_NONE, type, &streamer))
   {
      goto error;
   }
   bounded_writer = bounded_vfile_create(writer, output_limit);
   if (!bounded_writer)
   {
      goto error;
   }
   writer = NULL;
   if (type == COMPRESSION_SERVER_LZ4)
   {
      pgmoneta_compressor_destroy(streamer->compressor);
      streamer->compressor = NULL;
      if (pgmoneta_lz4_frame_decompressor_create(&streamer->compressor))
      {
         goto error;
      }
   }
   if (pgmoneta_streamer_add_destination(streamer, bounded_writer))
   {
      goto error;
   }
   bounded_writer = NULL;
   while (!last_chunk)
   {
      if (reader->read(reader, buffer, sizeof(buffer), &size, &last_chunk) ||
          pgmoneta_streamer_write(streamer, buffer, size, last_chunk))
      {
         goto error;
      }
   }
   result = 0;
   goto cleanup;
error:
   result = 1;
cleanup:
   pgmoneta_vfile_destroy(reader);
   pgmoneta_vfile_destroy(writer);
   pgmoneta_vfile_destroy(bounded_writer);
   pgmoneta_streamer_destroy(streamer);
   if (result)
   {
      unlink(destination);
   }
   return result;
}
