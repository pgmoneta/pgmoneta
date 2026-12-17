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
 *
 */

#ifndef PGMONETA_MCTF_SE_H
#define PGMONETA_MCTF_SE_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * mctf_se: storage-engine integration test layer. mctf_se_up() starts an
 * emulated backend (e.g. versitygw for S3) and a dedicated pgmoneta instance
 * configured for it; mctf_se_down() tears everything down. Tests express
 * pure intent with no container-management boilerplate.
 *
 * To add a backend: one driver file under backends/ + one registry row in
 * mctf_se.c. Tests and the orchestrator are unchanged.
 */

#include <mctf_container.h>

#include <stdbool.h>
#include <stdio.h>

/**
 * Storage backends supported by the integration-test layer.
 */
#define MCTF_BACKEND_VERSITYGW 0 /**< S3, emulated by versitygw */
#define MCTF_BACKEND_AZURITE   1 /**< Azure Blob Storage, emulated by Azurite */
#define MCTF_BACKEND_SSH       2 /**< SSH, emulated by atmoz/sftp */
#define MCTF_BACKEND_GCS       3 /**< GCS, emulated by fake-gcs-server */

/**
 * Shared context for one active backend, filled by the driver's start()
 * and consumed by write_server_conf(). Fields cover object-storage and
 * remote backends; a driver uses only what applies to it.
 */
struct mctf_se
{
   const struct mctf_se_driver* driver; /**< The active driver */
   struct mctf_container container;     /**< The backend container */

   /* Resolved connection details (filled by driver->start). */
   char endpoint[128];   /**< Service host/endpoint */
   int port;             /**< Service port */
   bool use_tls;         /**< Whether the endpoint uses TLS */
   char region[64];      /**< Region (object storage) */
   char bucket[128];     /**< Bucket / container / share */
   char access_key[256]; /**< Access key / account name */
   char secret_key[256]; /**< Secret key / account key */
};

/**
 * The driver contract. One instance per backend, registered in mctf_se.c.
 */
struct mctf_se_driver
{
   const char* name;           /**< Short name, e.g. "versitygw" */
   const char* storage_engine; /**< pgmoneta storage_engine value, e.g. "s3" */

   /**
    * Bring the backend up (typically via MCTF_START_CONTAINER), provision
    * it, and fill the connection details in @p s.
    * @return MCTF_OK on success, otherwise MCTF_FAIL
    */
   int (*start)(struct mctf_se* s);

   /**
    * Tear the backend down. Idempotent and best-effort.
    */
   void (*stop)(struct mctf_se* s);

   /**
    * Emit backend-specific global configuration lines (e.g. azure_* keys)
    * into the [pgmoneta] section of the managed pgmoneta.conf.
    * Optional: set to NULL when all config belongs in the server section.
    * @return MCTF_OK on success, otherwise MCTF_FAIL
    */
   int (*write_global_conf)(struct mctf_se* s, FILE* f);

   /**
    * Emit backend-specific per-server configuration lines (e.g. s3_* keys)
    * into the [primary] section of the managed pgmoneta.conf.
    * Optional: set to NULL when all config belongs in the global section.
    * @return MCTF_OK on success, otherwise MCTF_FAIL
    */
   int (*write_server_conf)(struct mctf_se* s, FILE* f);
};

/**
 * Bring up a backend and a dedicated pgmoneta instance configured for it.
 *
 * @param backend The backend to start
 * @return MCTF_OK on success; MCTF_SKIPPED when the test environment or a
 *         container engine is unavailable (the test should MCTF_SKIP);
 *         MCTF_FAIL on error
 */
int
mctf_se_up(int backend);

/**
 * Bring up a backend and a dedicated pgmoneta instance configured with the
 * local storage engine as well (storage_engine = local, <backend>), so the
 * local backup data is kept after the upload.
 *
 * @param backend The backend to start
 * @return MCTF_OK, MCTF_SKIPPED, or MCTF_FAIL
 */
int
mctf_se_up_local(int backend);

/**
 * Bring up all backends and one pgmoneta instance with every storage engine.
 * @return MCTF_OK, MCTF_SKIPPED, or MCTF_FAIL (as mctf_se_up)
 */
int
mctf_se_up_all(void);

/**
 * Tear down the managed pgmoneta instance and all active backends. Idempotent.
 */
void
mctf_se_down(void);

/**
 * Shut the managed pgmoneta instance down and start it again with the same
 * configuration and backup directory, keeping the backends running.
 * @return MCTF_OK on success, otherwise MCTF_FAIL
 */
int
mctf_se_restart(void);

/**
 * Detach a forked child from the managed backend lifecycle.
 *
 * Call this in the child immediately after fork(). The atexit handler that
 * tears down the daemon and containers is process-global; without detaching,
 * the child exiting would stop the backend that the parent test still uses.
 */
void
mctf_se_disable_atexit_cleanup(void);

/**
 * Run "pgmoneta-cli -c <managed cli conf> <args>" against the managed
 * instance and return the process exit code.
 *
 * @param args The pgmoneta-cli arguments, e.g. "backup primary"
 * @param output Optional captured output (caller frees); may be NULL
 * @return The pgmoneta-cli exit code (0 on success), or MCTF_FAIL if not started
 */
int
mctf_se_cli(const char* args, char** output);

/**
 * Take a backup on @p server through the managed instance.
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_backup(const char* server);

/**
 * Restore a backup through the managed instance.
 * @param server The server name
 * @param backup_id The backup id ("newest", "oldest", or a label)
 * @param directory Target directory, or NULL for the test restore dir
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_restore(const char* server, const char* backup_id, const char* directory);

/**
 * List backups (JSON) on @p server through the managed instance.
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_list_backup(const char* server, char** output);

/**
 * List S3 objects for a specific backup label (JSON output).
 * @param server The server name
 * @param label The backup label
 * @param output Captured JSON (caller frees); may be NULL
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_s3_ls(const char* server, const char* label, char** output);

/**
 * List Azure objects for a specific backup label or prefix (JSON output).
 * @param server The server name
 * @param label The backup label or prefix (may be NULL)
 * @param output Captured JSON (caller frees); may be NULL
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_azure_ls(const char* server, const char* label, char** output);

/**
 * Delete a backup through the managed instance.
 * @param server The server name
 * @param label The backup label ("newest", "oldest", or a timestamp label)
 * @return 0 on success, otherwise non-zero
 */
int
mctf_se_delete(const char* server, const char* label);

/**
 * Whether the managed instance has local metadata for at least one backup
 * of @p server. The local catalog must always be present and authoritative,
 * even when the data lives only on the remote backend.
 */
bool
mctf_se_has_local_metadata(const char* server);

/**
 * The private working directory of the managed instance (advanced use).
 * Empty string if no backend is active.
 */
const char*
mctf_se_run_dir(void);

/**
 * Get the newest backup label of a server from the managed instance's local catalog.
 *
 * @param server The server name
 * @param label The buffer for the label
 * @param size The size of the buffer
 * @return MCTF_OK on success, otherwise MCTF_FAIL
 */
int
mctf_se_newest_label(const char* server, char* label, size_t size);

/**
 * The active backend context (advanced assertions on connection details).
 * NULL if no backend is active.
 */
const struct mctf_se*
mctf_se_context(void);

/**
 * The context of one specific backend (multi-backend runs). In single-backend
 * runs this returns the active context when @p backend matches it.
 * NULL if that backend is not active.
 */
const struct mctf_se*
mctf_se_context_for(int backend);

/**
 * Count the number of blobs in the active Azurite container by querying
 * the Blob Storage REST API directly using SharedKey authentication.
 * This is the Azure equivalent of `pgmoneta-cli s3 ls`.
 *
 * @return Number of blobs (>= 0), or -1 on error / no active backend
 */
int
mctf_se_azure_blob_count(void);

/**
 * Count the blobs in the active Azurite container whose name starts with
 * @p prefix. Scoping by prefix keeps a count meaningful when the container
 * holds more than one backup.
 *
 * @param prefix The blob-name prefix, e.g. "pgmoneta/primary/backup/<label>/"
 * @return Number of matching blobs (>= 0), or -1 on error / no active backend
 */
int
mctf_se_azure_blob_count_prefix(const char* prefix);

/**
 * Whether a blob with exactly this name exists in the active Azurite
 * container.
 *
 * @param name The blob name, relative to the container, e.g.
 *             "primary/<label>/backup.info"
 * @return true when the blob exists, otherwise false
 */
bool
mctf_se_azure_blob_exists(const char* name);

/**
 * Count the objects in the active fake-gcs-server bucket whose name starts
 * with @p prefix, by querying the GCS JSON API directly (unauthenticated,
 * matching the emulator convention pgmoneta itself uses when no
 * gcs_credentials_file is configured). This is independent of any
 * pgmoneta-cli command, so it verifies a backup actually reached GCS even
 * when no CLI-level "gcs ls" exists yet.
 *
 * @param prefix The object-name prefix, e.g. "pgmoneta/primary/backup/<label>/"
 * @return Number of matching objects (>= 0), or -1 on error / no active backend
 */
int
mctf_se_gcs_object_count_prefix(const char* prefix);

/**
 * Start a pgmoneta-cli command in the background, writing its full output
 * (stdout + stderr) to @p outfile. Returns immediately; the caller is
 * responsible for polling @p outfile for completion. Useful for holding
 * server-side state (e.g. the repository lock) while another CLI command
 * runs in the foreground.
 *
 * @param args The pgmoneta-cli arguments, e.g. "backup primary"
 * @param outfile The file the command's output is redirected to
 * @return MCTF_OK when the command was started, MCTF_FAIL otherwise
 */
int
mctf_se_cli_bg(const char* args, const char* outfile);

/**
 * Emit a WAL record on the active primary PostgreSQL instance and return the
 * current WAL segment filename.
 *
 * @param segment Output buffer receiving the 24-character WAL segment name
 * @param size Size of @p segment
 * @return MCTF_OK on success, otherwise MCTF_FAIL
 */
int
mctf_se_emit_wal_name(char* segment, size_t size);

/**
 * Force PostgreSQL to switch to the next WAL segment.
 *
 * @return MCTF_OK on success, otherwise MCTF_FAIL
 */
int
mctf_se_switch_wal(void);

#ifdef __cplusplus
}
#endif

#endif
