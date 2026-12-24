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
#include <aes.h>
#include <bzip2_compression.h>
#include <compression.h>
#include <extraction.h>
#include <logging.h>
#include <management.h>
#include <utils.h>

/* system */
#include <bzlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define NAME          "bzip2"
#define BUFFER_LENGTH 8192

static int bzip2_compress(char* from, int level, char* to);
static int bzip2_decompress(char* from, char* to);
static int bzip2_decompress_file(char* from, char* to);

static int bzip2_compressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static int bzip2_compressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static void bzip2_compressor_close(struct compressor* compressor);

struct bzip2_compressor
{
   struct compressor super;
   bz_stream* compress_strm;
   bz_stream* decompress_strm;
   bool stream_end;
};

void
pgmoneta_bunzip2_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
{
   char* from = NULL;
   char* orig = NULL;
   char* to = NULL;
   char* en = NULL;
   int ec = -1;
   char* elapsed = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   struct json* req = NULL;
   struct json* response = NULL;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   req = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   from = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_SOURCE_FILE);

   if (!pgmoneta_exists(from))
   {
      ec = MANAGEMENT_ERROR_BZIP2_NOFILE;
      pgmoneta_log_error("BZIP: No file for %s", from);
      goto error;
   }

   orig = pgmoneta_append(orig, from);
   to = pgmoneta_remove_suffix(orig, ".bz2");
   if (to == NULL)
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("BZIP: Allocation error");
      goto error;
   }

   if (bzip2_decompress(from, to))
   {
      ec = MANAGEMENT_ERROR_BZIP2_ERROR;
      pgmoneta_log_error("BZIP: Error bunzip2 %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("BZIP: Allocation error");
      goto error;
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_DESTINATION_FILE, (uintptr_t)to, ValueString);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_BZIP2_NETWORK;
      pgmoneta_log_error("BZIP: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("BZIP: %s (Elapsed: %s)", from, elapsed);

   free(orig);
   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_BZIP2_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(orig);
   free(to);
   free(elapsed);

   exit(1);
}

void
pgmoneta_bzip2_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
{
   char* from = NULL;
   char* to = NULL;
   char* en = NULL;
   int ec = -1;
   char* elapsed = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   struct json* req = NULL;
   struct json* response = NULL;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   req = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   from = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_SOURCE_FILE);

   if (!pgmoneta_exists(from))
   {
      ec = MANAGEMENT_ERROR_BZIP2_NOFILE;
      pgmoneta_log_error("BZIP: No file for %s", from);
      goto error;
   }

   to = pgmoneta_append(to, from);
   to = pgmoneta_append(to, ".bz2");
   if (to == NULL)
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("BZIP: Allocation error");
      goto error;
   }

   if (pgmoneta_bzip2_file(from, to))
   {
      ec = MANAGEMENT_ERROR_BZIP2_ERROR;
      pgmoneta_log_error("BZIP: Error bzip2 %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("BZIP: Allocation error");
      goto error;
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_DESTINATION_FILE, (uintptr_t)to, ValueString);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_BZIP2_NETWORK;
      pgmoneta_log_error("BZIP: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("BZIP: %s (Elapsed: %s)", from, elapsed);

   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_BZIP2_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(to);
   free(elapsed);

   exit(1);
}

int
pgmoneta_bzip2_file(char* from, char* to)
{
   int level;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   level = config->compression_level;
   if (level < 1)
   {
      level = 1;
   }
   else if (level > 9)
   {
      level = 9;
   }

   if (bzip2_compress(from, level, to))
   {
      goto error;
   }
   else
   {
      if (pgmoneta_exists(from))
      {
         pgmoneta_delete_file(from, NULL);
      }
   }

   return 0;

error:
   return 1;
}

static int
bzip2_compress(char* from, int level, char* to)
{
   FILE* from_ptr = NULL;
   FILE* to_ptr = NULL;
   char* tmp_to = NULL;

   char buf[BUFFER_LENGTH] = {0};
   size_t buf_len = BUFFER_LENGTH;
   size_t length;
   int bzip2_err = 1;

   from_ptr = fopen(from, "rb");
   if (!from_ptr)
   {
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &to_ptr))
   {
      goto error;
   }

   bzip2_err = BZ_OK;

   BZFILE* zip_file = BZ2_bzWriteOpen(&bzip2_err, to_ptr, level, 0, 0);
   if (bzip2_err != BZ_OK)
   {
      goto error_zip;
   }

   while ((length = fread(buf, sizeof(char), buf_len, from_ptr)) > 0)
   {
      BZ2_bzWrite(&bzip2_err, zip_file, buf, (int)length);
      if (bzip2_err != BZ_OK)
      {
         goto error_zip;
      }
   }

   if (ferror(from_ptr))
   {
      pgmoneta_log_error("Bzip2: Read error while compressing %s: %s", from, strerror(errno));
      goto error_zip;
   }

   BZ2_bzWriteClose(&bzip2_err, zip_file, 0, NULL, NULL);
   if (bzip2_err != BZ_OK)
   {
      pgmoneta_log_error("Bzip2: Could not write %s (%d)", tmp_to, bzip2_err);
      goto error_zip;
   }
   zip_file = NULL;

   fclose(from_ptr);
   from_ptr = NULL;
   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(to_ptr) != 0)
   {
      pgmoneta_log_error("Bzip2: Could not write %s: %s", tmp_to, strerror(errno));
      to_ptr = NULL;
      pgmoneta_delete_file(tmp_to, NULL);
      goto error;
   }
   to_ptr = NULL;

   pgmoneta_permission(tmp_to, 6, 0, 0);
   if (pgmoneta_move_file(tmp_to, to))
   {
      goto error_zip;
   }

   free(tmp_to);

   return 0;

error_zip:
   if (zip_file != NULL)
   {
      /* BZ2_bzWriteClose() returns without freeing the stream while the FILE has its error flag set */
      clearerr(to_ptr);
      /* abandon: don't finish a stream we are about to delete */
      BZ2_bzWriteClose(&bzip2_err, zip_file, 1, NULL, NULL);
   }

error:
   if (from_ptr)
   {
      fclose(from_ptr);
   }

   if (to_ptr)
   {
      fflush(to_ptr);
      fclose(to_ptr);
      pgmoneta_delete_file(tmp_to, NULL);
   }

   free(tmp_to);

   return 1;
}

static int
bzip2_decompress(char* from, char* to)
{
   FILE* from_ptr = NULL;
   FILE* to_ptr = NULL;
   char* tmp_to = NULL;

   char buf[BUFFER_LENGTH] = {0};
   size_t buf_len = BUFFER_LENGTH;
   int length = 0;
   int bzip2_err;
   BZFILE* zip_file = NULL;

   from_ptr = fopen(from, "rb");
   if (!from_ptr)
   {
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &to_ptr))
   {
      goto error;
   }

   zip_file = BZ2_bzReadOpen(&bzip2_err, from_ptr, 0, 0, NULL, 0);
   if (bzip2_err != BZ_OK)
   {
      goto error_unzip;
   }

   do
   {
      length = BZ2_bzRead(&bzip2_err, zip_file, buf, (int)buf_len);
      if (bzip2_err != BZ_OK && bzip2_err != BZ_STREAM_END)
      {
         goto error_unzip;
      }

      if (length > 0)
      {
         if (fwrite(buf, 1, (size_t)length, to_ptr) != (size_t)length)
         {
            goto error_unzip;
         }
      }
   }
   while (bzip2_err != BZ_STREAM_END);

   BZ2_bzReadClose(&bzip2_err, zip_file);
   zip_file = NULL;

   fclose(from_ptr);
   from_ptr = NULL;
   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(to_ptr) != 0)
   {
      pgmoneta_log_error("Bzip2: Could not write %s: %s", tmp_to, strerror(errno));
      to_ptr = NULL;
      pgmoneta_delete_file(tmp_to, NULL);
      goto error;
   }
   to_ptr = NULL;

   pgmoneta_permission(tmp_to, 6, 0, 0);
   if (pgmoneta_move_file(tmp_to, to))
   {
      goto error_unzip;
   }

   free(tmp_to);

   return 0;

error_unzip:
   if (zip_file != NULL)
   {
      BZ2_bzReadClose(&bzip2_err, zip_file);
   }

error:
   if (to_ptr)
   {
      fflush(to_ptr);
      fclose(to_ptr);
      pgmoneta_delete_file(tmp_to, NULL);
   }

   if (from_ptr)
   {
      fclose(from_ptr);
   }

   free(tmp_to);

   return 1;
}

static int
bzip2_decompress_file(char* from, char* to)
{
   FILE* from_ptr = NULL;
   FILE* to_ptr = NULL;

   char buf[BUFFER_LENGTH] = {0};
   size_t buf_len = BUFFER_LENGTH;
   int length = 0;
   int bzip2_err = 1;
   BZFILE* zip_file = NULL;

   from_ptr = fopen(from, "rb");
   if (!from_ptr)
   {
      goto error;
   }

   if (pgmoneta_fopen_secure(to, "wb", &to_ptr))
   {
      goto error;
   }

   zip_file = BZ2_bzReadOpen(&bzip2_err, from_ptr, 0, 0, NULL, 0);
   if (bzip2_err != BZ_OK)
   {
      goto error_unzip;
   }

   do
   {
      length = BZ2_bzRead(&bzip2_err, zip_file, buf, (int)buf_len);
      if (bzip2_err != BZ_OK && bzip2_err != BZ_STREAM_END)
      {
         goto error_unzip;
      }

      if (length > 0)
      {
         if (fwrite(buf, 1, (size_t)length, to_ptr) != (size_t)length)
         {
            goto error_unzip;
         }
      }
   }
   while (bzip2_err != BZ_STREAM_END);

   BZ2_bzReadClose(&bzip2_err, zip_file);
   zip_file = NULL;

   fclose(from_ptr);
   from_ptr = NULL;
   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(to_ptr) != 0)
   {
      pgmoneta_log_error("Bzip2: Could not write %s: %s", to, strerror(errno));
      to_ptr = NULL;
      pgmoneta_delete_file(to, NULL);
      goto error;
   }
   to_ptr = NULL;

   return 0;

error_unzip:
   if (zip_file)
   {
      BZ2_bzReadClose(&bzip2_err, zip_file);
   }

error:
   if (to_ptr)
   {
      fflush(to_ptr);
      fclose(to_ptr);
      pgmoneta_delete_file(to, NULL);
   }

   if (from_ptr)
   {
      fclose(from_ptr);
   }

   return 1;
}

int
pgmoneta_bunzip2_file(char* from, char* to)
{
   if (pgmoneta_ends_with(from, ".bz2"))
   {
      if (bzip2_decompress_file(from, to))
      {
         pgmoneta_log_error("Bzip2: Could not decompress %s", from);
         goto error;
      }

      if (pgmoneta_exists(from))
      {
         pgmoneta_delete_file(from, NULL);
      }
   }
   else
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

int
pgmoneta_bzip2_string(char* s, unsigned char** buffer, size_t* buffer_size)
{
   size_t source_len;
   size_t overhead;
   unsigned int dest_len;
   int bzip2_err;

   if (buffer != NULL)
   {
      *buffer = NULL;
   }
   if (buffer_size != NULL)
   {
      *buffer_size = 0;
   }

   if (s == NULL || buffer == NULL || buffer_size == NULL)
   {
      return 1;
   }

   source_len = strlen(s);
   if (source_len > UINT_MAX)
   {
      pgmoneta_log_error("Bzip2: Input is too large for buffer compression");
      return 1;
   }

   /* Allow 1% plus 600 bytes, rounding the percentage up. */
   overhead = source_len / 100 + (source_len % 100 != 0) + 600;
   if (source_len > UINT_MAX - overhead)
   {
      pgmoneta_log_error("Bzip2: Input is too large for buffer compression");
      return 1;
   }
   dest_len = (unsigned int)(source_len + overhead);

   *buffer = (unsigned char*)malloc(dest_len);
   if (!*buffer)
   {
      pgmoneta_log_error("Bzip2: Allocation failed");
      return 1;
   }

   bzip2_err = BZ2_bzBuffToBuffCompress((char*)(*buffer), &dest_len, s, (unsigned int)source_len, 9, 0, 0);
   if (bzip2_err != BZ_OK)
   {
      pgmoneta_log_error("Bzip2: Compress failed");
      free(*buffer);
      *buffer = NULL;
      return 1;
   }

   *buffer_size = dest_len;
   return 0;
}

int
pgmoneta_bunzip2_string(unsigned char* compressed_buffer, size_t compressed_size, char** output_string)
{
   int bzip2_err = 0;
   bz_stream stream;
   bool initialized = false;
   char* o = NULL;
   char* new_o = NULL;
   size_t capacity;
   size_t total_out = 0;

   if (output_string != NULL)
   {
      *output_string = NULL;
   }
   if (compressed_buffer == NULL || compressed_size == 0 || compressed_size > UINT_MAX || output_string == NULL)
   {
      return 1;
   }

   memset(&stream, 0, sizeof(stream));
   stream.next_in = (char*)compressed_buffer;
   stream.avail_in = (unsigned int)compressed_size;

   if (BZ2_bzDecompressInit(&stream, 0, 0) != BZ_OK)
   {
      pgmoneta_log_error("Bzip2: Decompress init failed");
      goto error;
   }
   initialized = true;

   capacity = compressed_size < (SIZE_MAX / 4) ? compressed_size * 4 : compressed_size;
   if (capacity < 8192)
   {
      capacity = 8192;
   }

   o = (char*)malloc(capacity + 1);
   if (o == NULL)
   {
      pgmoneta_log_error("Bzip2: Allocation failed");
      goto error;
   }

   while (true)
   {
      size_t avail = capacity - total_out;
      stream.next_out = o + total_out;
      stream.avail_out = avail > UINT_MAX ? UINT_MAX : (unsigned int)avail;

      bzip2_err = BZ2_bzDecompress(&stream);
      total_out = ((size_t)stream.total_out_hi32 << 32) | stream.total_out_lo32;

      if (bzip2_err == BZ_STREAM_END)
      {
         break;
      }
      if (bzip2_err != BZ_OK)
      {
         pgmoneta_log_error("Bzip2: Decompress failed");
         goto error;
      }

      if (stream.avail_out == 0)
      {
         if (capacity >= SIZE_MAX - 1)
         {
            pgmoneta_log_error("Bzip2: Decompression buffer exceeded maximum capacity");
            goto error;
         }
         capacity = capacity > (SIZE_MAX - 1) / 2 ? SIZE_MAX - 1 : capacity * 2;
         new_o = (char*)realloc(o, capacity + 1);
         if (new_o == NULL)
         {
            pgmoneta_log_error("Bzip2: Allocation failed");
            goto error;
         }
         o = new_o;
      }
      else if (stream.avail_in == 0)
      {
         pgmoneta_log_error("Bzip2: Decompress failed");
         goto error;
      }
   }

   o[total_out] = '\0';
   BZ2_bzDecompressEnd(&stream);
   *output_string = o;

   return 0;

error:
   if (initialized)
   {
      BZ2_bzDecompressEnd(&stream);
   }
   free(o);
   return 1;
}

int
pgmoneta_bzip2_compressor_create(struct compressor** compressor)
{
   struct bzip2_compressor* bcompressor = NULL;
   bcompressor = malloc(sizeof(struct bzip2_compressor));
   memset(bcompressor, 0, sizeof(struct bzip2_compressor));
   bcompressor->super.close = bzip2_compressor_close;
   bcompressor->super.compress = bzip2_compressor_compress;
   bcompressor->super.decompress = bzip2_compressor_decompress;
   *compressor = (struct compressor*)bcompressor;
   return 0;
}

static int
bzip2_compressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   struct bzip2_compressor* this = NULL;
   int ret = BZ_OK;
   int flush;

   this = (struct bzip2_compressor*)compressor;
   if (this == NULL || this->super.in_buf == NULL)
   {
      *out_size = 0;
      *finished = true;
      goto error;
   }
   if (this->compress_strm == NULL)
   {
      // init the stream only for the first time
      this->compress_strm = malloc(sizeof(bz_stream));
      memset(this->compress_strm, 0, sizeof(bz_stream));
      ret = BZ2_bzCompressInit(this->compress_strm, 9, 0, 30);
      if (ret != BZ_OK)
      {
         pgmoneta_log_error("bzip2 compressor: failed to initialize compression stream for the compressor");
         goto error;
      }
      this->compress_strm->avail_out = out_capacity;
      this->compress_strm->next_out = out_buf;
   }
   if (this->compress_strm->avail_in == 0 && this->compress_strm->avail_out > 0)
   {
      this->compress_strm->avail_in = this->super.in_size;
      this->compress_strm->next_in = this->super.in_buf;
   }
   this->compress_strm->avail_out = out_capacity;
   this->compress_strm->next_out = out_buf;
   flush = this->super.last_chunk ? BZ_FINISH : BZ_RUN;
   ret = BZ2_bzCompress(this->compress_strm, flush);
   if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK && ret != BZ_STREAM_END)
   {
      pgmoneta_log_error("bzip2 compressor: failed to compress");
      goto error;
   }

   *out_size = out_capacity - this->compress_strm->avail_out;
   *finished = ret == BZ_STREAM_END || (this->compress_strm->avail_in == 0 && this->compress_strm->avail_out > 0);
   this->super.in_pos = this->super.in_size - this->compress_strm->avail_in;

   return 0;
error:
   return 1;
}

static int
bzip2_compressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   struct bzip2_compressor* this = NULL;
   int ret = BZ_OK;

   this = (struct bzip2_compressor*)compressor;
   if (this == NULL || this->super.in_buf == NULL)
   {
      *out_size = 0;
      *finished = true;
      goto error;
   }

   if (this->decompress_strm == NULL)
   {
      this->decompress_strm = malloc(sizeof(bz_stream));
      memset(this->decompress_strm, 0, sizeof(bz_stream));
      ret = BZ2_bzDecompressInit(this->decompress_strm, 0, 0);
      if (ret != BZ_OK)
      {
         pgmoneta_log_error("bzip2 compressor: failed to initialize decompression stream for the compressor");
         goto error;
      }
      this->decompress_strm->avail_out = out_capacity;
      this->decompress_strm->next_out = out_buf;
   }

   /* the reader can end a file with an empty chunk, after the stream has ended */
   if (this->stream_end && this->super.in_size == 0)
   {
      *out_size = 0;
      *finished = true;
      return 0;
   }

   if (this->decompress_strm->avail_in == 0 && this->decompress_strm->avail_out > 0)
   {
      this->decompress_strm->avail_in = this->super.in_size;
      this->decompress_strm->next_in = this->super.in_buf;
   }
   this->decompress_strm->avail_out = out_capacity;
   this->decompress_strm->next_out = out_buf;

   ret = BZ2_bzDecompress(this->decompress_strm);
   if (ret != BZ_OK && ret != BZ_STREAM_END)
   {
      pgmoneta_log_error("bzip2 compressor: failed to decompress");
      goto error;
   }

   if (ret == BZ_STREAM_END)
   {
      this->stream_end = true;
   }

   *out_size = out_capacity - this->decompress_strm->avail_out;
   *finished = ret == BZ_STREAM_END ||
               (this->decompress_strm->avail_in == 0 && this->decompress_strm->avail_out > 0);
   this->super.in_pos = this->super.in_size - this->decompress_strm->avail_in;

   if (*finished && this->super.last_chunk && !this->stream_end)
   {
      pgmoneta_log_error("bzip2 compressor: input ends inside a stream");
      goto error;
   }

   return 0;
error:
   return 1;
}

static void
bzip2_compressor_close(struct compressor* compressor)
{
   if (compressor == NULL)
   {
      return;
   }

   struct bzip2_compressor* this = (struct bzip2_compressor*)compressor;
   if (this->compress_strm != NULL)
   {
      BZ2_bzCompressEnd(this->compress_strm);
      free(this->compress_strm);
      this->compress_strm = NULL;
   }

   if (this->decompress_strm != NULL)
   {
      BZ2_bzDecompressEnd(this->decompress_strm);
      free(this->decompress_strm);
      this->decompress_strm = NULL;
   }
}