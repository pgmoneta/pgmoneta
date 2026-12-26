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

#ifndef PGMONETA_AES_H
#define PGMONETA_AES_H

#ifdef __cplusplus
extern "C" {
#endif

#define PBKDF2_ITERATIONS  600000
#define PBKDF2_SALT_LENGTH 16
#define GCM_TAG_LENGTH     16
#define AES_GCM_IV_LENGTH  12

/* An encrypted file or stream starts with a format byte: the format version
 * in the high 4 bits and the ENCRYPTION_* mode in the low 4 bits, followed
 * by the salt and the IV. The GCM tag is at the end. */
#define ENCRYPTION_FORMAT_VERSION 1
#define ENCRYPTION_HEADER_LENGTH  (1 + PBKDF2_SALT_LENGTH + AES_GCM_IV_LENGTH)

#include <pgmoneta.h>
#include <json.h>
#include <workers.h>

#include <openssl/ssl.h>

/** @struct encryptor
 * Defines an encryptor
 */
struct encryptor
{
   /**
    * Encrypt callback
    * @param encryptor The encryptor
    * @param in_buf The input buffer
    * @param in_size The input buffer data size
    * @param last_chunk If current input is the last chunk
    * @param out_buf [out] The output buffer, owned by the encryptor.
    *        Valid until the next encrypt/decrypt call or close().
    *        Caller must not free this buffer.
    * @param out_size [out] The output buffer data size
    * @return 0 upon success, 1 if otherwise
    */
   int (*encrypt)(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);

   /**
    * Decrypt callback
    * @param encryptor The encryptor
    * @param in_buf The input buffer
    * @param in_size The input buffer data size
    * @param last_chunk If current input is the last chunk
    * @param out_buf [out] The output buffer, owned by the encryptor.
    *        Valid until the next encrypt/decrypt call or close().
    *        Caller must not free this buffer.
    * @param out_size [out] The output buffer data size
    * @return 0 upon success, 1 if otherwise
    */
   int (*decrypt)(struct encryptor* encryptor, void* in_buf, size_t in_size, bool last_chunk, void** out_buf, size_t* out_size);

   /**
    * Close the encryptor, this does not free encryptor
    * @param encryptor The encryptor
    */
   void (*close)(struct encryptor* encryptor);

   /**
    * Reset the encryptor state for the next file in the stream, keeping cached key/salt
    * @param encryptor The encryptor
    */
   void (*reset)(struct encryptor* encryptor);
};

/**
 * Create an encryptor
 * @param encryption_type The encryption type
 * @param encryptor [out] The encryptor
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_encryptor_create(int encryption_type, struct encryptor** encryptor);

/**
 * Destroy an encryptor
 * @param encryptor The encryptor
 */
void
pgmoneta_encryptor_destroy(struct encryptor* encryptor);

/**
 * Encrypt a string
 * @param plaintext The string
 * @param password The master password
 * @param password_length The length of the master password
 * @param ciphertext The ciphertext output
 * @param ciphertext_length The length of the ciphertext
 * @param mode The encryption mode
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_encrypt(char* plaintext, char* password, size_t password_length, char** ciphertext, int* ciphertext_length, int mode);

/**
 * Decrypt a string
 * @param ciphertext The string
 * @param ciphertext_length The length of the ciphertext
 * @param password The master password
 * @param password_length The length of the master password
 * @param plaintext The plaintext output
 * @param mode The decryption mode
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_decrypt(char* ciphertext, int ciphertext_length, char* password, size_t password_length, char** plaintext, int mode);

/**
 * Encrypt a directory
 * @param server The server index for progress tracking, or -1 to disable
 * @param d The directory
 * @param workers The optional workers
 * @param excludes The optional excludes
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_encrypt_directory(int server, char* d, struct workers* workers, struct deque* excludes);

/**
 * Clear the thread-local AES cache securely
 */
void
pgmoneta_clear_aes_cache(void);

/**
 * Set the master salt for the high-iteration KDF
 * @param salt The 16-byte salt
 */
void
pgmoneta_set_master_salt(unsigned char* salt);

/**
 * Decrypt a directory
 * @param server The server index for progress tracking, or -1 to disable
 * @param d The directory
 * @param workers The optional workers
 * @param excludes The optional excludes
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_decrypt_directory(int server, char* d, struct workers* workers, struct deque* excludes);

/**
 * Encrypt a single file, also remove the original file
 * @param ssl The SSL
 * @param client_fd The client descriptor
 * @param compression The compress method for wire protocol
 * @param encryption The encrypt method for wire protocol
 * @param payload The payload of the request
 */
void
pgmoneta_encrypt_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload);

/**
 * Encrypt a single file, also remove the original file
 * @param from The from file
 * @param to The to file
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_encrypt_file(char* from, char* to, struct workers* workers);

/**
 * Encrypt a file using the specified mode and remove the source on success.
 * @param from The source file.
 * @param to The destination file.
 * @param mode The encryption mode.
 * @return 0 on success, otherwise 1.
 */
int
pgmoneta_encrypt_file_with_mode(char* from, char* to, int mode);

/**
 * Decrypt a single file, also remove the original file
 * @param from The from file
 * @param to The to file
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_decrypt_file(char* from, char* to, struct workers* workers);

/**
 * Decrypt a single file, also remove encrypted file
 * @param ssl The SSL
 * @param client_fd The client descriptor
 * @param compression The compress method for wire protocol
 * @param encryption The encrypt method for wire protocol
 * @param payload The payload of the request
 */
void
pgmoneta_decrypt_request(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload);

/**
 *
 * Encrypt a buffer
 * @param origin_buffer The original buffer
 * @param origin_size The size of the buffer
 * @param enc_buffer The result buffer
 * @param enc_size The result buffer size
 * @param mode The aes mode
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_encrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** enc_buffer, size_t* enc_size, int mode);

/**
 *
 * Decrypt a buffer
 * @param origin_buffer The original buffer
 * @param origin_size The size of the buffer
 * @param dec_buffer The result buffer
 * @param dec_size The result buffer size
 * @param mode The aes mode
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_decrypt_buffer(unsigned char* origin_buffer, size_t origin_size, unsigned char** dec_buffer, size_t* dec_size, int mode);

/**
 * Is the file encrypted
 * @param file_path The file path
 * @return True if encrypted, otherwise false
 */
bool
pgmoneta_is_encrypted(char* file_path);

/**
 * Get the format byte that starts a file or stream encrypted with a mode
 * @param mode The encryption mode (ENCRYPTION_AES_*)
 * @return The format byte
 */
unsigned char
pgmoneta_encryption_format_byte(int mode);

/**
 * Get the encryption mode from the format byte of an encrypted file or stream
 * @param format_byte The format byte
 * @param mode [out] The encryption mode (ENCRYPTION_AES_*)
 * @return 0 upon success, otherwise 1 when the byte isn't a supported format
 */
int
pgmoneta_encryption_mode_from_format(unsigned char format_byte, int* mode);

#define AES_CBC_SALTED_MAGIC      "Salted__"
#define AES_CBC_SALTED_MAGIC_SIZE 8
#define AES_CBC_SALT_SIZE         8

/**
 * Derive an AES-256-CBC key and IV from a passphrase and salt using
 * EVP_BytesToKey with a single round, as used by pgBackRest
 * @param digest The digest name, or NULL for SHA-1
 * @param salt The salt (AES_CBC_SALT_SIZE bytes), or NULL for no salt
 * @param passphrase The passphrase
 * @param passphrase_length The length of the passphrase
 * @param key The derived key (32 bytes)
 * @param iv The derived IV (16 bytes)
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_cbc_derive_key_iv(char* digest, unsigned char* salt,
                           unsigned char* passphrase, size_t passphrase_length,
                           unsigned char* key, unsigned char* iv);

/**
 * Decrypt an AES-256-CBC buffer with an explicit key and IV
 * @param key The key (32 bytes)
 * @param iv The IV (16 bytes)
 * @param in The ciphertext
 * @param in_size The ciphertext size
 * @param out The plaintext, owned by the caller
 * @param out_size The plaintext size
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_cbc_decrypt_buffer(unsigned char* key, unsigned char* iv,
                            unsigned char* in, size_t in_size,
                            unsigned char** out, size_t* out_size);

/**
 * Decrypt an AES-256-CBC file with an explicit key and IV, keeping the source file
 * @param key The key (32 bytes)
 * @param iv The IV (16 bytes)
 * @param from The encrypted file
 * @param to The destination file
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_cbc_decrypt_file(unsigned char* key, unsigned char* iv,
                          char* from, char* to);

/**
 * Decrypt a pgBackRest encrypted buffer: read the salt from the header,
 * derive the key/IV from the passphrase and decrypt
 * @param digest The digest name, or NULL for SHA-1
 * @param raw If true the header is a bare salt, otherwise "Salted__" followed by the salt
 * @param passphrase The passphrase
 * @param passphrase_length The length of the passphrase
 * @param in The enveloped ciphertext
 * @param in_size The enveloped ciphertext size
 * @param out The plaintext, owned by the caller
 * @param out_size The plaintext size
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_cbc_decrypt_salted_buffer(char* digest, bool raw,
                                   unsigned char* passphrase, size_t passphrase_length,
                                   unsigned char* in, size_t in_size,
                                   unsigned char** out, size_t* out_size);

/**
 * Decrypt a pgBackRest encrypted file: read the salt from the header,
 * derive the key/IV from the passphrase and decrypt, keeping the source file
 * @param digest The digest name, or NULL for SHA-1
 * @param raw If true the header is a bare salt, otherwise "Salted__" followed by the salt
 * @param passphrase The passphrase
 * @param passphrase_length The length of the passphrase
 * @param from The encrypted file
 * @param to The destination file
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_cbc_decrypt_salted_file(char* digest, bool raw,
                                 unsigned char* passphrase, size_t passphrase_length,
                                 char* from, char* to);

#ifdef __cplusplus
}
#endif

#endif
