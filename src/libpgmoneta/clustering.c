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
#include <aes.h>
#include <art.h>
#include <backup.h>
#include <clustering.h>
#include <compression.h>
#include <info.h>
#include <logging.h>
#include <manifest.h>
#include <security.h>
#include <verify.h>
#include <walfile/pg_control.h>
#include <json.h>
#include <pgmoneta.h>
#include <utils.h>

/* system */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool
dns_character(char character)
{
   return (character >= 'a' && character <= 'z') ||
          (character >= 'A' && character <= 'Z') ||
          (character >= '0' && character <= '9');
}

static bool
valid_dns_name(const char* name, size_t size)
{
   size_t width = 0;

   if (size == 0 || size > CLUSTERING_NAME_MAX)
   {
      return false;
   }

   for (size_t i = 0; i < size; i++)
   {
      char character = name[i];

      if (character == '.')
      {
         if (width == 0 || !dns_character(name[i - 1]))
         {
            return false;
         }
         width = 0;
         continue;
      }

      if (++width > 63 || (!dns_character(character) && (character != '-' || width == 1)))
      {
         return false;
      }
   }

   return width != 0 && dns_character(name[size - 1]);
}

int
pgmoneta_clustering_parse_peer(const char* value, struct clustering_peer* peer)
{
   struct clustering_peer parsed = {0};
   struct in6_addr ip6;
   const char *endpoint, *separator, *address, *address_end, *port;
   size_t identity_size, address_size;
   unsigned int port_number = 0;

   if (value == NULL || peer == NULL ||
       strnlen(value, sizeof(parsed.identity) + sizeof(parsed.host) + 9) >=
          sizeof(parsed.identity) + sizeof(parsed.host) + 9)
   {
      return 1;
   }

   separator = strchr(value, '@');
   if (separator == NULL)
   {
      return 1;
   }

   identity_size = separator - value;
   if (!valid_dns_name(value, identity_size))
   {
      return 1;
   }

   for (size_t i = 0; i < identity_size; i++)
   {
      char character = value[i];
      parsed.identity[i] = character >= 'A' && character <= 'Z' ? character - 'A' + 'a' : character;
   }

   endpoint = separator + 1;
   if (*endpoint == '[')
   {
      address = endpoint + 1;
      address_end = strchr(address, ']');
      if (address_end == NULL || address_end[1] != ':')
      {
         return 1;
      }
      port = address_end + 2;
   }
   else
   {
      address = endpoint;
      address_end = strchr(address, ':');
      if (address_end == NULL || !valid_dns_name(address, address_end - address))
      {
         return 1;
      }
      port = address_end + 1;
   }

   address_size = address_end - address;
   if (address_size >= sizeof(parsed.host))
   {
      return 1;
   }
   memcpy(parsed.host, address, address_size);
   if (*endpoint == '[' && inet_pton(AF_INET6, parsed.host, &ip6) != 1)
   {
      return 1;
   }

   if (*port == '\0')
   {
      return 1;
   }
   for (size_t i = 0; port[i] != '\0'; i++)
   {
      if (i == 5 || port[i] < '0' || port[i] > '9')
      {
         return 1;
      }
      port_number = port_number * 10 + (unsigned int)(port[i] - '0');
   }
   if (port_number == 0 || port_number > UINT16_MAX)
   {
      return 1;
   }

   parsed.port = (uint16_t)port_number;
   *peer = parsed;
   return 0;
}

#define CLUSTER_CERTIFICATE_FLAGS (X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT)
#define CLUSTER_HEADER_SIZE       12
#define CLUSTER_MAX_PAYLOAD       65536
#define CLUSTER_PROTOCOL_VERSION  1
#define CLUSTER_GET_SERVERS       1
#define CLUSTER_GET_BACKUPS       2
#define CLUSTER_GET_MANIFEST      3
#define CLUSTER_GET_ENTRY         4
#define CLUSTER_GET_WAL           5
#define CLUSTER_NOTIFY            6
#define CLUSTER_MAX_WAL_SEGMENTS  1024
#define CLUSTER_DATA              3
#define CLUSTER_MAX_REQUEST       1024
#define CLUSTER_MAX_BACKUPS       256
#define CLUSTER_LABEL_LENGTH      14
#define CLUSTER_REQUEST           1
#define CLUSTER_RESPONSE          2
#define CLUSTER_TIMEOUT_MS        10000

static const unsigned char cluster_magic[4] = {'P', 'G', 'M', 'C'};

int
pgmoneta_clustering_validate(struct main_configuration* config)
{
   struct clustering_configuration* cluster = &config->cluster;

   if (cluster->invalid)
   {
      return 1;
   }
   if (cluster->port == 0)
   {
      for (int i = 0; i < config->common.number_of_servers; i++)
      {
         if (config->common.servers[i].cluster_source[0] != '\0')
         {
            return 1;
         }
      }
      return 0;
   }

   if (!valid_dns_name(cluster->identity, strlen(cluster->identity)) ||
       cluster->number_of_peers == 0 || config->cluster_ca_file[0] == '\0' ||
       config->tls_cert_file[0] == '\0' || config->tls_key_file[0] == '\0')
   {
      return 1;
   }

   for (int i = 0; i < cluster->number_of_peers; i++)
   {
      struct clustering_peer* peer = &cluster->peers[i];

      if (strcasecmp(cluster->identity, peer->identity) == 0)
      {
         return 1;
      }
      for (int j = 0; j < i; j++)
      {
         if (strcmp(peer->identity, cluster->peers[j].identity) == 0 ||
             (peer->port == cluster->peers[j].port && strcasecmp(peer->host, cluster->peers[j].host) == 0))
         {
            return 1;
         }
      }
   }

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      struct server* server = &config->common.servers[i];
      if (server->cluster_source[0] != '\0')
      {
         bool found = false;
         for (int j = 0; j < cluster->number_of_peers; j++)
         {
            if (strcasecmp(server->cluster_source, cluster->peers[j].identity) == 0)
            {
               found = true;
               break;
            }
         }
         if (!server->cluster_enabled || !found)
         {
            return 1;
         }
      }
      for (int j = 0; j < i; j++)
      {
         if ((config->common.servers[i].cluster_enabled || config->common.servers[j].cluster_enabled) &&
             strcmp(config->common.servers[i].name, config->common.servers[j].name) == 0)
         {
            return 1;
         }
      }
   }

   return 0;
}

static int
create_tls_context(struct main_configuration* config, bool incoming, SSL_CTX** context)
{
   SSL_CTX* ctx = SSL_CTX_new(incoming ? TLS_server_method() : TLS_client_method());
   *context = NULL;

   if (ctx == NULL ||
       SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1 ||
       SSL_CTX_load_verify_locations(ctx, config->cluster_ca_file, NULL) != 1 ||
       SSL_CTX_use_certificate_chain_file(ctx, config->tls_cert_file) != 1 ||
       SSL_CTX_use_PrivateKey_file(ctx, config->tls_key_file, SSL_FILETYPE_PEM) != 1 ||
       SSL_CTX_check_private_key(ctx) != 1 ||
       X509_check_host(SSL_CTX_get0_certificate(ctx), config->cluster.identity, 0, CLUSTER_CERTIFICATE_FLAGS, NULL) != 1)
   {
      SSL_CTX_free(ctx);
      return 1;
   }

   SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | (incoming ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), NULL);
   SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
   SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
   *context = ctx;
   return 0;
}

int
pgmoneta_clustering_context(struct main_configuration* config, SSL_CTX** context)
{
   return create_tls_context(config, true, context);
}

static const char*
authorized_peer(SSL* session, struct clustering_configuration* cluster)
{
   X509* certificate = SSL_get_peer_certificate(session);
   const char* identity = NULL;

   if (certificate == NULL || SSL_get_verify_result(session) != X509_V_OK)
   {
      X509_free(certificate);
      return NULL;
   }

   for (int i = 0; i < cluster->number_of_peers; i++)
   {
      if (X509_check_host(certificate, cluster->peers[i].identity, 0, CLUSTER_CERTIFICATE_FLAGS, NULL) == 1)
      {
         if (identity != NULL)
         {
            identity = NULL;
            break;
         }
         identity = cluster->peers[i].identity;
      }
   }
   X509_free(certificate);
   return identity;
}

static int64_t
monotonic_milliseconds(void)
{
   struct timespec now;
   if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
   {
      return -1;
   }
   return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int
wait_for_tls(SSL* session, int status, int64_t deadline)
{
   int error = SSL_get_error(session, status);
   struct pollfd descriptor = {.fd = SSL_get_fd(session)};
   int64_t now;
   int result;

   if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
   {
      return 1;
   }

   descriptor.events = error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
   do
   {
      now = monotonic_milliseconds();
      if (now < 0 || now >= deadline)
      {
         return 1;
      }
      result = poll(&descriptor, 1, (int)(deadline - now));
   }
   while (result < 0 && errno == EINTR);

   return result > 0 ? 0 : 1;
}

static int
handshake(SSL* session, bool incoming, int64_t deadline)
{
   if (incoming)
   {
      SSL_set_accept_state(session);
   }
   else
   {
      SSL_set_connect_state(session);
   }

   for (;;)
   {
      int status;
      int64_t now = monotonic_milliseconds();

      if (now < 0 || now >= deadline)
      {
         return 1;
      }
      ERR_clear_error();
      status = SSL_do_handshake(session);
      if (status == 1)
      {
         return 0;
      }
      if (wait_for_tls(session, status, deadline))
      {
         return 1;
      }
   }
}

static int
transfer(SSL* session, bool write, char* buffer, size_t size, int64_t deadline)
{
   size_t offset = 0;
   while (offset < size)
   {
      size_t count = 0;
      int64_t now = monotonic_milliseconds();
      int status;

      if (now < 0 || now >= deadline)
      {
         return 1;
      }

      ERR_clear_error();
      if (write)
      {
         status = SSL_write_ex(session, buffer + offset, size - offset, &count);
      }
      else
      {
         status = SSL_read_ex(session, buffer + offset, size - offset, &count);
      }
      if (status == 1)
      {
         offset += count;
      }
      else if (wait_for_tls(session, status, deadline))
      {
         return 1;
      }
   }
   return 0;
}

static int
make_inventory(struct json** response, struct json** items)
{
   if (pgmoneta_json_create(response) || pgmoneta_json_create(items) ||
       pgmoneta_deque_create(false, (struct deque**)&(*items)->elements))
   {
      return 1;
   }
   (*items)->type = JSONArray;
   return 0;
}

static char*
server_inventory(struct main_configuration* config)
{
   struct json* response = NULL;
   struct json* servers = NULL;
   char* result = NULL;

   if (make_inventory(&response, &servers) ||
       pgmoneta_json_put(response, "Id", (uintptr_t)config->cluster.identity, ValueString))
   {
      goto done;
   }

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      struct server* server = &config->common.servers[i];
      if (server->cluster_enabled && server->cluster_source[0] == '\0' && pgmoneta_json_append(servers, (uintptr_t)server->name, ValueString))
      {
         goto done;
      }
   }

   if (pgmoneta_json_put(response, "Servers", (uintptr_t)servers, ValueJSON))
   {
      goto done;
   }
   servers = NULL;
   result = pgmoneta_json_to_string(response, FORMAT_JSON, NULL, 0);

done:
   pgmoneta_json_destroy(servers);
   pgmoneta_json_destroy(response);
   return result;
}

static bool
valid_label(const char* label)
{
   return strlen(label) == CLUSTER_LABEL_LENGTH && strspn(label, "0123456789") == CLUSTER_LABEL_LENGTH;
}

static int
find_enabled_server(struct main_configuration* config, char* name)
{
   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      struct server* server = &config->common.servers[i];
      if (server->cluster_enabled && server->cluster_source[0] == '\0' && strcmp(server->name, name) == 0)
      {
         return i;
      }
   }
   return -1;
}

static int
load_inventory_item(int directory, char* root, char* label, struct backup** backup)
{
   char relative[CLUSTER_LABEL_LENGTH + sizeof("/backup.sha512")];
   char marker[CLUSTER_LABEL_LENGTH + sizeof(BACKUP_INCOMPLETE_SUFFIX)];
   char* info_path = NULL;
   struct stat details;
   int status = 1;

   *backup = NULL;

   if (fstatat(directory, label, &details, AT_SYMLINK_NOFOLLOW) != 0)
   {
      return 1;
   }
   if (!S_ISDIR(details.st_mode))
   {
      return 0;
   }

   snprintf(marker, sizeof(marker), "%s%s", label, BACKUP_INCOMPLETE_SUFFIX);
   if (fstatat(directory, marker, &details, AT_SYMLINK_NOFOLLOW) == 0)
   {
      return 0;
   }
   if (errno != ENOENT)
   {
      return 1;
   }

   snprintf(relative, sizeof(relative), "%s/backup.info", label);
   if (fstatat(directory, relative, &details, AT_SYMLINK_NOFOLLOW) != 0)
   {
      return errno == ENOENT ? 0 : 1;
   }
   if (!S_ISREG(details.st_mode))
   {
      return 1;
   }

   info_path = pgmoneta_format_and_append(NULL, "%s%s", root, relative);
   if (info_path == NULL || pgmoneta_load_info_file(info_path, backup))
   {
      goto done;
   }

   if ((*backup)->valid != VALID_TRUE)
   {
      free(*backup);
      *backup = NULL;
      status = 0;
      goto done;
   }
   if (strcmp((*backup)->label, label) != 0 ||
       ((*backup)->type != TYPE_FULL &&
        ((*backup)->type != TYPE_INCREMENTAL || !valid_label((*backup)->parent_label))))
   {
      goto done;
   }

   snprintf(relative, sizeof(relative), "%s/backup.sha512", label);
   if (fstatat(directory, relative, &details, AT_SYMLINK_NOFOLLOW) != 0)
   {
      if (errno == ENOENT)
      {
         free(*backup);
         *backup = NULL;
         status = 0;
      }
      goto done;
   }
   if (S_ISREG(details.st_mode))
   {
      status = 0;
   }

done:
   free(info_path);
   if (status != 0)
   {
      free(*backup);
      *backup = NULL;
   }
   return status;
}

static int
append_backup(struct json* backups, struct backup* backup)
{
   struct json* item = NULL;
   if (pgmoneta_json_create(&item) ||
       pgmoneta_json_put(item, "Label", (uintptr_t)backup->label, ValueString) ||
       pgmoneta_json_put(item, "Parent", (uintptr_t)backup->parent_label, ValueString) ||
       pgmoneta_json_put(item, "Type", (uintptr_t)backup->type, ValueInt32) ||
       pgmoneta_json_put(item, "Compression", (uintptr_t)backup->compression, ValueInt32) ||
       pgmoneta_json_put(item, "Encryption", (uintptr_t)backup->encryption, ValueInt32) ||
       pgmoneta_json_append(backups, (uintptr_t)item, ValueJSON))
   {
      pgmoneta_json_destroy(item);
      return 1;
   }
   return 0;
}

static char*
backup_inventory(struct main_configuration* config, char* request)
{
   const char* error = "{\"Error\":\"Invalid clustering request\",\"Code\":1}";
   struct json* input = NULL;
   struct json* response = NULL;
   struct json* items = NULL;
   struct dirent* entry;
   DIR* directory = NULL;
   char* root = NULL;
   char* name = NULL;
   char* result = NULL;
   enum value_type type;
   bool active = false;
   bool locked = false;
   int server = -1;
   size_t count = 0;

   if (pgmoneta_json_parse_string(request, &input) || (input->type != JSONItem || ((struct art*)input->elements)->size != 1))
   {
      goto done;
   }
   name = (char*)pgmoneta_json_get_typed(input, "Server", &type);
   if (type != ValueString || name == NULL || *name == '\0')
   {
      goto done;
   }

   server = find_enabled_server(config, name);
   if (server < 0)
   {
      error = "{\"Error\":\"Unknown or disabled clustering server\",\"Code\":4}";
      goto done;
   }
   if (!atomic_compare_exchange_strong(&config->common.servers[server].repository, &active, true))
   {
      error = "{\"Error\":\"Clustering repository is busy\",\"Code\":5}";
      goto done;
   }
   locked = true;
   config->common.servers[server].repository_pid = getpid();

   error = "{\"Error\":\"Could not scan clustering repository\",\"Code\":6}";
   root = pgmoneta_get_server_backup(server);
   if (root == NULL || (directory = opendir(root)) == NULL || make_inventory(&response, &items))
   {
      goto done;
   }

   for (;;)
   {
      struct backup* backup = NULL;

      errno = 0;
      entry = readdir(directory);
      if (entry == NULL)
      {
         if (errno != 0)
         {
            goto done;
         }
         break;
      }
      if (!valid_label(entry->d_name))
      {
         continue;
      }
      if (load_inventory_item(dirfd(directory), root, entry->d_name, &backup))
      {
         goto done;
      }
      if (backup == NULL)
      {
         continue;
      }

      if (count == CLUSTER_MAX_BACKUPS)
      {
         error = "{\"Error\":\"Clustering inventory exceeds the backup limit\",\"Code\":8}";
         free(backup);
         goto done;
      }
      if (append_backup(items, backup))
      {
         free(backup);
         goto done;
      }
      free(backup);
      count++;
   }

   if (pgmoneta_json_put(response, "Server", (uintptr_t)name, ValueString) ||
       pgmoneta_json_put(response, "WALSize", (uintptr_t)config->common.servers[server].wal_size, ValueInt32) ||
       pgmoneta_json_put(response, "Backups", (uintptr_t)items, ValueJSON))
   {
      goto done;
   }
   items = NULL;
   result = pgmoneta_json_to_string(response, FORMAT_JSON, NULL, 0);

done:
   if (directory != NULL)
   {
      closedir(directory);
   }
   if (locked)
   {
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }
   free(root);
   pgmoneta_json_destroy(input);
   pgmoneta_json_destroy(items);
   pgmoneta_json_destroy(response);
   return result != NULL ? result : strdup(error);
}

static const char*
manifest_path(const char* kind)
{
   if (strcmp(kind, "hashes") == 0)
   {
      return "backup.sha512";
   }
   if (strcmp(kind, "files") == 0)
   {
      return "backup.manifest";
   }
   if (strcmp(kind, "postgresql") == 0)
   {
      return "data/backup_manifest";
   }
   return NULL;
}

static char*
get_string(struct json* input, char* key)
{
   enum value_type type;
   char* result = (char*)pgmoneta_json_get_typed(input, key, &type);
   return type == ValueString && result != NULL && *result != '\0' ? result : NULL;
}

static bool
valid_entry_path(const char* path)
{
   if (strlen(path) >= MAX_PATH)
   {
      return false;
   }
   for (const char* component = path;;)
   {
      size_t size = strcspn(component, "/");
      if (size == 0 || (size == 1 && component[0] == '.') ||
          (size == 2 && component[0] == '.' && component[1] == '.'))
      {
         return false;
      }
      if (component[size] == '\0')
      {
         return true;
      }
      component += size + 1;
   }
}

static int
open_entry_parent(int directory, char* relative, char** name)
{
   char* component = relative;
   int parent = dup(directory);

   if (parent < 0)
   {
      return -1;
   }

   for (;;)
   {
      char* separator = strchr(component, '/');
      int child;

      if (separator != NULL)
      {
         *separator = '\0';
      }
      if (*component == '\0' || strcmp(component, ".") == 0 || strcmp(component, "..") == 0)
      {
         break;
      }
      if (separator == NULL)
      {
         *name = component;
         return parent;
      }
      child = openat(parent, component, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
      close(parent);
      if (child < 0)
      {
         return -1;
      }
      parent = child;
      component = separator + 1;
   }
   close(parent);
   return -1;
}

static char*
resolve_backup_link(char* root, char* label, const char* path, bool within_backup)
{
   char* base = pgmoneta_format_and_append(NULL, "%s%s", root, within_backup ? label : "");
   char* target = pgmoneta_format_and_append(NULL, "%s%s/%s", root, label, path);
   char* resolved_base = NULL;
   char* resolved_target = NULL;
   char* result = NULL;
   size_t length;

   if (base == NULL || target == NULL ||
       (resolved_base = realpath(base, NULL)) == NULL ||
       (resolved_target = realpath(target, NULL)) == NULL)
   {
      goto done;
   }
   length = strlen(resolved_base);
   if (strncmp(resolved_base, resolved_target, length) == 0 &&
       resolved_target[length] == '/' && resolved_target[length + 1] != '\0')
   {
      result = strdup(resolved_target + length + 1);
   }

done:
   free(base);
   free(target);
   free(resolved_base);
   free(resolved_target);
   return result;
}

static int
open_resolved_entry(int repository, char* root, char* label, const char* path, char* relative, char** entry)
{
   char* target = resolve_backup_link(root, label, path, false);
   char target_label[CLUSTER_LABEL_LENGTH + 1];
   struct backup* backup = NULL;
   int parent = -1;

   if (target == NULL || !valid_entry_path(target) || strlen(target) <= CLUSTER_LABEL_LENGTH ||
       target[CLUSTER_LABEL_LENGTH] != '/')
   {
      goto done;
   }
   memcpy(target_label, target, CLUSTER_LABEL_LENGTH);
   target_label[CLUSTER_LABEL_LENGTH] = '\0';
   if (!valid_label(target_label))
   {
      goto done;
   }
   if (strcmp(label, target_label) != 0 &&
       (load_inventory_item(repository, root, target_label, &backup) || backup == NULL))
   {
      goto done;
   }
   strcpy(relative, target);
   parent = open_entry_parent(repository, relative, entry);

done:
   free(backup);
   free(target);
   return parent;
}

static const char* wal_suffixes[] = {
   "", ".gz", ".lz4", ".zstd", ".bz2",
   ".aes", ".gz.aes", ".lz4.aes", ".zstd.aes", ".bz2.aes"};

static const char*
find_wal_variant(int directory, const char* segment, char* filename, size_t capacity)
{
   for (size_t i = 0; i < sizeof(wal_suffixes) / sizeof(wal_suffixes[0]); i++)
   {
      struct stat details;
      snprintf(filename, capacity, "%s%s", segment, wal_suffixes[i]);
      if (fstatat(directory, filename, &details, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(details.st_mode))
      {
         return wal_suffixes[i];
      }
   }
   return NULL;
}

static bool
valid_wal_suffix(const char* suffix)
{
   for (size_t i = 0; i < sizeof(wal_suffixes) / sizeof(wal_suffixes[0]); i++)
   {
      if (strcmp(suffix, wal_suffixes[i]) == 0)
      {
         return true;
      }
   }
   return false;
}

static char*
read_backup_entry(struct main_configuration* config, char* request, uint8_t command, char** bytes, size_t* length)
{
   const char* error = "{\"Error\":\"Invalid clustering backup entry request\",\"Code\":1}";
   const char* path;
   const char* suffix = NULL;
   struct backup* backup = NULL;
   struct json* input = NULL;
   struct json* response = NULL;
   struct stat details;
   char* name;
   char* label;
   char* kind;
   char* entry_name = NULL;
   char relative[MAX_PATH];
   char* root = NULL;
   char* wal_root = NULL;
   char* checksum = NULL;
   char* link = NULL;
   char* data = NULL;
   char* result = NULL;
   enum value_type type;
   int64_t offset;
   int server = -1;
   int directory = -1;
   int backup_dir = -1;
   int parent = -1;
   int fd = -1;
   bool manifest = command == CLUSTER_GET_MANIFEST;
   bool wal = command == CLUSTER_GET_WAL;
   bool active = false;
   bool locked = false;
   size_t count;

   if (pgmoneta_json_parse_string(request, &input) ||
       input->type != JSONItem || ((struct art*)input->elements)->size != 4)
   {
      goto done;
   }
   name = get_string(input, "Server");
   label = get_string(input, "Label");
   kind = get_string(input, manifest ? "Kind" : "Path");
   offset = (int64_t)pgmoneta_json_get_typed(input, "Offset", &type);
   if (name == NULL || label == NULL || !valid_label(label) || kind == NULL ||
       (path = manifest ? manifest_path(kind) : kind) == NULL || !valid_entry_path(path) ||
       type != ValueInt64 || offset < 0)
   {
      goto done;
   }

   server = find_enabled_server(config, name);
   if (server < 0)
   {
      error = "{\"Error\":\"Unknown or disabled clustering server\",\"Code\":4}";
      goto done;
   }
   if (!atomic_compare_exchange_strong(&config->common.servers[server].repository, &active, true))
   {
      error = "{\"Error\":\"Clustering repository is busy\",\"Code\":5}";
      goto done;
   }
   locked = true;
   config->common.servers[server].repository_pid = getpid();

   error = "{\"Error\":\"Could not read a local entry for a completed backup\",\"Code\":7}";
   root = pgmoneta_get_server_backup(server);
   if (root == NULL || (directory = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
       load_inventory_item(directory, root, label, &backup) || backup == NULL)
   {
      goto done;
   }
   backup_dir = openat(directory, label, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
   if (backup_dir < 0)
   {
      goto done;
   }

   if (wal)
   {
      if (!pgmoneta_is_wal_file((char*)path))
      {
         goto done;
      }
      wal_root = pgmoneta_get_server_wal(server);
      if (wal_root == NULL || (parent = open(wal_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
      {
         goto done;
      }
      suffix = find_wal_variant(parent, path, relative, sizeof(relative));
      if (suffix == NULL)
      {
         goto done;
      }
      entry_name = relative;
   }
   else
   {
      strcpy(relative, path);
      parent = open_entry_parent(backup_dir, relative, &entry_name);
   }
   if (!manifest && !wal && parent < 0)
   {
      parent = open_resolved_entry(directory, root, label, path, relative, &entry_name);
   }
   if (parent < 0 || fstatat(parent, entry_name, &details, AT_SYMLINK_NOFOLLOW) != 0)
   {
      goto done;
   }

   if (!manifest && !wal && S_ISLNK(details.st_mode))
   {
      link = resolve_backup_link(root, label, path, true);
      if (link == NULL)
      {
         close(parent);
         parent = open_resolved_entry(directory, root, label, path, relative, &entry_name);
         if (parent < 0 || fstatat(parent, entry_name, &details, AT_SYMLINK_NOFOLLOW) != 0 ||
             !S_ISREG(details.st_mode))
         {
            goto done;
         }
      }
   }

   if (!manifest && !wal && !S_ISREG(details.st_mode))
   {
      if (offset != 0 || pgmoneta_json_create(&response))
      {
         goto done;
      }

      if (S_ISDIR(details.st_mode))
      {
         if (pgmoneta_json_put(response, "Directory", true, ValueBool))
         {
            goto done;
         }
      }
      else if (S_ISLNK(details.st_mode))
      {
         if (link == NULL || pgmoneta_json_put(response, "Link", (uintptr_t)link, ValueString))
         {
            goto done;
         }
      }
      else
      {
         goto done;
      }

      result = pgmoneta_json_to_string(response, FORMAT_JSON_COMPACT, NULL, 0);
      goto done;
   }

   fd = openat(parent, entry_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
   if (fd < 0 || fstat(fd, &details) != 0 || !S_ISREG(details.st_mode) || offset > details.st_size)
   {
      goto done;
   }

   count = (size_t)MIN(details.st_size - offset, CLUSTER_MAX_PAYLOAD);
   if (count > 0)
   {
      size_t position = 0;
      data = malloc(count);
      if (data == NULL)
      {
         goto done;
      }

      while (position < count)
      {
         ssize_t received = pread(fd, data + position, count - position, (off_t)(offset + position));
         if (received < 0 && errno == EINTR)
         {
            continue;
         }
         if (received <= 0)
         {
            goto done;
         }
         position += (size_t)received;
      }
   }

   if (pgmoneta_json_create(&response) ||
       pgmoneta_json_put(response, "Bytes", (uintptr_t)count, ValueUInt64) ||
       pgmoneta_json_put(response, "Offset", (uintptr_t)offset, ValueUInt64) ||
       pgmoneta_json_put(response, "Size", (uintptr_t)details.st_size, ValueUInt64))
   {
      goto done;
   }

   if (wal && pgmoneta_json_put(response, "Suffix", (uintptr_t)suffix, ValueString))
   {
      goto done;
   }

   if (wal && offset == 0)
   {
      char* wal_path = pgmoneta_format_and_append(NULL, "%s%s", wal_root, entry_name);
      int unavailable = wal_path == NULL || pgmoneta_create_sha512_file(wal_path, &checksum);

      free(wal_path);
      if (unavailable || pgmoneta_json_put(response, "Checksum", (uintptr_t)checksum, ValueString))
      {
         goto done;
      }
   }

   result = pgmoneta_json_to_string(response, FORMAT_JSON_COMPACT, NULL, 0);
   if (result != NULL)
   {
      *bytes = data;
      *length = count;
      data = NULL;
   }

done:
   if (fd >= 0)
   {
      close(fd);
   }
   if (parent >= 0)
   {
      close(parent);
   }
   if (backup_dir >= 0)
   {
      close(backup_dir);
   }
   if (directory >= 0)
   {
      close(directory);
   }
   free(wal_root);
   free(checksum);
   if (locked)
   {
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }
   free(link);
   free(backup);
   free(root);
   free(data);
   pgmoneta_json_destroy(response);
   pgmoneta_json_destroy(input);
   return result != NULL ? result : strdup(error);
}

void
pgmoneta_clustering_changed(int server)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config->cluster.port > 0 && config->common.servers[server].cluster_enabled &&
       config->common.servers[server].cluster_source[0] == '\0')
   {
      atomic_store(&config->cluster_notify, true);
   }
}

int
pgmoneta_clustering_serve(SSL_CTX* context, int fd)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   const char* identity;
   char header[CLUSTER_HEADER_SIZE];
   char request[CLUSTER_MAX_REQUEST + 1];
   char* response = NULL;
   char* payload = NULL;
   char* bytes = NULL;
   size_t length = 0;
   SSL* session = NULL;
   int64_t deadline = monotonic_milliseconds();
   int flags;
   int result = 1;
   size_t size;

   if (deadline < 0)
   {
      return 1;
   }
   deadline += CLUSTER_TIMEOUT_MS;
   flags = fcntl(fd, F_GETFL, 0);
   if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
   {
      goto done;
   }

   session = SSL_new(context);
   if (session == NULL || SSL_set_fd(session, fd) != 1)
   {
      goto done;
   }

   if (handshake(session, true, deadline) ||
       (identity = authorized_peer(session, &config->cluster)) == NULL ||
       transfer(session, false, header, sizeof(header), deadline) ||
       memcmp(header, cluster_magic, sizeof(cluster_magic)) != 0 ||
       header[7] != CLUSTER_REQUEST)
   {
      goto done;
   }

   size = pgmoneta_read_uint32(header + 8);
   if (size > CLUSTER_MAX_REQUEST)
   {
      goto done;
   }
   if (pgmoneta_read_uint16(header + 4) != CLUSTER_PROTOCOL_VERSION)
   {
      payload = "{\"Error\":\"Unsupported clustering protocol version\",\"Code\":2}";
   }
   else if (header[6] != CLUSTER_GET_SERVERS && header[6] != CLUSTER_GET_BACKUPS && header[6] != CLUSTER_GET_MANIFEST && header[6] != CLUSTER_GET_ENTRY && header[6] != CLUSTER_GET_WAL && header[6] != CLUSTER_NOTIFY)
   {
      payload = "{\"Error\":\"Unknown clustering command\",\"Code\":3}";
   }
   else if (size == 0 || transfer(session, false, request, size, deadline) ||
            memchr(request, '\0', size) != NULL)
   {
      payload = "{\"Error\":\"Invalid clustering request\",\"Code\":1}";
   }
   else if (header[6] == CLUSTER_GET_BACKUPS)
   {
      request[size] = '\0';
      response = backup_inventory(config, request);
      payload = response != NULL ? response : "{\"Error\":\"Could not list clustering backups\",\"Code\":6}";
   }
   else if (header[6] == CLUSTER_GET_MANIFEST || header[6] == CLUSTER_GET_ENTRY || header[6] == CLUSTER_GET_WAL)
   {
      request[size] = '\0';
      response = read_backup_entry(config, request, (uint8_t)header[6], &bytes, &length);
      payload = response != NULL ? response : "{\"Error\":\"Could not read clustering backup entry\",\"Code\":7}";
   }
   else if (header[6] == CLUSTER_NOTIFY && size == 2 && memcmp(request, "{}", 2) == 0)
   {
      for (int i = 0; i < config->common.number_of_servers; i++)
      {
         if (strcasecmp(config->common.servers[i].cluster_source, identity) == 0)
         {
            atomic_store(&config->cluster_refresh, true);
            break;
         }
      }
      payload = "{\"Accepted\":true}";
   }
   else if (header[6] == CLUSTER_GET_SERVERS && size == 2 && memcmp(request, "{}", 2) == 0)
   {
      response = server_inventory(config);
      payload = response != NULL ? response : "{\"Error\":\"Could not list clustering servers\",\"Code\":6}";
   }
   else
   {
      payload = "{\"Error\":\"Invalid clustering request\",\"Code\":1}";
   }

   size = strlen(payload);
   if (size > CLUSTER_MAX_PAYLOAD)
   {
      payload = "{\"Error\":\"Clustering response exceeds the size limit\",\"Code\":8}";
      size = strlen(payload);
      length = 0;
   }
   pgmoneta_write_uint16(header + 4, CLUSTER_PROTOCOL_VERSION);
   header[7] = CLUSTER_RESPONSE;
   pgmoneta_write_uint32(header + 8, (uint32_t)size);
   if (!transfer(session, true, header, sizeof(header), deadline) &&
       !transfer(session, true, payload, size, deadline))
   {
      if (length > 0)
      {
         header[7] = CLUSTER_DATA;
         pgmoneta_write_uint32(header + 8, (uint32_t)length);
         if (transfer(session, true, header, sizeof(header), deadline) ||
             transfer(session, true, bytes, length, deadline))
         {
            goto done;
         }
      }
      SSL_shutdown(session);
      result = 0;
   }

done:
   free(response);
   free(bytes);
   SSL_free(session);
   return result;
}

struct advertised_scope
{
   const char* owner;
   char name[MISC_LENGTH];
};

static int
connect_peer(struct clustering_peer* peer, int64_t deadline)
{
   struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
   struct addrinfo* addresses = NULL;
   char service[6];
   int fd = -1;

   snprintf(service, sizeof(service), "%u", peer->port);
   if (getaddrinfo(peer->host, service, &hints, &addresses) != 0)
   {
      return -1;
   }

   for (struct addrinfo* address = addresses; address != NULL; address = address->ai_next)
   {
      int flags;
      int64_t now = monotonic_milliseconds();

      if (now < 0 || now >= deadline)
      {
         break;
      }
      fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
      if (fd < 0)
      {
         continue;
      }

      flags = fcntl(fd, F_GETFL, 0);
      if (flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0)
      {
         int status = connect(fd, address->ai_addr, address->ai_addrlen);
         if (status == 0)
         {
            break;
         }
         if (errno == EINPROGRESS)
         {
            struct pollfd descriptor = {.fd = fd, .events = POLLOUT};
            int error;
            socklen_t length = sizeof(error);

            if (poll(&descriptor, 1, (int)(deadline - now)) > 0 &&
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0)
            {
               break;
            }
         }
      }
      close(fd);
      fd = -1;
   }
   freeaddrinfo(addresses);
   return fd;
}

static int
peer_request(SSL_CTX* context, struct clustering_peer* peer, uint8_t command, char* request, struct json** result, char* data, size_t* length)
{
   char header[CLUSTER_HEADER_SIZE] = {'P', 'G', 'M', 'C', 0, CLUSTER_PROTOCOL_VERSION, command, CLUSTER_REQUEST};
   size_t request_size = strlen(request);
   char* payload = NULL;
   SSL* session = NULL;
   struct json* response = NULL;
   int64_t deadline = monotonic_milliseconds();
   uint32_t size;
   int fd = -1;
   int status = 1;

   *result = NULL;
   if (length != NULL)
   {
      *length = 0;
   }
   if (deadline < 0 || request_size == 0 || request_size > CLUSTER_MAX_REQUEST)
   {
      goto done;
   }
   deadline += CLUSTER_TIMEOUT_MS;
   fd = connect_peer(peer, deadline);
   if (fd < 0)
   {
      goto done;
   }
   session = SSL_new(context);
   if (session == NULL || SSL_set_fd(session, fd) != 1)
   {
      goto done;
   }
   SSL_set_hostflags(session, CLUSTER_CERTIFICATE_FLAGS);
   if (SSL_set1_host(session, peer->identity) != 1 ||
       SSL_set_tlsext_host_name(session, peer->identity) != 1 ||
       handshake(session, false, deadline) || SSL_get_verify_result(session) != X509_V_OK)
   {
      goto done;
   }

   pgmoneta_write_uint32(header + 8, request_size);
   if (transfer(session, true, header, sizeof(header), deadline) ||
       transfer(session, true, request, request_size, deadline) ||
       transfer(session, false, header, sizeof(header), deadline) ||
       memcmp(header, cluster_magic, sizeof(cluster_magic)) != 0 ||
       pgmoneta_read_uint16(header + 4) != CLUSTER_PROTOCOL_VERSION ||
       header[6] != command || header[7] != CLUSTER_RESPONSE)
   {
      goto done;
   }

   size = pgmoneta_read_uint32(header + 8);
   if (size == 0 || size > CLUSTER_MAX_PAYLOAD)
   {
      goto done;
   }
   payload = malloc(size + 1);
   if (payload == NULL || transfer(session, false, payload, size, deadline) ||
       memchr(payload, '\0', size) != NULL)
   {
      goto done;
   }
   payload[size] = '\0';
   if (pgmoneta_json_parse_string(payload, &response) || response->type != JSONItem ||
       pgmoneta_json_contains_key(response, "Error"))
   {
      goto done;
   }
   if (data != NULL && length != NULL)
   {
      enum value_type type;
      int64_t bytes = (int64_t)pgmoneta_json_get_typed(response, "Bytes", &type);

      if (type == ValueNone && command == CLUSTER_GET_ENTRY && get_string(response, "Link") != NULL)
      {
         bytes = 0;
      }
      else if (type != ValueInt64 || bytes < 0 || bytes > CLUSTER_MAX_PAYLOAD)
      {
         goto done;
      }
      if (bytes > 0 &&
          (transfer(session, false, header, sizeof(header), deadline) ||
           memcmp(header, cluster_magic, sizeof(cluster_magic)) != 0 ||
           pgmoneta_read_uint16(header + 4) != CLUSTER_PROTOCOL_VERSION ||
           header[6] != command || header[7] != CLUSTER_DATA ||
           pgmoneta_read_uint32(header + 8) != (uint32_t)bytes ||
           transfer(session, false, data, (size_t)bytes, deadline)))
      {
         goto done;
      }
      *length = (size_t)bytes;
   }
   *result = response;
   response = NULL;
   status = 0;

done:
   pgmoneta_json_destroy(response);
   free(payload);
   SSL_free(session);
   if (fd >= 0)
   {
      close(fd);
   }
   return status;
}

static int
read_peer_scopes(SSL_CTX* context, struct clustering_peer* peer, struct advertised_scope* scopes, size_t* count)
{
   struct json* response = NULL;
   struct json* servers;
   struct json_iterator* iterator = NULL;
   enum value_type type;
   size_t received = 0;
   char* identity;
   int status = 1;

   *count = 0;
   if (peer_request(context, peer, CLUSTER_GET_SERVERS, "{}", &response, NULL, NULL))
   {
      goto done;
   }
   identity = get_string(response, "Id");
   servers = (struct json*)pgmoneta_json_get_typed(response, "Servers", &type);
   if (identity == NULL || strcasecmp(identity, peer->identity) != 0 || type != ValueJSON ||
       servers == NULL || (servers->type != JSONArray && servers->type != JSONUnknown))
   {
      goto done;
   }
   if (servers->type == JSONArray)
   {
      if (pgmoneta_json_iterator_create(servers, &iterator))
      {
         goto done;
      }

      while (pgmoneta_json_iterator_next(iterator))
      {
         const char* name;
         size_t length;
         if (received == NUMBER_OF_SERVERS || iterator->value->type != ValueString)
         {
            goto done;
         }
         name = (const char*)pgmoneta_value_data(iterator->value);
         length = strlen(name);
         if (length == 0 || length >= sizeof(scopes[received].name) ||
             strchr(name, '/') != NULL || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
         {
            goto done;
         }
         scopes[received].owner = peer->identity;
         memcpy(scopes[received].name, name, length + 1);
         received++;
      }
   }
   *count = received;
   status = 0;

done:
   pgmoneta_json_iterator_destroy(iterator);
   pgmoneta_json_destroy(response);
   return status;
}

struct receive_backup
{
   char label[CLUSTER_LABEL_LENGTH + 1];
   char parent[CLUSTER_LABEL_LENGTH + 1];
};

static int
entry_request(SSL_CTX* context, struct clustering_peer* peer, char* server, char* label,
              char* path, uint64_t offset, char* buffer, size_t* length, uint64_t* size, char** wal_hash, char** wal_suffix, char** link_target)
{
   struct json* request = NULL;
   struct json* response = NULL;
   char* payload = NULL;
   enum value_type type;
   int64_t total;
   int64_t position;
   int status = 1;

   if (pgmoneta_json_create(&request) ||
       pgmoneta_json_put(request, "Server", (uintptr_t)server, ValueString) ||
       pgmoneta_json_put(request, "Label", (uintptr_t)label, ValueString) ||
       pgmoneta_json_put(request, "Path", (uintptr_t)path, ValueString) ||
       pgmoneta_json_put(request, "Offset", (uintptr_t)offset, ValueUInt64))
   {
      goto done;
   }
   payload = pgmoneta_json_to_string(request, FORMAT_JSON_COMPACT, NULL, 0);
   if (payload == NULL || peer_request(context, peer, wal_hash != NULL ? CLUSTER_GET_WAL : CLUSTER_GET_ENTRY, payload, &response, buffer, length))
   {
      goto done;
   }
   if (link_target != NULL && offset == 0)
   {
      char* link = get_string(response, "Link");
      if (link != NULL)
      {
         if (valid_entry_path(link) && (*link_target = strdup(link)) != NULL)
         {
            status = 0;
         }
         goto done;
      }
   }
   total = (int64_t)pgmoneta_json_get_typed(response, "Size", &type);
   if (type != ValueInt64 || total < 0 || (uint64_t)total < offset || (uint64_t)total > *size ||
       *length != MIN((uint64_t)total - offset, CLUSTER_MAX_PAYLOAD))
   {
      goto done;
   }
   position = (int64_t)pgmoneta_json_get_typed(response, "Offset", &type);
   if (type != ValueInt64 || position < 0 || (uint64_t)position != offset)
   {
      goto done;
   }
   if (wal_suffix != NULL)
   {
      char* suffix = (char*)pgmoneta_json_get_typed(response, "Suffix", &type);
      if (type != ValueString || suffix == NULL || !valid_wal_suffix(suffix) ||
          (offset > 0 && strcmp(suffix, *wal_suffix) != 0))
      {
         goto done;
      }
      if (offset == 0 && (*wal_suffix = strdup(suffix)) == NULL)
      {
         goto done;
      }
   }
   if (wal_hash != NULL && offset == 0)
   {
      char* checksum = get_string(response, "Checksum");

      if (checksum == NULL || strlen(checksum) != 128 || strspn(checksum, "0123456789abcdefABCDEF") != 128 ||
          (*wal_hash = strdup(checksum)) == NULL)
      {
         goto done;
      }
   }
   *size = (uint64_t)total;
   status = 0;

done:
   free(payload);
   pgmoneta_json_destroy(request);
   pgmoneta_json_destroy(response);
   return status;
}

static int
fetch_file(SSL_CTX* context, struct clustering_peer* peer, char* server, char* label,
           char* path, char* destination, uint64_t limit, char* expected_hash, char** wal_suffix, unsigned int link_depth)
{
   char buffer[CLUSTER_MAX_PAYLOAD];
   char* hash = NULL;
   char* wal_hash = NULL;
   char* link_target = NULL;
   char* target_file = NULL;
   char* relative_link = NULL;
   FILE* file = NULL;
   size_t length;
   uint64_t offset = 0;
   uint64_t size = limit;
   int status = 1;

   if (pgmoneta_fopen_secure(destination, "wx", &file))
   {
      if (expected_hash != NULL && !pgmoneta_create_sha512_file(destination, &hash) &&
          strcasecmp(hash, expected_hash) == 0)
      {
         status = 0;
      }
      goto done;
   }

   do
   {
      uint64_t previous_size = size;
      if (entry_request(context, peer, server, label, path, offset, buffer, &length, &size,
                        wal_suffix != NULL ? &wal_hash : NULL, wal_suffix, expected_hash != NULL && link_depth < 4 ? &link_target : NULL))
      {
         goto done;
      }
      if (link_target != NULL)
      {
         size_t prefix = strlen(destination) - strlen(path);
         char* separator;

         if (fclose(file) != 0)
         {
            file = NULL;
            goto done;
         }
         file = NULL;
         target_file = pgmoneta_format_and_append(NULL, "%.*s%s", (int)prefix, destination, link_target);
         if (target_file == NULL || strcmp(target_file, destination) == 0 || unlink(destination) != 0)
         {
            goto done;
         }
         separator = strrchr(target_file, '/');
         *separator = '\0';
         if (pgmoneta_mkdir(target_file))
         {
            goto done;
         }
         *separator = '/';
         if (fetch_file(context, peer, server, label, link_target, target_file, limit, expected_hash, NULL, link_depth + 1))
         {
            goto done;
         }
         for (const char* component = path; *component != '\0'; component++)
         {
            if (*component == '/')
            {
               relative_link = pgmoneta_append(relative_link, "../");
            }
         }
         relative_link = pgmoneta_append(relative_link, link_target);
         if (relative_link != NULL && symlink(relative_link, destination) == 0)
         {
            status = 0;
         }
         goto done;
      }
      if ((offset > 0 && size != previous_size) || fwrite(buffer, 1, length, file) != length)
      {
         goto done;
      }
      offset += length;
   }
   while (offset < size);

   if (fflush(file) != 0 || fsync(fileno(file)) != 0)
   {
      goto done;
   }
   if (wal_suffix != NULL)
   {
      expected_hash = wal_hash;
   }
   if (expected_hash != NULL &&
       (pgmoneta_create_sha512_file(destination, &hash) || strcasecmp(hash, expected_hash) != 0))
   {
      goto done;
   }
   status = 0;

done:
   free(link_target);
   free(target_file);
   free(relative_link);
   free(wal_hash);
   free(hash);
   if (file != NULL && fclose(file) != 0)
   {
      status = 1;
   }
   return status;
}

static int
read_remote_inventory(SSL_CTX* context, struct clustering_peer* peer, char* server,
                      struct receive_backup* backups, size_t* count, int* wal_size)
{
   struct json* request = NULL;
   struct json* response = NULL;
   struct json* list;
   struct json_iterator* iterator = NULL;
   char* payload = NULL;
   char* advertised;
   enum value_type type;
   int status = 1;

   *count = 0;
   if (pgmoneta_json_create(&request) || pgmoneta_json_put(request, "Server", (uintptr_t)server, ValueString))
   {
      goto done;
   }
   payload = pgmoneta_json_to_string(request, FORMAT_JSON_COMPACT, NULL, 0);
   if (payload == NULL || peer_request(context, peer, CLUSTER_GET_BACKUPS, payload, &response, NULL, NULL))
   {
      goto done;
   }
   advertised = get_string(response, "Server");
   list = (struct json*)pgmoneta_json_get_typed(response, "Backups", &type);
   if (advertised == NULL || strcmp(advertised, server) != 0 || type != ValueJSON || list == NULL)
   {
      goto done;
   }
   int64_t segment_size = (int64_t)pgmoneta_json_get_typed(response, "WALSize", &type);
   if (type != ValueInt64 || segment_size < 0 || segment_size > 1024 * 1024 * 1024 ||
       (segment_size > 0 && (segment_size < 1024 * 1024 || (segment_size & (segment_size - 1)) != 0)))
   {
      goto done;
   }
   *wal_size = (int)segment_size;
   if (list->type == JSONUnknown)
   {
      status = 0;
      goto done;
   }
   if (list->type != JSONArray || pgmoneta_json_iterator_create(list, &iterator))
   {
      goto done;
   }
   while (pgmoneta_json_iterator_next(iterator))
   {
      struct json* item;
      char* label;
      char* parent;
      int64_t backup_type;

      if (*count >= CLUSTER_MAX_BACKUPS || iterator->value->type != ValueJSON)
      {
         goto done;
      }
      item = (struct json*)pgmoneta_value_data(iterator->value);
      label = get_string(item, "Label");
      parent = get_string(item, "Parent");
      backup_type = (int64_t)pgmoneta_json_get_typed(item, "Type", &type);
      if (label == NULL || !valid_label(label) || type != ValueInt64 ||
          (backup_type != TYPE_FULL && backup_type != TYPE_INCREMENTAL) ||
          (backup_type == TYPE_INCREMENTAL &&
           (parent == NULL || !valid_label(parent) || strcmp(parent, label) >= 0)))
      {
         goto done;
      }
      strcpy(backups[*count].label, label);
      if (backup_type == TYPE_INCREMENTAL)
      {
         strcpy(backups[*count].parent, parent);
      }
      (*count)++;
   }
   status = 0;

done:
   free(payload);
   pgmoneta_json_iterator_destroy(iterator);
   pgmoneta_json_destroy(request);
   pgmoneta_json_destroy(response);
   return status;
}

static int
compare_backup_labels(const void* first, const void* second)
{
   const struct receive_backup* a = first;
   const struct receive_backup* b = second;
   return strcmp(a->label, b->label);
}

static int
fetch_manifest_files(SSL_CTX* context, struct clustering_peer* peer, char* server,
                     char* label, char* stage, char* checksum_path, bool verify_only)
{
   FILE* checksums = fopen(checksum_path, "r");
   char line[4096];
   size_t count = 0;
   int status = 1;

   if (checksums == NULL)
   {
      return 1;
   }
   while (fgets(line, sizeof(line), checksums) != NULL)
   {
      char* expected = NULL;
      char* relative = NULL;
      char* destination = NULL;
      char* separator;
      int result;

      if (pgmoneta_parse_sha512_entry(line, &expected, &relative))
      {
         goto done;
      }
      if (strcmp(relative, "backup.info") == 0)
      {
         continue;
      }

      destination = pgmoneta_format_and_append(NULL, "%s/%s", stage, relative);
      if (destination == NULL)
      {
         goto done;
      }
      if (verify_only)
      {
         char* actual = NULL;
         result = pgmoneta_create_sha512_file(destination, &actual) || strcasecmp(actual, expected) != 0;
         free(actual);
      }
      else
      {
         separator = strrchr(destination, '/');
         *separator = '\0';
         result = pgmoneta_mkdir(destination);
         *separator = '/';
         if (!result)
         {
            uint64_t limit = strcmp(relative, "backup.manifest") == 0 ? 64ULL * 1024 * 1024 : 4ULL * 1024 * 1024 * 1024 * 1024;
            result = fetch_file(context, peer, server, label, relative, destination, limit, expected, NULL, 0);
         }
      }
      free(destination);
      if (result)
      {
         pgmoneta_log_debug("Could not verify clustered file %s in %s/%s", relative, server, label);
         goto done;
      }
      count++;
   }
   if (!ferror(checksums) && count > 0)
   {
      status = 0;
   }

done:
   fclose(checksums);
   return status;
}

static int
receive_wal(SSL_CTX* context, struct clustering_peer* peer, int server, char* name,
            struct backup* backup, char* stage, int wal_size)
{
   uint64_t start = ((uint64_t)backup->start_lsn_hi32 << 32) | backup->start_lsn_lo32;
   uint64_t end = ((uint64_t)backup->end_lsn_hi32 << 32) | backup->end_lsn_lo32;
   char* wal = NULL;
   char* segment = NULL;
   char* temporary = NULL;
   char* destination = NULL;
   char* suffix = NULL;
   struct stat details;
   char* incoming_hash = NULL;
   char* existing_hash = NULL;
   uint64_t first;
   uint64_t last;
   int status = 1;

   if (backup->wal[0] == '\0')
   {
      return 0;
   }
   if (wal_size == 0 || backup->start_timeline == 0 || backup->start_timeline != backup->end_timeline || end <= start)
   {
      goto done;
   }
   first = start / (uint64_t)wal_size;
   last = (end - 1) / (uint64_t)wal_size;
   if (last - first >= CLUSTER_MAX_WAL_SEGMENTS)
   {
      goto done;
   }
   wal = pgmoneta_get_server_wal(server);
   temporary = pgmoneta_format_and_append(NULL, "%s/.wal", stage);
   if (wal == NULL || temporary == NULL || pgmoneta_mkdir(wal))
   {
      goto done;
   }
   for (uint64_t number = first; number <= last; number++)
   {
      segment = pgmoneta_wal_file_name(backup->start_timeline, number, wal_size);
      if (segment == NULL || (number == first && strcmp(segment, backup->wal) != 0))
      {
         goto done;
      }
      if (fetch_file(context, peer, name, backup->label, segment, temporary,
                     (uint64_t)wal_size + (uint64_t)wal_size / 16 + 65536, NULL, &suffix, 0))
      {
         goto done;
      }
      if (*suffix == '\0' && (stat(temporary, &details) != 0 || details.st_size != wal_size))
      {
         goto done;
      }
      destination = pgmoneta_format_and_append(NULL, "%s%s%s", wal, segment, suffix);
      if (destination == NULL)
      {
         goto done;
      }
      if (link(temporary, destination) != 0 &&
          (errno != EEXIST || pgmoneta_create_sha512_file(temporary, &incoming_hash) ||
           pgmoneta_create_sha512_file(destination, &existing_hash) ||
           strcmp(incoming_hash, existing_hash) != 0))
      {
         goto done;
      }
      if (unlink(temporary) != 0)
      {
         goto done;
      }
      free(suffix);
      suffix = NULL;
      free(segment);
      segment = NULL;
      free(destination);
      destination = NULL;
      free(incoming_hash);
      incoming_hash = NULL;
      free(existing_hash);
      existing_hash = NULL;
   }
   status = 0;

done:
   if (status != 0)
   {
      pgmoneta_log_warn("Required WAL is missing or unsupported for cluster backup %s/%s", name, backup->label);
   }
   free(suffix);
   free(wal);
   free(segment);
   free(temporary);
   free(destination);
   free(incoming_hash);
   free(existing_hash);
   return status;
}

static int
sync_directory(char* path)
{
   int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
   int status = 1;

   if (directory >= 0)
   {
      status = fsync(directory) != 0;
      close(directory);
   }
   return status;
}

static int
stage_marker(const char* directory, const char* owner, bool create)
{
   char* path = pgmoneta_format_and_append(NULL, "%s/.cluster-receive", directory);
   FILE* file = NULL;
   char line[CLUSTERING_NAME_MAX + 2];
   int status = 1;

   if (path == NULL || pgmoneta_fopen_secure(path, create ? "wx" : "r", &file))
   {
      goto done;
   }
   if (create)
   {
      status = fputs(owner, file) < 0 || fflush(file) != 0 || fsync(fileno(file)) != 0;
   }
   else
   {
      status = fgets(line, sizeof(line), file) == NULL || strcasecmp(line, owner) != 0;
   }

done:
   if (file != NULL && fclose(file) != 0)
   {
      status = 1;
   }
   free(path);
   return status;
}

static void
clear_stages(int server, const char* owner)
{
   char* root = pgmoneta_get_server(server);
   DIR* directory = root != NULL ? opendir(root) : NULL;
   struct dirent* entry;

   if (directory != NULL)
   {
      while ((entry = readdir(directory)) != NULL)
      {
         struct stat details;
         char* path;

         if (strncmp(entry->d_name, ".cluster-receive-", 17) != 0 ||
             strlen(entry->d_name) != 17 + CLUSTER_LABEL_LENGTH + 7 ||
             fstatat(dirfd(directory), entry->d_name, &details, AT_SYMLINK_NOFOLLOW) != 0 ||
             !S_ISDIR(details.st_mode) || details.st_uid != geteuid() || (details.st_mode & 077) != 0)
         {
            continue;
         }
         path = pgmoneta_format_and_append(NULL, "%s%s", root, entry->d_name);
         if (path != NULL && stage_marker(path, owner, false) == 0)
         {
            pgmoneta_delete_directory(path);
         }
         free(path);
      }
      closedir(directory);
   }
   free(root);
}

static int
decode_control(const char* stage, char* source, const char* suffix, char* decoded)
{
   char encoded[MAX_PATH];
   char decrypted[MAX_PATH];
   size_t length = strlen(suffix);
   bool encrypted = length >= 4 && strcmp(suffix + length - 4, ".aes") == 0;
   int encoded_length = snprintf(encoded, sizeof(encoded), "%s/.control-input%s", stage, suffix);
   int decrypted_length = snprintf(decrypted, sizeof(decrypted), "%s/.control-plain%.*s", stage,
                                   (int)(length - (encrypted ? 4 : 0)), suffix);
   pid_t pid;
   pid_t child;
   int status;

   if (encoded_length < 0 || (size_t)encoded_length >= sizeof(encoded) ||
       decrypted_length < 0 || (size_t)decrypted_length >= sizeof(decrypted) ||
       pgmoneta_copy_file(source, encoded, NULL))
   {
      return 1;
   }
   pid = fork();
   if (pid < 0)
   {
      return 1;
   }
   if (pid == 0)
   {
      struct rlimit limit = {.rlim_cur = 65536, .rlim_max = 65536};
      int result = 0;
      if (setrlimit(RLIMIT_FSIZE, &limit) != 0)
      {
         _exit(1);
      }
      if (encrypted)
      {
         result = pgmoneta_decrypt_file(encoded, length == 4 ? decoded : decrypted, NULL);
      }
      if (!result && (!encrypted || length > 4))
      {
         result = pgmoneta_decompress_file(encrypted ? decrypted : encoded, decoded, COMPRESSION_NONE, NULL);
      }
      _exit(result);
   }
   do
   {
      child = waitpid(pid, &status, 0);
   }
   while (child < 0 && errno == EINTR);

   unlink(encoded);
   unlink(decrypted);
   return child != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

static int
backup_postgresql_identity(char* stage, struct backup* backup, uint64_t* identity, uint32_t* segment_size)
{
   char* base = pgmoneta_format_and_append(NULL, "%s/data/global/pg_control", stage);
   char* path = NULL;
   char* decoded = NULL;
   int result = 1;

   if (base == NULL)
   {
      goto done;
   }
   for (size_t i = 0; i < sizeof(wal_suffixes) / sizeof(wal_suffixes[0]); i++)
   {
      const char* suffix = wal_suffixes[i];
      struct stat details;
      free(path);
      path = pgmoneta_format_and_append(NULL, "%s%s", base, suffix);
      if (path == NULL)
      {
         goto done;
      }
      if (lstat(path, &details) != 0)
      {
         continue;
      }
      if (!S_ISREG(details.st_mode) || details.st_size <= 0 || details.st_size > 65536)
      {
         goto done;
      }
      if (*suffix == '\0')
      {
         result = pgmoneta_control_file_identity(backup->major_version, path, identity, segment_size);
      }
      else
      {
         decoded = pgmoneta_format_and_append(NULL, "%s/.control", stage);
         if (decoded != NULL && !decode_control(stage, path, suffix, decoded))
         {
            result = pgmoneta_control_file_identity(backup->major_version, decoded, identity, segment_size);
         }
      }
      break;
   }

done:
   if (decoded != NULL)
   {
      unlink(decoded);
   }
   free(base);
   free(path);
   free(decoded);
   return result;
}

static int
check_scope_identity(char* root, const char* peer, uint64_t system_identifier)
{
   char* path = pgmoneta_format_and_append(NULL, "%s.cluster-identity", root);
   char expected[CLUSTERING_NAME_MAX + 32];
   char recorded[sizeof(expected)];
   FILE* file = NULL;
   int status = 1;

   if (path == NULL)
   {
      return 1;
   }
   snprintf(expected, sizeof(expected), "%s %" PRIu64 "\n", peer, system_identifier);

   if (pgmoneta_fopen_secure(path, "wx", &file) == 0)
   {
      status = fputs(expected, file) < 0 || fflush(file) != 0 || fsync(fileno(file)) != 0;
   }
   else if (pgmoneta_fopen_secure(path, "r", &file) == 0)
   {
      status = fgets(recorded, sizeof(recorded), file) == NULL || strcmp(expected, recorded) != 0 ||
               fgetc(file) != EOF || ferror(file);
   }

   if (file != NULL && fclose(file) != 0)
   {
      status = 1;
   }
   free(path);
   return status;
}

static int
receive_directories(char* stage)
{
   char* manifest = pgmoneta_format_and_append(NULL, "%s/backup.manifest", stage);
   struct deque* directories = NULL;
   struct deque_iterator* iterator = NULL;
   int status = 1;

   if (manifest == NULL)
   {
      goto done;
   }
   if (!pgmoneta_exists(manifest))
   {
      status = 0;
      goto done;
   }
   if (pgmoneta_manifest_get_directories(manifest, &directories) ||
       pgmoneta_deque_iterator_create(directories, &iterator))
   {
      goto done;
   }
   while (pgmoneta_deque_iterator_next(iterator))
   {
      char* path = NULL;
      if (!valid_entry_path(iterator->tag))
      {
         goto done;
      }
      path = pgmoneta_format_and_append(NULL, "%s/data/%s", stage, iterator->tag);
      if (path == NULL || pgmoneta_mkdir(path))
      {
         free(path);
         goto done;
      }
      free(path);
   }
   status = 0;

done:
   pgmoneta_deque_iterator_destroy(iterator);
   pgmoneta_deque_destroy(directories);
   free(manifest);
   return status;
}

static int
recreate_tablespace(SSL_CTX* context, struct clustering_peer* peer, char* server, struct backup* backup,
                    uint64_t index, char* stage)
{
   const char* oid = backup->tablespaces_oids[index];
   const char* name = backup->tablespaces[index];
   char path[sizeof("data/pg_tblspc/") + 10];
   char buffer[CLUSTER_MAX_PAYLOAD];
   char* link_target = NULL;
   char* target = NULL;
   char* local_link = NULL;
   char* relative_link = NULL;
   size_t data_size = 0;
   uint64_t limit = 0;
   struct stat details;
   int status = 1;

   if (*oid == '\0' || strlen(oid) > 10 || strspn(oid, "0123456789") != strlen(oid) ||
       !valid_entry_path(name) || strchr(name, '/') != NULL)
   {
      return 1;
   }
   snprintf(path, sizeof(path), "data/pg_tblspc/%s", oid);
   if (entry_request(context, peer, server, backup->label, path, 0, buffer, &data_size, &limit,
                     NULL, NULL, &link_target) ||
       link_target == NULL || strcmp(link_target, name) != 0)
   {
      goto done;
   }

   target = pgmoneta_format_and_append(NULL, "%s/%s", stage, name);
   local_link = pgmoneta_format_and_append(NULL, "%s/%s", stage, path);
   relative_link = pgmoneta_format_and_append(NULL, "../../%s", name);
   if (target == NULL || local_link == NULL || relative_link == NULL)
   {
      goto done;
   }

   if (lstat(target, &details) != 0)
   {
      if (errno != ENOENT || lstat(local_link, &details) != 0 || !S_ISDIR(details.st_mode) ||
          rename(local_link, target) != 0)
      {
         goto done;
      }
   }
   else if (!S_ISDIR(details.st_mode))
   {
      goto done;
   }
   else if (lstat(local_link, &details) == 0)
   {
      if (!S_ISDIR(details.st_mode) || pgmoneta_delete_directory(local_link))
      {
         goto done;
      }
   }
   else if (errno != ENOENT)
   {
      goto done;
   }

   status = symlink(relative_link, local_link) != 0;

done:
   free(link_target);
   free(target);
   free(local_link);
   free(relative_link);
   return status;
}

static int
receive_tablespaces(SSL_CTX* context, struct clustering_peer* peer, char* server, struct backup* backup,
                    char* stage, char* checksums)
{
   if (backup->number_of_tablespaces == 0)
   {
      return 0;
   }
   for (uint64_t i = 0; i < backup->number_of_tablespaces; i++)
   {
      if (recreate_tablespace(context, peer, server, backup, i, stage))
      {
         return 1;
      }
   }
   return fetch_manifest_files(context, peer, server, backup->label, stage, checksums, true);
}

static bool
received_parent(int server, char* label, const char* owner)
{
   char* path = pgmoneta_get_server_backup_identifier(server, label);
   bool valid = path != NULL && stage_marker(path, owner, false) == 0 &&
                pgmoneta_is_backup_valid(server, label);
   free(path);
   return valid;
}

static int
receive_backup(SSL_CTX* context, struct clustering_peer* peer, int server, struct receive_backup* remote, int wal_size)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct server* target = &config->common.servers[server];
   char* root = pgmoneta_get_server(server);
   char* repository = pgmoneta_get_server_backup(server);
   char* destination = NULL;
   char* stage = NULL;
   char* info = NULL;
   char* checksums = NULL;
   char* confirmation = NULL;
   char* sha512 = NULL;
   struct backup* backup = NULL;
   struct stat details;
   bool owned = false;
   bool active = false;
   bool locked = false;
   uint64_t identity = 0;
   uint32_t segment_size = 0;
   int status = 1;

   if (root == NULL || repository == NULL || pgmoneta_mkdir(repository))
   {
      goto done;
   }
   destination = pgmoneta_format_and_append(NULL, "%s%s", repository, remote->label);
   if (destination == NULL)
   {
      goto done;
   }
   if (lstat(destination, &details) == 0)
   {
      if (S_ISDIR(details.st_mode) && stage_marker(destination, peer->identity, false) == 0)
      {
         status = 0;
      }
      else
      {
         pgmoneta_log_warn("Local copy conflicts with received backup %s/%s from %s",
                           target->name, remote->label, peer->identity);
      }
      goto done;
   }
   if (errno != ENOENT)
   {
      goto done;
   }
   if (remote->parent[0] != '\0' && !received_parent(server, remote->parent, peer->identity))
   {
      goto done;
   }
   stage = pgmoneta_format_and_append(NULL, "%s.cluster-receive-%s-XXXXXX", root, remote->label);
   if (stage == NULL || mkdtemp(stage) == NULL)
   {
      goto done;
   }
   owned = true;
   if (stage_marker(stage, peer->identity, true))
   {
      goto done;
   }
   info = pgmoneta_format_and_append(NULL, "%s/backup.info", stage);
   checksums = pgmoneta_format_and_append(NULL, "%s/backup.sha512", stage);
   confirmation = pgmoneta_format_and_append(NULL, "%s/.confirm", stage);
   if (info == NULL || checksums == NULL || confirmation == NULL ||
       fetch_file(context, peer, target->name, remote->label, "backup.info", info, 1024 * 1024, NULL, NULL, 0) ||
       pgmoneta_load_info_file(info, &backup) || backup->valid != VALID_TRUE ||
       strcmp(backup->label, remote->label) != 0 || strcmp(backup->parent_label, remote->parent) != 0 ||
       backup->type != (remote->parent[0] == '\0' ? TYPE_FULL : TYPE_INCREMENTAL) ||
       fetch_file(context, peer, target->name, remote->label, "backup.sha512", checksums, 512ULL * 1024 * 1024, NULL, NULL, 0) ||
       fetch_manifest_files(context, peer, target->name, remote->label, stage, checksums, false) ||
       receive_directories(stage) ||
       receive_tablespaces(context, peer, target->name, backup, stage, checksums) ||
       (backup->major_version > 0 &&
        (backup_postgresql_identity(stage, backup, &identity, &segment_size) ||
         (wal_size > 0 && segment_size != (uint32_t)wal_size))) ||
       receive_wal(context, peer, server, target->name, backup, stage, wal_size) ||
       pgmoneta_create_sha512_file(checksums, &sha512) ||
       fetch_file(context, peer, target->name, remote->label, "backup.sha512", confirmation, 512ULL * 1024 * 1024, sha512, NULL, 0) ||
       unlink(confirmation) != 0 || sync_directory(stage))
   {
      goto done;
   }

   if (!atomic_compare_exchange_strong(&target->repository, &active, true))
   {
      goto done;
   }
   locked = true;
   target->repository_pid = getpid();
   if ((identity > 0 && check_scope_identity(root, peer->identity, identity)) ||
       (remote->parent[0] != '\0' && !received_parent(server, remote->parent, peer->identity)) ||
       lstat(destination, &details) == 0 || errno != ENOENT ||
       rename(stage, destination) != 0)
   {
      goto done;
   }
   owned = false;
   if (sync_directory(repository) || sync_directory(root))
   {
      pgmoneta_log_warn("Could not sync repository directories for received backup %s/%s", target->name, remote->label);
      goto done;
   }
   pgmoneta_log_info("Received backup %s/%s from cluster peer %s", target->name, remote->label, peer->identity);
   status = 0;

done:
   if (locked)
   {
      target->repository_pid = 0;
      atomic_store(&target->repository, false);
   }
   if (owned)
   {
      pgmoneta_delete_directory(stage);
   }
   free(root);
   free(repository);
   free(destination);
   free(stage);
   free(info);
   free(checksums);
   free(confirmation);
   free(sha512);
   free(backup);
   return status;
}

static void
report_absent_backups(int server, char* name, struct receive_backup* remote, size_t count)
{
   char* root = pgmoneta_get_server_backup(server);
   struct backup** local = NULL;
   int items = 0;

   if (root != NULL && !pgmoneta_load_infos(root, &items, &local))
   {
      for (int i = 0; i < items; i++)
      {
         bool present = false;
         for (size_t j = 0; j < count; j++)
         {
            if (strcmp(local[i]->label, remote[j].label) == 0)
            {
               present = true;
               break;
            }
         }
         if (!present && local[i]->valid == VALID_TRUE)
         {
            pgmoneta_log_debug("Received backup %s/%s is absent from the source inventory and remains local",
                               name, local[i]->label);
         }
         free(local[i]);
      }
   }
   free(local);
   free(root);
}

static int
reconcile_backups(SSL_CTX* context, struct clustering_peer* peer, int server, char* name)
{
   struct receive_backup* backups = calloc(CLUSTER_MAX_BACKUPS, sizeof(struct receive_backup));
   size_t count;
   int wal_size = 0;
   int status = 1;

   if (backups == NULL)
   {
      return 1;
   }
   if (read_remote_inventory(context, peer, name, backups, &count, &wal_size))
   {
      goto done;
   }

   report_absent_backups(server, name, backups, count);
   qsort(backups, count, sizeof(struct receive_backup), compare_backup_labels);
   status = 0;
   for (size_t i = 0; i < count; i++)
   {
      if ((i > 0 && strcmp(backups[i - 1].label, backups[i].label) == 0) ||
          receive_backup(context, peer, server, &backups[i], wal_size))
      {
         pgmoneta_log_warn("Could not receive backup %s/%s from cluster peer %s", name, backups[i].label, peer->identity);
         status = 1;
         break;
      }
   }

done:
   free(backups);
   return status;
}

int
pgmoneta_clustering_discover(void)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct advertised_scope* scopes = NULL;
   SSL_CTX* context = NULL;
   size_t count = 0;
   bool failure = false;

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      if (config->common.servers[i].cluster_source[0] != '\0')
      {
         alarm(3600);
         clear_stages(i, config->common.servers[i].cluster_source);
      }
   }

   if (create_tls_context(config, false, &context))
   {
      return 1;
   }

   scopes = calloc((CLUSTERING_MAX_PEERS + 1) * NUMBER_OF_SERVERS, sizeof(struct advertised_scope));
   if (scopes == NULL)
   {
      SSL_CTX_free(context);
      return 1;
   }
   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      struct server* server = &config->common.servers[i];
      if (server->cluster_enabled && server->cluster_source[0] == '\0')
      {
         scopes[count].owner = config->cluster.identity;
         memcpy(scopes[count].name, server->name, sizeof(scopes[count].name));
         count++;
      }
   }

   bool notify = atomic_exchange(&config->cluster_notify, false);
   atomic_exchange(&config->cluster_refresh, false);
   for (int i = 0; i < config->cluster.number_of_peers; i++)
   {
      struct clustering_peer* peer = &config->cluster.peers[i];
      size_t discovered;
      if (notify)
      {
         struct json* response = NULL;
         if (peer_request(context, peer, CLUSTER_NOTIFY, "{}", &response, NULL, NULL))
         {
            pgmoneta_log_debug("Cluster notification did not reach %s", peer->identity);
         }
         pgmoneta_json_destroy(response);
      }

      if (read_peer_scopes(context, peer, scopes + count, &discovered))
      {
         pgmoneta_log_debug("Could not discover server scopes from cluster peer %s", peer->identity);
         failure = true;
         continue;
      }
      pgmoneta_log_debug("Cluster peer %s advertises %zu server scopes", peer->identity, discovered);
      count += discovered;
   }
   for (size_t i = 0; i < count; i++)
   {
      for (size_t j = 0; j < i; j++)
      {
         if (strcmp(scopes[i].name, scopes[j].name) == 0)
         {
            pgmoneta_log_warn("Conflicting advertisements for server %s from %s and %s",
                              scopes[i].name, scopes[i].owner, scopes[j].owner);
            failure = true;
            break;
         }
      }
   }
   if (!failure)
   {
      for (int i = 0; i < config->common.number_of_servers; i++)
      {
         struct server* target = &config->common.servers[i];
         bool available = false;

         if (target->cluster_source[0] == '\0')
         {
            continue;
         }
         for (size_t j = 0; j < count; j++)
         {
            if (strcmp(scopes[j].name, target->name) == 0 &&
                strcasecmp(scopes[j].owner, target->cluster_source) == 0)
            {
               available = true;
               break;
            }
         }
         if (!available)
         {
            pgmoneta_log_debug("Cluster source for %s did not advertise the scope", target->name);
            continue;
         }
         for (int j = 0; j < config->cluster.number_of_peers; j++)
         {
            struct clustering_peer* peer = &config->cluster.peers[j];
            if (strcasecmp(peer->identity, target->cluster_source) == 0 &&
                reconcile_backups(context, peer, i, target->name))
            {
               failure = true;
               break;
            }
         }
      }
   }
   free(scopes);
   SSL_CTX_free(context);
   return failure ? 1 : 0;
}
