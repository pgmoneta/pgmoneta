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

#ifndef PGMONETA_CONSOLE_H
#define PGMONETA_CONSOLE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <pgmoneta.h>

#include <stdbool.h>
#include <time.h>

/**
 * @struct console_label
 * A key/value label attached to a console metric
 */
struct console_label
{
   char* key;   /**< Label key */
   char* value; /**< Label value */
};

/**
 * @struct console_metric
 * A lightweight metric structure optimized for console display
 */
struct console_metric
{
   char* name;                   /**< Full metric name */
   char* type;                   /**< Metric type (gauge, counter, histogram, etc.) */
   char* help;                   /**< Description of the metric */
   double value;                 /**< The numeric value of the metric */
   char* server;                 /**< Server name associated with this metric */
   struct console_label* labels; /**< Array of key/value labels */
   int label_count;              /**< Number of labels */
};

/**
 * @struct console_category
 * A category of related metrics, grouped by name prefix
 */
struct console_category
{
   char* name;                     /**< Category name */
   struct console_metric* metrics; /**< Array of metrics in this category */
   int metric_count;               /**< Number of metrics in category */
};

/**
 * @struct console_server
 * Server information for console display
 */
struct console_server
{
   char* name;  /**< Server name */
   bool active; /**< Whether server is active */
};

/**
 * @struct console_status
 * Management status information for display in console
 */
struct console_status
{
   char* status;                   /**< Overall status */
   char* version;                  /**< pgmoneta version */
   int num_servers;                /**< Number of configured servers */
   char* last_updated;             /**< ISO timestamp of last update */
   struct console_server* servers; /**< Array of server information */
};

/**
 * @struct console_page
 * Complete console state for rendering a page
 */
struct console_page
{
   struct console_category* categories; /**< Array of metric categories */
   int category_count;                  /**< Number of categories */
   struct console_status* status;       /**< Management status info */
   time_t refresh_time;                 /**< When metrics were last refreshed */
   char* brand_name;                    /**< Application name for branding */
   char* metric_prefix;                 /**< Metric prefix to strip */
};

/**
 * Handle console HTTP request
 * @param client_ssl The client SSL connection (can be NULL)
 * @param client_fd The client file descriptor
 */
void
pgmoneta_console(SSL* client_ssl, int client_fd);

/**
 * Generate JSON representation of a console page for the /api endpoint
 * @param console The console page
 * @param json The resulting JSON string (must be freed by caller)
 * @param json_size The size of the resulting JSON string
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_console_generate_json(struct console_page* console, char** json, size_t* json_size);

#ifdef __cplusplus
}
#endif

#endif
