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

#ifndef PGMONETA_CLUSTERING_H
#define PGMONETA_CLUSTERING_H

#ifdef __cplusplus
extern "C" {
#endif

#include <openssl/ssl.h>
#include <stdbool.h>
#include <stdint.h>

#define CLUSTERING_NAME_MAX  253
#define CLUSTERING_MAX_PEERS 16

struct main_configuration;

struct clustering_peer
{
   char identity[CLUSTERING_NAME_MAX + 1];
   char host[CLUSTERING_NAME_MAX + 1];
   uint16_t port;
};

struct clustering_configuration
{
   char identity[CLUSTERING_NAME_MAX + 1];
   struct clustering_peer peers[CLUSTERING_MAX_PEERS];
   int port;
   int number_of_peers;
   bool invalid;
};

/**
 * Parse a peer identity and TCP endpoint.
 * @param value Peer in identity@host:port form, with brackets around an IPv6 address
 * @param peer The resulting peer
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_clustering_parse_peer(const char* value, struct clustering_peer* peer);

/**
 * Validate startup settings for the backup distribution listener.
 * @param config Main configuration
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_clustering_validate(struct main_configuration* config);

/**
 * Load the listener's certificate, private key and dedicated trust store.
 * @param config Main configuration
 * @param context Outgoing ownership of the TLS context
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_clustering_context(struct main_configuration* config, SSL_CTX** context);

/**
 * Handle one request from a mutually authenticated cluster peer.
 * @param context TLS context
 * @param fd Accepted socket, kept open by the caller
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_clustering_serve(SSL_CTX* context, int fd);

/**
 * Discover server scopes at the configured peers and report ownership conflicts.
 * Intended to run outside the main event loop.
 * @return 0 on success, otherwise 1
 */
int
pgmoneta_clustering_discover(void);

/**
 * Schedule a best-effort notification after a local source changes.
 * @param server Configured server index
 */
void
pgmoneta_clustering_changed(int server);

#ifdef __cplusplus
}
#endif

#endif
