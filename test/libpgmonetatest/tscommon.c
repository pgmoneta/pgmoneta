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
#include <pgmoneta.h>
#include <aes.h>
#include <configuration.h>
#include <logging.h>
#include <mctf_container.h>
#include <message.h>
#include <network.h>
#include <security.h>
#include <server.h>
#include <shmem.h>
#include <tsclient.h>
#include <tscommon.h>
#include <utils.h>
#include <walfile.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ENV_VAR_CONF_PATH            "PGMONETA_TEST_CONF"
#define ENV_VAR_CONF_SAMPLE_PATH     "PGMONETA_TEST_CONF_SAMPLE"
#define ENV_VAR_USER_CONF            "PGMONETA_TEST_USER_CONF"
#define ENV_VAR_RESTORE_DIR          "PGMONETA_TEST_RESTORE_DIR"
#define ENV_VAR_RETROSPECT_DIR       "PGMONETA_TEST_RETROSPECT_DIR"
#define ENV_VAR_HOT_STANDBY_DIR      "PGMONETA_TEST_HOT_STANDBY_DIR"
#define ENV_VAR_EXECUTABLE_DIR       "PGMONETA_TEST_EXECUTABLE_DIR"

#define RESTORED_BACKUP_WAIT_SECONDS 30

char TEST_CONFIG_SAMPLE_PATH[MAX_PATH];
char TEST_RESTORE_DIR[MAX_PATH];
char TEST_BASE_DIR[MAX_PATH];
char TEST_RETROSPECT_DIR[MAX_PATH];
char TEST_HOT_STANDBY_DIR[MAX_PATH];

/* In-process snapshot of the configuration used for save/restore */
static struct main_configuration config_snapshot;

void
pgmoneta_test_environment_create(void)
{
   struct main_configuration* config;
   char* conf_path = NULL;
   char* conf_sample_path = NULL;
   char* user_conf_path = NULL;
   char* restore_dir = NULL;
   char* base_dir = NULL;
   char* retrospect_dir = NULL;
   char* hot_standby_dir = NULL;
   int ret = 0;
   size_t size = 0;

   memset(TEST_CONFIG_SAMPLE_PATH, 0, sizeof(TEST_CONFIG_SAMPLE_PATH));
   memset(TEST_RESTORE_DIR, 0, sizeof(TEST_RESTORE_DIR));
   memset(TEST_BASE_DIR, 0, sizeof(TEST_BASE_DIR));
   memset(TEST_RETROSPECT_DIR, 0, sizeof(TEST_RETROSPECT_DIR));
   memset(TEST_HOT_STANDBY_DIR, 0, sizeof(TEST_HOT_STANDBY_DIR));

   conf_path = getenv(ENV_VAR_CONF_PATH);
   assert(conf_path != NULL);
   size = sizeof(struct main_configuration);
   ret = pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &shmem);
   assert(!ret);

   ret = pgmoneta_init_main_configuration(shmem);
   assert(!ret);

   ret = pgmoneta_read_main_configuration(shmem, conf_path);
   assert(!ret);

   ret = pgmoneta_test_validate_configuration(shmem);
   assert(!ret);

   config = (struct main_configuration*)shmem;

   memcpy(&config->common.configuration_path[0], conf_path, MIN(strlen(conf_path), MAX_PATH - 1));
   assert(config->common.number_of_servers > 0);
   assert(pgmoneta_compare_string(config->common.servers[0].name, "primary"));

   conf_sample_path = getenv(ENV_VAR_CONF_SAMPLE_PATH);
   assert(conf_sample_path != NULL);
   memcpy(TEST_CONFIG_SAMPLE_PATH, conf_sample_path, strlen(conf_sample_path));

   restore_dir = getenv(ENV_VAR_RESTORE_DIR);
   assert(restore_dir != NULL);
   memcpy(TEST_RESTORE_DIR, restore_dir, strlen(restore_dir));

   base_dir = getenv(ENV_VAR_BASE_DIR);
   assert(base_dir != NULL);
   memcpy(TEST_BASE_DIR, base_dir, strlen(base_dir));

   retrospect_dir = getenv(ENV_VAR_RETROSPECT_DIR);
   assert(retrospect_dir != NULL);
   memcpy(TEST_RETROSPECT_DIR, retrospect_dir, strlen(retrospect_dir));

   hot_standby_dir = getenv(ENV_VAR_HOT_STANDBY_DIR);
   assert(hot_standby_dir != NULL);
   memcpy(TEST_HOT_STANDBY_DIR, hot_standby_dir, strlen(hot_standby_dir));

   user_conf_path = getenv(ENV_VAR_USER_CONF);
   assert(user_conf_path != NULL);

   pgmoneta_start_logging();

   ret = pgmoneta_read_users_configuration(shmem, user_conf_path);
   assert(!ret);
}

void
pgmoneta_test_environment_destroy(void)
{
   size_t size;

   size = sizeof(struct main_configuration);

   memset(TEST_CONFIG_SAMPLE_PATH, 0, sizeof(TEST_CONFIG_SAMPLE_PATH));
   memset(TEST_RESTORE_DIR, 0, sizeof(TEST_RESTORE_DIR));
   memset(TEST_BASE_DIR, 0, sizeof(TEST_BASE_DIR));
   memset(TEST_RETROSPECT_DIR, 0, sizeof(TEST_RETROSPECT_DIR));
   memset(TEST_HOT_STANDBY_DIR, 0, sizeof(TEST_HOT_STANDBY_DIR));

   pgmoneta_stop_logging();

   pgmoneta_destroy_shared_memory(shmem, size);
}

int
pgmoneta_test_validate_configuration(void* shmem)
{
   if (shmem == NULL)
   {
      return 1;
   }

   return pgmoneta_validate_main_configuration(shmem);
}

int
pgmoneta_test_add_backup(void)
{
   if (pgmoneta_tsclient_mode("primary", "online", 0))
   {
      return 1;
   }

   if (pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0))
   {
      return 1;
   }
   return 0;
}

int
pgmoneta_test_add_backup_chain(void)
{
   if (pgmoneta_tsclient_mode("primary", "online", 0))
   {
      return 1;
   }

   if (pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0))
   {
      return 1;
   }

   if (pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0))
   {
      return 1;
   }

   if (pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0))
   {
      return 1;
   }

   return 0;
}

void
pgmoneta_test_basedir_cleanup(void)
{
   char* backup_dir = NULL;
   char* wal_dir = NULL;
   bool restart = false;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (config == NULL)
   {
      assert(0 && "pgmoneta_test_basedir_cleanup: config is NULL");
   }

   wal_dir = pgmoneta_append(wal_dir, TEST_BASE_DIR);
   wal_dir = pgmoneta_append(wal_dir, "/walfiles");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);

   pgmoneta_delete_directory(backup_dir);
   pgmoneta_mkdir(backup_dir);

   free(backup_dir);
   backup_dir = NULL;
   if (pgmoneta_test_has_replica(config))
   {
      backup_dir = pgmoneta_get_server_backup(REPLICA_SERVER);
      pgmoneta_delete_directory(backup_dir);
      pgmoneta_mkdir(backup_dir);
   }

   pgmoneta_delete_directory(TEST_RESTORE_DIR);
   pgmoneta_mkdir(TEST_RESTORE_DIR);

   pgmoneta_delete_directory(wal_dir);
   pgmoneta_mkdir(wal_dir);

   pgmoneta_delete_directory(TEST_HOT_STANDBY_DIR);
   pgmoneta_mkdir(TEST_HOT_STANDBY_DIR);

   if (pgmoneta_delete_file(config->common.configuration_path, NULL))
   {
      pgmoneta_log_error("pgmoneta_test_basedir_cleanup: failed to delete config file");
   }

   if (pgmoneta_copy_file(TEST_CONFIG_SAMPLE_PATH, config->common.configuration_path, NULL))
   {
      pgmoneta_log_error("pgmoneta_test_basedir_cleanup: failed to copy config file");
   }
   else
   {
      pgmoneta_reload_configuration(&restart);
   }

   if (pgmoneta_tsclient_reload(0))
   {
      pgmoneta_log_error("pgmoneta_test_basedir_cleanup: failed to reload configuration");
   }

   free(backup_dir);
   free(wal_dir);
   pgmoneta_test_teardown();
}

void
pgmoneta_test_setup(void)
{
   pgmoneta_memory_init();
}

void
pgmoneta_test_teardown(void)
{
   if (partial_record != NULL)
   {
      if (partial_record->xlog_record != NULL)
      {
         free(partial_record->xlog_record);
      }
      if (partial_record->data_buffer != NULL)
      {
         free(partial_record->data_buffer);
      }
      free(partial_record);
      partial_record = NULL;
   }

   pgmoneta_memory_destroy();
}

void
pgmoneta_test_config_save(void)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config != NULL)
   {
      memcpy(&config_snapshot, config, sizeof(struct main_configuration));
   }
}

void
pgmoneta_test_config_restore(void)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config != NULL)
   {
      memcpy(config, &config_snapshot, sizeof(struct main_configuration));
   }
}

int
pgmoneta_test_backup(const char* server_name, const char* backup_name)
{
   return pgmoneta_tsclient_backup((char*)server_name, (char*)backup_name, false, NULL, 0);
}

int
pgmoneta_test_execute_query(int srv, SSL* ssl, int skt, char* query, struct query_response** qr)
{
   struct message* msg = NULL;
   struct query_response* response = NULL;

   pgmoneta_create_query_message(query, &msg);
   if (pgmoneta_query_execute(ssl, skt, msg, &response) || response == NULL)
   {
      goto error;
   }

   *qr = response;

   pgmoneta_free_message(msg);
   return 0;

error:

   pgmoneta_free_message(msg);
   pgmoneta_free_query_response(response);

   return 1;
}

void
pgmoneta_test_cleanup_query_response(struct query_response** qr)
{
   if (qr != NULL && *qr != NULL)
   {
      pgmoneta_free_query_response(*qr);
      *qr = NULL;
   }
}

void
pgmoneta_test_cleanup_connection(SSL** ssl, int* socket)
{
   if (ssl != NULL && *ssl != NULL)
   {
      pgmoneta_close_ssl(*ssl);
      *ssl = NULL;
   }
   if (socket != NULL && *socket != -1)
   {
      pgmoneta_disconnect(*socket);
      *socket = -1;
   }
}

int
pgmoneta_test_connect_user(SSL** ssl, int* socket)
{
   return pgmoneta_server_authenticate(PRIMARY_SERVER, "mydb", "myuser", "mypass", false, ssl, socket);
}

int
pgmoneta_test_superuser_query(char* sql, char** output)
{
   char* ver = getenv("TEST_PG_VERSION");
   char engine[MISC_LENGTH] = {0};
   char* out = NULL;
   int rc = 0;

   if (ver == NULL || strlen(ver) == 0)
   {
      ver = "17";
   }

   /* CI runs against a local PostgreSQL; otherwise it lives in a container */
   if (mctf_container_engine(engine, sizeof(engine)) == MCTF_OK &&
       mctf_sh(NULL, "%s inspect pgmoneta-test-postgresql%s >/dev/null 2>&1", engine, ver) == 0)
   {
      rc = mctf_sh(&out, "%s exec -u postgres pgmoneta-test-postgresql%s /usr/pgsql-%s/bin/psql -h /tmp -p 5432 -U postgres -d mydb -qtAc \"%s\"",
                   engine, ver, ver, sql);
   }
   else
   {
      rc = mctf_sh(&out, "psql -h /tmp -p 5432 -U postgres -d mydb -qtAc \"%s\"", sql);
   }

   if (rc == 0 && output != NULL && out != NULL)
   {
      out[strcspn(out, "\r\n")] = '\0';
      *output = out;
      out = NULL;
   }

   free(out);

   return rc == 0 ? 0 : 1;
}

int
pgmoneta_test_resolve_binary_path(const char* binary_name, char* out)
{
   char* executable_dir = NULL;
   char self[MAX_PATH];
   size_t len;
   char* slash = NULL;

   if (binary_name == NULL || out == NULL)
   {
      return 1;
   }

   executable_dir = getenv(ENV_VAR_EXECUTABLE_DIR);
   if (executable_dir != NULL && strlen(executable_dir) > 0)
   {
      pgmoneta_snprintf(out, MAX_PATH, "%s/%s", executable_dir, binary_name);
      return access(out, X_OK) == 0 ? 0 : 1;
   }

   len = readlink("/proc/self/exe", self, sizeof(self) - 1);
   if (len <= 0)
   {
      return 1;
   }
   self[len] = '\0';

   slash = strrchr(self, '/');
   if (slash == NULL)
   {
      return 1;
   }
   *slash = '\0';

   slash = strrchr(self, '/');
   if (slash == NULL)
   {
      return 1;
   }
   *slash = '\0';

   pgmoneta_snprintf(out, MAX_PATH, "%s/src/%s", self, binary_name);

   return access(out, X_OK) == 0 ? 0 : 1;
}

int
pgmoneta_test_exec_command(const char* command, char** output, int* exit_code)
{
   FILE* fp = NULL;
   char* cmd = NULL;
   char buffer[512];
   char* out = NULL;
   size_t out_size = 0;
   size_t out_used = 0;
   size_t cmd_len = 0;
   int status = 0;

   if (command == NULL || output == NULL || exit_code == NULL)
   {
      return 1;
   }

   cmd_len = strlen(command) + strlen(" 2>&1") + 1;
   cmd = malloc(cmd_len);
   if (cmd == NULL)
   {
      return 1;
   }

   pgmoneta_snprintf(cmd, cmd_len, "%s 2>&1", command);

   fp = popen(cmd, "r");
   if (fp == NULL)
   {
      free(cmd);
      return 1;
   }

   out_size = 4096;
   out = malloc(out_size);
   if (out == NULL)
   {
      pclose(fp);
      free(cmd);
      return 1;
   }
   out[0] = '\0';

   while (fgets(buffer, sizeof(buffer), fp) != NULL)
   {
      size_t chunk = strlen(buffer);

      if (out_used + chunk + 1 > out_size)
      {
         size_t new_size = out_size * 2;
         while (new_size < out_used + chunk + 1)
            new_size *= 2;
         char* tmp = realloc(out, new_size);
         if (tmp == NULL)
         {
            while (fgets(buffer, sizeof(buffer), fp) != NULL)
               ;
            break;
         }
         out = tmp;
         out_size = new_size;
      }

      memcpy(out + out_used, buffer, chunk);
      out_used += chunk;
      out[out_used] = '\0';
   }

   status = pclose(fp);
   free(cmd);

   if (WIFEXITED(status))
   {
      *exit_code = WEXITSTATUS(status);
   }
   else
   {
      *exit_code = 1;
   }

   *output = out;
   return 0;
}

pid_t
pgmoneta_test_find_process(char* title)
{
   char* command = NULL;
   char* output = NULL;
   int exit_code = 0;
   pid_t pid = 0;

   command = pgmoneta_format_and_append(NULL, "pgrep -n -f '^pgmoneta: %s'", title);

   if (command != NULL && !pgmoneta_test_exec_command(command, &output, &exit_code) && exit_code == 0)
   {
      pid = (pid_t)atoi(output);
   }

   free(output);
   free(command);

   return pid;
}

int
pgmoneta_test_load_conf(char* conf_path)
{
   memset(shmem, 0, sizeof(struct main_configuration));
   pgmoneta_init_main_configuration(shmem);
   return pgmoneta_read_main_configuration(shmem, conf_path);
}

int
pgmoneta_test_setup_encryption_env(struct test_encryption_env* env)
{
   char pgmoneta_dir[MAX_PATH] = {0};
   char master_key_file[MAX_PATH] = {0};
   FILE* f = NULL;
   struct main_configuration* config = NULL;

   memset(env, 0, sizeof(struct test_encryption_env));
   env->original_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;

   if (shmem == NULL)
   {
      size_t shmem_size = sizeof(struct main_configuration);
      if (pgmoneta_create_shared_memory(shmem_size, HUGEPAGE_OFF, &shmem))
      {
         return 1;
      }
      pgmoneta_init_main_configuration(shmem);
      env->shmem_locally_allocated = true;
   }

   config = (struct main_configuration*)shmem;
   env->original_encryption = config->common.encryption;
   config->common.encryption = ENCRYPTION_AES_256_GCM;

   pgmoneta_snprintf(env->test_home, MAX_PATH, "%s/test_aes_home_XXXXXX", "/tmp");
   if (mkdtemp(env->test_home) == NULL)
   {
      return 1;
   }

   pgmoneta_snprintf(env->original_config_home, sizeof(env->original_config_home), "%s", config->common.home_dir);
   memset(config->common.home_dir, 0, sizeof(config->common.home_dir));
   pgmoneta_snprintf(config->common.home_dir, sizeof(config->common.home_dir), "%s", env->test_home);

   pgmoneta_snprintf(pgmoneta_dir, MAX_PATH, "%s/.pgmoneta", env->test_home);
   if (mkdir(pgmoneta_dir, 0700))
   {
      return 1;
   }

   pgmoneta_snprintf(master_key_file, MAX_PATH, "%s/master.key", pgmoneta_dir);
   f = fopen(master_key_file, "wb");
   if (f == NULL)
   {
      return 1;
   }
   fprintf(f, "cGdtb25ldGEtdGVzdC1wYXNzd29yZA==\n");
   fprintf(f, "AAAAAAAAAAAAAAAAAAAAAA==\n");
   fclose(f);
   chmod(master_key_file, 0600);

   setenv("HOME", env->test_home, 1);

   unsigned char salt[PBKDF2_SALT_LENGTH] = {0};
   pgmoneta_set_master_salt(salt);

   return 0;
}

void
pgmoneta_test_teardown_encryption_env(struct test_encryption_env* env)
{
   char pgmoneta_dir[MAX_PATH] = {0};
   char master_key_file[MAX_PATH] = {0};
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (env->original_home)
   {
      setenv("HOME", env->original_home, 1);
      free(env->original_home);
   }
   else
   {
      unsetenv("HOME");
   }

   if (config != NULL)
   {
      config->common.encryption = env->original_encryption;
      memset(config->common.home_dir, 0, sizeof(config->common.home_dir));
      pgmoneta_snprintf(config->common.home_dir, sizeof(config->common.home_dir), "%s", env->original_config_home);
   }

   if (env->test_home[0] != '\0')
   {
      pgmoneta_snprintf(pgmoneta_dir, MAX_PATH, "%s/.pgmoneta", env->test_home);
      pgmoneta_snprintf(master_key_file, MAX_PATH, "%s/master.key", pgmoneta_dir);
      remove(master_key_file);
      rmdir(pgmoneta_dir);
      rmdir(env->test_home);
   }

   if (env->shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }

   pgmoneta_clear_aes_cache();
}

static int
ensure_restore_subdir(const char* restore_dir, const char* subdir)
{
   char path[MAX_PATH];

   if (restore_dir == NULL || subdir == NULL)
   {
      return 1;
   }

   if (pgmoneta_snprintf(path, sizeof(path), "%s/%s", restore_dir, subdir) <= 0)
   {
      return 1;
   }

   /* The restored backup must contain its runtime directories; fail instead
    * of silently creating them. */
   if (!pgmoneta_exists((char*)path))
   {
      pgmoneta_log_error("pgmoneta_start_restored_backup: expected directory %s is missing in restored backup", path);
      return 1;
   }

   return 0;
}

static char active_restore_path[MAX_PATH] = {0};
static char active_container_name[256] = {0};

/*
 * Return true when the restored backup should be started locally with pg_ctl
 * (CI or explicit opt-in), false when a container should be used instead.
 */
static bool
is_local_restore(void)
{
   const char* ci_env = getenv("CI");
   const char* local_env = getenv("PGMONETA_TEST_LOCAL_RESTORE");

   if (ci_env != NULL && strcmp(ci_env, "true") == 0)
   {
      return true;
   }

   if (local_env != NULL && strcmp(local_env, "1") == 0)
   {
      return true;
   }

   return false;
}

/*
 * Detect the container engine available on the host.
 * Returns "podman" or "docker" (with optional sudo prefix).
 */
static const char*
detect_container_engine(void)
{
   if (access("/usr/bin/podman", X_OK) == 0 || access("/usr/local/bin/podman", X_OK) == 0)
   {
      return "podman";
   }

   if (access("/usr/bin/docker", X_OK) == 0 || access("/usr/local/bin/docker", X_OK) == 0)
   {
      return "docker";
   }

   return "podman";
}

/*
 * We need write_restore_postgresql_conf even though a restored backup already
 * contains a copy of the postgresql.conf from the backup. This is because the
 * original cluster's postgresql.conf is configured with the primary server's port
 * (e.g. 6432 or 5432) and listen_addresses. To start the restored backup locally,
 * we must override listen_addresses to '*' and change the port to a non-conflicting
 * port (e.g. 15432) so that it starts successfully alongside the primary.
 * In container mode, the port inside the container is always 5432.
 * We open the file in append ("a") mode because PostgreSQL overrides earlier settings
 * with later ones, preserving all other configuration.
 */
static int
write_restore_postgresql_conf(const char* restore_dir, int port)
{
   char path[MAX_PATH];
   FILE* f = NULL;

   if (restore_dir == NULL)
   {
      return 1;
   }

   if (pgmoneta_snprintf(path, sizeof(path), "%s/postgresql.conf", restore_dir) <= 0)
   {
      return 1;
   }

   f = fopen(path, "a");
   if (f == NULL)
   {
      return 1;
   }

   fprintf(f, "\n# pgmoneta test overrides\n");
   fprintf(f, "listen_addresses = '*'\n");
   fprintf(f, "port = %d\n", port);
   fprintf(f, "shared_preload_libraries = ''\n");
   fprintf(f, "logging_collector = off\n");

   fclose(f);
   return 0;
}

int
pgmoneta_start_restored_backup(const char* restore_dir, int port)
{
   const char* subdirs[] = {
      "pg_wal",
      "pg_xact",
      "pg_subtrans",
      "pg_multixact",
      "pg_multixact/members",
      "pg_multixact/offsets",
      "pg_serial",
      "pg_snapshots",
      "pg_stat",
      "pg_stat_tmp",
      "pg_tblspc",
      "pg_twophase",
      "pg_replslot",
      "pg_commit_ts",
      "pg_dynshmem",
      "pg_notify",
      "pg_logical",
      "pg_logical/snapshots",
      "pg_logical/mappings"};
   const size_t subdir_count = sizeof(subdirs) / sizeof(subdirs[0]);
   char command[2048];
   char pgdata[MAX_PATH];
   char pg_version_path[MAX_PATH];
   char pgdata_candidate[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;
   const char* version_env = NULL;
   const char* version = NULL;
   char recovery_path[MAX_PATH];
   char standby_path[MAX_PATH];
   char pg_ctl[MAX_PATH];
   char pg_isready[MAX_PATH];
   size_t i;
   bool local_mode = is_local_restore();
   const char* container_engine = NULL;
   int conf_port;

   if (restore_dir == NULL || restore_dir[0] == '\0')
   {
      return -1;
   }

   if (port <= 0)
   {
      port = RESTORED_BACKUP_DEFAULT_PORT;
   }

   pgmoneta_stop_restored_backup();

   pgmoneta_snprintf(pgdata, sizeof(pgdata), "%s", restore_dir);
   if (pgmoneta_snprintf(pg_version_path, sizeof(pg_version_path), "%s/PG_VERSION", pgdata) <= 0)
   {
      return -1;
   }
   if (!pgmoneta_exists(pg_version_path))
   {
      if (pgmoneta_snprintf(pgdata_candidate, sizeof(pgdata_candidate), "%s/data", restore_dir) <= 0)
      {
         return -1;
      }
      if (pgmoneta_snprintf(pg_version_path, sizeof(pg_version_path), "%s/PG_VERSION", pgdata_candidate) > 0 &&
          pgmoneta_exists(pg_version_path))
      {
         pgmoneta_snprintf(pgdata, sizeof(pgdata), "%s", pgdata_candidate);
      }
   }

   for (i = 0; i < subdir_count; i++)
   {
      if (ensure_restore_subdir(pgdata, subdirs[i]))
      {
         return -1;
      }
   }

   /* In container mode port inside container is 5432, mapped to host port */
   conf_port = local_mode ? port : 5432;

   if (write_restore_postgresql_conf(pgdata, conf_port))
   {
      return -1;
   }

   if (pgmoneta_snprintf(recovery_path, sizeof(recovery_path), "%s/recovery.signal", pgdata) <= 0 ||
       pgmoneta_snprintf(standby_path, sizeof(standby_path), "%s/standby.signal", pgdata) <= 0)
   {
      return -1;
   }

   {
      const char* recovery_env = getenv("PGMONETA_TEST_RECOVERY_SIGNAL");

      if (recovery_env != NULL && strcmp(recovery_env, "1") == 0)
      {
         if (!pgmoneta_exists(recovery_path))
         {
            FILE* rf = fopen(recovery_path, "a");
            if (rf == NULL)
            {
               return -1;
            }
            fclose(rf);
         }
      }
      else if (recovery_env != NULL && strcmp(recovery_env, "0") == 0)
      {
         if (pgmoneta_exists(recovery_path))
         {
            pgmoneta_delete_file(recovery_path, NULL);
         }
         if (pgmoneta_exists(standby_path))
         {
            pgmoneta_delete_file(standby_path, NULL);
         }
      }
   }

   pgmoneta_snprintf(active_restore_path, sizeof(active_restore_path), "%s", pgdata);

   version_env = getenv("TEST_PG_VERSION");
   version = (version_env != NULL && version_env[0] != '\0') ? version_env : "17";

   if (local_mode)
   {
      /* --- Local pg_ctl path (CI or PGMONETA_TEST_LOCAL_RESTORE=1) --- */
      pgmoneta_snprintf(pg_ctl, sizeof(pg_ctl), "/usr/pgsql-%s/bin/pg_ctl", version);
      if (access(pg_ctl, X_OK) != 0)
      {
         pgmoneta_snprintf(pg_ctl, sizeof(pg_ctl), "pg_ctl");
      }

      pgmoneta_snprintf(pg_isready, sizeof(pg_isready), "/usr/pgsql-%s/bin/pg_isready", version);
      if (access(pg_isready, X_OK) != 0)
      {
         pgmoneta_snprintf(pg_isready, sizeof(pg_isready), "pg_isready");
      }

      if (pgmoneta_snprintf(command, sizeof(command),
                            "%s -D %s -l %s/postgresql.log -o \"-p %d\" start",
                            pg_ctl, pgdata, pgdata, port) <= 0)
      {
         return -1;
      }

      if (pgmoneta_test_exec_command(command, &output, &exit_code) || exit_code != 0)
      {
         pgmoneta_log_error("pgmoneta_start_restored_backup: pg_ctl start failed (exit=%d): %s",
                            exit_code, output ? output : "(null)");
         free(output);
         output = NULL;

         if (pgmoneta_snprintf(command, sizeof(command), "tail -n 50 %s/postgresql.log", pgdata) > 0 &&
             pgmoneta_test_exec_command(command, &output, &exit_code) == 0)
         {
            pgmoneta_log_error("pgmoneta_start_restored_backup: %s/postgresql.log:\n%s",
                               pgdata, output ? output : "(null)");
         }
         free(output);
         active_restore_path[0] = '\0';
         return -1;
      }
      pgmoneta_log_info("pgmoneta_start_restored_backup: pg_ctl started, pgdata=%s", pgdata);
      free(output);
      output = NULL;

      {
         int i2;
         for (i2 = 0; i2 < RESTORED_BACKUP_WAIT_SECONDS; i2++)
         {
            if (pgmoneta_snprintf(command, sizeof(command),
                                  "%s -h localhost -p %d",
                                  pg_isready, port) <= 0)
            {
               break;
            }

            if (pgmoneta_test_exec_command(command, &output, &exit_code) == 0 && exit_code == 0)
            {
               free(output);
               return port;
            }

            free(output);
            output = NULL;
            sleep(1);
         }
      }

      pgmoneta_log_error("pgmoneta_start_restored_backup: pg_isready timed out after %d seconds, last: %s",
                         RESTORED_BACKUP_WAIT_SECONDS, output ? output : "(null)");
      free(output);
      pgmoneta_stop_restored_backup();
      return -1;
   }
   else
   {
      /* --- Container path (local dev with podman/docker) --- */
      container_engine = detect_container_engine();

      pgmoneta_snprintf(active_container_name, sizeof(active_container_name),
                        "pgmoneta-test-restored-backup");

      /* Remove any stale container */
      pgmoneta_snprintf(command, sizeof(command), "%s rm -f %s",
                        container_engine, active_container_name);
      pgmoneta_test_exec_command(command, &output, &exit_code);
      free(output);
      output = NULL;

      {
         char image[MAX_PATH];
         char user_args[128];

         /* The restored files belong to us, so postgres has to run as our user */
         if (strcmp(container_engine, "podman") == 0)
         {
            pgmoneta_snprintf(user_args, sizeof(user_args), "--uidmap +26:0:1 --gidmap +26:0:1 ");
         }
         else
         {
            pgmoneta_snprintf(user_args, sizeof(user_args), "--user %u:%u -e PGUSER=postgres --tmpfs /run/postgresql:mode=1777 ",
                              (unsigned)getuid(), (unsigned)getgid());
         }

         pgmoneta_snprintf(image, sizeof(image),
                           "pgmoneta-test-postgresql%s-rocky10", version);

         pgmoneta_snprintf(command, sizeof(command),
                           "%s run -d --name %s %s"
                           "-p %d:5432 "
                           "-v \"%s:/pgdata:Z\" "
                           "-e PGDATA=/pgdata "
                           "%s "
                           "/usr/pgsql-%s/bin/postgres -D /pgdata",
                           container_engine, active_container_name, user_args,
                           port, pgdata, image, version);
      }

      if (pgmoneta_test_exec_command(command, &output, &exit_code) || exit_code != 0)
      {
         pgmoneta_log_error("pgmoneta_start_restored_backup: container start failed (exit=%d): %s",
                            exit_code, output ? output : "(null)");
         free(output);
         active_restore_path[0] = '\0';
         active_container_name[0] = '\0';
         return -1;
      }
      pgmoneta_log_info("pgmoneta_start_restored_backup: container %s started", active_container_name);
      free(output);
      output = NULL;

      {
         int i2;
         for (i2 = 0; i2 < RESTORED_BACKUP_WAIT_SECONDS; i2++)
         {
            pgmoneta_snprintf(command, sizeof(command),
                              "%s exec %s /usr/pgsql-%s/bin/pg_isready -h localhost -p 5432",
                              container_engine, active_container_name, version);

            if (pgmoneta_test_exec_command(command, &output, &exit_code) == 0 && exit_code == 0)
            {
               free(output);
               return port;
            }

            free(output);
            output = NULL;
            sleep(1);
         }
      }

      pgmoneta_log_error("pgmoneta_start_restored_backup: container pg_isready timed out after %d seconds",
                         RESTORED_BACKUP_WAIT_SECONDS);
      free(output);
      pgmoneta_stop_restored_backup();
      return -1;
   }
}

void
pgmoneta_stop_restored_backup(void)
{
   char command[1024];
   char* output = NULL;
   int exit_code = 0;
   char pg_ctl[MAX_PATH];
   char version[32];
   const char* version_env = getenv("TEST_PG_VERSION");
   pgmoneta_snprintf(version, sizeof(version), "%s", version_env ? version_env : "17");

   if (active_container_name[0] != '\0')
   {
      /* Container path: stop and remove the container */
      const char* container_engine = detect_container_engine();

      pgmoneta_snprintf(command, sizeof(command), "%s stop %s",
                        container_engine, active_container_name);
      pgmoneta_test_exec_command(command, &output, &exit_code);
      free(output);
      output = NULL;

      pgmoneta_snprintf(command, sizeof(command), "%s rm -f %s",
                        container_engine, active_container_name);
      pgmoneta_test_exec_command(command, &output, &exit_code);
      free(output);

      active_container_name[0] = '\0';
      active_restore_path[0] = '\0';
      return;
   }

   if (active_restore_path[0] == '\0')
   {
      return;
   }

   pgmoneta_snprintf(pg_ctl, sizeof(pg_ctl), "/usr/pgsql-%s/bin/pg_ctl", version);
   if (access(pg_ctl, X_OK) != 0)
   {
      pgmoneta_snprintf(pg_ctl, sizeof(pg_ctl), "pg_ctl");
   }

   pgmoneta_snprintf(command, sizeof(command), "%s stop -D %s -m fast",
                     pg_ctl, active_restore_path);
   pgmoneta_test_exec_command(command, &output, &exit_code);
   free(output);

   active_restore_path[0] = '\0';
}

bool
pgmoneta_test_has_replica(struct main_configuration* config)
{
   return config->common.number_of_servers > REPLICA_SERVER;
}
