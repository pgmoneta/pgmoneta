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
#include <pgmoneta.h>
#include <logging.h>
#include <migration.h>
#include <utils.h>

int
pgmoneta_migrate(char* backup_id, char* server, char* workspace, bool dry_run)
{
   struct main_configuration* config = NULL;
   char* source_data_dir = NULL;
   char* source_wal_dir = NULL;
   char* target_base_dir = NULL;

   config = (struct main_configuration*)shmem;

   source_data_dir = pgmoneta_append(source_data_dir, config->muse.source_data_dir);
   if (!pgmoneta_ends_with(source_data_dir, "/"))
   {
      source_data_dir = pgmoneta_append(source_data_dir, "/");
   }

   source_wal_dir = pgmoneta_append(source_wal_dir, config->muse.source_wal_dir);
   if (!pgmoneta_ends_with(source_wal_dir, "/"))
   {
      source_wal_dir = pgmoneta_append(source_wal_dir, "/");
   }

   target_base_dir = pgmoneta_append(target_base_dir, config->base_dir);
   if (!pgmoneta_ends_with(target_base_dir, "/"))
   {
      target_base_dir = pgmoneta_append(target_base_dir, "/");
   }

   if (config->muse.source_tool == TOOL_PGBACKREST)
   {
      if (pgmoneta_migrate_pgbackrest(source_data_dir, source_wal_dir, target_base_dir, backup_id, server, workspace, dry_run))
      {
         pgmoneta_log_error("Failed to migrate pgbackrest backup and archive,"
                            "source data: %s, source wal: %s, target base: %s, backup id: %s, server %s, workspace %s",
                            source_data_dir, source_wal_dir, target_base_dir, backup_id, server, workspace);
         goto error;
      }
   }
   else if (config->muse.source_tool == TOOL_BARMAN)
   {
      if (pgmoneta_migrate_barman(source_data_dir, source_wal_dir, target_base_dir, backup_id, server, workspace, dry_run))
      {
         pgmoneta_log_error("Failed to migrate barman backup and WAL, "
                            "source data: %s, source wal: %s, target base: %s, backup id: %s, server %s, workspace %s",
                            source_data_dir, source_wal_dir, target_base_dir, backup_id, server, workspace);
         goto error;
      }
   }
   else
   {
      pgmoneta_log_error("Unknown source tool %d", config->muse.source_tool);
      goto error;
   }
   free(source_data_dir);
   free(source_wal_dir);
   free(target_base_dir);
   return 0;
error:
   free(source_data_dir);
   free(source_wal_dir);
   free(target_base_dir);
   return 1;
}
