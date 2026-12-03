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
#include <art.h>
#include <deque.h>
#include <json.h>
#include <mctf.h>
#include <tscommon.h>
#include <utils.h>
#include <value.h>

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool custom_destroyed = false;

static void
custom_destroy_cb(uintptr_t data)
{
   (void)data;
   custom_destroyed = true;
}

static char*
custom_to_string_cb(uintptr_t data, int32_t format, char* tag, int indent)
{
   char* ret = NULL;
   (void)data;
   (void)format;
   ret = pgmoneta_indent(ret, tag, indent);
   ret = pgmoneta_append(ret, "custom_val");
   return ret;
}

MCTF_TEST(test_value_create_invalid)
{
   struct value* val = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_value_create(ValueNone, 0, &val) != 0, cleanup, "ValueNone should fail creation");
   MCTF_ASSERT_PTR_NULL(val, cleanup, "val should remain NULL on failure");

   MCTF_ASSERT_INT_EQ(pgmoneta_value_type(NULL), ValueNone, cleanup, "type of NULL value should be ValueNone");
   MCTF_ASSERT_INT_EQ(pgmoneta_value_data(NULL), 0, cleanup, "data of NULL value should be 0");
   MCTF_ASSERT_INT_EQ(pgmoneta_value_destroy(NULL), 0, cleanup, "destroying NULL should succeed");

cleanup:
   pgmoneta_value_destroy(val);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_integers)
{
   struct value* v_int8 = NULL;
   struct value* v_uint8 = NULL;
   struct value* v_int16 = NULL;
   struct value* v_uint16 = NULL;
   struct value* v_int32 = NULL;
   struct value* v_uint32 = NULL;
   struct value* v_int64 = NULL;
   struct value* v_uint64 = NULL;
   char* str = NULL;

   pgmoneta_test_setup();

   /* Int8 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt8, (uintptr_t)(int8_t)-42, &v_int8), cleanup);
   MCTF_ASSERT_INT_EQ((int8_t)pgmoneta_value_data(v_int8), -42, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_type(v_int8), ValueInt8, cleanup);
   str = pgmoneta_value_to_string(v_int8, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "-42", cleanup);
   free(str);
   str = NULL;

   /* UInt8 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueUInt8, (uintptr_t)(uint8_t)200, &v_uint8), cleanup);
   MCTF_ASSERT_INT_EQ((uint8_t)pgmoneta_value_data(v_uint8), 200, cleanup);
   str = pgmoneta_value_to_string(v_uint8, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "200", cleanup);
   free(str);
   str = NULL;

   /* Int16 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt16, (uintptr_t)(int16_t)-1234, &v_int16), cleanup);
   MCTF_ASSERT_INT_EQ((int16_t)pgmoneta_value_data(v_int16), -1234, cleanup);
   str = pgmoneta_value_to_string(v_int16, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "-1234", cleanup);
   free(str);
   str = NULL;

   /* UInt16 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueUInt16, (uintptr_t)(uint16_t)54321, &v_uint16), cleanup);
   MCTF_ASSERT_INT_EQ((uint16_t)pgmoneta_value_data(v_uint16), 54321, cleanup);
   str = pgmoneta_value_to_string(v_uint16, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "54321", cleanup);
   free(str);
   str = NULL;

   /* Int32 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)(int32_t)-999999, &v_int32), cleanup);
   MCTF_ASSERT_INT_EQ((int32_t)pgmoneta_value_data(v_int32), -999999, cleanup);
   str = pgmoneta_value_to_string(v_int32, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "-999999", cleanup);
   free(str);
   str = NULL;

   /* UInt32 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueUInt32, (uintptr_t)(uint32_t)3000000000U, &v_uint32), cleanup);
   MCTF_ASSERT((uint32_t)pgmoneta_value_data(v_uint32) == 3000000000U, cleanup);
   str = pgmoneta_value_to_string(v_uint32, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "3000000000", cleanup);
   free(str);
   str = NULL;

   /* Int64 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt64, (uintptr_t)(int64_t)-900000000000000LL, &v_int64), cleanup);
   MCTF_ASSERT((int64_t)pgmoneta_value_data(v_int64) == -900000000000000LL, cleanup);
   str = pgmoneta_value_to_string(v_int64, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "-900000000000000", cleanup);
   free(str);
   str = NULL;

   /* UInt64 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueUInt64, (uintptr_t)(uint64_t)123456789012345ULL, &v_uint64), cleanup);
   MCTF_ASSERT((uint64_t)pgmoneta_value_data(v_uint64) == 123456789012345ULL, cleanup);
   str = pgmoneta_value_to_string(v_uint64, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "123456789012345", cleanup);
   free(str);
   str = NULL;

cleanup:
   free(str);
   pgmoneta_value_destroy(v_int8);
   pgmoneta_value_destroy(v_uint8);
   pgmoneta_value_destroy(v_int16);
   pgmoneta_value_destroy(v_uint16);
   pgmoneta_value_destroy(v_int32);
   pgmoneta_value_destroy(v_uint32);
   pgmoneta_value_destroy(v_int64);
   pgmoneta_value_destroy(v_uint64);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_char_bool)
{
   struct value* v_char = NULL;
   struct value* v_bool_t = NULL;
   struct value* v_bool_f = NULL;
   char* str = NULL;

   pgmoneta_test_setup();

   /* Char */
   MCTF_ASSERT(!pgmoneta_value_create(ValueChar, (uintptr_t)'Z', &v_char), cleanup);
   MCTF_ASSERT_INT_EQ((char)pgmoneta_value_data(v_char), 'Z', cleanup);
   str = pgmoneta_value_to_string(v_char, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "'Z'", cleanup);
   free(str);
   str = NULL;

   /* Bool true */
   MCTF_ASSERT(!pgmoneta_value_create(ValueBool, (uintptr_t)true, &v_bool_t), cleanup);
   MCTF_ASSERT((bool)pgmoneta_value_data(v_bool_t) == true, cleanup);
   str = pgmoneta_value_to_string(v_bool_t, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "true", cleanup);
   free(str);
   str = NULL;

   /* Bool false */
   MCTF_ASSERT(!pgmoneta_value_create(ValueBool, (uintptr_t)false, &v_bool_f), cleanup);
   MCTF_ASSERT((bool)pgmoneta_value_data(v_bool_f) == false, cleanup);
   str = pgmoneta_value_to_string(v_bool_f, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "false", cleanup);
   free(str);
   str = NULL;

cleanup:
   free(str);
   pgmoneta_value_destroy(v_char);
   pgmoneta_value_destroy(v_bool_t);
   pgmoneta_value_destroy(v_bool_f);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_float_double)
{
   struct value* v_flt = NULL;
   struct value* v_dbl = NULL;
   float f_in = 3.1415f;
   double d_in = 2.718281828;
   uintptr_t f_data = pgmoneta_value_from_float(f_in);
   uintptr_t d_data = pgmoneta_value_from_double(d_in);
   char* str = NULL;

   pgmoneta_test_setup();

   /* Float conversion roundtrip */
   MCTF_ASSERT(fabsf(pgmoneta_value_to_float(f_data) - f_in) < 0.0001f, cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueFloat, f_data, &v_flt), cleanup);
   MCTF_ASSERT(fabsf(pgmoneta_value_to_float(pgmoneta_value_data(v_flt)) - f_in) < 0.0001f, cleanup);
   str = pgmoneta_value_to_string(v_flt, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT(strstr(str, "3.14") != NULL, cleanup);
   free(str);
   str = NULL;

   /* Double conversion roundtrip */
   MCTF_ASSERT(fabs(pgmoneta_value_to_double(d_data) - d_in) < 0.0000001, cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueDouble, d_data, &v_dbl), cleanup);
   MCTF_ASSERT(fabs(pgmoneta_value_to_double(pgmoneta_value_data(v_dbl)) - d_in) < 0.0000001, cleanup);
   str = pgmoneta_value_to_string(v_dbl, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT(strstr(str, "2.718") != NULL, cleanup);
   free(str);
   str = NULL;

cleanup:
   free(str);
   pgmoneta_value_destroy(v_flt);
   pgmoneta_value_destroy(v_dbl);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_string_and_ref)
{
   struct value* v_str = NULL;
   struct value* v_ref = NULL;
   struct value* v_empty = NULL;
   struct value* v_null = NULL;
   const char* raw_str = "hello pgmoneta";
   char* str = NULL;

   pgmoneta_test_setup();

   /* ValueString duplicates the input */
   MCTF_ASSERT(!pgmoneta_value_create(ValueString, (uintptr_t)raw_str, &v_str), cleanup);
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_value_data(v_str), raw_str, cleanup);
   /* Ensure it's a separate copy, not the exact pointer */
   MCTF_ASSERT((void*)pgmoneta_value_data(v_str) != (void*)raw_str, cleanup);

   /* String in FORMAT_TEXT */
   str = pgmoneta_value_to_string(v_str, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "hello pgmoneta", cleanup);
   free(str);
   str = NULL;

   /* String in FORMAT_JSON */
   str = pgmoneta_value_to_string(v_str, FORMAT_JSON, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "\"hello pgmoneta\"", cleanup);
   free(str);
   str = NULL;

   /* ValueStringRef stores the pointer directly without duplication */
   MCTF_ASSERT(!pgmoneta_value_create(ValueStringRef, (uintptr_t)raw_str, &v_ref), cleanup);
   MCTF_ASSERT((void*)pgmoneta_value_data(v_ref) == (void*)raw_str, cleanup);

   /* Empty string formatting with ValueStringRef */
   MCTF_ASSERT(!pgmoneta_value_create(ValueStringRef, (uintptr_t)"", &v_empty), cleanup);
   str = pgmoneta_value_to_string(v_empty, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "''", cleanup);
   free(str);
   str = NULL;

   str = pgmoneta_value_to_string(v_empty, FORMAT_JSON, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "\"\"", cleanup);
   free(str);
   str = NULL;

   /* NULL string in JSON format produces null */
   MCTF_ASSERT(!pgmoneta_value_create(ValueStringRef, (uintptr_t)NULL, &v_null), cleanup);
   str = pgmoneta_value_to_string(v_null, FORMAT_JSON, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "null", cleanup);
   free(str);
   str = NULL;

cleanup:
   free(str);
   pgmoneta_value_destroy(v_str);
   pgmoneta_value_destroy(v_ref);
   pgmoneta_value_destroy(v_empty);
   pgmoneta_value_destroy(v_null);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_mem_and_ref)
{
   struct value* v_mem = NULL;
   struct value* v_ref = NULL;
   int* heap_int = NULL;
   int stack_int = 100;

   pgmoneta_test_setup();

   /* ValueMem frees the pointer on destruction */
   heap_int = malloc(sizeof(int));
   MCTF_ASSERT_PTR_NONNULL(heap_int, cleanup);
   *heap_int = 42;

   MCTF_ASSERT(!pgmoneta_value_create(ValueMem, (uintptr_t)heap_int, &v_mem), cleanup);
   MCTF_ASSERT_INT_EQ(*(int*)pgmoneta_value_data(v_mem), 42, cleanup);

   /* ValueRef does not free the pointer */
   MCTF_ASSERT(!pgmoneta_value_create(ValueRef, (uintptr_t)&stack_int, &v_ref), cleanup);
   MCTF_ASSERT_INT_EQ(*(int*)pgmoneta_value_data(v_ref), 100, cleanup);

cleanup:
   pgmoneta_value_destroy(v_mem);
   pgmoneta_value_destroy(v_ref);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_complex_objects)
{
   struct value* v_json = NULL;
   struct value* v_deque = NULL;
   struct value* v_art = NULL;
   struct json* js = NULL;
   struct deque* dq = NULL;
   struct art* art_tree = NULL;

   pgmoneta_test_setup();

   /* Wrap JSON object */
   MCTF_ASSERT(!pgmoneta_json_create(&js), cleanup);
   MCTF_ASSERT(!pgmoneta_json_put(js, "key", (uintptr_t)"val", ValueString), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueJSON, (uintptr_t)js, &v_json), cleanup);
   MCTF_ASSERT((void*)pgmoneta_value_data(v_json) == (void*)js, cleanup);
   /* Value takes ownership of js; destroying v_json will destroy js */
   js = NULL;

   /* Wrap Deque object */
   MCTF_ASSERT(!pgmoneta_deque_create(false, &dq), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueDeque, (uintptr_t)dq, &v_deque), cleanup);
   MCTF_ASSERT((void*)pgmoneta_value_data(v_deque) == (void*)dq, cleanup);
   dq = NULL;

   /* Wrap ART object */
   MCTF_ASSERT(!pgmoneta_art_create(&art_tree), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueART, (uintptr_t)art_tree, &v_art), cleanup);
   MCTF_ASSERT((void*)pgmoneta_value_data(v_art) == (void*)art_tree, cleanup);
   art_tree = NULL;

cleanup:
   if (js != NULL)
   {
      pgmoneta_json_destroy(js);
   }
   if (dq != NULL)
   {
      pgmoneta_deque_destroy(dq);
   }
   if (art_tree != NULL)
   {
      pgmoneta_art_destroy(art_tree);
   }
   pgmoneta_value_destroy(v_json);
   pgmoneta_value_destroy(v_deque);
   pgmoneta_value_destroy(v_art);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_with_config)
{
   struct value* val = NULL;
   struct value_config config;
   char* str = NULL;

   pgmoneta_test_setup();

   custom_destroyed = false;
   config.destroy_data = custom_destroy_cb;
   config.to_string = custom_to_string_cb;

   MCTF_ASSERT(!pgmoneta_value_create_with_config((uintptr_t)1234, &config, &val), cleanup);
   MCTF_ASSERT_PTR_NONNULL(val, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_type(val), ValueRef, cleanup);

   str = pgmoneta_value_to_string(val, FORMAT_TEXT, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(str, cleanup);
   MCTF_ASSERT_STR_EQ(str, "custom_val", cleanup);
   free(str);
   str = NULL;

   pgmoneta_value_destroy(val);
   val = NULL;
   MCTF_ASSERT(custom_destroyed == true, cleanup);

cleanup:
   free(str);
   pgmoneta_value_destroy(val);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_to_ref_and_type_string)
{
   pgmoneta_test_setup();

   /* to_ref transitions */
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueString), ValueStringRef, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueBASE64), ValueBASE64Ref, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueJSON), ValueJSONRef, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueDeque), ValueDequeRef, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueART), ValueARTRef, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueMem), ValueRef, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_to_ref(ValueInt32), ValueInt32, cleanup);

   /* type_to_string */
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueNone), "none", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueInt8), "int8", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueUInt8), "uint8", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueInt16), "int16", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueUInt16), "uint16", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueInt32), "int32", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueUInt32), "uint32", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueInt64), "int64", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueUInt64), "uint64", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueChar), "char", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueBool), "bool", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueString), "string", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueStringRef), "string_ref", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueFloat), "float", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueDouble), "double", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueJSON), "json", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueDeque), "deque", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueART), "art", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueMem), "mem", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string(ValueRef), "ref", cleanup);
   MCTF_ASSERT_STR_EQ(pgmoneta_value_type_to_string((enum value_type)9999), "unknown type", cleanup);

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_value_compare)
{
   struct value* v1 = NULL;
   struct value* v2 = NULL;
   struct value* v3 = NULL;
   struct value* v_flt1 = NULL;
   struct value* v_flt2 = NULL;
   struct value* v_dbl1 = NULL;
   struct value* v_dbl2 = NULL;

   pgmoneta_test_setup();

   /* NULL pointer comparisons */
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(NULL, NULL), 0, cleanup);

   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)10, &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)20, &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)10, &v3), cleanup);

   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(NULL, v1), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, NULL), 1, cleanup);

   /* Integer comparisons */
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v2, v1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 0, cleanup);

   /* Signed integer comparisons with negative values */
   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   v1 = NULL;
   v2 = NULL;
   v3 = NULL;

   /* ValueInt8 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt8, (uintptr_t)(int8_t)-1, &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt8, (uintptr_t)(int8_t)10, &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt8, (uintptr_t)(int8_t)-42, &v3), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v2, v1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v1), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v3), 0, cleanup);

   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   v1 = NULL;
   v2 = NULL;
   v3 = NULL;

   /* ValueInt16 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt16, (uintptr_t)(int16_t)-1, &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt16, (uintptr_t)(int16_t)10, &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt16, (uintptr_t)(int16_t)-1234, &v3), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v2, v1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v1), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v3), 0, cleanup);

   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   v1 = NULL;
   v2 = NULL;
   v3 = NULL;

   /* ValueInt32 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)(int32_t)-1, &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)(int32_t)10, &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt32, (uintptr_t)(int32_t)-100, &v3), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v2, v1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v1), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v3), 0, cleanup);

   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   v1 = NULL;
   v2 = NULL;
   v3 = NULL;

   /* ValueInt64 */
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt64, (uintptr_t)(int64_t)-1, &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt64, (uintptr_t)(int64_t)10, &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueInt64, (uintptr_t)(int64_t)-900000000000000LL, &v3), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v2, v1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v1), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v3, v3), 0, cleanup);

   /* Float comparisons */
   MCTF_ASSERT(!pgmoneta_value_create(ValueFloat, pgmoneta_value_from_float(1.5f), &v_flt1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueFloat, pgmoneta_value_from_float(2.5f), &v_flt2), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_flt1, v_flt2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_flt2, v_flt1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_flt1, v_flt1), 0, cleanup);

   pgmoneta_value_destroy(v_flt1);
   pgmoneta_value_destroy(v_flt2);
   v_flt1 = NULL;
   v_flt2 = NULL;

   MCTF_ASSERT(!pgmoneta_value_create(ValueFloat, pgmoneta_value_from_float(-2.5f), &v_flt1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueFloat, pgmoneta_value_from_float(1.5f), &v_flt2), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_flt1, v_flt2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_flt2, v_flt1), 1, cleanup);

   /* Double comparisons */
   MCTF_ASSERT(!pgmoneta_value_create(ValueDouble, pgmoneta_value_from_double(10.123), &v_dbl1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueDouble, pgmoneta_value_from_double(20.456), &v_dbl2), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_dbl1, v_dbl2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_dbl2, v_dbl1), 1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_dbl1, v_dbl1), 0, cleanup);

   pgmoneta_value_destroy(v_dbl1);
   pgmoneta_value_destroy(v_dbl2);
   v_dbl1 = NULL;
   v_dbl2 = NULL;

   MCTF_ASSERT(!pgmoneta_value_create(ValueDouble, pgmoneta_value_from_double(-20.456), &v_dbl1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueDouble, pgmoneta_value_from_double(10.123), &v_dbl2), cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_dbl1, v_dbl2), -1, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v_dbl2, v_dbl1), 1, cleanup);

   /* Cleanup prior to string comparison tests */
   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   v1 = NULL;
   v2 = NULL;
   v3 = NULL;

   /* String comparisons */
   MCTF_ASSERT(!pgmoneta_value_create(ValueString, (uintptr_t)"apple", &v1), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueString, (uintptr_t)"banana", &v2), cleanup);
   MCTF_ASSERT(!pgmoneta_value_create(ValueString, (uintptr_t)"apple", &v3), cleanup);

   MCTF_ASSERT(pgmoneta_value_compare(v1, v2) < 0, cleanup);
   MCTF_ASSERT(pgmoneta_value_compare(v2, v1) > 0, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_value_compare(v1, v3), 0, cleanup);

cleanup:
   pgmoneta_value_destroy(v1);
   pgmoneta_value_destroy(v2);
   pgmoneta_value_destroy(v3);
   pgmoneta_value_destroy(v_flt1);
   pgmoneta_value_destroy(v_flt2);
   pgmoneta_value_destroy(v_dbl1);
   pgmoneta_value_destroy(v_dbl2);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
