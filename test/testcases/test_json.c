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
#include <json.h>
#include <tscommon.h>
#include <mctf.h>
#include <utils.h>
#include <value.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

MCTF_TEST(test_json_create)
{
   struct json* obj = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_json_create(&obj), cleanup, "json creation failed");
   MCTF_ASSERT_PTR_NONNULL(obj, cleanup, "json object is null");
   MCTF_ASSERT_INT_EQ(obj->type, JSONUnknown, cleanup, "json type should be JSONUnknown");

cleanup:
   pgmoneta_json_destroy(obj);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_put_basic)
{
   struct json* obj = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_json_create(&obj), cleanup, "json creation failed");
   MCTF_ASSERT_PTR_NONNULL(obj, cleanup, "json object is null");
   MCTF_ASSERT_INT_EQ(obj->type, JSONUnknown, cleanup, "json type should be JSONUnknown");

   MCTF_ASSERT(!pgmoneta_json_put(obj, "key1", (uintptr_t)"value1", ValueString), cleanup, "json put failed");
   MCTF_ASSERT(pgmoneta_json_contains_key(obj, "key1"), cleanup, "json should contain key1");
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_json_get(obj, "key1"), "value1", cleanup, "value mismatch");
   MCTF_ASSERT_INT_EQ(obj->type, JSONItem, cleanup, "json type should be JSONItem");

   // json only takes in certain types of value
   MCTF_ASSERT(pgmoneta_json_put(obj, "key2", (uintptr_t)"value1", ValueMem), cleanup, "should fail for ValueMem");
   MCTF_ASSERT(!pgmoneta_json_contains_key(obj, "key2"), cleanup, "should not contain key2");

   // item should not take entry input
   MCTF_ASSERT(pgmoneta_json_append(obj, (uintptr_t)"entry", ValueString), cleanup, "item should not append");

cleanup:
   pgmoneta_json_destroy(obj);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_append_basic)
{
   struct json* obj = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_json_create(&obj), cleanup, "json creation failed");
   MCTF_ASSERT_PTR_NONNULL(obj, cleanup, "json object is null");
   MCTF_ASSERT_INT_EQ(obj->type, JSONUnknown, cleanup, "json type should be JSONUnknown");

   MCTF_ASSERT(!pgmoneta_json_append(obj, (uintptr_t)"value1", ValueString), cleanup, "json append failed");
   MCTF_ASSERT_INT_EQ(obj->type, JSONArray, cleanup, "json type should be JSONArray");

   MCTF_ASSERT(pgmoneta_json_append(obj, (uintptr_t)"value2", ValueMem), cleanup, "should fail for ValueMem");
   MCTF_ASSERT(pgmoneta_json_put(obj, "key", (uintptr_t)"value", ValueString), cleanup, "array should not put");

cleanup:
   pgmoneta_json_destroy(obj);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_parse_to_string)
{
   struct json* obj = NULL;
   struct json* obj_parsed = NULL;
   char* str_obj = NULL;
   char* str_obj_parsed = NULL;

   struct json* int_array = NULL;
   struct json* str_array = NULL;
   struct json* json_item_shallow = NULL;

   struct json* json_array_nested_item1 = NULL;
   struct json* json_array_nested_item2 = NULL;
   struct json* json_array_item_nested = NULL;

   struct json* json_array_nested_array1 = NULL;
   struct json* json_array_nested_array2 = NULL;
   struct json* json_array_array_nested = NULL;

   struct json* json_item_nested_array1 = NULL;
   struct json* json_item_nested_array2 = NULL;
   struct json* json_item_array_nested = NULL;

   struct json* json_item_nested_item1 = NULL;
   struct json* json_item_nested_item2 = NULL;
   struct json* json_item_item_nested = NULL;

   pgmoneta_test_setup();

   pgmoneta_json_create(&obj);
   pgmoneta_json_create(&int_array);
   pgmoneta_json_create(&str_array);
   pgmoneta_json_create(&json_item_shallow);

   pgmoneta_json_create(&json_array_nested_item1);
   pgmoneta_json_create(&json_array_nested_item2);
   pgmoneta_json_create(&json_array_item_nested);

   pgmoneta_json_create(&json_array_nested_array1);
   pgmoneta_json_create(&json_array_nested_array2);
   pgmoneta_json_create(&json_array_array_nested);

   pgmoneta_json_create(&json_item_nested_array1);
   pgmoneta_json_create(&json_item_nested_array2);
   pgmoneta_json_create(&json_item_array_nested);

   pgmoneta_json_create(&json_item_nested_item1);
   pgmoneta_json_create(&json_item_nested_item2);
   pgmoneta_json_create(&json_item_item_nested);

   pgmoneta_json_put(obj, "int_array", (uintptr_t)int_array, ValueJSON);
   pgmoneta_json_put(obj, "str_array", (uintptr_t)str_array, ValueJSON);
   pgmoneta_json_put(obj, "json_item_shallow", (uintptr_t)json_item_shallow, ValueJSON);
   pgmoneta_json_put(obj, "json_array_item_nested", (uintptr_t)json_array_item_nested, ValueJSON);
   pgmoneta_json_put(obj, "json_array_array_nested", (uintptr_t)json_array_array_nested, ValueJSON);
   pgmoneta_json_put(obj, "json_item_array_nested", (uintptr_t)json_item_array_nested, ValueJSON);
   pgmoneta_json_put(obj, "json_item_item_nested", (uintptr_t)json_item_item_nested, ValueJSON);
   pgmoneta_json_put(obj, "empty_value", (uintptr_t)"", ValueString);
   pgmoneta_json_put(obj, "null_value", (uintptr_t)NULL, ValueString);

   pgmoneta_json_append(int_array, 1, ValueInt32);
   pgmoneta_json_append(int_array, 2, ValueInt32);
   pgmoneta_json_append(int_array, 3, ValueInt32);

   pgmoneta_json_append(str_array, (uintptr_t)"str1", ValueString);
   pgmoneta_json_append(str_array, (uintptr_t)"str2", ValueString);
   pgmoneta_json_append(str_array, (uintptr_t)"str3", ValueString);

   pgmoneta_json_put(json_item_shallow, "int", (uintptr_t)-1, ValueInt32);
   pgmoneta_json_put(json_item_shallow, "float", pgmoneta_value_from_float(-2.5), ValueFloat);
   pgmoneta_json_put(json_item_shallow, "double", pgmoneta_value_from_double(2.5), ValueDouble);
   pgmoneta_json_put(json_item_shallow, "bool_true", true, ValueBool);
   pgmoneta_json_put(json_item_shallow, "bool_false", false, ValueBool);
   pgmoneta_json_put(json_item_shallow, "string", (uintptr_t)"str", ValueString);

   pgmoneta_json_put(json_array_nested_item1, "1", 1, ValueInt32);
   pgmoneta_json_put(json_array_nested_item1, "2", 2, ValueInt32);
   pgmoneta_json_put(json_array_nested_item1, "3", 3, ValueInt32);
   pgmoneta_json_put(json_array_nested_item2, "1", (uintptr_t)"1", ValueString);
   pgmoneta_json_put(json_array_nested_item2, "2", (uintptr_t)"2", ValueString);
   pgmoneta_json_put(json_array_nested_item2, "3", (uintptr_t)"3", ValueString);
   pgmoneta_json_append(json_array_item_nested, (uintptr_t)json_array_nested_item1, ValueJSON);
   pgmoneta_json_append(json_array_item_nested, (uintptr_t)json_array_nested_item2, ValueJSON);

   pgmoneta_json_append(json_array_nested_array1, (uintptr_t)"1", ValueString);
   pgmoneta_json_append(json_array_nested_array1, (uintptr_t)"2", ValueString);
   pgmoneta_json_append(json_array_nested_array1, (uintptr_t)"3", ValueString);
   pgmoneta_json_append(json_array_nested_array2, true, ValueBool);
   pgmoneta_json_append(json_array_nested_array2, false, ValueBool);
   pgmoneta_json_append(json_array_nested_array2, false, ValueBool);
   pgmoneta_json_append(json_array_array_nested, (uintptr_t)json_array_nested_array1, ValueJSON);
   pgmoneta_json_append(json_array_array_nested, (uintptr_t)json_array_nested_array2, ValueJSON);

   pgmoneta_json_append(json_item_nested_array1, (uintptr_t)"1", ValueString);
   pgmoneta_json_append(json_item_nested_array1, (uintptr_t)"2", ValueString);
   pgmoneta_json_append(json_item_nested_array1, (uintptr_t)"3", ValueString);
   pgmoneta_json_append(json_item_nested_array2, true, ValueBool);
   pgmoneta_json_append(json_item_nested_array2, false, ValueBool);
   pgmoneta_json_append(json_item_nested_array2, true, ValueBool);
   pgmoneta_json_append(json_item_array_nested, (uintptr_t)json_item_nested_array1, ValueJSON);
   pgmoneta_json_append(json_item_array_nested, (uintptr_t)json_item_nested_array2, ValueJSON);

   pgmoneta_json_put(json_item_nested_item1, "1", 1, ValueInt32);
   pgmoneta_json_put(json_item_nested_item1, "2", 2, ValueInt32);
   pgmoneta_json_put(json_item_nested_item1, "3", 3, ValueInt32);
   pgmoneta_json_put(json_item_nested_item2, "1", (uintptr_t)"1", ValueString);
   pgmoneta_json_put(json_item_nested_item2, "2", (uintptr_t)"2", ValueString);
   pgmoneta_json_put(json_item_nested_item2, "3", (uintptr_t)"3", ValueString);
   pgmoneta_json_append(json_item_item_nested, (uintptr_t)json_item_nested_item1, ValueJSON);
   pgmoneta_json_append(json_item_array_nested, (uintptr_t)json_item_nested_item2, ValueJSON);

   str_obj = pgmoneta_json_to_string(obj, FORMAT_JSON, NULL, 0);
   MCTF_ASSERT(!pgmoneta_json_parse_string(str_obj, &obj_parsed), cleanup, "json parse failed");
   MCTF_ASSERT_PTR_NONNULL(obj_parsed, cleanup, "parsed object is null");

   str_obj_parsed = pgmoneta_json_to_string(obj_parsed, FORMAT_JSON, NULL, 0);
   MCTF_ASSERT_STR_EQ(str_obj, str_obj_parsed, cleanup, "json format mismatch");

   free(str_obj);
   str_obj = NULL;
   free(str_obj_parsed);
   str_obj_parsed = NULL;

   str_obj = pgmoneta_json_to_string(obj, FORMAT_TEXT, NULL, 0);
   str_obj_parsed = pgmoneta_json_to_string(obj_parsed, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_STR_EQ(str_obj, str_obj_parsed, cleanup, "text format mismatch");

cleanup:
   if (str_obj)
   {
      free(str_obj);
   }
   if (str_obj_parsed)
   {
      free(str_obj_parsed);
   }
   pgmoneta_json_destroy(obj);
   pgmoneta_json_destroy(obj_parsed);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_json_control_escape_invalid)
{
   struct json* object = NULL;
   char* invalid[] = {"{\"k\":\"\\u\"}", "{\"k\":\"\\u0\"}", "{\"k\":\"\\u00\"}",
                      "{\"k\":\"\\u000\"}", "{\"k\":\"\\u0000\"}", "{\"k\":\"\\u00zz\"}"};

   for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
   {
      MCTF_ASSERT(pgmoneta_json_parse_string(invalid[i], &object) != 0, cleanup, "invalid escape accepted");
      pgmoneta_json_destroy(object);
      object = NULL;
   }
cleanup:
   pgmoneta_json_destroy(object);
   MCTF_FINISH();
}

MCTF_TEST(test_json_control_bytes_round_trip)
{
   struct json* object = NULL;
   struct json* parsed = NULL;
   struct json* cloned = NULL;
   char input[2] = {0, 0};
   char expected[7];
   char* output = NULL;
   char* escaped = NULL;
   char* value;
   int formats[] = {FORMAT_JSON, FORMAT_JSON_COMPACT};

   for (int ch = 1; ch < 32; ch++)
   {
      input[0] = (char)ch;
      switch (ch)
      {
         case '\b':
            strcpy(expected, "\\b");
            break;
         case '\f':
            strcpy(expected, "\\f");
            break;
         case '\n':
            strcpy(expected, "\\n");
            break;
         case '\r':
            strcpy(expected, "\\r");
            break;
         case '\t':
            strcpy(expected, "\\t");
            break;
         default:
            snprintf(expected, sizeof(expected), "\\u%04x", ch);
            break;
      }
      escaped = pgmoneta_escape_string(input);
      MCTF_ASSERT_PTR_NONNULL(escaped, cleanup, "escape allocation failed");
      MCTF_ASSERT_STR_EQ(escaped, expected, cleanup, "incorrect control escape");
      free(escaped);
      escaped = NULL;
      MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&object), 0, cleanup, "create failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_json_put(object, input, (uintptr_t)input, ValueString), 0, cleanup, "put failed");
      for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
      {
         output = pgmoneta_json_to_string(object, formats[i], NULL, 0);
         MCTF_ASSERT_PTR_NONNULL(output, cleanup, "serialization failed");
         MCTF_ASSERT(strstr(output, expected) != NULL, cleanup, "serialized control not escaped");
         MCTF_ASSERT(strchr(output, ch) == NULL || ch == '\n' || ch == '\t' || ch == '\r', cleanup, "raw control emitted");
         MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(output, &parsed), 0, cleanup, "parse failed");
         value = (char*)pgmoneta_json_get(parsed, input);
         MCTF_ASSERT_PTR_NONNULL(value, cleanup, "control key missing");
         MCTF_ASSERT_STR_EQ(value, input, cleanup, "control value changed");
         free(output);
         output = NULL;
         pgmoneta_json_destroy(parsed);
         parsed = NULL;
      }
      MCTF_ASSERT_INT_EQ(pgmoneta_json_clone(object, &cloned), 0, cleanup, "clone failed");
      value = (char*)pgmoneta_json_get(cloned, input);
      MCTF_ASSERT_PTR_NONNULL(value, cleanup, "clone key missing");
      MCTF_ASSERT_STR_EQ(value, input, cleanup, "clone value changed");
      pgmoneta_json_destroy(cloned);
      cloned = NULL;
      pgmoneta_json_destroy(object);
      object = NULL;
   }
cleanup:
   free(escaped);
   free(output);
   pgmoneta_json_destroy(object);
   pgmoneta_json_destroy(parsed);
   pgmoneta_json_destroy(cloned);
   MCTF_FINISH();
}

MCTF_TEST(test_json_escape_round_trip)
{
   struct json* obj = NULL;
   struct json* parsed = NULL;
   struct json* cloned = NULL;
   char* str = NULL;
   char* value = NULL;
   struct
   {
      char* key;
      char* value;
      char* serialized;
   } cases[] = {
      {"k", "plain text", "{\"k\":\"plain text\"}"},
      {"k", "don't delete", "{\"k\":\"don't delete\"}"},
      {"k", "it's \"quoted\"", "{\"k\":\"it's \\\"quoted\\\"\"}"},
      {"k", "a\\\"b\\'c\\", "{\"k\":\"a\\\\\\\"b\\\\'c\\\\\"}"},
      {"it's", "v", "{\"it's\":\"v\"}"},
      {"k", "\" \\ \n \t \r", "{\"k\":\"\\\" \\\\ \\n \\t \\r\"}"},
      {"k", "caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x98\x80", "{\"k\":\"caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x98\x80\"}"},
   };

   pgmoneta_test_setup();

   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      pgmoneta_json_create(&obj);
      pgmoneta_json_put(obj, cases[i].key, (uintptr_t)cases[i].value, ValueString);

      str = pgmoneta_json_to_string(obj, FORMAT_JSON_COMPACT, NULL, 0);
      MCTF_ASSERT_PTR_NONNULL(str, cleanup, "case %zu: to_string failed", i);
      MCTF_ASSERT_STR_EQ(str, cases[i].serialized, cleanup, "case %zu: serialized as %s", i, str);

      MCTF_ASSERT(!pgmoneta_json_parse_string(str, &parsed), cleanup, "case %zu: parse failed for %s", i, str);
      value = (char*)pgmoneta_json_get(parsed, cases[i].key);
      MCTF_ASSERT_PTR_NONNULL(value, cleanup, "case %zu: key missing after parse", i);
      MCTF_ASSERT_STR_EQ(value, cases[i].value, cleanup, "case %zu: value changed by parse", i);

      MCTF_ASSERT(!pgmoneta_json_clone(obj, &cloned), cleanup, "case %zu: clone failed", i);
      value = (char*)pgmoneta_json_get(cloned, cases[i].key);
      MCTF_ASSERT_PTR_NONNULL(value, cleanup, "case %zu: key missing after clone", i);
      MCTF_ASSERT_STR_EQ(value, cases[i].value, cleanup, "case %zu: value changed by clone", i);

      free(str);
      str = NULL;
      pgmoneta_json_destroy(obj);
      obj = NULL;
      pgmoneta_json_destroy(parsed);
      parsed = NULL;
      pgmoneta_json_destroy(cloned);
      cloned = NULL;
   }

cleanup:
   free(str);
   pgmoneta_json_destroy(obj);
   pgmoneta_json_destroy(parsed);
   pgmoneta_json_destroy(cloned);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_remove)
{
   struct json* obj = NULL;
   struct json* array = NULL;

   pgmoneta_test_setup();

   pgmoneta_json_create(&obj);
   pgmoneta_json_create(&array);

   pgmoneta_json_put(obj, "key1", (uintptr_t)"1", ValueString);
   pgmoneta_json_put(obj, "key2", 2, ValueInt32);
   pgmoneta_json_append(array, (uintptr_t)"key1", ValueString);

   MCTF_ASSERT(pgmoneta_json_remove(array, "key1"), cleanup, "should fail to remove from array");
   MCTF_ASSERT(pgmoneta_json_remove(obj, ""), cleanup, "should fail for empty key");
   MCTF_ASSERT(pgmoneta_json_remove(obj, NULL), cleanup, "should fail for null key");
   MCTF_ASSERT(pgmoneta_json_remove(NULL, "key1"), cleanup, "should fail for null object");

   MCTF_ASSERT(pgmoneta_json_contains_key(obj, "key1"), cleanup, "should contain key1");
   MCTF_ASSERT(!pgmoneta_json_remove(obj, "key3"), cleanup, "non-existent key should return 0");
   MCTF_ASSERT(!pgmoneta_json_remove(obj, "key1"), cleanup, "remove key1 should succeed");
   MCTF_ASSERT(!pgmoneta_json_contains_key(obj, "key1"), cleanup, "should not contain key1");
   MCTF_ASSERT_INT_EQ(obj->type, JSONItem, cleanup, "json type should still be JSONItem");

   // double delete
   MCTF_ASSERT(!pgmoneta_json_remove(obj, "key1"), cleanup, "double delete should return 0");

   MCTF_ASSERT(pgmoneta_json_contains_key(obj, "key2"), cleanup, "should contain key2");
   MCTF_ASSERT(!pgmoneta_json_remove(obj, "key2"), cleanup, "remove key2 should succeed");
   MCTF_ASSERT(!pgmoneta_json_contains_key(obj, "key2"), cleanup, "should not contain key2");
   MCTF_ASSERT_INT_EQ(obj->type, JSONUnknown, cleanup, "json type should be JSONUnknown");

   // double delete
   MCTF_ASSERT(!pgmoneta_json_remove(obj, "key2"), cleanup, "double delete should return 0");

cleanup:
   pgmoneta_json_destroy(obj);
   pgmoneta_json_destroy(array);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_iterator)
{
   struct json* item = NULL;
   struct json* array = NULL;
   struct json_iterator* iiter = NULL;
   struct json_iterator* aiter = NULL;
   char key[2] = {0};
   int cnt = 0;

   pgmoneta_test_setup();

   pgmoneta_json_create(&item);
   pgmoneta_json_create(&array);

   MCTF_ASSERT(pgmoneta_json_iterator_create(NULL, &iiter), cleanup, "should fail for null json");
   MCTF_ASSERT(pgmoneta_json_iterator_create(item, &aiter), cleanup, "should fail for unknown type");

   pgmoneta_json_put(item, "1", 1, ValueInt32);
   pgmoneta_json_put(item, "2", 2, ValueInt32);
   pgmoneta_json_put(item, "3", 3, ValueInt32);

   pgmoneta_json_append(array, 1, ValueInt32);
   pgmoneta_json_append(array, 2, ValueInt32);
   pgmoneta_json_append(array, 3, ValueInt32);

   MCTF_ASSERT(!pgmoneta_json_iterator_create(item, &iiter), cleanup, "iterator create failed");
   MCTF_ASSERT(!pgmoneta_json_iterator_create(array, &aiter), cleanup, "array iterator create failed");
   MCTF_ASSERT(pgmoneta_json_iterator_has_next(iiter), cleanup, "should have next (item)");
   MCTF_ASSERT(pgmoneta_json_iterator_has_next(aiter), cleanup, "should have next (array)");

   while (pgmoneta_json_iterator_next(iiter))
   {
      cnt++;
      key[0] = '0' + cnt;
      MCTF_ASSERT_STR_EQ(iiter->key, key, cleanup, "key mismatch");
      MCTF_ASSERT_INT_EQ(iiter->value->data, cnt, cleanup, "value mismatch");
   }

   cnt = 0;

   while (pgmoneta_json_iterator_next(aiter))
   {
      cnt++;
      MCTF_ASSERT_INT_EQ(aiter->value->data, cnt, cleanup, "array value mismatch");
   }

   MCTF_ASSERT(!pgmoneta_json_iterator_has_next(iiter), cleanup, "should not have next (item)");
   MCTF_ASSERT(!pgmoneta_json_iterator_has_next(aiter), cleanup, "should not have next (array)");

cleanup:
   pgmoneta_json_iterator_destroy(iiter);
   pgmoneta_json_iterator_destroy(aiter);
   pgmoneta_json_destroy(item);
   pgmoneta_json_destroy(array);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_iterator_failure)
{
   struct json* item = NULL;
   struct json* empty = NULL;
   struct json_iterator* iter = NULL;

   pgmoneta_test_setup();

   pgmoneta_json_create(&item);
   pgmoneta_json_create(&empty);

   pgmoneta_json_put(item, "1", 1, ValueInt32);

   MCTF_ASSERT(!pgmoneta_json_iterator_create(item, &iter), cleanup, "iterator create failed");
   pgmoneta_json_iterator_destroy(iter);

   MCTF_ASSERT(pgmoneta_json_iterator_create(empty, &iter), cleanup, "should fail for unknown type");
   MCTF_ASSERT(iter == NULL, cleanup, "iterator should be NULL on failure");

cleanup:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(item);
   pgmoneta_json_destroy(empty);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_invalid_put_append_preserves_unknown)
{
   struct json* obj = NULL;
   struct json* obj_null = NULL;
   struct json* arr = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&obj), 0, cleanup, "json_create obj failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(obj, "", (uintptr_t)1, ValueInt32), 1, cleanup,
                      "empty key must fail");
   MCTF_ASSERT_INT_EQ(obj->type, JSONUnknown, cleanup, "obj type must remain JSONUnknown");
   MCTF_ASSERT_PTR_NULL(obj->elements, cleanup, "obj elements must remain NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_append(obj, (uintptr_t)42, ValueInt32), 0, cleanup,
                      "append after failed put must succeed");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&obj_null), 0, cleanup, "json_create obj_null failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(obj_null, NULL, (uintptr_t)1, ValueInt32), 1, cleanup,
                      "NULL key must fail");
   MCTF_ASSERT_INT_EQ(obj_null->type, JSONUnknown, cleanup, "obj_null type must remain JSONUnknown");
   MCTF_ASSERT_PTR_NULL(obj_null->elements, cleanup, "obj_null elements must remain NULL");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&arr), 0, cleanup, "json_create arr failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_append(arr, (uintptr_t)0, ValueMem), 1, cleanup,
                      "disallowed type must fail");
   MCTF_ASSERT_INT_EQ(arr->type, JSONUnknown, cleanup, "arr type must remain JSONUnknown");
   MCTF_ASSERT_PTR_NULL(arr->elements, cleanup, "arr elements must remain NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(arr, "k", (uintptr_t)1, ValueInt32), 0, cleanup,
                      "put after failed append must succeed");

cleanup:
   pgmoneta_json_destroy(obj);
   pgmoneta_json_destroy(obj_null);
   pgmoneta_json_destroy(arr);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_stream_parse_float)
{
   char* path = NULL;
   FILE* fp = NULL;
   struct json_reader* reader = NULL;
   struct json* item = NULL;
   enum value_type type = ValueNone;
   uintptr_t raw = 0;
   float val = 0.0f;

   pgmoneta_test_setup();

   path = pgmoneta_append(path, TEST_BASE_DIR);
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to append TEST_BASE_DIR");
   path = pgmoneta_append(path, "/stream_float.json");
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to append filename");

   fp = fopen(path, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to open test json file");
   fputs("[{\"pos\": 2.5, \"other\": 12.25}]", fp);
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_json_reader_init(path, &reader), 0, cleanup, "json_reader_init failed");
   MCTF_ASSERT(pgmoneta_json_next_array_item(reader, &item), cleanup, "expected first array item");
   MCTF_ASSERT_PTR_NONNULL(item, cleanup, "array item is NULL");

   raw = pgmoneta_json_get_typed(item, "pos", &type);
   MCTF_ASSERT_INT_EQ(type, ValueFloat, cleanup, "pos type must be ValueFloat");
   val = pgmoneta_value_to_float(raw);
   MCTF_ASSERT(val == 2.5f, cleanup, "pos float mismatch");

   raw = pgmoneta_json_get_typed(item, "other", &type);
   MCTF_ASSERT_INT_EQ(type, ValueFloat, cleanup, "other type must be ValueFloat");
   val = pgmoneta_value_to_float(raw);
   MCTF_ASSERT(val == 12.25f, cleanup, "other float mismatch");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   pgmoneta_json_destroy(item);
   pgmoneta_json_reader_close(reader);
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_reader_init_error_cleanup)
{
   char path[] = "/tmp/pgmoneta_json_reader_XXXXXX";
   struct json_reader* reader = NULL;
   FILE* file = NULL;
   int fd = -1;
   int fd_before = -1;
   int fd_after = -1;

   pgmoneta_test_setup();

   fd = mkstemp(path);
   MCTF_ASSERT(fd != -1, cleanup, "could not create temporary json file");
   file = fdopen(fd, "w");
   MCTF_ASSERT(file != NULL, cleanup, "could not open temporary json file");
   fd = -1;
   fprintf(file, "[");
   fclose(file);
   file = NULL;

   fd_before = open("/dev/null", O_RDONLY);
   MCTF_ASSERT(fd_before >= 0, cleanup, "failed to open /dev/null before");
   close(fd_before);

   MCTF_ASSERT(pgmoneta_json_reader_init(path, &reader) != 0, cleanup, "truncated array should fail");
   MCTF_ASSERT_PTR_NULL(reader, cleanup, "reader must be NULL on failure");

   fd_after = open("/dev/null", O_RDONLY);
   MCTF_ASSERT(fd_after >= 0, cleanup, "failed to open /dev/null after");
   close(fd_after);
   MCTF_ASSERT_INT_EQ(fd_after, fd_before, cleanup, "file descriptor leaked on error");

   MCTF_ASSERT(pgmoneta_json_reader_init(NULL, &reader) != 0, cleanup, "NULL path should fail");
   MCTF_ASSERT_PTR_NULL(reader, cleanup, "reader must be NULL on NULL path");

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   else if (fd != -1)
   {
      close(fd);
   }
   pgmoneta_json_reader_close(reader);
   unlink(path);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_parse_unterminated)
{
   struct json* obj = NULL;
   char* unterminated[] = {
      "{\"a\": 1",
      "[1, 2",
      "{\"a\": {\"b\": 1}",
      "[{\"a\": 1}",
      "[{",
      "{\"a\": 1\n",
      "[1, 2\n",
      "{\"Files\": [{\"Path\": \"base/1\"}",
      NULL};
   char* complete[] = {
      "{\"a\": 1}",
      "[1, 2]",
      "{\"a\": {\"b\": 1}}",
      "[{}]",
      "{\"a\": 1}\n",
      "[1, 2] \r\n\t",
      NULL};

   pgmoneta_test_setup();

   for (int i = 0; unterminated[i] != NULL; i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(unterminated[i], &obj), 1, cleanup,
                         "unterminated json must fail to parse");
      MCTF_ASSERT_PTR_NULL(obj, cleanup, "no object for unterminated json");
   }

   for (int i = 0; complete[i] != NULL; i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(complete[i], &obj), 0, cleanup,
                         "complete json must parse");
      MCTF_ASSERT_PTR_NONNULL(obj, cleanup, "object for complete json");
      pgmoneta_json_destroy(obj);
      obj = NULL;
   }

cleanup:
   pgmoneta_json_destroy(obj);
   obj = NULL;
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_json_parse_trailing_data)
{
   struct json* obj = NULL;
   char* trailing[] = {
      "{\"a\": 1}garbage",
      "{\"a\": 1}{\"b\": 2}",
      "{\"a\": 1}\n{\"b\":",
      "{\"a\": 1}}",
      "[1, 2]]",
      "[1, 2], 3",
      NULL};

   pgmoneta_test_setup();

   for (int i = 0; trailing[i] != NULL; i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(trailing[i], &obj), 1, cleanup,
                         "json followed by other data must fail to parse");
      MCTF_ASSERT_PTR_NULL(obj, cleanup, "no object for json followed by other data");
   }

cleanup:
   pgmoneta_json_destroy(obj);
   obj = NULL;
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
write_temp_json(char* path, const char* text)
{
   FILE* file = NULL;
   int fd = -1;

   fd = mkstemp(path);
   if (fd == -1)
   {
      return 1;
   }
   file = fdopen(fd, "w");
   if (file == NULL)
   {
      close(fd);
      unlink(path);
      return 1;
   }
   fputs(text, file);
   fclose(file);
   return 0;
}

MCTF_TEST(test_json_reader_escaped_string)
{
   char path[] = "/tmp/pgmoneta_json_reader_XXXXXX";
   char* key_path[1] = {"Files"};
   struct json_reader* reader = NULL;
   struct json* item = NULL;
   char* value = NULL;
   bool created = false;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(write_temp_json(path,
                                      "{ \"Label\": \"x\\\"y\", \"Version\": 1,\n\"Files\": [\n"
                                      "{ \"Path\": \"a\\\"b\\\\c\\u0009d\", \"Size\": 1 },\n"
                                      "{ \"Path\": \"e\", \"Size\": 2, \"Note\": \"x\\\"}]\", \"q\\\"k\": \"v\" }\n"
                                      "],\n\"Manifest-Checksum\": \"00\"}\n"),
                      0, cleanup, "could not write the json file");
   created = true;

   MCTF_ASSERT_INT_EQ(pgmoneta_json_reader_init(path, &reader), 0, cleanup, "json_reader_init failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_locate(reader, key_path, 1), 0, cleanup, "could not locate Files");

   MCTF_ASSERT(pgmoneta_json_next_array_item(reader, &item), cleanup, "expected the first item");
   value = (char*)pgmoneta_json_get(item, "Path");
   MCTF_ASSERT_PTR_NONNULL(value, cleanup, "first Path is NULL");
   MCTF_ASSERT_STR_EQ(value, "a\"b\\c\td", cleanup, "first Path not unescaped");
   pgmoneta_json_destroy(item);
   item = NULL;

   MCTF_ASSERT(pgmoneta_json_next_array_item(reader, &item), cleanup, "expected the item after the escaped quote");
   value = (char*)pgmoneta_json_get(item, "Path");
   MCTF_ASSERT_PTR_NONNULL(value, cleanup, "second Path is NULL");
   MCTF_ASSERT_STR_EQ(value, "e", cleanup, "second Path mismatch");
   MCTF_ASSERT_INT_EQ((int64_t)pgmoneta_json_get(item, "Size"), 2, cleanup, "second Size mismatch");
   value = (char*)pgmoneta_json_get(item, "Note");
   MCTF_ASSERT_PTR_NONNULL(value, cleanup, "second Note is NULL");
   MCTF_ASSERT_STR_EQ(value, "x\"}]", cleanup, "second Note not unescaped");
   value = (char*)pgmoneta_json_get(item, "q\"k");
   MCTF_ASSERT_PTR_NONNULL(value, cleanup, "key with an escaped quote not found");
   MCTF_ASSERT_STR_EQ(value, "v", cleanup, "value of the key with an escaped quote mismatch");
   pgmoneta_json_destroy(item);
   item = NULL;

   MCTF_ASSERT(!pgmoneta_json_next_array_item(reader, &item), cleanup, "expected the end of the array");
   MCTF_ASSERT_INT_EQ(reader->state, ArrayEnd, cleanup, "the end of the array must not look like an error");
   MCTF_ASSERT(!pgmoneta_json_next_array_item(reader, &item), cleanup, "expected no item after the end");
   MCTF_ASSERT_INT_EQ(reader->state, ArrayEnd, cleanup, "the reader must stay at the end of the array");

cleanup:
   pgmoneta_json_destroy(item);
   pgmoneta_json_reader_close(reader);
   if (created)
   {
      unlink(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
count_items_before_stop(const char* text, int* items, enum parse_state* state)
{
   char path[] = "/tmp/pgmoneta_json_reader_XXXXXX";
   char* key_path[1] = {"Files"};
   struct json_reader* reader = NULL;
   struct json* item = NULL;
   int ret = 1;

   *items = 0;
   if (write_temp_json(path, text))
   {
      return 1;
   }
   if (pgmoneta_json_reader_init(path, &reader) == 0 && pgmoneta_json_locate(reader, key_path, 1) == 0)
   {
      /* bounded, so a reader that never stops fails the test instead of hanging it */
      while (*items < 10 && pgmoneta_json_next_array_item(reader, &item))
      {
         (*items)++;
         pgmoneta_json_destroy(item);
         item = NULL;
      }
      *state = reader->state;
      ret = 0;
   }
   pgmoneta_json_destroy(item);
   pgmoneta_json_reader_close(reader);
   unlink(path);
   return ret;
}

MCTF_TEST(test_json_reader_truncated_array)
{
   int items = 0;
   enum parse_state state = ArrayStart;

   pgmoneta_test_setup();

   /* cut right after a complete item */
   MCTF_ASSERT_INT_EQ(count_items_before_stop("{\"Files\": [\n{ \"Path\": \"a\", \"Size\": 1 },\n", &items, &state),
                      0, cleanup, "reader setup failed");
   MCTF_ASSERT_INT_EQ(items, 1, cleanup, "cut after an item: expected 1 item, got %d", items);
   MCTF_ASSERT_INT_EQ(state, InvalidState, cleanup, "cut after an item must be an error");

   /* cut inside the second item */
   MCTF_ASSERT_INT_EQ(count_items_before_stop("{\"Files\": [\n{ \"Path\": \"a\", \"Size\": 1 },\n{ \"Path\": \"b\", \"Si", &items, &state),
                      0, cleanup, "reader setup failed");
   MCTF_ASSERT_INT_EQ(items, 1, cleanup, "cut inside an item: expected 1 item, got %d", items);
   MCTF_ASSERT_INT_EQ(state, InvalidState, cleanup, "cut inside an item must be an error");

   /* cut inside an escape */
   MCTF_ASSERT_INT_EQ(count_items_before_stop("{\"Files\": [\n{ \"Path\": \"a\\", &items, &state),
                      0, cleanup, "reader setup failed");
   MCTF_ASSERT_INT_EQ(items, 0, cleanup, "cut inside an escape: expected 0 items, got %d", items);
   MCTF_ASSERT_INT_EQ(state, InvalidState, cleanup, "cut inside an escape must be an error");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
