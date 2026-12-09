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
#include <http.h>
#include <logging.h>
#include <network.h>
#include <deque.h>
#include <security.h>
#include <utils.h>

/* system */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

struct http_chunk_stream
{
   SSL* ssl;
   int socket;
   const char* prefetched;
   size_t prefetched_size;
   size_t prefetched_pos;
};

static void http_set_socket_timeouts(int socket);
static int http_wait(int socket, short events, time_t deadline);
static ssize_t http_write_bytes(SSL* ssl, int socket, char* buffer, size_t size);
static ssize_t http_chunk_read_some(struct http_chunk_stream* stream, char* dst, size_t max_len);
static int http_chunk_read_exact(struct http_chunk_stream* stream, char* dst, size_t len);
static int http_chunk_read_crlf(struct http_chunk_stream* stream);
static int http_chunk_read_line(struct http_chunk_stream* stream, char* line, size_t max_len);
static int http_parse_chunk_size(const char* line, size_t* chunk_size);
static int http_parse_header(char** header, struct http_response* http_response);
static int http_read_response_body(SSL* ssl, int socket, struct http_response* http_response);
static int http_read_response_header(SSL* ssl, int socket, char** header_text, struct http_response* http_response);
static int http_build_request(struct http* connection, struct http_request* request, char** full_request, size_t* full_request_size);
static bool http_request_has_header(struct http_request* request, char* name);
static char* http_get_header_value(struct deque* headers, const char* name);
static int http_remove_header(struct deque* headers, const char* name);
static bool http_contains_token_case(const char* header_value, const char* token);
static char* http_method_to_string(int method);
static int http_set_peer_verification(SSL* ssl, char* hostname);

int
pgmoneta_http_create(char* hostname, int port, bool secure, struct http** result)
{
   struct http* connection = NULL;
   int socket_fd = -1;
   SSL* ssl = NULL;
   SSL_CTX* ctx = NULL;

   if (hostname == NULL || result == NULL)
   {
      pgmoneta_log_error("Invalid parameters for HTTP connection");
      goto error;
   }

   pgmoneta_log_debug("Creating HTTP connection to %s:%d (secure: %d)", hostname, port, secure);

   connection = (struct http*)malloc(sizeof(struct http));
   if (connection == NULL)
   {
      pgmoneta_log_error("Failed to allocate HTTP connection structure");
      goto error;
   }

   memset(connection, 0, sizeof(struct http));

   if (pgmoneta_connect(hostname, port, &socket_fd))
   {
      pgmoneta_log_error("Failed to connect to %s:%d", hostname, port);
      goto error;
   }

   http_set_socket_timeouts(socket_fd);

   connection->socket = socket_fd;
   pgmoneta_copy_string(hostname, &connection->hostname);
   connection->port = port;
   connection->secure = secure;

   if (secure)
   {
      if (pgmoneta_create_ssl_ctx(true, &ctx))
      {
         pgmoneta_log_error("Failed to create SSL context");
         goto error;
      }

      if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) == 0)
      {
         pgmoneta_log_error("Failed to set minimum TLS version");
         goto error;
      }

      ssl = SSL_new(ctx);
      if (ssl == NULL)
      {
         pgmoneta_log_error("Failed to create SSL structure");
         goto error;
      }

      if (SSL_set_fd(ssl, socket_fd) == 0)
      {
         pgmoneta_log_error("Failed to set SSL file descriptor");
         goto error;
      }

      if (http_set_peer_verification(ssl, hostname))
      {
         goto error;
      }

      int connect_result;
      time_t deadline = time(NULL) + PGMONETA_HTTP_IO_TIMEOUT;
      do
      {
         connect_result = SSL_connect(ssl);

         if (connect_result != 1)
         {
            int err = SSL_get_error(ssl, connect_result);
            switch (err)
            {
               case SSL_ERROR_WANT_READ:
                  if (http_wait(socket_fd, POLLIN, deadline))
                  {
                     pgmoneta_log_error("SSL handshake with %s:%d timed out", hostname, port);
                     goto error;
                  }
                  continue;
               case SSL_ERROR_WANT_WRITE:
                  if (http_wait(socket_fd, POLLOUT, deadline))
                  {
                     pgmoneta_log_error("SSL handshake with %s:%d timed out", hostname, port);
                     goto error;
                  }
                  continue;
               default:
               {
                  long verify_result = SSL_get_verify_result(ssl);

                  if (verify_result != X509_V_OK)
                  {
                     pgmoneta_log_error("SSL certificate verification failed for %s: %s",
                                        hostname, X509_verify_cert_error_string(verify_result));
                  }
                  else
                  {
                     pgmoneta_log_error("SSL connection failed (%d): %s", err,
                                        ERR_error_string(ERR_get_error(), NULL));
                  }
                  goto error;
               }
            }
         }
      }
      while (connect_result != 1);

      if (SSL_get_verify_result(ssl) != X509_V_OK)
      {
         pgmoneta_log_error("SSL certificate verification failed for %s", hostname);
         goto error;
      }

      connection->ssl = ssl;
   }

   *result = connection;

   return PGMONETA_HTTP_STATUS_OK;

error:
   if (ssl != NULL)
   {
      SSL_free(ssl);
   }
   if (ctx != NULL)
   {
      SSL_CTX_free(ctx);
   }
   if (socket_fd != -1)
   {
      pgmoneta_disconnect(socket_fd);
   }
   if (connection != NULL)
   {
      free(connection->hostname);
      free(connection);
   }

   return PGMONETA_HTTP_STATUS_ERROR;
}

int
pgmoneta_http_request_create(int method, char* path, struct http_request** result)
{
   struct http_request* request = NULL;

   if (path == NULL || result == NULL)
   {
      pgmoneta_log_error("Invalid parameters for HTTP request");
      goto error;
   }

   request = (struct http_request*)malloc(sizeof(struct http_request));
   if (request == NULL)
   {
      pgmoneta_log_error("Failed to allocate HTTP request structure");
      goto error;
   }

   memset(request, 0, sizeof(struct http_request));

   request->method = method;
   request->path = NULL;
   if (pgmoneta_copy_string(path, &request->path))
   {
      pgmoneta_log_error("Failed to duplicate path string");
      goto error;
   }

   if (pgmoneta_deque_create(false, &request->payload.headers))
   {
      pgmoneta_log_error("Failed to create headers deque");
      goto error;
   }

   *result = request;

   return PGMONETA_HTTP_STATUS_OK;

error:
   if (request != NULL)
   {
      free(request->path);
      pgmoneta_deque_destroy(request->payload.headers);
      free(request);
   }
   return PGMONETA_HTTP_STATUS_ERROR;
}

int
pgmoneta_http_request_add_header(struct http_request* request, char* name, char* value)
{
   if (request == NULL || name == NULL || value == NULL)
   {
      pgmoneta_log_error("Invalid parameters for adding HTTP header");
      goto error;
   }

   if (request->payload.headers == NULL)
   {
      pgmoneta_log_error("Headers deque is NULL");
      goto error;
   }

   if (pgmoneta_deque_add(request->payload.headers, name, (uintptr_t)value, ValueString))
   {
      pgmoneta_log_error("Failed to add header to deque");
      goto error;
   }

   return PGMONETA_HTTP_STATUS_OK;

error:
   return PGMONETA_HTTP_STATUS_ERROR;
}

static char*
http_get_header_value(struct deque* headers, const char* name)
{
   struct deque_iterator* iter = NULL;
   char* value = NULL;

   if (headers == NULL || name == NULL || pgmoneta_deque_empty(headers))
   {
      return NULL;
   }

   if (pgmoneta_deque_iterator_create(headers, &iter))
   {
      return NULL;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      if (iter->tag != NULL && strcasecmp(iter->tag, name) == 0)
      {
         value = (char*)pgmoneta_value_data(iter->value);
         break;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);

   return value;
}

static int
http_remove_header(struct deque* headers, const char* name)
{
   int cnt = 0;
   struct deque_iterator* iter = NULL;

   if (headers == NULL || name == NULL || pgmoneta_deque_empty(headers))
   {
      return 0;
   }

   if (pgmoneta_deque_iterator_create(headers, &iter))
   {
      return 0;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      if (iter->tag != NULL && strcasecmp(iter->tag, name) == 0)
      {
         pgmoneta_deque_iterator_remove(iter);
         cnt++;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);

   return cnt;
}

char*
pgmoneta_http_request_get_header(struct http_request* request, char* name)
{
   if (request == NULL || name == NULL)
   {
      return NULL;
   }

   return http_get_header_value(request->payload.headers, name);
}

int
pgmoneta_http_request_update_header(struct http_request* request, char* name, char* value)
{
   if (request == NULL || name == NULL || value == NULL)
   {
      pgmoneta_log_error("Invalid parameters for updating HTTP header");
      goto error;
   }

   if (request->payload.headers == NULL)
   {
      pgmoneta_log_error("Headers deque is NULL");
      goto error;
   }

   if (http_remove_header(request->payload.headers, name) > 0)
   {
      pgmoneta_log_trace("Removed existing header: %s", name);
   }

   if (pgmoneta_deque_add(request->payload.headers, name, (uintptr_t)value, ValueString))
   {
      pgmoneta_log_error("Failed to add updated header to deque");
      goto error;
   }

   return PGMONETA_HTTP_STATUS_OK;

error:
   return PGMONETA_HTTP_STATUS_ERROR;
}

int
pgmoneta_http_request_remove_header(struct http_request* request, char* name)
{
   if (request == NULL || name == NULL)
   {
      pgmoneta_log_error("Invalid parameters for removing HTTP header");
      goto error;
   }

   if (request->payload.headers == NULL)
   {
      pgmoneta_log_error("Headers deque is NULL");
      goto error;
   }

   int removed = http_remove_header(request->payload.headers, name);
   if (removed == 0)
   {
      pgmoneta_log_debug("Header not found for removal: %s", name);
   }

   return PGMONETA_HTTP_STATUS_OK;

error:
   return PGMONETA_HTTP_STATUS_ERROR;
}

int
pgmoneta_http_set_data(struct http_request* request, void* data, size_t size)
{
   if (request == NULL)
   {
      pgmoneta_log_error("Invalid request parameter");
      goto error;
   }

   if (request->payload.data != NULL)
   {
      free(request->payload.data);
      request->payload.data = NULL;
      request->payload.data_size = 0;
   }

   if (data != NULL && size > 0)
   {
      request->payload.data = malloc(size);
      if (request->payload.data == NULL)
      {
         pgmoneta_log_error("Failed to allocate memory for request data");
         goto error;
      }

      memcpy(request->payload.data, data, size);
      request->payload.data_size = size;
   }

   return PGMONETA_HTTP_STATUS_OK;

error:
   return PGMONETA_HTTP_STATUS_ERROR;
}

char*
pgmoneta_http_get_response_header(struct http_response* response, char* name)
{
   if (response == NULL || name == NULL)
   {
      return NULL;
   }

   return http_get_header_value(response->payload.headers, name);
}

int
pgmoneta_http_invoke(struct http* connection, struct http_request* request, struct http_response** response)
{
   char* full_request = NULL;
   size_t full_request_size = 0;
   char* header_text = NULL;
   struct http_response* http_response = NULL;
   int status;

   if (connection == NULL || request == NULL || response == NULL)
   {
      pgmoneta_log_error("Invalid parameters for HTTP invoke");
      goto error;
   }

   bool response_owned = false;
   pgmoneta_log_trace("Invoking HTTP request");

   if (*response != NULL)
   {
      http_response = *response;
   }
   else
   {
      http_response = (struct http_response*)malloc(sizeof(struct http_response));
      if (http_response == NULL)
      {
         pgmoneta_log_error("Failed to allocate HTTP response structure");
         goto error;
      }
      memset(http_response, 0, sizeof(struct http_response));
      response_owned = true;
   }

   if (http_build_request(connection, request, &full_request, &full_request_size))
   {
      pgmoneta_log_error("Failed to build HTTP request");
      goto error;
   }

   if (request->read_cb != NULL)
   {
      char stream_buffer[8192];
      ssize_t n;

      if (http_write_bytes(connection->ssl, connection->socket, full_request, full_request_size) < 0)
      {
         pgmoneta_log_error("Failed to send HTTP headers for streaming request");
         goto error;
      }
      while ((n = (ssize_t)request->read_cb(stream_buffer, sizeof(stream_buffer), request->read_userdata)) > 0)
      {
         if (http_write_bytes(connection->ssl, connection->socket, stream_buffer, (size_t)n) < 0)
         {
            pgmoneta_log_error("Failed to stream HTTP request body");
            goto error;
         }
      }
   }
   else
   {
      /* No retry: after a partial write the stream is in an unknown state,
       * and resending would corrupt the request. */
      if (http_write_bytes(connection->ssl, connection->socket, full_request, full_request_size) < 0)
      {
         pgmoneta_log_error("Failed to send HTTP request");
         goto error;
      }
   }

   status = http_read_response_header(connection->ssl, connection->socket, &header_text, http_response);
   if (status != MESSAGE_STATUS_OK)
   {
      pgmoneta_log_error("Failed to read HTTP response header");
      goto error;
   }
   status = http_parse_header(&header_text, http_response);
   if (status != PGMONETA_HTTP_STATUS_OK)
   {
      pgmoneta_log_error("Failed to parse HTTP response header");
      goto error;
   }
   /* A HEAD response carries the same headers as GET but no body. Reading
    * Content-Length bytes would block waiting for data that never arrives. */
   if (request->method != PGMONETA_HTTP_HEAD)
   {
      status = http_read_response_body(connection->ssl, connection->socket, http_response);
      if (status != MESSAGE_STATUS_OK)
      {
         pgmoneta_log_error("Failed to read HTTP response body");
         goto error;
      }
   }

   *response = http_response;

   free(full_request);
   free(header_text);

   return PGMONETA_HTTP_STATUS_OK;

error:
   free(full_request);
   free(header_text);
   if (http_response != NULL && response_owned)
   {
      pgmoneta_http_response_destroy(http_response);
   }

   return PGMONETA_HTTP_STATUS_ERROR;
}

int
pgmoneta_http_request_destroy(struct http_request* request)
{
   if (request != NULL)
   {
      free(request->path);
      pgmoneta_deque_destroy(request->payload.headers);
      free(request->payload.data);
      free(request);
   }

   return PGMONETA_HTTP_STATUS_OK;
}

int
pgmoneta_http_response_destroy(struct http_response* response)
{
   if (response != NULL)
   {
      pgmoneta_deque_destroy(response->payload.headers);
      free(response->payload.data);
      free(response);
   }

   return PGMONETA_HTTP_STATUS_OK;
}

int
pgmoneta_http_destroy(struct http* connection)
{
   if (connection != NULL)
   {
      if (connection->ssl != NULL)
      {
         pgmoneta_close_ssl(connection->ssl);
      }

      if (connection->socket != -1)
      {
         pgmoneta_disconnect(connection->socket);
      }

      free(connection->hostname);
      free(connection);
   }

   return PGMONETA_HTTP_STATUS_OK;
}

static void
http_set_socket_timeouts(int socket)
{
   struct timeval tv;

   /* Bound each blocking read()/write() so a stalled peer cannot block forever;
    * http_wait() then enforces the overall inactivity deadline. */
   tv.tv_sec = PGMONETA_HTTP_IO_TIMEOUT;
   tv.tv_usec = 0;

   if (setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, (char*)&tv, sizeof(tv)) == -1)
   {
      pgmoneta_log_debug("Could not set SO_RCVTIMEO on %d: %s", socket, strerror(errno));
      errno = 0;
   }

   if (setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, (char*)&tv, sizeof(tv)) == -1)
   {
      pgmoneta_log_debug("Could not set SO_SNDTIMEO on %d: %s", socket, strerror(errno));
      errno = 0;
   }
}

/**
 * Wait until the socket is ready for the given events or the deadline passes.
 * @return 0 when ready, 1 on timeout or error
 */
static int
http_wait(int socket, short events, time_t deadline)
{
   struct pollfd pfd;
   time_t now;
   int ret;

   while (1)
   {
      now = time(NULL);
      if (now >= deadline)
      {
         pgmoneta_log_error("HTTP connection timed out after %d seconds of inactivity", PGMONETA_HTTP_IO_TIMEOUT);
         return 1;
      }

      pfd.fd = socket;
      pfd.events = events;
      pfd.revents = 0;

      ret = poll(&pfd, 1, (int)((deadline - now) * 1000));

      if (ret > 0)
      {
         /* Readiness, or an error/hangup the next I/O call will report */
         return 0;
      }

      if (ret < 0 && errno != EINTR)
      {
         pgmoneta_log_debug("poll failed on %d: %s", socket, strerror(errno));
         errno = 0;
         return 1;
      }

      errno = 0;
   }
}

static ssize_t
http_read_bytes(SSL* ssl, int socket, char* buffer, size_t size)
{
   ssize_t bytes_read;
   time_t deadline = time(NULL) + PGMONETA_HTTP_IO_TIMEOUT;

   while (1)
   {
      if (ssl)
      {
         bytes_read = SSL_read(ssl, buffer, size);
         if (bytes_read <= 0)
         {
            int err = SSL_get_error(ssl, bytes_read);
            if (err == SSL_ERROR_WANT_READ)
            {
               if (http_wait(socket, POLLIN, deadline))
                  goto error;
               continue;
            }
            if (err == SSL_ERROR_WANT_WRITE)
            {
               if (http_wait(socket, POLLOUT, deadline))
                  goto error;
               continue;
            }
            if (err == SSL_ERROR_ZERO_RETURN)
               break;
            ERR_clear_error();
            goto error;
         }
      }
      else
      {
         bytes_read = read(socket, buffer, size);
         if (bytes_read == 0)
            break;
         if (bytes_read < 0)
         {
            if (errno == EINTR)
            {
               errno = 0;
               continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
               errno = 0;
               if (http_wait(socket, POLLIN, deadline))
                  goto error;
               continue;
            }
            goto error;
         }
      }
      return bytes_read;
   }
   return 0;
error:
   return -1;
}

/**
 * Write the whole buffer, failing if no progress is made for
 * PGMONETA_HTTP_IO_TIMEOUT seconds.
 * @return the number of bytes written, or -1 on error or timeout
 */
static ssize_t
http_write_bytes(SSL* ssl, int socket, char* buffer, size_t size)
{
   size_t offset = 0;
   ssize_t n;
   time_t deadline = time(NULL) + PGMONETA_HTTP_IO_TIMEOUT;

   while (offset < size)
   {
      if (ssl)
      {
         n = SSL_write(ssl, buffer + offset, (int)(size - offset));
         if (n <= 0)
         {
            int err = SSL_get_error(ssl, (int)n);
            if (err == SSL_ERROR_WANT_WRITE)
            {
               if (http_wait(socket, POLLOUT, deadline))
                  return -1;
               continue;
            }
            if (err == SSL_ERROR_WANT_READ)
            {
               if (http_wait(socket, POLLIN, deadline))
                  return -1;
               continue;
            }
            pgmoneta_log_debug("SSL_write failed on %d: %d", socket, err);
            ERR_clear_error();
            return -1;
         }
      }
      else
      {
         n = write(socket, buffer + offset, size - offset);
         if (n < 0)
         {
            if (errno == EINTR)
            {
               errno = 0;
               continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
               errno = 0;
               if (http_wait(socket, POLLOUT, deadline))
                  return -1;
               continue;
            }
            pgmoneta_log_debug("write failed on %d: %s", socket, strerror(errno));
            errno = 0;
            return -1;
         }
      }

      offset += (size_t)n;
      /* Progress was made: restart the inactivity deadline */
      deadline = time(NULL) + PGMONETA_HTTP_IO_TIMEOUT;
   }

   return (ssize_t)offset;
}

static int
http_read_response_header(SSL* ssl, int socket,
                          char** header_text,
                          struct http_response* http_response)
{
   char buffer[8192];
   ssize_t bytes_read;
   size_t total = 0;
   char* end = NULL;
   char* header_str = NULL;

   // read to the buffer
   while (!end)
   {
      bytes_read = http_read_bytes(ssl, socket, buffer, sizeof(buffer) - 1);
      if (bytes_read < 0)
      {
         goto error;
      }

      if (bytes_read == 0)
      {
         // Unexpected EOF before we received the complete header delimiter.
         goto error;
      }

      header_str = pgmoneta_append_bytes(header_str, buffer, (size_t)bytes_read, total);
      if (header_str == NULL)
      {
         goto error;
      }
      total += (size_t)bytes_read;

      if (total > MAX_HEADER_SIZE)
      {
         goto error;
      }

      end = strstr(header_str, "\r\n\r\n");
   }

   // store the rest as body/data of the http request
   // add 4 bytes for the \r\n\r\n CLRF
   size_t header_len = (end - header_str) + 4;
   size_t extra = total - header_len;

   if (extra > 0)
   {
      http_response->payload.data = malloc(extra + 1);
      if (!http_response->payload.data)
      {
         goto error;
      }
      memcpy(http_response->payload.data, header_str + header_len, extra);
      ((char*)http_response->payload.data)[extra] = '\0';
      http_response->payload.data_size = extra;
   }

   header_str[header_len] = '\0';
   *header_text = header_str;
   return MESSAGE_STATUS_OK;
error:
   free(header_str);
   return MESSAGE_STATUS_ERROR;
}

static ssize_t
http_chunk_read_some(struct http_chunk_stream* stream, char* dst, size_t max_len)
{
   if (stream->prefetched_pos < stream->prefetched_size)
   {
      size_t remaining = stream->prefetched_size - stream->prefetched_pos;
      size_t n = max_len < remaining ? max_len : remaining;

      memcpy(dst, stream->prefetched + stream->prefetched_pos, n);
      stream->prefetched_pos += n;
      return (ssize_t)n;
   }

   return http_read_bytes(stream->ssl, stream->socket, dst, max_len);
}

static int
http_chunk_read_exact(struct http_chunk_stream* stream, char* dst, size_t len)
{
   size_t offset = 0;

   while (offset < len)
   {
      ssize_t n = http_chunk_read_some(stream, dst + offset, len - offset);
      if (n <= 0)
      {
         return MESSAGE_STATUS_ERROR;
      }
      offset += (size_t)n;
   }

   return MESSAGE_STATUS_OK;
}

static int
http_chunk_read_crlf(struct http_chunk_stream* stream)
{
   char crlf[2];

   if (http_chunk_read_exact(stream, crlf, sizeof(crlf)) != MESSAGE_STATUS_OK)
   {
      return MESSAGE_STATUS_ERROR;
   }

   if (crlf[0] != '\r' || crlf[1] != '\n')
   {
      return MESSAGE_STATUS_ERROR;
   }

   return MESSAGE_STATUS_OK;
}

static int
http_chunk_read_line(struct http_chunk_stream* stream, char* line, size_t max_len)
{
   size_t pos = 0;
   bool saw_cr = false;

   if (stream == NULL || line == NULL || max_len == 0)
   {
      return MESSAGE_STATUS_ERROR;
   }

   while (1)
   {
      char c = 0;
      ssize_t n = http_chunk_read_some(stream, &c, 1);

      if (n <= 0)
      {
         return MESSAGE_STATUS_ERROR;
      }

      if (saw_cr)
      {
         if (c != '\n')
         {
            return MESSAGE_STATUS_ERROR;
         }
         line[pos] = '\0';
         return MESSAGE_STATUS_OK;
      }

      if (c == '\r')
      {
         saw_cr = true;
         continue;
      }

      if (c == '\n')
      {
         return MESSAGE_STATUS_ERROR;
      }

      if (pos >= max_len - 1)
      {
         return MESSAGE_STATUS_ERROR;
      }

      line[pos++] = c;
   }
}

static int
http_parse_chunk_size(const char* line, size_t* chunk_size)
{
   const char* p = line;
   size_t value = 0;

   if (line == NULL || chunk_size == NULL)
   {
      return MESSAGE_STATUS_ERROR;
   }

   while (isxdigit((unsigned char)*p))
   {
      unsigned int digit;
      unsigned char c = (unsigned char)*p;

      if (c >= '0' && c <= '9')
      {
         digit = (unsigned int)(c - '0');
      }
      else if (c >= 'a' && c <= 'f')
      {
         digit = (unsigned int)(c - 'a' + 10);
      }
      else
      {
         digit = (unsigned int)(c - 'A' + 10);
      }

      if (value > (SIZE_MAX - digit) / 16)
      {
         return MESSAGE_STATUS_ERROR;
      }

      value = value * 16 + digit;
      p++;
   }

   if (p == line)
   {
      return MESSAGE_STATUS_ERROR;
   }

   /* Allow optional BWS before a chunk extension (';') or end of line */
   while (*p == ' ' || *p == '\t')
   {
      p++;
   }

   if (*p != '\0' && *p != ';')
   {
      return MESSAGE_STATUS_ERROR;
   }

   *chunk_size = value;
   return MESSAGE_STATUS_OK;
}

static int
http_read_chunked_body(SSL* ssl, int socket, struct http_response* http_response)
{
   char buffer[8192];
   char line[4096];
   char* prefetched = (char*)http_response->payload.data;
   struct http_chunk_stream stream = {
      .ssl = ssl,
      .socket = socket,
      .prefetched = prefetched,
      .prefetched_size = http_response->payload.data_size,
      .prefetched_pos = 0,
   };

   // body bytes may already be buffered while reading headers; chunk decode
   // from those bytes first, then continue reading from the socket.
   http_response->payload.data = NULL;
   http_response->payload.data_size = 0;

   while (1)
   {
      size_t chunk_size = 0;
      size_t chunk_read = 0;

      if (http_chunk_read_line(&stream, line, sizeof(line)) != MESSAGE_STATUS_OK)
      {
         goto error;
      }

      if (http_parse_chunk_size(line, &chunk_size) != MESSAGE_STATUS_OK)
      {
         goto error;
      }

      if (chunk_size == 0)
      {
         /* Consume optional trailer fields terminated by an empty CRLF line */
         while (1)
         {
            if (http_chunk_read_line(&stream, line, sizeof(line)) != MESSAGE_STATUS_OK)
            {
               goto error;
            }
            if (line[0] == '\0')
            {
               break;
            }
            if (strchr(line, ':') == NULL)
            {
               goto error;
            }
         }
         break;
      }

      while (chunk_read < chunk_size)
      {
         size_t to_read = chunk_size - chunk_read;
         ssize_t bytes_read;

         if (to_read > sizeof(buffer) - 1)
         {
            to_read = sizeof(buffer) - 1;
         }

         bytes_read = http_chunk_read_some(&stream, buffer, to_read);
         if (bytes_read <= 0)
         {
            goto error;
         }

         if (http_response->write_cb != NULL)
         {
            if (http_response->write_cb(buffer, (size_t)bytes_read, http_response->write_userdata) != (size_t)bytes_read)
            {
               goto error;
            }
         }
         else
         {
            http_response->payload.data = pgmoneta_append_bytes(http_response->payload.data, buffer, (size_t)bytes_read, http_response->payload.data_size);
            http_response->payload.data_size += (size_t)bytes_read;
         }

         chunk_read += (size_t)bytes_read;
      }

      if (http_chunk_read_crlf(&stream) != MESSAGE_STATUS_OK)
      {
         goto error;
      }
   }

   free(prefetched);
   return MESSAGE_STATUS_OK;
error:
   free(prefetched);
   return MESSAGE_STATUS_ERROR;
}

static int
http_read_content_length_body(SSL* ssl, int socket, struct http_response* http_response, size_t content_length)
{
   char buffer[8192];
   ssize_t bytes_read;
   char* prefetched = (char*)http_response->payload.data;
   size_t prefetched_size = http_response->payload.data_size;
   size_t remaining;

   if (prefetched_size > content_length)
   {
      goto error;
   }

   if (http_response->write_cb != NULL && prefetched_size > 0)
   {
      if (http_response->write_cb(prefetched, prefetched_size, http_response->write_userdata) != prefetched_size)
      {
         free(prefetched);
         http_response->payload.data = NULL;
         http_response->payload.data_size = 0;
         goto error;
      }
      free(prefetched);
      http_response->payload.data = NULL;
      http_response->payload.data_size = 0;
   }

   remaining = content_length - prefetched_size;

   while (remaining > 0)
   {
      size_t to_read = remaining > sizeof(buffer) - 1 ? sizeof(buffer) - 1 : remaining;

      bytes_read = http_read_bytes(ssl, socket, buffer, to_read);
      if (bytes_read <= 0)
         goto error;

      if (http_response->write_cb != NULL)
      {
         if (http_response->write_cb(buffer, bytes_read, http_response->write_userdata) != (size_t)bytes_read)
            goto error;
      }
      else
      {
         http_response->payload.data = pgmoneta_append_bytes(http_response->payload.data, buffer, bytes_read, http_response->payload.data_size);
         http_response->payload.data_size += bytes_read;
      }
      remaining -= bytes_read;
   }

   return MESSAGE_STATUS_OK;
error:
   return MESSAGE_STATUS_ERROR;
}
static int
http_read_EOF_body(SSL* ssl, int socket, struct http_response* http_response)
{
   char buffer[8192];
   ssize_t bytes_read;

   if (http_response->write_cb != NULL && http_response->payload.data_size > 0)
   {
      if (http_response->write_cb(http_response->payload.data, http_response->payload.data_size, http_response->write_userdata) != http_response->payload.data_size)
      {
         free(http_response->payload.data);
         http_response->payload.data = NULL;
         http_response->payload.data_size = 0;
         goto error;
      }
      free(http_response->payload.data);
      http_response->payload.data = NULL;
      http_response->payload.data_size = 0;
   }

   while (1)
   {
      size_t to_read = sizeof(buffer) - 1;

      bytes_read = http_read_bytes(ssl, socket, buffer, to_read);
      if (bytes_read < 0)
         goto error;
      if (bytes_read == 0)
         break;

      if (http_response->write_cb != NULL)
      {
         if (http_response->write_cb(buffer, bytes_read, http_response->write_userdata) != (size_t)bytes_read)
            goto error;
      }
      else
      {
         http_response->payload.data = pgmoneta_append_bytes(http_response->payload.data, buffer, bytes_read, http_response->payload.data_size);
         http_response->payload.data_size += bytes_read;
      }
   }

   return MESSAGE_STATUS_OK;
error:
   return MESSAGE_STATUS_ERROR;
}

static bool
http_contains_token_case(const char* header_value, const char* token)
{
   if (header_value == NULL || token == NULL)
   {
      return false;
   }

   size_t token_len = strlen(token);
   size_t header_len = strlen(header_value);

   if (header_len < token_len)
   {
      return false;
   }

   for (size_t i = 0; i <= header_len - token_len; i++)
   {
      if (strncasecmp(&header_value[i], token, token_len) == 0)
      {
         return true;
      }
   }

   return false;
}

static int
http_read_response_body(SSL* ssl, int socket, struct http_response* http_response)
{
   if (!http_response)
   {
      return MESSAGE_STATUS_ERROR;
   }

   char* transfer_encoding = pgmoneta_http_get_response_header(http_response, "Transfer-Encoding");
   char* cl_str = pgmoneta_http_get_response_header(http_response, "Content-Length");

   // handle chunked transfer_encoding
   if (transfer_encoding && http_contains_token_case(transfer_encoding, "chunked"))
   {
      return http_read_chunked_body(ssl, socket, http_response);
   }

   // handle content length
   if (cl_str)
   {
      size_t content_length = strtoul(cl_str, NULL, 10);
      return http_read_content_length_body(ssl, socket, http_response, content_length);
   }

   return http_read_EOF_body(ssl, socket, http_response);
}

static int
http_parse_header(char** header_text, struct http_response* http_response)
{
   char* p = NULL;
   char* original = NULL;
   int result = PGMONETA_HTTP_STATUS_ERROR;

   if (!header_text || !*header_text || !http_response)
   {
      pgmoneta_log_error("Invalid parameters for parsing HTTP header");
      goto error;
   }

   if (pgmoneta_deque_create(false, &http_response->payload.headers))
   {
      pgmoneta_log_error("Failed to create headers deque for response");
      goto error;
   }

   // make a copy to work on
   if (pgmoneta_copy_string(*header_text, &original))
   {
      pgmoneta_log_error("Failed to duplicate header text");
      goto error;
   }
   p = original;

   // parse the status line
   char* line_end = strstr(p, "\r\n");
   if (!line_end)
      goto cleanup;

   *line_end = '\0';

   if (sscanf(p, "HTTP/%*s %d", &http_response->status_code) != 1)
      goto cleanup;

   p = line_end + 2;
   //parse headers
   while (1)
   {
      line_end = strstr(p, "\r\n");
      if (!line_end)
         goto cleanup;

      if (line_end == p)
      {
         result = PGMONETA_HTTP_STATUS_OK;
         break;
      }

      *line_end = '\0';

      char* colon = strchr(p, ':');
      if (!colon)
         goto cleanup;

      *colon = '\0';

      char* key = p;
      char* value = colon + 1;

      while (*value == ' ' || *value == '\t')
         value++;

      if (pgmoneta_deque_add(http_response->payload.headers, key, (uintptr_t)value, ValueString))
      {
         pgmoneta_log_warn("Failed to add header key %s with value %s", key, value);
      }
      p = line_end + 2;
   }

cleanup:
   free(original);

   if (result != PGMONETA_HTTP_STATUS_OK)
   {
      pgmoneta_deque_destroy(http_response->payload.headers);
      http_response->payload.headers = NULL;
   }

   return result;
error:
   pgmoneta_deque_destroy(http_response->payload.headers);
   return PGMONETA_HTTP_STATUS_ERROR;
}

static bool
http_request_has_header(struct http_request* request, char* name)
{
   if (request == NULL || name == NULL)
   {
      return false;
   }

   return http_get_header_value(request->payload.headers, name) != NULL;
}

static int
http_build_request(struct http* connection, struct http_request* request, char** full_request, size_t* full_request_size)
{
   char* method_str = NULL;
   char* request_line = NULL;
   char* headers = NULL;
   char* user_agent = NULL;
   char content_length[32];
   size_t header_len = 0;
   size_t total_len = 0;

   if (connection == NULL || request == NULL || full_request == NULL || full_request_size == NULL)
   {
      pgmoneta_log_error("Invalid parameters for HTTP build request");
      goto error;
   }

   method_str = http_method_to_string(request->method);
   if (method_str == NULL)
   {
      pgmoneta_log_error("Invalid HTTP method: %d", request->method);
      goto error;
   }

   request_line = pgmoneta_append(request_line, method_str);
   request_line = pgmoneta_append(request_line, " ");
   request_line = pgmoneta_append(request_line, request->path);
   request_line = pgmoneta_append(request_line, " HTTP/1.1\r\n");

   /* A request carries exactly one Host header (RFC 9112), and servers
    * answer a second one with 400. Callers that sign the Host header,
    * such as S3, set it themselves. */
   if (!http_request_has_header(request, "Host"))
   {
      headers = pgmoneta_append(headers, "Host: ");
      headers = pgmoneta_append(headers, connection->hostname);
      headers = pgmoneta_append(headers, "\r\n");
   }

   user_agent = pgmoneta_append(user_agent, "pgmoneta/");
   user_agent = pgmoneta_append(user_agent, VERSION);
   headers = pgmoneta_append(headers, "User-Agent: ");
   headers = pgmoneta_append(headers, user_agent);
   headers = pgmoneta_append(headers, "\r\n");

   headers = pgmoneta_append(headers, "Connection: close\r\n");

   if (request->read_cb == NULL && request->method != PGMONETA_HTTP_HEAD)
   {
      sprintf(content_length, "%zu", request->payload.data_size);
      headers = pgmoneta_append(headers, "Content-Length: ");
      headers = pgmoneta_append(headers, content_length);
      headers = pgmoneta_append(headers, "\r\n");
   }

   if (request->payload.headers != NULL && !pgmoneta_deque_empty(request->payload.headers))
   {
      struct deque_iterator* iter = NULL;
      if (pgmoneta_deque_iterator_create(request->payload.headers, &iter) == 0)
      {
         while (pgmoneta_deque_iterator_next(iter))
         {
            headers = pgmoneta_append(headers, iter->tag);
            headers = pgmoneta_append(headers, ": ");
            headers = pgmoneta_append(headers, (char*)pgmoneta_value_data(iter->value));
            headers = pgmoneta_append(headers, "\r\n");
         }
         pgmoneta_deque_iterator_destroy(iter);
      }
   }

   headers = pgmoneta_append(headers, "\r\n");

   header_len = strlen(request_line) + strlen(headers);
   total_len = header_len + (request->read_cb == NULL ? request->payload.data_size : 0);

   *full_request = malloc(total_len + 1);
   if (*full_request == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for full request");
      goto error;
   }

   memcpy(*full_request, request_line, strlen(request_line));
   memcpy(*full_request + strlen(request_line), headers, strlen(headers));

   if (request->read_cb == NULL && request->payload.data_size > 0)
   {
      memcpy(*full_request + header_len, request->payload.data, request->payload.data_size);
   }

   (*full_request)[total_len] = '\0';
   *full_request_size = total_len;

   free(request_line);
   free(headers);
   free(user_agent);

   return PGMONETA_HTTP_STATUS_OK;

error:
   free(request_line);
   free(headers);
   free(user_agent);

   return PGMONETA_HTTP_STATUS_ERROR;
}

static char*
http_method_to_string(int method)
{
   switch (method)
   {
      case PGMONETA_HTTP_GET:
         return "GET";
      case PGMONETA_HTTP_POST:
         return "POST";
      case PGMONETA_HTTP_PUT:
         return "PUT";
      case PGMONETA_HTTP_HEAD:
         return "HEAD";
      case PGMONETA_HTTP_DELETE:
         return "DELETE";
      default:
         return NULL;
   }
}

static int
http_set_peer_verification(SSL* ssl, char* hostname)
{
   struct in_addr addr4;
   struct in6_addr addr6;
   X509_VERIFY_PARAM* param = NULL;

   param = SSL_get0_param(ssl);
   if (param == NULL)
   {
      pgmoneta_log_error("Failed to get SSL verification parameters");
      return 1;
   }

   if (inet_pton(AF_INET, hostname, &addr4) == 1 ||
       inet_pton(AF_INET6, hostname, &addr6) == 1)
   {
      /* IP literal: match against the certificate's IP SANs; no SNI (RFC 6066) */
      if (X509_VERIFY_PARAM_set1_ip_asc(param, hostname) != 1)
      {
         pgmoneta_log_error("Failed to set expected certificate IP address %s", hostname);
         return 1;
      }
   }
   else
   {
      if (SSL_set_tlsext_host_name(ssl, hostname) == 0)
      {
         pgmoneta_log_error("Failed to set SNI hostname");
         return 1;
      }

      X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
      if (X509_VERIFY_PARAM_set1_host(param, hostname, 0) != 1)
      {
         pgmoneta_log_error("Failed to set expected certificate hostname %s", hostname);
         return 1;
      }
   }

   SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);

   return 0;
}
