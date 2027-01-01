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

#include <clustering.h>
#include <mctf.h>
#include <verify.h>

#include <string.h>

MCTF_TEST(test_clustering_peer_parse)
{
   struct clustering_peer peer;
   const char* malformed[] = {
      "",
      "@localhost:1",
      "peer@localhost",
      "peer@localhost:0",
      "peer@localhost:65536",
      "peer@localhost:+1",
      "peer@localhost:42 ",
      "peer@::1:42",
      "peer@[::1]42",
      "peer@[localhost]:42",
      "peer@[::1]:",
      "*.test@localhost:42",
      "bad-.test@localhost:42",
      "bad..test@localhost:42",
      "peer@localhost:42@other",
   };

   MCTF_ASSERT_INT_EQ(pgmoneta_clustering_parse_peer("Node-A.test@127.0.0.1:5432", &peer), 0, done);
   MCTF_ASSERT_STR_EQ(peer.identity, "node-a.test", done);
   MCTF_ASSERT_STR_EQ(peer.host, "127.0.0.1", done);
   MCTF_ASSERT_INT_EQ(peer.port, 5432, done);

   MCTF_ASSERT_INT_EQ(pgmoneta_clustering_parse_peer("node-b.test@[2001:db8::10]:65535", &peer), 0, done);
   MCTF_ASSERT_STR_EQ(peer.host, "2001:db8::10", done);
   MCTF_ASSERT_INT_EQ(peer.port, 65535, done);

   for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_clustering_parse_peer(malformed[i], &peer), 1, done);
      MCTF_ASSERT_INT_EQ(peer.port, 65535, done);
   }

done:
   MCTF_FINISH();
}

MCTF_TEST(test_clustering_sha512_manifest_path)
{
   char entry[256];
   char digest[129];
   char* checksum = NULL;
   char* path = NULL;

   memset(digest, 'a', sizeof(digest) - 1);
   digest[sizeof(digest) - 1] = '\0';
   snprintf(entry, sizeof(entry), "%s *./data/file with spaces\n", digest);
   MCTF_ASSERT_INT_EQ(pgmoneta_parse_sha512_entry(entry, &checksum, &path), 0, done);
   MCTF_ASSERT_STR_EQ(checksum, digest, done);
   MCTF_ASSERT_STR_EQ(path, "data/file with spaces", done);

   snprintf(entry, sizeof(entry), "%s *./data/../file\n", digest);
   MCTF_ASSERT_INT_EQ(pgmoneta_parse_sha512_entry(entry, &checksum, &path), 1, done);
   snprintf(entry, sizeof(entry), "%s *./data/file without newline", digest);
   MCTF_ASSERT_INT_EQ(pgmoneta_parse_sha512_entry(entry, &checksum, &path), 1, done);
   snprintf(entry, sizeof(entry), "%s *./data//file\n", digest);
   MCTF_ASSERT_INT_EQ(pgmoneta_parse_sha512_entry(entry, &checksum, &path), 1, done);

done:
   MCTF_FINISH();
}
