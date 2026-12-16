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
#include <cmd.h>
#include <tscommon.h>
#include <mctf.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cli_option test_options[] = {
   {"c", "config", true},
   {"q", "quiet", false},
   {"RD", "databases", true},
};

#define NUM_TEST_OPTIONS ((int)(sizeof(test_options) / sizeof(test_options[0])))

MCTF_TEST(test_cmd_parse_known_options)
{
   char a0[] = "prog";
   char a1[] = "-q";
   char a2[] = "-c";
   char a3[] = "/tmp/x.conf";
   char a4[] = "file.yaml";
   char* argv[] = {a0, a1, a2, a3, a4};
   int argc = 5;
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   n = cmd_parse(argc, argv, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);

   MCTF_ASSERT_INT_EQ(n, 2, cleanup, "expected 2 parsed options");
   MCTF_ASSERT_STR_EQ(results[0].option_name, "q", cleanup, "first option should be q");
   MCTF_ASSERT(results[0].argument == NULL, cleanup, "q takes no argument");
   MCTF_ASSERT_STR_EQ(results[1].option_name, "c", cleanup, "second option should be c");
   MCTF_ASSERT_STR_EQ(results[1].argument, "/tmp/x.conf", cleanup, "wrong argument for c");
   MCTF_ASSERT(filename != NULL, cleanup, "filename not set");
   MCTF_ASSERT_STR_EQ(filename, "file.yaml", cleanup, "wrong filename");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_cmd_parse_unknown_option)
{
   char a0[] = "prog";
   char a1[] = "--bogus";
   char a2[] = "file.yaml";
   char* argv1[] = {a0, a1, a2};
   char b0[] = "prog";
   char b1[] = "-q";
   char b2[] = "-x";
   char b3[] = "-c";
   char b4[] = "/tmp/x.conf";
   char b5[] = "file.yaml";
   char* argv2[] = {b0, b1, b2, b3, b4, b5};
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   /* An unknown long option must be an error, not a file name */
   n = cmd_parse(3, argv1, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, -1, cleanup, "unknown long option should fail");

   /* An unknown short option among valid ones must also be an error */
   filename = NULL;
   n = cmd_parse(6, argv2, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, -1, cleanup, "unknown short option should fail");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_cmd_parse_missing_argument)
{
   char a0[] = "prog";
   char a1[] = "-c";
   char* argv[] = {a0, a1};
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   n = cmd_parse(2, argv, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, false, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, -1, cleanup, "option without its argument should fail");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_cmd_parse_filename)
{
   char a0[] = "prog";
   char a1[] = "file.yaml";
   char* argv1[] = {a0, a1};
   char b0[] = "prog";
   char b1[] = "one";
   char b2[] = "two";
   char* argv2[] = {b0, b1, b2};
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   /* A single positional argument becomes the filename */
   n = cmd_parse(2, argv1, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, 0, cleanup, "expected no options");
   MCTF_ASSERT_INT_EQ(optind, 1, cleanup, "optind should point at the filename");
   MCTF_ASSERT(filename != NULL, cleanup, "filename not set");
   MCTF_ASSERT_STR_EQ(filename, "file.yaml", cleanup, "wrong filename");

   /* More than one positional argument: no filename is chosen */
   filename = NULL;
   n = cmd_parse(3, argv2, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, 0, cleanup, "expected no options");
   MCTF_ASSERT(filename == NULL, cleanup, "filename should not be set for two positionals");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_cmd_parse_equals_argument)
{
   char a0[] = "prog";
   char a1[] = "--config=/tmp/x.conf";
   char a2[] = "file.yaml";
   char* argv1[] = {a0, a1, a2};
   char b0[] = "prog";
   char b1[] = "-c=/tmp/y.conf";
   char* argv2[] = {b0, b1};
   char c0[] = "prog";
   char c1[] = "--quiet=yes";
   char* argv3[] = {c0, c1};
   char d0[] = "prog";
   char d1[] = "--configx=/tmp/z.conf";
   char* argv4[] = {d0, d1};
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   /* --option=value */
   n = cmd_parse(3, argv1, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, 1, cleanup, "--config=value should parse");
   MCTF_ASSERT_STR_EQ(results[0].option_name, "config", cleanup, "wrong option name");
   MCTF_ASSERT_STR_EQ(results[0].argument, "/tmp/x.conf", cleanup, "wrong argument for --config=");
   MCTF_ASSERT(filename != NULL, cleanup, "filename not set");
   MCTF_ASSERT_STR_EQ(filename, "file.yaml", cleanup, "wrong filename");

   /* -o=value */
   filename = NULL;
   n = cmd_parse(2, argv2, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, false, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, 1, cleanup, "-c=value should parse");
   MCTF_ASSERT_STR_EQ(results[0].option_name, "c", cleanup, "wrong option name");
   MCTF_ASSERT_STR_EQ(results[0].argument, "/tmp/y.conf", cleanup, "wrong argument for -c=");

   /* A flag given a value is an error */
   n = cmd_parse(2, argv3, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, false, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, -1, cleanup, "--quiet=yes should fail");

   /* Only the exact name matches, not a prefix */
   n = cmd_parse(2, argv4, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, false, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, -1, cleanup, "--configx=value should fail");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_cmd_parse_equals_multichar_short)
{
   char a0[] = "prog";
   char a1[] = "-RD=db1";
   char a2[] = "file.wal";
   char* argv[] = {a0, a1, a2};
   cli_result results[NUM_TEST_OPTIONS];
   char* filename = NULL;
   int optind = 0;
   int n;

   pgmoneta_test_setup();

   n = cmd_parse(3, argv, test_options, NUM_TEST_OPTIONS, results, NUM_TEST_OPTIONS, true, &filename, &optind);
   MCTF_ASSERT_INT_EQ(n, 1, cleanup, "-RD=value should parse");
   MCTF_ASSERT_STR_EQ(results[0].option_name, "RD", cleanup, "wrong option name");
   MCTF_ASSERT_STR_EQ(results[0].argument, "db1", cleanup, "wrong argument for -RD=");
   MCTF_ASSERT(filename != NULL, cleanup, "filename not set");
   MCTF_ASSERT_STR_EQ(filename, "file.wal", cleanup, "wrong filename");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
