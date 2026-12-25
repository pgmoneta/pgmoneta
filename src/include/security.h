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

#ifndef PGMONETA_SECURITY_H
#define PGMONETA_SECURITY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <pgmoneta.h>
#include <deque.h>

#include <stdlib.h>
#include <openssl/ssl.h>

/* Largest SCRAM-SHA-256 iteration count we accept; caps the PBKDF2 work a peer
 * can force on us. Well above PostgreSQL's default of 4096. */
#define SCRAM_MAX_ITERATIONS 100000

/** @struct hasher
 * Defines a hasher
 */
struct hasher
{
   char* hash;                              /**< The hash algorithm */
   uint32_t hash_len;                       /**< The hash length */
   EVP_MD_CTX* md_ctx;                      /**< The context */
   const EVP_MD* md;                        /**< The hasher instance */
   unsigned char md_value[EVP_MAX_MD_SIZE]; /**< The hash value */
};

/**
 * Authenticate a user
 * @param server The server
 * @param database The database
 * @param username The username
 * @param password The password
 * @param replication Is replication enabled
 * @param ssl The resulting SSL structure
 * @param fd The resulting socket
 * @return AUTH_SUCCESS, AUTH_BAD_PASSWORD or AUTH_ERROR
 */
int
pgmoneta_server_authenticate(int server, char* database, char* username, char* password, bool replication, SSL** ssl, int* fd);

/**
 * Authenticate a remote management user
 * @param client_fd The descriptor
 * @param address The client address
 * @param client_ssl The client SSL context
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_remote_management_auth(int client_fd, char* address, SSL** client_ssl);

/**
 * Connect using SCRAM-SHA256
 * @param username The user name
 * @param password The password
 * @param server_fd The descriptor
 * @param s_ssl The SSL context
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_remote_management_scram_sha256(char* username, char* password, int server_fd, SSL** s_ssl);

/**
 * Get the master key
 * @param masterkey The master key
 * @param masterkey_length The length of the master key
 * @param master_salt The master salt
 * @param master_salt_length The length of the master salt
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_get_master_key(char** masterkey, size_t* masterkey_length, unsigned char** master_salt, size_t* master_salt_length);

/**
 * SASLprep a password per RFC 4013
 * @param password The password
 * @param password_prep The prepared password
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_sasl_prep(char* password, char** password_prep);

/**
 * Generate a SCRAM nonce
 * @param nounce The generated nonce
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_generate_nounce(char** nounce);

/**
 * Generate a SCRAM salt
 * @param salt The generated salt
 * @param size The salt size
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_generate_salt(char** salt, int* size);

/**
 * Compute the SCRAM-SHA-256 client proof
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_client_proof(char* password, char* salt, int salt_length, int iterations,
                      char* client_first_message_bare, size_t client_first_message_bare_length,
                      char* server_first_message, size_t server_first_message_length,
                      char* client_final_message_wo_proof, size_t client_final_message_wo_proof_length,
                      unsigned char** result, size_t* result_length);

/**
 * Compute the SCRAM-SHA-256 server signature
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_server_signature(char* password, char* salt, int salt_length, int iterations,
                          char* server_key, int server_key_length,
                          char* client_first_message_bare, size_t client_first_message_bare_length,
                          char* server_first_message, size_t server_first_message_length,
                          char* client_final_message_wo_proof, size_t client_final_message_wo_proof_length,
                          unsigned char** result, size_t* result_length);

/**
 * Clear the security cache
 */
void
pgmoneta_clear_security_cache(void);

/**
 * Is the TLS configuration valid
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_tls_valid(void);

/**
 * Generate SHA256 for a file
 * @param filename The file path
 * @param sha256 The hash value
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_create_sha256_file(char* filename, char** sha256);

/**
 * Generate SHA512 for a file
 * @param filename The file path
 * @param sha512 The hash value
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_create_sha512_file(char* filename, char** sha512);

/**
 * Update the SHA512 hash for a specific file in the backup.sha512 file
 * @param root_dir The root directory of the backup
 * @param filename The relative path of the file to update
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_update_sha512(char* root_dir, char* filename);

/**
 * Update the SHA512 hashes of the files that are links into a backup that was
 * rolled up. Its backup.sha512.old has the hashes from before the roll up, and
 * only a file with that hash gets the hash in its backup.sha512
 * @param root_dir The root directory of the backup
 * @param linked_dir The root directory of the backup the links point into
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_update_linked_sha512(char* root_dir, char* linked_dir);

/**
 * Generate SHA256 for a string.
 * @param filename The string.
 * @param sha256 The hash value.
 * @return 0 upon success, otherwise 1.
 */
int
pgmoneta_generate_string_sha256_hash(char* string, char** sha256);

/**
 * Generate HMAC by using the SHA256 algorithm for a string.
 * @param key The key.
 * @param key_length The length of the key.
 * @param value The value.
 * @param value_length The length of the value.
 * @param hmac The digest.
 * @param hmac_length The length of the digest.
 * @return 0 upon success, otherwise 1.
 */
int
pgmoneta_generate_string_hmac_sha256_hash(char* key, int key_length, char* value,
                                          int value_length, unsigned char** hmac,
                                          int* hmac_length);

/**
 * Generate CRC32C for a buffer
 * @param buffer The buffer
 * @param size The size of the buffer
 * @param crc_buff The hash value
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_create_crc32c_buffer(void* buffer, size_t size, uint32_t* crc_buf);

/**
 * @param path The file path.
 * @param crc The hash value.
 * @return 0 upon success, otherwise 1.
 */
int
pgmoneta_create_crc32c_file(char* path, char** crc);

/**
 * Close a SSL structure
 * @param ssl The SSL structure
 */
void
pgmoneta_close_ssl(SSL* ssl);

/**
 * Create a SSL context
 * @param client True if client, false if server
 * @param ctx The SSL context
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_create_ssl_ctx(bool client, SSL_CTX** ctx);

/**
 * Create a SSL server
 * @param ctx The SSL context
 * @param key The key file path
 * @param cert The certificate file path
 * @param root The root file path
 * @param socket The socket
 * @param ssl The SSL structure
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_create_ssl_server(SSL_CTX* ctx, char* key, char* cert, char* root, int socket, SSL** ssl);

/**
 * Extract server parameters received during the latest authentication
 * @param server_parameters The resulting non-thread-safe deque
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_extract_server_parameters(struct deque** server_parameters);

/**
 * Initialize a CRC32C checksum
 * @param crc The CRC32C value to initialize
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_init_crc32c(uint32_t* crc);

/**
 * Compare two CRC32C values
 * @param c1 First CRC32C value
 * @param c2 Second CRC32C value
 * @return true if equal, otherwise false
 */
bool
pgmoneta_compare_crc32c(uint32_t c1, uint32_t c2);

/**
 * Finalize a CRC32C checksum
 * @param crc The CRC32C value to finalize
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_finalize_crc32c(uint32_t* crc);

/**
 * Create a hasher
 * @param algorithm The algorithm
 * @param hasher [out] The hasher
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_hasher_create(char* algorithm, struct hasher** hasher);

/**
 * Destroy a haser
 * @param hasher The haser
 */
void
pgmoneta_hasher_destroy(struct hasher* hasher);

/**
 * Update hasher with new input
 * @param hasher The hasher
 * @param buffer The input buffer
 * @param size The input buffer data size
 * @param last_chunk If current input is the last chunk
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_hasher_update(struct hasher* hasher, void* buffer, size_t size, bool last_chunk);

#ifdef __cplusplus
}
#endif

#endif
