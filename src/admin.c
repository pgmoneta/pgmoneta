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
#include <pgmoneta.h>
#include <aes.h>
#include <cmd.h>
#include <json.h>
#include <logging.h>
#include <management.h>
#include <security.h>
#include <utils.h>
#include <value.h>
#include <utf8.h>

/* system */
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/rand.h>

#define NAME                    "admin"
#define DEFAULT_PASSWORD_LENGTH 64

static char CHARS[] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
                       'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
                       '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
                       '!', '@', '$', '%', '^', '&', '*', '(', ')', '-', '_', '=', '+', '[', '{', ']', '}', '\\', '|', ':',
                       '\'', '\"', ',', '<', '.', '>', '/', '?'};

static int master_key(char* password, bool generate_pwd, int pwd_length, int output_format);
static bool is_valid_key(char* key);
static int add_user(char* users_path, char* username, char* password, bool generate_pwd, int pwd_length, int32_t output_format);
static int update_user(char* users_path, char* username, char* password, bool generate_pwd, int pwd_length, int32_t output_format);
static int remove_user(char* users_path, char* username, int32_t output_format);
static int list_users(char* users_path, int32_t output_format);
static char* generate_password(int pwd_length);
static int create_response(char* users_path, struct json* json, struct json** response);

// clang-format off
struct pgmoneta_command command_table[] =
{
   {
      .command = "master-key",
      .subcommand = "",
      .accepted_argument_count = {0},
      .deprecated = false,
      .action = MANAGEMENT_MASTER_KEY,
      .log_message = "<master-key>",
   },
   {
      .command = "user",
      .subcommand = "add",
      .accepted_argument_count = {0},
      .deprecated = false,
      .action = MANAGEMENT_ADD_USER,
      .log_message = "<user add> [%s]",
   },
   {
      .command = "user",
      .subcommand = "edit",
      .accepted_argument_count = {0},
      .deprecated = false,
      .action = MANAGEMENT_UPDATE_USER,
      .log_message = "<user edit> [%s]",
   },
   {
      .command = "user",
      .subcommand = "del",
      .accepted_argument_count = {0},
      .deprecated = false,
      .action = MANAGEMENT_REMOVE_USER,
      .log_message = "<user del> [%s]",
   },
   {
      .command = "user",
      .subcommand = "ls",
      .accepted_argument_count = {0},
      .deprecated = false,
      .action = MANAGEMENT_LIST_USERS,
      .log_message = "<user ls>",
   },
};
// clang-format on

static void
version(void)
{
   printf("pgmoneta-admin %s\n", VERSION);
   exit(0);
}

static void
usage(void)
{
   printf("pgmoneta-admin %s\n", VERSION);
   printf("  Administration utility for pgmoneta\n");
   printf("\n");

   printf("Usage:\n");
   printf("  pgmoneta-admin [ -f FILE ] [ COMMAND ] \n");
   printf("\n");
   printf("Options:\n");
   printf("  -f, --file FILE          Set the path to a user file\n");
   printf("  -U, --user USER          Set the user name\n");
   printf("  -P, --password PASSWORD  Set the password for the user\n");
   printf("  -g, --generate           Generate a password\n");
   printf("  -l, --length             Password length\n");
   printf("  -V, --version            Display version information\n");
   printf("  -F, --format text|json   Set the output format\n");
   printf("  -?, --help               Display help\n");
   printf("\n");
   printf("Commands:\n");
   printf("  master-key               Create or update the master key\n");
   printf("  user <subcommand>        Manage a specific user, where <subcommand> can be\n");
   printf("                           - add  to add a new user\n");
   printf("                           - del  to remove an existing user\n");
   printf("                           - edit to change the password for an existing user\n");
   printf("                           - ls   to list all available users\n");
   printf("\n");
   printf("pgmoneta: %s\n", PGMONETA_HOMEPAGE);
   printf("Report bugs: %s\n", PGMONETA_ISSUES);
}

int
main(int argc, char** argv)
{
   char* username = NULL;
   char* password = NULL;
   char* file_path = NULL;
   bool generate_pwd = false;
   int pwd_length = DEFAULT_PASSWORD_LENGTH;
   size_t command_count = sizeof(command_table) / sizeof(struct pgmoneta_command);
   struct pgmoneta_parsed_command parsed = {.cmd = NULL, .args = {0}};
   int32_t output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;
   int num_results = 0;
   char* filepath = NULL;
   int optind = 0;
   int num_options = 0;

   cli_option options[] = {
      {"U", "user", true},
      {"P", "password", true},
      {"f", "file", true},
      {"g", "generate", false},
      {"l", "length", true},
      {"V", "version", false},
      {"F", "format", true},
      {"?", "help", false},
   };

   // Disable stdout buffering (i.e. write to stdout immediatelly).
   setbuf(stdout, NULL);

   num_options = sizeof(options) / sizeof(options[0]);

   cli_result results[num_options];

   num_results = cmd_parse(argc, argv, options, num_options, results, num_options, false, &filepath, &optind);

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
      else if (pgmoneta_compare_string(optname, "U") || pgmoneta_compare_string(optname, "user"))
      {
         username = optarg;
      }
      else if (pgmoneta_compare_string(optname, "P") || pgmoneta_compare_string(optname, "password"))
      {
         password = optarg;
      }
      else if (pgmoneta_compare_string(optname, "f") || pgmoneta_compare_string(optname, "file"))
      {
         file_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "g") || pgmoneta_compare_string(optname, "generate"))
      {
         generate_pwd = true;
      }
      else if (pgmoneta_compare_string(optname, "l") || pgmoneta_compare_string(optname, "length"))
      {
         char* endptr = NULL;
         long val;
         errno = 0;
         val = strtol(optarg, &endptr, 10);
         if (errno != 0 || endptr == optarg || *endptr != '\0' || val <= 0 || val > 1024)
         {
            warnx("pgmoneta-admin: Invalid password length: %s", optarg);
            exit(1);
         }
         pwd_length = (int)val;
      }
      else if (pgmoneta_compare_string(optname, "V") || pgmoneta_compare_string(optname, "version"))
      {
         version();
      }
      else if (pgmoneta_compare_string(optname, "F") || pgmoneta_compare_string(optname, "format"))
      {
         if (!strncmp(optarg, "json", MISC_LENGTH))
         {
            output_format = MANAGEMENT_OUTPUT_FORMAT_JSON;
         }
         else if (!strncmp(optarg, "text", MISC_LENGTH))
         {
            output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;
         }
         else
         {
            warnx("pgmoneta-cli: Format type is not correct");
            exit(1);
         }
      }
      else if (pgmoneta_compare_string(optname, "?") || pgmoneta_compare_string(optname, "help"))
      {
         usage();
         exit(0);
      }
   }

   if (getuid() == 0)
   {
      errx(1, "pgmoneta: Using the root account is not allowed");
   }

   if (!parse_command(argc, argv, optind, &parsed, command_table, command_count))
   {
      usage();
      goto error;
   }

   if (parsed.cmd->action == MANAGEMENT_MASTER_KEY)
   {
      if (master_key(password, generate_pwd, pwd_length, output_format))
      {
         errx(1, "Cannot generate master key");
      }
   }
   else
   {
      if (file_path == NULL)
      {
         errx(1, "Missing file argument");
      }

      if (parsed.cmd->action == MANAGEMENT_ADD_USER)
      {
         if (add_user(file_path, username, password, generate_pwd, pwd_length, output_format))
         {
            errx(1, "Error for <user add>");
         }
      }
      else if (parsed.cmd->action == MANAGEMENT_UPDATE_USER)
      {
         if (update_user(file_path, username, password, generate_pwd, pwd_length, output_format))
         {
            errx(1, "Error for <user edit>");
         }
      }
      else if (parsed.cmd->action == MANAGEMENT_REMOVE_USER)
      {
         if (remove_user(file_path, username, output_format))
         {
            errx(1, "Error for <user del>");
         }
      }
      else if (parsed.cmd->action == MANAGEMENT_LIST_USERS)
      {
         if (list_users(file_path, output_format))
         {
            errx(1, "Error for <user ls>");
         }
      }
   }

   exit(0);

error:

   exit(1);
}

static int
master_key(char* password, bool generate_pwd, int pwd_length, int32_t output_format)
{
   FILE* file = NULL;
   char buf[2 * MAX_PATH];
   char* home_dir = NULL;
   char* encoded = NULL;
   size_t encoded_length;
   char* encoded_salt = NULL;
   size_t encoded_salt_length = 0;
   struct stat st = {0};
   bool do_free = true;
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct timespec start_t;
   struct timespec end_t;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_header(MANAGEMENT_MASTER_KEY, 0, 0, output_format, false, &j))
   {
      goto error;
   }

   if (password != NULL)
   {
      do_free = false;
   }

   home_dir = pgmoneta_get_home_directory();
   if (home_dir == NULL)
   {
      char* username = pgmoneta_get_user_name();

      if (username != NULL)
      {
         warnx("No home directory for user \'%s\'", username);
      }
      else
      {
         warnx("No home directory for user running pgmoneta");
      }

      goto error;
   }

   memset(&buf, 0, sizeof(buf));
   if (pgmoneta_snprintf(&buf[0], sizeof(buf), "%s/.pgmoneta", home_dir) >= (int)sizeof(buf))
   {
      warnx("Home directory path is too long");
      goto error;
   }

   if (stat(&buf[0], &st) == -1)
   {
      mkdir(&buf[0], S_IRWXU);
   }
   else
   {
      if (S_ISDIR(st.st_mode) && st.st_mode & S_IRWXU && !(st.st_mode & S_IRWXG) && !(st.st_mode & S_IRWXO))
      {
         /* Ok */
      }
      else
      {
         warnx("Wrong permissions for ~/.pgmoneta (must be 0700)");
         goto error;
      }
   }

   memset(&buf, 0, sizeof(buf));
   if (pgmoneta_snprintf(&buf[0], sizeof(buf), "%s/.pgmoneta/master.key", home_dir) >= (int)sizeof(buf))
   {
      warnx("Home directory path is too long");
      goto error;
   }

   if (pgmoneta_exists(&buf[0]))
   {
      warnx("The file ~/.pgmoneta/master.key already exists");
      goto error;
   }

   if (stat(&buf[0], &st) == -1)
   {
      /* Ok */
   }
   else
   {
      if (S_ISREG(st.st_mode) && st.st_mode & (S_IRUSR | S_IWUSR) && !(st.st_mode & S_IRWXG) && !(st.st_mode & S_IRWXO))
      {
         /* Ok */
      }
      else
      {
         warnx("Wrong permissions for ~/.pgmoneta/master.key (must be 0600)");
         goto error;
      }
   }

   if (pgmoneta_fopen_secure(&buf[0], "w+x", &file))
   {
      warn("Could not write to master key file '%s'", &buf[0]);
      goto error;
   }

#if defined(HAVE_DARWIN) || defined(HAVE_OSX)
#define GET_ENV(name) getenv(name)
#else
#define GET_ENV(name) secure_getenv(name)
#endif

   if (password == NULL)
   {
      if (generate_pwd)
      {
         password = generate_password(pwd_length);
         do_free = true;
      }
      else
      {
         password = GET_ENV("PGMONETA_PASSWORD");

         if (password == NULL)
         {
            while (!is_valid_key(password))
            {
               if (password != NULL)
               {
                  free(password);
                  password = NULL;
               }

               printf("Master key: ");
               password = pgmoneta_get_password();
               printf("\n");
            }
         }
         else
         {
            do_free = false;
         }
      }
   }
   else
   {
      do_free = false;

      if (!is_valid_key(password))
      {
         goto error;
      }
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_create_outcome_success(j, start_t, end_t, &outcome))
   {
      goto error;
   }

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   unsigned char salt[PBKDF2_SALT_LENGTH];

   if (!RAND_bytes(salt, PBKDF2_SALT_LENGTH))
   {
      goto error;
   }

   if (pgmoneta_base64_encode(password, strlen(password), &encoded, &encoded_length))
   {
      goto error;
   }
   if (pgmoneta_base64_encode((char*)salt, PBKDF2_SALT_LENGTH, &encoded_salt, &encoded_salt_length))
   {
      goto error;
   }

   fputs(encoded, file);
   fputs("\n", file);
   fputs(encoded_salt, file);
   fputs("\n", file);

   free(encoded);
   free(encoded_salt);

   free(home_dir);

   pgmoneta_json_destroy(j);

   if (do_free)
   {
      free(password);
   }

   fflush(file);
   fclose(file);
   file = NULL;

   chmod(&buf[0], S_IRUSR | S_IWUSR);

   return 0;

error:

   free(home_dir);
   free(encoded);
   free(encoded_salt);

   if (do_free)
   {
      free(password);
   }

   if (file)
   {
      fflush(file);
      fclose(file);
      file = NULL;
   }

   pgmoneta_management_create_outcome_failure(j, 1, NAME, &outcome);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 1;
}

static bool
is_valid_key(char* key)
{
   if (!key)
   {
      return false;
   }

   // Validate key is valid UTF-8
   if (!pgmoneta_utf8_valid((const unsigned char*)key, strlen(key)))
   {
      warnx("Master key contains invalid UTF-8 sequence");
      return false;
   }

   // Check character length
   size_t char_count = pgmoneta_utf8_char_length((const unsigned char*)key, strlen(key));
   if (char_count == (size_t)-1)
   {
      warnx("Error counting UTF-8 characters in master key");
      return false;
   }

   if (char_count < MIN_MASTER_KEY_CHARS)
   {
      warnx("Master key must be at least %d characters long", MIN_MASTER_KEY_CHARS);
      return false;
   }

   if (strlen(key) >= MAX_PASSWORD_LENGTH)
   {
      warnx("Master key too long (%zu bytes). Maximum allowed: %d bytes.", strlen(key), MAX_PASSWORD_LENGTH - 1);
      return false;
   }

   return true;
}

static int
add_user(char* users_path, char* username, char* password, bool generate_pwd, int pwd_length, int output_format)
{
   FILE* users_file = NULL;
   char line[MAX_USER_LINE_LENGTH];
   char* entry = NULL;
   char* master_key = NULL;
   char* ptr = NULL;
   char* encrypted = NULL;
   int encrypted_length = 0;
   char* encoded = NULL;
   size_t encoded_length;
   char un[MAX_USERNAME_LENGTH];
   int number_of_users = 0;
   bool do_verify = true;
   char* verify = NULL;
   bool do_free = false;
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   struct timespec start_t;
   struct timespec end_t;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_header(MANAGEMENT_ADD_USER, 0, 0, output_format, false, &j))
   {
      goto error;
   }

   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;
   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      warnx("Invalid master key");
      goto error;
   }

   if (master_salt != NULL)
   {
      if (master_salt_length == PBKDF2_SALT_LENGTH)
      {
         pgmoneta_set_master_salt(master_salt);
      }
      else
      {
         warnx("Invalid master salt length");
      }
      free(master_salt);
   }

   if (password != NULL)
   {
      do_verify = false;
      do_free = false;
   }

   if (pgmoneta_fopen_secure(users_path, "a+", &users_file))
   {
      warn("Could not append to users file '%s'", users_path);
      goto error;
   }

   /* User */
   if (username == NULL)
   {
username:
      printf("User name: ");

      memset(&un, 0, sizeof(un));
      if (fgets(&un[0], sizeof(un), stdin) == NULL)
      {
         goto error;
      }
      un[strlen(un) - 1] = 0;
      username = &un[0];
   }

   if (username == NULL || strlen(username) == 0)
   {
      goto username;
   }

   /* Verify */
   while (fgets(line, sizeof(line), users_file))
   {
      ptr = strtok(line, ":");
      if (ptr == NULL)
      {
         warnx("invalid users file line while adding user");
         goto error;
      }
      if (pgmoneta_compare_string(username, ptr))
      {
         warnx("Existing user: %s", username);
         goto error;
      }

      number_of_users++;
   }

   if (ferror(users_file))
   {
      warnx("Error reading users file");
      goto error;
   }

   if (number_of_users > NUMBER_OF_USERS)
   {
      warnx("Too many users");
      goto error;
   }

   /* Password */
   if (password == NULL)
   {
password:
      if (generate_pwd)
      {
         password = generate_password(pwd_length);
         do_free = true;
         do_verify = false;
         printf("Password : %s", password);
         do_free = true;
      }
      else
      {
         password = GET_ENV("PGMONETA_PASSWORD");

         if (password == NULL)
         {
            printf("Password : ");

            password = pgmoneta_get_password();
            do_free = true;
            do_verify = true;
         }
         else
         {
            do_free = false;
            do_verify = false;
         }
      }
      printf("\n");
   }

   // Validate password is valid UTF-8
   if (!pgmoneta_utf8_valid((const unsigned char*)password, strlen(password)))
   {
      warnx("Invalid UTF-8 sequence in password");
      if (do_free)
      {
         free(password);
      }
      password = NULL;
      goto password;
   }
   // Check character length
   size_t char_count = pgmoneta_utf8_char_length((const unsigned char*)password, strlen(password));
   if (char_count == (size_t)-1)
   {
      warnx("Error counting UTF-8 characters in password");
      if (do_free)
      {
         free(password);
      }
      password = NULL;
      goto password;
   }
   if (strlen(password) >= MAX_PASSWORD_LENGTH)
   {
      warnx("Password too long (%zu bytes). Maximum allowed: %d bytes.", strlen(password), MAX_PASSWORD_LENGTH - 1);
      if (do_free)
      {
         free(password);
      }
      password = NULL;
      goto password;
   }

   if (do_verify)
   {
      printf("Verify   : ");

      if (verify != NULL)
      {
         free(verify);
         verify = NULL;
      }

      verify = pgmoneta_get_password();
      printf("\n");

      // Validate verification password is valid UTF-8
      if (!pgmoneta_utf8_valid((const unsigned char*)verify, strlen(verify)))
      {
         warnx("Invalid UTF-8 sequence in verification password. Please use valid UTF-8 encoding.");
         free(verify);
         verify = NULL;
         if (do_free)
         {
            free(password);
         }
         password = NULL;
         goto password;
      }
      // Check character count on verification password
      size_t verify_char_count = pgmoneta_utf8_char_length((const unsigned char*)verify, strlen(verify));
      if (verify_char_count == (size_t)-1)
      {
         warnx("Error counting UTF-8 characters in verification password");
         free(verify);
         verify = NULL;
         if (do_free)
         {
            free(password);
         }
         password = NULL;
         goto password;
      }
      if (strlen(verify) >= MAX_PASSWORD_LENGTH)
      {
         warnx("Verification password too long (%zu bytes). Maximum allowed: %d bytes.", strlen(verify), MAX_PASSWORD_LENGTH - 1);
         free(verify);
         verify = NULL;
         if (do_free)
         {
            free(password);
         }
         password = NULL;
         goto password;
      }
      if (strlen(password) != strlen(verify) || memcmp(password, verify, strlen(password)) != 0)
      {
         warnx("Passwords do not match");
         if (do_free)
         {
            free(password);
         }
         password = NULL;
         free(verify);
         verify = NULL;
         goto password;
      }
   }

   if (pgmoneta_encrypt(password, master_key, master_key_length, &encrypted, &encrypted_length, ENCRYPTION_AES_256_GCM))
   {
      goto error;
   }
   if (pgmoneta_base64_encode(encrypted, encrypted_length, &encoded, &encoded_length))
   {
      goto error;
   }

   entry = pgmoneta_append(entry, username);
   entry = pgmoneta_append(entry, ":");
   entry = pgmoneta_append(entry, encoded);
   entry = pgmoneta_append(entry, "\n");

   /* The stream is open in update mode. The read loop above ended at end of
    * file, which ferror() confirmed, so reposition before writing rather than
    * relying on the end-of-file exception in C11 7.21.5.3p7. */
   if (fseek(users_file, 0, SEEK_END) != 0)
   {
      goto error;
   }

   fputs(entry, users_file);

   free(entry);
   entry = NULL;
   free(master_key);
   master_key = NULL;
   free(encrypted);
   encrypted = NULL;
   free(encoded);
   encoded = NULL;
   if (do_free)
   {
      free(password);
      password = NULL;
   }
   free(verify);
   verify = NULL;

   fflush(users_file);
   fclose(users_file);
   users_file = NULL;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_create_outcome_success(j, start_t, end_t, &outcome))
   {
      goto error;
   }

   if (create_response(users_path, j, &response))
   {
      goto error;
   }

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   free(entry);
   free(master_key);
   free(encrypted);
   free(encoded);
   if (do_free)
   {
      free(password);
   }
   free(verify);

   if (users_file)
   {
      fflush(users_file);
      fclose(users_file);
      users_file = NULL;
   }

   pgmoneta_management_create_outcome_failure(j, 1, NAME, &outcome);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 1;
}

static int
update_user(char* users_path, char* username, char* password, bool generate_pwd, int pwd_length, int32_t output_format)
{
   FILE* users_file = NULL;
   FILE* users_file_tmp = NULL;
   char tmpfilename[MISC_LENGTH];
   char line[MAX_USER_LINE_LENGTH];
   char line_copy[MAX_USER_LINE_LENGTH];
   char* entry = NULL;
   char* master_key = NULL;
   char* ptr = NULL;
   char* encrypted = NULL;
   int encrypted_length = 0;
   char* encoded = NULL;
   size_t encoded_length;
   char un[MAX_USERNAME_LENGTH];
   bool found = false;
   bool do_verify = true;
   char* verify = NULL;
   bool do_free = false;
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   struct timespec start_t;
   struct timespec end_t;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_header(MANAGEMENT_UPDATE_USER, 0, 0, output_format, false, &j))
   {
      goto error;
   }

   memset(&tmpfilename, 0, sizeof(tmpfilename));

   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;
   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      warnx("Invalid master key");
      goto error;
   }

   if (master_salt != NULL)
   {
      if (master_salt_length == PBKDF2_SALT_LENGTH)
      {
         pgmoneta_set_master_salt(master_salt);
      }
      else
      {
         warnx("Invalid master salt length");
      }
      free(master_salt);
   }

   if (password != NULL)
   {
      do_verify = false;
      do_free = false;
   }

   if (pgmoneta_fopen_secure(users_path, "r", &users_file))
   {
      warnx("%s not found\n", users_path);
      goto error;
   }

   pgmoneta_snprintf(tmpfilename, sizeof(tmpfilename), "%sXXXXXX", users_path);
   int fd = mkstemp(tmpfilename);
   if (fd == -1)
   {
      warn("Could not create temporary file");
      goto error;
   }
   users_file_tmp = fdopen(fd, "w+");
   if (users_file_tmp == NULL)
   {
      warn("Could not open temporary file");
      close(fd);
      goto error;
   }

   /* User */
   if (username == NULL)
   {
username:
      printf("User name: ");

      memset(&un, 0, sizeof(un));
      if (fgets(&un[0], sizeof(un), stdin) == NULL)
      {
         goto error;
      }
      un[strlen(un) - 1] = 0;
      username = &un[0];
   }

   if (username == NULL || strlen(username) == 0)
   {
      goto username;
   }

   /* Update */
   while (fgets(line, sizeof(line), users_file))
   {
      memset(&line_copy, 0, sizeof(line_copy));
      memcpy(&line_copy, &line, strlen(line));

      ptr = strtok(line, ":");
      if (ptr == NULL)
      {
         warnx("invalid users file line while updating user");
         goto error;
      }
      if (pgmoneta_compare_string(username, ptr))
      {
         /* Password */
         if (password == NULL)
         {
password:
            if (generate_pwd)
            {
               password = generate_password(pwd_length);
               do_verify = false;
               printf("Password : %s", password);
               do_free = true;
            }
            else
            {
               password = GET_ENV("PGMONETA_PASSWORD");

               if (password == NULL)
               {
                  printf("Password : ");

                  password = pgmoneta_get_password();
                  do_free = true;
                  do_verify = true;
               }
               else
               {
                  do_free = false;
                  do_verify = false;
               }
            }
            printf("\n");
         }

         // Validate password is valid UTF-8
         if (!pgmoneta_utf8_valid((const unsigned char*)password, strlen(password)))
         {
            warnx("Invalid UTF-8 sequence in password");
            if (do_free)
            {
               free(password);
            }
            password = NULL;
            goto password;
         }
         // Check character length
         size_t char_count = pgmoneta_utf8_char_length((const unsigned char*)password, strlen(password));
         if (char_count == (size_t)-1)
         {
            warnx("Error counting UTF-8 characters in password");
            if (do_free)
            {
               free(password);
            }
            password = NULL;
            goto password;
         }
         if (strlen(password) >= MAX_PASSWORD_LENGTH)
         {
            warnx("Password too long (%zu bytes). Maximum allowed: %d bytes.", strlen(password), MAX_PASSWORD_LENGTH - 1);
            if (do_free)
            {
               free(password);
            }
            password = NULL;
            goto password;
         }

         if (do_verify)
         {
            printf("Verify   : ");

            if (verify != NULL)
            {
               free(verify);
               verify = NULL;
            }

            verify = pgmoneta_get_password();
            printf("\n");

            // Validate verification password is valid UTF-8
            if (!pgmoneta_utf8_valid((const unsigned char*)verify, strlen(verify)))
            {
               warnx("Invalid UTF-8 sequence in verification password. Please use valid UTF-8 encoding.");
               free(verify);
               verify = NULL;
               if (do_free)
               {
                  free(password);
               }
               password = NULL;
               goto password;
            }
            // Check character count on verification password
            size_t verify_char_count = pgmoneta_utf8_char_length((const unsigned char*)verify, strlen(verify));
            if (verify_char_count == (size_t)-1)
            {
               warnx("Error counting UTF-8 characters in verification password");
               free(verify);
               verify = NULL;
               if (do_free)
               {
                  free(password);
               }
               password = NULL;
               goto password;
            }
            if (strlen(verify) >= MAX_PASSWORD_LENGTH)
            {
               warnx("Verification password too long (%zu bytes). Maximum allowed: %d bytes.", strlen(verify), MAX_PASSWORD_LENGTH - 1);
               free(verify);
               verify = NULL;
               if (do_free)
               {
                  free(password);
               }
               password = NULL;
               goto password;
            }
            if (strlen(password) != strlen(verify) || memcmp(password, verify, strlen(password)) != 0)
            {
               warnx("Passwords do not match");
               if (do_free)
               {
                  free(password);
               }
               password = NULL;
               free(verify);
               verify = NULL;
               goto password;
            }
         }

         if (pgmoneta_encrypt(password, master_key, master_key_length, &encrypted, &encrypted_length, ENCRYPTION_AES_256_GCM))
         {
            goto error;
         }
         if (pgmoneta_base64_encode(encrypted, encrypted_length, &encoded, &encoded_length))
         {
            goto error;
         }

         memset(&line, 0, sizeof(line));
         entry = NULL;
         entry = pgmoneta_append(entry, username);
         entry = pgmoneta_append(entry, ":");
         entry = pgmoneta_append(entry, encoded);
         entry = pgmoneta_append(entry, "\n");

         fputs(entry, users_file_tmp);
         free(entry);

         found = true;
      }
      else
      {
         fputs(line_copy, users_file_tmp);
      }
   }

   if (!found)
   {
      warnx("User '%s' not found", username);
      goto error;
   }

   free(master_key);
   master_key = NULL;
   free(encrypted);
   encrypted = NULL;
   free(encoded);
   encoded = NULL;
   if (do_free)
   {
      free(password);
      password = NULL;
   }
   free(verify);
   verify = NULL;

   fclose(users_file);
   users_file = NULL;
   fflush(users_file_tmp);
   fclose(users_file_tmp);
   users_file_tmp = NULL;

   rename(tmpfilename, users_path);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_create_outcome_success(j, start_t, end_t, &outcome))
   {
      goto error;
   }

   if (create_response(users_path, j, &response))
   {
      goto error;
   }

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   free(master_key);
   free(encrypted);
   free(encoded);
   if (do_free)
   {
      free(password);
   }
   free(verify);

   if (users_file)
   {
      fclose(users_file);
      users_file = NULL;
   }

   if (users_file_tmp)
   {
      fflush(users_file_tmp);
      fclose(users_file_tmp);
      users_file_tmp = NULL;
   }

   if (strlen(tmpfilename) > 0)
   {
      remove(tmpfilename);
   }

   pgmoneta_management_create_outcome_failure(j, 1, NAME, &outcome);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 1;
}

static int
remove_user(char* users_path, char* username, int32_t output_format)
{
   FILE* users_file = NULL;
   FILE* users_file_tmp = NULL;
   char tmpfilename[MISC_LENGTH];
   char line[MAX_USER_LINE_LENGTH];
   char line_copy[MAX_USER_LINE_LENGTH];
   char* ptr = NULL;
   char un[MAX_USERNAME_LENGTH];
   bool found = false;
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   struct timespec start_t;
   struct timespec end_t;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_header(MANAGEMENT_REMOVE_USER, 0, 0, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_fopen_secure(users_path, "r", &users_file))
   {
      warnx("%s not found", users_path);
      goto error;
   }

   memset(&tmpfilename, 0, sizeof(tmpfilename));
   pgmoneta_snprintf(tmpfilename, sizeof(tmpfilename), "%sXXXXXX", users_path);
   int fd = mkstemp(tmpfilename);
   if (fd == -1)
   {
      warn("Could not create temporary file");
      goto error;
   }
   users_file_tmp = fdopen(fd, "w+");
   if (users_file_tmp == NULL)
   {
      warn("Could not open temporary file");
      close(fd);
      goto error;
   }

   /* User */
   if (username == NULL)
   {
username:
      printf("User name: ");

      memset(&un, 0, sizeof(un));
      if (fgets(&un[0], sizeof(un), stdin) == NULL)
      {
         goto error;
      }
      un[strlen(un) - 1] = 0;
      username = &un[0];
   }

   if (username == NULL || strlen(username) == 0)
   {
      goto username;
   }

   /* Remove */
   while (fgets(line, sizeof(line), users_file))
   {
      memset(&line_copy, 0, sizeof(line_copy));
      memcpy(&line_copy, &line, strlen(line));

      ptr = strtok(line, ":");
      if (ptr == NULL)
      {
         warnx("invalid users file line while removing user");
         goto error;
      }
      if (pgmoneta_compare_string(username, ptr))
      {
         found = true;
      }
      else
      {
         fputs(line_copy, users_file_tmp);
      }
   }

   if (!found)
   {
      warnx("User '%s' not found", username);
      goto error;
   }

   fclose(users_file);
   users_file = NULL;
   fflush(users_file_tmp);
   fclose(users_file_tmp);
   users_file_tmp = NULL;

   rename(tmpfilename, users_path);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_create_outcome_success(j, start_t, end_t, &outcome))
   {
      goto error;
   }

   if (create_response(users_path, j, &response))
   {
      goto error;
   }

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   if (users_file)
   {
      fclose(users_file);
      users_file = NULL;
   }

   if (users_file_tmp)
   {
      fflush(users_file_tmp);
      fclose(users_file_tmp);
      users_file_tmp = NULL;
   }

   if (strlen(tmpfilename) > 0)
   {
      remove(tmpfilename);
   }

   pgmoneta_management_create_outcome_failure(j, 1, NAME, &outcome);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 1;
}

static int
list_users(char* users_path, int32_t output_format)
{
   FILE* users_file = NULL;
   char line[MAX_USER_LINE_LENGTH];
   char* ptr = NULL;
   struct json* j = NULL;
   struct json* outcome = NULL;
   struct json* response = NULL;
   struct timespec start_t;
   struct timespec end_t;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_header(MANAGEMENT_LIST_USERS, 0, 0, output_format, false, &j))
   {
      goto error;
   }

   if (pgmoneta_fopen_secure(users_path, "r", &users_file))
   {
      goto error;
   }

   /* List */
   while (fgets(line, sizeof(line), users_file))
   {
      ptr = strtok(line, ":");
      if (ptr == NULL)
      {
         warnx("skipping malformed users file line while listing users");
         continue;
      }
      if (strchr(ptr, '\n'))
      {
         continue;
      }
      printf("%s\n", ptr);
   }

   fclose(users_file);
   users_file = NULL;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_create_outcome_success(j, start_t, end_t, &outcome))
   {
      goto error;
   }

   if (create_response(users_path, j, &response))
   {
      goto error;
   }

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 0;

error:

   if (users_file)
   {
      fclose(users_file);
      users_file = NULL;
   }

   pgmoneta_management_create_outcome_failure(j, 1, NAME, &outcome);

   if (output_format == MANAGEMENT_OUTPUT_FORMAT_JSON)
   {
      pgmoneta_json_print(j, FORMAT_JSON);
   }
   else
   {
      pgmoneta_json_print(j, FORMAT_TEXT);
   }

   pgmoneta_json_destroy(j);

   return 1;
}

static char*
generate_password(int pwd_length)
{
   char* pwd = NULL;
   unsigned char* random_bytes = NULL;

   pwd = malloc(pwd_length + 1);
   if (pwd == NULL)
   {
      return NULL;
   }
   memset(pwd, 0, pwd_length + 1);

   random_bytes = malloc(pwd_length);
   if (random_bytes == NULL)
   {
      free(pwd);
      return NULL;
   }

   if (RAND_bytes(random_bytes, pwd_length) != 1)
   {
      free(pwd);
      free(random_bytes);
      return NULL;
   }

   for (int i = 0; i < pwd_length; i++)
   {
      pwd[i] = CHARS[random_bytes[i] % sizeof(CHARS)];
   }
   pwd[pwd_length] = '\0';

   memset(random_bytes, 0, pwd_length);
   free(random_bytes);

   return pwd;
}

static int
create_response(char* users_path, struct json* json, struct json** response)
{
   struct json* r = NULL;
   struct json* users = NULL;
   FILE* users_file = NULL;
   char line[MAX_USER_LINE_LENGTH];
   char* ptr = NULL;

   *response = NULL;

   if (pgmoneta_json_create(&r))
   {
      goto error;
   }

   pgmoneta_json_put(json, MANAGEMENT_CATEGORY_RESPONSE, (uintptr_t)r, ValueJSON);

   if (pgmoneta_json_create(&users))
   {
      goto error;
   }

   if (pgmoneta_fopen_secure(users_path, "r", &users_file))
   {
      goto error;
   }

   while (fgets(line, sizeof(line), users_file))
   {
      ptr = strtok(line, ":");
      if (ptr == NULL)
      {
         warnx("skipping malformed users file line while creating response");
         continue;
      }
      if (strchr(ptr, '\n'))
      {
         continue;
      }
      pgmoneta_json_append(users, (uintptr_t)ptr, ValueString);
   }

   pgmoneta_json_put(r, "Users", (uintptr_t)users, ValueJSON);

   *response = r;

   return 0;

error:

   pgmoneta_json_destroy(r);

   return 1;
}
