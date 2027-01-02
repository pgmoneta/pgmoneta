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
#include <compression.h>
#include <extraction.h>
#include <logging.h>
#include <lz4.h>
#include <lz4frame.h>
#include <lz4_compression.h>
#include <management.h>
#include <utils.h>

/* system */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define NAME "lz4"

static int lz4_compress(char* from, char* to);
static int lz4_decompress(char* from, char* to);

static int lz4_compressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static int lz4_compressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static void lz4_compressor_close(struct compressor* compressor);

static int lz4_frame_decompressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static int lz4_frame_decompressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished);
static void lz4_frame_decompressor_close(struct compressor* compressor);

enum lz4_compressor_state {
   LZ4_NEED_DATA,
   LZ4_FLUSH,
   LZ4_NEW_CHUNK,
   LZ4_PROCESS,
};

struct lz4_compressor
{
   struct compressor super;
   LZ4_stream_t* compress_strm;
   LZ4_streamDecode_t* decompress_strm;
   char in_buf[2][LZ4_COMPRESSBOUND(BLOCK_BYTES) + 4];
   size_t in_capacity;
   size_t in_size;
   char out_buf[2][LZ4_COMPRESSBOUND(BLOCK_BYTES)];
   /* must stay back to back, like the buffers in lz4_compress() */
   char dec_buf[2][BLOCK_BYTES];
   size_t out_capacity;
   size_t out_size;
   size_t out_pos;
   uint32_t compressed_bytes;
   int in_buf_idx;
   int out_buf_idx;
   enum lz4_compressor_state state;
};

struct lz4_frame_decompressor
{
   struct compressor super;
   LZ4F_dctx* dctx;
   bool frame_complete;
};

void
pgmoneta_lz4d_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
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
      ec = MANAGEMENT_ERROR_LZ4_NOFILE;
      pgmoneta_log_error("LZ4: No file for %s", from);
      goto error;
   }

   orig = pgmoneta_append(orig, from);
   to = pgmoneta_remove_suffix(orig, ".lz4");
   if (to == NULL)
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("LZ4: Allocation error");
      goto error;
   }

   if (pgmoneta_lz4d_file(from, to))
   {
      ec = MANAGEMENT_ERROR_LZ4_ERROR;
      pgmoneta_log_error("LZ4: Error lz4 %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("LZ4: Allocation error");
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
      ec = MANAGEMENT_ERROR_LZ4_NETWORK;
      pgmoneta_log_error("LZ4: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("LZ4: %s (Elapsed: %s)", from, elapsed);

   free(orig);
   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_LZ4_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(orig);
   free(to);
   free(elapsed);

   exit(1);
}

int
pgmoneta_lz4d_file(char* from, char* to)
{
   if (pgmoneta_ends_with(from, ".lz4"))
   {
      if (lz4_decompress(from, to))
      {
         pgmoneta_log_error("LZ4: Could not decompress %s", from);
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

void
pgmoneta_lz4c_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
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
      ec = MANAGEMENT_ERROR_LZ4_NOFILE;
      pgmoneta_log_error("LZ4: No file for %s", from);
      goto error;
   }

   to = pgmoneta_append(to, from);
   to = pgmoneta_append(to, ".lz4");
   if (to == NULL)
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("LZ4: Allocation error");
      goto error;
   }

   if (pgmoneta_lz4c_file(from, to))
   {
      ec = MANAGEMENT_ERROR_LZ4_ERROR;
      pgmoneta_log_error("LZ4: Error lz4 %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("LZ4: Allocation error");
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
      ec = MANAGEMENT_ERROR_LZ4_NETWORK;
      pgmoneta_log_error("LZ4: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("LZ4: %s (Elapsed: %s)", from, elapsed);

   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_LZ4_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(to);
   free(elapsed);

   exit(1);
}

int
pgmoneta_lz4c_file(char* from, char* to)
{
   if (pgmoneta_exists(from))
   {
      if (lz4_compress(from, to))
      {
         pgmoneta_log_error("LZ4: Could not compress %s", from);
         return 1;
      }
      else
      {
         pgmoneta_delete_file(from, NULL);
      }
   }

   return 0;
}

static int
lz4_compress(char* from, char* to)
{
   LZ4_stream_t* lz4Stream = NULL;
   FILE* fin = NULL;
   FILE* fout = NULL;
   char buffIn[2][BLOCK_BYTES];
   int buffInIndex = 0;
   char buffOut[LZ4_COMPRESSBOUND(BLOCK_BYTES)];
   char* tmp_to = NULL;

   lz4Stream = LZ4_createStream();
   if (lz4Stream == NULL)
   {
      goto error;
   }
   LZ4_resetStream(lz4Stream);

   fin = fopen(from, "rb");
   if (fin == NULL)
   {
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &fout))
   {
      goto error;
   }

   for (;;)
   {
      size_t read = fread(buffIn[buffInIndex], sizeof(char), BLOCK_BYTES, fin);
      if (read == 0)
      {
         if (ferror(fin))
         {
            pgmoneta_log_error("LZ4: Read error while compressing %s: %s", from, strerror(errno));
            goto error;
         }
         break;
      }

      int compression = LZ4_compress_fast_continue(lz4Stream, buffIn[buffInIndex], buffOut, (int)read, (int)sizeof(buffOut), 1);
      if (compression <= 0)
      {
         goto error;
      }

      if (fwrite(&compression, sizeof(compression), 1, fout) != 1)
      {
         goto error;
      }
      if (fwrite(buffOut, sizeof(char), (size_t)compression, fout) != (size_t)compression)
      {
         goto error;
      }

      buffInIndex = (buffInIndex + 1) % 2;
   }

   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(fout) != 0)
   {
      pgmoneta_log_error("LZ4: Could not write %s: %s", tmp_to, strerror(errno));
      fout = NULL;
      pgmoneta_delete_file(tmp_to, NULL);
      goto error;
   }
   fout = NULL;
   fclose(fin);
   fin = NULL;
   LZ4_freeStream(lz4Stream);
   lz4Stream = NULL;

   pgmoneta_permission(tmp_to, 6, 0, 0);
   if (pgmoneta_move_file(tmp_to, to))
   {
      goto error;
   }
   free(tmp_to);

   return 0;

error:

   if (fin != NULL)
   {
      fclose(fin);
   }

   if (fout != NULL)
   {
      fflush(fout);
      fclose(fout);
      pgmoneta_delete_file(tmp_to, NULL);
   }

   if (lz4Stream != NULL)
   {
      LZ4_freeStream(lz4Stream);
   }

   free(tmp_to);

   return 1;
}

static int
lz4_decompress(char* from, char* to)
{
   LZ4_streamDecode_t lz4StreamDecodeBody;
   LZ4_streamDecode_t* lz4StreamDecode = NULL;
   FILE* fin = NULL;
   FILE* fout = NULL;
   char buffIn[2][BLOCK_BYTES];
   int buffInIndex = 0;
   char buffOut[LZ4_COMPRESSBOUND(BLOCK_BYTES)];
   size_t read = 0;
   char* tmp_to = NULL;

   lz4StreamDecode = &lz4StreamDecodeBody;
   fin = fopen(from, "rb");

   if (fin == NULL)
   {
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &fout))
   {
      goto error;
   }

   LZ4_setStreamDecode(lz4StreamDecode, NULL, 0);

   for (;;)
   {
      int compression = 0;

      read = fread(&compression, 1, sizeof(compression), fin);
      if (read == 0)
      {
         if (ferror(fin))
         {
            pgmoneta_log_error("LZ4: Read error while decompressing %s: %s", from, strerror(errno));
            goto error;
         }
         break;
      }
      if (read < sizeof(compression))
      {
         pgmoneta_log_error("lz4_decompression from file compression bytes < sizeof(int)");
         goto error;
      }

      if (compression <= 0 || compression > (int)sizeof(buffOut))
      {
         pgmoneta_log_error("lz4_decompression invalid compressed block size");
         goto error;
      }

      read = fread(buffOut, sizeof(char), (size_t)compression, fin);
      if (read != (size_t)compression)
      {
         pgmoneta_log_error("lz4_decompression read truncated compressed block");
         goto error;
      }

      /* an empty block decompresses to 0 bytes */
      int decompression = LZ4_decompress_safe_continue(lz4StreamDecode, buffOut, buffIn[buffInIndex], compression, BLOCK_BYTES);
      if (decompression < 0)
      {
         goto error;
      }

      if (fwrite(buffIn[buffInIndex], sizeof(char), (size_t)decompression, fout) != (size_t)decompression)
      {
         goto error;
      }

      buffInIndex = (buffInIndex + 1) % 2;
   }

   /* fclose() writes the last buffer, so a full disk can show up only here */
   if (fclose(fout) != 0)
   {
      pgmoneta_log_error("LZ4: Could not write %s: %s", tmp_to, strerror(errno));
      fout = NULL;
      pgmoneta_delete_file(tmp_to, NULL);
      goto error;
   }
   fout = NULL;
   fclose(fin);
   fin = NULL;

   pgmoneta_permission(tmp_to, 6, 0, 0);
   if (pgmoneta_move_file(tmp_to, to))
   {
      goto error;
   }
   free(tmp_to);

   return 0;

error:
   if (fin != NULL)
   {
      fclose(fin);
   }

   if (fout != NULL)
   {
      fflush(fout);
      fclose(fout);
      pgmoneta_delete_file(tmp_to, NULL);
   }

   free(tmp_to);

   return 1;
}

int
pgmoneta_lz4c_string(char* s, unsigned char** buffer, size_t* buffer_size)
{
   size_t input_size;
   size_t max_compressed_size;
   int compressed_size;
   size_t total_size;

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

   input_size = strlen(s);
   max_compressed_size = LZ4_compressBound(input_size);

   if (max_compressed_size > SIZE_MAX - sizeof(uint32_t))
   {
      pgmoneta_log_error("LZ4: Compression size overflow");
      return 1;
   }

   total_size = sizeof(uint32_t) + max_compressed_size;
   *buffer = (unsigned char*)malloc(total_size);
   if (*buffer == NULL)
   {
      pgmoneta_log_error("LZ4: Allocation failed");
      return 1;
   }

   if (input_size > UINT32_MAX)
   {
      pgmoneta_log_error("LZ4: Input too large");
      free(*buffer);
      *buffer = NULL;
      return 1;
   }

   pgmoneta_write_uint32(*buffer, (uint32_t)input_size);
   compressed_size = LZ4_compress_default(s, (char*)(*buffer + sizeof(uint32_t)), (int)input_size, (int)max_compressed_size);
   if (compressed_size <= 0)
   {
      pgmoneta_log_error("LZ4: Compress failed");
      free(*buffer);
      *buffer = NULL;
      return 1;
   }

   *buffer_size = sizeof(uint32_t) + (size_t)compressed_size;

   return 0;
}

int
pgmoneta_lz4d_string(unsigned char* compressed_buffer, size_t compressed_size, char** output_string)
{
   int decompressed_size;
   size_t expected_size;
   size_t payload_size;

   if (output_string != NULL)
   {
      *output_string = NULL;
   }

   if (compressed_buffer == NULL || compressed_size == 0 || output_string == NULL)
   {
      return 1;
   }

   if (compressed_size < sizeof(uint32_t) + 1)
   {
      pgmoneta_log_error("LZ4: Compressed buffer too small");
      return 1;
   }

   expected_size = (size_t)pgmoneta_read_uint32(compressed_buffer);
   payload_size = compressed_size - sizeof(uint32_t);
   if (payload_size > INT_MAX)
   {
      pgmoneta_log_error("LZ4: Compressed payload too large");
      return 1;
   }
   if (expected_size > INT_MAX)
   {
      pgmoneta_log_error("LZ4: Decompressed size too large");
      return 1;
   }

   if (expected_size > SIZE_MAX - 1)
   {
      pgmoneta_log_error("LZ4: Decompressed size overflow");
      return 1;
   }

   *output_string = (char*)malloc(expected_size + 1);
   if (*output_string == NULL)
   {
      pgmoneta_log_error("LZ4: Allocation failed");
      return 1;
   }

   decompressed_size = LZ4_decompress_safe((char*)(compressed_buffer + sizeof(uint32_t)), *output_string, (int)payload_size, (int)expected_size);
   if (decompressed_size < 0 || (size_t)decompressed_size != expected_size)
   {
      pgmoneta_log_error("LZ4: Decompress failed");
      free(*output_string);
      *output_string = NULL;
      return 1;
   }

   (*output_string)[decompressed_size] = '\0';

   return 0;
}

int
pgmoneta_lz4_compressor_create(struct compressor** compressor)
{
   struct lz4_compressor* lcompressor = NULL;
   lcompressor = malloc(sizeof(struct lz4_compressor));
   memset(lcompressor, 0, sizeof(struct lz4_compressor));
   lcompressor->super.close = lz4_compressor_close;
   lcompressor->super.compress = lz4_compressor_compress;
   lcompressor->super.decompress = lz4_compressor_decompress;
   lcompressor->in_capacity = BLOCK_BYTES;
   lcompressor->out_capacity = LZ4_COMPRESSBOUND(BLOCK_BYTES);
   *compressor = (struct compressor*)lcompressor;
   return 0;
}

static int
lz4_compressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   struct lz4_compressor* this = NULL;
   size_t bytes_to_read = 0;
   uint32_t compression_size = 0;
   size_t bytes_to_write = 0;
   int csize = 0;
   int buf_offset = 0;
   this = (struct lz4_compressor*)compressor;
   *out_size = 0;
   if (this == NULL || this->super.in_buf == NULL)
   {
      *finished = true;
      goto error;
   }

   if (this->compress_strm == NULL)
   {
      this->compress_strm = LZ4_createStream();
      if (this->compress_strm == NULL)
      {
         pgmoneta_log_error("lz4 compressor: failed to create compression stream");
         goto error;
      }
      LZ4_resetStream_fast(this->compress_strm);
      this->state = LZ4_NEED_DATA;
   }

   if (this->state == LZ4_NEED_DATA)
   {
      bytes_to_read = MIN(this->in_capacity - this->in_size, this->super.in_size - this->super.in_pos);
      memcpy(this->in_buf[this->in_buf_idx] + this->in_size, this->super.in_buf + this->super.in_pos, bytes_to_read);
      this->in_size += bytes_to_read;
      this->super.in_pos += bytes_to_read;
      if (this->in_capacity == this->in_size || this->super.last_chunk)
      {
         csize = LZ4_compress_fast_continue(this->compress_strm, this->in_buf[this->in_buf_idx], this->out_buf[this->out_buf_idx], this->in_size, this->out_capacity, 1);
         if (csize <= 0)
         {
            pgmoneta_log_error("lz4_compressor: failed to compress data");
            goto error;
         }
         this->out_size = csize;
         this->out_pos = 0;
         compression_size = (uint32_t)csize;
         memcpy(out_buf, &compression_size, 4);
         buf_offset = 4;
         this->state = LZ4_FLUSH;
         this->in_size = 0;
      }
   }

   if (this->state == LZ4_FLUSH)
   {
      bytes_to_write = MIN(out_capacity - buf_offset, this->out_size - this->out_pos);
      memcpy(out_buf + buf_offset, this->out_buf[this->out_buf_idx] + this->out_pos, bytes_to_write);
      this->out_pos += bytes_to_write;
      *out_size = bytes_to_write + buf_offset;
      if (this->out_pos >= this->out_size)
      {
         this->state = LZ4_NEED_DATA;
         this->in_buf_idx = (this->in_buf_idx + 1) % 2;
      }
   }
   *finished = this->super.in_size == this->super.in_pos && this->out_size == this->out_pos;

   return 0;
error:
   return 1;
}

static int
lz4_compressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   struct lz4_compressor* this = NULL;
   size_t bytes_to_read = 0;
   size_t bytes_to_write = 0;
   int dsize = 0;
   *out_size = 0;

   this = (struct lz4_compressor*)compressor;
   if (this == NULL || (this->super.in_buf == NULL && this->super.in_size > 0))
   {
      *finished = true;
      goto error;
   }

   if (this->decompress_strm == NULL)
   {
      this->decompress_strm = LZ4_createStreamDecode();
      if (this->decompress_strm == NULL)
      {
         goto error;
      }
      this->state = LZ4_NEW_CHUNK;
      LZ4_setStreamDecode(this->decompress_strm, NULL, 0);
   }

   if (this->state == LZ4_NEW_CHUNK)
   {
      // try reading more data here, our buffer is actually slightly larger than the claimed capacity because
      // compressed data could be larger, thus using sizeof instead of in_capacity
      bytes_to_read = MIN(sizeof(this->in_buf[this->in_buf_idx]) - this->in_size, this->super.in_size - this->super.in_pos);
      if (bytes_to_read > 0)
      {
         memcpy(this->in_buf[this->in_buf_idx] + this->in_size, this->super.in_buf + this->super.in_pos, bytes_to_read);
      }
      this->in_size += bytes_to_read;
      this->super.in_pos += bytes_to_read;
      if (this->in_size < 4)
      {
         if (this->super.last_chunk)
         {
            /* no more blocks, e.g. an empty file; only a partial size header is an error */
            if (this->in_size == 0)
            {
               *finished = true;
               return 0;
            }
            goto error;
         }
      }
      else
      {
         memcpy(&this->compressed_bytes, this->in_buf[this->in_buf_idx], 4);
         if (this->compressed_bytes > sizeof(this->in_buf[this->in_buf_idx]))
         {
            pgmoneta_log_error("lz4 compressor: chunk is too big, compressed size %d", this->compressed_bytes);
            goto error;
         }
         if (this->in_size - 4 >= this->compressed_bytes)
         {
            this->state = LZ4_PROCESS;
         }
         else
         {
            this->state = LZ4_NEED_DATA;
         }
         memmove(this->in_buf[this->in_buf_idx], this->in_buf[this->in_buf_idx] + 4, this->in_size - 4);
         this->in_size -= 4;
      }
   }
   else if (this->state == LZ4_NEED_DATA)
   {
      // read new data from buffer, our buffer is actually slightly larger than the claimed capacity because
      // compressed data could be larger
      bytes_to_read = MIN(sizeof(this->in_buf[this->in_buf_idx]) - this->in_size, this->super.in_size - this->super.in_pos);
      if (bytes_to_read > 0)
      {
         memcpy(this->in_buf[this->in_buf_idx] + this->in_size, this->super.in_buf + this->super.in_pos, bytes_to_read);
      }
      this->in_size += bytes_to_read;
      this->super.in_pos += bytes_to_read;
      if (this->in_size >= this->compressed_bytes)
      {
         this->state = LZ4_PROCESS;
      }
   }

   if (this->state == LZ4_NEED_DATA && this->super.last_chunk && this->super.in_pos == this->super.in_size)
   {
      pgmoneta_log_error("lz4 compressor: truncated block at end of stream");
      *finished = true;
      goto error;
   }

   if (this->state == LZ4_PROCESS)
   {
      dsize = LZ4_decompress_safe_continue(this->decompress_strm, this->in_buf[this->in_buf_idx], this->dec_buf[this->out_buf_idx], this->compressed_bytes, BLOCK_BYTES);

      if (dsize < 0)
      {
         pgmoneta_log_error("lz4 compressor: failed to decompress");
         goto error;
      }
      memmove(this->in_buf[this->in_buf_idx], this->in_buf[this->in_buf_idx] + this->compressed_bytes, this->in_size - this->compressed_bytes);
      this->in_size -= this->compressed_bytes;
      this->compressed_bytes = 0;
      this->out_size = dsize;
      this->out_pos = 0;
      this->state = LZ4_FLUSH;
   }

   if (this->state == LZ4_FLUSH)
   {
      bytes_to_write = MIN(out_capacity, this->out_size - this->out_pos);
      memcpy(out_buf, this->dec_buf[this->out_buf_idx] + this->out_pos, bytes_to_write);
      this->out_pos += bytes_to_write;
      *out_size = bytes_to_write;
      if (this->out_pos >= this->out_size)
      {
         this->state = LZ4_NEW_CHUNK;
         this->out_buf_idx = (this->out_buf_idx + 1) % 2;
      }
   }

   /* in_buf can hold more than one block once all the input is copied in, so keep going while a
    * whole size header is buffered; a partial header or block needs more input */
   *finished = this->super.in_size == this->super.in_pos && this->out_size == this->out_pos &&
               !(this->state == LZ4_NEW_CHUNK && this->in_size >= 4);
   return 0;
error:
   return 1;
}

static void
lz4_compressor_close(struct compressor* compressor)
{
   if (compressor == NULL)
   {
      return;
   }

   struct lz4_compressor* this = (struct lz4_compressor*)compressor;
   LZ4_freeStream(this->compress_strm);
   LZ4_freeStreamDecode(this->decompress_strm);
}

int
pgmoneta_lz4_frame_decompressor_create(struct compressor** compressor)
{
   struct lz4_frame_decompressor* fdecompressor = NULL;

   fdecompressor = malloc(sizeof(struct lz4_frame_decompressor));
   if (fdecompressor == NULL)
   {
      pgmoneta_log_error("lz4 frame decompressor: allocation failed");
      goto error;
   }
   memset(fdecompressor, 0, sizeof(struct lz4_frame_decompressor));

   if (LZ4F_isError(LZ4F_createDecompressionContext(&fdecompressor->dctx, LZ4F_VERSION)))
   {
      pgmoneta_log_error("lz4 frame decompressor: failed to create the decompression context");
      goto error;
   }

   fdecompressor->super.close = lz4_frame_decompressor_close;
   fdecompressor->super.compress = lz4_frame_decompressor_compress;
   fdecompressor->super.decompress = lz4_frame_decompressor_decompress;
   *compressor = (struct compressor*)fdecompressor;
   return 0;

error:
   free(fdecompressor);
   return 1;
}

static int
lz4_frame_decompressor_compress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   (void)compressor;
   (void)out_buf;
   (void)out_capacity;

   pgmoneta_log_error("lz4 frame decompressor: compression is not supported");

   *out_size = 0;
   *finished = true;

   return 1;
}

static int
lz4_frame_decompressor_decompress(struct compressor* compressor, void* out_buf, size_t out_capacity, size_t* out_size, bool* finished)
{
   struct lz4_frame_decompressor* this = (struct lz4_frame_decompressor*)compressor;
   char none = 0;
   char* src = &none;
   size_t src_size = 0;
   size_t dst_size = out_capacity;
   size_t hint = 0;
   bool done = false;

   if (this == NULL || (this->super.in_buf == NULL && this->super.in_size > 0))
   {
      goto error;
   }

   if (this->super.in_buf != NULL)
   {
      src = (char*)this->super.in_buf + this->super.in_pos;
      src_size = this->super.in_size - this->super.in_pos;
   }

   hint = LZ4F_decompress(this->dctx, out_buf, &dst_size, src, &src_size, NULL);
   if (LZ4F_isError(hint))
   {
      pgmoneta_log_error("lz4 frame decompressor: %s", LZ4F_getErrorName(hint));
      goto error;
   }

   this->super.in_pos += src_size;

   /* without input LZ4F_decompress() asks for the next frame header even after a complete frame */
   if (src_size > 0)
   {
      this->frame_complete = hint == 0;
   }

   done = this->super.in_pos == this->super.in_size && dst_size < out_capacity;

   if (done && this->super.last_chunk && !this->frame_complete)
   {
      pgmoneta_log_error("lz4 frame decompressor: the input ends inside a frame");
      goto error;
   }

   *out_size = dst_size;
   *finished = done;

   return 0;

error:
   *out_size = 0;
   *finished = true;

   return 1;
}

static void
lz4_frame_decompressor_close(struct compressor* compressor)
{
   struct lz4_frame_decompressor* this = (struct lz4_frame_decompressor*)compressor;

   if (this == NULL)
   {
      return;
   }

   LZ4F_freeDecompressionContext(this->dctx);
}
