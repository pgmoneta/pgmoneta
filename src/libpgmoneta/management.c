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
#include <gzip_compression.h>
#include <job.h>
#include <logging.h>
#include <lz4_compression.h>
#include <management.h>
#include <utils.h>
#include <workflow.h>
#include <zstandard_compression.h>

/* system */
#include <lz4.h>
#include <unistd.h>
#include <sys/socket.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#define MANAGEMENT_MAX_STRING_SIZE (512 * 1024 * 1024)

static int read_uint8(char* prefix, SSL* ssl, int socket, uint8_t* i);
static int read_string(char* prefix, SSL* ssl, int socket, char** str);
static int write_uint8(char* prefix, SSL* ssl, int socket, uint8_t i);
static int write_string(char* prefix, SSL* ssl, int socket, char* str);
static int read_complete(SSL* ssl, int socket, void* buf, size_t size);
static int write_complete(SSL* ssl, int socket, void* buf, size_t size);
static int write_socket(int socket, void* buf, size_t size);
static int write_ssl(SSL* ssl, void* buf, size_t size);

int
pgmoneta_management_request_backup(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, char* incremental, int32_t output_format, bool async)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_BACKUP, compression, encryption, output_format, async, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)incremental, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_list_backup(SSL* ssl, int socket, char* server, char* sort_order, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_LIST_BACKUP, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SORT, (uintptr_t)(sort_order != NULL ? sort_order : "asc"), ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}
int
pgmoneta_management_request_list_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_S3_LS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   if (prefix != NULL)
   {
      pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_S3_PREFIX, (uintptr_t)prefix, ValueString);
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_restore_s3_objects(SSL* ssl, int socket, char* server, char* prefix, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_S3_RESTORE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_S3_PREFIX, (uintptr_t)prefix, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_POSITION, (uintptr_t)position, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_list_azure_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_AZURE_LS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   if (prefix != NULL)
   {
      pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_AZURE_PREFIX, (uintptr_t)prefix, ValueString);
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_restore_azure_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_AZURE_RESTORE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_AZURE_LABEL, (uintptr_t)label, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_POSITION, (uintptr_t)position, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_restore_gcs_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_GCS_RESTORE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_GCS_LABEL, (uintptr_t)label, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_POSITION, (uintptr_t)position, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_delete_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_S3_DELETE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_S3_PREFIX, (uintptr_t)prefix, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_restore(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_RESTORE, compression, encryption, output_format, async, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_POSITION, (uintptr_t)position, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_verify(SSL* ssl, int socket, char* server, char* backup_id, char* directory, char* files, bool deep, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_VERIFY, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_FILES, (uintptr_t)files, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DEEP, (uintptr_t)deep, ValueBool);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_archive(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_ARCHIVE, compression, encryption, output_format, async, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_POSITION, (uintptr_t)position, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_DIRECTORY, (uintptr_t)directory, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_delete(SSL* ssl, int socket, char* server, char* backup_id, bool force, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_DELETE, compression, encryption, output_format, async, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_FORCE, (uintptr_t)force, ValueBool);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_shutdown(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_SHUTDOWN, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_status(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_STATUS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_status_details(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_STATUS_DETAILS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_ping(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_PING, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_reset(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_RESET, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_reload(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_RELOAD, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_conf_ls(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_CONF_LS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_conf_get(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_CONF_GET, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_conf_set(SSL* ssl, int socket, char* config_key, char* config_value, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_CONF_SET, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_CONFIG_KEY, (uintptr_t)config_key, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_CONFIG_VALUE, (uintptr_t)config_value, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_retain(SSL* ssl, int socket, char* server, char* backup_id, bool cascade,
                                   uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_RETAIN, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_CASCADE, (uintptr_t)cascade, ValueBool);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_expunge(SSL* ssl, int socket, char* server, char* backup_id, bool cascade,
                                    uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_EXPUNGE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_CASCADE, (uintptr_t)cascade, ValueBool);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_decrypt(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_DECRYPT, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SOURCE_FILE, (uintptr_t)path, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_encrypt(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_ENCRYPT, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SOURCE_FILE, (uintptr_t)path, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_decompress(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_DECOMPRESS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SOURCE_FILE, (uintptr_t)path, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_compress(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_COMPRESS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SOURCE_FILE, (uintptr_t)path, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_info(SSL* ssl, int socket, char* server, char* backup_id, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_INFO, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_annotate(SSL* ssl, int socket, char* server, char* backup_id, char* action, char* key, char* comment, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_ANNOTATE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backup_id, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)action, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_KEY, (uintptr_t)key, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_COMMENT, (uintptr_t)comment, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_GET, ValueInt32);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_JOB_ID, (uintptr_t)job_id, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job_remove(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_REMOVE, ValueInt32);

   if (job_id != NULL)
   {
      pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_JOB_ID, (uintptr_t)job_id, ValueString);
   }
   else
   {
      pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ALL, (uintptr_t)true, ValueBool);
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job_status(SSL* ssl, int socket, char* server, char* command, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_STATUS, ValueInt32);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_COMMAND, (uintptr_t)command, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job_list_all(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_LIST, ValueInt32);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ALL, (uintptr_t)true, ValueBool);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job_list_server(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_LIST, ValueInt32);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_job_list_status(SSL* ssl, int socket, char* status, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_JOB, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)MANAGEMENT_JOB_ACTION_LIST, ValueInt32);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_JOB_STATE, (uintptr_t)status, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_mode(SSL* ssl, int socket, char* server, char* action, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_MODE, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_ACTION, (uintptr_t)action, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_request_progress(SSL* ssl, int socket, char* server, char* command, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   struct json* j = NULL;
   struct json* request = NULL;

   if (pgmoneta_management_create_header(MANAGEMENT_PROGRESS, compression, encryption, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_management_create_request(j, &request))
   {
      goto error;
   }

   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(request, MANAGEMENT_ARGUMENT_COMMAND, (uintptr_t)command, ValueString);

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, j))
   {
      goto error;
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_create_response(struct json* json, int server, struct json** response)
{
   struct json* r = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   *response = NULL;

   if (pgmoneta_json_create(&r))
   {
      goto error;
   }

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_RESPONSE, (uintptr_t)r, ValueJSON);

   if (server >= 0)
   {
      pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_MAJOR_VERSION, (uintptr_t)config->common.servers[server].version, ValueInt32);
      pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_MINOR_VERSION, (uintptr_t)config->common.servers[server].minor_version, ValueInt32);
      pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[server].name, ValueString);
   }

   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_SERVER_VERSION, (uintptr_t)VERSION, ValueString);

   *response = r;

   return 0;

error:

   pgmoneta_json_destroy(r);

   return 1;
}

int
pgmoneta_management_create_job(struct json* json, struct json** job)
{
   struct json* j = NULL;

   *job = NULL;

   if (pgmoneta_json_create(&j))
   {
      goto error;
   }

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_JOB, (uintptr_t)j, ValueJSON);

   *job = j;

   return 0;
error:

   pgmoneta_json_destroy(j);

   return 1;
}

int
pgmoneta_management_response_ok(SSL* ssl, int socket, struct timespec start_time, struct timespec end_time, uint8_t compression, uint8_t encryption, struct json* payload)
{
   struct json* outcome = NULL;

   if (pgmoneta_management_create_outcome_success(payload, start_time, end_time, &outcome))
   {
      goto error;
   }

   if (pgmoneta_management_write_json(ssl, socket, compression, encryption, payload))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
management_response_error_impl(SSL* ssl, int socket, char* server, int32_t error, char* workflow,
                               uint8_t compression, uint8_t encryption, struct json* payload, struct art* nodes)
{
   int srv = -1;
   bool own_payload = false;
   struct json* root = payload;
   struct json* response = NULL;
   struct json* outcome = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (root == NULL)
   {
      if (pgmoneta_json_create(&root))
      {
         goto error;
      }

      own_payload = true;
   }

   if (pgmoneta_management_create_outcome_failure(root, error, workflow, &outcome))
   {
      goto error;
   }

   if (nodes != NULL && outcome != NULL)
   {
      struct deque* worker_errors = (struct deque*)pgmoneta_art_search(nodes, NODE_WORKER_ERRORS);
      if (worker_errors != NULL && !pgmoneta_deque_empty(worker_errors))
      {
         struct json* errors_array = NULL;
         struct deque_iterator* ei = NULL;

         if (!pgmoneta_json_create(&errors_array) &&
             !pgmoneta_deque_iterator_create(worker_errors, &ei))
         {
            while (pgmoneta_deque_iterator_next(ei))
            {
               pgmoneta_json_append(errors_array,
                                    (uintptr_t)(char*)pgmoneta_value_data(ei->value),
                                    ValueString);
            }
            pgmoneta_deque_iterator_destroy(ei);
            pgmoneta_json_put(outcome, MANAGEMENT_ARGUMENT_WORKER_ERRORS, (uintptr_t)errors_array, ValueJSON);
         }
      }
   }

   if (server != NULL && strlen(server) > 0)
   {
      for (int i = 0; i < config->common.number_of_servers; i++)
      {
         if (pgmoneta_compare_string(server, config->common.servers[i].name))
         {
            srv = i;
         }
      }
   }

   if (pgmoneta_json_get(root, MANAGEMENT_CATEGORY_RESPONSE) != 0)
   {
      response = (struct json*)pgmoneta_json_get(root, MANAGEMENT_CATEGORY_RESPONSE);
   }

   if (response == NULL)
   {
      if (pgmoneta_management_create_response(root, srv, &response))
      {
         goto error;
      }
   }

   pgmoneta_json_clear(response);

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)server, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER_VERSION, (uintptr_t)VERSION, ValueString);

   if (pgmoneta_job_is_active(srv) && config->common.servers[srv].job.owner_pid == getpid())
   {
      pgmoneta_job_update_state(srv, JOB_STATE_FAILED);
      if (pgmoneta_job_finish(srv, root))
      {
         goto error;
      }
   }
   else if (pgmoneta_management_write_json(ssl, socket, compression, encryption, root))
   {
      goto error;
   }

   if (own_payload)
   {
      pgmoneta_json_destroy(root);
   }

   return 0;

error:

   if (own_payload)
   {
      pgmoneta_json_destroy(root);
   }

   return 1;
}

int
pgmoneta_management_response_error(SSL* ssl, int socket, char* server, int32_t error, char* workflow,
                                   uint8_t compression, uint8_t encryption, struct json* payload)
{
   return management_response_error_impl(ssl, socket, server, error, workflow, compression, encryption, payload, NULL);
}

int
pgmoneta_management_response_error_with_nodes(SSL* ssl, int socket, char* server, int32_t error, char* workflow,
                                              uint8_t compression, uint8_t encryption, struct json* payload,
                                              struct art* nodes)
{
   return management_response_error_impl(ssl, socket, server, error, workflow, compression, encryption, payload, nodes);
}

int
pgmoneta_management_read_json(SSL* ssl, int socket, uint8_t* compression, uint8_t* encryption, struct json** json)
{
   uint8_t compress_method = MANAGEMENT_COMPRESSION_NONE;
   uint8_t encrypt_method = MANAGEMENT_ENCRYPTION_NONE;
   char* s = NULL;
   struct json* r = NULL;

   unsigned char* transfer_buffer = NULL;
   unsigned char* decoded_buffer = NULL;
   unsigned char* decrypted_buffer = NULL;
   char* decompressed = NULL;
   size_t transfer_size = 0;
   size_t decoded_size = 0;
   size_t decrypted_size = 0;

   if (json == NULL)
   {
      return 1;
   }

   *json = NULL;

   if (read_uint8("pgmoneta-cli", ssl, socket, &compress_method))
   {
      goto error;
   }

   if (compression != NULL)
   {
      *compression = compress_method;
   }

   if (read_uint8("pgmoneta-cli", ssl, socket, &encrypt_method))
   {
      goto error;
   }

   if (encryption != NULL)
   {
      *encryption = encrypt_method;
   }

   if (read_string("pgmoneta-cli", ssl, socket, &s))
   {
      goto error;
   }

   if (s == NULL)
   {
      pgmoneta_log_error("pgmoneta_management_read_json: Empty payload");
      goto error;
   }

   if (compress_method || encrypt_method)
   {
      // First, perform decode
      if (pgmoneta_base64_decode(s, strlen(s), (void**)&decoded_buffer, &decoded_size) != 0)
      {
         pgmoneta_log_error("pgmoneta_management_read_json: Decoding failed");
         goto error;
      }
      free(s);
      s = NULL;
      transfer_buffer = decoded_buffer;
      transfer_size = decoded_size;
      decoded_buffer = NULL;

      // Second, perform decrypt
      int mode = 0;
      switch (encrypt_method)
      {
         case MANAGEMENT_ENCRYPTION_AES256_GCM:
            mode = ENCRYPTION_AES_256_GCM;
            break;
         case MANAGEMENT_ENCRYPTION_AES192_GCM:
            mode = ENCRYPTION_AES_192_GCM;
            break;
         case MANAGEMENT_ENCRYPTION_AES128_GCM:
            mode = ENCRYPTION_AES_128_GCM;
            break;
         default:
            if (encrypt_method != MANAGEMENT_ENCRYPTION_NONE)
            {
               pgmoneta_log_error("pgmoneta_management_read_json: Unsupported management encryption code %d", encrypt_method);
               goto error;
            }
            break;
      }

      if (mode != 0)
      {
         if (pgmoneta_decrypt_buffer(transfer_buffer, transfer_size, &decrypted_buffer, &decrypted_size, mode))
         {
            pgmoneta_log_error("pgmoneta_management_read_json: Decryption failed");
            goto error;
         }
         free(transfer_buffer);
         transfer_buffer = decrypted_buffer;
         transfer_size = decrypted_size;
         decrypted_buffer = NULL;
      }

      // Third, perform decompress
      switch (compress_method)
      {
         case MANAGEMENT_COMPRESSION_GZIP:
            if (pgmoneta_gunzip_string(transfer_buffer, transfer_size, &decompressed))
            {
               pgmoneta_log_error("pgmoneta_management_read_json: GZIP decompress failed");
               goto error;
            }
            free(transfer_buffer);
            transfer_buffer = NULL;
            s = decompressed;
            decompressed = NULL;
            break;
         case MANAGEMENT_COMPRESSION_ZSTD:
            if (pgmoneta_zstdd_string(transfer_buffer, transfer_size, &decompressed))
            {
               pgmoneta_log_error("pgmoneta_management_read_json: ZSTD decompress failed");
               goto error;
            }
            free(transfer_buffer);
            transfer_buffer = NULL;
            s = decompressed;
            decompressed = NULL;
            break;
         case MANAGEMENT_COMPRESSION_LZ4:
            if (pgmoneta_lz4d_string(transfer_buffer, transfer_size, &decompressed))
            {
               if (transfer_size <= INT_MAX)
               {
                  size_t legacy_size = transfer_size * 4;
                  if (legacy_size == 0 || legacy_size > SIZE_MAX - 1)
                  {
                     pgmoneta_log_error("pgmoneta_management_read_json: LZ4 legacy size overflow");
                     goto error;
                  }
                  decompressed = (char*)malloc(legacy_size + 1);
                  if (decompressed == NULL)
                  {
                     pgmoneta_log_error("pgmoneta_management_read_json: LZ4 legacy allocation failed");
                     goto error;
                  }
                  int legacy_decompressed = LZ4_decompress_safe((char*)transfer_buffer, decompressed, (int)transfer_size, (int)legacy_size);
                  if (legacy_decompressed < 0)
                  {
                     pgmoneta_log_error("pgmoneta_management_read_json: LZ4 legacy decompress failed");
                     free(decompressed);
                     decompressed = NULL;
                     goto error;
                  }
                  decompressed[legacy_decompressed] = '\0';
               }
               else
               {
                  pgmoneta_log_error("pgmoneta_management_read_json: LZ4 decompress failed");
                  goto error;
               }
            }
            free(transfer_buffer);
            transfer_buffer = NULL;
            s = decompressed;
            decompressed = NULL;
            break;
         case MANAGEMENT_COMPRESSION_BZIP2:
            if (pgmoneta_bunzip2_string(transfer_buffer, transfer_size, &decompressed))
            {
               pgmoneta_log_error("pgmoneta_management_read_json: bzip2 decompress failed");
               goto error;
            }
            free(transfer_buffer);
            transfer_buffer = NULL;
            s = decompressed;
            decompressed = NULL;
            break;
         default:
            s = (char*)transfer_buffer;
            transfer_buffer = NULL;
            break;
      }
   }

   if (pgmoneta_json_parse_string(s, &r))
   {
      goto error;
   }

   *json = r;

   free(s);

   return 0;

error:

   pgmoneta_json_destroy(r);

   if (s != NULL)
   {
      free(s);
   }
   if (transfer_buffer != NULL)
   {
      free(transfer_buffer);
      transfer_buffer = NULL;
   }
   if (decoded_buffer != NULL)
   {
      free(decoded_buffer);
   }
   if (decrypted_buffer != NULL)
   {
      free(decrypted_buffer);
   }
   if (decompressed != NULL)
   {
      free(decompressed);
   }

   return 1;
}

int
pgmoneta_management_write_json(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, struct json* json)
{
   char* s = NULL;

   unsigned char* transfer_buffer = NULL;
   unsigned char* compressed_buffer = NULL;
   unsigned char* encrypted_buffer = NULL;
   char* encoded = NULL;
   size_t transfer_size = 0;
   size_t compressed_size = 0;
   size_t encrypted_size = 0;
   size_t encoded_size = 0;

   s = pgmoneta_json_to_string(json, FORMAT_JSON_COMPACT, NULL, 0);

   if (write_uint8("pgmoneta-cli", ssl, socket, compression))
   {
      goto error;
   }

   if (write_uint8("pgmoneta-cli", ssl, socket, encryption))
   {
      goto error;
   }

   if (compression || encryption)
   {
      // First, perform compress
      switch (compression)
      {
         case MANAGEMENT_COMPRESSION_GZIP:
            if (pgmoneta_gzip_string(s, &compressed_buffer, &compressed_size))
            {
               pgmoneta_log_error("pgmoneta_management_write_json: Failed to gzip the string");
               goto error;
            }
            transfer_buffer = compressed_buffer;
            transfer_size = compressed_size;

            free(s);
            compressed_buffer = NULL;
            s = NULL;
            break;
         case MANAGEMENT_COMPRESSION_ZSTD:
            if (pgmoneta_zstdc_string(s, &compressed_buffer, &compressed_size))
            {
               pgmoneta_log_error("pgmoneta_management_write_json: Failed to zstd the string");
               goto error;
            }
            transfer_buffer = compressed_buffer;
            transfer_size = compressed_size;

            free(s);
            compressed_buffer = NULL;
            s = NULL;
            break;
         case MANAGEMENT_COMPRESSION_LZ4:
            if (pgmoneta_lz4c_string(s, &compressed_buffer, &compressed_size))
            {
               pgmoneta_log_error("pgmoneta_management_write_json: Failed to lz4 the string");
               goto error;
            }
            transfer_buffer = compressed_buffer;
            transfer_size = compressed_size;

            free(s);
            compressed_buffer = NULL;
            s = NULL;
            break;
         case MANAGEMENT_COMPRESSION_BZIP2:
            if (pgmoneta_bzip2_string(s, &compressed_buffer, &compressed_size))
            {
               pgmoneta_log_error("pgmoneta_management_write_json: Failed to bzip2 the string");
               goto error;
            }
            transfer_buffer = compressed_buffer;
            transfer_size = compressed_size;

            free(s);
            compressed_buffer = NULL;
            s = NULL;
            break;
         default:
            transfer_buffer = (unsigned char*)s;
            transfer_size = strlen(s);
            s = NULL;
            break;
      }

      // Second, perform encrypt
      int mode = 0;
      switch (encryption)
      {
         case MANAGEMENT_ENCRYPTION_AES256_GCM:
            mode = ENCRYPTION_AES_256_GCM;
            break;
         case MANAGEMENT_ENCRYPTION_AES192_GCM:
            mode = ENCRYPTION_AES_192_GCM;
            break;
         case MANAGEMENT_ENCRYPTION_AES128_GCM:
            mode = ENCRYPTION_AES_128_GCM;
            break;
         default:
            if (encryption != MANAGEMENT_ENCRYPTION_NONE)
            {
               pgmoneta_log_error("pgmoneta_management_write_json: Unsupported management encryption code %d", encryption);
               goto error;
            }
            break;
      }

      if (mode != 0)
      {
         if (pgmoneta_encrypt_buffer(transfer_buffer, transfer_size, &encrypted_buffer, &encrypted_size, mode))
         {
            pgmoneta_log_error("pgmoneta_management_write_json: Encryption failed");
            goto error;
         }
         free(transfer_buffer);
         transfer_buffer = encrypted_buffer;
         transfer_size = encrypted_size;
         encrypted_buffer = NULL;
      }

      // Third, perform base64 encode
      if (pgmoneta_base64_encode(transfer_buffer, transfer_size, &encoded, &encoded_size) != 0)
      {
         pgmoneta_log_error("pgmoneta_management_write_json: Encoding failed");
         goto error;
      }

      free(transfer_buffer);
      transfer_buffer = NULL;
      s = encoded;
      encoded = NULL;
   }

   if (write_string("pgmoneta-cli", ssl, socket, s))
   {
      goto error;
   }

   free(s);

   return 0;

error:

   if (s != NULL)
   {
      free(s);
   }
   if (transfer_buffer != NULL)
   {
      free(transfer_buffer);
      transfer_buffer = NULL;
   }
   if (compressed_buffer != NULL)
   {
      free(compressed_buffer);
   }
   if (encrypted_buffer != NULL)
   {
      free(encrypted_buffer);
   }
   if (encoded != NULL)
   {
      free(encoded);
   }

   return 1;
}

static int
read_uint8(char* prefix, SSL* ssl, int socket, uint8_t* i)
{
   char buf1[1] = {0};

   *i = 0;

   if (read_complete(ssl, socket, &buf1[0], sizeof(buf1)))
   {
      pgmoneta_log_warn("%s: read_byte: %p %d %s", prefix, ssl, socket, strerror(errno));
      errno = 0;
      goto error;
   }

   *i = pgmoneta_read_uint8(&buf1);

   return 0;

error:

   return 1;
}

static int
read_string(char* prefix, SSL* ssl, int socket, char** str)
{
   char* s = NULL;
   char buf4[4] = {0};
   uint32_t size;

   *str = NULL;

   if (read_complete(ssl, socket, &buf4[0], sizeof(buf4)))
   {
      pgmoneta_log_warn("%s: read_string: %p %d %s", prefix, ssl, socket, strerror(errno));
      errno = 0;
      goto error;
   }

   size = pgmoneta_read_uint32(&buf4);
   if (size > 0)
   {
      if (size > MANAGEMENT_MAX_STRING_SIZE)
      {
         pgmoneta_log_warn("%s: read_string: size %u exceeds maximum (%d)", prefix, size, MANAGEMENT_MAX_STRING_SIZE);
         goto error;
      }

      s = malloc((size_t)size + 1);

      if (s == NULL)
      {
         goto error;
      }

      memset(s, 0, (size_t)size + 1);

      if (read_complete(ssl, socket, s, size))
      {
         pgmoneta_log_warn("%s: read_string: %p %d %s", prefix, ssl, socket, strerror(errno));
         errno = 0;
         goto error;
      }

      *str = s;
   }

   return 0;

error:

   free(s);

   return 1;
}

static int
write_uint8(char* prefix, SSL* ssl, int socket, uint8_t i)
{
   char buf1[1] = {0};

   pgmoneta_write_uint8(&buf1, i);
   if (write_complete(ssl, socket, &buf1, sizeof(buf1)))
   {
      pgmoneta_log_warn("%s: write_string: %p %d %s", prefix, ssl, socket, strerror(errno));
      errno = 0;
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
write_string(char* prefix, SSL* ssl, int socket, char* str)
{
   char buf4[4] = {0};
   uint32_t size = str != NULL ? strlen(str) : 0;

   pgmoneta_write_uint32(&buf4, size);
   if (write_complete(ssl, socket, &buf4, sizeof(buf4)))
   {
      pgmoneta_log_warn("%s: write_string: %p %d %s", prefix, ssl, socket, strerror(errno));
      errno = 0;
      goto error;
   }

   if (str != NULL)
   {
      if (write_complete(ssl, socket, str, size))
      {
         pgmoneta_log_warn("%s: write_string: %p %d %s", prefix, ssl, socket, strerror(errno));
         errno = 0;
         goto error;
      }
   }

   return 0;

error:

   return 1;
}

static int
read_complete(SSL* ssl, int socket, void* buf, size_t size)
{
   ssize_t r;
   size_t offset;
   size_t needs;
   int retries;
   int empty_retries;

   offset = 0;
   needs = size;
   retries = 0;
   empty_retries = 0;

read:
   if (ssl == NULL)
   {
      r = read(socket, buf + offset, needs);
   }
   else
   {
      r = SSL_read(ssl, buf + offset, needs);
   }

   if (r == -1)
   {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
      {
         errno = 0;

         /* Nothing to read yet. Sleep before retrying, otherwise this is a
            busy loop that spins a core for as long as the peer is quiet. */
         SLEEP(10000000L);

         if (empty_retries < MANAGEMENT_READ_EMPTY_RETRIES)
         {
            empty_retries++;
            goto read;
         }

         errno = ETIMEDOUT;
         goto error;
      }

      goto error;
   }
   else if (r == 0)
   {
      errno = ECONNRESET;
      goto error;
   }
   else if (r < (ssize_t)needs)
   {
      /* Sleep for 10ms */
      SLEEP(10000000L);

      if (retries < 100)
      {
         offset += r;
         needs -= r;
         retries++;
         goto read;
      }
      else
      {
         errno = EINVAL;
         goto error;
      }
   }

   return 0;

error:

   return 1;
}

static int
write_complete(SSL* ssl, int socket, void* buf, size_t size)
{
   if (ssl == NULL)
   {
      return write_socket(socket, buf, size);
   }

   return write_ssl(ssl, buf, size);
}

static int
write_socket(int socket, void* buf, size_t size)
{
   bool keep_write = false;
   ssize_t numbytes;
   int offset;
   ssize_t totalbytes;
   ssize_t remaining;

   numbytes = 0;
   offset = 0;
   totalbytes = 0;
   remaining = size;

   do
   {
      numbytes = send(socket,
                      (char*)buf + offset,
                      remaining,
#if defined(MSG_NOSIGNAL)
                      MSG_NOSIGNAL
#else
                      0
#endif
      );

      if (likely(numbytes == (ssize_t)size))
      {
         return 0;
      }
      else if (numbytes != -1)
      {
         offset += numbytes;
         totalbytes += numbytes;
         remaining -= numbytes;

         if (totalbytes == (ssize_t)size)
         {
            return 0;
         }

         keep_write = true;
         errno = 0;
      }
      else
      {
         switch (errno)
         {
            case EAGAIN:
               keep_write = true;
               errno = 0;
               break;
            default:
               keep_write = false;
               break;
         }
      }
   }
   while (keep_write);

   return 1;
}

static int
write_ssl(SSL* ssl, void* buf, size_t size)
{
   bool keep_write = false;
   ssize_t numbytes;
   int offset;
   ssize_t totalbytes;
   ssize_t remaining;

   numbytes = 0;
   offset = 0;
   totalbytes = 0;
   remaining = size;

   do
   {
      numbytes = SSL_write(ssl, buf + offset, remaining);

      if (likely(numbytes == (ssize_t)size))
      {
         return 0;
      }
      else if (numbytes > 0)
      {
         offset += numbytes;
         totalbytes += numbytes;
         remaining -= numbytes;

         if (totalbytes == (ssize_t)size)
         {
            return 0;
         }

         pgmoneta_log_trace("SSL/Write %d - %zd/%zd vs %zd", SSL_get_fd(ssl), numbytes, totalbytes, size);
         keep_write = true;
         errno = 0;
      }
      else
      {
         int err = SSL_get_error(ssl, numbytes);

         switch (err)
         {
            case SSL_ERROR_ZERO_RETURN:
            case SSL_ERROR_WANT_READ:
            case SSL_ERROR_WANT_WRITE:
            case SSL_ERROR_WANT_CONNECT:
            case SSL_ERROR_WANT_ACCEPT:
            case SSL_ERROR_WANT_X509_LOOKUP:
#ifndef HAVE_OPENBSD
            case SSL_ERROR_WANT_ASYNC:
            case SSL_ERROR_WANT_ASYNC_JOB:
            case SSL_ERROR_WANT_CLIENT_HELLO_CB:
#endif
               errno = 0;
               keep_write = true;
               break;
            case SSL_ERROR_SYSCALL:
               pgmoneta_log_error("SSL_ERROR_SYSCALL: %s (%d)", strerror(errno), SSL_get_fd(ssl));
               errno = 0;
               keep_write = false;
               break;
            case SSL_ERROR_SSL:
               pgmoneta_log_error("SSL_ERROR_SSL: %s (%d)", strerror(errno), SSL_get_fd(ssl));
               errno = 0;
               keep_write = false;
               break;
         }
         ERR_clear_error();

         if (!keep_write)
         {
            return 1;
         }
      }
   }
   while (keep_write);

   return 1;
}

int
pgmoneta_management_create_header(int32_t command, uint8_t compression, uint8_t encryption, int32_t output_format, bool async, struct json** json)
{
   time_t t;
   char timestamp[128];
   struct tm* time_info;
   struct json* j = NULL;
   struct json* header = NULL;

   *json = NULL;

   if (pgmoneta_json_create(&j))
   {
      goto error;
   }

   if (pgmoneta_json_create(&header))
   {
      goto error;
   }

   time(&t);
   time_info = localtime(&t);
   strftime(&timestamp[0], sizeof(timestamp), "%Y%m%d%H%M%S", time_info);

   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_COMMAND, (uintptr_t)command, ValueInt32);
   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_CLIENT_VERSION, (uintptr_t)VERSION, ValueString);
   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_OUTPUT, (uintptr_t)output_format, ValueUInt8);
   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_TIMESTAMP, (uintptr_t)timestamp, ValueString);
   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_COMPRESSION, (uintptr_t)compression, ValueUInt8);
   pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_ENCRYPTION, (uintptr_t)encryption, ValueUInt8);

   if (async)
   {
      pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_ASYNC, (uintptr_t)async, ValueBool);
   }

   pgmoneta_json_put(j, MANAGEMENT_CATEGORY_HEADER, (uintptr_t)header, ValueJSON);

   *json = j;

   return 0;

error:

   pgmoneta_json_destroy(header);
   pgmoneta_json_destroy(j);

   *json = NULL;

   return 1;
}

int
pgmoneta_management_create_request(struct json* json, struct json** request)
{
   struct json* r = NULL;

   *request = NULL;

   if (pgmoneta_json_create(&r))
   {
      goto error;
   }

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_REQUEST, (uintptr_t)r, ValueJSON);

   *request = r;

   return 0;

error:

   pgmoneta_json_destroy(r);

   return 1;
}

int
pgmoneta_management_create_outcome_success(struct json* json, struct timespec start_t, struct timespec end_t, struct json** outcome)
{
   double total_seconds = 0;
   char* elapsed = NULL;
   struct json* r = NULL;

   *outcome = NULL;

   if (pgmoneta_json_create(&r))
   {
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_STATUS, (uintptr_t)true, ValueBool);
   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_TIME, (uintptr_t)elapsed, ValueString);

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_OUTCOME, (uintptr_t)r, ValueJSON);

   *outcome = r;

   free(elapsed);

   return 0;

error:

   free(elapsed);

   pgmoneta_json_destroy(r);

   return 1;
}

int
pgmoneta_management_create_outcome_failure(struct json* json, int32_t error, char* workflow, struct json** outcome)
{
   struct json* r = NULL;

   *outcome = NULL;

   if (pgmoneta_json_create(&r))
   {
      goto error;
   }

   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_STATUS, (uintptr_t)false, ValueBool);
   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_ERROR, (uintptr_t)error, ValueInt32);
   pgmoneta_json_put(r, MANAGEMENT_ARGUMENT_WORKFLOW, (uintptr_t)workflow, ValueString);

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_OUTCOME, (uintptr_t)r, ValueJSON);

   *outcome = r;

   return 0;

error:

   pgmoneta_json_destroy(r);

   return 1;
}
