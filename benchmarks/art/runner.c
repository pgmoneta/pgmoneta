/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (C) 2026 The pgmoneta community */

#include <art.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int run(size_t keys, size_t operations, unsigned int writes, int sample);

static int
run(size_t keys, size_t operations, unsigned int writes, int sample)
{
   struct art* tree = NULL;
   char (*names)[32] = NULL;
   uintptr_t* expected = NULL;
   struct timespec start;
   struct timespec end;
   uint32_t random = 588;
   double seconds;
   int result = 1;

   names = calloc(keys, sizeof(*names));
   expected = calloc(keys, sizeof(*expected));
   if (names == NULL || expected == NULL || pgmoneta_art_create(&tree))
   {
      goto done;
   }
   for (size_t i = 0; i < keys; i++)
   {
      snprintf(names[i], sizeof(names[i]), "key-%012zu", i);
      expected[i] = i + 1;
      if (pgmoneta_art_insert(tree, names[i], expected[i], ValueUInt64))
      {
         goto done;
      }
   }
   if (clock_gettime(CLOCK_MONOTONIC, &start))
   {
      goto done;
   }
   for (size_t i = 0; i < operations; i++)
   {
      size_t key;

      random ^= random << 13;
      random ^= random >> 17;
      random ^= random << 5;
      key = random % keys;
      if (i % 100 < writes)
      {
         expected[key]++;
         if (pgmoneta_art_insert(tree, names[key], expected[key], ValueUInt64))
         {
            goto done;
         }
      }
      else if (pgmoneta_art_search(tree, names[key]) != expected[key])
      {
         goto done;
      }
   }
   if (clock_gettime(CLOCK_MONOTONIC, &end))
   {
      goto done;
   }
   for (size_t i = 0; i < keys; i++)
   {
      if (pgmoneta_art_search(tree, names[i]) != expected[i])
      {
         goto done;
      }
   }
   seconds = (double)(end.tv_sec - start.tv_sec) + (end.tv_nsec - start.tv_nsec) / 1e9;
   if (seconds <= 0)
   {
      goto done;
   }
   if (sample > 0)
   {
      printf("%d,1,%zu,%zu,%u,588,%.9f,%.2f\n", sample, keys, operations, writes,
             seconds, operations / seconds);
   }
   result = 0;
done:
   pgmoneta_art_destroy(tree);
   free(names);
   free(expected);
   return result;
}

int
main(int argc, char** argv)
{
   unsigned long values[] = {10000, 1000000, 10, 5};
   unsigned long limits[] = {1000000, 100000000, 100, 100};

   if (argc != 1 && argc != 5)
   {
      fprintf(stderr, "Usage: %s [keys operations write_percent samples]\n", argv[0]);
      return 1;
   }
   for (int i = 1; i < argc; i++)
   {
      char* end;

      errno = 0;
      values[i - 1] = strtoul(argv[i], &end, 10);
      if (errno || argv[i][0] < '0' || argv[i][0] > '9' || *end ||
          values[i - 1] > limits[i - 1] || (i != 3 && values[i - 1] == 0))
      {
         fprintf(stderr, "Invalid argument: %s\n", argv[i]);
         return 1;
      }
   }
   puts("sample,threads,keys,operations,write_percent,seed,seconds,operations_per_second");
   for (unsigned long sample = 0; sample <= values[3]; sample++)
   {
      if (run(values[0], values[1], (unsigned int)values[2], (int)sample))
      {
         fprintf(stderr, "ART benchmark failed validation\n");
         return 1;
      }
   }
   return 0;
}
