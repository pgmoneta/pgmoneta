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

#ifndef PGMONETA_MIGRATION_H
#define PGMONETA_MIGRATION_H

#ifdef __cplusplus
extern "C" {
#endif

#include <art.h>
#include <json.h>

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/**
 * Migrate backups from other tools to pgmoneta
 * @param backup_id The source backup ID
 * @param server The server
 * @param workspace The workspace directory
 * @param dry_run Only check that the backup can be migrated, write nothing
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migrate(char* backup_id, char* server, char* workspace, bool dry_run);

/**
 * Migrate backups from pgbackrest. Backups and WAL that are already in the
 * target base directory are never changed, and a failed migration removes
 * only what it wrote
 * @param source_data_dir The source backup data directory
 * @param source_wal_dir The source WAL directory
 * @param target_base_dir The target base directory
 * @param backup_id The source backup ID
 * @param server The server
 * @param workspace The workspace directory
 * @param dry_run Only check that the backup can be migrated, write nothing
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migrate_pgbackrest(char* source_data_dir, char* source_wal_dir, char* target_base_dir, char* backup_id, char* server, char* workspace, bool dry_run);

/**
 * Migrate backups from Barman. Backups and WAL that are already in the
 * target base directory are never changed, and a failed migration removes
 * only what it wrote
 * @param source_data_dir The Barman base directory of the server
 * @param source_wal_dir The Barman WAL directory of the server
 * @param target_base_dir The target base directory
 * @param backup_id The source backup ID
 * @param server The server
 * @param workspace The workspace directory
 * @param dry_run Only check that the backup can be migrated, write nothing
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migrate_barman(char* source_data_dir, char* source_wal_dir, char* target_base_dir, char* backup_id, char* server, char* workspace, bool dry_run);

/**
 * Get the backup and WAL directories of a server in the target base directory
 * @param target_base_dir The target base directory
 * @param server The server
 * @param target_data_dir [out] The backup directory
 * @param target_wal_dir [out] The WAL directory
 */
void
pgmoneta_migration_target_dirs(char* target_base_dir, char* server, char** target_data_dir, char** target_wal_dir);

/**
 * Get the pgmoneta label of a migrated backup
 * @param start_time The start time of the backup
 * @return The label, or NULL upon failure
 */
char*
pgmoneta_migration_label(time_t start_time);

/**
 * Get the timeline of a WAL segment name
 * @param wal_name The WAL segment name
 * @param tli [out] The timeline
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_timeline(char* wal_name, uint32_t* tli);

/**
 * Copy the staged WAL that the target doesn't have yet
 * @param staging_wal_dir The staging WAL directory
 * @param target_wal_dir The target WAL directory
 * @param created_wal The files written
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_publish_wal(char* staging_wal_dir, char* target_wal_dir, struct art* created_wal);

/**
 * Compress and encrypt the migrated WAL as configured
 * @param created_wal The files written, updated to the new names
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_compress_encrypt_wal(struct art** created_wal);

/**
 * Remove what a failed migration wrote
 * @param created The paths written
 * @param directories Whether the paths are directories
 */
void
pgmoneta_migration_delete_created(struct art* created, bool directories);

/**
 * Add the WAL of a backup to its pg_wal, and its WAL ranges to the manifest
 * @param start_tli The start timeline
 * @param stop_tli The stop timeline
 * @param wal_dir The staged WAL directory
 * @param target_backup_data_path The data directory of the backup
 * @param wal_start The first WAL segment
 * @param wal_stop The last WAL segment
 * @param lsn_start The start LSN
 * @param lsn_stop The stop LSN
 * @param pg_manifest The PostgreSQL manifest
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_pg_wal(uint32_t start_tli, uint32_t stop_tli, char* wal_dir, char* target_backup_data_path, char* wal_start, char* wal_stop, char* lsn_start, char* lsn_stop, struct json* pg_manifest);

/**
 * Add the version and system identifier to the PostgreSQL manifest
 * @param major_version The PostgreSQL major version
 * @param system_id The system identifier
 * @param pg_manifest The PostgreSQL manifest
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_manifest_info(uint64_t major_version, uint64_t system_id, struct json* pg_manifest);

/**
 * Write the PostgreSQL manifest of a backup
 * @param target_backup_data_path The data directory of the backup
 * @param pg_manifest The PostgreSQL manifest
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_migration_write_manifest(char* target_backup_data_path, struct json* pg_manifest);

#ifdef __cplusplus
}
#endif

#endif