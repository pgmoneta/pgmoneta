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

#include <stdbool.h>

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
 * Check whether a filename matches a WAL filename supported by the pgBackRest
 * archive migration path.
 * @param file_name The filename to check
 * @return true if the filename is a supported WAL archive entry, false otherwise
 */
bool
pgmoneta_is_pgbackrest_wal_file(char* file_name);

#ifdef __cplusplus
}
#endif

#endif
