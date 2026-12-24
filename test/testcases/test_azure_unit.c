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
#include <art.h>
#include <configuration.h>
#include <deque.h>
#include <info.h>
#include <mctf.h>
#include <security.h>
#include <se_object.h>
#include <shmem.h>
#include <storage.h>
#include <tscommon.h>
#include <utils.h>
#include <value.h>
#include <workflow.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define MOCK_AZURE_ACCOUNT   "devstoreaccount1"
#define MOCK_AZURE_KEY       "Eby8vdM02xNOcqFlqUwJPLlmEtlCDXJ1OUzFT50uSRZ6IFsuFq2UVErCz4I6tq/K1SZFPTOtr/KBHBeksoGMGw=="
#define MOCK_AZURE_CONTAINER "pgmoneta-unit-container"
#define MOCK_BACKUP_LABEL    "20261206120000"

static bool shmem_allocated = false;
static atomic_int incremental_restore_unexpected_requests = 0;
static atomic_int incremental_restore_requests = 0;

static int
mock_incremental_object_get(int server __attribute__((unused)), char* root __attribute__((unused)),
                            char* relative_path, struct http_response** response)
{
   const char* info = "LABEL=" MOCK_BACKUP_LABEL "\n"
                      "STATUS=1\n"
                      "TYPE=1\n"
                      "COMPRESSION=0\n"
                      "ENCRYPTION=0\n";
   const char* payload = NULL;
   char sha[256];
   unsigned char digest[EVP_MAX_MD_SIZE];
   unsigned int digest_len = 0;
   size_t pos = 0;
   struct http_response* res = NULL;

   int status_code = 200;

   incremental_restore_requests++;

   if (strcmp(relative_path, "backup.info") == 0)
   {
      payload = info;
   }
   else if (strcmp(relative_path, "backup.sha512") == 0)
   {
      if (EVP_Digest(info, strlen(info), digest, &digest_len, EVP_sha512(), NULL) != 1 || digest_len != 64)
      {
         return 1;
      }
      for (unsigned int i = 0; i < digest_len; i++)
      {
         pos += (size_t)snprintf(sha + pos, sizeof(sha) - pos, "%02x", digest[i]);
      }
      snprintf(sha + pos, sizeof(sha) - pos, " *./backup.info\n");
      payload = sha;
   }
   else if (strcmp(relative_path, "backup.manifest") == 0)
   {
      payload = "PG_VERSION,0000000000000000000000000000000000000000000000000000000000000000\n";
   }
   else if (strcmp(relative_path, "data/PG_VERSION") == 0)
   {
      payload = "17\n";
   }
   else if (strcmp(relative_path, "data/backup_manifest") == 0)
   {
      status_code = 404;
      payload = "";
   }
   else
   {
      incremental_restore_unexpected_requests++;
      return 1;
   }

   if (*response != NULL)
   {
      (*response)->status_code = status_code;
      if ((*response)->write_cb != NULL && strlen(payload) > 0)
      {
         (*response)->write_cb((void*)payload, strlen(payload), (*response)->write_userdata);
      }
      return 0;
   }

   res = (struct http_response*)calloc(1, sizeof(struct http_response));
   if (res == NULL)
   {
      return 1;
   }
   res->status_code = status_code;
   res->payload.data_size = strlen(payload);
   if (res->payload.data_size > 0)
   {
      res->payload.data = malloc(res->payload.data_size);
      if (res->payload.data == NULL)
      {
         free(res);
         return 1;
      }
      memcpy(res->payload.data, payload, res->payload.data_size);
   }

   *response = res;
   return 0;
}

enum mock_mode {
   MOCK_MODE_LIST_PAGINATED = 0,
   MOCK_MODE_LIST_PREFIXES,
   MOCK_MODE_LIST_EMPTY,
   MOCK_MODE_DOWNLOAD_FULL
};

struct mock_azure_server
{
   int listen_fd;
   int port;
   pthread_t thread;
   atomic_bool running;
   enum mock_mode mode;
   atomic_int request_count;
   atomic_bool saw_auth_header;
   atomic_bool saw_delimiter;
};

static int
send_all(int fd, const char* buf, size_t len)
{
   size_t off = 0;

   while (off < len)
   {
      ssize_t n = send(fd, buf + off, len - off, 0);
      if (n <= 0)
      {
         return 1;
      }
      off += (size_t)n;
   }

   return 0;
}

static void
send_http_response(int client_fd, int status, const char* reason, const char* content_type, const char* body)
{
   char header[1024];
   size_t body_len = body != NULL ? strlen(body) : 0;
   int hlen;

   hlen = snprintf(header, sizeof(header),
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "Connection: close\r\n"
                   "\r\n",
                   status, reason, content_type, body_len);

   if (hlen > 0 && send_all(client_fd, header, (size_t)hlen) == 0 && body_len > 0)
   {
      send_all(client_fd, body, body_len);
   }
}

static void
handle_mock_request(struct mock_azure_server* srv, int client_fd)
{
   char req[4096];
   ssize_t n = recv(client_fd, req, sizeof(req) - 1, 0);

   if (n <= 0)
   {
      return;
   }
   req[n] = '\0';

   atomic_fetch_add(&srv->request_count, 1);

   if (strstr(req, "Authorization: SharedKey " MOCK_AZURE_ACCOUNT ":") != NULL)
   {
      atomic_store(&srv->saw_auth_header, true);
   }

   if (strstr(req, "delimiter=%2F") != NULL)
   {
      atomic_store(&srv->saw_delimiter, true);
   }

   if (srv->mode == MOCK_MODE_LIST_PAGINATED)
   {
      if (strstr(req, "marker=page2") != NULL)
      {
         const char* page2 =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<EnumerationResults><Blobs>"
            "<Blob><Name>pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/backup.sha512</Name></Blob>"
            "<Blob><Name>pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/data/a&amp;b</Name></Blob>"
            "</Blobs><NextMarker /></EnumerationResults>";
         send_http_response(client_fd, 200, "OK", "application/xml", page2);
      }
      else
      {
         const char* page1 =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<EnumerationResults><Blobs>"
            "<Blob><Name>pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/backup.info</Name></Blob>"
            "</Blobs><NextMarker>page2</NextMarker></EnumerationResults>";
         send_http_response(client_fd, 200, "OK", "application/xml", page1);
      }
   }
   else if (srv->mode == MOCK_MODE_LIST_PREFIXES)
   {
      const char* xml =
         "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<EnumerationResults><Blobs>"
         "<BlobPrefix><Name>pgmoneta/primary/backup/20261206010101/</Name></BlobPrefix>"
         "<BlobPrefix><Name>pgmoneta/primary/backup/20261206020202/</Name></BlobPrefix>"
         "</Blobs><NextMarker /></EnumerationResults>";
      send_http_response(client_fd, 200, "OK", "application/xml", xml);
   }
   else if (srv->mode == MOCK_MODE_LIST_EMPTY)
   {
      const char* xml =
         "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<EnumerationResults><Blobs /><NextMarker /></EnumerationResults>";
      send_http_response(client_fd, 200, "OK", "application/xml", xml);
   }
   else if (srv->mode == MOCK_MODE_DOWNLOAD_FULL)
   {
      const char* info_body =
         "LABEL=" MOCK_BACKUP_LABEL "\n"
         "STATUS=1\n"
         "KEEP=0\n"
         "TYPE=0\n"
         "COMPRESSION=0\n"
         "ENCRYPTION=0\n";

      if (strstr(req, "backup.info") != NULL)
      {
         send_http_response(client_fd, 200, "OK", "text/plain", info_body);
      }
      else if (strstr(req, "backup.sha512") != NULL)
      {
         unsigned char md[EVP_MAX_MD_SIZE];
         unsigned int md_len = 0;
         char sha_body[512];

         if (EVP_Digest(info_body, strlen(info_body), md, &md_len, EVP_sha512(), NULL) == 1 && md_len == 64)
         {
            size_t pos = 0;
            for (unsigned int i = 0; i < md_len; i++)
            {
               pos += (size_t)snprintf(sha_body + pos, sizeof(sha_body) - pos, "%02x", md[i]);
            }
            snprintf(sha_body + pos, sizeof(sha_body) - pos, " *./backup.info\n");
            send_http_response(client_fd, 200, "OK", "text/plain", sha_body);
         }
         else
         {
            send_http_response(client_fd, 500, "Internal Server Error", "text/plain", "hash error");
         }
      }
      else if (strstr(req, "backup.manifest") != NULL)
      {
         const char* manifest_body =
            "PG_VERSION,0000000000000000000000000000000000000000000000000000000000000000\n";
         send_http_response(client_fd, 200, "OK", "text/plain", manifest_body);
      }
      else if (strstr(req, "PG_VERSION") != NULL)
      {
         send_http_response(client_fd, 200, "OK", "application/octet-stream", "16\n");
      }
      else
      {
         send_http_response(client_fd, 404, "Not Found", "text/plain", "not found");
      }
   }
}

static void*
mock_server_thread(void* arg)
{
   struct mock_azure_server* srv = (struct mock_azure_server*)arg;

   while (atomic_load(&srv->running))
   {
      fd_set rfds;
      struct timeval tv = {0, 100000};
      int rc;

      FD_ZERO(&rfds);
      FD_SET(srv->listen_fd, &rfds);
      rc = select(srv->listen_fd + 1, &rfds, NULL, NULL, &tv);
      if (rc > 0 && FD_ISSET(srv->listen_fd, &rfds))
      {
         int client_fd = accept(srv->listen_fd, NULL, NULL);
         if (client_fd >= 0)
         {
            handle_mock_request(srv, client_fd);
            close(client_fd);
         }
      }
   }

   return NULL;
}

static int
mock_server_start(struct mock_azure_server* srv, enum mock_mode mode)
{
   struct sockaddr_in addr;
   socklen_t len = sizeof(addr);
   int opt = 1;

   memset(srv, 0, sizeof(*srv));
   srv->listen_fd = -1;
   srv->mode = mode;

   srv->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
   if (srv->listen_fd < 0)
   {
      return 1;
   }

   setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   addr.sin_port = 0;

   if (bind(srv->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
       getsockname(srv->listen_fd, (struct sockaddr*)&addr, &len) != 0 ||
       listen(srv->listen_fd, 16) != 0)
   {
      close(srv->listen_fd);
      srv->listen_fd = -1;
      return 1;
   }

   srv->port = ntohs(addr.sin_port);
   atomic_store(&srv->running, true);
   if (pthread_create(&srv->thread, NULL, mock_server_thread, srv) != 0)
   {
      close(srv->listen_fd);
      srv->listen_fd = -1;
      atomic_store(&srv->running, false);
      return 1;
   }

   return 0;
}

static void
mock_server_stop(struct mock_azure_server* srv)
{
   if (srv->listen_fd >= 0)
   {
      atomic_store(&srv->running, false);
      pthread_join(srv->thread, NULL);
      close(srv->listen_fd);
      srv->listen_fd = -1;
   }
}

static void
configure_mock_azure(struct main_configuration* config, const char* base_dir, int port)
{
   snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);
   snprintf(config->common.servers[0].workspace, sizeof(config->common.servers[0].workspace), "%s/workspace", base_dir);
   config->storage_engine = STORAGE_ENGINE_AZURE;
   snprintf(config->azure_storage_account, sizeof(config->azure_storage_account), "%s", MOCK_AZURE_ACCOUNT);
   snprintf(config->azure_shared_key, sizeof(config->azure_shared_key), "%s", MOCK_AZURE_KEY);
   snprintf(config->azure_container, sizeof(config->azure_container), "%s", MOCK_AZURE_CONTAINER);
   snprintf(config->azure_base_dir, sizeof(config->azure_base_dir), "pgmoneta");
   snprintf(config->azure_endpoint, sizeof(config->azure_endpoint), "127.0.0.1");
   config->azure_port = port;
   config->azure_use_tls = false;
}

MCTF_MODULE_SETUP(azure_unit)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(azure_unit)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST_SETUP(azure_unit)
{
   pgmoneta_test_config_save();
   pgmoneta_memory_init();
}

MCTF_TEST_TEARDOWN(azure_unit)
{
   pgmoneta_memory_destroy();
   pgmoneta_test_config_restore();
}

MCTF_TEST(test_azure_workflow_creation)
{
   struct main_configuration* config = NULL;
   struct workflow* wf = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   config = (struct main_configuration*)shmem;

   wf = pgmoneta_storage_create_azure(WORKFLOW_TYPE_BACKUP);
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "backup azure workflow should not be NULL");
   pgmoneta_workflow_destroy(wf);
   wf = NULL;

   wf = pgmoneta_storage_create_azure(WORKFLOW_TYPE_AZURE_LIST);
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "list azure workflow should not be NULL");
   pgmoneta_workflow_destroy(wf);
   wf = NULL;

   wf = pgmoneta_storage_create_azure(9999);
   MCTF_ASSERT(wf == NULL, cleanup, "unknown workflow type must return NULL");

   MCTF_ASSERT_STR_EQ(pgmoneta_workflow_name(WORKFLOW_TYPE_AZURE_LIST), WORKFLOW_NAME_AZURE_LIST,
                      cleanup, "workflow name mismatch");

   config->storage_engine = STORAGE_ENGINE_LOCAL;
   wf = pgmoneta_workflow_create(WORKFLOW_TYPE_AZURE_LIST, NULL);
   MCTF_ASSERT(wf == NULL, cleanup, "azure list workflow should be NULL when Azure is disabled");

   config->storage_engine = STORAGE_ENGINE_AZURE;
   wf = pgmoneta_workflow_create(WORKFLOW_TYPE_AZURE_LIST, NULL);
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "azure list workflow should be created when Azure is enabled");

cleanup:
   if (wf != NULL)
   {
      pgmoneta_workflow_destroy(wf);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_azure_incremental_object_download)
{
   static const struct object_storage_ops ops = {
      .name = "Azure",
      .get_object = &mock_incremental_object_get,
   };
   char local_root[] = "/tmp/pgmoneta_azure_unit_incremental_restore/";
   char pg_version_path[MAX_PATH];
   char info_path[MAX_PATH];
   int rc = 0;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");

   if (pgmoneta_exists(local_root))
   {
      pgmoneta_delete_directory(local_root);
   }
   incremental_restore_requests = 0;
   incremental_restore_unexpected_requests = 0;

   rc = pgmoneta_object_download(&ops, "remote/root", 0, MOCK_BACKUP_LABEL, local_root);
   MCTF_ASSERT_INT_EQ(rc, 0, cleanup, "incremental object download should succeed for staging");
   MCTF_ASSERT_INT_EQ(incremental_restore_requests, 5, cleanup,
                      "incremental object download did not fetch expected metadata and data objects");
   MCTF_ASSERT_INT_EQ(incremental_restore_unexpected_requests, 0, cleanup,
                      "incremental object download requested unexpected objects");

   pgmoneta_snprintf(pg_version_path, sizeof(pg_version_path), "%sdata/PG_VERSION", local_root);
   pgmoneta_snprintf(info_path, sizeof(info_path), "%sbackup.info", local_root);
   MCTF_ASSERT(pgmoneta_exists(pg_version_path), cleanup, "staged data/PG_VERSION missing");
   MCTF_ASSERT(pgmoneta_exists(info_path), cleanup, "staged backup.info missing");

cleanup:
   if (pgmoneta_exists(local_root))
   {
      pgmoneta_delete_directory(local_root);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_azure_list_workflow_pagination_and_xml)
{
   struct main_configuration* config = NULL;
   struct mock_azure_server srv;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct deque* objects = NULL;
   struct deque_iterator* iter = NULL;
   char* en = NULL;
   int ec = -1;
   bool found_info = false;
   bool found_sha = false;
   bool found_unescaped = false;
   bool srv_started = false;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   MCTF_ASSERT_INT_EQ(mock_server_start(&srv, MOCK_MODE_LIST_PAGINATED), 0,
                      cleanup, "failed to start mock Azure HTTP server");
   srv_started = true;

   config = (struct main_configuration*)shmem;
   configure_mock_azure(config, "/tmp/pgmoneta_azure_unit_list", srv.port);

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "failed to create art");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32), 0,
                      cleanup, "failed to insert server id");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)MOCK_BACKUP_LABEL, ValueString), 0,
                      cleanup, "failed to insert prefix");

   wf = pgmoneta_workflow_create(WORKFLOW_TYPE_AZURE_LIST, NULL);
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to create azure list workflow");

   MCTF_ASSERT_INT_EQ(pgmoneta_workflow_execute(wf, nodes, &en, &ec), 0,
                      cleanup, "azure list workflow execution failed");

   MCTF_ASSERT(atomic_load(&srv.saw_auth_header), cleanup, "SharedKey authorization header missing");
   MCTF_ASSERT_INT_EQ(atomic_load(&srv.request_count), 2, cleanup, "expected 2 paginated requests");

   objects = (struct deque*)pgmoneta_art_search(nodes, NODE_AZURE_OBJECTS);
   MCTF_ASSERT_PTR_NONNULL(objects, cleanup, "NODE_AZURE_OBJECTS missing");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(objects), 3, cleanup, "expected 3 listed objects across 2 pages");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(objects, &iter), 0, cleanup, "failed to create iterator");
   while (pgmoneta_deque_iterator_next(iter))
   {
      const char* name = (const char*)pgmoneta_value_data(iter->value);
      if (strcmp(name, "pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/backup.info") == 0)
      {
         found_info = true;
      }
      else if (strcmp(name, "pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/backup.sha512") == 0)
      {
         found_sha = true;
      }
      else if (strcmp(name, "pgmoneta/primary/backup/" MOCK_BACKUP_LABEL "/data/a&b") == 0)
      {
         found_unescaped = true;
      }
   }

   MCTF_ASSERT(found_info && found_sha && found_unescaped, cleanup,
               "listed objects did not match expected paginated/unescaped names");

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   if (wf != NULL)
   {
      pgmoneta_workflow_destroy(wf);
   }
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   if (srv_started)
   {
      mock_server_stop(&srv);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_azure_storage_list_backup_labels)
{
   struct main_configuration* config = NULL;
   struct mock_azure_server srv;
   struct deque* labels = NULL;
   struct deque_iterator* iter = NULL;
   bool found_one = false;
   bool found_two = false;
   bool srv_started = false;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   MCTF_ASSERT_INT_EQ(mock_server_start(&srv, MOCK_MODE_LIST_PREFIXES), 0,
                      cleanup, "failed to start mock Azure HTTP server");
   srv_started = true;

   config = (struct main_configuration*)shmem;
   configure_mock_azure(config, "/tmp/pgmoneta_azure_unit_prefixes", srv.port);

   MCTF_ASSERT_INT_EQ(pgmoneta_storage_list_backup_labels(0, &labels), 0,
                      cleanup, "pgmoneta_storage_list_backup_labels failed for Azure");
   MCTF_ASSERT(atomic_load(&srv.saw_delimiter), cleanup, "expected delimiter=%%2F in Azure prefix listing");
   MCTF_ASSERT_PTR_NONNULL(labels, cleanup, "labels deque should not be NULL");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(labels), 2, cleanup, "expected 2 backup labels");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(labels, &iter), 0, cleanup, "failed to create iterator");
   while (pgmoneta_deque_iterator_next(iter))
   {
      const char* lbl = (const char*)pgmoneta_value_data(iter->value);
      if (strcmp(lbl, "20261206010101") == 0)
      {
         found_one = true;
      }
      else if (strcmp(lbl, "20261206020202") == 0)
      {
         found_two = true;
      }
   }
   MCTF_ASSERT(found_one && found_two, cleanup, "extracted labels did not match expected timestamps");

   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;
   pgmoneta_deque_destroy(labels);
   labels = NULL;

   srv.mode = MOCK_MODE_LIST_EMPTY;
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_list_backup_labels(0, &labels), 0,
                      cleanup, "empty Azure container listing should succeed");
   MCTF_ASSERT(labels == NULL, cleanup, "empty Azure container should leave labels NULL");

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(labels);
   if (srv_started)
   {
      mock_server_stop(&srv);
   }
   MCTF_FINISH();
}
