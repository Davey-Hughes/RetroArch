/* Save items in the shipping frontend: load and unload order.
 *
 * This links the real retroarch.c and loads save_core, a core with two
 * frontend-owned items that logs every call it gets.
 *
 * Lanes:
 *  load    the item's file is read before loaded(), each item is told
 *          before the first retro_run(), one with no file too.
 *  switch  loading other content writes the first content's items after
 *          its retro_unload_game() and before the next retro_load_game(),
 *          what the core wrote while unloading included for an item
 *          flagged UNLOAD_WRITES and left out for one that is not; an
 *          item nothing wrote gets no file.
 *  late    an item the core registers mid-game, its file already on
 *          disk, is filled from that file and told through loaded(),
 *          once, outside the registering call and before the next shown
 *          retro_run(); SAVE_FILES and the close leave the file as it
 *          was, and a change the core makes reaches it. Variants: the
 *          same id moved to another file; run-ahead on (one instance),
 *          whose own frames may make the registration.
 *  close   closing writes after retro_unload_game() and before
 *          retro_deinit().
 *  free    a core that frees an item's buffer in retro_unload_game():
 *          the close writes the image taken just before it.
 *  held    closing content whose saves are held (a cloud sync at the
 *          load) writes nothing, and makes no copy.
 *  quit    quitting with item autosave workers running writes the
 *          last images; under SANITIZER (build.sh), nothing is read
 *          after the close frees it.
 *
 * Usage: save_ordering_test <run dir>
 * The run dir is created, and emptied again at the end. On Linux
 * nothing else is written: XDG_CONFIG_HOME, which holds the recovery
 * folder, points into it, and no playlist is written. No sound, MIDI
 * or input device is opened; a build without the test drivers skips. */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <boolean.h>
#include <compat/strl.h>
#include <dynamic/dylib.h>
#include <features/features_cpu.h>
#include <file/config_file.h>
#include <file/file_path.h>
#include <lists/dir_list.h>
#include <lists/string_list.h>
#include <queues/message_queue.h>
#include <queues/task_queue.h>
#include <streams/file_stream.h>
#include <string/stdstring.h>
#include <time/rtime.h>

#include "../../../runloop.h"
#include "../../../retroarch.h"
#include "../../../save_backups.h"
#include "../../../command.h"
#include "../../../content.h"
#include "../../../configuration.h"
#include "../../../file_path_special.h"
#include "../../../paths.h"
#include "../../../frontend/frontend_driver.h"
#include "../../../tasks/task_content.h"
#include "../../../tasks/tasks_internal.h"
#include "../../../verbosity.h"

#if defined(_WIN32)
#define CORE_NAME "save_core.dll"
#elif defined(__APPLE__)
#define CORE_NAME "save_core.dylib"
#else
#define CORE_NAME "save_core.so"
#endif

#define SRM_SIZE 48
#define EEP_SIZE 8
#define CARD_SIZE 16
#define CARDS 3

static unsigned failures = 0;

#define CHECK(cond, ...) \
   do { \
      if (!(cond)) \
      { \
         fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
         fprintf(stderr, __VA_ARGS__); \
         fprintf(stderr, "\n"); \
         failures++; \
      } \
   } while (0)


typedef const char *(*core_log_t)(void);
typedef unsigned char *(*core_wram_t)(void);
typedef void (*core_late_t)(unsigned frames, const char *path,
      int after_rollback);
typedef unsigned (*core_count_t)(void);

static core_log_t   core_log;
static core_wram_t  core_wram;
static core_wram_t  core_card;
static core_late_t  core_late;
static core_count_t core_unserializes;
static size_t log_mark;
/* The late lane's files: first card, moved card, run-ahead. */
static char cards[CARDS][PATH_MAX_LENGTH];
static unsigned char card_bytes[CARDS][CARD_SIZE];
static unsigned char changed[CARD_SIZE];
static char dir[PATH_MAX_LENGTH];
static char core_path[PATH_MAX_LENGTH];
static char a_srm[PATH_MAX_LENGTH];
static char a_eep[PATH_MAX_LENGTH];
static char b_srm[PATH_MAX_LENGTH];
static char b_eep[PATH_MAX_LENGTH];
static unsigned char pattern[SRM_SIZE];

static bool content_running(void)
{
   return (content_get_flags() & CONTENT_ST_FLAG_IS_INITED)
      && runloop_state_get_ptr()->current_core_type != CORE_TYPE_DUMMY;
}

static bool switched(void)
{
   return !runloop_state_get_ptr()->content_switching
      && content_running()
      && strstr(core_log(), "load b.bin");
}

static bool b_ran(void)
{
   return strstr(core_log() + log_mark, "run\n") != NULL;
}

static bool registered(void)
{
   return strstr(core_log() + log_mark, "run after\n") != NULL;
}

static bool closed(void)
{
   return !content_running() && !runloop_state_get_ptr()->content_switching;
}

/* Passes of the frontend's main loop, until @done or 600 of them. */
static void run_until(bool (*done)(void))
{
   unsigned i;
   for (i = 0; i < 600 && !(done && done()); i++)
   {
      runloop_iterate();
      task_queue_check();
   }
}

static bool file_holds(const char *path, const unsigned char *data,
      size_t len)
{
   bool same;
   void *buf = NULL;
   int64_t n = 0;
   if (!filestream_read_file(path, &buf, &n))
      return false;
   same = n == (int64_t)len && !memcmp(buf, data, len);
   free(buf);
   return same;
}


static char ra_log[PATH_MAX_LENGTH];
static char idle_bin[PATH_MAX_LENGTH];
#ifdef HAVE_CLOUDSYNC
/* held: the next load finds a sync in flight. */
static bool sync_running;

bool __real_task_cloud_sync_in_progress(void);
bool __wrap_task_cloud_sync_in_progress(void)
{
   return sync_running || __real_task_cloud_sync_in_progress();
}
#endif

static bool mode_ran(void)
{
   return !runloop_state_get_ptr()->content_switching
      && content_running()
      && strstr(core_log() + log_mark, "run\n") != NULL;
}


/* Copies of @path in @folder for @reason, or with
 * SAVE_BACKUP_REASON_LAST for any reason but "unsaved". */
static unsigned copies_in(const char *folder, const char *path,
      enum save_backup_reason reason)
{
   size_t i;
   unsigned n               = 0;
   const char *base         = path_basename(path);
   const char *ext          = path_get_extension(path);
   size_t game_len          = strlen(base) - (*ext ? strlen(ext) + 1 : 0);
   struct string_list *list = dir_list_new(folder, NULL, false, true,
         false, false);
   for (i = 0; list && i < list->size; i++)
   {
      struct save_backup_name name;
      const char *file = path_basename(list->elems[i].data);
      if (     save_backups_parse(file, &name)
            && name.game_len == game_len
            && !strncmp(file, base, game_len)
            && string_is_equal(path_get_extension(file), ext)
            && (reason == SAVE_BACKUP_REASON_LAST
               ? name.reason != SAVE_BACKUP_UNSAVED
               : name.reason == reason))
         n++;
   }
   string_list_free(list);
   return n;
}

/* @path's copies for @reason in its copy folder (saves/backups/<rel>),
 * and its recovery files in the three places they go: beside the
 * copies, <config>/recovery and <app data>/recovery. */
static bool lane_files(const char *path, enum save_backup_reason reason,
      unsigned copies, unsigned recovered)
{
   char p[PATH_MAX_LENGTH];
   unsigned n = 0;
   if (     !save_backups_dir(p, sizeof(p), path)
         || copies_in(p, path, reason) != copies)
      return false;
   n += copies_in(p, path, SAVE_BACKUP_UNSAVED);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_CONFIG, true))
      n += copies_in(p, path, SAVE_BACKUP_UNSAVED);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_APP_DATA, true))
      n += copies_in(p, path, SAVE_BACKUP_UNSAVED);
   return n == recovered;
}

/* <dir>/<name>.<ext> */
static void lane_file(char *s, const char *name, const char *ext)
{
   char base[64];
   snprintf(base, sizeof(base), "%s.%s", name, ext);
   fill_pathname_join(s, dir, base, PATH_MAX_LENGTH);
}

/* Switches to content @bin, whose own save files are now read, and
 * runs it once. */
static void switch_to(const char *bin)
{
   content_ctx_info_t info;
   memset(&info, 0, sizeof(info));
   log_mark = strlen(core_log());
   /* A close leaves no core. */
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "%s did not start", bin);
   run_until(mode_ran);
}

/* <name>.bin, written as @bin, in its mode and run. */

/* <name>.bin, written as @bin, in its mode and run. */
static void mode_start(const char *name, char *bin)
{
   char text[32];
   lane_file(bin, name, "bin");
   snprintf(text, sizeof(text), "mode:%s", name);
   filestream_write_file(bin, text, strlen(text));
   switch_to(bin);
   CHECK(mode_ran(), "%s did not run", name);
}

static void lane_load(void)
{
   char want[256];
   unsigned i, sum = 0;
   unsigned before = failures;
   for (i = 0; i < SRM_SIZE; i++)
      sum += pattern[i];
   snprintf(want, sizeof(want),
         "load a.bin\nloaded 0 %u\nloaded 1 0\nrun\n", sum);
   run_until(NULL);
   CHECK(content_running(), "the content did not load");
   CHECK(!strcmp(core_log(), want), "load order:\n%s\nwanted:\n%s",
         core_log(), want);
   printf("[%s] load\n", failures == before ? "ok" : "FAIL");
}

static void lane_switch(const char *b_bin)
{
   content_ctx_info_t info;
   unsigned char want[SRM_SIZE];
   unsigned before = failures;
   const char *at  = NULL;

   /* The game writes; with autosave off only the close persists it. */
   core_wram()[1] = 0x77;
   memcpy(want, pattern, sizeof(want));
   want[0] = 0x5a;
   want[1] = 0x77;

   memset(&info, 0, sizeof(info));
   CHECK(task_push_load_content_with_core(b_bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "the switch did not start");
   run_until(switched);
   CHECK(switched(), "the second content did not load");

   at = strstr(core_log(), "run\n");
   CHECK(at && !strncmp(at, "run\nunload\ndeinit\nload b.bin\ncheck 5a\n"
            "loaded 0 0\nloaded 1 0\n", 58),
         "switch order:\n%s", core_log());
   CHECK(file_holds(a_srm, want, sizeof(want)),
         "the first content's save does not hold its last bytes");
   /* eep changed only inside retro_unload_game(), unflagged. */
   CHECK(!path_is_valid(a_eep), "the unload's change to eep was written");
   printf("[%s] switch\n", failures == before ? "ok" : "FAIL");
}

/* The core registers "card" at cards[c] mid-game. */
static void late_register(const char *name, unsigned c, int after_rollback)
{
   char want[96];
   unsigned i, sum = 0;
   unsigned before = failures;
   for (i = 0; i < CARD_SIZE; i++)
      sum += card_bytes[c][i];
   snprintf(want, sizeof(want),
         "register card\nloaded 2 %u\nrun after\n", sum);
   log_mark = strlen(core_log());
   core_late(3, cards[c], after_rollback);
   run_until(registered);
   CHECK(!strcmp(core_log() + log_mark, want), "%s order:\n%s\nwanted:\n%s",
         name, core_log() + log_mark, want);
   CHECK(!memcmp(core_card(), card_bytes[c], CARD_SIZE),
         "%s: the buffer does not hold the file", name);
   CHECK(!strstr(core_log(), "loaded in set"),
         "%s: loaded() came inside SET_SAVE_INTERFACE", name);
   CHECK(file_holds(cards[c], card_bytes[c], CARD_SIZE),
         "%s: the registration changed the file", name);
   printf("[%s] late: %s\n", failures == before ? "ok" : "FAIL", name);
}

static void lane_late(void)
{
   settings_t *settings = config_get_ptr();
   unsigned before;

   /* The switch may have left the Quick Menu up; the second content's
    * first frames run before the lane starts. */
   log_mark = strlen(core_log());
   retroarch_menu_running_finished(false);
   run_until(b_ran);

   late_register("new item", 0, 0);
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(file_holds(cards[0], card_bytes[0], CARD_SIZE),
         "SAVE_FILES changed a file the core never wrote");

   late_register("moved to another file", 1, 0);

   /* The game writes: the next SAVE_FILES carries it to the file. */
   before = failures;
   core_card()[0] ^= 0xff;
   memcpy(changed, core_card(), CARD_SIZE);
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(file_holds(cards[1], changed, CARD_SIZE),
         "a change after the fill did not reach the file");
   printf("[%s] late: a change reaches the file\n",
         failures == before ? "ok" : "FAIL");

   before = core_unserializes();
   settings->bools.run_ahead_enabled            = true;
   settings->uints.run_ahead_frames             = 1;
   settings->bools.run_ahead_secondary_instance = false;
   late_register("run-ahead", 2, 1);
   CHECK(core_unserializes() > before, "run-ahead did not run");
   settings->bools.run_ahead_enabled            = false;
}

static void lane_close(void)
{
   unsigned char want[SRM_SIZE];
   unsigned before = failures;
   const char *log;
   size_t len;

   memset(want, 0, sizeof(want));
   want[0] = 0x5a;
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   CHECK(closed(), "the content did not close");
   log = core_log();
   len = strlen(log);
   CHECK(len >= 14 && !strcmp(log + len - 14, "unload\ndeinit\n"),
         "close order:\n%s", log);
   /* 0x5a from the unload; 0xee would be retro_deinit's. */
   CHECK(file_holds(b_srm, want, sizeof(want)),
         "the close did not write what the unload left");
   CHECK(!path_is_valid(b_eep), "the unload's change to eep was written");
   /* The final write left the cards as their last SAVE_FILES did. */
   CHECK(file_holds(cards[0], card_bytes[0], CARD_SIZE)
         && file_holds(cards[2], card_bytes[2], CARD_SIZE),
         "the close changed a card the core never wrote");
   CHECK(file_holds(cards[1], changed, CARD_SIZE),
         "the close lost the change to the moved card");
   printf("[%s] close\n", failures == before ? "ok" : "FAIL");
}


/* The srm item's buffer is freed by retro_unload_game(): the close
 * writes the image just before it, not what the unload left there. */
static void lane_free(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned before = failures;

   lane_file(srm, "free", "srm");
   lane_file(eep, "free", "eep");
   mode_start("free", bin);
   core_wram()[2] = 0x77;
   memset(want, 0, sizeof(want));
   want[2] = 0x77;
   switch_to(idle_bin);
   CHECK(strstr(core_log() + log_mark, "load idle.bin") != NULL,
         "free: idle did not load");
   CHECK(file_holds(srm, want, sizeof(want)),
         "free: not the image before the unload");
   CHECK(!path_is_valid(eep), "free: the unload's change to eep was written");
   CHECK(lane_files(srm, SAVE_BACKUP_REASON_LAST, 0, 0), "free: files");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] free\n", failures == before ? "ok" : "FAIL");
}

#ifdef HAVE_CLOUDSYNC
static bool held_loaded(void)
{
   return !runloop_state_get_ptr()->content_switching
      && content_running()
      && strstr(core_log() + log_mark, "load held.bin");
}

/* Closing content whose saves a sync still holds: nothing is read,
 * written or copied, so the files stay as the sync leaves them. */
static void lane_held(void)
{
   content_ctx_info_t info;
   char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   unsigned before = failures;

   lane_file(bin, "held", "bin");
   lane_file(srm, "held", "srm");
   filestream_write_file(bin, "held", 4);
   filestream_write_file(srm, pattern, sizeof(pattern));
   memset(&info, 0, sizeof(info));
   log_mark     = strlen(core_log());
   sync_running = true;
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "held: did not start");
   run_until(held_loaded);
   sync_running = false;
   CHECK(held_loaded(), "held: did not load");
   CHECK(runloop_state_get_ptr()->save_load_hold != 0, "held: not held");
   CHECK(!strstr(core_log() + log_mark, "loaded")
         && !strstr(core_log() + log_mark, "run\n"),
         "held: filled or run:\n%s", core_log() + log_mark);
   /* What the core holds at the close is not the file's. */
   core_wram()[2] = 0x77;
   switch_to(idle_bin);
   CHECK(strstr(core_log() + log_mark, "unload\ndeinit\n") != NULL,
         "held: not closed:\n%s", core_log() + log_mark);
   CHECK(file_holds(srm, pattern, sizeof(pattern)), "held: written");
   CHECK(lane_files(srm, SAVE_BACKUP_REASON_LAST, 0, 0), "held: files");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] held\n", failures == before ? "ok" : "FAIL");
}
#endif

/* Quitting with item workers running: the last images are written,
 * and (under SANITIZER) nothing reads a save file's record or an item
 * buffer after the close frees it. */
static void lane_quit(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned before = failures;

   retro_time_t until;
   config_get_ptr()->uints.autosave_interval = 1;
   lane_file(srm, "quit", "srm");
   mode_start("quit", bin);
   /* The item's worker writes a change within its interval. */
   core_wram()[3] = 0x31;
   memset(want, 0, sizeof(want));
   want[3] = 0x31;
   until = cpu_features_get_time_usec() + 10000000;
   while (     !file_holds(srm, want, sizeof(want))
         && cpu_features_get_time_usec() < until)
      run_until(NULL);
   CHECK(file_holds(srm, want, sizeof(want)), "quit: no worker wrote");
   core_wram()[4] = 0x32;
   want[0] = 0x5a;
   want[4] = 0x32;
   retroarch_ctl(RARCH_CTL_MAIN_DEINIT, NULL);
   CHECK(!strcmp(core_log() + strlen(core_log()) - 14, "unload\ndeinit\n"),
         "quit: close order:\n%s", core_log());
   CHECK(file_holds(srm, want, sizeof(want)), "quit: not the last image");
   CHECK(lane_files(srm, SAVE_BACKUP_REASON_LAST, 0, 0), "quit: files");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] quit\n", failures == before ? "ok" : "FAIL");
}

/* What the lanes leave in the run dir besides their own files. */
static void lanes_cleanup(void)
{
   static const char *const files[] = { "idle.srm", "save_folders.json",
      NULL };
   static char p[PATH_MAX_LENGTH];
   unsigned i;
   filestream_delete(idle_bin);
   for (i = 0; files[i]; i++)
   {
      fill_pathname_join(p, dir, files[i], sizeof(p));
      filestream_delete(p);
   }
   fill_pathname_join(p, dir, SAVE_BACKUPS_DIR, sizeof(p));
   path_rmdir(p);
}

int main(int argc, char *argv[])
{
   static char cfg_path[PATH_MAX_LENGTH];
   static char a_bin[PATH_MAX_LENGTH];
   static char b_bin[PATH_MAX_LENGTH];
   static char text[PATH_MAX_LENGTH + 16];
   static char log_arg[PATH_MAX_LENGTH + 16];
   static char app_cfg[PATH_MAX_LENGTH];
   char *rarch_argv[8];
   int rarch_argc = 0;
   unsigned i;
   dylib_t lib;
   FILE *f;

#ifndef HAVE_TEST_DRIVERS
   /* The "null" joypad driver has no init: the first that opens,
    * udev's included, would be used. */
   printf("[skip] save_ordering_test: needs the test drivers\n");
   return 0;
#endif
   if (argc < 2)
   {
      fprintf(stderr, "usage: save_ordering_test <run dir>\n");
      return 2;
   }
   strlcpy(dir, argv[1], sizeof(dir));
   if (!path_mkdir(dir))
      return 1;
   path_resolve_realpath(dir, sizeof(dir), true);

   /* save_core sits next to the harness. Held open here too, so its
    * log outlives each retro_deinit(). */
   fill_pathname_basedir(core_path, argv[0], sizeof(core_path));
   fill_pathname_join(core_path, core_path, CORE_NAME, sizeof(core_path));
   path_resolve_realpath(core_path, sizeof(core_path), true);
   if (     !(lib = dylib_load(core_path))
         || !(core_log  = (core_log_t)dylib_proc(lib, "save_core_log"))
         || !(core_wram = (core_wram_t)dylib_proc(lib, "save_core_wram"))
         || !(core_card = (core_wram_t)dylib_proc(lib, "save_core_card"))
         || !(core_late = (core_late_t)dylib_proc(lib,
               "save_core_late_register"))
         || !(core_unserializes = (core_count_t)dylib_proc(lib,
               "save_core_unserializes")))
   {
      fprintf(stderr, "FAIL: cannot load %s\n", core_path);
      return 1;
   }

   fill_pathname_join(a_bin, dir, "a.bin", sizeof(a_bin));
   fill_pathname_join(b_bin, dir, "b.bin", sizeof(b_bin));
   fill_pathname_join(a_srm, dir, "a.srm", sizeof(a_srm));
   fill_pathname_join(a_eep, dir, "a.eep", sizeof(a_eep));
   fill_pathname_join(b_srm, dir, "b.srm", sizeof(b_srm));
   fill_pathname_join(b_eep, dir, "b.eep", sizeof(b_eep));
   fill_pathname_join(cfg_path, dir, "harness.cfg", sizeof(cfg_path));
   for (i = 0; i < SRM_SIZE; i++)
      pattern[i] = (unsigned char)(i ^ 0x3c);
   filestream_write_file(a_bin, "game a", 6);
   fill_pathname_join(idle_bin, dir, "idle.bin", sizeof(idle_bin));
   filestream_write_file(idle_bin, "mode:idle", 9);
   snprintf(text, sizeof(text), "check:%s", a_srm);
   filestream_write_file(b_bin, text, strlen(text));
   filestream_write_file(a_srm, pattern, sizeof(pattern));
   for (i = 0; i < CARDS; i++)
   {
      unsigned k;
      snprintf(text, sizeof(text), "card%u.mcr", i);
      fill_pathname_join(cards[i], dir, text, sizeof(cards[i]));
      for (k = 0; k < CARD_SIZE; k++)
         card_bytes[i][k] = (unsigned char)(0x40 + i * 16 + k);
      filestream_write_file(cards[i], card_bytes[i], CARD_SIZE);
   }

   if (!(f = fopen(cfg_path, "wb")))
      return 1;
   fprintf(f, "video_driver = \"null\"\n");
   fprintf(f, "audio_driver = \"null\"\n");
   fprintf(f, "input_driver = \"null\"\n");
   fprintf(f, "input_joypad_driver = \"test\"\n");
   fprintf(f, "midi_driver = \"null\"\n");
   fprintf(f, "microphone_driver = \"null\"\n");
   fprintf(f, "menu_driver = \"rgui\"\n");
   fprintf(f, "video_threaded = \"false\"\n");
   fprintf(f, "pause_nonactive = \"false\"\n");
   fprintf(f, "config_save_on_exit = \"false\"\n");
   fprintf(f, "savefile_directory = \"%s\"\n", dir);
   fprintf(f, "savestate_directory = \"%s\"\n", dir);
   fprintf(f, "sort_savefiles_enable = \"false\"\n");
   fprintf(f, "sort_savefiles_by_content_enable = \"false\"\n");
   fprintf(f, "savestate_auto_save = \"false\"\n");
   fprintf(f, "savestate_auto_load = \"false\"\n");
   fprintf(f, "save_file_compression = \"false\"\n");
   fprintf(f, "autosave_interval = \"0\"\n");
   fprintf(f, "core_assets_directory = \"%s/assets\"\n", dir);
   fclose(f);
   fill_pathname_join(ra_log, dir, "ra.log", sizeof(ra_log));
   snprintf(log_arg, sizeof(log_arg), "--log-file=%s", ra_log);
#ifndef _WIN32
   fill_pathname_join(app_cfg, dir, "config", sizeof(app_cfg));
   setenv("XDG_CONFIG_HOME", app_cfg, 1);
#endif

   config_file_set_io_default(config_file_io_filestream());
   rtime_init();
   retroarch_config_init();
   retroarch_ctl(RARCH_CTL_STATE_FREE, NULL);
   frontend_driver_init_first(NULL);

   rarch_argv[rarch_argc++] = (char*)"retroarch";
   rarch_argv[rarch_argc++] = (char*)"--config";
   rarch_argv[rarch_argc++] = cfg_path;
   rarch_argv[rarch_argc++] = (char*)"-L";
   rarch_argv[rarch_argc++] = core_path;
   rarch_argv[rarch_argc++] = a_bin;
   rarch_argv[rarch_argc++] = (char*)"-v";
   rarch_argv[rarch_argc++] = log_arg;

   /* No playlist folder in the current directory, and no history. */
   retroarch_user_dirs_hold();
   if (!retroarch_main_init(rarch_argc, rarch_argv))
   {
      fprintf(stderr, "FAIL: retroarch_main_init failed\n");
      return 1;
   }

   lane_load();
   lane_switch(b_bin);
   lane_late();
   lane_close();
   lane_free();
#ifdef HAVE_CLOUDSYNC
   lane_held();
#endif
   /* Last: it quits. */
   lane_quit();
   lanes_cleanup();
   filestream_delete(ra_log);

   filestream_delete(a_bin);
   filestream_delete(b_bin);
   filestream_delete(a_srm);
   filestream_delete(b_srm);
   filestream_delete(cfg_path);
   for (i = 0; i < CARDS; i++)
      filestream_delete(cards[i]);
   /* The frontend's per-core folder, empty. */
   fill_pathname_join(text, dir, "save_core", sizeof(text));
   path_rmdir(text);
#ifndef _WIN32
   fill_pathname_join(text, app_cfg, "retroarch", sizeof(text));
   path_rmdir(text);
   path_rmdir(app_cfg);
#endif
   path_rmdir(dir);
   dylib_close(lib);

   if (failures)
   {
      fprintf(stderr, "FAIL save_ordering_test: %u failures\n", failures);
      return 1;
   }
   printf("save_ordering_test: all lanes pass\n");
   return 0;
}
