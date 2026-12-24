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

#ifndef PGMONETA_TAR_H
#define PGMONETA_TAR_H

#ifdef __cplusplus
extern "C" {
#endif

#include <deque.h>
#include <art.h>
#include <signal.h>

/**
 * Create a tar archive of the given directories
 * @param directories The source directories
 * @param dst The destination tar file path
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_tar(struct deque* directories, char* dst);

/** Supplying this structure selects strict import extraction (no overwrite).
 * Optional limits for importing regular files and directories only.
 * Reuse the same state across partitions to reject duplicate files and bound
 * their cumulative size. The caller owns files and initializes extracted_size.
 */
struct tar_options
{
   int compression;                          /**< Compression filter for the input archive. */
   uint64_t limit;                           /**< Maximum cumulative uncompressed size in bytes. */
   uint64_t extracted_size;                  /**< Uncompressed bytes extracted from previous partitions. */
   struct art* files;                        /**< Caller-owned set of file paths used to reject duplicates. */
   const volatile sig_atomic_t* interrupted; /**< Optional import cancellation flag. */
};

/**
 * Extract a tar archive to the given directory
 * @param src The path to the tar file
 * @param dst The destination directory
 * @param options Optional import limits, or NULL for normal extraction
 * @return 0 upon success, otherwise 1
 */
int
pgmoneta_untar(char* src, char* dst, struct tar_options* options);

#ifdef __cplusplus
}
#endif

#endif
