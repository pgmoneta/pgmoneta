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

#ifndef PGMONETA_H
#define PGMONETA_H

#ifdef __cplusplus
extern "C" {
#endif

/* pgmoneta */
#include <progress.h>

/* system */
#include <ev.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#if HAVE_OPENBSD
#include <sys/limits.h>
#endif
#include <sys/types.h>
#include <openssl/ssl.h>

// clang-format off
#define VERSION                      "0.22.0"

#define PGMONETA_HOMEPAGE            "https://pgmoneta.github.io/"
#define PGMONETA_ISSUES              "https://github.com/pgmoneta/pgmoneta/issues"

#define POSTGRESQL_MIN_VERSION       13

#define MAIN_UDS                     ".s.pgmoneta"

#define MAX_PROCESS_TITLE_LENGTH     256

#define ALIGNMENT_SIZE               512
#define DEFAULT_BUFFER_SIZE          131072

#define DEFAULT_BURST                65536
#define DEFAULT_EVERY                1

#define MAX_USERNAME_LENGTH          128
#define MAX_PASSWORD_LENGTH          8192 /* Bytes; the single password-length limit, sized for cloud IAM DB-auth tokens (AWS RDS/Aurora, Azure AD, GCP) */
#define MIN_MASTER_KEY_CHARS         8

#define MAX_PATH                     1024
#define MAX_VALUE                    1024
#define MISC_LENGTH                  128
#define MAX_COMMENT                  2048
#define MAX_EXTRA_PATH               8192

#define MAX_EXTRA                    64
#define NUMBER_OF_SERVERS            64
#define NUMBER_OF_USERS              64
#define NUMBER_OF_ADMINS             8
#define NUMBER_OF_HOT_STANDBY        8
#define NUMBER_OF_EXTENSIONS         64
#define NUMBER_OF_DATABASES          64

#define MAX_NUMBER_OF_COLUMNS        8
#define MAX_NUMBER_OF_TABLESPACES    64

#define STATE_FREE                   0
#define STATE_IN_USE                 1

#define AUTH_SUCCESS                 0
#define AUTH_BAD_PASSWORD            1
#define AUTH_ERROR                   2
#define AUTH_TIMEOUT                 3

#define SERVER_FIPS_UNKNOWN         -1
#define SERVER_FIPS_DISABLED         0
#define SERVER_FIPS_ENABLED          1

#define ENCRYPTION_NONE              0
#define ENCRYPTION_AES_256_GCM       1
#define ENCRYPTION_AES_192_GCM       2
#define ENCRYPTION_AES_128_GCM       3
#define ENCRYPTION_AES_256_CBC       4

#define HUGEPAGE_OFF                 0
#define HUGEPAGE_TRY                 1
#define HUGEPAGE_ON                  2

#define DIRECT_IO_OFF                0
#define DIRECT_IO_AUTO               1
#define DIRECT_IO_ON                 2

// clang-format on
/* Compression type bits */
#define COMPRESSION_TYPE_CLIENT 0x10
#define COMPRESSION_TYPE_SERVER 0x20
#define COMPRESSION_TYPE_BOTH   (COMPRESSION_TYPE_CLIENT | COMPRESSION_TYPE_SERVER)
#define COMPRESSION_TYPE_MASK   0x30

/* Compression algorithm bits (bits 0-3) */
#define COMPRESSION_ALG_NONE         0x00
#define COMPRESSION_ALG_GZIP         0x01
#define COMPRESSION_ALG_ZSTD         0x02
#define COMPRESSION_ALG_LZ4          0x03
#define COMPRESSION_ALG_BZIP2        0x04

#define COMPRESSION_NONE             0x00

#define COMPRESSION_CLIENT_GZIP      (COMPRESSION_TYPE_CLIENT | COMPRESSION_ALG_GZIP)
#define COMPRESSION_CLIENT_ZSTD      (COMPRESSION_TYPE_CLIENT | COMPRESSION_ALG_ZSTD)
#define COMPRESSION_CLIENT_LZ4       (COMPRESSION_TYPE_CLIENT | COMPRESSION_ALG_LZ4)
#define COMPRESSION_CLIENT_BZIP2     (COMPRESSION_TYPE_CLIENT | COMPRESSION_ALG_BZIP2)

#define COMPRESSION_SERVER_GZIP      (COMPRESSION_TYPE_SERVER | COMPRESSION_ALG_GZIP)
#define COMPRESSION_SERVER_ZSTD      (COMPRESSION_TYPE_SERVER | COMPRESSION_ALG_ZSTD)
#define COMPRESSION_SERVER_LZ4       (COMPRESSION_TYPE_SERVER | COMPRESSION_ALG_LZ4)

#define COMPRESSION_IS_SERVER(t)     (!!((t) & COMPRESSION_TYPE_SERVER))
#define COMPRESSION_IS_CLIENT(t)     (!!((t) & COMPRESSION_TYPE_CLIENT))
#define COMPRESSION_ALGORITHM(t)     ((t) & 0x0F)

#define STORAGE_ENGINE_NONE          0
#define STORAGE_ENGINE_LOCAL         1 << 0
#define STORAGE_ENGINE_SSH           1 << 1
#define STORAGE_ENGINE_S3            1 << 2
#define STORAGE_ENGINE_AZURE         1 << 3
#define STORAGE_ENGINE_GCS           1 << 4

#define DEFAULT_BLOCKING_TIMEOUT     30

#define UPDATE_PROCESS_TITLE_NEVER   0
#define UPDATE_PROCESS_TITLE_STRICT  1
#define UPDATE_PROCESS_TITLE_MINIMAL 2
#define UPDATE_PROCESS_TITLE_VERBOSE 3

#define CREATE_SLOT_UNDEFINED        0
#define CREATE_SLOT_YES              1
#define CREATE_SLOT_NO               2

#define VALID_SLOT                   0
#define SLOT_NOT_FOUND               1
#define INCORRECT_SLOT_TYPE          2

#define INDENT_PER_LEVEL             2
#define FORMAT_JSON                  0
#define FORMAT_TEXT                  1
#define FORMAT_JSON_COMPACT          2
#define BULLET_POINT                 "- "

#define INCREMENTAL_PREFIX           "INCREMENTAL."

#define JOBS_DIR                     ".jobs"
#define TOOL_PGBACKREST              1

#define WORKSPACE_DEFAULT            "/tmp/pgmoneta-workspace/"

#define likely(x)                    __builtin_expect(!!(x), 1)
#define unlikely(x)                  __builtin_expect(!!(x), 0)

#define EMPTY_STR(_s)                (_s[0] == 0)

#define MAX(a, b) \
   ({ __typeof__ (a) _a = (a);  \
           __typeof__ (b) _b = (b);  \
           _a > _b ? _a : _b; })

#define MIN(a, b) \
   ({ __typeof__ (a) _a = (a);  \
           __typeof__ (b) _b = (b);  \
           _a < _b ? _a : _b; })

/**
 * Duration type stored internally as seconds.
 */
typedef struct pgmoneta_time
{
   int64_t s; /**< Internal storage in seconds */
} pgmoneta_time_t;

#define PGMONETA_TIME_SEC(v)   ((pgmoneta_time_t){.s = (int64_t)(v)})
#define PGMONETA_TIME_MIN(v)   ((pgmoneta_time_t){.s = (int64_t)(v) * 60LL})
#define PGMONETA_TIME_HOUR(v)  ((pgmoneta_time_t){.s = (int64_t)(v) * 3600LL})
#define PGMONETA_TIME_DAY(v)   ((pgmoneta_time_t){.s = (int64_t)(v) * 86400LL})

#define PGMONETA_TIME_DISABLED ((pgmoneta_time_t){.s = 0})
#define PGMONETA_TIME_INFINITE ((pgmoneta_time_t){.s = -1})

/*
 * Common piece of code to perform a sleeping.
 *
 * @param zzz the amount of time to
 * sleep, expressed as nanoseconds.
 *
 * Example
   SLEEP(5000000L)
 *
 */
#define SLEEP(zzz)                  \
   do                               \
   {                                \
      struct timespec ts_private;   \
      ts_private.tv_sec = 0;        \
      ts_private.tv_nsec = zzz;     \
      nanosleep(&ts_private, NULL); \
   }                                \
   while (0);

/*
 * Commonly used block of code to sleep
 * for a specified amount of time and
 * then jump back to a specified label.
 *
 * @param zzz how much time to sleep (as long nanoseconds)
 * @param goto_to the label to which jump to
 *
 * Example:
 *
     ...
     else
       SLEEP_AND_GOTO(100000L, retry)
 */
#define SLEEP_AND_GOTO(zzz, goto_to) \
   do                                \
   {                                 \
      struct timespec ts_private;    \
      ts_private.tv_sec = 0;         \
      ts_private.tv_nsec = zzz;      \
      nanosleep(&ts_private, NULL);  \
      goto goto_to;                  \
   }                                 \
   while (0);

/**
 * The shared memory segment
 */
extern void* shmem;

/**
 * Shared memory used to contain the Prometheus
 * response cache.
 */
extern void* prometheus_cache_shmem;

/**
 * @struct version
 * Semantic version structure for extensions (major.minor.patch format)
 */
struct version
{
   int major; /**< Major version number */
   int minor; /**< Minor version number (-1 if not specified) */
   int patch; /**< Patch version number (-1 if not specified) */
} __attribute__((aligned(64)));

/** @struct extension_info
 * Defines information about a PostgreSQL extension
 */
struct extension_info
{
   char name[MISC_LENGTH];           /**< The extension name */
   char comment[MISC_LENGTH];        /**< The extension description/comment */
   int server;                       /**< The server index */
   bool enabled;                     /**< Is extension enabled */
   struct version installed_version; /**< The installed version */
} __attribute__((aligned(64)));

/** @struct database
 * Defines information about a PostgreSQL database
 */
struct database
{
   char name[MISC_LENGTH]; /**< The database name */
   uint64_t size;          /**< The size of the database */
} __attribute__((aligned(64)));

/** @struct s3_configuration
 * Defines the S3 configuration
 */
struct s3_configuration
{
   int port;                            /**< The S3 port */
   bool use_tls;                        /**< Use TLS for S3 */
   char storage_class[MISC_LENGTH];     /**< The S3 storage class */
   char endpoint[MISC_LENGTH];          /**< The S3 endpoint */
   char region[MISC_LENGTH];            /**< The AWS region */
   char access_key_id[MISC_LENGTH];     /**< The IAM Access Key ID */
   char secret_access_key[MISC_LENGTH]; /**< The IAM Secret Access Key */
   char bucket[MISC_LENGTH];            /**< The S3 bucket */
   char base_dir[MAX_PATH];             /**< The S3 base directory */
} __attribute__((aligned(64)));

/** @struct gcs_configuration
 * Defines the Google Cloud Storage configuration
 */
struct gcs_configuration
{
   int port;                        /**< The GCS port */
   bool use_tls;                    /**< Use TLS for GCS */
   char endpoint[MISC_LENGTH];      /**< The GCS endpoint (blank for storage.googleapis.com) */
   char bucket[MISC_LENGTH];        /**< The GCS bucket */
   char base_dir[MAX_PATH];         /**< The GCS base directory */
   char credentials_file[MAX_PATH]; /**< Path to a GCS service account JSON key; blank for unauthenticated (emulator) use */
} __attribute__((aligned(64)));

/** @struct job
 * Defines an asynchronous job
 */
struct job
{
   char id[MISC_LENGTH]; /**< The job identifier */
   int server_id;        /**< The server index */
   pid_t owner_pid;      /**< The process that owns the job */

   int workflow_type;        /**< The workflow type */
   atomic_int current_phase; /**< The current workflow phase */

   atomic_int state; /**< The job state */

   struct tm started_at;  /**< The start time */
   struct tm updated_at;  /**< The last update time */
   struct tm finished_at; /**< The finish time */
};

/** @struct server
 * Defines a server
 */
struct server
{
   char name[MISC_LENGTH];                                        /**< The name of the server */
   char host[MISC_LENGTH];                                        /**< The host name of the server */
   int port;                                                      /**< The port of the server */
   bool primary;                                                  /**< Is the server a primary ? */
   char username[MAX_USERNAME_LENGTH];                            /**< The user name */
   char wal_slot[MISC_LENGTH];                                    /**< The WAL slot name */
   bool online;                                                   /**< Is the server online ? */
   char current_wal_filename[MISC_LENGTH];                        /**< The current WAL filename*/
   char current_wal_lsn[MISC_LENGTH];                             /**< The current WAL log sequence number*/
   char follow[MISC_LENGTH];                                      /**< Follow a server */
   char workspace[MAX_PATH];                                      /**< A workspace for combining incremental backups */
   int retention_days;                                            /**< The retention days for the server */
   int retention_weeks;                                           /**< The retention weeks for the server */
   int retention_months;                                          /**< The retention months for the server */
   int retention_years;                                           /**< The retention years for the server */
   int create_slot;                                               /**< Create a slot */
   atomic_bool repository;                                        /**< Repository lock */
   atomic_int repository_pid;                                     /**< The process holding the repository lock */
   atomic_bool wal_repository;                                    /**< WAL repository lock */
   bool active_backup;                                            /**< Is there an active backup */
   bool active_restore;                                           /**< Is there an active restore */
   bool active_archive;                                           /**< Is there an active archive */
   bool active_delete;                                            /**< Is there an active delete */
   bool active_retention;                                         /**< Is there an active retention */
   int wal_size;                                                  /**< The size of the WAL files */
   size_t block_size;                                             /**< The size of a block in relation files*/
   size_t segment_size;                                           /**< The max size of a relation file segment*/
   size_t relseg_size;                                            /**< The max number of blocks in a relation file segment */
   pid_t wal_streaming;                                           /**< WAL streaming process id */
   bool checksums;                                                /**< Are checksums enabled */
   int fips_enabled;                                              /**< FIPS mode status */
   bool summarize_wal;                                            /**< Is summarize_wal enabled */
   bool track_commit_timestamp;                                   /**< Is commit timestamp tracking enabled */
   bool valid;                                                    /**< Is the server valid */
   int version;                                                   /**< The major version of the server*/
   int minor_version;                                             /**< The minor version of the server*/
   atomic_ulong operation_count;                                  /**< Operation count of the server */
   atomic_ulong failed_operation_count;                           /**< Failed operation count of the server */
   uint32_t cur_timeline;                                         /**< Current timeline the server is on*/
   atomic_llong last_operation_time;                              /**< Last operation time of the server */
   atomic_llong last_failed_operation_time;                       /**< Last failed operation time of the server */
   char wal_shipping[MAX_PATH];                                   /**< The WAL shipping directory */
   int number_of_hot_standbys;                                    /**< The number of hot standby directories */
   int number_of_extensions;                                      /**< The number of extensions */
   int number_of_databases;                                       /**< The number of databases */
   char hot_standby[NUMBER_OF_HOT_STANDBY][MAX_PATH];             /**< The hot standby directories */
   char hot_standby_overrides[NUMBER_OF_HOT_STANDBY][MAX_PATH];   /**< The hot standby overrides directory */
   char hot_standby_tablespaces[NUMBER_OF_HOT_STANDBY][MAX_PATH]; /**< The hot standby tablespaces mappings */
   char tls_cert_file[MAX_PATH];                                  /**< TLS certificate path */
   char tls_key_file[MAX_PATH];                                   /**< TLS key path */
   char tls_ca_file[MAX_PATH];                                    /**< TLS CA certificate path */
   int workers;                                                   /**< The number of workers */
   int clustering;                                                /**< Is clustering enabled */
   int max_rate;                                                  /**< Maximum backup rate in bytes per second. */
   int number_of_extra;                                           /**< The number of source directory*/
   int progress_enabled;                                          /**< The progress status */
   char extra[MAX_EXTRA][MAX_EXTRA_PATH];                         /**< Source directory*/
   bool has_extension;                                            /**< Does this have pgmoneta_ext */
   char ext_version[MISC_LENGTH];                                 /**< The major version of the extension*/
   struct extension_info extensions[NUMBER_OF_EXTENSIONS];        /**< The extensions */
   struct database databases[NUMBER_OF_DATABASES];                /**< The databases */
   struct s3_configuration s3;                                    /**< The S3 configuration */
   struct gcs_configuration gcs;                                  /**< The GCS configuration */
   struct progress progress;                                      /**< The progress */
   struct job job;                                                /**< The asynchronous job currently running */
} __attribute__((aligned(64)));

/** @struct user
 * Defines a user
 */
struct user
{
   char username[MAX_USERNAME_LENGTH]; /**< The user name */
   char password[MAX_PASSWORD_LENGTH]; /**< The password */
} __attribute__((aligned(64)));

/** @struct prometheus_cache
 * A structure to handle the Prometheus response
 * so that it is possible to serve the very same
 * response over and over depending on the cache
 * settings.
 *
 * The `valid_until` field stores the result
 * of `time(2)`.
 *
 * The cache is protected by the `lock` field.
 *
 * The `size` field stores the size of the allocated
 * `data` payload.
 */
struct prometheus_cache
{
   time_t valid_until; /**< when the cache will become not valid */
   atomic_schar lock;  /**< lock to protect the cache */
   size_t size;        /**< size of the cache */
   char data[];        /**< the payload */
} __attribute__((aligned(64)));

/** @struct prometheus
 * Defines the Prometheus metrics
 */
struct prometheus
{
   atomic_ulong logging_info;  /**< Logging: INFO */
   atomic_ulong logging_warn;  /**< Logging: WARN */
   atomic_ulong logging_error; /**< Logging: ERROR */
   atomic_ulong logging_fatal; /**< Logging: FATAL */
} __attribute__((aligned(64)));

/** @struct clustering_node
 * Defines a clustering node
 */
struct clustering_node
{
   char id[MISC_LENGTH];                              /**< The identifier */
   char host[MISC_LENGTH];                            /**< The host name of the clustering server */
   int port;                                          /**< The port of the clustering server */
   bool active;                                       /**< Can the server be reached */
   int number_of_servers;                             /**< The number of servers */
   char server_names[NUMBER_OF_SERVERS][MISC_LENGTH]; /**< The server names */
} __attribute__((aligned(64)));

/** @struct common_configuration
 * Defines configurations that are common between all tools
 */
struct common_configuration
{
   char home_dir[MAX_PATH]; /**< The home directory */

   int log_type;                      /**< The logging type */
   int log_level;                     /**< The logging level */
   char log_path[MISC_LENGTH];        /**< The logging path */
   int log_mode;                      /**< The logging mode */
   int log_rotation_size;             /**< bytes to force log rotation */
   pgmoneta_time_t log_rotation_age;  /**< Log rotation interval */
   char log_line_prefix[MISC_LENGTH]; /**< The logging prefix */
   atomic_schar log_lock;             /**< The logging lock */

   int encryption;          /**< The AES encryption mode for file operations */
   unsigned char direct_io; /**< Direct I/O support (off, auto, on) for file operations */

   struct server servers[NUMBER_OF_SERVERS];        /**< The servers */
   struct user users[NUMBER_OF_USERS];              /**< The users */
   struct user admins[NUMBER_OF_ADMINS];            /**< The admins */
   struct clustering_node nodes[NUMBER_OF_SERVERS]; /**< The clustering nodes */

   int number_of_servers; /**< The number of servers */
   int number_of_users;   /**< The number of users */
   int number_of_admins;  /**< The number of admins */
   int number_of_nodes;   /**< The number of clustering nodes */

   char configuration_path[MAX_PATH]; /**< The configuration path */
   char users_path[MAX_PATH];         /**< The users path */
   char admins_path[MAX_PATH];        /**< The admins path */

   bool keep_alive;   /**< Use keep alive */
   bool nodelay;      /**< Use NODELAY */
   bool non_blocking; /**< Use non blocking */

   char unix_socket_dir[MISC_LENGTH]; /**< The directory for the Unix Domain Socket */

   struct prometheus prometheus; /**< The Prometheus metrics */
} __attribute__((aligned(64)));

/** @struct muse configuration
 * Defines the muse configuration to migrate the backup(s)
 */
struct muse_configuration
{
   char source_password[MAX_PASSWORD_LENGTH]; /**< The source cipher password for encryption */
   int source_tool;                           /**< The source tool */
   char source_data_dir[MAX_PATH];            /**< The direct source data directory */
   char source_wal_dir[MAX_PATH];             /**< The direct source WAL directory */
} __attribute__((aligned(64)));

/** @struct main_configuration
 * Defines the main configuration list
 */
struct main_configuration
{
   struct common_configuration common; /**< Common configurations that are shared across multiple tools */

   bool running; /**< Is pgmoneta running */

   char host[MISC_LENGTH];                /**< The host */
   int metrics;                           /**< The metrics port */
   int nagios;                            /**< The Nagios port */
   int console;                           /**< The console port */
   pgmoneta_time_t metrics_cache_max_age; /**< Cache duration for Prometheus response */
   int metrics_cache_max_size;            /**< Number of bytes max to cache the Prometheus response */
   int management;                        /**< The management port */
   int walbridge;                         /**< The walbridge port */
   char walbridge_host[MISC_LENGTH];      /**< The walbridge host */

   char base_dir[MAX_PATH]; /**< The base directory */

   int compression_type;  /**< The compression type */
   int compression_level; /**< The compression level */

   int create_slot; /**< Create a slot */

   int storage_engine; /**< The storage engine */

   char ssh_hostname[MISC_LENGTH];      /**< The SSH hostname */
   char ssh_username[MISC_LENGTH];      /**< The SSH username */
   char ssh_base_dir[MAX_PATH];         /**< The SSH base directory */
   char ssh_ciphers[MISC_LENGTH];       /**< The SSH supported ciphers */
   char ssh_public_key_file[MAX_PATH];  /**< The SSH public key path */
   char ssh_private_key_file[MAX_PATH]; /**< The SSH private key path */
   int ssh_port;                        /**< The SSH port (0 = default 22) */

   struct s3_configuration s3;   /**< The S3 configuration */
   struct gcs_configuration gcs; /**< The GCS configuration */

   char azure_storage_account[MISC_LENGTH]; /**< The Azure storage account name */
   char azure_container[MISC_LENGTH];       /**< The Azure container name */
   char azure_shared_key[MISC_LENGTH];      /**< The Azure storage account key */
   char azure_base_dir[MAX_PATH];           /**< The Azure base directory */
   char azure_endpoint[MISC_LENGTH];        /**< The Azure endpoint override (e.g. 127.0.0.1 for Azurite) */
   int azure_port;                          /**< The Azure port (0 = default 443) */
   bool azure_use_tls;                      /**< Use TLS for Azure endpoint */

   int retention_days;     /**< The retention days for the server */
   int retention_weeks;    /**< The retention weeks for the server */
   int retention_months;   /**< The retention months for the server */
   int retention_years;    /**< The retention years for the server */
   int retention_interval; /**< The retention interval */

   char workspace[MAX_PATH]; /**< A workspace for combining incremental backups */

   bool tls;                     /**< Is TLS enabled */
   char tls_cert_file[MAX_PATH]; /**< TLS certificate path */
   char tls_key_file[MAX_PATH];  /**< TLS key path */
   char tls_ca_file[MAX_PATH];   /**< TLS CA certificate path */

   int clustering;                     /**< The clustering port */
   char clustering_id[MISC_LENGTH];    /**< The clustering identifier */
   char clustering_nodes[MAX_VALUE];   /**< The clustering nodes */
   char clustering_base_dir[MAX_PATH]; /**< The clustering base directory */

   char metrics_cert_file[MAX_PATH]; /**< Metrics TLS certificate path */
   char metrics_key_file[MAX_PATH];  /**< Metrics TLS key path */
   char metrics_ca_file[MAX_PATH];   /**< Metrics TLS CA certificate path */

   pgmoneta_time_t blocking_timeout;       /**< The blocking timeout */
   pgmoneta_time_t authentication_timeout; /**< The authentication timeout */
   char pidfile[MAX_PATH];                 /**< File containing the PID */

   int workers; /**< The number of workers */

   unsigned int update_process_title; /**< Behaviour for updating the process title */

   char libev[MISC_LENGTH]; /**< Name of libev mode */
   int backlog;             /**< The backlog for listen */
   unsigned char hugepage;  /**< Huge page support */

   int max_rate; /**< Maximum backup rate in bytes per second. */

   pgmoneta_time_t verification; /**< The sha512 verification interval */

   bool progress;                  /**< Enable backup progress tracking */
   struct muse_configuration muse; /**< The muse configurations */

#ifdef DEBUG
   bool link; /**< Do linking */
#endif
} __attribute__((aligned(64)));

/** @struct cli_configuration
 * Defines the CLI configuration list
 */
struct cli_configuration
{
   struct common_configuration common; /**< Common configurations shared with other tools */

   char host[MISC_LENGTH]; /**< Host to connect to server */
   int port;               /**< Port to connect to server */

   int32_t output_format; /**< Default output format for CLI responses */

   int compression; /**< Wire protocol compression */
   int encryption;  /**< Wire protocol encryption */

} __attribute__((aligned(64)));

/** @struct walinfo_configuration
 * Defines the walinfo configuration list
 */
struct walinfo_configuration
{
   struct common_configuration common; /**< Common configurations that are shared across multiple tools */
} __attribute__((aligned(64)));

/** @struct walfilter_configuration
 * Defines the walfilter configuration list
 */
struct walfilter_configuration
{
   struct common_configuration common; /**< Common configurations that are shared across multiple tools */
} __attribute__((aligned(64)));

#ifdef __cplusplus
}
#endif

#endif
