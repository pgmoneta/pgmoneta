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

/* pgmoneta */
#include <pgmoneta.h>
#include <http.h>
#include <info.h>
#include <json.h>
#include <logging.h>
#include <mctf_container.h>
#include <mctf_se.h>
#include <security.h>
#include <shmem.h>
#include <tscommon.h>
#include <utils.h>

/* system */
#include <ctype.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MANAGED_DAEMON_RETRIES 15
/* WAL streaming starts on a 60 s wall-clock periodic (wal_streaming_cb), so
 * the receiver may connect up to a minute after the daemon reports ready. */
#define WAL_STREAMING_RETRIES  90

/*
 * The backend registry.
 *
 * Each driver is defined in its own file under backends/ and referenced
 * here. Adding a backend means: implement backends/<name>.c, declare its
 * driver below, and add one row to the table. Nothing else changes.
 */
extern const struct mctf_se_driver mctf_versitygw_driver;
extern const struct mctf_se_driver mctf_azurite_driver;
extern const struct mctf_se_driver mctf_ssh_driver;
extern const struct mctf_se_driver mctf_fake_gcs_driver;

static const struct mctf_se_driver* registry[] = {
   [MCTF_BACKEND_VERSITYGW] = &mctf_versitygw_driver,
   [MCTF_BACKEND_AZURITE] = &mctf_azurite_driver,
   [MCTF_BACKEND_SSH]     = &mctf_ssh_driver,
   [MCTF_BACKEND_GCS]     = &mctf_fake_gcs_driver,
};

#define MAX_BACKENDS ((int)(sizeof(registry) / sizeof(registry[0])))

static struct mctf_se storage[MAX_BACKENDS];
static int n_active = 0;
static bool storage_active = false;
static bool atexit_registered = false;
static bool with_local = false;

static char run_dir[MAX_PATH];
static char sock_dir[MAX_PATH];
static char conf_path[MAX_PATH];
static char cli_conf_path[MAX_PATH];
static char user_conf[MAX_PATH];

static char cli_bin[MAX_PATH];
static char daemon_bin[MAX_PATH];

static int write_confs(void);
static int daemon_up(void);
static void dump_managed_log(void);
static void daemon_down(void);
static void cleanup_atexit(void);
static void signal_cleanup(int sig);

static int
write_confs(void)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct server* primary;
   FILE* f = NULL;

   if (config == NULL || config->common.number_of_servers <= 0)
   {
      pgmoneta_log_error("mctf_se: no primary server in configuration");
      return MCTF_FAIL;
   }
   primary = &config->common.servers[PRIMARY_SERVER];

   f = fopen(conf_path, "w");
   if (f == NULL)
   {
      pgmoneta_log_error("mctf_se: cannot write %s", conf_path);
      return MCTF_FAIL;
   }
   fprintf(f, "[pgmoneta]\n");
   fprintf(f, "host = localhost\n");
   fprintf(f, "base_dir = %s/backup\n", run_dir);
   fprintf(f, "compression = zstd\n");
   fprintf(f, "encryption = none\n");
   fprintf(f, "workers = 4\n");
   fprintf(f, "storage_engine = ");
   if (with_local)
   {
      fprintf(f, "local, ");
   }
   for (int i = 0; i < n_active; i++)
   {
      fprintf(f, "%s%s", i > 0 ? ", " : "", storage[i].driver->storage_engine);
   }
   fprintf(f, "\n");
   fprintf(f, "log_type = file\n");
   fprintf(f, "log_level = debug5\n");
   fprintf(f, "log_path = %s/pgmoneta.log\n", run_dir);
   fprintf(f, "unix_socket_dir = %s/\n", sock_dir);
   fprintf(f, "pidfile = %s/pgmoneta.pid\n", run_dir);
   fprintf(f, "workspace = %s/workspace\n", run_dir);
   for (int i = 0; i < n_active; i++)
   {
      if (storage[i].driver->write_global_conf != NULL)
      {
         if (storage[i].driver->write_global_conf(&storage[i], f) != MCTF_OK)
         {
            fclose(f);
            return MCTF_FAIL;
         }
      }
   }
   fprintf(f, "\n");
   fprintf(f, "[primary]\n");
   fprintf(f, "host = %s\n", primary->host);
   fprintf(f, "port = %d\n", primary->port);
   fprintf(f, "user = %s\n", primary->username);
   fprintf(f, "wal_slot = mctf_se\n");
   fprintf(f, "create_slot = yes\n");
   for (int i = 0; i < n_active; i++)
   {
      if (storage[i].driver->write_server_conf != NULL)
      {
         if (storage[i].driver->write_server_conf(&storage[i], f) != MCTF_OK)
         {
            fclose(f);
            return MCTF_FAIL;
         }
      }
   }
   fclose(f);

   f = fopen(cli_conf_path, "w");
   if (f == NULL)
   {
      pgmoneta_log_error("mctf_se: cannot write %s", cli_conf_path);
      return MCTF_FAIL;
   }
   fprintf(f, "unix_socket_dir = %s/\n", sock_dir);
   fprintf(f, "log_type = file\n");
   fprintf(f, "log_level = info\n");
   fprintf(f, "log_path = %s/pgmoneta-cli.log\n", run_dir);
   fclose(f);

   return MCTF_OK;
}

static int
daemon_up(void)
{
   int i;

   if (mctf_sh(NULL, "setsid %s -c %s -u %s -d >/dev/null 2>&1",
               daemon_bin, conf_path, user_conf) != 0)
   {
      pgmoneta_log_error("mctf_se: failed to start managed pgmoneta");
      return MCTF_FAIL;
   }

   for (i = 0; i < MANAGED_DAEMON_RETRIES; i++)
   {
      if (mctf_sh(NULL, "%s -c %s status", cli_bin, cli_conf_path) == 0)
      {
         fprintf(stderr, "    - managed pgmoneta started\n");
         fflush(stderr);
         break;
      }
      sleep(1);
   }
   if (i == MANAGED_DAEMON_RETRIES)
   {
      pgmoneta_log_error("mctf_se: managed pgmoneta did not become ready");
      return MCTF_FAIL;
   }

   /* A backup issued before the WAL receiver connects fails with "not WAL
    * streaming"; wait for the first (partial) WAL segment to appear. */
   for (i = 0; i < WAL_STREAMING_RETRIES; i++)
   {
      if (mctf_sh(NULL, "ls %s/backup/primary/wal/ 2>/dev/null | grep -q .", run_dir) == 0)
      {
         fprintf(stderr, "    - WAL streaming active\n");
         fflush(stderr);
         return MCTF_OK;
      }
      sleep(1);
   }

   pgmoneta_log_error("mctf_se: WAL streaming did not start");
   return MCTF_FAIL;
}

/* Print the tail of the managed pgmoneta log, indented, to stderr (failures). */
static void
dump_managed_log(void)
{
   fprintf(stderr, "  managed pgmoneta did not start - last log:\n");
   fflush(stderr);
   mctf_sh(NULL, "tail -20 %s/pgmoneta.log 2>/dev/null | sed 's/^/    /' 1>&2", run_dir);
}

static void
daemon_down(void)
{
   if (cli_bin[0] != '\0' && cli_conf_path[0] != '\0')
   {
      mctf_sh(NULL, "%s -c %s shutdown", cli_bin, cli_conf_path);
   }
}

static void
cleanup_atexit(void)
{
   mctf_se_down();
}

static void
signal_cleanup(int sig)
{
   mctf_se_down();
   signal(sig, SIG_DFL);
   raise(sig);
}

/* Start n backends, write config, and start the managed daemon. */
static int
se_up_common(const int* backends, int n, const char* name, bool local)
{
   const char* uc;
   time_t start;
   int rc;
   char backup_dir[MAX_PATH];
   char workspace_dir[MAX_PATH];

   if (storage_active)
   {
      pgmoneta_log_error("mctf_se: a backend is already active");
      return MCTF_FAIL;
   }

   for (int i = 0; i < n; i++)
   {
      if ((size_t)backends[i] >= sizeof(registry) / sizeof(registry[0]) ||
          registry[backends[i]] == NULL)
      {
         pgmoneta_log_error("mctf_se: unknown backend %d", backends[i]);
         return MCTF_FAIL;
      }
   }

   with_local = local;

   memset(storage, 0, sizeof(storage));
   n_active = n;
   for (int i = 0; i < n; i++)
   {
      storage[i].driver = registry[backends[i]];
   }

   /* Requires the full test environment (check.sh); skip otherwise. */
   uc = getenv("PGMONETA_TEST_USER_CONF");
   if (uc == NULL || TEST_BASE_DIR[0] == '\0')
   {
      pgmoneta_log_info("mctf_se: test environment not initialised; skipping");
      return MCTF_SKIPPED;
   }
   pgmoneta_snprintf(user_conf, sizeof(user_conf), "%s", uc);

   if (pgmoneta_test_resolve_binary_path("pgmoneta", daemon_bin) != 0 ||
       pgmoneta_test_resolve_binary_path("pgmoneta-cli", cli_bin) != 0)
   {
      pgmoneta_log_error("mctf_se: cannot resolve pgmoneta binaries");
      return MCTF_FAIL;
   }

   pgmoneta_snprintf(run_dir, sizeof(run_dir), "%s/se-%s", TEST_BASE_DIR, name);
   pgmoneta_snprintf(sock_dir, sizeof(sock_dir), "%s/sock", run_dir);
   pgmoneta_snprintf(conf_path, sizeof(conf_path), "%s/pgmoneta.conf", run_dir);
   pgmoneta_snprintf(cli_conf_path, sizeof(cli_conf_path), "%s/pgmoneta_cli.conf", run_dir);

   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%s/backup", run_dir);
   pgmoneta_snprintf(workspace_dir, sizeof(workspace_dir), "%s/workspace", run_dir);

   pgmoneta_mkdir(sock_dir);
   pgmoneta_mkdir(backup_dir);
   pgmoneta_mkdir(workspace_dir);

   if (!atexit_registered)
   {
      atexit(cleanup_atexit);
      signal(SIGINT, signal_cleanup);
      signal(SIGTERM, signal_cleanup);
      atexit_registered = true;
   }

   storage_active = true; /* set early so teardown runs if a later step fails */

   start = time(NULL);

   for (int i = 0; i < n; i++)
   {
      fprintf(stderr, "  ~ starting %s backend\n", storage[i].driver->name);
      fflush(stderr);

      rc = storage[i].driver->start(&storage[i]);
      if (rc == MCTF_SKIPPED)
      {
         fprintf(stderr, "  ~ skipped (no container engine)\n");
         fflush(stderr);
         mctf_se_down();
         return MCTF_SKIPPED;
      }
      if (rc != MCTF_OK || !storage[i].container.running)
      {
         fprintf(stderr, "  ~ %s backend FAILED\n", storage[i].driver->name);
         fflush(stderr);
         mctf_se_down();
         return MCTF_FAIL;
      }
   }

   if (write_confs() != MCTF_OK)
   {
      fprintf(stderr, "  ~ %s FAILED\n", name);
      fflush(stderr);
      mctf_se_down();
      return MCTF_FAIL;
   }
   if (daemon_up() != MCTF_OK)
   {
      fprintf(stderr, "  ~ %s FAILED\n", name);
      fflush(stderr);
      dump_managed_log();
      mctf_se_down();
      return MCTF_FAIL;
   }

   fprintf(stderr, "  ~ %s ready (%ds)\n", name, (int)(time(NULL) - start));
   fflush(stderr);

   return MCTF_OK;
}

/* Start one backend, optionally with the local storage engine enabled too */
static int
se_up_one(int backend, bool local)
{
   char name[MISC_LENGTH];

   if ((size_t)backend >= sizeof(registry) / sizeof(registry[0]) ||
       registry[backend] == NULL)
   {
      pgmoneta_log_error("mctf_se: unknown backend %d", backend);
      return MCTF_FAIL;
   }

   pgmoneta_snprintf(name, sizeof(name), "%s%s", registry[backend]->name, local ? "-local" : "");

   return se_up_common(&backend, 1, name, local);
}

int
mctf_se_up(int backend)
{
   return se_up_one(backend, false);
}

int
mctf_se_up_local(int backend)
{
   return se_up_one(backend, true);
}

int
mctf_se_up_all(void)
{
   int all[MAX_BACKENDS];

   for (int i = 0; i < MAX_BACKENDS; i++)
   {
      all[i] = i;
   }

   return se_up_common(all, MAX_BACKENDS, "remote", false);
}

void
mctf_se_down(void)
{
   if (!storage_active)
   {
      return;
   }
   storage_active = false;

   daemon_down();

   /* Stop in reverse start order */
   for (int i = n_active - 1; i >= 0; i--)
   {
      if (storage[i].driver != NULL && storage[i].driver->stop != NULL)
      {
         storage[i].driver->stop(&storage[i]);
      }
   }
   n_active = 0;
   with_local = false;
}

int
mctf_se_restart(void)
{
   int i;

   if (!storage_active)
   {
      return MCTF_FAIL;
   }

   daemon_down();

   for (i = 0; i < MANAGED_DAEMON_RETRIES; i++)
   {
      if (mctf_sh(NULL, "test -e %s/pgmoneta.pid", run_dir) != 0)
      {
         break;
      }
      sleep(1);
   }
   if (i == MANAGED_DAEMON_RETRIES)
   {
      pgmoneta_log_error("mctf_se: managed pgmoneta did not shut down");
      return MCTF_FAIL;
   }

   return daemon_up();
}

void
mctf_se_disable_atexit_cleanup(void)
{
   storage_active = false;
}

int
mctf_se_cli(const char* args, char** output)
{
   if (!storage_active || cli_bin[0] == '\0')
   {
      return MCTF_FAIL;
   }

   return mctf_sh(output, "%s -c %s %s", cli_bin, cli_conf_path, args != NULL ? args : "");
}

int
mctf_se_backup(const char* server)
{
   char args[256];

   pgmoneta_snprintf(args, sizeof(args), "backup %s", server != NULL ? server : "primary");
   return mctf_se_cli(args, NULL);
}

int
mctf_se_restore(const char* server, const char* backup_id, const char* directory)
{
   char args[2 * MAX_PATH];

   pgmoneta_snprintf(args, sizeof(args), "restore %s %s %s",
            server != NULL ? server : "primary",
            backup_id != NULL ? backup_id : "newest",
            directory != NULL ? directory : TEST_RESTORE_DIR);
   return mctf_se_cli(args, NULL);
}

int
mctf_se_list_backup(const char* server, char** output)
{
   char args[256];

   pgmoneta_snprintf(args, sizeof(args), "-F json list-backup %s", server != NULL ? server : "primary");
   return mctf_se_cli(args, output);
}

int
mctf_se_s3_ls(const char* server, const char* label, char** output)
{
   char args[512];

   pgmoneta_snprintf(args, sizeof(args), "-F json s3 ls %s %s",
            server != NULL ? server : "primary",
            label != NULL ? label : "");
   return mctf_se_cli(args, output);
}

int
mctf_se_azure_ls(const char* server, const char* label, char** output)
{
   char args[512];

   pgmoneta_snprintf(args, sizeof(args), "-F json azure ls %s %s",
            server != NULL ? server : "primary",
            label != NULL ? label : "");
   return mctf_se_cli(args, output);
}

int
mctf_se_delete(const char* server, const char* label)
{
   char args[512];

   pgmoneta_snprintf(args, sizeof(args), "delete %s %s",
            server != NULL ? server : "primary",
            label != NULL ? label : "newest");
   return mctf_se_cli(args, NULL);
}

bool
mctf_se_has_local_metadata(const char* server)
{
   char path[MAX_PATH];
   struct backup** backups = NULL;
   int number_of_backups = 0;

   if (!storage_active)
   {
      return false;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/backup/%s/backup", run_dir, server != NULL ? server : "primary");
   pgmoneta_load_infos(path, &number_of_backups, &backups);

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   return number_of_backups > 0;
}

const char*
mctf_se_run_dir(void)
{
   return storage_active ? run_dir : "";
}

int
mctf_se_newest_label(const char* server, char* label, size_t size)
{
   char backup_dir[MAX_PATH];
   char** dirs = NULL;
   int ndir = 0;
   int best = -1;

   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%s/backup/%s/backup", mctf_se_run_dir(), server);
   pgmoneta_get_directories(backup_dir, &ndir, &dirs);

   if (ndir <= 0 || dirs == NULL)
   {
      return MCTF_FAIL;
   }

   for (int i = 0; i < ndir; i++)
   {
      if (best < 0 || strcmp(dirs[i], dirs[best]) > 0)
      {
         best = i;
      }
   }

   pgmoneta_snprintf(label, size, "%s", dirs[best]);

   for (int i = 0; i < ndir; i++)
   {
      free(dirs[i]);
   }
   free(dirs);

   return label[0] != '\0' ? MCTF_OK : MCTF_FAIL;
}

const struct mctf_se*
mctf_se_context(void)
{
   return storage_active ? &storage[0] : NULL;
}

const struct mctf_se*
mctf_se_context_for(int backend)
{
   if (!storage_active ||
       (size_t)backend >= sizeof(registry) / sizeof(registry[0]))
   {
      return NULL;
   }

   for (int i = 0; i < n_active; i++)
   {
      if (storage[i].driver == registry[backend])
      {
         return &storage[i];
      }
   }

   return NULL;
}

/*
 * Percent-encode a value for use in a query string. A blob prefix contains
 * '/' and may contain other reserved characters, and is signed decoded but
 * sent encoded.
 */
static void
azure_urlencode(const char* in, char* out, size_t size)
{
   static const char* hex = "0123456789ABCDEF";
   size_t o = 0;

   for (size_t i = 0; in[i] != '\0' && o + 4 < size; i++)
   {
      unsigned char c = (unsigned char)in[i];

      if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      {
         out[o++] = (char)c;
      }
      else
      {
         out[o++] = '%';
         out[o++] = hex[c >> 4];
         out[o++] = hex[c & 0x0F];
      }
   }

   out[o] = '\0';
}

/*
 * Fetch one page of list-blobs XML, restricted to @p prefix ("" for the whole
 * container). At most 5000 blobs come back; see azure_list_blobs_xml for why
 * the harness does not page past that.
 */
static int
azure_list_blobs_page(const char* prefix, char** xml)
{
   const struct mctf_se* ctx = mctf_se_context_for(MCTF_BACKEND_AZURITE);
   char utc_date[UTC_TIME_LENGTH];
   char* string_to_sign = NULL;
   char* signing_key = NULL;
   char* base64_signature = NULL;
   size_t base64_signature_length = 0;
   char* auth_value = NULL;
   unsigned char* signature_hmac = NULL;
   int hmac_length = 0;
   size_t signing_key_length = 0;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   char request_path[512];
   char* body = NULL;
   int rc = 1;

   *xml = NULL;

   if (ctx == NULL || ctx->driver == NULL)
   {
      goto done;
   }

   memset(utc_date, 0, sizeof(utc_date));
   if (pgmoneta_get_timestamp_UTC_format(utc_date))
   {
      goto done;
   }

   /*
    * Canonical string for Azurite list-blobs (GET).
    * Content-Length is empty (not "0") for GET requests.
    * Canonical resource uses the account name twice for path-style URLs:
    *   /{account}/{account}/{container}\ncomp:list\nrestype:container
    * Query parameters are signed in alphabetical order, so marker sits
    * between comp and restype, and is signed decoded but sent encoded.
    */
   string_to_sign = pgmoneta_append(string_to_sign, "GET\n\n\n\n\n\n\n\n\n\n\n\n");
   string_to_sign = pgmoneta_append(string_to_sign, "x-ms-date:");
   string_to_sign = pgmoneta_append(string_to_sign, utc_date);
   string_to_sign = pgmoneta_append(string_to_sign, "\nx-ms-version:2020-08-04\n/");
   string_to_sign = pgmoneta_append(string_to_sign, ctx->access_key);
   string_to_sign = pgmoneta_append(string_to_sign, "/");
   string_to_sign = pgmoneta_append(string_to_sign, ctx->access_key);
   string_to_sign = pgmoneta_append(string_to_sign, "/");
   string_to_sign = pgmoneta_append(string_to_sign, ctx->bucket);
   string_to_sign = pgmoneta_append(string_to_sign, "\ncomp:list");
   if (prefix != NULL && prefix[0] != '\0')
   {
      string_to_sign = pgmoneta_append(string_to_sign, "\nprefix:");
      string_to_sign = pgmoneta_append(string_to_sign, (char*)prefix);
   }
   string_to_sign = pgmoneta_append(string_to_sign, "\nrestype:container");

   if (pgmoneta_base64_decode((char*)ctx->secret_key, strlen(ctx->secret_key), (void**)&signing_key, &signing_key_length))
   {
      goto done;
   }

   if (pgmoneta_generate_string_hmac_sha256_hash(signing_key, (int)signing_key_length,
                                                  string_to_sign, strlen(string_to_sign),
                                                  &signature_hmac, &hmac_length))
   {
      goto done;
   }

   if (pgmoneta_base64_encode((char*)signature_hmac, hmac_length, &base64_signature, &base64_signature_length))
   {
      goto done;
   }

   auth_value = pgmoneta_append(auth_value, "SharedKey ");
   auth_value = pgmoneta_append(auth_value, ctx->access_key);
   auth_value = pgmoneta_append(auth_value, ":");
   auth_value = pgmoneta_append(auth_value, base64_signature);

   if (pgmoneta_http_create((char*)ctx->endpoint, ctx->port, ctx->use_tls, &connection))
   {
      goto done;
   }

   pgmoneta_snprintf(request_path, sizeof(request_path),
                     "/%s/%s?restype=container&comp=list",
                     ctx->access_key, ctx->bucket);

   if (prefix != NULL && prefix[0] != '\0')
   {
      char encoded[1024];
      char tail[1100];

      azure_urlencode(prefix, encoded, sizeof(encoded));
      pgmoneta_snprintf(tail, sizeof(tail), "&prefix=%s", encoded);
      strncat(request_path, tail, sizeof(request_path) - strlen(request_path) - 1);
   }

   if (pgmoneta_http_request_create(PGMONETA_HTTP_GET, request_path, &request))
   {
      goto done;
   }

   pgmoneta_http_request_add_header(request, "x-ms-date", utc_date);
   pgmoneta_http_request_add_header(request, "x-ms-version", "2020-08-04");
   pgmoneta_http_request_add_header(request, "Authorization", auth_value);

   if (pgmoneta_http_invoke(connection, request, &response))
   {
      goto done;
   }

   if (response == NULL || response->status_code != 200 || response->payload.data_size == 0)
   {
      goto done;
   }

   body = malloc(response->payload.data_size + 1);
   if (body == NULL)
   {
      goto done;
   }
   memcpy(body, response->payload.data, response->payload.data_size);
   body[response->payload.data_size] = '\0';

   *xml = body;
   body = NULL;
   rc = 0;

done:
   free(body);
   free(string_to_sign);
   free(signing_key);
   free(base64_signature);
   free(auth_value);
   free(signature_hmac);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);

   return rc;
}

/*
 * Fetch the listing for @p prefix.
 *
 * This deliberately reads a single page and does not follow NextMarker.
 * Every question the harness asks is about one backup, and a prefix of
 * "<base>/<server>/backup/<label>/" selects roughly a thousand blobs — well
 * inside the 5000 a page holds — so paging would buy nothing. It would also
 * cost something real: Azurite issues a fresh marker on each request, so a
 * continuation loop cannot recognise that it is being handed the same page
 * again and grows without bound.
 *
 * The unscoped listing used by mctf_se_azure_blob_count is therefore capped
 * at 5000. That is fine for "is anything there at all", which is all it is
 * asked; a caller that needs an exact number must pass a prefix.
 */
static int
azure_list_blobs_xml(const char* prefix, char** xml)
{
   return azure_list_blobs_page(prefix, xml);
}

int
mctf_se_azure_blob_count(void)
{
   char* xml = NULL;
   char* p = NULL;
   int count = -1;

   if (azure_list_blobs_xml("", &xml))
   {
      goto done;
   }

   /* Count <Blob> tags in the XML response to determine how many blobs exist. */
   count = 0;
   p = xml;
   while ((p = strstr(p, "<Blob>")) != NULL)
   {
      count++;
      p += 6;
   }

done:
   free(xml);

   return count;
}

int
mctf_se_azure_blob_count_prefix(const char* prefix)
{
   char* xml = NULL;
   char* p = NULL;
   int count = -1;

   /* The server does the filtering, so the response holds only the wanted
    * blobs and stays within one page for a single backup.
    */
   if (prefix == NULL || azure_list_blobs_xml(prefix, &xml))
   {
      goto done;
   }

   count = 0;
   p = xml;
   while ((p = strstr(p, "<Blob>")) != NULL)
   {
      count++;
      p += 6;
   }

done:
   free(xml);

   return count;
}

bool
mctf_se_azure_blob_exists(const char* name)
{
   char* xml = NULL;
   char* needle = NULL;
   bool found = false;

   /* Listing with the full name as the prefix returns at most this one blob. */
   if (name == NULL || azure_list_blobs_xml(name, &xml))
   {
      goto done;
   }

   /* Match the element rather than a bare substring, so that a blob named
    * "x/backup.info" does not answer for "backup.info".
    */
   needle = pgmoneta_append(needle, "<Name>");
   needle = pgmoneta_append(needle, (char*)name);
   needle = pgmoneta_append(needle, "</Name>");

   found = strstr(xml, needle) != NULL;

done:
   free(needle);
   free(xml);

   return found;
}

/*
 * Percent-encode everything except alnum/-/_/. , matching how se_gcs.c
 * encodes object names on upload (including '/', which GCS treats as an
 * opaque part of the name rather than a path separator when addressed
 * this way) so the prefix filter lines up with what actually got uploaded.
 */
static int
gcs_urlencode_prefix(const char* str, char* out, size_t out_size)
{
   size_t out_len = 0;

   if (str == NULL || out == NULL || out_size == 0)
   {
      return 1;
   }

   for (size_t i = 0; str[i] != '\0'; i++)
   {
      unsigned char c = (unsigned char)str[i];

      if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
      {
         if (out_len + 1 >= out_size)
         {
            return 1;
         }
         out[out_len++] = (char)c;
      }
      else
      {
         if (out_len + 3 >= out_size)
         {
            return 1;
         }
         pgmoneta_snprintf(out + out_len, 4, "%%%02X", c);
         out_len += 3;
      }
   }
   out[out_len] = '\0';

   return 0;
}

int
mctf_se_gcs_object_count_prefix(const char* prefix)
{
   const struct mctf_se* ctx = mctf_se_context_for(MCTF_BACKEND_GCS);
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   char request_path[1200];
   char encoded_prefix[1024];
   char* body = NULL;
   struct json* obj = NULL;
   struct json* items = NULL;
   struct json_iterator* iter = NULL;
   int count = -1;

   if (ctx == NULL || ctx->driver == NULL || prefix == NULL)
   {
      goto done;
   }

   if (gcs_urlencode_prefix(prefix, encoded_prefix, sizeof(encoded_prefix)))
   {
      goto done;
   }

   if (pgmoneta_http_create((char*)ctx->endpoint, ctx->port, ctx->use_tls, &connection))
   {
      goto done;
   }

   pgmoneta_snprintf(request_path, sizeof(request_path),
                     "/storage/v1/b/%s/o?prefix=%s", ctx->bucket, encoded_prefix);

   if (pgmoneta_http_request_create(PGMONETA_HTTP_GET, request_path, &request))
   {
      goto done;
   }

   if (pgmoneta_http_invoke(connection, request, &response))
   {
      goto done;
   }

   if (response == NULL || response->status_code != 200 || response->payload.data_size == 0)
   {
      goto done;
   }

   body = malloc(response->payload.data_size + 1);
   if (body == NULL)
   {
      goto done;
   }
   memcpy(body, response->payload.data, response->payload.data_size);
   body[response->payload.data_size] = '\0';

   if (pgmoneta_json_parse_string(body, &obj) || obj == NULL)
   {
      goto done;
   }

   count = 0;
   if (pgmoneta_json_contains_key(obj, "items"))
   {
      items = (struct json*)pgmoneta_json_get(obj, "items");
      if (items != NULL)
      {
         if (pgmoneta_json_iterator_create(items, &iter))
         {
            count = -1;
            goto done;
         }
         while (pgmoneta_json_iterator_next(iter))
         {
            count++;
         }
      }
   }

done:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(obj);
   free(body);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);

   return count;
}

int
mctf_se_cli_bg(const char* args, const char* outfile)
{
   if (!storage_active || cli_bin[0] == '\0')
   {
      return MCTF_FAIL;
   }

   if (args == NULL || outfile == NULL)
   {
      return MCTF_FAIL;
   }

   return mctf_sh(NULL, "( %s -c %s %s > %s 2>&1 & )", cli_bin, cli_conf_path, args, outfile);
}

static int
se_psql_query(const char* sql, char** output)
{
   const char* ver = getenv("TEST_PG_VERSION");
   char engine[64] = {0};
   char container[128];
   char bin[128];

   if (ver == NULL || ver[0] == '\0')
   {
      ver = "17";
   }

   pgmoneta_snprintf(bin, sizeof(bin), "/usr/pgsql-%s/bin", ver);
   pgmoneta_snprintf(container, sizeof(container), "pgmoneta-test-postgresql%s", ver);

   if (mctf_container_engine(engine, sizeof(engine)) == MCTF_OK &&
       mctf_sh(NULL, "%s inspect %s >/dev/null 2>&1", engine, container) == 0)
   {
      return mctf_sh(output, "%s exec -u postgres %s %s/psql -p 5432 -qtAc \"%s\"",
                     engine, container, bin, sql);
   }

   return mctf_sh(output, "psql -h /tmp -p 5432 -U postgres -qtAc \"%s\"", sql);
}

int
mctf_se_emit_wal_name(char* segment, size_t size)
{
   char* out = NULL;
   size_t len = 0;

   if (segment == NULL || size < 25)
   {
      return MCTF_FAIL;
   }

   if (se_psql_query("CREATE TEMP TABLE IF NOT EXISTS mctf_wal_probe(x int); INSERT INTO mctf_wal_probe VALUES (1);", NULL) != 0)
   {
      return MCTF_FAIL;
   }

   if (se_psql_query("SELECT pg_walfile_name(pg_current_wal_lsn());", &out) != 0 || out == NULL)
   {
      free(out);
      return MCTF_FAIL;
   }

   len = strlen(out);
   while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' || out[len - 1] == ' ' || out[len - 1] == '\t'))
   {
      out[--len] = '\0';
   }

   if (len != 24)
   {
      free(out);
      return MCTF_FAIL;
   }

   pgmoneta_snprintf(segment, size, "%s", out);
   free(out);
   return MCTF_OK;
}

int
mctf_se_switch_wal(void)
{
   return se_psql_query("SELECT pg_switch_wal();", NULL) == 0 ? MCTF_OK : MCTF_FAIL;
}
