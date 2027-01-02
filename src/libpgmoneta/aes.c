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

#include <pgmoneta.h>
#include <aes.h>
#include <logging.h>
#include <management.h>
#include <progress.h>
#include <security.h>
#include <utils.h>
#include <workers.h>

/* System */
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#define NAME         "aes"
#define ENC_BUF_SIZE (1024 * 1024)

static _Thread_local unsigned char master_key_cache[EVP_MAX_KEY_LENGTH];
static _Thread_local unsigned char cached_password_hash[EVP_MAX_MD_SIZE];
static _Thread_local bool password_hash_cached = false;
static _Thread_local bool master_key_cached = false;
static unsigned char master_salt_cache[PBKDF2_SALT_LENGTH];
static bool master_salt_cached = false;

static void do_encrypt_file(struct worker_common* wc);
static void do_decrypt_file(struct worker_common* wc);
static int derive_key_iv(char* password, size_t password_length, unsigned char* salt, unsigned char* key, unsigned char* iv, int mode);
static int aes_encrypt(char* plaintext, unsigned char* key, unsigned char* iv, char** ciphertext, int* ciphertext_length, int mode);
static int aes_decrypt(char* ciphertext, int ciphertext_length, unsigned char* key, unsigned char* iv, char** plaintext, int mode);
static const EVP_CIPHER* (*get_cipher(int mode))(void);
static const EVP_CIPHER* (*get_cipher_buffer(int mode))(void);
static int get_key_length(int mode);
static int encrypt_file(char* from, char* to, int enc);
static int crypt_file_with_mode(char* from, char* to, int enc, int mode);
static int pgmoneta_encrypt_data(int server, char* d, struct workers* workers, struct deque* excludes);
static int decrypt_data(int server, char* d, struct workers* workers, struct deque* excludes);
static int dispatch_aes_operation(int server, char* from, char* to, int enc, struct workers* workers);
static void do_aes_operation(struct worker_common* wc);

static int encrypt_decrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** res_buffer, size_t* res_size, int enc, int mode);

static int create_aes_encryptor(int mode, struct encryptor** encryptor);
static int create_noop_encryptor(struct encryptor** encryptor);

static void aes_encryptor_reset(struct encryptor* encryptor);
static void aes_encryptor_close(struct encryptor* encryptor);
static int aes_encryptor_encrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);
static int aes_encryptor_decrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);
static int aes_encryptor_process(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, int enc, void** out_buf, size_t* out_size);

static void noop_encryptor_reset(struct encryptor* encryptor);
static void noop_encryptor_close(struct encryptor* encryptor);
static int noop_encryptor_encrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);
static int noop_encryptor_decrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);

static const EVP_MD* cbc_digest(char* digest);
static int cbc_decrypt_stream(unsigned char* key, unsigned char* iv, FILE* in, FILE* out);

struct aes_encryptor
{
   struct encryptor super;
   const EVP_CIPHER* (*cipher_fp)(void);
   EVP_CIPHER_CTX* ctx;
   int cipher_block_size;
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[PBKDF2_SALT_LENGTH];
   bool key_derived;
   int mode;
   unsigned char* out_buf;                   /**< reusable output buffer */
   size_t out_capacity;                      /**< allocated capacity of out_buf */
   unsigned char tag_buffer[GCM_TAG_LENGTH]; /**< Buffer to hold the tag during streaming */
   size_t tag_buffer_size;                   /**< Current size of data in tag_buffer */
};

struct noop_encryptor
{
   struct encryptor super;
   unsigned char* out_buf; /**< reusable output buffer */
   size_t out_capacity;    /**< allocated capacity of out_buf */
};

struct aes_operation_task
{
   struct worker_common common;
   int enc;
   char from[MAX_PATH];
   char to[MAX_PATH];
   int server;
   bool progress_enabled;
};

static int
ensure_capacity(unsigned char** buf, size_t* capacity, size_t required)
{
   size_t new_cap;
   unsigned char* tmp = NULL;

   if (required == 0 || *capacity >= required)
   {
      return 0;
   }

   if (*capacity > SIZE_MAX / 2)
   {
      new_cap = required;
   }
   else if (*capacity == 0)
   {
      /* First allocation: add headroom to avoid immediate realloc */
      if (required > SIZE_MAX - required / 4)
      {
         new_cap = required;
      }
      else
      {
         new_cap = required + required / 4;
      }
   }
   else
   {
      new_cap = *capacity * 2;
   }

   if (new_cap < required)
   {
      new_cap = required;
   }

   pgmoneta_log_debug("ensure_capacity: grow buffer %zu -> %zu (required %zu)", *capacity, new_cap, required);

   tmp = realloc(*buf, new_cap);
   if (tmp == NULL)
   {
      pgmoneta_log_error("ensure_capacity: failed to allocate memory");
      return 1;
   }

   *buf = tmp;
   *capacity = new_cap;

   return 0;
}

static int
collect_files(char* d, struct deque* files, struct deque* excludes)
{
   char* from = NULL;
   DIR* dir = NULL;
   struct dirent* entry = NULL;

   if (!(dir = opendir(d)))
   {
      goto error;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      if (entry->d_type == DT_DIR)
      {
         char path[1024];

         if (pgmoneta_compare_string(entry->d_name, ".") ||
             pgmoneta_compare_string(entry->d_name, "..") ||
             pgmoneta_compare_string(entry->d_name, "pg_tblspc"))
         {
            continue;
         }

         pgmoneta_snprintf(path, sizeof(path), "%s/%s", d, entry->d_name);
         if (collect_files(path, files, excludes))
         {
            goto error;
         }
      }
      else
      {
         if (!pgmoneta_ends_with(entry->d_name, ".aes") &&
             !pgmoneta_ends_with(entry->d_name, ".partial") &&
             !pgmoneta_ends_with(entry->d_name, ".history") &&
             !pgmoneta_ends_with(entry->d_name, ".tmp") &&
             !pgmoneta_ends_with(entry->d_name, "backup_label") &&
             !pgmoneta_ends_with(entry->d_name, "backup_manifest"))
         {
            if (excludes != NULL)
            {
               char* ext = strrchr(entry->d_name, '.');

               if (pgmoneta_deque_exists(excludes, entry->d_name) ||
                   (ext != NULL && pgmoneta_deque_exists(excludes, ext)))
               {
                  continue;
               }
            }

            from = pgmoneta_append(from, d);
            from = pgmoneta_append(from, "/");
            from = pgmoneta_append(from, entry->d_name);

            pgmoneta_deque_add(files, NULL, (uintptr_t)from, ValueString);

            free(from);
            from = NULL;
         }
      }
   }

   closedir(dir);

   return 0;

error:

   free(from);

   if (dir != NULL)
   {
      closedir(dir);
   }

   return 1;
}

static int
pgmoneta_encrypt_data(int server, char* d, struct workers* workers, struct deque* excludes)
{
   bool progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));
   char* from = NULL;
   char* to = NULL;
   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   /* Collect all file paths before modifying anything */
   if (pgmoneta_deque_create(false, &files))
   {
      goto error;
   }

   if (collect_files(d, files, excludes))
   {
      goto error;
   }

   /* Iterate over the collected files and encrypt each file */
   if (pgmoneta_deque_iterator_create(files, &iter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      from = (char*)pgmoneta_value_data(iter->value);

      to = pgmoneta_append(to, from);
      to = pgmoneta_append(to, ".aes");

      if (pgmoneta_exists(from))
      {
         struct worker_input* wi = NULL;

         /* without workers there is no outcome to record a failure in */
         if (workers == NULL)
         {
            if (pgmoneta_encrypt_file(from, to, NULL))
            {
               pgmoneta_log_error("Could not encrypt %s", from);
               goto error;
            }
         }
         else if (!pgmoneta_create_worker_input(NULL, from, to, 0, workers, &wi))
         {
            if (pgmoneta_workers_outcome_ok(workers))
            {
               pgmoneta_workers_add(workers, do_encrypt_file, (struct worker_common*)wi);
            }
            else
            {
               do_encrypt_file((struct worker_common*)wi);
            }
         }
         else
         {
            pgmoneta_log_error("Could not create a worker instance: %s -> %s", from, to);
            goto error;
         }

         if (progress_enabled)
         {
            pgmoneta_progress_increment(server, 1);
         }
      }

      free(to);
      to = NULL;
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);

   return 0;

error:

   pgmoneta_workers_wait(workers);

   free(to);

   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }

   if (files != NULL)
   {
      pgmoneta_deque_destroy(files);
   }

   return 1;
}

static void
do_encrypt_file(struct worker_common* wc)
{
   struct worker_input* wi = (struct worker_input*)wc;

   if (!encrypt_file(wi->from, wi->to, 1))
   {
      if (pgmoneta_exists(wi->from))
      {
         pgmoneta_delete_file(wi->from, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", wi->from);
      }
   }
   else
   {
      pgmoneta_log_warn("do_encrypt_file: %s -> %s", wi->from, wi->to);
      pgmoneta_record_failure(wi->common.workers != NULL ? wi->common.workers->outcome : NULL, "AES encrypt failed: %s", wi->from);
   }

   free(wi);
}

int
pgmoneta_encrypt_directory(int server, char* d, struct workers* workers, struct deque* excludes)
{
   return pgmoneta_encrypt_data(server, d, workers, excludes);
}

void
pgmoneta_encrypt_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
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
      ec = MANAGEMENT_ERROR_ENCRYPT_NOFILE;
      pgmoneta_log_error("Encrypt: No file for %s", from);
      goto error;
   }

   to = pgmoneta_append(to, from);
   to = pgmoneta_append(to, ".aes");

   if (encrypt_file(from, to, 1))
   {
      ec = MANAGEMENT_ERROR_ENCRYPT_ERROR;
      pgmoneta_log_error("Encrypt: Error encrypting %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }
   else
   {
      pgmoneta_log_debug("%s doesn't exists", from);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("Encrypt: Allocation error");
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
      ec = MANAGEMENT_ERROR_ENCRYPT_NETWORK;
      pgmoneta_log_error("Encrypt: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("Encrypt: %s (Elapsed: %s)", from, elapsed);

   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_ENCRYPT_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(to);
   free(elapsed);

   exit(1);
}

int
pgmoneta_encrypt_file(char* from, char* to, struct workers* workers)
{
   int flag = 0;
   int ret = 0;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("pgmoneta_encrypt_file: file not exist: %s", from);
      return 1;
   }

   if (!to)
   {
      to = pgmoneta_append(to, from);
      to = pgmoneta_append(to, ".aes");
      flag = 1;
   }

   if (workers != NULL)
   {
      ret = dispatch_aes_operation(-1, from, to, 1, workers);
      if (flag)
      {
         free(to);
      }
      return ret;
   }

   struct main_configuration* config = (struct main_configuration*)shmem;
   ret = pgmoneta_encrypt_file_with_mode(from, to, config->common.encryption);

   if (flag)
   {
      free(to);
   }
   return ret;
}

int
pgmoneta_encrypt_file_with_mode(char* from, char* to, int mode)
{
   if (crypt_file_with_mode(from, to, 1, mode))
   {
      return 1;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }

   return 0;
}

int
pgmoneta_decrypt_file(char* from, char* to, struct workers* workers)
{
   int flag = 0;
   int ret = 0;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("pgmoneta_decrypt_file: file not exist: %s", from);
      return 1;
   }

   if (!to)
   {
      if (pgmoneta_strip_extension(from, &to))
      {
         return 1;
      }
      flag = 1;
   }

   if (workers != NULL)
   {
      ret = dispatch_aes_operation(-1, from, to, 0, workers);
      if (flag)
      {
         free(to);
      }
      return ret;
   }

   if (encrypt_file(from, to, 0) != 0)
   {
      if (flag)
      {
         free(to);
      }
      return 1;
   }
   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }
   else
   {
      pgmoneta_log_debug("%s doesn't exists", from);
   }

   if (flag)
   {
      free(to);
   }
   return 0;
}

static int
collect_encrypted_files(char* d, struct deque* files)
{
   char* from = NULL;
   DIR* dir = NULL;
   struct dirent* entry = NULL;

   if (!(dir = opendir(d)))
   {
      pgmoneta_log_error("decrypt_data: Could not open directory %s", d);
      goto error;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      if (entry->d_type == DT_DIR || entry->d_type == DT_LNK)
      {
         char path[1024];

         if (pgmoneta_compare_string(entry->d_name, ".") ||
             pgmoneta_compare_string(entry->d_name, ".."))
         {
            continue;
         }

         pgmoneta_snprintf(path, sizeof(path), "%s/%s", d, entry->d_name);
         if (collect_encrypted_files(path, files))
         {
            goto error;
         }
      }
      else
      {
         if (pgmoneta_ends_with(entry->d_name, ".aes"))
         {
            from = pgmoneta_append(from, d);
            from = pgmoneta_append(from, "/");
            from = pgmoneta_append(from, entry->d_name);

            pgmoneta_deque_add(files, NULL, (uintptr_t)from, ValueString);

            free(from);
            from = NULL;
         }
      }
   }

   closedir(dir);

   return 0;

error:

   free(from);

   if (dir != NULL)
   {
      closedir(dir);
   }

   return 1;
}

static int
decrypt_data(int server, char* d, struct workers* workers, struct deque* excludes)
{
   bool progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));
   char* from = NULL;
   char* to = NULL;
   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   (void)excludes;

   if (pgmoneta_deque_create(false, &files))
   {
      goto error;
   }

   if (collect_encrypted_files(d, files))
   {
      goto error;
   }

   if (pgmoneta_deque_iterator_create(files, &iter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      size_t from_len;
      struct worker_input* wi = NULL;

      from = (char*)pgmoneta_value_data(iter->value);
      from_len = strlen(from);

      to = malloc(from_len - 3);
      if (to == NULL)
      {
         goto error;
      }

      memcpy(to, from, from_len - 4);
      to[from_len - 4] = '\0';

      if (workers == NULL)
      {
         if (pgmoneta_decrypt_file(from, to, NULL))
         {
            goto error;
         }
      }
      else if (!pgmoneta_create_worker_input(NULL, from, to, 0, workers, &wi))
      {
         if (pgmoneta_workers_outcome_ok(workers))
         {
            pgmoneta_workers_add(workers, do_decrypt_file, (struct worker_common*)wi);
         }
         else
         {
            do_decrypt_file((struct worker_common*)wi);
         }
      }
      else
      {
         pgmoneta_log_error("Could not create a worker instance: %s -> %s", from, to);
         goto error;
      }

      free(to);
      to = NULL;

      if (progress_enabled)
      {
         pgmoneta_progress_increment(server, 1);
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);

   return 0;

error:

   pgmoneta_workers_wait(workers);

   free(to);

   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (files != NULL)
   {
      pgmoneta_deque_destroy(files);
   }

   return 1;
}

int
pgmoneta_decrypt_directory(int server, char* d, struct workers* workers, struct deque* excludes)
{
   int ret = decrypt_data(server, d, workers, excludes);

   return ret;
}

void
pgmoneta_encryptor_destroy(struct encryptor* encryptor)
{
   if (encryptor == NULL)
   {
      return;
   }
   encryptor->close(encryptor);
   free(encryptor);
}

int
pgmoneta_encryptor_create(int encryption_type, struct encryptor** encryptor)
{
   if (encryption_type == ENCRYPTION_NONE)
   {
      /* create noop encryptor */
      return create_noop_encryptor(encryptor);
   }
   return create_aes_encryptor(encryption_type, encryptor);
}

static void
do_decrypt_file(struct worker_common* wc)
{
   struct worker_input* wi = (struct worker_input*)wc;

   if (!encrypt_file(wi->from, wi->to, 0))
   {
      if (pgmoneta_exists(wi->from))
      {
         pgmoneta_delete_file(wi->from, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", wi->from);
      }
   }
   else
   {
      pgmoneta_log_warn("do_decrypt_file: %s -> %s", wi->from, wi->to);
      pgmoneta_record_failure(wi->common.workers != NULL ? wi->common.workers->outcome : NULL, "AES decrypt failed: %s", wi->from);
   }

   free(wi);
}

void
pgmoneta_decrypt_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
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
      ec = MANAGEMENT_ERROR_DECRYPT_NOFILE;
      pgmoneta_log_error("Decrypt: No file for %s", from);
      goto error;
   }

   to = malloc(strlen(from) - 3);
   if (to == NULL)
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("Decrypt: Allocation error");
      goto error;
   }

   memset(to, 0, strlen(from) - 3);
   memcpy(to, from, strlen(from) - 4);

   if (encrypt_file(from, to, 0))
   {
      ec = MANAGEMENT_ERROR_DECRYPT_ERROR;
      pgmoneta_log_error("Decrypt: Error decrypting %s", from);
      goto error;
   }

   if (pgmoneta_exists(from))
   {
      pgmoneta_delete_file(from, NULL);
   }
   else
   {
      pgmoneta_log_debug("%s doesn't exists", from);
   }

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      pgmoneta_log_error("Decrypt: Allocation error");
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
      ec = MANAGEMENT_ERROR_DECRYPT_NETWORK;
      pgmoneta_log_error("Decrypt: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("Decrypt: %s (Elapsed: %s)", from, elapsed);

   free(to);
   free(elapsed);

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_DECRYPT_ERROR, en != NULL ? en : NAME,
                                      compression, encryption, payload);

   free(to);
   free(elapsed);

   exit(1);
}

int
pgmoneta_encrypt(char* plaintext, char* password, size_t password_length, char** ciphertext, int* ciphertext_length, int mode)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[PBKDF2_SALT_LENGTH];
   char* encrypted = NULL;
   int encrypted_length = 0;
   char* output = NULL;
   int ret = 1;

   const EVP_CIPHER* (*cipher_fp)(void) = NULL;

   memset(&key, 0, sizeof(key));
   memset(&iv, 0, sizeof(iv));

   /* Generate a cryptographically random salt */
   if (!RAND_bytes(salt, PBKDF2_SALT_LENGTH))
   {
      goto cleanup;
   }

   if (derive_key_iv(password, password_length, salt, key, NULL, mode) != 0)
   {
      goto cleanup;
   }

   cipher_fp = get_cipher(mode);
   if (cipher_fp == NULL)
   {
      goto cleanup;
   }

   if (!RAND_bytes(iv, AES_GCM_IV_LENGTH))
   {
      goto cleanup;
   }

   if (aes_encrypt(plaintext, key, iv, &encrypted, &encrypted_length, mode))
   {
      goto cleanup;
   }

   /* Prepend salt and IV to ciphertext: [salt][iv][encrypted] */
   output = malloc(PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + encrypted_length);
   if (output == NULL)
   {
      goto cleanup;
   }

   memcpy(output, salt, PBKDF2_SALT_LENGTH);
   memcpy(output + PBKDF2_SALT_LENGTH, iv, AES_GCM_IV_LENGTH);
   memcpy(output + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH, encrypted, encrypted_length);

   *ciphertext = output;
   *ciphertext_length = PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + encrypted_length;

   ret = 0;

cleanup:
   free(encrypted);

   /* Wipe key material from stack */
   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(salt, sizeof(salt));

   return ret;
}

int
pgmoneta_decrypt(char* ciphertext, int ciphertext_length, char* password, size_t password_length, char** plaintext, int mode)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[PBKDF2_SALT_LENGTH];
   int ret = 1;
   const EVP_CIPHER* (*cipher_fp)(void) = get_cipher(mode);

   if (cipher_fp == NULL)
   {
      return 1;
   }

   /* The ciphertext must be at least salt_length + AES_GCM_IV_LENGTHgth + 1 byte */
   if (ciphertext_length <= PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH)
   {
      return 1;
   }

   memset(&key, 0, sizeof(key));
   memset(&iv, 0, sizeof(iv));

   /* Extract salt from the first PBKDF2_SALT_LENGTH bytes */
   memcpy(salt, ciphertext, PBKDF2_SALT_LENGTH);

   /* Extract IV */
   memcpy(iv, ciphertext + PBKDF2_SALT_LENGTH, AES_GCM_IV_LENGTH);

   if (derive_key_iv(password, password_length, salt, key, NULL, mode) != 0)
   {
      goto cleanup;
   }

   ret = aes_decrypt(ciphertext + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH,
                     ciphertext_length - PBKDF2_SALT_LENGTH - AES_GCM_IV_LENGTH,
                     key, iv, plaintext, mode);

cleanup:
   /* Wipe key material from stack */
   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(salt, sizeof(salt));

   return ret;
}

void
pgmoneta_clear_aes_cache(void)
{
   pgmoneta_cleanse(master_key_cache, sizeof(master_key_cache));
   pgmoneta_cleanse(cached_password_hash, sizeof(cached_password_hash));
   password_hash_cached = false;
   master_key_cached = false;
   pgmoneta_cleanse(master_salt_cache, sizeof(master_salt_cache));
   master_salt_cached = false;

   pgmoneta_clear_security_cache();
}

void
pgmoneta_set_master_salt(unsigned char* salt)
{
   if (salt == NULL)
   {
      pgmoneta_cleanse(master_salt_cache, sizeof(master_salt_cache));
      master_salt_cached = false;
      return;
   }
   memcpy(master_salt_cache, salt, PBKDF2_SALT_LENGTH);
   master_salt_cached = true;
}

/* [private] */
static int
derive_key_iv(char* password, size_t password_length, unsigned char* salt, unsigned char* key, unsigned char* iv, int mode)
{
   unsigned char ms[PBKDF2_SALT_LENGTH];
   int key_length;
   int iv_length;
   unsigned char derived[EVP_MAX_KEY_LENGTH + EVP_MAX_IV_LENGTH];
   int ret = 1;

   if (master_salt_cached)
   {
      memcpy(ms, master_salt_cache, PBKDF2_SALT_LENGTH);
   }
   else
   {
      pgmoneta_log_error("derive_key_iv: Master salt not initialized. Please run 'pgmoneta-admin user master-key' to generate a secure master key file.");
      return 1;
   }

   unsigned char current_password_hash[EVP_MAX_MD_SIZE];
   unsigned int hash_len = 0;

   key_length = get_key_length(mode);
   if (key_length == 0)
   {
      goto cleanup;
   }

   if (password_length > MAX_PASSWORD_LENGTH)
   {
      pgmoneta_log_error("derive_key_iv: password length exceeds maximum allowed length");
      goto cleanup;
   }

   /* Calculate SHA-256 hash of the input password for cache validation */
   if (!EVP_Digest(password, password_length, current_password_hash, &hash_len, EVP_sha256(), NULL))
   {
      pgmoneta_log_error("Failed to calculate password hash");
      goto cleanup;
   }

   /* Step 1: Ensure Master Key is derived and cached */
   if (!master_key_cached || !password_hash_cached || memcmp(current_password_hash, cached_password_hash, hash_len) != 0)
   {
      if (!PKCS5_PBKDF2_HMAC(password, password_length,
                             ms, PBKDF2_SALT_LENGTH,
                             PBKDF2_ITERATIONS,
                             EVP_sha256(),
                             EVP_MAX_KEY_LENGTH,
                             master_key_cache))
      {
         pgmoneta_log_error("Failed to derive Master Key");
         goto cleanup;
      }
      memcpy(cached_password_hash, current_password_hash, hash_len);
      password_hash_cached = true;
      master_key_cached = true;
   }

   /* Step 2: Use Master Key to derive File Key fast (1 iteration) */
   if (!PKCS5_PBKDF2_HMAC((char*)master_key_cache, EVP_MAX_KEY_LENGTH,
                          salt, PBKDF2_SALT_LENGTH,
                          1,
                          EVP_sha256(),
                          EVP_MAX_KEY_LENGTH + EVP_MAX_IV_LENGTH,
                          derived))
   {
      pgmoneta_log_error("Failed to derive File Key");
      goto cleanup;
   }

   if (key != NULL)
   {
      memcpy(key, derived, key_length);
   }
   if (iv != NULL)
   {
      iv_length = EVP_CIPHER_iv_length(get_cipher(mode)());
      memcpy(iv, derived + key_length, iv_length);
   }

   ret = 0;

cleanup:
   /* Wipe sensitive derived material */
   pgmoneta_cleanse(derived, sizeof(derived));
   pgmoneta_cleanse(current_password_hash, sizeof(current_password_hash));

   return ret;
}

/* [private] */
static int
aes_encrypt(char* plaintext, unsigned char* key, unsigned char* iv, char** ciphertext, int* ciphertext_length, int mode)
{
   EVP_CIPHER_CTX* ctx = NULL;
   int length;
   size_t size;
   unsigned char* ct = NULL;
   int ct_length = 0;
   const EVP_CIPHER* (*cipher_fp)(void) = get_cipher(mode);

   if (cipher_fp == NULL)
   {
      goto error;
   }

   if (!(ctx = EVP_CIPHER_CTX_new()))
   {
      goto error;
   }

   if (!EVP_EncryptInit_ex(ctx, cipher_fp(), NULL, key, iv))
   {
      goto error;
   }

   size = strlen(plaintext) + GCM_TAG_LENGTH + EVP_CIPHER_block_size(cipher_fp());
   ct = malloc(size);

   if (ct == NULL)
   {
      goto error;
   }

   memset(ct, 0, size);

   if (!EVP_EncryptUpdate(ctx,
                          ct, &length,
                          (unsigned char*)plaintext, strlen((char*)plaintext)))
   {
      goto error;
   }

   ct_length = length;

   if (!EVP_EncryptFinal_ex(ctx, ct + length, &length))
   {
      goto error;
   }

   ct_length += length;

   if (!EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG_LENGTH, ct + ct_length))
   {
      goto error;
   }
   ct_length += GCM_TAG_LENGTH;

   EVP_CIPHER_CTX_free(ctx);

   *ciphertext = (char*)ct;
   *ciphertext_length = ct_length;

   return 0;

error:
   if (ctx)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   if (ct != NULL)
   {
      pgmoneta_cleanse(ct, size);
      free(ct);
   }

   return 1;
}

/* [private] */
static int
aes_decrypt(char* ciphertext, int ciphertext_length, unsigned char* key, unsigned char* iv, char** plaintext, int mode)
{
   EVP_CIPHER_CTX* ctx = NULL;
   int plaintext_length;
   int length;
   size_t size;
   char* pt = NULL;
   const EVP_CIPHER* (*cipher_fp)(void) = get_cipher(mode);

   if (cipher_fp == NULL)
   {
      return 1;
   }

   if (ciphertext_length < GCM_TAG_LENGTH)
   {
      return 1;
   }

   if (!(ctx = EVP_CIPHER_CTX_new()))
   {
      goto error;
   }

   if (!EVP_DecryptInit_ex(ctx, cipher_fp(), NULL, key, iv))
   {
      goto error;
   }

   size = ciphertext_length + EVP_CIPHER_block_size(cipher_fp());
   pt = malloc(size);

   if (pt == NULL)
   {
      goto error;
   }

   memset(pt, 0, size);

   if (!EVP_DecryptUpdate(ctx,
                          (unsigned char*)pt, &length,
                          (unsigned char*)ciphertext, ciphertext_length - GCM_TAG_LENGTH))
   {
      goto error;
   }

   plaintext_length = length;

   if (!EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG_LENGTH, ciphertext + ciphertext_length - GCM_TAG_LENGTH))
   {
      goto error;
   }

   if (!EVP_DecryptFinal_ex(ctx, (unsigned char*)pt + length, &length))
   {
      goto error;
   }

   plaintext_length += length;

   EVP_CIPHER_CTX_free(ctx);

   pt[plaintext_length] = 0;
   *plaintext = pt;

   return 0;

error:
   if (ctx)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   if (pt != NULL)
   {
      pgmoneta_cleanse(pt, size);
      free(pt);
   }

   return 1;
}

static const EVP_CIPHER* (*get_cipher(int mode))(void)
{
   if (mode == ENCRYPTION_AES_256_GCM)
   {
      return &EVP_aes_256_gcm;
   }
   if (mode == ENCRYPTION_AES_192_GCM)
   {
      return &EVP_aes_192_gcm;
   }
   if (mode == ENCRYPTION_AES_128_GCM)
   {
      return &EVP_aes_128_gcm;
   }
   return NULL;
}

/* enc: 1 for encrypt, 0 for decrypt */
static int
encrypt_file(char* from, char* to, int enc)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   return crypt_file_with_mode(from, to, enc, enc == 1 ? config->common.encryption : ENCRYPTION_NONE);
}

static int
crypt_file_with_mode(char* from, char* to, int enc, int mode)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[PBKDF2_SALT_LENGTH];
   unsigned char tag[GCM_TAG_LENGTH];
   char* master_key = NULL;
   EVP_CIPHER_CTX* ctx = NULL;
   const EVP_CIPHER* (*cipher_fp)(void) = NULL;
   int cipher_block_size = 0;
   int inbuf_size = 0;
   int outbuf_size = 0;
   FILE* in = NULL;
   FILE* out = NULL;
   int inl = 0;
   int outl = 0;
   int f_len = 0;
   int ret = 1;
   char* tmp_to = NULL;

   unsigned char* inbuf = NULL;
   unsigned char* outbuf = NULL;
   long remaining = 0;
   unsigned char format_byte = 0;

   if (enc == 1 && mode == ENCRYPTION_NONE)
   {
      pgmoneta_log_error("encrypt_file: encryption mode is none");
      goto error;
   }

   if (enc != 1)
   {
      /* The mode comes from the file, not from the configuration */
      in = fopen(from, "rb");
      if (in == NULL)
      {
         pgmoneta_log_error("fopen: Could not open %s", from);
         goto error;
      }

      if (fread(&format_byte, 1, 1, in) != 1)
      {
         pgmoneta_log_error("fread: failed to read the format byte from %s", from);
         goto error;
      }

      if (pgmoneta_encryption_mode_from_format(format_byte, &mode))
      {
         pgmoneta_log_error("encrypt_file: %s was not encrypted in a supported format", from);
         goto error;
      }
   }

   cipher_fp = get_cipher(mode);
   if (cipher_fp == NULL)
   {
      pgmoneta_log_error("encrypt_file: unsupported encryption mode: %d", mode);
      goto error;
   }
   cipher_block_size = EVP_CIPHER_block_size(cipher_fp());
   inbuf_size = ENC_BUF_SIZE;
   outbuf_size = inbuf_size + cipher_block_size - 1;
   inbuf = malloc(inbuf_size);
   outbuf = malloc(outbuf_size);
   if (inbuf == NULL || outbuf == NULL)
   {
      goto error;
   }

   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;

   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      pgmoneta_log_error("pgmoneta_get_master_key: Invalid master key");
      goto error;
   }

   if (master_salt != NULL)
   {
      pgmoneta_set_master_salt(master_salt);
      free(master_salt);
   }
   memset(&key, 0, sizeof(key));
   memset(&iv, 0, sizeof(iv));

   if (enc == 1)
   {
      /* Encryption: generate a random salt */
      if (!RAND_bytes(salt, PBKDF2_SALT_LENGTH))
      {
         pgmoneta_log_error("RAND_bytes: Failed to generate salt");
         goto error;
      }

      if (derive_key_iv(master_key, master_key_length, salt, key, NULL, mode) != 0)
      {
         pgmoneta_log_error("derive_key_iv: Failed to derive key");
         goto error;
      }

      if (!RAND_bytes(iv, AES_GCM_IV_LENGTH))
      {
         pgmoneta_log_error("RAND_bytes: Failed to generate unique IV");
         goto error;
      }
   }
   else
   {
      if (fread(salt, 1, PBKDF2_SALT_LENGTH, in) != PBKDF2_SALT_LENGTH)
      {
         pgmoneta_log_error("fread: failed to read salt from %s", from);
         goto error;
      }

      if (fread(iv, 1, AES_GCM_IV_LENGTH, in) != AES_GCM_IV_LENGTH)
      {
         pgmoneta_log_error("fread: failed to read IV from %s", from);
         goto error;
      }

      long file_size;
      long header_size = ENCRYPTION_HEADER_LENGTH;

      if (fseek(in, 0L, SEEK_END) != 0)
      {
         pgmoneta_log_error("fseek: failed to seek to end of %s", from);
         goto error;
      }

      file_size = ftell(in);
      if (file_size < 0)
      {
         pgmoneta_log_error("ftell: failed to determine file size for %s", from);
         goto error;
      }

      if (file_size < header_size + GCM_TAG_LENGTH)
      {
         pgmoneta_log_error("Invalid encrypted file size for %s", from);
         goto error;
      }

      remaining = file_size - header_size - GCM_TAG_LENGTH;

      /* Seek to the end to read the GCM tag */
      if (fseek(in, -((long)GCM_TAG_LENGTH), SEEK_END) != 0)
      {
         pgmoneta_log_error("fseek: failed to find GCM tag in %s", from);
         goto error;
      }
      if (fread(tag, 1, GCM_TAG_LENGTH, in) != (size_t)GCM_TAG_LENGTH)
      {
         pgmoneta_log_error("fread: failed to read GCM tag from %s", from);
         goto error;
      }
      /* Seek back to data start (after the format byte, salt and IV) */
      if (fseek(in, header_size, SEEK_SET) != 0)
      {
         pgmoneta_log_error("fseek: failed to return to data in %s", from);
         goto error;
      }

      if (derive_key_iv(master_key, master_key_length, salt, key, NULL, mode) != 0)
      {
         pgmoneta_log_error("derive_key_iv: Failed to derive key");
         goto error;
      }
   }

   if (!(ctx = EVP_CIPHER_CTX_new()))
   {
      pgmoneta_log_error("EVP_CIPHER_CTX_new: Failed to get context");
      goto error;
   }

   if (enc == 1)
   {
      in = fopen(from, "rb");
      if (in == NULL)
      {
         pgmoneta_log_error("fopen: Could not open %s", from);
         goto error;
      }
   }

   if (pgmoneta_exists(to))
   {
      pgmoneta_log_error("encrypt_file: destination file %s already exists", to);
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &out))
   {
      pgmoneta_log_error("pgmoneta_fopen_secure: Could not open %s", tmp_to);
      goto error;
   }

   if (enc == 1)
   {
      /* Prepend the format byte, salt and IV to the output file */
      format_byte = pgmoneta_encryption_format_byte(mode);
      if (fwrite(&format_byte, 1, 1, out) != 1)
      {
         pgmoneta_log_error("fwrite: failed to write the format byte");
         goto error;
      }
      if (fwrite(salt, 1, PBKDF2_SALT_LENGTH, out) != PBKDF2_SALT_LENGTH)
      {
         pgmoneta_log_error("fwrite: failed to write salt");
         goto error;
      }
      if (fwrite(iv, 1, AES_GCM_IV_LENGTH, out) != AES_GCM_IV_LENGTH)
      {
         pgmoneta_log_error("fwrite: failed to write IV");
         goto error;
      }
   }

   if (EVP_CipherInit_ex(ctx, cipher_fp(), NULL, key, iv, enc) == 0)
   {
      pgmoneta_log_error("EVP_CipherInit_ex: Failed to initialize context");
      goto error;
   }

   if (!enc)
   {
      if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG_LENGTH, tag) == 0)
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: failed to set GCM tag");
         goto error;
      }
   }

   while ((inl = fread(inbuf, sizeof(char), (!enc && remaining < inbuf_size) ? remaining : inbuf_size, in)) > 0)
   {
      if (EVP_CipherUpdate(ctx, outbuf, &outl, inbuf, inl) == 0)
      {
         pgmoneta_log_error("EVP_CipherUpdate: failed to process block");
         goto error;
      }
      if (fwrite(outbuf, sizeof(char), outl, out) != (size_t)outl)
      {
         pgmoneta_log_error("fwrite: failed to write cipher");
         goto error;
      }

      if (!enc)
      {
         remaining -= inl;
         if (remaining == 0)
         {
            break;
         }
      }
   }

   if (ferror(in))
   {
      pgmoneta_log_error("fread: error reading from file: %s", from);
      goto error;
   }

   if (EVP_CipherFinal_ex(ctx, outbuf, &f_len) == 0)
   {
      pgmoneta_log_error("EVP_CipherFinal_ex: failed to process final cipher block");
      goto error;
   }

   if (f_len)
   {
      if (fwrite(outbuf, sizeof(char), f_len, out) != (size_t)f_len)
      {
         pgmoneta_log_error("fwrite: failed to write final block");
         goto error;
      }
   }

   if (enc)
   {
      if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG_LENGTH, tag) == 0)
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: failed to get GCM tag");
         goto error;
      }
      if (fwrite(tag, sizeof(char), GCM_TAG_LENGTH, out) != (size_t)GCM_TAG_LENGTH)
      {
         pgmoneta_log_error("fwrite: failed to write GCM tag at the end");
         goto error;
      }
   }

   ret = 0;

cleanup:
   if (ctx)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   /* Wipe key material from stack */
   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(salt, sizeof(salt));
   pgmoneta_cleanse(tag, sizeof(tag));

   if (master_key != NULL)
   {
      pgmoneta_cleanse(master_key, master_key_length);
      free(master_key);
   }

   if (in != NULL)
   {
      fclose(in);
   }

   if (out != NULL)
   {
      /* fclose() writes the last buffer, so a full disk can show up only here */
      if (fclose(out) != 0 && ret == 0)
      {
         pgmoneta_log_error("encrypt_file: could not write %s: %s", tmp_to, strerror(errno));
         ret = 1;
      }
      out = NULL;
   }

   if (ret == 0)
   {
      pgmoneta_permission(tmp_to, 6, 0, 0);
      if (pgmoneta_move_file(tmp_to, to))
      {
         ret = 1;
      }
   }
   else
   {
      pgmoneta_delete_file(tmp_to, NULL);
   }

   free(tmp_to);
   if (inbuf != NULL)
   {
      pgmoneta_cleanse(inbuf, inbuf_size);
      free(inbuf);
   }
   if (outbuf != NULL)
   {
      pgmoneta_cleanse(outbuf, outbuf_size);
      free(outbuf);
   }

   return ret;

error:
   goto cleanup;
}

int
pgmoneta_encrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** enc_buffer, size_t* enc_size, int mode)
{
   return encrypt_decrypt_buffer(origin_buffer, origin_size, enc_buffer, enc_size, 1, mode);
}

int
pgmoneta_decrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** dec_buffer, size_t* dec_size, int mode)
{
   return encrypt_decrypt_buffer(origin_buffer, origin_size, dec_buffer, dec_size, 0, mode);
}

static int
encrypt_decrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** res_buffer, size_t* res_size, int enc, int mode)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[PBKDF2_SALT_LENGTH];
   unsigned char tag[GCM_TAG_LENGTH];
   char* master_key = NULL;
   EVP_CIPHER_CTX* ctx = NULL;
   const EVP_CIPHER* (*cipher_fp)(void) = NULL;
   size_t cipher_block_size = 0;
   size_t outbuf_size = 0;
   size_t outl = 0;
   size_t f_len = 0;
   int outl_int = 0;
   int f_len_int = 0;

   unsigned char* actual_input = NULL;
   size_t actual_input_size = 0;

   int ret = 1;

   *res_buffer = NULL;

   cipher_fp = get_cipher_buffer(mode);
   if (cipher_fp == NULL)
   {
      pgmoneta_log_error("Invalid encryption method specified");
      goto error;
   }

   cipher_block_size = EVP_CIPHER_block_size(cipher_fp());

   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;

   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      pgmoneta_log_error("pgmoneta_get_master_key: Invalid master key");
      goto error;
   }

   if (master_salt != NULL)
   {
      pgmoneta_set_master_salt(master_salt);
      free(master_salt);
   }

   memset(&key, 0, sizeof(key));
   memset(&iv, 0, sizeof(iv));
   memset(&tag, 0, sizeof(tag));

   if (enc == 1)
   {
      /* Encryption: generate a random salt */
      if (!RAND_bytes(salt, PBKDF2_SALT_LENGTH))
      {
         pgmoneta_log_error("RAND_bytes: Failed to generate salt");
         goto error;
      }

      if (derive_key_iv(master_key, master_key_length, salt, key, NULL, mode) != 0)
      {
         pgmoneta_log_error("derive_key_iv: Failed to derive key");
         goto error;
      }

      if (!RAND_bytes(iv, AES_GCM_IV_LENGTH))
      {
         pgmoneta_log_error("RAND_bytes: Failed to generate unique IV");
         goto error;
      }

      /* Output buffer: salt (16) + iv field (12) + encrypted data + padding + tag (16) */
      outbuf_size = PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH;
      if (origin_size > SIZE_MAX - outbuf_size - cipher_block_size - GCM_TAG_LENGTH)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Size overflow computing output buffer");
         goto error;
      }
      outbuf_size += origin_size + cipher_block_size + GCM_TAG_LENGTH;

      if (outbuf_size > SIZE_MAX - 1)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Size overflow computing output buffer (+1)");
         goto error;
      }
      *res_buffer = (unsigned char*)malloc(outbuf_size + 1);
      if (*res_buffer == NULL)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Allocation failure");
         goto error;
      }

      /* Prepend salt and iv */
      memcpy(*res_buffer, salt, PBKDF2_SALT_LENGTH);
      memcpy(*res_buffer + PBKDF2_SALT_LENGTH, iv, AES_GCM_IV_LENGTH);

      if (!(ctx = EVP_CIPHER_CTX_new()))
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_new: Failed to create context");
         goto error;
      }

      if (EVP_CipherInit_ex(ctx, cipher_fp(), NULL, key, iv, enc) == 0)
      {
         pgmoneta_log_error("EVP_CipherInit_ex: Failed to initialize cipher context");
         goto error;
      }

      if (origin_size > INT_MAX)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Input size exceeds INT_MAX");
         goto error;
      }

      if (EVP_CipherUpdate(ctx, *res_buffer + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH, &outl_int, origin_buffer, (int)origin_size) == 0)
      {
         pgmoneta_log_error("EVP_CipherUpdate: Failed to process data");
         goto error;
      }

      outl = (size_t)outl_int;
      *res_size = PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + outl;

      if (EVP_CipherFinal_ex(ctx, *res_buffer + *res_size, &f_len_int) == 0)
      {
         pgmoneta_log_error("EVP_CipherFinal_ex: Failed to finalize operation");
         goto error;
      }
      f_len = (size_t)f_len_int;
      *res_size += f_len;

      if (!EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG_LENGTH, tag))
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: Failed to get GCM tag");
         goto error;
      }
      /* Append tag to the end */
      memcpy(*res_buffer + *res_size, tag, GCM_TAG_LENGTH);
      *res_size += GCM_TAG_LENGTH;
   }
   else
   {
      /* Decryption: extract metadata from the first bytes */
      if (origin_size < (size_t)(PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH))
      {
         pgmoneta_log_error("encrypt_decrypt_buffer: Input too short for decryption");
         goto error;
      }

      memcpy(salt, origin_buffer, PBKDF2_SALT_LENGTH);
      memcpy(iv, origin_buffer + PBKDF2_SALT_LENGTH, AES_GCM_IV_LENGTH);

      /* Read tag from the end of the buffer */
      memcpy(tag, origin_buffer + origin_size - GCM_TAG_LENGTH, GCM_TAG_LENGTH);
      actual_input_size = origin_size - (PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH);

      actual_input = origin_buffer + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH;

      if (derive_key_iv(master_key, master_key_length, salt, key, NULL, mode) != 0)
      {
         pgmoneta_log_error("derive_key_iv: Failed to derive key");
         goto error;
      }

      if (actual_input_size > SIZE_MAX - cipher_block_size)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Size overflow computing output buffer (decrypt)");
         goto error;
      }
      outbuf_size = actual_input_size + cipher_block_size;

      if (outbuf_size > SIZE_MAX - 1)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Size overflow computing output buffer (+1)");
         goto error;
      }
      *res_buffer = (unsigned char*)malloc(outbuf_size + 1);
      if (*res_buffer == NULL)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Allocation failure");
         goto error;
      }

      if (!(ctx = EVP_CIPHER_CTX_new()))
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_new: Failed to create context");
         goto error;
      }

      if (EVP_CipherInit_ex(ctx, cipher_fp(), NULL, key, iv, enc) == 0)
      {
         pgmoneta_log_error("EVP_CipherInit_ex: Failed to initialize cipher context");
         goto error;
      }

      if (!EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG_LENGTH, tag))
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: Failed to set GCM tag");
         goto error;
      }

      if (actual_input_size > INT_MAX)
      {
         pgmoneta_log_error("pgmoneta_encrypt_decrypt_buffer: Input size exceeds INT_MAX");
         goto error;
      }

      if (EVP_CipherUpdate(ctx, *res_buffer, &outl_int, actual_input, (int)actual_input_size) == 0)
      {
         pgmoneta_log_error("EVP_CipherUpdate: Failed to process data (size: %zu)", actual_input_size);
         goto error;
      }

      outl = (size_t)outl_int;
      *res_size = outl;

      if (EVP_CipherFinal_ex(ctx, *res_buffer + outl, &f_len_int) == 0)
      {
         pgmoneta_log_error("EVP_CipherFinal_ex: Failed to finalize operation (size: %zu, outl: %zu)", actual_input_size, outl);
         goto error;
      }

      f_len = (size_t)f_len_int;

      *res_size += f_len;
      (*res_buffer)[*res_size] = '\0';
   }

   ret = 0;

cleanup:
   if (ctx)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   /* Wipe material from stack */
   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(salt, sizeof(salt));
   pgmoneta_cleanse(tag, sizeof(tag));

   if (master_key != NULL)
   {
      pgmoneta_cleanse(master_key, master_key_length);
      free(master_key);
   }

   if (ret != 0 && *res_buffer != NULL)
   {
      pgmoneta_cleanse(*res_buffer, outbuf_size);
      free(*res_buffer);
      *res_buffer = NULL;
   }

   return ret;

error:
   goto cleanup;
}

static const EVP_CIPHER* (*get_cipher_buffer(int mode))(void)
{
   if (mode == ENCRYPTION_AES_256_GCM)
   {
      return &EVP_aes_256_gcm;
   }
   if (mode == ENCRYPTION_AES_192_GCM)
   {
      return &EVP_aes_192_gcm;
   }
   if (mode == ENCRYPTION_AES_128_GCM)
   {
      return &EVP_aes_128_gcm;
   }
   return NULL;
}

static int
create_aes_encryptor(int mode, struct encryptor** encryptor)
{
   struct aes_encryptor* ae = NULL;

   ae = (struct aes_encryptor*)malloc(sizeof(struct aes_encryptor));
   if (ae == NULL)
   {
      return 1;
   }
   memset(ae, 0, sizeof(struct aes_encryptor));

   ae->super.close = aes_encryptor_close;
   ae->super.decrypt = aes_encryptor_decrypt;
   ae->super.encrypt = aes_encryptor_encrypt;
   ae->super.reset = aes_encryptor_reset;
   ae->cipher_fp = get_cipher(mode);
   if (ae->cipher_fp == NULL)
   {
      free(ae);
      return 1;
   }
   ae->cipher_block_size = EVP_CIPHER_block_size(ae->cipher_fp());
   ae->mode = mode;

   *encryptor = (struct encryptor*)ae;

   return 0;
}

static int
create_noop_encryptor(struct encryptor** encryptor)
{
   struct noop_encryptor* ne = NULL;

   ne = (struct noop_encryptor*)malloc(sizeof(struct noop_encryptor));
   if (ne == NULL)
   {
      pgmoneta_log_error("create_noop_encryptor: failed to allocate memory");
      return 1;
   }

   memset(ne, 0, sizeof(struct noop_encryptor));
   ne->super.close = noop_encryptor_close;
   ne->super.encrypt = noop_encryptor_encrypt;
   ne->super.decrypt = noop_encryptor_decrypt;
   ne->super.reset = noop_encryptor_reset;

   *encryptor = (struct encryptor*)ne;
   return 0;
}

static void
aes_encryptor_reset(struct encryptor* encryptor)
{
   struct aes_encryptor* this = (struct aes_encryptor*)encryptor;
   if (this == NULL)
   {
      return;
   }
   if (this->ctx)
   {
      EVP_CIPHER_CTX_free(this->ctx);
      this->ctx = NULL;
   }
   this->tag_buffer_size = 0;
   memset(this->tag_buffer, 0, sizeof(this->tag_buffer));
}

static void
noop_encryptor_reset(struct encryptor* encryptor)
{
   (void)encryptor;
}

static void
aes_encryptor_close(struct encryptor* encryptor)
{
   struct aes_encryptor* this = (struct aes_encryptor*)encryptor;

   if (this == NULL)
   {
      return;
   }

   if (this->ctx)
   {
      EVP_CIPHER_CTX_free(this->ctx);
      this->ctx = NULL;
   }

   if (this->out_buf != NULL)
   {
      pgmoneta_cleanse(this->out_buf, this->out_capacity);
      free(this->out_buf);
      this->out_buf = NULL;
   }
   this->out_capacity = 0;

   pgmoneta_cleanse(this->key, sizeof(this->key));
   pgmoneta_cleanse(this->iv, sizeof(this->iv));
   pgmoneta_cleanse(this->salt, sizeof(this->salt));
   pgmoneta_cleanse(this->tag_buffer, sizeof(this->tag_buffer));
}

static int
aes_encryptor_encrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size)
{
   return aes_encryptor_process(encryptor, in_buf, in_size, last_chunk, 1, out_buf, out_size);
}

static int
aes_encryptor_decrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size)
{
   return aes_encryptor_process(encryptor, in_buf, in_size, last_chunk, 0, out_buf, out_size);
}

static int
aes_encryptor_process(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, int enc, void** out_buf, size_t* out_size)
{
   struct aes_encryptor* this = (struct aes_encryptor*)encryptor;
   size_t required = 0;
   int size = 0;
   int final_size = 0;
   bool write_header = false;
   int offset = 0;

   unsigned char tag[GCM_TAG_LENGTH];
   char* master_key = NULL;
   size_t master_key_length = 0;

   if (this == NULL || (in_buf == NULL && in_size > 0))
   {
      goto error;
   }

   if (in_size == 0 && !last_chunk)
   {
      return 0;
   }

   *out_buf = NULL;
   *out_size = 0;

   if (this->ctx == NULL)
   {
      unsigned char* master_salt = NULL;
      size_t master_salt_length = 0;

      if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
      {
         pgmoneta_log_error("pgmoneta_get_master_key: Invalid master key");
         goto error;
      }

      if (master_salt != NULL)
      {
         pgmoneta_set_master_salt(master_salt);
         free(master_salt);
      }

      if (enc == 1)
      {
         if (!this->key_derived)
         {
            if (!RAND_bytes(this->salt, PBKDF2_SALT_LENGTH))
            {
               pgmoneta_log_error("RAND_bytes: Failed to generate salt");
               goto error;
            }
            if (derive_key_iv(master_key, master_key_length, this->salt, this->key, NULL, this->mode) != 0)
            {
               pgmoneta_log_error("derive_key_iv: Failed to derive master key");
               goto error;
            }
            this->key_derived = true;
         }

         if (!RAND_bytes(this->iv, AES_GCM_IV_LENGTH))
         {
            pgmoneta_log_error("RAND_bytes: Failed to generate unique IV");
            goto error;
         }

         write_header = true;
      }
      else
      {
         size_t header_len = ENCRYPTION_HEADER_LENGTH;
         int mode = ENCRYPTION_NONE;

         if (in_size < header_len)
         {
            pgmoneta_log_error("Unable to load the encryption header");
            goto error;
         }

         /* The mode comes from the stream, not from the configuration */
         if (pgmoneta_encryption_mode_from_format(*(unsigned char*)in_buf, &mode))
         {
            goto error;
         }

         if (mode != this->mode)
         {
            this->cipher_fp = get_cipher(mode);
            this->cipher_block_size = EVP_CIPHER_block_size(this->cipher_fp());
            this->mode = mode;
            this->key_derived = false;
         }

         in_buf = (unsigned char*)in_buf + 1;
         in_size -= 1;

         /* Only re-derive the key if we haven't already, or if the stream salt changed somehow */
         if (!this->key_derived || memcmp(this->salt, in_buf, PBKDF2_SALT_LENGTH) != 0)
         {
            memcpy(this->salt, in_buf, PBKDF2_SALT_LENGTH);
            if (derive_key_iv(master_key, master_key_length, this->salt, this->key, NULL, this->mode) != 0)
            {
               pgmoneta_log_error("derive_key_iv: Failed to derive master key");
               goto error;
            }
            this->key_derived = true;
         }

         memcpy(this->iv, (unsigned char*)in_buf + PBKDF2_SALT_LENGTH, (size_t)AES_GCM_IV_LENGTH);
         in_buf = (unsigned char*)in_buf + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH;
         in_size -= (PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH);
      }

      if (!(this->ctx = EVP_CIPHER_CTX_new()))
      {
         pgmoneta_log_error("EVP_CIPHER_CTX_new: Failed to get context");
         goto error;
      }

      if (EVP_CipherInit_ex(this->ctx, this->cipher_fp(), NULL, this->key, this->iv, enc) == 0)
      {
         pgmoneta_log_error("EVP_CipherInit_ex: failed to initialize context");
         goto error;
      }
   }

   if (in_size > INT_MAX)
   {
      pgmoneta_log_error("aes_encryptor_process: input size exceeds INT_MAX");
      goto error;
   }

   required = in_size;

   if (required > SIZE_MAX - (size_t)this->cipher_block_size)
   {
      goto error;
   }
   required += (size_t)this->cipher_block_size;

   if (last_chunk)
   {
      if (required > SIZE_MAX - (size_t)this->cipher_block_size)
      {
         goto error;
      }
      required += (size_t)this->cipher_block_size;
      if (required > SIZE_MAX - (size_t)GCM_TAG_LENGTH)
      {
         goto error;
      }
      required += (size_t)GCM_TAG_LENGTH;
   }

   if (write_header)
   {
      if (required > SIZE_MAX - ENCRYPTION_HEADER_LENGTH)
      {
         goto error;
      }
      required += ENCRYPTION_HEADER_LENGTH;
   }

   if (ensure_capacity(&this->out_buf, &this->out_capacity, required))
   {
      pgmoneta_log_error("aes_encryptor_process: failed to ensure buffer capacity");
      goto error;
   }

   if (write_header)
   {
      this->out_buf[0] = pgmoneta_encryption_format_byte(this->mode);
      memcpy(this->out_buf + 1, this->salt, PBKDF2_SALT_LENGTH);
      memcpy(this->out_buf + 1 + PBKDF2_SALT_LENGTH, this->iv, (size_t)AES_GCM_IV_LENGTH);
      offset += ENCRYPTION_HEADER_LENGTH;
   }

   if (enc)
   {
      if (EVP_CipherUpdate(this->ctx, this->out_buf + offset, &size, in_buf, (int)in_size) == 0)
      {
         pgmoneta_log_error("EVP_CipherUpdate: failed to process block");
         goto error;
      }

      if (last_chunk)
      {
         if (EVP_CipherFinal_ex(this->ctx, this->out_buf + size + offset, &final_size) == 0)
         {
            pgmoneta_log_error("EVP_CipherFinal_ex: failed to process final cipher block");
            goto error;
         }
         size += final_size;

         if (EVP_CIPHER_CTX_ctrl(this->ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG_LENGTH, tag) == 0)
         {
            pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: failed to get GCM tag");
            goto error;
         }
         memcpy(this->out_buf + size + offset, tag, (size_t)GCM_TAG_LENGTH);
         size += GCM_TAG_LENGTH;
      }
   }
   else
   {
      /* Decryption sliding window for GCM tag */
      size_t total_in = this->tag_buffer_size + in_size;
      if (total_in <= (size_t)GCM_TAG_LENGTH)
      {
         /* All current input + what we had is still potentially just the tag */
         memcpy(this->tag_buffer + this->tag_buffer_size, in_buf, in_size);
         this->tag_buffer_size += in_size;
         size = 0;
      }
      else
      {
         /* We have more than GCM_TAG_LENGTH bytes. */
         size_t to_decrypt = total_in - (size_t)GCM_TAG_LENGTH;
         size_t from_tag_buf = (to_decrypt < this->tag_buffer_size) ? to_decrypt : this->tag_buffer_size;
         size_t from_in_buf = to_decrypt - from_tag_buf;
         int out_len;

         size = 0;
         /* Decrypt from tag_buffer */
         if (from_tag_buf > 0)
         {
            if (EVP_CipherUpdate(this->ctx, this->out_buf + offset, &out_len, this->tag_buffer, (int)from_tag_buf) == 0)
            {
               pgmoneta_log_error("EVP_CipherUpdate: failed to process tag_buffer block");
               goto error;
            }
            size += out_len;
         }

         /* Decrypt from in_buf */
         if (from_in_buf > 0)
         {
            if (EVP_CipherUpdate(this->ctx, this->out_buf + offset + size, &out_len, in_buf, (int)from_in_buf) == 0)
            {
               pgmoneta_log_error("EVP_CipherUpdate: failed to process in_buf block");
               goto error;
            }
            size += out_len;
         }

         /* Update tag_buffer to hold the last GCM_TAG_LENGTH bytes */
         if (in_size >= (size_t)GCM_TAG_LENGTH)
         {
            /* All new tag_buffer bytes come from the end of in_buf */
            memcpy(this->tag_buffer, (unsigned char*)in_buf + (in_size - GCM_TAG_LENGTH), (size_t)GCM_TAG_LENGTH);
         }
         else
         {
            /* New tag_buffer is a mix of old tag_buffer and in_buf */
            size_t keep_old = (size_t)GCM_TAG_LENGTH - in_size;
            memmove(this->tag_buffer, this->tag_buffer + (this->tag_buffer_size - keep_old), keep_old);
            memcpy(this->tag_buffer + keep_old, in_buf, in_size);
         }
         this->tag_buffer_size = (size_t)GCM_TAG_LENGTH;
      }

      if (last_chunk)
      {
         if (this->tag_buffer_size != (size_t)GCM_TAG_LENGTH)
         {
            pgmoneta_log_error("aes_encryptor_process: GCM tag missing or truncated");
            goto error;
         }
         if (EVP_CIPHER_CTX_ctrl(this->ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG_LENGTH, this->tag_buffer) == 0)
         {
            pgmoneta_log_error("EVP_CIPHER_CTX_ctrl: failed to set GCM tag");
            goto error;
         }

         if (EVP_CipherFinal_ex(this->ctx, this->out_buf + size + offset, &final_size) == 0)
         {
            pgmoneta_log_error("EVP_CipherFinal_ex: failed to process final cipher block");
            goto error;
         }
         size += final_size;
      }
   }

   *out_buf = (void*)this->out_buf;
   *out_size = (size_t)(size + offset);

   if (master_key != NULL)
   {
      pgmoneta_cleanse(master_key, master_key_length);
      free(master_key);
   }

   return 0;

error:

   if (master_key != NULL)
   {
      pgmoneta_cleanse(master_key, master_key_length);
      free(master_key);
   }
   if (out_buf != NULL)
   {
      *out_buf = NULL;
   }
   if (out_size != NULL)
   {
      *out_size = 0;
   }

   return 1;
}

static void
noop_encryptor_close(struct encryptor* encryptor)
{
   struct noop_encryptor* this = (struct noop_encryptor*)encryptor;

   if (this == NULL)
   {
      return;
   }

   free(this->out_buf);
   this->out_buf = NULL;
   this->out_capacity = 0;
}

static int
noop_encryptor_encrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size)
{
   struct noop_encryptor* this = (struct noop_encryptor*)encryptor;

   if (this == NULL || in_buf == NULL || in_size == 0)
   {
      goto error;
   }

   (void)last_chunk;

   if (ensure_capacity(&this->out_buf, &this->out_capacity, in_size))
   {
      pgmoneta_log_error("noop_encryptor_encrypt: failed to ensure buffer capacity");
      goto error;
   }

   memcpy(this->out_buf, in_buf, in_size);
   *out_buf = (void*)this->out_buf;
   *out_size = in_size;

   return 0;

error:

   if (out_buf != NULL)
   {
      *out_buf = NULL;
   }
   if (out_size != NULL)
   {
      *out_size = 0;
   }

   return 1;
}

static int
noop_encryptor_decrypt(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size)
{
   struct noop_encryptor* this = (struct noop_encryptor*)encryptor;

   if (this == NULL || (in_buf == NULL && in_size > 0))
   {
      goto error;
   }

   (void)last_chunk;

   /* an empty file streams no data */
   if (in_size == 0)
   {
      *out_buf = (void*)this->out_buf;
      *out_size = 0;
      return 0;
   }

   if (ensure_capacity(&this->out_buf, &this->out_capacity, in_size))
   {
      pgmoneta_log_error("noop_encryptor_decrypt: failed to ensure buffer capacity");
      goto error;
   }

   memcpy(this->out_buf, in_buf, in_size);
   *out_buf = (void*)this->out_buf;
   *out_size = in_size;

   return 0;

error:

   if (out_buf != NULL)
   {
      *out_buf = NULL;
   }
   if (out_size != NULL)
   {
      *out_size = 0;
   }

   return 1;
}

static int
get_key_length(int mode)
{
   switch (mode)
   {
      case ENCRYPTION_AES_128_GCM:
         return 16;
      case ENCRYPTION_AES_192_GCM:
         return 24;
      case ENCRYPTION_AES_256_GCM:
         return 32;
      default:
         return 0;
   }
}

bool
pgmoneta_is_encrypted(char* file_path)
{
   if (pgmoneta_ends_with(file_path, ".aes"))
   {
      return true;
   }

   return false;
}

unsigned char
pgmoneta_encryption_format_byte(int mode)
{
   return (unsigned char)((ENCRYPTION_FORMAT_VERSION << 4) | (mode & 0x0F));
}

int
pgmoneta_encryption_mode_from_format(unsigned char format_byte, int* mode)
{
   int version = format_byte >> 4;
   int m = format_byte & 0x0F;

   if (version != ENCRYPTION_FORMAT_VERSION || get_cipher(m) == NULL)
   {
      pgmoneta_log_error("Unsupported encryption format: 0x%02x", format_byte);
      return 1;
   }

   *mode = m;

   return 0;
}

static int
dispatch_aes_operation(int server, char* from, char* to, int enc, struct workers* workers)
{
   struct aes_operation_task* task = NULL;

   task = (struct aes_operation_task*)malloc(sizeof(struct aes_operation_task));
   if (task == NULL)
   {
      return 1;
   }

   memset(task, 0, sizeof(struct aes_operation_task));

   memcpy(task->from, from, strlen(from));
   memcpy(task->to, to, strlen(to));
   task->enc = enc;
   task->common.workers = workers;
   task->server = server;
   task->progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));

   if (workers != NULL)
   {
      if (pgmoneta_workers_outcome_ok(workers))
      {
         if (pgmoneta_workers_add(workers, do_aes_operation, (struct worker_common*)task))
         {
            free(task);
            return 1;
         }
      }
      else
      {
         do_aes_operation((struct worker_common*)task);
      }
   }
   else
   {
      do_aes_operation((struct worker_common*)task);
   }

   return 0;
}

static void
do_aes_operation(struct worker_common* wc)
{
   struct aes_operation_task* task = (struct aes_operation_task*)wc;
   int result;

   if (task->enc)
   {
      result = pgmoneta_encrypt_file(task->from, task->to, NULL);
   }
   else
   {
      result = pgmoneta_decrypt_file(task->from, task->to, NULL);
   }

   if (result != 0)
   {
      pgmoneta_record_failure(task->common.workers != NULL ? task->common.workers->outcome : NULL,
                              "AES %s failed: %s", task->enc ? "encrypt" : "decrypt", task->from);
   }

   if (task->progress_enabled)
   {
      pgmoneta_progress_increment(task->server, 1);
   }

   free(task);
}

/* pgBackRest migration support: AES-256-CBC in the OpenSSL `enc` envelope */
static const EVP_MD*
cbc_digest(char* digest)
{
   if (digest == NULL)
   {
      /* The `openssl enc` / pgBackRest default */
      return EVP_sha1();
   }

   return EVP_get_digestbyname(digest);
}

/* [private] */
static int
cbc_decrypt_stream(unsigned char* key, unsigned char* iv, FILE* in, FILE* out)
{
   EVP_CIPHER_CTX* ctx = NULL;
   unsigned char* inbuf = NULL;
   unsigned char* outbuf = NULL;
   int inbuf_size = ENC_BUF_SIZE;
   int outbuf_size = inbuf_size + EVP_CIPHER_block_size(EVP_aes_256_cbc());
   int inl = 0;
   int outl = 0;
   int f_len = 0;
   int ret = 1;

   inbuf = malloc(inbuf_size);
   outbuf = malloc(outbuf_size);
   if (inbuf == NULL || outbuf == NULL)
   {
      pgmoneta_log_error("cbc_decrypt_stream: allocation failure");
      goto error;
   }

   if (!(ctx = EVP_CIPHER_CTX_new()))
   {
      pgmoneta_log_error("cbc_decrypt_stream: failed to create context");
      goto error;
   }

   if (!EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv))
   {
      pgmoneta_log_error("cbc_decrypt_stream: failed to initialize context");
      goto error;
   }

   while ((inl = fread(inbuf, sizeof(char), inbuf_size, in)) > 0)
   {
      if (!EVP_DecryptUpdate(ctx, outbuf, &outl, inbuf, inl))
      {
         pgmoneta_log_error("cbc_decrypt_stream: failed to process block");
         goto error;
      }

      if (fwrite(outbuf, sizeof(char), outl, out) != (size_t)outl)
      {
         pgmoneta_log_error("cbc_decrypt_stream: failed to write block");
         goto error;
      }
   }

   if (ferror(in))
   {
      pgmoneta_log_error("cbc_decrypt_stream: error reading input");
      goto error;
   }

   if (!EVP_DecryptFinal_ex(ctx, outbuf, &f_len))
   {
      pgmoneta_log_error("cbc_decrypt_stream: failed to finalize (wrong passphrase or corrupt data)");
      goto error;
   }

   if (f_len > 0)
   {
      if (fwrite(outbuf, sizeof(char), f_len, out) != (size_t)f_len)
      {
         pgmoneta_log_error("cbc_decrypt_stream: failed to write final block");
         goto error;
      }
   }

   ret = 0;

error:

   if (ctx != NULL)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   if (inbuf != NULL)
   {
      pgmoneta_cleanse(inbuf, inbuf_size);
      free(inbuf);
   }

   if (outbuf != NULL)
   {
      pgmoneta_cleanse(outbuf, outbuf_size);
      free(outbuf);
   }

   return ret;
}

int
pgmoneta_cbc_derive_key_iv(char* digest, unsigned char* salt,
                           unsigned char* passphrase, size_t passphrase_length,
                           unsigned char* key, unsigned char* iv)
{
   const EVP_MD* md = cbc_digest(digest);

   if (md == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_derive_key_iv: unknown digest: %s", digest);
      return 1;
   }

   if (passphrase == NULL || key == NULL || iv == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_derive_key_iv: invalid arguments");
      return 1;
   }

   if (passphrase_length > INT_MAX)
   {
      pgmoneta_log_error("pgmoneta_cbc_derive_key_iv: passphrase too long");
      return 1;
   }

   /* One round, exactly as `openssl enc` and pgBackRest do */
   if (!EVP_BytesToKey(EVP_aes_256_cbc(), md, salt, passphrase, (int)passphrase_length, 1, key, iv))
   {
      pgmoneta_log_error("pgmoneta_cbc_derive_key_iv: EVP_BytesToKey failed");
      return 1;
   }

   return 0;
}

int
pgmoneta_cbc_decrypt_buffer(unsigned char* key, unsigned char* iv,
                            unsigned char* in, size_t in_size,
                            unsigned char** out, size_t* out_size)
{
   EVP_CIPHER_CTX* ctx = NULL;
   size_t buffer_size = 0;
   int length = 0;
   int final_length = 0;
   unsigned char* buffer = NULL;

   if (key == NULL || iv == NULL || in == NULL || out == NULL || out_size == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: invalid arguments");
      goto error;
   }

   *out = NULL;
   *out_size = 0;

   if (in_size == 0 || in_size > INT_MAX)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: invalid input size: %zu", in_size);
      goto error;
   }

   buffer_size = in_size + (size_t)EVP_CIPHER_block_size(EVP_aes_256_cbc());
   buffer = malloc(buffer_size);
   if (buffer == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: allocation failure");
      goto error;
   }

   if (!(ctx = EVP_CIPHER_CTX_new()))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: failed to create context");
      goto error;
   }

   if (!EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: failed to initialize context");
      goto error;
   }

   if (!EVP_DecryptUpdate(ctx, buffer, &length, in, (int)in_size))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: failed to process data");
      goto error;
   }

   if (!EVP_DecryptFinal_ex(ctx, buffer + length, &final_length))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_buffer: failed to finalize (wrong passphrase or corrupt data)");
      goto error;
   }

   EVP_CIPHER_CTX_free(ctx);

   *out = buffer;
   *out_size = (size_t)length + (size_t)final_length;

   return 0;

error:

   if (ctx != NULL)
   {
      EVP_CIPHER_CTX_free(ctx);
   }

   if (buffer != NULL)
   {
      pgmoneta_cleanse(buffer, buffer_size);
      free(buffer);
   }

   return 1;
}

int
pgmoneta_cbc_decrypt_file(unsigned char* key, unsigned char* iv,
                          char* from, char* to)
{
   FILE* in = NULL;
   FILE* out = NULL;
   char* tmp_to = NULL;
   int ret = 1;

   if (key == NULL || iv == NULL || from == NULL || to == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_file: invalid arguments");
      goto error;
   }

   if (pgmoneta_exists(to))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_file: destination file %s already exists", to);
      goto error;
   }

   in = fopen(from, "rb");
   if (in == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_file: could not open %s", from);
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &out))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_file: could not open %s", tmp_to);
      goto error;
   }

   if (cbc_decrypt_stream(key, iv, in, out))
   {
      goto error;
   }

   ret = 0;

error:

   if (in != NULL)
   {
      fclose(in);
   }

   if (out != NULL)
   {
      fflush(out);
      fclose(out);
   }

   if (ret == 0)
   {
      pgmoneta_permission(tmp_to, 6, 0, 0);
      if (pgmoneta_move_file(tmp_to, to))
      {
         ret = 1;
      }
   }
   else if (tmp_to != NULL && pgmoneta_exists(tmp_to))
   {
      pgmoneta_delete_file(tmp_to, NULL);
   }

   free(tmp_to);

   return ret;
}

int
pgmoneta_cbc_decrypt_salted_buffer(char* digest, bool raw,
                                   unsigned char* passphrase, size_t passphrase_length,
                                   unsigned char* in, size_t in_size,
                                   unsigned char** out, size_t* out_size)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[AES_CBC_SALT_SIZE];
   size_t header_size = 0;
   int ret = 1;

   if (in == NULL || out == NULL || out_size == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_buffer: invalid arguments");
      return 1;
   }

   header_size = raw ? AES_CBC_SALT_SIZE : (AES_CBC_SALTED_MAGIC_SIZE + AES_CBC_SALT_SIZE);

   if (in_size <= header_size)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_buffer: input too short");
      return 1;
   }

   if (!raw && memcmp(in, AES_CBC_SALTED_MAGIC, AES_CBC_SALTED_MAGIC_SIZE) != 0)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_buffer: invalid cipher header");
      return 1;
   }

   memcpy(salt, in + (raw ? 0 : AES_CBC_SALTED_MAGIC_SIZE), AES_CBC_SALT_SIZE);

   if (pgmoneta_cbc_derive_key_iv(digest, salt,
                                  passphrase, passphrase_length,
                                  key, iv))
   {
      goto cleanup;
   }

   ret = pgmoneta_cbc_decrypt_buffer(key, iv,
                                     in + header_size, in_size - header_size,
                                     out, out_size);

cleanup:

   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(salt, sizeof(salt));

   return ret;
}

int
pgmoneta_cbc_decrypt_salted_file(char* digest, bool raw,
                                 unsigned char* passphrase, size_t passphrase_length,
                                 char* from, char* to)
{
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char header[AES_CBC_SALTED_MAGIC_SIZE + AES_CBC_SALT_SIZE];
   unsigned char* salt = NULL;
   size_t header_size = 0;
   FILE* in = NULL;
   FILE* out = NULL;
   char* tmp_to = NULL;
   int ret = 1;

   if (from == NULL || to == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: invalid arguments");
      return 1;
   }

   header_size = raw ? AES_CBC_SALT_SIZE : (AES_CBC_SALTED_MAGIC_SIZE + AES_CBC_SALT_SIZE);

   if (pgmoneta_exists(to))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: destination file %s already exists", to);
      goto error;
   }

   in = fopen(from, "rb");
   if (in == NULL)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: could not open %s", from);
      goto error;
   }

   if (fread(header, 1, header_size, in) != header_size)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: failed to read cipher header from %s", from);
      goto error;
   }

   if (!raw && memcmp(header, AES_CBC_SALTED_MAGIC, AES_CBC_SALTED_MAGIC_SIZE) != 0)
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: invalid cipher header in %s", from);
      goto error;
   }

   salt = header + (raw ? 0 : AES_CBC_SALTED_MAGIC_SIZE);

   if (pgmoneta_cbc_derive_key_iv(digest, salt,
                                  passphrase, passphrase_length,
                                  key, iv))
   {
      goto error;
   }

   tmp_to = pgmoneta_append(tmp_to, to);
   tmp_to = pgmoneta_append(tmp_to, ".tmp");

   if (pgmoneta_fopen_secure(tmp_to, "wb", &out))
   {
      pgmoneta_log_error("pgmoneta_cbc_decrypt_salted_file: could not open %s", tmp_to);
      goto error;
   }

   if (cbc_decrypt_stream(key, iv, in, out))
   {
      goto error;
   }

   ret = 0;

error:

   pgmoneta_cleanse(key, sizeof(key));
   pgmoneta_cleanse(iv, sizeof(iv));
   pgmoneta_cleanse(header, sizeof(header));

   if (in != NULL)
   {
      fclose(in);
   }

   if (out != NULL)
   {
      fflush(out);
      fclose(out);
   }

   if (ret == 0)
   {
      pgmoneta_permission(tmp_to, 6, 0, 0);
      if (pgmoneta_move_file(tmp_to, to))
      {
         ret = 1;
      }
   }
   else if (tmp_to != NULL && pgmoneta_exists(tmp_to))
   {
      pgmoneta_delete_file(tmp_to, NULL);
   }

   free(tmp_to);

   return ret;
}

/**
 * Automatically clear the AES cache on process exit
 */
__attribute__((destructor)) static void
pgmoneta_aes_destructor(void)
{
   pgmoneta_clear_aes_cache();
}
