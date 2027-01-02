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
#include <extraction.h>
#include <files.h>
#include <fcntl.h>
#include <info.h>
#include <logging.h>
#include <security.h>
#include <storage.h>
#include <utils.h>
#include <walfile/pg_control.h>

static int get_controlfile_by_exact_path(int pg_version, const char* control_file_path, struct control_file_data** controldata, bool* crc_ok);
static int stage_and_extract_control_file(int server, char* label, char* control_relative_path, char* suffix, char** staged_dir, char** control_file);

int
pgmoneta_read_control_data(int server, char* directory, struct control_file_data** controldata)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config == NULL)
   {
      if (controldata != NULL)
      {
         *controldata = NULL;
      }
      return 1;
   }

   return pgmoneta_read_control_data_version(config->common.servers[server].version, directory, controldata);
}

int
pgmoneta_read_control_data_version(int pg_version, char* directory, struct control_file_data** controldata)
{
   char* control_data_dir = NULL;
   struct control_file_data* cntldata = NULL;
   bool crc_ok = false;

   if (controldata == NULL)
   {
      return 1;
   }
   *controldata = NULL;
   if (directory == NULL)
   {
      return 1;
   }

   control_data_dir = pgmoneta_append(control_data_dir, directory);
   control_data_dir = pgmoneta_append(control_data_dir, "/global/pg_control");

   if (get_controlfile_by_exact_path(pg_version, control_data_dir, &cntldata, &crc_ok))
   {
      pgmoneta_log_error("Failed to retrieve control file from '%s'", control_data_dir);
      goto error;
   }

   if (cntldata == NULL)
   {
      pgmoneta_log_error("Control file pointer is NULL after reading from '%s'", control_data_dir);
      goto error;
   }

   if (!crc_ok)
   {
      pgmoneta_log_error("CRC validation failed for control file at '%s'", control_data_dir);
      goto error;
   }

   *controldata = cntldata;
   free(control_data_dir);
   return 0;

error:
   free(control_data_dir);
   free(cntldata);
   return 1;
}

static int
get_controlfile_by_exact_path(int pg_version, const char* control_file_path, struct control_file_data** controldata, bool* crc_ok)
{
   void* controlfile_buf = NULL;
   struct control_file_data* cntldata = NULL;
   uint32_t pg_control_version;
   pg_crc32c crc;
   bool crcok = false;
   void* crc_ptr = NULL;
   size_t crc_offset = 0;
   FILE* fd = NULL;
   size_t r = 0;

   *controldata = NULL;
   *crc_ok = false;

   controlfile_buf = malloc(PG_CONTROL_MAX_SAFE_SIZE);
   cntldata = malloc(sizeof(struct control_file_data));

   if (!controlfile_buf || !cntldata)
   {
      pgmoneta_log_error("Memory allocation failed");
      goto error;
   }

   fd = fopen(control_file_path, "rb");
   if (fd == NULL)
   {
      pgmoneta_log_error("Could not open file \"%s\" for reading: %m", control_file_path);
      goto error;
   }

   r = fread(controlfile_buf, 1, PG_CONTROL_MAX_SAFE_SIZE, fd);
   if (r != PG_CONTROL_MAX_SAFE_SIZE)
   {
      if (ferror(fd))
      {
         pgmoneta_log_error("Could not read file \"%s\": %m", control_file_path);
      }
      else
      {
         pgmoneta_log_error("Could not read file \"%s\": read %zu of %d", control_file_path, r, PG_CONTROL_MAX_SAFE_SIZE);
      }
      goto error;
   }

   fclose(fd);
   fd = NULL;

   memcpy(&pg_control_version, (char*)controlfile_buf + 8, sizeof(uint32_t));

   // | PostgreSQL version | pg control version |
   // |--------------------|--------------------|
   // | 13-16              | 1300               |
   // | 17                 | 1700               |
   // | 18                 | 1800               |
   // | 19                 | 1905               |
   switch (pg_control_version)
   {
      case 1300:
         switch (pg_version)
         {
            case 13:
               cntldata->version = CONTROL_FILE_V13;
               memcpy(&cntldata->data.v13, controlfile_buf, sizeof(struct control_file_data_v13));
               crc_ptr = &cntldata->data.v13.crc;
               break;
            case 14:
               cntldata->version = CONTROL_FILE_V14;
               memcpy(&cntldata->data.v14, controlfile_buf, sizeof(struct control_file_data_v13));
               crc_ptr = &cntldata->data.v14.crc;
               break;
            case 15:
               cntldata->version = CONTROL_FILE_V15;
               memcpy(&cntldata->data.v15, controlfile_buf, sizeof(struct control_file_data_v13));
               crc_ptr = &cntldata->data.v15.crc;
               break;
            case 16:
               cntldata->version = CONTROL_FILE_V16;
               memcpy(&cntldata->data.v16, controlfile_buf, sizeof(struct control_file_data_v13));
               crc_ptr = &cntldata->data.v16.crc;
               break;
            default:
               pgmoneta_log_error("pg_control version (%d) does not match PostgreSQL version (%d)", pg_control_version, pg_version);
               goto error;
         }
         crc_offset = offsetof(struct control_file_data_v13, crc);
         break;

      case 1700:
         cntldata->version = CONTROL_FILE_V17;
         memcpy(&cntldata->data.v17, controlfile_buf, sizeof(struct control_file_data_v17));
         crc_ptr = &cntldata->data.v17.crc;
         crc_offset = offsetof(struct control_file_data_v17, crc);
         break;

      case 1800:
         cntldata->version = CONTROL_FILE_V18;
         memcpy(&cntldata->data.v18, controlfile_buf, sizeof(struct control_file_data_v18));
         crc_ptr = &cntldata->data.v18.crc;
         crc_offset = offsetof(struct control_file_data_v18, crc);
         break;

      case 1905:
         cntldata->version = CONTROL_FILE_V19;
         memcpy(&cntldata->data.v19, controlfile_buf, sizeof(struct control_file_data_v19));
         crc_ptr = &cntldata->data.v19.crc;
         crc_offset = offsetof(struct control_file_data_v19, crc);
         break;

      default:
         pgmoneta_log_error("Unsupported pg_control version: %u", pg_control_version);
         goto error;
   }

   if (pgmoneta_init_crc32c(&crc))
   {
      pgmoneta_log_error("Failed to initialize CRC32C computation");
      goto error;
   }

   if (pgmoneta_create_crc32c_buffer(controlfile_buf, crc_offset, &crc))
   {
      pgmoneta_log_error("Failed to compute CRC32C");
      goto error;
   }

   if (pgmoneta_finalize_crc32c(&crc))
   {
      pgmoneta_log_error("Failed to finalize CRC32C computation");
      goto error;
   }

   crcok = pgmoneta_compare_crc32c(crc, *(pg_crc32c*)crc_ptr);

   if ((pg_control_version % 65536 == 0) &&
       (pg_control_version / 65536 != 0))
   {
      pgmoneta_log_error("Possible byte ordering mismatch");
   }

   *controldata = cntldata;
   *crc_ok = crcok;
   free(controlfile_buf);
   return 0;

error:
   free(controlfile_buf);
   free(cntldata);
   if (fd != NULL)
   {
      fclose(fd);
   }
   return 1;
}

static int
stage_and_extract_control_file(int server, char* label, char* control_relative_path, char* suffix,
                               char** staged_dir, char** control_file)
{
   char* rel = NULL;
   char* staged_file = NULL;
   char* extracted = NULL;
   int rc = 1;

   *staged_dir = NULL;
   *control_file = NULL;

   rel = pgmoneta_format_and_append(NULL, "data/%s", control_relative_path);
   if (rel == NULL ||
       pgmoneta_storage_remote_stage_file(server, label, rel, NULL, staged_dir, &staged_file) ||
       *staged_dir == NULL || staged_file == NULL)
   {
      goto cleanup;
   }

   if (suffix == NULL)
   {
      *control_file = staged_file;
      staged_file = NULL;
   }
   else
   {
      extracted = pgmoneta_format_and_append(NULL, "%spg_control%s", *staged_dir, suffix);
      if (extracted == NULL || pgmoneta_extract_file(staged_file, 0, true, NULL, &extracted))
      {
         goto cleanup;
      }
      *control_file = extracted;
      extracted = NULL;
   }

   rc = 0;

cleanup:
   free(rel);
   free(staged_file);
   free(extracted);
   if (rc != 0 && *staged_dir != NULL)
   {
      pgmoneta_delete_directory(*staged_dir);
      free(*staged_dir);
      *staged_dir = NULL;
   }
   return rc;
}

int
pgmoneta_read_backup_page_layout(int server, const char* staged_root, char* label,
                                 uint32_t* blcksz, uint32_t* relseg_size)
{
   struct backup* backup = NULL;
   struct backup* root_backup = NULL;
   struct backup* control_backup = NULL;
   struct control_file_data* controldata = NULL;
   char* control_file = NULL;
   char* control_relative_path = NULL;
   char* staged_dir = NULL;
   char* suffix = NULL;
   uint32_t block_size = 0;
   uint32_t segment_size = 0;
   bool crc_ok = false;
   int result = 1;

   if (label == NULL || blcksz == NULL || relseg_size == NULL)
   {
      goto done;
   }

   *blcksz = 0;
   *relseg_size = 0;

   if (pgmoneta_storage_remote_load_backup_info(server, staged_root, label, &backup) ||
       backup->major_version <= 0)
   {
      goto done;
   }

   if (backup->type == TYPE_FULL)
   {
      control_backup = backup;
   }
   else
   {
      if (pgmoneta_get_backup_root(server, staged_root, backup, &root_backup) ||
          root_backup == NULL)
      {
         goto done;
      }

      control_backup = root_backup;
   }

   control_relative_path = pgmoneta_append(control_relative_path, "global/pg_control");
   if (control_relative_path == NULL ||
       pgmoneta_extraction_get_suffix(control_backup->compression,
                                      control_backup->encryption, &suffix))
   {
      goto done;
   }

   if (suffix != NULL)
   {
      control_relative_path = pgmoneta_append(control_relative_path, suffix);
   }

   if (control_relative_path == NULL)
   {
      goto done;
   }

   if (pgmoneta_extract_backup_file(server, staged_root, control_backup->label,
                                    control_relative_path, NULL, &control_file))
   {
      if (staged_root != NULL ||
          stage_and_extract_control_file(server, control_backup->label, control_relative_path,
                                         suffix, &staged_dir, &control_file))
      {
         goto done;
      }
   }

   if (get_controlfile_by_exact_path(control_backup->major_version,
                                     control_file, &controldata, &crc_ok) ||
       controldata == NULL ||
       !crc_ok)
   {
      pgmoneta_log_error("Unable to read a valid pg_control for backup %s",
                         control_backup->label);
      goto done;
   }

   pgmoneta_control_data_page_layout(controldata, &block_size,
                                     &segment_size, NULL);

   if (block_size == 0 || segment_size == 0)
   {
      pgmoneta_log_error("Invalid database page layout in backup %s",
                         control_backup->label);
      goto done;
   }

   *blcksz = block_size;
   *relseg_size = segment_size;
   result = 0;

done:
   free(suffix);
   free(control_relative_path);
   free(controldata);

   if (control_file != NULL)
   {
      pgmoneta_delete_file(control_file, NULL);
      free(control_file);
   }

   if (staged_dir != NULL)
   {
      pgmoneta_delete_directory(staged_dir);
      free(staged_dir);
   }

   free(root_backup);
   free(backup);

   return result;
}

void
pgmoneta_control_data_page_layout(struct control_file_data* controldata,
                                  uint32_t* blcksz, uint32_t* relseg_size,
                                  uint32_t* data_checksum_version)
{
   uint32_t b = 0;
   uint32_t r = 0;
   uint32_t c = 0;

   if (controldata != NULL)
   {
      switch (controldata->version)
      {
         case CONTROL_FILE_V17:
            b = controldata->data.v17.blcksz;
            r = controldata->data.v17.relseg_size;
            c = controldata->data.v17.data_checksum_version;
            break;
         case CONTROL_FILE_V18:
            b = controldata->data.v18.blcksz;
            r = controldata->data.v18.relseg_size;
            c = controldata->data.v18.data_checksum_version;
            break;
         case CONTROL_FILE_V19:
            b = controldata->data.v19.blcksz;
            r = controldata->data.v19.relseg_size;
            c = controldata->data.v19.data_checksum_version;
            break;
         default:
            /* 13 through 16 share a layout */
            b = controldata->data.v13.blcksz;
            r = controldata->data.v13.relseg_size;
            c = controldata->data.v13.data_checksum_version;
            break;
      }
   }

   if (blcksz != NULL)
   {
      *blcksz = b;
   }

   if (relseg_size != NULL)
   {
      *relseg_size = r;
   }

   if (data_checksum_version != NULL)
   {
      *data_checksum_version = c;
   }
}
