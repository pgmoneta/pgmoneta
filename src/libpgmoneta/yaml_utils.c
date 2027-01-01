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
#include <utils.h>
#include <yaml_utils.h>

/* system */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yaml.h>

int
pgmoneta_parse_yaml_config(const char* filename, config_t* config)
{
   memset(config, 0, sizeof(config_t));

   FILE* file = fopen(filename, "rb");
   if (!file)
   {
      fprintf(stderr, "Failed to open file: %s\n", filename);
      return -1;
   }

   yaml_parser_t parser;
   yaml_event_t event;

   if (!yaml_parser_initialize(&parser))
   {
      fprintf(stderr, "Failed to initialize parser\n");
      fclose(file);
      return -1;
   }

   yaml_parser_set_input_file(&parser, file);

   parser_state_t state = STATE_START;
   char* current_key = NULL;
   int done = 0;
   int rc = 0;

   while (!done)
   {
      if (!yaml_parser_parse(&parser, &event))
      {
         fprintf(stderr, "Parser error %d\n", parser.error);
         rc = -1;
         break;
      }

      if (state == STATE_RULES_SEQUENCE && event.type != YAML_MAPPING_START_EVENT && event.type != YAML_SEQUENCE_END_EVENT)
      {
         fprintf(stderr, "Expected a mapping for each item in rules\n");
         rc = -1;
      }
      else if (current_key && (state == STATE_RULE_MAPPING || (state == STATE_ROOT && pgmoneta_compare_string(current_key, "rules"))) &&
               event.type != YAML_SEQUENCE_START_EVENT)
      {
         /* Libyaml emits an implicit empty scalar for a bare rules key. */
         if (state != STATE_ROOT || event.type != YAML_SCALAR_EVENT ||
             !event.data.scalar.plain_implicit || event.data.scalar.length != 0)
         {
            fprintf(stderr, "Expected a sequence for %s%s\n", current_key,
                    state == STATE_RULE_MAPPING ? " in rules" : "");
            rc = -1;
         }
      }

      if (rc != 0)
      {
         yaml_event_delete(&event);
         break;
      }

      switch (event.type)
      {
         case YAML_STREAM_START_EVENT:
            break;

         case YAML_DOCUMENT_START_EVENT:
            state = STATE_ROOT;
            break;

         case YAML_MAPPING_START_EVENT:
            if (state == STATE_ROOT)
            {
               // Stay in root state for top-level mapping
            }
            else if (state == STATE_RULES_SEQUENCE)
            {
               // Starting a new rule mapping (either operations or xids)
               state = STATE_RULE_MAPPING;
            }
            break;

         case YAML_MAPPING_END_EVENT:
            if (state == STATE_RULE_MAPPING)
            {
               state = STATE_RULES_SEQUENCE;
            }
            else if (state == STATE_ROOT)
            {
               // End of document
            }
            break;

         case YAML_SEQUENCE_START_EVENT:
            if (state == STATE_ROOT && current_key &&
                pgmoneta_compare_string(current_key, "rules"))
            {
               state = STATE_RULES_SEQUENCE;
               free(current_key);
               current_key = NULL;
            }
            else if (state == STATE_RULE_MAPPING && current_key &&
                     pgmoneta_compare_string(current_key, "operations"))
            {
               state = STATE_OPERATIONS_SEQUENCE;
               free(current_key);
               current_key = NULL;
            }
            else if (state == STATE_RULE_MAPPING && current_key &&
                     pgmoneta_compare_string(current_key, "xids"))
            {
               state = STATE_XIDS_SEQUENCE;
               free(current_key);
               current_key = NULL;
            }
            break;

         case YAML_SEQUENCE_END_EVENT:
            if (state == STATE_OPERATIONS_SEQUENCE)
            {
               state = STATE_RULE_MAPPING;
            }
            else if (state == STATE_XIDS_SEQUENCE)
            {
               state = STATE_RULE_MAPPING;
            }
            else if (state == STATE_RULES_SEQUENCE)
            {
               state = STATE_ROOT;
            }
            break;

         case YAML_SCALAR_EVENT:
            if (handle_scalar_event(&event, &state, &current_key, config))
            {
               rc = -1;
               done = 1;
            }
            break;

         case YAML_DOCUMENT_END_EVENT:
         case YAML_STREAM_END_EVENT:
            done = 1;
            break;

         default:
            break;
      }

      yaml_event_delete(&event);
   }

   if (current_key)
   {
      free(current_key);
   }
   yaml_parser_delete(&parser);
   fclose(file);

   return rc;
}

int
handle_scalar_event(yaml_event_t* event, parser_state_t* state,
                    char** current_key, config_t* config)
{
   char* value = (char*)event->data.scalar.value;

   switch (*state)
   {
      case STATE_ROOT:
         if (*current_key == NULL)
         {
            if (!pgmoneta_compare_string(value, "source_dir") &&
                !pgmoneta_compare_string(value, "target_dir") &&
                !pgmoneta_compare_string(value, "encryption") &&
                !pgmoneta_compare_string(value, "compression") &&
                !pgmoneta_compare_string(value, "configuration_file") &&
                !pgmoneta_compare_string(value, "rules"))
            {
               fprintf(stderr, "Unknown key in YAML configuration: %s\n", value);
               return 1;
            }
            return pgmoneta_copy_string(value, current_key);
         }
         else
         {
            if (pgmoneta_compare_string(*current_key, "source_dir"))
            {
               pgmoneta_copy_string(value, &config->source_dir);
            }
            else if (pgmoneta_compare_string(*current_key, "target_dir"))
            {
               pgmoneta_copy_string(value, &config->target_dir);
            }
            else if (pgmoneta_compare_string(*current_key, "encryption"))
            {
               pgmoneta_copy_string(value, &config->encryption);
            }
            else if (pgmoneta_compare_string(*current_key, "compression"))
            {
               pgmoneta_copy_string(value, &config->compression);
            }
            else if (pgmoneta_compare_string(*current_key, "configuration_file"))
            {
               pgmoneta_copy_string(value, &config->configuration_file);
            }
            free(*current_key);
            *current_key = NULL;
         }
         break;

      case STATE_RULE_MAPPING:
         if (!pgmoneta_compare_string(value, "operations") &&
             !pgmoneta_compare_string(value, "xids"))
         {
            fprintf(stderr, "Unknown key in rules: %s\n", value);
            return 1;
         }
         return pgmoneta_copy_string(value, current_key);

      case STATE_OPERATIONS_SEQUENCE:
         // Add operation to operations array
         {
            char** tmp_operations = NULL;
            char* operation = NULL;

            tmp_operations = realloc(config->operations,
                                     (config->operation_count + 1) * sizeof(char*));
            if (tmp_operations == NULL)
            {
               return 1;
            }
            config->operations = tmp_operations;

            operation = NULL;
            if (pgmoneta_copy_string(value, &operation))
            {
               return 1;
            }
            config->operations[config->operation_count] = operation;
            config->operation_count++;
         }
         break;

      case STATE_XIDS_SEQUENCE:
         // Add XID to the XIDs array
         {
            uint32_t* tmp_xids = NULL;
            uint64_t xid = 0;

            /* Only normal transaction IDs (FirstNormalTransactionId = 3 and up) can be filtered */
            if (pgmoneta_string_to_uint64(value, true, &xid) || xid < 3 || xid > UINT32_MAX)
            {
               fprintf(stderr, "Invalid XID in rules: %s\n", value);
               return 1;
            }

            tmp_xids = realloc(config->xids, (config->xid_count + 1) * sizeof(uint32_t));
            if (tmp_xids == NULL)
            {
               return 1;
            }
            config->xids = tmp_xids;

            config->xids[config->xid_count] = (uint32_t)xid;
            config->xid_count++;
         }
         break;

      default:
         break;
   }

   return 0;
}

void
cleanup_config(config_t* config)
{
   if (config->source_dir)
   {
      free(config->source_dir);
   }
   if (config->target_dir)
   {
      free(config->target_dir);
   }
   if (config->encryption)
   {
      free(config->encryption);
   }
   if (config->compression)
   {
      free(config->compression);
   }
   if (config->configuration_file)
   {
      free(config->configuration_file);
   }

   // Clean up operations
   for (int i = 0; i < config->operation_count; i++)
   {
      free(config->operations[i]);
   }
   if (config->operations)
   {
      free(config->operations);
   }

   // Clean up XIDs
   if (config->xids)
   {
      free(config->xids);
   }
}
