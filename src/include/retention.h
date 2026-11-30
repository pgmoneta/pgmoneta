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

#ifndef PGMONETA_RETENTION_H
#define PGMONETA_RETENTION_H

#ifdef __cplusplus
extern "C" {
#endif

#include <pgmoneta.h>
#include <info.h>

#include <stdlib.h>

/**
 * Retention
 * @param argv The argv
 */
void
pgmoneta_retention(char** argv);

/**
 * Mark backups to keep according to the retention policy at a reference time.
 * @param server The server index in the shared configuration
 * @param reference_time The reference time, interpreted in the local timezone
 * @param retention_days The daily retention interval
 * @param retention_weeks The number of weeks, or -1 to disable
 * @param retention_months The number of months, or -1 to disable
 * @param retention_years The number of years, or -1 to disable
 * @param number_of_backups The number of backups
 * @param backups The backups ordered from oldest to newest
 * @param retention_keep The allocated keep flags, freed by the caller, or NULL on allocation failure
 */
void
pgmoneta_mark_retention(int server, time_t reference_time, int retention_days,
                        int retention_weeks, int retention_months, int retention_years,
                        int number_of_backups, struct backup** backups, bool** retention_keep);

#ifdef __cplusplus
}
#endif

#endif
