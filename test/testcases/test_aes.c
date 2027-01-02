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
#include <art.h>
#include <backup.h>
#include <configuration.h>
#include <fault_inject.h>
#include <management.h>
#include <mctf.h>
#include <shmem.h>
#include <tscommon.h>
#include <utils.h>
#include <workflow.h>
#include <workflow_funcs.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <openssl/evp.h>
#include <workers.h>

static void
setup_test_salt(void)
{
   unsigned char salt[PBKDF2_SALT_LENGTH] = {0};
   pgmoneta_set_master_salt(salt);
}

static int
write_all(int fd, const void* buf, size_t size)
{
   const unsigned char* ptr = (const unsigned char*)buf;
   size_t written = 0;

   while (written < size)
   {
      ssize_t bytes = write(fd, ptr + written, size - written);

      if (bytes <= 0)
      {
         return 1;
      }

      written += (size_t)bytes;
   }

   return 0;
}

/**
 * Test: AES-256-GCM encrypt/decrypt round-trip.
 */
MCTF_TEST(test_aes_256_gcm_roundtrip)
{
   char* plaintext = "pgmoneta-test-gcm-round-trip";
   char* password = "pgmoneta-test-password";

   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt with AES-256-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");

   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, password, strlen(password), &decrypted, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_decrypt with AES-256-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(decrypted, cleanup, "decrypted should not be NULL");
   MCTF_ASSERT_STR_EQ(decrypted, plaintext, cleanup, "decrypted text should match original for AES-256-GCM");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: AES-GCM authentication failure.
 *
 * Encrypts data with GCM, modifies the ciphertext (bit-flip),
 * and verifies that decryption fails due to tag mismatch.
 */
MCTF_TEST(test_aes_gcm_authentication_failure)
{
   char* plaintext = "highly-sensitive-data-for-gcm-test";
   char* password = "pgmoneta-test-password";

   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt should succeed");
   MCTF_ASSERT(ciphertext_length > PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH, cleanup, "ciphertext_length should be greater than salt + IV + tag size");

   /* Flip a bit in the encrypted data area (between IV and tag) */
   /* Format: [salt(16)][iv(12)][data...][tag(16)] */
   ciphertext[PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH] ^= 0x01;

   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, password, strlen(password), &decrypted, ENCRYPTION_AES_256_GCM) != 0, cleanup, "pgmoneta_decrypt should fail if ciphertext is tampered (GCM)");
   MCTF_ASSERT_PTR_NULL(decrypted, cleanup, "decrypted should be NULL on authentication failure");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: AES-GCM tag tampering.
 */
MCTF_TEST(test_aes_gcm_tag_tampering_fails)
{
   char* plaintext = "data-to-protect";
   char* password = "pgmoneta-test-password";
   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt should succeed");
   MCTF_ASSERT(ciphertext_length > PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH, cleanup, "ciphertext_length should be greater than salt + iv + tag size");

   /* Tamper with the GCM tag (at the very end of the ciphertext) */
   ciphertext[ciphertext_length - 1] ^= 0xFF;

   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, password, strlen(password), &decrypted, ENCRYPTION_AES_256_GCM) != 0, cleanup, "pgmoneta_decrypt should fail if tag is tampered");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: Buffer encrypt/decrypt round-trip (wire protocol).
 */
MCTF_TEST(test_aes_buffer_roundtrip)
{
   struct test_encryption_env env;
   char* plaintext = "wire-protocol-buffer-test";
   size_t plaintext_len = strlen(plaintext);
   unsigned char* ciphertext = NULL;
   size_t ciphertext_len = 0;
   unsigned char* decrypted = NULL;
   size_t decrypted_len = 0;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   /* Test AES-256-GCM (default for management) */
   MCTF_ASSERT(pgmoneta_encrypt_buffer((unsigned char*)plaintext, plaintext_len, &ciphertext, &ciphertext_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt_buffer should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");
   MCTF_ASSERT(ciphertext_len > PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH, cleanup, "ciphertext should contain salt, IV and tag");

   MCTF_ASSERT(pgmoneta_decrypt_buffer(ciphertext, ciphertext_len, &decrypted, &decrypted_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_decrypt_buffer should succeed");
   MCTF_ASSERT_PTR_NONNULL(decrypted, cleanup, "decrypted buffer should not be NULL");
   MCTF_ASSERT(decrypted_len == plaintext_len, cleanup, "decrypted length should match original");
   MCTF_ASSERT(memcmp(decrypted, plaintext, plaintext_len) == 0, cleanup, "decrypted content should match original");

cleanup:
   free(ciphertext);
   free(decrypted);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: Buffer encryption tamper detection.
 */
MCTF_TEST_NEGATIVE(test_aes_buffer_tamper_fails)
{
   struct test_encryption_env env;
   char* plaintext = "tamper-test-data";
   size_t plaintext_len = strlen(plaintext);
   unsigned char* ciphertext = NULL;
   size_t ciphertext_len = 0;
   unsigned char* decrypted = NULL;
   size_t decrypted_len = 0;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   MCTF_ASSERT(pgmoneta_encrypt_buffer((unsigned char*)plaintext, plaintext_len, &ciphertext, &ciphertext_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt_buffer should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");
   MCTF_ASSERT(ciphertext_len > PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH, cleanup, "ciphertext should contain salt, IV and tag");

   /* Tamper with the tag area (last byte of tag) */
   /* Format: [salt(16)][iv(12)][ciphertext...][tag(16)] */
   ciphertext[ciphertext_len - 1] ^= 0x42;

   MCTF_ASSERT(pgmoneta_decrypt_buffer(ciphertext, ciphertext_len, &decrypted, &decrypted_len, ENCRYPTION_AES_256_GCM) != 0, cleanup, "pgmoneta_decrypt_buffer should fail on tampered tag");
   MCTF_ASSERT_PTR_NULL(decrypted, cleanup, "decrypted buffer should be NULL on failure");

cleanup:
   free(ciphertext);
   free(decrypted);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: Management wire protocol rejects tampered encrypted payloads.
 */
MCTF_TEST_NEGATIVE(test_management_read_json_tampered_payload_fails)
{
   struct test_encryption_env env;
   char* plaintext = "{\"request\":\"ping\"}";
   unsigned char* ciphertext = NULL;
   size_t ciphertext_len = 0;
   char* encoded = NULL;
   size_t encoded_len = 0;
   struct json* json = NULL;
   int sockets[2] = {-1, -1};
   char header[4] = {0};
   uint8_t compression = MANAGEMENT_COMPRESSION_NONE;
   uint8_t encryption = MANAGEMENT_ENCRYPTION_NONE;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");
   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, cleanup, "socketpair should succeed");

   MCTF_ASSERT(pgmoneta_encrypt_buffer((unsigned char*)plaintext, strlen(plaintext), &ciphertext, &ciphertext_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt_buffer should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");

   ciphertext[ciphertext_len - 1] ^= 0x24;

   MCTF_ASSERT(pgmoneta_base64_encode(ciphertext, ciphertext_len, &encoded, &encoded_len) == 0, cleanup, "pgmoneta_base64_encode should succeed");
   MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encoded payload should not be NULL");

   MCTF_ASSERT(write_all(sockets[0], &(uint8_t){MANAGEMENT_COMPRESSION_NONE}, sizeof(uint8_t)) == 0, cleanup, "write compression should succeed");
   MCTF_ASSERT(write_all(sockets[0], &(uint8_t){MANAGEMENT_ENCRYPTION_AES256_GCM}, sizeof(uint8_t)) == 0, cleanup, "write encryption should succeed");

   pgmoneta_write_uint32(&header, (uint32_t)encoded_len);
   MCTF_ASSERT(write_all(sockets[0], &header, sizeof(header)) == 0, cleanup, "write encoded length should succeed");
   MCTF_ASSERT(write_all(sockets[0], encoded, encoded_len) == 0, cleanup, "write encoded payload should succeed");

   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sockets[1], &compression, &encryption, &json) != 0, cleanup, "pgmoneta_management_read_json should fail for tampered encrypted payload");
   MCTF_ASSERT_PTR_NULL(json, cleanup, "json should remain NULL on malformed payload");
   MCTF_ASSERT(compression == MANAGEMENT_COMPRESSION_NONE, cleanup, "compression should be parsed before payload failure");
   MCTF_ASSERT(encryption == MANAGEMENT_ENCRYPTION_AES256_GCM, cleanup, "encryption should be parsed before payload failure");

cleanup:
   if (sockets[0] != -1)
   {
      close(sockets[0]);
   }
   if (sockets[1] != -1)
   {
      close(sockets[1]);
   }
   free(ciphertext);
   free(encoded);
   pgmoneta_json_destroy(json);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: Management wire protocol rejects an empty payload with compression or encryption set.
 */
MCTF_TEST_NEGATIVE(test_management_read_json_empty_payload_fails)
{
   struct json* json = NULL;
   int sockets[2] = {-1, -1};
   uint8_t headers[2][6] = {
      {MANAGEMENT_COMPRESSION_GZIP, MANAGEMENT_ENCRYPTION_NONE, 0, 0, 0, 0},
      {MANAGEMENT_COMPRESSION_NONE, MANAGEMENT_ENCRYPTION_AES256_GCM, 0, 0, 0, 0}};

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, cleanup, "socketpair should succeed");

   for (int i = 0; i < 2; i++)
   {
      MCTF_ASSERT(write_all(sockets[0], headers[i], sizeof(headers[i])) == 0, cleanup, "write header should succeed");
      MCTF_ASSERT(pgmoneta_management_read_json(NULL, sockets[1], NULL, NULL, &json) != 0, cleanup, "pgmoneta_management_read_json should fail for an empty payload");
      MCTF_ASSERT_PTR_NULL(json, cleanup, "json should remain NULL on an empty payload");
   }

cleanup:
   if (sockets[0] != -1)
   {
      close(sockets[0]);
   }
   if (sockets[1] != -1)
   {
      close(sockets[1]);
   }
   pgmoneta_json_destroy(json);
   MCTF_FINISH();
}

/**
 * Test: Error responses can be emitted without an existing payload.
 */
MCTF_TEST(test_management_response_error_without_payload)
{
   int sockets[2] = {-1, -1};
   struct json* json = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   int32_t error = 0;

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, cleanup, "socketpair should succeed");
   MCTF_ASSERT(pgmoneta_management_response_error(NULL, sockets[0], NULL, MANAGEMENT_ERROR_BAD_PAYLOAD, "remote",
                                                  MANAGEMENT_COMPRESSION_NONE, MANAGEMENT_ENCRYPTION_NONE, NULL) == 0,
               cleanup, "pgmoneta_management_response_error should succeed without payload");
   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sockets[1], NULL, NULL, &json) == 0, cleanup,
               "pgmoneta_management_read_json should parse error response");
   MCTF_ASSERT(pgmoneta_json_contains_key(json, MANAGEMENT_CATEGORY_OUTCOME), cleanup,
               "error response should include outcome");
   MCTF_ASSERT(pgmoneta_json_contains_key(json, MANAGEMENT_CATEGORY_RESPONSE), cleanup,
               "error response should include response");

   outcome = (struct json*)pgmoneta_json_get(json, MANAGEMENT_CATEGORY_OUTCOME);
   response = (struct json*)pgmoneta_json_get(json, MANAGEMENT_CATEGORY_RESPONSE);

   MCTF_ASSERT(outcome != NULL, cleanup, "outcome should not be NULL");
   MCTF_ASSERT(response != NULL, cleanup, "response should not be NULL");

   error = (int32_t)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_ERROR);
   MCTF_ASSERT(error == MANAGEMENT_ERROR_BAD_PAYLOAD, cleanup,
               "error response should preserve MANAGEMENT_ERROR_BAD_PAYLOAD");

cleanup:
   if (sockets[0] != -1)
   {
      close(sockets[0]);
   }
   if (sockets[1] != -1)
   {
      close(sockets[1]);
   }
   pgmoneta_json_destroy(json);
   MCTF_FINISH();
}

/**
 * Test: Error responses without payload can still use encrypted management framing.
 */
MCTF_TEST(test_management_response_error_without_payload_encrypted)
{
   struct test_encryption_env env;
   int sockets[2] = {-1, -1};
   struct json* json = NULL;
   struct json* outcome = NULL;
   int32_t error = 0;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");
   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, cleanup, "socketpair should succeed");
   MCTF_ASSERT(pgmoneta_management_response_error(NULL, sockets[0], NULL, MANAGEMENT_ERROR_BAD_PAYLOAD, "remote",
                                                  MANAGEMENT_COMPRESSION_NONE, MANAGEMENT_ENCRYPTION_AES256_GCM, NULL) == 0,
               cleanup, "encrypted pgmoneta_management_response_error should succeed without payload");
   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sockets[1], NULL, NULL, &json) == 0, cleanup,
               "pgmoneta_management_read_json should parse encrypted error response");

   outcome = (struct json*)pgmoneta_json_get(json, MANAGEMENT_CATEGORY_OUTCOME);
   MCTF_ASSERT(outcome != NULL, cleanup, "outcome should not be NULL");

   error = (int32_t)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_ERROR);
   MCTF_ASSERT(error == MANAGEMENT_ERROR_BAD_PAYLOAD, cleanup,
               "encrypted error response should preserve MANAGEMENT_ERROR_BAD_PAYLOAD");

cleanup:
   if (sockets[0] != -1)
   {
      close(sockets[0]);
   }
   if (sockets[1] != -1)
   {
      close(sockets[1]);
   }
   pgmoneta_json_destroy(json);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: Writing a management error to a closed peer fails without terminating the process.
 */
MCTF_TEST(test_management_response_error_closed_socket_fails)
{
   int sockets[2] = {-1, -1};

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, cleanup, "socketpair should succeed");
   close(sockets[1]);
   sockets[1] = -1;

   MCTF_ASSERT(pgmoneta_management_response_error(NULL, sockets[0], NULL, MANAGEMENT_ERROR_BAD_PAYLOAD, "remote",
                                                  MANAGEMENT_COMPRESSION_NONE, MANAGEMENT_ENCRYPTION_NONE, NULL) != 0,
               cleanup, "pgmoneta_management_response_error should fail cleanly on a closed peer");

cleanup:
   if (sockets[0] != -1)
   {
      close(sockets[0]);
   }
   if (sockets[1] != -1)
   {
      close(sockets[1]);
   }
   MCTF_FINISH();
}

/**
 * Test: Buffer encryption with empty payload.
 */
MCTF_TEST(test_aes_buffer_empty_payload)
{
   struct test_encryption_env env;
   char* plaintext = "";
   size_t plaintext_len = 0;
   unsigned char* ciphertext = NULL;
   size_t ciphertext_len = 0;
   unsigned char* decrypted = NULL;
   size_t decrypted_len = 0;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   MCTF_ASSERT(pgmoneta_encrypt_buffer((unsigned char*)plaintext, plaintext_len, &ciphertext, &ciphertext_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_encrypt_buffer should succeed for empty payload");
   MCTF_ASSERT(ciphertext_len == PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + GCM_TAG_LENGTH, cleanup, "ciphertext_len should be exactly salt + IV + tag");

   MCTF_ASSERT(pgmoneta_decrypt_buffer(ciphertext, ciphertext_len, &decrypted, &decrypted_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "pgmoneta_decrypt_buffer should succeed for empty payload");
   MCTF_ASSERT(decrypted_len == 0, cleanup, "decrypted_len should be 0");

cleanup:
   free(ciphertext);
   free(decrypted);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: AES-GCM file encryption/decryption round-trip.
 * This test verifies the fix for the GCM file decryption loop bug.
 */
MCTF_TEST(test_aes_file_gcm_roundtrip)
{
   struct test_encryption_env env;
   char* plaintext = "This is a comprehensive test for file-based encryption and decryption in GCM mode. It ensures that the trailing authentication tag is correctly handled and not included in the decryption stream.";
   char from[MAX_PATH] = {0};
   char encrypted[MAX_PATH] = {0};
   char decrypted[MAX_PATH] = {0};
   FILE* f = NULL;
   char* decrypted_content = NULL;
   size_t size = 0;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   /* Setup test files */
   pgmoneta_snprintf(from, MAX_PATH, "%s/plaintext.txt", env.test_home);
   pgmoneta_snprintf(encrypted, MAX_PATH, "%s/encrypted.aes", env.test_home);
   pgmoneta_snprintf(decrypted, MAX_PATH, "%s/decrypted.txt", env.test_home);

   f = fopen(from, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create test file");
   fwrite(plaintext, 1, strlen(plaintext), f);
   fclose(f);
   f = NULL;

   /* Encrypt */
   MCTF_ASSERT(pgmoneta_encrypt_file(from, encrypted, NULL) == 0, cleanup, "pgmoneta_encrypt_file failed");
   MCTF_ASSERT(pgmoneta_exists(encrypted), cleanup, "Encrypted file does not exist");

   /* Decrypt */
   MCTF_ASSERT(pgmoneta_decrypt_file(encrypted, decrypted, NULL) == 0, cleanup, "pgmoneta_decrypt_file failed");
   MCTF_ASSERT(pgmoneta_exists(decrypted), cleanup, "Decrypted file does not exist");

   /* Verify */
   f = fopen(decrypted, "rb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open decrypted file");
   {
      long file_size;
      fseek(f, 0, SEEK_END);
      file_size = ftell(f);
      MCTF_ASSERT(file_size >= 0, cleanup, "Failed to determine decrypted file size");
      size = (size_t)file_size;
      fseek(f, 0, SEEK_SET);
   }
   decrypted_content = malloc(size + 1);
   MCTF_ASSERT_PTR_NONNULL(decrypted_content, cleanup, "Failed to allocate memory for decrypted content");
   MCTF_ASSERT(fread(decrypted_content, 1, size, f) == size, cleanup, "Failed to read decrypted file");
   decrypted_content[size] = '\0';
   fclose(f);
   f = NULL;

   MCTF_ASSERT_STR_EQ(decrypted_content, plaintext, cleanup, "Decrypted content mismatch");

cleanup:
   if (f)
      fclose(f);

   /* Deep cleanup of temp files in home */
   if (from[0] != '\0')
      remove(from);
   if (encrypted[0] != '\0')
      remove(encrypted);
   if (decrypted[0] != '\0')
      remove(decrypted);

   pgmoneta_test_teardown_encryption_env(&env);
   free(decrypted_content);
   MCTF_FINISH();
}

MCTF_TEST(test_archive_uses_backup_encryption_and_compression)
{
   struct test_encryption_env env;
   struct backup backup = {0};
   struct art* nodes = NULL;
   struct workflow* encryption = NULL;
   struct workflow* permissions = NULL;
   char backup_root[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char tar_path[MAX_PATH] = {0};
   char compressed[MAX_PATH] = {0};
   char encrypted[MAX_PATH] = {0};
   struct stat st;
   FILE* file = NULL;
   int old_compression = 0;
   int mode = ENCRYPTION_NONE;
   struct main_configuration* config = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_setup_encryption_env(&env), 0, cleanup, "encryption fixture failed");
   config = (struct main_configuration*)shmem;
   old_compression = config->compression_type;
   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_NONE;

   pgmoneta_snprintf(backup.label, sizeof(backup.label), "%s", "20261226043645");
   backup.compression = COMPRESSION_SERVER_ZSTD;
   backup.encryption = ENCRYPTION_AES_256_GCM;
   pgmoneta_snprintf(backup_root, sizeof(backup_root), "%s/", env.test_home);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%s%s", backup_root, backup.label);
   MCTF_ASSERT_INT_EQ(mkdir(backup_dir, 0700), 0, cleanup, "backup directory creation failed");
   pgmoneta_snprintf(tar_path, sizeof(tar_path), "%s/archive-primary-%s.tar", env.test_home, backup.label);
   pgmoneta_snprintf(compressed, sizeof(compressed), "%s.zstd", tar_path);
   pgmoneta_snprintf(encrypted, sizeof(encrypted), "%s.aes", compressed);

   file = fopen(compressed, "wb");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "compressed input creation failed");
   fputs("compressed archive fixture", file);
   fclose(file);
   file = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "archive nodes creation failed");
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, 0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)backup.label, ValueString);
   pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)&backup, ValueRef);
   pgmoneta_art_insert(nodes, NODE_BACKUP_BASE, (uintptr_t)backup_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_BACKUP_DATA, (uintptr_t)backup_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)backup_root, ValueString);
   pgmoneta_art_insert(nodes, NODE_TARGET_ROOT, (uintptr_t)env.test_home, ValueString);
   pgmoneta_art_insert(nodes, NODE_TARGET_FILE, (uintptr_t)tar_path, ValueString);

   encryption = pgmoneta_encryption(true);
   permissions = pgmoneta_create_permissions(PERMISSION_TYPE_ARCHIVE);
   MCTF_ASSERT_PTR_NONNULL(encryption, cleanup, "encryption stage creation failed");
   MCTF_ASSERT_PTR_NONNULL(permissions, cleanup, "permissions stage creation failed");
   MCTF_ASSERT_INT_EQ(encryption->execute(encryption->name(), nodes), 0, cleanup, "archive encryption failed");
   MCTF_ASSERT(!pgmoneta_exists(compressed), cleanup, "plaintext archive was left behind");
   MCTF_ASSERT_INT_EQ(chmod(encrypted, 0644), 0, cleanup, "could not set fixture permissions");
   MCTF_ASSERT_INT_EQ(permissions->execute(permissions->name(), nodes), 0, cleanup, "archive chmod failed");
   MCTF_ASSERT_INT_EQ(stat(encrypted, &st), 0, cleanup, "encrypted archive is missing");
   MCTF_ASSERT_INT_EQ(st.st_mode & 0777, 0600, cleanup, "archive permissions were not restricted");

   file = fopen(encrypted, "rb");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "could not open encrypted archive");
   int format = fgetc(file);
   MCTF_ASSERT(format != EOF, cleanup, "encryption format byte is missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_encryption_mode_from_format((unsigned char)format, &mode), 0, cleanup,
                      "invalid encryption format byte");
   MCTF_ASSERT_INT_EQ(mode, backup.encryption, cleanup, "archive encryption mode differs from backup metadata");

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   pgmoneta_workflow_destroy(encryption);
   pgmoneta_workflow_destroy(permissions);
   pgmoneta_art_destroy(nodes);
   if (config != NULL)
   {
      config->compression_type = old_compression;
   }
   if (backup_dir[0] != '\0')
   {
      pgmoneta_delete_directory(backup_dir);
   }
   if (compressed[0] != '\0')
   {
      unlink(compressed);
   }
   if (encrypted[0] != '\0')
   {
      unlink(encrypted);
   }
   pgmoneta_test_teardown_encryption_env(&env);

   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_aes_decrypt_directory_worker_input_failure)
{
   char directory[MAX_EXTRA_PATH] = "/tmp/test_aes_decrypt_worker_XXXXXX";
   char root[MAX_EXTRA_PATH] = {0};
   char cleanup_path[MAX_EXTRA_PATH] = {0};
   char component[221];
   char file_name[155];
   struct workers* workers = NULL;
   int directory_fd = -1;
   int file_fd = -1;

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "Failed to create temporary directory");

   memcpy(root, directory, strlen(directory) + 1);

   memset(component, 'd', 220);
   component[220] = '\0';

   for (int i = 0; i < 4; i++)
   {
      size_t length = strlen(directory);

      pgmoneta_snprintf(directory + length, sizeof(directory) - length, "/%s", component);

      MCTF_ASSERT_INT_EQ(mkdir(directory, 0700), 0, cleanup,
                         "Failed to create nested directory");
   }

   memset(file_name, 'f', 150);
   memcpy(file_name + 150, ".aes", sizeof(".aes"));

   MCTF_ASSERT(strlen(directory) < MAX_PATH, cleanup,
               "Directory path should fit within MAX_PATH");

   MCTF_ASSERT(strlen(directory) + 1 + strlen(file_name) >= MAX_PATH,
               cleanup, "Source path should exceed MAX_PATH");

   directory_fd = open(directory, O_RDONLY);
   MCTF_ASSERT(directory_fd >= 0, cleanup, "Failed to open test directory");

   file_fd = openat(directory_fd, file_name, O_CREAT | O_WRONLY | O_EXCL, 0600);
   MCTF_ASSERT(file_fd >= 0, cleanup, "Failed to create test file");

   close(file_fd);
   file_fd = -1;

   MCTF_ASSERT_INT_EQ(pgmoneta_workers_initialize(1, &workers), 0,
                      cleanup, "Failed to initialize workers");

   MCTF_ASSERT_INT_EQ(pgmoneta_decrypt_directory(-1, directory, workers, NULL),
                      1, cleanup, "Directory decryption should fail");

cleanup:
   if (file_fd >= 0)
   {
      close(file_fd);
   }

   if (directory_fd >= 0)
   {
      unlinkat(directory_fd, file_name, 0);
      close(directory_fd);
   }

   pgmoneta_workers_destroy(workers);

   if (root[0] != '\0')
   {
      memcpy(cleanup_path, directory, strlen(directory) + 1);

      while (strlen(cleanup_path) > strlen(root))
      {
         char* slash = strrchr(cleanup_path, '/');

         rmdir(cleanup_path);

         if (slash == NULL)
         {
            break;
         }

         *slash = '\0';
      }

      rmdir(root);
   }

   MCTF_FINISH();
}

/**
 * Test: AES-128-GCM encrypt/decrypt round-trip.
 */
MCTF_TEST(test_aes_128_gcm_roundtrip)
{
   char* plaintext = "pgmoneta-test-128-gcm";
   char* password = "pgmoneta-test-password";
   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_128_GCM) == 0, cleanup, "pgmoneta_encrypt with AES-128-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");

   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, password, strlen(password), &decrypted, ENCRYPTION_AES_128_GCM) == 0, cleanup, "pgmoneta_decrypt with AES-128-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(decrypted, cleanup, "decrypted pointer should not be NULL");
   MCTF_ASSERT_STR_EQ(decrypted, plaintext, cleanup, "decrypted text should match original for AES-128-GCM");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: AES-192-GCM encrypt/decrypt round-trip.
 */
MCTF_TEST(test_aes_192_gcm_roundtrip)
{
   char* plaintext = "pgmoneta-test-192-gcm";
   char* password = "pgmoneta-test-password";
   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_192_GCM) == 0, cleanup, "pgmoneta_encrypt with AES-192-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(ciphertext, cleanup, "ciphertext should not be NULL");

   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, password, strlen(password), &decrypted, ENCRYPTION_AES_192_GCM) == 0, cleanup, "pgmoneta_decrypt with AES-192-GCM should succeed");
   MCTF_ASSERT_PTR_NONNULL(decrypted, cleanup, "decrypted pointer should not be NULL");
   MCTF_ASSERT_STR_EQ(decrypted, plaintext, cleanup, "decrypted text should match original for AES-192-GCM");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: Random salt producing unique ciphertexts for same plaintext.
 */
MCTF_TEST(test_aes_salt_produces_unique_ciphertext)
{
   char* plaintext = "same-plaintext";
   char* password = "pgmoneta-test-password";
   setup_test_salt();
   char* ciphertext_a = NULL;
   int ciphertext_a_len = 0;
   char* ciphertext_b = NULL;
   int ciphertext_b_len = 0;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext_a, &ciphertext_a_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "First encryption should succeed");
   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext_b, &ciphertext_b_len, ENCRYPTION_AES_256_GCM) == 0, cleanup, "Second encryption should succeed");

   MCTF_ASSERT(ciphertext_a_len == ciphertext_b_len, cleanup, "Ciphertext lengths should match");
   MCTF_ASSERT(memcmp(ciphertext_a, ciphertext_b, ciphertext_a_len) != 0, cleanup, "Ciphertexts should be unique due to different salts");

cleanup:
   free(ciphertext_a);
   free(ciphertext_b);
   MCTF_FINISH();
}

/**
 * Test: Decryption with wrong password fails and returns NULL.
 */
MCTF_TEST(test_aes_decrypt_wrong_password_no_leak)
{
   char* plaintext = "top-secret";
   char* password = "pgmoneta-test-password";
   char* wrong_password = "wrong-password";
   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_256_GCM) == 0, cleanup, "Encryption should succeed");
   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, ciphertext_length, wrong_password, strlen(wrong_password), &decrypted, ENCRYPTION_AES_256_GCM) != 0, cleanup, "Decryption with wrong password should fail");
   MCTF_ASSERT_PTR_NULL(decrypted, cleanup, "Decrypted pointer should be NULL on failure");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

/**
 * Test: Decryption of truncated ciphertext fails.
 */
MCTF_TEST(test_aes_decrypt_truncated_ciphertext_fails)
{
   char* plaintext = "long-plaintext-for-truncation-test";
   char* password = "pgmoneta-test-password";
   setup_test_salt();
   char* ciphertext = NULL;
   int ciphertext_length = 0;
   char* decrypted = NULL;

   MCTF_ASSERT(pgmoneta_encrypt(plaintext, password, strlen(password), &ciphertext, &ciphertext_length, ENCRYPTION_AES_256_GCM) == 0, cleanup, "Encryption should succeed");

   /* Truncate to just the salt + half IV */
   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, PBKDF2_SALT_LENGTH + 6, password, strlen(password), &decrypted, ENCRYPTION_AES_256_GCM) != 0, cleanup, "Decryption of truncated IV should fail");
   MCTF_ASSERT_PTR_NULL(decrypted, cleanup, "Decrypted pointer should be NULL");

   /* Truncate to salt + IV + partial data (no tag) */
   MCTF_ASSERT(pgmoneta_decrypt(ciphertext, PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH + 5, password, strlen(password), &decrypted, ENCRYPTION_AES_256_GCM) != 0, cleanup, "Decryption without tag should fail");
   MCTF_ASSERT_PTR_NULL(decrypted, cleanup, "Decrypted pointer should be NULL");

cleanup:
   free(ciphertext);
   free(decrypted);
   MCTF_FINISH();
}

MCTF_TEST(test_aes_is_encrypted)
{
   MCTF_ASSERT(pgmoneta_is_encrypted("file.aes"), cleanup, "is_encrypted positive failed");
   MCTF_ASSERT(!pgmoneta_is_encrypted("file.txt"), cleanup, "is_encrypted negative failed");
   MCTF_ASSERT(!pgmoneta_is_encrypted(NULL), cleanup, "is_encrypted NULL failed");

cleanup:
   MCTF_FINISH();
}

/*
 * Reference vectors generated with the OpenSSL CLI, which produces the same
 * envelope pgBackRest uses (EVP_BytesToKey, one round, "Salted__" header):
 *
 *   printf '%s' "$PLAINTEXT" | openssl enc -aes-256-cbc -md sha1 -pass pass:test-cipher-pass
 */
static const char* cbc_vector_plaintext = "pgmoneta-migration-test: pgBackRest stores backups as OpenSSL Salted__ AES-256-CBC";
static const char* cbc_vector_passphrase = "test-cipher-pass";

/* openssl enc -aes-256-cbc -md sha1 (the pgBackRest scheme) */
static const char* cbc_vector_sha1 =
   "53616c7465645f5f176443bd7ab461f798ef6533f0f46d40517da2183d3fce87"
   "f68817a15a1c7afb56355d609743269e8ab3ece0f18ad026ca64f4f5c1b9db4b"
   "48b44c6ee71c50b899933fbc1bf082bdaa5750c43eb46215adb1743f9395e607"
   "198a55266ccf6de00aae1bcbf793fa1e";

/* openssl enc -aes-256-cbc -md sha256 */
static const char* cbc_vector_sha256 =
   "53616c7465645f5fc438b2add6847776390d852d2f6d6f24c7e6ac39796b1859"
   "1153eabaa86e064424f9ae532ba9397ecd02093c4ff125606f50e0cd634dc088"
   "7be037384bdd38340d6ef9609508681d32599a9f566dda8aa5b503fb81811f86"
   "f5522e850480b2b7cb00277beb3ce061";

static int
hex_decode(const char* hex, unsigned char** data, size_t* size)
{
   size_t length = strlen(hex);
   unsigned char* d = NULL;

   if (length % 2 != 0)
   {
      return 1;
   }

   d = malloc(length / 2);
   if (d == NULL)
   {
      return 1;
   }

   for (size_t i = 0; i < length / 2; i++)
   {
      unsigned int byte = 0;
      if (sscanf(hex + 2 * i, "%2x", &byte) != 1)
      {
         free(d);
         return 1;
      }
      d[i] = (unsigned char)byte;
   }

   *data = d;
   *size = length / 2;

   return 0;
}

/**
 * Test: decrypt an OpenSSL "Salted__" AES-256-CBC envelope with the SHA-1
 * derivation default — the exact format pgBackRest produces.
 */
MCTF_TEST(test_aes_cbc_salted_sha1)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char* plaintext = NULL;
   size_t plaintext_size = 0;

   MCTF_ASSERT(hex_decode(cbc_vector_sha1, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");

   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) == 0,
               cleanup, "Salted decrypt should succeed");
   MCTF_ASSERT(plaintext_size == strlen(cbc_vector_plaintext), cleanup, "Plaintext size should match");
   MCTF_ASSERT(memcmp(plaintext, cbc_vector_plaintext, plaintext_size) == 0, cleanup, "Plaintext should match");

cleanup:
   free(envelope);
   free(plaintext);
   MCTF_FINISH();
}

/**
 * Test: the digest parameter is honored (openssl enc -md sha256).
 */
MCTF_TEST(test_aes_cbc_salted_sha256)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char* plaintext = NULL;
   size_t plaintext_size = 0;

   MCTF_ASSERT(hex_decode(cbc_vector_sha256, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");

   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer("sha256", false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) == 0,
               cleanup, "Salted decrypt with sha256 should succeed");
   MCTF_ASSERT(plaintext_size == strlen(cbc_vector_plaintext), cleanup, "Plaintext size should match");
   MCTF_ASSERT(memcmp(plaintext, cbc_vector_plaintext, plaintext_size) == 0, cleanup, "Plaintext should match");

cleanup:
   free(envelope);
   free(plaintext);
   MCTF_FINISH();
}

/**
 * Test: pgBackRest "raw" framing — a bare 8-byte salt with no "Salted__"
 * magic, as used for bundled backup files, manifests and block deltas.
 */
MCTF_TEST(test_aes_cbc_raw_header)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char* plaintext = NULL;
   size_t plaintext_size = 0;

   MCTF_ASSERT(hex_decode(cbc_vector_sha1, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");

   /* Strip the magic so the input starts directly with the salt */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, true,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope + AES_CBC_SALTED_MAGIC_SIZE,
                                                  envelope_size - AES_CBC_SALTED_MAGIC_SIZE,
                                                  &plaintext, &plaintext_size) == 0,
               cleanup, "Raw-framed decrypt should succeed");
   MCTF_ASSERT(plaintext_size == strlen(cbc_vector_plaintext), cleanup, "Plaintext size should match");
   MCTF_ASSERT(memcmp(plaintext, cbc_vector_plaintext, plaintext_size) == 0, cleanup, "Plaintext should match");

cleanup:
   free(envelope);
   free(plaintext);
   MCTF_FINISH();
}

/**
 * Test: the fully-explicit path — derive the key/IV from the salt and
 * passphrase, then decrypt the ciphertext with the explicit key/IV.
 * This is the flow where the caller extracts the metadata themselves.
 */
MCTF_TEST(test_aes_cbc_explicit_key_iv)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char* plaintext = NULL;
   size_t plaintext_size = 0;
   unsigned char salt[AES_CBC_SALT_SIZE];
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   size_t header = AES_CBC_SALTED_MAGIC_SIZE + AES_CBC_SALT_SIZE;

   MCTF_ASSERT(hex_decode(cbc_vector_sha1, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");

   memcpy(salt, envelope + AES_CBC_SALTED_MAGIC_SIZE, AES_CBC_SALT_SIZE);

   MCTF_ASSERT(pgmoneta_cbc_derive_key_iv(NULL, salt,
                                          (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                          key, iv) == 0,
               cleanup, "Key derivation should succeed");

   MCTF_ASSERT(pgmoneta_cbc_decrypt_buffer(key, iv,
                                           envelope + header, envelope_size - header,
                                           &plaintext, &plaintext_size) == 0,
               cleanup, "Explicit key/IV decrypt should succeed");
   MCTF_ASSERT(plaintext_size == strlen(cbc_vector_plaintext), cleanup, "Plaintext size should match");
   MCTF_ASSERT(memcmp(plaintext, cbc_vector_plaintext, plaintext_size) == 0, cleanup, "Plaintext should match");

cleanup:
   free(envelope);
   free(plaintext);
   MCTF_FINISH();
}

/**
 * Test: file based decryption, both the salted envelope and the explicit
 * key/IV variant. The source file must be kept.
 */
MCTF_TEST(test_aes_cbc_decrypt_files)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char key[EVP_MAX_KEY_LENGTH];
   unsigned char iv[EVP_MAX_IV_LENGTH];
   unsigned char salt[AES_CBC_SALT_SIZE];
   char dir[] = "/tmp/test_aes_cbc_XXXXXX";
   char from[MAX_PATH] = {0};
   char to[MAX_PATH] = {0};
   char raw_from[MAX_PATH] = {0};
   char raw_to[MAX_PATH] = {0};
   char* content = NULL;
   size_t content_size = 0;
   FILE* f = NULL;
   size_t header = AES_CBC_SALTED_MAGIC_SIZE + AES_CBC_SALT_SIZE;

   MCTF_ASSERT(hex_decode(cbc_vector_sha1, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(dir), cleanup, "Failed to create temp dir");

   pgmoneta_snprintf(from, MAX_PATH, "%s/backup.enc", dir);
   pgmoneta_snprintf(to, MAX_PATH, "%s/backup.dec", dir);
   pgmoneta_snprintf(raw_from, MAX_PATH, "%s/bundle.enc", dir);
   pgmoneta_snprintf(raw_to, MAX_PATH, "%s/bundle.dec", dir);

   /* Salted envelope file */
   f = fopen(from, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create encrypted file");
   MCTF_ASSERT(fwrite(envelope, 1, envelope_size, f) == envelope_size, cleanup, "Failed to write encrypted file");
   fclose(f);
   f = NULL;

   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_file(NULL, false,
                                                (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                from, to) == 0,
               cleanup, "Salted file decrypt should succeed");
   MCTF_ASSERT(pgmoneta_exists(from), cleanup, "Source file must be kept");
   MCTF_ASSERT(pgmoneta_exists(to), cleanup, "Destination file should exist");

   f = fopen(to, "rb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open decrypted file");
   fseek(f, 0, SEEK_END);
   content_size = (size_t)ftell(f);
   fseek(f, 0, SEEK_SET);
   content = malloc(content_size + 1);
   MCTF_ASSERT_PTR_NONNULL(content, cleanup, "Failed to allocate content");
   MCTF_ASSERT(fread(content, 1, content_size, f) == content_size, cleanup, "Failed to read decrypted file");
   fclose(f);
   f = NULL;

   MCTF_ASSERT(content_size == strlen(cbc_vector_plaintext), cleanup, "Decrypted size should match");
   MCTF_ASSERT(memcmp(content, cbc_vector_plaintext, content_size) == 0, cleanup, "Decrypted content should match");

   /* Headerless file decrypted with an explicit key/IV */
   memcpy(salt, envelope + AES_CBC_SALTED_MAGIC_SIZE, AES_CBC_SALT_SIZE);
   MCTF_ASSERT(pgmoneta_cbc_derive_key_iv(NULL, salt,
                                          (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                          key, iv) == 0,
               cleanup, "Key derivation should succeed");

   f = fopen(raw_from, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create headerless file");
   MCTF_ASSERT(fwrite(envelope + header, 1, envelope_size - header, f) == envelope_size - header, cleanup, "Failed to write headerless file");
   fclose(f);
   f = NULL;

   MCTF_ASSERT(pgmoneta_cbc_decrypt_file(key, iv, raw_from, raw_to) == 0,
               cleanup, "Explicit key/IV file decrypt should succeed");
   MCTF_ASSERT(pgmoneta_exists(raw_to), cleanup, "Destination file should exist");

   f = fopen(raw_to, "rb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open decrypted headerless file");
   fseek(f, 0, SEEK_END);
   content_size = (size_t)ftell(f);
   fseek(f, 0, SEEK_SET);
   MCTF_ASSERT(content_size == strlen(cbc_vector_plaintext), cleanup, "Decrypted headerless size should match");

cleanup:
   if (f)
   {
      fclose(f);
   }

   if (from[0] != '\0')
   {
      remove(from);
      remove(to);
      remove(raw_from);
      remove(raw_to);
      rmdir(dir);
   }

   free(envelope);
   free(content);
   MCTF_FINISH();
}

/**
 * Test: wrong passphrase, wrong digest, invalid magic and truncated input
 * all fail cleanly.
 */
MCTF_TEST_NEGATIVE(test_aes_cbc_decrypt_failures)
{
   unsigned char* envelope = NULL;
   size_t envelope_size = 0;
   unsigned char* plaintext = NULL;
   size_t plaintext_size = 0;
   char* wrong_passphrase = "wrong-cipher-pass";

   MCTF_ASSERT(hex_decode(cbc_vector_sha1, &envelope, &envelope_size) == 0, cleanup, "Failed to decode vector");

   /* Wrong passphrase: padding check must reject */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, false,
                                                  (unsigned char*)wrong_passphrase, strlen(wrong_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Wrong passphrase should fail");
   MCTF_ASSERT_PTR_NULL(plaintext, cleanup, "Plaintext should be NULL on failure");

   /* Wrong digest: derives a different key, must reject */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer("sha256", false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Wrong digest should fail");

   /* Corrupt the magic */
   envelope[0] ^= 0xFF;
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Invalid magic should fail");
   envelope[0] ^= 0xFF;

   /* Truncated to inside the header */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, AES_CBC_SALTED_MAGIC_SIZE + 4,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Truncated header should fail");

   /* Truncated ciphertext (not a multiple of the block size) */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer(NULL, false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size - 5,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Truncated ciphertext should fail");

   /* Unknown digest is rejected */
   MCTF_ASSERT(pgmoneta_cbc_decrypt_salted_buffer("no-such-digest", false,
                                                  (unsigned char*)cbc_vector_passphrase, strlen(cbc_vector_passphrase),
                                                  envelope, envelope_size,
                                                  &plaintext, &plaintext_size) != 0,
               cleanup, "Unknown digest should fail");

cleanup:
   free(envelope);
   free(plaintext);
   MCTF_FINISH();
}

static int
write_test_file(char* path, char* data, size_t size)
{
   FILE* f = fopen(path, "wb");

   if (f == NULL)
   {
      return 1;
   }
   if (fwrite(data, 1, size, f) != size)
   {
      fclose(f);
      return 1;
   }
   return fclose(f) != 0;
}

MCTF_TEST_NEGATIVE(test_aes_failed_final_write)
{
   char* input = "test_aes_final_write";
   char* encrypted = "test_aes_final_write.aes";
   char* output = "test_aes_final_write.out";
   static char data[30000];
   struct rlimit orig;
   void (*old_handler)(int) = SIG_ERR;
   size_t size = 0;

   /* incompressible input, so the output spans several stdio buffers */
   for (size_t i = 0; i < sizeof(data); i++)
   {
      data[i] = (char)(rand() & 0xff);
   }

   PGMONETA_FAULT_BEGIN(orig, old_handler);

   /* encrypt: everything but the last, partial buffer fits; the source is deleted
    * on success, so re-create it before the fault-injected run */
   MCTF_ASSERT_INT_EQ(write_test_file(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(input, encrypted, NULL), 0, cleanup, "encryption failed");
   size = pgmoneta_get_file_size(encrypted);
   MCTF_ASSERT_INT_EQ(write_test_file(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);
   PGMONETA_ASSERT_TRUNCATED_WRITE_FAILS(orig, size, pgmoneta_encrypt_file(input, output, NULL),
                                         input, output, "encrypt");

   /* decrypt the complete file from above; its plaintext is `sizeof(data)` */
   PGMONETA_ASSERT_TRUNCATED_WRITE_FAILS(orig, sizeof(data), pgmoneta_decrypt_file(encrypted, output, NULL),
                                         encrypted, output, "decrypt");

cleanup:
   PGMONETA_FAULT_END(orig, old_handler);
   remove(input);
   remove(encrypted);
   remove(output);
   MCTF_FINISH();
}

/**
 * Test: the format byte holds the mode, and decryption uses it instead of the configuration.
 */
MCTF_TEST(test_aes_file_format_byte)
{
   struct test_encryption_env env;
   struct main_configuration* config = NULL;
   int modes[] = {ENCRYPTION_AES_256_GCM, ENCRYPTION_AES_192_GCM, ENCRYPTION_AES_128_GCM};
   char* plaintext = "The mode of an encrypted file comes from its header";
   char from[MAX_PATH] = {0};
   char encrypted[MAX_PATH] = {0};
   char decrypted[MAX_PATH] = {0};
   char content[128] = {0};
   unsigned char format_byte = 0;
   FILE* f = NULL;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");
   config = (struct main_configuration*)shmem;

   pgmoneta_snprintf(from, MAX_PATH, "%s/format.txt", env.test_home);
   pgmoneta_snprintf(encrypted, MAX_PATH, "%s/format.txt.aes", env.test_home);
   pgmoneta_snprintf(decrypted, MAX_PATH, "%s/format.out", env.test_home);

   for (int i = 0; i < 3; i++)
   {
      config->common.encryption = modes[i];
      MCTF_ASSERT_INT_EQ(write_test_file(from, plaintext, strlen(plaintext)), 0, cleanup, "could not write %s", from);
      MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(from, encrypted, NULL), 0, cleanup, "encryption failed for mode %d", modes[i]);

      f = fopen(encrypted, "rb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open encrypted file");
      MCTF_ASSERT(fread(&format_byte, 1, 1, f) == 1, cleanup, "Failed to read format byte");
      fclose(f);
      f = NULL;
      MCTF_ASSERT_INT_EQ(format_byte, (ENCRYPTION_FORMAT_VERSION << 4) | modes[i], cleanup, "wrong format byte for mode %d", modes[i]);
      MCTF_ASSERT_INT_EQ(pgmoneta_get_file_size(encrypted), ENCRYPTION_HEADER_LENGTH + strlen(plaintext) + GCM_TAG_LENGTH, cleanup, "wrong encrypted size");

      /* the configuration changed since the file was written */
      config->common.encryption = (i == 0) ? ENCRYPTION_NONE : modes[(i + 1) % 3];
      MCTF_ASSERT_INT_EQ(pgmoneta_decrypt_file(encrypted, decrypted, NULL), 0, cleanup, "decryption failed for mode %d", modes[i]);

      memset(content, 0, sizeof(content));
      f = fopen(decrypted, "rb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open decrypted file");
      MCTF_ASSERT(fread(content, 1, sizeof(content) - 1, f) == strlen(plaintext), cleanup, "wrong decrypted size");
      fclose(f);
      f = NULL;
      MCTF_ASSERT_STR_EQ(content, plaintext, cleanup, "decrypted content mismatch for mode %d", modes[i]);
      remove(decrypted);
   }

cleanup:
   if (f)
   {
      fclose(f);
   }
   remove(from);
   remove(encrypted);
   remove(decrypted);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: an unknown format byte or a truncated header is rejected.
 */
MCTF_TEST_NEGATIVE(test_aes_file_bad_header)
{
   struct test_encryption_env env;
   char* plaintext = "A file with a bad header";
   char from[MAX_PATH] = {0};
   char encrypted[MAX_PATH] = {0};
   char decrypted[MAX_PATH] = {0};
   unsigned char bad[] = {0x00, (ENCRYPTION_FORMAT_VERSION << 4) | 0x0F, ((ENCRYPTION_FORMAT_VERSION + 1) << 4) | ENCRYPTION_AES_256_GCM};
   unsigned char header[ENCRYPTION_HEADER_LENGTH] = {0};
   FILE* f = NULL;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   pgmoneta_snprintf(from, MAX_PATH, "%s/bad.txt", env.test_home);
   pgmoneta_snprintf(encrypted, MAX_PATH, "%s/bad.txt.aes", env.test_home);
   pgmoneta_snprintf(decrypted, MAX_PATH, "%s/bad.out", env.test_home);

   for (int i = 0; i < 3; i++)
   {
      MCTF_ASSERT_INT_EQ(write_test_file(from, plaintext, strlen(plaintext)), 0, cleanup, "could not write %s", from);
      MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(from, encrypted, NULL), 0, cleanup, "encryption failed");

      f = fopen(encrypted, "r+b");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open encrypted file");
      MCTF_ASSERT(fwrite(&bad[i], 1, 1, f) == 1, cleanup, "Failed to write format byte");
      fclose(f);
      f = NULL;

      MCTF_ASSERT(pgmoneta_decrypt_file(encrypted, decrypted, NULL) != 0, cleanup, "format byte 0x%02x was accepted", bad[i]);
      MCTF_ASSERT(pgmoneta_exists(encrypted), cleanup, "the encrypted file was deleted");
      MCTF_ASSERT(!pgmoneta_exists(decrypted), cleanup, "an output was written");
      remove(encrypted);
   }

   /* a valid format byte, but the file ends inside the header */
   header[0] = pgmoneta_encryption_format_byte(ENCRYPTION_AES_256_GCM);
   MCTF_ASSERT_INT_EQ(write_test_file(encrypted, (char*)header, ENCRYPTION_HEADER_LENGTH - 1), 0, cleanup, "could not write %s", encrypted);
   MCTF_ASSERT(pgmoneta_decrypt_file(encrypted, decrypted, NULL) != 0, cleanup, "a truncated header was accepted");
   MCTF_ASSERT(!pgmoneta_exists(decrypted), cleanup, "an output was written");

cleanup:
   if (f)
   {
      fclose(f);
   }
   remove(from);
   remove(encrypted);
   remove(decrypted);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

MCTF_TEST(test_aes_copy_wal_files_replaces_encrypted_segment)
{
   struct test_encryption_env env;
   char dir[] = "/tmp/test_copy_wal_XXXXXX";
   char from[MAX_PATH] = {0};
   char to[MAX_PATH] = {0};
   char archived[MAX_PATH] = {0};
   char restored[MAX_PATH] = {0};
   char content[8] = {0};
   FILE* f = NULL;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "encryption setup failed");
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(dir), cleanup, "mkdtemp failed");

   pgmoneta_snprintf(from, sizeof(from), "%s/wal", dir);
   pgmoneta_snprintf(to, sizeof(to), "%s/pg_wal", dir);
   pgmoneta_snprintf(archived, sizeof(archived), "%s/000000010000000000000002", from);
   pgmoneta_snprintf(restored, sizeof(restored), "%s/000000010000000000000002", to);
   pgmoneta_mkdir(from);
   pgmoneta_mkdir(to);

   /* the WAL archive has the segment encrypted, the restored backup has it plain */
   f = fopen(archived, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "fopen archived failed");
   fputs("archive", f);
   fclose(f);
   f = fopen(restored, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "fopen restored failed");
   fputs("backup", f);
   fclose(f);
   f = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(archived, NULL, NULL), 0, cleanup, "encrypt failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_wal_files(-1, from, to, "000000010000000000000002", NULL), 0, cleanup, "copy_wal_files failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_decrypt_directory(-1, to, NULL, NULL), 0, cleanup, "decrypt failed");

   f = fopen(restored, "r");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "restored segment is missing");
   MCTF_ASSERT_PTR_NONNULL(fgets(content, sizeof(content), f), cleanup, "restored segment is empty");
   MCTF_ASSERT_STR_EQ(content, "archive", cleanup, "the segment must be the one of the WAL archive");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_delete_directory(dir);
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}

/**
 * Test: Directory encrypt/decrypt round-trip with 4 workers.
 */
MCTF_TEST(test_aes_directory_roundtrip_workers)
{
   struct test_encryption_env env;
   struct workers* workers = NULL;
   char dir_path[MAX_PATH] = {0};
   char plain_path[MAX_PATH] = {0};
   char aes_path[MAX_PATH] = {0};
   char expected[64] = {0};
   char actual[64] = {0};
   const int num_files = 200;
   FILE* f = NULL;

   MCTF_ASSERT(pgmoneta_test_setup_encryption_env(&env) == 0, cleanup, "Failed to setup mock environment");

   pgmoneta_snprintf(dir_path, sizeof(dir_path), "%s/dir_roundtrip", env.test_home);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(dir_path), 0, cleanup, "Failed to create test directory");

   for (int i = 0; i < num_files; i++)
   {
      pgmoneta_snprintf(plain_path, sizeof(plain_path), "%s/file_%d.dat", dir_path, i);
      pgmoneta_snprintf(expected, sizeof(expected), "pgmoneta-dir-test-%d", i);
      MCTF_ASSERT_INT_EQ(write_test_file(plain_path, expected, strlen(expected)), 0, cleanup, "could not write %s", plain_path);
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_workers_initialize(4, &workers), 0, cleanup, "Failed to initialize workers");

   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_directory(-1, dir_path, workers, NULL), 0, cleanup, "pgmoneta_encrypt_directory failed");
   pgmoneta_workers_wait(workers);

   MCTF_ASSERT_INT_EQ(pgmoneta_decrypt_directory(-1, dir_path, workers, NULL), 0, cleanup, "pgmoneta_decrypt_directory failed");
   pgmoneta_workers_wait(workers);

   for (int i = 0; i < num_files; i++)
   {
      pgmoneta_snprintf(plain_path, sizeof(plain_path), "%s/file_%d.dat", dir_path, i);
      pgmoneta_snprintf(aes_path, sizeof(aes_path), "%s/file_%d.dat.aes", dir_path, i);
      pgmoneta_snprintf(expected, sizeof(expected), "pgmoneta-dir-test-%d", i);

      MCTF_ASSERT(pgmoneta_exists(plain_path), cleanup, "Decrypted file %s should exist", plain_path);
      MCTF_ASSERT(!pgmoneta_exists(aes_path), cleanup, "Encrypted file %s should not remain", aes_path);

      memset(actual, 0, sizeof(actual));
      f = fopen(plain_path, "rb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to open %s", plain_path);
      MCTF_ASSERT(fread(actual, 1, sizeof(actual) - 1, f) == strlen(expected), cleanup, "wrong decrypted size for %s", plain_path);
      fclose(f);
      f = NULL;

      MCTF_ASSERT_STR_EQ(actual, expected, cleanup, "decrypted content mismatch for %s", plain_path);
   }

cleanup:
   if (f)
   {
      fclose(f);
   }
   if (workers != NULL)
   {
      pgmoneta_workers_destroy(workers);
   }
   if (dir_path[0] != '\0')
   {
      pgmoneta_delete_directory(dir_path);
   }
   pgmoneta_test_teardown_encryption_env(&env);
   MCTF_FINISH();
}
