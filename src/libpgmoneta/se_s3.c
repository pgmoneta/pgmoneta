/*
 * Copyright (C) 2027 The pgmoneta community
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
#include <deque.h>
#include <files.h>
#include <http.h>
#include <info.h>
#include <json.h>
#include <libgen.h>
#include <logging.h>
#include <management.h>
#include <manifest.h>
#include <progress.h>
#include <se_object.h>
#include <security.h>
#include <storage.h>
#include <utils.h>
#include <value.h>
#include <vfile.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <openssl/evp.h>
#include <dirent.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char* s3_backup_name(void);
static char* s3_info_name(void);
static char* s3_wal_shipping_name(void);
static int s3_storage_setup(char*, struct art*);
static int s3_storage_execute(char*, struct art*);
static int s3_storage_list(char*, struct art*);
static int s3_storage_teardown(char*, struct art*);
static int s3_storage_noop_teardown(char*, struct art*);
static int s3_wal_shipping_setup(char*, struct art*);
static int s3_wal_shipping_execute(char*, struct art*);
static int s3_wal_shipping_teardown(char*, struct art*);
static int s3_upload_files(char* local_root, char* s3_root, int server, int compression, int encryption);
static int s3_send_upload_request(char* local_root, char* s3_root, char* relative_path, char* file_sha512, int server);
static int s3_list_objects(char* relative_path, char* s3_list, int server, bool common_prefixes, struct deque** objects);
static int s3_delete_all_objects(char* relative_path, char* s3_list, int server, struct art*);
static int s3_send_list_request(char* relative_path, char* s3_list, int server, char* continuationToken, bool common_prefixes, struct http_response** response);
static int s3_list_backup_prefixes(int server, struct deque** labels);
static int s3_verify_backup(int server, struct backup* backup_info);

static int s3_send_delete_request(char* relative_path, char* s3_list, int server, char* xml_body, struct http_response** response);
static int s3_content_md5(char* body, size_t length, char** md5);
static int s3_send_get_request(char* relative_path, char* s3_root, int server, long range_start, long range_end, struct http_response** response);

static int s3_build_signing_key(char* secret_access_key, char* short_date, char* region,
                                unsigned char** signing_key, int* signing_key_length);
static int s3_sign_request(char* method, char* canonical_uri, char* query_string,
                           struct deque* headers, char* payload_hash,
                           char* access_key_id, char* secret_access_key, char* region,
                           char* short_date, char* long_date, char** auth_value);
static int s3_apply_signed_headers(struct http_request* request, struct deque* headers, char* auth_value);

static char* s3_get_host(int server);
static char* s3_get_effective_endpoint(int server);
static char* s3_get_effective_access_key_id(int server);
static char* s3_get_effective_secret_access_key(int server);
static char* s3_get_effective_bucket(int server);

static int
s3_get_object(int server, char* root, char* relative_path, struct http_response** response)
{
   return s3_send_get_request(relative_path, root, server, -1, -1, response);
}

static const struct object_storage_ops s3_ops = {
   .name = "S3",
   .get_object = &s3_get_object,
};
static char* s3_get_server_subpath(int server, const char* subdir, char* identifier);
static char* s3_get_basepath(int server, char* identifier);
static char* s3_get_wal_basepath(int server);
static char* s3_get_wal_object_key(int server, char* filename);
static char* s3_url_encode(char* str);
static char* s3_label_from_common_prefix(char* prefix);
static int xml_parse_s3_delete_result(char* xml, bool* has_fatal_error);
static int xml_s3_build_delete_key(char** xml, char* key);
static int xml_s3_build_delete_list(char** xml, struct deque* keys, size_t max_keys);
static int xml_parse_s3_list_truncated(char* xml, bool* is_truncated, char** continuationToken);
static int xml_parse_s3_list(char* xml, struct deque** keys);
static int xml_parse_s3_common_prefixes(char* xml, struct deque** prefixes);

struct s3_transfer_task
{
   struct worker_common common;
   int server;
   bool progress_enabled;
   char s3_root[MAX_PATH];
   char remote_path[MAX_PATH];
   char local_root[MAX_PATH];
   char local_path[MAX_PATH];
   char file_sha512[MISC_LENGTH];
};

struct s3_upload_file_context
{
   struct vfile* file;
   char* path;
};

static void do_upload_file(struct worker_common* wc);
static int s3_create_transfer_task(int server, char* s3_root, char* remote_path,
                                   char* local_root, char* local_path, char* file_sha512,
                                   struct workers* workers, struct s3_transfer_task** task);
static int s3_upload_one_file(struct s3_transfer_task* task);
static size_t s3_upload_read_cb(void* buffer, size_t size, void* userdata);

struct workflow*
pgmoneta_storage_create_s3(int workflow_type)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));
   if (wf == NULL)
   {
      return NULL;
   }

   switch (workflow_type)
   {
      case WORKFLOW_TYPE_BACKUP:
         wf->name = &s3_backup_name;
         wf->setup = &s3_storage_setup;
         wf->execute = &s3_storage_execute;
         wf->teardown = &s3_storage_teardown;
         break;
      case WORKFLOW_TYPE_S3_LIST:
         wf->name = &s3_info_name;
         wf->setup = &s3_storage_setup;
         wf->execute = &s3_storage_list;
         wf->teardown = &s3_storage_noop_teardown;
         break;
      case WORKFLOW_TYPE_WAL_SHIPPING:
         wf->name = &s3_wal_shipping_name;
         wf->setup = &s3_wal_shipping_setup;
         wf->execute = &s3_wal_shipping_execute;
         wf->teardown = &s3_wal_shipping_teardown;
         break;
      default:
         free(wf);
         return NULL;
   }

   wf->next = NULL;

   return wf;
}

int
pgmoneta_storage_list_backup_labels(int server, struct deque** labels)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (labels == NULL)
   {
      return 1;
   }

   *labels = NULL;

   if (config->storage_engine & STORAGE_ENGINE_S3)
   {
      return s3_list_backup_prefixes(server, labels);
   }

   if (config->storage_engine & STORAGE_ENGINE_AZURE)
   {
      return pgmoneta_azure_list_backup_prefixes(server, labels);
   }

   return 0;
}

int
pgmoneta_storage_verify_backup(int server, struct backup* backup_info)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config->storage_engine & STORAGE_ENGINE_S3)
   {
      return s3_verify_backup(server, backup_info);
   }

   if (config->storage_engine & STORAGE_ENGINE_AZURE)
   {
      return azure_verify_backup(server, backup_info);
   }

   if (config->storage_engine & STORAGE_ENGINE_GCS)
   {
      return gcs_verify_backup(server, backup_info);
   }

   return 0;
}

static char*
s3_backup_name(void)
{
   return PHASE_NAME_BASEBACKUP;
}

static char*
s3_info_name(void)
{
   return PHASE_NAME_INFO;
}

static char*
s3_wal_shipping_name(void)
{
   return "S3";
}

static int
s3_wal_shipping_setup(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* bucket = NULL;
   char* access_key = NULL;
   char* secret_key = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);

   bucket = s3_get_effective_bucket(server);
   access_key = s3_get_effective_access_key_id(server);
   secret_key = s3_get_effective_secret_access_key(server);

   if (bucket == NULL || strlen(bucket) == 0 ||
       access_key == NULL || strlen(access_key) == 0 ||
       secret_key == NULL || strlen(secret_key) == 0)
   {
      pgmoneta_log_error("S3 storage engine (WAL shipping/setup): incomplete S3 configuration for %s",
                         config->common.servers[server].name);
      return 1;
   }

   pgmoneta_log_debug("S3 storage engine (WAL shipping/setup): %s/(wal)",
                      config->common.servers[server].name);

   return 0;
}

static int
s3_wal_shipping_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* s3_root = NULL;
   char* prefix = NULL;
   struct http_response* response = NULL;
   struct main_configuration* config;
   int rc = 1;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);

   pgmoneta_log_debug("S3 storage engine (WAL shipping/execute): %s/(wal)",
                      config->common.servers[server].name);

   s3_root = s3_get_wal_basepath(server);
   if (s3_root == NULL)
   {
      goto done;
   }

   prefix = pgmoneta_format_and_append(NULL, "%s/", s3_root);
   if (prefix == NULL)
   {
      goto done;
   }

   if (s3_send_list_request("", prefix, server, NULL, false, &response))
   {
      pgmoneta_log_error("S3 WAL shipping: failed to access S3 bucket for %s",
                         config->common.servers[server].name);
      goto done;
   }

   rc = 0;

done:
   pgmoneta_http_response_destroy(response);
   free(s3_root);
   free(prefix);
   return rc;
}

static int
s3_wal_shipping_teardown(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);

   pgmoneta_log_debug("S3 storage engine (WAL shipping/teardown): %s/(wal)",
                      config->common.servers[server].name);

   return 0;
}

static int
s3_storage_setup(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("S3 storage engine (setup): %s/%s", config->common.servers[server].name, label);

   return 0;
}

static int
s3_get_effective_port(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && srv->s3.port != 0)
   {
      return srv->s3.port;
   }

   return config->s3.port;
}

static bool
s3_get_effective_use_tls(int server)
{
   struct main_configuration* config;
   struct server* srv;

   char* endpoint = NULL;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   endpoint = s3_get_effective_endpoint(server);

   /* AWS S3 always uses TLS. s3_use_tls only applies to a custom
    * endpoint (e.g. MinIO, Garage, VersityGW). */
   if (endpoint == NULL || strlen(endpoint) == 0)
   {
      return true;
   }

   if (!strncmp(endpoint, "https://", 8))
   {
      return true;
   }

   if (srv != NULL && (srv->s3.port != 0 || strlen(srv->s3.endpoint) > 0))
   {
      return srv->s3.use_tls;
   }

   return config->s3.use_tls;
}

static char*
s3_get_effective_storage_class(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.storage_class) > 0)
   {
      return srv->s3.storage_class;
   }

   return config->s3.storage_class;
}

static char*
s3_get_effective_endpoint(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.endpoint) > 0)
   {
      return srv->s3.endpoint;
   }

   return config->s3.endpoint;
}

static char*
s3_get_effective_region(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.region) > 0)
   {
      return srv->s3.region;
   }

   return config->s3.region;
}

static char*
s3_get_effective_access_key_id(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.access_key_id) > 0)
   {
      return srv->s3.access_key_id;
   }

   return config->s3.access_key_id;
}

static char*
s3_get_effective_secret_access_key(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.secret_access_key) > 0)
   {
      return srv->s3.secret_access_key;
   }

   return config->s3.secret_access_key;
}

static char*
s3_get_effective_bucket(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.bucket) > 0)
   {
      return srv->s3.bucket;
   }

   return config->s3.bucket;
}

static char*
s3_get_effective_base_dir(int server)
{
   struct main_configuration* config;
   struct server* srv;

   config = (struct main_configuration*)shmem;
   srv = &config->common.servers[server];

   if (srv != NULL && strlen(srv->s3.base_dir) > 0)
   {
      return srv->s3.base_dir;
   }

   return config->s3.base_dir;
}

static int
s3_storage_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double remote_s3_elapsed_time;
   char* local_root = NULL;
   char* base_dir = NULL;
   char* s3_root = NULL;
   struct main_configuration* config;
   struct backup* temp_backup = NULL;
#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("S3 storage engine (execute): %s/%s",
                      config->common.servers[server].name, label);
   pgmoneta_log_debug("S3 effective config: bucket=%s, region=%s, endpoint=%s",
                      s3_get_effective_bucket(server),
                      s3_get_effective_region(server),
                      s3_get_effective_endpoint(server));

   local_root = pgmoneta_get_server_backup_identifier(server, label);
   base_dir = pgmoneta_get_server_backup(server);
   s3_root = s3_get_basepath(server, label);

   if (pgmoneta_load_info(base_dir, label, &temp_backup))
   {
      pgmoneta_log_error("S3 storage: unable to load backup info for %s/%s", base_dir, label);
      goto error;
   }

   if (s3_upload_files(local_root, s3_root, server, temp_backup->compression, temp_backup->encryption))
   {
      goto error;
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   remote_s3_elapsed_time = pgmoneta_compute_duration(start_t, end_t);

   temp_backup->remote_s3_elapsed_time = remote_s3_elapsed_time;
   if (pgmoneta_save_info(base_dir, temp_backup))
   {
      pgmoneta_log_error("Unable to save backup info for directory %s", base_dir);
      goto error;
   }

   free(temp_backup);
   free(local_root);
   free(base_dir);
   free(s3_root);

   return 0;

error:
   free(temp_backup);
   free(local_root);
   free(base_dir);
   free(s3_root);

   return 1;
}

static int
s3_storage_list(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   char* s3_root = NULL;
   struct deque* objects = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("S3 storage engine (list): %s/%s",
                      config->common.servers[server].name, label);
   pgmoneta_log_debug("S3 effective config: bucket=%s, region=%s, endpoint=%s",
                      s3_get_effective_bucket(server),
                      s3_get_effective_region(server),
                      s3_get_effective_endpoint(server));

   s3_root = s3_get_basepath(server, label);

   if (s3_list_objects("", s3_root, server, false, &objects))
   {
      goto error;
   }
   pgmoneta_art_insert(nodes, NODE_S3_OBJECTS, (uintptr_t)objects, ValueDeque);

   free(s3_root);

   return 0;

error:
   free(s3_root);
   pgmoneta_deque_destroy(objects);
   return 1;
}

static int
s3_storage_teardown(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("S3 storage engine (teardown): %s/%s", config->common.servers[server].name, label);

   return 0;
}

static int
s3_storage_noop_teardown(char* name __attribute__((unused)), struct art* nodes __attribute__((unused)))
{
   return 0;
}

static int
s3_verify_backup(int server, struct backup* backup_info)
{
   char* s3_root = NULL;
   char* local_root = NULL;
   char* manifest_tmp = NULL;
   char* sha512_tmp = NULL;
   char* info_tmp = NULL;
   char* suffix = NULL;
   struct deque* paths = NULL;
   struct deque* objects = NULL;
   struct deque_iterator* iter = NULL;
   struct art* remote = NULL;

   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   pgmoneta_log_debug("S3 storage engine (verify): %s/%s",
                      config->common.servers[server].name, backup_info->label);
   pgmoneta_log_debug("S3 effective config: bucket=%s, region=%s, endpoint=%s",
                      s3_get_effective_bucket(server),
                      s3_get_effective_region(server),
                      s3_get_effective_endpoint(server));

   s3_root = s3_get_basepath(server, backup_info->label);
   local_root = pgmoneta_get_server_backup_identifier(server, backup_info->label);

   if (pgmoneta_object_bootstrap(&s3_ops, s3_root, server, local_root))
   {
      pgmoneta_log_error("S3 verify: failed to bootstrap");
      goto error;
   }
   if (pgmoneta_extraction_get_suffix(backup_info->compression, backup_info->encryption, &suffix))
   {
      pgmoneta_log_error("S3 verify: failed to get suffix");
      goto error;
   }

   info_tmp = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.info.tmp");
   manifest_tmp = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.manifest.tmp");
   sha512_tmp = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.sha512.tmp");

   // load the manifest temp file
   if (pgmoneta_manifest_get_paths(manifest_tmp, &paths))
   {
      pgmoneta_log_error("S3 verify: failed to read manifest %s", manifest_tmp);
      goto error;
   }

   if (s3_list_objects("", s3_root, server, false, &objects))
   {
      pgmoneta_log_error("S3 verify: failed to list objects");
      goto error;
   }
   if (pgmoneta_art_create(&remote))
   {
      pgmoneta_log_error("S3 verify: failed to create art");
      goto error;
   }

   if (pgmoneta_deque_iterator_create(objects, &iter))
   {
      pgmoneta_log_error("S3 verify: failed to create iterator");
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* key = (char*)pgmoneta_value_data(iter->value);
      pgmoneta_art_insert(remote, key, (uintptr_t)true, ValueBool);
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;
   if (pgmoneta_deque_iterator_create(paths, &iter))
   {
      pgmoneta_log_error("S3 verify: failed to create iterator local paths");
      goto error;
   }
   while (pgmoneta_deque_iterator_next(iter))
   {
      char* file_path = iter->tag;
      char* expected = NULL;
      char* key_root = s3_root;
      if (strlen(s3_get_effective_endpoint(server)) > 0)
      {
         char* slash = strchr(s3_root, '/');
         if (slash != NULL)
            key_root = slash + 1;
      }

      expected = pgmoneta_append(expected, key_root);
      if (!pgmoneta_ends_with(expected, "/"))
      {
         expected = pgmoneta_append_char(expected, '/');
      }
      expected = pgmoneta_append(expected, "data/");
      expected = pgmoneta_append(expected, file_path);
      if (suffix != NULL &&
          !pgmoneta_ends_with(file_path, "backup_label") &&
          !pgmoneta_ends_with(file_path, "backup_manifest"))
      {
         expected = pgmoneta_append(expected, suffix);
      }

      if (!pgmoneta_art_contains_key(remote, expected))
      {
         pgmoneta_log_error("S3 verify: missing object %s", expected);
         free(expected);
         goto error;
      }

      free(expected);
   }
   // check the files in the mainfest against the one in the backupe

   if (pgmoneta_delete_file(info_tmp, NULL))
   {
      pgmoneta_log_error("Failed to delete info file");
      goto error;
   }
   if (pgmoneta_delete_file(manifest_tmp, NULL))
   {
      pgmoneta_log_error("Failed to delete manifest file");
      goto error;
   }
   if (pgmoneta_delete_file(sha512_tmp, NULL))
   {
      pgmoneta_log_error("Failed to delete sha512 file");
      goto error;
   }

   pgmoneta_log_info("S3 verify: %s/%s completed", config->common.servers[server].name, backup_info->label);

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   pgmoneta_deque_destroy(objects);
   pgmoneta_art_destroy(remote);
   free(s3_root);
   free(local_root);
   free(manifest_tmp);
   free(sha512_tmp);
   free(info_tmp);
   free(suffix);

   return 0;

error:

   if (local_root != NULL)
   {
      char* cleanup = NULL;

      cleanup = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.manifest.tmp");
      if (pgmoneta_exists(cleanup))
      {
         pgmoneta_delete_file(cleanup, NULL);
      }
      free(cleanup);

      cleanup = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.sha512.tmp");
      if (pgmoneta_exists(cleanup))
      {
         pgmoneta_delete_file(cleanup, NULL);
      }
      free(cleanup);

      cleanup = pgmoneta_append(pgmoneta_append(NULL, local_root), "backup.info.tmp");
      if (pgmoneta_exists(cleanup))
      {
         pgmoneta_delete_file(cleanup, NULL);
      }
      free(cleanup);
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   pgmoneta_deque_destroy(objects);
   pgmoneta_art_destroy(remote);
   free(s3_root);
   free(local_root);
   free(manifest_tmp);
   free(sha512_tmp);
   free(info_tmp);
   free(suffix);

   return 1;
}

static int
s3_create_transfer_task(int server, char* s3_root, char* remote_path,
                        char* local_root, char* local_path, char* file_sha512,
                        struct workers* workers, struct s3_transfer_task** task)
{
   struct s3_transfer_task* t = NULL;

   *task = NULL;

   if (s3_root == NULL || remote_path == NULL || local_path == NULL)
   {
      goto error;
   }

   if (strlen(s3_root) >= MAX_PATH || strlen(remote_path) >= MAX_PATH || strlen(local_path) >= MAX_PATH)
   {
      pgmoneta_log_error("S3 transfer path too long");
      goto error;
   }

   if (local_root != NULL && strlen(local_root) >= MAX_PATH)
   {
      pgmoneta_log_error("S3 local root path too long");
      goto error;
   }

   if (file_sha512 != NULL && strlen(file_sha512) >= MISC_LENGTH)
   {
      pgmoneta_log_error("S3 sha512 value too long");
      goto error;
   }

   t = (struct s3_transfer_task*)malloc(sizeof(struct s3_transfer_task));
   if (t == NULL)
   {
      goto error;
   }

   memset(t, 0, sizeof(struct s3_transfer_task));
   pgmoneta_snprintf(t->s3_root, sizeof(t->s3_root), "%s", s3_root);
   pgmoneta_snprintf(t->remote_path, sizeof(t->remote_path), "%s", remote_path);
   pgmoneta_snprintf(t->local_path, sizeof(t->local_path), "%s", local_path);
   if (local_root != NULL)
   {
      pgmoneta_snprintf(t->local_root, sizeof(t->local_root), "%s", local_root);
   }
   if (file_sha512 != NULL)
   {
      pgmoneta_snprintf(t->file_sha512, sizeof(t->file_sha512), "%s", file_sha512);
   }

   t->common.workers = workers;
   t->server = server;
   t->progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));

   *task = t;

   return 0;

error:
   free(t);
   return 1;
}

static size_t
s3_upload_read_cb(void* buffer, size_t size, void* userdata)
{
   struct s3_upload_file_context* ctx = (struct s3_upload_file_context*)userdata;
   size_t bytes_read = 0;
   bool last_chunk = false;

   if (ctx == NULL || ctx->file == NULL)
   {
      return 0;
   }

   if (ctx->file->read(ctx->file, buffer, size, &bytes_read, &last_chunk))
   {
      pgmoneta_log_error("S3 upload: failed to read chunk from %s", ctx->path);
      return 0;
   }

   return bytes_read;
}

static int
s3_upload_one_file(struct s3_transfer_task* task)
{
   if (s3_send_upload_request(task->local_root, task->s3_root, task->remote_path,
                              strlen(task->file_sha512) > 0 ? task->file_sha512 : NULL, task->server))
   {
      pgmoneta_log_error("S3 upload: failed %s", task->remote_path);
      return 1;
   }

   if (task->progress_enabled)
   {
      pgmoneta_progress_increment(task->server, 1);
   }

   return 0;
}

static void
do_upload_file(struct worker_common* wc)
{
   struct s3_transfer_task* task = (struct s3_transfer_task*)wc;

   if (s3_upload_one_file(task))
   {
      pgmoneta_record_failure(task->common.workers != NULL ? task->common.workers->outcome : NULL,
                              "S3 upload failed: %s", task->remote_path);
   }

   free(task);
}

static int
s3_upload_files(char* local_root, char* s3_root, int server, int compression, int encryption)
{
   int number_of_workers = 0;
   char* manifest_path = NULL;
   char* file_path = NULL;
   char* relative_file = NULL;
   char* suffix = NULL;
   struct deque* paths = NULL;
   struct deque_iterator* iter = NULL;
   struct workers* workers = NULL;
   struct s3_transfer_task* task = NULL;

   manifest_path = pgmoneta_append(manifest_path, local_root);
   manifest_path = pgmoneta_append(manifest_path, "backup.manifest");

   if (pgmoneta_extraction_get_suffix(compression, encryption, &suffix))
   {
      pgmoneta_log_error("S3 upload: failed to determine file suffix");
      goto error;
   }

   number_of_workers = pgmoneta_get_number_of_workers(server);
   if (number_of_workers > 0)
   {
      pgmoneta_workers_initialize(number_of_workers, &workers);
   }

   if (pgmoneta_manifest_get_paths(manifest_path, &paths))
   {
      pgmoneta_log_error("S3 upload: failed to read manifest %s", manifest_path);
      goto error;
   }

   pgmoneta_deque_iterator_create(paths, &iter);

   if (pgmoneta_is_progress_enabled(server))
   {
      pgmoneta_progress_set_total(server, pgmoneta_deque_size(paths));
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      file_path = iter->tag;

      relative_file = NULL;
      relative_file = pgmoneta_append(relative_file, "data/");
      relative_file = pgmoneta_append(relative_file, file_path);

      if (suffix != NULL &&
          !pgmoneta_ends_with(file_path, "backup_label") &&
          !pgmoneta_ends_with(file_path, "backup_manifest"))
      {
         relative_file = pgmoneta_append(relative_file, suffix);
      }

      if (s3_create_transfer_task(server, s3_root, relative_file, local_root, relative_file,
                                  (char*)iter->cur->data, workers, &task))
      {
         pgmoneta_log_error("S3 upload: failed to create transfer task");
         free(relative_file);
         goto error;
      }

      if (workers != NULL)
      {
         if (!pgmoneta_workers_outcome_ok(workers))
         {
            /* a worker already failed: stop queueing, the outcome check below fails the job */
            free(task);
            task = NULL;
            free(relative_file);
            relative_file = NULL;
            break;
         }

         if (pgmoneta_workers_add(workers, do_upload_file, (struct worker_common*)task))
         {
            free(task);
            task = NULL;
            pgmoneta_log_error("S3 upload: failed to queue worker task");
            free(relative_file);
            goto error;
         }
         task = NULL;
      }
      else
      {
         if (s3_upload_one_file(task))
         {
            free(task);
            task = NULL;
            free(relative_file);
            goto error;
         }
         free(task);
         task = NULL;
      }

      free(relative_file);
      relative_file = NULL;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_log_failures(workers);
      goto error;
   }
   pgmoneta_workers_destroy(workers);
   workers = NULL;

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   iter = NULL;
   paths = NULL;

   /* upload data/backup_manifest before the commit markers when present */
   if (pgmoneta_object_has_backup_manifest(local_root))
   {
      if (s3_send_upload_request(local_root, s3_root, "data/backup_manifest", NULL, server))
      {
         pgmoneta_log_error("S3 upload: failed to upload data/backup_manifest");
         goto error;
      }
   }

   /* upload metadata file last (commit marker) */
   // no needs to compute the sha512 for metadata files
   if (s3_send_upload_request(local_root, s3_root, "backup.manifest", NULL, server))
   {
      pgmoneta_log_error("S3 upload: failed to upload backup.manifest");
      goto error;
   }
   if (s3_send_upload_request(local_root, s3_root, "backup.sha512", NULL, server))
   {
      pgmoneta_log_error("S3 upload: failed to upload backup.sha512");
      goto error;
   }
   if (s3_send_upload_request(local_root, s3_root, "backup.info", NULL, server))
   {
      pgmoneta_log_error("S3 upload: failed to upload backup.info");
      goto error;
   }
   free(manifest_path);
   free(suffix);

   return 0;

error:

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(paths);
   pgmoneta_workers_wait(workers);
   pgmoneta_workers_destroy(workers);
   free(manifest_path);
   free(suffix);
   free(task);

   return 1;
}

static int
s3_list_backup_prefixes(int server, struct deque** labels)
{
   char* root = NULL;
   struct deque* prefixes = NULL;
   struct deque_iterator* iter = NULL;

   root = s3_get_basepath(server, NULL);
   if (s3_list_objects("", root, server, true, &prefixes))
   {
      goto error;
   }
   if (prefixes == NULL)
   {
      free(root);
      return 0;
   }

   pgmoneta_deque_iterator_create(prefixes, &iter);

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* prefix = (char*)pgmoneta_value_data(iter->value);
      char* label = s3_label_from_common_prefix(prefix);
      if (label != NULL && strlen(label) > 0)
      {
         if (*labels == NULL)
         {
            pgmoneta_deque_create(false, labels);
         }

         pgmoneta_deque_add(*labels, NULL, (uintptr_t)label, ValueString);
      }

      free(label);
   }

   free(root);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(prefixes);
   return 0;

error:
   free(root);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(prefixes);
   return 1;
}

static int
s3_list_objects(char* relative_path, char* s3_root, int server, bool common_prefixes, struct deque** objects)
{
   struct http_response* response = NULL;
   char* continuationToken = NULL;
   bool is_truncated = true;
   int64_t pages_processed = 0;

   while (is_truncated)
   {
      if (s3_send_list_request(relative_path, s3_root, server, continuationToken, common_prefixes, &response))
      {
         goto error;
      }

      free(continuationToken);
      continuationToken = NULL;

      if (xml_parse_s3_list_truncated(response->payload.data, &is_truncated, &continuationToken))
      {
         goto error;
      }

      if (common_prefixes)
      {
         if (xml_parse_s3_common_prefixes(response->payload.data, objects))
         {
            goto error;
         }
      }
      else
      {
         if (xml_parse_s3_list(response->payload.data, objects))
         {
            goto error;
         }
      }

      pages_processed++;
      if (pgmoneta_is_progress_enabled(server))
      {
         pgmoneta_progress_set_total(server, pages_processed + (is_truncated ? 1 : 0));
         pgmoneta_progress_update_done(server, pages_processed);
      }

      pgmoneta_http_response_destroy(response);
      response = NULL;
   }

   return 0;

error:
   pgmoneta_http_response_destroy(response);
   free(continuationToken);
   return 1;
}

static int
s3_delete_all_objects(char* relative_path, char* s3_root, int server, struct art* nodes)
{
   struct http_response* list_response = NULL;
   struct http_response* delete_response = NULL;
   struct deque* objects = NULL;
   char* continuation_token = NULL;
   char* delete_xml = NULL;
   bool is_truncated = true;
   int64_t deleted_objects = 0;

   (void)nodes;

   while (is_truncated)
   {
      // we set the common prefixes flag to false to avoid the dir scan
      if (s3_send_list_request(relative_path, s3_root, server, continuation_token, false, &list_response))
      {
         goto error;
      }

      free(continuation_token);
      continuation_token = NULL;

      if (xml_parse_s3_list_truncated(list_response->payload.data, &is_truncated, &continuation_token))
      {
         goto error;
      }

      if (xml_parse_s3_list(list_response->payload.data, &objects))
      {
         goto error;
      }

      pgmoneta_http_response_destroy(list_response);
      list_response = NULL;

      if (objects != NULL && pgmoneta_deque_size(objects) > 0)
      {
         size_t sample_size = pgmoneta_deque_size(objects);

         if (pgmoneta_is_progress_enabled(server))
         {
            pgmoneta_progress_set_total(server, deleted_objects + (int64_t)sample_size + (is_truncated ? 1 : 0));
         }

         if (xml_s3_build_delete_list(&delete_xml, objects, sample_size))
         {
            goto error;
         }

         pgmoneta_deque_destroy(objects);
         objects = NULL;

         if (s3_send_delete_request(relative_path, s3_root, server, delete_xml, &delete_response))
         {
            goto error;
         }
         pgmoneta_http_response_destroy(delete_response);
         delete_response = NULL;

         deleted_objects += (int64_t)sample_size;
         if (pgmoneta_is_progress_enabled(server))
         {
            pgmoneta_progress_update_done(server, deleted_objects);
         }

         free(delete_xml);
         delete_xml = NULL;
      }
      else
      {
         pgmoneta_deque_destroy(objects);
         objects = NULL;
      }
   }

   free(continuation_token);
   return 0;

error:
   pgmoneta_http_response_destroy(list_response);
   pgmoneta_http_response_destroy(delete_response);
   pgmoneta_deque_destroy(objects);
   free(delete_xml);
   free(continuation_token);
   return 1;
}
static int
s3_build_signing_key(char* secret_access_key, char* short_date, char* region,
                     unsigned char** signing_key, int* signing_key_length)
{
   char* key = NULL;
   unsigned char* date_key_hmac = NULL;
   unsigned char* date_region_key_hmac = NULL;
   unsigned char* date_region_service_key_hmac = NULL;
   int hmac_length = 0;

   *signing_key = NULL;
   *signing_key_length = 0;

   key = pgmoneta_append(key, "AWS4");
   key = pgmoneta_append(key, secret_access_key);

   if (pgmoneta_generate_string_hmac_sha256_hash(key, strlen(key), short_date, SHORT_TIME_LENGTH - 1, &date_key_hmac, &hmac_length))
   {
      goto error;
   }

   if (pgmoneta_generate_string_hmac_sha256_hash((char*)date_key_hmac, hmac_length, region, strlen(region), &date_region_key_hmac, &hmac_length))
   {
      goto error;
   }

   if (pgmoneta_generate_string_hmac_sha256_hash((char*)date_region_key_hmac, hmac_length, "s3", strlen("s3"), &date_region_service_key_hmac, &hmac_length))
   {
      goto error;
   }

   if (pgmoneta_generate_string_hmac_sha256_hash((char*)date_region_service_key_hmac, hmac_length, "aws4_request", strlen("aws4_request"), signing_key, signing_key_length))
   {
      goto error;
   }

   free(key);
   free(date_key_hmac);
   free(date_region_key_hmac);
   free(date_region_service_key_hmac);

   return 0;

error:

   free(key);
   free(date_key_hmac);
   free(date_region_key_hmac);
   free(date_region_service_key_hmac);

   return 1;
}

static int
s3_sign_request(char* method, char* canonical_uri, char* query_string,
                struct deque* headers, char* payload_hash,
                char* access_key_id, char* secret_access_key, char* region,
                char* short_date, char* long_date, char** auth_value)
{
   char* canonical_request = NULL;
   char* canonical_headers = NULL;
   char* signed_headers = NULL;
   char* canonical_request_sha256 = NULL;
   char* string_to_sign = NULL;
   unsigned char* signing_key = NULL;
   unsigned char* signature_hmac = NULL;
   unsigned char* signature_hex = NULL;
   int signing_key_length = 0;
   int hmac_length = 0;
   bool first = true;
   struct deque_iterator* iter = NULL;

   *auth_value = NULL;

   pgmoneta_deque_sort(headers, NULL);

   pgmoneta_deque_iterator_create(headers, &iter);
   while (pgmoneta_deque_iterator_next(iter))
   {
      canonical_headers = pgmoneta_append(canonical_headers, iter->tag);
      canonical_headers = pgmoneta_append(canonical_headers, ":");
      canonical_headers = pgmoneta_append(canonical_headers, (char*)iter->value->data);
      canonical_headers = pgmoneta_append(canonical_headers, "\n");

      if (!first)
      {
         signed_headers = pgmoneta_append(signed_headers, ";");
      }
      signed_headers = pgmoneta_append(signed_headers, iter->tag);
      first = false;
   }
   pgmoneta_deque_iterator_destroy(iter);

   /* Build canonical request */
   canonical_request = pgmoneta_append(canonical_request, method);
   canonical_request = pgmoneta_append(canonical_request, "\n");
   canonical_request = pgmoneta_append(canonical_request, canonical_uri);
   canonical_request = pgmoneta_append(canonical_request, "\n");
   canonical_request = pgmoneta_append(canonical_request, query_string != NULL ? query_string : "");
   canonical_request = pgmoneta_append(canonical_request, "\n");
   canonical_request = pgmoneta_append(canonical_request, canonical_headers);
   canonical_request = pgmoneta_append(canonical_request, "\n");
   canonical_request = pgmoneta_append(canonical_request, signed_headers);
   canonical_request = pgmoneta_append(canonical_request, "\n");
   canonical_request = pgmoneta_append(canonical_request, payload_hash);

   pgmoneta_generate_string_sha256_hash(canonical_request, &canonical_request_sha256);

   /* Build string to sign */
   string_to_sign = pgmoneta_append(string_to_sign, "AWS4-HMAC-SHA256\n");
   string_to_sign = pgmoneta_append(string_to_sign, long_date);
   string_to_sign = pgmoneta_append(string_to_sign, "\n");
   string_to_sign = pgmoneta_append(string_to_sign, short_date);
   string_to_sign = pgmoneta_append(string_to_sign, "/");
   string_to_sign = pgmoneta_append(string_to_sign, region);
   string_to_sign = pgmoneta_append(string_to_sign, "/s3/aws4_request\n");
   string_to_sign = pgmoneta_append(string_to_sign, canonical_request_sha256);

   /* Derive signing key and compute signature */
   if (s3_build_signing_key(secret_access_key, short_date, region, &signing_key, &signing_key_length))
   {
      goto error;
   }

   if (pgmoneta_generate_string_hmac_sha256_hash((char*)signing_key, signing_key_length, string_to_sign, strlen(string_to_sign), &signature_hmac, &hmac_length))
   {
      goto error;
   }

   pgmoneta_convert_base32_to_hex(signature_hmac, hmac_length, &signature_hex);

   /* Build authorization header */
   *auth_value = pgmoneta_append(*auth_value, "AWS4-HMAC-SHA256 Credential=");
   *auth_value = pgmoneta_append(*auth_value, access_key_id);
   *auth_value = pgmoneta_append(*auth_value, "/");
   *auth_value = pgmoneta_append(*auth_value, short_date);
   *auth_value = pgmoneta_append(*auth_value, "/");
   *auth_value = pgmoneta_append(*auth_value, region);
   *auth_value = pgmoneta_append(*auth_value, "/s3/aws4_request,SignedHeaders=");
   *auth_value = pgmoneta_append(*auth_value, signed_headers);
   *auth_value = pgmoneta_append(*auth_value, ",Signature=");
   *auth_value = pgmoneta_append(*auth_value, (char*)signature_hex);

   free(canonical_request);
   free(canonical_headers);
   free(signed_headers);
   free(canonical_request_sha256);
   free(string_to_sign);
   free(signing_key);
   free(signature_hmac);
   free(signature_hex);

   return 0;

error:

   free(canonical_request);
   free(canonical_headers);
   free(signed_headers);
   free(canonical_request_sha256);
   free(string_to_sign);
   free(signing_key);
   free(signature_hmac);
   free(signature_hex);
   free(*auth_value);
   *auth_value = NULL;

   return 1;
}

static int
s3_apply_signed_headers(struct http_request* request, struct deque* headers, char* auth_value)
{
   struct deque_iterator* iter = NULL;

   if (pgmoneta_http_request_add_header(request, "Authorization", auth_value))
   {
      return 1;
   }

   pgmoneta_deque_iterator_create(headers, &iter);
   while (pgmoneta_deque_iterator_next(iter))
   {
      if (pgmoneta_http_request_add_header(request, iter->tag, (char*)iter->value->data))
      {
         pgmoneta_deque_iterator_destroy(iter);
         return 1;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);

   return 0;
}

static int
s3_send_list_request(char* relative_path, char* s3_root, int server, char* continuationToken, bool common_prefixes, struct http_response** response)
{
   char short_date[SHORT_TIME_LENGTH];
   char long_date[LONG_TIME_LENGTH];
   char* auth_value = NULL;
   char* s3_host = NULL;
   char* s3_path = NULL;
   char* request_path = NULL;
   char* query_string = NULL;
   char* body_hash = NULL;
   char* canonical_uri = NULL;
   struct deque* sign_headers = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;

   char* effective_endpoint = s3_get_effective_endpoint(server);
   char* effective_region = s3_get_effective_region(server);
   char* effective_access_key_id = s3_get_effective_access_key_id(server);
   char* effective_bucket = s3_get_effective_bucket(server);
   char* effective_secret_access_key = s3_get_effective_secret_access_key(server);
   int effective_port = s3_get_effective_port(server);
   bool effective_use_tls = s3_get_effective_use_tls(server);
   bool path_style = (strlen(effective_endpoint) > 0);

   s3_path = pgmoneta_append(s3_path, s3_root);
   if (strlen(relative_path) > 0)
   {
      if (!pgmoneta_ends_with(s3_root, "/"))
      {
         s3_path = pgmoneta_append(s3_path, "/");
      }
      s3_path = pgmoneta_append(s3_path, relative_path);
   }

   char* prefix = s3_path;
   if (path_style)
   {
      char* slash = strchr(s3_path, '/');
      if (slash)
      {
         prefix = slash + 1;
      }
   }

   memset(&short_date[0], 0, sizeof(short_date));
   memset(&long_date[0], 0, sizeof(long_date));

   if (pgmoneta_get_timestamp_ISO8601_format(short_date, long_date))
   {
      goto error;
   }

   if (pgmoneta_generate_string_sha256_hash("", &body_hash))
   {
      goto error;
   }

   s3_host = s3_get_host(server);

   // Build query string with parameters in lexicographic order
   // Required order: continuation-token, delimiter, list-type, prefix

   if (continuationToken != NULL)
   {
      char* encoded_token = s3_url_encode(continuationToken);
      query_string = pgmoneta_append(query_string, "continuation-token=");
      query_string = pgmoneta_append(query_string, encoded_token);
      free(encoded_token);
   }

   if (common_prefixes)
   {
      if (query_string != NULL)
      {
         query_string = pgmoneta_append(query_string, "&");
      }
      query_string = pgmoneta_append(query_string, "delimiter=%2F");
   }

   if (query_string != NULL)
      query_string = pgmoneta_append(query_string, "&");

   char* encoded_prefix = s3_url_encode(prefix);
   query_string = pgmoneta_append(query_string, "list-type=2&prefix=");
   query_string = pgmoneta_append(query_string, encoded_prefix);
   free(encoded_prefix);
   /* Build canonical URI */
   canonical_uri = pgmoneta_append(canonical_uri, "/");
   if (path_style)
   {
      canonical_uri = pgmoneta_append(canonical_uri, effective_bucket);
   }

   /* Build headers deque for signing */
   if (pgmoneta_deque_create(false, &sign_headers))
   {
      goto error;
   }
   pgmoneta_deque_add(sign_headers, "host", (uintptr_t)s3_host, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-content-sha256", (uintptr_t)body_hash, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-date", (uintptr_t)long_date, ValueStringRef);

   if (s3_sign_request("GET", canonical_uri, query_string,
                       sign_headers, body_hash,
                       effective_access_key_id, effective_secret_access_key, effective_region,
                       short_date, long_date, &auth_value))
   {
      goto error;
   }

   /* Build connection */
   int s3_port;

   if (effective_port != 0)
   {
      s3_port = effective_port;
   }
   else
   {
      s3_port = effective_use_tls ? 443 : 80;
   }

   bool use_tls = effective_use_tls;
   if (s3_port == 443)
   {
      use_tls = true;
   }

   if (pgmoneta_http_create(s3_host, s3_port, use_tls, &connection))
   {
      goto error;
   }

   if (path_style)
   {
      request_path = pgmoneta_append(request_path, "/");
      request_path = pgmoneta_append(request_path, effective_bucket);
      request_path = pgmoneta_append(request_path, "?");
   }
   else
   {
      request_path = pgmoneta_append(request_path, "/?");
   }
   request_path = pgmoneta_append(request_path, query_string);

   if (pgmoneta_http_request_create(PGMONETA_HTTP_GET, request_path, &request))
   {
      goto error;
   }

   if (s3_apply_signed_headers(request, sign_headers, auth_value))
   {
      goto error;
   }

   if (pgmoneta_http_invoke(connection, request, response))
   {
      goto error;
   }

   if ((*response)->status_code >= 200 && (*response)->status_code < 300)
   {
      pgmoneta_log_info("Successfully listed files to URL: https://%s/%s", s3_host, s3_path);
   }
   else
   {
      pgmoneta_log_error("S3 listed failed with status code: %d. Failed to list files to S3 path: %s",
                         (*response)->status_code, s3_path);
      goto error;
   }

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(auth_value);
   free(query_string);
   free(body_hash);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_destroy(connection);

   return 0;

error:

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(auth_value);
   free(query_string);
   free(body_hash);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);

   if (connection != NULL)
   {
      pgmoneta_http_destroy(connection);
   }

   if (request != NULL)
   {
      pgmoneta_http_request_destroy(request);
   }

   return 1;
}

static int
s3_send_delete_request(char* relative_path, char* s3_root, int server, char* xml_body, struct http_response** response)
{
   char short_date[SHORT_TIME_LENGTH];
   char long_date[LONG_TIME_LENGTH];
   char* auth_value = NULL;
   char* s3_host = NULL;
   char* s3_path = NULL;
   char* request_path = NULL;
   char* query_string = NULL;
   char* body_hash = NULL;
   char* body_md5 = NULL;
   char* canonical_uri = NULL;
   struct deque* sign_headers = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;

   char* effective_endpoint = s3_get_effective_endpoint(server);
   char* effective_region = s3_get_effective_region(server);
   char* effective_access_key_id = s3_get_effective_access_key_id(server);
   char* effective_secret_access_key = s3_get_effective_secret_access_key(server);
   char* effective_bucket = s3_get_effective_bucket(server);
   int effective_port = s3_get_effective_port(server);
   bool effective_use_tls = s3_get_effective_use_tls(server);
   bool path_style = (strlen(effective_endpoint) > 0);

   s3_path = pgmoneta_append(s3_path, s3_root);
   if (strlen(relative_path) > 0)
   {
      if (!pgmoneta_ends_with(s3_root, "/"))
      {
         s3_path = pgmoneta_append(s3_path, "/");
      }
      s3_path = pgmoneta_append(s3_path, relative_path);
   }

   memset(&short_date[0], 0, sizeof(short_date));
   memset(&long_date[0], 0, sizeof(long_date));

   if (pgmoneta_get_timestamp_ISO8601_format(short_date, long_date))
   {
      goto error;
   }

   if (xml_body == NULL || strlen(xml_body) == 0)
   {
      pgmoneta_log_error("S3 delete request requires a non-empty XML body");
      goto error;
   }

   query_string = pgmoneta_append(query_string, "delete=");

   if (pgmoneta_generate_string_sha256_hash(xml_body, &body_hash))
   {
      goto error;
   }

   s3_host = s3_get_host(server);

   /* Build canonical URI */
   canonical_uri = pgmoneta_append(canonical_uri, "/");
   if (path_style)
   {
      canonical_uri = pgmoneta_append(canonical_uri, effective_bucket);
   }

   /* Build headers deque for signing */
   if (pgmoneta_deque_create(false, &sign_headers))
   {
      goto error;
   }
   pgmoneta_deque_add(sign_headers, "host", (uintptr_t)s3_host, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-content-sha256", (uintptr_t)body_hash, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-date", (uintptr_t)long_date, ValueStringRef);

   if (s3_sign_request("POST", canonical_uri, query_string,
                       sign_headers, body_hash,
                       effective_access_key_id, effective_secret_access_key, effective_region,
                       short_date, long_date, &auth_value))
   {
      goto error;
   }

   /* Build connection */
   int s3_port;

   if (effective_port != 0)
   {
      s3_port = effective_port;
   }
   else
   {
      s3_port = effective_use_tls ? 443 : 80;
   }

   bool use_tls = effective_use_tls;
   if (s3_port == 443)
   {
      use_tls = true;
   }

   if (pgmoneta_http_create(s3_host, s3_port, use_tls, &connection))
   {
      goto error;
   }

   if (path_style)
   {
      request_path = pgmoneta_append(request_path, "/");
      request_path = pgmoneta_append(request_path, effective_bucket);
      request_path = pgmoneta_append(request_path, "?");
   }
   else
   {
      request_path = pgmoneta_append(request_path, "/?");
   }
   request_path = pgmoneta_append(request_path, query_string);

   if (pgmoneta_http_request_create(PGMONETA_HTTP_POST, request_path, &request))
   {
      goto error;
   }

   if (s3_apply_signed_headers(request, sign_headers, auth_value))
   {
      goto error;
   }

   if (pgmoneta_http_request_add_header(request, "Content-Type", "application/xml"))
   {
      goto error;
   }

   /* DeleteObjects requires Content-MD5 (or a checksum header); S3 answers
    * 400 without it. */
   if (s3_content_md5(xml_body, strlen(xml_body), &body_md5) ||
       pgmoneta_http_request_add_header(request, "Content-MD5", body_md5))
   {
      goto error;
   }

   if (pgmoneta_http_set_data(request, xml_body, strlen(xml_body)))
   {
      goto error;
   }

   if (pgmoneta_http_invoke(connection, request, response))
   {
      goto error;
   }

   if ((*response)->status_code >= 200 && (*response)->status_code < 300)
   {
      bool has_fatal_error = false;

      if (xml_parse_s3_delete_result((*response)->payload.data, &has_fatal_error))
      {
         goto error;
      }

      if (has_fatal_error)
      {
         pgmoneta_log_error("S3 delete response contains object-level errors for path: %s", s3_path);
         goto error;
      }

      pgmoneta_log_info("Successfully deleted files from URL: https://%s/%s", s3_host, s3_path);
   }
   else
   {
      pgmoneta_log_error("S3 delete failed with status code: %d. Failed to delete files from S3 path: %s",
                         (*response)->status_code, s3_path);
      goto error;
   }

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(body_hash);
   free(body_md5);
   free(auth_value);
   free(query_string);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_destroy(connection);

   return 0;

error:

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(body_hash);
   free(body_md5);
   free(auth_value);
   free(query_string);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);

   if (connection != NULL)
   {
      pgmoneta_http_destroy(connection);
   }

   if (request != NULL)
   {
      pgmoneta_http_request_destroy(request);
   }

   return 1;
}
static int
s3_send_get_request(char* relative_path, char* s3_root, int server,
                    long range_start, long range_end,
                    struct http_response** response)
{
   char short_date[SHORT_TIME_LENGTH];
   char long_date[LONG_TIME_LENGTH];
   char* auth_value = NULL;
   char* s3_host = NULL;
   char* s3_path = NULL;
   char* request_path = NULL;
   char* body_hash = NULL;
   char* canonical_uri = NULL;
   struct deque* sign_headers = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;

   char* effective_region = s3_get_effective_region(server);
   char* effective_access_key_id = s3_get_effective_access_key_id(server);
   char* effective_secret_access_key = s3_get_effective_secret_access_key(server);
   int effective_port = s3_get_effective_port(server);
   bool effective_use_tls = s3_get_effective_use_tls(server);

   s3_path = pgmoneta_append(s3_path, s3_root);
   if (relative_path != NULL && strlen(relative_path) > 0)
   {
      if (!pgmoneta_ends_with(s3_root, "/"))
      {
         s3_path = pgmoneta_append(s3_path, "/");
      }
      s3_path = pgmoneta_append(s3_path, relative_path);
   }

   memset(&short_date[0], 0, sizeof(short_date));
   memset(&long_date[0], 0, sizeof(long_date));

   if (pgmoneta_get_timestamp_ISO8601_format(short_date, long_date))
   {
      goto error;
   }

   s3_host = s3_get_host(server);

   if (pgmoneta_generate_string_sha256_hash("", &body_hash))
   {
      goto error;
   }

   /* Build canonical URI */
   canonical_uri = pgmoneta_append(canonical_uri, "/");
   canonical_uri = pgmoneta_append(canonical_uri, s3_path);

   /* Build headers deque for signing */
   if (pgmoneta_deque_create(false, &sign_headers))
   {
      goto error;
   }
   pgmoneta_deque_add(sign_headers, "host", (uintptr_t)s3_host, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-content-sha256", (uintptr_t)body_hash, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-date", (uintptr_t)long_date, ValueStringRef);
   if (range_start >= 0 && range_end > range_start)
   {
      char range_buf[128];
      pgmoneta_snprintf(range_buf, sizeof(range_buf), "bytes=%ld-%ld", range_start, range_end);
      pgmoneta_deque_add(sign_headers, "range", (uintptr_t)range_buf, ValueString);
   }

   if (s3_sign_request("GET", canonical_uri, NULL,
                       sign_headers, body_hash,
                       effective_access_key_id, effective_secret_access_key, effective_region,
                       short_date, long_date, &auth_value))
   {
      goto error;
   }

   int s3_port;
   if (effective_port != 0)
   {
      s3_port = effective_port;
   }
   else
   {
      s3_port = effective_use_tls ? 443 : 80;
   }

   bool use_tls = effective_use_tls;
   if (s3_port == 443)
   {
      use_tls = true;
   }

   if (pgmoneta_http_create(s3_host, s3_port, use_tls, &connection))
   {
      goto error;
   }

   request_path = pgmoneta_append(request_path, "/");
   request_path = pgmoneta_append(request_path, s3_path);

   if (pgmoneta_http_request_create(PGMONETA_HTTP_GET, request_path, &request))
   {
      goto error;
   }

   if (s3_apply_signed_headers(request, sign_headers, auth_value))
   {
      goto error;
   }

   if (pgmoneta_http_invoke(connection, request, response))
   {
      goto error;
   }

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(body_hash);
   free(auth_value);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_destroy(connection);

   return 0;

error:

   free(s3_host);
   free(request_path);
   free(s3_path);
   free(body_hash);
   free(auth_value);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);

   if (connection != NULL)
   {
      pgmoneta_http_destroy(connection);
   }

   if (request != NULL)
   {
      pgmoneta_http_request_destroy(request);
   }

   return 1;
}

static int
s3_send_upload_request(char* local_root, char* s3_root, char* relative_path, char* file_sha512, int server)
{
   char short_date[SHORT_TIME_LENGTH];
   char long_date[LONG_TIME_LENGTH];
   char* auth_value = NULL;
   char* s3_host = NULL;
   char* s3_path = NULL;
   char* local_path = NULL;
   char* request_path = NULL;
   char* file_sha256 = NULL;
   char content_length[32];
   struct stat file_info;
   char* canonical_uri = NULL;
   struct deque* sign_headers = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   struct s3_upload_file_context upload_ctx = {0};

   char* effective_endpoint = s3_get_effective_endpoint(server);
   char* effective_region = s3_get_effective_region(server);
   char* effective_access_key_id = s3_get_effective_access_key_id(server);
   char* effective_secret_access_key = s3_get_effective_secret_access_key(server);
   int effective_port = s3_get_effective_port(server);
   bool effective_use_tls = s3_get_effective_use_tls(server);
   char* effective_storage_class = s3_get_effective_storage_class(server);

   bool use_storage_class = strlen(effective_storage_class) > 0 && strlen(effective_endpoint) == 0;

   local_path = pgmoneta_append(local_path, local_root);
   if (strlen(relative_path) > 0)
   {
      if (!pgmoneta_ends_with(local_root, "/"))
      {
         local_path = pgmoneta_append(local_path, "/");
      }
      local_path = pgmoneta_append(local_path, relative_path);
   }

   s3_path = pgmoneta_append(s3_path, s3_root);
   if (strlen(relative_path) > 0)
   {
      if (!pgmoneta_ends_with(s3_root, "/"))
      {
         s3_path = pgmoneta_append(s3_path, "/");
      }
      s3_path = pgmoneta_append(s3_path, relative_path);
   }

   memset(&short_date[0], 0, sizeof(short_date));
   memset(&long_date[0], 0, sizeof(long_date));

   if (pgmoneta_get_timestamp_ISO8601_format(short_date, long_date))
   {
      goto error;
   }

   s3_host = s3_get_host(server);

   pgmoneta_create_sha256_file(local_path, &file_sha256);

   /* Build canonical URI */
   canonical_uri = pgmoneta_append(canonical_uri, "/");
   canonical_uri = pgmoneta_append(canonical_uri, s3_path);

   /* Build headers deque for signing */
   if (pgmoneta_deque_create(false, &sign_headers))
   {
      goto error;
   }
   pgmoneta_deque_add(sign_headers, "host", (uintptr_t)s3_host, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-content-sha256", (uintptr_t)file_sha256, ValueStringRef);
   pgmoneta_deque_add(sign_headers, "x-amz-date", (uintptr_t)long_date, ValueStringRef);

   if (file_sha512 != NULL && strlen(file_sha512) == 128)
   {
      pgmoneta_deque_add(sign_headers, "x-amz-meta-sha512", (uintptr_t)file_sha512, ValueStringRef);
   }

   if (use_storage_class)
   {
      pgmoneta_deque_add(sign_headers, "x-amz-storage-class", (uintptr_t)effective_storage_class, ValueStringRef);
   }

   if (s3_sign_request("PUT", canonical_uri, NULL,
                       sign_headers, file_sha256,
                       effective_access_key_id, effective_secret_access_key, effective_region,
                       short_date, long_date, &auth_value))
   {
      goto error;
   }
   if (stat(local_path, &file_info) != 0)
   {
      pgmoneta_log_error("s3 upload: local file stat failed");
      goto error;
   }
   if (pgmoneta_vfile_create_local(local_path, "rb", &upload_ctx.file))
   {
      pgmoneta_log_error("S3 upload: failed to open local file %s", local_path);
      goto error;
   }
   upload_ctx.path = local_path;

   int s3_port;

   if (effective_port != 0)
   {
      s3_port = effective_port;
   }
   else
   {
      s3_port = effective_use_tls ? 443 : 80;
   }

   bool use_tls = effective_use_tls;
   if (s3_port == 443)
   {
      use_tls = true;
   }

   if (pgmoneta_http_create(s3_host, s3_port, use_tls, &connection))
   {
      goto error;
   }

   request_path = pgmoneta_append(request_path, "/");
   request_path = pgmoneta_append(request_path, s3_path);

   if (pgmoneta_http_request_create(PGMONETA_HTTP_PUT, request_path, &request))
   {
      goto error;
   }

   if (s3_apply_signed_headers(request, sign_headers, auth_value))
   {
      goto error;
   }

   if (pgmoneta_http_request_add_header(request, "Content-Type", "application/octet-stream"))
   {
      goto error;
   }
   // manually set the content length
   pgmoneta_snprintf(content_length, sizeof(content_length), "%ld", file_info.st_size);
   if (pgmoneta_http_request_add_header(request, "Content-Length", content_length))
   {
      pgmoneta_log_error("Failed to set content length");
      goto error;
   }
   request->read_cb = s3_upload_read_cb;
   request->read_userdata = &upload_ctx;

   if (pgmoneta_http_invoke(connection, request, &response))
   {
      goto error;
   }

   if (response->status_code >= 200 && response->status_code < 300)
   {
      pgmoneta_log_info("Successfully uploaded file to URL: https://%s/%s", s3_host, s3_path);
   }
   else
   {
      pgmoneta_log_error("S3 upload failed with status code: %d. Failed to upload: %s to S3 path: %s",
                         response->status_code, local_path, s3_path);
      goto error;
   }

   free(s3_host);
   free(request_path);
   free(file_sha256);
   free(local_path);
   free(s3_path);
   free(auth_value);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   pgmoneta_vfile_destroy(upload_ctx.file);
   upload_ctx.file = NULL;

   return 0;

error:

   free(s3_host);
   free(request_path);
   free(local_path);
   free(s3_path);
   free(file_sha256);
   free(auth_value);
   free(canonical_uri);
   pgmoneta_deque_destroy(sign_headers);

   if (connection != NULL)
   {
      pgmoneta_http_destroy(connection);
   }

   if (request != NULL)
   {
      pgmoneta_http_request_destroy(request);
   }

   if (response != NULL)
   {
      pgmoneta_http_response_destroy(response);
   }

   pgmoneta_vfile_destroy(upload_ctx.file);
   upload_ctx.file = NULL;

   return 1;
}

static char*
s3_get_host(int server)
{
   char* host = NULL;
   char* endpoint = NULL;
   char* effective_endpoint;
   char* effective_bucket;
   char* effective_region;

   effective_endpoint = s3_get_effective_endpoint(server);
   effective_bucket = s3_get_effective_bucket(server);
   effective_region = s3_get_effective_region(server);

   if (strlen(effective_endpoint) > 0)
   {
      endpoint = effective_endpoint;
      if (!strncmp(endpoint, "http://", 7))
      {
         endpoint += 7;
      }
      else if (!strncmp(endpoint, "https://", 8))
      {
         endpoint += 8;
      }
      host = pgmoneta_append(host, endpoint);
      return host;
   }

   host = pgmoneta_append(host, effective_bucket);
   host = pgmoneta_append(host, ".s3.");
   host = pgmoneta_append(host, effective_region);
   host = pgmoneta_append(host, ".amazonaws.com");

   return host;
}

static char*
s3_get_server_subpath(int server, const char* subdir, char* identifier)
{
   char* d = NULL;
   struct main_configuration* config;
   char* effective_endpoint;
   char* effective_bucket;
   char* effective_base_dir;

   config = (struct main_configuration*)shmem;

   effective_endpoint = s3_get_effective_endpoint(server);
   effective_bucket = s3_get_effective_bucket(server);
   effective_base_dir = s3_get_effective_base_dir(server);

   if (strlen(effective_endpoint) > 0)
   {
      d = pgmoneta_append(d, effective_bucket);
      d = pgmoneta_append(d, "/");
   }

   if (strlen(effective_base_dir) > 0)
   {
      d = pgmoneta_append(d, effective_base_dir);
      if (!pgmoneta_ends_with(effective_base_dir, "/"))
      {
         d = pgmoneta_append(d, "/");
      }
   }

   d = pgmoneta_append(d, config->common.servers[server].name);
   d = pgmoneta_append(d, subdir);
   if (identifier != NULL)
   {
      d = pgmoneta_append(d, identifier);
   }
   return d;
}

static char*
s3_get_basepath(int server, char* identifier)
{
   return s3_get_server_subpath(server, "/backup/", identifier);
}

static char*
s3_get_wal_basepath(int server)
{
   return s3_get_server_subpath(server, "/wal", NULL);
}

static char*
s3_get_wal_object_key(int server, char* filename)
{
   char* key = NULL;
   char* effective_base_dir;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;
   effective_base_dir = s3_get_effective_base_dir(server);

   if (effective_base_dir != NULL && strlen(effective_base_dir) > 0)
   {
      key = pgmoneta_append(key, effective_base_dir);
      if (!pgmoneta_ends_with(effective_base_dir, "/"))
      {
         key = pgmoneta_append(key, "/");
      }
   }

   key = pgmoneta_append(key, config->common.servers[server].name);
   key = pgmoneta_append(key, "/wal/");
   key = pgmoneta_append(key, filename);

   return key;
}

static char*
s3_url_encode(char* str)
{
   char* encoded = NULL;
   char hex[4];
   if (str == NULL)
      return NULL;
   for (int i = 0; str[i] != '\0'; i++)
   {
      unsigned char c = (unsigned char)str[i];
      if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
      {
         char ch[2] = {c, '\0'};
         encoded = pgmoneta_append(encoded, ch);
      }
      else
      {
         pgmoneta_snprintf(hex, sizeof(hex), "%%%02X", c);
         encoded = pgmoneta_append(encoded, hex);
      }
   }
   return encoded;
}

static int
xml_extract_tag(char* xml, char* tag, struct deque** values)
{
   char open_tag[1024];
   char close_tag[1024];
   char* ptr = xml;

   if (xml == NULL || tag == NULL || values == NULL)
   {
      return 1;
   }

   if (*values == NULL)
   {
      if (pgmoneta_deque_create(false, values))
      {
         return 1;
      }
   }

   pgmoneta_snprintf(open_tag, sizeof(open_tag), "<%s>", tag);
   pgmoneta_snprintf(close_tag, sizeof(close_tag), "</%s>", tag);

   while ((ptr = strstr(ptr, open_tag)) != NULL)
   {
      ptr += strlen(open_tag);
      char* end = strstr(ptr, close_tag);
      if (end != NULL)
      {
         int len = end - ptr;
         char* val = malloc(len + 1);
         if (val == NULL)
         {
            return 1;
         }
         memcpy(val, ptr, len);
         val[len] = '\0';
         pgmoneta_deque_add(*values, NULL, (uintptr_t)val, ValueString);
         ptr = end + strlen(close_tag);
         free(val);
      }
      else
      {
         break;
      }
   }

   return 0;
}

static int
xml_parse_s3_list(char* xml, struct deque** keys)
{
   return xml_extract_tag(xml, "Key", keys);
}

static int
xml_parse_s3_common_prefixes(char* xml, struct deque** prefixes)
{
   struct deque* common_prefix_blocks = NULL;
   struct deque_iterator* iter = NULL;
   if (xml_extract_tag(xml, "CommonPrefixes", &common_prefix_blocks))
   {
      goto error;
   }
   if (common_prefix_blocks == NULL)
   {
      return 0;
   }

   pgmoneta_deque_iterator_create(common_prefix_blocks, &iter);

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* block = (char*)pgmoneta_value_data(iter->value);
      struct deque* prefix_values = NULL;
      if (xml_extract_tag(block, "Prefix", &prefix_values))
      {
         pgmoneta_deque_destroy(prefix_values);
         goto error;
      }
      if (prefix_values != NULL && pgmoneta_deque_size(prefix_values) > 0)
      {
         char* prefix = (char*)pgmoneta_deque_peek(prefix_values, NULL);
         if (*prefixes == NULL)
         {
            pgmoneta_deque_create(false, prefixes);
         }
         pgmoneta_deque_add(*prefixes, NULL, (uintptr_t)prefix, ValueString);
      }
      pgmoneta_deque_destroy(prefix_values);
   }
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(common_prefix_blocks);
   return 0;

error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(common_prefix_blocks);
   return 1;
}

static int
xml_parse_s3_list_truncated(char* xml, bool* is_truncated, char** continuation_token)
{
   struct deque* trunc_values = NULL;
   struct deque* token_values = NULL;

   if (xml == NULL || is_truncated == NULL || continuation_token == NULL)
   {
      return 1;
   }

   *is_truncated = false;
   *continuation_token = NULL;

   if (xml_extract_tag(xml, "IsTruncated", &trunc_values) == 0 && trunc_values != NULL && pgmoneta_deque_size(trunc_values) > 0)
   {
      char* val = (char*)pgmoneta_deque_peek(trunc_values, NULL);
      if (val != NULL && pgmoneta_compare_string(val, "true"))
      {
         *is_truncated = true;
      }
   }

   if (xml_extract_tag(xml, "NextContinuationToken", &token_values) == 0 && token_values != NULL && pgmoneta_deque_size(token_values) > 0)
   {
      char* val = (char*)pgmoneta_deque_peek(token_values, NULL);
      if (val != NULL)
      {
         pgmoneta_copy_string(val, continuation_token);
      }
   }

   if (trunc_values != NULL)
   {
      pgmoneta_deque_destroy(trunc_values);
   }
   if (token_values != NULL)
   {
      pgmoneta_deque_destroy(token_values);
   }

   return 0;
}

static int
xml_parse_s3_delete_result(char* xml, bool* has_fatal_error)
{
   char* cursor = NULL;

   if (xml == NULL || has_fatal_error == NULL)
   {
      return 1;
   }

   *has_fatal_error = false;
   cursor = xml;

   while ((cursor = strstr(cursor, "<Error>")) != NULL)
   {
      char* end = strstr(cursor, "</Error>");
      char* error_block = NULL;
      struct deque* key_values = NULL;
      struct deque* code_values = NULL;
      struct deque* message_values = NULL;
      char* key = NULL;
      char* code = NULL;
      char* message = NULL;
      size_t block_len = 0;

      if (end == NULL)
      {
         return 1;
      }

      end += strlen("</Error>");
      block_len = (size_t)(end - cursor);

      error_block = (char*)malloc(block_len + 1);
      if (error_block == NULL)
      {
         return 1;
      }
      memcpy(error_block, cursor, block_len);
      error_block[block_len] = '\0';

      if (xml_extract_tag(error_block, "Key", &key_values))
      {
         free(error_block);
         return 1;
      }
      if (xml_extract_tag(error_block, "Code", &code_values))
      {
         pgmoneta_deque_destroy(key_values);
         free(error_block);
         return 1;
      }
      if (xml_extract_tag(error_block, "Message", &message_values))
      {
         pgmoneta_deque_destroy(key_values);
         pgmoneta_deque_destroy(code_values);
         free(error_block);
         return 1;
      }

      key = key_values != NULL && pgmoneta_deque_size(key_values) > 0 ? (char*)pgmoneta_deque_peek(key_values, NULL) : "unknown";
      code = code_values != NULL && pgmoneta_deque_size(code_values) > 0 ? (char*)pgmoneta_deque_peek(code_values, NULL) : "unknown";
      message = message_values != NULL && pgmoneta_deque_size(message_values) > 0 ? (char*)pgmoneta_deque_peek(message_values, NULL) : "unknown";

      pgmoneta_log_warn("S3 delete object error: key=%s code=%s message=%s", key, code, message);

      if (strcmp(code, "NoSuchKey"))
      {
         *has_fatal_error = true;
      }

      pgmoneta_deque_destroy(key_values);
      pgmoneta_deque_destroy(code_values);
      pgmoneta_deque_destroy(message_values);
      free(error_block);

      cursor = end;
   }

   return 0;
}

static int
xml_s3_build_delete_key(char** xml, char* key)
{
   const char* open_tag = "<Object><Key>";
   const char* close_tag = "</Key></Object>";

   if (xml == NULL || key == NULL)
   {
      return 1;
   }

   *xml = pgmoneta_append(*xml, open_tag);
   *xml = pgmoneta_append(*xml, key);
   *xml = pgmoneta_append(*xml, close_tag);

   return 0;
}

static int
xml_s3_build_delete_list(char** xml, struct deque* keys, size_t max_keys)
{
   if (xml == NULL || keys == NULL || max_keys == 0)
   {
      goto error;
   }

   const char* quiet_tag = "<Quiet>true</Quiet>";
   const char* header_tag = "<Delete xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
   *xml = pgmoneta_append(*xml, header_tag);
   *xml = pgmoneta_append(*xml, quiet_tag);

   while (max_keys > 0 && pgmoneta_deque_size(keys) > 0)
   {
      char* key = (char*)pgmoneta_deque_poll(keys, NULL);
      if (key == NULL)
      {
         goto error;
      }

      if (xml_s3_build_delete_key(xml, key))
      {
         free(key);
         goto error;
      }

      free(key);
      max_keys--;
   }

   *xml = pgmoneta_append(*xml, "</Delete>");
   return 0;

error:
   return 1;
}
static char*
s3_label_from_common_prefix(char* prefix)
{
   char* copy = NULL;
   char* slash = NULL;
   size_t len = 0;

   if (prefix == NULL || strlen(prefix) == 0)
   {
      return NULL;
   }

   copy = pgmoneta_append(copy, prefix);
   if (copy == NULL)
   {
      return NULL;
   }

   len = strlen(copy);
   while (len > 0 && copy[len - 1] == '/')
   {
      copy[len - 1] = '\0';
      len--;
   }

   if (len == 0)
   {
      free(copy);
      return NULL;
   }

   slash = strrchr(copy, '/');
   if (slash != NULL)
   {
      char* label = NULL;

      if (*(slash + 1) != '\0')
      {
         label = pgmoneta_append(label, slash + 1);
      }

      free(copy);
      return label;
   }

   return copy;
}

int
s3_upload(int server, char* label, int compression, int encryption)
{
   char* local_root = NULL;
   char* s3_root = NULL;
   int rc;

   local_root = pgmoneta_get_server_backup_identifier(server, label);
   s3_root = s3_get_basepath(server, label);

   rc = s3_upload_files(local_root, s3_root, server, compression, encryption);

   free(local_root);
   free(s3_root);
   return rc;
}

int
pgmoneta_s3_cleanup(int server, char* label)
{
   char* s3_root = NULL;
   int rc;

   s3_root = s3_get_basepath(server, label);
   rc = s3_delete_all_objects("", s3_root, server, NULL);
   free(s3_root);
   return rc;
}

int
s3_download(int server, char* label, char* local_root)
{
   char* s3_root = NULL;
   int rc;

   s3_root = s3_get_basepath(server, label);

   rc = pgmoneta_object_download(&s3_ops, s3_root, server, label, local_root);

   free(s3_root);
   return rc;
}

int
s3_download_file(int server, char* label, char* relative_path, char* local_path)
{
   char* s3_root = NULL;
   int rc = 1;

   if (label == NULL || relative_path == NULL || local_path == NULL)
   {
      return 1;
   }

   s3_root = s3_get_basepath(server, label);
   if (s3_root == NULL)
   {
      return 1;
   }

   rc = pgmoneta_object_download_file(&s3_ops, s3_root, server, relative_path, local_path);

   free(s3_root);
   return rc;
}

static int
s3_content_md5(char* body, size_t length, char** md5)
{
   unsigned char digest[EVP_MAX_MD_SIZE];
   unsigned int digest_length = 0;
   size_t encoded_length = 0;

   *md5 = NULL;

   if (!EVP_Digest(body, length, digest, &digest_length, EVP_md5(), NULL))
   {
      pgmoneta_log_error("S3: could not compute the Content-MD5 of the request body");
      return 1;
   }

   return pgmoneta_base64_encode(digest, digest_length, md5, &encoded_length);
}

int
pgmoneta_s3_wal_ship(int server, char* wal_dir, char* filename, bool partial)
{
   char* s3_root = NULL;
   char* remote_name = NULL;
   int rc = 1;

   if (wal_dir == NULL || filename == NULL || strlen(filename) == 0)
   {
      return 1;
   }

   s3_root = s3_get_wal_basepath(server);
   if (s3_root == NULL)
   {
      goto done;
   }

   remote_name = pgmoneta_append(remote_name, filename);
   if (partial && !pgmoneta_ends_with(remote_name, ".partial"))
   {
      remote_name = pgmoneta_append(remote_name, ".partial");
   }
   if (remote_name == NULL)
   {
      goto done;
   }

   rc = s3_send_upload_request(wal_dir, s3_root, remote_name, NULL, server);

done:
   free(s3_root);
   free(remote_name);
   return rc;
}

int
pgmoneta_s3_wal_delete_partial(int server, char* filename)
{
   char* s3_root = NULL;
   char* partial_name = NULL;
   char* key = NULL;
   char* delete_xml = NULL;
   struct deque* keys = NULL;
   struct http_response* delete_response = NULL;
   int rc = 1;

   if (filename == NULL || strlen(filename) == 0)
   {
      return 1;
   }

   s3_root = s3_get_wal_basepath(server);
   partial_name = pgmoneta_format_and_append(NULL, "%s.partial", filename);
   if (s3_root == NULL || partial_name == NULL)
   {
      goto done;
   }

   key = s3_get_wal_object_key(server, partial_name);
   if (key == NULL || pgmoneta_deque_create(false, &keys))
   {
      goto done;
   }

   if (pgmoneta_deque_add(keys, NULL, (uintptr_t)key, ValueString))
   {
      goto done;
   }

   if (xml_s3_build_delete_list(&delete_xml, keys, 1))
   {
      goto done;
   }

   if (s3_send_delete_request("", s3_root, server, delete_xml, &delete_response))
   {
      goto done;
   }

   rc = 0;

done:
   pgmoneta_http_response_destroy(delete_response);
   pgmoneta_deque_destroy(keys);
   free(delete_xml);
   free(key);
   free(partial_name);
   free(s3_root);
   return rc;
}

int
pgmoneta_s3_wal_delete_older_than(int server, char* srv_wal)
{
   char* s3_root = NULL;
   char* prefix = NULL;
   char* delete_xml = NULL;
   struct deque* objects = NULL;
   struct deque* to_delete = NULL;
   struct deque_iterator* iter = NULL;
   struct http_response* delete_response = NULL;
   int rc = 1;

   s3_root = s3_get_wal_basepath(server);
   if (s3_root == NULL)
   {
      goto done;
   }

   prefix = pgmoneta_format_and_append(NULL, "%s/", s3_root);
   if (prefix == NULL)
   {
      goto done;
   }

   if (s3_list_objects("", prefix, server, false, &objects))
   {
      goto done;
   }

   if (objects == NULL || pgmoneta_deque_size(objects) == 0)
   {
      rc = 0;
      goto done;
   }

   if (pgmoneta_deque_create(false, &to_delete) || pgmoneta_deque_iterator_create(objects, &iter))
   {
      goto done;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* key = (char*)pgmoneta_value_data(iter->value);

      if (pgmoneta_wal_segment_is_older(key, srv_wal))
      {
         if (pgmoneta_deque_add(to_delete, NULL, (uintptr_t)key, ValueString))
         {
            goto done;
         }
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;
   pgmoneta_deque_destroy(objects);
   objects = NULL;

   while (pgmoneta_deque_size(to_delete) > 0)
   {
      size_t batch = pgmoneta_deque_size(to_delete);

      if (batch > 1000)
      {
         batch = 1000;
      }

      if (xml_s3_build_delete_list(&delete_xml, to_delete, batch))
      {
         goto done;
      }

      if (s3_send_delete_request("", s3_root, server, delete_xml, &delete_response))
      {
         goto done;
      }

      pgmoneta_http_response_destroy(delete_response);
      delete_response = NULL;
      free(delete_xml);
      delete_xml = NULL;
   }

   rc = 0;

done:
   pgmoneta_http_response_destroy(delete_response);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(objects);
   pgmoneta_deque_destroy(to_delete);
   free(delete_xml);
   free(prefix);
   free(s3_root);
   return rc;
}
