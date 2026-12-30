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
#include <http.h>
#include <configuration.h>
#include <delete.h>
#include <utils.h>
#include <prometheus_client.h>
#include <tsclient.h>
#include <tscommon.h>
#include <mctf.h>
#include <deque.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>

struct echo_server
{
   int socket_fd;
   int port;
   pthread_t thread;
   atomic_bool running;
   char* response;
   size_t response_len;
   const char* const* segments;
   size_t num_segments;
   const char* expected_host;
   const char* post_response;
   atomic_int post_requests;
};

static struct echo_server* test_server = NULL;

static void* echo_server_thread(void* arg);
static int start_echo_server(int port, char* response, size_t response_len,
                             const char* const* segments, size_t num_segments, const char* expected_host, const char* post_response);
static int stop_echo_server(void);
static void setup_echo_server(char* response);
static void setup_echo_server_binary(char* response, size_t response_len);
static void setup_echo_server_segmented(const char* const* segments, size_t num_segments);
static void teardown_echo_server(void);
static int run_echo_request(char* response_text, const char* path, int* out_status);

MCTF_TEST(test_s3_delete_failure_keeps_backup_retryable)
{
   const int storage_modes[] = {STORAGE_ENGINE_LOCAL | STORAGE_ENGINE_S3, STORAGE_ENGINE_S3};
   const char list_xml[] = "<ListBucketResult><IsTruncated>false</IsTruncated>"
                           "<Contents><Key>primary/backup/20261201000000/backup.info</Key></Contents></ListBucketResult>";
   const char refused[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
   const char deleted_xml[] = "<DeleteResult/>";
   char list_response[512];
   char delete_response[128];
   struct main_configuration* config = calloc(1, sizeof(struct main_configuration));
   void* saved_shmem = shmem;
   char base[] = "/tmp/pgmoneta-remote-delete-XXXXXX";
   char label[] = "20261201000000";
   char path[MAX_PATH];
   char info[MAX_PATH];
   char local_data[MAX_PATH];
   char newer_info[MAX_PATH];
   FILE* file = NULL;
   bool created = false;
   bool initialized = false;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_main_configuration(config), 0, cleanup, "configuration init failed");
   pgmoneta_test_setup();
   initialized = true;
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base), cleanup, "backup base creation failed");
   created = true;
   snprintf(config->base_dir, sizeof(config->base_dir), "%s", base);
   config->common.number_of_servers = 1;
   snprintf(config->common.servers[0].name, MISC_LENGTH, "primary");
   snprintf(config->s3.endpoint, sizeof(config->s3.endpoint), "127.0.0.1");
   snprintf(config->s3.region, sizeof(config->s3.region), "us-east-1");
   snprintf(config->s3.bucket, sizeof(config->s3.bucket), "backups");
   snprintf(config->s3.access_key_id, sizeof(config->s3.access_key_id), "test");
   snprintf(config->s3.secret_access_key, sizeof(config->s3.secret_access_key), "test");
   config->s3.use_tls = false;

   snprintf(list_response, sizeof(list_response), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
            strlen(list_xml), list_xml);
   snprintf(delete_response, sizeof(delete_response), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
            strlen(deleted_xml), deleted_xml);
   snprintf(info, sizeof(info), "%s/primary/backup/%s/backup.info", base, label);
   snprintf(local_data, sizeof(local_data), "%s/primary/backup/%s/data", base, label);

   for (size_t i = 0; i < sizeof(storage_modes) / sizeof(storage_modes[0]); i++)
   {
      config->storage_engine = storage_modes[i];
      snprintf(path, sizeof(path), "%s/primary/backup/%s", base, label);
      MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "backup directory creation failed");
      file = fopen(info, "w");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "cannot create backup metadata");
      fprintf(file, "STATUS=1\nLABEL=%s\n", label);
      fclose(file);
      file = NULL;
      snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.sha512", base, label);
      file = fopen(path, "w");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "cannot create backup checksum file");
      fclose(file);
      file = NULL;
      if (storage_modes[i] & STORAGE_ENGINE_LOCAL)
      {
         MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_data), 0, cleanup, "local backup data creation failed");
      }

      else
      {
         /* A newer independent S3-only backup exercises the missing data/ relink path. */
         snprintf(path, sizeof(path), "%s/primary/backup/20261202000000", base);
         MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "newer backup directory creation failed");
         snprintf(newer_info, sizeof(newer_info), "%s/primary/backup/20261202000000/backup.info", base);
         file = fopen(newer_info, "w");
         MCTF_ASSERT_PTR_NONNULL(file, cleanup, "cannot create newer backup metadata");
         fprintf(file, "STATUS=1\nLABEL=20261202000000\n");
         fclose(file);
         file = NULL;
         snprintf(path, sizeof(path), "%s/primary/backup/20261202000000/backup.sha512", base);
         file = fopen(path, "w");
         MCTF_ASSERT_PTR_NONNULL(file, cleanup, "cannot create newer backup checksum file");
         fclose(file);
         file = NULL;
      }
      MCTF_ASSERT_INT_EQ(start_echo_server(0, list_response, strlen(list_response), NULL, 0, NULL, refused),
                         0, cleanup, "cannot start S3 fixture");
      config->s3.port = test_server->port;
      if (storage_modes[i] == STORAGE_ENGINE_S3)
      {
         /* With local storage enabled, the missing data directories must fail relinking before S3 deletion. */
         config->storage_engine |= STORAGE_ENGINE_LOCAL;
         MCTF_ASSERT_INT_EQ(pgmoneta_delete(0, label), 1, cleanup, "delete ignored local relink failure");
         MCTF_ASSERT_INT_EQ(atomic_load(&test_server->post_requests), 0, cleanup, "relink failure attempted S3 deletion");
         MCTF_ASSERT(pgmoneta_exists(info), cleanup, "relink failure removed backup.info");
         config->storage_engine = storage_modes[i];
      }
      MCTF_ASSERT_INT_EQ(pgmoneta_delete(0, label), 1, cleanup, "refused DeleteObjects succeeded");
      MCTF_ASSERT_INT_EQ(atomic_load(&test_server->post_requests), 1, cleanup, "delete request did not reach S3");
      MCTF_ASSERT(pgmoneta_exists(info), cleanup, "S3 refusal removed backup.info");
      MCTF_ASSERT(pgmoneta_exists(local_data) == (bool)(storage_modes[i] & STORAGE_ENGINE_LOCAL),
                  cleanup, "S3 refusal changed the local backup data");
      stop_echo_server();

      MCTF_ASSERT_INT_EQ(start_echo_server(0, list_response, strlen(list_response), NULL, 0, NULL, delete_response),
                         0, cleanup, "cannot start S3 retry fixture");
      config->s3.port = test_server->port;
      MCTF_ASSERT_INT_EQ(pgmoneta_delete(0, label), 0, cleanup, "delete retry failed");
      MCTF_ASSERT_INT_EQ(atomic_load(&test_server->post_requests), 1, cleanup, "delete retry did not reach S3");
      MCTF_ASSERT(!pgmoneta_exists(info) && !pgmoneta_exists(local_data), cleanup, "successful retry left the local backup");
      if (storage_modes[i] == STORAGE_ENGINE_S3)
      {
         MCTF_ASSERT(pgmoneta_exists(newer_info), cleanup, "successful retry removed the newer backup");
      }
      stop_echo_server();
   }

cleanup:
   stop_echo_server();
   if (file != NULL)
   {
      fclose(file);
   }
   if (created)
   {
      pgmoneta_delete_directory(base);
   }
   if (initialized)
   {
      pgmoneta_test_teardown();
   }
   shmem = saved_shmem;
   free(config);
   MCTF_FINISH();
}

MCTF_TEST(test_prometheus_client_destinations)
{
   const char* hosts[] = {"*", "0.0.0.0", "", "127.0.0.1", "localhost"};
   const char* destinations[] = {"127.0.0.1", "127.0.0.1", "127.0.0.1", "127.0.0.1", "localhost"};
   void* original_shmem = shmem;
   struct main_configuration* config = calloc(1, sizeof(struct main_configuration));
   struct prometheus_bridge* bridge = NULL;
   char original_host[MISC_LENGTH];
   char* response = "HTTP/1.1 200 OK\r\nContent-Length: 19\r\nConnection: close\r\n\r\npgmoneta_running 1\n";
   int port = 0;
   bool memory_initialized = false;
   bool server_started = false;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "failed to allocate configuration");
   shmem = config;
   MCTF_ASSERT(!pgmoneta_init_main_configuration(shmem), cleanup, "failed to initialize configuration");
   pgmoneta_test_setup();
   memory_initialized = true;
   MCTF_ASSERT_PTR_NULL(test_server, cleanup, "metrics fixture already running");

   for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++)
   {
      memset(config->host, 0, sizeof(config->host));
      snprintf(config->host, sizeof(config->host), "%s", hosts[i]);
      memcpy(original_host, config->host, sizeof(original_host));
      MCTF_ASSERT(!start_echo_server(0, response, strlen(response), NULL, 0, destinations[i], NULL), cleanup, "failed to start metrics fixture");
      server_started = true;
      port = test_server->port;
      config->metrics = port;
      MCTF_ASSERT(!pgmoneta_prometheus_client_create_bridge(&bridge), cleanup, "failed to create bridge");
      MCTF_ASSERT(!pgmoneta_prometheus_client_get(config->metrics, bridge), cleanup, "failed to fetch metrics for '%s'", hosts[i]);
      MCTF_ASSERT(!memcmp(original_host, config->host, sizeof(original_host)), cleanup, "host changed after success");
      MCTF_ASSERT_INT_EQ(config->metrics, port, cleanup, "metrics port changed");
      MCTF_ASSERT(pgmoneta_art_contains_key(bridge->metrics, "pgmoneta_running"), cleanup, "metric was not parsed");
      pgmoneta_prometheus_client_destroy_bridge(bridge);
      bridge = NULL;
      stop_echo_server();
      server_started = false;
   }

cleanup:
   pgmoneta_prometheus_client_destroy_bridge(bridge);
   if (server_started)
   {
      stop_echo_server();
   }
   if (memory_initialized)
   {
      pgmoneta_test_teardown();
   }
   shmem = original_shmem;
   free(config);
   MCTF_FINISH();
}

MCTF_TEST(test_prometheus_client_unavailable)
{
   const char* hosts[] = {"*", "0.0.0.0", "", "127.0.0.1", "localhost"};
   void* original_shmem = shmem;
   struct main_configuration* config = calloc(1, sizeof(struct main_configuration));
   struct prometheus_bridge* bridge = NULL;
   struct sockaddr_in address = {0};
   socklen_t length = sizeof(address);
   char original_host[MISC_LENGTH];
   int fd = -1;
   int port = 0;
   bool memory_initialized = false;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "failed to allocate configuration");
   shmem = config;
   MCTF_ASSERT(!pgmoneta_init_main_configuration(shmem), cleanup, "failed to initialize configuration");
   pgmoneta_test_setup();
   memory_initialized = true;
   fd = socket(AF_INET, SOCK_STREAM, 0);
   MCTF_ASSERT(fd >= 0, cleanup, "failed to create socket");
   address.sin_family = AF_INET;
   address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   MCTF_ASSERT(!bind(fd, (struct sockaddr*)&address, sizeof(address)), cleanup, "failed to reserve port");
   MCTF_ASSERT(!getsockname(fd, (struct sockaddr*)&address, &length), cleanup, "failed to get port");
   port = ntohs(address.sin_port);
   config->metrics = port;

   for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++)
   {
      memset(config->host, 0, sizeof(config->host));
      snprintf(config->host, sizeof(config->host), "%s", hosts[i]);
      memcpy(original_host, config->host, sizeof(original_host));
      MCTF_ASSERT(!pgmoneta_prometheus_client_create_bridge(&bridge), cleanup, "failed to create bridge");
      MCTF_ASSERT(pgmoneta_prometheus_client_get(config->metrics, bridge) != 0, cleanup, "unavailable endpoint succeeded");
      MCTF_ASSERT(!memcmp(original_host, config->host, sizeof(original_host)), cleanup, "host changed after failure");
      MCTF_ASSERT_INT_EQ(config->metrics, port, cleanup, "metrics port changed");
      pgmoneta_prometheus_client_destroy_bridge(bridge);
      bridge = NULL;
   }

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   pgmoneta_prometheus_client_destroy_bridge(bridge);
   if (memory_initialized)
   {
      pgmoneta_test_teardown();
   }
   shmem = original_shmem;
   free(config);
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_get)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;
   setup_echo_server(NULL);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/get", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET request failed");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}
MCTF_TEST(test_pgmoneta_http_get_content_length)
{
   int status;
   char* content_length;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/json\r\n"
      "Connection: close\r\n"
      "Content-Length: 16\r\n"
      "\r\n"
      "{\"status\":\"ok\"}\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/get", &request), cleanup, "failed to create request");
   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET request failed");
   MCTF_ASSERT(response->payload.headers, cleanup, "headers is null");
   content_length = (char*)pgmoneta_deque_get(response->payload.headers, "Content-Length");
   MCTF_ASSERT_STR_EQ(content_length, "16", cleanup, "Content-Length header mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}
MCTF_TEST(test_pgmoneta_http_head)
{
   int status;
   char* content_length;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   /* A HEAD response has the GET headers but no body, even though it
    * advertises Content-Length. The client must not wait for those bytes. */
   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/octet-stream\r\n"
      "Connection: close\r\n"
      "Content-Length: 1234\r\n"
      "\r\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_HEAD, "/head", &request), cleanup, "failed to create request");
   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP HEAD request failed");
   MCTF_ASSERT_INT_EQ(response->status_code, 200, cleanup, "unexpected HEAD status code");
   MCTF_ASSERT(response->payload.headers, cleanup, "headers is null");
   content_length = (char*)pgmoneta_deque_get(response->payload.headers, "Content-Length");
   MCTF_ASSERT_STR_EQ(content_length, "1234", cleanup, "Content-Length header mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}
MCTF_TEST(test_pgmoneta_http_get_truncated_chunk)
{
   int status;
   char* truncated;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;
   char* response_text = "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Transfer-Encoding: chunked\r\n"
                         "Connection: close\r\n"
                         "\r\n"
                         "10\r\n"
                         "{\"status\":\"ok\"}\n"
                         "\r\n"
                         "0\r\n"
                         "\r\n";
   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/get", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET request failed");

   MCTF_ASSERT(response->payload.headers, cleanup, "headers is null");
   truncated = (char*)pgmoneta_deque_get(response->payload.headers, "Transfer-Encoding");
   MCTF_ASSERT(truncated, cleanup, "Truncated-Chunk is null");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_get_binary_body)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   char* raw_response = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   // binary payload starts with \0, has \0 throughout
   // mirrors what a real PostgreSQL data file chunk looks like
   // this is some sort of a real file from a backup
   unsigned char binary_payload[] = {
      0x00, 0x01, 0x02, 0x03,
      0x00, 0xFF, 0x00, 0xAB,
      0x50, 0x47, 0x00, 0x44,
      0x00, 0x00, 0x00, 0x00};
   size_t payload_size = sizeof(binary_payload);

   char header[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/octet-stream\r\n"
      "Connection: close\r\n"
      "Content-Length: 16\r\n"
      "\r\n";

   size_t header_len = strlen(header);
   size_t total_len = header_len + payload_size;

   raw_response = malloc(total_len);
   MCTF_ASSERT_PTR_NONNULL(raw_response, cleanup, "failed to allocate raw response");

   memcpy(raw_response, header, header_len);
   memcpy(raw_response + header_len, binary_payload, payload_size);

   setup_echo_server_binary(raw_response, total_len);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection),
               cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/binary", &request),
               cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup,
                      "HTTP GET binary request failed");

   // if pgmoneta_append truncated at first \0, data_size will be 0 not 16
   MCTF_ASSERT_INT_EQ((int)response->payload.data_size, (int)payload_size, cleanup,
                      "binary body truncated — data_size mismatch, null byte handling broken");

   // memcmp is null-byte safe verifies every byte survived intact
   MCTF_ASSERT(!memcmp(response->payload.data, binary_payload, payload_size),
               cleanup, "binary body corrupted — byte content mismatch");

cleanup:
   free(raw_response);
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_post)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;
   const char* test_data = "name=pgmoneta&version=1.0";

   setup_echo_server(NULL);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_POST, "/post", &request), cleanup, "failed to create request");
   MCTF_ASSERT(!pgmoneta_http_set_data(request, (void*)test_data, strlen(test_data)), cleanup, "failed to set request data");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP POST request failed");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_put)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;
   const char* test_data = "This is a test file content for PUT request";

   setup_echo_server(NULL);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_PUT, "/put", &request), cleanup, "failed to create request");
   MCTF_ASSERT(!pgmoneta_http_set_data(request, (void*)test_data, strlen(test_data)), cleanup, "failed to set request data");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP PUT request failed");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_put_file)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   FILE* temp_file = NULL;
   void* file_data = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;
   const char* test_data = "This is a test file content for PUT file request\nSecond line of test data\nThird line with some numbers: 12345";
   size_t data_len = strlen(test_data);

   setup_echo_server(NULL);

   temp_file = tmpfile();
   MCTF_ASSERT_PTR_NONNULL(temp_file, cleanup, "Failed to create temp file");

   MCTF_ASSERT(fwrite(test_data, 1, data_len, temp_file) == data_len, cleanup, "wrote file incomplete");

   rewind(temp_file);

   file_data = malloc(data_len);
   MCTF_ASSERT_PTR_NONNULL(file_data, cleanup, "malloc failed");

   MCTF_ASSERT(fread(file_data, 1, data_len, temp_file) == data_len, cleanup, "read file incomplete");

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_PUT, "/put", &request), cleanup, "failed to create request");
   MCTF_ASSERT(!pgmoneta_http_request_add_header(request, "Content-Type", "text/plain"), cleanup, "failed to add content type header");
   MCTF_ASSERT(!pgmoneta_http_set_data(request, file_data, data_len), cleanup, "failed to set request data");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP PUT file request failed");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   free(file_data);
   file_data = NULL;
   if (temp_file)
   {
      fflush(temp_file);
      fclose(temp_file);
   }
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_header_operations)
{
   struct http_request* request = NULL;
   char* header_value = NULL;

   pgmoneta_test_setup(); // No server needed for header ops, just memory init

   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/test", &request), cleanup, "failed to create request");

   MCTF_ASSERT(!pgmoneta_http_request_add_header(request, "Authorization", "Bearer token123"), cleanup, "failed to add Authorization header");
   MCTF_ASSERT(!pgmoneta_http_request_add_header(request, "Content-Type", "application/json"), cleanup, "failed to add Content-Type header");

   header_value = pgmoneta_http_request_get_header(request, "Authorization");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "header Authorization should not be null");
   MCTF_ASSERT_STR_EQ(header_value, "Bearer token123", cleanup, "header Authorization mismatch");

   header_value = pgmoneta_http_request_get_header(request, "authorization");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "lowercase header authorization should not be null");
   MCTF_ASSERT_STR_EQ(header_value, "Bearer token123", cleanup, "lowercase header authorization mismatch");

   header_value = pgmoneta_http_request_get_header(request, "Content-Type");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "header Content-Type should not be null");
   MCTF_ASSERT_STR_EQ(header_value, "application/json", cleanup, "header Content-Type mismatch");

   header_value = pgmoneta_http_request_get_header(request, "CONTENT-TYPE");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "uppercase header Content-Type should not be null");
   MCTF_ASSERT_STR_EQ(header_value, "application/json", cleanup, "uppercase header Content-Type mismatch");

   MCTF_ASSERT_PTR_NULL(pgmoneta_http_request_get_header(request, "NonExistent"), cleanup, "header NonExistent should be null");

   MCTF_ASSERT(!pgmoneta_http_request_update_header(request, "authorization", "Bearer newtoken456"), cleanup, "failed to update Authorization header with lowercase name");

   header_value = pgmoneta_http_request_get_header(request, "Authorization");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "updated header value is null");
   MCTF_ASSERT_STR_EQ(header_value, "Bearer newtoken456", cleanup, "updated header value mismatch");

   MCTF_ASSERT(!pgmoneta_http_request_remove_header(request, "content-type"), cleanup, "failed to remove Content-Type header with lowercase name");

   header_value = pgmoneta_http_request_get_header(request, "Content-Type");
   MCTF_ASSERT_PTR_NULL(header_value, cleanup, "removed header should be null");

   header_value = pgmoneta_http_request_get_header(request, "Authorization");
   MCTF_ASSERT_PTR_NONNULL(header_value, cleanup, "Authorization header should still be present");
   MCTF_ASSERT_STR_EQ(header_value, "Bearer newtoken456", cleanup, "Authorization header value check");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

struct write_cb_context
{
   char data[64];
   size_t data_size;
};

static size_t
collect_write_cb(void* buffer, size_t size, void* userdata)
{
   struct write_cb_context* context = (struct write_cb_context*)userdata;

   if (context == NULL || context->data_size + size > sizeof(context->data))
   {
      return 0;
   }

   memcpy(context->data + context->data_size, buffer, size);
   context->data_size += size;

   return size;
}

MCTF_TEST(test_pgmoneta_http_cb_fields_initialize)
{
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   pgmoneta_test_setup();
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/test", &request), cleanup, "failed to create request");
   response = (struct http_response*)calloc(1, sizeof(struct http_response));
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "failed to alloc response");
   MCTF_ASSERT_PTR_NULL((void*)request->read_cb, cleanup, "read_cb should be NULL initially");
   MCTF_ASSERT_PTR_NULL((void*)response->write_cb, cleanup, "write_cb should be NULL initially");
   MCTF_ASSERT_PTR_NULL(request->read_userdata, cleanup, "read_userdata should be NULL initially");
   MCTF_ASSERT_PTR_NULL(response->write_userdata, cleanup, "write_userdata should be NULL initially");
   response->write_cb = collect_write_cb;
   response->write_userdata = response;
   MCTF_ASSERT_PTR_NONNULL((void*)response->write_cb, cleanup, "write_cb should be set");
   MCTF_ASSERT(response->write_userdata == response, cleanup, "write_userdata should be set");
cleanup:
   pgmoneta_http_request_destroy(request);
   free(response);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_write_cb_content_length)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   struct write_cb_context write_context = {0};

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Content-Length: 13\r\n"
      "\r\n"
      "Hello, World!";

   setup_echo_server(response_text);

   response = (struct http_response*)calloc(1, sizeof(struct http_response));
   MCTF_ASSERT(response != NULL, cleanup, "failed to allocate response");

   response->write_cb = collect_write_cb;
   response->write_userdata = &write_context;

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/test", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP request failed");
   MCTF_ASSERT_INT_EQ(write_context.data_size, 13, cleanup, "write_cb should receive content-length body");
   MCTF_ASSERT_STR_EQ(write_context.data, "Hello, World!", cleanup, "write_cb content-length body mismatch");
   MCTF_ASSERT(response->payload.data_size == 0, cleanup, "write_cb should prevent buffering in payload");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_write_cb_chunked)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   struct write_cb_context write_context = {0};

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "5\r\n"
      "Hello\r\n"
      "8\r\n"
      ", World!\r\n"
      "0\r\n"
      "\r\n";

   setup_echo_server(response_text);

   response = (struct http_response*)calloc(1, sizeof(struct http_response));
   MCTF_ASSERT(response != NULL, cleanup, "failed to allocate response");

   response->write_cb = collect_write_cb;
   response->write_userdata = &write_context;

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/test", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP chunked request failed");
   MCTF_ASSERT_INT_EQ(write_context.data_size, 13, cleanup, "write_cb should receive chunked body");
   MCTF_ASSERT_STR_EQ(write_context.data, "Hello, World!", cleanup, "write_cb chunked body mismatch");
   MCTF_ASSERT(response->payload.data_size == 0, cleanup, "write_cb should prevent buffering for chunked response");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_response_header_case_insensitive)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   char* header_val = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "content-type: application/json\r\n"
      "X-Custom-Header: CustomVal123\r\n"
      "etag: \"abcdef123456\"\r\n"
      "content-length: 16\r\n"
      "connection: close\r\n"
      "\r\n"
      "{\"status\":\"ok\"}\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/test", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET request failed");

   /* Exact casing check */
   header_val = pgmoneta_http_get_response_header(response, "content-type");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "content-type header is null");
   MCTF_ASSERT_STR_EQ(header_val, "application/json", cleanup, "content-type mismatch");

   /* Title-case query on lowercase response header */
   header_val = pgmoneta_http_get_response_header(response, "Content-Type");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "Content-Type header is null");
   MCTF_ASSERT_STR_EQ(header_val, "application/json", cleanup, "Content-Type mismatch");

   /* Uppercase query on lowercase response header */
   header_val = pgmoneta_http_get_response_header(response, "CONTENT-TYPE");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "CONTENT-TYPE header is null");
   MCTF_ASSERT_STR_EQ(header_val, "application/json", cleanup, "CONTENT-TYPE mismatch");

   /* Lowercase query on mixed-case response header */
   header_val = pgmoneta_http_get_response_header(response, "x-custom-header");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "x-custom-header is null");
   MCTF_ASSERT_STR_EQ(header_val, "CustomVal123", cleanup, "x-custom-header mismatch");

   /* Uppercase query on mixed-case response header */
   header_val = pgmoneta_http_get_response_header(response, "X-CUSTOM-HEADER");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "X-CUSTOM-HEADER is null");
   MCTF_ASSERT_STR_EQ(header_val, "CustomVal123", cleanup, "X-CUSTOM-HEADER mismatch");

   /* Title-case query on lowercase etag */
   header_val = pgmoneta_http_get_response_header(response, "ETag");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "ETag header is null");
   MCTF_ASSERT_STR_EQ(header_val, "\"abcdef123456\"", cleanup, "ETag mismatch");

   /* Non-existent header returns NULL */
   header_val = pgmoneta_http_get_response_header(response, "X-Non-Existent");
   MCTF_ASSERT_PTR_NULL(header_val, cleanup, "non-existent header should be null");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_get_chunked_case_insensitive)
{
   int status;
   char* header_val = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   /* Lowercase header name and mixed-case coding value "Chunked" */
   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "content-type: text/plain\r\n"
      "transfer-encoding: Chunked\r\n"
      "connection: close\r\n"
      "\r\n"
      "5\r\n"
      "Hello\r\n"
      "8\r\n"
      ", World!\r\n"
      "0\r\n"
      "\r\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/chunked", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET chunked request failed");

   /* Chunk framing must be decoded: body size must be 13 ("Hello, World!"), not 28 raw chunk bytes */
   MCTF_ASSERT_INT_EQ((int)response->payload.data_size, 13, cleanup, "chunked body size mismatch");
   MCTF_ASSERT(!memcmp(response->payload.data, "Hello, World!", 13), cleanup, "chunked body content mismatch");

   header_val = pgmoneta_http_get_response_header(response, "Transfer-Encoding");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "Transfer-Encoding header is null");
   MCTF_ASSERT_STR_EQ(header_val, "Chunked", cleanup, "Transfer-Encoding header mismatch");

   header_val = pgmoneta_http_get_response_header(response, "transfer-encoding");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "transfer-encoding header is null");
   MCTF_ASSERT_STR_EQ(header_val, "Chunked", cleanup, "transfer-encoding header mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_get_content_length_case_insensitive)
{
   int status;
   char* header_val = NULL;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   /* Lowercase content-length header */
   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "content-type: application/json\r\n"
      "content-length: 16\r\n"
      "connection: close\r\n"
      "\r\n"
      "{\"status\":\"ok\"}\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/cl", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "HTTP GET content-length request failed");

   MCTF_ASSERT_INT_EQ((int)response->payload.data_size, 16, cleanup, "content-length body size mismatch");
   MCTF_ASSERT(!memcmp(response->payload.data, "{\"status\":\"ok\"}\n", 16), cleanup, "content-length body mismatch");

   header_val = pgmoneta_http_get_response_header(response, "Content-Length");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "Content-Length header is null");
   MCTF_ASSERT_STR_EQ(header_val, "16", cleanup, "Content-Length mismatch");

   header_val = pgmoneta_http_get_response_header(response, "content-length");
   MCTF_ASSERT_PTR_NONNULL(header_val, cleanup, "content-length header is null");
   MCTF_ASSERT_STR_EQ(header_val, "16", cleanup, "content-length mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_chunked_split_crlf)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   /* Split right inside trailing CRLF sequences across prefetch and socket reads */
   const char* segments[] = {
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      "5\r\nHello\r",
      "\n8\r\n, World!\r",
      "\n0\r\n\r",
      "\n"};

   setup_echo_server_segmented(segments, sizeof(segments) / sizeof(segments[0]));

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/chunked-split", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "chunked HTTP request failed on split CRLF");
   MCTF_ASSERT_INT_EQ((int)response->payload.data_size, 13, cleanup, "chunked body size mismatch");
   MCTF_ASSERT(!memcmp(response->payload.data, "Hello, World!", 13), cleanup, "chunked body content mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_http_chunked_extensions_and_trailers)
{
   int status;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;
   const char* hostname = "localhost";
   int port = 9999;
   bool secure = false;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      "5;ext=val;flag\r\n"
      "Hello\r\n"
      "8;longext=abcdefghijklmnopqrstuvwxyz0123456789\r\n"
      ", World!\r\n"
      "0;last=1\r\n"
      "X-Checksum: abc123\r\n"
      "\r\n";

   setup_echo_server(response_text);

   MCTF_ASSERT(!pgmoneta_http_create((char*)hostname, port, secure, &connection), cleanup, "failed to establish connection");
   MCTF_ASSERT(!pgmoneta_http_request_create(PGMONETA_HTTP_GET, "/chunked-ext", &request), cleanup, "failed to create request");

   status = pgmoneta_http_invoke(connection, request, &response);
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_OK, cleanup, "chunked HTTP request failed with extensions/trailers");
   MCTF_ASSERT_INT_EQ((int)response->payload.data_size, 13, cleanup, "chunked body size mismatch");
   MCTF_ASSERT(!memcmp(response->payload.data, "Hello, World!", 13), cleanup, "chunked body content mismatch");

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_http_chunked_invalid_size_rejected)
{
   struct
   {
      const char* label;
      const char* body;
   } invalid_cases[] = {
      {"not_hex", "not_hex\r\nHello\r\n0\r\n\r\n"},
      {"5x", "5x\r\nHello\r\n0\r\n\r\n"},
      {"+5", "+5\r\nHello\r\n0\r\n\r\n"},
      {"0x5", "0x5\r\nHello\r\n0\r\n\r\n"},
      {"empty", "\r\n\r\n"},
      {";ext=1", ";ext=1\r\n\r\n"},
      {"overflow", "10000000000000005\r\nHello\r\n0\r\n\r\n"},
   };
   char response_text[256];
   int status = PGMONETA_HTTP_STATUS_OK;

   for (size_t i = 0; i < sizeof(invalid_cases) / sizeof(invalid_cases[0]); i++)
   {
      int n = snprintf(response_text, sizeof(response_text),
                       "HTTP/1.1 200 OK\r\n"
                       "Transfer-Encoding: chunked\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "%s",
                       invalid_cases[i].body);
      MCTF_ASSERT(n > 0 && (size_t)n < sizeof(response_text), cleanup, "failed to format invalid chunk test response");
      MCTF_ASSERT(!run_echo_request(response_text, "/chunked-invalid", &status), cleanup, "failed to invoke HTTP request");
      MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_ERROR, cleanup, "invalid chunk size '%s' must be rejected", invalid_cases[i].label);
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_http_chunked_oversized_size_line_rejected)
{
   char response_text[4200];
   int header_len;
   int status = PGMONETA_HTTP_STATUS_OK;

   header_len = snprintf(response_text, sizeof(response_text),
                         "HTTP/1.1 200 OK\r\n"
                         "Transfer-Encoding: chunked\r\n"
                         "Connection: close\r\n"
                         "\r\n");
   MCTF_ASSERT(header_len > 0 && (size_t)header_len + 4096 + sizeof("\r\nHello\r\n0\r\n\r\n") <= sizeof(response_text),
               cleanup, "failed to format oversized chunk size response");

   /* 4096-byte chunk-size line exceeds the 4095-char capacity of line[4096] */
   memset(response_text + header_len, '0', 4095);
   response_text[header_len + 4095] = '5';
   memcpy(response_text + header_len + 4096, "\r\nHello\r\n0\r\n\r\n", sizeof("\r\nHello\r\n0\r\n\r\n"));

   MCTF_ASSERT(!run_echo_request(response_text, "/chunked-oversized", &status), cleanup, "failed to invoke HTTP request");
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_ERROR, cleanup, "4096-byte chunk size line must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_http_chunked_truncated_trailer_rejected)
{
   int status = PGMONETA_HTTP_STATUS_OK;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      "5\r\n"
      "Hello\r\n"
      "0\r\n"
      "\r";

   MCTF_ASSERT(!run_echo_request(response_text, "/chunked-trunc", &status), cleanup, "failed to invoke HTTP request");
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_ERROR, cleanup, "truncated final CRLF must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_http_chunked_truncated_trailer_header_rejected)
{
   int status = PGMONETA_HTTP_STATUS_OK;

   char* response_text =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      "5\r\n"
      "Hello\r\n"
      "0\r\n"
      "X-Checksum: abc\r\n";

   MCTF_ASSERT(!run_echo_request(response_text, "/chunked-trunc-trailer", &status), cleanup, "failed to invoke HTTP request");
   MCTF_ASSERT_INT_EQ(status, PGMONETA_HTTP_STATUS_ERROR, cleanup, "truncated trailer section without terminating CRLF must be rejected");

cleanup:
   MCTF_FINISH();
}

static int
echo_send_all(int fd, const char* data, size_t len)
{
   size_t offset = 0;
   int flags = 0;

#if defined(MSG_NOSIGNAL)
   flags = MSG_NOSIGNAL;
#endif

   while (offset < len)
   {
      ssize_t sent = send(fd, data + offset, len - offset, flags);
      if (sent <= 0)
      {
         if (sent < 0 && errno == EINTR)
         {
            continue;
         }
         return -1;
      }
      offset += (size_t)sent;
   }

   return 0;
}

static void*
echo_server_thread(void* arg)
{
   struct echo_server* server = (struct echo_server*)arg;

#if !defined(MSG_NOSIGNAL) && !defined(SO_NOSIGPIPE)
   signal(SIGPIPE, SIG_IGN);
#endif

   while (server->running)
   {
      fd_set read_fds;
      struct timeval timeout;

      FD_ZERO(&read_fds);
      FD_SET(server->socket_fd, &read_fds);

      timeout.tv_sec = 1;
      timeout.tv_usec = 0;

      int result = select(server->socket_fd + 1, &read_fds, NULL, NULL, &timeout);

      if (result < 0)
      {
         if (!server->running)
         {
            break;
         }
         continue;
      }
      else if (result == 0)
      {
         continue;
      }

      if (FD_ISSET(server->socket_fd, &read_fds))
      {
         struct sockaddr_in client_addr;
         socklen_t client_len = sizeof(client_addr);

         int client_fd = accept(server->socket_fd, (struct sockaddr*)&client_addr, &client_len);
         if (client_fd < 0)
         {
            if (!server->running)
            {
               break;
            }
            continue;
         }

#if defined(SO_NOSIGPIPE)
         int nosigpipe = 1;
         setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
#endif

         char buffer[4096];
         struct timeval read_timeout = {.tv_sec = 5};

         if (fcntl(client_fd, F_SETFL, 0) < 0 ||
             setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &read_timeout, sizeof(read_timeout)) < 0 ||
             setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &read_timeout, sizeof(read_timeout)) < 0)
         {
            close(client_fd);
            continue;
         }
         ssize_t bytes_read = recv(client_fd, buffer, sizeof(buffer) - 1, 0);

         if (bytes_read > 0)
         {
            buffer[bytes_read] = '\0';
            if (server->expected_host != NULL)
            {
               size_t used = bytes_read;
               char expected[128];
               while (server->running && strstr(buffer, "\r\n\r\n") == NULL && used < sizeof(buffer) - 1)
               {
                  bytes_read = recv(client_fd, buffer + used, sizeof(buffer) - used - 1, 0);
                  if (bytes_read <= 0)
                  {
                     break;
                  }
                  used += bytes_read;
                  buffer[used] = '\0';
               }
               snprintf(expected, sizeof(expected), "\r\nHost: %s\r\n", server->expected_host);
               if (strncmp(buffer, "GET /metrics HTTP/1.1\r\n", strlen("GET /metrics HTTP/1.1\r\n")) != 0 ||
                   strstr(buffer, "\r\n\r\n") == NULL || strstr(buffer, expected) == NULL)
               {
                  close(client_fd);
                  continue;
               }
            }
            if (server->running)
            {
               if (server->post_response != NULL && strncmp(buffer, "POST ", 5) == 0)
               {
                  atomic_fetch_add(&server->post_requests, 1);
                  echo_send_all(client_fd, server->post_response, strlen(server->post_response));
               }
               else if (server->segments != NULL && server->num_segments > 0)
               {
                  for (size_t i = 0; i < server->num_segments; i++)
                  {
                     if (!server->running || echo_send_all(client_fd, server->segments[i], strlen(server->segments[i])) != 0)
                     {
                        break;
                     }
                     usleep(20000);
                  }
               }
               else
               {
                  echo_send_all(client_fd, server->response, server->response_len);
               }
            }
         }

         close(client_fd);
      }
   }

   return NULL;
}

static int
start_echo_server(int port, char* response, size_t response_len,
                  const char* const* segments, size_t num_segments, const char* expected_host, const char* post_response)
{
   if (test_server != NULL)
   {
      return 0;
   }

   test_server = malloc(sizeof(struct echo_server));
   if (test_server == NULL)
   {
      return 1;
   }

   test_server->port = port;
   atomic_init(&test_server->running, false);
   test_server->expected_host = expected_host;
   test_server->post_response = post_response;
   atomic_init(&test_server->post_requests, 0);
   test_server->segments = segments;
   test_server->num_segments = num_segments;
   if (response == NULL && segments == NULL)
   {
      response = "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/json\r\n"
                 "Connection: close\r\n"
                 "\r\n"
                 "{\"status\":\"ok\"}\n";
      response_len = strlen(response);
   }
   test_server->response = response;
   test_server->response_len = response_len;

   test_server->socket_fd = socket(AF_INET, SOCK_STREAM, 0);
   if (test_server->socket_fd < 0 || fcntl(test_server->socket_fd, F_SETFL, O_NONBLOCK) < 0)
   {
      if (test_server->socket_fd >= 0)
      {
         close(test_server->socket_fd);
      }
      free(test_server);
      test_server = NULL;
      return 1;
   }

   int opt = 1;
   setsockopt(test_server->socket_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

   struct sockaddr_in addr;
   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_addr.s_addr = INADDR_ANY;
   addr.sin_port = htons(port);

   if (bind(test_server->socket_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
   {
      close(test_server->socket_fd);
      free(test_server);
      test_server = NULL;
      return 1;
   }

   socklen_t addr_len = sizeof(addr);
   if (getsockname(test_server->socket_fd, (struct sockaddr*)&addr, &addr_len) < 0)
   {
      close(test_server->socket_fd);
      free(test_server);
      test_server = NULL;
      return 1;
   }
   test_server->port = ntohs(addr.sin_port);

   if (listen(test_server->socket_fd, 5) < 0)
   {
      close(test_server->socket_fd);
      free(test_server);
      test_server = NULL;
      return 1;
   }

   test_server->running = true;

   if (pthread_create(&test_server->thread, NULL, echo_server_thread, test_server) != 0)
   {
      test_server->running = false;
      close(test_server->socket_fd);
      free(test_server);
      test_server = NULL;
      return 1;
   }

   return 0;
}

static int
stop_echo_server(void)
{
   if (test_server == NULL)
   {
      return 0;
   }

   test_server->running = false;

   pthread_join(test_server->thread, NULL);

   if (test_server->socket_fd >= 0)
   {
      close(test_server->socket_fd);
      test_server->socket_fd = -1;
   }

   free(test_server);
   test_server = NULL;

   return 0;
}

static void
setup_echo_server(char* response)
{
   pgmoneta_test_setup();
   size_t len = response != NULL ? strlen(response) : 0;
   start_echo_server(9999, response, len, NULL, 0, NULL, NULL);
}
static void
setup_echo_server_binary(char* response, size_t response_len)
{
   pgmoneta_test_setup();
   start_echo_server(9999, response, response_len, NULL, 0, NULL, NULL);
}
static void
setup_echo_server_segmented(const char* const* segments, size_t num_segments)
{
   pgmoneta_test_setup();
   start_echo_server(9999, NULL, 0, segments, num_segments, NULL, NULL);
}

static void
teardown_echo_server(void)
{
   stop_echo_server();
   pgmoneta_test_teardown();
}

static int
run_echo_request(char* response_text, const char* path, int* out_status)
{
   int ret = 1;
   struct http* connection = NULL;
   struct http_request* request = NULL;
   struct http_response* response = NULL;

   setup_echo_server(response_text);

   if (pgmoneta_http_create("localhost", 9999, false, &connection) != 0)
   {
      goto cleanup;
   }
   if (pgmoneta_http_request_create(PGMONETA_HTTP_GET, (char*)path, &request) != 0)
   {
      goto cleanup;
   }

   *out_status = pgmoneta_http_invoke(connection, request, &response);
   ret = 0;

cleanup:
   pgmoneta_http_request_destroy(request);
   pgmoneta_http_response_destroy(response);
   pgmoneta_http_destroy(connection);
   teardown_echo_server();
   return ret;
}

struct tls_server_args
{
   int listen_fd;
   SSL_CTX* ctx;
};

static void
tls_ctx_free_cb(void* parent __attribute__((unused)), void* ptr,
                CRYPTO_EX_DATA* ad __attribute__((unused)), int idx __attribute__((unused)),
                long argl __attribute__((unused)), void* argp __attribute__((unused)))
{
   if (ptr != NULL)
   {
      atomic_fetch_add((atomic_int*)ptr, 1);
   }
}

static void*
tls_accept_thread(void* arg)
{
   struct tls_server_args* args = (struct tls_server_args*)arg;
   int client_fd = accept(args->listen_fd, NULL, NULL);
   if (client_fd >= 0)
   {
      SSL* srv_ssl = SSL_new(args->ctx);
      if (srv_ssl != NULL)
      {
         SSL_set_fd(srv_ssl, client_fd);
         if (SSL_accept(srv_ssl) == 1)
         {
            char buf[16];
            while (SSL_read(srv_ssl, buf, sizeof(buf)) > 0)
            {
            }
            SSL_shutdown(srv_ssl);
         }
         SSL_free(srv_ssl);
      }
      close(client_fd);
   }
   return NULL;
}

static int
generate_loopback_cert(EVP_PKEY** out_pkey, X509** out_x509)
{
   EVP_PKEY* pkey = NULL;
   X509* x509 = NULL;
   X509_NAME* name = NULL;
   X509V3_CTX v3ctx;
   X509_EXTENSION* ext = NULL;

   pkey = EVP_EC_gen("P-256");
   if (pkey == NULL)
   {
      goto error;
   }

   x509 = X509_new();
   if (x509 == NULL)
   {
      goto error;
   }

   X509_set_version(x509, 2);
   ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
   X509_gmtime_adj(X509_getm_notBefore(x509), -60);
   X509_gmtime_adj(X509_getm_notAfter(x509), 3600);
   X509_set_pubkey(x509, pkey);

   name = X509_get_subject_name(x509);
   X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"127.0.0.1", -1, -1, 0);
   X509_set_issuer_name(x509, name);

   X509V3_set_ctx_nodb(&v3ctx);
   X509V3_set_ctx(&v3ctx, x509, x509, NULL, NULL, 0);
   ext = X509V3_EXT_conf_nid(NULL, &v3ctx, NID_basic_constraints, "critical,CA:TRUE");
   if (ext == NULL || !X509_add_ext(x509, ext, -1))
   {
      goto error;
   }
   X509_EXTENSION_free(ext);
   ext = NULL;

   ext = X509V3_EXT_conf_nid(NULL, &v3ctx, NID_subject_alt_name, "IP:127.0.0.1");
   if (ext == NULL || !X509_add_ext(x509, ext, -1))
   {
      goto error;
   }
   X509_EXTENSION_free(ext);
   ext = NULL;

   if (!X509_sign(x509, pkey, EVP_sha256()))
   {
      goto error;
   }

   *out_pkey = pkey;
   *out_x509 = x509;
   return 0;

error:
   X509_EXTENSION_free(ext);
   X509_free(x509);
   EVP_PKEY_free(pkey);
   return 1;
}

MCTF_TEST(test_pgmoneta_http_destroy_frees_ssl_ctx)
{
   EVP_PKEY* pkey = NULL;
   X509* x509 = NULL;
   SSL_CTX* srv_ctx = NULL;
   SSL_CTX* client_ctx = NULL;
   struct http* connection = NULL;
   char cert_tmpl[] = "/tmp/pgmoneta_http_cert_XXXXXX";
   int cert_fd = -1;
   FILE* cert_fp = NULL;
   const char* prev_cert_file = getenv("SSL_CERT_FILE");
   char* saved_cert_file = prev_cert_file != NULL ? strdup(prev_cert_file) : NULL;
   int listen_fd = -1;
   struct sockaddr_in addr;
   socklen_t addr_len = sizeof(addr);
   int opt = 1;
   struct tls_server_args srv_args;
   pthread_t tid;
   bool thread_started = false;
   atomic_int ctx_freed = 0;
   int ex_idx = -1;
   void (*saved_sigpipe)(int) = SIG_ERR;

   pgmoneta_test_setup();

   saved_sigpipe = signal(SIGPIPE, SIG_IGN);

   MCTF_ASSERT_INT_EQ(generate_loopback_cert(&pkey, &x509), 0, cleanup, "failed to generate loopback cert");

   cert_fd = mkstemp(cert_tmpl);
   MCTF_ASSERT(cert_fd >= 0, cleanup, "mkstemp failed");
   cert_fp = fdopen(cert_fd, "w");
   MCTF_ASSERT_PTR_NONNULL(cert_fp, cleanup, "fdopen failed");
   cert_fd = -1;
   MCTF_ASSERT(PEM_write_X509(cert_fp, x509) == 1, cleanup, "PEM_write_X509 failed");
   fclose(cert_fp);
   cert_fp = NULL;

   MCTF_ASSERT_INT_EQ(setenv("SSL_CERT_FILE", cert_tmpl, 1), 0, cleanup, "setenv SSL_CERT_FILE failed");

   srv_ctx = SSL_CTX_new(TLS_server_method());
   MCTF_ASSERT_PTR_NONNULL(srv_ctx, cleanup, "SSL_CTX_new failed");
   MCTF_ASSERT(SSL_CTX_use_certificate(srv_ctx, x509) == 1, cleanup, "SSL_CTX_use_certificate failed");
   MCTF_ASSERT(SSL_CTX_use_PrivateKey(srv_ctx, pkey) == 1, cleanup, "SSL_CTX_use_PrivateKey failed");

   listen_fd = socket(AF_INET, SOCK_STREAM, 0);
   MCTF_ASSERT(listen_fd >= 0, cleanup, "socket failed");
   setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   addr.sin_port = 0;
   MCTF_ASSERT_INT_EQ(bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)), 0, cleanup, "bind failed");
   MCTF_ASSERT_INT_EQ(listen(listen_fd, 1), 0, cleanup, "listen failed");
   MCTF_ASSERT_INT_EQ(getsockname(listen_fd, (struct sockaddr*)&addr, &addr_len), 0, cleanup, "getsockname failed");

   srv_args.listen_fd = listen_fd;
   srv_args.ctx = srv_ctx;
   MCTF_ASSERT_INT_EQ(pthread_create(&tid, NULL, tls_accept_thread, &srv_args), 0, cleanup, "pthread_create failed");
   thread_started = true;

   ex_idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, tls_ctx_free_cb);
   MCTF_ASSERT(ex_idx >= 0, cleanup, "SSL_CTX_get_ex_new_index failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_http_create("127.0.0.1", ntohs(addr.sin_port), true, &connection), PGMONETA_HTTP_STATUS_OK, cleanup, "pgmoneta_http_create TLS failed");
   MCTF_ASSERT_PTR_NONNULL(connection, cleanup, "connection is NULL");
   MCTF_ASSERT_PTR_NONNULL(connection->ssl, cleanup, "connection->ssl is NULL");

   client_ctx = SSL_get_SSL_CTX(connection->ssl);
   MCTF_ASSERT_PTR_NONNULL(client_ctx, cleanup, "client SSL_CTX is NULL");
   MCTF_ASSERT(SSL_CTX_set_ex_data(client_ctx, ex_idx, &ctx_freed) == 1, cleanup, "SSL_CTX_set_ex_data failed");

   pgmoneta_http_destroy(connection);
   connection = NULL;

   MCTF_ASSERT_INT_EQ(atomic_load(&ctx_freed), 1, cleanup, "SSL_CTX leaked after pgmoneta_http_destroy");

cleanup:
   if (connection != NULL)
   {
      pgmoneta_http_destroy(connection);
   }
   if (listen_fd >= 0)
   {
      shutdown(listen_fd, SHUT_RDWR);
      close(listen_fd);
      listen_fd = -1;
   }
   if (thread_started)
   {
      pthread_join(tid, NULL);
   }
   if (saved_sigpipe != SIG_ERR)
   {
      signal(SIGPIPE, saved_sigpipe);
   }
   if (srv_ctx != NULL)
   {
      SSL_CTX_free(srv_ctx);
   }
   X509_free(x509);
   EVP_PKEY_free(pkey);
   if (cert_fp != NULL)
   {
      fclose(cert_fp);
   }
   if (cert_fd >= 0)
   {
      close(cert_fd);
   }
   unlink(cert_tmpl);
   if (saved_cert_file != NULL)
   {
      setenv("SSL_CERT_FILE", saved_cert_file, 1);
      free(saved_cert_file);
   }
   else
   {
      unsetenv("SSL_CERT_FILE");
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
