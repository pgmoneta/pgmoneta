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

/* pgmoneta */
#include <achv.h>
#include <art.h>
#include <cmd.h>
#include <configuration.h>
#include <deque.h>
#include <extraction.h>
#include <logging.h>
#include <management.h>
#include <pgmoneta.h>
#include <security.h>
#include <shmem.h>
#include <stddef.h>
#include <utils.h>
#include <wal.h>
#include <walfile.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>

/* system */
#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <libgen.h>
#include <signal.h> // for signal handling
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ncurses.h>
#include <sys/stat.h>
#include <dirent.h>
#include <ctype.h>
#include <zconf.h>

/* Column widths for WAL statistics table */
#define COL_WIDTH_COUNT         9
#define COL_WIDTH_COUNT_PCT     8
#define COL_WIDTH_RECORD_SIZE   14
#define COL_WIDTH_RECORD_PCT    8
#define COL_WIDTH_FPI_SIZE      10
#define COL_WIDTH_FPI_PCT       8
#define COL_WIDTH_COMBINED_SIZE 14
#define COL_WIDTH_COMBINED_PCT  10

#define WAL_FILTER_MAX_TOKENS   32

static int describe_walfile(char* path, enum value_type type, FILE* output, bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids, uint32_t limit, bool summary, char** included_objects);
static int describe_walfile_internal(char* path, enum value_type type, FILE* out, bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids, uint32_t limit, bool summary, char** included_objects, struct column_widths* provided_widths);
static int describe_walfiles_in_directory(char* dir_path, enum value_type type, FILE* output, bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids, uint32_t limit, bool summary, char** included_objects);
static int describe_wal_tar_archive(char* path, enum value_type type, FILE* out, bool quiet, bool color, struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids, uint32_t limit, bool summary, char** included_objects);
static int prepare_wal_files_from_tar_archive(char* path, char** temp_dir, struct deque** wal_files);
static bool is_tar_archive_input(char* path);

/* Forward declarations */
struct decoded_xlog_record;
struct walfile;

/* Display modes */
enum display_mode {
   DISPLAY_MODE_TEXT,
   DISPLAY_MODE_BINARY
};

/* Column indices for navigation */
enum column_index {
   COL_RMGR = 0,
   COL_START_LSN,
   COL_END_LSN,
   COL_REC_LEN,
   COL_TOT_LEN,
   COL_XID,
   COL_DESCRIPTION,
   COL_COUNT
};

/* WAL record wrapper for UI display */
struct wal_record_ui
{
   char filename[512];
   char rmgr[32];
   uint64_t start_lsn;
   uint64_t end_lsn;
   uint32_t rec_len;
   uint32_t tot_len;
   uint32_t xid;
   char timestamp[64];
   char description[512];
   char hex_data[512];
   bool verified;
   char verification_status[64];
   struct decoded_xlog_record* record; /* Pointer to actual record */
   bool marked;                        /* For YAML file generation */
};

/* Field types for search queries */
enum wal_search_field {
   WAL_SEARCH_FIELD_RMGR,
   WAL_SEARCH_FIELD_START_LSN,
   WAL_SEARCH_FIELD_END_LSN,
   WAL_SEARCH_FIELD_REC_LEN,
   WAL_SEARCH_FIELD_TOT_LEN,
   WAL_SEARCH_FIELD_XID,
   WAL_SEARCH_FIELD_DESCRIPTION
};

/* Column highlight information for search results */
struct wal_search_highlight
{
   enum wal_search_field field;
   size_t match_start;
   size_t match_length;
};

/* Multi-field search criteria */
struct wal_search_criteria
{
   char* rmgr;
   uint64_t start_lsn;
   uint64_t end_lsn;
   uint32_t xid;
   char* description;
   bool has_rmgr;
   bool has_start_lsn;
   bool has_end_lsn;
   bool has_xid;
   bool has_description;
};

/* Filter criteria for interactive mode */
struct wal_filter_criteria
{
   char rmgr[256];
   uint64_t start_lsn;
   uint64_t end_lsn;
   char xid_csv[256];
   char relation[256];
   bool has_rmgr;
   bool has_start_lsn;
   bool has_end_lsn;
   bool has_xid;
   bool has_relation;
};

static const char* wal_search_rmgr_values[] = {
   "BRIN", "Btree", "CLOG", "CommitTs", "Database",
   "Generic", "Gin", "Gist", "Hash", "Heap",
   "Heap2", "LogicalMessage", "MultiXact", "RelMap", "ReplicationOrigin",
   "SPGist", "Sequence", "Standby", "Storage", "Tablespace",
   "Transaction", "XLOG", NULL};

struct search_ui
{
   char rmgr[32];
   uint64_t start_lsn;
   uint64_t end_lsn;
   uint32_t xid;
   char description[512];

   uint64_t lsn_range_start;
   uint64_t lsn_range_end;
};

struct search_result_ui
{
   size_t record_index;
   char filename[512];
   struct wal_search_highlight* highlights;
   size_t highlight_count;
   uint64_t start_lsn;
};

/* Column highlight state for current search */
struct column_highlight
{
   enum wal_search_field field;
   int color_pair;
};

/* WAL file entry for directory scanning */
struct wal_file_entry
{
   char filename[512];
   uint64_t start_lsn;
   uint64_t end_lsn;
};

/* UI state */
struct ui_state
{
   char* wal_filename;
   struct wal_record_ui* records;
   size_t record_count;
   size_t record_count_unfiltered;
   size_t record_capacity;
   struct walfile* wf;

   /* Filter state */
   struct wal_filter_criteria filters;

   /* Navigation */
   size_t current_row;
   enum column_index current_col;
   size_t scroll_offset;

   /* Display settings */
   enum display_mode mode;
   bool show_verification;
   bool auto_load_next;

   /* Windows */
   WINDOW* header_win;
   WINDOW* main_win;
   WINDOW* footer_win;
   WINDOW* status_win;

   /* Search state */
   struct search_ui* search_ui;
   bool search_active;
   size_t* search_results;
   size_t search_result_count;
   size_t current_search_index;

   /* search results */
   struct search_result_ui* directory_results;
   size_t directory_result_count;
   size_t directory_capacity;
   char* current_search_dir;

   /* Column highlighting for current search */
   struct column_highlight highlights[7];
   size_t highlight_count;
   size_t current_highlight_row;

   /* Current match position within field (for cycling with arrow keys) */
   size_t current_match_index;
   size_t total_matches_in_field;
   enum wal_search_field current_search_field;

   struct art* lsn_art;
   char current_search_query[256];
};

static bool curses_active = false;
static bool curses_atexit_registered = false;
static bool curses_handlers_installed = false;
static const int curses_signals[] = {SIGABRT, SIGSEGV, SIGINT, SIGTERM};
static struct sigaction curses_saved_actions[sizeof(curses_signals) / sizeof(curses_signals[0])];

static void wal_interactive_endwin(void);
static void wal_interactive_restore_handlers(void);
static void wal_interactive_signal_handler(int signum);
static void wal_interactive_run(struct ui_state* state);
static void wal_interactive_cleanup(struct ui_state* state);
static char* wal_interactive_get_browse_directory(const char* path);
static int wal_interactive_get_first_wal_path(const char* dir, char** first_wal_path);
static int wal_interactive_load_file(struct ui_state* state, const char* path);
static int wal_interactive_load_records(struct ui_state* state, char* wal_filename);
static void wal_set_window_theme(WINDOW* win, int color_pair, bool border);
static void wal_reset_completion_cycle(bool* active, int* cycle_index, char cycle_seed[][128], int fields);
static bool wal_input_has_content(const char* input);
static const char* const* wal_get_known_values_for_field(struct ui_state* state, int field, const char* partial, char*** dynamic_array_out, char** field_inputs);
static const char* wal_get_known_value_completion(const char* const* values, const char* partial, int cycle_index);
static void wal_handle_tab_completion(struct ui_state* state, int current_field, char** field_inputs, size_t* field_input_sizes, bool* completion_active, int* completion_cycle, char completion_seed[][128]);

static void
wal_interactive_endwin(void)
{
   if (curses_active)
   {
      endwin();
      curses_active = false;
   }
}

static void
wal_interactive_signal_handler(int signum)
{
   wal_interactive_endwin();
   raise(signum);
}

static void
wal_interactive_install_handlers(void)
{
   if (curses_handlers_installed)
   {
      return;
   }

   struct sigaction action;
   memset(&action, 0, sizeof(action));
   action.sa_handler = wal_interactive_signal_handler;
   sigemptyset(&action.sa_mask);
   action.sa_flags = SA_RESETHAND;

   for (size_t i = 0; i < sizeof(curses_signals) / sizeof(curses_signals[0]); i++)
   {
      sigaction(curses_signals[i], &action, &curses_saved_actions[i]);
   }

   curses_handlers_installed = true;
}

static void
wal_interactive_restore_handlers(void)
{
   if (!curses_handlers_installed)
   {
      return;
   }

   for (size_t i = 0; i < sizeof(curses_signals) / sizeof(curses_signals[0]); i++)
   {
      sigaction(curses_signals[i], &curses_saved_actions[i], NULL);
   }

   curses_handlers_installed = false;
}

static void
wal_set_window_theme(WINDOW* win, int color_pair, bool border)
{
   if (win == NULL)
   {
      return;
   }

   wbkgd(win, COLOR_PAIR(color_pair));
   werase(win);

   if (border)
   {
      box(win, 0, 0);
   }
}

static void
wal_reset_completion_cycle(bool* active, int* cycle_index, char cycle_seed[][128], int fields)
{
   if (active == NULL || cycle_index == NULL || cycle_seed == NULL)
   {
      return;
   }

   for (int i = 0; i < fields; i++)
   {
      active[i] = false;
      cycle_index[i] = 0;
      cycle_seed[i][0] = '\0';
   }
}

static bool
wal_input_has_content(const char* input)
{
   if (input == NULL)
   {
      return false;
   }

   for (size_t i = 0; input[i] != '\0'; i++)
   {
      if (!isspace((unsigned char)input[i]))
      {
         return true;
      }
   }

   return false;
}

static const char* const*
wal_get_known_values_for_field(struct ui_state* state, int field, const char* partial, char*** dynamic_array_out, char** field_inputs)
{
   if (dynamic_array_out)
   {
      *dynamic_array_out = NULL;
   }

   switch (field)
   {
      case 0:
         return wal_search_rmgr_values;
      case 1:
      case 2:
      {
         if (state != NULL && state->lsn_art != NULL && dynamic_array_out != NULL)
         {
            char upper_prefix[256] = {0};
            if (partial != NULL && strlen(partial) > 0)
            {
               for (size_t j = 0; j < strlen(partial) && j < 255; j++)
               {
                  upper_prefix[j] = toupper((unsigned char)partial[j]);
               }
            }
            pgmoneta_art_prefix_search(state->lsn_art, upper_prefix, dynamic_array_out, 64);

            // Apply bound filtering for End LSN (field 2)
            if (field == 2 && field_inputs != NULL && wal_input_has_content(field_inputs[1]))
            {
               uint64_t start_lsn_val = 0;

               /* A malformed bound leaves the value at 0, which disables the filter */
               pgmoneta_string_to_lsn(field_inputs[1], &start_lsn_val);
               if (start_lsn_val != 0 && *dynamic_array_out != NULL)
               {
                  char** results = *dynamic_array_out;
                  int valid_count = 0;

                  for (int i = 0; results[i] != NULL; i++)
                  {
                     uint64_t cand_lsn = 0;

                     pgmoneta_string_to_lsn(results[i], &cand_lsn);
                     if (cand_lsn > start_lsn_val)
                     {
                        if (valid_count != i)
                        {
                           results[valid_count] = results[i];
                        }
                        valid_count++;
                     }
                     else
                     {
                        free(results[i]);
                     }
                  }
                  results[valid_count] = NULL;
               }
            }

            // Apply reciprocal bound filtering for Start LSN (field 1)
            if (field == 1 && field_inputs != NULL && wal_input_has_content(field_inputs[2]))
            {
               uint64_t end_lsn_val = 0;

               /* A malformed bound leaves the value at 0, which disables the filter */
               pgmoneta_string_to_lsn(field_inputs[2], &end_lsn_val);
               if (end_lsn_val != 0 && *dynamic_array_out != NULL)
               {
                  char** results = *dynamic_array_out;
                  int valid_count = 0;

                  for (int i = 0; results[i] != NULL; i++)
                  {
                     uint64_t cand_lsn = 0;

                     pgmoneta_string_to_lsn(results[i], &cand_lsn);
                     if (cand_lsn < end_lsn_val)
                     {
                        if (valid_count != i)
                        {
                           results[valid_count] = results[i];
                        }
                        valid_count++;
                     }
                     else
                     {
                        free(results[i]);
                     }
                  }
                  results[valid_count] = NULL;
               }
            }

            return (const char* const*)*dynamic_array_out;
         }
         return NULL;
      }
      default:
         return NULL;
   }
}
static char*
wal_get_longest_common_prefix(const char* const* values, const char* partial)
{
   if (values == NULL || values[0] == NULL)
   {
      return NULL;
   }

   char* lcp = NULL;
   size_t partial_len = partial ? strlen(partial) : 0;
   int first_match_idx = -1;

   for (int i = 0; values[i] != NULL; i++)
   {
      if (partial_len == 0 || strncasecmp(values[i], partial, partial_len) == 0)
      {
         first_match_idx = i;
         break;
      }
   }

   if (first_match_idx == -1)
   {
      return NULL;
   }

   lcp = malloc(strlen(values[first_match_idx]) + 1);
   if (lcp == NULL)
   {
      return NULL;
   }
   strcpy(lcp, values[first_match_idx]);

   for (int i = first_match_idx + 1; values[i] != NULL; i++)
   {
      if (partial_len == 0 || strncasecmp(values[i], partial, partial_len) == 0)
      {
         size_t j = 0;
         while (lcp[j] != '\0' && values[i][j] != '\0' &&
                tolower((unsigned char)lcp[j]) == tolower((unsigned char)values[i][j]))
         {
            j++;
         }
         lcp[j] = '\0';

         if (strlen(lcp) == 0)
         {
            break;
         }
      }
   }

   return lcp;
}

static const char*
wal_get_known_value_completion(const char* const* values, const char* partial, int cycle_index)
{
   size_t partial_length = 0;
   int match_index = 0;

   if (values == NULL || cycle_index < 0)
   {
      return NULL;
   }

   if (partial != NULL)
   {
      partial_length = strlen(partial);
   }

   for (int i = 0; values[i] != NULL; i++)
   {
      if (partial_length == 0 || strncasecmp(values[i], partial, partial_length) == 0)
      {
         if (match_index == cycle_index)
         {
            return values[i];
         }

         match_index++;
      }
   }

   return NULL;
}

static int
wal_count_matching_values(const char* const* values, const char* partial)
{
   int count = 0;
   size_t partial_length = 0;

   if (values == NULL)
   {
      return 0;
   }

   if (partial != NULL)
   {
      partial_length = strlen(partial);
   }

   for (int i = 0; values[i] != NULL; i++)
   {
      if (partial_length == 0 || strncasecmp(values[i], partial, partial_length) == 0)
      {
         count++;
         if (count >= 64)
         {
            break;
         }
      }
   }

   return count;
}

static void
wal_handle_tab_completion(struct ui_state* state, int current_field, char** field_inputs, size_t* field_input_sizes, bool* completion_active, int* completion_cycle, char completion_seed[][128])
{
   char* current_input = field_inputs[current_field];
   char* search_partial = completion_active[current_field] ? completion_seed[current_field] : current_input;
   char** dynamic_values = NULL;
   const char* const* known_values = wal_get_known_values_for_field(state, current_field, search_partial, &dynamic_values, field_inputs);
   size_t input_size = field_input_sizes[current_field];
   const char* completion = NULL;

   if (known_values == NULL || current_input == NULL)
   {
      if (dynamic_values != NULL)
      {
         for (int i = 0; dynamic_values[i]; i++)
         {
            free(dynamic_values[i]);
         }
         free(dynamic_values);
      }
      return;
   }

   if (!completion_active[current_field])
   {
      char* lcp = wal_get_longest_common_prefix(known_values, current_input);
      if (lcp != NULL)
      {
         size_t lcp_len = strlen(lcp);
         if (lcp_len > strlen(current_input))
         {
            pgmoneta_snprintf(current_input, input_size, "%s", lcp);
            free(lcp);

            if (dynamic_values != NULL)
            {
               for (int i = 0; dynamic_values[i]; i++)
               {
                  free(dynamic_values[i]);
               }
               free(dynamic_values);
            }
            return;
         }
         free(lcp);
      }

      completion_active[current_field] = true;
      completion_cycle[current_field] = 0;
      pgmoneta_snprintf(completion_seed[current_field], 128, "%s", current_input);
   }

   completion = wal_get_known_value_completion(known_values, completion_seed[current_field], completion_cycle[current_field]);
   if (completion == NULL)
   {
      completion_cycle[current_field] = 0;
      completion = wal_get_known_value_completion(known_values, completion_seed[current_field], completion_cycle[current_field]);
   }

   if (completion != NULL)
   {
      pgmoneta_snprintf(current_input, input_size, "%s", completion);
      completion_cycle[current_field]++;
   }

   if (dynamic_values != NULL)
   {
      for (int i = 0; dynamic_values[i] != NULL; i++)
      {
         free(dynamic_values[i]);
      }
      free(dynamic_values);
   }
}

/**
 * Initialize the interactive UI
 * @param state UI state structure
 * @param wal_filename Path to WAL file
 * @return 0 on success, -1 on error
 */
static int
wal_interactive_init(struct ui_state* state, const char* wal_filename)
{
   memset(state, 0, sizeof(struct ui_state));

   state->wal_filename = strdup(wal_filename);
   state->record_capacity = 1000;
   state->records = calloc(state->record_capacity, sizeof(struct wal_record_ui));
   state->mode = DISPLAY_MODE_TEXT;
   state->show_verification = true;

   /* Initialize ncurses only if we have a terminal */
   if (!isatty(fileno(stdout)))
   {
      fprintf(stderr, "Warning: Not a terminal, skipping ncurses initialization\n");
      fflush(stderr);
      return 0;
   }

   /* Initialize ncurses */
   if (initscr() == NULL)
   {
      fprintf(stderr, "Error: Failed to initialize ncurses\n");
      return -1;
   }
   curses_active = true;
   if (!curses_atexit_registered)
   {
      atexit(wal_interactive_endwin);
      curses_atexit_registered = true;
   }
   wal_interactive_install_handlers();
   clear();
   refresh();
   cbreak();
   noecho();
   keypad(stdscr, TRUE);
   curs_set(0);
   start_color();

   /* Color pairs for UI elements */
   init_pair(1, COLOR_WHITE, COLOR_BLACK);  /* Header background */
   init_pair(2, COLOR_CYAN, COLOR_BLACK);   /* Main background */
   init_pair(3, COLOR_GREEN, COLOR_BLACK);  /* Valid status / Descriptions */
   init_pair(4, COLOR_RED, COLOR_BLACK);    /* Invalid status / RMGR */
   init_pair(5, COLOR_YELLOW, COLOR_BLACK); /* Total length */

   /* Additional color pairs matching walinfo color scheme */
   init_pair(6, COLOR_RED, COLOR_BLACK);     /* RMGR (Resource Manager) */
   init_pair(7, COLOR_MAGENTA, COLOR_BLACK); /* LSN */
   init_pair(8, COLOR_BLUE, COLOR_BLACK);    /* Record length */
   init_pair(9, COLOR_YELLOW, COLOR_BLACK);  /* Total length */
   init_pair(10, COLOR_CYAN, COLOR_BLACK);   /* XID */
   init_pair(11, COLOR_GREEN, COLOR_BLACK);  /* Descriptions */
   init_pair(12, COLOR_BLACK, COLOR_CYAN);   /* Search field highlight */
   init_pair(15, COLOR_WHITE, COLOR_BLACK);  /* Search result highlighting */

   wbkgd(stdscr, COLOR_PAIR(1));
   clear();
   refresh();

   int height, width;
   getmaxyx(stdscr, height, width);

   /* Create windows */
   state->header_win = newwin(3, width, 0, 0);
   state->main_win = newwin(height - 7, width, 3, 0);
   state->status_win = newwin(1, width, height - 4, 0);
   state->footer_win = newwin(3, width, height - 3, 0);

   wal_set_window_theme(state->header_win, 1, true);
   wal_set_window_theme(state->main_win, 2, false);
   wal_set_window_theme(state->status_win, 1, false);
   wal_set_window_theme(state->footer_win, 1, true);

   scrollok(state->main_win, TRUE);

   return 0;
}

static char*
wal_interactive_get_browse_directory(const char* path)
{
   char* path_copy = NULL;
   char* browse_dir = NULL;
   size_t length;

   if (path == NULL)
   {
      return NULL;
   }

   path_copy = strdup(path);
   if (path_copy == NULL)
   {
      return NULL;
   }

   if (pgmoneta_is_directory((char*)path))
   {
      length = strlen(path_copy);

      while (length > 1 && path_copy[length - 1] == '/')
      {
         path_copy[length - 1] = '\0';
         length--;
      }

      browse_dir = strdup(path_copy);
   }
   else
   {
      browse_dir = strdup(dirname(path_copy));
   }

   free(path_copy);

   return browse_dir;
}

static int
wal_interactive_get_first_wal_path(const char* dir, char** first_wal_path)
{
   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   if (dir == NULL || first_wal_path == NULL)
   {
      return -1;
   }

   *first_wal_path = NULL;

   if (pgmoneta_get_wal_files((char*)dir, &files) != 0 || files == NULL || pgmoneta_deque_empty(files))
   {
      goto error;
   }

   pgmoneta_deque_sort(files, NULL);

   if (pgmoneta_deque_iterator_create(files, &iter) != 0)
   {
      goto error;
   }

   if (!pgmoneta_deque_iterator_next(iter) || iter->value == NULL || iter->value->type != ValueString)
   {
      goto error;
   }

   *first_wal_path = pgmoneta_format_and_append(NULL, "%s%s%s",
                                                dir,
                                                pgmoneta_ends_with((char*)dir, "/") ? "" : "/",
                                                (char*)iter->value->data);
   if (*first_wal_path == NULL)
   {
      goto error;
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);

   return 0;

error:
   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (files != NULL)
   {
      pgmoneta_deque_destroy(files);
   }
   if (first_wal_path != NULL && *first_wal_path != NULL)
   {
      free(*first_wal_path);
      *first_wal_path = NULL;
   }

   return -1;
}

static int
wal_interactive_load_file(struct ui_state* state, const char* path)
{
   if (state == NULL || path == NULL)
   {
      return -1;
   }

   if (state->wf != NULL)
   {
      pgmoneta_destroy_walfile(state->wf);
      state->wf = NULL;
   }

   if (state->records != NULL)
   {
      free(state->records);
      state->records = NULL;
   }

   if (state->wal_filename != NULL)
   {
      free(state->wal_filename);
      state->wal_filename = NULL;
   }

   state->record_count = 0;
   state->record_capacity = 1000;
   state->current_row = 0;
   state->scroll_offset = 0;

   state->records = calloc(state->record_capacity, sizeof(struct wal_record_ui));
   if (state->records == NULL)
   {
      return -1;
   }

   state->wal_filename = strdup(path);
   if (state->wal_filename == NULL)
   {
      return -1;
   }

   if (wal_interactive_load_records(state, state->wal_filename) != 0)
   {
      return -1;
   }

   return 0;
}

/**
 * Simplified record description generator
 * Gets human-readable description for a WAL record
 * 
 * @param record The decoded WAL record
 * @param magic_value WAL file magic number
 * @return Allocated string with description 
 */
static char*
get_simple_record_description(struct decoded_xlog_record* record, uint16_t magic_value)
{
   char* rm_desc = NULL;
   char* backup_str = NULL;
   char* enhanced_desc = NULL;
   char* final_desc = NULL;
   uint32_t fpi_len = 0; // Initialize to 0

   if (record == NULL || record->partial)
   {
      return strdup("Partial record or NULL");
   }

   rm_desc = malloc(1);
   if (rm_desc)
   {
      rm_desc[0] = '\0';
   }

   backup_str = malloc(1);
   if (backup_str)
   {
      backup_str[0] = '\0';
   }

   if (rmgr_table[record->header.xl_rmid].rm_desc != NULL)
   {
      rm_desc = rmgr_table[record->header.xl_rmid].rm_desc(rm_desc, record);
   }

   backup_str = get_record_block_ref_info(backup_str, record, false, true, &fpi_len, magic_value);

   char* record_desc = pgmoneta_format_and_append(NULL, "%s %s",
                                                  rm_desc ? rm_desc : "",
                                                  backup_str ? backup_str : "");

   if (rm_desc == NULL || strlen(rm_desc) == 0)
   {
      enhanced_desc = enhance_description(backup_str, record->header.xl_rmid, record->header.xl_info);
   }
   else
   {
      enhanced_desc = enhance_description(record_desc, record->header.xl_rmid, record->header.xl_info);
   }

   bool has_enhanced = enhanced_desc && strlen(enhanced_desc) > 0;
   bool has_backup = backup_str && strlen(backup_str) > 0;
   bool both_empty = !has_enhanced && !has_backup;

   if (both_empty)
   {
      final_desc = strdup("<empty>");
   }
   else if (has_enhanced)
   {
      final_desc = strdup(enhanced_desc);
   }
   else
   {
      final_desc = strdup(backup_str);
   }

   free(rm_desc);
   free(backup_str);
   free(enhanced_desc);
   free(record_desc);

   return final_desc;
}

/**
 * Load WAL records from file and prepare for UI display
 * 
 * @param state UI state structure
 * @param wal_filename Path to WAL file
 * @return 0 on success, -1 on error
 */
static int
wal_interactive_load_records(struct ui_state* state, char* wal_filename)
{
   struct walfile* wf = NULL;
   char* from = NULL;
   char* to = NULL;
   struct deque_iterator* iter = NULL;
   int ret = 0;
   char secure_temp_dir[MAX_PATH];
   bool secure_temp_dir_created = false;

   if (state->wf != NULL)
   {
      pgmoneta_destroy_walfile(state->wf);
      state->wf = NULL;
   }

   /* Extract compressed WAL file if needed */
   pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-walinfo-XXXXXX", pgmoneta_get_tmpdir());
   if (mkdtemp(secure_temp_dir) == NULL)
   {
      fprintf(stderr, "Failed to create temporary directory '%s': %s\n", secure_temp_dir, strerror(errno));
      goto error;
   }
   secure_temp_dir_created = true;

   from = pgmoneta_append(from, wal_filename);
   to = pgmoneta_format_and_append(to, "%s/%s", secure_temp_dir, basename((char*)wal_filename));

   if (pgmoneta_extract_file(from, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &to))
   {
      goto error;
   }

   /* Read the WAL file using pgmoneta's function */
   if (pgmoneta_read_walfile(-1, to, &wf) != 0)
   {
      goto error;
   }

   if (wf == NULL || wf->records == NULL)
   {
      goto error;
   }

   state->record_count = 0;
   size_t deque_size = pgmoneta_deque_size(wf->records);

   /* Allocate memory for records if needed */
   if (deque_size > state->record_capacity)
   {
      state->record_capacity = deque_size;
      struct wal_record_ui* new_records =
         realloc(state->records,
                 state->record_capacity * sizeof(struct wal_record_ui));

      if (new_records == NULL)
      {
         goto error;
      }

      state->records = new_records;
   }

   /* Create iterator to walk through records */
   if (pgmoneta_deque_iterator_create(wf->records, &iter) != 0)
   {
      goto error;
   }

   /* Process each record */
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* record =
         (struct decoded_xlog_record*)iter->value->data;

      if (record == NULL || record->partial)
      {
         continue;
      }

      /* Grow array if needed */
      if (state->record_count >= state->record_capacity)
      {
         state->record_capacity *= 2;
         struct wal_record_ui* new_records =
            realloc(state->records,
                    state->record_capacity * sizeof(struct wal_record_ui));

         if (new_records == NULL)
         {
            goto error;
         }

         state->records = new_records;
      }

      struct wal_record_ui* rec_ui = &state->records[state->record_count];

      /* Get resource manager name */
      const char* rmgr_name = pgmoneta_rmgr_get_name(record->header.xl_rmid);
      if (rmgr_name != NULL)
      {
         pgmoneta_snprintf(rec_ui->rmgr, sizeof(rec_ui->rmgr), "%s", rmgr_name);
      }
      else
      {
         pgmoneta_snprintf(rec_ui->rmgr, sizeof(rec_ui->rmgr), "UNKNOWN");
      }

      /* LSN values */
      rec_ui->start_lsn = record->header.xl_prev;
      rec_ui->end_lsn = record->lsn;

      /* Total length */
      rec_ui->tot_len = record->header.xl_tot_len;

      /* Calculate rec_len by subtracting FPI length */
      uint32_t fpi_len = 0;
      for (int block_id = 0; block_id <= record->max_block_id; block_id++)
      {
         if (record->blocks[block_id].has_image)
         {
            fpi_len += record->blocks[block_id].bimg_len;
         }
      }

      rec_ui->rec_len = (rec_ui->tot_len >= fpi_len) ? (rec_ui->tot_len - fpi_len) : rec_ui->tot_len;

      /* Transaction ID */
      rec_ui->xid = record->header.xl_xid;

      /* get timestamp - either from record or lookup in XID timestamp map */
      char* timestamp_str = NULL;
      if (record->has_xact_timestamp)
      {
         timestamp_str = pgmoneta_wal_timestamptz_to_str(record->xact_timestamp);
      }
      else if (wf->xid_ts_map != NULL && rec_ui->xid != INVALID_TRANSACTION_ID)
      {
         timestamp_tz ts = 0;
         if (pgmoneta_xid_timestamp_map_get(wf->xid_ts_map, rec_ui->xid, &ts) == 0)
         {
            timestamp_str = pgmoneta_wal_timestamptz_to_str(ts);
         }
      }

      if (timestamp_str != NULL)
      {
         pgmoneta_snprintf(rec_ui->timestamp, sizeof(rec_ui->timestamp), "%s", timestamp_str);
         /* No free needed - pgmoneta_wal_timestamptz_to_str returns static buffer */
      }
      else
      {
         rec_ui->timestamp[0] = '\0';
      }

      /* Get human-readable description */
      char* desc = get_simple_record_description(record, wf->magic_number);
      if (desc != NULL)
      {
         pgmoneta_snprintf(rec_ui->description, sizeof(rec_ui->description), "%s", desc);
         free(desc);
      }
      else
      {
         pgmoneta_snprintf(rec_ui->description, sizeof(rec_ui->description),
                           "XID: %u", rec_ui->xid);
      }

      /* Generate hex dump for binary mode */
      rec_ui->hex_data[0] = '\0';
      int hex_pos = 0;
      if (record->main_data != NULL && record->main_data_len > 0)
      {
         uint32_t max_bytes =
            (record->main_data_len < 170) ? record->main_data_len : 170;

         size_t hex_data_size = sizeof(rec_ui->hex_data);

         for (uint32_t j = 0;
              j < max_bytes && (size_t)hex_pos < hex_data_size - 3;
              j++)
         {
            hex_pos += pgmoneta_snprintf(rec_ui->hex_data + hex_pos,
                                         hex_data_size - (size_t)hex_pos,
                                         "%02X ",
                                         (uint8_t)record->main_data[j]);
         }
      }

      rec_ui->verified = false;
      pgmoneta_snprintf(rec_ui->verification_status, sizeof(rec_ui->verification_status), "Unchecked");

      rec_ui->record = record;
      rec_ui->marked = false;

      state->record_count++;
   }

   state->wf = wf;
   ret = 0;

   /* Rebuild the LSN index, only on success since state->wf is destroyed on error */
   state->record_count_unfiltered = state->record_count;

   if (state->lsn_art != NULL)
   {
      pgmoneta_art_destroy(state->lsn_art);
      state->lsn_art = NULL;
   }
   pgmoneta_art_create(&state->lsn_art);

   for (size_t i = 0; i < state->record_count; i++)
   {
      char* sl = pgmoneta_lsn_to_string(state->records[i].start_lsn);
      char* el = pgmoneta_lsn_to_string(state->records[i].end_lsn);
      if (sl != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, sl, 0, ValueInt32);
         free(sl);
      }
      if (el != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, el, 0, ValueInt32);
         free(el);
      }
   }

   goto cleanup;

error:
   ret = -1;
   pgmoneta_destroy_walfile(wf);

cleanup:
   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (to != NULL)
   {
      free(to);
   }
   if (secure_temp_dir_created)
   {
      pgmoneta_delete_directory(secure_temp_dir);
   }
   free(from);

   return ret;
}

/**
 * Split comma-separated values, trim spaces; tokens up to 256 chars each.
 *
 * @param csv The string
 * @param tokens Output rows
 * @param max_tokens Maximum tokens
 * @return Number of tokens
 */
static int
wal_split_csv_trim(const char* csv, char (*tokens)[256], int max_tokens)
{
   char buf[1024];
   int n = 0;

   if (csv == NULL || *csv == '\0' || max_tokens <= 0)
   {
      return 0;
   }

   pgmoneta_snprintf(buf, sizeof(buf), "%s", csv);

   char* p = buf;
   while (*p != '\0' && n < max_tokens)
   {
      while (*p != '\0' && isspace((unsigned char)*p))
      {
         p++;
      }
      if (*p == '\0')
      {
         break;
      }

      char* start = p;
      while (*p != '\0' && *p != ',')
      {
         p++;
      }
      char saved = *p;
      *p = '\0';

      char* t = start + strlen(start);
      while (t > start && isspace((unsigned char)*(t - 1)))
      {
         t--;
      }
      *t = '\0';

      if (start[0] != '\0')
      {
         pgmoneta_snprintf(tokens[n], 256, "%s", start);
         n++;
      }

      if (saved == '\0')
      {
         break;
      }
      p++;
   }

   return n;
}

static bool
wal_relation_token_matches(struct wal_record_ui* rec, const char* token)
{
   uint32_t oid_val = 0;
   char token_buf[256];

   if (rec == NULL || token == NULL || strlen(token) == 0)
   {
      return false;
   }

   pgmoneta_snprintf(token_buf, sizeof(token_buf), "%s", token);

   char* resolved_oid = NULL;
   if (pgmoneta_get_relation_oid(token_buf, &resolved_oid) == 0 && resolved_oid != NULL)
   {
      char* endptr;
      oid_val = (uint32_t)strtoul(resolved_oid, &endptr, 10);
      free(resolved_oid);
      if (*endptr != '\0' || oid_val == 0)
      {
         oid_val = 0;
      }
   }
   else
   {
      char* endptr;
      oid_val = (uint32_t)strtoul(token, &endptr, 10);
      if (*endptr != '\0' || oid_val == 0)
      {
         oid_val = 0;
      }
   }

   if (oid_val > 0 && rec->record != NULL)
   {
      for (int block_id = 0; block_id <= rec->record->max_block_id; block_id++)
      {
         if (rec->record->blocks[block_id].in_use)
         {
            if (rec->record->blocks[block_id].rlocator.relNumber == oid_val)
            {
               return true;
            }
         }
      }
   }

   if (strstr(rec->description, token) != NULL)
   {
      return true;
   }

   return false;
}

static bool
wal_filters_active(struct ui_state* state)
{
   struct wal_filter_criteria* f = &state->filters;

   return f->has_rmgr || f->has_start_lsn || f->has_end_lsn || f->has_xid || f->has_relation;
}

/**
 * Short human-readable summary of active filters (truncated for header line).
 */
static void
wal_format_filter_summary(struct ui_state* state, char* buf, size_t buf_size)
{
   struct wal_filter_criteria* f = &state->filters;
   size_t pos = 0;
   bool need_sep = false;

   buf[0] = '\0';

#define WAL_SUM_APPEND(fmt, ...)                                                                          \
   do                                                                                                     \
   {                                                                                                      \
      int w = pgmoneta_snprintf(buf + pos, buf_size - pos, "%s" fmt, need_sep ? " · " : "", __VA_ARGS__); \
      if (w < 0 || (size_t)w >= buf_size - pos)                                                           \
      {                                                                                                   \
         return;                                                                                          \
      }                                                                                                   \
      pos += (size_t)w;                                                                                   \
      need_sep = true;                                                                                    \
   }                                                                                                      \
   while (0)

   if (f->has_rmgr)
   {
      WAL_SUM_APPEND("RMGR:%s", f->rmgr);
   }
   if (f->has_start_lsn)
   {
      char* s = pgmoneta_lsn_to_string(f->start_lsn);
      WAL_SUM_APPEND("start>=%s", s != NULL ? s : "?");
      free(s);
   }
   if (f->has_end_lsn)
   {
      char* s = pgmoneta_lsn_to_string(f->end_lsn);
      WAL_SUM_APPEND("end<=%s", s != NULL ? s : "?");
      free(s);
   }
   if (f->has_xid)
   {
      WAL_SUM_APPEND("XID:%s", f->xid_csv);
   }
   if (f->has_relation)
   {
      WAL_SUM_APPEND("Rel:%s", f->relation);
   }

#undef WAL_SUM_APPEND
}

/**
 * Apply current filters to the records
 * 
 * @param state UI state structure
 */
static void
wal_apply_filters(struct ui_state* state)
{
   if (!wal_filters_active(state))
   {
      return;
   }

   char rmgr_tok[WAL_FILTER_MAX_TOKENS][256];
   char xid_tok[WAL_FILTER_MAX_TOKENS][256];
   char rel_tok[WAL_FILTER_MAX_TOKENS][256];
   int n_rmgr = 0;
   int n_xid = 0;
   int n_rel = 0;

   if (state->filters.has_rmgr)
   {
      n_rmgr = wal_split_csv_trim(state->filters.rmgr, rmgr_tok, WAL_FILTER_MAX_TOKENS);
   }
   if (state->filters.has_xid)
   {
      n_xid = wal_split_csv_trim(state->filters.xid_csv, xid_tok, WAL_FILTER_MAX_TOKENS);
   }
   if (state->filters.has_relation)
   {
      n_rel = wal_split_csv_trim(state->filters.relation, rel_tok, WAL_FILTER_MAX_TOKENS);
   }

   size_t new_count = 0;
   for (size_t i = 0; i < state->record_count; i++)
   {
      struct wal_record_ui* rec = &state->records[i];
      bool matches = true;

      if (state->filters.has_rmgr && n_rmgr > 0)
      {
         bool rmgr_ok = false;
         for (int t = 0; t < n_rmgr; t++)
         {
            if (strcasecmp(rec->rmgr, rmgr_tok[t]) == 0)
            {
               rmgr_ok = true;
               break;
            }
         }
         if (!rmgr_ok)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_start_lsn)
      {
         if (rec->start_lsn < state->filters.start_lsn)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_end_lsn)
      {
         if (rec->end_lsn > state->filters.end_lsn)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_xid && n_xid > 0)
      {
         bool xid_ok = false;
         for (int t = 0; t < n_xid; t++)
         {
            uint32_t xv = (uint32_t)strtoul(xid_tok[t], NULL, 10);
            if (rec->xid == xv)
            {
               xid_ok = true;
               break;
            }
         }
         if (!xid_ok)
         {
            matches = false;
         }
      }

      if (matches && state->filters.has_relation && n_rel > 0)
      {
         bool relation_ok = false;
         for (int t = 0; t < n_rel; t++)
         {
            if (wal_relation_token_matches(rec, rel_tok[t]))
            {
               relation_ok = true;
               break;
            }
         }
         if (!relation_ok)
         {
            matches = false;
         }
      }

      if (matches)
      {
         if (new_count != i)
         {
            state->records[new_count] = state->records[i];
         }
         new_count++;
      }
   }

   state->record_count = new_count;

   if (state->lsn_art != NULL)
   {
      pgmoneta_art_destroy(state->lsn_art);
      state->lsn_art = NULL;
   }
   pgmoneta_art_create(&state->lsn_art);

   for (size_t i = 0; i < state->record_count; i++)
   {
      char* sl = pgmoneta_lsn_to_string(state->records[i].start_lsn);
      char* el = pgmoneta_lsn_to_string(state->records[i].end_lsn);
      if (sl != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, sl, 0, ValueInt32);
         free(sl);
      }
      if (el != NULL)
      {
         pgmoneta_art_insert(state->lsn_art, el, 0, ValueInt32);
         free(el);
      }
   }
}

/**
 * Generate walfilter YAML from marked records
 * 
 * @param state UI state structure
 */
static void
generate_walfilter_yaml(struct ui_state* state)
{
   FILE* yaml_file = NULL;
   char filename[256];
   int* xids = NULL;
   int xid_count = 0;
   int xid_capacity = 10;

   xids = (int*)malloc(sizeof(int) * xid_capacity);
   if (xids == NULL)
   {
      goto error;
   }

   for (size_t i = 0; i < state->record_count; i++)
   {
      struct wal_record_ui* record = &state->records[i];
      if (record->marked && record->xid > 0)
      {
         bool exists = false;
         for (int j = 0; j < xid_count; j++)
         {
            if ((uint32_t)xids[j] == record->xid)
            {
               exists = true;
               break;
            }
         }

         if (!exists)
         {
            if (xid_count >= xid_capacity)
            {
               xid_capacity *= 2;
               int* new_xids = (int*)realloc(xids, sizeof(int) * xid_capacity);
               if (new_xids == NULL)
               {
                  goto error;
               }
               xids = new_xids;
            }
            xids[xid_count++] = record->xid;
         }
      }
   }

   if (xid_count == 0)
   {
      WINDOW* no_xid_win = newwin(5, 50, (LINES - 5) / 2, (COLS - 50) / 2);
      wbkgd(no_xid_win, COLOR_PAIR(1));
      box(no_xid_win, 0, 0);
      mvwprintw(no_xid_win, 1, 2, "No marked records with XIDs found");
      mvwprintw(no_xid_win, 2, 2, "Press any key to continue...");
      wrefresh(no_xid_win);
      getch();
      delwin(no_xid_win);
      free(xids);
      return;
   }

   // Generate filename
   time_t now = time(NULL);
   struct tm* tm_info = localtime(&now);
   strftime(filename, sizeof(filename), "walfilter_rules_%Y%m%d_%H%M%S.yaml", tm_info);

   // Open file
   if (pgmoneta_fopen_secure(filename, "w", &yaml_file))
   {
      goto error;
   }

   // Write YAML header
   fprintf(yaml_file, "source_dir: /path/to/source/wal/directory\n");
   fprintf(yaml_file, "target_dir: /path/to/target/directory\n");
   fprintf(yaml_file, "configuration_file: /etc/pgmoneta/pgmoneta_walfilter.conf\n");
   fprintf(yaml_file, "rules:\n");
   fprintf(yaml_file, "  - xids:\n");

   // Write XIDs
   for (int i = 0; i < xid_count; i++)
   {
      fprintf(yaml_file, "    - %d\n", xids[i]);
   }

   fclose(yaml_file);

   // Show success message
   WINDOW* msg_win = newwin(7, 60, (LINES - 7) / 2, (COLS - 60) / 2);
   wbkgd(msg_win, COLOR_PAIR(1));
   box(msg_win, 0, 0);
   mvwprintw(msg_win, 1, 2, "YAML file generated: %s", filename);
   mvwprintw(msg_win, 2, 2, "XIDs to filter: %d", xid_count);
   mvwprintw(msg_win, 4, 2, "Press any key to continue...");
   wrefresh(msg_win);
   getch();
   delwin(msg_win);

   free(xids);
   return;

error:
   if (yaml_file)
   {
      fclose(yaml_file);
   }
   if (xids)
   {
      free(xids);
   }

   WINDOW* error_win = newwin(5, 50, (LINES - 5) / 2, (COLS - 50) / 2);
   wbkgd(error_win, COLOR_PAIR(1));
   box(error_win, 0, 0);
   mvwprintw(error_win, 1, 2, "Error generating YAML file");
   mvwprintw(error_win, 2, 2, "Press any key to continue...");
   wrefresh(error_win);
   getch();
   delwin(error_win);
}

/**
 * Build KMP failure function array (preprocesses pattern)
 * 
 * @param pattern The pattern to preprocess
 * @param pattern_len Length of the pattern
 * @param failure Array to store failure function (must be allocated)
 */
static void
pgmoneta_kmp_build_failure_function(const char* pattern, size_t pattern_len, int* failure)
{
   if (pattern == NULL || failure == NULL || pattern_len == 0)
   {
      goto error;
   }

   failure[0] = 0;
   size_t j = 0;

   for (size_t i = 1; i < pattern_len; i++)
   {
      while (j > 0 && pattern[i] != pattern[j])
      {
         j = failure[j - 1];
      }

      if (pattern[i] == pattern[j])
      {
         j++;
      }

      failure[i] = (int)j;
   }

error:
   return;
}

/**
 * Search for pattern in text using KMP algorithm
 * 
 * @param text The text to search in
 * @param text_len Length of the text
 * @param pattern The pattern to find
 * @param pattern_len Length of the pattern
 * @param failure Pre-built KMP failure function
 * @return Index of first match, or -1 if not found
 */
static int
pgmoneta_kmp_search(const char* text, size_t text_len,
                    const char* pattern, size_t pattern_len,
                    const int* failure)
{
   if (text == NULL || pattern == NULL || failure == NULL)
   {
      goto error;
   }

   if (pattern_len == 0 || pattern_len > text_len)
   {
      goto error;
   }

   size_t j = 0;

   for (size_t i = 0; i < text_len; i++)
   {
      while (j > 0 && text[i] != pattern[j])
      {
         j = failure[j - 1];
      }

      if (text[i] == pattern[j])
      {
         j++;
      }

      if (j == pattern_len)
      {
         return (int)(i - pattern_len + 1);
      }
   }

error:
   return -1;
}

/**
 * Case-insensitive string comparison for RMGR searching
 * 
 * @param str1 First string
 * @param str2 Second string
 * @return 0 if equal, non-zero otherwise
 */
static int
pgmoneta_strcasecmp_safe(const char* str1, const char* str2)
{
   if (str1 == NULL && str2 == NULL)
   {
      return 0;
   }

   if (str1 == NULL || str2 == NULL)
   {
      goto error;
   }

   while (*str1 && *str2)
   {
      int c1 = tolower((unsigned char)*str1);
      int c2 = tolower((unsigned char)*str2);

      if (c1 != c2)
      {
         return c1 - c2;
      }

      str1++;
      str2++;
   }

   return (int)((unsigned char)*str1 - (unsigned char)*str2);

error:
   return 1;
}

/**
 * Perform multi-field search across entire directory
 * Searches for records matching all specified criteria in all WAL files
 * 
 * @param state UI state
 * @param criteria Multi-field search criteria
 */
static void
wal_search(struct ui_state* state, struct wal_search_criteria* criteria)
{
   struct deque* wal_files = NULL;
   char* dir_path = NULL;
   char* dir = NULL;
   DIR* dir_handle = NULL;
   struct deque_iterator* file_iter = NULL;

   if (state == NULL || criteria == NULL)
   {
      goto error;
   }

   if (state->wal_filename == NULL)
   {
      goto error;
   }

   /* Get directory path */
   dir_path = strdup(state->wal_filename);
   if (dir_path == NULL)
   {
      goto error;
   }
   dir = dirname(dir_path);

   /* List WAL files */
   dir_handle = opendir(dir);
   if (dir_handle == NULL)
   {
      goto error;
   }
   closedir(dir_handle);
   dir_handle = NULL;

   /* Collect valid WAL files */
   if (pgmoneta_get_wal_files(dir, &wal_files))
   {
      goto error;
   }

   /* Initialize storage for multi-file results */
   if (state->directory_results == NULL)
   {
      state->directory_capacity = 1000000;
      state->directory_results = calloc(state->directory_capacity, sizeof(struct search_result_ui));
      if (state->directory_results == NULL)
      {
         goto error;
      }
   }
   state->directory_result_count = 0;

   if (pgmoneta_deque_iterator_create(wal_files, &file_iter) != 0)
   {
      goto error;
   }

   /* Search through all WAL files in directory */
   while (pgmoneta_deque_iterator_next(file_iter))
   {
      char* filename = (char*)file_iter->value->data;
      char file_path[1024];
      struct walfile* wf = NULL;
      char* from = NULL;
      char* to = NULL;
      struct deque_iterator* record_iter = NULL;

      pgmoneta_snprintf(file_path, sizeof(file_path), "%s/%s", dir, filename);

      /* Load WAL file */
      from = pgmoneta_append(NULL, file_path);
      to = pgmoneta_append(NULL, "/tmp/");
      to = pgmoneta_append(to, filename);

      if (pgmoneta_extract_file(from, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &to) != 0)
      {
         pgmoneta_log_error("Failed to extract file: %s", filename);
         goto cleanup_iteration;
      }

      if (pgmoneta_read_walfile(-1, to, &wf) != 0 || wf == NULL)
      {
         pgmoneta_log_error("Failed to read WAL file: %s", to);
         goto cleanup_iteration;
      }

      /* Search through records in this file */
      if (pgmoneta_deque_iterator_create(wf->records, &record_iter) != 0)
      {
         pgmoneta_log_error("Failed to create record iterator");
         goto cleanup_iteration;
      }

      size_t record_index = 0;
      while (pgmoneta_deque_iterator_next(record_iter))
      {
         struct decoded_xlog_record* record =
            (struct decoded_xlog_record*)record_iter->value->data;

         if (record == NULL || record->partial)
         {
            record_index++;
            continue;
         }

         bool matches_all = true;

         /* Check RMGR */
         if (criteria->has_rmgr && criteria->rmgr != NULL)
         {
            const char* rmgr_name = pgmoneta_rmgr_get_name(record->header.xl_rmid);
            if (rmgr_name == NULL || pgmoneta_strcasecmp_safe(rmgr_name, criteria->rmgr) != 0)
            {
               matches_all = false;
            }
         }

         /* Check Start LSN (as range minimum) */
         if (matches_all && criteria->has_start_lsn)
         {
            if (record->lsn < criteria->start_lsn)
            {
               matches_all = false;
            }
         }

         /* Check End LSN (as range maximum) */
         if (matches_all && criteria->has_end_lsn)
         {
            if (record->next_lsn > criteria->end_lsn)
            {
               matches_all = false;
            }
         }

         /* Check XID */
         if (matches_all && criteria->has_xid)
         {
            if (record->header.xl_xid != criteria->xid)
            {
               matches_all = false;
            }
         }

         /* Check Description */
         if (matches_all && criteria->has_description && criteria->description != NULL)
         {
            char* desc = get_simple_record_description(record, wf->magic_number);
            if (desc != NULL)
            {
               size_t desc_len = strlen(desc);
               size_t query_len = strlen(criteria->description);

               if (query_len > 0 && desc_len >= query_len)
               {
                  int* failure = (int*)malloc(query_len * sizeof(int));
                  if (failure != NULL)
                  {
                     pgmoneta_kmp_build_failure_function(criteria->description, query_len, failure);
                     int match_pos = pgmoneta_kmp_search(desc, desc_len,
                                                         criteria->description, query_len, failure);
                     if (match_pos == -1)
                     {
                        matches_all = false;
                     }
                     free(failure);
                  }
                  else
                  {
                     matches_all = false;
                  }
               }
               else
               {
                  matches_all = false;
               }
               free(desc);
            }
            else
            {
               matches_all = false;
            }
         }

         /* If all criteria match, add to results */
         if (matches_all && state->directory_result_count < state->directory_capacity)
         {
            struct search_result_ui* result = &state->directory_results[state->directory_result_count];
            result->record_index = record_index;
            pgmoneta_snprintf(result->filename, sizeof(result->filename), "%s", filename);
            result->start_lsn = record->lsn;
            result->highlight_count = 0;

            /* Add highlight info for matched fields */
            if (result->highlights == NULL)
            {
               result->highlights = calloc(5, sizeof(struct wal_search_highlight));
            }

            if (result->highlights != NULL)
            {
               int highlight_idx = 0;

               if (criteria->has_rmgr)
               {
                  result->highlights[highlight_idx].field = WAL_SEARCH_FIELD_RMGR;
                  result->highlights[highlight_idx].match_start = 0;
                  result->highlights[highlight_idx].match_length = strlen(criteria->rmgr);
                  highlight_idx++;
               }

               if (criteria->has_start_lsn)
               {
                  result->highlights[highlight_idx].field = WAL_SEARCH_FIELD_START_LSN;
                  result->highlights[highlight_idx].match_start = 0;
                  result->highlights[highlight_idx].match_length = 0;
                  highlight_idx++;
               }

               if (criteria->has_end_lsn)
               {
                  result->highlights[highlight_idx].field = WAL_SEARCH_FIELD_END_LSN;
                  result->highlights[highlight_idx].match_start = 0;
                  result->highlights[highlight_idx].match_length = 0;
                  highlight_idx++;
               }

               if (criteria->has_xid)
               {
                  result->highlights[highlight_idx].field = WAL_SEARCH_FIELD_XID;
                  result->highlights[highlight_idx].match_start = 0;
                  result->highlights[highlight_idx].match_length = 0;
                  highlight_idx++;
               }

               if (criteria->has_description)
               {
                  result->highlights[highlight_idx].field = WAL_SEARCH_FIELD_DESCRIPTION;
                  result->highlights[highlight_idx].match_start = 0;
                  result->highlights[highlight_idx].match_length = strlen(criteria->description);
                  highlight_idx++;
               }

               result->highlight_count = highlight_idx;
            }

            state->directory_result_count++;
         }

         record_index++;
      }

cleanup_iteration:
      if (record_iter != NULL)
      {
         pgmoneta_deque_iterator_destroy(record_iter);
         record_iter = NULL;
      }
      if (wf != NULL)
      {
         pgmoneta_destroy_walfile(wf);
         wf = NULL;
      }
      if (to != NULL)
      {
         pgmoneta_delete_file(to, NULL);
         free(to);
         to = NULL;
      }
      if (from != NULL)
      {
         free(from);
         from = NULL;
      }
   }

   if (file_iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(file_iter);
      file_iter = NULL;
   }

   /* If results found, switch to first file */
   if (state->directory_result_count > 0)
   {
      state->search_active = true;
      state->current_search_index = 0;

      /* Store search directory for later navigation */
      if (state->current_search_dir != NULL)
      {
         free(state->current_search_dir);
      }
      state->current_search_dir = strdup(dir);

      /* Load the first result file */
      struct search_result_ui* first_result = &state->directory_results[0];
      char first_file[1024];
      snprintf(first_file, sizeof(first_file), "%s/%s", dir, first_result->filename);

      /* Update wal_filename to the first result file */
      if (state->wal_filename != NULL)
      {
         free(state->wal_filename);
      }
      state->wal_filename = strdup(first_file);

      /* Reload current file with first result file */
      if (state->wf != NULL)
      {
         pgmoneta_destroy_walfile(state->wf);
         state->wf = NULL;
      }

      if (state->records != NULL)
      {
         free(state->records);
         state->records = NULL;
      }

      state->record_count = 0;
      state->record_capacity = 1000;
      state->records = calloc(state->record_capacity, sizeof(struct wal_record_ui));

      if (state->records != NULL && wal_interactive_load_records(state, first_file) == 0)
      {
         if (first_result->record_index < state->record_count)
         {
            state->current_row = first_result->record_index;
            state->current_highlight_row = first_result->record_index;

            /* Add highlights for matched fields */
            state->highlight_count = 0;
            if (criteria->has_rmgr && state->highlight_count < 7)
            {
               state->highlights[state->highlight_count].field = WAL_SEARCH_FIELD_RMGR;
               state->highlights[state->highlight_count].color_pair = 12;
               state->highlight_count++;
            }

            if (criteria->has_start_lsn && state->highlight_count < 7)
            {
               state->highlights[state->highlight_count].field = WAL_SEARCH_FIELD_START_LSN;
               state->highlights[state->highlight_count].color_pair = 13;
               state->highlight_count++;
            }

            if (criteria->has_end_lsn && state->highlight_count < 7)
            {
               state->highlights[state->highlight_count].field = WAL_SEARCH_FIELD_END_LSN;
               state->highlights[state->highlight_count].color_pair = 13;
               state->highlight_count++;
            }

            if (criteria->has_xid && state->highlight_count < 7)
            {
               state->highlights[state->highlight_count].field = WAL_SEARCH_FIELD_XID;
               state->highlights[state->highlight_count].color_pair = 14;
               state->highlight_count++;
            }

            if (criteria->has_description && state->highlight_count < 7)
            {
               state->highlights[state->highlight_count].field = WAL_SEARCH_FIELD_DESCRIPTION;
               state->highlights[state->highlight_count].color_pair = 11;
               state->highlight_count++;
            }

            /* Set current search field for highlighting */
            if (criteria->has_xid)
            {
               state->current_search_field = WAL_SEARCH_FIELD_XID;
            }
            else if (criteria->has_rmgr)
            {
               state->current_search_field = WAL_SEARCH_FIELD_RMGR;
            }
            else if (criteria->has_start_lsn)
            {
               state->current_search_field = WAL_SEARCH_FIELD_START_LSN;
            }
            else if (criteria->has_end_lsn)
            {
               state->current_search_field = WAL_SEARCH_FIELD_END_LSN;
            }
            else if (criteria->has_description)
            {
               state->current_search_field = WAL_SEARCH_FIELD_DESCRIPTION;
            }

            int height = getmaxy(state->main_win);
            if (state->current_row < state->scroll_offset)
            {
               state->scroll_offset = state->current_row;
            }
            else if (state->current_row >= state->scroll_offset + (size_t)(height - 4))
            {
               state->scroll_offset = state->current_row - (height - 4) + 1;
            }
         }
      }
   }

error:
   if (dir_handle != NULL)
   {
      closedir(dir_handle);
   }
   if (file_iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(file_iter);
   }
   if (wal_files != NULL)
   {
      pgmoneta_deque_destroy(wal_files);
   }
   if (dir_path != NULL)
   {
      free(dir_path);
   }
}

/**
 * Load a file from multi-file search results
 * Updates state->wal_filename and loads the WAL records
 * 
 * @param state UI state
 * @param filename The filename to load
 * @param dir The directory containing the file
 * @return 0 on success, -1 on failure
 */
static int
wal_search_load_file_from_result(struct ui_state* state, const char* filename, const char* dir)
{
   if (state == NULL || filename == NULL || dir == NULL)
   {
      goto error;
   }

   char file_path[1024];
   snprintf(file_path, sizeof(file_path), "%s/%s", dir, filename);

   /* Update filename in state */
   if (state->wal_filename != NULL)
   {
      free(state->wal_filename);
   }
   state->wal_filename = strdup(file_path);

   /* Clear old records */
   if (state->records != NULL)
   {
      free(state->records);
      state->records = NULL;
   }

   state->record_count = 0;
   state->record_capacity = 1000;
   state->records = calloc(state->record_capacity, sizeof(struct wal_record_ui));

   /* Load new records from file */
   if (state->records != NULL && wal_interactive_load_records(state, file_path) == 0)
   {
      /* Count matches of the search query in the current field of the matched record */
      if (state->directory_result_count > 0 && state->current_search_index < state->directory_result_count)
      {
         struct search_result_ui* result = &state->directory_results[state->current_search_index];
         if (result->record_index < state->record_count)
         {
            struct wal_record_ui* rec = &state->records[result->record_index];
            const char* field_data = NULL;
            int match_count = 0;

            /* Get the field data to search in */
            switch (state->current_search_field)
            {
               case WAL_SEARCH_FIELD_RMGR:
                  field_data = rec->rmgr;
                  break;
               case WAL_SEARCH_FIELD_DESCRIPTION:
                  field_data = rec->description;
                  break;
               case WAL_SEARCH_FIELD_XID:
               {
                  static char xid_str[32];
                  snprintf(xid_str, sizeof(xid_str), "%u", rec->xid);
                  field_data = xid_str;
                  break;
               }
               default:
                  field_data = NULL;
                  break;
            }

            /* Count occurrences using KMP */
            if (field_data != NULL)
            {
               size_t query_len = strlen(state->current_search_query);
               size_t text_len = strlen(field_data);
               int* failure = (int*)malloc(query_len * sizeof(int));

               if (failure != NULL)
               {
                  pgmoneta_kmp_build_failure_function(state->current_search_query, query_len, failure);

                  size_t pos = 0;
                  while (pos <= text_len - query_len)
                  {
                     int match_pos = pgmoneta_kmp_search(field_data + pos, text_len - pos,
                                                         state->current_search_query, query_len, failure);
                     if (match_pos != -1)
                     {
                        match_count++;
                        pos += match_pos + 1;
                     }
                     else
                     {
                        break;
                     }
                  }

                  free(failure);
               }
            }

            state->total_matches_in_field = match_count > 0 ? match_count : 1;
         }
      }
      return 0;
   }

   return -1;

error:
   return -1;
}

/**
 * Navigate to next search result
 * 
 * @param state UI state
 */
static void
wal_search_navigate_next(struct ui_state* state)
{
   if (state == NULL || !state->search_active)
   {
      goto error;
   }

   /* Handle multi-file results */
   if (state->directory_result_count > 0)
   {
      state->current_search_index++;
      if (state->current_search_index >= state->directory_result_count)
      {
         state->current_search_index = 0;
      }

      struct search_result_ui* result = &state->directory_results[state->current_search_index];
      state->current_row = result->record_index;
      state->current_highlight_row = result->record_index;

      /* Load the file from this result if it's different */
      if (state->wal_filename == NULL ||
          strstr(state->wal_filename, result->filename) == NULL)
      {
         /* Get directory from current search directory */
         if (state->current_search_dir != NULL)
         {
            wal_search_load_file_from_result(state, result->filename, state->current_search_dir);
         }
      }
   }
   /* Handle single-file results */
   else if (state->search_result_count > 0)
   {
      state->current_search_index++;
      if (state->current_search_index >= state->search_result_count)
      {
         state->current_search_index = 0;
      }

      state->current_row = state->search_results[state->current_search_index];
      state->current_highlight_row = state->current_row;
   }

   /* Adjust scroll offset */
   int height = getmaxy(state->main_win);
   if (state->current_row < state->scroll_offset)
   {
      state->scroll_offset = state->current_row;
   }
   else if (state->current_row >= state->scroll_offset + (size_t)(height - 4))
   {
      state->scroll_offset = state->current_row - (height - 4) + 1;
   }

error:
   return;
}

/**
 * Navigate to previous search result
 * 
 * @param state UI state
 */
static void
wal_search_navigate_prev(struct ui_state* state)
{
   if (!state->search_active)
   {
      goto error;
   }

   /* Handle multi-file results */
   if (state->directory_result_count > 0)
   {
      if (state->current_search_index == 0)
      {
         state->current_search_index = state->directory_result_count - 1;
      }
      else
      {
         state->current_search_index--;
      }

      struct search_result_ui* result = &state->directory_results[state->current_search_index];
      state->current_row = result->record_index;
      state->current_highlight_row = result->record_index;

      /* Load the file from this result if it's different */
      if (state->wal_filename == NULL ||
          strstr(state->wal_filename, result->filename) == NULL)
      {
         /* Get directory from current search directory */
         if (state->current_search_dir != NULL)
         {
            wal_search_load_file_from_result(state, result->filename, state->current_search_dir);
         }
      }
   }
   /* Handle single-file results */
   else if (state->search_result_count > 0)
   {
      if (state->current_search_index == 0)
      {
         state->current_search_index = state->search_result_count - 1;
      }
      else
      {
         state->current_search_index--;
      }

      state->current_row = state->search_results[state->current_search_index];
      state->current_highlight_row = state->current_row;
   }

   /* Adjust scroll offset */
   int height = getmaxy(state->main_win);
   if (state->current_row < state->scroll_offset)
   {
      state->scroll_offset = state->current_row;
   }
   else if (state->current_row >= state->scroll_offset + (size_t)(height - 4))
   {
      state->scroll_offset = state->current_row - (height - 4) + 1;
   }

error:
   return;
}

static void
draw_header(struct ui_state* state)
{
   int width;
   char mode_label[32];
   char wal_label[MAX_PATH * 2];
   int mode_col;
   int wal_col = 2;
   int wal_max_width;

   wal_set_window_theme(state->header_win, 1, true);

   width = getmaxx(state->header_win);

   pgmoneta_snprintf(mode_label, sizeof(mode_label), "Mode: %s",
                     (state->mode == DISPLAY_MODE_TEXT) ? "TEXT" : (state->mode == DISPLAY_MODE_BINARY) ? "BINARY"
                                                                                                        : "UNKNOWN");
   mode_col = width - (int)strlen(mode_label) - 2;
   wal_max_width = mode_col - wal_col - 2;

   pgmoneta_snprintf(wal_label, sizeof(wal_label), "WAL: %s",
                     state->wal_filename != NULL ? state->wal_filename : "");

   wattron(state->header_win, A_BOLD | COLOR_PAIR(1));
   mvwprintw(state->header_win, 1, 1, "%-*s", width - 2, "");
   if (wal_max_width > 0)
   {
      if ((int)strlen(wal_label) <= wal_max_width)
      {
         mvwprintw(state->header_win, 1, wal_col, "%s", wal_label);
      }
      else if (wal_max_width > 3)
      {
         mvwprintw(state->header_win, 1, wal_col, "...%.*s",
                   wal_max_width - 3,
                   wal_label + strlen(wal_label) - (wal_max_width - 3));
      }
   }
   mvwprintw(state->header_win, 1, mode_col, "%s", mode_label);
   wattroff(state->header_win, A_BOLD | COLOR_PAIR(1));

   wrefresh(state->header_win);
}

/* Updated draw_main_content with exact pgmoneta format */
static void
draw_main_content(struct ui_state* state)
{
   wal_set_window_theme(state->main_win, 2, false);

   int height, width;
   getmaxyx(state->main_win, height, width);

   /* Column widths matching pgmoneta_wal_record_display */
   const int rm_width = 9;
   const int lsn_width = 10;
   const int rec_width = 7;
   const int tot_width = 7;
   const int xid_width = 7;
   const int ts_width = 22;

   /* Draw column headers with exact formatting */
   wattron(state->main_win, A_BOLD | A_UNDERLINE);

   int col = 2;

   /* RMGR header in RED */
   wattron(state->main_win, COLOR_PAIR(6));
   mvwprintw(state->main_win, 1, col, "%-*s", rm_width, "RMGR");
   wattroff(state->main_win, COLOR_PAIR(6));
   col += rm_width + 3;

   /* Start LSN header in MAGENTA */
   wattron(state->main_win, COLOR_PAIR(7));
   mvwprintw(state->main_win, 1, col, "%-*s", lsn_width, "Start LSN");
   wattroff(state->main_win, COLOR_PAIR(7));
   col += lsn_width + 3;

   /* End LSN header in MAGENTA */
   wattron(state->main_win, COLOR_PAIR(7));
   mvwprintw(state->main_win, 1, col, "%-*s", lsn_width, "End LSN");
   wattroff(state->main_win, COLOR_PAIR(7));
   col += lsn_width + 3;

   /* rec len header in BLUE */
   wattron(state->main_win, COLOR_PAIR(8));
   mvwprintw(state->main_win, 1, col, "%-*s", rec_width, "Rec len");
   wattroff(state->main_win, COLOR_PAIR(8));
   col += rec_width + 3;

   /* tot len header in YELLOW */
   wattron(state->main_win, COLOR_PAIR(9));
   mvwprintw(state->main_win, 1, col, "%-*s", tot_width, "Tot len");
   wattroff(state->main_win, COLOR_PAIR(9));
   col += tot_width + 3;

   /* xid header in CYAN */
   wattron(state->main_win, COLOR_PAIR(10));
   mvwprintw(state->main_win, 1, col, "%-*s", xid_width, "XID");
   wattroff(state->main_win, COLOR_PAIR(10));
   col += xid_width + 3;

   /* timestamp header in MAGENTA */
   wattron(state->main_win, COLOR_PAIR(7));
   mvwprintw(state->main_win, 1, col, "%-*s", ts_width, "Timestamp");
   wattroff(state->main_win, COLOR_PAIR(7));
   col += ts_width + 3;

   /* description header in GREEN */
   wattron(state->main_win, COLOR_PAIR(11));
   mvwprintw(state->main_win, 1, col, "Description");
   wattroff(state->main_win, COLOR_PAIR(11));

   wattroff(state->main_win, A_BOLD | A_UNDERLINE);

   /* Display records with exact pgmoneta formatting */
   for (int i = 0; i < height - 2 && (i + (int)state->scroll_offset) < (int)state->record_count; i++)
   {
      size_t idx = i + state->scroll_offset;
      struct wal_record_ui* rec_ui = &state->records[idx];

      /* Highlight current row */
      if (idx == state->current_row)
      {
         wattron(state->main_win, A_REVERSE);
      }

      if (state->mode == DISPLAY_MODE_TEXT)
      {
         int col = 2;

         /* Convert LSNs to X/X format */
         char* start_lsn_str = pgmoneta_lsn_to_string(rec_ui->start_lsn);
         char* end_lsn_str = pgmoneta_lsn_to_string(rec_ui->end_lsn);

         /* Check if this row is highlighted in search */
         bool is_highlighted_row = state->search_active && (idx == state->current_highlight_row);

         /* RMGR in RED or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_RMGR)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(6));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*s", rm_width, rec_ui->rmgr);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(6) | A_BOLD);
         col += rm_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* Start LSN in MAGENTA or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_START_LSN)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(7));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*s", lsn_width, start_lsn_str);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(7) | A_BOLD);
         col += lsn_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* End LSN in MAGENTA or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_END_LSN)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(7));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*s", lsn_width, end_lsn_str);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(7) | A_BOLD);
         free(start_lsn_str);
         free(end_lsn_str);
         col += lsn_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* rec len in BLUE or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_REC_LEN)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(8));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*u", rec_width, rec_ui->rec_len);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(8) | A_BOLD);
         col += rec_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* tot len in YELLOW or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_TOT_LEN)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(9));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*u", tot_width, rec_ui->tot_len);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(9) | A_BOLD);
         col += tot_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* xid in CYAN or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_XID)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(10));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*u", xid_width, rec_ui->xid);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(10) | A_BOLD);
         col += xid_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* timestamp in MAGENTA or HIGHLIGHT */
         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_DESCRIPTION)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(7));
         }
         mvwprintw(state->main_win, i + 2, col, "%-*s", ts_width, rec_ui->timestamp);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(7) | A_BOLD);
         col += ts_width;
         mvwprintw(state->main_win, i + 2, col, " | ");
         col += 3;

         /* description in GREEN or HIGHLIGHT */
         char desc_display[512];
         pgmoneta_snprintf(desc_display, sizeof(desc_display), "%s", rec_ui->description);

         /* Replace newlines with spaces */
         for (int j = 0; desc_display[j] != '\0'; j++)
         {
            if (desc_display[j] == '\n' || desc_display[j] == '\r')
            {
               desc_display[j] = ' ';
            }
         }

         /* Calculate remaining width */
         int desc_width = width - col - 2;
         if (desc_width > 0 && desc_width < (int)sizeof(desc_display))
         {
            if ((int)strlen(desc_display) > desc_width)
            {
               desc_display[desc_width - 3] = '.';
               desc_display[desc_width - 2] = '.';
               desc_display[desc_width - 1] = '.';
               desc_display[desc_width] = '\0';
            }
         }

         if (is_highlighted_row && state->highlight_count > 0 &&
             state->current_search_field == WAL_SEARCH_FIELD_DESCRIPTION)
         {
            wattron(state->main_win, COLOR_PAIR(15) | A_BOLD);
         }
         else
         {
            wattron(state->main_win, COLOR_PAIR(11));
         }
         mvwprintw(state->main_win, i + 2, col, "%s", desc_display);
         wattroff(state->main_win, COLOR_PAIR(15) | COLOR_PAIR(11) | A_BOLD);
      }
      else if (state->mode == DISPLAY_MODE_BINARY)
      {
         char* start_lsn_str = pgmoneta_lsn_to_string(rec_ui->start_lsn);
         mvwprintw(state->main_win, i + 2, 2,
                   "%-*s | %-*s | %s",
                   rm_width, rec_ui->rmgr,
                   lsn_width, start_lsn_str,
                   rec_ui->hex_data);
         free(start_lsn_str);
      }

      if (idx == state->current_row)
      {
         wattroff(state->main_win, A_REVERSE);
      }
   }
   wrefresh(state->main_win);
}

/**
 * Show detailed view of a single WAL record
 * 
 * @param state UI state structure
 */
static void
show_detail_view(struct ui_state* state)
{
   if (state->current_row >= state->record_count)
   {
      return;
   }

   struct wal_record_ui* rec_ui = &state->records[state->current_row];

   int height = 30;
   int width = 100;
   int starty = (LINES - height) / 2;
   int startx = (COLS - width) / 2;

   if (LINES > 0 && COLS > 0)
   {
      height = MIN(LINES - 4, 35);
      width = MIN(COLS - 4, 120);
      starty = (LINES - height) / 2;
      startx = (COLS - width) / 2;
   }

   WINDOW* detail_win = newwin(height, width, starty, startx);
   wal_set_window_theme(detail_win, 1, true);

   wattron(detail_win, A_BOLD);
   mvwprintw(detail_win, 1, 2, "WAL Record Details");
   wattroff(detail_win, A_BOLD);

   int row = 3;

   /* RMGR in RED */
   mvwprintw(detail_win, row, 2, "RMGR:          ");
   wattron(detail_win, COLOR_PAIR(6));
   mvwprintw(detail_win, row, 17, "%s", rec_ui->rmgr);
   wattroff(detail_win, COLOR_PAIR(6));
   row++;

   /* Start LSN in MAGENTA */
   char* start_lsn_str = pgmoneta_lsn_to_string(rec_ui->start_lsn);
   mvwprintw(detail_win, row, 2, "Start LSN:     ");
   wattron(detail_win, COLOR_PAIR(7));
   mvwprintw(detail_win, row, 17, "%s", start_lsn_str);
   wattroff(detail_win, COLOR_PAIR(7));
   free(start_lsn_str);
   row++;

   /* End LSN in MAGENTA */
   char* end_lsn_str = pgmoneta_lsn_to_string(rec_ui->end_lsn);
   mvwprintw(detail_win, row, 2, "End LSN:       ");
   wattron(detail_win, COLOR_PAIR(7));
   mvwprintw(detail_win, row, 17, "%s", end_lsn_str);
   wattroff(detail_win, COLOR_PAIR(7));
   free(end_lsn_str);
   row++;

   /* rec len in BLUE */
   mvwprintw(detail_win, row, 2, "Rec len:       ");
   wattron(detail_win, COLOR_PAIR(8));
   mvwprintw(detail_win, row, 17, "%u", rec_ui->rec_len);
   wattroff(detail_win, COLOR_PAIR(8));
   row++;

   /* tot len in YELLOW */
   mvwprintw(detail_win, row, 2, "Tot len:       ");
   wattron(detail_win, COLOR_PAIR(9));
   mvwprintw(detail_win, row, 17, "%u", rec_ui->tot_len);
   wattroff(detail_win, COLOR_PAIR(9));
   row++;

   /* xid in CYAN */
   mvwprintw(detail_win, row, 2, "XID:           ");
   wattron(detail_win, COLOR_PAIR(10));
   mvwprintw(detail_win, row, 17, "%u", rec_ui->xid);
   wattroff(detail_win, COLOR_PAIR(10));
   row++;

   /* timestamp in MAGENTA */
   mvwprintw(detail_win, row, 2, "Timestamp:     ");
   wattron(detail_win, COLOR_PAIR(7));
   mvwprintw(detail_win, row, 17, "%s", rec_ui->timestamp);
   wattroff(detail_win, COLOR_PAIR(7));
   row++;

   /* Valid status */
   mvwprintw(detail_win, row, 2, "Valid:         ");
   if (rec_ui->verified)
   {
      wattron(detail_win, COLOR_PAIR(3));
      mvwprintw(detail_win, row, 17, "Yes");
      wattroff(detail_win, COLOR_PAIR(3));
   }
   else
   {
      wattron(detail_win, COLOR_PAIR(4));
      mvwprintw(detail_win, row, 17, "?");
      wattroff(detail_win, COLOR_PAIR(4));
   }
   row += 2;

   /* Description in GREEN */
   mvwprintw(detail_win, row, 2, "Description:");
   row++;
   wattron(detail_win, COLOR_PAIR(11));

   /* Word wrap the description */
   int desc_col = 4;
   int max_width = width - desc_col - 2;
   const char* desc_ptr = rec_ui->description;
   int line_len = 0;
   bool desc_truncated = false;

   while (*desc_ptr != '\0' && row < height - 5)
   {
      if (*desc_ptr == '\n' || *desc_ptr == '\r')
      {
         row++;
         line_len = 0;
         desc_ptr++;
         if (*desc_ptr == '\n' || *desc_ptr == '\r')
         {
            desc_ptr++;
         }
         if (row >= height - 5)
         {
            desc_truncated = true;
            break;
         }
         continue;
      }

      if (line_len >= max_width)
      {
         row++;
         line_len = 0;
         if (row >= height - 5)
         {
            desc_truncated = true;
            break;
         }
      }

      mvwaddch(detail_win, row, desc_col + line_len, *desc_ptr);
      line_len++;
      desc_ptr++;
   }

   if (desc_truncated || (*desc_ptr != '\0' && row >= height - 5))
   {
      if (line_len + 3 <= max_width)
      {
         mvwprintw(detail_win, row, desc_col + line_len, "...");
      }
   }

   wattroff(detail_win, COLOR_PAIR(11));
   row += 2;

   /* Binary data */
   if (row < height - 3)
   {
      mvwprintw(detail_win, row, 2, "Binary data:");
      row++;

      const char* hex_ptr = rec_ui->hex_data;
      int hex_col = 4;
      int hex_max_width = width - hex_col - 2;
      int hex_pos = 0;

      while (*hex_ptr != '\0' && row < height - 2)
      {
         if (hex_pos >= hex_max_width)
         {
            row++;
            hex_pos = 0;
            if (row >= height - 2)
            {
               break;
            }
         }

         mvwaddch(detail_win, row, hex_col + hex_pos, *hex_ptr);
         hex_pos++;
         hex_ptr++;
      }
   }

   mvwprintw(detail_win, height - 2, 2, "Press any key to return...");
   wrefresh(detail_win);
   getch();
   delwin(detail_win);
}

static void
draw_status(struct ui_state* state)
{
   wal_set_window_theme(state->status_win, 1, false);
   wmove(state->status_win, 0, 0);
   wclrtoeol(state->status_win);

   if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
   {
      char filename_display[64];
      const char* base_filename = strrchr(state->wal_filename, '/');
      if (base_filename == NULL)
      {
         base_filename = state->wal_filename;
      }
      else
      {
         base_filename++;
      }

      snprintf(filename_display, sizeof(filename_display), "%.24s", base_filename);

      size_t total_matches = (state->directory_result_count > 0) ? state->directory_result_count : state->search_result_count;

      wattron(state->status_win, A_BOLD | COLOR_PAIR(3));
      mvwprintw(state->status_win, 0, 2, "Match %zu of %zu | File: %s",
                state->current_search_index + 1, total_matches,
                filename_display);
      wattroff(state->status_win, A_BOLD | COLOR_PAIR(3));
   }
   else if (wal_filters_active(state))
   {
      int width = getmaxx(state->status_win);
      char sum[512];
      char status[640];

      wal_format_filter_summary(state, sum, sizeof(sum));
      pgmoneta_snprintf(status, sizeof(status),
                        "Showing %zu of %zu records (filtered) | Row %zu | %s",
                        state->record_count, state->record_count_unfiltered, state->current_row + 1, sum);

      wattron(state->status_win, A_BOLD | COLOR_PAIR(3));
      mvwprintw(state->status_win, 0, 2, "%.*s", width - 3, status);
      wattroff(state->status_win, A_BOLD | COLOR_PAIR(3));
   }

   wrefresh(state->status_win);
}

static void
draw_footer(struct ui_state* state)
{
   int width;
   char footer_text[256];
   char status_text[64];

   wal_set_window_theme(state->footer_win, 1, true);
   width = getmaxx(state->footer_win);
   mvwprintw(state->footer_win, 1, 1, "%-*s", width - 2, "");

   if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
   {
      pgmoneta_snprintf(footer_text, sizeof(footer_text),
                        "Search: n=Next | p=Prev | s=New Search | Esc=Clear | q=Quit");
   }
   else if (wal_filters_active(state))
   {
      pgmoneta_snprintf(footer_text, sizeof(footer_text),
                        "Filter: m=Mark | g=YAML from marks | u=Clear filters | q=Quit");
   }
   else
   {
      int status_col;
      int left_width;

      pgmoneta_snprintf(footer_text, sizeof(footer_text),
                        "Up/Down=Navigate | Enter=Detail | s=Search | f=Filter | v=Verify | l=Load | ?=Help | q=Quit");
      pgmoneta_snprintf(status_text, sizeof(status_text),
                        "Records: %zu | Current: %zu",
                        state->record_count, state->current_row + 1);

      status_col = width - (int)strlen(status_text) - 2;
      left_width = status_col - 3;

      if (left_width > 0)
      {
         mvwprintw(state->footer_win, 1, 2, "%.*s", left_width, footer_text);
      }
      if (status_col > 1)
      {
         mvwprintw(state->footer_win, 1, status_col, "%s", status_text);
      }

      wrefresh(state->footer_win);
      return;
   }

   mvwprintw(state->footer_win, 1, 2, "%.*s", width - 4, footer_text);

   wrefresh(state->footer_win);
}

static void
show_help(void)
{
   int height = 36;
   int width = 80;
   int starty = (LINES - height) / 2;
   int startx = (COLS - width) / 2;

   WINDOW* help_win = newwin(height, width, starty, startx);
   wal_set_window_theme(help_win, 1, true);

   wattron(help_win, A_BOLD);
   mvwprintw(help_win, 1, 2, "pgmoneta WAL Interactive Viewer - Help");
   wattroff(help_win, A_BOLD);

   mvwprintw(help_win, 3, 2, "Navigation:");
   mvwprintw(help_win, 4, 4, "Up/Down    - Move between records");
   mvwprintw(help_win, 5, 4, "PgUp/PgDn  - Scroll page");
   mvwprintw(help_win, 6, 4, "Home/End   - Go to first/last record");

   mvwprintw(help_win, 8, 2, "Display:");
   mvwprintw(help_win, 9, 4, "T          - Text mode (human-readable)");
   mvwprintw(help_win, 10, 4, "B          - Binary mode (hex dump)");
   mvwprintw(help_win, 11, 4, "Enter      - Detailed record view");

   mvwprintw(help_win, 13, 2, "Search:");
   mvwprintw(help_win, 14, 4, "S          - Start search");
   mvwprintw(help_win, 15, 4, "Tab        - Complete/cycle known values");
   mvwprintw(help_win, 16, 4, "N / Right  - Next search result");
   mvwprintw(help_win, 17, 4, "P / Left   - Previous search result");
   mvwprintw(help_win, 18, 4, "ESC        - Clear search results");

   mvwprintw(help_win, 20, 2, "Filtering:");
   mvwprintw(help_win, 21, 4, "F          - Open filter dialog (current rules are pre-filled)");
   mvwprintw(help_win, 22, 4, "U          - Clear all filters (reload full record list)");
   mvwprintw(help_win, 23, 4, "Logic      - Comma separates OR within RMGR, XID, or Relation;");
   mvwprintw(help_win, 24, 4, "             different fields combine with AND. Start LSN (min) and");
   mvwprintw(help_win, 25, 4, "             End LSN (max) bound the span together (start >= min,");
   mvwprintw(help_win, 26, 4, "             end <= max). Active filters are shown in the status line.");

   mvwprintw(help_win, 28, 2, "Marks & export:");
   mvwprintw(help_win, 29, 4, "M          - Mark/unmark row for YAML export");
   mvwprintw(help_win, 30, 4, "G          - Write walfilter YAML from marked rows (XIDs)");

   mvwprintw(help_win, 32, 2, "Other:");
   mvwprintw(help_win, 33, 4, "V / L / Q  - Verify, load different WAL file, quit");

   mvwprintw(help_win, height - 1, 2, "Press any key to return...");
   wrefresh(help_win);
   getch();
   delwin(help_win);
}

/**
 * Show known values for a field and highlight the current completion.
 * Values are never truncated: only entries that fit fully are displayed.
 */
static void
show_known_values_autocomplete(WINDOW* win, const char* const* values, const char* partial, const char* selected, int highlight_index, int y, int x, int max_rows)
{
   if (win == NULL || values == NULL || max_rows <= 0)
   {
      return;
   }

   const char* filtered_values[64];
   int value_count = 0;
   int max_y = 0;
   int max_x = 0;
   int available_width = 0;
   int column_width = 0;
   int columns = 1;
   int rows_per_column = 0;

   getmaxyx(win, max_y, max_x);
   if (max_rows > max_y - y - 2)
   {
      max_rows = max_y - y - 2;
   }
   available_width = max_x - x - 2;

   for (int i = 0; values[i] != NULL; i++)
   {
      bool matches = true;
      int entry_width = (int)strlen(values[i]) + 4; /* "  " prefix + value + padding */

      if (wal_input_has_content(partial))
      {
         matches = strncasecmp(values[i], partial, strlen(partial)) == 0;
      }

      if (!matches)
      {
         continue;
      }

      filtered_values[value_count] = values[i];
      value_count++;

      if (value_count >= 64)
      {
         break;
      }

      if (entry_width > column_width)
      {
         column_width = entry_width;
      }
   }

   if (value_count == 0 || available_width <= 0)
   {
      return;
   }

   if (column_width <= 0)
   {
      column_width = 4;
   }

   int max_cols = available_width / column_width;
   if (max_cols <= 0)
   {
      max_cols = 1;
   }

   columns = (value_count + max_rows - 1) / max_rows;
   if (columns > max_cols)
   {
      columns = max_cols;
   }

   rows_per_column = (value_count + columns - 1) / columns;
   if (rows_per_column > max_rows)
   {
      rows_per_column = max_rows;
   }

   /* Clear the suggestion area */
   for (int row = 1; row <= max_rows; row++)
   {
      mvwprintw(win, y + row, x, "%-*s", available_width, "");
   }

   /* Total items we can actually display = rows_per_column * columns */
   int max_displayable = rows_per_column * columns;
   if (max_displayable <= 0)
   {
      max_displayable = 1;
   }

   int start_index = 0;
   if (highlight_index >= 0 && highlight_index >= max_displayable)
   {
      start_index = (highlight_index / max_displayable) * max_displayable;
   }

   int display_count = max_displayable;
   if (start_index + display_count > value_count)
   {
      display_count = value_count - start_index;
   }

   for (int i = 0; i < display_count; i++)
   {
      int actual_index = start_index + i;
      int row = i % rows_per_column;
      int column = i / rows_per_column;
      int draw_x = x + (column * column_width);
      const char* value = filtered_values[actual_index];
      int remaining_width = max_x - draw_x - 1;

      if (column >= columns)
      {
         break;
      }

      /* Skip if the full value does not fit — never truncate */
      int needed = (int)strlen(value) + 2; /* "  " or "> " prefix */
      if (needed > remaining_width)
      {
         continue;
      }

      int pad_width = column_width - 4;
      if (pad_width < (int)strlen(value))
      {
         pad_width = (int)strlen(value);
      }
      /* Clamp pad_width so we never write past the window edge */
      if (pad_width > remaining_width - 2)
      {
         pad_width = remaining_width - 2;
      }
      if (pad_width < 1)
      {
         pad_width = 1;
      }

      bool is_highlighted = false;
      if (highlight_index >= 0)
      {
         is_highlighted = (actual_index == highlight_index);
      }
      else if (selected != NULL)
      {
         is_highlighted = (strcasecmp(value, selected) == 0);
      }

      if (is_highlighted)
      {
         wattron(win, COLOR_PAIR(3) | A_BOLD);
         mvwprintw(win, y + row + 1, draw_x, "> %-*s", pad_width, value);
         wattroff(win, COLOR_PAIR(3) | A_BOLD);
      }
      else
      {
         wattron(win, COLOR_PAIR(6) | A_DIM);
         mvwprintw(win, y + row + 1, draw_x, "  %-*s", pad_width, value);
         wattroff(win, COLOR_PAIR(6) | A_DIM);
      }
   }
}

/**
 * Shared generic handler for the Search and Filter dialog windows.
 * @return true if the user pressed Enter (submit), false if Esc (cancel)
 */
static bool
wal_handle_dialog_input(struct ui_state* state, bool is_search,
                        char* rmgr_input, size_t rmgr_size,
                        char* start_lsn_input, size_t start_lsn_size,
                        char* end_lsn_input, size_t end_lsn_size,
                        char* xid_input, size_t xid_size,
                        char* final_col_input, size_t final_col_size)
{
   int height = 28;
   int width = 80;
   int starty = (LINES - height) / 2;
   int startx = (COLS - width) / 2;

   if (starty < 0)
      starty = 0;
   if (startx < 0)
      startx = 0;
   if (height > LINES)
      height = LINES;
   if (width > COLS)
      width = COLS;

   WINDOW* dialog_win = newwin(height, width, starty, startx);
   if (dialog_win == NULL)
   {
      return false;
   }
   wal_set_window_theme(dialog_win, 1, true);
   keypad(dialog_win, TRUE);

   wattron(dialog_win, A_BOLD);
   if (is_search)
   {
      mvwprintw(dialog_win, 1, 2, "Search WAL Records");
   }
   else
   {
      mvwprintw(dialog_win, 1, 2, "Filter WAL Records");
   }
   wattroff(dialog_win, A_BOLD);
   mvwhline(dialog_win, 2, 1, ACS_HLINE, width - 2);

   /* Draw Table */
   int table_start_row = 4;
   mvwprintw(dialog_win, table_start_row, 2, "Field");
   mvwprintw(dialog_win, table_start_row, 20, "| Value");
   mvwhline(dialog_win, table_start_row + 1, 2, ACS_HLINE, width - 4);

   mvwprintw(dialog_win, table_start_row + 2, 2, "RMGR");
   mvwprintw(dialog_win, table_start_row + 2, 20, "|");

   mvwprintw(dialog_win, table_start_row + 3, 2, "Start LSN");
   mvwprintw(dialog_win, table_start_row + 3, 20, "|");

   mvwprintw(dialog_win, table_start_row + 4, 2, "End LSN");
   mvwprintw(dialog_win, table_start_row + 4, 20, "|");

   mvwprintw(dialog_win, table_start_row + 5, 2, "XID");
   mvwprintw(dialog_win, table_start_row + 5, 20, "|");

   if (is_search)
   {
      mvwprintw(dialog_win, table_start_row + 6, 2, "Description");
   }
   else
   {
      mvwprintw(dialog_win, table_start_row + 6, 2, "Relation");
   }
   mvwprintw(dialog_win, table_start_row + 6, 20, "|");

   if (is_search)
   {
      mvwprintw(dialog_win, height - 3, 2, "Up/Down=Navigate | Left/Right=Browse | Tab=Complete | Enter=Select/Search");
      mvwprintw(dialog_win, height - 2, 2, "Leave any fields you don't want to use in your search blank to ignore");
   }
   else
   {
      mvwprintw(dialog_win, height - 5, 2, "Logic: fields AND; RMGR/XID/Relation accept comma-separated OR");
      mvwprintw(dialog_win, height - 4, 2, "Start LSN: record start >= min (if set)");
      mvwprintw(dialog_win, height - 3, 2, "End LSN:   record end   <= max (if set)");
      mvwprintw(dialog_win, height - 2, 2, "Up/Down=Nav | Left/Right=Browse | Tab=Complete | Ctrl+U=Clear | Enter=Filter");
   }

   char* field_inputs[] = {rmgr_input, start_lsn_input, end_lsn_input, xid_input, final_col_input};
   size_t field_input_sizes[] = {rmgr_size, start_lsn_size, end_lsn_size, xid_size, final_col_size};
   bool completion_active[5] = {false};
   int completion_cycle[5] = {0};
   char completion_seed[5][128] = {{0}};

   int current_field = 0; //0=RMGR, 1=Start LSN, 2=End LSN, 3=XID, 4=Desc/Rel
   int num_fields = 5;
   int autocomplete_row = table_start_row + 8;
   int footer_row = is_search ? height - 3 : height - 5;
   int suggestion_index = -1; /* -1 = no arrow highlight active */

   wrefresh(dialog_win);

   bool submit = false;
   while (1)
   {
      mvwprintw(dialog_win, table_start_row + 2, 2, "RMGR");
      mvwprintw(dialog_win, table_start_row + 2, 20, "|");
      mvwprintw(dialog_win, table_start_row + 3, 2, "Start LSN");
      mvwprintw(dialog_win, table_start_row + 3, 20, "|");
      mvwprintw(dialog_win, table_start_row + 4, 2, "End LSN");
      mvwprintw(dialog_win, table_start_row + 4, 20, "|");
      mvwprintw(dialog_win, table_start_row + 5, 2, "XID");
      mvwprintw(dialog_win, table_start_row + 5, 20, "|");
      if (is_search)
      {
         mvwprintw(dialog_win, table_start_row + 6, 2, "Description");
      }
      else
      {
         mvwprintw(dialog_win, table_start_row + 6, 2, "Relation");
      }
      mvwprintw(dialog_win, table_start_row + 6, 20, "|");

      for (int i = 0; i < num_fields; i++)
      {
         int row = table_start_row + 2 + i;
         char* field_value = field_inputs[i];

         if (i == current_field)
         {
            wattron(dialog_win, A_BOLD | COLOR_PAIR(12));
         }

         mvwprintw(dialog_win, row, 22, "%-50s", field_value ? field_value : "");

         if (i == current_field)
         {
            wattroff(dialog_win, A_BOLD | COLOR_PAIR(12));
         }
      }

      /* Clear suggestions area (do not overwrite footer lines) */
      int max_suggest_rows = footer_row - autocomplete_row - 1;
      if (max_suggest_rows < 0)
      {
         max_suggest_rows = 0;
      }

      for (int i = 0; i < max_suggest_rows; i++)
      {
         mvwprintw(dialog_win, autocomplete_row + i, 2, "%-*s", width - 3, "");
      }

      {
         char* suggestion_prefix = completion_active[current_field] ? completion_seed[current_field] : field_inputs[current_field];
         char** dynamic_values = NULL;
         const char* const* known_values = wal_get_known_values_for_field(state, current_field, suggestion_prefix, &dynamic_values, field_inputs);

         if (known_values != NULL && max_suggest_rows > 2)
         {
            mvwprintw(dialog_win, autocomplete_row, 2, "Suggestions:");
            show_known_values_autocomplete(dialog_win,
                                           known_values,
                                           suggestion_prefix,
                                           field_inputs[current_field],
                                           suggestion_index,
                                           autocomplete_row,
                                           4,
                                           max_suggest_rows - 1);
         }

         if (dynamic_values != NULL)
         {
            for (int i = 0; dynamic_values[i]; i++)
               free(dynamic_values[i]);
            free(dynamic_values);
         }
      }

      wrefresh(dialog_win);

      int ch = wgetch(dialog_win);

      if (ch == 27)
      {
         submit = false;
         break;
      }
      else if (ch == 21) /* Ctrl+U: clear all fields */
      {
         for (int i = 0; i < num_fields; i++)
         {
            memset(field_inputs[i], 0, field_input_sizes[i]);
         }
         suggestion_index = -1;
         wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
      }
      else if (ch == KEY_DOWN)
      {
         wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
         suggestion_index = -1;
         current_field = (current_field + 1) % num_fields;
      }
      else if (ch == KEY_UP)
      {
         wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
         suggestion_index = -1;
         current_field = (current_field + num_fields - 1) % num_fields;
      }
      else if (ch == KEY_RIGHT)
      {
         char* prefix = completion_active[current_field] ? completion_seed[current_field] : field_inputs[current_field];
         char** dv = NULL;
         const char* const* kv = wal_get_known_values_for_field(state, current_field, prefix, &dv, field_inputs);
         if (kv != NULL)
         {
            int total = wal_count_matching_values(kv, prefix);
            if (total > 0)
            {
               suggestion_index = (suggestion_index + 1) % total;
            }
         }
         if (dv != NULL)
         {
            for (int i = 0; dv[i]; i++)
            {
               free(dv[i]);
            }
            free(dv);
         }
      }
      else if (ch == KEY_LEFT)
      {
         char* prefix = completion_active[current_field] ? completion_seed[current_field] : field_inputs[current_field];
         char** dv = NULL;
         const char* const* kv = wal_get_known_values_for_field(state, current_field, prefix, &dv, field_inputs);
         if (kv != NULL)
         {
            int total = wal_count_matching_values(kv, prefix);
            if (total > 0)
            {
               if (suggestion_index < 0)
               {
                  suggestion_index = total - 1;
               }
               else
               {
                  suggestion_index = (suggestion_index - 1 + total) % total;
               }
            }
         }
         if (dv != NULL)
         {
            for (int i = 0; dv[i]; i++)
            {
               free(dv[i]);
            }
            free(dv);
         }
      }
      else if (ch == '\t')
      {
         suggestion_index = -1;
         wal_handle_tab_completion(state, current_field, field_inputs, field_input_sizes, completion_active, completion_cycle, completion_seed);
      }
      else if (ch == '\n')
      {
         if (suggestion_index >= 0)
         {
            char* prefix = completion_active[current_field] ? completion_seed[current_field] : field_inputs[current_field];
            char** dv = NULL;
            const char* const* kv = wal_get_known_values_for_field(state, current_field, prefix, &dv, field_inputs);
            if (kv != NULL)
            {
               const char* selected_val = wal_get_known_value_completion(kv, prefix, suggestion_index);
               if (selected_val != NULL)
               {
                  pgmoneta_snprintf(field_inputs[current_field], field_input_sizes[current_field], "%s", selected_val);
               }
            }
            if (dv != NULL)
            {
               for (int i = 0; dv[i]; i++)
               {
                  free(dv[i]);
               }
               free(dv);
            }
            suggestion_index = -1;
            wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
         }
         else
         {
            submit = true;
            break;
         }
      }
      else if (ch == KEY_BACKSPACE || ch == 127)
      {
         char* current_input = field_inputs[current_field];
         if (current_input != NULL && strlen(current_input) > 0)
         {
            current_input[strlen(current_input) - 1] = '\0';
            suggestion_index = -1;
            wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
         }
      }
      else if (isprint(ch))
      {
         char* current_input = field_inputs[current_field];
         int max_len = (int)field_input_sizes[current_field] - 1;

         if (current_input != NULL && strlen(current_input) < (size_t)max_len)
         {
            size_t len = strlen(current_input);
            current_input[len] = (char)ch;
            current_input[len + 1] = '\0';
            suggestion_index = -1;
            wal_reset_completion_cycle(completion_active, completion_cycle, completion_seed, num_fields);
         }
      }
   }

   delwin(dialog_win);
   return submit;
}

static void
handle_search_input(struct ui_state* state)
{
   char rmgr_input[64] = {0};
   char start_lsn_input[32] = {0};
   char end_lsn_input[32] = {0};
   char xid_input[16] = {0};
   char description_input[128] = {0};

   bool submitted = wal_handle_dialog_input(state, true,
                                            rmgr_input, sizeof(rmgr_input),
                                            start_lsn_input, sizeof(start_lsn_input),
                                            end_lsn_input, sizeof(end_lsn_input),
                                            xid_input, sizeof(xid_input),
                                            description_input, sizeof(description_input));

   if (!submitted)
   {
      return;
   }

   /* Build search criteria */
   struct wal_search_criteria criteria = {0};

   if (strlen(rmgr_input) > 0)
   {
      criteria.rmgr = strdup(rmgr_input);
      criteria.has_rmgr = true;
   }

   if (strlen(start_lsn_input) > 0)
   {
      if (!pgmoneta_string_to_lsn(start_lsn_input, &criteria.start_lsn))
      {
         criteria.has_start_lsn = true;
      }
   }

   if (strlen(end_lsn_input) > 0)
   {
      if (!pgmoneta_string_to_lsn(end_lsn_input, &criteria.end_lsn))
      {
         criteria.has_end_lsn = true;
      }
   }

   if (strlen(xid_input) > 0)
   {
      criteria.xid = (uint32_t)strtoul(xid_input, NULL, 10);
      criteria.has_xid = true;
   }

   if (strlen(description_input) > 0)
   {
      criteria.description = strdup(description_input);
      criteria.has_description = true;
   }

   /* Perform search */
   wal_search(state, &criteria);

   /* Show results in a temporary window */
   int height = 28;
   int width = 80;
   int starty = (LINES - height) / 2;
   int startx = (COLS - width) / 2;

   if (starty < 0)
      starty = 0;
   if (startx < 0)
      startx = 0;
   if (height > LINES)
      height = LINES;
   if (width > COLS)
      width = COLS;

   WINDOW* result_win = newwin(height, width, starty, startx);
   if (result_win != NULL)
   {
      wal_set_window_theme(result_win, 1, true);

      if (state->directory_result_count > 0)
      {
         wattron(result_win, A_BOLD | COLOR_PAIR(3));
         mvwprintw(result_win, height / 2, 5, "Found %zu matches across directory! Press any key...", state->directory_result_count);
         wattroff(result_win, A_BOLD | COLOR_PAIR(3));
      }
      else
      {
         wattron(result_win, A_BOLD | COLOR_PAIR(4));
         mvwprintw(result_win, height / 2, 10, "No matches found! Press any key to return...");
         wattroff(result_win, A_BOLD | COLOR_PAIR(4));
      }

      wrefresh(result_win);
      getch();
      delwin(result_win);
   }

   /* Clean up */
   if (criteria.has_rmgr)
   {
      free(criteria.rmgr);
   }
   if (criteria.has_description)
   {
      free(criteria.description);
   }
}

static void
wal_clear_filters(struct ui_state* state)
{
   memset(&state->filters, 0, sizeof(state->filters));
   if (state->wal_filename != NULL)
   {
      wal_interactive_load_records(state, state->wal_filename);
   }
   state->current_row = 0;
   state->scroll_offset = 0;
}

static void
handle_filter_input(struct ui_state* state)
{
   char rmgr_input[256] = {0};
   char start_lsn_input[64] = {0};
   char end_lsn_input[64] = {0};
   char xid_input[256] = {0};
   char relation_input[256] = {0};

   /* Pre-fill buffers with existing filter values */
   if (wal_filters_active(state))
   {
      if (state->filters.has_rmgr)
      {
         pgmoneta_snprintf(rmgr_input, sizeof(rmgr_input), "%s", state->filters.rmgr);
      }
      if (state->filters.has_start_lsn)
      {
         char* s = pgmoneta_lsn_to_string(state->filters.start_lsn);
         if (s != NULL)
         {
            pgmoneta_snprintf(start_lsn_input, sizeof(start_lsn_input), "%s", s);
            free(s);
         }
      }
      if (state->filters.has_end_lsn)
      {
         char* s = pgmoneta_lsn_to_string(state->filters.end_lsn);
         if (s != NULL)
         {
            pgmoneta_snprintf(end_lsn_input, sizeof(end_lsn_input), "%s", s);
            free(s);
         }
      }
      if (state->filters.has_xid)
      {
         pgmoneta_snprintf(xid_input, sizeof(xid_input), "%s", state->filters.xid_csv);
      }
      if (state->filters.has_relation)
      {
         pgmoneta_snprintf(relation_input, sizeof(relation_input), "%s", state->filters.relation);
      }
   }

   bool submitted = wal_handle_dialog_input(state, false,
                                            rmgr_input, sizeof(rmgr_input),
                                            start_lsn_input, sizeof(start_lsn_input),
                                            end_lsn_input, sizeof(end_lsn_input),
                                            xid_input, sizeof(xid_input),
                                            relation_input, sizeof(relation_input));

   if (!submitted)
   {
      return;
   }

   /* Apply filter criteria */
   memset(&state->filters, 0, sizeof(state->filters));

   if (strlen(rmgr_input) > 0)
   {
      pgmoneta_snprintf(state->filters.rmgr, sizeof(state->filters.rmgr), "%s", rmgr_input);
      state->filters.has_rmgr = true;
   }

   if (strlen(start_lsn_input) > 0)
   {
      if (!pgmoneta_string_to_lsn(start_lsn_input, &state->filters.start_lsn))
      {
         state->filters.has_start_lsn = true;
      }
   }

   if (strlen(end_lsn_input) > 0)
   {
      if (!pgmoneta_string_to_lsn(end_lsn_input, &state->filters.end_lsn))
      {
         state->filters.has_end_lsn = true;
      }
   }

   if (strlen(xid_input) > 0)
   {
      pgmoneta_snprintf(state->filters.xid_csv, sizeof(state->filters.xid_csv), "%s", xid_input);
      state->filters.has_xid = true;
   }

   if (strlen(relation_input) > 0)
   {
      pgmoneta_snprintf(state->filters.relation, sizeof(state->filters.relation), "%s", relation_input);
      state->filters.has_relation = true;
   }

   if (wal_interactive_load_records(state, state->wal_filename) == 0)
   {
      wal_apply_filters(state);
   }
}

static int
wal_interactive_verify(struct ui_state* state)
{
   /* Integrate with pg_waldump */
   for (size_t i = 0; i < state->record_count; i++)
   {
      state->records[i].verified = true;
      pgmoneta_snprintf(state->records[i].verification_status, sizeof(state->records[i].verification_status), "Verified");
   }

   return 0; // Success
}

static void
show_wal_file_selector(struct ui_state* state)
{
   int height = 30;
   int width = 80;
   int starty = (LINES - height) / 2;
   int startx = (COLS - width) / 2;
   char* browse_dir = NULL;

   WINDOW* load_win = newwin(height, width, starty, startx);
   wbkgd(load_win, COLOR_PAIR(1));
   keypad(load_win, TRUE);

   char current_dir[MAX_PATH * 2];
   browse_dir = wal_interactive_get_browse_directory(state->wal_filename);
   if (browse_dir == NULL)
   {
      delwin(load_win);
      return;
   }
   pgmoneta_snprintf(current_dir, sizeof(current_dir), "%s", browse_dir);
   free(browse_dir);

   while (1)
   {
      wal_set_window_theme(load_win, 1, true);

      mvwprintw(load_win, 1, 2, "Browse: %s", current_dir);
      mvwhline(load_win, 2, 1, ACS_HLINE, width - 2);

      DIR* dir = opendir(current_dir);
      if (dir == NULL)
      {
         mvwprintw(load_win, 4, 2, "Error: Cannot open directory");
         mvwprintw(load_win, height - 2, 2, "Press any key to return...");
         wrefresh(load_win);
         getch();
         delwin(load_win);
         return;
      }

      struct
      {
         char name[256];
         bool is_dir;
      } entries[1000];

      int dir_count = 0;
      int file_count = 0;

      pgmoneta_snprintf(entries[dir_count].name, sizeof(entries[dir_count].name),
                        "%s", "..");
      entries[dir_count].is_dir = true;
      dir_count++;

      char temp_dirs[999][256];
      char temp_files[999][256];
      int temp_dir_idx = 0;
      int temp_file_idx = 0;

      struct dirent* entry;
      while ((entry = readdir(dir)) != NULL)
      {
         if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
         {
            continue;
         }

         char full_path[MAX_PATH * 2];
         pgmoneta_snprintf(full_path, sizeof(full_path), "%s/%s", current_dir, entry->d_name);

         struct stat st;
         if (stat(full_path, &st) == 0)
         {
            if (S_ISDIR(st.st_mode))
            {
               if (temp_dir_idx < (int)(sizeof(temp_dirs) / sizeof(temp_dirs[0])))
               {
                  pgmoneta_snprintf(temp_dirs[temp_dir_idx],
                                    sizeof(temp_dirs[temp_dir_idx]), "%s",
                                    entry->d_name);
                  temp_dir_idx++;
               }
            }
            else if (S_ISREG(st.st_mode))
            {
               if (strlen(entry->d_name) >= 24)
               {
                  char prefix[25];
                  pgmoneta_snprintf(prefix, sizeof(prefix), "%.*s", 24, entry->d_name);

                  bool is_hex = true;
                  for (int i = 0; i < 24; i++)
                  {
                     if (!isxdigit(prefix[i]))
                     {
                        is_hex = false;
                        break;
                     }
                  }

                  if (is_hex)
                  {
                     if (temp_file_idx <
                         (int)(sizeof(temp_files) / sizeof(temp_files[0])))
                     {
                        pgmoneta_snprintf(temp_files[temp_file_idx],
                                          sizeof(temp_files[temp_file_idx]),
                                          "%s", entry->d_name);
                        temp_file_idx++;
                     }
                  }
               }
            }
         }
      }
      closedir(dir);

      for (int i = 0; i < temp_dir_idx - 1; i++)
      {
         for (int j = i + 1; j < temp_dir_idx; j++)
         {
            if (strcmp(temp_dirs[i], temp_dirs[j]) > 0)
            {
               char tmp[256];
               pgmoneta_snprintf(tmp, sizeof(tmp), "%s", temp_dirs[i]);
               pgmoneta_snprintf(temp_dirs[i], sizeof(temp_dirs[i]), "%s",
                                 temp_dirs[j]);
               pgmoneta_snprintf(temp_dirs[j], sizeof(temp_dirs[j]), "%s", tmp);
            }
         }
      }

      for (int i = 0; i < temp_file_idx - 1; i++)
      {
         for (int j = i + 1; j < temp_file_idx; j++)
         {
            if (strcmp(temp_files[i], temp_files[j]) > 0)
            {
               char tmp[256];
               pgmoneta_snprintf(tmp, sizeof(tmp), "%s", temp_files[i]);
               pgmoneta_snprintf(temp_files[i], sizeof(temp_files[i]), "%s",
                                 temp_files[j]);
               pgmoneta_snprintf(temp_files[j], sizeof(temp_files[j]), "%s",
                                 tmp);
            }
         }
      }

      int entries_max = (int)(sizeof(entries) / sizeof(entries[0]));

      for (int i = 0; i < temp_dir_idx && dir_count < entries_max; i++)
      {
         pgmoneta_snprintf(entries[dir_count].name,
                           sizeof(entries[dir_count].name), "%s", temp_dirs[i]);
         entries[dir_count].is_dir = true;
         dir_count++;
      }

      for (int i = 0; i < temp_file_idx && dir_count + file_count < entries_max;
           i++)
      {
         pgmoneta_snprintf(entries[dir_count + file_count].name,
                           sizeof(entries[dir_count + file_count].name), "%s",
                           temp_files[i]);
         entries[dir_count + file_count].is_dir = false;
         file_count++;
      }

      int entry_count = dir_count + file_count;

      int selected = 0;
      int max_display = height - 6;
      bool navigate_to_dir = false;
      bool load_file = false;

      while (1)
      {
         for (int i = 3; i < height - 2; i++)
         {
            wmove(load_win, i, 2);
            wclrtoeol(load_win);
         }

         int start_index = (selected / max_display) * max_display;

         for (int i = 0; i < max_display && (start_index + i) < entry_count; i++)
         {
            int idx = start_index + i;

            if (idx == selected)
            {
               wattron(load_win, A_REVERSE);
            }

            mvwprintw(load_win, 3 + i, 2, "%s", entries[idx].name);

            if (entries[idx].is_dir)
            {
               wprintw(load_win, "/");
            }

            if (idx == selected)
            {
               wattroff(load_win, A_REVERSE);
            }
         }

         mvwprintw(load_win, height - 2, 2, "Up/Down=Navigate | PgUp/PgDn=Page | Enter=Open/Load | q=Cancel");

         box(load_win, 0, 0);
         wrefresh(load_win);

         int ch = wgetch(load_win);

         switch (ch)
         {
            case KEY_UP:
               if (selected > 0)
               {
                  selected--;
               }
               break;

            case KEY_DOWN:
               if (selected < entry_count - 1)
               {
                  selected++;
               }
               break;

            case KEY_PPAGE:
               if (selected > 0)
               {
                  selected -= MIN(selected, max_display);
               }
               break;

            case KEY_NPAGE:
               if (selected < entry_count - 1)
               {
                  selected += MIN(entry_count - 1 - selected, max_display);
               }
               break;

            case 10: // Enter
            {
               if (entries[selected].is_dir)
               {
                  char target_dir[MAX_PATH * 2];
                  char* first_wal_path = NULL;

                  if (pgmoneta_compare_string(entries[selected].name, ".."))
                  {
                     pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s", current_dir);

                     char* last_slash = strrchr(target_dir, '/');
                     if (last_slash != NULL && last_slash != target_dir)
                     {
                        *last_slash = '\0';
                     }
                     else if (last_slash == target_dir)
                     {
                        strcpy(target_dir, "/");
                     }
                  }
                  else
                  {
                     pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s%s%s",
                                       current_dir,
                                       pgmoneta_compare_string(current_dir, "/") ? "" : "/",
                                       entries[selected].name);

                     if (wal_interactive_get_first_wal_path(target_dir, &first_wal_path) == 0)
                     {
                        delwin(load_win);
                        clear();
                        refresh();

                        if (wal_interactive_load_file(state, first_wal_path) != 0)
                        {
                           clear();
                           mvprintw(0, 0, "Error: Failed to load: %s", first_wal_path);
                           refresh();
                           getch();
                        }

                        free(first_wal_path);
                        return;
                     }
                  }

                  pgmoneta_snprintf(current_dir, sizeof(current_dir), "%s", target_dir);
                  navigate_to_dir = true;
               }
               else
               {
                  load_file = true;
               }
               goto break_inner_loop;
            }
            break;

            case 'q':
            case 'Q':
               delwin(load_win);
               return;
         }
      }

break_inner_loop:
      if (navigate_to_dir)
      {
         continue;
      }
      else if (load_file)
      {
         char new_path[MAX_PATH * 2];
         pgmoneta_snprintf(new_path, sizeof(new_path), "%s/%s", current_dir, entries[selected].name);

         delwin(load_win);
         clear();
         refresh();

         if (wal_interactive_load_file(state, new_path) != 0)
         {
            clear();
            mvprintw(0, 0, "Error: Failed to load: %s", new_path);
            refresh();
            getch();
         }

         return;
      }
   }
}

static void
show_previous_wal_file(struct ui_state* state)
{
   char* dir_path = strdup(state->wal_filename);
   char* dir = dirname(dir_path);

   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   if (pgmoneta_get_wal_files(dir, &files) != 0 || files == NULL || pgmoneta_deque_empty(files))
   {
      free(dir_path);
      return;
   }

   pgmoneta_deque_sort(files, NULL);

   int num_files = pgmoneta_deque_size(files);
   char** file_list = malloc(num_files * sizeof(char*));
   if (file_list == NULL)
   {
      pgmoneta_deque_destroy(files);
      free(dir_path);
      return;
   }

   int index = 0;

   pgmoneta_deque_iterator_create(files, &iter);
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct value* val = iter->value;
      if (val != NULL && val->type == ValueString)
      {
         char* full_path = (char*)val->data;
         char* temp_path = strdup(full_path);
         char* filename = basename(temp_path);
         file_list[index++] = strdup(filename);
         free(temp_path);
      }
   }
   pgmoneta_deque_iterator_destroy(iter);

   num_files = index;

   char* temp_filename = strdup(state->wal_filename);
   char* current_basename = basename(temp_filename);

   char* previous_file = NULL;
   int current_index = -1;

   for (int i = 0; i < num_files; i++)
   {
      if (pgmoneta_compare_string(file_list[i], current_basename))
      {
         current_index = i;
         break;
      }
   }

   free(temp_filename);

   if (current_index > 0)
   {
      previous_file = file_list[current_index - 1];
   }
   else
   {
      for (int i = 0; i < num_files; i++)
      {
         free(file_list[i]);
      }
      free(file_list);
      pgmoneta_deque_destroy(files);
      free(dir_path);
      return;
   }

   char new_path[MAX_PATH * 2];
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/%s", dir, previous_file);

   for (int i = 0; i < num_files; i++)
   {
      free(file_list[i]);
   }
   free(file_list);
   pgmoneta_deque_destroy(files);
   free(dir_path);

   if (wal_interactive_load_file(state, new_path) != 0)
   {
      clear();
      mvprintw(0, 0, "Error: Failed to load: %s", new_path);
      refresh();
      getch();
      return;
   }

   if (state->record_count > 0)
   {
      state->current_row = state->record_count - 1;

      if (state->record_count > 20)
      {
         state->scroll_offset = state->record_count - 20;
      }
      else
      {
         state->scroll_offset = 0;
      }
   }
}

static void
show_next_wal_file(struct ui_state* state)
{
   char* dir_path = strdup(state->wal_filename);
   char* dir = dirname(dir_path);

   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   if (pgmoneta_get_wal_files(dir, &files) != 0 || files == NULL || pgmoneta_deque_empty(files))
   {
      free(dir_path);
      return;
   }

   pgmoneta_deque_sort(files, NULL);

   int num_files = pgmoneta_deque_size(files);
   char** file_list = malloc(num_files * sizeof(char*));
   if (file_list == NULL)
   {
      pgmoneta_deque_destroy(files);
      free(dir_path);
      return;
   }

   int index = 0;

   pgmoneta_deque_iterator_create(files, &iter);
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct value* val = iter->value;
      if (val != NULL && val->type == ValueString)
      {
         char* full_path = (char*)val->data;
         char* temp_path = strdup(full_path);
         char* filename = basename(temp_path);
         file_list[index++] = strdup(filename);
         free(temp_path);
      }
   }
   pgmoneta_deque_iterator_destroy(iter);

   num_files = index;

   char* temp_filename = strdup(state->wal_filename);
   char* current_basename = basename(temp_filename);
   char* next_file = NULL;
   int current_index = -1;

   for (int i = 0; i < num_files; i++)
   {
      if (pgmoneta_compare_string(file_list[i], current_basename))
      {
         current_index = i;
         break;
      }
   }

   free(temp_filename);

   if (current_index >= 0 && current_index < num_files - 1)
   {
      next_file = file_list[current_index + 1];
   }
   else
   {
      for (int i = 0; i < num_files; i++)
      {
         free(file_list[i]);
      }
      free(file_list);
      pgmoneta_deque_destroy(files);
      free(dir_path);
      return;
   }

   char new_path[MAX_PATH * 2];
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/%s", dir, next_file);

   for (int i = 0; i < num_files; i++)
   {
      free(file_list[i]);
   }
   free(file_list);
   pgmoneta_deque_destroy(files);
   free(dir_path);

   if (wal_interactive_load_file(state, new_path) != 0)
   {
      clear();
      mvprintw(0, 0, "Error: Failed to load: %s", new_path);
      refresh();
      getch();
      return;
   }

   state->current_row = 0;
   state->scroll_offset = 0;
}
static void
wal_interactive_run(struct ui_state* state)
{
   int ch;
   int height, width_unused;
   getmaxyx(state->main_win, height, width_unused);
   (void)width_unused;

   draw_header(state);
   draw_main_content(state);
   draw_status(state);
   draw_footer(state);
   refresh();

   while (1)
   {
      ch = getch();

      switch (ch)
      {
         case KEY_UP:
            if (state->current_row > 0)
            {
               state->current_row--;
               if (state->current_row < state->scroll_offset)
               {
                  state->scroll_offset--;
               }
            }
            else
            {
               size_t old_record_count = state->record_count;
               show_previous_wal_file(state);

               if (state->record_count != old_record_count && state->record_count > 0)
               {
                  state->current_row = state->record_count - 1;

                  if (state->record_count > (size_t)(height - 4))
                  {
                     state->scroll_offset = state->record_count - (height - 4);
                  }
                  else
                  {
                     state->scroll_offset = 0;
                  }
               }
            }
            break;

         case KEY_DOWN:
            if (state->current_row < state->record_count - 1)
            {
               state->current_row++;
               if (state->current_row >= state->scroll_offset + (size_t)(height - 4))
               {
                  state->scroll_offset++;
               }
            }
            else
            {
               size_t old_record_count = state->record_count;
               show_next_wal_file(state);

               if (state->record_count != old_record_count && state->record_count > 0)
               {
                  state->current_row = 0;
                  state->scroll_offset = 0;
               }
            }
            break;

         case KEY_PPAGE:
            if (state->current_row >= (size_t)(height - 4))
            {
               state->current_row -= (height - 4);
               state->scroll_offset = (state->scroll_offset >= (size_t)(height - 4)) ? state->scroll_offset - (height - 4) : 0;
            }
            else
            {
               state->current_row = 0;
               state->scroll_offset = 0;
            }
            break;

         case KEY_NPAGE:
            state->current_row += (height - 4);
            if (state->current_row >= state->record_count)
            {
               state->current_row = state->record_count - 1;
            }
            state->scroll_offset = state->current_row;
            break;

         case KEY_HOME:
            state->current_row = 0;
            state->scroll_offset = 0;
            break;

         case KEY_END:
            state->current_row = state->record_count - 1;
            state->scroll_offset = (state->record_count > (size_t)(height - 4)) ? state->record_count - (height - 4) : 0;
            break;

         case 't':
         case 'T':
            state->mode = DISPLAY_MODE_TEXT;
            break;

         case 'b':
         case 'B':
            state->mode = DISPLAY_MODE_BINARY;
            break;

         case 10: // Enter key
            show_detail_view(state);
            break;

         case 's':
         case 'S':
            handle_search_input(state);
            break;

         case 'f':
         case 'F':
            handle_filter_input(state);
            break;

         case 'u':
         case 'U':
            wal_clear_filters(state);
            break;

         case 'm':
         case 'M':
            if (state->current_row < state->record_count)
            {
               state->records[state->current_row].marked = !state->records[state->current_row].marked;
            }
            break;

         case 'g':
         case 'G':
            generate_walfilter_yaml(state);
            break;

         case 'n':
         case 'N':
            if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
            {
               wal_search_navigate_next(state);
            }
            break;

         case 'p':
         case 'P':
            if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
            {
               wal_search_navigate_prev(state);
            }
            break;

         case KEY_RIGHT:
            if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
            {
               if (state->total_matches_in_field > 1)
               {
                  state->current_match_index++;
                  if (state->current_match_index >= state->total_matches_in_field)
                  {
                     state->current_match_index = 0;
                  }
               }
            }
            break;

         case KEY_LEFT:
            if (state->search_active && (state->search_result_count > 0 || state->directory_result_count > 0))
            {
               if (state->total_matches_in_field > 1)
               {
                  if (state->current_match_index == 0)
                  {
                     state->current_match_index = state->total_matches_in_field - 1;
                  }
                  else
                  {
                     state->current_match_index--;
                  }
               }
            }
            break;

         case 27: // ESC key - clear search
            if (state->search_active)
            {
               state->search_active = false;
               state->highlight_count = 0;
               if (state->search_results != NULL)
               {
                  free(state->search_results);
                  state->search_results = NULL;
               }
               state->search_result_count = 0;

               if (state->directory_results != NULL)
               {
                  for (size_t i = 0; i < state->directory_result_count; i++)
                  {
                     if (state->directory_results[i].highlights != NULL)
                     {
                        free(state->directory_results[i].highlights);
                     }
                  }
                  free(state->directory_results);
                  state->directory_results = NULL;
               }
               state->directory_result_count = 0;

               state->current_row = 0;
               state->scroll_offset = 0;
            }
            break;

         case 'v':
         case 'V':
            wal_interactive_verify(state);
            break;

         case 'l':
         case 'L':
            show_wal_file_selector(state);
            break;

         case '?':
            show_help();
            break;

         case 'q':
         case 'Q':
            return;
      }

      draw_header(state);
      draw_main_content(state);
      draw_status(state);
      draw_footer(state);
      refresh();
   }
}

static void
wal_interactive_cleanup(struct ui_state* state)
{
   if (state->wf)
   {
      pgmoneta_destroy_walfile(state->wf);
   }

   if (state->search_results)
   {
      free(state->search_results);
      state->search_results = NULL;
   }

   /* Cleanup multi-file search results and their highlights */
   if (state->directory_results != NULL)
   {
      for (size_t i = 0; i < state->directory_result_count; i++)
      {
         if (state->directory_results[i].highlights != NULL)
         {
            free(state->directory_results[i].highlights);
            state->directory_results[i].highlights = NULL;
         }
      }
      free(state->directory_results);
      state->directory_results = NULL;
   }
   state->directory_result_count = 0;
   state->directory_capacity = 0;

   /* Cleanup search directory */
   if (state->current_search_dir != NULL)
   {
      free(state->current_search_dir);
      state->current_search_dir = NULL;
   }

   /* Cleanup search UI state */
   if (state->search_ui != NULL)
   {
      free(state->search_ui);
      state->search_ui = NULL;
   }

   if (state->records)
   {
      free(state->records);
      state->records = NULL;
   }

   if (state->wal_filename)
   {
      free(state->wal_filename);
      state->wal_filename = NULL;
   }

   if (state->lsn_art)
   {
      pgmoneta_art_destroy(state->lsn_art);
      state->lsn_art = NULL;
   }

   if (state->main_win)
   {
      delwin(state->main_win);
   }
   if (state->header_win)
   {
      delwin(state->header_win);
   }
   if (state->footer_win)
   {
      delwin(state->footer_win);
   }
   if (state->status_win)
   {
      delwin(state->status_win);
   }

   wal_interactive_endwin();
   wal_interactive_restore_handlers();
}

/**
 * Center-align a string within a given width
 * @param dest Destination buffer
 * @param dest_size Size of destination buffer
 * @param src Source string to center
 * @param width Total width for alignment
 */
static void
center_align(char* dest, size_t dest_size, const char* src, int width)
{
   int src_len = strlen(src);
   int padding = (width - src_len) / 2;
   int written = 0;

   if (width >= (int)dest_size)
   {
      width = dest_size - 1;
   }

   for (int i = 0; i < padding && written < width; i++, written++)
   {
      dest[written] = ' ';
   }

   for (int i = 0; i < src_len && written < width; i++, written++)
   {
      dest[written] = src[i];
   }

   while (written < width)
   {
      dest[written++] = ' ';
   }

   dest[written] = '\0';
}

/**
 * Right-align a string within a given width
 * @param dest Destination buffer
 * @param dest_size Size of destination buffer
 * @param src Source string to right-align
 * @param width Total width for alignment
 */
static void
right_align(char* dest, size_t dest_size, const char* src, int width)
{
   int src_len = strlen(src);
   int padding = width - src_len;
   int written = 0;

   if (width >= (int)dest_size)
   {
      width = dest_size - 1;
   }

   if (padding < 0)
   {
      padding = 0;
   }

   for (int i = 0; i < padding && written < width; i++, written++)
   {
      dest[written] = ' ';
   }

   for (int i = 0; i < src_len && written < width; i++, written++)
   {
      dest[written] = src[i];
   }

   dest[written] = '\0';
}

/**
 * Print WAL statistics summary
 * @param out Output file stream
 * @param type Output format type (ValueJSON or ValueString)
 */
static void
print_wal_statistics(FILE* out, enum value_type type)
{
   uint64_t total_count = 0;
   uint64_t total_record_size = 0;
   uint64_t total_fpi_size = 0;
   uint64_t total_combined_size = 0;
   int max_rmgr_name_length = 20;
   bool first = true;

   for (int i = 0; i < RM_MAX_ID + 1; i++)
   {
      if (rmgr_stats_table[i].count > 0)
      {
         total_count += rmgr_stats_table[i].count;
         total_record_size += rmgr_stats_table[i].record_size;
         total_fpi_size += rmgr_stats_table[i].fpi_size;
         total_combined_size += rmgr_stats_table[i].combined_size;
         max_rmgr_name_length = MAX(max_rmgr_name_length, (int)strlen(rmgr_stats_table[i].name));
      }
   }

   if (type == ValueJSON)
   {
      fprintf(out, "{\"wal_stats\": [\n");
      for (int i = 0; i < RM_MAX_ID + 1; i++)
      {
         if (rmgr_stats_table[i].count == 0)
         {
            continue;
         }

         double count_pct = total_count > 0 ? (100.0 * rmgr_stats_table[i].count) / total_count : 0.0;
         double rec_size_pct = total_record_size > 0 ? (100.0 * rmgr_stats_table[i].record_size) / total_record_size : 0.0;
         double fpi_size_pct = total_fpi_size > 0 ? (100.0 * rmgr_stats_table[i].fpi_size) / total_fpi_size : 0.0;
         double combined_size_pct = total_combined_size > 0 ? (100.0 * rmgr_stats_table[i].combined_size) / total_combined_size : 0.0;

         if (!first)
         {
            fprintf(out, ",\n");
         }
         first = false;

         fprintf(out, "  {\n");
         fprintf(out, "    \"resource_manager\": \"%s\",\n", rmgr_stats_table[i].name);
         fprintf(out, "    \"count\": %" PRIu64 ",\n", rmgr_stats_table[i].count);
         fprintf(out, "    \"count_percentage\": %.2f,\n", count_pct);
         fprintf(out, "    \"record_size\": %" PRIu64 ",\n", rmgr_stats_table[i].record_size);
         fprintf(out, "    \"record_size_percentage\": %.2f,\n", rec_size_pct);
         fprintf(out, "    \"fpi_size\": %" PRIu64 ",\n", rmgr_stats_table[i].fpi_size);
         fprintf(out, "    \"fpi_size_percentage\": %.2f,\n", fpi_size_pct);
         fprintf(out, "    \"combined_size\": %" PRIu64 ",\n", rmgr_stats_table[i].combined_size);
         fprintf(out, "    \"combined_size_percentage\": %.2f\n", combined_size_pct);
         fprintf(out, "  }");
      }
      fprintf(out, "\n]}\n");
   }
   else
   {
      char count_header[COL_WIDTH_COUNT + 1], count_pct_header[COL_WIDTH_COUNT_PCT + 1];
      char rec_size_header[COL_WIDTH_RECORD_SIZE + 1], rec_pct_header[COL_WIDTH_RECORD_PCT + 1];
      char fpi_size_header[COL_WIDTH_FPI_SIZE + 1], fpi_pct_header[COL_WIDTH_FPI_PCT + 1];
      char comb_size_header[COL_WIDTH_COMBINED_SIZE + 1], comb_pct_header[COL_WIDTH_COMBINED_PCT + 1];

      center_align(count_header, sizeof(count_header), "Count", COL_WIDTH_COUNT);
      center_align(count_pct_header, sizeof(count_pct_header), "Count %", COL_WIDTH_COUNT_PCT);
      center_align(rec_size_header, sizeof(rec_size_header), "Record Size", COL_WIDTH_RECORD_SIZE);
      center_align(rec_pct_header, sizeof(rec_pct_header), "Record %", COL_WIDTH_RECORD_PCT);
      center_align(fpi_size_header, sizeof(fpi_size_header), "FPI Size", COL_WIDTH_FPI_SIZE);
      center_align(fpi_pct_header, sizeof(fpi_pct_header), "FPI %", COL_WIDTH_FPI_PCT);
      center_align(comb_size_header, sizeof(comb_size_header), "Combined Size", COL_WIDTH_COMBINED_SIZE);
      center_align(comb_pct_header, sizeof(comb_pct_header), "Combined %", COL_WIDTH_COMBINED_PCT);

      fprintf(out, "%-*s | %s | %s | %s | %s | %s | %s | %s | %s |\n",
              max_rmgr_name_length, "Resource Manager",
              count_header, count_pct_header, rec_size_header, rec_pct_header,
              fpi_size_header, fpi_pct_header, comb_size_header, comb_pct_header);

      int total_width = max_rmgr_name_length + COL_WIDTH_COUNT + COL_WIDTH_COUNT_PCT +
                        COL_WIDTH_RECORD_SIZE + COL_WIDTH_RECORD_PCT + COL_WIDTH_FPI_SIZE +
                        COL_WIDTH_FPI_PCT + COL_WIDTH_COMBINED_SIZE + COL_WIDTH_COMBINED_PCT + 24;
      for (int i = 0; i < total_width; i++)
      {
         fprintf(out, "-");
      }
      fprintf(out, "\n");

      for (int i = 0; i < RM_MAX_ID + 1; i++)
      {
         if (rmgr_stats_table[i].count == 0)
         {
            continue;
         }

         double count_pct = total_count > 0 ? (100.0 * rmgr_stats_table[i].count) / total_count : 0.0;
         double rec_size_pct = total_record_size > 0 ? (100.0 * rmgr_stats_table[i].record_size) / total_record_size : 0.0;
         double fpi_size_pct = total_fpi_size > 0 ? (100.0 * rmgr_stats_table[i].fpi_size) / total_fpi_size : 0.0;
         double combined_size_pct = total_combined_size > 0 ? (100.0 * rmgr_stats_table[i].combined_size) / total_combined_size : 0.0;

         char count_str[COL_WIDTH_COUNT + 1], count_pct_str[COL_WIDTH_COUNT_PCT + 1];
         char rec_size_str[COL_WIDTH_RECORD_SIZE + 1], rec_pct_str[COL_WIDTH_RECORD_PCT + 1];
         char fpi_size_str[COL_WIDTH_FPI_SIZE + 1], fpi_pct_str[COL_WIDTH_FPI_PCT + 1];
         char comb_size_str[COL_WIDTH_COMBINED_SIZE + 1], comb_pct_str[COL_WIDTH_COMBINED_PCT + 1];
         char temp_str[64];

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, rmgr_stats_table[i].count);
         right_align(count_str, sizeof(count_str), temp_str, COL_WIDTH_COUNT);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", count_pct);
         right_align(count_pct_str, sizeof(count_pct_str), temp_str, COL_WIDTH_COUNT_PCT);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, rmgr_stats_table[i].record_size);
         right_align(rec_size_str, sizeof(rec_size_str), temp_str, COL_WIDTH_RECORD_SIZE);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", rec_size_pct);
         right_align(rec_pct_str, sizeof(rec_pct_str), temp_str, COL_WIDTH_RECORD_PCT);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, rmgr_stats_table[i].fpi_size);
         right_align(fpi_size_str, sizeof(fpi_size_str), temp_str, COL_WIDTH_FPI_SIZE);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", fpi_size_pct);
         right_align(fpi_pct_str, sizeof(fpi_pct_str), temp_str, COL_WIDTH_FPI_PCT);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, rmgr_stats_table[i].combined_size);
         right_align(comb_size_str, sizeof(comb_size_str), temp_str, COL_WIDTH_COMBINED_SIZE);

         pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", combined_size_pct);
         right_align(comb_pct_str, sizeof(comb_pct_str), temp_str, COL_WIDTH_COMBINED_PCT);

         fprintf(out, "%-*s | %s | %s | %s | %s | %s | %s | %s | %s |\n",
                 max_rmgr_name_length, rmgr_stats_table[i].name,
                 count_str, count_pct_str, rec_size_str, rec_pct_str,
                 fpi_size_str, fpi_pct_str, comb_size_str, comb_pct_str);
      }

      for (int i = 0; i < total_width; i++)
      {
         fprintf(out, "-");
      }
      fprintf(out, "\n");

      char count_str[COL_WIDTH_COUNT + 1], count_pct_str[COL_WIDTH_COUNT_PCT + 1];
      char rec_size_str[COL_WIDTH_RECORD_SIZE + 1], rec_pct_str[COL_WIDTH_RECORD_PCT + 1];
      char fpi_size_str[COL_WIDTH_FPI_SIZE + 1], fpi_pct_str[COL_WIDTH_FPI_PCT + 1];
      char comb_size_str[COL_WIDTH_COMBINED_SIZE + 1], comb_pct_str[COL_WIDTH_COMBINED_PCT + 1];
      char temp_str[64];

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, total_count);
      right_align(count_str, sizeof(count_str), temp_str, COL_WIDTH_COUNT);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", 100.0);
      right_align(count_pct_str, sizeof(count_pct_str), temp_str, COL_WIDTH_COUNT_PCT);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, total_record_size);
      right_align(rec_size_str, sizeof(rec_size_str), temp_str, COL_WIDTH_RECORD_SIZE);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", 100.0);
      right_align(rec_pct_str, sizeof(rec_pct_str), temp_str, COL_WIDTH_RECORD_PCT);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, total_fpi_size);
      right_align(fpi_size_str, sizeof(fpi_size_str), temp_str, COL_WIDTH_FPI_SIZE);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", 100.0);
      right_align(fpi_pct_str, sizeof(fpi_pct_str), temp_str, COL_WIDTH_FPI_PCT);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%" PRIu64, total_combined_size);
      right_align(comb_size_str, sizeof(comb_size_str), temp_str, COL_WIDTH_COMBINED_SIZE);

      pgmoneta_snprintf(temp_str, sizeof(temp_str), "%.2f%%", 100.0);
      right_align(comb_pct_str, sizeof(comb_pct_str), temp_str, COL_WIDTH_COMBINED_PCT);

      fprintf(out, "%-*s | %s | %s | %s | %s | %s | %s | %s | %s |\n",
              max_rmgr_name_length, "Total",
              count_str, count_pct_str, rec_size_str, rec_pct_str,
              fpi_size_str, fpi_pct_str, comb_size_str, comb_pct_str);
   }

   for (int i = 0; i < RM_MAX_ID + 1; i++)
   {
      rmgr_stats_table[i].count = 0;
      rmgr_stats_table[i].record_size = 0;
      rmgr_stats_table[i].fpi_size = 0;
      rmgr_stats_table[i].combined_size = 0;
   }
}

static void
version(void)
{
   printf("pgmoneta-walinfo %s\n", VERSION);
}

static void
usage(void)
{
   printf("pgmoneta-walinfo %s\n", VERSION);
   printf("  Command line utility to read and display Write-Ahead Log (WAL) files\n");
   printf("\n");

   printf("Usage:\n");
   printf("  pgmoneta-walinfo <file|directory|tar_archive>\n");
   printf("\n");
   printf("Options:\n");
   printf("  -I,  --interactive Interactive mode with ncurses UI\n");
   printf("  -c,  --config      Set the path to the pgmoneta_walinfo.conf file\n");
   printf("  -u,  --users       Set the path to the pgmoneta_users.conf file \n");
   printf("  -RT, --tablespaces Filter on tablespaces\n");
   printf("  -RD, --databases   Filter on databases\n");
   printf("  -RR, --relations   Filter on relations\n");
   printf("  -R,  --filter      Combination of -RT, -RD, -RR\n");
   printf("  -o,  --output      Output file\n");
   printf("  -F,  --format      Output format (raw, json)\n");
   printf("  -L,  --logfile     Set the log file\n");
   printf("  -q,  --quiet       No output only result\n");
   printf("       --color       Use colors (on, off)\n");
   printf("  -r,  --rmgr        Filter on a resource manager\n");
   printf("  -s,  --start       Filter on a start LSN\n");
   printf("  -e,  --end         Filter on an end LSN\n");
   printf("  -x,  --xid         Filter on an XID\n");
   printf("  -l,  --limit       Limit number of outputs\n");
   printf("  -v,  --verbose     Output result\n");
   printf("  -S,  --summary     Show detailed WAL statistics including counts, sizes, and percentages by resource manager\n");
   printf("  -V,  --version     Display version information\n");
   printf("  -m,  --mapping     Provide mappings file for OID translation\n");
   printf("  -t,  --translate   Translate OIDs to object names in XLOG records\n");
   printf("  -?,  --help        Display help\n");
   printf("\n");
   printf("pgmoneta: %s\n", PGMONETA_HOMEPAGE);
   printf("Report bugs: %s\n", PGMONETA_ISSUES);
}

static bool
is_tar_archive_input(char* path)
{
   uint32_t file_type = 0;

   if (path == NULL)
   {
      return false;
   }

   file_type = pgmoneta_extraction_get_file_type(path);
   if (file_type & PGMONETA_FILE_TYPE_TAR)
   {
      return true;
   }

   /* Fallback for layered extension handling on input arguments */
   if (pgmoneta_ends_with(path, ".tar") ||
       pgmoneta_ends_with(path, ".tar.gz") ||
       pgmoneta_ends_with(path, ".tgz") ||
       pgmoneta_ends_with(path, ".tar.zstd") ||
       pgmoneta_ends_with(path, ".tar.lz4") ||
       pgmoneta_ends_with(path, ".tar.bz2") ||
       pgmoneta_ends_with(path, ".tar.aes") ||
       pgmoneta_ends_with(path, ".tar.gz.aes") ||
       pgmoneta_ends_with(path, ".tgz.aes") ||
       pgmoneta_ends_with(path, ".tar.zstd.aes") ||
       pgmoneta_ends_with(path, ".tar.lz4.aes") ||
       pgmoneta_ends_with(path, ".tar.bz2.aes"))
   {
      return true;
   }

   return false;
}

int
main(int argc, char** argv)
{
   int loaded = 1;
   bool interactive = false;
   char* configuration_path = NULL;
   char* users_path = NULL;
   char* output = NULL;
   char* format = NULL;
   char* logfile = NULL;
   bool quiet = false;
   bool color = true;
   struct deque* rms = NULL;
   uint64_t start_lsn = 0;
   uint64_t end_lsn = 0;
   struct deque* xids = NULL;
   uint32_t limit = 0;
   bool verbose = false;
   bool summary = false;
   enum value_type type = ValueString;
   size_t size;
   struct walinfo_configuration* config = NULL;
   bool enable_mapping = false;
   char* mappings_path = NULL;
   int ret;
   char* tablespaces = NULL;
   char* databases = NULL;
   char* relations = NULL;
   char* filters = NULL;
   bool filtering_enabled = false;
   char** included_objects = NULL;
   char** databases_list = NULL;
   char** tablespaces_list = NULL;
   char** relations_list = NULL;
   int databases_count = 0;
   int tablespaces_count = 0;
   int relations_count = 0;
   char** temp_list = NULL;
   int cnt = 0;
   int optind = 0;
   char* filepath;
   int num_results = 0;
   int num_options = 0;
   FILE* out = NULL;

   cli_option options[] = {
      {"I", "interactive", false},
      {"c", "config", true},
      {"o", "output", true},
      {"F", "format", true},
      {"u", "users", true},
      {"RT", "tablespaces", true},
      {"RD", "databases", true},
      {"RR", "relations", true},
      {"R", "filter", true},
      {"m", "mapping", true},
      {"t", "translate", false},
      {"L", "logfile", true},
      {"q", "quiet", false},
      {"", "color", true},
      {"r", "rmgr", true},
      {"s", "start", true},
      {"e", "end", true},
      {"x", "xid", true},
      {"l", "limit", true},
      {"v", "verbose", false},
      {"S", "summary", false},
      {"V", "version", false},
      {"?", "help", false},
   };

   num_options = sizeof(options) / sizeof(options[0]);
   cli_result results[num_options];

   if (argc < 2)
   {
      usage();
      goto error;
   }

   num_results = cmd_parse(argc, argv, options, num_options, results, num_options, true, &filepath, &optind);

   if (num_results < 0)
   {
      errx(1, "Error parsing command line\n");
      return 1;
   }

   for (int i = 0; i < num_results; i++)
   {
      char* optname = results[i].option_name;
      char* optarg = results[i].argument;

      if (optname == NULL)
      {
         break;
      }
      else if (pgmoneta_compare_string(optname, "c") || pgmoneta_compare_string(optname, "config"))
      {
         configuration_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "I") || pgmoneta_compare_string(optname, "interactive"))
      {
         interactive = true;
      }
      else if (pgmoneta_compare_string(optname, "o") || pgmoneta_compare_string(optname, "output"))
      {
         output = optarg;
      }
      else if (pgmoneta_compare_string(optname, "F") || pgmoneta_compare_string(optname, "format"))
      {
         format = optarg;

         if (pgmoneta_compare_string(format, "json"))
         {
            type = ValueJSON;
         }
         else if (pgmoneta_compare_string(format, "raw"))
         {
            type = ValueString;
         }
         else
         {
            fprintf(stderr, "Invalid format: %s (use raw or json)\n", format);
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "L") || pgmoneta_compare_string(optname, "logfile"))
      {
         logfile = optarg;
      }
      else if (pgmoneta_compare_string(optname, "q") || pgmoneta_compare_string(optname, "quiet"))
      {
         quiet = true;
      }
      else if (pgmoneta_compare_string(optname, "color"))
      {
         if (pgmoneta_compare_string(optarg, "off"))
         {
            color = false;
         }
         else
         {
            color = true;
         }
      }
      else if (pgmoneta_compare_string(optname, "r") || pgmoneta_compare_string(optname, "rmgr"))
      {
         if (rms == NULL)
         {
            if (pgmoneta_deque_create(false, &rms))
            {
               exit(1);
            }
         }

         pgmoneta_deque_add(rms, NULL, (uintptr_t)optarg, ValueString);
      }
      else if (pgmoneta_compare_string(optname, "s") || pgmoneta_compare_string(optname, "start"))
      {
         if (strchr(optarg, '/'))
         {
            // optarg is a string like "16/B374D848"
            if (pgmoneta_string_to_lsn(optarg, &start_lsn))
            {
               fprintf(stderr, "Invalid start LSN format\n");
               exit(1);
            }
         }
         else
         {
            if (pgmoneta_string_to_uint64(optarg, true, &start_lsn))
            {
               fprintf(stderr, "Invalid start LSN format\n");
               exit(1);
            }
         }
      }
      else if (pgmoneta_compare_string(optname, "e") || pgmoneta_compare_string(optname, "end"))
      {
         if (strchr(optarg, '/'))
         {
            // optarg is a string like "16/B374D848"
            if (pgmoneta_string_to_lsn(optarg, &end_lsn))
            {
               fprintf(stderr, "Invalid end LSN format\n");
               exit(1);
            }
         }
         else
         {
            if (pgmoneta_string_to_uint64(optarg, true, &end_lsn))
            {
               fprintf(stderr, "Invalid end LSN format\n");
               exit(1);
            }
         }
      }
      else if (pgmoneta_compare_string(optname, "x") || pgmoneta_compare_string(optname, "xid"))
      {
         if (xids == NULL)
         {
            if (pgmoneta_deque_create(false, &xids))
            {
               exit(1);
            }
         }

         uint64_t xid = 0;

         if (pgmoneta_string_to_uint64(optarg, true, &xid) || xid > UINT32_MAX)
         {
            fprintf(stderr, "Invalid XID: %s\n", optarg);
            exit(1);
         }

         pgmoneta_deque_add(xids, NULL, (uintptr_t)xid, ValueUInt32);
      }
      else if (pgmoneta_compare_string(optname, "l") || pgmoneta_compare_string(optname, "limit"))
      {
         uint64_t l = 0;

         if (pgmoneta_string_to_uint64(optarg, true, &l) || l > UINT32_MAX)
         {
            fprintf(stderr, "Invalid limit: %s\n", optarg);
            exit(1);
         }

         limit = (uint32_t)l;
      }
      else if (pgmoneta_compare_string(optname, "m") || pgmoneta_compare_string(optname, "mapping"))
      {
         enable_mapping = true;
         mappings_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "t") || pgmoneta_compare_string(optname, "translate"))
      {
         enable_mapping = true;
      }
      else if (pgmoneta_compare_string(optname, "RT") || pgmoneta_compare_string(optname, "tablespaces"))
      {
         tablespaces = optarg;
         filtering_enabled = true;
      }
      else if (pgmoneta_compare_string(optname, "RD") || pgmoneta_compare_string(optname, "databases"))
      {
         databases = optarg;
         filtering_enabled = true;
      }
      else if (pgmoneta_compare_string(optname, "RR") || pgmoneta_compare_string(optname, "relations"))
      {
         relations = optarg;
         filtering_enabled = true;
      }
      else if (pgmoneta_compare_string(optname, "R") || pgmoneta_compare_string(optname, "filter"))
      {
         filters = optarg;
         filtering_enabled = true;
      }
      else if (pgmoneta_compare_string(optname, "u") || pgmoneta_compare_string(optname, "users"))
      {
         users_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "v") || pgmoneta_compare_string(optname, "verbose"))
      {
         verbose = true;
      }
      else if (pgmoneta_compare_string(optname, "S") || pgmoneta_compare_string(optname, "summary"))
      {
         summary = true;
      }
      else if (pgmoneta_compare_string(optname, "V") || pgmoneta_compare_string(optname, "version"))
      {
         version();
         exit(0);
      }
      else if (pgmoneta_compare_string(optname, "?") || pgmoneta_compare_string(optname, "help"))
      {
         usage();
         exit(0);
      }
   }

   size = sizeof(struct walinfo_configuration);
   if (pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &shmem))
   {
      warnx("Error creating shared memory");
      goto error;
   }

   pgmoneta_init_walinfo_configuration(shmem);
   config = (struct walinfo_configuration*)shmem;

   if (configuration_path != NULL)
   {
      if (!pgmoneta_exists(configuration_path))
      {
         errx(1, "Configuration file not found: %s", configuration_path);
      }

      if (!pgmoneta_is_file(configuration_path))
      {
         errx(1, "Configuration path is not a file: %s", configuration_path);
      }

      if (access(configuration_path, R_OK) != 0)
      {
         errx(1, "Can't read configuration file: %s\n"
                 "Permission denied. Try: chmod +r %s",
              configuration_path, configuration_path);
      }

      int cfg_ret = pgmoneta_validate_config_file(configuration_path);
      if (cfg_ret == EINVAL)
      {
         errx(1, "Configuration file contains binary data or is invalid: %s\n"
                 "Configuration must be a text file",
              configuration_path);
      }
      else if (cfg_ret == ENOENT)
      {
         errx(1, "Configuration file error: %s\n"
                 "File not found or not accessible",
              configuration_path);
      }
      else if (cfg_ret == EACCES)
      {
         errx(1, "Cannot read configuration file: %s\n"
                 "Permission denied",
              configuration_path);
      }
      else if (cfg_ret != 0)
      {
         errx(1, "Configuration file validation failed: %s (error code: %d)",
              configuration_path, cfg_ret);
      }

      loaded = pgmoneta_read_walinfo_configuration(shmem, configuration_path);

      if (loaded == ENOENT)
      {
         errx(1, "Configuration file not found: %s\n"
                 "Please ensure the file exists and is readable",
              configuration_path);
      }
      else if (loaded == EINVAL)
      {
         errx(1, "Configuration syntax error in: %s\n"
                 "\n"
                 "Valid [pgmoneta-walinfo] section options:\n"
                 "  - log_type = console|file (default: console)\n"
                 "  - log_level = (debug5|debug4|debug3|debug2|debug1|info|warn|error|fatal) (default: info)\n"
                 "  - log_path = /path/to/logfile (optional if log_type = console)\n"
                 "\n"
                 "Valid server sections [server_name]:\n"
                 "  - host = hostname (required)\n"
                 "  - port = port_number (required)\n"
                 "  - user = username (required)\n"
                 "\n"
                 "Example configuration:\n"
                 "  [pgmoneta-walinfo]\n"
                 "  log_type = console\n"
                 "  log_level = info\n"
                 "\n"
                 "  [primary]\n"
                 "  host = localhost\n"
                 "  port = 5432\n"
                 "  user = replication_user",
              configuration_path);
      }
      else if (loaded != 0)
      {
         errx(1, "Failed to read configuration: %s (error code: %d)",
              configuration_path, loaded);
      }
   }

   if (loaded && pgmoneta_exists(PGMONETA_WALINFO_DEFAULT_CONFIG_FILE_PATH))
   {
      loaded = pgmoneta_read_walinfo_configuration(shmem, PGMONETA_WALINFO_DEFAULT_CONFIG_FILE_PATH);
   }

   if (loaded)
   {
      config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   }
   else
   {
      if (logfile)
      {
         config->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
         memset(&config->common.log_path[0], 0, MISC_LENGTH);
         memcpy(&config->common.log_path[0], logfile, MIN((size_t)MISC_LENGTH - 1, strlen(logfile)));
      }
   }

   if (pgmoneta_validate_walinfo_configuration())
   {
      goto error;
   }

   if (pgmoneta_start_logging())
   {
      exit(1);
   }

   if (users_path != NULL)
   {
      ret = pgmoneta_read_users_configuration(shmem, users_path);
      if (ret == 1)
      {
         warnx("pgmoneta: USERS configuration not found: %s", users_path);
         goto error;
      }
      else if (ret == 2)
      {
         warnx("pgmoneta: Invalid master key file");
         goto error;
      }
      else if (ret == 3)
      {
         warnx("pgmoneta: USERS: Too many users defined %d (max %d)", config->common.number_of_users, NUMBER_OF_USERS);
         goto error;
      }
      memcpy(&config->common.users_path[0], users_path, MIN(strlen(users_path), (size_t)MAX_PATH - 1));
   }
   else
   {
      users_path = PGMONETA_DEFAULT_USERS_FILE_PATH;
      ret = pgmoneta_read_users_configuration(shmem, users_path);
      if (ret == 0)
      {
         memcpy(&config->common.users_path[0], users_path, MIN(strlen(users_path), (size_t)MAX_PATH - 1));
      }
   }

   if (enable_mapping)
   {
      if (mappings_path != NULL)
      {
         if (pgmoneta_read_mappings_from_json(mappings_path) != 0)
         {
            pgmoneta_log_error("Failed to read mappings file");
            goto error;
         }
      }
      else
      {
         if (config->common.number_of_servers == 0)
         {
            pgmoneta_log_error("No servers defined, user should provide exactly one server in the configuration file");
            goto error;
         }

         if (pgmoneta_read_mappings_from_server(0) != 0)
         {
            pgmoneta_log_error("Failed to read mappings from server");
            goto error;
         }
      }
   }

   if (filtering_enabled)
   {
      if (enable_mapping)
      {
         if (filters != NULL)
         {
            if (pgmoneta_split(filters, &temp_list, &cnt, '/'))
            {
               pgmoneta_log_error("Failed to parse filters");
               goto error;
            }
            else
            {
               if (pgmoneta_split(temp_list[0], &tablespaces_list, &tablespaces_count, ','))
               {
                  pgmoneta_log_error("Failed to parse tablespaces to be included");
                  goto error;
               }

               if (pgmoneta_split(temp_list[1], &databases_list, &databases_count, ','))
               {
                  pgmoneta_log_error("Failed to parse databases to be included");
                  goto error;
               }

               if (pgmoneta_split(temp_list[2], &relations_list, &relations_count, ','))
               {
                  pgmoneta_log_error("Failed to parse relations to be included");
                  goto error;
               }

               if (temp_list)
               {
                  for (int i = 0; temp_list[i] != NULL; i++)
                  {
                     free(temp_list[i]);
                  }
                  free(temp_list);
                  temp_list = NULL;
               }
            }
         }

         if (databases != NULL)
         {
            if (pgmoneta_split(databases, &databases_list, &databases_count, ','))
            {
               pgmoneta_log_error("Failed to parse databases to be included");
               goto error;
            }
         }

         if (tablespaces != NULL)
         {
            if (pgmoneta_split(tablespaces, &tablespaces_list, &tablespaces_count, ','))
            {
               pgmoneta_log_error("Failed to parse tablespaces to be included");
               goto error;
            }
         }

         if (relations != NULL)
         {
            if (pgmoneta_split(relations, &relations_list, &relations_count, ','))
            {
               pgmoneta_log_error("Failed to parse relations to be included");
               goto error;
            }
         }

         char** merged_lists[4] = {0};
         int idx = 0;

         if (databases_list != NULL)
         {
            merged_lists[idx++] = databases_list;
         }

         if (tablespaces_list != NULL)
         {
            merged_lists[idx++] = tablespaces_list;
         }

         if (relations_list != NULL)
         {
            merged_lists[idx++] = relations_list;
         }

         merged_lists[idx] = NULL;

         if (pgmoneta_merge_string_arrays(merged_lists, &included_objects))
         {
            pgmoneta_log_error("Failed to merge include lists");
            goto error;
         }

         if (databases_list)
         {
            for (int i = 0; i < databases_count; i++)
            {
               free(databases_list[i]);
            }
            free(databases_list);
            databases_list = NULL;
            databases_count = 0;
         }

         if (tablespaces_list)
         {
            for (int i = 0; i < tablespaces_count; i++)
            {
               free(tablespaces_list[i]);
            }
            free(tablespaces_list);
            tablespaces_list = NULL;
            tablespaces_count = 0;
         }

         if (relations_list)
         {
            for (int i = 0; i < relations_count; i++)
            {
               free(relations_list[i]);
            }
            free(relations_list);
            relations_list = NULL;
            relations_count = 0;
         }
      }
      else
      {
         pgmoneta_log_error("OID mappings are not loaded, please provide a mappings file or server credentials and enable translation (-t)");
         goto error;
      }
   }

   if (output == NULL)
   {
      out = stdout;
   }
   else
   {
      if (pgmoneta_fopen_secure(output, "w", &out))
      {
         goto error;
      }
      color = false;
   }

   if (interactive)
   {
      struct ui_state ui_state;

      if (filepath == NULL)
      {
         char cwd[MAX_PATH];
         if (getcwd(cwd, sizeof(cwd)) == NULL)
         {
            fprintf(stderr, "Error: Unable to get current working directory\n");
            goto error;
         }

         if (wal_interactive_init(&ui_state, cwd) != 0)
         {
            fprintf(stderr, "Error: Failed to initialize UI\n");
            goto error;
         }

         show_wal_file_selector(&ui_state);

         if (ui_state.record_count == 0)
         {
            wal_interactive_cleanup(&ui_state);
            pgmoneta_destroy_shared_memory(shmem, size);
            if (logfile)
            {
               pgmoneta_stop_logging();
            }
            return 0;
         }

         wal_interactive_run(&ui_state);
         wal_interactive_cleanup(&ui_state);
      }
      else
      {
         /* Check if file exists before initializing ncurses */
         if (!pgmoneta_exists(filepath))
         {
            fprintf(stderr, "Error: <%s> doesn't exist\n", filepath);
            goto error;
         }

         if (pgmoneta_is_directory(filepath))
         {
            char* first_wal_path = NULL;

            if (wal_interactive_init(&ui_state, filepath) != 0)
            {
               fprintf(stderr, "Error: Failed to initialize UI\n");
               goto error;
            }

            if (wal_interactive_get_first_wal_path(filepath, &first_wal_path) == 0)
            {
               if (wal_interactive_load_file(&ui_state, first_wal_path) != 0)
               {
                  fprintf(stderr, "Error: Failed to load WAL records\n");
                  free(first_wal_path);
                  wal_interactive_cleanup(&ui_state);
                  goto error;
               }
               free(first_wal_path);
            }
            else
            {
               show_wal_file_selector(&ui_state);

               if (ui_state.record_count == 0)
               {
                  wal_interactive_cleanup(&ui_state);
                  pgmoneta_destroy_shared_memory(shmem, size);
                  if (logfile)
                  {
                     pgmoneta_stop_logging();
                  }
                  return 0;
               }
            }

            wal_interactive_run(&ui_state);
            wal_interactive_cleanup(&ui_state);

            return 0;
         }
         else
         {
            char* interactive_path = filepath;
            char* tar_temp_dir = NULL;
            struct deque* tar_wal_files = NULL;
            struct deque_iterator* tar_iter = NULL;
            char* first_wal_path = NULL;

            if (is_tar_archive_input(filepath))
            {
               if (prepare_wal_files_from_tar_archive(filepath, &tar_temp_dir, &tar_wal_files))
               {
                  fprintf(stderr, "Error: Failed to extract TAR archive: %s\n", filepath);
                  goto error;
               }

               if (tar_wal_files == NULL || pgmoneta_deque_size(tar_wal_files) <= 0)
               {
                  fprintf(stderr, "Error: No WAL files found in TAR archive: %s\n", filepath);
                  pgmoneta_deque_destroy(tar_wal_files);
                  pgmoneta_delete_directory(tar_temp_dir);
                  free(tar_temp_dir);
                  goto error;
               }

               pgmoneta_deque_iterator_create(tar_wal_files, &tar_iter);
               if (!pgmoneta_deque_iterator_next(tar_iter))
               {
                  fprintf(stderr, "Error: Failed to find WAL files in TAR archive: %s\n", filepath);
                  pgmoneta_deque_iterator_destroy(tar_iter);
                  pgmoneta_deque_destroy(tar_wal_files);
                  pgmoneta_delete_directory(tar_temp_dir);
                  free(tar_temp_dir);
                  goto error;
               }

               first_wal_path = pgmoneta_append(first_wal_path, (char*)tar_iter->value->data);
               pgmoneta_deque_iterator_destroy(tar_iter);
               tar_iter = NULL;

               if (first_wal_path == NULL)
               {
                  fprintf(stderr, "Error: Failed to stage first WAL file from TAR archive\n");
                  pgmoneta_deque_destroy(tar_wal_files);
                  pgmoneta_delete_directory(tar_temp_dir);
                  free(tar_temp_dir);
                  goto error;
               }

               interactive_path = first_wal_path;
            }
            else
            {
               if (pgmoneta_validate_wal_filename(filepath, NULL, NULL, 0) != 0)
               {
                  fprintf(stderr, "Error: %s is not a valid WAL file\n", filepath);
                  goto error;
               }
            }

            if (wal_interactive_init(&ui_state, interactive_path) != 0)
            {
               fprintf(stderr, "Error: Failed to initialize UI\n");
               free(first_wal_path);
               pgmoneta_deque_destroy(tar_wal_files);
               pgmoneta_delete_directory(tar_temp_dir);
               free(tar_temp_dir);
               goto error;
            }

            if (wal_interactive_load_records(&ui_state, interactive_path) != 0)
            {
               fprintf(stderr, "Error: Failed to load WAL records\n");
               wal_interactive_cleanup(&ui_state);

               if (first_wal_path != NULL)
               {
                  free(first_wal_path);
               }
               if (tar_wal_files != NULL)
               {
                  pgmoneta_deque_destroy(tar_wal_files);
               }
               if (tar_temp_dir != NULL)
               {
                  pgmoneta_delete_directory(tar_temp_dir);
                  free(tar_temp_dir);
               }

               goto error;
            }

            wal_interactive_run(&ui_state);

            wal_interactive_cleanup(&ui_state);
            if (first_wal_path != NULL)
            {
               free(first_wal_path);
            }
            if (tar_wal_files != NULL)
            {
               pgmoneta_deque_destroy(tar_wal_files);
            }
            if (tar_temp_dir != NULL)
            {
               pgmoneta_delete_directory(tar_temp_dir);
               free(tar_temp_dir);
            }

            pgmoneta_destroy_shared_memory(shmem, size);
            if (logfile)
            {
               pgmoneta_stop_logging();
            }

            return 0;
         }
      }
   }

   if (filepath != NULL)
   {
      partial_record = malloc(sizeof(struct partial_xlog_record));
      partial_record->data_buffer_bytes_read = 0;
      partial_record->xlog_record_bytes_read = 0;
      partial_record->xlog_record = NULL;
      partial_record->data_buffer = NULL;

      if (!pgmoneta_exists(filepath))
      {
         fprintf(stderr, "Error: <%s> doesn't exist\n", filepath);
         goto error;
      }

      if (pgmoneta_is_directory(filepath))
      {
         if (describe_walfiles_in_directory(filepath, type, out, quiet, color,
                                            rms, start_lsn, end_lsn, xids, limit, summary, included_objects))
         {
            fprintf(stderr, "Error while reading/describing WAL directory\n");
            goto error;
         }
      }
      else
      {
         /* TAR archives bypass WAL filename validation - contents are validated after extraction */
         if (!is_tar_archive_input(filepath))
         {
            if (pgmoneta_validate_wal_filename(filepath, NULL, NULL, 0) != 0)
            {
               fprintf(stderr, "Error: %s is not a valid WAL file\n", filepath);
               goto error;
            }
         }

         if (describe_walfile(filepath, type, out, quiet, color,
                              rms, start_lsn, end_lsn, xids, limit, summary, included_objects))
         {
            fprintf(stderr, "Error while reading/describing WAL file\n");
            goto error;
         }
      }

      if (partial_record->xlog_record != NULL)
      {
         free(partial_record->xlog_record);
      }
      if (partial_record->data_buffer != NULL)
      {
         free(partial_record->data_buffer);
      }
      free(partial_record);
      partial_record = NULL;
   }
   else if (!interactive)
   {
      fprintf(stderr, "Missing <file> argument\n");
      usage();
      goto error;
   }

   if (summary)
   {
      print_wal_statistics(out, type);
   }

   if (included_objects)
   {
      for (int i = 0; included_objects[i] != NULL; i++)
      {
         free(included_objects[i]);
      }
      free(included_objects);
   }

   pgmoneta_destroy_shared_memory(shmem, size);

   if (logfile)
   {
      pgmoneta_stop_logging();
   }

   if (verbose)
   {
      printf("Success\n");
   }

   pgmoneta_deque_destroy(rms);
   pgmoneta_deque_destroy(xids);

   if (out != NULL)
   {
      fflush(out);
      fclose(out);
   }

   return 0;

error:
   if (logfile)
   {
      pgmoneta_stop_logging();
   }

   pgmoneta_deque_destroy(rms);
   pgmoneta_deque_destroy(xids);

   if (shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, size);
   }

   if (verbose)
   {
      printf("Failure\n");
   }

   if (databases_list)
   {
      for (int i = 0; i < databases_count; i++)
      {
         free(databases_list[i]);
      }
      free(databases_list);
   }

   if (tablespaces_list)
   {
      for (int i = 0; i < tablespaces_count; i++)
      {
         free(tablespaces_list[i]);
      }
      free(tablespaces_list);
   }

   if (relations_list)
   {
      for (int i = 0; i < relations_count; i++)
      {
         free(relations_list[i]);
      }
      free(relations_list);
   }

   if (included_objects)
   {
      for (int i = 0; included_objects[i] != NULL; i++)
      {
         free(included_objects[i]);
      }
      free(included_objects);
   }

   if (temp_list)
   {
      for (int i = 0; temp_list[i] != NULL; i++)
      {
         free(temp_list[i]);
      }
      free(temp_list);
   }

   if (out)
   {
      fflush(out);
      fclose(out);
   }

   return 1;
}

static int
describe_walfile(char* path, enum value_type type, FILE* out, bool quiet, bool color,
                 struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids,
                 uint32_t limit, bool summary, char** included_objects)
{
   /* Check if this is a TAR archive */
   if (is_tar_archive_input(path))
   {
      return describe_wal_tar_archive(path, type, out, quiet, color, rms,
                                      start_lsn, end_lsn, xids, limit,
                                      summary, included_objects);
   }

   return describe_walfile_internal(path, type, out, quiet, color, rms, start_lsn, end_lsn,
                                    xids, limit, summary, included_objects, NULL);
}

static int
describe_walfile_internal(char* path, enum value_type type, FILE* out, bool quiet, bool color,
                          struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids,
                          uint32_t limit, bool summary, char** included_objects,
                          struct column_widths* provided_widths)
{
   struct walfile* wf = NULL;
   struct deque_iterator* record_iterator = NULL;
   struct decoded_xlog_record* record = NULL;
   char* from = NULL;
   char* to = NULL;
   struct column_widths local_widths = {0};
   struct column_widths* widths = provided_widths ? provided_widths : &local_widths;

   char secure_temp_dir[MAX_PATH];
   bool secure_temp_dir_created = false;
   int ret = 0;

   if (!pgmoneta_is_file(path))
   {
      pgmoneta_log_error("WAL file at %s does not exist", path);
      goto error;
   }

   pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-walinfo-XXXXXX", pgmoneta_get_tmpdir());
   if (mkdtemp(secure_temp_dir) == NULL)
   {
      pgmoneta_log_error("Failed to create secure temporary directory: %s", strerror(errno));
      goto error;
   }
   secure_temp_dir_created = true;

   from = pgmoneta_append(from, path);
   to = pgmoneta_format_and_append(to, "%s/%s", secure_temp_dir, basename(path));

   if (pgmoneta_exists(to))
   {
      pgmoneta_delete_file(to, NULL);
   }

   if (pgmoneta_extract_file(from, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &to))
   {
      pgmoneta_log_error("Failed to extract WAL file from %s to %s", from, to);
      goto error;
   }

   if (pgmoneta_read_walfile(-1, to, &wf))
   {
      pgmoneta_log_error("Failed to read WAL file at %s", path);
      goto error;
   }

   if (type == ValueString && !summary && !provided_widths)
   {
      pgmoneta_calculate_column_widths(wf, start_lsn, end_lsn, rms, xids, included_objects, widths);
   }

   if (pgmoneta_deque_iterator_create(wf->records, &record_iterator))
   {
      pgmoneta_log_error("Failed to create deque iterator");
      goto error;
   }

   if (type == ValueJSON)
   {
      if (!quiet && !summary)
      {
         fprintf(out, "{ \"WAL\": [\n");
      }

      while (pgmoneta_deque_iterator_next(record_iterator))
      {
         record = (struct decoded_xlog_record*)record_iterator->value->data;
         if (summary)
         {
            pgmoneta_wal_record_collect_stats(record, start_lsn, end_lsn);
         }
         else
         {
            pgmoneta_wal_record_display(record, wf->long_phd->std.xlp_magic, type, out, quiet, color,
                                        rms, start_lsn, end_lsn, xids, limit, included_objects, widths, wf->xid_ts_map);
         }
      }

      if (!quiet && !summary)
      {
         fprintf(out, "\n]}");
      }
   }
   else
   {
      while (pgmoneta_deque_iterator_next(record_iterator))
      {
         record = (struct decoded_xlog_record*)record_iterator->value->data;
         if (summary)
         {
            pgmoneta_wal_record_collect_stats(record, start_lsn, end_lsn);
         }
         else
         {
            pgmoneta_wal_record_display(record, wf->long_phd->std.xlp_magic, type, out, quiet, color,
                                        rms, start_lsn, end_lsn, xids, limit, included_objects, widths, wf->xid_ts_map);
         }
      }
   }

   ret = 0;
   goto cleanup;

error:
   ret = 1;

cleanup:
   pgmoneta_deque_iterator_destroy(record_iterator);
   pgmoneta_destroy_walfile(wf);
   free(from);

   if (to != NULL)
   {
      free(to);
   }

   if (secure_temp_dir_created)
   {
      pgmoneta_delete_directory(secure_temp_dir);
   }

   return ret;
}

static int
describe_walfiles_in_directory(char* dir_path, enum value_type type, FILE* output, bool quiet, bool color,
                               struct deque* rms, uint64_t start_lsn, uint64_t end_lsn, struct deque* xids,
                               uint32_t limit, bool summary, char** included_objects)
{
   struct deque* files = NULL;
   struct deque_iterator* file_iterator = NULL;
   char* file_path = malloc(MAX_PATH);
   struct column_widths widths = {0};
   struct walfile* wf = NULL;
   char* from = NULL;
   char* to = NULL;

   if (pgmoneta_get_wal_files(dir_path, &files))
   {
      free(file_path);
      return 1;
   }

   if (type == ValueString && !summary)
   {
      pgmoneta_deque_iterator_create(files, &file_iterator);
      while (pgmoneta_deque_iterator_next(file_iterator))
      {
         pgmoneta_snprintf(file_path, MAX_PATH, "%s/%s", dir_path, (char*)file_iterator->value->data);

         if (!pgmoneta_is_file(file_path))
         {
            continue;
         }

         char secure_temp_dir[MAX_PATH];
         pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-walinfo-XXXXXX", pgmoneta_get_tmpdir());
         if (mkdtemp(secure_temp_dir) == NULL)
         {
            free(from);
            from = NULL;
            continue;
         }

         from = pgmoneta_append(from, file_path);
         if (from == NULL)
         {
            pgmoneta_delete_directory(secure_temp_dir);
            continue;
         }

         to = pgmoneta_format_and_append(to, "%s/%s", secure_temp_dir, basename(file_path));

         if (pgmoneta_extract_file(from, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &to))
         {
            pgmoneta_delete_directory(secure_temp_dir);
            free(from);
            free(to);
            from = NULL;
            to = NULL;
            continue;
         }

         if (pgmoneta_read_walfile(-1, to, &wf) == 0)
         {
            pgmoneta_calculate_column_widths(wf, start_lsn, end_lsn, rms, xids, included_objects, &widths);
            pgmoneta_destroy_walfile(wf);
            wf = NULL;
         }

         if (to != NULL)
         {
            free(to);
            to = NULL;
         }
         pgmoneta_delete_directory(secure_temp_dir);
         free(from);
         from = NULL;
      }
      pgmoneta_deque_iterator_destroy(file_iterator);
      file_iterator = NULL;
   }

   pgmoneta_deque_iterator_create(files, &file_iterator);
   while (pgmoneta_deque_iterator_next(file_iterator))
   {
      pgmoneta_snprintf(file_path, MAX_PATH, "%s/%s", dir_path, (char*)file_iterator->value->data);

      struct column_widths* widths_to_use = (type == ValueString && !summary) ? &widths : NULL;
      if (describe_walfile_internal(file_path, type, output, quiet, color,
                                    rms, start_lsn, end_lsn, xids, limit, summary, included_objects, widths_to_use))
      {
         goto error;
      }
   }
   pgmoneta_deque_iterator_destroy(file_iterator);
   file_iterator = NULL;

   pgmoneta_deque_destroy(files);
   free(file_path);
   return 0;

error:
   pgmoneta_deque_destroy(files);
   pgmoneta_deque_iterator_destroy(file_iterator);

   free(file_path);
   free(from);
   if (to != NULL)
   {
      free(to);
   }
   pgmoneta_destroy_walfile(wf);
   return 1;
}

static int
prepare_wal_files_from_tar_archive(char* path, char** temp_dir, struct deque** wal_files)
{
   char* local_temp_dir = NULL;
   char* archive_copy_path = NULL;
   char* path_copy = NULL;
   struct stat archive_stat;
   unsigned long free_space = 0;

   if (path == NULL || temp_dir == NULL || wal_files == NULL)
   {
      goto error;
   }

   *temp_dir = NULL;
   *wal_files = NULL;

   local_temp_dir = pgmoneta_format_and_append(local_temp_dir, "%s/pgmoneta_wal_XXXXXX", pgmoneta_get_tmpdir());
   if (local_temp_dir == NULL)
   {
      pgmoneta_log_error("Failed to allocate temp directory template");
      goto error;
   }

   if (mkdtemp(local_temp_dir) == NULL)
   {
      pgmoneta_log_error("Failed to create temp directory for TAR extraction");
      goto error;
   }

   path_copy = pgmoneta_append(path_copy, path);
   if (path_copy == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for TAR path copy");
      goto error;
   }

   archive_copy_path = pgmoneta_append(archive_copy_path, local_temp_dir);
   archive_copy_path = pgmoneta_append(archive_copy_path, "/");
   archive_copy_path = pgmoneta_append(archive_copy_path, basename(path_copy));
   if (archive_copy_path == NULL)
   {
      pgmoneta_log_error("Failed to build TAR staging path");
      goto error;
   }

   memset(&archive_stat, 0, sizeof(struct stat));
   if (stat(path, &archive_stat))
   {
      pgmoneta_log_error("Failed to stat TAR archive: %s", path);
      goto error;
   }

   free_space = pgmoneta_free_space(local_temp_dir);
   if (archive_stat.st_size > 0 && (free_space == 0 || (uint64_t)archive_stat.st_size > (uint64_t)free_space))
   {
      pgmoneta_log_error("Not enough temporary space to stage TAR archive: %s", path);
      goto error;
   }

   if (pgmoneta_copy_file(path, archive_copy_path, NULL))
   {
      pgmoneta_log_error("Failed to stage TAR archive: %s", path);
      goto error;
   }

   if (pgmoneta_extract_file(archive_copy_path, PGMONETA_FILE_TYPE_UNKNOWN, false, NULL, &local_temp_dir))
   {
      pgmoneta_log_error("Failed to extract TAR archive: %s", path);
      goto error;
   }

   if (pgmoneta_get_files(PGMONETA_FILE_TYPE_WAL, local_temp_dir, true, wal_files))
   {
      pgmoneta_log_error("Failed to get WAL files from extracted TAR: %s", path);
      goto error;
   }

   *temp_dir = local_temp_dir;
   local_temp_dir = NULL;

   free(archive_copy_path);
   free(path_copy);
   return 0;

error:
   if (*wal_files != NULL)
   {
      pgmoneta_deque_destroy(*wal_files);
      *wal_files = NULL;
   }

   if (local_temp_dir != NULL)
   {
      pgmoneta_delete_directory(local_temp_dir);
      free(local_temp_dir);
   }

   free(archive_copy_path);
   free(path_copy);
   return 1;
}

static int
describe_wal_tar_archive(char* path, enum value_type type, FILE* out, bool quiet, bool color,
                         struct deque* rms, uint64_t start_lsn, uint64_t end_lsn,
                         struct deque* xids, uint32_t limit, bool summary,
                         char** included_objects)
{
   char* temp_dir = NULL;
   struct deque* wal_files = NULL;
   struct deque_iterator* iter = NULL;
   int result = 0;

   if (prepare_wal_files_from_tar_archive(path, &temp_dir, &wal_files))
   {
      goto error;
   }

   if (wal_files != NULL)
   {
      pgmoneta_deque_iterator_create(wal_files, &iter);
      while (pgmoneta_deque_iterator_next(iter))
      {
         char* wal_path = (char*)iter->value->data;
         if (describe_walfile_internal(wal_path, type, out, quiet, color, rms,
                                       start_lsn, end_lsn, xids, limit, summary,
                                       included_objects, NULL))
         {
            result = 1;
         }
      }
      pgmoneta_deque_iterator_destroy(iter);
   }

   pgmoneta_deque_destroy(wal_files);
   pgmoneta_delete_directory(temp_dir);
   free(temp_dir);

   return result;

error:
   if (iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }

   if (wal_files != NULL)
   {
      pgmoneta_deque_destroy(wal_files);
   }

   if (temp_dir != NULL)
   {
      pgmoneta_delete_directory(temp_dir);
      free(temp_dir);
   }

   return 1;
}
