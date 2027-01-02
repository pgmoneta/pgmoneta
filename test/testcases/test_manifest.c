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

#include <pgmoneta.h>
#include <art.h>
#include <files.h>
#include <backup.h>
#include <configuration.h>
#include <http.h>
#include <json.h>
#include <link.h>
#include <manifest.h>
#include <shmem.h>
#include <mctf.h>
#include <fault_inject.h>
#include <se_object.h>
#include <security.h>
#include <storage.h>
#include <tscommon.h>
#include <utils.h>
#include <value.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <info.h>
#include <workflow.h>
#include <workflow_funcs.h>

MCTF_TEST_NEGATIVE(test_postgresql_manifest_write_errors)
{
   char path[] = "/tmp/pgmoneta-manifest-XXXXXX";
   char json[] = "{\"PostgreSQL-Backup-Manifest-Version\":1,\"Files\":[],\"WAL-Ranges\":[]}";
   struct json* manifest = NULL;
   struct rlimit original;
   void (*old_handler)(int) = SIG_ERR;
   /* 64 cuts off the body. 80 permits the body but cuts off the checksum. */
   const rlim_t limits[] = {64, 80};
   int fd = -1;

   pgmoneta_test_setup();
   fd = mkstemp(path);
   MCTF_ASSERT(fd >= 0, cleanup, "failed to create manifest fixture");
   close(fd);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(json, &manifest), 0, cleanup, "invalid manifest fixture");
   MCTF_ASSERT_INT_EQ(pgmoneta_write_postgresql_manifest(manifest, path), 0, cleanup, "unlimited write failed");

   PGMONETA_FAULT_BEGIN(original, old_handler);
   MCTF_ASSERT(old_handler != SIG_ERR, cleanup, "failed to ignore SIGXFSZ");
   for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++)
   {
      struct rlimit capped = original;
      capped.rlim_cur = limits[i];
      MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &capped), 0, cleanup, "failed to cap manifest size");
      int result = pgmoneta_write_postgresql_manifest(manifest, path);
      MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &original), 0, cleanup, "failed to restore file-size limit");
      MCTF_ASSERT_INT_EQ(result, 1, cleanup, "truncated manifest reported success at limit %lu", (unsigned long)limits[i]);
   }

cleanup:
   if (old_handler != SIG_ERR)
   {
      PGMONETA_FAULT_END(original, old_handler);
   }
   if (fd >= 0)
   {
      unlink(path);
   }
   pgmoneta_json_destroy(manifest);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_compare_basic)
{
   char old_path[MAX_PATH];
   char new_path[MAX_PATH];
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_new_%d.csv", pgmoneta_get_tmpdir(), getpid());

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old manifest file");
   fprintf(f_old, "base/1/1234,hash_old_1\n");
   fprintf(f_old, "base/1/1235,hash_shared\n");
   fprintf(f_old, "base/1/1236,hash_to_change\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create new manifest file");
   fprintf(f_new, "base/1/1235,hash_shared\n");
   fprintf(f_new, "base/1/1236,hash_changed\n");
   fprintf(f_new, "base/1/1237,hash_new\n");
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");

   /* base/1/1234 was deleted */
   MCTF_ASSERT(pgmoneta_art_contains_key(deleted, "base/1/1234"), cleanup,
               "deleted tree missing base/1/1234");
   MCTF_ASSERT(!pgmoneta_art_contains_key(deleted, "base/1/1235"), cleanup,
               "deleted tree should not contain shared file");

   /* base/1/1236 was changed, plus backup_manifest */
   MCTF_ASSERT(pgmoneta_art_contains_key(changed, "base/1/1236"), cleanup,
               "changed tree missing base/1/1236");
   MCTF_ASSERT(pgmoneta_art_contains_key(changed, "backup_manifest"), cleanup,
               "changed tree missing backup_manifest");

   /* base/1/1237 was added */
   MCTF_ASSERT(pgmoneta_art_contains_key(added, "base/1/1237"), cleanup,
               "added tree missing base/1/1237");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   unlink(old_path);
   unlink(new_path);
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_compare_identical)
{
   char old_path[MAX_PATH];
   char new_path[MAX_PATH];
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_ident_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_ident_new_%d.csv", pgmoneta_get_tmpdir(), getpid());

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create identical old manifest file");
   fprintf(f_old, "base/1/1235,hash_shared\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create identical new manifest file");
   fprintf(f_new, "base/1/1235,hash_shared\n");
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed on identical manifests");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");

   MCTF_ASSERT_INT_EQ(deleted->size, 0, cleanup, "deleted size should be 0");
   MCTF_ASSERT_INT_EQ(changed->size, 0, cleanup, "changed size should be 0");
   MCTF_ASSERT_INT_EQ(added->size, 0, cleanup, "added size should be 0");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   unlink(old_path);
   unlink(new_path);
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_compare_multiple_chunks)
{
   char old_path[MAX_PATH] = {0};
   char new_path[MAX_PATH] = {0};
   char last_path[MAX_PATH] = {0};
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_multi_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_multi_new_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(last_path, sizeof(last_path), "base/1/%d", MANIFEST_CHUNK_SIZE + 1);

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old multi-chunk manifest");
   fprintf(f_old, "base/1/1,hash_shared\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create new multi-chunk manifest");
   for (int i = 1; i <= MANIFEST_CHUNK_SIZE + 1; i++)
   {
      fprintf(f_new, "base/1/%d,%s\n", i, i == 1 ? "hash_shared" : "hash_added");
   }
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed across chunk boundary");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");
   MCTF_ASSERT_INT_EQ(deleted->size, 0, cleanup, "deleted size should be 0");
   MCTF_ASSERT_INT_EQ(changed->size, 1, cleanup, "changed tree should contain only backup_manifest");
   MCTF_ASSERT_INT_EQ(added->size, MANIFEST_CHUNK_SIZE, cleanup, "added tree size should match the extra manifest rows");
   MCTF_ASSERT(pgmoneta_art_contains_key(added, last_path), cleanup,
               "added tree missing the last row after the chunk boundary");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   if (old_path[0] != '\0')
   {
      unlink(old_path);
   }
   if (new_path[0] != '\0')
   {
      unlink(new_path);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_compare_invalid_paths)
{
   char old_path[MAX_PATH] = {0};
   FILE* f_old = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_error_%d.csv", pgmoneta_get_tmpdir(), getpid());
   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old manifest for error-path test");
   fprintf(f_old, "base/1/1234,hash_old\n");
   fclose(f_old);
   f_old = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path,
                                                 "/nonexistent/manifest2.csv",
                                                 &deleted, &changed, &added),
                      1, cleanup,
                      "pgmoneta_compare_manifests should fail for nonexistent paths");

   MCTF_ASSERT_PTR_NULL(deleted, cleanup, "deleted should be NULL on error");
   MCTF_ASSERT_PTR_NULL(changed, cleanup, "changed should be NULL on error");
   MCTF_ASSERT_PTR_NULL(added, cleanup, "added should be NULL on error");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (old_path[0] != '\0')
   {
      unlink(old_path);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_compare_malformed_row)
{
   char old_path[MAX_PATH] = {0};
   char new_path[MAX_PATH] = {0};
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_malformed_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_malformed_new_%d.csv", pgmoneta_get_tmpdir(), getpid());

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old manifest");
   fprintf(f_old, "base/1/1234,hash_old\n");
   fprintf(f_old, "corrupted_row_without_checksum\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create new manifest");
   fprintf(f_new, "base/1/1234,hash_old\n");
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 1, cleanup,
                      "pgmoneta_compare_manifests should fail on malformed manifest row");
   MCTF_ASSERT_PTR_NULL(deleted, cleanup, "deleted should be NULL on malformed row");
   MCTF_ASSERT_PTR_NULL(changed, cleanup, "changed should be NULL on malformed row");
   MCTF_ASSERT_PTR_NULL(added, cleanup, "added should be NULL on malformed row");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   if (old_path[0] != '\0')
   {
      unlink(old_path);
   }
   if (new_path[0] != '\0')
   {
      unlink(new_path);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_link_changed_and_unchanged)
{
   char base_dir[MAX_PATH] = {0};
   char from_dir[MAX_PATH] = {0};
   char to_dir[MAX_PATH] = {0};
   char old_manifest[MAX_PATH] = {0};
   char new_manifest[MAX_PATH] = {0};
   char from_changed[MAX_PATH] = {0};
   char to_changed[MAX_PATH] = {0};
   char from_same[MAX_PATH] = {0};
   char to_same[MAX_PATH] = {0};
   char buf[64] = {0};
   FILE* fp = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;
   struct stat st;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/link_valid_test_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(from_dir, sizeof(from_dir), "%s/from/", base_dir);
   pgmoneta_snprintf(to_dir, sizeof(to_dir), "%s/to/", base_dir);
   pgmoneta_snprintf(old_manifest, sizeof(old_manifest), "%s/old.manifest", base_dir);
   pgmoneta_snprintf(new_manifest, sizeof(new_manifest), "%s/new.manifest", base_dir);
   pgmoneta_snprintf(from_changed, sizeof(from_changed), "%s/from/changed.dat", base_dir);
   pgmoneta_snprintf(to_changed, sizeof(to_changed), "%s/to/changed.dat", base_dir);
   pgmoneta_snprintf(from_same, sizeof(from_same), "%s/from/same.dat", base_dir);
   pgmoneta_snprintf(to_same, sizeof(to_same), "%s/to/same.dat", base_dir);

   pgmoneta_mkdir(base_dir);
   pgmoneta_mkdir(from_dir);
   pgmoneta_mkdir(to_dir);

   fp = fopen(from_changed, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create from_changed");
   fprintf(fp, "CHANGED_NEW");
   fclose(fp);
   fp = NULL;

   fp = fopen(to_changed, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create to_changed");
   fprintf(fp, "CHANGED_OLD");
   fclose(fp);
   fp = NULL;

   fp = fopen(from_same, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create from_same");
   fprintf(fp, "IDENTICAL");
   fclose(fp);
   fp = NULL;

   fp = fopen(to_same, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create to_same");
   fprintf(fp, "IDENTICAL");
   fclose(fp);
   fp = NULL;

   fp = fopen(old_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create old_manifest");
   fprintf(fp, "changed.dat,hash_old\n");
   fprintf(fp, "same.dat,hash_same\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(new_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create new_manifest");
   fprintf(fp, "changed.dat,hash_new\n");
   fprintf(fp, "same.dat,hash_same\n");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_manifest, new_manifest, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_link_manifest(from_dir, to_dir, from_dir, changed, added, NULL, true), 0, cleanup,
                      "pgmoneta_link_manifest failed");

   MCTF_ASSERT_INT_EQ(lstat(from_changed, &st), 0, cleanup, "from_changed missing");
   MCTF_ASSERT(!S_ISLNK(st.st_mode), cleanup, "changed file must remain a regular file, not a symlink");

   fp = fopen(from_changed, "r");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to reopen from_changed");
   MCTF_ASSERT_PTR_NONNULL(fgets(buf, sizeof(buf), fp), cleanup, "Failed to read from_changed");
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT(strcmp(buf, "CHANGED_NEW") == 0, cleanup, "changed file must keep its new contents");

   MCTF_ASSERT_INT_EQ(lstat(from_same, &st), 0, cleanup, "from_same missing");
   MCTF_ASSERT(S_ISLNK(st.st_mode), cleanup, "unchanged file should be symlinked");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_workflow_link_invalid_manifest)
{
   char base_dir[MAX_PATH] = {0};
   char server_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char b1_dir[MAX_PATH] = {0};
   char b2_dir[MAX_PATH] = {0};
   char b1_data[MAX_PATH] = {0};
   char b2_data[MAX_PATH] = {0};
   char b1_file[MAX_PATH] = {0};
   char b2_file[MAX_PATH] = {0};
   char b1_manifest[MAX_PATH] = {0};
   char b2_manifest[MAX_PATH] = {0};
   char buf[64] = {0};
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct backup* b1 = NULL;
   struct backup* b2 = NULL;
   struct stat st;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/wf_link_test_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);

   pgmoneta_snprintf(server_dir, sizeof(server_dir), "%s/%s/", base_dir, config->common.servers[0].name);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%sbackup/", server_dir);
   pgmoneta_snprintf(b1_dir, sizeof(b1_dir), "%s20260101000000", backup_dir);
   pgmoneta_snprintf(b2_dir, sizeof(b2_dir), "%s20260102000000", backup_dir);
   pgmoneta_snprintf(b1_data, sizeof(b1_data), "%s/data", b1_dir);
   pgmoneta_snprintf(b2_data, sizeof(b2_data), "%s/data", b2_dir);
   pgmoneta_snprintf(b1_file, sizeof(b1_file), "%s/data.bin", b1_data);
   pgmoneta_snprintf(b2_file, sizeof(b2_file), "%s/data.bin", b2_data);
   pgmoneta_snprintf(b1_manifest, sizeof(b1_manifest), "%s/backup.manifest", b1_dir);
   pgmoneta_snprintf(b2_manifest, sizeof(b2_manifest), "%s/backup.manifest", b2_dir);

   pgmoneta_mkdir(base_dir);
   pgmoneta_mkdir(server_dir);
   pgmoneta_mkdir(backup_dir);
   pgmoneta_mkdir(b1_dir);
   pgmoneta_mkdir(b2_dir);
   pgmoneta_mkdir(b1_data);
   pgmoneta_mkdir(b2_data);
   fp = fopen(b1_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1_file");
   fprintf(fp, "OLDER_DATA");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2_file");
   fprintf(fp, "NEWER_DATA");
   fclose(fp);
   fp = NULL;

   fp = fopen(b1_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1_manifest");
   fprintf(fp, "data.bin,hash1\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2_manifest");
   fprintf(fp, "malformed_row_no_comma\n");
   fclose(fp);
   fp = NULL;

   b1 = (struct backup*)calloc(1, sizeof(struct backup));
   b2 = (struct backup*)calloc(1, sizeof(struct backup));
   MCTF_ASSERT_PTR_NONNULL(b1, cleanup, "Failed to allocate b1");
   MCTF_ASSERT_PTR_NONNULL(b2, cleanup, "Failed to allocate b2");
   pgmoneta_snprintf(b1->label, sizeof(b1->label), "20260101000000");
   b1->valid = VALID_TRUE;
   b1->major_version = 17;
   pgmoneta_snprintf(b2->label, sizeof(b2->label), "20260102000000");
   b2->valid = VALID_TRUE;
   b2->major_version = 17;

   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b1), 0, cleanup, "Failed to save b1 info");
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b2), 0, cleanup, "Failed to save b2 info");

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create nodes ART");
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260102000000", ValueString);
   pgmoneta_art_insert(nodes, NODE_SERVER_BASE, (uintptr_t)server_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)backup_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)b2, ValueMem);
   b2 = NULL;

   wf = pgmoneta_create_link();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to create link workflow");
   MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 1, cleanup,
                      "link workflow should fail when backup manifest is malformed");

   MCTF_ASSERT_INT_EQ(lstat(b2_file, &st), 0, cleanup, "b2_file should still exist");
   MCTF_ASSERT(!S_ISLNK(st.st_mode), cleanup, "b2_file must not be replaced by a symlink on manifest error");

   fp = fopen(b2_file, "r");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to reopen b2_file");
   MCTF_ASSERT_PTR_NONNULL(fgets(buf, sizeof(buf), fp), cleanup, "Failed to read b2_file");
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT(strcmp(buf, "NEWER_DATA") == 0, cleanup, "b2_file contents must remain intact");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(wf);
   pgmoneta_art_destroy(nodes);
   free(b1);
   free(b2);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int mock_object_get_calls = 0;

static int
mock_object_get_object(int server __attribute__((unused)),
                       char* root __attribute__((unused)),
                       char* relative_path __attribute__((unused)),
                       struct http_response** response)
{
   const char payload[] = "17\n";

   mock_object_get_calls++;

   if (response == NULL || *response == NULL)
   {
      return 1;
   }

   (*response)->status_code = 200;
   if ((*response)->write_cb != NULL)
   {
      (*response)->write_cb((void*)payload, sizeof(payload) - 1, (*response)->write_userdata);
   }

   return 0;
}

MCTF_TEST_NEGATIVE(test_object_download_path_traversal)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   const struct object_storage_ops ops = {
      .name = "mock",
      .get_object = mock_object_get_object,
   };
   char base_dir[] = "/tmp/pgmoneta_test_obj_XXXXXX";
   char staging_root[MAX_PATH];
   char manifest_path[MAX_PATH];
   char escaped_root[MAX_PATH];
   char escaped_outer[MAX_PATH];
   char safe_file[MAX_PATH];
   char dotdot_file[MAX_PATH];
   FILE* f = NULL;
   int orig_workers = 0;
   int orig_progress = 0;
   bool dir_created = false;
   bool config_saved = false;

   pgmoneta_test_setup();

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "Shared configuration is NULL");
   orig_workers = config->common.servers[0].workers;
   orig_progress = config->common.servers[0].progress_enabled;
   config_saved = true;
   config->common.servers[0].workers = 0;
   config->common.servers[0].progress_enabled = 0;

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base_dir), cleanup, "Failed to create temporary directory");
   dir_created = true;

   snprintf(staging_root, sizeof(staging_root), "%s/outer/staging/", base_dir);
   snprintf(manifest_path, sizeof(manifest_path), "%s/outer/staging/backup.manifest.tmp", base_dir);
   snprintf(escaped_root, sizeof(escaped_root), "%s/pgmoneta_poc_escaped", base_dir);
   snprintf(escaped_outer, sizeof(escaped_outer), "%s/outer/escaped_nested", base_dir);
   snprintf(safe_file, sizeof(safe_file), "%s/outer/staging/data/PG_VERSION", base_dir);
   snprintf(dotdot_file, sizeof(dotdot_file), "%s/outer/staging/data/base/16384/foo..bar", base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staging_root), 0, cleanup, "Failed to create staging directory");

   f = fopen(manifest_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create malicious manifest file");
   fprintf(f, "PG_VERSION,hash_valid\n");
   fprintf(f, "../../../pgmoneta_poc_escaped,hash_evil_1\n");
   fprintf(f, "base/../../escaped_nested,hash_evil_2\n");
   fprintf(f, "/abs_escaped,hash_evil_3\n");
   fclose(f);
   f = NULL;

   mock_object_get_calls = 0;
   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&ops, "backup", staging_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      1, cleanup, "Expected traversal manifest to be rejected");
   MCTF_ASSERT_INT_EQ(mock_object_get_calls, 0, cleanup,
                      "Expected zero downloads before rejecting malicious manifest");
   MCTF_ASSERT(!pgmoneta_exists(escaped_root), cleanup,
               "Traversal path escaped above outer directory");
   MCTF_ASSERT(!pgmoneta_exists(escaped_outer), cleanup,
               "Nested traversal path escaped staging directory");
   MCTF_ASSERT(!pgmoneta_exists(safe_file), cleanup,
               "Valid entry should not be downloaded when manifest contains traversal paths");

   f = fopen(manifest_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create valid manifest file");
   fprintf(f, "PG_VERSION,hash_1\n");
   fprintf(f, "base/16384/foo..bar,hash_2\n");
   fclose(f);
   f = NULL;

   mock_object_get_calls = 0;
   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&ops, "backup", staging_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      0, cleanup, "Expected valid manifest download to succeed");
   MCTF_ASSERT_INT_EQ(mock_object_get_calls, 2, cleanup,
                      "Expected all valid entries to be downloaded");
   MCTF_ASSERT(pgmoneta_exists(safe_file), cleanup, "Expected PG_VERSION to exist inside data/");
   MCTF_ASSERT(pgmoneta_exists(dotdot_file), cleanup, "Expected base/16384/foo..bar to exist inside data/");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   if (config_saved)
   {
      config->common.servers[0].workers = orig_workers;
      config->common.servers[0].progress_enabled = orig_progress;
   }
   if (dir_created)
   {
      pgmoneta_delete_directory(base_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static size_t mock_object_close_err_write_cb_ret = 0;
static size_t mock_object_close_err_payload_size = 0;

static int
mock_object_close_err_get_object(int server __attribute__((unused)),
                                 char* root __attribute__((unused)),
                                 char* relative_path __attribute__((unused)),
                                 struct http_response** response)
{
   char payload[2048];

   if (response == NULL || *response == NULL)
   {
      return 1;
   }

   memset(payload, 'A', sizeof(payload));
   mock_object_close_err_payload_size = sizeof(payload);

   (*response)->status_code = 200;
   if ((*response)->write_cb != NULL)
   {
      mock_object_close_err_write_cb_ret = (*response)->write_cb(payload, sizeof(payload), (*response)->write_userdata);
   }

   return 0;
}

MCTF_TEST_NEGATIVE(test_object_download_close_error)
{
   struct main_configuration* config = NULL;
   const struct object_storage_ops ops = {
      .name = "mock",
      .get_object = mock_object_close_err_get_object,
   };
   struct rlimit original;
   struct rlimit capped;
   void (*old_handler)(int) = SIG_ERR;
   char base_dir[] = "/tmp/pgmoneta_test_obj_close_XXXXXX";
   char staging_root[MAX_PATH];
   char manifest_path[MAX_PATH];
   char target_file[MAX_PATH];
   char tmp_file[MAX_PATH];
   FILE* f = NULL;
   bool dir_created = false;
   bool shmem_locally_allocated = false;
   int rc = 0;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem),
                         0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }

   config = (struct main_configuration*)shmem;
   config->common.servers[0].workers = 0;
   config->common.servers[0].progress_enabled = 0;

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base_dir), cleanup, "Failed to create temporary directory");
   dir_created = true;

   snprintf(staging_root, sizeof(staging_root), "%s/staging/", base_dir);
   snprintf(manifest_path, sizeof(manifest_path), "%s/staging/backup.manifest.tmp", base_dir);
   snprintf(target_file, sizeof(target_file), "%s/staging/data/PG_VERSION", base_dir);
   snprintf(tmp_file, sizeof(tmp_file), "%s/staging/data/PG_VERSION.tmp", base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staging_root), 0, cleanup, "Failed to create staging directory");

   f = fopen(manifest_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "Failed to create manifest file");
   fprintf(f, "PG_VERSION,hash_1\n");
   fclose(f);
   f = NULL;

   mock_object_close_err_write_cb_ret = 0;
   mock_object_close_err_payload_size = 0;

   PGMONETA_FAULT_BEGIN(original, old_handler);
   MCTF_ASSERT(old_handler != SIG_ERR, cleanup, "failed to ignore SIGXFSZ");
   capped = original;
   capped.rlim_cur = 512;
   MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &capped), 0, cleanup, "failed to cap file size");
   rc = pgmoneta_object_download_files(&ops, "backup", staging_root, 0,
                                       COMPRESSION_NONE, ENCRYPTION_NONE);
   MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &original), 0, cleanup, "failed to restore file-size limit");
   PGMONETA_FAULT_END(original, old_handler);

   MCTF_ASSERT(mock_object_close_err_payload_size > 0 && mock_object_close_err_write_cb_ret == mock_object_close_err_payload_size,
               cleanup, "expected write callback to succeed so the failure happens in close()");
   MCTF_ASSERT_INT_EQ(rc, 1, cleanup, "object download reported success after close failure");
   MCTF_ASSERT(!pgmoneta_exists(target_file), cleanup, "failed download published destination file");
   MCTF_ASSERT(!pgmoneta_exists(tmp_file), cleanup, "failed download left temporary file behind");

cleanup:
   if (old_handler != SIG_ERR)
   {
      PGMONETA_FAULT_END(original, old_handler);
   }
   if (f != NULL)
   {
      fclose(f);
   }
   if (dir_created)
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int mock_object_bootstrap_close_err_calls = 0;

static int
mock_object_bootstrap_close_err_get_object(int server __attribute__((unused)),
                                           char* root __attribute__((unused)),
                                           char* relative_path __attribute__((unused)),
                                           struct http_response** response)
{
   struct http_response* resp = NULL;
   char* payload = NULL;

   mock_object_bootstrap_close_err_calls++;

   if (response == NULL)
   {
      return 1;
   }

   resp = (struct http_response*)calloc(1, sizeof(struct http_response));
   payload = (char*)malloc(768);
   if (resp == NULL || payload == NULL)
   {
      free(resp);
      free(payload);
      return 1;
   }

   memset(payload, 'B', 768);
   resp->status_code = 200;
   resp->payload.data = payload;
   resp->payload.data_size = 768;
   *response = resp;

   return 0;
}

MCTF_TEST_NEGATIVE(test_object_bootstrap_close_error)
{
   struct main_configuration* config = NULL;
   const struct object_storage_ops ops = {
      .name = "mock",
      .get_object = mock_object_bootstrap_close_err_get_object,
   };
   struct rlimit original;
   struct rlimit capped;
   void (*old_handler)(int) = SIG_ERR;
   char base_dir[] = "/tmp/pgmoneta_test_obj_boot_close_XXXXXX";
   char staging_root[MAX_PATH];
   char sha512_tmp[MAX_PATH];
   bool dir_created = false;
   bool shmem_locally_allocated = false;
   int rc = 0;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem),
                         0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }

   config = (struct main_configuration*)shmem;
   config->common.servers[0].progress_enabled = 0;

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base_dir), cleanup, "Failed to create temporary directory");
   dir_created = true;

   snprintf(staging_root, sizeof(staging_root), "%s/staging/", base_dir);
   snprintf(sha512_tmp, sizeof(sha512_tmp), "%s/staging/backup.sha512.tmp", base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staging_root), 0, cleanup, "Failed to create staging directory");

   mock_object_bootstrap_close_err_calls = 0;

   PGMONETA_FAULT_BEGIN(original, old_handler);
   MCTF_ASSERT(old_handler != SIG_ERR, cleanup, "failed to ignore SIGXFSZ");
   capped = original;
   capped.rlim_cur = 256;
   MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &capped), 0, cleanup, "failed to cap file size");
   rc = pgmoneta_object_bootstrap(&ops, "backup", 0, staging_root);
   MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &original), 0, cleanup, "failed to restore file-size limit");
   PGMONETA_FAULT_END(original, old_handler);

   MCTF_ASSERT_INT_EQ(rc, 1, cleanup, "object bootstrap reported success after close failure");
   MCTF_ASSERT_INT_EQ(mock_object_bootstrap_close_err_calls, 1, cleanup,
                      "object bootstrap did not fail on the first file close error");
   MCTF_ASSERT(!pgmoneta_exists(sha512_tmp), cleanup, "failed bootstrap left temporary file behind");

cleanup:
   if (old_handler != SIG_ERR)
   {
      PGMONETA_FAULT_END(original, old_handler);
   }
   if (dir_created)
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_sequential_error_propagates)
{
   char base_dir[MAX_PATH] = {0};
   char good_file[MAX_PATH] = {0};
   char bad_file[MAX_PATH] = {0};
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct json* files = NULL;
   bool shmem_locally_allocated = false;

   if (geteuid() == 0)
   {
      MCTF_SKIP("chmod 0000 remains readable by root");
   }

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;
   config->workers = 0;
   config->common.servers[0].workers = 0;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/manifest_seq_err_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "Failed to create temp dir");

   pgmoneta_snprintf(good_file, sizeof(good_file), "%s/good.bin", base_dir);
   fp = fopen(good_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create good file");
   fprintf(fp, "GOOD");
   fclose(fp);
   fp = NULL;

   pgmoneta_snprintf(bad_file, sizeof(bad_file), "%s/bad.bin", base_dir);
   fp = fopen(bad_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create bad file");
   fprintf(fp, "BAD");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&files), 0, cleanup, "Failed to create files json");
   MCTF_ASSERT_INT_EQ(pgmoneta_generate_files_manifest(base_dir, files, 0, NULL), 0,
                      cleanup, "Sequential manifest should succeed when all files are readable");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(files), 2, cleanup, "Expected 2 entries in sequential manifest");
   pgmoneta_json_destroy(files);
   files = NULL;

   MCTF_ASSERT_INT_EQ(chmod(bad_file, 0000), 0, cleanup, "chmod 0000 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&files), 0, cleanup, "Failed to create files json");
   MCTF_ASSERT_INT_EQ(pgmoneta_generate_files_manifest(base_dir, files, 0, NULL), 1,
                      cleanup, "Sequential manifest must fail cleanly on unreadable file");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(files), 0, cleanup, "Failed sequential manifest must stay empty");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   if (bad_file[0] != '\0')
   {
      chmod(bad_file, 0644);
   }
   pgmoneta_json_destroy(files);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wf_hash_sequential_error_propagates)
{
   char base_dir[MAX_PATH] = {0};
   char server_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char b_dir[MAX_PATH] = {0};
   char b_data[MAX_PATH] = {0};
   char good_file[MAX_PATH] = {0};
   char bad_link[MAX_PATH] = {0};
   char sha512_path[MAX_PATH] = {0};
   char sha256_path[MAX_PATH] = {0};
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct workflow* wf512 = NULL;
   struct workflow* wf256 = NULL;
   struct art* nodes = NULL;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;
   config->workers = 0;
   config->common.servers[0].workers = 0;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/wf_hash_seq_err_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);

   pgmoneta_snprintf(server_dir, sizeof(server_dir), "%s/%s/", base_dir, config->common.servers[0].name);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%sbackup/", server_dir);
   pgmoneta_snprintf(b_dir, sizeof(b_dir), "%s20260101000000", backup_dir);
   pgmoneta_snprintf(b_data, sizeof(b_data), "%s/data", b_dir);
   pgmoneta_snprintf(good_file, sizeof(good_file), "%s/good.bin", b_data);
   pgmoneta_snprintf(bad_link, sizeof(bad_link), "%s/broken_link", b_data);
   pgmoneta_snprintf(sha512_path, sizeof(sha512_path), "%s/backup.sha512", b_dir);
   pgmoneta_snprintf(sha256_path, sizeof(sha256_path), "%s/backup.sha256", b_dir);

   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "Failed to create base_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(server_dir), 0, cleanup, "Failed to create server_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(backup_dir), 0, cleanup, "Failed to create backup_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b_dir), 0, cleanup, "Failed to create b_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b_data), 0, cleanup, "Failed to create b_data");

   fp = fopen(good_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create good file");
   fprintf(fp, "GOOD");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(symlink("/nonexistent/pgmoneta_missing_target", bad_link), 0, cleanup, "Failed to create dangling symlink");

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create nodes ART");
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260101000000", ValueString);

   wf512 = pgmoneta_create_sha512();
   MCTF_ASSERT_PTR_NONNULL(wf512, cleanup, "Failed to create sha512 workflow");
   MCTF_ASSERT_INT_EQ(wf512->execute(wf512->name(), nodes), 1, cleanup,
                      "SHA512 workflow must fail without crashing when workers == 0 and a file fails");
   MCTF_ASSERT(!pgmoneta_exists(sha512_path), cleanup, "backup.sha512 must not be written on sequential hash failure");

   wf256 = pgmoneta_create_sha256();
   MCTF_ASSERT_PTR_NONNULL(wf256, cleanup, "Failed to create sha256 workflow");
   MCTF_ASSERT_INT_EQ(wf256->execute(wf256->name(), nodes), 1, cleanup,
                      "SHA256 workflow must fail without crashing when workers == 0 and a file fails");
   MCTF_ASSERT(!pgmoneta_exists(sha256_path), cleanup, "backup.sha256 must not be written on sequential hash failure");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(wf512);
   free(wf256);
   pgmoneta_art_destroy(nodes);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
verify_manifest_sizes(char* dir, size_t c_size)
{
   struct art* sizes = NULL;
   struct art* checksums = NULL;
   int ret = 1;

   if (pgmoneta_art_create(&sizes) || pgmoneta_art_create(&checksums))
   {
      goto done;
   }
   pgmoneta_art_insert(sizes, "a", 3, ValueUInt64);
   pgmoneta_art_insert(sizes, "notes\"v2.txt", 5, ValueUInt64);
   pgmoneta_art_insert(sizes, "c", (uintptr_t)c_size, ValueUInt64);
   pgmoneta_art_insert(checksums, "a", (uintptr_t)"aaaaaaaa", ValueString);
   pgmoneta_art_insert(checksums, "notes\"v2.txt", (uintptr_t)"bbbbbbbb", ValueString);
   pgmoneta_art_insert(checksums, "c", (uintptr_t)"cccccccc", ValueString);

   ret = pgmoneta_manifest_checksum_verify(dir, checksums, sizes);

done:
   pgmoneta_art_destroy(sizes);
   pgmoneta_art_destroy(checksums);
   return ret;
}

MCTF_TEST_NEGATIVE(test_manifest_checksum_verify_escaped_path)
{
   char dir[] = "/tmp/pgmoneta_manifest_XXXXXX";
   char path[MAX_PATH] = {0};
   FILE* file = NULL;
   bool created = false;

   pgmoneta_test_setup();

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(dir), cleanup, "could not create a temporary directory");
   created = true;
   pgmoneta_snprintf(path, sizeof(path), "%s/backup_manifest", dir);
   file = fopen(path, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "could not create backup_manifest");
   fputs("{ \"PostgreSQL-Backup-Manifest-Version\": 1,\n\"Files\": [\n"
         "{ \"Path\": \"a\", \"Size\": 3, \"Checksum-Algorithm\": \"CRC32C\", \"Checksum\": \"aaaaaaaa\" },\n"
         "{ \"Path\": \"notes\\\"v2.txt\", \"Size\": 5, \"Checksum-Algorithm\": \"CRC32C\", \"Checksum\": \"bbbbbbbb\" },\n"
         "{ \"Path\": \"c\", \"Size\": 7, \"Checksum-Algorithm\": \"CRC32C\", \"Checksum\": \"cccccccc\" }\n"
         "],\n\"Manifest-Checksum\": \"00\"}\n",
         file);
   fclose(file);
   file = NULL;

   MCTF_ASSERT_INT_EQ(verify_manifest_sizes(dir, 7), 0, cleanup, "matching files must verify");
   MCTF_ASSERT_INT_EQ(verify_manifest_sizes(dir, 8), 1, cleanup,
                      "a file after a path with an escaped quote must still be checked");

   /* a manifest cut off after a complete entry must fail, not pass or loop */
   file = fopen(path, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "could not rewrite backup_manifest");
   fputs("{ \"PostgreSQL-Backup-Manifest-Version\": 1,\n\"Files\": [\n"
         "{ \"Path\": \"a\", \"Size\": 3, \"Checksum-Algorithm\": \"CRC32C\", \"Checksum\": \"aaaaaaaa\" },\n",
         file);
   fclose(file);
   file = NULL;
   MCTF_ASSERT_INT_EQ(verify_manifest_sizes(dir, 7), 1, cleanup, "a cut-off manifest must not verify");

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   if (created)
   {
      unlink(path);
      rmdir(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_link_workflow_cleanup_and_error_propagation)
{
   char base_dir[MAX_PATH] = {0};
   char server_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char b1_dir[MAX_PATH] = {0};
   char b2_dir[MAX_PATH] = {0};
   char b1_data[MAX_PATH] = {0};
   char b2_data[MAX_PATH] = {0};
   char b1_sub[MAX_PATH] = {0};
   char b1_file[MAX_PATH] = {0};
   char b2_file[MAX_PATH] = {0};
   char b1_manifest[MAX_PATH] = {0};
   char b2_manifest[MAX_PATH] = {0};
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct backup* b1 = NULL;
   struct backup* b2 = NULL;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;
   config->workers = 2;
   config->common.servers[0].workers = 2;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/wf_link_cleanup_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);

   pgmoneta_snprintf(server_dir, sizeof(server_dir), "%s/%s/", base_dir, config->common.servers[0].name);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%sbackup/", server_dir);
   pgmoneta_snprintf(b1_dir, sizeof(b1_dir), "%s20260101000000", backup_dir);
   pgmoneta_snprintf(b2_dir, sizeof(b2_dir), "%s20260102000000", backup_dir);
   pgmoneta_snprintf(b1_data, sizeof(b1_data), "%s/data", b1_dir);
   pgmoneta_snprintf(b2_data, sizeof(b2_data), "%s/data", b2_dir);
   pgmoneta_snprintf(b1_sub, sizeof(b1_sub), "%s/missing_in_target", b1_data);
   pgmoneta_snprintf(b1_file, sizeof(b1_file), "%s/same.dat", b1_data);
   pgmoneta_snprintf(b2_file, sizeof(b2_file), "%s/same.dat", b2_data);
   pgmoneta_snprintf(b1_manifest, sizeof(b1_manifest), "%s/backup.manifest", b1_dir);
   pgmoneta_snprintf(b2_manifest, sizeof(b2_manifest), "%s/backup.manifest", b2_dir);

   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "Failed to create base_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(server_dir), 0, cleanup, "Failed to create server_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(backup_dir), 0, cleanup, "Failed to create backup_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b1_dir), 0, cleanup, "Failed to create b1_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_dir), 0, cleanup, "Failed to create b2_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b1_data), 0, cleanup, "Failed to create b1_data");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_data), 0, cleanup, "Failed to create b2_data");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b1_sub), 0, cleanup, "Failed to create b1_sub");

   /* Missing target subdirectory must fail pgmoneta_relink */
   MCTF_ASSERT_INT_EQ(pgmoneta_relink(b1_data, b2_data, NULL), 1, cleanup,
                      "pgmoneta_relink must propagate recursive directory open errors");

   if (geteuid() != 0)
   {
      /* Unreadable source subdirectory must fail pgmoneta_link_comparefiles */
      MCTF_ASSERT_INT_EQ(chmod(b1_sub, 0000), 0, cleanup, "chmod 0000 on b1_sub failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_link_comparefiles(b1_data, b2_data, NULL), 1, cleanup,
                         "pgmoneta_link_comparefiles must propagate recursive directory open errors");
      MCTF_ASSERT_INT_EQ(chmod(b1_sub, 0755), 0, cleanup, "chmod 0755 on b1_sub failed");

      fp = fopen(b1_file, "w");
      MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1 same.dat");
      fprintf(fp, "SAME");
      fclose(fp);
      fp = NULL;

      fp = fopen(b2_file, "w");
      MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2 same.dat");
      fprintf(fp, "SAME");
      fclose(fp);
      fp = NULL;

      fp = fopen(b1_manifest, "w");
      MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1_manifest");
      fprintf(fp, "same.dat,hash_same\n");
      fclose(fp);
      fp = NULL;

      fp = fopen(b2_manifest, "w");
      MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2_manifest");
      fprintf(fp, "same.dat,hash_same\n");
      fclose(fp);
      fp = NULL;

      b1 = (struct backup*)calloc(1, sizeof(struct backup));
      b2 = (struct backup*)calloc(1, sizeof(struct backup));
      MCTF_ASSERT_PTR_NONNULL(b1, cleanup, "Failed to allocate b1");
      MCTF_ASSERT_PTR_NONNULL(b2, cleanup, "Failed to allocate b2");
      pgmoneta_snprintf(b1->label, sizeof(b1->label), "20260101000000");
      b1->valid = VALID_TRUE;
      b1->major_version = 17;
      pgmoneta_snprintf(b2->label, sizeof(b2->label), "20260102000000");
      b2->valid = VALID_TRUE;
      b2->major_version = 17;

      MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b1), 0, cleanup, "Failed to save b1 info");
      MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b2), 0, cleanup, "Failed to save b2 info");

      /* Delete workflow must abort before removing b1 when pgmoneta_relink fails */
      MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create delete nodes ART");
      pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
      pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260101000000", ValueString);
      wf = pgmoneta_create_delete_backup();
      MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to create delete workflow");
      MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 1, cleanup,
                         "delete workflow must fail when pgmoneta_relink fails");
      MCTF_ASSERT(pgmoneta_exists(b1_dir), cleanup,
                  "delete workflow must not remove backup directory after relink failure");
      free(wf);
      wf = NULL;
      pgmoneta_art_destroy(nodes);
      nodes = NULL;

      MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create nodes ART");
      pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
      pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260102000000", ValueString);
      pgmoneta_art_insert(nodes, NODE_SERVER_BASE, (uintptr_t)server_dir, ValueString);
      pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)backup_dir, ValueString);
      pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)b2, ValueMem);
      b2 = NULL;

      /* Read-only b2_dir makes pgmoneta_save_info fail after workers are destroyed */
      MCTF_ASSERT_INT_EQ(chmod(b2_dir, 0555), 0, cleanup, "chmod 0555 on b2_dir failed");

      wf = pgmoneta_create_link();
      MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to create link workflow");
      MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 1, cleanup,
                         "link workflow must fail without double-freeing workers on save_info failure");
      free(wf);
      wf = NULL;
      pgmoneta_art_destroy(nodes);
      nodes = NULL;
   }

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   if (b1_sub[0] != '\0')
   {
      chmod(b1_sub, 0755);
   }
   if (b2_dir[0] != '\0')
   {
      chmod(b2_dir, 0755);
   }
   free(wf);
   pgmoneta_art_destroy(nodes);
   free(b1);
   free(b2);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_wf_verify_sequential_mismatch)
{
   char base_dir[MAX_PATH] = {0};
   char server_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char b_dir[MAX_PATH] = {0};
   char b_data[MAX_PATH] = {0};
   char good_file[MAX_PATH] = {0};
   char bad_file[MAX_PATH] = {0};
   char manifest_path[MAX_PATH] = {0};
   char* good_hash = NULL;
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct deque* failed = NULL;
   struct deque* all = NULL;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;
   config->workers = 0;
   config->common.servers[0].workers = 0;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/wf_verify_test_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);

   pgmoneta_snprintf(server_dir, sizeof(server_dir), "%s/%s/", base_dir, config->common.servers[0].name);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%sbackup/", server_dir);
   pgmoneta_snprintf(b_dir, sizeof(b_dir), "%s20260101000000", backup_dir);
   pgmoneta_snprintf(b_data, sizeof(b_data), "%s/data", b_dir);
   pgmoneta_snprintf(good_file, sizeof(good_file), "%s/good.bin", b_data);
   pgmoneta_snprintf(bad_file, sizeof(bad_file), "%s/bad.bin", b_data);
   pgmoneta_snprintf(manifest_path, sizeof(manifest_path), "%s/backup.manifest", b_dir);

   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "Failed to create base_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(server_dir), 0, cleanup, "Failed to create server_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(backup_dir), 0, cleanup, "Failed to create backup_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b_dir), 0, cleanup, "Failed to create b_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b_data), 0, cleanup, "Failed to create b_data");

   fp = fopen(good_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create good.bin");
   fprintf(fp, "GOOD");
   fclose(fp);
   fp = NULL;

   fp = fopen(bad_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create bad.bin");
   fprintf(fp, "TAMPERED");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_create_sha512_file(good_file, &good_hash), 0, cleanup, "Failed to hash good.bin");

   fp = fopen(manifest_path, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to write backup.manifest");
   fprintf(fp, "good.bin,%s\n", good_hash);
   fprintf(fp, "bad.bin,%0128d\n", 0);
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create nodes ART");
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260101000000", ValueString);
   pgmoneta_art_insert(nodes, USER_FILES, (uintptr_t)NODE_ALL, ValueString);
   pgmoneta_art_insert(nodes, NODE_TARGET_BASE, (uintptr_t)b_data, ValueString);

   wf = pgmoneta_create_verify();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to create verify workflow");
   MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 0, cleanup,
                      "Sequential verify execution should complete and populate results");

   failed = (struct deque*)pgmoneta_art_search(nodes, NODE_FAILED);
   all = (struct deque*)pgmoneta_art_search(nodes, NODE_ALL);
   MCTF_ASSERT_PTR_NONNULL(failed, cleanup, "NODE_FAILED must be populated");
   MCTF_ASSERT_PTR_NONNULL(all, cleanup, "NODE_ALL must be populated");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(failed), 1, cleanup,
                      "Sequential verify must catch hash mismatch in NODE_FAILED");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(all), 1, cleanup,
                      "Sequential verify must record valid file in NODE_ALL");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(good_hash);
   free(wf);
   pgmoneta_art_destroy(nodes);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_wal_ranges)
{
   struct json* ranges = NULL;
   struct json_iterator* iter = NULL;
   struct json* range = NULL;
   char history[MAX_PATH];
   FILE* file = NULL;

   pgmoneta_test_setup();
   snprintf(history, sizeof(history), "%s/manifest_history_%d", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 1, NULL, &ranges), 0, cleanup, "same timeline range failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(ranges), 1, cleanup, "expected one range");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(ranges, &iter), 0, cleanup, "iterator failed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "Start-LSN"), "0/100"), cleanup, "start LSN changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "End-LSN"), "0/300"), cleanup, "end LSN changed");
   pgmoneta_json_iterator_destroy(iter);
   iter = NULL;
   pgmoneta_json_destroy(ranges);
   ranges = NULL;
   file = fopen(history, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "history open failed");
   fprintf(file, "1\t0/00000200\ttest promotion\n");
   fclose(file);
   file = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 2, history, &ranges), 0, cleanup, "history range failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(ranges), 2, cleanup, "expected two ranges");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(ranges, &iter), 0, cleanup, "iterator failed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing first range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_get(range, "Timeline"), 1, cleanup, "first timeline changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "End-LSN"), "0/00000200"), cleanup, "switch LSN changed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing second range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_get(range, "Timeline"), 2, cleanup, "second timeline changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "Start-LSN"), "0/00000200"), cleanup, "switch LSN changed");
cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   unlink(history);
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(ranges);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_relink_copy_failure)
{
   char base_dir[MAX_PATH] = {0};
   char from_dir[MAX_PATH] = {0};
   char to_dir[MAX_PATH] = {0};
   char from_file[MAX_PATH] = {0};
   char to_file[MAX_PATH] = {0};
   char tmp_file[MAX_PATH] = {0};
   char other_file[MAX_PATH] = {0};
   char buf[16] = {0};
   char* target = NULL;
   FILE* fp = NULL;
   struct workers* workers = NULL;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();

   /* root can read the unreadable file, so the copy would not fail */
   if (geteuid() == 0)
   {
      goto cleanup;
   }

   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/relink_copy_failure_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(from_dir, sizeof(from_dir), "%s/from", base_dir);
   pgmoneta_snprintf(to_dir, sizeof(to_dir), "%s/to", base_dir);
   pgmoneta_snprintf(from_file, sizeof(from_file), "%s/same.dat", from_dir);
   pgmoneta_snprintf(to_file, sizeof(to_file), "%s/same.dat", to_dir);
   pgmoneta_snprintf(tmp_file, sizeof(tmp_file), "%s.tmp", to_file);
   pgmoneta_snprintf(other_file, sizeof(other_file), "%s/other.dat", base_dir);

   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(from_dir), 0, cleanup, "Failed to create from_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(to_dir), 0, cleanup, "Failed to create to_dir");

   fp = fopen(from_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create from same.dat");
   fprintf(fp, "SAME");
   fclose(fp);
   fp = NULL;

   /* the newer backup links to the file of the backup being deleted */
   MCTF_ASSERT_INT_EQ(pgmoneta_symlink_file(to_file, from_file), 0, cleanup, "Failed to create the link");

   /* an unreadable source makes the copy fail */
   MCTF_ASSERT_INT_EQ(chmod(from_file, 0000), 0, cleanup, "chmod 0000 on from same.dat failed");

   /* Without workers the failure must be returned, and the link must stay */
   MCTF_ASSERT_INT_EQ(pgmoneta_relink(from_dir, to_dir, NULL), 1, cleanup,
                      "pgmoneta_relink must fail when a copy fails");
   MCTF_ASSERT(pgmoneta_is_symlink(to_file), cleanup, "the link must stay after a failed copy");
   MCTF_ASSERT(!pgmoneta_exists(tmp_file), cleanup, "the temporary copy must be removed");
   target = pgmoneta_get_symlink(to_file);
   MCTF_ASSERT_PTR_NONNULL(target, cleanup, "the link has no target");
   MCTF_ASSERT_STR_EQ(target, from_file, cleanup, "the link must point to the original file");
   free(target);
   target = NULL;

   /* With workers the failure must be in the outcome */
   MCTF_ASSERT_INT_EQ(pgmoneta_workers_initialize(2, &workers), 0, cleanup, "Failed to initialize workers");
   MCTF_ASSERT_INT_EQ(pgmoneta_relink(from_dir, to_dir, workers), 0, cleanup, "pgmoneta_relink must dispatch the task");
   pgmoneta_workers_wait(workers);
   MCTF_ASSERT(!pgmoneta_workers_outcome_ok(workers), cleanup, "a failed copy must be recorded in the workers outcome");
   pgmoneta_workers_destroy(workers);
   workers = NULL;
   MCTF_ASSERT(pgmoneta_is_symlink(to_file), cleanup, "the link must stay after a failed copy with workers");

   /* a .tmp link left by an earlier crash must not be written through */
   fp = fopen(other_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create other.dat");
   fprintf(fp, "KEEP");
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_symlink_file(tmp_file, other_file), 0, cleanup, "Failed to create the stale .tmp link");

   /* A readable source is copied in place of the link */
   MCTF_ASSERT_INT_EQ(chmod(from_file, 0644), 0, cleanup, "chmod 0644 on from same.dat failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_relink(from_dir, to_dir, NULL), 0, cleanup, "pgmoneta_relink must succeed");
   MCTF_ASSERT(!pgmoneta_is_symlink(to_file) && pgmoneta_is_file(to_file), cleanup, "the link must be replaced by the file");
   fp = fopen(to_file, "r");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to open the copied file");
   MCTF_ASSERT_INT_EQ((int)fread(buf, 1, sizeof(buf) - 1, fp), 4, cleanup, "the copied file has the wrong size");
   MCTF_ASSERT_STR_EQ(buf, "SAME", cleanup, "the copied file has the wrong content");
   fclose(fp);
   fp = NULL;

   memset(buf, 0, sizeof(buf));
   fp = fopen(other_file, "r");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to open other.dat");
   MCTF_ASSERT_INT_EQ((int)fread(buf, 1, sizeof(buf) - 1, fp), 4, cleanup, "other.dat has the wrong size");
   MCTF_ASSERT_STR_EQ(buf, "KEEP", cleanup, "the copy must not write through the stale .tmp link");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(target);
   if (workers != NULL)
   {
      pgmoneta_workers_wait(workers);
      pgmoneta_workers_destroy(workers);
   }
   if (from_file[0] != '\0')
   {
      chmod(from_file, 0644);
   }
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wf_link_uses_target_backup_major_version)
{
   char base_dir[MAX_PATH] = {0};
   char server_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char b1_dir[MAX_PATH] = {0};
   char b2_dir[MAX_PATH] = {0};
   char b3_dir[MAX_PATH] = {0};
   char b1_data[MAX_PATH] = {0};
   char b2_data[MAX_PATH] = {0};
   char b3_data[MAX_PATH] = {0};
   char b1_file[MAX_PATH] = {0};
   char b2_file[MAX_PATH] = {0};
   char b3_file[MAX_PATH] = {0};
   char b1_manifest[MAX_PATH] = {0};
   char b2_manifest[MAX_PATH] = {0};
   char b3_manifest[MAX_PATH] = {0};
   FILE* fp = NULL;
   struct main_configuration* config = NULL;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct backup* b1 = NULL;
   struct backup* b2 = NULL;
   struct backup* b3 = NULL;
   struct stat st;
   bool shmem_locally_allocated = false;

   pgmoneta_test_setup();
   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0, cleanup, "Failed to allocate shmem");
      shmem_locally_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup, "Failed to load test conf");
   config = (struct main_configuration*)shmem;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/wf_link_ver_test_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);

   pgmoneta_snprintf(server_dir, sizeof(server_dir), "%s/%s/", base_dir, config->common.servers[0].name);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%sbackup/", server_dir);
   pgmoneta_snprintf(b1_dir, sizeof(b1_dir), "%s20260101000000", backup_dir);
   pgmoneta_snprintf(b2_dir, sizeof(b2_dir), "%s20260102000000", backup_dir);
   pgmoneta_snprintf(b3_dir, sizeof(b3_dir), "%s20260103000000", backup_dir);
   pgmoneta_snprintf(b1_data, sizeof(b1_data), "%s/data", b1_dir);
   pgmoneta_snprintf(b2_data, sizeof(b2_data), "%s/data", b2_dir);
   pgmoneta_snprintf(b3_data, sizeof(b3_data), "%s/data", b3_dir);
   pgmoneta_snprintf(b1_file, sizeof(b1_file), "%s/data.bin", b1_data);
   pgmoneta_snprintf(b2_file, sizeof(b2_file), "%s/data.bin", b2_data);
   pgmoneta_snprintf(b3_file, sizeof(b3_file), "%s/data.bin", b3_data);
   pgmoneta_snprintf(b1_manifest, sizeof(b1_manifest), "%s/backup.manifest", b1_dir);
   pgmoneta_snprintf(b2_manifest, sizeof(b2_manifest), "%s/backup.manifest", b2_dir);
   pgmoneta_snprintf(b3_manifest, sizeof(b3_manifest), "%s/backup.manifest", b3_dir);

   pgmoneta_mkdir(base_dir);
   pgmoneta_mkdir(server_dir);
   pgmoneta_mkdir(backup_dir);
   pgmoneta_mkdir(b1_dir);
   pgmoneta_mkdir(b2_dir);
   pgmoneta_mkdir(b3_dir);
   pgmoneta_mkdir(b1_data);
   pgmoneta_mkdir(b2_data);
   pgmoneta_mkdir(b3_data);

   fp = fopen(b1_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1_file");
   fprintf(fp, "V17_DATA");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2_file");
   fprintf(fp, "V17_DATA");
   fclose(fp);
   fp = NULL;

   fp = fopen(b3_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b3_file");
   fprintf(fp, "V18_DATA");
   fclose(fp);
   fp = NULL;

   fp = fopen(b1_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b1_manifest");
   fprintf(fp, "data.bin,hash1\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b2_manifest");
   fprintf(fp, "data.bin,hash1\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b3_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "Failed to create b3_manifest");
   fprintf(fp, "data.bin,hash2\n");
   fclose(fp);
   fp = NULL;

   b1 = (struct backup*)calloc(1, sizeof(struct backup));
   b2 = (struct backup*)calloc(1, sizeof(struct backup));
   b3 = (struct backup*)calloc(1, sizeof(struct backup));
   MCTF_ASSERT_PTR_NONNULL(b1, cleanup, "Failed to allocate b1");
   MCTF_ASSERT_PTR_NONNULL(b2, cleanup, "Failed to allocate b2");
   MCTF_ASSERT_PTR_NONNULL(b3, cleanup, "Failed to allocate b3");
   pgmoneta_snprintf(b1->label, sizeof(b1->label), "20260101000000");
   b1->valid = VALID_TRUE;
   b1->major_version = 17;
   pgmoneta_snprintf(b2->label, sizeof(b2->label), "20260102000000");
   b2->valid = VALID_TRUE;
   b2->major_version = 17;
   pgmoneta_snprintf(b3->label, sizeof(b3->label), "20260103000000");
   b3->valid = VALID_TRUE;
   b3->major_version = 18;

   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b1), 0, cleanup, "Failed to save b1 info");
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b2), 0, cleanup, "Failed to save b2 info");
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_dir, b3), 0, cleanup, "Failed to save b3 info");

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "Failed to create nodes ART");
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"20260102000000", ValueString);
   pgmoneta_art_insert(nodes, NODE_SERVER_BASE, (uintptr_t)server_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)backup_dir, ValueString);
   pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)b2, ValueMem);
   b2 = NULL;

   wf = pgmoneta_create_link();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to create link workflow");
   MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 0, cleanup,
                      "link workflow should link target backup against same-major-version predecessor");

   MCTF_ASSERT_INT_EQ(lstat(b2_file, &st), 0, cleanup, "b2_file should still exist");
   MCTF_ASSERT(S_ISLNK(st.st_mode), cleanup,
               "b2_file must be linked to b1_file even when a newer backup has a different major_version");
   MCTF_ASSERT_INT_EQ(lstat(b1_file, &st), 0, cleanup, "b1_file should still exist");
   MCTF_ASSERT(!S_ISLNK(st.st_mode) && S_ISREG(st.st_mode), cleanup,
               "predecessor b1_file must remain a regular file");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(wf);
   pgmoneta_art_destroy(nodes);
   free(b1);
   free(b2);
   free(b3);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (!shmem_locally_allocated && shmem != NULL)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_add_file)
{
   struct json* files = NULL;
   struct json* references = NULL;
   struct json* file = NULL;
   struct json* borrowed = NULL;
   struct csv_writer* writer = NULL;
   FILE* input = NULL;
   char path[MAX_PATH];
   char line[64];

   pgmoneta_test_setup();
   snprintf(path, sizeof(path), "%s/manifest_add_%d.csv", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&files), 0, cleanup, "files allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&references), 0, cleanup, "references allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&file), 0, cleanup, "file allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_PATH, (uintptr_t)"base/1/file", ValueString), 0, cleanup, "path insertion failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_CHECKSUM, (uintptr_t)"checksum", ValueString), 0, cleanup, "checksum insertion failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_csv_writer_init(path, &writer), 0, cleanup, "writer failed");
   borrowed = file;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_add_file(files, file, writer, false), 0, cleanup, "owned file failed");
   file = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_add_file(references, borrowed, writer, true), 0, cleanup, "referenced file failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(files), 1, cleanup, "owned file missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(references), 1, cleanup, "referenced file missing");
   pgmoneta_csv_writer_destroy(writer);
   writer = NULL;
   input = fopen(path, "r");
   MCTF_ASSERT_PTR_NONNULL(input, cleanup, "CSV read failed");
   for (size_t i = 0; i < 2; i++)
   {
      MCTF_ASSERT_PTR_NONNULL(fgets(line, sizeof(line), input), cleanup, "CSV row missing");
      MCTF_ASSERT(pgmoneta_compare_string(line, "base/1/file,checksum\n"), cleanup, "CSV row changed");
   }
cleanup:
   if (input != NULL)
   {
      fclose(input);
   }
   if (writer != NULL)
   {
      pgmoneta_csv_writer_destroy(writer);
   }
   unlink(path);
   pgmoneta_json_destroy(file);
   pgmoneta_json_destroy(references);
   pgmoneta_json_destroy(files);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_wal_ranges_missing_history)
{
   struct json* ranges = NULL;

   pgmoneta_test_setup();
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 2, NULL, &ranges), 1, cleanup, "missing history accepted");
   MCTF_ASSERT_PTR_NULL(ranges, cleanup, "failed range was published");
cleanup:
   pgmoneta_json_destroy(ranges);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_import_special_filenames)
{
   char* names[] = {"base/1/plain", "base/1/comma,name", "base/1/quote\"name", "base/1/comma,quote\"name", "base/1/back\\slash"};
   struct json* manifest = NULL;
   struct json* parsed = NULL;
   struct json* ranges = NULL;
   struct json_iterator* iter = NULL;
   struct json* files = NULL;
   struct json* file = NULL;
   struct csv_writer* writer = NULL;
   struct csv_reader* reader = NULL;
   char** columns = NULL;
   int count = 0;
   int result;
   char path[MAX_PATH];
   char json_path[MAX_PATH];

   snprintf(path, sizeof(path), "%s/manifest_special_%d.csv", pgmoneta_get_tmpdir(), getpid());
   snprintf(json_path, sizeof(json_path), "%s/manifest_special_%d.json", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&files), 0, cleanup, "files allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_csv_writer_init(path, &writer), 0, cleanup, "writer init failed");
   for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&file), 0, cleanup, "file allocation failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_PATH, (uintptr_t)names[i], ValueString), 0, cleanup, "path insertion failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_CHECKSUM, (uintptr_t)"checksum", ValueString), 0, cleanup, "checksum insertion failed");
      pgmoneta_json_put(file, MANIFEST_FILE_KEY_SIZE, 0, ValueUInt64);
      pgmoneta_json_put(file, MANIFEST_FILE_KEY_LAST_MODIFIED, (uintptr_t)"2026-01-01 00:00:00 GMT", ValueString);
      pgmoneta_json_put(file, MANIFEST_FILE_KEY_CHECKSUM_ALGORITHM, (uintptr_t)"SHA512", ValueString);
      MCTF_ASSERT_INT_EQ(pgmoneta_manifest_add_file(files, file, writer, false), 0, cleanup, "manifest insertion failed");
      file = NULL;
   }
   result = pgmoneta_csv_writer_destroy(writer);
   writer = NULL;
   MCTF_ASSERT_INT_EQ(result, 0, cleanup, "writer close failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_csv_reader_init(path, &reader), 0, cleanup, "reader init failed");
   for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
   {
      MCTF_ASSERT(pgmoneta_csv_next_row(reader, &count, &columns), cleanup, "CSV row missing");
      MCTF_ASSERT_INT_EQ(count, 2, cleanup, "CSV column count changed");
      MCTF_ASSERT_STR_EQ(columns[0], names[i], cleanup, "CSV filename changed");
      MCTF_ASSERT_STR_EQ(columns[1], "checksum", cleanup, "CSV checksum changed");
      free(columns);
      columns = NULL;
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&manifest), 0, cleanup, "manifest allocation failed");
   pgmoneta_json_put(manifest, MANIFEST_KEY_VERSION, 1, ValueInt32);
   pgmoneta_json_put(manifest, MANIFEST_KEY_FILES, (uintptr_t)files, ValueJSONRef);
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/200", 1, 1, NULL, &ranges), 0, cleanup, "WAL ranges failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(manifest, MANIFEST_KEY_WAL_RANGES, (uintptr_t)ranges, ValueJSON), 0, cleanup, "range insertion failed");
   ranges = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_write_postgresql_manifest(manifest, json_path), 0, cleanup, "manifest write failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_read_file(json_path, &parsed), 0, cleanup, "manifest JSON invalid");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create((struct json*)pgmoneta_json_get(parsed, MANIFEST_KEY_FILES), &iter), 0, cleanup, "iterator failed");
   for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
   {
      MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "JSON file entry missing");
      MCTF_ASSERT_STR_EQ((char*)pgmoneta_json_get((struct json*)pgmoneta_value_data(iter->value), MANIFEST_FILE_KEY_PATH), names[i], cleanup, "JSON filename changed");
   }
cleanup:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(parsed);
   pgmoneta_json_destroy(manifest);
   pgmoneta_json_destroy(ranges);
   unlink(json_path);
   free(columns);
   pgmoneta_csv_reader_destroy(reader);
   pgmoneta_csv_writer_destroy(writer);
   pgmoneta_json_destroy(file);
   pgmoneta_json_destroy(files);
   unlink(path);
   MCTF_FINISH();
}
