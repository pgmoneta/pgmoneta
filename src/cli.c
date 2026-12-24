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

/* pgmoneta */
#include <pgmoneta.h>
#include <aes.h>
#include <cmd.h>
#include <compression.h>
#include <configuration.h>
#include <files.h>
#include <info.h>
#include <json.h>
#include <logging.h>
#include <management.h>
#include <network.h>
#include <security.h>
#include <shmem.h>
#include <stddef.h>
#include <utils.h>
#include <utf8.h>
#include <value.h>
#include <verify.h>

/* system */
#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <errno.h>

#include <openssl/ssl.h>

#define HELP                   99

#define COMMAND_ANNOTATE       "annotate"
#define COMMAND_ARCHIVE        "archive"
#define COMMAND_BACKUP         "backup"
#define COMMAND_CLEAR          "clear"
#define COMMAND_COMPRESS       "compress"
#define COMMAND_CONF           "conf"
#define COMMAND_DECOMPRESS     "decompress"
#define COMMAND_DECRYPT        "decrypt"
#define COMMAND_DELETE         "delete"
#define COMMAND_ENCRYPT        "encrypt"
#define COMMAND_EXPUNGE        "expunge"
#define COMMAND_INFO           "info"
#define COMMAND_LIST_BACKUP    "list-backup"
#define COMMAND_MODE           "mode"
#define COMMAND_PING           "ping"
#define COMMAND_PROGRESS       "progress"
#define COMMAND_RELOAD         "reload"
#define COMMAND_RESET          "reset"
#define COMMAND_RESTORE        "restore"
#define COMMAND_RETAIN         "retain"
#define COMMAND_SHUTDOWN       "shutdown"
#define COMMAND_STATUS         "status"
#define COMMAND_STATUS_DETAILS "status-details"
#define COMMAND_VERIFY         "verify"
#define COMMAND_S3             "s3"
#define COMMAND_AZURE          "azure"
#define COMMAND_GCS            "gcs"
#define COMMAND_JOB            "job"

#define OUTPUT_FORMAT_JSON     "json"
#define OUTPUT_FORMAT_TEXT     "text"

#define UNSPECIFIED            "Unspecified"

/* Global variables */
static void help_backup(void);
static void help_list_backup(void);
static void help_restore(void);
static void help_verify(void);
static void help_archive(void);
static void help_delete(void);
static void help_s3(void);
static void help_azure(void);
static void help_gcs(void);
static void help_retain(void);
static void help_expunge(void);
static void help_decrypt(void);
static void help_encrypt(void);
static void help_decompress(void);
static void help_compress(void);
static void help_shutdown(void);
static void help_ping(void);
static void help_status_details(void);
static void help_conf(void);
static void help_clear(void);
static void help_info(void);
static void help_annotate(void);
static void help_job(void);
static void help_mode(void);
static void help_progress(void);
static void display_helper(char* command);

static int backup(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, char* incremental, int32_t output_format, bool async);
static int list_backup(SSL* ssl, int socket, char* server, char* sort_order, uint8_t compression, uint8_t encryption, int32_t output_format);
static int list_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format);
static int list_azure_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format);
static int restore_s3_objects(SSL* ssl, int socket, char* server, char* prefix, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format);
static int restore_azure_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format);
static int restore_gcs_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format);
static int delete_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format);
static int restore(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async);
static int verify(SSL* ssl, int socket, char* server, char* backup_id, char* directory, char* files, bool deep, uint8_t compression, uint8_t encryption, int32_t output_format);
static int archive(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async);
static int delete(SSL* ssl, int socket, char* server, char* backup_id, bool force, uint8_t compression, uint8_t encryption, int32_t output_format, bool async);
static int pgmoneta_shutdown(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int status(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int details(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int ping(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int reset(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int reload(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int retain(SSL* ssl, int socket, char* server, char* backup_id, bool cascade, uint8_t compression, uint8_t encryption, int32_t output_format);
static int expunge(SSL* ssl, int socket, char* server, char* backup_id, bool cascade, uint8_t compression, uint8_t encryption, int32_t output_format);
static int decrypt_data_client(char* from);
static int encrypt_data_client(char* from);
static int decompress_data_client(char* from);
static int compress_data_client(char* from, uint8_t compression);
static int decrypt_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format);
static int encrypt_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format);
static int decompress_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format);
static int compress_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format);
static int info(SSL* ssl, int socket, char* server, char* backup, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_request(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_remove_request(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_status_request(SSL* ssl, int socket, char* server, char* operation, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_list_all_request(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_list_server_request(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, int32_t output_format);
static int job_list_status_request(SSL* ssl, int socket, char* status, uint8_t compression, uint8_t encryption, int32_t output_format);
static int annotate(SSL* ssl, int socket, char* server, char* backup, char* command, char* key, char* comment, uint8_t compression, uint8_t encryption, int32_t output_format);
static int mode(SSL* ssl, int socket, char* server, char* action, uint8_t compression, uint8_t encryption, int32_t output_format);
static int progress(SSL* ssl, int socket, char* server, char* command, uint8_t compression, uint8_t encryption, int32_t output_format);
static int conf_ls(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format);
static int conf_get(SSL* ssl, int socket, char* config_key, uint8_t compression, uint8_t encryption, int32_t output_format);
static int conf_set(SSL* ssl, int socket, char* config_key, char* config_value, uint8_t compression, uint8_t encryption, int32_t output_format);

static int process_result(SSL* ssl, int socket, int32_t output_format);
static int process_get_result(SSL* ssl, int socket, char* param, int32_t output_format);
static int process_set_result(SSL* ssl, int socket, char* config_key, int32_t output_format);

static int get_config_key_result(char* config_key, struct json* j, uintptr_t* r, int32_t output_format);

static char* translate_command(int32_t cmd_code);
static char* translate_output_format(int32_t out_code);
static char* translate_valid(int32_t valid);
static char* translate_compression(int32_t compression_code);
static char* translate_encryption(int32_t encryption_code);
static char* translate_storage_engine(int32_t storage_engine);
static char* translate_create_slot(int32_t create_slot);
static char* translate_hugepage(int32_t hugepage);
static char* translate_log_type(int32_t log_type);
static char* translate_log_level(int32_t log_level);
static char* translate_log_mode(int32_t log_mode);
static char* int_to_hex(uint32_t num);
static void translate_backup_argument(struct json* j);
static void translate_configuration(struct json* j);
static void translate_response_argument(struct json* j);
static void translate_servers_argument(struct json* j);
static void translate_server_retention_argument(struct json* j, char* tag);
static void translate_json_object(struct json* j);

static void
version(void)
{
   printf("pgmoneta-cli %s\n", VERSION);
   exit(0);
}

static void
usage(void)
{
   printf("pgmoneta-cli %s\n", VERSION);
   printf("  Command line utility for pgmoneta\n");
   printf("\n");

   printf("Usage:\n");
   printf("  pgmoneta-cli [ -c CONFIG_FILE ] [ COMMAND ]\n");
   printf("\n");
   printf("Options:\n");
   printf("  -c, --config CONFIG_FILE                       Set the path to the pgmoneta_cli.conf file\n");
   printf("  -h, --host HOST                                Set the host name\n");
   printf("  -p, --port PORT                                Set the port number\n");
   printf("  -U, --user USERNAME                            Set the user name\n");
   printf("  -P, --password PASSWORD                        Set the password\n");
   printf("  -L, --logfile FILE                             Set the log file\n");
   printf("  -v, --verbose                                  Output text string of result\n");
   printf("  -V, --version                                  Display version information\n");
   printf("  -F, --format text|json|raw                     Set the output format\n");
   printf("  -C, --compress none|gz|zstd|lz4|bz2            Compress the wire protocol\n");
   printf("  -E, --encrypt none|aes|aes256|aes192|aes128    Encrypt the wire protocol\n");
   printf("  -s, --sort asc|desc                            Sort result (for list-backup)\n");
   printf("      --cascade                                  Cascade a retain/expunge backup\n");
   printf("      --async                                    Run backup, restore, archive, or delete asynchronously\n");
   printf("  -?, --help                                     Display help\n");
   printf("\n");
   printf("Commands:\n");
   printf("  annotate                 Annotate a backup with comments\n");
   printf("  archive                  Archive a backup from a server\n");
   printf("  backup                   Backup a server\n");
   printf("  clear <what>             Clear data, with:\n");
   printf("                           - 'prometheus' to reset the Prometheus statistics\n");
   printf("  compress                 Compress a file using configured method\n");
   printf("  conf <action>            Manage the configuration, with one of subcommands:\n");
   printf("                           - 'get' to obtain information about a runtime configuration value\n");
   printf("                             conf get <parameter_name>\n");
   printf("                           - 'ls' to print the configurations used\n");
   printf("                           - 'reload' to reload the configuration\n");
   printf("                           - 'set' to modify a configuration value;\n");
   printf("                             conf set <parameter_name> <parameter_value>;\n");
   printf("  decompress               Decompress a file using configured method\n");
   printf("  decrypt                  Decrypt a file using master-key\n");
   printf("  delete                   Delete a backup from a server\n");
   printf("  encrypt                  Encrypt a file using master-key\n");
   printf("  expunge                  Expunge a backup from a server\n");
   printf("  info                     Information about a backup\n");
   printf("  job <action>             Manage jobs, with:\n");
   printf("                           - '<job_id>' to retrieve a job\n");
   printf("                           - 'status <server> <command>' to retrieve the latest job status\n");
   printf("                           - 'list all' to list all jobs\n");
   printf("                           - 'list server <server>' to list a server's jobs\n");
   printf("                           - 'list status <status>' to filter by job status\n");
   printf("                           - 'remove <job_id>' to remove one persisted job\n");
   printf("                           - 'remove all' to remove all persisted jobs\n");
   printf("  list-backup              List the backups for a server\n");
   printf("  mode                     Switch the mode for a server\n");
   printf("  ping                     Check if pgmoneta is alive\n");
   printf("  progress                 Get progress for a command\n");
   printf("  restore                  Restore a backup from a server\n");
   printf("  retain                   Retain a backup from a server\n");
   printf("  shutdown                 Shutdown pgmoneta\n");
   printf("  azure <action>           Manage azure data, with:\n");
   printf("                           - 'ls' to list remote objects\n");
   printf("                           - 'restore' to restore a backup from azure\n");
   printf("  gcs <action>             Manage gcs data, with:\n");
   printf("  s3 <action>              Manage s3 data, with:\n");
   printf("                           - 'ls' to list remote objects\n");
   printf("  status [details]         Status of pgmoneta, with optional details\n");
   printf("  verify                   Verify a backup from a server\n");
   printf("\n");
   printf("pgmoneta: %s\n", PGMONETA_HOMEPAGE);
   printf("Report bugs: %s\n", PGMONETA_ISSUES);
}

struct pgmoneta_command command_table[] = {
   {
      .command = "backup",
      .subcommand = "",
      .accepted_argument_count = {1, 2},
      .action = MANAGEMENT_BACKUP,
      .deprecated = false,
      .log_message = "<backup> [%s]",
   },
   {
      .command = "list-backup",
      .subcommand = "",
      .accepted_argument_count = {1, 2},
      .action = MANAGEMENT_LIST_BACKUP,
      .deprecated = false,
      .log_message = "<list-backup> [%s]",
   },
   {.command = "s3",
    .subcommand = "ls",
    .accepted_argument_count = {1, 2},
    .action = MANAGEMENT_S3_LS,
    .deprecated = false,
    .log_message = "<s3 ls>"},
   {.command = "s3",
    .subcommand = "restore",
    .accepted_argument_count = {3, 4},
    .action = MANAGEMENT_S3_RESTORE,
    .deprecated = false,
    .log_message = "<s3 restore>"},
   {.command = "azure",
    .subcommand = "ls",
    .accepted_argument_count = {1, 2},
    .action = MANAGEMENT_AZURE_LS,
    .deprecated = false,
    .log_message = "<azure ls>"},
   {.command = "azure",
    .subcommand = "restore",
    .accepted_argument_count = {3, 4},
    .action = MANAGEMENT_AZURE_RESTORE,
    .deprecated = false,
    .log_message = "<azure restore>"},
   {.command = "gcs",
    .subcommand = "restore",
    .accepted_argument_count = {3, 4},
    .action = MANAGEMENT_GCS_RESTORE,
    .deprecated = false,
    .log_message = "<gcs restore>"},
   {.command = "s3",
    .subcommand = "delete",
    .accepted_argument_count = {2, 2},
    .action = MANAGEMENT_S3_DELETE,
    .deprecated = false,
    .log_message = "<s3 delete>"},
   {
      .command = "restore",
      .subcommand = "",
      .accepted_argument_count = {3, 4},
      .action = MANAGEMENT_RESTORE,
      .deprecated = false,
      .log_message = "<restore> [%s]",
   },
   {
      .command = "verify",
      .subcommand = "",
      .accepted_argument_count = {3, 4},
      .action = MANAGEMENT_VERIFY,
      .deprecated = false,
      .log_message = "<verify> [%s]",
   },
   {.command = "archive",
    .subcommand = "",
    .accepted_argument_count = {3, 4},
    .action = MANAGEMENT_ARCHIVE,
    .deprecated = false,
    .log_message = "<archive> [%s]"},
   {.command = "delete",
    .subcommand = "",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_DELETE,
    .deprecated = false,
    .log_message = "<delete> [%s]"},
   {.command = "retain",
    .subcommand = "",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_RETAIN,
    .deprecated = false,
    .log_message = "<retain> [%s]"},
   {
      .command = "expunge",
      .subcommand = "",
      .accepted_argument_count = {2},
      .action = MANAGEMENT_EXPUNGE,
      .deprecated = false,
      .log_message = "<expunge [%s]>",
   },
   {.command = "decrypt",
    .subcommand = "",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_DECRYPT,
    .deprecated = false,
    .log_message = "<decrypt> [%s]"},
   {.command = "encrypt",
    .subcommand = "",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_ENCRYPT,
    .deprecated = false,
    .log_message = "<encrypt> [%s]"},
   {.command = "decompress",
    .subcommand = "",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_DECOMPRESS,
    .deprecated = false,
    .log_message = "<decompress> [%s]"},
   {.command = "compress",
    .subcommand = "",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_COMPRESS,
    .deprecated = false,
    .log_message = "<compress> [%s]"},
   {.command = "ping",
    .subcommand = "",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_PING,
    .deprecated = false,
    .log_message = "<ping>"},
   {.command = "shutdown",
    .subcommand = "",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_SHUTDOWN,
    .deprecated = false,
    .log_message = "<shutdown>"},
   {.command = "status",
    .subcommand = "",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_STATUS,
    .deprecated = false,
    .log_message = "<status>"},
   {.command = "status",
    .subcommand = "details",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_STATUS_DETAILS,
    .deprecated = false,
    .log_message = "<status details>"},
   {.command = "conf",
    .subcommand = "reload",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_RELOAD,
    .deprecated = false,
    .log_message = "<conf reload>"},
   {.command = "conf",
    .subcommand = "ls",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_CONF_LS,
    .deprecated = false,
    .log_message = "<conf ls>"},
   {.command = "conf",
    .subcommand = "get",
    .accepted_argument_count = {0, 1},
    .action = MANAGEMENT_CONF_GET,
    .deprecated = false,
    .log_message = "<conf get> [%s]"},
   {.command = "conf",
    .subcommand = "set",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_CONF_SET,
    .deprecated = false,
    .log_message = "<conf set> [%s]"},
   {.command = "clear",
    .subcommand = "prometheus",
    .accepted_argument_count = {0},
    .action = MANAGEMENT_RESET,
    .deprecated = false,
    .log_message = "<clear prometheus>"},
   {.command = "info",
    .subcommand = "",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_INFO,
    .deprecated = false,
    .log_message = "<info> [%s]"},
   {.command = "annotate",
    .subcommand = "",
    .accepted_argument_count = {4, 5},
    .action = MANAGEMENT_ANNOTATE,
    .deprecated = false,
    .log_message = "<annotate> [%s]"},
   {.command = "mode",
    .subcommand = "",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_MODE,
    .deprecated = false,
    .log_message = "<mode> [%s]"},
   {.command = "progress",
    .subcommand = "",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_PROGRESS,
    .deprecated = false,
    .log_message = "<progress> [%s] [%s]"},
   {.command = "job",
    .subcommand = "",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_JOB,
    .deprecated = false,
    .log_message = "<job> [%s]"},
   {.command = "job",
    .subcommand = "status",
    .accepted_argument_count = {2},
    .action = MANAGEMENT_JOB,
    .deprecated = false,
    .log_message = "<job status> [%s] [%s]"},
   {.command = "job",
    .subcommand = "remove",
    .accepted_argument_count = {1},
    .action = MANAGEMENT_JOB,
    .deprecated = false,
    .log_message = "<job remove> [%s]"},
   {.command = "job",
    .subcommand = "list",
    .accepted_argument_count = {1, 2},
    .action = MANAGEMENT_JOB,
    .deprecated = false,
    .log_message = "<job list> [%s]"},
};

int
main(int argc, char** argv)
{
   int socket = -1;
   SSL* s_ssl = NULL;
   int ret;
   int exit_code = 0;
   char* configuration_path = NULL;
   char* host = NULL;
   char* port = NULL;
   char* username = NULL;
   char* password = NULL;
   bool verbose = false;
   char* logfile = NULL;
   bool do_free = true;
   int need_server_conn = 1;
   int is_server_conn = 0;
   /* Store the result from command parser*/
   size_t size;
   char un[MAX_USERNAME_LENGTH];
   struct cli_configuration* cli_cfg = NULL;
   int32_t output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;
   int32_t compression = MANAGEMENT_COMPRESSION_UNKNOWN;
   int32_t encryption = MANAGEMENT_ENCRYPTION_UNKNOWN;
   size_t command_count = sizeof(command_table) / sizeof(struct pgmoneta_command);
   struct pgmoneta_parsed_command parsed = {.cmd = NULL, .args = {0}};
   char* filepath = NULL;
   int optind = 0;
   int num_options = 0;
   int num_results = 0;
   bool cascade = false;
   bool force = false;
   bool async = false;
   bool deep = false;
   char* sort_option = NULL;
   char port_buf[16] = {0};

   cli_option options[] = {
      {"c", "config", true},
      {"h", "host", true},
      {"p", "port", true},
      {"U", "user", true},
      {"P", "password", true},
      {"L", "logfile", true},
      {"v", "verbose", false},
      {"V", "version", false},
      {"F", "format", true},
      {"C", "compress", true},
      {"E", "encrypt", true},
      {"s", "sort", true},
      {"", "cascade", false},
      {"", "force", false},
      {"", "async", false},
      {"", "deep", false},
      {"?", "help", false}};

   // Disable stdout buffering (i.e. write to stdout immediatelly).
   setbuf(stdout, NULL);

   num_options = sizeof(options) / sizeof(options[0]);

   cli_result results[num_options];

   num_results = cmd_parse(argc, argv, options, num_options, results, num_options, false, &filepath, &optind);

   if (num_results < 0)
   {
      errx(1, "Error parsing command line\n");
      return 1;
   }

   for (int i = 0; i < num_results; i++)
   {
      char* optname = results[i].option_name;
      char* optarg = results[i].argument;

      if (optname == NULL)
      {
         break;
      }
      else if (pgmoneta_compare_string(optname, "c") || pgmoneta_compare_string(optname, "config"))
      {
         configuration_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "h") || pgmoneta_compare_string(optname, "host"))
      {
         host = optarg;
      }
      else if (pgmoneta_compare_string(optname, "p") || pgmoneta_compare_string(optname, "port"))
      {
         port = optarg;
      }
      else if (pgmoneta_compare_string(optname, "U") || pgmoneta_compare_string(optname, "user"))
      {
         username = optarg;
      }
      else if (pgmoneta_compare_string(optname, "P") || pgmoneta_compare_string(optname, "password"))
      {
         password = optarg;
      }
      else if (pgmoneta_compare_string(optname, "L") || pgmoneta_compare_string(optname, "logfile"))
      {
         logfile = optarg;
      }
      else if (pgmoneta_compare_string(optname, "v") || pgmoneta_compare_string(optname, "verbose"))
      {
         verbose = true;
      }
      else if (pgmoneta_compare_string(optname, "V") || pgmoneta_compare_string(optname, "version"))
      {
         version();
      }
      else if (pgmoneta_compare_string(optname, "F") || pgmoneta_compare_string(optname, "format"))
      {
         if (!strncmp(optarg, "json", MISC_LENGTH))
         {
            output_format = MANAGEMENT_OUTPUT_FORMAT_JSON;
         }
         else if (!strncmp(optarg, "raw", MISC_LENGTH))
         {
            output_format = MANAGEMENT_OUTPUT_FORMAT_RAW;
         }
         else if (!strncmp(optarg, "text", MISC_LENGTH))
         {
            output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;
         }
         else
         {
            warnx("pgmoneta-cli: Format type is not correct");
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "C") || pgmoneta_compare_string(optname, "compress"))
      {
         if (!strncmp(optarg, "gz", MISC_LENGTH))
         {
            compression = MANAGEMENT_COMPRESSION_GZIP;
         }
         else if (!strncmp(optarg, "zstd", MISC_LENGTH))
         {
            compression = MANAGEMENT_COMPRESSION_ZSTD;
         }
         else if (!strncmp(optarg, "lz4", MISC_LENGTH))
         {
            compression = MANAGEMENT_COMPRESSION_LZ4;
         }
         else if (!strncmp(optarg, "bz2", MISC_LENGTH))
         {
            compression = MANAGEMENT_COMPRESSION_BZIP2;
         }
         else if (!strncmp(optarg, "none", MISC_LENGTH))
         {
            compression = MANAGEMENT_COMPRESSION_NONE;
         }
         else
         {
            warnx("pgmoneta-cli: Invalid compression method. Allowed values: gz, zstd, lz4, bz2, none.");
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "E") || pgmoneta_compare_string(optname, "encrypt"))
      {
         if (!strncmp(optarg, "aes", MISC_LENGTH))
         {
            encryption = MANAGEMENT_ENCRYPTION_AES256_GCM;
         }
         else if (!strncmp(optarg, "aes256", MISC_LENGTH))
         {
            encryption = MANAGEMENT_ENCRYPTION_AES256_GCM;
         }
         else if (!strncmp(optarg, "aes192", MISC_LENGTH))
         {
            encryption = MANAGEMENT_ENCRYPTION_AES192_GCM;
         }
         else if (!strncmp(optarg, "aes128", MISC_LENGTH))
         {
            encryption = MANAGEMENT_ENCRYPTION_AES128_GCM;
         }
         else if (!strncmp(optarg, "none", MISC_LENGTH))
         {
            encryption = MANAGEMENT_ENCRYPTION_NONE;
         }
         else
         {
            warnx("pgmoneta-cli: Invalid encryption method. Allowed values: aes, aes256, aes192, aes128, none.");
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "s") || pgmoneta_compare_string(optname, "sort"))
      {
         if (!strncmp(optarg, "asc", 3) || !strncmp(optarg, "desc", 4))
         {
            sort_option = optarg;
         }
         else
         {
            warnx("pgmoneta-cli: Invalid sort order. Allowed values: asc, desc.");
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "cascade"))
      {
         cascade = true;
      }
      else if (pgmoneta_compare_string(optname, "force"))
      {
         force = true;
      }
      else if (pgmoneta_compare_string(optname, "async"))
      {
         async = true;
      }
      else if (pgmoneta_compare_string(optname, "deep"))
      {
         deep = true;
      }
      else if (pgmoneta_compare_string(optname, "?") || pgmoneta_compare_string(optname, "help"))
      {
         usage();
         exit(0);
      }
   }

   if (getuid() == 0)
   {
      warnx("pgmoneta-cli: Running as root is not allowed for security reasons.");
      exit(1);
   }

   if (argc <= 1)
   {
      usage();
      exit(1);
   }

   size = sizeof(struct cli_configuration);
   if (pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &shmem))
   {
      warnx("pgmoneta-cli: Failed to allocate shared memory. Check system resources and permissions.");
      exit(1);
   }
   pgmoneta_init_cli_configuration(shmem);

   if (!parse_command(argc, argv, optind, &parsed, command_table, command_count))
   {
      if (argc > optind)
      {
         char* command = argv[optind];
         display_helper(command);
      }
      else
      {
         usage();
      }
      exit_code = 1;
      goto done;
   }

   if (async && parsed.cmd->action != MANAGEMENT_BACKUP &&
       parsed.cmd->action != MANAGEMENT_DELETE &&
       parsed.cmd->action != MANAGEMENT_ARCHIVE &&
       parsed.cmd->action != MANAGEMENT_RESTORE)
   {
      warnx("pgmoneta-cli: --async is only supported for backup, delete, archive, and restore");
      exit(1);
   }

   if (deep && parsed.cmd->action != MANAGEMENT_VERIFY)
   {
      warnx("pgmoneta-cli: --deep is only supported for verify");
      exit(1);
   }

   need_server_conn = parsed.cmd->action != MANAGEMENT_COMPRESS && parsed.cmd->action != MANAGEMENT_DECOMPRESS && parsed.cmd->action != MANAGEMENT_ENCRYPT && parsed.cmd->action != MANAGEMENT_DECRYPT;

   if (configuration_path != NULL)
   {
      ret = pgmoneta_validate_config_file(configuration_path);

      if (ret == EINVAL)
      {
         errx(1, "Configuration file contains binary data or is invalid: %s\n"
                 "Configuration must be a text file",
              configuration_path);
      }
      else if (ret == ENOENT)
      {
         errx(1, "Configuration file error: %s\n"
                 "File not found or not accessible",
              configuration_path);
      }
      else if (ret == EACCES)
      {
         errx(1, "Cannot read configuration file: %s\n"
                 "Permission denied",
              configuration_path);
      }
      else if (ret != 0)
      {
         errx(1, "Configuration file validation failed: %s (error code: %d)",
              configuration_path, ret);
      }

      ret = pgmoneta_read_cli_configuration(shmem, configuration_path);
      if (ret == ENOENT)
      {
         errx(1, "Configuration file not found: %s\n"
                 "Please ensure the file exists and is readable",
              configuration_path);
      }
      else if (ret == EINVAL)
      {
         errx(1, "Configuration syntax error in: %s\n"
                 "\n"
                 "Connection settings (choose one):\n"
                 "  1. TCP: hose = <hostname> AND port = <port>\n"
                 "  2. Unix: unix_socket_dir = <path>\n"
                 "\n"
                 "Optinal settings:\n"
                 "  - log_type = console|file (default: console)\n"
                 "  - log_level = (debug5|debug4|debug3|debug2|debug1|info|warn|error|fatal) (default: info)\n"
                 "  - log_path = /path/to/logfile (optional if log_type = console)\n"
                 "  - log_mode = create|append (default: append)\n"
                 "\n"
                 "Example1 (TCP connection):\n"
                 "  host = localhost\n"
                 "  port = 5432\n"
                 "  log_type = console\n"
                 "  log_level = info"
                 "\n"
                 "Example2 (Unix socket connection):\n"
                 "  unix_socket_dir = /tmp\n"
                 "  log_type = file\n"
                 "  log_path = /var/log/pgmoneta-cli.log",
              configuration_path);
      }
      else if (ret != 0)
      {
         errx(1, "Failed to read configuration: %s (error code: %d)",
              configuration_path, ret);
      }

      ret = pgmoneta_validate_cli_configuration(shmem);
      if (ret)
      {
         errx(1, "pgmoneta-cli: Invalid configuration after parsing: %s", configuration_path);
      }

      if (logfile)
      {
         cli_cfg = (struct cli_configuration*)shmem;

         cli_cfg->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
         memset(&cli_cfg->common.log_path[0], 0, MISC_LENGTH);
         memcpy(&cli_cfg->common.log_path[0], logfile, MIN((size_t)MISC_LENGTH - 1, strlen(logfile)));
      }

      if (pgmoneta_start_logging())
      {
         exit(1);
      }
      cli_cfg = (struct cli_configuration*)shmem;
   }
   else
   {
      char default_conf[] = PGMONETA_CLI_DEFAULT_CONFIG_FILE_PATH;
      ret = pgmoneta_read_cli_configuration(shmem, default_conf);
      if (ret)
      {
         /* Default config file not found or can't be read
          * This is acceptable if all required parameters are provided via flags */
         if (need_server_conn && (host == NULL || port == NULL))
         {
            warnx("pgmoneta-cli: No configuration file found and missing required arguments. Either provide a config file or use '--host' (-h) and '--port' (-p) flags.");
            exit(1);
         }
      }
      else
      {
         ret = pgmoneta_validate_cli_configuration(shmem);
         if (ret)
         {
            errx(1, "pgmoneta-cli: Invalid configuration after parsing: %s", default_conf);
         }

         configuration_path = default_conf;

         if (logfile)
         {
            cli_cfg = (struct cli_configuration*)shmem;

            cli_cfg->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
            memset(&cli_cfg->common.log_path[0], 0, MISC_LENGTH);
            memcpy(&cli_cfg->common.log_path[0], logfile, MIN((size_t)MISC_LENGTH - 1, strlen(logfile)));
         }

         if (pgmoneta_start_logging())
         {
            exit(1);
         }
         cli_cfg = (struct cli_configuration*)shmem;
      }
   }

   /* Merge config values for host/port, compression, encryption with proper precedence
    * Precedence: flags > -c config > default config > hard defaults
    */
   if (cli_cfg != NULL)
   {
      if (host == NULL && strlen(cli_cfg->host) > 0)
      {
         host = &cli_cfg->host[0];
      }
      if (port == NULL && cli_cfg->port > 0)
      {
         memset(port_buf, 0, sizeof(port_buf));
         pgmoneta_snprintf(port_buf, sizeof(port_buf), "%d", cli_cfg->port);
         port = &port_buf[0];
      }

      if (compression == MANAGEMENT_COMPRESSION_UNKNOWN)
      {
         compression = cli_cfg->compression;
      }
      if (encryption == MANAGEMENT_ENCRYPTION_UNKNOWN)
      {
         encryption = cli_cfg->encryption;
      }
   }

   if (compression == MANAGEMENT_COMPRESSION_UNKNOWN)
   {
      compression = MANAGEMENT_COMPRESSION_ZSTD;
   }
   if (encryption == MANAGEMENT_ENCRYPTION_UNKNOWN)
   {
      encryption = MANAGEMENT_ENCRYPTION_AES256_GCM;
   }

   bool have_host_port = host != NULL && port != NULL;
   bool have_uds = cli_cfg != NULL && strlen(cli_cfg->common.unix_socket_dir) > 0;

   if (need_server_conn && !have_host_port && !have_uds)
   {
      warnx("pgmoneta-cli: No connection information provided. Supply --host/--port for remote or set unix_socket_dir in pgmoneta_cli.conf for local.");
      exit_code = 1;
      goto done;
   }

   /* Attempt Unix socket first when no host/port was given and a config is loaded */
   if (!have_host_port && have_uds)
   {
      if (pgmoneta_connect_unix_socket(cli_cfg->common.unix_socket_dir, MAIN_UDS, &socket))
      {
         warnx("pgmoneta-cli: Failed to connect via Unix socket at '%s/%s'. Check that the daemon is running and that unix_socket_dir in pgmoneta.conf matches the value in your pgmoneta_cli.conf.",
               cli_cfg->common.unix_socket_dir, MAIN_UDS);
         if (need_server_conn)
         {
            exit_code = 1;
            goto done;
         }
         else
         {
            goto execute;
         }
      }
      is_server_conn = 1;
   }
   else if (need_server_conn)
   {
      /* Remote connection (host/port supplied) */
      if (pgmoneta_connect(host, atoi(port), &socket))
      {
         warnx("pgmoneta-cli: Cannot reach the server at '%s:%s'. Check network connection and firewall settings.", host, port);
         exit_code = 1;
         goto done;
      }

      /* User name */
      if (username == NULL)
      {
username:
         printf("User name: ");

         memset(&un, 0, sizeof(un));
         if (fgets(&un[0], sizeof(un), stdin) == NULL)
         {
            exit_code = 1;
            goto done;
         }
         un[strlen(un) - 1] = 0;
         username = &un[0];
      }

      if (username == NULL || strlen(username) == 0)
      {
         goto username;
      }

      /* Password */
      if (password == NULL)
      {
password:
         if (password != NULL)
         {
            free(password);
            password = NULL;
         }

         printf("Password : ");
         password = pgmoneta_get_password();
         printf("\n");
      }
      else
      {
         do_free = false;
      }

      // Validate password is valid UTF-8
      if (!pgmoneta_utf8_valid((unsigned char*)password, strlen(password)))
      {
         printf("pgmoneta-cli: Invalid password: not valid UTF-8\n");
         goto password;
      }

      // Enforce the password byte-length limit
      if (strlen(password) >= MAX_PASSWORD_LENGTH)
      {
         printf("pgmoneta-cli: Invalid password: too long (max %d bytes)\n", MAX_PASSWORD_LENGTH - 1);
         goto password;
      }

      /* Authenticate */
      if (pgmoneta_remote_management_scram_sha256(username, password, socket, &s_ssl) != AUTH_SUCCESS)
      {
         if (need_server_conn)
         {
            warnx("pgmoneta-cli: Authentication failed for user '%s'. Verify username and password.", username);
            goto done;
         }
         else
         {
            goto execute;
         }
      }

      is_server_conn = 1;
   }

execute:

   if (parsed.cmd->action == MANAGEMENT_BACKUP)
   {
      if (parsed.args[1])
      {
         exit_code = backup(s_ssl, socket, parsed.args[0], compression, encryption, parsed.args[1], output_format, async);
      }
      else
      {
         exit_code = backup(s_ssl, socket, parsed.args[0], compression, encryption, NULL, output_format, async);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_LIST_BACKUP)
   {
      exit_code = list_backup(s_ssl, socket, parsed.args[0], sort_option, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_S3_LS)
   {
      exit_code = list_s3_objects(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_S3_RESTORE)
   {
      if (parsed.args[3])
      {
         exit_code = restore_s3_objects(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], compression, encryption, output_format);
      }
      else
      {
         exit_code = restore_s3_objects(s_ssl, socket, parsed.args[0], parsed.args[1], NULL, parsed.args[2], compression, encryption, output_format);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_AZURE_LS)
   {
      exit_code = list_azure_objects(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_AZURE_RESTORE)
   {
      if (parsed.args[3])
      {
         exit_code = restore_azure_objects(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], compression, encryption, output_format);
      }
      else
      {
         exit_code = restore_azure_objects(s_ssl, socket, parsed.args[0], parsed.args[1], NULL, parsed.args[2], compression, encryption, output_format);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_GCS_RESTORE)
   {
      if (parsed.args[3])
      {
         exit_code = restore_gcs_objects(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], compression, encryption, output_format);
      }
      else
      {
         exit_code = restore_gcs_objects(s_ssl, socket, parsed.args[0], parsed.args[1], NULL, parsed.args[2], compression, encryption, output_format);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_S3_DELETE)
   {
      exit_code = delete_s3_objects(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_RESTORE)
   {
      if (parsed.args[3])
      {
         exit_code = restore(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], compression, encryption, output_format, async);
      }
      else
      {
         exit_code = restore(s_ssl, socket, parsed.args[0], parsed.args[1], NULL, parsed.args[2], compression, encryption, output_format, async);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_VERIFY)
   {
      if (parsed.args[3])
      {
         exit_code = verify(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], deep, compression, encryption, output_format);
      }
      else
      {
         exit_code = verify(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], "failed", deep, compression, encryption, output_format);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_ARCHIVE)
   {
      if (parsed.args[3])
      {
         exit_code = archive(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], compression, encryption, output_format, async);
      }
      else
      {
         exit_code = archive(s_ssl, socket, parsed.args[0], parsed.args[1], NULL, parsed.args[2], compression, encryption, output_format, async);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_DELETE)
   {
      exit_code = delete(s_ssl, socket, parsed.args[0], parsed.args[1], force, compression, encryption, output_format, async);
   }
   else if (parsed.cmd->action == MANAGEMENT_SHUTDOWN)
   {
      exit_code = pgmoneta_shutdown(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_STATUS)
   {
      exit_code = status(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_STATUS_DETAILS)
   {
      exit_code = details(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_PING)
   {
      exit_code = ping(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_RESET)
   {
      exit_code = reset(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_RELOAD)
   {
      exit_code = reload(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_RETAIN)
   {
      exit_code = retain(s_ssl, socket, parsed.args[0], parsed.args[1], cascade, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_EXPUNGE)
   {
      exit_code = expunge(s_ssl, socket, parsed.args[0], parsed.args[1], cascade, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_DECRYPT)
   {
      if (is_server_conn)
      {
         exit_code = decrypt_data_server(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else
      {
         exit_code = decrypt_data_client(parsed.args[0]);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_ENCRYPT)
   {
      if (is_server_conn)
      {
         exit_code = encrypt_data_server(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else
      {
         exit_code = encrypt_data_client(parsed.args[0]);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_DECOMPRESS)
   {
      if (is_server_conn)
      {
         exit_code = decompress_data_server(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else
      {
         exit_code = decompress_data_client(parsed.args[0]);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_COMPRESS)
   {
      if (is_server_conn)
      {
         exit_code = compress_data_server(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else
      {
         uint8_t local_compression = COMPRESSION_CLIENT_ZSTD; // Using default compression for client-side
         exit_code = compress_data_client(parsed.args[0], local_compression);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_INFO)
   {
      exit_code = info(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_ANNOTATE)
   {
      exit_code = annotate(s_ssl, socket, parsed.args[0], parsed.args[1], parsed.args[2], parsed.args[3], parsed.args[4], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_JOB)
   {
      if (pgmoneta_compare_string(parsed.cmd->subcommand, ""))
      {
         exit_code = job_request(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else if (pgmoneta_compare_string(parsed.cmd->subcommand, "status"))
      {
         exit_code = job_status_request(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
      }
      else if (pgmoneta_compare_string(parsed.cmd->subcommand, "remove"))
      {
         exit_code = job_remove_request(s_ssl, socket,
                                        pgmoneta_compare_string(parsed.args[0], "all") ? NULL : parsed.args[0],
                                        compression, encryption, output_format);
      }
      else if (pgmoneta_compare_string(parsed.cmd->subcommand, "list"))
      {
         if (pgmoneta_compare_string(parsed.args[0], "all") && parsed.args[1] == NULL)
         {
            exit_code = job_list_all_request(s_ssl, socket, compression, encryption, output_format);
         }
         else if (pgmoneta_compare_string(parsed.args[0], "server") && parsed.args[1] != NULL)
         {
            exit_code = job_list_server_request(s_ssl, socket, parsed.args[1], compression, encryption, output_format);
         }
         else if (pgmoneta_compare_string(parsed.args[0], "status") && parsed.args[1] != NULL)
         {
            exit_code = job_list_status_request(s_ssl, socket, parsed.args[1], compression, encryption, output_format);
         }
         else
         {
            warnx("pgmoneta-cli: job list expects 'all', 'server <server>', or 'status <status>'");
            exit_code = 1;
         }
      }
      else
      {
         warnx("pgmoneta-cli: invalid job action");
         exit_code = 1;
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_MODE)
   {
      exit_code = mode(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_PROGRESS)
   {
      exit_code = progress(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_CONF_LS)
   {
      exit_code = conf_ls(s_ssl, socket, compression, encryption, output_format);
   }
   else if (parsed.cmd->action == MANAGEMENT_CONF_GET)
   {
      if (parsed.args[0])
      {
         exit_code = conf_get(s_ssl, socket, parsed.args[0], compression, encryption, output_format);
      }
      else
      {
         exit_code = conf_get(s_ssl, socket, NULL, compression, encryption, output_format);
      }
   }
   else if (parsed.cmd->action == MANAGEMENT_CONF_SET)
   {
      exit_code = conf_set(s_ssl, socket, parsed.args[0], parsed.args[1], compression, encryption, output_format);
   }

done:

   if (s_ssl != NULL)
   {
      int res;
      SSL_CTX* ctx = SSL_get_SSL_CTX(s_ssl);
      res = SSL_shutdown(s_ssl);
      if (res == 0)
      {
         SSL_shutdown(s_ssl);
      }
      SSL_free(s_ssl);
      SSL_CTX_free(ctx);
   }

   pgmoneta_disconnect(socket);
   pgmoneta_stop_logging();
   pgmoneta_destroy_shared_memory(shmem, size);

   if (do_free)
   {
      free(password);
   }

   if (verbose)
   {
      if (exit_code == 0)
      {
         printf("Success (0)\n");
      }
      else
      {
         printf("Error (%d)\n", exit_code);
      }
   }

   return exit_code;
}

static void
help_backup(void)
{
   printf("Backup a server\n");
   printf("  pgmoneta-cli backup <server> [identifier]\n");
}

static void
help_list_backup(void)
{
   printf("List backups for a server\n");
   printf("  pgmoneta-cli list-backup <server> [--sort asc|desc]\n");
}
static void
help_s3(void)
{
   printf("Manage the s3\n");
   printf("  pgmoneta-cli s3 ls <server>\n");
   printf("  pgmoneta-cli s3 restore <server> <prefix> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>\n");
   printf("  pgmoneta-cli s3 delete <server> <prefix>\n");
}

static void
help_azure(void)
{
   printf("Manage the azure\n");
   printf("  pgmoneta-cli azure ls <server> [prefix]\n");
   printf("  pgmoneta-cli azure restore <server> <label> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>\n");
}

static void
help_gcs(void)
{
   printf("Manage the gcs\n");
   printf("  pgmoneta-cli gcs restore <server> <label> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>\n");
}

static void
help_restore(void)
{
   printf("Restore a backup for a server\n");
   printf("  pgmoneta-cli restore <server> <timestamp|oldest|newest> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>\n");
}

static void
help_verify(void)
{
   printf("Verify a backup for a server\n");
   printf("  pgmoneta-cli verify <server> <timestamp|oldest|newest> <directory> [failed|all]\n");
   printf("  --deep                   Also reconstruct an incremental chain to confirm it is restorable\n");
}

static void
help_archive(void)
{
   printf("Archive a backup for a server\n");
   printf("  pgmoneta-cli archive <server> <timestamp|oldest|newest> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>\n");
}

static void
help_delete(void)
{
   printf("Delete a backup for a server\n");
   printf("  pgmoneta-cli delete [--force] <server> <timestamp|oldest|newest>\n");
}

static void
help_retain(void)
{
   printf("Retain a backup for a server\n");
   printf("  pgmoneta-cli retain [--cascade] <server> <timestamp|oldest|newest>\n");
}

static void
help_expunge(void)
{
   printf("Expunge a backup for a server\n");
   printf("  pgmoneta-cli expunge [--cascade] <server> <timestamp|oldest|newest>\n");
}

static void
help_decrypt(void)
{
   printf("Decrypt an .aes file created by pgmoneta-cli archive\n");
   printf("  pgmoneta-cli decrypt <file>\n");
}

static void
help_encrypt(void)
{
   printf("Encrypt a single file in place\n");
   printf("  pgmoneta-cli encrypt <file>\n");
}

static void
help_decompress(void)
{
   printf("Decompress a file using configured method\n");
   printf("  pgmoneta-cli decompress <file>\n");
}

static void
help_compress(void)
{
   printf("Compress a single file using configured method\n");
   printf("  pgmoneta-cli compress <file>\n");
}

static void
help_shutdown(void)
{
   printf("Shutdown pgmoneta\n");
   printf("  pgmoneta-cli shutdown\n");
}

static void
help_ping(void)
{
   printf("Check if pgmoneta is alive\n");
   printf("  pgmoneta-cli ping\n");
}

static void
help_status_details(void)
{
   printf("Status of pgmoneta\n");
   printf("  pgmoneta-cli status [details]\n");
}

static void
help_conf(void)
{
   printf("Manage the configuration\n");
   printf("  pgmoneta-cli conf [reload]\n");
   printf("  pgmoneta-cli conf [ls]\n");
   printf("  pgmoneta-cli conf [get] <parameter_name>\n");
   printf("  pgmoneta-cli conf [set] <parameter_name> <parameter_value>\n");
}

static void
help_clear(void)
{
   printf("Reset data\n");
   printf("  pgmoneta-cli clear [prometheus]\n");
}

static void
help_info(void)
{
   printf("Information about a backup\n");
   printf("  pgmoneta-cli info <server> <timestamp|oldest|newest>\n");
}

static void
help_annotate(void)
{
   printf("Annotate a backup with comments\n");
   printf("  pgmoneta-cli annotate <server> <timestamp|oldest|newest> <add|update|remove> <key> [comment]\n");
}

static void
help_job(void)
{
   printf("Manage jobs\n");
   printf("  pgmoneta-cli job <job_id>                              Retrieve a job\n");
   printf("  pgmoneta-cli job status <server> <command>              Retrieve the latest job status\n");
   printf("  pgmoneta-cli job remove <job_id>                        Remove one persisted job\n");
   printf("  pgmoneta-cli job remove all                             Remove persisted jobs\n");
   printf("  pgmoneta-cli job list all                               List all jobs\n");
   printf("  pgmoneta-cli job list server <server>                   List jobs for a server\n");
   printf("  pgmoneta-cli job list status <Running|Completed|Failed> List jobs by status\n");
}

static void
help_mode(void)
{
   printf("Switch mode of a server\n");
   printf("  pgmoneta-cli mode <server> <online|offline>\n");
}

static void
help_progress(void)
{
   printf("Get progress for a command\n");
   printf("  pgmoneta-cli progress <server> backup\n");
}

static void
display_helper(char* command)
{
   if (pgmoneta_compare_string(command, COMMAND_BACKUP))
   {
      help_backup();
   }
   else if (pgmoneta_compare_string(command, COMMAND_LIST_BACKUP))
   {
      help_list_backup();
   }
   else if (pgmoneta_compare_string(command, COMMAND_S3))
   {
      help_s3();
   }
   else if (pgmoneta_compare_string(command, COMMAND_AZURE))
   {
      help_azure();
   }
   else if (pgmoneta_compare_string(command, COMMAND_GCS))
   {
      help_gcs();
   }
   else if (pgmoneta_compare_string(command, COMMAND_RESTORE))
   {
      help_restore();
   }
   else if (pgmoneta_compare_string(command, COMMAND_VERIFY))
   {
      help_verify();
   }
   else if (pgmoneta_compare_string(command, COMMAND_ARCHIVE))
   {
      help_archive();
   }
   else if (pgmoneta_compare_string(command, COMMAND_DELETE))
   {
      help_delete();
   }
   else if (pgmoneta_compare_string(command, COMMAND_RETAIN))
   {
      help_retain();
   }
   else if (pgmoneta_compare_string(command, COMMAND_EXPUNGE))
   {
      help_expunge();
   }
   else if (pgmoneta_compare_string(command, COMMAND_DECRYPT))
   {
      help_decrypt();
   }
   else if (pgmoneta_compare_string(command, COMMAND_ENCRYPT))
   {
      help_encrypt();
   }
   else if (pgmoneta_compare_string(command, COMMAND_DECOMPRESS))
   {
      help_decompress();
   }
   else if (pgmoneta_compare_string(command, COMMAND_COMPRESS))
   {
      help_compress();
   }
   else if (pgmoneta_compare_string(command, COMMAND_PING))
   {
      help_ping();
   }
   else if (pgmoneta_compare_string(command, COMMAND_SHUTDOWN))
   {
      help_shutdown();
   }
   else if (pgmoneta_compare_string(command, COMMAND_STATUS))
   {
      help_status_details();
   }
   else if (pgmoneta_compare_string(command, COMMAND_CONF))
   {
      help_conf();
   }
   else if (pgmoneta_compare_string(command, COMMAND_CLEAR))
   {
      help_clear();
   }
   else if (pgmoneta_compare_string(command, COMMAND_INFO))
   {
      help_info();
   }
   else if (pgmoneta_compare_string(command, COMMAND_ANNOTATE))
   {
      help_annotate();
   }
   else if (pgmoneta_compare_string(command, COMMAND_JOB))
   {
      help_job();
   }
   else if (pgmoneta_compare_string(command, COMMAND_MODE))
   {
      help_mode();
   }
   else if (pgmoneta_compare_string(command, COMMAND_PROGRESS))
   {
      help_progress();
   }
   else
   {
      usage();
   }
}

static int
backup(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, char* incremental, int32_t output_format, bool async)
{
   if (pgmoneta_management_request_backup(ssl, socket, server, compression, encryption, incremental, output_format, async))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
list_backup(SSL* ssl, int socket, char* server, char* sort_order, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_list_backup(ssl, socket, server, sort_order, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}
static int
list_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_list_s3_objects(ssl, socket, server, prefix, compression, encryption, output_format))
   {
      goto error;
   }
   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }
   return 0;
error:
   return 1;
}

static int
list_azure_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_list_azure_objects(ssl, socket, server, prefix, compression, encryption, output_format))
   {
      goto error;
   }
   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }
   return 0;
error:
   return 1;
}

static int
restore_s3_objects(SSL* ssl, int socket, char* server, char* prefix, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_restore_s3_objects(ssl, socket, server, prefix, position, directory, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:
   return 1;
}

static int
restore_azure_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_restore_azure_objects(ssl, socket, server, label, position, directory, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:
   return 1;
}

static int
delete_s3_objects(SSL* ssl, int socket, char* server, char* prefix, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_delete_s3_objects(ssl, socket, server, prefix, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:
   return 1;
}

static int
restore_gcs_objects(SSL* ssl, int socket, char* server, char* label, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_restore_gcs_objects(ssl, socket, server, label, position, directory, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:
   return 1;
}
static int
restore(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   if (pgmoneta_management_request_restore(ssl, socket, server, backup_id, position, directory, compression, encryption, output_format, async))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
verify(SSL* ssl, int socket, char* server, char* backup_id, char* directory, char* files, bool deep, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_verify(ssl, socket, server, backup_id, directory, files, deep, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
archive(SSL* ssl, int socket, char* server, char* backup_id, char* position, char* directory, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   if (pgmoneta_management_request_archive(ssl, socket, server, backup_id, position, directory, compression, encryption, output_format, async))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
delete(SSL* ssl, int socket, char* server, char* backup_id, bool force, uint8_t compression, uint8_t encryption, int32_t output_format, bool async)
{
   if (pgmoneta_management_request_delete(ssl, socket, server, backup_id, force, compression, encryption, output_format, async))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
pgmoneta_shutdown(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_shutdown(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
status(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_status(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
details(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_status_details(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
ping(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_ping(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
reset(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_reset(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
reload(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_reload(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
retain(SSL* ssl, int socket, char* server, char* backup_id, bool cascade, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_retain(ssl, socket, server, backup_id, cascade, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
expunge(SSL* ssl, int socket, char* server, char* backup_id, bool cascade, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_expunge(ssl, socket, server, backup_id, cascade, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
decrypt_data_client(char* from)
{
   char* to = NULL;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("Decryption: File doesn't exist: %s", from);
      goto error;
   }

   if (!pgmoneta_ends_with(from, ".aes"))
   {
      pgmoneta_log_error("Decryption: Unknown file type: %s", from);
      goto error;
   }

   to = pgmoneta_remove_suffix(from, ".aes");

   if (pgmoneta_decrypt_file(from, to, NULL))
   {
      pgmoneta_log_error("Decryption: File encryption failed: %s", from);
      goto error;
   }

   pgmoneta_clear_aes_cache();
   free(to);
   return 0;

error:
   pgmoneta_clear_aes_cache();
   free(to);
   return 1;
}

static int
encrypt_data_client(char* from)
{
   char* to = NULL;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("Encryption: File doesn't exist: %s", from);
      return 1;
   }

   to = pgmoneta_append(to, from);
   to = pgmoneta_append(to, ".aes");

   if (pgmoneta_encrypt_file(from, to, NULL))
   {
      pgmoneta_log_error("Encryption: File encryption failed: %s", from);
      goto error;
   }

   pgmoneta_clear_aes_cache();
   free(to);
   return 0;

error:
   pgmoneta_clear_aes_cache();
   free(to);
   return 1;
}

static int
decompress_data_client(char* from)
{
   char* to = NULL;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("Decompress: File doesn't exist: %s", from);
      goto error;
   }

   if (pgmoneta_extraction_strip_suffix(from, PGMONETA_FILE_TYPE_UNKNOWN, &to))
   {
      pgmoneta_log_error("Decompress: Unknown file type");
      goto error;
   }

   if (pgmoneta_decompress_file(from, to, COMPRESSION_NONE, NULL))
   {
      pgmoneta_log_error("Decompress: File decompression failed");
      goto error;
   }

   free(to);
   return 0;

error:
   free(to);
   return 1;
}

static int
compress_data_client(char* from, uint8_t compression)
{
   const char* suffix = NULL;
   char* to = NULL;

   if (!pgmoneta_exists(from))
   {
      pgmoneta_log_error("Compress: File doesn't exist: %s", from);
      goto error;
   }

   if (pgmoneta_compression_get_suffix(compression, &suffix) || suffix == NULL)
   {
      pgmoneta_log_error("Compress: Unknown compression type: %d", compression);
      goto error;
   }

   to = pgmoneta_append(to, from);
   to = pgmoneta_append(to, suffix);

   if (pgmoneta_compress_file(from, to, compression, NULL))
   {
      pgmoneta_log_error("Compress: File compression failed");
      goto error;
   }

   free(to);
   return 0;

error:
   free(to);
   return 1;
}

static int
decrypt_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_decrypt(ssl, socket, path, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
encrypt_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_encrypt(ssl, socket, path, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
decompress_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_decompress(ssl, socket, path, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
compress_data_server(SSL* ssl, int socket, char* path, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_compress(ssl, socket, path, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
info(SSL* ssl, int socket, char* server, char* backup, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_info(ssl, socket, server, backup, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
annotate(SSL* ssl, int socket, char* server, char* backup, char* action, char* key, char* comment, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_annotate(ssl, socket, server, backup, action, key, comment, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
job_request(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job(ssl, socket, job_id, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
job_remove_request(SSL* ssl, int socket, char* job_id, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job_remove(ssl, socket, job_id, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
job_status_request(SSL* ssl, int socket, char* server, char* operation, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job_status(ssl, socket, server, operation, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
job_list_all_request(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job_list_all(ssl, socket, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
job_list_server_request(SSL* ssl, int socket, char* server, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job_list_server(ssl, socket, server, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
job_list_status_request(SSL* ssl, int socket, char* status, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_job_list_status(ssl, socket, status, compression, encryption, output_format))
   {
      return 1;
   }

   if (process_result(ssl, socket, output_format))
   {
      return 1;
   }

   return 0;
}

static int
mode(SSL* ssl, int socket, char* server, char* action, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_mode(ssl, socket, server, action, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
progress(SSL* ssl, int socket, char* server, char* command, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_progress(ssl, socket, server, command, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
conf_ls(SSL* ssl, int socket, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_conf_ls(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_result(ssl, socket, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
conf_get(SSL* ssl, int socket, char* config_key, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_conf_get(ssl, socket, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_get_result(ssl, socket, config_key, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
conf_set(SSL* ssl, int socket, char* config_key, char* config_value, uint8_t compression, uint8_t encryption, int32_t output_format)
{
   if (pgmoneta_management_request_conf_set(ssl, socket, config_key, config_value, compression, encryption, output_format))
   {
      goto error;
   }

   if (process_set_result(ssl, socket, config_key, output_format))
   {
      goto error;
   }

   return 0;

error:

   return 1;
}

static int
process_result(SSL* ssl, int socket, int32_t output_format)
{
   struct json* read = NULL;
   struct json* outcome = NULL;

   if (pgmoneta_management_read_json(ssl, socket, NULL, NULL, &read))
   {
      goto error;
   }

   if (MANAGEMENT_OUTPUT_FORMAT_RAW != output_format)
   {
      translate_json_object(read);
   }

   if (MANAGEMENT_OUTPUT_FORMAT_TEXT == output_format)
   {
      pgmoneta_json_print(read, FORMAT_TEXT);
   }
   else
   {
      pgmoneta_json_print(read, FORMAT_JSON);
   }

   /* Success == 0, Error == 1: report the operation's own outcome, not
    * just whether a response was received. */
   outcome = (struct json*)pgmoneta_json_get(read, MANAGEMENT_CATEGORY_OUTCOME);

   if (outcome && !(bool)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_STATUS))
   {
      pgmoneta_json_destroy(read);
      return 1;
   }

   pgmoneta_json_destroy(read);

   return 0;

error:

   pgmoneta_json_destroy(read);

   return 1;
}

static int
process_get_result(SSL* ssl, int socket, char* config_key, int32_t output_format)
{
   struct json* read = NULL;
   bool is_char = false;
   char* char_res = NULL;
   struct json* json_res = NULL;
   uintptr_t res;

   if (pgmoneta_management_read_json(ssl, socket, NULL, NULL, &read))
   {
      goto error;
   }

   if (get_config_key_result(config_key, read, &res, output_format))
   {
      if (MANAGEMENT_OUTPUT_FORMAT_JSON == output_format)
      {
         json_res = (struct json*)res;
         pgmoneta_json_print(json_res, FORMAT_JSON);
      }
      else
      {
         is_char = true;
         char_res = (char*)res;
         printf("%s\n", char_res);
      }
      goto error;
   }

   if (!config_key) // error response | complete configuration
   {
      json_res = (struct json*)res;

      if (MANAGEMENT_OUTPUT_FORMAT_RAW != output_format)
      {
         translate_json_object(json_res);
      }

      if (MANAGEMENT_OUTPUT_FORMAT_TEXT == output_format)
      {
         pgmoneta_json_print(json_res, FORMAT_TEXT);
      }
      else
      {
         pgmoneta_json_print(json_res, FORMAT_JSON);
      }
   }
   else
   {
      if (MANAGEMENT_OUTPUT_FORMAT_JSON == output_format)
      {
         json_res = (struct json*)res;
         pgmoneta_json_print(json_res, FORMAT_JSON);
      }
      else
      {
         is_char = true;
         char_res = (char*)res;
         printf("%s\n", char_res);
      }
   }

   pgmoneta_json_destroy(read);
   if (config_key)
   {
      if (is_char)
      {
         free(char_res);
      }
      else
      {
         pgmoneta_json_destroy(json_res);
      }
   }

   return 0;

error:

   pgmoneta_json_destroy(read);
   if (config_key)
   {
      if (is_char)
      {
         free(char_res);
      }
      else
      {
         pgmoneta_json_destroy(json_res);
      }
   }

   return 1;
}

static int
process_set_result(SSL* ssl, int socket, char* config_key, int32_t output_format)
{
   struct json* read = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   char* conf_status = NULL;
   char* old_value = NULL;
   char* new_value = NULL;
   char* current_value = NULL;
   char* requested_value = NULL;

   if (pgmoneta_management_read_json(ssl, socket, NULL, NULL, &read))
   {
      pgmoneta_log_fatal("Failed to read response from server\n");
      goto error;
   }

   if (!read)
   {
      pgmoneta_log_fatal("No response received\n");
      goto error;
   }

   // For JSON output, just print the raw response
   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(read, FORMAT_JSON);
      pgmoneta_json_destroy(read);
      return 0;
   }

   // Check for standard pgmoneta management response structure
   outcome = (struct json*)pgmoneta_json_get(read, MANAGEMENT_CATEGORY_OUTCOME);
   response = (struct json*)pgmoneta_json_get(read, MANAGEMENT_CATEGORY_RESPONSE);

   // Check for errors first
   if (outcome)
   {
      bool status = (bool)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_STATUS);
      int32_t error_code = (int32_t)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_ERROR);

      if (!status || error_code != 0)
      {
         printf("Configuration change failed\n");
         printf("   Invalid key format: '%s'\n", config_key ? config_key : "unknown");
         printf("   Valid formats: 'key', 'section.key', or 'section.context.key'\n");
         goto error;
      }
   }

   // Parse response for success cases
   if (response)
   {
      conf_status = (char*)pgmoneta_json_get(response, CONFIGURATION_RESPONSE_STATUS);
      old_value = (char*)pgmoneta_json_get(response, CONFIGURATION_RESPONSE_OLD_VALUE);
      new_value = (char*)pgmoneta_json_get(response, CONFIGURATION_RESPONSE_NEW_VALUE);
      current_value = (char*)pgmoneta_json_get(response, CONFIGURATION_RESPONSE_CURRENT_VALUE);
      requested_value = (char*)pgmoneta_json_get(response, CONFIGURATION_RESPONSE_REQUESTED_VALUE);
   }

   // Handle success cases with accurate messaging
   if (conf_status && pgmoneta_compare_string(conf_status, CONFIGURATION_STATUS_SUCCESS))
   {
      printf("Configuration change applied successfully\n");
      printf("   Parameter: %s\n", config_key ? config_key : "unknown");
      printf("   Old value: %s\n", old_value ? old_value : "unknown");
      printf("   New value: %s\n", new_value ? new_value : "unknown");
      printf("   Status: Active (applied to running instance)\n");
   }
   else if (conf_status && pgmoneta_compare_string(conf_status, CONFIGURATION_STATUS_RESTART_REQUIRED))
   {
      printf("Configuration change requires manual restart\n");
      printf("   Parameter: %s\n", config_key ? config_key : "unknown");
      printf("   Current value: %s (unchanged in running instance)\n", current_value ? current_value : "unknown");
      printf("   Requested value: %s (cannot be applied to live instance)\n", requested_value ? requested_value : "unknown");
      printf("   Status: Requires full service restart\n");
   }
   else
   {
      printf("Configuration operation completed\n");
      printf("   Parameter: %s\n", config_key ? config_key : "unknown");
      printf("   Check server logs for details\n");
   }

   pgmoneta_json_destroy(read);
   return 0;

error:
   if (read)
   {
      pgmoneta_json_destroy(read);
   }
   return 1;
}

static int
get_config_key_result(char* config_key, struct json* j, uintptr_t* r, int32_t output_format)
{
   char section[MISC_LENGTH];
   char context[MISC_LENGTH];
   char key[MISC_LENGTH];

   struct json* configuration_js = NULL;
   struct json* filtered_response = NULL;
   struct json* full_response = NULL;
   struct json* outcome_section = NULL;
   struct json* response = NULL;
   struct json* outcome = NULL;
   struct json_iterator* iter = NULL;
   char* config_value = NULL;
   enum value_type section_type;
   uintptr_t section_data;
   int part_count = 0;
   char* parts[4] = {NULL, NULL, NULL, NULL}; // Allow max 4 to detect invalid input
   char* token;
   char* config_key_copy = NULL;

   if (!config_key)
   {
      *r = (uintptr_t)j;
      return 0;
   }

   if (pgmoneta_json_clone(j, &full_response))
   {
      goto error;
   }

   if (pgmoneta_json_create(&filtered_response))
   {
      pgmoneta_json_destroy(full_response);
      goto error;
   }

   memset(section, 0, MISC_LENGTH);
   memset(context, 0, MISC_LENGTH);
   memset(key, 0, MISC_LENGTH);

   size_t config_key_len = strlen(config_key);
   config_key_copy = malloc(config_key_len + 1);
   if (!config_key_copy)
   {
      goto error;
   }
   memcpy(config_key_copy, config_key, config_key_len);
   config_key_copy[config_key_len] = '\0'; // Null terminate

   if (!config_key_copy)
   {
      goto error;
   }

   // Parse the config_key by dots and count them
   token = strtok(config_key_copy, ".");
   while (token != NULL && part_count < 4) // Allow parsing up to 4 parts to detect invalid input
   {
      size_t token_len = strlen(token);
      parts[part_count] = malloc(token_len + 1);
      if (!parts[part_count])
      {
         goto error;
      }
      memcpy(parts[part_count], token, token_len);
      parts[part_count][token_len] = '\0';
      part_count++;
      token = strtok(NULL, ".");
   }

   // Validate the number of parts - only 1, 2, or 3 parts are valid
   if (part_count < 1 || part_count > 3)
   {
      pgmoneta_log_warn("Invalid configuration key format: %s (only 1-3 dot-separated parts are allowed)", config_key);
      goto error;
   }

   // Assign parts based on count
   if (part_count == 1)
   {
      // Single key: config_key
      strncpy(key, parts[0], MISC_LENGTH - 1);
      key[MISC_LENGTH - 1] = '\0';
   }
   else if (part_count == 2)
   {
      // Two parts: section.key
      strncpy(section, parts[0], MISC_LENGTH - 1);
      section[MISC_LENGTH - 1] = '\0';
      strncpy(key, parts[1], MISC_LENGTH - 1);
      key[MISC_LENGTH - 1] = '\0';

      // Treat "pgmoneta" as the main section (empty)
      if (!strcasecmp(section, PGMONETA_MAIN_INI_SECTION))
      {
         memset(section, 0, MISC_LENGTH);
      }
   }
   else if (part_count == 3)
   {
      // Three parts: section.context.key
      strncpy(section, parts[0], MISC_LENGTH - 1);
      section[MISC_LENGTH - 1] = '\0';
      strncpy(context, parts[1], MISC_LENGTH - 1);
      context[MISC_LENGTH - 1] = '\0';
      strncpy(key, parts[2], MISC_LENGTH - 1);
      key[MISC_LENGTH - 1] = '\0';
   }

   response = (struct json*)pgmoneta_json_get(j, MANAGEMENT_CATEGORY_RESPONSE);
   outcome = (struct json*)pgmoneta_json_get(j, MANAGEMENT_CATEGORY_OUTCOME);
   if (!response || !outcome)
   {
      goto error;
   }

   // Check if error response
   if (pgmoneta_json_contains_key(outcome, MANAGEMENT_ARGUMENT_ERROR))
   {
      goto error;
   }

   if (strlen(section) > 0)
   {
      section_data = pgmoneta_json_get_typed(response, section, &section_type);
      pgmoneta_log_debug("Section '%s' has type: %s", section, pgmoneta_value_type_to_string(section_type));

      if (section_type != ValueJSON)
      {
         goto error;
      }

      configuration_js = (struct json*)section_data;

      if (!configuration_js)
      {
         goto error;
      }
   }
   else
   {
      configuration_js = response;
   }

   if (pgmoneta_json_iterator_create(configuration_js, &iter))
   {
      goto error;
   }

   while (pgmoneta_json_iterator_next(iter))
   {
      // Handle three-part keys: section.context.key
      if (strlen(context) > 0)
      {
         // Looking for a specific context (like "mydb" in "limit.mydb.username")
         if (pgmoneta_compare_string(context, iter->key) && iter->value->type == ValueJSON)
         {
            struct json* nested_obj = (struct json*)iter->value->data;
            struct json_iterator* nested_iter;
            pgmoneta_json_iterator_create(nested_obj, &nested_iter);
            while (pgmoneta_json_iterator_next(nested_iter))
            {
               if (pgmoneta_compare_string(key, nested_iter->key))
               {
                  config_value = pgmoneta_value_to_string(nested_iter->value, FORMAT_TEXT, NULL, 0);
                  if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
                  {
                     pgmoneta_json_put(filtered_response, key, (uintptr_t)nested_iter->value->data, nested_iter->value->type);
                  }
                  break;
               }
            }
            pgmoneta_json_iterator_destroy(nested_iter);
            break;
         }
      }
      else if (pgmoneta_compare_string(key, iter->key))
      {
         // Handle single or two-part keys
         if (iter->value->type == ValueJSON)
         {
            struct json* nested_obj = (struct json*)iter->value->data;

            /* Handle enriched values formatted as { "value": N, "string_value": "..." } */
            if (pgmoneta_json_contains_key(nested_obj, "string_value"))
            {
               /* Extract the string value for text output */
               config_value = strdup((char*)pgmoneta_json_get(nested_obj, "string_value"));

               if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
               {
                  /* Emit the full nested object in JSON mode */
                  struct json* cloned = NULL;
                  pgmoneta_json_clone(nested_obj, &cloned);
                  pgmoneta_json_put(filtered_response, key, (uintptr_t)cloned, ValueJSON);
               }
            }
            else
            {
               /* Handle regular JSON objects */
               struct json* server_data = NULL;
               config_value = pgmoneta_value_to_string(iter->value, FORMAT_TEXT, NULL, 0);
               pgmoneta_json_clone(nested_obj, &server_data);
               pgmoneta_json_put(filtered_response, key, (uintptr_t)server_data, ValueJSON);
            }
         }
         else
         {
            config_value = pgmoneta_value_to_string(iter->value, FORMAT_TEXT, NULL, 0);
            pgmoneta_json_put(filtered_response, key, (uintptr_t)iter->value->data, iter->value->type);
         }
         break;
      }
   }

   pgmoneta_json_iterator_destroy(iter);

   if (!config_value) // if key doesn't match with any field in configuration
   {
      goto error;
   }

   pgmoneta_json_put(full_response, MANAGEMENT_CATEGORY_RESPONSE, (uintptr_t)filtered_response, ValueJSON);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON || !config_key)
   {
      *r = (uintptr_t)full_response;
      free(config_value);
      config_value = NULL;
   }
   else
   {
      *r = (uintptr_t)config_value;
      pgmoneta_json_destroy(full_response);
   }

   // Clean up parts
   for (int i = 0; i < part_count; i++)
   {
      free(parts[i]);
      parts[i] = NULL;
   }

   free(config_key_copy);
   config_key_copy = NULL;

   return 0;

error:
   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      // Update the Outcome section to indicate failure
      if (full_response)
      {
         outcome_section = (struct json*)pgmoneta_json_get(full_response, MANAGEMENT_CATEGORY_OUTCOME);
         if (outcome_section)
         {
            pgmoneta_json_put(outcome_section, MANAGEMENT_ARGUMENT_STATUS, (uintptr_t)false, ValueBool);
         }
         // Set empty response section
         pgmoneta_json_put(full_response, MANAGEMENT_CATEGORY_RESPONSE, (uintptr_t)filtered_response, ValueJSON);
         *r = (uintptr_t)full_response;
      }
      else
      {
         pgmoneta_json_put(filtered_response, "Outcome", (uintptr_t)false, ValueBool);
         *r = (uintptr_t)filtered_response;
      }
      free(config_value);
      config_value = NULL;
   }
   else
   {
      free(config_value);
      config_value = NULL;
      config_value = (char*)malloc(6);
      if (config_value)
      {
         pgmoneta_snprintf(config_value, 6, "Error");
      }
      *r = (uintptr_t)config_value;
      pgmoneta_json_destroy(filtered_response);
      if (full_response)
      {
         pgmoneta_json_destroy(full_response);
      }
   }

   // Clean up parts on error
   for (int i = 0; i < part_count; i++)
   {
      free(parts[i]);
      parts[i] = NULL;
   }

   free(config_key_copy);
   config_key_copy = NULL;

   return 1;
}

static char*
translate_command(int32_t cmd_code)
{
   char* command_output = NULL;
   switch (cmd_code)
   {
      case MANAGEMENT_BACKUP:
         command_output = pgmoneta_append(command_output, COMMAND_BACKUP);
         break;
      case MANAGEMENT_LIST_BACKUP:
         command_output = pgmoneta_append(command_output, COMMAND_LIST_BACKUP);
         break;
      case MANAGEMENT_S3_LS:
         command_output = pgmoneta_append(command_output, COMMAND_S3);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "ls");
         break;
      case MANAGEMENT_S3_RESTORE:
         command_output = pgmoneta_append(command_output, COMMAND_S3);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "restore");
         break;
      case MANAGEMENT_AZURE_LS:
         command_output = pgmoneta_append(command_output, COMMAND_AZURE);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "ls");
         break;
      case MANAGEMENT_AZURE_RESTORE:
         command_output = pgmoneta_append(command_output, COMMAND_AZURE);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "restore");
         break;
      case MANAGEMENT_GCS_RESTORE:
         command_output = pgmoneta_append(command_output, COMMAND_GCS);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "restore");
         break;
      case MANAGEMENT_S3_DELETE:
         command_output = pgmoneta_append(command_output, COMMAND_S3);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "delete");
         break;
      case MANAGEMENT_RESTORE:
         command_output = pgmoneta_append(command_output, COMMAND_RESTORE);
         break;
      case MANAGEMENT_ARCHIVE:
         command_output = pgmoneta_append(command_output, COMMAND_ARCHIVE);
         break;
      case MANAGEMENT_DELETE:
         command_output = pgmoneta_append(command_output, COMMAND_DELETE);
         break;
      case MANAGEMENT_SHUTDOWN:
         command_output = pgmoneta_append(command_output, COMMAND_SHUTDOWN);
         break;
      case MANAGEMENT_STATUS:
         command_output = pgmoneta_append(command_output, COMMAND_STATUS);
         break;
      case MANAGEMENT_STATUS_DETAILS:
         command_output = pgmoneta_append(command_output, COMMAND_STATUS_DETAILS);
         break;
      case MANAGEMENT_PING:
         command_output = pgmoneta_append(command_output, COMMAND_PING);
         break;
      case MANAGEMENT_RESET:
         command_output = pgmoneta_append(command_output, COMMAND_RESET);
         break;
      case MANAGEMENT_RELOAD:
         command_output = pgmoneta_append(command_output, COMMAND_RELOAD);
         break;
      case MANAGEMENT_RETAIN:
         command_output = pgmoneta_append(command_output, COMMAND_RETAIN);
         break;
      case MANAGEMENT_EXPUNGE:
         command_output = pgmoneta_append(command_output, COMMAND_EXPUNGE);
         break;
      case MANAGEMENT_DECRYPT:
         command_output = pgmoneta_append(command_output, COMMAND_DECRYPT);
         break;
      case MANAGEMENT_DECOMPRESS:
         command_output = pgmoneta_append(command_output, COMMAND_DECOMPRESS);
         break;
      case MANAGEMENT_COMPRESS:
         command_output = pgmoneta_append(command_output, COMMAND_COMPRESS);
         break;
      case MANAGEMENT_INFO:
         command_output = pgmoneta_append(command_output, COMMAND_INFO);
         break;
      case MANAGEMENT_VERIFY:
         command_output = pgmoneta_append(command_output, COMMAND_VERIFY);
         break;
      case MANAGEMENT_ANNOTATE:
         command_output = pgmoneta_append(command_output, COMMAND_ANNOTATE);
         break;
      case MANAGEMENT_MODE:
         command_output = pgmoneta_append(command_output, COMMAND_MODE);
         break;
      case MANAGEMENT_PROGRESS:
         command_output = pgmoneta_append(command_output, COMMAND_PROGRESS);
         break;
      case MANAGEMENT_CONF_LS:
         command_output = pgmoneta_append(command_output, COMMAND_CONF);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "ls");
         break;
      case MANAGEMENT_CONF_GET:
         command_output = pgmoneta_append(command_output, COMMAND_CONF);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "get");
         break;
      case MANAGEMENT_CONF_SET:
         command_output = pgmoneta_append(command_output, COMMAND_CONF);
         command_output = pgmoneta_append_char(command_output, ' ');
         command_output = pgmoneta_append(command_output, "set");
         break;
      default:
         break;
   }
   return command_output;
}

static char*
translate_output_format(int32_t out_code)
{
   char* output_format_output = NULL;
   switch (out_code)
   {
      case MANAGEMENT_OUTPUT_FORMAT_JSON:
         output_format_output = pgmoneta_append(output_format_output, OUTPUT_FORMAT_JSON);
         break;
      case MANAGEMENT_OUTPUT_FORMAT_TEXT:
         output_format_output = pgmoneta_append(output_format_output, OUTPUT_FORMAT_TEXT);
         break;
      default:
         break;
   }
   return output_format_output;
}

static char*
translate_valid(int32_t valid)
{
   char* valid_output = NULL;
   switch (valid)
   {
      case VALID_TRUE:
         valid_output = pgmoneta_append(valid_output, "yes");
         break;
      case VALID_FALSE:
         valid_output = pgmoneta_append(valid_output, "no");
         break;
      default:
         valid_output = pgmoneta_append(valid_output, "unknown");
         break;
   }
   return valid_output;
}

static char*
translate_compression(int32_t compression_code)
{
   char* compression_output = NULL;
   switch (COMPRESSION_ALGORITHM(compression_code))
   {
      case COMPRESSION_ALG_GZIP:
         compression_output = pgmoneta_append(compression_output, "gzip");
         break;
      case COMPRESSION_ALG_ZSTD:
         compression_output = pgmoneta_append(compression_output, "zstd");
         break;
      case COMPRESSION_ALG_LZ4:
         compression_output = pgmoneta_append(compression_output, "lz4");
         break;
      case COMPRESSION_ALG_BZIP2:
         compression_output = pgmoneta_append(compression_output, "bzip2");
         break;
      case COMPRESSION_ALG_NONE:
         compression_output = pgmoneta_append(compression_output, "none");
         break;
      default:
         return NULL;
   }
   return compression_output;
}

static char*
translate_encryption(int32_t encryption_code)
{
   char* encryption_output = NULL;
   switch (encryption_code)
   {
      case ENCRYPTION_AES_256_GCM:
         encryption_output = pgmoneta_append(encryption_output, "aes-256-gcm");
         break;
      case ENCRYPTION_AES_192_GCM:
         encryption_output = pgmoneta_append(encryption_output, "aes-192-gcm");
         break;
      case ENCRYPTION_AES_128_GCM:
         encryption_output = pgmoneta_append(encryption_output, "aes-128-gcm");
         break;
      default:
         encryption_output = pgmoneta_append(encryption_output, "none");
         break;
   }
   return encryption_output;
}

static char*
translate_storage_engine(int32_t storage_engine)
{
   char* storage_engine_output = NULL;
   switch (storage_engine)
   {
      case STORAGE_ENGINE_LOCAL:
         storage_engine_output = pgmoneta_append(storage_engine_output, "local");
         break;
      case STORAGE_ENGINE_SSH:
         storage_engine_output = pgmoneta_append(storage_engine_output, "ssh");
         break;
      case STORAGE_ENGINE_S3:
         storage_engine_output = pgmoneta_append(storage_engine_output, "s3");
         break;
      case STORAGE_ENGINE_AZURE:
         storage_engine_output = pgmoneta_append(storage_engine_output, "azure");
         break;
      case STORAGE_ENGINE_GCS:
         storage_engine_output = pgmoneta_append(storage_engine_output, "gcs");
         break;
      default:
         storage_engine_output = pgmoneta_append(storage_engine_output, "unknown");
         break;
   }
   return storage_engine_output;
}

static char*
translate_create_slot(int32_t create_slot)
{
   char* create_slot_output = NULL;
   switch (create_slot)
   {
      case CREATE_SLOT_UNDEFINED:
         create_slot_output = pgmoneta_append(create_slot_output, "undefined");
         break;
      case CREATE_SLOT_YES:
         create_slot_output = pgmoneta_append(create_slot_output, "yes");
         break;
      case CREATE_SLOT_NO:
         create_slot_output = pgmoneta_append(create_slot_output, "no");
         break;
      default:
         return NULL;
   }
   return create_slot_output;
}

static char*
translate_hugepage(int32_t hugepage)
{
   char* hugepage_output = NULL;
   switch (hugepage)
   {
      case HUGEPAGE_OFF:
         hugepage_output = pgmoneta_append(hugepage_output, "off");
         break;
      case HUGEPAGE_TRY:
         hugepage_output = pgmoneta_append(hugepage_output, "try");
         break;
      case HUGEPAGE_ON:
         hugepage_output = pgmoneta_append(hugepage_output, "on");
         break;
      default:
         return NULL;
   }
   return hugepage_output;
}

static char*
translate_log_type(int32_t log_type)
{
   char* log_type_output = NULL;
   switch (log_type)
   {
      case PGMONETA_LOGGING_TYPE_FILE:
         log_type_output = pgmoneta_append(log_type_output, "file");
         break;
      case PGMONETA_LOGGING_TYPE_CONSOLE:
         log_type_output = pgmoneta_append(log_type_output, "console");
         break;
      case PGMONETA_LOGGING_TYPE_SYSLOG:
         log_type_output = pgmoneta_append(log_type_output, "syslog");
         break;
      default:
         return NULL;
   }
   return log_type_output;
}

static char*
translate_log_level(int32_t log_level)
{
   char* log_level_output = NULL;
   switch (log_level)
   {
      case PGMONETA_LOGGING_LEVEL_DEBUG1:
      case PGMONETA_LOGGING_LEVEL_DEBUG2:
         log_level_output = pgmoneta_append(log_level_output, "debug");
         break;
      case PGMONETA_LOGGING_LEVEL_INFO:
         log_level_output = pgmoneta_append(log_level_output, "info");
         break;
      case PGMONETA_LOGGING_LEVEL_FATAL:
         log_level_output = pgmoneta_append(log_level_output, "fatal");
         break;
      case PGMONETA_LOGGING_LEVEL_ERROR:
         log_level_output = pgmoneta_append(log_level_output, "error");
         break;
      case PGMONETA_LOGGING_LEVEL_WARN:
         log_level_output = pgmoneta_append(log_level_output, "warn");
         break;
      default:
         return NULL;
   }
   return log_level_output;
}

static char*
translate_log_mode(int32_t log_mode)
{
   char* log_mode_output = NULL;
   switch (log_mode)
   {
      case PGMONETA_LOGGING_MODE_CREATE:
         log_mode_output = pgmoneta_append(log_mode_output, "create");
         break;
      case PGMONETA_LOGGING_MODE_APPEND:
         log_mode_output = pgmoneta_append(log_mode_output, "append");
         break;
      default:
         return NULL;
   }
   return log_mode_output;
}

static char*
int_to_hex(uint32_t num)
{
   char buf[MISC_LENGTH];
   char* ret = NULL;
   memset(buf, 0, MISC_LENGTH);
   pgmoneta_snprintf(buf, MISC_LENGTH, "%X", num);
   ret = pgmoneta_append(ret, buf);
   return ret;
}

static void
translate_backup_argument(struct json* response)
{
   char* translated_valid = NULL;
   char* translated_compression = NULL;
   char* translated_encryption = NULL;
   char* translated_backup_size = NULL;
   char* translated_restore_size = NULL;
   char* translated_biggest_file_size = NULL;
   char* translated_lsn = NULL;
   char* translated_wal = NULL;
   char* translated_delta = NULL;

   translated_backup_size = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_BACKUP_SIZE));
   if (translated_backup_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUP_SIZE, (uintptr_t)translated_backup_size, ValueString);
   }
   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_VALID))
   {
      translated_valid = translate_valid((int32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_VALID));
      if (translated_valid)
      {
         pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_VALID, (uintptr_t)translated_valid, ValueString);
      }
   }
   translated_compression = translate_compression((int32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_COMPRESSION));
   if (translated_compression)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_COMPRESSION, (uintptr_t)translated_compression, ValueString);
   }
   translated_encryption = translate_encryption((int32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_ENCRYPTION));
   if (translated_encryption)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_ENCRYPTION, (uintptr_t)translated_encryption, ValueString);
   }
   translated_restore_size = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_RESTORE_SIZE));
   if (translated_restore_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_RESTORE_SIZE, (uintptr_t)translated_restore_size, ValueString);
   }
   translated_biggest_file_size =
      pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_BIGGEST_FILE_SIZE));
   if (translated_restore_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BIGGEST_FILE_SIZE, (uintptr_t)translated_biggest_file_size, ValueString);
   }
   translated_wal = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_WAL));
   if (translated_wal)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_WAL, (uintptr_t)translated_wal, ValueString);
   }
   translated_delta = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_DELTA));
   if (translated_delta)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_DELTA, (uintptr_t)translated_delta, ValueString);
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_CHECKPOINT_HILSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_CHECKPOINT_HILSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_CHECKPOINT_HILSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_CHECKPOINT_LOLSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_CHECKPOINT_LOLSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_CHECKPOINT_LOLSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_START_HILSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_START_HILSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_START_HILSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_START_LOLSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_START_LOLSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_START_LOLSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_END_HILSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_END_HILSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_END_HILSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   if (pgmoneta_json_contains_key(response, MANAGEMENT_ARGUMENT_END_LOLSN))
   {
      translated_lsn = int_to_hex((uint32_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_END_LOLSN));
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_END_LOLSN, (uintptr_t)translated_lsn, ValueString);
      free(translated_lsn);
      translated_lsn = NULL;
   }

   free(translated_valid);
   free(translated_lsn);
   free(translated_compression);
   free(translated_encryption);
   free(translated_backup_size);
   free(translated_restore_size);
   free(translated_biggest_file_size);
   free(translated_wal);
   free(translated_delta);
}

static void
translate_response_argument(struct json* response)
{
   char* translated_total_space = NULL;
   char* translated_free_space = NULL;
   char* translated_used_space = NULL;

   translated_total_space = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_TOTAL_SPACE));
   if (translated_total_space)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_TOTAL_SPACE, (uintptr_t)translated_total_space, ValueString);
   }
   translated_free_space = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_FREE_SPACE));
   if (translated_free_space)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_FREE_SPACE, (uintptr_t)translated_free_space, ValueString);
   }
   translated_used_space = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_USED_SPACE));
   if (translated_used_space)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_USED_SPACE, (uintptr_t)translated_used_space, ValueString);
   }

   free(translated_total_space);
   free(translated_free_space);
   free(translated_used_space);
}

static void
translate_server_retention_argument(struct json* response, char* tag)
{
   if ((int32_t)pgmoneta_json_get(response, tag) < 0)
   {
      pgmoneta_json_put(response, tag, (uintptr_t)UNSPECIFIED, ValueString);
   }
}

static void
translate_servers_argument(struct json* response)
{
   char* translated_workspace_size = NULL;
   char* translated_hotstandby_size = NULL;
   char* translated_server_size = NULL;

   translated_workspace_size = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response,
                                                                                        MANAGEMENT_ARGUMENT_WORKSPACE_FREE_SPACE));
   if (translated_workspace_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_WORKSPACE_FREE_SPACE, (uintptr_t)translated_workspace_size, ValueString);
   }

   translated_hotstandby_size = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_HOT_STANDBY_SIZE));
   if (translated_hotstandby_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_HOT_STANDBY_SIZE, (uintptr_t)translated_hotstandby_size, ValueString);
   }

   translated_server_size = pgmoneta_translate_file_size((uint64_t)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVER_SIZE));
   if (translated_server_size)
   {
      pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER_SIZE, (uintptr_t)translated_server_size, ValueString);
   }

   translate_server_retention_argument(response, MANAGEMENT_ARGUMENT_RETENTION_DAYS);
   translate_server_retention_argument(response, MANAGEMENT_ARGUMENT_RETENTION_WEEKS);
   translate_server_retention_argument(response, MANAGEMENT_ARGUMENT_RETENTION_MONTHS);
   translate_server_retention_argument(response, MANAGEMENT_ARGUMENT_RETENTION_YEARS);

   free(translated_server_size);
   free(translated_hotstandby_size);
   free(translated_workspace_size);
}

static void
translate_configuration(struct json* response)
{
   char* translated_compression = NULL;
   char* translated_encryption = NULL;
   char* translated_storage_engine = NULL;
   char* translated_create_slot = NULL;
   char* translated_hugepage = NULL;
   char* translated_log_type = NULL;
   char* translated_log_level = NULL;
   char* translated_log_mode = NULL;
   struct json* nested = NULL;

   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_COMPRESSION))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_COMPRESSION);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_compression = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_compression = translate_compression((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_COMPRESSION, (uintptr_t)translated_compression, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_ENCRYPTION))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_ENCRYPTION);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_encryption = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_encryption = translate_encryption((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_ENCRYPTION, (uintptr_t)translated_encryption, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_STORAGE_ENGINE))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_STORAGE_ENGINE);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_storage_engine = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_storage_engine = translate_storage_engine((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_STORAGE_ENGINE, (uintptr_t)translated_storage_engine, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_CREATE_SLOT))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_CREATE_SLOT);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_create_slot = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_create_slot = translate_create_slot((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_CREATE_SLOT, (uintptr_t)translated_create_slot, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_HUGEPAGE))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_HUGEPAGE);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_hugepage = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_hugepage = translate_hugepage((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_HUGEPAGE, (uintptr_t)translated_hugepage, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_LOG_TYPE))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_LOG_TYPE);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_log_type = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_log_type = translate_log_type((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_LOG_TYPE, (uintptr_t)translated_log_type, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_LOG_LEVEL))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_LOG_LEVEL);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_log_level = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_log_level = translate_log_level((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_LOG_LEVEL, (uintptr_t)translated_log_level, ValueString);
   }
   if (pgmoneta_json_contains_key(response, CONFIGURATION_ARGUMENT_LOG_MODE))
   {
      nested = (struct json*)pgmoneta_json_get(response, CONFIGURATION_ARGUMENT_LOG_MODE);
      if (pgmoneta_json_contains_key(nested, "string_value"))
      {
         translated_log_mode = strdup((char*)pgmoneta_json_get(nested, "string_value"));
      }
      else
      {
         translated_log_mode = translate_log_mode((int32_t)(uintptr_t)nested);
      }
      pgmoneta_json_put(response, CONFIGURATION_ARGUMENT_LOG_MODE, (uintptr_t)translated_log_mode, ValueString);
   }

   free(translated_compression);
   free(translated_encryption);
   free(translated_storage_engine);
   free(translated_create_slot);
   free(translated_hugepage);
   free(translated_log_type);
   free(translated_log_level);
   free(translated_log_mode);
}

static void
translate_json_object(struct json* j)
{
   struct json* header = NULL;
   int32_t command = 0;
   char* translated_command = NULL;
   int32_t out_format = -1;
   char* translated_out_format = NULL;
   int32_t out_compression = -1;
   char* translated_compression = NULL;
   int32_t out_encryption = -1;
   char* translated_encryption = NULL;
   struct json* response = NULL;
   struct json* outcome = NULL;

   struct json* backups = NULL;
   struct json* backup = NULL;
   struct json* servers = NULL;
   struct json_iterator* server_it = NULL;
   struct json_iterator* backup_it = NULL;

   bool async = false;

   // Translate arguments of header
   header = (struct json*)pgmoneta_json_get(j, MANAGEMENT_CATEGORY_HEADER);

   if (header)
   {
      command = (int32_t)pgmoneta_json_get(header, MANAGEMENT_ARGUMENT_COMMAND);
      translated_command = translate_command(command);
      if (translated_command)
      {
         pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_COMMAND, (uintptr_t)translated_command, ValueString);
      }

      out_format = (int32_t)pgmoneta_json_get(header, MANAGEMENT_ARGUMENT_OUTPUT);
      translated_out_format = translate_output_format(out_format);
      if (translated_out_format)
      {
         pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_OUTPUT, (uintptr_t)translated_out_format, ValueString);
      }

      out_compression = (int32_t)pgmoneta_json_get(header, MANAGEMENT_ARGUMENT_COMPRESSION);
      translated_compression = translate_compression(out_compression);
      if (translated_compression)
      {
         pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_COMPRESSION, (uintptr_t)translated_compression, ValueString);
      }

      out_encryption = (int32_t)pgmoneta_json_get(header, MANAGEMENT_ARGUMENT_ENCRYPTION);
      translated_encryption = translate_encryption(out_encryption);
      if (translated_encryption)
      {
         pgmoneta_json_put(header, MANAGEMENT_ARGUMENT_ENCRYPTION, (uintptr_t)translated_encryption, ValueString);
      }

      async = (bool)pgmoneta_json_get(header, MANAGEMENT_ARGUMENT_ASYNC);

      free(translated_command);
      free(translated_out_format);
      free(translated_compression);
      free(translated_encryption);
   }

   // Outcome
   outcome = (struct json*)pgmoneta_json_get(j, MANAGEMENT_CATEGORY_OUTCOME);

   if ((bool)pgmoneta_json_get(outcome, MANAGEMENT_ARGUMENT_STATUS))
   {
      // Translate the response
      response = (struct json*)pgmoneta_json_get(j, MANAGEMENT_CATEGORY_RESPONSE);

      if (response && command)
      {
         switch (command)
         {
            case MANAGEMENT_BACKUP:
            case MANAGEMENT_RESTORE:
            case MANAGEMENT_RETAIN:
            case MANAGEMENT_EXPUNGE:
            case MANAGEMENT_INFO:
            case MANAGEMENT_ANNOTATE:
               if (!async)
               {
                  translate_backup_argument(response);
               }
               break;
            case MANAGEMENT_STATUS:
               translate_response_argument(response);
               servers = (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVERS);
               pgmoneta_json_iterator_create(servers, &server_it);
               while (pgmoneta_json_iterator_next(server_it))
               {
                  translate_servers_argument((struct json*)pgmoneta_value_data(server_it->value));
               }
               pgmoneta_json_iterator_destroy(server_it);
               break;
            case MANAGEMENT_LIST_BACKUP:
               backups = (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_BACKUPS);
               pgmoneta_json_iterator_create(backups, &backup_it);
               while (pgmoneta_json_iterator_next(backup_it))
               {
                  backup = (struct json*)pgmoneta_value_data(backup_it->value);
                  translate_backup_argument(backup);
               }
               pgmoneta_json_iterator_destroy(backup_it);
               break;
            case MANAGEMENT_S3_LS:
               translate_response_argument(response);
               servers = (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVERS);
               pgmoneta_json_iterator_create(servers, &server_it);
               while (pgmoneta_json_iterator_next(server_it))
               {
                  translate_servers_argument((struct json*)pgmoneta_value_data(server_it->value));
               }
               pgmoneta_json_iterator_destroy(server_it);
               break;
            case MANAGEMENT_S3_RESTORE:
            case MANAGEMENT_S3_DELETE:
               break;
            case MANAGEMENT_AZURE_LS:
               translate_response_argument(response);
               servers = (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVERS);
               pgmoneta_json_iterator_create(servers, &server_it);
               while (pgmoneta_json_iterator_next(server_it))
               {
                  translate_servers_argument((struct json*)pgmoneta_value_data(server_it->value));
               }
               pgmoneta_json_iterator_destroy(server_it);
               break;
            case MANAGEMENT_AZURE_RESTORE:
               break;
            case MANAGEMENT_STATUS_DETAILS:
               translate_response_argument(response);
               servers = (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVERS);
               pgmoneta_json_iterator_create(servers, &server_it);
               while (pgmoneta_json_iterator_next(server_it))
               {
                  backups = (struct json*)pgmoneta_json_get((struct json*)pgmoneta_value_data(server_it->value), MANAGEMENT_ARGUMENT_BACKUPS);
                  pgmoneta_json_iterator_create(backups, &backup_it);
                  while (pgmoneta_json_iterator_next(backup_it))
                  {
                     backup = (struct json*)pgmoneta_value_data(backup_it->value);
                     translate_backup_argument(backup);
                  }
                  pgmoneta_json_iterator_destroy(backup_it);

                  translate_servers_argument((struct json*)pgmoneta_value_data(server_it->value));
               }
               pgmoneta_json_iterator_destroy(server_it);
               break;
            case MANAGEMENT_CONF_GET:
               translate_configuration(response);
               break;
            case MANAGEMENT_MODE:
               break;
            case MANAGEMENT_PROGRESS:
               break;
            default:
               break;
         }
      }
   }
}
