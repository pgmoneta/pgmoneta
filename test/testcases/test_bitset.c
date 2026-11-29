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
#include <bitset.h>
#include <mctf.h>
#include <tscommon.h>

MCTF_TEST(test_bitset_create)
{
   struct bitset* bs = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_bitset_create(8192, NULL) != 0, cleanup, "expected failure for NULL bitset target");

   MCTF_ASSERT(!pgmoneta_bitset_create(8192, &bs), cleanup, "bitset creation failed");
   MCTF_ASSERT_PTR_NONNULL(bs, cleanup, "bitset is null");
   MCTF_ASSERT(bs->size >= 1, cleanup, "bitset size should be >= 1");
   MCTF_ASSERT_PTR_NONNULL(bs->data, cleanup, "bitset data is null");

   /* Verify newly allocated bitset is initialized to zero */
   for (size_t i = 0; i < bs->size; i++)
   {
      MCTF_ASSERT(bs->data[i] == 0, cleanup, "bitset data should be zeroed");
   }

cleanup:
   pgmoneta_bitset_destroy(bs);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_bitset_set_get)
{
   struct bitset* bs = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_bitset_create(16384, &bs), cleanup, "bitset creation failed");
   MCTF_ASSERT_PTR_NONNULL(bs, cleanup, "bitset is null");

   /* Bits should initially be false */
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 0), cleanup, "bit 0 should initially be false");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 7), cleanup, "bit 7 should initially be false");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 8), cleanup, "bit 8 should initially be false");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 15), cleanup, "bit 15 should initially be false");

   /* Set bits */
   MCTF_ASSERT(!pgmoneta_bitset_set(bs, 0), cleanup, "set bit 0 failed");
   MCTF_ASSERT(!pgmoneta_bitset_set(bs, 7), cleanup, "set bit 7 failed");
   MCTF_ASSERT(!pgmoneta_bitset_set(bs, 15), cleanup, "set bit 15 failed");

   /* Verify set bits */
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 0), cleanup, "bit 0 should be true");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 1), cleanup, "bit 1 should still be false");
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 7), cleanup, "bit 7 should be true");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 8), cleanup, "bit 8 should still be false");
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 15), cleanup, "bit 15 should be true");

cleanup:
   pgmoneta_bitset_destroy(bs);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_bitset_clear)
{
   struct bitset* bs = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_bitset_create(8192, &bs), cleanup, "bitset creation failed");
   MCTF_ASSERT_PTR_NONNULL(bs, cleanup, "bitset is null");

   MCTF_ASSERT(!pgmoneta_bitset_set(bs, 3), cleanup, "set bit 3 failed");
   MCTF_ASSERT(!pgmoneta_bitset_set(bs, 4), cleanup, "set bit 4 failed");
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 3), cleanup, "bit 3 should be set");
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 4), cleanup, "bit 4 should be set");

   /* Clear only bit 3 */
   MCTF_ASSERT(!pgmoneta_bitset_clear(bs, 3), cleanup, "clear bit 3 failed");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, 3), cleanup, "bit 3 should now be false");
   MCTF_ASSERT(pgmoneta_bitset_get(bs, 4), cleanup, "bit 4 should remain true");

cleanup:
   pgmoneta_bitset_destroy(bs);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_bitset_bounds_and_null)
{
   struct bitset* bs = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_bitset_create(8192, &bs), cleanup, "bitset creation failed");
   MCTF_ASSERT_PTR_NONNULL(bs, cleanup, "bitset is null");

   /* Out of bounds index */
   uint64_t out_of_bounds = ((uint64_t)bs->size) * 8 + 64;
   MCTF_ASSERT(pgmoneta_bitset_set(bs, out_of_bounds) != 0, cleanup, "set out-of-bounds should fail");
   MCTF_ASSERT(!pgmoneta_bitset_get(bs, out_of_bounds), cleanup, "get out-of-bounds should return false");
   MCTF_ASSERT(pgmoneta_bitset_clear(bs, out_of_bounds) != 0, cleanup, "clear out-of-bounds should fail");

   /* NULL pointer operations */
   MCTF_ASSERT(pgmoneta_bitset_set(NULL, 0) != 0, cleanup, "set on NULL bitset should fail");
   MCTF_ASSERT(!pgmoneta_bitset_get(NULL, 0), cleanup, "get on NULL bitset should return false");
   MCTF_ASSERT(pgmoneta_bitset_clear(NULL, 0) != 0, cleanup, "clear on NULL bitset should fail");
   pgmoneta_bitset_destroy(NULL);

cleanup:
   pgmoneta_bitset_destroy(bs);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
