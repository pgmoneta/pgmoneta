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
#include <console.h>
#include <json.h>
#include <mctf.h>
#include <value.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

MCTF_TEST(test_console_generate_json_non_finite_values)
{
   struct console_metric metrics[4] = {
      {.name = "finite_metric", .type = "gauge", .value = 42.5},
      {.name = "nan_metric", .type = "gauge", .value = NAN},
      {.name = "pos_inf_metric", .type = "gauge", .value = INFINITY},
      {.name = "neg_inf_metric", .type = "gauge", .value = -INFINITY},
   };
   struct console_category categories[1] = {
      {.name = "general", .metrics = metrics, .metric_count = 4},
   };
   struct console_page console = {
      .categories = categories,
      .category_count = 1,
   };

   char* json_str = NULL;
   size_t json_size = 0;
   struct json* parsed = NULL;
   struct json* categories_arr = NULL;
   struct json_iterator* cat_iter = NULL;
   struct json* category = NULL;
   struct json* metrics_arr = NULL;
   struct json_iterator* metric_iter = NULL;
   int idx = 0;

   MCTF_ASSERT_INT_EQ(pgmoneta_console_generate_json(&console, &json_str, &json_size), 0, cleanup,
                      "console_generate_json failed");
   MCTF_ASSERT_PTR_NONNULL(json_str, cleanup, "json output is NULL");
   MCTF_ASSERT_INT_EQ((int)json_size, (int)strlen(json_str), cleanup, "json_size mismatch");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(json_str, &parsed), 0, cleanup,
                      "generated console JSON must be valid");
   MCTF_ASSERT_PTR_NONNULL(parsed, cleanup, "parsed JSON is NULL");

   categories_arr = (struct json*)pgmoneta_json_get(parsed, "categories");
   MCTF_ASSERT_PTR_NONNULL(categories_arr, cleanup, "categories array is NULL");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(categories_arr, &cat_iter), 0, cleanup,
                      "category iterator create failed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(cat_iter), cleanup, "expected one category");
   category = (struct json*)cat_iter->value->data;
   MCTF_ASSERT_PTR_NONNULL(category, cleanup, "category object is NULL");

   metrics_arr = (struct json*)pgmoneta_json_get(category, "metrics");
   MCTF_ASSERT_PTR_NONNULL(metrics_arr, cleanup, "metrics array is NULL");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(metrics_arr, &metric_iter), 0, cleanup,
                      "metric iterator create failed");

   while (pgmoneta_json_iterator_next(metric_iter))
   {
      struct json* metric_obj = (struct json*)metric_iter->value->data;
      enum value_type vtype = ValueNone;
      uintptr_t raw_val = pgmoneta_json_get_typed(metric_obj, "value", &vtype);

      if (idx == 0)
      {
         MCTF_ASSERT_INT_EQ(vtype, ValueDouble, cleanup, "finite metric must have double value");
         MCTF_ASSERT(fabs(pgmoneta_value_to_double(raw_val) - 42.5) < 1e-6, cleanup,
                     "finite metric value mismatch");
      }
      else
      {
         MCTF_ASSERT_PTR_NULL((void*)raw_val, cleanup, "non-finite metric must serialize as null");
      }
      idx++;
   }

   MCTF_ASSERT_INT_EQ(idx, 4, cleanup, "expected 4 metrics in parsed JSON");

cleanup:
   pgmoneta_json_iterator_destroy(metric_iter);
   pgmoneta_json_iterator_destroy(cat_iter);
   pgmoneta_json_destroy(parsed);
   free(json_str);
   MCTF_FINISH();
}
