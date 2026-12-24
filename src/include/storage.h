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

#ifndef PGMONETA_STORAGE_H
#define PGMONETA_STORAGE_H

#ifdef __cplusplus
extern "C" {
#endif

/* pgmoneta */
#include <pgmoneta.h>
#include <info.h>
#include <workflow.h>

/* system */
#include <libssh/libssh.h>
#include <libssh/sftp.h>

/**
 * Storage engine capabilities
 */
#define STORAGE_CAP_ATOMIC_RENAME (1 << 0) /**< Atomic rename (SSH) */
#define STORAGE_CAP_RANGE_GET     (1 << 1) /**< Range reads (S3, Azure) */
#define STORAGE_CAP_BATCH_DELETE  (1 << 2) /**< Batch delete (S3) */
#define STORAGE_CAP_MULTIPART     (1 << 3) /**< Multipart upload (S3) */
#define STORAGE_CAP_PARALLEL_SAFE (1 << 4) /**< Parallel-safe upload (S3, Azure) */

/**
 * Create a workflow for the local storage engine
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_local(void);

/**
 * Create a workflow for the SSH storage engine
 * @param workflow_type The workflow type
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_ssh(int workflow_type);

/**
 * Create a workflow for the S3 storage engine
 * @param workflow_type The workflow type
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_s3(int workflow_type);

/**
 * List backup labels available in the configured storage engine.
 *
 * @param server The server index
 * @param labels The resulting deque of backup labels
 * @return 0 on success, otherwise 1
*/
int
pgmoneta_storage_list_backup_labels(int server, struct deque** labels);

/**
 * Verify a backup label in the configured storage engine.
 *
 * This is backend-specific scheduled verification, not necessarily full
 * file-content verification. For S3 this verifies metadata integrity and
 * manifest-listed object presence without downloading data objects. For Azure
 * this checks that every manifest-listed blob exists in the container.
 *
 * @param server The server index
 * @param backup_info The backup info
 * @return 0 on success, otherwise 1
*/
int
pgmoneta_storage_verify_backup(int server, struct backup* backup_info);

/**
 * Create a workflow for the Azure storage engine
 * @param workflow_type The workflow type
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_azure(int workflow_type);

/**
 * List backup labels stored in the Azure container for a server.
 * @param server The server index
 * @param labels The resulting deque of backup labels
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_azure_list_backup_prefixes(int server, struct deque** labels);

/**
 * Verify a backup against the Azure storage engine.
 *
 * Checks that every manifest-listed blob exists in the container. The local
 * data/ directory is normally removed after upload, so this does not hash
 * local files.
 *
 * @param server The server index
 * @param backup_info The backup info
 * @return 0 on success, otherwise 1
 */
int
azure_verify_backup(int server, struct backup* backup_info);

/**
 * Verify a GCS-only backup by checking that every object exists
 *
 * @param server The server index
 * @param backup_info The backup info
 * @return 0 on success, otherwise 1
 */
int
gcs_verify_backup(int server, struct backup* backup_info);

/**
 * Create a workflow for the GCS storage engine
 * @param workflow_type The workflow type
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_gcs(int workflow_type);

/**
 * Create a workflow for the remote storage engines
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_remote(void);

/**
 * Create a workflow that deletes a backup from every configured remote storage engine
 * @return The workflow
 */
struct workflow*
pgmoneta_storage_create_remote_delete(void);

/**
 * Stage a backup from the given remote storage engine into a temporary directory in the workspace
 * @param server The server index
 * @param engine_flag The storage engine to download from (STORAGE_ENGINE_S3, STORAGE_ENGINE_AZURE, STORAGE_ENGINE_GCS)
 * @param label The backup label
 * @param root The staging root holding <label>/, set even on failure; the caller deletes and frees it
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_download(int server, int engine_flag, char* label, char** root);

/**
 * Stage a backup chain from the first configured remote storage engine that supports downloads
 * @param server The server index
 * @param backup The backup metadata
 * @param nodes The workflow nodes (updated with staged paths and NODE_STAGED_ROOT)
 * @param staging Output staging root (unstaged and freed by caller), or NULL if local data is present
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_stage_backup(int server, struct backup* backup, struct art* nodes, char** staging);

/**
 * Download a backup from a specific remote storage engine into an existing staging root directory
 * @param server The server index
 * @param engine_flag The storage engine flag (e.g. STORAGE_ENGINE_AZURE)
 * @param label The backup label
 * @param staging_root The pre-created staging root directory (ending with '/')
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_download_into(int server, int engine_flag, char* label, const char* staging_root);

/**
 * Download a single relative file for a backup from configured remote storage
 * @param server The server index
 * @param label The backup label
 * @param relative_path The path relative to the backup directory (e.g. "data/backup_label")
 * @param local_path The destination path on local disk
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_download_file(int server, char* label, char* relative_path, char* local_path);

/**
 * Ensure a relative file for a backup is available locally, staging it into a temporary
 * workspace directory from remote storage when absent from local disk
 * @param server The server index
 * @param label The backup label
 * @param relative_path The path relative to the backup directory (e.g. "data/backup_label")
 * @param local_path The expected path in the local catalog
 * @param staged_dir Output temporary staging directory ending with '/' (delete/free by caller), or NULL
 * @param staged_path Output path to use (either copy of local_path or file inside staged_dir)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_stage_file(int server, char* label, char* relative_path, char* local_path,
                                   char** staged_dir, char** staged_path);

/**
 * Load backup metadata from the local catalog, falling back to staged_root if needed
 * @param server The server index
 * @param staged_root Optional staging root directory, or NULL
 * @param label The backup label
 * @param backup Output backup struct
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_load_backup_info(int server, const char* staged_root, char* label, struct backup** backup);

/**
 * Resolve a path under a backup directory in the local catalog, falling back to staged_root if missing
 * @param server The server index
 * @param staged_root Optional staging root directory, or NULL
 * @param label The backup label
 * @param relative_path Path relative to the backup directory (e.g. "backup.sha512" or "data/pg_control")
 * @param root Optional output backup directory (<base>/<label>/)
 * @param path Output full file path (<base>/<label>/<relative_path>)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_resolve_backup_path(int server, const char* staged_root, char* label,
                                            const char* relative_path, char** root, char** path);

/**
 * Tear down a remote staging directory and clear NODE_STAGED_ROOT from nodes
 * @param nodes Workflow nodes containing NODE_STAGED_ROOT (may be NULL)
 * @param staging Pointer to staging path pointer (deleted, freed, set to NULL)
 */
void
pgmoneta_storage_remote_unstage(struct art* nodes, char** staging);

/**
 * Remove a backup from the remote storage engines
 * @param server The server index
 * @param label The backup label
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_cleanup(int server, char* label);

/**
 * Open WAL shipping file in remote ssh server
 * @param srv The server index
 * @param filename WAL file name
 * @param segsize WAL segment size
 * @param sftp_file WAL streaming file
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_sftp_wal_open(int server, char* filename, int segsize, sftp_file* file);

/**
 * Write a buffer to a file in the remote ssh server. A single sftp_write()
 * can write less than requested, as it is limited by the maximum packet
 * size of the server, so write until everything is sent
 * @param file The file
 * @param data The data
 * @param length The length of the data
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_sftp_write(sftp_file file, char* data, size_t length);

/**
 * Close WAL shipping file in remote ssh server
 * @param srv The server index
 * @param filename WAL file name
 * @param partial Completed segment or not
 * @param sftp_file WAL streaming file
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_sftp_wal_close(int server, char* filename, bool partial, sftp_file* file);

/**
 * Ship a WAL file to the S3 storage engine
 * @param server The server index
 * @param wal_dir Local directory holding the WAL file
 * @param filename The WAL file name (without .partial)
 * @param partial True to ship <filename>.partial, false to ship <filename>
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_s3_wal_ship(int server, char* wal_dir, char* filename, bool partial);

/**
 * Remove a stale .partial WAL object from the S3 storage engine
 * @param server The server index
 * @param filename The WAL file name (without .partial)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_s3_wal_delete_partial(int server, char* filename);

/**
 * Delete WAL objects older than srv_wal from the S3 storage engine
 * @param server The server index
 * @param srv_wal Oldest WAL segment to keep, or NULL to delete all non-.partial segments
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_s3_wal_delete_older_than(int server, char* srv_wal);

/**
 * Ship a WAL file to the Azure storage engine
 * @param server The server index
 * @param wal_dir Local directory holding the WAL file
 * @param filename The WAL file name (without .partial)
 * @param partial True to ship <filename>.partial, false to ship <filename>
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_azure_wal_ship(int server, char* wal_dir, char* filename, bool partial);

/**
 * Remove a stale .partial WAL blob from the Azure storage engine
 * @param server The server index
 * @param filename The WAL file name (without .partial)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_azure_wal_delete_partial(int server, char* filename);

/**
 * Delete WAL blobs older than srv_wal from the Azure storage engine
 * @param server The server index
 * @param srv_wal Oldest WAL segment to keep, or NULL to delete all non-.partial segments
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_azure_wal_delete_older_than(int server, char* srv_wal);

/**
 * Ship a WAL file to all enabled remote object storage engines (S3, Azure)
 * @param server The server index
 * @param wal_dir Local directory holding the WAL file
 * @param filename The WAL file name (without .partial)
 * @param partial True to ship <filename>.partial, false to ship <filename>
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_wal_ship(int server, char* wal_dir, char* filename, bool partial);

/**
 * Remove a stale .partial WAL file from all enabled remote object storage engines
 * @param server The server index
 * @param filename The WAL file name (without .partial)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_wal_delete_partial(int server, char* filename);

/**
 * Delete WAL files older than srv_wal from enabled remote object storage engines
 * @param server The server index
 * @param srv_wal Oldest WAL segment to keep, or NULL to delete all non-.partial segments
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_storage_remote_wal_delete_older_than(int server, char* srv_wal);

/**
 * Decide whether a remote WAL object/blob name is older than srv_wal
 * @param name Full remote object key/blob name or basename
 * @param srv_wal Oldest WAL segment to retain, or NULL
 * @return true if the WAL segment should be deleted, otherwise false
 */
bool
pgmoneta_wal_segment_is_older(const char* name, const char* srv_wal);

/**
 * Check if a storage engine is enabled in the current configuration
 * @param engine The storage engine flag (e.g. STORAGE_ENGINE_LOCAL, STORAGE_ENGINE_S3)
 * @return true if enabled, otherwise false
 */
bool
pgmoneta_is_storage_engine_enabled(int engine);

/**
 * Delete all S3 objects under a backup prefix (S3 storage engine cleanup)
 * @param server The server index
 * @param label The backup label (prefix)
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_s3_cleanup(int server, char* label);

#ifdef __cplusplus
}
#endif

#endif
