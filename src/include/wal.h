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

#ifndef PGMONETA_WAL_H
#define PGMONETA_WAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <pgmoneta.h>

#include <ev.h>
#include <stdint.h>
#include <stdlib.h>

/** @struct timeline_history
 * Defines a timeline history
 */
struct timeline_history
{
   uint32_t parent_tli;           /**< the previous timeline current timeline switched off from */
   uint32_t switchpos_hi;         /**< the high 32 bit in decimal of xlog pos where the switch happened */
   uint32_t switchpos_lo;         /**< the low 32 bit in decimal of xlog pos where the switch happened */
   struct timeline_history* next; /**< the next history entry */
};

/**
 * @brief Enum representing types of PostgreSQL objects
 */
typedef enum {
   OBJ_TABLESPACE, /**< Tablespace object */
   OBJ_DATABASE,   /**< Database object */
   OBJ_RELATION    /**< Relation (table/view) object */
} object_type;

/**
 * @brief Structure representing OID mapping for PostgreSQL objects
 */
typedef struct
{
   int oid;          /**< Object identifier (OID) */
   object_type type; /**< Type of object (tablespace/database/relation) */
   char* name;       /**< Name of the object (read-only) */
} oid_mapping;

/**
 * Receive WAL
 * @param srv The server index
 * @param argv The argv
 */
void
pgmoneta_wal(int srv, char** argv);

/**
 * Classify a WAL start-point ErrorResponse as a "not in history" error.
 *
 * Returns true if and only if the PostgreSQL ErrorResponse M-field text
 * indicates that the requested WAL start point is not in the server's
 * history (PostgreSQL walsender.c message:
 * "requested starting point %X/%X on timeline %u is not in this server's
 * history").  Returns false for NULL, empty string, or any other message.
 *
 * @note <stdbool.h> is available through the existing pgmoneta.h include.
 *
 * @param message The ErrorResponse M-field text (may be NULL)
 * @return true if the message matches the history-start-point error; false otherwise
 */
bool
pgmoneta_wal_is_history_start_error(const char* message);

/**
 * Find where to resume streaming: in the newest segment if it is .partial,
 * otherwise at the next one. Files that are not WAL segments are skipped.
 * @param basedir The WAL directory
 * @param segsize The WAL segment size
 * @param timeline The timeline, or 0 when the directory holds no segment
 * @param high32 The high 32 bits of the start LSN
 * @param low32 The low 32 bits of the start LSN
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_wal_find_streaming_start(char* basedir, int segsize, uint32_t* timeline, uint32_t* high32, uint32_t* low32);

/**
 * Find and extract the history info from .history file of given server and timeline
 * @param srv The server index
 * @param tli The timeline
 * @param history [out] the history info
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_get_timeline_history(int srv, uint32_t tli, struct timeline_history** history);

/**
 * Free the history
 * @param history The history
 */
void
pgmoneta_free_timeline_history(struct timeline_history* history);

/**
 * @brief Read OID mappings from PostgreSQL server
 *
 * Executes SQL queries to retrieve OID mappings for tablespaces, databases,
 * and relations. Populates global oidMappings array.
 *
 * @param server_index Index of the server
 * @return 0 on success, 1 on failure
 */
int
pgmoneta_read_mappings_from_server(int server_index);

/**
 * @brief Read OID mappings from JSON file
 *
 * @param mappings_path Path to JSON file with format:
 * ```json
 * {
 *    "tablespaces": [
 *       {"name1": "oid1"},
 *       {"name2": "oid2"},
 *        ...
 *    ],
 *    "databases": [
 *       {"name1": "oid1"},
 *       {"name2": "oid2"},
 *       ...
 *    ],
 *    "relations": [
 *       {"name1": "oid1"},
 *       {"name2": "oid2"},
 *       ...
 *    ],
 * }
 * ```
 * @endcode
 * @return 0 on success, 1 on failure
 */
int
pgmoneta_read_mappings_from_json(char* mappings_path);

/**
 * @brief Get tablespace name by OID
 * @param oid Tablespace OID to lookup
 * @param name [out] Tablespace name
 * @return 0 on success, 1 on failure
 * @note Name will be tablespace name or provided oid if not found
 */
int
pgmoneta_get_tablespace_name(int oid, char** name);

/**
 * @brief Get database name by OID
 * @param oid Database OID to lookup
 * @param name [out] Database name
 * @return 0 on success, 1 on failure
 * @note Name will be database name or provided oid if not found
 */
int
pgmoneta_get_database_name(int oid, char** name);

/**
 * @brief Get relation name by OID
 * @param oid Relation OID to lookup
 * @param name [out] Relation name
 * @return 0 on success, 1 on failure
 * @note Name will be relation name (schema-qualified) or provided oid if not found
 */
int
pgmoneta_get_relation_name(int oid, char** name);

/**
 * @brief Get tablespace OID by name
 *
 * @param name Tablespace name to lookup
 * @param oid [out] Tablespace OID
 * @return 0 on success, 1 on failure
 * @note OID will be tablespace OID or provided name if not found
 */
int
pgmoneta_get_tablespace_oid(char* name, char** oid);

/**
 * @brief Get database OID by name
 *
 * @param name Database name to lookup
 * @param oid [out] Database OID
 * @return 0 on success, 1 on failure
 * @note OID will be database OID or provided name if not found
 */
int
pgmoneta_get_database_oid(char* name, char** oid);

/**
 * @brief Get relation OID by name
 *
 * @param name Relation name to lookup
 * @param oid [out] Relation OID
 * @return 0 on success, 1 on failure
 * @note OID will be relation OID or provided name if not found
 */
int
pgmoneta_get_relation_oid(char* name, char** oid);

/**
 * WAL compress/encrypt
 * @param srv The server
 * @param argv The argv
 * @param wal_file The WAL file name (optional)
 */
void
pgmoneta_wal_server_compress_encrypt(int srv, char** argv, char* wal_file);

#ifdef __cplusplus
}
#endif

#endif
