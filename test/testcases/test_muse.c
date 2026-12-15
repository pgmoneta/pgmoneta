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
#include <mctf.h>
#include <mctf_container.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#define MUSE_BACKUP_ID "20260101-000000F"

static char muse_dir[MAX_PATH];

static int
write_file(char* path, char* content)
{
   FILE* f = NULL;

   if (path == NULL || (f = fopen(path, "w")) == NULL)
   {
      return 1;
   }

   fputs(content, f);
   fclose(f);

   return 0;
}

/*
 * A pgBackRest repository with the directory of the backup but without its
 * backup.info, so pgmoneta-muse gets past its argument checks and then fails
 */
static int
prepare_muse(char* conf, size_t size)
{
   char path[MAX_PATH];
   char content[4 * MAX_PATH];

   pgmoneta_snprintf(muse_dir, sizeof(muse_dir), "%s/muse", TEST_BASE_DIR);
   pgmoneta_delete_directory(muse_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s", muse_dir, MUSE_BACKUP_ID);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal", muse_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/target", muse_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(conf, size, "%s/pgmoneta.conf", muse_dir);
   pgmoneta_snprintf(content, sizeof(content),
                     "[pgmoneta]\n"
                     "log_type = file\n"
                     "log_level = info\n"
                     "log_path = %s/pgmoneta_muse.log\n"
                     "base_dir = %s/target\n"
                     "compression = none\n"
                     "encryption = none\n"
                     "\n"
                     "[muse]\n"
                     "source_password = wrong\n"
                     "source_tool = pgbackrest\n"
                     "source_data_dir = %s/source/repo\n"
                     "source_wal_dir = %s/source/wal\n",
                     muse_dir, muse_dir, muse_dir, muse_dir);

   return write_file(conf, content);
}

static int
run_muse(char* conf, int* exit_code)
{
   char muse[MAX_PATH];
   char command[3 * MAX_PATH];
   char* output = NULL;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse))
   {
      return 1;
   }

   pgmoneta_snprintf(command, sizeof(command), "%s -c %s -s primary -b %s", muse, conf, MUSE_BACKUP_ID);
   ret = pgmoneta_test_exec_command(command, &output, exit_code);
   free(output);

   return ret;
}

MCTF_TEST(test_muse_failed_migration_keeps_existing_data)
{
   char conf[MAX_PATH];
   char backup[MAX_PATH];
   char wal[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf)), cleanup, "could not prepare the migration");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/20200101000000", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing backup");
   pgmoneta_snprintf(backup, sizeof(backup), "%s/backup.info", path);
   MCTF_ASSERT(!write_file(backup, "status=1\n"), cleanup, "could not create the existing backup.info");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing WAL directory");
   pgmoneta_snprintf(wal, sizeof(wal), "%s/000000010000000000000001", path);
   MCTF_ASSERT(!write_file(wal, "wal"), cleanup, "could not create the existing WAL segment");

   MCTF_ASSERT(!run_muse(conf, &exit_code), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(pgmoneta_exists(backup), cleanup, "the failed migration removed an existing backup");
   MCTF_ASSERT(pgmoneta_exists(wal), cleanup, "the failed migration removed an existing WAL segment");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed migration exited with 0");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_failed_check_writes_nothing)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf)), cleanup, "could not prepare the migration");

   MCTF_ASSERT(!run_muse(conf, &exit_code), cleanup, "could not run pgmoneta-muse");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a migration that failed its checks wrote into the target");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed migration exited with 0");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

#define MUSE_PG_PORT       55620
#define MUSE_RESTORED_PORT 55621
#define MUSE_CIPHER_PASS   "pgmonetatestcipherpass"
#define MUSE_FINGERPRINT                                                          \
   "select (select count(*) || ':' || md5(string_agg(id || v, ',' order by id)) " \
   "from t1) || ' ' || (select count(*) || ':' || coalesce(sum(g), 0) from t2)"

struct muse_repo
{
   char* name;  /**< The repository type */
   char* extra; /**< The pgBackRest options of the repository type */
};

static char restore_dir[MAX_PATH];

/**
 * Run a command and keep the first line of its output
 * @param out The buffer for the line
 * @param size The size of out
 * @param command The command
 * @return The exit code of the command
 */
static int
muse_sh_line(char* out, size_t size, const char* command)
{
   char* output = NULL;
   int ret;

   ret = mctf_sh(&output, "%s", command);
   if (output != NULL)
   {
      output[strcspn(output, "\n")] = '\0';
      pgmoneta_snprintf(out, size, "%s", output);
   }
   else
   {
      out[0] = '\0';
   }
   free(output);

   return ret;
}

/**
 * Create and start the PostgreSQL cluster that pgBackRest backs up
 * @param bin_dir The buffer for the PostgreSQL binary directory
 * @param size The size of bin_dir
 * @return 0 upon success, otherwise 1
 */
static int
muse_start_cluster(char* bin_dir, size_t size)
{
   char path[MAX_PATH];
   char version[16];
   FILE* f = NULL;

   if (muse_sh_line(bin_dir, size, "dirname \"$(command -v initdb)\"") != 0 || bin_dir[0] == '\0')
   {
      return 1;
   }

   if (mctf_sh(NULL, "%s/initdb -D %s/pgdata -U postgres -A trust -k", bin_dir, restore_dir) != 0)
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/pgdata/PG_VERSION", restore_dir);
   if ((f = fopen(path, "r")) == NULL || fgets(version, sizeof(version), f) == NULL)
   {
      if (f != NULL)
      {
         fclose(f);
      }
      return 1;
   }
   fclose(f);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgdata/postgresql.conf", restore_dir);
   if ((f = fopen(path, "a")) == NULL)
   {
      return 1;
   }
   fprintf(f,
           "port = %d\n"
           "listen_addresses = 'localhost'\n"
           "unix_socket_directories = '%s'\n"
           "wal_level = replica\n"
           "track_commit_timestamp = on\n"
           "archive_mode = on\n"
           "archive_command = 'pgbackrest --config=%s/pgbackrest.conf --stanza=demo archive-push %%p'\n",
           MUSE_PG_PORT, restore_dir, restore_dir);
   /* summarize_wal exists from PostgreSQL 17, pgmoneta needs it there */
   if (atoi(version) >= 17)
   {
      fprintf(f, "summarize_wal = on\n");
   }
   fclose(f);

   return mctf_sh(NULL, "%s/pg_ctl -D %s/pgdata -l %s/pg.log -w start", bin_dir, restore_dir, restore_dir);
}

/**
 * Back up the cluster with pgBackRest (full, then incremental), migrate the
 * incremental backup with pgmoneta-muse, then restore both migrated backups
 * with pgmoneta, start each one and compare its data with the cluster at
 * the time of its backup
 * @param bin_dir The PostgreSQL binary directory
 * @param repo The pgBackRest repository type
 * @param err The buffer for the error message
 * @param err_size The size of err
 * @return 0 upon success, otherwise 1
 */
static int
muse_restore_repo(char* bin_dir, struct muse_repo* repo, char* err, size_t err_size)
{
   char path[MAX_PATH];
   char muse[MAX_PATH];
   char pgmoneta[MAX_PATH];
   char cli[MAX_PATH];
   char expected[2][256];
   char got[256];
   char cmd[1024];
   char end[64];
   char wal_dir[MAX_PATH];
   char labels[128];
   char label[2][32];
   char* psql = NULL;
   char* output = NULL;
   pid_t pid = -1;
   FILE* f = NULL;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse) ||
       pgmoneta_test_resolve_binary_path("pgmoneta", pgmoneta) ||
       pgmoneta_test_resolve_binary_path("pgmoneta-cli", cli))
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta binaries not found");
      return 1;
   }

   psql = pgmoneta_append(NULL, bin_dir);
   psql = pgmoneta_append(psql, "/psql -h ");
   psql = pgmoneta_append(psql, restore_dir);
   psql = pgmoneta_append(psql, " -U postgres -Atq");

   mctf_sh(NULL, "rm -rf %s/repo %s/pm_base %s/rest", restore_dir, restore_dir, restore_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgbackrest.conf", restore_dir);
   if ((f = fopen(path, "w")) == NULL)
   {
      goto error;
   }
   fprintf(f,
           "[global]\n"
           "log-path=%s\n"
           "lock-path=%s\n"
           "start-fast=y\n"
           "log-level-console=error\n"
           "log-level-file=off\n"
           "repo1-path=%s/repo\n"
           "repo1-retention-full=5\n"
           "%s\n"
           "\n"
           "[demo]\n"
           "pg1-path=%s/pgdata\n"
           "pg1-port=%d\n"
           "pg1-socket-path=%s\n"
           "pg1-user=postgres\n",
           restore_dir, restore_dir, restore_dir, repo->extra, restore_dir, MUSE_PG_PORT, restore_dir);
   fclose(f);

   if (mctf_sh(&output, "pgbackrest --config=%s --stanza=demo stanza-create", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "stanza-create failed: %s", output != NULL ? output : "");
      goto error;
   }
   free(output);
   output = NULL;

   if (mctf_sh(NULL, "%s -p %d -c 'drop table if exists t1, t2' -c 'create table t1(id int primary key, v text)' "
                     "-c 'insert into t1 select g, md5(g::text) from generate_series(1, 20000) g' -c 'create table t2(g int)'",
               psql, MUSE_PG_PORT) != 0 ||
       mctf_sh(NULL, "pgbackrest --config=%s --stanza=demo --type=full backup", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "full backup failed");
      goto error;
   }
   pgmoneta_snprintf(cmd, sizeof(cmd), "%s -p %d -c \"%s\"", psql, MUSE_PG_PORT, MUSE_FINGERPRINT);
   muse_sh_line(expected[0], sizeof(expected[0]), cmd);

   if (mctf_sh(NULL, "%s -p %d -c \"update t1 set v = v || 'u' where id %% 7 = 0\" "
                     "-c 'insert into t2 select g from generate_series(1, 1000) g'",
               psql, MUSE_PG_PORT) != 0 ||
       mctf_sh(NULL, "pgbackrest --config=%s --stanza=demo --type=incr backup", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "incremental backup failed");
      goto error;
   }
   muse_sh_line(expected[1], sizeof(expected[1]), cmd);

   pgmoneta_snprintf(cmd, sizeof(cmd), "ls %s/repo/backup/demo | grep 'I$' | sort | tail -1", restore_dir);
   muse_sh_line(end, sizeof(end), cmd);
   pgmoneta_snprintf(cmd, sizeof(cmd), "ls -d %s/repo/archive/demo/*-1", restore_dir);
   muse_sh_line(wal_dir, sizeof(wal_dir), cmd);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgmoneta.conf", restore_dir);
   if ((f = fopen(path, "w")) == NULL)
   {
      goto error;
   }
   fprintf(f,
           "[pgmoneta]\n"
           "host = localhost\n"
           "base_dir = %s/pm_base\n"
           "compression = zstd\n"
           "encryption = none\n"
           "log_type = file\n"
           "log_level = info\n"
           "log_path = %s/pgmoneta-%s.log\n"
           "unix_socket_dir = %s/sock/\n"
           "workspace = %s/ws/\n"
           "\n"
           "[muse]\n"
           "source_tool = pgbackrest\n"
           "source_data_dir = %s/repo/backup/demo\n"
           "source_wal_dir = %s\n"
           "%s\n"
           "\n"
           "[primary]\n"
           "host = localhost\n"
           "port = %d\n"
           "user = postgres\n"
           "wal_slot = muse_restore\n"
           "create_slot = yes\n",
           restore_dir, restore_dir, repo->name, restore_dir, restore_dir, restore_dir, wal_dir,
           strstr(repo->extra, "cipher") != NULL ? "source_password = " MUSE_CIPHER_PASS : "",
           MUSE_PG_PORT);
   fclose(f);

   if (mctf_sh(&output, "%s -c %s -s primary -b %s", muse, path, end) != 0)
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta-muse failed for %s: %s", end, output != NULL ? output : "");
      goto error;
   }
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "ls %s/pm_base/primary/backup | grep -E '^[0-9]{14}$' | tr '\\n' ' '", restore_dir);
   muse_sh_line(labels, sizeof(labels), cmd);
   if (sscanf(labels, "%31s %31s", label[0], label[1]) != 2)
   {
      pgmoneta_snprintf(err, err_size, "expected two migrated backups, got [%s]", labels);
      goto error;
   }

   /* Its own session: pgmoneta sends SIGTERM to its process group when it shuts down */
   pgmoneta_snprintf(cmd, sizeof(cmd), "%s/users.conf", restore_dir);
   pid = fork();
   if (pid == 0)
   {
      setsid();
      if (freopen("/dev/null", "r", stdin) == NULL || freopen("/dev/null", "w", stdout) == NULL ||
          freopen("/dev/null", "w", stderr) == NULL)
      {
         _exit(1);
      }
      execl(pgmoneta, pgmoneta, "-c", path, "-u", cmd, (char*)NULL);
      _exit(1);
   }
   if (pid < 0)
   {
      pgmoneta_snprintf(err, err_size, "could not start pgmoneta");
      goto error;
   }
   if (mctf_sh(NULL, "for i in $(seq 1 100); do [ -S %s/sock/.s.pgmoneta ] && exit 0; sleep 0.1; done; exit 1",
               restore_dir) != 0)
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta did not start, see %s/pgmoneta-%s.log", restore_dir, repo->name);
      goto error;
   }

   for (int i = 0; i < 2; i++)
   {
      if (mctf_sh(&output, "%s -c %s/cli.conf restore primary %s %s/rest", cli, restore_dir, label[i], restore_dir) != 0)
      {
         pgmoneta_snprintf(err, err_size, "restore of %s failed: %s", label[i], output != NULL ? output : "");
         goto error;
      }
      free(output);
      output = NULL;

      if (mctf_sh(NULL, "%s/pg_ctl -D %s/rest/primary-%s -l %s/rest-%s.log -w -t 60 "
                        "-o '-p %d -c archive_mode=off -c unix_socket_directories=%s' start",
                  bin_dir, restore_dir, label[i], restore_dir, label[i], MUSE_RESTORED_PORT, restore_dir) != 0)
      {
         pgmoneta_snprintf(err, err_size, "restored backup %s did not start, see %s/rest-%s.log",
                           label[i], restore_dir, label[i]);
         goto error;
      }
      pgmoneta_snprintf(cmd, sizeof(cmd), "%s -p %d -c \"%s\"", psql, MUSE_RESTORED_PORT, MUSE_FINGERPRINT);
      muse_sh_line(got, sizeof(got), cmd);
      mctf_sh(NULL, "%s/pg_ctl -D %s/rest/primary-%s -m fast -w stop", bin_dir, restore_dir, label[i]);

      if (strcmp(got, expected[i]) != 0)
      {
         pgmoneta_snprintf(err, err_size, "restored backup %s has [%s], expected [%s]", label[i], got, expected[i]);
         goto error;
      }
      mctf_sh(NULL, "rm -rf %s/rest", restore_dir);
   }

   ret = 0;

error:
   if (pid > 0)
   {
      mctf_sh(NULL, "%s -c %s/cli.conf shutdown", cli, restore_dir);
      for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++)
      {
         SLEEP(100000000L);
      }
      if (waitpid(pid, NULL, WNOHANG) == 0)
      {
         kill(pid, SIGKILL);
         waitpid(pid, NULL, 0);
      }
   }
   free(output);
   free(psql);

   return ret;
}

MCTF_TEST(test_muse_pgbackrest_restore)
{
   struct muse_repo repos[] = {
      {"none", "compress-type=none"},
      {"gz", "compress-type=gz"},
      {"bz2", "compress-type=bz2"},
      {"zst", "compress-type=zst"},
      {"encrypted", "compress-type=zst\nrepo1-cipher-type=aes-256-cbc\nrepo1-cipher-pass=" MUSE_CIPHER_PASS},
   };
   char bin_dir[MAX_PATH];
   char admin[MAX_PATH];
   char err[1024];
   char version[128];
   int major = 0;
   char* output = NULL;

   if (mctf_sh(NULL, "command -v pgbackrest && command -v initdb && command -v pg_ctl && command -v psql") != 0)
   {
      MCTF_SKIP("pgbackrest and the PostgreSQL binaries must be in PATH");
   }

   /* pgmoneta-muse migrates backups of PostgreSQL 15 and later */
   if (muse_sh_line(version, sizeof(version), "initdb --version") != 0 ||
       sscanf(version, "%*s %*s %d", &major) != 1 || major < 15)
   {
      MCTF_SKIP("pgmoneta-muse needs PostgreSQL 15 or later: %s", version);
   }

   pgmoneta_test_setup();

   bin_dir[0] = '\0';
   pgmoneta_snprintf(restore_dir, sizeof(restore_dir), "%s/muse-restore", TEST_BASE_DIR);

   /* A cluster left running by an earlier run would keep its port */
   mctf_sh(NULL, "for d in %s/pgdata %s/rest/*; do [ -f $d/postmaster.pid ] && pg_ctl -D $d -m immediate -w stop; done; true",
           restore_dir, restore_dir);
   mctf_sh(NULL, "rm -rf %s && mkdir -p %s/sock %s/ws", restore_dir, restore_dir, restore_dir);

   MCTF_ASSERT(!muse_start_cluster(bin_dir, sizeof(bin_dir)), cleanup,
               "could not start the pgBackRest source cluster, see %s/pg.log", restore_dir);

   MCTF_ASSERT(!pgmoneta_test_resolve_binary_path("pgmoneta-admin", admin), cleanup, "pgmoneta-admin not found");
   MCTF_ASSERT(mctf_sh(&output, "%s -f %s/users.conf -U postgres -P postgres user add", admin, restore_dir) == 0,
               cleanup, "could not add the pgmoneta user: %s", output != NULL ? output : "");
   MCTF_ASSERT(mctf_sh(NULL, "printf 'unix_socket_dir = %s/sock/\\nlog_type = file\\nlog_path = %s/cli.log\\n' > %s/cli.conf",
                       restore_dir, restore_dir, restore_dir) == 0,
               cleanup, "could not write the pgmoneta-cli configuration");

   for (size_t i = 0; i < sizeof(repos) / sizeof(repos[0]); i++)
   {
      err[0] = '\0';
      MCTF_ASSERT(!muse_restore_repo(bin_dir, &repos[i], err, sizeof(err)), cleanup,
                  "%s pgBackRest repository: %s", repos[i].name, err);
   }

cleanup:
   if (bin_dir[0] != '\0')
   {
      mctf_sh(NULL, "%s/pg_ctl -D %s/pgdata -m immediate -w stop", bin_dir, restore_dir);
   }
   mctf_sh(NULL, "rm -rf %s", restore_dir);
   free(output);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
