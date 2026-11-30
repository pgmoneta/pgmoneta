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

#define _GNU_SOURCE
#include <pgmoneta.h>
#include <logging.h>
#include <mctf.h>
#include <retention.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

static int
check_retention(char* timezone, char* now_label, char* backup_label, int days,
                int weeks, bool expected, bool newest_valid)
{
   void* saved_shmem = shmem;
   char* old_tz = getenv("TZ");
   char* saved_tz = old_tz != NULL ? strdup(old_tz) : NULL;
   struct main_configuration* config = calloc(1, sizeof(*config));
   struct backup backup = {.valid = VALID_TRUE};
   struct backup newest = {.valid = newest_valid ? VALID_TRUE : VALID_FALSE};
   struct backup* backups[] = {&backup, &newest};
   struct tm now = {.tm_isdst = -1};
   time_t reference_time;
   bool* keep = NULL;
   bool timezone_changed = false;

   MCTF_ASSERT(config != NULL && (old_tz == NULL || saved_tz != NULL), cleanup, "Allocate fixture");
   MCTF_ASSERT_INT_EQ(setenv("TZ", timezone, 1), 0, cleanup, "Set fixture timezone");
   timezone_changed = true;
   tzset();
   MCTF_ASSERT_PTR_NONNULL(strptime(now_label, "%Y%m%d%H%M%S", &now), cleanup, "Parse fixture clock");
   reference_time = mktime(&now);
   MCTF_ASSERT(reference_time != (time_t)-1, cleanup, "Convert reference time");
   shmem = config;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_FATAL + 1;
   strcpy(backup.label, backup_label);
   strcpy(newest.label, now_label);
   pgmoneta_mark_retention(0, reference_time, days, weeks, -1, -1, 2, backups, &keep);
   MCTF_ASSERT_PTR_NONNULL(keep, cleanup, "Allocate retention flags");
   MCTF_ASSERT_INT_EQ(keep[0], expected, cleanup,
                      "TZ=%s now=%s backup=%s keep=%d expected=%d",
                      timezone, now_label, backup_label, keep[0], expected);
   MCTF_ASSERT(keep[1], cleanup, "Daily retention must preserve the newer backup");

cleanup:
   free(keep);
   shmem = saved_shmem;
   free(config);
   if (timezone_changed)
   {
      if (saved_tz != NULL)
      {
         setenv("TZ", saved_tz, 1);
      }
      else
      {
         unsetenv("TZ");
      }
      tzset();
   }
   free(saved_tz);
   MCTF_FINISH();
}

MCTF_TEST(test_retention_spring_monday)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20250310003000", "20250303120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_spring_extra_week)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20250310003000", "20250224120000", 1, 2, false, true);
}

MCTF_TEST(test_retention_autumn_monday)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20251102233000", "20251027120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_autumn_tuesday)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20251102233000", "20251028120000", 1, 2, false, true);
}

MCTF_TEST(test_retention_autumn_previous_week)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20251102233000", "20251020120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_local_noon)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20250310123000", "20250303120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_utc_monday)
{
   return check_retention("UTC0", "20250310003000", "20250303120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_utc_extra_week)
{
   return check_retention("UTC0", "20250310003000", "20250224120000", 1, 2, false, true);
}

MCTF_TEST(test_retention_year_boundary)
{
   return check_retention("UTC0", "20250106003000", "20241230120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_month_boundary)
{
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20250407003000", "20250331120000", 1, 2, true, true);
}

MCTF_TEST(test_retention_multiple_weeks)
{
   char* labels[] = {"20250317120000", "20250310120000", "20250303120000", "20250224120000"};
   for (int i = 0; i < 4; i++)
   {
      if (check_retention("EST5EDT,M3.2.0,M11.1.0", "20250319003000", labels[i], 1, 4, true, true))
      {
         MCTF_FINISH();
      }
   }
   return check_retention("EST5EDT,M3.2.0,M11.1.0", "20250319003000", "20250217120000", 1, 4, false, true);
}

MCTF_TEST(test_retention_daily_boundary)
{
   if (check_retention("UTC0", "20250310123000", "20250308123000", 2, -1, true, true))
   {
      MCTF_FINISH();
   }
   return check_retention("UTC0", "20250310123000", "20250308122959", 2, -1, false, true);
}

MCTF_TEST(test_retention_latest_valid_backup)
{
   return check_retention("UTC0", "20250310123000", "20240101120000", 1, 2, true, false);
}
