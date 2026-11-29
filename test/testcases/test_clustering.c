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
#include <clustering.h>
#include <json.h>
#include <mctf.h>
#include <tscommon.h>

#include <string.h>

MCTF_TEST(test_clustering_request_format)
{
   struct json* j = NULL;
   struct json* header = NULL;
   struct json* request = NULL;
   char* server_name = "primary";

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_json_create(&j), cleanup, "json create failed");
   MCTF_ASSERT(!pgmoneta_json_create(&header), cleanup, "header create failed");
   MCTF_ASSERT(!pgmoneta_json_create(&request), cleanup, "request create failed");

   pgmoneta_json_put(header, CLUSTERING_ARGUMENT_COMMAND, (uintptr_t)CLUSTERING_GET_BACKUPS, ValueInt32);
   pgmoneta_json_put(header, CLUSTERING_ARGUMENT_ID, (uintptr_t)"node1", ValueString);
   pgmoneta_json_put(j, CLUSTERING_CATEGORY_HEADER, (uintptr_t)header, ValueJSON);

   pgmoneta_json_put(request, CLUSTERING_ARGUMENT_SERVER, (uintptr_t)server_name, ValueString);
   pgmoneta_json_put(j, CLUSTERING_CATEGORY_REQUEST, (uintptr_t)request, ValueJSON);

   MCTF_ASSERT((void*)pgmoneta_json_get(j, CLUSTERING_CATEGORY_HEADER) != NULL, cleanup, "header category missing");
   MCTF_ASSERT((void*)pgmoneta_json_get(j, CLUSTERING_CATEGORY_REQUEST) != NULL, cleanup, "request category missing");

   MCTF_ASSERT((int32_t)pgmoneta_json_get(header, CLUSTERING_ARGUMENT_COMMAND) == CLUSTERING_GET_BACKUPS,
               cleanup, "command mismatch");
   MCTF_ASSERT(!strcmp((char*)pgmoneta_json_get(request, CLUSTERING_ARGUMENT_SERVER), "primary"),
               cleanup, "server mismatch");

cleanup:
   if (j != NULL)
   {
      pgmoneta_json_destroy(j);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_clustering_response_error_format)
{
   struct json* j = NULL;
   struct json* outcome = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_json_create(&j), cleanup, "json create failed");

   MCTF_ASSERT(!pgmoneta_clustering_response_error(j, CLUSTERING_ERROR_UNKNOWN_COMMAND),
               cleanup, "clustering response error failed");

   outcome = (struct json*)pgmoneta_json_get(j, CLUSTERING_CATEGORY_OUTCOME);
   MCTF_ASSERT_PTR_NONNULL(outcome, cleanup, "outcome category missing");

   MCTF_ASSERT((bool)pgmoneta_json_get(outcome, CLUSTERING_ARGUMENT_STATUS) == false,
               cleanup, "status should be false on error");
   MCTF_ASSERT((int32_t)pgmoneta_json_get(outcome, CLUSTERING_ARGUMENT_ERROR) == CLUSTERING_ERROR_UNKNOWN_COMMAND,
               cleanup, "error code mismatch");

cleanup:
   if (j != NULL)
   {
      pgmoneta_json_destroy(j);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_clustering_response_ok_format)
{
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct timespec start_time;
   struct timespec end_time;

   pgmoneta_test_setup();

   clock_gettime(CLOCK_MONOTONIC, &start_time);
   clock_gettime(CLOCK_MONOTONIC, &end_time);

   MCTF_ASSERT(!pgmoneta_json_create(&j), cleanup, "json create failed");

   MCTF_ASSERT(!pgmoneta_clustering_response_ok(j, start_time, end_time),
               cleanup, "clustering response ok failed");

   outcome = (struct json*)pgmoneta_json_get(j, CLUSTERING_CATEGORY_OUTCOME);
   MCTF_ASSERT_PTR_NONNULL(outcome, cleanup, "outcome category missing");

   MCTF_ASSERT((bool)pgmoneta_json_get(outcome, CLUSTERING_ARGUMENT_STATUS) == true,
               cleanup, "status should be true on ok");
   MCTF_ASSERT((void*)pgmoneta_json_get(outcome, CLUSTERING_ARGUMENT_TIME) != NULL,
               cleanup, "time missing from outcome");

cleanup:
   if (j != NULL)
   {
      pgmoneta_json_destroy(j);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
