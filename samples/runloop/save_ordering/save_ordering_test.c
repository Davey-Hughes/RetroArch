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
 *  frozen  SETs inside retro_unload_game() that change flags and drop
 *          an item change nothing: each item is written as registered
 *          when the unload began.
 *  frozen_off  the same with saves off, closed before the first frame:
 *          the flagged item's power-off write goes to a recovery file.
 *  snapflag  a SET there that flags an item, can_snapshot() false at
 *          the close's save, true at the unload start: the file gets the
 *          image taken then, and nothing goes aside.
 *  snapleave  a SET there that drops the flagged item after the
 *          power-off write, can_snapshot() false then: the final write
 *          asks, the file keeps the image taken while true at the close's
 *          save, the power-off write goes to a recovery file.
 *  layout  the item lanes, each named as it runs: legacy names
 *          (convert, refuse, reregister, fork), a file's tail (tail,
 *          exact, oldcore), items left out (conflict, issues, noget,
 *          quiet), type changes and refused sets (typechange, typewait,
 *          tpakmove, dropset, dropnow, grow, typelost, typelost_clock,
 *          typelost_clock2, typelost_job, typelost_off, typelate,
 *          typeretire), and can_snapshot (snapshot, cap).
 *  depart  a core that stops registering the item in save RAM's
 *          place: its last image is written, then save RAM over it.
 *  roots   a type change in retro_load_game(), before this content's
 *          copy folders are set: the copy lands in this content's.
 *  initname  a type named in retro_init(), another in retro_load_game():
 *          the file's bytes get their copy.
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
#include <time.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <boolean.h>
#include <compat/strl.h>
#include <dynamic/dylib.h>
#include <encodings/crc32.h>
#include <features/features_cpu.h>
#include <file/config_file.h>
#include <file/file_path.h>
#include <lists/dir_list.h>
#include <lists/string_list.h>
#include <queues/message_queue.h>
#include <queues/task_queue.h>
#include <streams/file_stream.h>
#if defined(HAVE_COMPRESSION)
#include <streams/rzip_stream.h>
#endif
#include <string/stdstring.h>
#include <time/rtime.h>
#include <vfs/vfs_implementation.h>
#include <retro_dirent.h>
#include <retro_timers.h>
#include <retro_atomic.h>
#ifdef HAVE_THREADS
#include <rthreads/rthreads.h>
#endif

#ifdef __MACH__
#include <TargetConditionals.h>
#endif

#include "../../../runloop.h"
#include "../../../retroarch.h"
#include "../../../save_backups.h"
#include "../../../save_find.h"
#include "../../../command.h"
#include "../../../content.h"
#include "../../../configuration.h"
#include "../../../defaults.h"
#include "../../../file_path_special.h"
#include "../../../paths.h"
#include "../../../playlist.h"
#include "../../../frontend/frontend_driver.h"
#include "../../../input/input_driver.h"
#include "../../../tasks/task_content.h"
#include "../../../tasks/tasks_internal.h"
#include "../../../verbosity.h"
#ifdef HAVE_MENU
#include "../../../menu/menu_cbs.h"
#include "../../../menu/menu_driver.h"
#endif
#ifdef HAVE_NETWORKING
#include "../../../network/netplay/netplay.h"
#endif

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
typedef void (*core_again_t)(void);
typedef void (*core_foreign_t)(const char *key, const char *stale_key);
typedef void (*core_busy_t)(int on);
typedef void (*core_fps_t)(double rate);
typedef void (*core_version_t)(const char *version);
typedef void (*core_cfile_cfg_t)(int flush_polls, int reload_polls,
      int reload_fail, unsigned ov_byte);

static core_log_t   core_log;
static core_wram_t  core_wram;
static core_wram_t  core_card;
static core_wram_t  core_eep;
static core_late_t  core_late;
static core_count_t core_unserializes;
static core_again_t core_again;
static core_busy_t  core_busy;
static core_count_t core_asks;
static core_count_t core_eep_ready;
static core_again_t core_snap_arm;
static core_fps_t   core_fps;
static core_busy_t  core_state_pad;
static core_version_t core_version;
static core_busy_t  core_boot_type;
static core_wram_t      core_cfile_mem;
static core_log_t       core_cfile_path;
static core_count_t     core_cfile_flushes;
static core_count_t     core_cfile_reloads;
static core_count_t     core_cfile_runs;
static core_count_t     core_runs;
static void (*core_scope_behavior)(unsigned behavior);
static core_foreign_t   core_foreign;
static core_cfile_cfg_t core_cfile_cfg;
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

/* The longest time between two runloop_iterate() returns since
 * gaps_start(), in usec */
static retro_time_t iterate_last;
static retro_time_t iterate_gap;

static void gaps_start(void)
{
   iterate_last = 0;
   iterate_gap  = 0;
}

static unsigned max_iterate_gap_ms(void)
{
   return (unsigned)(iterate_gap / 1000);
}

static void iterate_once(void)
{
   retro_time_t now;
   runloop_iterate();
   now = cpu_features_get_time_usec();
   if (iterate_last && now - iterate_last > iterate_gap)
      iterate_gap = now - iterate_last;
   iterate_last = now;
   task_queue_check();
}

/* Discovery holds the content's saves, or they load at the next pass */
static bool saves_pending(void)
{
   uint8_t hold = runloop_state_get_ptr()->save_load_hold;
   return (hold & (SAVE_LOAD_HOLD_DISCOVERY | SAVE_LOAD_HOLD_FOREIGN))
      || hold == SAVE_LOAD_HOLD_PENDING;
}

/* Passes of the frontend's main loop, until @done or 600 of them; and
 * on while saves_pending(), 10 s at most: discovery's task runs when
 * its thread is scheduled, not within a count of passes. */
static void run_until(bool (*done)(void))
{
   unsigned i       = 0;
   retro_time_t end = cpu_features_get_time_usec() + 10000000;
   for (;;)
   {
      if (saves_pending())
      {
         if (cpu_features_get_time_usec() >= end)
            break;
      }
      else if ((done && done()) || i++ >= 600)
         break;
      iterate_once();
   }
}

/* As run_until(), for up to @ms */
static void run_until_ms(bool (*done)(void), unsigned ms)
{
   retro_time_t end = cpu_features_get_time_usec() + (retro_time_t)ms * 1000;
   while (!done() && cpu_features_get_time_usec() < end)
      iterate_once();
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
/* The frontend's log and the core's when the lane's content started. */
static size_t ra_log_mark;
static size_t lane_mark;
#ifdef HAVE_CLOUDSYNC
/* held: the next load finds a sync in flight. */
static bool sync_running;

bool __real_task_cloud_sync_in_progress(void);
bool __wrap_task_cloud_sync_in_progress(void)
{
   return sync_running || __real_task_cloud_sync_in_progress();
}
#endif

/* typelost_clock: a save clock_arm() names, its recovery folders.
 * Each is written once, before clock_state names it: a worker's time()
 * may still read an older one. */
struct clock_lane
{
   char dirs[2][PATH_MAX_LENGTH];
   char base[64];
   unsigned step;
   time_t t0;
};
static struct clock_lane clock_lanes[8];
static unsigned clock_used;
/* 0: the real clock; 1 + 2 * lane: its t0; one more: a second later */
static retro_atomic_int_t clock_state;

/* @l's recovery files holding the @len bytes of @data (any, when
 * NULL); with @del, deleted. No time(): its wrap calls this. */
static unsigned clock_files(const struct clock_lane *l,
      const unsigned char *data, size_t len, bool del)
{
   unsigned i;
   unsigned n = 0;
   for (i = 0; i < 2; i++)
   {
      size_t k;
      struct string_list *list = *l->dirs[i]
         ? dir_list_new(l->dirs[i], NULL, false, true, false, false)
         : NULL;
      for (k = 0; list && k < list->size; k++)
      {
         const char *p    = list->elems[k].data;
         const char *name = path_basename(p);
         if (     strncmp(name, l->base, strlen(l->base))
               || !strstr(name, " - unsaved.")
               || string_ends_with(name, ".tmp")
               || (data && !file_holds(p, data, len)))
            continue;
         n++;
         if (del)
            filestream_delete(p);
      }
      if (list)
         string_list_free(list);
   }
   return n;
}

/* With @step, time() stands 10 s into a 30 s bucket, then a second on
 * once @step recovery files of @path (content @name) exist; else the
 * real clock. The lane, or NULL. */
static const struct clock_lane *clock_arm(const char *path,
      const char *name, unsigned step)
{
   time_t now;
   struct clock_lane *l;
   retro_atomic_store_release_int(&clock_state, 0);
   if (     !step
         || clock_used >= sizeof(clock_lanes) / sizeof(clock_lanes[0]))
      return NULL;
   l   = &clock_lanes[clock_used];
   now = time(NULL);
   if (!save_backups_place_dir(l->dirs[0], PATH_MAX_LENGTH, path,
            SAVE_BACKUPS_PLACE_CONFIG, false))
      *l->dirs[0] = '\0';
   if (!save_backups_place_dir(l->dirs[1], PATH_MAX_LENGTH, path,
            SAVE_BACKUPS_PLACE_APP_DATA, false))
      *l->dirs[1] = '\0';
   snprintf(l->base, sizeof(l->base), "%s - ", name);
   l->step = step;
   l->t0   = now - now % 30 + 10;
   retro_atomic_store_release_int(&clock_state, 1 + 2 * (int)clock_used++);
   return l;
}

time_t __real_time(time_t *t);
time_t __wrap_time(time_t *t)
{
   time_t v;
   const struct clock_lane *l;
   int state = retro_atomic_load_acquire_int(&clock_state);
   if (!state)
      return __real_time(t);
   l = &clock_lanes[(state - 1) / 2];
   if (     (state - 1) % 2 == 0
         && clock_files(l, NULL, 0, false) >= l->step
         && retro_atomic_cas_int(&clock_state, state, state + 1))
      state++;
   v = l->t0 + (state - 1) % 2;
   if (t)
      *t = v;
   return v;
}

static bool mode_ran(void)
{
   return !runloop_state_get_ptr()->content_switching
      && content_running()
      && strstr(core_log() + log_mark, "run\n") != NULL;
}


static unsigned copies_holding(const char *folder, const char *path,
      enum save_backup_reason reason, const unsigned char *data,
      size_t len);

/* copies_holding() once @n are there, 10 s at most: an unsynced save's
 * item copies are made by copy jobs. */
static unsigned copies_holding_wait(const char *folder, const char *path,
      enum save_backup_reason reason, const unsigned char *data,
      size_t len, unsigned n)
{
   unsigned i;
   unsigned got = 0;
   for (i = 0; i < 10000; i++)
   {
      if ((got = copies_holding(folder, path, reason, data, len)) >= n)
         break;
      retro_sleep(1);
   }
   return got;
}

/* file_holds() once it does, 10 s at most: an unsynced save owing a
 * copy is written by its copy job. */
static void file_holds_wait(const char *path, const unsigned char *data,
      size_t len)
{
   unsigned i;
   for (i = 0; i < 10000 && !file_holds(path, data, len); i++)
      retro_sleep(1);
}

/* SAVE_FILES until @path holds @data, 10 s at most: a save refused
 * while the file's copy job still writes is handed again by the next. */
static void save_files_wait(const char *path, const unsigned char *data,
      size_t len)
{
   unsigned i;
   for (i = 0; i < 10000; i++)
   {
      command_event(CMD_EVENT_SAVE_FILES, NULL);
      if (file_holds(path, data, len))
         break;
      retro_sleep(1);
   }
}

/* Copies of @path in @folder for @reason, or with
 * SAVE_BACKUP_REASON_LAST for any reason but "unsaved", holding @data
 * when it is not NULL. */
static unsigned copies_holding(const char *folder, const char *path,
      enum save_backup_reason reason, const unsigned char *data,
      size_t len)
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
               : name.reason == reason)
            && (!data || file_holds(list->elems[i].data, data, len)))
         n++;
   }
   string_list_free(list);
   return n;
}

static unsigned copies_in(const char *folder, const char *path,
      enum save_backup_reason reason)
{
   return copies_holding(folder, path, reason, NULL, 0);
}

/* A copy of @path for @reason in its copy folder holds @data. */
static bool copied(const char *path, enum save_backup_reason reason,
      const unsigned char *data, size_t len)
{
   char p[PATH_MAX_LENGTH];
   return save_backups_dir(p, sizeof(p), path)
      && copies_holding(p, path, reason, data, len) == 1;
}

/* Empties and removes @folder. */
static void folder_clear(const char *folder)
{
   size_t i;
   struct string_list *list = dir_list_new(folder, NULL, false, true,
         false, false);
   for (i = 0; list && i < list->size; i++)
      filestream_delete(list->elems[i].data);
   string_list_free(list);
   path_rmdir(folder);
}

/* folder_clear() of @folder and of every folder under it: the records
 * folder too. */
static void tree_clear(const char *folder)
{
   size_t i;
   struct string_list *list = dir_list_new(folder, NULL, true, true,
         false, false);
   for (i = 0; list && i < list->size; i++)
      if (path_is_directory(list->elems[i].data))
         tree_clear(list->elems[i].data);
   string_list_free(list);
   folder_clear(folder);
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
            SAVE_BACKUPS_PLACE_CONFIG, false))
      n += copies_in(p, path, SAVE_BACKUP_UNSAVED);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_APP_DATA, false))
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

static void switch_begin(const char *bin)
{
   content_ctx_info_t info;
   memset(&info, 0, sizeof(info));
   log_mark = strlen(core_log());
   /* A close leaves no core. */
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "%s did not start", bin);
}

/* Switches to content @bin, whose own save files are now read, and
 * runs it once. */
static void switch_to(const char *bin)
{
   switch_begin(bin);
   run_until(mode_ran);
}

/* As switch_to(), from the companion UI with the entry's @crc */
static void switch_to_ui(const char *bin, const char *crc)
{
   content_ctx_info_t info;
   memset(&info, 0, sizeof(info));
   log_mark = strlen(core_log());
   CHECK(task_push_load_content_with_new_core_from_companion_ui(core_path,
            bin, NULL, NULL, crc, &info, NULL, NULL),
         "%s did not start", bin);
   run_until(mode_ran);
}

/* Notes where the frontend's log ends, for log_count(). */
static void ra_log_start(void)
{
   void *buf   = NULL;
   int64_t len = 0;
   ra_log_mark = 0;
   if (filestream_read_file(ra_log, &buf, &len))
      ra_log_mark = (size_t)len;
   free(buf);
}

/* Occurrences of @needle in the frontend's log since the lane began. */
static unsigned log_count(const char *needle)
{
   unsigned n = 0;
   void *buf  = NULL;
   int64_t len;
   const char *at;
   if (     !filestream_read_file(ra_log, &buf, &len)
         || (size_t)len < ra_log_mark)
   {
      free(buf);
      return 0;
   }
   for (at = (const char*)buf + ra_log_mark; (at = strstr(at, needle));
         at++)
      n++;
   free(buf);
   return n;
}

/* <name>.bin, written as @bin, in its mode and run. */
static void mode_start(const char *name, char *bin)
{
   char text[32];
   lane_file(bin, name, "bin");
   snprintf(text, sizeof(text), "mode:%s", name);
   filestream_write_file(bin, text, strlen(text));
   ra_log_start();
   switch_to(bin);
   lane_mark = log_mark;
   CHECK(mode_ran(), "%s did not run", name);
}

/* @srm's record as save_core at @version wrote it, in @rec */
static bool record_plant(const char *srm, const char *version, char *rec)
{
   struct save_record r;
   memset(&r, 0, sizeof(r));
   r.save          = (char*)srm;
   r.core_name     = (char*)"save_core";
   r.core_version  = (char*)version;
   r.content_size  = -1;
   r.type_size     = -1;
   r.type_cut_size = -1;
   return    save_backups_record_path(rec, PATH_MAX_LENGTH, srm)
          && save_backups_record_write(rec, &r, NULL, false);
}

/* A save this core version wrote: with its record, so its first write
 * owes no core-changed copy. */
static void save_plant(const char *path, const void *data, size_t len)
{
   char rec[PATH_MAX_LENGTH];
   filestream_write_file(path, data, len);
   CHECK(record_plant(path, "1", rec), "%s: no record", path);
}

/* <name>.bin in its mode, run, then closed by switching to idle. */
static void mode_lane(const char *name)
{
   static char bin[PATH_MAX_LENGTH];
   mode_start(name, bin);
   /* A game write the close must keep. */
   core_wram()[2] = 0x77;
   switch_to(idle_bin);
   filestream_delete(bin);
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
#ifdef HAVE_MENU
   retroarch_menu_running_finished(false);
#endif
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

/* SETs inside retro_unload_game() drop srm's UNLOAD_WRITES and flag
 * eep, then drop srm before a last write to it: srm is written after
 * the unload, eep from its image before it, unchanged, so no file. */
static void lane_frozen(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned before = failures;

   lane_file(srm, "frozen", "srm");
   lane_file(eep, "frozen", "eep");
   mode_start("frozen", bin);
   core_wram()[2] = 0x77;
   memset(want, 0, sizeof(want));
   want[0] = 0x5a;
   want[1] = 0x6b;
   want[2] = 0x77;
   switch_to(idle_bin);
   CHECK(file_holds(srm, want, sizeof(want)),
         "frozen: srm not taken after the unload");
   CHECK(!path_is_valid(eep), "frozen: eep's unload change written");
   CHECK(!log_count("Unsaved progress"), "frozen: a recovery file");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] frozen\n", failures == before ? "ok" : "FAIL");
}

/* The close's image: @from, with idle's unload 0x5a and the game's
 * 0x77. */
static void after_close(unsigned char *want, const unsigned char *from)
{
   memcpy(want, from, SRM_SIZE);
   want[0] = 0x5a;
   want[2] = 0x77;
}

static void lane_layout(void)
{
   static char a[PATH_MAX_LENGTH];
   static char b[PATH_MAX_LENGTH];
   static char c[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE + 16];
   unsigned char conv[SRM_SIZE];
   unsigned char longer[SRM_SIZE + 16];
   unsigned before;
   int64_t t;

   memset(conv, 0, sizeof(conv));
   memset(conv, 0x33, 32);
   memcpy(longer, pattern, SRM_SIZE);
   memset(longer + SRM_SIZE, 0xab, 16);

   /* An old-layout file converts; the new file comes at the close and
    * the old one stays; the conversion is logged once. */
   before = failures;
   lane_file(a, "convert", "old");
   lane_file(b, "convert", "srm");
   filestream_write_file(a, pattern, SRM_SIZE);
   mode_lane("convert");
   CHECK(strstr(core_log() + lane_mark, "legacy 0 48 taken\nloaded 0 1632\n"),
         "convert:\n%s", core_log() + lane_mark);
   after_close(want, conv);
   CHECK(file_holds(b, want, SRM_SIZE), "convert: the new file");
   CHECK(file_holds(a, pattern, SRM_SIZE), "convert: the old file changed");
   CHECK(log_count("Converted \"") == 1, "convert: not logged once");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 0), "convert: files");
   filestream_delete(a);
   filestream_delete(b);
   printf("[%s] convert\n", failures == before ? "ok" : "FAIL");

   /* The first name refused, the second taken; then every name
    * refused: the item as the core left it, still told, warned once. */
   before = failures;
   lane_file(a, "refuse", "old");
   lane_file(b, "refuse", "older");
   lane_file(c, "refuse", "srm");
   filestream_write_file(a, pattern, SRM_SIZE);
   filestream_write_file(b, pattern, SRM_SIZE);
   mode_lane("refuse");
   CHECK(strstr(core_log() + lane_mark, "legacy 0 48 refused\n"
            "legacy 1 48 taken\nloaded 0 1632\n"),
         "refuse:\n%s", core_log() + lane_mark);
   CHECK(lane_files(c, SAVE_BACKUP_REASON_LAST, 0, 0), "refuse: files");
   filestream_delete(a);
   filestream_delete(b);
   filestream_delete(c);
   lane_file(a, "refuseall", "old");
   lane_file(b, "refuseall", "older");
   lane_file(c, "refuseall", "srm");
   filestream_write_file(a, pattern, SRM_SIZE);
   filestream_write_file(b, pattern, SRM_SIZE);
   mode_lane("refuseall");
   CHECK(strstr(core_log() + lane_mark, "legacy 0 48 refused\n"
            "legacy 1 48 refused\nloaded 0 0\n"),
         "refuseall:\n%s", core_log() + lane_mark);
   CHECK(log_count("could not convert") == 1, "refuseall: not warned once");
   CHECK(lane_files(c, SAVE_BACKUP_REASON_LAST, 0, 0), "refuseall: files");
   CHECK(file_holds(a, pattern, SRM_SIZE) && file_holds(b, pattern,
            SRM_SIZE), "refuseall: an old file changed");
   filestream_delete(a);
   filestream_delete(b);
   filestream_delete(c);
   printf("[%s] refuse\n", failures == before ? "ok" : "FAIL");

   /* Registered again from inside legacy_load() and loaded(): filled
    * and told once. */
   before = failures;
   lane_file(a, "reregister", "old");
   lane_file(c, "reregister", "srm");
   filestream_write_file(a, pattern, SRM_SIZE);
   mode_lane("reregister");
   CHECK(strstr(core_log() + lane_mark, "legacy 0 48 taken\nloaded 0 1632\n"
            "loaded 1 0\nrun\n"), "reregister:\n%s", core_log() + lane_mark);
   CHECK(lane_files(c, SAVE_BACKUP_REASON_LAST, 0, 0), "reregister: files");
   filestream_delete(a);
   filestream_delete(c);
   printf("[%s] reregister\n", failures == before ? "ok" : "FAIL");

   /* An earlier name newer than the own file: warned once. */
   before = failures;
   lane_file(a, "fork", "old");
   lane_file(b, "fork", "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   filestream_write_file(a, conv, SRM_SIZE);
   if (path_get_mtime(b, &t))
      path_set_mtime(a, t + 100);
   mode_lane("fork");
   CHECK(!strstr(core_log() + lane_mark, "legacy "), "fork: an old name read");
   CHECK(log_count("is newer than this one") == 1, "fork: not warned once");
   filestream_delete(a);
   filestream_delete(b);
   printf("[%s] fork\n", failures == before ? "ok" : "FAIL");

   /* The bytes past the item survive a game write and the close. */
   before = failures;
   lane_file(b, "tail", "srm");
   save_plant(b, longer, sizeof(longer));
   mode_lane("tail");
   after_close(want, pattern);
   memset(want + SRM_SIZE, 0xab, 16);
   CHECK(file_holds(b, want, sizeof(want)), "tail: the end was lost");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 0), "tail: files");
   filestream_delete(b);
   printf("[%s] tail\n", failures == before ? "ok" : "FAIL");

   /* EXACT_SIZE: cut at the close, its copy kept first, logged once. */
   before = failures;
   lane_file(b, "exact", "srm");
   filestream_write_file(b, longer, sizeof(longer));
   mode_lane("exact");
   after_close(want, pattern);
   CHECK(file_holds(b, want, SRM_SIZE), "exact: not cut");
   CHECK(copied(b, SAVE_BACKUP_CUT, longer, sizeof(longer)), "exact: no copy");
   CHECK(log_count("(cut) before writing it") == 1,
         "exact: the copy not logged once");
   CHECK(lane_files(b, SAVE_BACKUP_CUT, 1, 0)
         && lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "exact: files");
   filestream_delete(b);
   printf("[%s] exact\n", failures == before ? "ok" : "FAIL");

   /* An old core: its 32 bytes written as today (before the unload),
    * the 48 kept, warned once. */
   before = failures;
   lane_file(b, "oldcore", "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   mode_lane("oldcore");
   memcpy(want, pattern, 32);
   want[2] = 0x77;
   CHECK(file_holds(b, want, 32), "oldcore: not today's .srm");
   CHECK(copied(b, SAVE_BACKUP_CUT, pattern, SRM_SIZE), "oldcore: no copy");
   CHECK(log_count("longer than this core's save memory") == 1,
         "oldcore: not warned once");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "oldcore: files");
   filestream_delete(b);
   printf("[%s] oldcore\n", failures == before ? "ok" : "FAIL");

   /* Two writers for one file, twice: the newcomer is left out both
    * times, logged and told once; the item that held the file keeps
    * saving it. */
   before = failures;
   lane_file(b, "conflict", "srm");
   mode_lane("conflict");
   CHECK(!strstr(core_log() + lane_mark, "registration refused"),
         "conflict:\n%s", core_log() + lane_mark);
   CHECK(log_count("Item left out; it is not saved.") == 1,
         "conflict: not logged once");
   CHECK(log_count("could not be set up and is not being saved. "
            "Details are in the log.") == 1, "conflict: not told once");
   CHECK(path_is_valid(b), "conflict: the kept item not saved");
   filestream_delete(b);
   printf("[%s] conflict\n", failures == before ? "ok" : "FAIL");

   /* An item with no file is left out: the core reads why through
    * get_issues, the log names it once, the notice shows once with the
    * log hint, and the other item still saves. */
   before = failures;
   lane_file(b, "issues", "srm");
   mode_lane("issues");
   CHECK(strstr(core_log() + lane_mark, "issue 1 22 1\n") != NULL,
         "issues: get_issues:\n%s", core_log() + lane_mark);
   CHECK(log_count("save item 1 \"eep\": path = NULL: under ROOT_FRONTEND "
            "it is the extension. See libretro.h, retro_save_item::path. "
            "Item left out; it is not saved.") == 1,
         "issues: not logged once");
   CHECK(log_count("The core's save \"eep\" could not be set up and is "
            "not being saved. Details are in the log.") == 1,
         "issues: not told once");
   CHECK(path_is_valid(b), "issues: the other item not saved");
   filestream_delete(b);
   printf("[%s] issues\n", failures == before ? "ok" : "FAIL");

   /* A SET with no GET before it: logged once, and registered. */
   before = failures;
   lane_file(b, "noget", "srm");
   mode_lane("noget");
   CHECK(log_count("SET_SAVE_INTERFACE came before "
            "GET_SAVE_FRONTEND_INTERFACE") == 1, "noget: not logged once");
   CHECK(path_is_valid(b), "noget: not saved");
   filestream_delete(b);
   printf("[%s] noget\n", failures == before ? "ok" : "FAIL");
}

/* With logging off, the left-out notice still shows, once, without
 * the log hint; nothing is logged, and the other item still saves. */
static void lane_quiet(void)
{
   char b[PATH_MAX_LENGTH];
   msg_queue_entry_t e;
   unsigned shown           = 0;
   unsigned hinted          = 0;
   unsigned before          = failures;
   runloop_state_t *rs      = runloop_state_get_ptr();
   settings_t *settings     = config_get_ptr();
   bool font                = settings->bools.video_font_enable;
   /* rarch_main() sets the queue up; no frame takes notices off it. */
   runloop_msg_queue_init();
   settings->bools.video_font_enable = false;
   lane_file(b, "issues", "srm");
   verbosity_disable();
   mode_lane("issues");
   verbosity_enable();
   settings->bools.video_font_enable = font;
   while (     msg_queue_size(&rs->msg_queue)
         && msg_queue_extract(&rs->msg_queue, &e))
   {
      if (!strcmp(e.msg, "The core's save \"eep\" could not be set up "
               "and is not being saved."))
         shown++;
      if (strstr(e.msg, "Details are in the log."))
         hinted++;
   }
   runloop_msg_queue_deinit();
   rs->msg_queue_size = 0;
   CHECK(shown == 1 && hinted == 0, "quiet: told %u, with the hint %u",
         shown, hinted);
   CHECK(log_count("eep") == 0, "quiet: logged");
   CHECK(strstr(core_log() + lane_mark, "issue 1 22 1\n") != NULL,
         "quiet: get_issues:\n%s", core_log() + lane_mark);
   CHECK(path_is_valid(b), "quiet: the other item not saved");
   filestream_delete(b);
   printf("[%s] quiet\n", failures == before ? "ok" : "FAIL");
}

static const char *settle_word;

static bool settled(void)
{
   return strstr(core_log() + log_mark, settle_word) != NULL;
}

/* mode_lane(), with the game write once @word is in the core's log. */
static void mode_lane_after(const char *name, const char *word)
{
   static char bin[PATH_MAX_LENGTH];
   mode_start(name, bin);
   settle_word = word;
   run_until(settled);
   CHECK(settled(), "%s: no \"%s\"", name, word);
   core_wram()[2] = 0x77;
   switch_to(idle_bin);
   filestream_delete(bin);
}

static bool loaded_again(void)
{
   return strstr(core_log() + log_mark, "register again\n")
      && strstr(core_log() + log_mark, "loaded 1 ");
}

static void lane_layout2(void)
{
   static char b[PATH_MAX_LENGTH];
   static char c[PATH_MAX_LENGTH];
   static char bin[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned char conv[SRM_SIZE];
   char line[80];
   unsigned i, sum;
   unsigned before;

   /* Another id at item 0's file with another tag: not refused, the
    * file copied before the first write, shown once. */
   before = failures;
   lane_file(b, "typechange", "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   mode_lane_after("typechange", "run\nloaded 0 ");
   CHECK(!strstr(core_log() + lane_mark, "registration refused"),
         "typechange: refused");
   after_close(want, pattern);
   CHECK(file_holds(b, want, SRM_SIZE), "typechange: the new item");
   CHECK(copied(b, SAVE_BACKUP_CORE_CHANGED, pattern, SRM_SIZE),
         "typechange: no copy");
   CHECK(log_count("The save type of") == 1, "typechange: not shown once");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "typechange: files");
   filestream_delete(b);
   printf("[%s] typechange\n", failures == before ? "ok" : "FAIL");

   /* The same after a game write: the new item took the image still
    * waiting for the file, and the copy holds it, not the older
    * file. */
   before = failures;
   lane_file(b, "typewait", "srm");
   save_plant(b, pattern, SRM_SIZE);
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   mode_lane_after("typewait", "run\nloaded 0 ");
   after_close(want, conv);
   CHECK(file_holds(b, want, SRM_SIZE), "typewait: the new item");
   CHECK(copied(b, SAVE_BACKUP_CORE_CHANGED, conv, SRM_SIZE),
         "typewait: the copy is not the waiting image");
   CHECK(log_count("The save type of") == 1, "typewait: not shown once");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "typewait: files");
   filestream_delete(b);
   printf("[%s] typewait\n", failures == before ? "ok" : "FAIL");

   /* A cart moving port, the same tag and size under another id: the
    * record carries over, so nothing is filled or told and the change
    * made just before the move is kept; silent. */
   before = failures;
   lane_file(b, "tpakmove", "srm");
   save_plant(b, pattern, SRM_SIZE);
   mode_lane_after("tpakmove", "run again\n");
   CHECK(strstr(core_log() + lane_mark, "run\nrun again\n"),
         "tpakmove: filled again:\n%s", core_log() + lane_mark);
   after_close(want, pattern);
   want[1] = 0x44;
   CHECK(file_holds(b, want, SRM_SIZE), "tpakmove: the change lost");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 0), "tpakmove: a copy");
   CHECK(     log_count("before writing it") == 0
         && log_count("The save type of") == 0, "tpakmove: not silent");
   filestream_delete(b);
   printf("[%s] tpakmove\n", failures == before ? "ok" : "FAIL");

   /* A refused set after a game write: the ended set's image is written
    * at the next save, then save RAM, given back, over it, the longer
    * image copied first (cut); a later set is filled from the file, told
    * and written again. */
   before = failures;
   lane_file(b, "dropset", "srm");
   save_plant(b, pattern, SRM_SIZE);
   mode_start("dropset", bin);
   CHECK(strstr(core_log() + lane_mark, "run\nregistration refused\n"),
         "dropset:\n%s", core_log() + lane_mark);
   CHECK(log_count("its saves may not be written.") == 1,
         "dropset: not warned once");
   memcpy(want, pattern, SRM_SIZE);
   want[1]        = 0x44;
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(copied(b, SAVE_BACKUP_CUT, want, SRM_SIZE),
         "dropset: the ended image not kept");
   want[2] = 0x77;
   CHECK(file_holds(b, want, 32), "dropset: save RAM not written");
   CHECK(log_count("(cut) before writing it") == 1,
         "dropset: the copy not logged once");
   log_mark = strlen(core_log());
   core_again();
   run_until(loaded_again);
   for (i = 0, sum = 0; i < SRM_SIZE; i++)
      sum += want[i];
   snprintf(line, sizeof(line), "register again\nloaded 0 %u\n", sum);
   CHECK(strstr(core_log() + log_mark, line), "dropset again:\n%s",
         core_log() + log_mark);
   switch_to(idle_bin);
   want[0] = 0x5a;
   CHECK(file_holds(b, want, SRM_SIZE), "dropset: the later set");
   CHECK(lane_files(b, SAVE_BACKUP_CUT, 1, 0)
         && lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "dropset: files");
   filestream_delete(b);
   filestream_delete(bin);
   printf("[%s] dropset\n", failures == before ? "ok" : "FAIL");

   /* A refused set and the full set again in one retro_run(): the new
    * items fill from the ended set's waiting image, not the older
    * file, so the change made before the refusal is kept; warned
    * once. */
   before = failures;
   lane_file(b, "dropnow", "srm");
   save_plant(b, pattern, SRM_SIZE);
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   for (i = 0, sum = 0; i < SRM_SIZE; i++)
      sum += conv[i];
   mode_lane_after("dropnow", "registration refused\nloaded 0 ");
   snprintf(line, sizeof(line),
         "run\nregistration refused\nloaded 0 %u\n", sum);
   CHECK(strstr(core_log() + lane_mark, line), "dropnow:\n%s",
         core_log() + lane_mark);
   CHECK(log_count("its saves may not be written.") == 1,
         "dropnow: not warned once");
   after_close(want, conv);
   CHECK(file_holds(b, want, SRM_SIZE), "dropnow: the change lost");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 0), "dropnow: files");
   filestream_delete(b);
   /* The new eep took the ended set's waiting image, the load's: no
    * file for an untouched buffer. */
   lane_file(c, "dropnow", "eep");
   CHECK(!path_is_valid(c), "dropnow: a file for the untouched eep");
   filestream_delete(c);
   printf("[%s] dropnow\n", failures == before ? "ok" : "FAIL");

   /* Grown from inside loaded() during a frame-start fill: filled from
    * the kept tail and told before the core runs again. */
   before = failures;
   lane_file(b, "grow", "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   for (i = 0, sum = 0; i < SRM_SIZE; i++)
      sum += pattern[i];
   mode_lane_after("grow", "run again\n");
   snprintf(line, sizeof(line), "run\nloaded 1 0\nloaded 0 %u\nrun again\n",
         sum);
   CHECK(strstr(core_log() + lane_mark, line), "grow:\n%s",
         core_log() + lane_mark);
   after_close(want, pattern);
   CHECK(file_holds(b, want, SRM_SIZE), "grow: the tail lost");
   filestream_delete(b);
   lane_file(c, "grow", "eep2");
   filestream_delete(c);
   printf("[%s] grow\n", failures == before ? "ok" : "FAIL");
}

/* The next recovery file the frontend's log names after @at holds the
 * @data_len bytes of @data. Deleted once read, so a name given twice
 * fails the second time. */
static bool recovered(size_t *at, const unsigned char *data,
      size_t data_len)
{
   static const char key[] = "Unsaved progress: \"";
   static char p[PATH_MAX_LENGTH];
   bool ok     = false;
   void *buf   = NULL;
   int64_t len = 0;
   const char *s;
   const char *e;
   if (     filestream_read_file(ra_log, &buf, &len)
         && (size_t)len > *at
         && (s = strstr((const char*)buf + *at, key))
         && (e = strchr(s + sizeof(key) - 1, '"')))
   {
      s += sizeof(key) - 1;
      strlcpy(p, s, (size_t)(e - s) < sizeof(p)
            ? (size_t)(e - s) + 1 : sizeof(p));
      *at = (size_t)(e - (const char*)buf);
      ok  = file_holds(p, data, data_len);
      filestream_delete(p);
   }
   free(buf);
   return ok;
}

/* No copy can be made: the run dir's copy folder is a file. */
static void backups_block(bool on)
{
   char p[PATH_MAX_LENGTH];
   fill_pathname_join(p, dir, SAVE_BACKUPS_DIR, sizeof(p));
   if (on)
   {
      tree_clear(p);
      filestream_write_file(p, pattern, SRM_SIZE);
   }
   else
      filestream_delete(p);
}

static bool frozen_loaded(void)
{
   return !runloop_state_get_ptr()->content_switching
      && content_running()
      && strstr(core_log() + log_mark, "load frozen_off.bin");
}

/* frozen with no usable save folder, closed before its first frame:
 * srm's power-off write goes to a recovery file, nothing of eep. */
static void lane_frozen_off(void)
{
   content_ctx_info_t info;
   char bin[PATH_MAX_LENGTH];
   char off[PATH_MAX_LENGTH];
   char conf[DIR_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned before = failures;
   char *dir_conf  = dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED);
   size_t at;

   lane_file(bin, "frozen_off", "bin");
   /* A file: no folder can be made under it. */
   lane_file(off, "frozen_off", "dir");
   filestream_write_file(bin, "mode:frozen", 11);
   filestream_write_file(off, "x", 1);
   strlcpy(conf, dir_conf, sizeof(conf));
   fill_pathname_join(dir_conf, off, "saves", DIR_MAX_LENGTH);
   memset(&info, 0, sizeof(info));
   ra_log_start();
   at       = ra_log_mark;
   log_mark = strlen(core_log());
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "frozen_off: did not start");
   run_until(frozen_loaded);
   CHECK(frozen_loaded(), "frozen_off: did not load");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   strlcpy(dir_conf, conf, DIR_MAX_LENGTH);
   CHECK(     strstr(core_log() + log_mark, "unload\ndeinit\n")
         && !strstr(core_log() + log_mark, "run\n"),
         "frozen_off: not closed before its first frame:\n%s",
         core_log() + log_mark);
   memset(want, 0, sizeof(want));
   want[0] = 0x5a;
   want[1] = 0x6b;
   CHECK(     log_count("Unsaved progress") == 1
         && recovered(&at, want, sizeof(want)),
         "frozen_off: the power-off write not recovered alone");
   filestream_delete(bin);
   filestream_delete(off);
   printf("[%s] frozen_off\n", failures == before ? "ok" : "FAIL");
}

/* srm unflagged at the unload start, can_snapshot() false at the
 * close's save and true at the unload start; a SET in
 * retro_unload_game() flags it: the file gets the image taken at the
 * unload start, nothing is asked after it, nothing goes aside. */
static void lane_snapflag(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   unsigned char took[SRM_SIZE];
   unsigned before = failures;

   lane_file(srm, "snapflag", "srm");
   mode_start("snapflag", bin);
   core_wram()[2] = 0x77;
   core_snap_arm();
   switch_to(idle_bin);
   CHECK(strstr(core_log() + log_mark, "snap 0\nsnap 1\nunload\ndeinit\n")
         != NULL, "snapflag: can_snapshot() not asked as planned:\n%s",
         core_log() + log_mark);
   memset(took, 0, sizeof(took));
   took[2] = 0x77;
   CHECK(file_holds(srm, took, sizeof(took)),
         "snapflag: not the image taken at the unload start");
   CHECK(!log_count("Unsaved progress"), "snapflag: a recovery file");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] snapflag\n", failures == before ? "ok" : "FAIL");
}

/* srm, flagged throughout, leaves the set in a SET inside
 * retro_unload_game(), after the power-off write; can_snapshot() true
 * at the close's save, false after the unload. The final write asks:
 * the file keeps the image taken while true, the power-off write goes
 * to a recovery file. */
static void lane_snapleave(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   unsigned char took[SRM_SIZE];
   unsigned char off[SRM_SIZE];
   unsigned before = failures;
   size_t at;

   memset(took, 0, sizeof(took));
   took[2] = 0x77;
   memcpy(off, took, sizeof(off));
   off[0]  = 0x5a;
   lane_file(srm, "snapleave", "srm");
   mode_start("snapleave", bin);
   at             = ra_log_mark;
   core_wram()[2] = 0x77;
   switch_to(idle_bin);
   CHECK(strstr(core_log() + log_mark, "snap 1\nunload\nsnap 0\ndeinit\n")
         != NULL, "snapleave: can_snapshot() not asked as planned:\n%s",
         core_log() + log_mark);
   CHECK(file_holds(srm, took, sizeof(took)),
         "snapleave: not the image taken while can_snapshot said true");
   CHECK(     log_count("Unsaved progress: \"") == 1
         && recovered(&at, off, sizeof(off)),
         "snapleave: the power-off write not recovered alone");
   filestream_delete(bin);
   filestream_delete(srm);
   printf("[%s] snapleave\n", failures == before ? "ok" : "FAIL");
}

/* typewait whose copy can never be made: the file is never written
 * over, the failed copy sends the taken image to a recovery file of
 * its own, and each later write of the item's image goes to another;
 * each is named once. With @step, clock_arm()'s: the three in one
 * thinning bucket, a second apart after the @step-th. */
static void typelost_in(const char *name, unsigned step)
{
   static char b[PATH_MAX_LENGTH];
   unsigned char want[SRM_SIZE];
   unsigned char conv[SRM_SIZE];
   const struct clock_lane *l;
   unsigned before = failures;
   size_t at;

   lane_file(b, name, "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   backups_block(true);
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   l = clock_arm(b, name, step);
   CHECK(!step || l, "%s: the clock not armed", name);
   mode_lane_after(name, "run\nloaded 0 ");
   clock_arm(b, name, 0);
   backups_block(false);
   CHECK(file_holds(b, pattern, SRM_SIZE), "%s: written over", name);
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 3), "%s: files", name);
   /* The taken image's file first; then the item's at the switch's save
    * of the files, and at the final write. */
   at = ra_log_mark;
   after_close(want, conv);
   want[0] = conv[0];
   CHECK(recovered(&at, conv, SRM_SIZE), "%s: the taken image", name);
   CHECK(recovered(&at, want, SRM_SIZE), "%s: the item's image", name);
   want[0] = 0x5a;
   CHECK(recovered(&at, want, SRM_SIZE), "%s: the final image", name);
   CHECK(log_count("Unsaved progress: \"") == 3,
         "%s: not named three times", name);
   CHECK(log_count("The save type of") == 0, "%s: not silent", name);
   filestream_delete(b);
   printf("[%s] %s\n", failures == before ? "ok" : "FAIL", name);
}

static void lane_typelost(void)
{
   typelost_in("typelost", 0);
   typelost_in("typelost_clock", 1);
   typelost_in("typelost_clock2", 2);
}

/* typelost_clock with the taken image's copy left to a copy job by a
 * SAVE_FILES before the close (without threads, made there): its
 * recovery file stands in for the copy too. The clock steps at the
 * second recovery file: the one lent for the item's image, beside the
 * job's (without threads, the close's). */
static void lane_typelost_job(void)
{
   static char b[PATH_MAX_LENGTH];
   static char bin[PATH_MAX_LENGTH];
   unsigned char conv[SRM_SIZE];
   const struct clock_lane *l;
   unsigned before = failures;
#ifdef HAVE_THREADS
   unsigned i;
#endif

   lane_file(b, "typelost_job", "srm");
   filestream_write_file(b, pattern, SRM_SIZE);
   backups_block(true);
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   l = clock_arm(b, "typelost_job", 2);
   mode_start("typelost_job", bin);
   settle_word = "run\nloaded 0 ";
   run_until(settled);
   CHECK(settled(), "typelost_job: no \"%s\"", settle_word);
   command_event(CMD_EVENT_SAVE_FILES, NULL);
#ifdef HAVE_THREADS
   for (i = 0; i < 10000 && l
         && (retro_atomic_load_acquire_int(&clock_state) - 1) % 2 == 0;
         i++)
      retro_sleep(1);
   CHECK(l && (retro_atomic_load_acquire_int(&clock_state) - 1) % 2,
         "typelost_job: the copy job made no recovery file");
#endif
   core_wram()[2] = 0x77;
   switch_to(idle_bin);
   filestream_delete(bin);
   backups_block(false);
   CHECK(file_holds(b, pattern, SRM_SIZE), "typelost_job: written over");
   CHECK(l && clock_files(l, conv, SRM_SIZE, false) == 1,
         "typelost_job: the taken image is gone");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 3),
         "typelost_job: files");
   clock_arm(b, "typelost_job", 0);
   if (l)
      clock_files(l, NULL, 0, true);
   filestream_delete(b);
   printf("[%s] typelost_job\n", failures == before ? "ok" : "FAIL");
}

/* typelost with saves off (no save folder): a SAVE_FILES sends the
 * taken image to a recovery file standing in for its copy, then the
 * item's later images to others, a second later. */
static void lane_typelost_off(void)
{
   static char bin[PATH_MAX_LENGTH];
   char off[PATH_MAX_LENGTH];
   char b[PATH_MAX_LENGTH];
   char conf[DIR_MAX_LENGTH];
   unsigned char conv[SRM_SIZE];
   const struct clock_lane *l;
   char *dir_conf  = dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED);
   unsigned before = failures;

   /* A file: no folder can be made under it. */
   lane_file(off, "typelost_off", "dir");
   filestream_write_file(off, "x", 1);
   strlcpy(conf, dir_conf, sizeof(conf));
   fill_pathname_join(dir_conf, off, "saves", DIR_MAX_LENGTH);
   fill_pathname_join(b, dir_conf, "typelost_off.srm", sizeof(b));
   l = clock_arm(b, "typelost_off", 1);
   mode_start("typelost_off", bin);
   settle_word = "run\nloaded 0 ";
   run_until(settled);
   CHECK(settled(), "typelost_off: no \"%s\"", settle_word);
   memcpy(conv, core_wram(), SRM_SIZE);
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(l && clock_files(l, conv, SRM_SIZE, false) == 1,
         "typelost_off: the taken image not recovered");
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   core_wram()[3] = 0x66;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(l && clock_files(l, NULL, 0, false) == 3, "typelost_off: files");
   CHECK(l && clock_files(l, conv, SRM_SIZE, false) == 1,
         "typelost_off: the taken image is gone");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   strlcpy(dir_conf, conf, DIR_MAX_LENGTH);
   clock_arm(b, "typelost_off", 0);
   if (l)
      clock_files(l, NULL, 0, true);
   filestream_delete(bin);
   filestream_delete(off);
   printf("[%s] typelost_off\n", failures == before ? "ok" : "FAIL");
}

/* typelost_off with the type changed after a synced recovery of the
 * old item's image, the image unchanged: the copy-only image adopts
 * that file, which then stands in for its copy too. */
static void lane_typelate(void)
{
   static char bin[PATH_MAX_LENGTH];
   char off[PATH_MAX_LENGTH];
   char b[PATH_MAX_LENGTH];
   char conf[DIR_MAX_LENGTH];
   unsigned char conv[SRM_SIZE];
   const struct clock_lane *l;
   char *dir_conf  = dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED);
   bool sync       = true;
   unsigned before = failures;

   /* A file: no folder can be made under it. */
   lane_file(off, "typelate", "dir");
   filestream_write_file(off, "x", 1);
   strlcpy(conf, dir_conf, sizeof(conf));
   fill_pathname_join(dir_conf, off, "saves", DIR_MAX_LENGTH);
   fill_pathname_join(b, dir_conf, "typelate.srm", sizeof(b));
   l = clock_arm(b, "typelate", 1);
   mode_start("typelate", bin);
   core_wram()[1] = 0x44;
   memcpy(conv, core_wram(), SRM_SIZE);
   command_event(CMD_EVENT_SAVE_FILES, &sync);
   CHECK(l && clock_files(l, conv, SRM_SIZE, false) == 1,
         "typelate: the old item's image not recovered");
   core_again();
   settle_word = "moved\nloaded 0 ";
   run_until(settled);
   CHECK(settled(), "typelate: no \"%s\"", settle_word);
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, &sync);
   core_wram()[3] = 0x66;
   command_event(CMD_EVENT_SAVE_FILES, &sync);
   CHECK(l && clock_files(l, NULL, 0, false) == 3, "typelate: files");
   CHECK(l && clock_files(l, conv, SRM_SIZE, false) == 1,
         "typelate: the taken image is gone");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   strlcpy(dir_conf, conf, DIR_MAX_LENGTH);
   clock_arm(b, "typelate", 0);
   if (l)
      clock_files(l, NULL, 0, true);
   filestream_delete(bin);
   filestream_delete(off);
   printf("[%s] typelate\n", failures == before ? "ok" : "FAIL");
}

/* typeretire waits for the old item's last image in its file, then for
 * a few frames. */
static const char *retire_path;
static const unsigned char *retire_image;
static unsigned retire_frames;

static bool retire_written(void)
{
   return file_holds(retire_path, retire_image, SRM_SIZE);
}

static bool retire_waited(void)
{
   return !retire_frames || !--retire_frames;
}

/* typelost with autosave on, whose marked item a refused set ends
 * after a change: no copy of the old type's file can be made, so that
 * item's last image, and save RAM's, given back by the refusal, go to
 * recovery files, each named. The file keeps the old type's last
 * image. */
static void lane_typeretire(void)
{
   static char b[PATH_MAX_LENGTH];
   static char bin[PATH_MAX_LENGTH];
   unsigned char conv[SRM_SIZE];
   unsigned char last[SRM_SIZE];
   settings_t *settings = config_get_ptr();
   unsigned before      = failures;
   unsigned interval    = settings->uints.autosave_interval;
   size_t at;

   lane_file(b, "typeretire", "srm");
   save_plant(b, pattern, SRM_SIZE);
   settings->uints.autosave_interval = 1;
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   memcpy(last, conv, SRM_SIZE);
   last[2] = 0x66;
   mode_start("typeretire", bin);
   /* After the load read its record: no copy can be made */
   backups_block(true);
   /* The old item's retired worker writes its last image and exits; the
    * frame's end reaps it and the next frame start starts the new
    * item's worker. Then the core ends the set. */
   retire_path   = b;
   retire_image  = conv;
   retire_frames = 4;
   run_until(retire_written);
   run_until(retire_waited);
   core_again();
   settle_word = "dropped\n";
   run_until(settled);
   CHECK(settled(), "typeretire: no \"dropped\"");
   settings->uints.autosave_interval = interval;
   switch_to(idle_bin);
   filestream_delete(bin);
   backups_block(false);
   /* The old item's last image, written by its retired worker. */
   CHECK(file_holds(b, conv, SRM_SIZE), "typeretire: written over");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 0, 2), "typeretire: files");
   at = ra_log_mark;
   CHECK(recovered(&at, last, SRM_SIZE), "typeretire: the ended image");
   CHECK(recovered(&at, last, 32), "typeretire: save RAM's image");
   CHECK(log_count("Unsaved progress: \"") == 2,
         "typeretire: not named twice");
   CHECK(log_count("The save type of") == 0, "typeretire: not silent");
   filestream_delete(b);
   printf("[%s] typeretire\n", failures == before ? "ok" : "FAIL");
}

static char snapshot_srm[PATH_MAX_LENGTH];

/* Autosave has written the game's 0x77. */
static bool snapshot_written(void)
{
   void *buf = NULL;
   int64_t n = 0;
   bool done = filestream_read_file(snapshot_srm, &buf, &n)
      && n > 2 && ((unsigned char*)buf)[2] == 0x77;
   free(buf);
   return done;
}

static bool eep_copied(void)
{
   return core_eep_ready() != 0;
}

/* @path's recovery files holding @data, in the three places */
static unsigned unsaved_holding(const char *path, const unsigned char *data,
      size_t len)
{
   char p[PATH_MAX_LENGTH];
   unsigned n = 0;
   if (save_backups_dir(p, sizeof(p), path))
      n += copies_holding(p, path, SAVE_BACKUP_UNSAVED, data, len);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_CONFIG, false))
      n += copies_holding(p, path, SAVE_BACKUP_UNSAVED, data, len);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_APP_DATA, false))
      n += copies_holding(p, path, SAVE_BACKUP_UNSAVED, data, len);
   return n;
}

/* snapshot: closed while can_snapshot() says the game is still saving.
 * The file keeps the image autosave took while it said true and no
 * copy appears; the image then goes to a recovery file, SAVE_FILES's
 * before retro_unload_game() and the final write's after it. */
static void lane_snapshot(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char kept[PATH_MAX_LENGTH + 40];
   unsigned char want[SRM_SIZE];
   settings_t *settings = config_get_ptr();
   unsigned before      = failures;
   unsigned interval    = settings->uints.autosave_interval;
   void *done           = NULL;
   int64_t done_len     = 0;
   retro_time_t end;
   unsigned i;

   lane_file(snapshot_srm, "snapshot", "srm");
   settings->uints.autosave_interval = 1;
   mode_start("snapshot", bin);
   core_wram()[2] = 0x77;
   end = cpu_features_get_time_usec() + 30000000;
   while (!snapshot_written() && cpu_features_get_time_usec() < end)
      run_until(snapshot_written);
   CHECK(filestream_read_file(snapshot_srm, &done, &done_len)
         && done_len > 2 && ((unsigned char*)done)[2] == 0x77,
         "snapshot: autosave wrote nothing");
   /* The other item's worker asks on a clock of its own: it holds a
    * finished save too before the game starts saving. */
   while (!eep_copied() && cpu_features_get_time_usec() < end)
      run_until(eep_copied);
   CHECK(eep_copied(), "snapshot: eep never copied");
   /* Partway through the next save, for far fewer frames than the cap. */
   core_busy(1);
   core_wram()[2] = 0x99;
   core_wram()[3] = 0x99;
   for (i = 0; i < 30; i++)
   {
      runloop_iterate();
      task_queue_check();
   }
   switch_to(idle_bin);
   CHECK(done && file_holds(snapshot_srm, (const unsigned char*)done,
            (size_t)done_len), "snapshot: the close wrote over the last "
         "finished save");
   /* srm's, once, for the close. eep's worker may have stopped on a
    * finished save the close writes instead. */
   snprintf(kept, sizeof(kept), "Kept the last finished save of \"%s\"",
         snapshot_srm);
   CHECK(log_count(kept) == 1, "snapshot: %u logs", log_count(kept));
   CHECK(lane_files(snapshot_srm, SAVE_BACKUP_REASON_LAST, 0, 2),
         "snapshot: files");
   memset(want, 0, sizeof(want));
   want[2] = 0x99;
   want[3] = 0x99;
   CHECK(unsaved_holding(snapshot_srm, want, sizeof(want)) == 1,
         "snapshot: the image before the unload not set aside");
   want[0] = 0x5a;
   CHECK(unsaved_holding(snapshot_srm, want, sizeof(want)) == 1,
         "snapshot: the image after the unload not set aside");
   CHECK(log_count("Unsaved progress: ") == 2,
         "snapshot: %u unsaved logs", log_count("Unsaved progress: "));
   free(done);
   settings->uints.autosave_interval = interval;
   filestream_delete(bin);
   filestream_delete(snapshot_srm);
   lane_file(snapshot_srm, "snapshot", "eep");
   filestream_delete(snapshot_srm);
   printf("[%s] snapshot\n", failures == before ? "ok" : "FAIL");
}

/* @n passes of the main loop. */
static void passes(unsigned n)
{
   unsigned i;
   for (i = 0; i < n; i++)
   {
      runloop_iterate();
      task_queue_check();
   }
}

static char cap_srm[PATH_MAX_LENGTH];

static bool cap_written(void)
{
   void *buf = NULL;
   int64_t n = 0;
   bool done = filestream_read_file(cap_srm, &buf, &n)
      && n > 2 && ((unsigned char*)buf)[2] == 0x55;
   free(buf);
   return done;
}

/* cap: can_snapshot() says the game is still saving for good, at 5 fps.
 * Autosave copies anyway once the core has run 50 frames, 10 s of its
 * own, and logs it once per item. Paused passes, and passes whose
 * core_run() returns before retro_run(), as a netplay pause does, do
 * not count. */
static void lane_cap(void)
{
   static char bin[PATH_MAX_LENGTH];
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   settings_t *settings        = config_get_ptr();
   unsigned before             = failures;
   unsigned interval           = settings->uints.autosave_interval;
   retro_time_t end;
   unsigned asks;

   lane_file(cap_srm, "cap", "srm");
   settings->uints.autosave_interval = 1;
   core_fps(5.0);
   mode_start("cap", bin);
   core_busy(1);
   core_wram()[2] = 0x55;
   asks = core_asks();
   end  = cpu_features_get_time_usec() + 30000000;
   while (core_asks() == asks && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(core_asks() != asks, "cap: autosave never asked");
   runloop_st->flags |= RUNLOOP_FLAG_PAUSED;
   passes(150);
   runloop_st->flags &= ~RUNLOOP_FLAG_PAUSED;
   asks = core_asks();
   runloop_st->content_closing = true;
   passes(150);
   runloop_st->content_closing = false;
   /* Asked on every pass: the copy is still waiting. */
   CHECK(core_asks() - asks >= 150 && !cap_written(), "cap: copied while "
         "the core did not run (%u asks)", core_asks() - asks);
   asks = core_asks();
   passes(40);
   CHECK(core_asks() - asks >= 40 && !cap_written(),
         "cap: copied before 50 frames (%u asks)", core_asks() - asks);
   /* Each item's worker asks on a clock of its own: an item not
    * copied yet at the close keeps its last finished save. */
   end = cpu_features_get_time_usec() + 30000000;
   while (   (!cap_written() || log_count("Autosave copied") < 2)
          && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(cap_written(), "cap: never copied");
   CHECK(log_count("Autosave copied") == 2, "cap: %u copies",
         log_count("Autosave copied"));
   core_fps(60.0);
   switch_to(idle_bin);
   CHECK(log_count("still saving") == 2, "cap: %u logs",
         log_count("still saving"));
   CHECK(!log_count("Kept the last finished save"), "cap: kept");
   CHECK(lane_files(cap_srm, SAVE_BACKUP_REASON_LAST, 0, 0), "cap: files");
   settings->uints.autosave_interval = interval;
   filestream_delete(bin);
   filestream_delete(cap_srm);
   lane_file(cap_srm, "cap", "eep");
   filestream_delete(cap_srm);
   printf("[%s] cap\n", failures == before ? "ok" : "FAIL");
}

/* sload at @interval: a state load the user asks for while
 * can_snapshot() says the game is still saving srm. The file keeps the
 * last finished save X, which the copy before the load holds; the image
 * then goes to one recovery file. X is written by the menu's save (0)
 * or autosave's worker (1). The state is saved and loaded by tasks:
 * waited for by the clock. */
static void lane_sload_at(unsigned interval)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   unsigned char xb[SRM_SIZE];
   unsigned char y[SRM_SIZE];
   settings_t *settings = config_get_ptr();
   void *x              = NULL;
   int64_t x_len        = 0;
   unsigned n, i, unsaved;
   retro_time_t end;

   lane_file(snapshot_srm, "snapshot", "srm");
   if (save_backups_dir(bak, sizeof(bak), snapshot_srm))
      folder_clear(bak);
   settings->uints.autosave_interval = interval;
   core_busy(0);
   mode_start("snapshot", bin);
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   fill_pathname_join(st, core_dir, "snapshot.state", sizeof(st));
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (!path_is_valid(st) && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(path_is_valid(st), "sload %u: no state saved", interval);
   core_wram()[2] = 0x77;
   if (!interval)
      command_event(CMD_EVENT_SAVE_FILES, NULL);
   end = cpu_features_get_time_usec() + 30000000;
   while (!snapshot_written() && cpu_features_get_time_usec() < end)
      run_until(snapshot_written);
   memset(xb, 0, sizeof(xb));
   if (     filestream_read_file(snapshot_srm, &x, &x_len)
         && x_len == (int64_t)sizeof(xb))
      memcpy(xb, x, sizeof(xb));
   free(x);
   CHECK(xb[2] == 0x77, "sload %u: X not written", interval);
   /* The game starts its next save */
   core_busy(1);
   core_wram()[2] = 0x99;
   core_wram()[3] = (unsigned char)(0x9a + interval);
   memcpy(y, xb, sizeof(y));
   y[2] = 0x99;
   y[3] = (unsigned char)(0x9a + interval);
   unsaved = unsaved_holding(snapshot_srm, y, sizeof(y));
   passes(5);
   n = core_unserializes();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (core_unserializes() == n && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(core_unserializes() != n, "sload %u: no state load", interval);
   passes(3);
   CHECK(file_holds(snapshot_srm, xb, sizeof(xb)),
         "sload %u: the finished save not kept through the load", interval);
   /* The loaded state's save, finished; the close */
   core_wram()[2] = 0x11;
   core_wram()[3] = 0x00;
   core_busy(0);
   passes(3);
   switch_to(idle_bin);
   CHECK(     copies_holding(bak, snapshot_srm,
                  SAVE_BACKUP_BEFORE_STATE_LOAD, xb, sizeof(xb)) == 1
         && !copies_holding(bak, snapshot_srm,
                  SAVE_BACKUP_BEFORE_STATE_LOAD, y, sizeof(y)),
         "sload %u: the copy before the load is not the finished save",
         interval);
   CHECK(unsaved_holding(snapshot_srm, y, sizeof(y)) == unsaved + 1,
         "sload %u: the image then not set aside once", interval);
   settings->uints.autosave_interval = 0;
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(snapshot_srm);
   lane_file(snapshot_srm, "snapshot", "eep");
   filestream_delete(snapshot_srm);
}

/* Times the core was told eep was filled since the core log's @mark */
static unsigned eep_told(size_t mark)
{
   unsigned n     = 0;
   const char *at = core_log() + mark;
   while ((at = strstr(at, "loaded 1 ")))
   {
      n++;
      at++;
   }
   return n;
}

static void steep_wait(unsigned n)
{
   retro_time_t end = cpu_features_get_time_usec() + 10000000;
   while (core_unserializes() == n && cpu_features_get_time_usec() < end)
      passes(1);
}

/* A user's state load with eep in the state (steepg: per-game, steeps:
 * shared) and block_sram_overwrite @block: a shared eep, and with the
 * setting a per-game one, is put back after the load and after Undo
 * Load, the core told; the save before the load is copied before the
 * next write over it, whatever the setting. */
static void lane_steep_at(const char *name, bool block)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   char base[64];
   unsigned char e1[EEP_SIZE];
   settings_t *settings = config_get_ptr();
   bool was             = settings->bools.block_sram_overwrite;
   bool back            = block || name[5] == 's';
   unsigned n;
   size_t mark;
   retro_time_t end;

   lane_file(eepf, name, "eep");
   lane_file(srmf, name, "srm");
   filestream_delete(eepf);
   if (save_backups_dir(bak, sizeof(bak), eepf))
      folder_clear(bak);
   settings->uints.autosave_interval    = 0;
   settings->bools.block_sram_overwrite = block;
   mode_start(name, bin);
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   snprintf(base, sizeof(base), "%s.state", name);
   fill_pathname_join(st, core_dir, base, sizeof(st));
   filestream_delete(st);
   core_eep()[0] = 0x31;
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (!path_is_valid(st) && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(path_is_valid(st), "steep %s: no state saved", name);
   passes(3);
   core_eep()[0] = 0x32;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   memcpy(e1, core_eep(), sizeof(e1));
   CHECK(file_holds(eepf, e1, sizeof(e1)), "steep %s: E1 not written", name);
   n    = core_unserializes();
   mark = strlen(core_log());
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   steep_wait(n);
   CHECK(core_unserializes() != n, "steep %s: no state load", name);
   passes(3);
   CHECK(core_eep()[0] == (back ? 0x32 : 0x31) && eep_told(mark) == back,
         "steep %s block %d: eep 0x%02x after the load, told %u", name,
         block, core_eep()[0], eep_told(mark));
   core_eep()[0] = 0x33;
   n    = core_unserializes();
   mark = strlen(core_log());
   command_event(CMD_EVENT_UNDO_LOAD_STATE, NULL);
   steep_wait(n);
   CHECK(core_eep()[0] == (back ? 0x33 : 0x32) && eep_told(mark) == back,
         "steep %s block %d: eep 0x%02x after Undo Load, told %u", name,
         block, core_eep()[0], eep_told(mark));
   core_eep()[1] ^= 0xff;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   switch_to(idle_bin);
   CHECK(copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, e1,
            sizeof(e1)) == 1,
         "steep %s block %d: no copy of the save before the load", name,
         block);
   settings->bools.block_sram_overwrite = was;
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
}

static void lane_steep(void)
{
   unsigned before = failures;
   lane_steep_at("steepg", false);
   lane_steep_at("steepg", true);
   lane_steep_at("steeps", false);
   lane_steep_at("steeps", true);
   printf("[%s] steep\n", failures == before ? "ok" : "FAIL");
}

/* Run-ahead's loads put nothing back: a shared eep keeps what the game
 * wrote, and the core is not told. */
static void lane_steep_ahead(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char p[PATH_MAX_LENGTH];
   settings_t *settings = config_get_ptr();
   unsigned before      = failures;
   unsigned n;
   size_t mark;

   mode_start("steeps", bin);
   settings->bools.run_ahead_enabled            = true;
   settings->uints.run_ahead_frames             = 1;
   settings->bools.run_ahead_secondary_instance = false;
   passes(3);
   core_eep()[0] = 0x44;
   n    = core_unserializes();
   mark = strlen(core_log());
   passes(5);
   settings->bools.run_ahead_enabled = false;
   CHECK(core_unserializes() > n, "steep_ahead: run-ahead did not run");
   CHECK(core_eep()[0] == 0x44 && !eep_told(mark),
         "steep_ahead: eep 0x%02x, told %u", core_eep()[0], eep_told(mark));
   switch_to(idle_bin);
   filestream_delete(bin);
   lane_file(p, "steeps", "eep");
   filestream_delete(p);
   lane_file(p, "steeps", "srm");
   filestream_delete(p);
   printf("[%s] steep_ahead\n", failures == before ? "ok" : "FAIL");
}

static bool replay_on(void)
{
   return input_state_get_ptr()->bsv_movie_state_handle != NULL;
}

static void replay_wait(bool on)
{
   retro_time_t end = cpu_features_get_time_usec() + 10000000;
   while (replay_on() != on && cpu_features_get_time_usec() < end)
      passes(1);
}

/* A replay starts from its state, which rolls back a shared eep kept in
 * states (steeps), or no save at all (oldcore's save RAM): the file
 * written since the recording is copied before the next write over
 * it, and nothing is put back, so the replay plays as recorded. */
static void lane_replay_at(const char *name)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char rp[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char base[64];
   unsigned char saved[SRM_SIZE];
   bool old             = !strcmp(name, "oldcore");
   const char *file     = old ? srmf : eepf;
   unsigned char *mem;
   size_t len           = old ? 32 : EEP_SIZE;
   unsigned n;
   size_t mark;

   lane_file(eepf, name, "eep");
   lane_file(srmf, name, "srm");
   filestream_delete(eepf);
   filestream_delete(srmf);
   if (save_backups_dir(bak, sizeof(bak), file))
      folder_clear(bak);
   core_state_pad(1);
   mode_start(name, bin);
   snprintf(base, sizeof(base), "save_core/%s.replay0", name);
   fill_pathname_join(rp, dir, base, sizeof(rp));
   filestream_delete(rp);
   mem    = old ? core_wram() : core_eep();
   mem[0] = 0x31;
   passes(3);
   command_event(CMD_EVENT_RECORD_REPLAY, NULL);
   replay_wait(true);
   passes(200);
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   CHECK(path_is_valid(rp), "replay %s: nothing recorded", name);
   mem[0] = 0x32;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   memcpy(saved, mem, len);
   CHECK(file_holds(file, saved, len), "replay %s: the save not written",
         name);
   n    = core_unserializes();
   mark = strlen(core_log());
   command_event(CMD_EVENT_PLAY_REPLAY, NULL);
   steep_wait(n);
   passes(3);
   CHECK(core_unserializes() != n && replay_on(), "replay %s: no replay",
         name);
   CHECK(mem[0] == (old ? 0x32 : 0x31) && !eep_told(mark),
         "replay %s: 0x%02x after its start, told %u", name, mem[0],
         eep_told(mark));
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   mem[1] ^= 0xff;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   switch_to(idle_bin);
   CHECK(copies_holding(bak, file, SAVE_BACKUP_BEFORE_STATE_LOAD, saved,
            len) == 1,
         "replay %s: no copy of the save before the replay", name);
   core_state_pad(0);
   filestream_delete(bin);
   filestream_delete(rp);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
}

static void lane_replay(void)
{
   settings_t *settings = config_get_ptr();
   unsigned before      = failures;
   settings->uints.autosave_interval = 0;
   settings->ints.replay_slot        = 0;
   settings->bools.replay_auto_index = false;
   lane_replay_at("steeps");
   lane_replay_at("oldcore");
   printf("[%s] replay\n", failures == before ? "ok" : "FAIL");
}

/* Seeks a playing replay back and forth: the save from before it
 * stays in its file or a copy. */
static void replay_scrub(const char *bak, const char *eepf,
      const unsigned char *pre, const char *lane)
{
   input_driver_state_t *input_st = input_state_get_ptr();
   unsigned k;
   for (k = 0; k < 7; k++)
   {
      movie_seek_to_frame(input_st, 250);
      passes(4);
      movie_seek_to_frame(input_st, 70);
      passes(4);
      if (     !file_holds(eepf, pre, EEP_SIZE)
            && !copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD,
               pre, EEP_SIZE))
      {
         CHECK(false, "%s: after %u seeks back the save from before the "
               "replay is in no file", lane, k + 1);
         return;
      }
   }
}

/* Plays the recorded replay, scrubs it and stops it: the saves are
 * backed up once, when it starts. */
static void replay_play_once(const char *bak, const char *eepf,
      const unsigned char *pre, const char *lane)
{
   const char *needle = "steeps.eep\" is backed up";
   unsigned backups   = log_count(needle);
   unsigned n         = core_unserializes();
   command_event(CMD_EVENT_PLAY_REPLAY, NULL);
   steep_wait(n);
   passes(3);
   CHECK(replay_on(), "%s: no replay", lane);
   replay_scrub(bak, eepf, pre, lane);
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   backups = log_count(needle) - backups;
   CHECK(backups == 1, "%s: %u backups in one playback", lane, backups);
}

/* A replay backs up the saves once per playback, when it starts. A
 * shared eep kept in states (steeps) is copied before the replay; seeking
 * back and forth makes no more copies, so that copy outlives the prune,
 * an earlier state load having taken the one copy it keeps. Playing the
 * replay again backs up once more. */
static void lane_replay_seek(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char rp[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   unsigned char pre[EEP_SIZE];
   unsigned char again[EEP_SIZE];
   settings_t *settings = config_get_ptr();
   bool was             = settings->bools.replay_checkpoint_deserialize;
   unsigned before      = failures;
   unsigned char *mem;
   unsigned n;
   retro_time_t end;

   settings->uints.autosave_interval             = 0;
   settings->ints.replay_slot                    = 3;
   settings->bools.replay_auto_index             = false;
   settings->bools.replay_checkpoint_deserialize = true;
   lane_file(eepf, "steeps", "eep");
   lane_file(srmf, "steeps", "srm");
   filestream_delete(eepf);
   filestream_delete(srmf);
   if (save_backups_dir(bak, sizeof(bak), eepf))
      folder_clear(bak);
   core_state_pad(1);
   mode_start("steeps", bin);
   mem = core_eep();
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   fill_pathname_join(st, core_dir, "steeps.state", sizeof(st));
   filestream_delete(st);
   mem[0] = 0x10;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (!path_is_valid(st) && cpu_features_get_time_usec() < end)
      passes(1);
   passes(3);
   n = core_unserializes();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   steep_wait(n);
   passes(3);
   mem[0] = 0x11;
   command_event(CMD_EVENT_SAVE_FILES, NULL);

   /* eep 0x20 at the recording's start, 0x21-0x24 at its checkpoints */
   fill_pathname_join(rp, core_dir, "steeps.replay3", sizeof(rp));
   filestream_delete(rp);
   settings->uints.replay_checkpoint_interval = 1;
   mem[0] = 0x20;
   passes(3);
   command_event(CMD_EVENT_RECORD_REPLAY, NULL);
   replay_wait(true);
   passes(30);
   mem[0] = 0x21;
   passes(60);
   mem[0] = 0x22;
   passes(60);
   mem[0] = 0x23;
   passes(60);
   mem[0] = 0x24;
   passes(60);
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   settings->uints.replay_checkpoint_interval = 0;
   CHECK(path_is_valid(rp), "replay_seek: nothing recorded");

   mem[0] = 0x50;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   memcpy(pre, mem, sizeof(pre));
   file_holds_wait(eepf, pre, EEP_SIZE);
   replay_play_once(bak, eepf, pre, "replay_seek");
   mem[0] = 0x60;
   memcpy(again, mem, sizeof(again));
   save_files_wait(eepf, again, EEP_SIZE);
   CHECK(copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, pre,
            EEP_SIZE) == 1,
         "replay_seek: no copy of the save from before the replay");
   printf("[%s] replay_seek\n", failures == before ? "ok" : "FAIL");

   before = failures;
   replay_play_once(bak, eepf, again, "replay_again");
   mem[1] ^= 0xff;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   switch_to(idle_bin);
   CHECK(copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, again,
            EEP_SIZE) == 1,
         "replay_again: no copy of the save from before it played again");
   settings->bools.replay_checkpoint_deserialize = was;
   core_state_pad(0);
   filestream_delete(bin);
   filestream_delete(rp);
   filestream_delete(st);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
   printf("[%s] replay_again\n", failures == before ? "ok" : "FAIL");
}

/* steepsf: a shared eep with can_snapshot. E1 is saved; the game then
 * saves Y in two writes, and between them a user state load fails: no
 * image is put back, the core is not told, the file holds Y and the
 * copy before the load E1. */
static void lane_steep_failed_at(unsigned interval)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   char base[64];
   unsigned char e1[EEP_SIZE], y[EEP_SIZE], at_load[EEP_SIZE];
   unsigned char after;
   unsigned told;
   settings_t *settings = config_get_ptr();
   unsigned n;
   size_t mark;

   lane_file(eepf, "steepsf", "eep");
   lane_file(srmf, "steepsf", "srm");
   filestream_delete(eepf);
   if (save_backups_dir(bak, sizeof(bak), eepf))
      folder_clear(bak);
   settings->uints.autosave_interval = interval;
   mode_start("steepsf", bin);
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   snprintf(base, sizeof(base), "%s.state", "steepsf");
   fill_pathname_join(st, core_dir, base, sizeof(st));
   core_eep()[0] = 0x32;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   passes(5);
   memcpy(e1, core_eep(), sizeof(e1));
   CHECK(file_holds(eepf, e1, sizeof(e1)), "steep_failed: E1 not written");
   /* Shorter than any state: retro_unserialize() refuses it */
   filestream_write_file(st, "garbage!", 8);
   core_busy(1);
   core_eep()[0] = 0x40;
   memcpy(at_load, core_eep(), sizeof(at_load));
   passes(2);
   n    = core_unserializes();
   mark = strlen(core_log());
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   steep_wait(n);
   CHECK(core_unserializes() != n, "steep_failed: no state load");
   passes(3);
   after = core_eep()[0];
   told  = eep_told(mark);
   CHECK(after == 0x40 && !told,
         "steep_failed iv %u: eep 0x%02x after the failed load, told %u",
         interval, after, told);
   core_eep()[1] = 0x41;
   memcpy(y, core_eep(), sizeof(y));
   y[0] = 0x40;
   passes(2);
   core_busy(0);
   passes(3);
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   passes(5);
   switch_to(idle_bin);
   CHECK(file_holds(eepf, y, sizeof(y)),
         "steep_failed iv %u: the game's save not in its file", interval);
   /* A timer image taken while the game saved makes the load save that
    * image, keeping E1 as its one mid-save copy first. */
   CHECK(   copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, e1,
               sizeof(e1)) == 1
         || (     interval
               && copies_holding(bak, eepf, SAVE_BACKUP_MID_SAVE, e1,
                     sizeof(e1)) == 1
               && copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD,
                     at_load, sizeof(at_load)) == 1),
         "steep_failed iv %u: no copy of the save before the load",
         interval);
   settings->uints.autosave_interval = 0;
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
}

static void lane_steep_failed(void)
{
   unsigned before = failures;
   lane_steep_failed_at(0);
   lane_steep_failed_at(1);
   printf("[%s] steep_failed\n", failures == before ? "ok" : "FAIL");
}

/* steepgf: a per-game eep with can_snapshot and the timer on. The timer
 * writes E1; while the game saves again, a user state load rolls eep
 * back to O. A save of the files made at once, before a frame (the
 * network command, or with @suspend the platform's suspend, written
 * when it returns), writes O, and the copy before the load holds E1. */
static void lane_steep_rolled_at(bool suspend)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   char base[64];
   unsigned char o[EEP_SIZE], e1[EEP_SIZE];
   settings_t *settings = config_get_ptr();
   bool was             = settings->bools.block_sram_overwrite;
   unsigned n;
   retro_time_t end;

   lane_file(eepf, "steepgf", "eep");
   lane_file(srmf, "steepgf", "srm");
   filestream_delete(eepf);
   if (save_backups_dir(bak, sizeof(bak), eepf))
      folder_clear(bak);
   settings->uints.autosave_interval    = 1;
   settings->bools.block_sram_overwrite = false;
   mode_start("steepgf", bin);
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   snprintf(base, sizeof(base), "%s.state", "steepgf");
   fill_pathname_join(st, core_dir, base, sizeof(st));
   filestream_delete(st);
   core_eep()[0] = 0x31;
   memcpy(o, core_eep(), sizeof(o));
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (!path_is_valid(st) && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(path_is_valid(st), "steep_rolled: no state saved");
   core_eep()[0] = 0x32;
   memcpy(e1, core_eep(), sizeof(e1));
   end = cpu_features_get_time_usec() + 30000000;
   while (     !file_holds(eepf, e1, sizeof(e1))
         && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(file_holds(eepf, e1, sizeof(e1)), "steep_rolled: E1 not written");
   core_busy(1);
   core_eep()[1] = 0x41;
   n = core_unserializes();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   /* Tasks only: no frame, so no check of the writer, until the save */
   end = cpu_features_get_time_usec() + 10000000;
   while (core_unserializes() == n && cpu_features_get_time_usec() < end)
      task_queue_check();
   CHECK(!memcmp(core_eep(), o, sizeof(o)),
         "steep_rolled: eep %02x %02x after the load", core_eep()[0],
         core_eep()[1]);
   core_busy(0);
   if (suspend)
   {
      retroarch_save_files_for_suspend();
      CHECK(file_holds(eepf, o, sizeof(o)),
            "steep_rolled: the suspend's save not written when it returned");
   }
   else
      command_event(CMD_EVENT_SAVE_FILES, NULL);
   passes(5);
   switch_to(idle_bin);
   CHECK(file_holds(eepf, o, sizeof(o)),
         "steep_rolled suspend %d: the rolled-back save not in its file",
         suspend);
   CHECK(copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, e1,
            sizeof(e1)) == 1,
         "steep_rolled suspend %d: no copy of the save before the load",
         suspend);
   settings->uints.autosave_interval    = 0;
   settings->bools.block_sram_overwrite = was;
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
}

static void lane_steep_rolled(void)
{
   unsigned before = failures;
   lane_steep_rolled_at(false);
   lane_steep_rolled_at(true);
   printf("[%s] steep_rolled\n", failures == before ? "ok" : "FAIL");
}

/* steepsr registers again inside retro_unserialize(): the restore of
 * that load is given up, the core is not told, and the save before the
 * load is copied. */
static void lane_steep_reregister(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char eepf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   char base[64];
   unsigned char e1[EEP_SIZE];
   unsigned before = failures;
   unsigned n;
   size_t mark;
   retro_time_t end;

   lane_file(eepf, "steepsr", "eep");
   lane_file(srmf, "steepsr", "srm");
   filestream_delete(eepf);
   if (save_backups_dir(bak, sizeof(bak), eepf))
      folder_clear(bak);
   config_get_ptr()->uints.autosave_interval = 0;
   mode_start("steepsr", bin);
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   snprintf(base, sizeof(base), "%s.state", "steepsr");
   fill_pathname_join(st, core_dir, base, sizeof(st));
   filestream_delete(st);
   core_eep()[0] = 0x31;
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while (!path_is_valid(st) && cpu_features_get_time_usec() < end)
      passes(1);
   CHECK(path_is_valid(st), "steep_reregister: no state saved");
   passes(3);
   core_eep()[0] = 0x32;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   passes(5);
   memcpy(e1, core_eep(), sizeof(e1));
   n    = core_unserializes();
   mark = strlen(core_log());
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   steep_wait(n);
   CHECK(core_unserializes() != n, "steep_reregister: no state load");
   passes(3);
   CHECK(core_eep()[0] == 0x31 && !eep_told(mark),
         "steep_reregister: eep 0x%02x after the load, told %u",
         core_eep()[0], eep_told(mark));
   core_eep()[1] ^= 0xff;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   passes(5);
   switch_to(idle_bin);
   CHECK(copies_holding(bak, eepf, SAVE_BACKUP_BEFORE_STATE_LOAD, e1,
            sizeof(e1)) == 1,
         "steep_reregister: no copy of the save before the load");
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(eepf);
   filestream_delete(srmf);
   folder_clear(bak);
   printf("[%s] steep_reregister\n", failures == before ? "ok" : "FAIL");
}

static void lane_sload(void)
{
   unsigned before   = failures;
   unsigned interval = config_get_ptr()->uints.autosave_interval;
   lane_sload_at(0);
   lane_sload_at(1);
   config_get_ptr()->uints.autosave_interval = interval;
   printf("[%s] sload\n", failures == before ? "ok" : "FAIL");
}

/* A type change inside retro_load_game(), before this content's copy
 * folders are set: the copy is made at the item's first write, in this
 * content's folder, not in the last content's. */
static void lane_roots(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char sub[PATH_MAX_LENGTH];
   static char sav[PATH_MAX_LENGTH];
   static char p[PATH_MAX_LENGTH];
   unsigned before = failures;

   fill_pathname_join(sub, dir, "roots", sizeof(sub));
   path_mkdir(sub);
   fill_pathname_join(bin, sub, "roots.bin", sizeof(bin));
   fill_pathname_join(sav, sub, "roots.sav", sizeof(sav));
   filestream_write_file(bin, "mode:roots", 10);
   filestream_write_file(sav, pattern, SRM_SIZE);
   ra_log_start();
   switch_to(bin);
   CHECK(mode_ran(), "roots did not run");
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   fill_pathname_join(p, sub, SAVE_BACKUPS_DIR, sizeof(p));
   CHECK(copies_holding_wait(p, sav, SAVE_BACKUP_CORE_CHANGED, pattern,
            SRM_SIZE, 1) == 1, "roots: no copy in the content's folder");
   folder_clear(p);
   fill_pathname_join(p, dir, SAVE_BACKUPS_DIR, sizeof(p));
   fill_pathname_join(p, p, "roots", sizeof(p));
   CHECK(copies_in(p, sav, SAVE_BACKUP_REASON_LAST) == 0,
         "roots: a copy in the last content's folder");
   folder_clear(p);
   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(sav);
   lane_file(p, "roots", "eep");
   filestream_delete(p);
   /* Save RAM, which no item replaces here. */
   lane_file(p, "roots", "srm");
   filestream_delete(p);
   tree_clear(sub);
   printf("[%s] roots\n", failures == before ? "ok" : "FAIL");
}

#ifndef _WIN32
static void lane_initname(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char sub[PATH_MAX_LENGTH];
   static char sav[PATH_MAX_LENGTH];
   static char p[PATH_MAX_LENGTH];
   const char *named, *loaded;
   unsigned before = failures;

   fill_pathname_join(sub, dir, "initname", sizeof(sub));
   path_mkdir(sub);
   fill_pathname_join(bin, sub, "initname.bin", sizeof(bin));
   fill_pathname_join(sav, sub, "initname.sav", sizeof(sav));
   filestream_write_file(bin, "mode:initname", 13);
   filestream_write_file(sav, pattern, SRM_SIZE);
   setenv("SAVE_CORE_INIT_ITEM", sav, 1);
   switch_to(bin);
   unsetenv("SAVE_CORE_INIT_ITEM");
   CHECK(mode_ran(), "initname did not run");
   named  = strstr(core_log(), "init named");
   loaded = strstr(core_log(), "load initname.bin");
   CHECK(named && loaded && named < loaded,
         "initname: retro_init() did not name the item first");
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   fill_pathname_join(p, sub, SAVE_BACKUPS_DIR, sizeof(p));
   CHECK(copies_holding_wait(p, sav, SAVE_BACKUP_CORE_CHANGED, pattern,
            SRM_SIZE, 1) == 1, "initname: no copy of the file");
   folder_clear(p);
   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(sav);
   lane_file(p, "initname", "eep");
   filestream_delete(p);
   lane_file(p, "initname", "srm");
   filestream_delete(p);
   tree_clear(sub);
   printf("[%s] initname\n", failures == before ? "ok" : "FAIL");
}
#endif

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

/* A core that stops registering the item in save RAM's place: the
 * next save writes the item's last image, then save RAM, given back,
 * over it, the longer image copied first (cut); the not-loaded copy
 * save RAM's first write owes after the leave is that same file. Later
 * saves and the close write save RAM, as before the interface. */
static void lane_depart(void)
{
   static char b[PATH_MAX_LENGTH];
   static char bin[PATH_MAX_LENGTH];
   unsigned char last[SRM_SIZE];
   unsigned char ram[32];
   unsigned before = failures;

   lane_file(b, "depart", "srm");
   save_plant(b, pattern, SRM_SIZE);
   mode_start("depart", bin);
   memcpy(last, pattern, SRM_SIZE);
   last[1]        = 0x44;
   core_wram()[2] = 0x77;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(copied(b, SAVE_BACKUP_CUT, last, SRM_SIZE),
         "depart: no copy of the last image");
   CHECK(file_holds(b, core_wram(), 32), "depart: save RAM not saved");
   CHECK(log_count("(cut) before writing it") == 1,
         "depart: the copy not logged once");
   CHECK(log_count("(not-loaded) before writing it") == 1,
         "depart: save RAM's first write not owed a copy");
   core_wram()[3] = 0x33;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   CHECK(file_holds(b, core_wram(), 32), "depart: a later save not saved");
   core_wram()[4] = 0x55;
   memcpy(ram, core_wram(), sizeof(ram));
   switch_to(idle_bin);
   CHECK(file_holds(b, ram, sizeof(ram)), "depart: the close not saved");
   CHECK(copied(b, SAVE_BACKUP_CUT, last, SRM_SIZE),
         "depart: the copy changed");
   CHECK(lane_files(b, SAVE_BACKUP_REASON_LAST, 1, 0), "depart: files");
   filestream_delete(b);
   filestream_delete(bin);
   printf("[%s] depart\n", failures == before ? "ok" : "FAIL");
}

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
   until = cpu_features_get_time_usec() + 30000000;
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

/* Thirty SAVE_FILES of a changed save, each on the main thread: its
 * record is written at the close. The next session's, at version "2",
 * once more, with the first write kept. */
static void lane_record_once(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   struct save_record r;
   unsigned i;
   unsigned before = failures;

   lane_file(srm, "recordonce", "srm");
   mode_start("recordonce", bin);
   CHECK(save_backups_record_path(rec, sizeof(rec), srm),
         "record_once: no record path");
   for (i = 0; i < 30; i++)
   {
      core_wram()[5] = (unsigned char)(i + 1);
      command_event(CMD_EVENT_SAVE_FILES, NULL);
   }
   CHECK(path_is_valid(srm) && !path_is_valid(rec),
         "record_once: not saved, or the record written before the close");
   switch_to(idle_bin);
   if (save_backups_record_read(rec, &r))
   {
      CHECK(     string_is_equal(r.save, srm)
              && string_is_equal(r.core_name, "save_core")
              && string_is_equal(r.core_version, "1")
              && *r.first_written
              && string_is_equal(r.first_written, r.last_written),
            "record_once: save %s, core %s %s, written %s %s",
            r.save ? r.save : "-", r.core_name ? r.core_name : "-",
            r.core_version ? r.core_version : "-", r.first_written,
            r.last_written);
      /* Backdated: a first write carried over tells from a new one */
      strlcpy(r.first_written, "2000-01-02T03:04:05",
            sizeof(r.first_written));
      CHECK(save_backups_record_write(rec, &r, NULL, false),
            "record_once: not backdated");
      save_backups_record_free(&r);
   }
   else
      CHECK(0, "record_once: no record at the close");

   core_version("2");
   switch_to(bin);
   core_wram()[5] = 0x55;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
   switch_to(idle_bin);
   core_version("1");
   if (save_backups_record_read(rec, &r))
   {
      CHECK(     string_is_equal(r.core_version, "2")
              && string_is_equal(r.first_written, "2000-01-02T03:04:05"),
            "record_once: version %s, first written %s",
            r.core_version ? r.core_version : "-", r.first_written);
      save_backups_record_free(&r);
   }
   else
      CHECK(0, "record_once: no record after the second session");
   filestream_delete(bin);
   filestream_delete(srm);
   filestream_delete(rec);
   printf("[%s] record_once\n", failures == before ? "ok" : "FAIL");
}


/* One changed SAVE_FILES of the running content's save RAM */
static void save_changed(unsigned at)
{
   core_wram()[at] ^= 0xff;
   command_event(CMD_EVENT_SAVE_FILES, NULL);
}

/* A save an older core version wrote, or one with no record: one
 * core-changed copy at the first write, none at the second; a record
 * of this version: none. Never the type's notice. */
static void lane_core_changed_copy(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned before = failures;

   lane_file(srm, "ccopy", "srm");
   filestream_write_file(srm, pattern, SRM_SIZE);
   CHECK(record_plant(srm, "0", rec), "core_changed_copy: no record");
   CHECK(save_backups_dir(bak, sizeof(bak), srm),
         "core_changed_copy: no copy folder");
   mode_start("ccopy", bin);
   save_changed(5);
   CHECK(copies_holding_wait(bak, srm, SAVE_BACKUP_CORE_CHANGED, pattern,
            SRM_SIZE, 1) == 1,
         "core_changed_copy: older version, first write");
   save_changed(6);
   switch_to(idle_bin);
   CHECK(lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 1, 0),
         "core_changed_copy: older version, second write");

   /* No record, the save there */
   filestream_delete(rec);
   folder_clear(bak);
   switch_to(bin);
   save_changed(5);
   switch_to(idle_bin);
   CHECK(lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 1, 0),
         "core_changed_copy: no record");

   /* The record the last session wrote: this version */
   CHECK(path_is_valid(rec), "core_changed_copy: no record written");
   folder_clear(bak);
   switch_to(bin);
   save_changed(5);
   switch_to(idle_bin);
   CHECK(lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 0, 0),
         "core_changed_copy: this version");
   CHECK(log_count("The save type of") == 0,
         "core_changed_copy: a type notice");
   folder_clear(bak);
   filestream_delete(bin);
   filestream_delete(srm);
   filestream_delete(rec);
   printf("[%s] core_changed_copy\n", failures == before ? "ok" : "FAIL");
}

/* Two games of one name in two folders, one save: the second's first
 * write copies the first's save, told once; the second again, no
 * more. */
static void lane_other_content_copy(void)
{
   static char md[PATH_MAX_LENGTH];
   static char gg[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned before = failures;

   fill_pathname_join(p, dir, "oc", sizeof(p));
   fill_pathname_join(md, p, "md", sizeof(md));
   fill_pathname_join(gg, p, "gg", sizeof(gg));
   path_mkdir(md);
   path_mkdir(gg);
   fill_pathname_join(md, md, "Dynamite Headdy.bin", sizeof(md));
   fill_pathname_join(gg, gg, "Dynamite Headdy.bin", sizeof(gg));
   filestream_write_file(md, "mode:ocopy", 10);
   filestream_write_file(gg, "mode:ocopy", 10);
   fill_pathname_join(srm, dir, "Dynamite Headdy.srm", sizeof(srm));
   filestream_delete(srm);
   ra_log_start();
   switch_to(md);
   save_changed(5);
   switch_to(gg);
   CHECK(     save_backups_dir(bak, sizeof(bak), srm)
           && save_backups_record_path(rec, sizeof(rec), srm)
           && path_is_valid(rec),
         "other_content_copy: no record of the first game");
   save_changed(5);
   switch_to(idle_bin);
   CHECK(     lane_files(srm, SAVE_BACKUP_OTHER_CONTENT, 1, 0)
           && log_count("was written by another game") == 1,
         "other_content_copy: second game, %u notices",
         log_count("was written by another game"));
   switch_to(gg);
   save_changed(6);
   switch_to(idle_bin);
   CHECK(     lane_files(srm, SAVE_BACKUP_OTHER_CONTENT, 1, 0)
           && log_count("was written by another game") == 1,
         "other_content_copy: second game again, %u notices",
         log_count("was written by another game"));
   CHECK(lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 0, 0),
         "other_content_copy: a core-changed copy");

   /* One path, two CRCs */
   folder_clear(bak);
   ra_log_start();
   switch_to_ui(gg, "1a2b3c4d|crc");
   save_changed(5);
   switch_to_ui(gg, "0badf00d|crc");
   save_changed(5);
   switch_to(idle_bin);
   CHECK(     lane_files(srm, SAVE_BACKUP_OTHER_CONTENT, 1, 0)
           && log_count("was written by another game") == 1,
         "other_content_copy: one path, two CRCs, %u notices",
         log_count("was written by another game"));
   folder_clear(bak);
   filestream_delete(md);
   filestream_delete(gg);
   filestream_delete(srm);
   filestream_delete(rec);
   path_basedir(md);
   path_rmdir(md);
   path_basedir(gg);
   path_rmdir(gg);
   path_rmdir(p);
   printf("[%s] other_content_copy\n", failures == before ? "ok" : "FAIL");
}

/* A session recording a replay keeps no record: the one there is
 * neither read nor written, and no core-changed copy is made. */
static void lane_record_off_bsv(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char bsv[PATH_MAX_LENGTH];
   input_driver_state_t *input_st = input_state_get_ptr();
   void *was       = NULL;
   int64_t len     = 0;
   unsigned before = failures;

   lane_file(srm, "recoff", "srm");
   lane_file(bsv, "off", "bsv");
   filestream_write_file(srm, pattern, SRM_SIZE);
   CHECK(     record_plant(srm, "0", rec)
           && filestream_read_file(rec, &was, &len),
         "record_off_bsv: no record");
   strlcpy(input_st->bsv_movie_state.movie_start_path, bsv,
         sizeof(input_st->bsv_movie_state.movie_start_path));
   input_st->bsv_movie_state.flags |= BSV_FLAG_MOVIE_START_RECORDING;
   mode_start("recoff", bin);
   input_st->bsv_movie_state.flags &= ~BSV_FLAG_MOVIE_START_RECORDING;
   save_changed(5);
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   switch_to(idle_bin);
   CHECK(     lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 0, 0)
           && was && file_holds(rec, (const unsigned char*)was,
              (size_t)len),
         "record_off_bsv: a copy, or the record read or written");
   free(was);
   filestream_delete(bin);
   filestream_delete(srm);
   filestream_delete(rec);
   filestream_delete(bsv);
   printf("[%s] record_off_bsv\n", failures == before ? "ok" : "FAIL");
}

/* A save another core version wrote, a game write, then a type change
 * that takes the waiting image: the image is copied for the type, the
 * file for the record at the next write, and nothing at later ones. */
static void lane_record_type_image(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned char conv[SRM_SIZE];
   unsigned before = failures;

   lane_file(srm, "rectype", "srm");
   lane_file(bin, "rectype", "bin");
   filestream_write_file(srm, pattern, SRM_SIZE);
   CHECK(     record_plant(srm, "0", rec)
           && save_backups_dir(bak, sizeof(bak), srm),
         "record_type_image: no record");
   memcpy(conv, pattern, SRM_SIZE);
   conv[1] = 0x44;
   filestream_write_file(bin, "mode:typewait", 13);
   ra_log_start();
   switch_to(bin);
   settle_word = "run\nloaded 0 ";
   run_until(settled);
   CHECK(settled(), "record_type_image: no type change");
   save_changed(2);
   save_changed(3);
   switch_to(idle_bin);
   CHECK(     copies_in(bak, srm, SAVE_BACKUP_CORE_CHANGED) == 2
           && copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, conv,
              SRM_SIZE) == 1
           && copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, pattern,
              SRM_SIZE) == 1,
         "record_type_image: %u copies, %u of the image, %u of the file",
         copies_in(bak, srm, SAVE_BACKUP_CORE_CHANGED),
         copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, conv, SRM_SIZE),
         copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, pattern,
            SRM_SIZE));
   CHECK(log_count("The save type of") == 1,
         "record_type_image: not shown once");
   CHECK(lane_files(srm, SAVE_BACKUP_REASON_LAST, 2, 0),
         "record_type_image: files");
   folder_clear(bak);
   filestream_delete(bin);
   filestream_delete(srm);
   filestream_delete(rec);
   printf("[%s] record_type_image\n", failures == before ? "ok" : "FAIL");
}

/* A save item written and closed as one type, then the content again
 * with another type at its file: copied once before the first write and
 * shown once; nothing more when that type comes again. */
static void lane_type_relaunch_copy(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned char first[SRM_SIZE];
   void *buf       = NULL;
   int64_t len     = 0;
   unsigned before = failures;

   lane_file(srm, "typeboot", "srm");
   CHECK(     save_backups_record_path(rec, sizeof(rec), srm)
           && save_backups_dir(bak, sizeof(bak), srm),
         "type_relaunch_copy: no record path");
   mode_start("typeboot", bin);
   save_changed(5);
   switch_to(idle_bin);
   memset(first, 0, sizeof(first));
   if (filestream_read_file(srm, &buf, &len) && len == SRM_SIZE)
      memcpy(first, buf, SRM_SIZE);
   free(buf);
   CHECK(     len == SRM_SIZE
           && lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 0, 0),
         "type_relaunch_copy: the first session");

   core_boot_type(1);
   switch_to(bin);
   save_changed(6);
   switch_to(idle_bin);
   CHECK(     lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 1, 0)
           && copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, first,
              SRM_SIZE) == 1,
         "type_relaunch_copy: %u copies, %u of the first type's save",
         copies_in(bak, srm, SAVE_BACKUP_CORE_CHANGED),
         copies_holding(bak, srm, SAVE_BACKUP_CORE_CHANGED, first,
            SRM_SIZE));
   CHECK(log_count("The save type of") == 1,
         "type_relaunch_copy: shown %u times",
         log_count("The save type of"));

   switch_to(bin);
   save_changed(7);
   switch_to(idle_bin);
   core_boot_type(0);
   CHECK(     lane_files(srm, SAVE_BACKUP_CORE_CHANGED, 1, 0)
           && log_count("The save type of") == 1,
         "type_relaunch_copy: the new type again, %u copies, shown %u "
         "times", copies_in(bak, srm, SAVE_BACKUP_CORE_CHANGED),
         log_count("The save type of"));
   folder_clear(bak);
   filestream_delete(bin);
   filestream_delete(srm);
   filestream_delete(rec);
   printf("[%s] type_relaunch_copy\n", failures == before ? "ok" : "FAIL");
}

/* Any task, finished or not */
static bool task_any(retro_task_t *task, void *data)
{
   (void)task;
   (void)data;
   return true;
}

static bool queue_empty(void)
{
   task_finder_data_t find;
   find.func     = task_any;
   find.userdata = NULL;
   return !task_queue_find(&find);
}

/* Harvest the completed tasks without advancing the runloop. */
static void queue_drain(void)
{
   unsigned i;
   for (i = 0; i < 10000 && !queue_empty(); i++)
   {
      retro_sleep(1);
      task_queue_check();
   }
}

/* The worker runs when it is scheduled, not within a count of passes. */
static void queue_wait(void)
{
   run_until(queue_empty);
   queue_drain();
}

/* The task queue threaded or not from here, through the setting each
 * load applies; what the setting was */
static bool tasks_threaded(bool on)
{
   settings_t *settings = config_get_ptr();
   bool was             = settings->bools.threaded_data_runloop_enable;
   queue_wait();
   settings->bools.threaded_data_runloop_enable = on;
   retroarch_task_queue_configure();
   task_queue_check();
   return was;
}

/* @bin loaded (from the companion UI with @ui_crc when not NULL), its
 * save changed and written, the task queue empty, closed: its save's
 * record in @r */
static bool crc_session(const char *bin, const char *ui_crc,
      struct save_record *r)
{
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   bool got;
   memset(r, 0, sizeof(*r));
   if (ui_crc)
      switch_to_ui(bin, ui_crc);
   else
      switch_to(bin);
   strlcpy(srm, runloop_state_get_ptr()->name.savefile, sizeof(srm));
   save_changed(5);
   queue_wait();
   switch_to(idle_bin);
   got =    save_backups_record_path(rec, sizeof(rec), srm)
         && save_backups_record_read(rec, r);
   filestream_delete(srm);
   filestream_delete(rec);
   return got;
}

static void put_le(unsigned char *p, uint32_t v, unsigned n)
{
   unsigned i;
   for (i = 0; i < n; i++)
      p[i] = (unsigned char)(v >> (8 * i));
}

/* @path: a zip holding @member, stored */
static bool zip_stored(const char *path, const char *member,
      const void *data, size_t len)
{
   unsigned char *z;
   size_t name_len = strlen(member);
   size_t at       = 30 + name_len + len;
   size_t size     = at + 46 + name_len + 22;
   uint32_t crc    = encoding_crc32(0, (const uint8_t*)data, len);
   bool ok;
   if (!(z = (unsigned char*)calloc(1, size)))
      return false;
   put_le(z, 0x04034b50, 4);
   put_le(z + 4, 10, 2);
   put_le(z + 14, crc, 4);
   put_le(z + 18, (uint32_t)len, 4);
   put_le(z + 22, (uint32_t)len, 4);
   put_le(z + 26, (uint32_t)name_len, 2);
   memcpy(z + 30, member, name_len);
   memcpy(z + 30 + name_len, data, len);
   put_le(z + at, 0x02014b50, 4);
   put_le(z + at + 4, 20, 2);
   put_le(z + at + 6, 10, 2);
   put_le(z + at + 16, crc, 4);
   put_le(z + at + 20, (uint32_t)len, 4);
   put_le(z + at + 24, (uint32_t)len, 4);
   put_le(z + at + 28, (uint32_t)name_len, 2);
   memcpy(z + at + 46, member, name_len);
   put_le(z + at + 46 + name_len, 0x06054b50, 4);
   put_le(z + at + 46 + name_len + 8, 1, 2);
   put_le(z + at + 46 + name_len + 10, 1, 2);
   put_le(z + at + 46 + name_len + 12, (uint32_t)(46 + name_len), 4);
   put_le(z + at + 46 + name_len + 16, (uint32_t)at, 4);
   ok = filestream_write_file(path, z, (int64_t)size);
   free(z);
   return ok;
}

static struct retro_vfs_interface opens_iface;
static char opens_path[PATH_MAX_LENGTH];
static unsigned opens_seen;
#ifndef _WIN32
static char legacy_probe_path[PATH_MAX_LENGTH];
static char legacy_staged_path[PATH_MAX_LENGTH];
static int64_t legacy_stat_size;
static bool legacy_read_fails;
static const unsigned char legacy_blank[SRM_SIZE];

static int RETRO_CALLCONV counting_close(struct retro_vfs_file_handle *file)
{
   bool arrives = *legacy_staged_path
      && string_is_equal(retro_vfs_file_get_path_impl(file), legacy_staged_path);
   int result = retro_vfs_file_close_impl(file);
   if (arrives)
   {
      legacy_staged_path[0] = '\0';
      filestream_write_file(legacy_probe_path, legacy_blank, sizeof(legacy_blank));
   }
   return result;
}

static int64_t RETRO_CALLCONV counting_read(
      struct retro_vfs_file_handle *file, void *data, uint64_t len)
{
   if (legacy_read_fails
         && string_is_equal(retro_vfs_file_get_path_impl(file), legacy_probe_path))
      return -1;
   return retro_vfs_file_read_impl(file, data, len);
}
#endif

static struct retro_vfs_file_handle *RETRO_CALLCONV counting_open(
      const char *path, unsigned mode, unsigned hints)
{
   if (*opens_path && string_is_equal(path, opens_path))
      opens_seen++;
   return retro_vfs_file_open_impl(path, mode, hints);
}

/* Counts filestream opens of @path from now; NULL: stops */
static void opens_watch(const char *path)
{
   struct retro_vfs_interface_info info;
   memset(&opens_iface, 0, sizeof(opens_iface));
   opens_iface.get_path     = retro_vfs_file_get_path_impl;
   opens_iface.open         = counting_open;
   opens_iface.close        = retro_vfs_file_close_impl;
   opens_iface.size         = retro_vfs_file_size_impl;
   opens_iface.tell         = retro_vfs_file_tell_impl;
   opens_iface.seek         = retro_vfs_file_seek_impl;
   opens_iface.read         = retro_vfs_file_read_impl;
#ifndef _WIN32
   opens_iface.close        = counting_close;
   opens_iface.read         = counting_read;
#endif
   opens_iface.write        = retro_vfs_file_write_impl;
   opens_iface.flush        = retro_vfs_file_flush_impl;
   opens_iface.remove       = retro_vfs_file_remove_impl;
   opens_iface.rename       = retro_vfs_file_rename_impl;
   opens_iface.truncate     = retro_vfs_file_truncate_impl;
   opens_iface.stat         = retro_vfs_stat_impl;
   opens_iface.mkdir        = retro_vfs_mkdir_impl;
   opens_iface.stat_64      = retro_vfs_stat_64_impl;
   opens_iface.set_readonly = retro_vfs_set_readonly_impl;
   opens_iface.get_mtime    = retro_vfs_get_mtime_impl;
   opens_iface.set_mtime    = retro_vfs_set_mtime_impl;
   opens_seen    = 0;
   opens_path[0] = '\0';
   if (path)
      strlcpy(opens_path, path, sizeof(opens_path));
   info.required_interface_version = METADATA_REQUIRED_VFS_VERSION;
   info.iface = path ? &opens_iface : NULL;
   filestream_vfs_init(&info);
}

/* @len bytes of a pattern at @path; the bytes' CRC */
static uint32_t rom_write(const char *path, size_t len)
{
   size_t i;
   uint32_t crc;
   unsigned char *rom = (unsigned char*)malloc(len);
   if (!rom)
      return 0;
   for (i = 0; i < len; i++)
      rom[i] = (unsigned char)(i * 31 + (i >> 11));
   crc = encoding_crc32(0, rom, len);
   CHECK(filestream_write_file(path, rom, (int64_t)len), "%s: not written",
         path);
   free(rom);
   return crc;
}

#ifndef _WIN32
/* The content CRC each source gives the record, and none where there
 * is none */
static void lane_record_crc_sources(void)
{
   static char bin[PATH_MAX_LENGTH];
   char zip[PATH_MAX_LENGTH];
   struct save_record r;
   static const char member[] = "zip member bytes";
   static const unsigned char crc_none[] = { 0x9d, 0x0a, 0xd9, 0x6d };
   uint32_t crc;
   bool got;
   unsigned before = failures;

   lane_file(bin, "crcui", "bin");
   filestream_write_file(bin, "mode:crcui", 10);
   got = crc_session(bin, "1a2b3c4d|crc", &r);
   CHECK(got && r.has_crc && r.crc == 0x1a2b3c4d,
         "record_crc_sources: companion UI, %s %08x", got ? "record" : "none",
         (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);

   got = crc_session(bin, "00000000|crc", &r);
   CHECK(got && !r.has_crc,
         "record_crc_sources: companion UI placeholder, %s %08x",
         got ? "record" : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(bin);

   lane_file(bin, "disc", "bin");
   filestream_write_file(bin, "mode:disc", 9);
   got = crc_session(bin, NULL, &r);
   CHECK(got && !r.has_crc, "record_crc_sources: fullpath, %s %08x",
         got ? "record" : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(bin);

   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   lane_file(zip, "crczip", "zip");
   CHECK(zip_stored(zip, "m.bin", member, sizeof(member)),
         "record_crc_sources: no zip");
   crc = encoding_crc32(0, (const uint8_t*)member, sizeof(member));
   strlcpy(bin, zip, sizeof(bin));
   strlcat(bin, "#m.bin", sizeof(bin));
   got = crc_session(bin, NULL, &r);
   CHECK(got && r.has_crc && r.crc == crc,
         "record_crc_sources: zip member, %s %08x, wanted %08x",
         got ? "record" : "none", (unsigned)r.crc, (unsigned)crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(zip);

   /* The archive's directory has no CRC to give (0): the bytes in
    * hand are hashed, and theirs is 0 too */
   lane_file(zip, "crczip0", "zip");
   CHECK(zip_stored(zip, "m.bin", crc_none, sizeof(crc_none)),
         "record_crc_sources: no zip");
   strlcpy(bin, zip, sizeof(bin));
   strlcat(bin, "#m.bin", sizeof(bin));
   got = crc_session(bin, NULL, &r);
   CHECK(got && r.has_crc && !r.crc && r.content_size == 4,
         "record_crc_sources: zip member with CRC 0, %s %08x",
         got ? (r.has_crc ? "record" : "no CRC") : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(zip);

   lane_file(bin, "crcui", "bin");
   rom_write(bin, 1 << 20);
   got = crc_session(bin, "1a2b3c4d|crc", &r);
   CHECK(got && r.has_crc && r.crc == 0x1a2b3c4d,
         "record_crc_sources: companion UI in memory, %s %08x",
         got ? "record" : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(bin);

   lane_file(bin, "crc1m", "bin");
   crc = rom_write(bin, 1 << 20);
   opens_watch(bin);
   got = crc_session(bin, NULL, &r);
   CHECK(     got && r.has_crc && r.crc == crc && opens_seen == 1,
         "record_crc_sources: 1 MiB in memory, %s %08x, wanted %08x, "
         "%u opens", got ? "record" : "none", (unsigned)r.crc,
         (unsigned)crc, opens_seen);
   if (got)
      save_backups_record_free(&r);
   opens_watch(NULL);
   filestream_delete(bin);

   lane_file(bin, "crc65m", "bin");
   rom_write(bin, (size_t)65 << 20);
   opens_watch(bin);
   got = crc_session(bin, NULL, &r);
   CHECK(got && !r.has_crc && opens_seen == 1,
         "record_crc_sources: 65 MiB in memory, %s %08x, %u opens",
         got ? "record" : "none", (unsigned)r.crc, opens_seen);
   if (got)
      save_backups_record_free(&r);
   opens_watch(NULL);
   filestream_delete(bin);
   unsetenv("SAVE_CORE_IN_MEMORY");
   printf("[%s] record_crc_sources\n", failures == before ? "ok" : "FAIL");
}

/* Soft-patched content gives no CRC: the bytes are not the file's */
static void lane_crc_patched_none(void)
{
   static const unsigned char ips[] = { 'P', 'A', 'T', 'C', 'H',
      0, 0, 1, 0, 1, 0x42, 'E', 'O', 'F' };
   static char bin[PATH_MAX_LENGTH];
   char patch[PATH_MAX_LENGTH];
   struct save_record r;
   bool got;
   unsigned before = failures;

   lane_file(bin, "crcpatch", "bin");
   lane_file(patch, "crcpatch", "ips");
   filestream_write_file(bin, "mode:crcpatch", 13);
   filestream_write_file(patch, ips, sizeof(ips));
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   ra_log_start();
   got = crc_session(bin, NULL, &r);
   unsetenv("SAVE_CORE_IN_MEMORY");
   CHECK(log_count("[Patch] Found") == 1, "crc_patched_none: not patched");
   CHECK(got && !r.has_crc, "crc_patched_none: %s %08x",
         got ? "record" : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(bin);
   filestream_delete(patch);
   printf("[%s] crc_patched_none\n", failures == before ? "ok" : "FAIL");
}
#endif

#ifndef _WIN32
/* C2's lanes: saves in <dir>/c2/saves, content in <dir>/c2/roms */
static char c2_root[PATH_MAX_LENGTH];
static char c2_saves[PATH_MAX_LENGTH];
static char c2_roms[PATH_MAX_LENGTH];
static char c2_conf[DIR_MAX_LENGTH];
/* save_folders.json, and where c2_setup() keeps the run's */
static char c2_folders[PATH_MAX_LENGTH];
static char c2_folders_kept[PATH_MAX_LENGTH];
/* Where the content's saves go: c2_saves, or its core's folder there */
static char c2_dir[PATH_MAX_LENGTH];
/* Saves sorted by core while C2's content runs */
static bool c2_sorted;

/* Stats of one path, from any thread; stats under a prefix wait: on
 * the task thread with threads, each one without. */
static struct retro_vfs_interface stats_iface;
static char stats_path[PATH_MAX_LENGTH];
static retro_atomic_int_t stats_seen;
static retro_atomic_int_t stats_watching;
/* Every listing, of any folder */
static retro_atomic_int_t stats_dirs;
static char stall_prefix[PATH_MAX_LENGTH];
static retro_atomic_int_t stall_ms;
/* Storage that ignores case: a stat of "x.SRM" answers for "x.srm" */
static retro_atomic_int_t stats_fold;
#ifdef HAVE_THREADS
static uintptr_t main_thread;
#endif

/* A stat of appear_on writes appear_data to appear_path, once */
static char appear_on[PATH_MAX_LENGTH];
static char appear_path[PATH_MAX_LENGTH];
static const unsigned char *appear_data;
static size_t appear_len;

/* @path, its extension lower-cased in @s while stats_fold is on */
static const char *stats_folded(char *s, const char *path)
{
   char *ext;
   if (!retro_atomic_load_acquire_int(&stats_fold))
      return path;
   strlcpy(s, path, PATH_MAX_LENGTH);
   for (ext = (char*)path_get_extension(s); *ext; ext++)
      if (*ext >= 'A' && *ext <= 'Z')
         *ext += 'a' - 'A';
   return s;
}

static int RETRO_CALLCONV stats_stat(const char *path, int64_t *size)
{
   int ret;
   unsigned ms = (unsigned)retro_atomic_load_acquire_int(&stall_ms);
   if (     retro_atomic_load_acquire_int(&stats_watching)
         && string_is_equal(path, stats_path))
      retro_atomic_fetch_add_int(&stats_seen, 1);
   if (*appear_on && string_is_equal(path, appear_on))
   {
      appear_on[0] = '\0';
      filestream_write_file(appear_path, appear_data, (int64_t)appear_len);
   }
   if (ms && *stall_prefix && string_starts_with(path, stall_prefix))
   {
#ifdef HAVE_THREADS
      if (sthread_get_current_thread_id() != main_thread)
         retro_sleep(ms);
#else
      retro_sleep(10);
#endif
   }
   if (retro_atomic_load_acquire_int(&stats_fold))
   {
      char folded[PATH_MAX_LENGTH];
      return retro_vfs_stat_64_impl(stats_folded(folded, path), size);
   }
   ret = retro_vfs_stat_64_impl(path, size);
   if (     (ret & RETRO_VFS_STAT_IS_VALID) && size
         && string_is_equal(path, legacy_probe_path))
      *size = legacy_stat_size;
   return ret;
}

static struct retro_vfs_dir_handle *RETRO_CALLCONV stats_opendir(
      const char *dir, bool include_hidden)
{
   retro_atomic_fetch_add_int(&stats_dirs, 1);
   if (     retro_atomic_load_acquire_int(&stats_watching)
         && string_is_equal(dir, stats_path))
      retro_atomic_fetch_add_int(&stats_seen, 1);
   return retro_vfs_opendir_impl(dir, include_hidden);
}

static int RETRO_CALLCONV stats_mtime(const char *path, int64_t *mtime)
{
   char folded[PATH_MAX_LENGTH];
   return retro_vfs_get_mtime_impl(stats_folded(folded, path), mtime);
}

/* As save_find.c: where case counts, a second stat with the extension
 * upper-cased */
#if defined(_WIN32) || (defined(__APPLE__) && !TARGET_OS_IPHONE)
#define C2_CASE_STAT 0
#else
#define C2_CASE_STAT 1
#endif

static void stats_hook(bool on)
{
   struct retro_vfs_interface_info info;
   memset(&stats_iface, 0, sizeof(stats_iface));
   stats_iface.stat         = retro_vfs_stat_impl;
   stats_iface.mkdir        = retro_vfs_mkdir_impl;
   stats_iface.stat_64      = stats_stat;
   stats_iface.set_readonly = retro_vfs_set_readonly_impl;
   stats_iface.get_mtime    = stats_mtime;
   stats_iface.set_mtime    = retro_vfs_set_mtime_impl;
   stats_iface.opendir         = stats_opendir;
   stats_iface.readdir         = retro_vfs_readdir_impl;
   stats_iface.dirent_get_name = retro_vfs_dirent_get_name_impl;
   stats_iface.dirent_is_dir   = retro_vfs_dirent_is_dir_impl;
   stats_iface.closedir        = retro_vfs_closedir_impl;
   stats_iface.dirent_stat     = retro_vfs_dirent_stat_impl;
#ifdef HAVE_THREADS
   main_thread = sthread_get_current_thread_id();
#endif
   info.required_interface_version = METADATA_REQUIRED_VFS_VERSION;
   info.iface = on ? &stats_iface : NULL;
   path_vfs_init(&info);
   dirent_vfs_init(&info);
}

/* Counts the stats and listings of @path from now; "": none */
static void stats_watch(const char *path)
{
   retro_atomic_store_release_int(&stats_watching, 0);
   /* A stat that loaded the old flag may still read the path */
   if (!*path)
      return;
   strlcpy(stats_path, path, sizeof(stats_path));
   retro_atomic_store_release_int(&stats_seen, 0);
   retro_atomic_store_release_int(&stats_watching, 1);
}

static unsigned stats_of(const char *path)
{
   if (     !retro_atomic_load_acquire_int(&stats_watching)
         || !string_is_equal(path, stats_path))
      return 0;
   return (unsigned)retro_atomic_load_acquire_int(&stats_seen);
}

/* Stats of paths starting with @prefix wait @ms (threads); 0: none */
static void stall(const char *prefix, unsigned ms)
{
   retro_atomic_store_release_int(&stall_ms, 0);
   /* A stat that loaded the old delay may still read the prefix */
   if (!ms)
      return;
   strlcpy(stall_prefix, prefix, sizeof(stall_prefix));
   retro_atomic_store_release_int(&stall_ms, (int)ms);
}

/* <folder>/<name>.<ext> */
static void c2_file(char *s, const char *folder, const char *name,
      const char *ext)
{
   char base[64];
   snprintf(base, sizeof(base), "%s.%s", name, ext);
   fill_pathname_join(s, folder, base, PATH_MAX_LENGTH);
}

/* Where an old cloud sync kept its backups, in @s */
static void c2_cloud_dir(char *s, size_t len)
{
   fill_pathname_join_special(s,
         config_get_ptr()->paths.directory_core_assets, "cloud_backups",
         len);
}

/* An injected platform for C2's lanes: Linux with its home @home */
static void c2_platform_linux(struct save_find_platform *plat,
      const char *home)
{
   memset(plat, 0, sizeof(*plat));
   plat->os   = SAVE_FIND_OS_LINUX;
   plat->home = home;
   save_find_set_platform(plat);
}

/* C2's lanes search a home of their own (<c2>/home), not $HOME */
static void c2_setup(void)
{
   static struct save_find_platform plat;
   static char home[PATH_MAX_LENGTH];
   char *conf = dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED);
   fill_pathname_join(c2_root, dir, "c2", sizeof(c2_root));
   fill_pathname_join(home, c2_root, "home", sizeof(home));
   c2_platform_linux(&plat, home);
   fill_pathname_join(c2_saves, c2_root, "saves", sizeof(c2_saves));
   fill_pathname_join(c2_roms, c2_root, "roms", sizeof(c2_roms));
   path_mkdir(c2_saves);
   path_mkdir(c2_roms);
   /* Older lanes' save roots are not C2's to search */
   fill_pathname_join(c2_folders, dir, SAVE_BACKUPS_FOLDERS_FILE,
         sizeof(c2_folders));
   fill_pathname_join(c2_folders_kept, c2_root, "save_folders.kept",
         sizeof(c2_folders_kept));
   filestream_rename(c2_folders, c2_folders_kept);
   strlcpy(c2_conf, conf, sizeof(c2_conf));
   strlcpy(conf, c2_saves, DIR_MAX_LENGTH);
   strlcpy(c2_dir, c2_saves, sizeof(c2_dir));
   stats_hook(true);
   stats_watch("");
   stall("", 0);
}

/* The content closed by switching to idle, which keeps its saves in
 * the run dir */
static void c2_close(void)
{
   char *conf     = dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED);
   bool *by_core  = &config_get_ptr()->bools.sort_savefiles_enable;
   stall("", 0);
   strlcpy(conf, c2_conf, DIR_MAX_LENGTH);
   *by_core       = false;
   switch_to(idle_bin);
   queue_wait();
   /* Idle's root is not an older one of C2's */
   filestream_delete(c2_folders);
   *by_core       = c2_sorted;
   strlcpy(conf, c2_saves, DIR_MAX_LENGTH);
}

static void c2_done(void)
{
   c2_close();
   if (path_is_valid(c2_folders_kept))
      filestream_rename(c2_folders_kept, c2_folders);
   strlcpy(dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED), c2_conf,
         DIR_MAX_LENGTH);
   save_find_set_platform(NULL);
   stats_hook(false);
   tree_clear(c2_root);
}

/* <c2>/roms/<name>.bin holding @text pushed, as @bin; its eep made
 * present when missing */
static void c2_push(const char *name, const char *text, char *bin)
{
   content_ctx_info_t info;
   char eep[PATH_MAX_LENGTH];
   unsigned char e[EEP_SIZE];
   c2_file(bin, c2_roms, name, "bin");
   c2_file(eep, c2_dir, name, "eep");
   filestream_write_file(bin, text, strlen(text));
   memset(e, 0x11, sizeof(e));
   if (!path_is_valid(eep))
      save_plant(eep, e, sizeof(e));
   memset(&info, 0, sizeof(info));
   ra_log_start();
   log_mark = strlen(core_log());
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "%s did not start", bin);
   gaps_start();
}

/* c2_push(), run */
static void c2_start(const char *name, const char *text, char *bin)
{
   c2_push(name, text, bin);
   run_until_ms(mode_ran, 10000);
   CHECK(mode_ran(), "%s did not run", name);
}

static unsigned found_num(void)
{
   const struct save_found_list *l = save_find_found();
   return l ? (unsigned)l->num : 0;
}

static bool discovery_held(void)
{
   return    content_running() && !runloop_state_get_ptr()->content_switching
          && (runloop_state_get_ptr()->save_load_hold
             & SAVE_LOAD_HOLD_DISCOVERY);
}

/* Candidate stats delayed: the frame loop runs on, the save loads
 * after them, and the candidate is offered, never copied */
static void lane_find_hold_main_loop(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   const char *loaded;
   const char *run;
   retro_time_t t0;
   unsigned span;
   bool held;
   unsigned before = failures;
#ifdef HAVE_THREADS
   unsigned stalled = 1900;
#else
   unsigned stalled = 10;
#endif

   c2_setup();
   c2_file(exp, c2_saves, "hold", "srm");
   c2_file(bait, c2_roms, "hold", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);
#ifdef HAVE_THREADS
   stall(bait, 2000);
#else
   stall(bait, 1);
#endif
   c2_push("hold", "game hold", bin);
   t0 = cpu_features_get_time_usec();
   run_until_ms(discovery_held, 10000);
   held = discovery_held();
   run_until_ms(mode_ran, 10000);
   span = (unsigned)((cpu_features_get_time_usec() - t0) / 1000);
   CHECK(mode_ran(), "find_hold_main_loop: did not run");
   CHECK(held && span >= stalled,
         "find_hold_main_loop: held %d, %u ms: the stall missed", held, span);
   CHECK(log_count("were found elsewhere") == 1,
         "find_hold_main_loop: told %u times", log_count("were found elsewhere"));
   loaded = strstr(core_log() + log_mark, "loaded");
   run    = strstr(core_log() + log_mark, "\nrun");
   CHECK(max_iterate_gap_ms() < 50, "find_hold_main_loop: a %u ms gap",
         max_iterate_gap_ms());
   CHECK(loaded && run && loaded < run, "find_hold_main_loop: order:\n%s",
         core_log() + log_mark);
   l = save_find_found();
   CHECK(l && l->num == 1 && l->found[0].row == 3,
         "find_hold_main_loop: %u found", found_num());
   CHECK(lane_files(exp, SAVE_BACKUP_REASON_LAST, 0, 0) && !path_is_valid(exp),
         "find_hold_main_loop: copied, or written");
   c2_done();
   printf("[%s] find_hold_main_loop\n", failures == before ? "ok" : "FAIL");
}

#ifdef HAVE_THREADS
/* No discovery for a netplay client, a BSV recording or run-ahead's
 * second instance */
static void lane_find_off_netplay_bsv_secondary(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   char tmp[PATH_MAX_LENGTH];
#ifdef HAVE_NETWORKING
   char server[sizeof(config_get_ptr()->paths.netplay_server)];
   unsigned port                  = config_get_ptr()->uints.netplay_port;
#endif
   settings_t *settings           = config_get_ptr();
   input_driver_state_t *input_st = input_state_get_ptr();
   unsigned before                = failures;

   c2_setup();
   c2_file(exp, c2_saves, "off", "srm");
   c2_file(bait, c2_roms, "off", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);

#ifdef HAVE_NETWORKING
   /* A client of a port nothing listens on */
   strlcpy(server, settings->paths.netplay_server, sizeof(server));
   strlcpy(settings->paths.netplay_server, "127.0.0.1",
         sizeof(settings->paths.netplay_server));
   settings->uints.netplay_port = 1;
   netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
   stats_watch(bait);
   c2_push("off", "game off", bin);
   queue_wait();
   CHECK(stats_of(bait) == 0, "find_off: netplay: %u stats", stats_of(bait));
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
   command_event(CMD_EVENT_NETPLAY_DEINIT, NULL);
   strlcpy(settings->paths.netplay_server, server,
         sizeof(settings->paths.netplay_server));
   settings->uints.netplay_port = port;
   c2_close();
#endif

   filestream_delete(exp);
   c2_file(tmp, c2_root, "off", "bsv");
   strlcpy(input_st->bsv_movie_state.movie_start_path, tmp,
         sizeof(input_st->bsv_movie_state.movie_start_path));
   input_st->bsv_movie_state.flags |= BSV_FLAG_MOVIE_START_RECORDING;
   stats_watch(bait);
   c2_start("off", "game off", bin);
   input_st->bsv_movie_state.flags &= ~BSV_FLAG_MOVIE_START_RECORDING;
   queue_wait();
   CHECK(stats_of(bait) == 0, "find_off: bsv: %u stats", stats_of(bait));
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   c2_close();

   filestream_delete(exp);
   fill_pathname_join(tmp, c2_root, "tmp", sizeof(tmp));
   path_mkdir(tmp);
   setenv("TMPDIR", tmp, 1);
   settings->bools.run_ahead_enabled            = true;
   settings->uints.run_ahead_frames             = 1;
   settings->bools.run_ahead_secondary_instance = true;
   stats_watch(bait);
   c2_start("off", "game off", bin);
   passes(5);
   queue_wait();
   CHECK(stats_of(bait) == 1, "find_off: run-ahead: %u stats",
         stats_of(bait));
   settings->bools.run_ahead_enabled            = false;
   settings->bools.run_ahead_secondary_instance = false;
   c2_close();
   unsetenv("TMPDIR");

   c2_done();
   printf("[%s] find_off_netplay_bsv_secondary\n",
         failures == before ? "ok" : "FAIL");
}
#endif

/* The expected file as the core's fresh card: missing */
static void lane_find_fresh_card(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   unsigned char card[SRM_SIZE];
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "fresh", "srm");
   c2_file(bait, c2_roms, "fresh", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);

   memset(card, 0x5a, sizeof(card));
   save_plant(exp, card, sizeof(card));
   c2_start("fresh", "mode:fresh", bin);
   CHECK(found_num() == 1, "find_fresh_card: the core's bytes: %u found",
         found_num());
   c2_close();

   memset(card, 0xff, sizeof(card));
   save_plant(exp, card, sizeof(card));
   c2_start("fresh", "mode:fresh", bin);
   CHECK(found_num() == 1, "find_fresh_card: 0xff: %u found", found_num());
   c2_close();

   save_plant(exp, pattern, SRM_SIZE);
   stats_watch(bait);
   c2_start("fresh", "mode:fresh", bin);
   queue_wait();
   CHECK(!save_find_found() && stats_of(bait) == 0,
         "find_fresh_card: a save: %u found, %u stats", found_num(),
         stats_of(bait));
#if defined(HAVE_COMPRESSION)
   c2_close();
   /* A compressed blank card of a tiny memory is larger than it */
   {
      char eep[PATH_MAX_LENGTH];
      char rec[PATH_MAX_LENGTH];
      const struct save_found_list *l;
      unsigned char blank[EEP_SIZE];
      memset(blank, 0, sizeof(blank));
      save_plant(exp, pattern, SRM_SIZE);
      c2_file(eep, c2_saves, "fresh", "eep");
      rzipstream_write_file(eep, blank, sizeof(blank));
      record_plant(eep, "1", rec);
      c2_file(bait, c2_roms, "fresh", "eep");
      filestream_write_file(bait, pattern, EEP_SIZE);
      c2_start("fresh", "mode:fresh", bin);
      l = save_find_found();
      CHECK(     path_get_size(eep) > EEP_SIZE
              && l && l->num == 1 && string_is_equal(l->found[0].path, bait),
            "find_fresh_card: compressed blank: %u found", found_num());
   }
#endif
   c2_done();
   printf("[%s] find_fresh_card\n", failures == before ? "ok" : "FAIL");
}

static void lane_find_empty_file(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "empty", "srm");
   c2_file(bait, c2_roms, "empty", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);
   save_plant(exp, "", 0);
   c2_start("empty", "game empty", bin);
   CHECK(found_num() == 1, "find_empty_file: %u found", found_num());
   c2_done();
   printf("[%s] find_empty_file\n", failures == before ? "ok" : "FAIL");
}

/* No save RAM reported at the load: its file is looked for anyway */
static void lane_find_no_memory(void)
{
   char bin[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_setup();
   c2_file(bait, c2_roms, "nosram", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);
   c2_start("nosram", "mode:nosram", bin);
   l = save_find_found();
   CHECK(l && l->num == 1 && string_is_equal(l->found[0].path, bait),
         "find_no_memory: %u found", found_num());
   c2_done();
   printf("[%s] find_no_memory\n", failures == before ? "ok" : "FAIL");
}

static bool hold_done(void)
{
   return    content_running() && !runloop_state_get_ptr()->content_switching
          && !runloop_state_get_ptr()->save_load_hold;
}

/* 64 MiB in memory, hashed by discovery before the save load, a step a
 * pass on an unthreaded task queue. Left to finish, it gives the
 * record its CRC. Closed while discovery hashes, its CRC reaches
 * neither it nor the next content */
static void lane_crc_close_while_hashing(void)
{
   static char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char last[PATH_MAX_LENGTH];
   content_ctx_info_t info;
   struct save_record r;
   uint32_t crc;
   bool got;
   unsigned i;
   bool threaded   = tasks_threaded(false);
   unsigned before = failures;

   lane_file(bin, "crcclose", "bin");
   crc = rom_write(bin, (size_t)64 << 20);
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   got = crc_session(bin, NULL, &r);
   CHECK(got && r.has_crc && r.crc == crc,
         "crc_close_while_hashing: 64 MiB, %s %08x, wanted %08x",
         got ? "record" : "none", (unsigned)r.crc, (unsigned)crc);
   if (got)
      save_backups_record_free(&r);

   /* Past the search's last step, the old cloud sync's listing, each
    * pass hashes a step */
   c2_cloud_dir(last, sizeof(last));
   fill_pathname_join(last, last, "saves", sizeof(last));
   stats_hook(true);
   memset(&info, 0, sizeof(info));
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(bin, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "%s did not start", bin);
   run_until_ms(discovery_held, 10000);
   stats_watch(last);
   for (i = 0; i < 1000 && discovery_held() && !stats_of(last); i++)
      task_queue_check();
   task_queue_check();
   task_queue_check();
   CHECK(discovery_held() && stats_of(last),
         "crc_close_while_hashing: held %d at the close, %u stats",
         discovery_held(), stats_of(last));
   strlcpy(srm, runloop_state_get_ptr()->name.savefile, sizeof(srm));
   unsetenv("SAVE_CORE_IN_MEMORY");
   stats_watch("");
   stats_hook(false);
   switch_to(idle_bin);
   memset(&r, 0, sizeof(r));
   got =    save_backups_record_path(rec, sizeof(rec), srm)
         && save_backups_record_read(rec, &r);
   CHECK(!got || !r.has_crc, "crc_close_while_hashing: closed, %08x",
         (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(rec);

   memset(&r, 0, sizeof(r));
   strlcpy(srm, runloop_state_get_ptr()->name.savefile, sizeof(srm));
   save_changed(5);
   queue_wait();
   switch_to(idle_bin);
   got =    save_backups_record_path(rec, sizeof(rec), srm)
         && save_backups_record_read(rec, &r);
   CHECK(got && !r.has_crc, "crc_close_while_hashing: idle, %s %08x",
         got ? "record" : "none", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   filestream_delete(rec);
   filestream_delete(bin);
   tasks_threaded(threaded);
   printf("[%s] crc_close_while_hashing\n",
         failures == before ? "ok" : "FAIL");
}

/* A loose cartridge's save is compared by the CRC discovery hashes at
 * the load: another game's bytes at the same path keep the first
 * game's save as an other-content copy, with its notices */
static void lane_replaced_loose_rom(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned char first[SRM_SIZE];
   void *buf       = NULL;
   int64_t len     = 0;
   unsigned before = failures;

   c2_setup();
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   c2_file(exp, c2_dir, "rp", "srm");
   c2_start("rp", "game rp", bin);
   save_changed(7);
   queue_wait();
   c2_close();
   memset(first, 0, sizeof(first));
   CHECK(   filestream_read_file(exp, &buf, &len) && len == SRM_SIZE,
         "replaced_loose_rom: first save %d bytes", (int)len);
   if (buf && len == SRM_SIZE)
      memcpy(first, buf, SRM_SIZE);
   free(buf);
   c2_start("rp", "other game, same name", bin);
   save_changed(9);
   queue_wait();
   c2_close();
   fill_pathname_join(bak, c2_saves, "backups", sizeof(bak));
   CHECK(   copies_holding(bak, exp, SAVE_BACKUP_OTHER_CONTENT, first,
               SRM_SIZE) == 1
         && log_count("was written by another game") == 2,
         "replaced_loose_rom: %u copies of the first game's save, %u notices",
         copies_holding(bak, exp, SAVE_BACKUP_OTHER_CONTENT, first, SRM_SIZE),
         log_count("was written by another game"));
   unsetenv("SAVE_CORE_IN_MEMORY");
   c2_done();
   printf("[%s] replaced_loose_rom\n", failures == before ? "ok" : "FAIL");
}

/* The same bytes moved to another folder: the same game, so no copy
 * and no notice */
static void lane_moved_loose_rom(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   char moved[PATH_MAX_LENGTH];
   unsigned n;
   unsigned before = failures;

   c2_setup();
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   c2_file(exp, c2_dir, "mv", "srm");
   c2_start("mv", "game mv", bin);
   save_changed(5);
   queue_wait();
   c2_close();
   fill_pathname_join(moved, c2_root, "moved", sizeof(moved));
   path_mkdir(moved);
   c2_file(moved, moved, "mv", "bin");
   filestream_rename(bin, moved);
   ra_log_start();
   switch_to(moved);
   save_changed(5);
   queue_wait();
   c2_close();
   c2_file(eep, c2_dir, "mv", "eep");
   fill_pathname_join(bak, c2_saves, "backups", sizeof(bak));
   n =   copies_in(bak, exp, SAVE_BACKUP_OTHER_CONTENT)
       + copies_in(bak, eep, SAVE_BACKUP_OTHER_CONTENT);
   CHECK(n == 0 && log_count("was written by another game") == 0,
         "moved_loose_rom: %u other-content copies, %u notices", n,
         log_count("was written by another game"));
   unsetenv("SAVE_CORE_IN_MEMORY");
   c2_done();
   printf("[%s] moved_loose_rom\n", failures == before ? "ok" : "FAIL");
}

#ifdef HAVE_CLOUDSYNC
static bool sync_held(void)
{
   return    content_running() && !runloop_state_get_ptr()->content_switching
          && (runloop_state_get_ptr()->save_load_hold
             & SAVE_LOAD_HOLD_CLOUD_SYNC);
}

/* Discovery waits for a sync at the load, then looks for what the
 * sync left missing; the expected files are live meanwhile */
static void lane_find_after_cloud_sync(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "cs", "srm");
   c2_file(bait, c2_roms, "cs", "srm");
   filestream_write_file(bait, pattern, SRM_SIZE);
   stats_watch(bait);
   sync_running = true;
   c2_push("cs", "game cs", bin);
   run_until_ms(sync_held, 10000);
   sync_running = false;
   queue_wait();
   CHECK(sync_held() && stats_of(bait) == 0,
         "find_after_cloud_sync: %u stats while the sync holds",
         stats_of(bait));
   save_plant(exp, pattern, SRM_SIZE);
   runloop_save_load_release(SAVE_LOAD_HOLD_CLOUD_SYNC);
   run_until_ms(mode_ran, 10000);
   queue_wait();
   CHECK(!save_find_found() && stats_of(bait) == 0,
         "find_after_cloud_sync: synced: %u found, %u stats", found_num(),
         stats_of(bait));
   c2_close();

   filestream_delete(exp);
   if (save_backups_record_path(rec, sizeof(rec), exp))
      filestream_delete(rec);
#ifdef HAVE_THREADS
   stall(bait, 2000);
#else
   stall(bait, 1);
#endif
   sync_running = true;
   c2_push("cs", "game cs", bin);
   run_until_ms(sync_held, 10000);
   sync_running = false;
   runloop_save_load_release(SAVE_LOAD_HOLD_CLOUD_SYNC);
   run_until_ms(discovery_held, 10000);
   CHECK(discovery_held() && content_savefile_is_live(exp),
         "find_after_cloud_sync: the expected file not live while held");
   run_until_ms(mode_ran, 10000);
   CHECK(found_num() == 1, "find_after_cloud_sync: %u found", found_num());
   c2_done();
   printf("[%s] find_after_cloud_sync\n", failures == before ? "ok" : "FAIL");
}
#endif

/* An item whose legacy file is there is present: nothing looked for */
static void lane_find_item_legacy_present(void)
{
   char bin[PATH_MAX_LENGTH];
   char old[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_setup();
   c2_file(old, c2_saves, "lg", "old");
   c2_file(bait, c2_roms, "lg", "srm");
   filestream_write_file(old, pattern, SRM_SIZE);
   filestream_write_file(bait, pattern, SRM_SIZE);
   stats_watch(bait);
   c2_start("lg", "mode:convert", bin);
   queue_wait();
   CHECK(!save_find_found() && stats_of(bait) == 0,
         "find_item_legacy_present: %u found, %u stats", found_num(),
         stats_of(bait));
   c2_done();
   printf("[%s] find_item_legacy_present\n",
         failures == before ? "ok" : "FAIL");
}

/* Row 1's setup: the core runs from <c2>/cores beside "Other Core",
 * both "Save Test" by their info files; saves sorted by core; the
 * content in memory, so discovery hashes it */
static char c2_other[PATH_MAX_LENGTH];
static char c2_core_kept[PATH_MAX_LENGTH];
static char c2_libretro_kept[DIR_MAX_LENGTH];
static char c2_info_kept[PATH_MAX_LENGTH];

static void c2_siblings(void)
{
   static const char *const infos[2][2] = {
      { "save_core_libretro", "save_core" },
      { "other_core_libretro", "Other Core" } };
   settings_t *settings = config_get_ptr();
   const char *ext      = strrchr(CORE_NAME, '.');
   char cores[PATH_MAX_LENGTH];
   char info[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char text[128];
   bool force           = true;
   unsigned i;

   c2_setup();
   fill_pathname_join(cores, c2_root, "cores", sizeof(cores));
   fill_pathname_join(info, c2_root, "info", sizeof(info));
   path_mkdir(cores);
   path_mkdir(info);
   strlcpy(c2_core_kept, core_path, sizeof(c2_core_kept));
   for (i = 0; i < 2; i++)
   {
      snprintf(text, sizeof(text), "%s%s", infos[i][0], ext);
      fill_pathname_join(p, cores, text, sizeof(p));
      /* A link, not a copy: a copy loads as a second instance of the
       * core, whose log the harness does not read */
      if (!i)
      {
         strlcpy(core_path, p, sizeof(core_path));
         CHECK(!symlink(c2_core_kept, core_path), "c2_siblings: no link");
      }
      else
         filestream_write_file(p, "", 0);
      snprintf(text, sizeof(text), "%s.info", infos[i][0]);
      fill_pathname_join(p, info, text, sizeof(p));
      snprintf(text, sizeof(text),
            "corename = \"%s\"\nsystemname = \"Save Test\"\n", infos[i][1]);
      filestream_write_file(p, text, (int64_t)strlen(text));
   }
   strlcpy(c2_libretro_kept, settings->paths.directory_libretro,
         sizeof(c2_libretro_kept));
   strlcpy(c2_info_kept, settings->paths.path_libretro_info,
         sizeof(c2_info_kept));
   strlcpy(settings->paths.directory_libretro, cores,
         sizeof(settings->paths.directory_libretro));
   strlcpy(settings->paths.path_libretro_info, info,
         sizeof(settings->paths.path_libretro_info));
   command_event(CMD_EVENT_CORE_INFO_INIT, &force);
   c2_sorted                               = true;
   settings->bools.sort_savefiles_enable   = true;
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   fill_pathname_join(c2_dir, c2_saves, "save_core", sizeof(c2_dir));
   fill_pathname_join(c2_other, c2_saves, "Other Core", sizeof(c2_other));
   path_mkdir(c2_dir);
   path_mkdir(c2_other);
}

static void c2_siblings_done(void)
{
   settings_t *settings = config_get_ptr();
   bool force           = true;
   unsetenv("SAVE_CORE_IN_MEMORY");
   c2_sorted = false;
   strlcpy(core_path, c2_core_kept, sizeof(core_path));
   strlcpy(settings->paths.directory_libretro, c2_libretro_kept,
         sizeof(settings->paths.directory_libretro));
   strlcpy(settings->paths.path_libretro_info, c2_info_kept,
         sizeof(settings->paths.path_libretro_info));
   command_event(CMD_EVENT_CORE_INFO_INIT, &force);
   c2_done();
}

/* @path's record under @root: written by Other Core, as "other_core",
 * for @system's content @text (no CRC when NULL), declining @declined
 * when not NULL */
static void c2_record_as(const char *path, const char *root,
      const char *system, const char *text,
      const struct save_record_declined *declined)
{
   char rec[PATH_MAX_LENGTH];
   struct save_record r;
   memset(&r, 0, sizeof(r));
   r.save          = (char*)path;
   r.core_name     = (char*)"other_core";
   r.core_version  = (char*)"1";
   r.system        = (char*)system;
   r.content_size  = -1;
   r.type_size     = -1;
   r.type_cut_size = -1;
   if (text)
   {
      r.crc        = encoding_crc32(0, (const uint8_t*)text, strlen(text));
      r.has_crc    = true;
   }
   if (declined)
   {
      r.declined     = (struct save_record_declined*)declined;
      r.num_declined = 1;
   }
   CHECK(   save_backups_record_path_in(rec, sizeof(rec), root, path)
         && save_backups_record_write(rec, &r, NULL, false),
         "%s: no record", path);
}

static void c2_record(const char *path, const char *root, const char *text,
      const struct save_record_declined *declined)
{
   c2_record_as(path, root, "Save Test", text, declined);
}

static void find_legacy_stat(const char *stem, int64_t size,
      bool empty, bool late, bool unreadable)
{
   static char bin[PATH_MAX_LENGTH], expected[PATH_MAX_LENGTH];
   static char source[PATH_MAX_LENGTH], first[PATH_MAX_LENGTH];
   c2_siblings();
   c2_file(expected, c2_dir, stem, "srm");
   c2_file(source, c2_other, stem, "srm");
   filestream_write_file(source, pattern, SRM_SIZE);
   c2_record(source, c2_saves, "mode:convert", NULL);
   c2_file(legacy_probe_path, c2_dir, stem, late ? "older" : "old");
   legacy_stat_size = size;
   if (late)
   {
      c2_file(first, c2_dir, stem, "old");
      filestream_write_file(first, "", 0);
      CHECK(filestream_atomic_temp_name(legacy_staged_path,
               sizeof(legacy_staged_path), expected), "%s: no temp", stem);
   }
   else
      filestream_write_file(legacy_probe_path, legacy_blank, empty ? 0 : SRM_SIZE);
   legacy_read_fails = unreadable;
   opens_watch(expected);
   ra_log_start();
   c2_start(stem, "mode:convert", bin);
   queue_wait();
   CHECK((log_count("(copied)") == 1) == empty, "%s: candidate %s", stem,
         empty ? "not copied" : "copied over the legacy save");
   CHECK(!late || (!*legacy_staged_path && found_num() == 1),
         "%s: the late candidate was not staged and offered", stem);
   CHECK(file_holds(source, pattern, SRM_SIZE), "%s: source changed", stem);
   opens_watch(NULL);
   legacy_read_fails = false;
   if (!empty)
      CHECK(file_holds(legacy_probe_path, legacy_blank, SRM_SIZE),
            "%s: legacy bytes changed", stem);
   legacy_staged_path[0] = '\0';
   legacy_probe_path[0] = '\0';
   c2_siblings_done();
}

static void lane_find_legacy_zero_stat(void)
{
   unsigned before = failures;
   find_legacy_stat("legacy_zero", 0, false, false, false);
   find_legacy_stat("legacy_late", 0, false, true, false);
   find_legacy_stat("legacy_empty", 0, true, false, false);
   find_legacy_stat("legacy_unreadable", 0, false, false, true);
   find_legacy_stat("legacy_unknown", -1, false, false, false);
   find_legacy_stat("legacy_fresh", SRM_SIZE, false, false, false);
   printf("[%s] find_legacy_zero_stat\n", failures == before ? "ok" : "FAIL");
}

static void c2_record_delete(const char *path, const char *root)
{
   char rec[PATH_MAX_LENGTH];
   if (save_backups_record_path_in(rec, sizeof(rec), root, path))
      filestream_delete(rec);
}

static int64_t mtime_of(const char *path)
{
   int64_t mtime = 0;
   path_get_mtime(path, &mtime);
   return mtime;
}

/* save_core's line for save RAM loaded with @data */
static void loaded_line(char *s, size_t len, const unsigned char *data)
{
   unsigned i, sum = 0;
   for (i = 0; i < SRM_SIZE; i++)
      sum += data[i];
   snprintf(s, len, "loaded 0 %u\n", sum);
}

/* Content switched while discovery holds it: the old task's result
 * reaches neither the next content's list nor its hold, and its sure
 * candidate is not copied after the close; the next load copies it
 * and tells */
static void lane_find_unload_while_held(void)
{
   char bin[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char bait[PATH_MAX_LENGTH];
   char last[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   bool threaded;
   unsigned i;
   unsigned before = failures;

   c2_siblings();
   /* The search's last step: the old cloud sync's listing (row 7) */
   c2_cloud_dir(last, sizeof(last));
   fill_pathname_join(last, last, "saves/save_core", sizeof(last));
   /* The one sure candidate: Other Core's, with this content's record */
   c2_file(exp, c2_dir, "ua", "srm");
   c2_file(src, c2_other, "ua", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_record(src, c2_saves, "game ua", NULL);
   /* Its stats wait; nothing there */
   c2_file(bait, c2_roms, "ua", "srm");
   c2_file(p, c2_dir, "ub", "srm");
   save_plant(p, pattern, SRM_SIZE);
   c2_file(p, c2_dir, "ub", "eep");
   save_plant(p, pattern, EEP_SIZE);
   c2_file(p, c2_roms, "ub", "bin");
   filestream_write_file(p, "game ub", 7);
#ifdef HAVE_THREADS
   stall(bait, 2000);
#else
   stall(bait, 1);
#endif
   c2_push("ua", "game ua", bin);
   run_until_ms(discovery_held, 10000);
   CHECK(discovery_held(), "find_unload_while_held: not held");
   ra_log_start();
   switch_to(p);
   queue_wait();
   run_until_ms(hold_done, 10000);
   CHECK(!save_find_found() && log_count("were found elsewhere") == 0,
         "find_unload_while_held: %u found, %u told", found_num(),
         log_count("were found elsewhere"));
   CHECK(content_running() && !runloop_state_get_ptr()->save_load_hold,
         "find_unload_while_held: the next content held");
   CHECK(!path_is_valid(exp), "find_unload_while_held: copied after the close");
   filestream_delete(exp);

   /* Closed after the search's last step, on the unthreaded queue, with
    * the CRC left and nothing to copy: the task ends in the check that
    * closes the content, before the next load (the dummy core's)
    * starts. The list and notice stay out. */
   c2_record_delete(src, c2_saves);
   threaded = tasks_threaded(false);
   c2_push("ua", "game ua", bin);
   run_until_ms(discovery_held, 10000);
   stats_watch(last);
   for (i = 0; i < 200 && discovery_held() && !stats_of(last); i++)
      task_queue_check();
   CHECK(discovery_held() && stats_of(last),
         "find_unload_while_held: held %d before the close, %u stats",
         discovery_held(), stats_of(last));
   ra_log_start();
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   queue_wait();
   CHECK(!save_find_found() && log_count("were found elsewhere") == 0,
         "find_unload_while_held: closed: %u found, %u told", found_num(),
         log_count("were found elsewhere"));

   /* Closed in the search with the sure candidate back: the old task
    * stops beside the next load's */
   c2_record(src, c2_saves, "game ua", NULL);
   c2_push("ua", "game ua", bin);
   run_until_ms(discovery_held, 10000);
   CHECK(discovery_held(), "find_unload_while_held: unthreaded, not held");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   queue_wait();
   tasks_threaded(threaded);
   CHECK(!path_is_valid(exp),
         "find_unload_while_held: unthreaded: copied after the close");
   filestream_delete(exp);

   c2_start("ua", "game ua", bin);
   CHECK(   file_holds(exp, pattern, SRM_SIZE)
         && log_count("(copied)") == 1,
         "find_unload_while_held: the next load copied %d, told %u",
         file_holds(exp, pattern, SRM_SIZE), log_count("(copied)"));
   c2_siblings_done();
   printf("[%s] find_unload_while_held\n", failures == before ? "ok" : "FAIL");
}

/* The only save, in Other Core's folder with a record of this content:
 * copied before the first frame, the source untouched; the CRC
 * discovery hashed reaches the copy's record */
static void lane_find_sibling_core(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   char line[64];
   struct save_record r;
   const struct save_found_list *l;
   const char *loaded;
   const char *run;
   int64_t src_mtime;
   bool got;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "sib", "srm");
   c2_file(src, c2_other, "sib", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_record(src, c2_saves, "game sib", NULL);
   src_mtime = mtime_of(src);
   c2_start("sib", "game sib", bin);
   l = save_find_found();
   loaded_line(line, sizeof(line), pattern);
   loaded = strstr(core_log() + log_mark, line);
   run    = strstr(core_log() + log_mark, "\nrun");
   CHECK(   file_holds(exp, pattern, SRM_SIZE)
         && file_holds(src, pattern, SRM_SIZE) && mtime_of(src) == src_mtime,
         "find_sibling_core: expected %s, source %s",
         path_is_valid(exp) ? "differs" : "missing",
         file_holds(src, pattern, SRM_SIZE) ? "kept" : "changed");
   CHECK(loaded && run && loaded < run, "find_sibling_core: order:\n%s",
         core_log() + log_mark);
   CHECK(   log_count("(copied)") == 1 && l
         && (l->found[0].flags & SAVE_FOUND_COPIED)
         && string_is_equal(l->found[0].core, "other_core"),
         "find_sibling_core: %u told, %u found, core %s",
         log_count("(copied)"), found_num(),
         l && l->found[0].core ? l->found[0].core : "");
   save_changed(5);
   queue_wait();
   c2_close();
   memset(&r, 0, sizeof(r));
   got =    save_backups_record_path_in(rec, sizeof(rec), c2_saves, exp)
         && save_backups_record_read(rec, &r);
   CHECK(   got && r.has_crc
         && r.crc == encoding_crc32(0, (const uint8_t*)"game sib", 8),
         "find_sibling_core: the copy's record %s %08x",
         got ? "has" : "missing", (unsigned)r.crc);
   if (got)
      save_backups_record_free(&r);
   c2_siblings_done();
   printf("[%s] find_sibling_core\n", failures == before ? "ok" : "FAIL");
}

/* Two saves with this content's record: both offered, neither copied */
static void lane_find_two_candidates(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char newer[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "two", "srm");
   c2_file(src, c2_other, "two", "srm");
   c2_file(newer, c2_roms, "two", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   path_set_mtime(src, mtime_of(src) - 100);
   c2_record(src, c2_saves, "game two", NULL);
   filestream_write_file(newer, pattern, SRM_SIZE);
   c2_record(newer, c2_roms, "game two", NULL);
   c2_start("two", "game two", bin);
   CHECK(   found_num() == 2 && !path_is_valid(exp)
         && log_count("were found elsewhere") == 1,
         "find_two_candidates: %u found, expected %s, %u told", found_num(),
         path_is_valid(exp) ? "written" : "missing",
         log_count("were found elsewhere"));
   c2_siblings_done();
   printf("[%s] find_two_candidates\n", failures == before ? "ok" : "FAIL");
}

/* The core's size and no record: likely, offered, not copied */
static void lane_find_size_only(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "size", "srm");
   c2_file(src, c2_other, "size", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("size", "game size", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && (l->found[0].flags & SAVE_FOUND_LIKELY)
         && string_is_equal(l->found[0].core, "Other Core")
         && !path_is_valid(exp),
         "find_size_only: %u found, likely %d", found_num(),
         l && (l->found[0].flags & SAVE_FOUND_LIKELY));
   if (l && l->num)
   {
      struct tm tm_;
      char want[20];
      time_t t = (time_t)l->found[0].mtime;
      memset(&tm_, 0, sizeof(tm_));
      rtime_localtime(&t, &tm_);
      strftime(want, sizeof(want), "%Y-%m-%d %H:%M:%S", &tm_);
      CHECK(string_is_equal(l->found[0].time, want),
            "find_size_only: time %s, not %s", l->found[0].time, want);
   }
   c2_close();

   /* A record naming another system: not likely */
   filestream_delete(exp);
   c2_record_as(src, c2_saves, "Other System", NULL, NULL);
   c2_start("size", "game size", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && !(l->found[0].flags & SAVE_FOUND_LIKELY)
         && !path_is_valid(exp),
         "find_size_only: other system: %u found, likely %d", found_num(),
         l && (l->found[0].flags & SAVE_FOUND_LIKELY));
   c2_siblings_done();
   printf("[%s] find_size_only\n", failures == before ? "ok" : "FAIL");
}

/* A candidate the expected file's record declines is dropped, even
 * with this content's record; changed, it is offered again */
static void lane_find_declined(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   struct save_record_declined d;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "dec", "srm");
   c2_file(src, c2_other, "dec", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_record(src, c2_saves, "game dec", NULL);
   d.path  = src;
   d.size  = SRM_SIZE;
   d.mtime = mtime_of(src);
   c2_record(exp, c2_saves, NULL, &d);
   c2_start("dec", "game dec", bin);
   CHECK(!save_find_found() && !path_is_valid(exp),
         "find_declined: %u found, expected %s", found_num(),
         path_is_valid(exp) ? "written" : "missing");
   c2_close();

   /* No record now: only an offer can show it is not declined */
   filestream_delete(exp);
   c2_record(exp, c2_saves, NULL, &d);
   c2_record_delete(src, c2_saves);
   filestream_write_file(src, pattern, SRM_SIZE - 1);
   c2_start("dec", "game dec", bin);
   CHECK(found_num() == 1 && !path_is_valid(exp),
         "find_declined: changed: %u found, expected %s", found_num(),
         path_is_valid(exp) ? "written" : "missing");
   c2_siblings_done();
   printf("[%s] find_declined\n", failures == before ? "ok" : "FAIL");
}

/* The expected file appears between its stat and the copy: kept, the
 * candidate offered */
static void lane_find_expected_appeared(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   unsigned char q[SRM_SIZE];
   unsigned i;
   unsigned before = failures;

   for (i = 0; i < SRM_SIZE; i++)
      q[i] = (unsigned char)(0xa0 + i);
   c2_siblings();
   c2_file(exp, c2_dir, "app", "srm");
   c2_file(src, c2_other, "app", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_record(src, c2_saves, "game app", NULL);
   strlcpy(appear_path, exp, sizeof(appear_path));
   appear_data = q;
   appear_len  = sizeof(q);
   strlcpy(appear_on, src, sizeof(appear_on));
   c2_start("app", "game app", bin);
   /* The listing's stats read appear_on too */
   queue_wait();
   CHECK(   !*appear_on && file_holds(exp, q, SRM_SIZE) && found_num() == 1
         && log_count("(copied)") == 0,
         "find_expected_appeared: stat seen %d, expected %s, %u found, "
         "%u copied", !*appear_on,
         file_holds(exp, q, SRM_SIZE) ? "kept" : "replaced", found_num(),
         log_count("(copied)"));
   appear_on[0] = '\0';
   c2_siblings_done();
   printf("[%s] find_expected_appeared\n",
         failures == before ? "ok" : "FAIL");
}

/* A copied .srm brings the .rtc beside it when the expected .rtc is
 * missing; an .rtc alone is offered */
static void lane_find_rtc_with_srm(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp_srm[PATH_MAX_LENGTH];
   char exp_rtc[PATH_MAX_LENGTH];
   char src_srm[PATH_MAX_LENGTH];
   char src_rtc[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   static const unsigned char t[8]  = { 1, 2, 3, 4, 5, 6, 7, 8 };
   static const unsigned char t2[8] = { 9, 10, 11, 12, 13, 14, 15, 16 };
   unsigned before = failures;

   c2_siblings();
   c2_file(exp_srm, c2_dir, "rtc", "srm");
   c2_file(exp_rtc, c2_dir, "rtc", "rtc");
   c2_file(src_srm, c2_other, "rtc", "srm");
   c2_file(src_rtc, c2_other, "rtc", "rtc");
   filestream_write_file(src_srm, pattern, SRM_SIZE);
   c2_record(src_srm, c2_saves, "mode:rtc", NULL);
   filestream_write_file(src_rtc, t, sizeof(t));
   c2_start("rtc", "mode:rtc", bin);
   CHECK(   file_holds(exp_srm, pattern, SRM_SIZE)
         && file_holds(exp_rtc, t, sizeof(t)),
         "find_rtc_with_srm: srm %s, rtc %s",
         path_is_valid(exp_srm) ? "there" : "missing",
         path_is_valid(exp_rtc) ? "there" : "missing");
   CHECK(log_count("(copied)") == 1 && log_count("rtc.srm (copied)") == 1,
         "find_rtc_with_srm: %u told, the srm %u times",
         log_count("(copied)"), log_count("rtc.srm (copied)"));
   c2_close();

   filestream_delete(exp_srm);
   filestream_write_file(exp_rtc, t2, sizeof(t2));
   c2_start("rtc", "mode:rtc", bin);
   CHECK(   file_holds(exp_srm, pattern, SRM_SIZE)
         && file_holds(exp_rtc, t2, sizeof(t2)),
         "find_rtc_with_srm: rtc present: srm %s, rtc %s",
         path_is_valid(exp_srm) ? "there" : "missing",
         file_holds(exp_rtc, t2, sizeof(t2)) ? "kept" : "replaced");
   c2_close();

   filestream_delete(exp_srm);
   filestream_delete(exp_rtc);
   filestream_delete(src_srm);
   c2_record_delete(src_srm, c2_saves);
   c2_record(src_rtc, c2_saves, "mode:rtc", NULL);
   /* Not the earlier sessions' copies, row 7's */
   fill_pathname_join(d, c2_saves, "backups/save_core", sizeof(d));
   folder_clear(d);
   c2_start("rtc", "mode:rtc", bin);
   CHECK(!path_is_valid(exp_rtc) && found_num() == 1,
         "find_rtc_with_srm: rtc alone: rtc %s, %u found",
         path_is_valid(exp_rtc) ? "copied" : "missing", found_num());
   c2_siblings_done();
   printf("[%s] find_rtc_with_srm\n", failures == before ? "ok" : "FAIL");
}
/* A player's tag stays on every name: one console's save never stands
 * for another's */
static void lane_find_player_tag(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char p1[PATH_MAX_LENGTH];
   char p2[PATH_MAX_LENGTH];
   char rest[64];
   const struct save_found_list *l;
   size_t at       = 0;
   size_t end      = 0;
   unsigned n      = 0;
   unsigned m      = 0;
   unsigned before = failures;

   CHECK(   save_find_player_tag("Game (Disc 1) (P2)", rest, sizeof(rest))
            == 2
         && string_is_equal(rest, "Game (Disc 1)"),
         "find_player_tag: (P2): \"%s\"", rest);
   CHECK(   save_find_player_tag("Game (P10)", rest, sizeof(rest)) == 10
         && string_is_equal(rest, "Game"),
         "find_player_tag: (P10): \"%s\"", rest);
   CHECK(   save_find_player_tag("Game (P2) x", rest, sizeof(rest)) == 0
         && string_is_equal(rest, "Game (P2) x"),
         "find_player_tag: not at the end: \"%s\"", rest);
   CHECK(   save_find_disc_tag("Game (Disk 2 of 3) (USA)", &at, &end, &n,
               &m)
         && n == 2 && m == 3 && at == 4 && end == 18,
         "find_player_tag: disc %u of %u at %u-%u", n, m, (unsigned)at,
         (unsigned)end);

   c2_siblings();
   /* P1's game: only P2's save elsewhere, with this content's record */
   c2_file(exp, c2_dir, "a", "srm");
   c2_file(p2, c2_other, "a (P2)", "srm");
   filestream_write_file(p2, pattern, SRM_SIZE);
   c2_record(p2, c2_saves, "game a", NULL);
   c2_start("a", "game a", bin);
   CHECK(!save_find_found() && !path_is_valid(exp),
         "find_player_tag: P1: %u found, expected %s", found_num(),
         path_is_valid(exp) ? "written" : "missing");
   c2_close();
   filestream_delete(p2);
   c2_record_delete(p2, c2_saves);

   /* P2's game: only P1's save elsewhere, with this content's record */
   c2_file(exp, c2_dir, "a (P2)", "srm");
   c2_file(p1, c2_other, "a", "srm");
   filestream_write_file(p1, pattern, SRM_SIZE);
   c2_record(p1, c2_saves, "game a (P2)", NULL);
   c2_start("a (P2)", "game a (P2)", bin);
   CHECK(!save_find_found() && !path_is_valid(exp),
         "find_player_tag: P2: %u found, expected %s", found_num(),
         path_is_valid(exp) ? "written" : "missing");
   c2_close();
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);

   /* ... and then its own too: only that one is copied */
   filestream_write_file(p2, pattern, SRM_SIZE);
   c2_record(p2, c2_saves, "game a (P2)", NULL);
   c2_start("a (P2)", "game a (P2)", bin);
   CHECK(   log_count("(copied)") == 1 && found_num() == 1
         && file_holds(exp, pattern, SRM_SIZE),
         "find_player_tag: P2's own: %u told, %u found, expected %s",
         log_count("(copied)"), found_num(),
         path_is_valid(exp) ? "differs" : "missing");
   c2_close();

   /* Another disc's name keeps the tag too */
   c2_file(p1, c2_other, "g (Disc 2)", "srm");
   c2_file(p2, c2_other, "g (Disc 2) (P2)", "srm");
   filestream_write_file(p1, pattern, SRM_SIZE);
   filestream_write_file(p2, pattern, SRM_SIZE);
   c2_start("g (Disc 1) (P2)", "game g", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && strstr(l->found[0].path, "(Disc 2) (P2)"),
         "find_player_tag: disc: %u found: %s", found_num(),
         l ? l->found[0].path : "");
   c2_siblings_done();
   printf("[%s] find_player_tag\n", failures == before ? "ok" : "FAIL");
}

/* Row 2: a save in another layout under the save root, with no record:
 * offered */
static void lane_find_layouts(void)
{
   static const char *const dirs[] = { "", "roms", "roms/save_core",
      "save_core" };
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   settings_t *settings = config_get_ptr();
   unsigned i;
   unsigned before      = failures;

   c2_setup();
   for (i = 0; i < 4; i++)
   {
      /* Sorted by core, but for the last: per-core is another layout */
      c2_sorted                             = i < 3;
      settings->bools.sort_savefiles_enable = c2_sorted;
      if (c2_sorted)
         fill_pathname_join(c2_dir, c2_saves, "save_core", sizeof(c2_dir));
      else
         strlcpy(c2_dir, c2_saves, sizeof(c2_dir));
      fill_pathname_join(d, c2_saves, dirs[i], sizeof(d));
      path_mkdir(d);
      path_mkdir(c2_dir);
      c2_file(exp, c2_dir, "lay", "srm");
      c2_file(src, d, "lay", "srm");
      filestream_write_file(src, pattern, SRM_SIZE);
      c2_start("lay", "game lay", bin);
      l = save_find_found();
      CHECK(   l && l->num == 1 && l->found[0].row == 2
            && string_is_equal(l->found[0].path, src)
            && !path_is_valid(exp) && log_count("(copied)") == 0,
            "find_layouts: %s: %u found (%s, row %u), expected %s", src,
            found_num(), l ? l->found[0].path : "",
            l ? l->found[0].row : 0,
            path_is_valid(exp) ? "written" : "missing");
      c2_close();
      filestream_delete(src);
      filestream_delete(exp);
      c2_record_delete(exp, c2_saves);
   }
   c2_sorted = false;
   c2_done();
   printf("[%s] find_layouts\n", failures == before ? "ok" : "FAIL");
}

/* A30: a relative save folder, once under the working directory: what
 * is there is found */
static void lane_cwd_relative_candidate(void)
{
   char bin[PATH_MAX_LENGTH];
   char cwd[PATH_MAX_LENGTH];
   char kept[PATH_MAX_LENGTH];
   char old[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char live[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned n;
   unsigned before = failures;

   c2_setup();
   fill_pathname_join(cwd, c2_root, "cwd", sizeof(cwd));
   fill_pathname_join(old, cwd, "saves", sizeof(old));
   path_mkdir(old);
   c2_file(src, old, "rel", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   /* "saves" lives under the config's folder */
   fill_pathname_join(live, dir, "saves", sizeof(live));
   path_mkdir(live);
   strlcpy(c2_dir, live, sizeof(c2_dir));
   strlcpy(dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED), "saves",
         DIR_MAX_LENGTH);
   CHECK(getcwd(kept, sizeof(kept)) && !chdir(cwd),
         "cwd_relative_candidate: no chdir");
   c2_start("rel", "game rel", bin);
   CHECK(!chdir(kept), "cwd_relative_candidate: no chdir back");
   l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == 2
         && string_is_equal(l->found[0].path, src),
         "cwd_relative_candidate: %u found: %s", found_num(),
         l ? l->found[0].path : "");
   c2_close();
   filestream_delete(src);

   /* No config folder: "saves" stays the working directory's, one
    * folder however it is spelled. The session's saves land there. */
   fill_pathname_join(d, old, "save_core", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "rel", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   strlcpy(c2_dir, old, sizeof(c2_dir));
   runloop_save_root_set_config(NULL);
   CHECK(!chdir(cwd), "cwd_relative_candidate: no chdir");
   strlcpy(dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED), "saves",
         DIR_MAX_LENGTH);
   c2_start("rel", "game rel", bin);
   n = found_num();
   c2_close();
   CHECK(!chdir(kept), "cwd_relative_candidate: no chdir back");
   fill_pathname_join(d, dir, "harness.cfg", sizeof(d));
   runloop_save_root_set_config(d);
   CHECK(n == 1, "cwd_relative_candidate: relative root: %u found", n);
   c2_done();
   tree_clear(live);
   printf("[%s] cwd_relative_candidate\n",
         failures == before ? "ok" : "FAIL");
}

/* Spec 6: content in a folder named "backups", sorted by content: the
 * save that folder's name once put under the root is found */
static void lane_find_reserved_content_dir(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char old[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   bool *by_content =
      &config_get_ptr()->bools.sort_savefiles_by_content_enable;
   unsigned before  = failures;

   c2_setup();
   fill_pathname_join(c2_roms, c2_root, SAVE_BACKUPS_DIR, sizeof(c2_roms));
   fill_pathname_join(old, c2_saves, SAVE_BACKUPS_DIR, sizeof(old));
   path_mkdir(c2_roms);
   path_mkdir(old);
   c2_file(exp, c2_saves, "res", "srm");
   c2_file(src, old, "res", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   *by_content = true;
   c2_start("res", "game res", bin);
   *by_content = false;
   l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == 2
         && string_is_equal(l->found[0].path, src) && !path_is_valid(exp),
         "find_reserved_content_dir: %u found: %s, expected %s",
         found_num(), l ? l->found[0].path : "",
         path_is_valid(exp) ? "written" : "missing");
   c2_done();
   printf("[%s] find_reserved_content_dir\n",
         failures == before ? "ok" : "FAIL");
}
/* An item's name after N is kept whole (N.pak1.mpk is looked for as
 * X.pak1.mpk); a name the core gives an item is not looked for */
static void lane_find_item_names(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_dir, "dot", "pak1.mpk");
   c2_file(src, c2_roms, "dot", "pak1.mpk");
   filestream_write_file(src, pattern, EEP_SIZE);
   c2_start("dot", "mode:dotitem", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src)
         && string_is_equal(l->found[0].expected, exp),
         "find_item_names: dotted: %u found: %s for %s", found_num(),
         l ? l->found[0].path : "", l ? l->found[0].expected : "");
   c2_done();

   /* The only N.mcd, with this content's record, is not the shared card */
   c2_siblings();
   fill_pathname_join(exp, c2_dir, "memcards/shared.mcd", sizeof(exp));
   c2_file(src, c2_other, "fix", "mcd");
   filestream_write_file(src, pattern, EEP_SIZE);
   c2_record(src, c2_saves, "mode:fixeditem", NULL);
   c2_start("fix", "mode:fixeditem", bin);
   CHECK(   !save_find_found() && !path_is_valid(exp)
         && log_count("(copied)") == 0,
         "find_item_names: fixed: %u found, the card %s, %u copied",
         found_num(), path_is_valid(exp) ? "written" : "missing",
         log_count("(copied)"));
   c2_siblings_done();
   printf("[%s] find_item_names\n", failures == before ? "ok" : "FAIL");
}

/* Saves kept beside the content: rows 1 and 2 are under its folder */
static void lane_find_beside_content(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   bool *beside    = &config_get_ptr()->bools.savefiles_in_content_dir;
   unsigned i;
   unsigned before = failures;

   c2_siblings();
   fill_pathname_join(c2_dir, c2_roms, "save_core", sizeof(c2_dir));
   path_mkdir(c2_dir);
   c2_file(exp, c2_dir, "bes", "srm");
   for (i = 0; i < 2; i++)
   {
      /* Row 2, per content folder; row 1, Other Core's */
      fill_pathname_join(d, c2_roms, i ? "Other Core" : "roms", sizeof(d));
      path_mkdir(d);
      c2_file(src, d, "bes", "srm");
      filestream_write_file(src, pattern, SRM_SIZE);
      *beside = true;
      c2_start("bes", "game bes", bin);
      *beside = false;
      l = save_find_found();
      CHECK(   l && l->num == 1 && l->found[0].row == 2 - i
            && string_is_equal(l->found[0].path, src) && !path_is_valid(exp),
            "find_beside_content: %s: %u found (%s, row %u), expected %s",
            src, found_num(), l ? l->found[0].path : "",
            l ? l->found[0].row : 0,
            path_is_valid(exp) ? "written" : "missing");
      c2_close();
      filestream_delete(src);
      filestream_delete(exp);
      c2_record_delete(exp, c2_roms);
   }
   c2_siblings_done();
   printf("[%s] find_beside_content\n", failures == before ? "ok" : "FAIL");
}

/* @content pushed and run; its eep @eep made present when missing */
static void c2_load(const char *content, const char *eep)
{
   content_ctx_info_t info;
   unsigned char e[EEP_SIZE];
   memset(e, 0x11, sizeof(e));
   if (!path_is_valid(eep))
      save_plant(eep, e, sizeof(e));
   memset(&info, 0, sizeof(info));
   ra_log_start();
   log_mark = strlen(core_log());
   path_set(RARCH_PATH_CORE, core_path);
   CHECK(task_push_load_content_with_core(content, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "%s did not start", content);
   run_until_ms(mode_ran, 10000);
   CHECK(mode_ran(), "%s did not run", content);
}

/* The other archive form, both ways, and the folder inside the archive
 * that once named an archive member's saves (A17) */
static void lane_find_archive_form(void)
{
   static const char member[] = "game m";
   static const char *const envs[] = { "SAVE_CORE_IN_MEMORY",
      "SAVE_CORE_ARCHIVE", "SAVE_CORE_IN_MEMORY" };
   char zip[PATH_MAX_LENGTH];
   char content[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   settings_t *settings = config_get_ptr();
   unsigned i;
   unsigned before      = failures;

   c2_setup();
   c2_file(zip, c2_roms, "x", "zip");
   CHECK(zip_stored(zip, "m.bin", member, sizeof(member) - 1),
         "find_archive_form: no zip");
   strlcpy(content, zip, sizeof(content));
   strlcat(content, "#m.bin", sizeof(content));
   /* A member; the archive, which the core takes; a member, its saves
    * kept beside it */
   for (i = 0; i < 3; i++)
   {
      const char *folder = i == 2 ? c2_roms : c2_saves;
      c2_file(exp, folder, i == 1 ? "x" : "m", "srm");
      c2_file(eep, folder, i == 1 ? "x" : "m", "eep");
      c2_file(src, folder, i == 1 ? "m" : "x", "srm");
      filestream_write_file(src, pattern, SRM_SIZE);
      setenv(envs[i], "1", 1);
      settings->bools.savefiles_in_content_dir = i == 2;
      c2_load(content, eep);
      settings->bools.savefiles_in_content_dir = false;
      unsetenv(envs[i]);
      l = save_find_found();
      CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src)
            && !path_is_valid(exp) && log_count("(copied)") == 0,
            "find_archive_form: %s: %u found: %s, expected %s", src,
            found_num(), l ? l->found[0].path : "",
            path_is_valid(exp) ? "written" : "missing");
      c2_close();
      filestream_delete(src);
      filestream_delete(exp);
      c2_record_delete(exp, folder);
   }

   /* A17: sorted by content, y.zip#sub/n.bin's saves were under "sub";
    * an eep in both keeps the redirect in "roms" */
   c2_file(zip, c2_roms, "y", "zip");
   CHECK(zip_stored(zip, "sub/n.bin", member, sizeof(member) - 1),
         "find_archive_form: no zip");
   strlcpy(content, zip, sizeof(content));
   strlcat(content, "#sub/n.bin", sizeof(content));
   fill_pathname_join(d, c2_saves, "sub", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "n", "eep");
   filestream_write_file(src, pattern, EEP_SIZE);
   c2_file(src, d, "n", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   fill_pathname_join(d, c2_saves, "roms", sizeof(d));
   path_mkdir(d);
   c2_file(exp, d, "n", "srm");
   c2_file(eep, d, "n", "eep");
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   settings->bools.sort_savefiles_by_content_enable = true;
   c2_load(content, eep);
   settings->bools.sort_savefiles_by_content_enable = false;
   unsetenv("SAVE_CORE_IN_MEMORY");
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src)
         && l->found[0].row == 2 && !path_is_valid(exp),
         "find_archive_form: A17: %u found: %s, expected %s", found_num(),
         l ? l->found[0].path : "", path_is_valid(exp) ? "written" : "missing");
   c2_close();

   /* ... and beside the content, under "roms/sub" */
   fill_pathname_join(d, c2_roms, "sub", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "n", "eep");
   filestream_write_file(src, pattern, EEP_SIZE);
   c2_file(src, d, "n", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_file(exp, c2_roms, "n", "srm");
   c2_file(eep, c2_roms, "n", "eep");
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   settings->bools.savefiles_in_content_dir = true;
   c2_load(content, eep);
   settings->bools.savefiles_in_content_dir = false;
   unsetenv("SAVE_CORE_IN_MEMORY");
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src)
         && l->found[0].row == 3 && !path_is_valid(exp),
         "find_archive_form: A17 beside: %u found: %s, expected %s",
         found_num(), l ? l->found[0].path : "",
         path_is_valid(exp) ? "written" : "missing");
   c2_done();
   printf("[%s] find_archive_form\n", failures == before ? "ok" : "FAIL");
}

/* An .m3u's first disc and a disc's other names: offered, never copied */
static void lane_find_m3u_disc(void)
{
   static const char m3u[] = "Game (Disc 1).bin\n";
   char bin[PATH_MAX_LENGTH];
   char content[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_setup();
   c2_file(content, c2_roms, "Game", "m3u");
   filestream_write_file(content, m3u, sizeof(m3u) - 1);
   c2_file(exp, c2_saves, "Game", "srm");
   c2_file(eep, c2_saves, "Game", "eep");
   c2_file(src, c2_saves, "Game (Disc 1)", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   /* In memory: the .m3u's CRC, which the record holds */
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   c2_record(src, c2_saves, m3u, NULL);
   c2_load(content, eep);
   unsetenv("SAVE_CORE_IN_MEMORY");
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src)
         && (l->found[0].flags & SAVE_FOUND_LISTED) && !path_is_valid(exp)
         && log_count("(copied)") == 0,
         "find_m3u_disc: .m3u: %u found: %s (flags %u), expected %s",
         found_num(), l ? l->found[0].path : "", l ? l->found[0].flags : 0,
         path_is_valid(exp) ? "written" : "missing");
   c2_close();
   filestream_delete(src);
   c2_record_delete(src, c2_saves);

   c2_file(src, c2_saves, "Game (Disc 2)", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   filestream_write_file(exp, pattern, SRM_SIZE);
   c2_start("Game (Disc 1)", "game disc", bin);
   l = save_find_found();
   CHECK(   l && l->num == 2 && (l->found[0].flags & SAVE_FOUND_LISTED)
         && (l->found[1].flags & SAVE_FOUND_LISTED)
         && log_count("(copied)") == 0,
         "find_m3u_disc: disc: %u found, %u copied", found_num(),
         log_count("(copied)"));
   c2_done();
   printf("[%s] find_m3u_disc\n", failures == before ? "ok" : "FAIL");
}

/* N.SRM, copied from a system that ignores case: found where case
 * counts (elsewhere the plain stat finds it). On storage that ignores
 * case, N.SRM is the N.srm already found, and a fresh card is not its
 * own candidate. */
static void lane_find_case_variant(void)
{
   char bin[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   unsigned char card[SRM_SIZE];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_setup();
   c2_file(src, c2_roms, "a", "SRM");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("a", "game a", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == 3
         && (!C2_CASE_STAT || string_is_equal(l->found[0].path, src)),
         "find_case_variant: %u found: %s", found_num(),
         l ? l->found[0].path : "");
   c2_close();
   filestream_delete(src);

#if C2_CASE_STAT
   /* Where case counts, N.SRM beside an empty N.srm, or beside another
    * N.srm found, is a file of its own */
   c2_file(exp, c2_saves, "e", "srm");
   filestream_write_file(exp, "", 0);
   c2_file(src, c2_saves, "e", "SRM");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("e", "game e", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src),
         "find_case_variant: beside an empty N.srm: %u found: %s",
         found_num(), l ? l->found[0].path : "");
   c2_close();
   filestream_delete(src);
   c2_file(src, c2_roms, "c", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_file(exp, c2_roms, "c", "SRM");
   filestream_write_file(exp, pattern, EEP_SIZE);
   c2_start("c", "game c", bin);
   CHECK(found_num() == 2, "find_case_variant: N.srm and N.SRM: %u found",
         found_num());
   c2_close();
   filestream_delete(src);
   filestream_delete(exp);
#endif

   retro_atomic_store_release_int(&stats_fold, 1);
   c2_file(src, c2_roms, "b", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("b", "game b", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, src),
         "find_case_variant: ignoring case: %u found: %s", found_num(),
         l ? l->found[0].path : "");
   c2_close();

   c2_file(exp, c2_saves, "fresh", "srm");
   memset(card, 0x5a, sizeof(card));
   save_plant(exp, card, sizeof(card));
   c2_start("fresh", "mode:fresh", bin);
   CHECK(!save_find_found(),
         "find_case_variant: ignoring case, a fresh card: %u found: %s",
         found_num(), save_find_found() ? save_find_found()->found[0].path
         : "");
   retro_atomic_store_release_int(&stats_fold, 0);
   c2_done();
   printf("[%s] find_case_variant\n", failures == before ? "ok" : "FAIL");
}

/* @src holding the pattern found alone, as row @row; then the content
 * closed and its expected save and record removed */
static void c2_found_once(const char *lane, const char *src, unsigned row)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   c2_file(exp, c2_dir, "a", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("a", "game a", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == row
         && string_is_equal(l->found[0].path, src)
         && log_count("(copied)") == 0,
         "%s: %s: %u found (%s, row %u)", lane, src, found_num(),
         l ? l->found[0].path : "", l ? l->found[0].row : 0);
   c2_close();
   filestream_delete(src);
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);
}

/* Android's three default roots, injected as this install's (row 4),
 * and another package's (row 6). Past row 3 only N is tried, and a
 * root under another name is not searched again. */
static void lane_find_android_defaults(void)
{
   static const char *const pkgs[] = { "com.retroarch",
      "com.retroarch.aarch64", "com.retroarch.ra32" };
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char a[PATH_MAX_LENGTH];
   char storage[PATH_MAX_LENGTH];
   char data[PATH_MAX_LENGTH];
   char link[PATH_MAX_LENGTH];
   char roots[4][PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char other[PATH_MAX_LENGTH];
   struct save_find_platform plat;
   const struct save_found_list *l;
   unsigned i;
   unsigned before = failures;

   c2_setup();
   fill_pathname_join(a, c2_root, "a", sizeof(a));
   fill_pathname_join(storage, a, "emulated0", sizeof(storage));
   fill_pathname_join(data, a, "user0", sizeof(data));
   fill_pathname_join(roots[0], storage, "RetroArch", sizeof(roots[0]));
   fill_pathname_join(roots[1], storage,
         "Android/data/com.retroarch/files", sizeof(roots[1]));
   fill_pathname_join(roots[2], data, "com.retroarch", sizeof(roots[2]));
   fill_pathname_join(roots[3], storage,
         "Android/data/com.retroarch.aarch64/files", sizeof(roots[3]));
   memset(&plat, 0, sizeof(plat));
   plat.os              = SAVE_FIND_OS_ANDROID;
   plat.android_storage = storage;
   plat.android_data    = data;
   for (i = 0; i < 3; i++)
   {
      plat.android[i]  = roots[i];
      plat.packages[i] = pkgs[i];
   }
   save_find_set_platform(&plat);
   for (i = 0; i < 4; i++)
   {
      fill_pathname_join(d, roots[i], "saves", sizeof(d));
      path_mkdir(d);
      c2_file(src, d, "a", "srm");
      c2_found_once("find_android_defaults", src, i < 3 ? 4 : 6);
   }

   /* [C-ND7 b]: another disc's name, or N upper-cased, is not tried */
   fill_pathname_join(d, roots[0], "saves", sizeof(d));
   c2_file(src, d, "g (Disc 2)", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_file(other, d, "g (Disc 1)", "SRM");
#if C2_CASE_STAT
   filestream_write_file(other, pattern, SRM_SIZE);
#endif
   c2_file(exp, c2_dir, "g (Disc 1)", "srm");
   c2_start("g (Disc 1)", "game g", bin);
   CHECK(!save_find_found(),
         "find_android_defaults: variants past row 3: %u found: %s",
         found_num(), save_find_found()
         ? save_find_found()->found[0].path : "");
   c2_close();
   filestream_delete(src);
   filestream_delete(other);
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);

   /* This install's data folder, as the common location names it
    * through a link (/data/data for /data/user/0): one row */
   fill_pathname_join(link, a, "data", sizeof(link));
   CHECK(symlink(data, link) == 0, "find_android_defaults: no link");
   plat.android_data = link;
   fill_pathname_join(d, roots[2], "saves", sizeof(d));
   c2_file(src, d, "a", "srm");
   c2_found_once("find_android_defaults: linked", src, 4);
   filestream_delete(link);

   c2_done();
   printf("[%s] find_android_defaults\n",
         failures == before ? "ok" : "FAIL");
}

/* The 5.16.1 common locations: an injected platform's under its home or
 * %APPDATA%, the running one's under $HOME; each found as row 6. This
 * install's save folder through a link is not searched again. */
static void lane_find_common_location(void)
{
   static const char *const flatpak[] = {
      ".var/app/org.libretro.RetroArch/config/retroarch/saves",
      ".var/app/org.libretro.RetroArch/config/retroarch/saves/save_core" };
   char home[PATH_MAX_LENGTH];
   char appdata[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char link[PATH_MAX_LENGTH];
   struct save_find_platform plat;
   unsigned i;
   unsigned before = failures;

   c2_setup();
   fill_pathname_join(home, c2_root, "home", sizeof(home));
   c2_platform_linux(&plat, home);
   for (i = 0; i < 2; i++)
   {
      fill_pathname_join(d, home, flatpak[i], sizeof(d));
      path_mkdir(d);
      c2_file(src, d, "a", "srm");
      c2_found_once("find_common_location", src, 6);
   }

   plat.os = SAVE_FIND_OS_MACOS;
   fill_pathname_join(d, home, "Library/Application Support/RetroArch/saves",
         sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_common_location: macOS", src, 6);

   plat.os      = SAVE_FIND_OS_WINDOWS;
   plat.appdata = appdata;
   fill_pathname_join(appdata, c2_root, "appdata", sizeof(appdata));
   fill_pathname_join(d, appdata, "RetroArch/saves", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_common_location: Windows", src, 6);

#ifdef __linux__
   {
      char kept[PATH_MAX_LENGTH];
      const char *h = getenv("HOME");
      strlcpy(kept, h ? h : "", sizeof(kept));
      fill_pathname_join(d, c2_root, "rhome", sizeof(d));
      setenv("HOME", d, 1);
      save_find_set_platform(NULL);
      fill_pathname_join(d, d, "snap/retroarch/current/.config/retroarch/saves",
            sizeof(d));
      path_mkdir(d);
      c2_file(src, d, "a", "srm");
      c2_found_once("find_common_location: running", src, 6);
      if (h)
         setenv("HOME", kept, 1);
      else
         unsetenv("HOME");
   }
#endif

   /* ~/.config/retroarch linked to this install's: its saves are row
    * 2's, once */
   c2_platform_linux(&plat, home);
   fill_pathname_join(d, home, ".config", sizeof(d));
   path_mkdir(d);
   fill_pathname_join(link, d, "retroarch", sizeof(link));
   CHECK(symlink(c2_root, link) == 0, "find_common_location: no link");
   fill_pathname_join(d, c2_saves, "save_core", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_common_location: linked", src, 2);
   filestream_delete(link);

   c2_done();
   printf("[%s] find_common_location\n",
         failures == before ? "ok" : "FAIL");
}

/* <dir>/save_folders.json: @old's entry, then the current one */
static void c2_folders_write(const char *old)
{
   char text[3 * PATH_MAX_LENGTH];
   snprintf(text, sizeof(text),
         "[\n  {\"saves\": \"%s\", \"states\": \"%s\"},"
         "\n  {\"saves\": \"%s\", \"states\": \"%s\"}\n]\n",
         old, old, c2_saves, dir_get_ptr(RARCH_DIR_SAVESTATE));
   filestream_write_file(c2_folders, text, (int64_t)strlen(text));
}

/* An older save root save_folders.json names: row 5, its layouts too */
static void lane_find_old_root(void)
{
   char old[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char link[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_setup();
   fill_pathname_join(old, c2_root, "old", sizeof(old));
   path_mkdir(old);
   c2_folders_write(old);
   c2_file(src, old, "a", "srm");
   c2_found_once("find_old_root", src, 5);

   fill_pathname_join(d, old, "save_core", sizeof(d));
   path_mkdir(d);
   c2_folders_write(old);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_old_root: by core", src, 5);

   /* ~/.config/retroarch linked to an older root's base: its saves are
    * row 5's, once */
   fill_pathname_join(d, c2_root, "oldbase", sizeof(d));
   fill_pathname_join(old, d, "saves", sizeof(old));
   path_mkdir(old);
   fill_pathname_join(link, c2_root, "home/.config", sizeof(link));
   path_mkdir(link);
   fill_pathname_join(link, link, "retroarch", sizeof(link));
   CHECK(symlink(d, link) == 0, "find_old_root: no link");
   c2_folders_write(old);
   c2_file(src, old, "a", "srm");
   c2_found_once("find_old_root: linked", src, 5);
   filestream_delete(link);

   c2_done();
   printf("[%s] find_old_root\n", failures == before ? "ok" : "FAIL");
}

/* A history holding @bin run by @core, as the next load reads it;
 * that load's history init frees it */
static void c2_history(const char *bin, const char *core)
{
   playlist_config_t cfg;
   struct playlist_entry e;
   char p[PATH_MAX_LENGTH];
   memset(&cfg, 0, sizeof(cfg));
   fill_pathname_join(p, c2_root, "history.lpl", sizeof(p));
   playlist_config_set_path(&cfg, p);
   cfg.capacity = 16;
   CHECK(   !g_defaults.content_history
         && (g_defaults.content_history = playlist_init(&cfg)) != NULL,
         "c2_history: no history");
   memset(&e, 0, sizeof(e));
   e.path      = (char*)bin;
   e.core_path = (char*)core;
   e.core_name = (char*)"Gone";
   if (g_defaults.content_history)
      playlist_push(g_defaults.content_history, &e);
}

/* History's cores for this content: one gone, its info file kept, by
 * its corename; one installed, of another system, by its folder; both
 * row 1 */
static void lane_find_uninstalled_sibling(void)
{
   const char *ext      = strrchr(CORE_NAME, '.');
   bool force           = true;
   char cores[PATH_MAX_LENGTH];
   char info[PATH_MAX_LENGTH];
   char bin[PATH_MAX_LENGTH];
   char core[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char text[128];
   unsigned before = failures;

   c2_siblings();
   fill_pathname_join(cores, c2_root, "cores", sizeof(cores));
   fill_pathname_join(info, c2_root, "info", sizeof(info));
   fill_pathname_join(p, info, "gone_libretro.info", sizeof(p));
   snprintf(text, sizeof(text), "corename = \"Gone Core\"\n");
   filestream_write_file(p, text, (int64_t)strlen(text));
   c2_file(bin, c2_roms, "a", "bin");
   snprintf(text, sizeof(text), "gone_libretro%s", ext);
   fill_pathname_join(core, cores, text, sizeof(core));
   c2_history(bin, core);
   fill_pathname_join(d, c2_saves, "Gone Core", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_uninstalled_sibling", src, 1);

   fill_pathname_join(p, info, "other_core_libretro.info", sizeof(p));
   snprintf(text, sizeof(text),
         "corename = \"Other Core\"\nsystemname = \"Elsewhere\"\n");
   filestream_write_file(p, text, (int64_t)strlen(text));
   command_event(CMD_EVENT_CORE_INFO_INIT, &force);
   snprintf(text, sizeof(text), "other_core_libretro%s", ext);
   fill_pathname_join(core, cores, text, sizeof(core));
   c2_history(bin, core);
   c2_file(src, c2_other, "a", "srm");
   c2_found_once("find_uninstalled_sibling: installed", src, 1);

   if (g_defaults.content_history)
      command_event(CMD_EVENT_HISTORY_DEINIT, NULL);
   c2_siblings_done();
   printf("[%s] find_uninstalled_sibling\n",
         failures == before ? "ok" : "FAIL");
}

/* <c2>/info/<id>_libretro.info holding @text */
static void c2_info_write(const char *id, const char *text)
{
   char p[PATH_MAX_LENGTH];
   char name[64];
   snprintf(name, sizeof(name), "%s_libretro.info", id);
   fill_pathname_join(p, c2_root, "info", sizeof(p));
   fill_pathname_join(p, p, name, sizeof(p));
   filestream_write_file(p, text, (int64_t)strlen(text));
}

/* @hist's entry: @bin run by <c2>/cores/<id>_libretro<ext> */
static void c2_history_push(playlist_t *hist, const char *bin,
      const char *id)
{
   struct playlist_entry e;
   char core[PATH_MAX_LENGTH];
   char name[64];
   snprintf(name, sizeof(name), "%s_libretro%s", id,
         strrchr(CORE_NAME, '.'));
   fill_pathname_join(core, c2_root, "cores", sizeof(core));
   fill_pathname_join(core, core, name, sizeof(core));
   memset(&e, 0, sizeof(e));
   e.path      = (char*)bin;
   e.core_path = core;
   e.core_name = (char*)id;
   playlist_push(hist, &e);
}

/* No history loaded, as at a launch with content: the task reads its
 * file. This content's gone core is row 1 by its info's corename;
 * another content's core is not used; an info without corename adds
 * nothing; with nothing missing no info file is read. */
static void lane_find_history_file(void)
{
   settings_t *settings = config_get_ptr();
   bool enable_kept     = settings->bools.history_list_enable;
   unsigned size_kept   = settings->uints.content_history_size;
   static char hist_kept[PATH_MAX_LENGTH];
   static char playlists_kept[PATH_MAX_LENGTH];
   static char favorites_kept[PATH_MAX_LENGTH];
   static playlist_config_t cfg;
   playlist_t *hist;
   char bin[PATH_MAX_LENGTH];
   char other[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char wrong[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char gone_info[PATH_MAX_LENGTH];
   unsigned opens;
   unsigned before = failures;

   c2_siblings();
   c2_info_write("gone", "corename = \"Gone Core\"\n");
   c2_info_write("wrong", "corename = \"Wrong Core\"\n");
   c2_info_write("nameless", "systemname = \"Nowhere\"\n");
   fill_pathname_join(gone_info, c2_root, "info/gone_libretro.info",
         sizeof(gone_info));
   c2_file(bin, c2_roms, "a", "bin");
   c2_file(other, c2_roms, "b", "bin");
   memset(&cfg, 0, sizeof(cfg));
   fill_pathname_join(d, c2_root, "history.lpl", sizeof(d));
   playlist_config_set_path(&cfg, d);
   cfg.capacity = 16;
   if ((hist = playlist_init(&cfg)))
   {
      c2_history_push(hist, bin, "gone");
      c2_history_push(hist, other, "wrong");
      c2_history_push(hist, bin, "nameless");
      playlist_write_file(hist);
      playlist_free(hist);
   }
   CHECK(path_is_valid(d), "find_history_file: no history file");

   /* History on, its folder released, none loaded */
   strlcpy(hist_kept, settings->paths.path_content_history,
         sizeof(hist_kept));
   strlcpy(playlists_kept, settings->paths.directory_playlist,
         sizeof(playlists_kept));
   strlcpy(favorites_kept, settings->paths.path_content_favorites,
         sizeof(favorites_kept));
   settings->bools.history_list_enable   = true;
   settings->uints.content_history_size  = 16;
   strlcpy(settings->paths.path_content_history, d,
         sizeof(settings->paths.path_content_history));
   fill_pathname_join(settings->paths.directory_playlist, c2_root,
         "playlists", sizeof(settings->paths.directory_playlist));
   settings->paths.path_content_favorites[0] = '\0';
   retroarch_user_dirs_release();
   command_event(CMD_EVENT_HISTORY_DEINIT, NULL);

   fill_pathname_join(d, c2_saves, "Wrong Core", sizeof(d));
   path_mkdir(d);
   c2_file(wrong, d, "a", "srm");
   filestream_write_file(wrong, pattern, SRM_SIZE);
   fill_pathname_join(d, c2_saves, "Gone Core", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a", "srm");
   c2_found_once("find_history_file", src, 1);
   filestream_delete(wrong);

   command_event(CMD_EVENT_HISTORY_DEINIT, NULL);
   c2_file(src, c2_saves, "a", "srm");
   c2_found_once("find_history_file: no corename", src, 2);

   command_event(CMD_EVENT_HISTORY_DEINIT, NULL);
   c2_file(exp, c2_dir, "a", "srm");
   filestream_write_file(exp, pattern, SRM_SIZE);
   opens_watch(gone_info);
   c2_start("a", "game a", bin);
   opens = opens_seen;
   opens_watch(NULL);
   CHECK(opens == 0 && found_num() == 0,
         "find_history_file: nothing missing: %u info reads, %u found",
         opens, found_num());
   c2_close();
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);

   command_event(CMD_EVENT_HISTORY_DEINIT, NULL);
   retroarch_user_dirs_hold();
   settings->bools.history_list_enable  = enable_kept;
   settings->uints.content_history_size = size_kept;
   strlcpy(settings->paths.path_content_history, hist_kept,
         sizeof(settings->paths.path_content_history));
   strlcpy(settings->paths.directory_playlist, playlists_kept,
         sizeof(settings->paths.directory_playlist));
   strlcpy(settings->paths.path_content_favorites, favorites_kept,
         sizeof(settings->paths.path_content_favorites));
   c2_siblings_done();
   printf("[%s] find_history_file\n", failures == before ? "ok" : "FAIL");
}

/* The next load of a's: @src alone found, as row 7, never copied */
static void c2_backup_found(const char *lane, const char *src)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   c2_file(exp, c2_dir, "a", "srm");
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);
   /* Not the earlier sessions' copies */
   fill_pathname_join(d, c2_saves, "backups/save_core", sizeof(d));
   folder_clear(d);
   c2_start("a", "game a", bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == 7
         && string_is_equal(l->found[0].path, src) && !path_is_valid(exp)
         && log_count("(copied)") == 0,
         "%s: %u found (%s), expected %s, %u copied", lane, found_num(),
         l ? l->found[0].path : "", path_is_valid(exp) ? "written" : "missing",
         log_count("(copied)"));
   c2_close();
}

/* A copy in a.srm's copy folder and an old cloud sync's backup of it,
 * each with a record of this content: offered, never copied */
static void lane_find_backups_never_auto(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char cloud[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[2][PATH_MAX_LENGTH];
   const struct save_found_list *l;
   const char *base = dir_get_ptr(RARCH_DIR_SAVEFILE_BASE);
   unsigned i;
   bool keyed;
   unsigned listed = 0;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "a", "srm");
   fill_pathname_join(d, c2_saves, "backups/save_core", sizeof(d));
   path_mkdir(d);
   fill_pathname_join(src[0], d,
         "a - 2026-11-03 12-00-00 - 1-kqmz - Other Core - core-changed.srm",
         sizeof(src[0]));
   c2_cloud_dir(cloud, sizeof(cloud));
   fill_pathname_join(d, cloud, "saves/save_core", sizeof(d));
   path_mkdir(d);
   fill_pathname_join(src[1], d, "a.srm-261103-120000", sizeof(src[1]));
   for (i = 0; i < 2; i++)
   {
      filestream_write_file(src[i], pattern, SRM_SIZE);
      c2_record(src[i], i ? cloud : c2_saves, "game a", NULL);
   }
   c2_start("a", "game a", bin);
   l = save_find_found();
   for (i = 0; l && i < l->num; i++)
      if (     l->found[i].row == 7
            && (l->found[i].flags & SAVE_FOUND_LISTED)
            && (   string_is_equal(l->found[i].path, src[0])
                || string_is_equal(l->found[i].path, src[1])))
         listed++;
   CHECK(   found_num() == 2 && listed == 2 && !path_is_valid(exp)
         && log_count("(copied)") == 0
         && log_count("were found elsewhere") == 1,
         "find_backups_never_auto: %u found, %u listed, expected %s, "
         "%u copied", found_num(), listed,
         path_is_valid(exp) ? "written" : "missing", log_count("(copied)"));
   c2_close();

   /* The one candidate, its record where a row's own is read (under
    * its folder): still not copied */
   filestream_delete(src[0]);
   fill_pathname_basedir(d, src[1], sizeof(d));
   c2_record(src[1], d, "game a", NULL);
   c2_backup_found("find_backups_never_auto: alone", src[1]);
   filestream_delete(src[1]);

   /* Keyed under the main config's save root, not this session's */
   keyed = string_starts_with(exp, base)
      && PATH_CHAR_IS_SLASH(exp[strlen(base)]);
   CHECK(keyed, "find_backups_never_auto: %s not under %s", exp, base);
   if (keyed)
   {
      fill_pathname_join(d, cloud, "saves", sizeof(d));
      fill_pathname_join(src[1], d, exp + strlen(base) + 1, sizeof(src[1]));
      strlcat(src[1], "-261103-120000", sizeof(src[1]));
      fill_pathname_basedir(d, src[1], sizeof(d));
      path_mkdir(d);
      filestream_write_file(src[1], pattern, SRM_SIZE);
      c2_backup_found("find_backups_never_auto: base key", src[1]);
   }

   tree_clear(cloud);
   c2_siblings_done();
   printf("[%s] find_backups_never_auto\n",
         failures == before ? "ok" : "FAIL");
}

/* A copy of another long stem, cut to a's name and the cut mark, and
 * player 2's netplay save: not a's */
static void lane_find_cut_name_not_offered(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "a", "srm");
   fill_pathname_join(d, c2_saves, "backups/save_core", sizeof(d));
   path_mkdir(d);
   fill_pathname_join(src, d,
         "a~ - 2026-11-03 12-00-00 - 1-kqmz - Other Core - core-changed.srm",
         sizeof(src));
   filestream_write_file(src, pattern, SRM_SIZE);
   fill_pathname_join(d, c2_dir, ".netplay", sizeof(d));
   path_mkdir(d);
   c2_file(src, d, "a (P2)", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_start("a", "game a", bin);
   l = save_find_found();
   CHECK(!l && !path_is_valid(exp),
         "find_cut_name_not_offered: %u found (%s), expected %s",
         found_num(), l ? l->found[0].path : "",
         path_is_valid(exp) ? "written" : "missing");
   c2_siblings_done();
   printf("[%s] find_cut_name_not_offered\n",
         failures == before ? "ok" : "FAIL");
}

/* @src the one row, row @row offered as @flag (SAVE_FOUND_LISTED,
 * SAVE_FOUND_STATE or 0), for @exp, still missing; nothing copied */
static void c2_offered_once(const char *lane, const char *src,
      const char *exp, unsigned row, unsigned flag)
{
   const struct save_found_list *l = save_find_found();
   CHECK(   l && l->num == 1 && l->found[0].row == row
         && (l->found[0].flags & (SAVE_FOUND_LISTED | SAVE_FOUND_STATE))
            == flag
         && string_is_equal(l->found[0].path, src)
         && string_is_equal(l->found[0].expected, exp)
         && !path_is_valid(exp) && log_count("(copied)") == 0,
         "%s: %u found (%s, row %u, flags %u), expected %s, %u copied",
         lane, found_num(), l ? l->found[0].path : "",
         l ? l->found[0].row : 0, l ? l->found[0].flags : 0,
         path_is_valid(exp) ? "written" : "missing", log_count("(copied)"));
}

/* @bin through "pair" as the menu loads it: Close Content, Load Core,
 * then the subsystem load; run */
static void c2_pair_load(const char *bin)
{
   content_ctx_info_t info;
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   queue_wait();
   memset(&info, 0, sizeof(info));
   CHECK(task_push_load_new_core(core_path, NULL, &info, CORE_TYPE_PLAIN,
            NULL, NULL), "c2_pair_load: no core");
   ra_log_start();
   log_mark = strlen(core_log());
   CHECK(content_set_subsystem_by_name("pair"), "c2_pair_load: no subsystem");
   content_add_subsystem(bin);
   memset(&info, 0, sizeof(info));
   CHECK(task_push_load_subsystem_with_core(NULL, NULL, &info,
            CORE_TYPE_PLAIN, NULL, NULL), "c2_pair_load: %s did not start",
         bin);
   run_until_ms(mode_ran, 10000);
   CHECK(mode_ran(), "c2_pair_load: %s did not run", bin);
}

/* A save netplay left in a layout's .netplay folder or the content
 * folder's, and a subsystem rom's memory in the running core's folder:
 * offered only. The memory named N is looked for as any save. */
static void lane_find_netplay_subsystem_listed(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   unsigned char e[EEP_SIZE];
   bool *beside    = &config_get_ptr()->bools.savefiles_in_content_dir;
   unsigned before = failures;

   c2_siblings();
   c2_file(exp, c2_dir, "a", "srm");
   fill_pathname_join(p, c2_dir, ".netplay", sizeof(p));
   path_mkdir(p);
   c2_file(src, p, "a", "srm");
   save_plant(src, pattern, SRM_SIZE);
   c2_start("a", "game a", bin);
   c2_offered_once("find_netplay_subsystem_listed: netplay", src, exp, 8,
         SAVE_FOUND_LISTED);
   c2_close();
   filestream_delete(src);
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);

   /* Saves kept beside the content: its folder's .netplay (row 3's) */
   fill_pathname_join(c2_dir, c2_roms, "save_core", sizeof(c2_dir));
   path_mkdir(c2_dir);
   c2_file(exp, c2_dir, "a", "srm");
   fill_pathname_join(p, c2_roms, ".netplay", sizeof(p));
   path_mkdir(p);
   c2_file(src, p, "a", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   *beside = true;
   c2_start("a", "game a", bin);
   *beside = false;
   c2_offered_once("find_netplay_subsystem_listed: beside", src, exp, 8,
         SAVE_FOUND_LISTED);
   c2_close();
   filestream_delete(src);
   fill_pathname_join(c2_dir, c2_saves, "save_core", sizeof(c2_dir));

   /* A subsystem session sorted by core: its memory, in another core's
    * folder */
   c2_file(exp, c2_dir, "b", "sav");
   c2_file(src, c2_other, "b", "sav");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_file(p, c2_dir, "b", "eep");
   memset(e, 0x11, sizeof(e));
   save_plant(p, e, sizeof(e));
   c2_file(bin, c2_roms, "b", "bin");
   filestream_write_file(bin, "game b", 6);
   c2_pair_load(bin);
   c2_offered_once("find_netplay_subsystem_listed: subsystem sorted", src,
         exp, 1, 0);
   c2_close();
   filestream_delete(src);
   c2_file(p, c2_dir, "b", "srm");
   filestream_delete(p);
   c2_record_delete(p, c2_saves);

   /* Not sorted by core, the memory in the core's folder is row 8's */
   c2_sorted                                     = false;
   config_get_ptr()->bools.sort_savefiles_enable = false;
   c2_file(exp, c2_saves, "b", "sav");
   c2_file(src, c2_dir, "b", "sav");
   save_plant(src, pattern, SRM_SIZE);
   c2_file(p, c2_saves, "b", "eep");
   save_plant(p, e, sizeof(e));
   c2_pair_load(bin);
   c2_offered_once("find_netplay_subsystem_listed: subsystem", src, exp, 8,
         SAVE_FOUND_LISTED);
   c2_siblings_done();
   printf("[%s] find_netplay_subsystem_listed\n",
         failures == before ? "ok" : "FAIL");
}

/* A state in another core's state folder: listed, never adopted or
 * told; this session's own, not offered, also kept beside the content */
static void lane_find_states_listed(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char states[PATH_MAX_LENGTH];
   char own[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char zip[PATH_MAX_LENGTH];
   char content[PATH_MAX_LENGTH];
   char eep[PATH_MAX_LENGTH];
   unsigned i;
   char *conf           = dir_get_ptr(RARCH_DIR_SAVESTATE_CONFIGURED);
   settings_t *settings = config_get_ptr();
   bool in_content      = settings->bools.savestates_in_content_dir;
   bool by_core         = settings->bools.sort_savestates_enable;
   unsigned before      = failures;

   c2_siblings();
   strlcpy(states, conf, sizeof(states));
   fill_pathname_join(p, c2_root, "states", sizeof(p));
   strlcpy(conf, p, DIR_MAX_LENGTH);
   fill_pathname_join(p, p, "Other Core", sizeof(p));
   path_mkdir(p);
   c2_file(src, p, "a", "state");
   filestream_write_file(src, pattern, SRM_SIZE);
   /* This session's own, not elsewhere */
   fill_pathname_join(own, c2_root, "states/save_core", sizeof(own));
   path_mkdir(own);
   c2_file(own, own, "a", "state");
   filestream_write_file(own, pattern, SRM_SIZE);
   c2_file(exp, c2_dir, "a", "srm");
   c2_start("a", "game a", bin);
   c2_offered_once("find_states_listed", src, exp, 1, SAVE_FOUND_STATE);
   CHECK(log_count("were found elsewhere") == 0, "find_states_listed: told");
   c2_close();

   /* An auto state alone */
   filestream_delete(src);
   strlcat(src, ".auto", sizeof(src));
   filestream_write_file(src, pattern, SRM_SIZE);
   filestream_delete(exp);
   c2_record_delete(exp, c2_saves);
   c2_start("a", "game a", bin);
   c2_offered_once("find_states_listed: auto", src, exp, 1,
         SAVE_FOUND_STATE);
   CHECK(log_count("were found elsewhere") == 0,
         "find_states_listed: auto, told");
   c2_close();
   strlcpy(conf, states, DIR_MAX_LENGTH);

   /* Kept beside the content, not sorted: the content's folder (row 3)
    * is this session's own, for plain content and an archive member */
   settings->bools.savestates_in_content_dir = true;
   settings->bools.sort_savestates_enable    = false;
   c2_file(zip, c2_roms, "x", "zip");
   CHECK(zip_stored(zip, "m.bin", "game m", 6), "find_states_listed: no zip");
   fill_pathname_join(p, c2_roms, "Other Core", sizeof(p));
   path_mkdir(p);
   for (i = 0; i < 2; i++)
   {
      const char *n = i ? "m" : "a";
      c2_file(own, c2_roms, n, "state");
      filestream_write_file(own, pattern, SRM_SIZE);
      c2_file(src, p, n, "state");
      filestream_write_file(src, pattern, SRM_SIZE);
      c2_file(exp, c2_dir, n, "srm");
      filestream_delete(exp);
      c2_record_delete(exp, c2_saves);
      if (i)
      {
         strlcpy(content, zip, sizeof(content));
         strlcat(content, "#m.bin", sizeof(content));
         c2_file(eep, c2_dir, "m", "eep");
         c2_load(content, eep);
      }
      else
         c2_start("a", "game a", bin);
      c2_offered_once(i ? "find_states_listed: beside, member"
            : "find_states_listed: beside", src, exp, 1, SAVE_FOUND_STATE);
      CHECK(log_count("were found elsewhere") == 0,
            "find_states_listed: beside %u, told", i);
      c2_close();
   }
   settings->bools.savestates_in_content_dir = in_content;
   settings->bools.sort_savestates_enable    = by_core;
   c2_siblings_done();
   printf("[%s] find_states_listed\n", failures == before ? "ok" : "FAIL");
}

/* A core with no save RAM never writes its .srm, so it is missing at
 * every load: a state found for it is listed each time, never told */
static void lane_nosram_repeat(void)
{
   char bin[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char states[PATH_MAX_LENGTH];
   const struct save_found_list *l;
   unsigned i, n[3], listed[3];
   char *conf      = dir_get_ptr(RARCH_DIR_SAVESTATE_CONFIGURED);
   unsigned before = failures;

   c2_setup();
   strlcpy(states, conf, sizeof(states));
   fill_pathname_join(p, c2_root, "states", sizeof(p));
   strlcpy(conf, p, DIR_MAX_LENGTH);
   path_mkdir(p);
   /* The plain state root, as before 1.16 */
   c2_file(src, p, "ns", "state");
   filestream_write_file(src, pattern, SRM_SIZE);
   for (i = 0; i < 3; i++)
   {
      c2_start("ns", "mode:nosram", bin);
      l         = save_find_found();
      listed[i] =    l && l->num == 1
                  && (l->found[0].flags & SAVE_FOUND_STATE)
                  && string_is_equal(l->found[0].path, src);
      n[i]      = log_count("were found elsewhere");
      c2_close();
   }
   strlcpy(conf, states, DIR_MAX_LENGTH);
   c2_done();
   CHECK(   !n[0] && !n[1] && !n[2] && listed[0] && listed[1] && listed[2],
         "nosram_repeat: notices %u %u %u, state listed %u %u %u",
         n[0], n[1], n[2], listed[0], listed[1], listed[2]);
   printf("[%s] nosram_repeat\n", failures == before ? "ok" : "FAIL");
}

/* Its control: a core with save RAM, never saved, its .srm offered
 * from the content's folder beside a state; told at the first load
 * only, as the close writes the .srm */
static void lane_unsaved_repeat(void)
{
   char bin[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   char states[PATH_MAX_LENGTH];
   unsigned i, n[3];
   char *conf      = dir_get_ptr(RARCH_DIR_SAVESTATE_CONFIGURED);
   unsigned before = failures;

   c2_setup();
   strlcpy(states, conf, sizeof(states));
   fill_pathname_join(p, c2_root, "states", sizeof(p));
   strlcpy(conf, p, DIR_MAX_LENGTH);
   path_mkdir(p);
   c2_file(src, p, "us", "state");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_file(src, c2_roms, "us", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   for (i = 0; i < 3; i++)
   {
      c2_start("us", "game us", bin);
      n[i] = log_count("were found elsewhere");
      c2_close();
   }
   strlcpy(conf, states, DIR_MAX_LENGTH);
   c2_done();
   CHECK(n[0] == 1 && !n[1] && !n[2], "unsaved_repeat: notices %u %u %u",
         n[0], n[1], n[2]);
   printf("[%s] unsaved_repeat\n", failures == before ? "ok" : "FAIL");
}

/* C3's lanes: the configured save folder is <dir>/c3/card/saves, its
 * card missing until a lane puts it back, and A15 stands the default
 * save folder, <dir>/c3/default, in for it */
static char c3_root[PATH_MAX_LENGTH];
static char c3_card[PATH_MAX_LENGTH];
static char c3_saves[PATH_MAX_LENGTH];
static char c3_default[PATH_MAX_LENGTH];
static char c3_default_kept[DIR_MAX_LENGTH];
/* Saves sorted by core, with c2_siblings()'s cores */
static bool c3_by_core;

static void c3_setup(bool by_core)
{
   c3_by_core = by_core;
   if (by_core)
      c2_siblings();
   else
      c2_setup();
   fill_pathname_join(c3_root, dir, "c3", sizeof(c3_root));
   fill_pathname_join(c3_card, c3_root, "card", sizeof(c3_card));
   fill_pathname_join(c3_saves, c3_card, "saves", sizeof(c3_saves));
   fill_pathname_join(c3_default, c3_root, "default", sizeof(c3_default));
   path_mkdir(c3_default);
   strlcpy(c3_default_kept, g_defaults.dirs[DEFAULT_DIR_SRAM],
         sizeof(c3_default_kept));
   strlcpy(g_defaults.dirs[DEFAULT_DIR_SRAM], c3_default,
         sizeof(g_defaults.dirs[DEFAULT_DIR_SRAM]));
   strlcpy(dir_get_ptr(RARCH_DIR_SAVEFILE_CONFIGURED), c3_saves,
         DIR_MAX_LENGTH);
}

/* With no load after it: save_folders.json keeps what this one left */
static void c3_close(void)
{
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   queue_wait();
}

static void c3_done(void)
{
   strlcpy(g_defaults.dirs[DEFAULT_DIR_SRAM], c3_default_kept,
         sizeof(g_defaults.dirs[DEFAULT_DIR_SRAM]));
   if (c3_by_core)
      c2_siblings_done();
   else
      c2_done();
   c3_by_core = false;
   tree_clear(c3_root);
}

/* Where this core's saves go under @folder, in @s */
static void c3_dir(char *s, const char *folder)
{
   if (c3_by_core)
      fill_pathname_join(s, folder, "save_core", PATH_MAX_LENGTH);
   else
      strlcpy(s, folder, PATH_MAX_LENGTH);
}

/* save_folders.json holds a fallback note */
static bool c3_noted(void)
{
   bool noted;
   void *buf   = NULL;
   int64_t len = 0;
   if (!filestream_read_file(c2_folders, &buf, &len))
      return false;
   noted = strstr((const char*)buf, "\"used\"") != NULL;
   free(buf);
   return noted;
}

/* A session of <name>.bin on the stand-in, its save there changed from
 * pattern; @p1 gets what it left */
static void c3_fallback_session(const char *lane, const char *name,
      unsigned char *p1)
{
   char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char text[32];
   void *buf   = NULL;
   int64_t len = 0;
   c3_dir(d, c3_default);
   path_mkdir(d);
   c2_file(srm, d, name, "srm");
   save_plant(srm, pattern, SRM_SIZE);
   strlcpy(c2_dir, d, sizeof(c2_dir));
   snprintf(text, sizeof(text), "game %s", name);
   c2_start(name, text, bin);
   CHECK(string_is_equal(dir_get_ptr(RARCH_DIR_SAVEFILE), c3_default),
         "%s: saves in %s", lane, dir_get_ptr(RARCH_DIR_SAVEFILE));
   save_changed(5);
   c3_close();
   memset(p1, 0, SRM_SIZE);
   if (filestream_read_file(srm, &buf, &len))
   {
      if (len == SRM_SIZE)
         memcpy(p1, buf, SRM_SIZE);
      free(buf);
   }
   CHECK(   len == SRM_SIZE && memcmp(p1, pattern, SRM_SIZE)
         && c3_noted(),
         "%s: stand-in save %s, note %s", lane,
         len == SRM_SIZE ? "unchanged" : "not written",
         c3_noted() ? "kept" : "missing");
}

/* The card back, holding <name>.srm as @data; a session */
static void c3_card_session(const char *name, const unsigned char *data,
      char *bin)
{
   char srm[PATH_MAX_LENGTH];
   char d[PATH_MAX_LENGTH];
   char text[32];
   path_mkdir(c3_card);
   path_mkdir(c3_saves);
   c3_dir(d, c3_saves);
   path_mkdir(d);
   c2_file(srm, d, name, "srm");
   if (data)
      save_plant(srm, data, SRM_SIZE);
   strlcpy(c2_dir, d, sizeof(c2_dir));
   snprintf(text, sizeof(text), "game %s", name);
   c2_start(name, text, bin);
}

/* Saves made on the stand-in, then the card back with an older save:
 * the stand-in's offered though a save is in place, nothing copied,
 * the card's loaded */
static void lane_fallback_return_offer(void)
{
   char bin[PATH_MAX_LENGTH];
   char card_srm[PATH_MAX_LENGTH];
   char default_srm[PATH_MAX_LENGTH];
   char other[PATH_MAX_LENGTH];
   char line[64];
   unsigned char p1[SRM_SIZE];
   const struct save_found_list *l;
   unsigned before = failures;

   c3_setup(false);
   c3_fallback_session("fallback_return_offer", "a", p1);
   c3_card_session("a", pattern, bin);
   l = save_find_found();
   c2_file(card_srm, c3_saves, "a", "srm");
   c2_file(default_srm, c3_default, "a", "srm");
   loaded_line(line, sizeof(line), pattern);
   CHECK(   l && l->num == 1 && (l->found[0].flags & SAVE_FOUND_FALLBACK)
         && string_is_equal(l->found[0].path, default_srm)
         && string_is_equal(l->found[0].expected, card_srm),
         "fallback_return_offer: %u found (%s, flags %u)", found_num(),
         l ? l->found[0].path : "", l ? l->found[0].flags : 0);
   CHECK(   file_holds(card_srm, pattern, SRM_SIZE)
         && file_holds(default_srm, p1, SRM_SIZE),
         "fallback_return_offer: card's %s, stand-in's %s",
         file_holds(card_srm, pattern, SRM_SIZE) ? "kept" : "changed",
         file_holds(default_srm, p1, SRM_SIZE) ? "kept" : "changed");
   CHECK(log_count("Saves made while") == 1 && log_count("(copied)") == 0,
         "fallback_return_offer: %u told, %u copied",
         log_count("Saves made while"), log_count("(copied)"));
   CHECK(strstr(core_log() + log_mark, line) != NULL,
         "fallback_return_offer: not the card's save:\n%s",
         core_log() + log_mark);
   c3_close();

   /* Missing in place, the stand-in's save under another layout with a
    * record of this content: offered, never copied */
   c2_file(card_srm, c3_saves, "o", "srm");
   fill_pathname_join(other, c3_default, "save_core", sizeof(other));
   path_mkdir(other);
   c2_file(other, other, "o", "srm");
   filestream_write_file(other, pattern, SRM_SIZE);
   c2_record(other, c3_default, "game o", NULL);
   setenv("SAVE_CORE_IN_MEMORY", "1", 1);
   c3_card_session("o", NULL, bin);
   l = save_find_found();
   CHECK(   l && l->num == 1 && string_is_equal(l->found[0].path, other)
         && (l->found[0].flags & SAVE_FOUND_STAND_IN)
         && log_count("(copied)") == 0 && !path_is_valid(card_srm),
         "fallback_return_offer: other layout: %u found (%s, flags %u), "
         "%u copied, expected %s", found_num(), l ? l->found[0].path : "",
         l ? l->found[0].flags : 0, log_count("(copied)"),
         path_is_valid(card_srm) ? "written" : "missing");
   c3_close();
   unsetenv("SAVE_CORE_IN_MEMORY");
   c3_done();
   printf("[%s] fallback_return_offer\n",
         failures == before ? "ok" : "FAIL");
}

/* The offer names the configured save folder whole, as the fallback
 * notice did */
static void lane_fallback_offer_names_folder(void)
{
   char bin[PATH_MAX_LENGTH];
   char want[PATH_MAX_LENGTH + 64];
   unsigned char p1[SRM_SIZE];
   msg_queue_entry_t e;
   unsigned shown       = 0;
   unsigned before      = failures;
   runloop_state_t *rs  = runloop_state_get_ptr();
   settings_t *settings = config_get_ptr();
   bool font            = settings->bools.video_font_enable;

   c3_setup(false);
   c3_fallback_session("fallback_offer_names_folder", "n", p1);
   snprintf(want, sizeof(want),
         "Saves made while %s was missing are in Save Backups.", c3_saves);
   /* rarch_main() sets the queue up; no frame takes notices off it. */
   runloop_msg_queue_init();
   settings->bools.video_font_enable = false;
   c3_card_session("n", pattern, bin);
   settings->bools.video_font_enable = font;
   while (     msg_queue_size(&rs->msg_queue)
         && msg_queue_extract(&rs->msg_queue, &e))
   {
      if (!strstr(e.msg, "Saves made while"))
         continue;
      shown++;
      CHECK(string_is_equal(e.msg, want),
            "fallback_offer_names_folder: told \"%s\"", e.msg);
   }
   runloop_msg_queue_deinit();
   rs->msg_queue_size = 0;
   CHECK(shown == 1, "fallback_offer_names_folder: told %u times", shown);
   c3_close();
   c3_done();
   printf("[%s] fallback_offer_names_folder\n",
         failures == before ? "ok" : "FAIL");
}

/* The stand-in's save the same as the card's, then the card's
 * compressed with the same bytes: nothing offered */
static void lane_fallback_offer_same_file(void)
{
   char bin[PATH_MAX_LENGTH];
   unsigned char p1[SRM_SIZE];
   unsigned before = failures;

   c3_setup(false);
   c3_fallback_session("fallback_offer_same_file", "s", p1);
   c3_card_session("s", p1, bin);
   CHECK(!save_find_found(), "fallback_offer_same_file: %u found",
         found_num());
   c3_close();
#if defined(HAVE_COMPRESSION)
   {
      char srm[PATH_MAX_LENGTH];
      c2_file(srm, c3_saves, "s", "srm");
      CHECK(   rzipstream_write_file(srm, p1, SRM_SIZE)
            && !file_holds(srm, p1, SRM_SIZE),
            "fallback_offer_same_file: not compressed");
      c3_card_session("s", NULL, bin);
      CHECK(!save_find_found(),
            "fallback_offer_same_file: compressed: %u found", found_num());
      c3_close();
   }
#endif
   /* A fresh card in place, the stand-in's the same bytes */
   {
      char srm[PATH_MAX_LENGTH];
      unsigned char blank[SRM_SIZE];
      memset(blank, 0xFF, sizeof(blank));
      c2_file(srm, c3_default, "f", "srm");
      filestream_write_file(srm, blank, SRM_SIZE);
      c3_card_session("f", blank, bin);
      CHECK(!save_find_found(),
            "fallback_offer_same_file: fresh card: %u found", found_num());
      c3_close();
   }
   c3_done();
   printf("[%s] fallback_offer_same_file\n",
         failures == before ? "ok" : "FAIL");
}

/* The stand-in gone: nothing offered, and its note dropped at the
 * next load */
static void lane_fallback_note_dropped(void)
{
   char bin[PATH_MAX_LENGTH];
   unsigned char p1[SRM_SIZE];
   unsigned before = failures;

   c3_setup(false);
   c3_fallback_session("fallback_note_dropped", "d", p1);
   tree_clear(c3_default);
   CHECK(!path_is_directory(c3_default),
         "fallback_note_dropped: stand-in still there");
   c3_card_session("d", pattern, bin);
   CHECK(!save_find_found(), "fallback_note_dropped: %u found",
         found_num());
   c3_close();
   c3_card_session("d", NULL, bin);
   CHECK(!save_find_found() && !c3_noted(),
         "fallback_note_dropped: then %u found, note %s", found_num(),
         c3_noted() ? "kept" : "dropped");
   c3_close();
   c3_done();
   printf("[%s] fallback_note_dropped\n",
         failures == before ? "ok" : "FAIL");
}

/* Sorted by core, the save missing in place: Other Core's with a
 * record of this content, and the stand-in's from this core. Neither
 * is copied; both are offered. */
static void lane_fallback_blocks_match(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char src[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   unsigned char p1[SRM_SIZE];
   const struct save_found_list *l;
   size_t i;
   unsigned fallback = 0;
   unsigned sibling  = 0;
   unsigned before   = failures;

   c3_setup(true);
   c3_fallback_session("fallback_blocks_match", "g", p1);
   path_mkdir(c3_card);
   fill_pathname_join(p, c3_saves, "Other Core", sizeof(p));
   path_mkdir(p);
   c2_file(src, p, "g", "srm");
   filestream_write_file(src, pattern, SRM_SIZE);
   c2_record(src, c3_saves, "game g", NULL);
   c3_card_session("g", NULL, bin);
   l = save_find_found();
   for (i = 0; l && i < l->num; i++)
      if (l->found[i].flags & SAVE_FOUND_COPIED)
         continue;
      else if (l->found[i].flags & SAVE_FOUND_FALLBACK)
         fallback++;
      else if (string_is_equal(l->found[i].path, src))
         sibling++;
   c3_dir(p, c3_saves);
   c2_file(exp, p, "g", "srm");
   CHECK(   found_num() == 2 && fallback == 1 && sibling == 1
         && log_count("(copied)") == 0 && !path_is_valid(exp),
         "fallback_blocks_match: %u found, %u offered, %u copied, "
         "expected %s", found_num(), fallback + sibling,
         log_count("(copied)"), path_is_valid(exp) ? "written" : "missing");
   c3_close();
   c3_done();
   printf("[%s] fallback_blocks_match\n",
         failures == before ? "ok" : "FAIL");
}

/* Saves kept beside the content, the configured folder not checked:
 * no note applies */
static void lane_fallback_beside_content(void)
{
   char bin[PATH_MAX_LENGTH];
   char srm[PATH_MAX_LENGTH];
   unsigned char p1[SRM_SIZE];
   bool *beside    = &config_get_ptr()->bools.savefiles_in_content_dir;
   unsigned before = failures;

   c3_setup(false);
   c3_fallback_session("fallback_beside_content", "c", p1);
   c2_file(srm, c2_roms, "c", "srm");
   save_plant(srm, pattern, SRM_SIZE);
   strlcpy(c2_dir, c2_roms, sizeof(c2_dir));
   *beside = true;
   c2_start("c", "game c", bin);
   CHECK(!save_find_found() && log_count("Saves made while") == 0,
         "fallback_beside_content: %u found, %u told", found_num(),
         log_count("Saves made while"));
   c3_close();
   *beside = false;
   c3_done();
   printf("[%s] fallback_beside_content\n",
         failures == before ? "ok" : "FAIL");
}

static unsigned listed_num(void)
{
   const struct save_listed_list *l = save_find_listed();
   return l ? (unsigned)l->num : 0;
}

/* @row's time is its name's, with ':' in the clock */
static bool listed_time_named(const struct save_listed *row)
{
   struct save_backup_name n;
   char want[sizeof(n.time)];
   if (!save_backups_parse(path_basename(row->path), &n))
      return false;
   memcpy(want, n.time, sizeof(want));
   want[13] = ':';
   want[16] = ':';
   return string_is_equal(row->time, want);
}

/* <c2_saves>/backups/<name> holding the pattern, into @s */
static void listing_put(char *s, const char *name)
{
   char bak[PATH_MAX_LENGTH];
   fill_pathname_join(bak, c2_saves, SAVE_BACKUPS_DIR, sizeof(bak));
   path_mkdir(bak);
   fill_pathname_join(s, bak, name, PATH_MAX_LENGTH);
   filestream_write_file(s, pattern, SRM_SIZE);
}

/* A copy and a recovery file there before the load: listed once the
 * saves load, each for the session's .srm, at its name's time */
static void lane_listing_after_load(void)
{
   size_t i;
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char copy[PATH_MAX_LENGTH];
   char rec[PATH_MAX_LENGTH];
   const struct save_listed_list *l;
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "lst", "srm");
   save_plant(exp, pattern, SRM_SIZE);
   listing_put(copy,
         "lst - 2026-11-03 14-00-00 - 0001-kqmz - save_core - core-changed.srm");
   CHECK(save_backups_place_dir(rec, sizeof(rec), exp,
         SAVE_BACKUPS_PLACE_CONFIG, false), "listing_after_load: no root");
   path_mkdir(rec);
   fill_pathname_join(rec, rec,
         "lst - 2026-11-03 15-00-00 - 0001-kqmz - save_core - unsaved.srm",
         sizeof(rec));
   filestream_write_file(rec, pattern, SRM_SIZE);
   c2_start("lst", "game lst", bin);
   queue_wait();
   l = save_find_listed();
   CHECK(l && l->num == 2 && l->num_backups == 1,
         "listing_after_load: %u listed", listed_num());
   for (i = 0; l && i < l->num; i++)
      CHECK(   save_files_path_equal(l->rows[i].expected, exp)
            && listed_time_named(&l->rows[i])
            && l->rows[i].kind == (i ? SAVE_LISTED_UNSAVED
               : SAVE_LISTED_BACKUP)
            && l->rows[i].size == SRM_SIZE,
            "listing_after_load: %s for %s at %s",
            l->rows[i].path, l->rows[i].expected, l->rows[i].time);
   CHECK(save_find_count() == 2, "listing_after_load: count %u",
         (unsigned)save_find_count());
   filestream_delete(rec);
   c2_done();
   printf("[%s] listing_after_load\n", failures == before ? "ok" : "FAIL");
}

/* A copy made while the content runs is listed within frames; with no
 * copy, nothing is listed again */
static void lane_listing_refreshed(void)
{
   unsigned i, seen;
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "ref", "srm");
   save_plant(exp, pattern, SRM_SIZE);
   fill_pathname_join(bak, c2_saves, SAVE_BACKUPS_DIR, sizeof(bak));
   c2_start("ref", "game ref", bin);
   queue_wait();
   CHECK(save_find_count() == 0 && !save_find_listed(),
         "listing_refreshed: %u listed", listed_num());
   stats_watch(bak);
   CHECK(save_backups_copy_file_at(exp, SAVE_BACKUP_CORE_CHANGED, true,
         NULL, NULL) == SAVE_BACKUP_MADE, "listing_refreshed: no copy");
   for (i = 0; i < 60 && save_find_count() != 1; i++)
   {
      passes(1);
      queue_wait();
   }
   CHECK(save_find_count() == 1 && listed_num() == 1,
         "listing_refreshed: %u listed after %u frames", listed_num(), i);
   seen = stats_of(bak);
   CHECK(seen > 0, "listing_refreshed: the folder not listed");
   passes(60);
   queue_wait();
   CHECK(stats_of(bak) == seen, "listing_refreshed: listed again (%u)",
         stats_of(bak) - seen);
   stats_watch("");
   c2_done();
   printf("[%s] listing_refreshed\n", failures == before ? "ok" : "FAIL");
}

#if defined(HAVE_THREADS) && defined(HAVE_NETWORKING)
/* No listing for a netplay client, at the load or once enabled */
static void lane_listing_off_netplay(void)
{
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char bak[PATH_MAX_LENGTH];
   char server[sizeof(config_get_ptr()->paths.netplay_server)];
   settings_t *settings = config_get_ptr();
   unsigned port        = settings->uints.netplay_port;
   unsigned before      = failures;

   c2_setup();
   c2_file(exp, c2_saves, "noff", "srm");
   save_plant(exp, pattern, SRM_SIZE);
   fill_pathname_join(bak, c2_saves, SAVE_BACKUPS_DIR, sizeof(bak));
   strlcpy(server, settings->paths.netplay_server, sizeof(server));
   strlcpy(settings->paths.netplay_server, "127.0.0.1",
         sizeof(settings->paths.netplay_server));
   settings->uints.netplay_port = 1;
   netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
   stats_watch(bak);
   c2_push("noff", "game noff", bin);
   queue_wait();
   CHECK(stats_of(bak) == 0 && save_find_count() == 0 && !save_find_listed(),
         "listing_off_netplay: %u stats, %u listed", stats_of(bak),
         listed_num());
   stats_watch("");
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
   command_event(CMD_EVENT_NETPLAY_DEINIT, NULL);
   c2_close();

   c2_start("noff", "game noff", bin);
   queue_wait();
   netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
   CHECK(save_backups_copy_file_at(exp, SAVE_BACKUP_CORE_CHANGED, true,
         NULL, NULL) == SAVE_BACKUP_MADE, "listing_off_netplay: no copy");
   stats_watch(bak);
   passes(60);
   queue_wait();
   CHECK(stats_of(bak) == 0 && save_find_count() == 0,
         "listing_off_netplay: enabled: %u stats, %u listed", stats_of(bak),
         listed_num());
   stats_watch("");
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
   strlcpy(settings->paths.netplay_server, server,
         sizeof(settings->paths.netplay_server));
   settings->uints.netplay_port = port;
   c2_done();
   printf("[%s] listing_off_netplay\n", failures == before ? "ok" : "FAIL");
}
#endif

/* Part 1's copies of this content: Backups, with no reason, each for
 * the session file of its extension */
static void lane_listing_state_undo(void)
{
   size_t i;
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   char undo[PATH_MAX_LENGTH];
   char p[PATH_MAX_LENGTH];
   const struct save_listed_list *l;
   static const char *const names[] = { "und.srm", "und-2.srm", "und.foo" };
   unsigned before = failures;

   c2_setup();
   c2_file(exp, c2_saves, "und", "srm");
   save_plant(exp, pattern, SRM_SIZE);
   fill_pathname_join_special(undo,
         config_get_ptr()->paths.directory_core_assets, "state_undo",
         sizeof(undo));
   fill_pathname_join(undo, undo, "save_core", sizeof(undo));
   fill_pathname_join(undo, undo, "und", sizeof(undo));
   path_mkdir(undo);
   for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
   {
      fill_pathname_join(p, undo, names[i], sizeof(p));
      filestream_write_file(p, pattern, SRM_SIZE);
   }
   c2_start("und", "game und", bin);
   queue_wait();
   l = save_find_listed();
   CHECK(l && l->num == 2 && l->num_backups == 2,
         "listing_state_undo: %u listed", listed_num());
   for (i = 0; l && i < l->num; i++)
      CHECK(   l->rows[i].reason == -1 && !l->rows[i].core
            && l->rows[i].kind == SAVE_LISTED_BACKUP
            && save_files_path_equal(l->rows[i].expected, exp)
            && !string_ends_with(l->rows[i].path, ".foo")
            && strlen(l->rows[i].time) == 19,
            "listing_state_undo: %s for %s", l->rows[i].path,
            l->rows[i].expected);
   c2_done();
   fill_pathname_join_special(undo,
         config_get_ptr()->paths.directory_core_assets, "state_undo",
         sizeof(undo));
   tree_clear(undo);
   path_rmdir(config_get_ptr()->paths.directory_core_assets);
   printf("[%s] listing_state_undo\n", failures == before ? "ok" : "FAIL");
}

/* With no task thread a relist lists one folder a pass, never more */
static void lane_listing_sliced(void)
{
   unsigned frames;
   unsigned most  = 0;
   unsigned total = 0;
   char bin[PATH_MAX_LENGTH];
   char exp[PATH_MAX_LENGTH];
   bool threaded;
   unsigned before = failures;

   c2_setup();
   threaded = tasks_threaded(false);
   c2_file(exp, c2_saves, "sli", "srm");
   save_plant(exp, pattern, SRM_SIZE);
   c2_start("sli", "game sli", bin);
   queue_wait();
   CHECK(save_backups_copy_file_at(exp, SAVE_BACKUP_CORE_CHANGED, true,
         NULL, NULL) == SAVE_BACKUP_MADE, "listing_sliced: no copy");
   for (frames = 0; frames < 300 && save_find_count() != 1; frames++)
   {
      unsigned n;
      int was = retro_atomic_load_acquire_int(&stats_dirs);
      passes(1);
      n      = (unsigned)(retro_atomic_load_acquire_int(&stats_dirs) - was);
      total += n;
      if (n > most)
         most = n;
   }
   CHECK(save_find_count() == 1 && most == 1 && total >= 2
         && frames > total,
         "listing_sliced: %u listed in %u passes, %u listings, %u in one",
         (unsigned)save_find_count(), frames, total, most);
   tasks_threaded(threaded);
   c2_done();
   printf("[%s] listing_sliced\n", failures == before ? "ok" : "FAIL");
}
#endif

static bool cfile_settled(void)
{
   return !content_load_state_in_progress(NULL);
}

static void cfile_wait(void)
{
   run_until_ms(cfile_settled, 10000);
}

static bool tmp_beside(const char *path)
{
   char tmp[PATH_MAX_LENGTH];
   return filestream_atomic_temp_name(tmp, sizeof(tmp), path)
      && path_is_valid(tmp);
}

/* CORE_FILE item (SHARED, LOAD_WRITES_FILE, WRITE_DEBOUNCED):
 * FLUSH (PENDING) -> frame hold (playing and menu open) -> backup copy ->
 * state load overwrites file -> W2 write-back -> RELOAD (PENDING -> DONE) ->
 * async Undo Load and RAM Load defer post-load/netplay/OSD until apply. */
static void lane_core_file_state(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char cf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   unsigned char v_stale[16], v_flushed[16], v_undo[16], v_ram[16];
   unsigned before = failures;
   unsigned n, runs0;
   retro_time_t end;

   lane_file(cf, "cfile", "cf");
   lane_file(srmf, "cfile", "srm");
   filestream_delete(cf);
   if (save_backups_dir(bak, sizeof(bak), cf))
      folder_clear(bak);
   config_get_ptr()->uints.autosave_interval = 0;

   mode_start("cfile", bin);
   strlcpy(cf, core_cfile_path(), sizeof(cf));
   CHECK(*cf != '\0', "core_file_state: no cfile path resolved");
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   fill_pathname_join(st, core_dir, "cfile.state", sizeof(st));
   filestream_delete(st);

   memset(core_cfile_mem(), 0x11, 16);
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while ((content_save_state_in_progress(NULL) || !path_is_valid(st))
         && cpu_features_get_time_usec() < end)
      passes(1);
   passes(2);
   CHECK(path_is_valid(st), "core_file_state: no state saved");

   memset(v_stale, 0x10, sizeof(v_stale));
   memset(v_flushed, 0x22, sizeof(v_flushed));
   filestream_write_file(cf, v_stale, sizeof(v_stale));
   memcpy(core_cfile_mem(), v_flushed, sizeof(v_flushed));
   core_cfile_cfg(3, 1, 0, 0x77);

   runs0 = core_cfile_runs();
   n     = core_unserializes();
   ra_log_start();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   CHECK(content_load_state_holds_frames(),
         "core_file_state: holds frames on load push");
   CHECK(core_cfile_flushes() == 1 && core_unserializes() == n,
         "core_file_state: FLUSH called before state load");

   /* Frame hold suppresses retro_run() while FLUSH is pending (in-game + menu) */
   iterate_once();
   CHECK(content_load_state_holds_frames() && core_cfile_runs() == runs0
         && core_unserializes() == n,
         "core_file_state: in-game iteration skips retro_run while held");
#ifdef HAVE_MENU
   {
      bool menu_pause = config_get_ptr()->bools.menu_pause_libretro;
      config_get_ptr()->bools.menu_pause_libretro = false;
      command_event(CMD_EVENT_MENU_TOGGLE, NULL);
      iterate_once();
      CHECK(core_cfile_runs() == runs0,
            "core_file_state: menu-open display_menu_libretro skips retro_run while held");
      retroarch_menu_running_finished(false);
      config_get_ptr()->bools.menu_pause_libretro = menu_pause;
   }
#endif

   cfile_wait();
   passes(2); /* drain PENDING RELOAD via runloop save_items_poll() */
   CHECK(!content_load_state_holds_frames(),
         "core_file_state: frame hold cleared after load apply");
   CHECK(core_unserializes() == n + 1 && core_cfile_reloads() == 1,
         "core_file_state: unserialize %u and RELOAD %u",
         core_unserializes() - n, core_cfile_reloads());
   CHECK(copies_holding(bak, cf, SAVE_BACKUP_BEFORE_STATE_LOAD,
            v_flushed, sizeof(v_flushed)) == 1,
         "core_file_state: backup copy holds flushed 0x22 bytes");
   CHECK(file_holds(cf, v_flushed, sizeof(v_flushed)) && !tmp_beside(cf)
         && core_cfile_mem()[0] == 0x22,
         "core_file_state: W2 wrote 0x22 back, no .tmp, RELOAD restored mem");

   /* Async CMD_EVENT_UNDO_LOAD_STATE: holds frames and logs UNDID only after apply */
   memset(v_undo, 0x33, sizeof(v_undo));
   memcpy(core_cfile_mem(), v_undo, sizeof(v_undo));
   core_cfile_cfg(2, 0, 0, 0x88);
   ra_log_start();
   n = core_unserializes();
   command_event(CMD_EVENT_UNDO_LOAD_STATE, NULL);
   CHECK(content_load_state_holds_frames() && core_unserializes() == n
         && log_count("Undid load state") == 0,
         "core_file_state: Undo Load waits in held path without premature OSD");
   cfile_wait();
   passes(1);
   CHECK(!content_load_state_holds_frames() && core_unserializes() == n + 1
         && log_count("Undid load state") == 1
         && file_holds(cf, v_undo, sizeof(v_undo))
         && core_cfile_mem()[0] == 0x33,
         "core_file_state: Undo Load applied W2/RELOAD and logged on apply");

   /* Async CMD_EVENT_LOAD_STATE_FROM_RAM */
   memset(v_ram, 0x44, sizeof(v_ram));
   memcpy(core_cfile_mem(), v_ram, sizeof(v_ram));
   command_event(CMD_EVENT_SAVE_STATE_TO_RAM, NULL);
   memset(v_ram, 0x55, sizeof(v_ram));
   memcpy(core_cfile_mem(), v_ram, sizeof(v_ram));
   core_cfile_cfg(1, 0, 0, 0x99);
   n = core_unserializes();
   command_event(CMD_EVENT_LOAD_STATE_FROM_RAM, NULL);
   CHECK(content_load_state_holds_frames(),
         "core_file_state: RAM load enters held path");
   cfile_wait();
   passes(1);
   CHECK(!content_load_state_holds_frames() && core_unserializes() == n + 1
         && file_holds(cf, v_ram, sizeof(v_ram))
         && core_cfile_mem()[0] == 0x55,
         "core_file_state: RAM load restored W2/RELOAD cleanly");

   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(cf);
   filestream_delete(srmf);
   folder_clear(bak);
   printf("[%s] core_file_state\n", failures == before ? "ok" : "FAIL");
}

static void lane_core_file_r9_and_refusal(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char st[PATH_MAX_LENGTH];
   static char cf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   char core_dir[PATH_MAX_LENGTH];
   unsigned char v_card[16], v_ov[16], v_flush[16];
   unsigned before = failures;
   unsigned n;
   retro_time_t end;

   /* 1. !can_reload warns MSG_SAVE_ITEM_STATE_ROLLBACK before unserialize */
   lane_file(cf, "cfilenreq", "cf");
   lane_file(srmf, "cfilenreq", "srm");
   filestream_delete(cf);
   if (save_backups_dir(bak, sizeof(bak), cf))
      folder_clear(bak);
   mode_start("cfilenreq", bin);
   strlcpy(cf, core_cfile_path(), sizeof(cf));
   fill_pathname_join(core_dir, dir, "save_core", sizeof(core_dir));
   fill_pathname_join(st, core_dir, "cfilenreq.state", sizeof(st));
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while ((content_save_state_in_progress(NULL) || !path_is_valid(st))
         && cpu_features_get_time_usec() < end)
      passes(1);
   passes(2);
   memset(v_card, 0x22, sizeof(v_card));
   memset(v_ov, 0x66, sizeof(v_ov));
   filestream_write_file(cf, v_card, sizeof(v_card));
   core_cfile_cfg(0, 0, 0, 0x66);
   ra_log_start();
   n = core_unserializes();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   cfile_wait();
   CHECK(core_unserializes() == n + 1 && log_count("may be rolled back") >= 1
         && copies_holding(bak, cf, SAVE_BACKUP_BEFORE_STATE_LOAD,
               v_card, sizeof(v_card)) == 1
         && file_holds(cf, v_ov, sizeof(v_ov)),
         "core_file_r9_refusal: !can_reload backed up and warned ROLLBACK");
   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(cf);
   filestream_delete(srmf);
   folder_clear(bak);

   /* 2. RELOAD PENDING->FAILED logs ROLLED_BACK; LOAD_OVERWRITES reloads;
    * unreadable file refuses load without unserialize. */
   lane_file(cf, "cfile", "cf");
   lane_file(srmf, "cfile", "srm");
   filestream_delete(cf);
   if (save_backups_dir(bak, sizeof(bak), cf))
      folder_clear(bak);
   mode_start("cfile", bin);
   strlcpy(cf, core_cfile_path(), sizeof(cf));
   fill_pathname_join(st, core_dir, "cfile.state", sizeof(st));
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while ((content_save_state_in_progress(NULL) || !path_is_valid(st))
         && cpu_features_get_time_usec() < end)
      passes(1);
   passes(2);
   filestream_write_file(cf, v_card, sizeof(v_card));
   memcpy(core_cfile_mem(), v_card, sizeof(v_card));
   core_cfile_cfg(0, 2, 1, 0x77);
   ra_log_start();
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   cfile_wait();
   passes(4);
   CHECK(log_count("could not be reloaded") >= 1,
         "core_file_r9_refusal: failed async RELOAD warned ROLLED_BACK");

#ifndef _WIN32
   if (geteuid() != 0)
   {
      chmod(cf, 0);
      n = core_unserializes();
      ra_log_start();
      command_event(CMD_EVENT_LOAD_STATE, NULL);
      cfile_wait();
      passes(1);
      chmod(cf, 0600);
      CHECK(core_unserializes() == n && !content_load_state_holds_frames()
            && log_count("State not loaded:") >= 1,
            "core_file_r9_refusal: unreadable core file refused load safely");
   }
#endif
   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(cf);
   filestream_delete(srmf);
   folder_clear(bak);

   /* 3. LOAD_OVERWRITES reloads on PENDING->DONE without W2 rewrite */
   lane_file(cf, "cfileov", "cf");
   lane_file(srmf, "cfileov", "srm");
   filestream_delete(cf);
   if (save_backups_dir(bak, sizeof(bak), cf))
      folder_clear(bak);
   mode_start("cfileov", bin);
   strlcpy(cf, core_cfile_path(), sizeof(cf));
   fill_pathname_join(st, core_dir, "cfileov.state", sizeof(st));
   command_event(CMD_EVENT_SAVE_STATE, NULL);
   end = cpu_features_get_time_usec() + 10000000;
   while ((content_save_state_in_progress(NULL) || !path_is_valid(st))
         && cpu_features_get_time_usec() < end)
      passes(1);
   passes(2);
   filestream_write_file(cf, v_card, sizeof(v_card));
   memset(v_flush, 0x11, sizeof(v_flush));
   memcpy(core_cfile_mem(), v_flush, sizeof(v_flush));
   core_cfile_cfg(1, 1, 0, 0x88);
   command_event(CMD_EVENT_LOAD_STATE, NULL);
   cfile_wait();
   passes(2);
   CHECK(core_cfile_flushes() == 1 && core_cfile_reloads() == 1
         && core_cfile_mem()[0] == 0x11
         && copies_holding(bak, cf, SAVE_BACKUP_BEFORE_STATE_LOAD,
               v_flush, sizeof(v_flush)) == 1
         && !tmp_beside(cf),
         "core_file_r9_refusal: LOAD_OVERWRITES flushed and reloaded");

   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(st);
   filestream_delete(cf);
   filestream_delete(srmf);
   folder_clear(bak);
   printf("[%s] core_file_r9_and_refusal\n", failures == before ? "ok" : "FAIL");
}

static void lane_core_file_replay(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   static char rp[PATH_MAX_LENGTH];
   static char cf[PATH_MAX_LENGTH];
   static char srmf[PATH_MAX_LENGTH];
   unsigned char v_stale[16], v_rec[16], v_ov[16];
   settings_t *settings = config_get_ptr();
   unsigned before      = failures;
   unsigned n;

   lane_file(cf, "cfile", "cf");
   lane_file(srmf, "cfile", "srm");
   filestream_delete(cf);
   if (save_backups_dir(bak, sizeof(bak), cf))
      folder_clear(bak);
   settings->uints.autosave_interval = 0;
   settings->ints.replay_slot        = 0;
   settings->bools.replay_auto_index = false;
   core_state_pad(1);
   mode_start("cfile", bin);
   strlcpy(cf, core_cfile_path(), sizeof(cf));
   fill_pathname_join(rp, dir, "save_core/cfile.replay0", sizeof(rp));
   filestream_delete(rp);

   command_event(CMD_EVENT_RECORD_REPLAY, NULL);
   replay_wait(true);
   passes(30);
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);
   CHECK(path_is_valid(rp), "core_file_replay: nothing recorded");

   memset(v_stale, 0x10, sizeof(v_stale));
   memset(v_rec, 0x44, sizeof(v_rec));
   memset(v_ov, 0x77, sizeof(v_ov));
   filestream_write_file(cf, v_stale, sizeof(v_stale));
   memcpy(core_cfile_mem(), v_rec, sizeof(v_rec));
   core_cfile_cfg(0, 0, 0, 0x77);
   n = core_unserializes();
   command_event(CMD_EVENT_PLAY_REPLAY, NULL);
   steep_wait(n);
   passes(2);
   CHECK(core_cfile_flushes() == 1 && core_cfile_reloads() == 0
         && copies_holding(bak, cf, SAVE_BACKUP_BEFORE_STATE_LOAD,
               v_rec, sizeof(v_rec)) == 1
         && file_holds(cf, v_ov, sizeof(v_ov)),
         "core_file_replay: flushed+copied without W2 or RELOAD");
   command_event(CMD_EVENT_HALT_REPLAY, NULL);
   replay_wait(false);

   core_state_pad(0);
   switch_to(idle_bin);
   filestream_delete(bin);
   filestream_delete(rp);
   filestream_delete(cf);
   filestream_delete(srmf);
   folder_clear(bak);
   printf("[%s] core_file_replay\n", failures == before ? "ok" : "FAIL");
}

static unsigned ent_xfer_calls;
static unsigned ent_xfer_kind;
static unsigned ent_xfer_result;
static unsigned ent_xfer_files;
static char ent_xfer_id[32];
static char ent_xfer_name[4][64];
static unsigned char *ent_xfer_data[4];
static size_t ent_xfer_size[4];

static void ent_xfer_reset(void)
{
   unsigned i;
   ent_xfer_calls  = 0;
   ent_xfer_kind   = 0;
   ent_xfer_result = 0;
   ent_xfer_files  = 0;
   ent_xfer_id[0]  = '\0';
   for (i = 0; i < 4; i++)
   {
      ent_xfer_name[i][0] = '\0';
      free(ent_xfer_data[i]);
      ent_xfer_data[i]    = NULL;
      ent_xfer_size[i]    = 0;
   }
}

static void ent_xfer_done(const char *id, unsigned kind, unsigned result,
      const save_items_file_t *files, unsigned num_files)
{
   unsigned i;
   ent_xfer_calls++;
   strlcpy(ent_xfer_id, id ? id : "", sizeof(ent_xfer_id));
   ent_xfer_kind   = kind;
   ent_xfer_result = result;
   ent_xfer_files  = num_files;
   for (i = 0; i < num_files && i < 4; i++)
   {
      free(ent_xfer_data[i]);
      ent_xfer_data[i] = NULL;
      strlcpy(ent_xfer_name[i], files[i].name ? files[i].name : "",
            sizeof(ent_xfer_name[i]));
      ent_xfer_size[i] = files[i].size;
      if (files[i].size)
      {
         ent_xfer_data[i] = (unsigned char*)malloc(files[i].size);
         CHECK(ent_xfer_data[i] != NULL, "entries: oom");
         if (ent_xfer_data[i])
            memcpy(ent_xfer_data[i], files[i].data, files[i].size);
      }
   }
}

static bool ent_xfer_finished(void)
{
   return ent_xfer_calls > 0;
}

static void lane_entries(void)
{
   static char bin[PATH_MAX_LENGTH];
   static char srm[PATH_MAX_LENGTH];
   static char bak[PATH_MAX_LENGTH];
   const struct retro_save_entry *ents = NULL;
   unsigned count                      = 0;
   unsigned before                     = failures;
   unsigned runs_before;
   unsigned i;
   size_t k;
   unsigned char *want0;
   unsigned char *want1;
   save_items_file_t imp_files[2];
   const char *log;
   const char *tend;
   const char *unld;
#ifdef HAVE_MENU
   bool menu_pause;
#endif

   lane_file(srm, "entries", "srm");
   filestream_delete(srm);
   if (save_backups_dir(bak, sizeof(bak), srm))
      folder_clear(bak);

   want0 = (unsigned char*)malloc(70000);
   want1 = (unsigned char*)malloc(256);
   CHECK(want0 && want1, "entries: oom want");
   if (want0 && want1)
   {
      for (k = 0; k < 70000; k++)
         want0[k] = (unsigned char)((k * 37u + 1u) & 0xffu);
      for (k = 0; k < 256; k++)
         want1[k] = (unsigned char)((0xa0u + k) & 0xffu);
   }

   /* 1. Load "entries" mode and run a frame so items are registered. */
   mode_start("entries", bin);
   CHECK(save_items_can_entries(), "entries: can_entries");

   /* 2. List entries -> verify initial 1 entry. */
   CHECK(save_items_entries_list(0, &ents, &count) == RETRO_SAVE_RESULT_DONE
         && count == 1 && ents && ents[0].num_files == 2,
         "entries: initial list count=%u", count);

   /* 3. Pause / open menu and export entry 0 across runloop_iterate(). */
#ifdef HAVE_MENU
   menu_pause = config_get_ptr()->bools.menu_pause_libretro;
   retroarch_menu_running_finished(false);
   config_get_ptr()->bools.menu_pause_libretro = true;
   command_event(CMD_EVENT_MENU_TOGGLE, NULL);
#else
   command_event(CMD_EVENT_PAUSE, NULL);
#endif
   runs_before = core_runs();
   ent_xfer_reset();
   CHECK(save_items_export(0, 0, "box", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING,
         "entries: export entry 0 did not start");
   run_until(ent_xfer_finished);
   CHECK(ent_xfer_calls == 1
         && !strcmp(ent_xfer_id, "box")
         && ent_xfer_kind == SAVE_ITEMS_EXPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_DONE
         && ent_xfer_files == 2
         && !strcmp(ent_xfer_name[0], "alpha.bin")
         && !strcmp(ent_xfer_name[1], "beta.txt")
         && ent_xfer_size[0] == 70000
         && want0 && !memcmp(ent_xfer_data[0], want0, 70000)
         && ent_xfer_size[1] == 256
         && want1 && !memcmp(ent_xfer_data[1], want1, 256)
         && core_runs() == runs_before,
         "entries: paused export calls=%u res=%u files=%u runs=%u/%u",
         ent_xfer_calls, ent_xfer_result, ent_xfer_files,
         core_runs(), runs_before);
#ifdef HAVE_MENU
   retroarch_menu_running_finished(false);
   config_get_ptr()->bools.menu_pause_libretro = menu_pause;
#else
   command_event(CMD_EVENT_UNPAUSE, NULL);
#endif

   memset(imp_files, 0, sizeof(imp_files));
   for (i = 0; i < 2; i++)
   {
      imp_files[i].name = strdup(ent_xfer_name[i]);
      imp_files[i].size = ent_xfer_size[i];
      if (imp_files[i].size)
      {
         imp_files[i].data = malloc(imp_files[i].size);
         if (imp_files[i].data && ent_xfer_data[i])
            memcpy(imp_files[i].data, ent_xfer_data[i], imp_files[i].size);
      }
   }

   /* 4. Netplay guard refuses import synchronously without touching core. */
#ifdef HAVE_NETWORKING
   ent_xfer_reset();
   netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
   CHECK(runloop_save_items_import(0, "box", "Import 1",
            imp_files, 2, ent_xfer_done) == RETRO_SAVE_RESULT_REFUSED
         && ent_xfer_calls == 1
         && ent_xfer_kind == SAVE_ITEMS_IMPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_REFUSED
         && !strcmp(ent_xfer_id, "box")
         && !strstr(core_log() + lane_mark, "import_begin"),
         "entries: netplay refused import");
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
#endif

   /* 5. save_load_hold guard refuses import synchronously without touching core. */
   ent_xfer_reset();
   runloop_save_load_hold(SAVE_LOAD_HOLD_USE_JOB);
   CHECK(runloop_save_items_import(0, "box", "Import 1",
            imp_files, 2, ent_xfer_done) == RETRO_SAVE_RESULT_REFUSED
         && ent_xfer_calls == 1
         && ent_xfer_kind == SAVE_ITEMS_IMPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_REFUSED
         && !strcmp(ent_xfer_id, "box")
         && !strstr(core_log() + lane_mark, "import_begin"),
         "entries: save_load_hold refused import");
   runloop_save_load_release(SAVE_LOAD_HOLD_USE_JOB | SAVE_LOAD_HOLD_PENDING);

   /* 6. Import exported files, drive across runloop_iterate(), refresh list. */
   ent_xfer_reset();
   CHECK(runloop_save_items_import(0, "box", "Import 1",
            imp_files, 2, ent_xfer_done) == RETRO_SAVE_RESULT_PENDING,
         "entries: import did not start");
   run_until(ent_xfer_finished);
   CHECK(ent_xfer_calls == 1
         && ent_xfer_kind == SAVE_ITEMS_IMPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_DONE
         && !strcmp(ent_xfer_id, "box")
         && strstr(core_log() + lane_mark, "import_begin\n")
         && strstr(core_log() + lane_mark, "transfer_end 1\n"),
         "entries: import res=%u", ent_xfer_result);
   ents  = NULL;
   count = 0;
   CHECK(save_items_entries_list(0, &ents, &count) == RETRO_SAVE_RESULT_DONE
         && count == 2 && ents && !strcmp(ents[1].title, "Import 1")
         && ents[1].num_files == 2,
         "entries: list count after import=%u", count);

   /* 7. Export entry 1 and verify byte-for-byte match. */
   ent_xfer_reset();
   CHECK(save_items_export(0, 1, "box", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING,
         "entries: export entry 1 did not start");
   run_until(ent_xfer_finished);
   CHECK(ent_xfer_calls == 1
         && ent_xfer_kind == SAVE_ITEMS_EXPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_DONE
         && ent_xfer_files == 2
         && ent_xfer_size[0] == imp_files[0].size
         && !memcmp(ent_xfer_data[0], imp_files[0].data, imp_files[0].size)
         && ent_xfer_size[1] == imp_files[1].size
         && !memcmp(ent_xfer_data[1], imp_files[1].data, imp_files[1].size),
         "entries: re-exported entry 1 mismatch");

   /* 8. Start export, step once (leave in flight), close -> FAILED + transfer_end 0 before unload. */
   log_mark = strlen(core_log());
   ent_xfer_reset();
   CHECK(save_items_export(0, 0, "box", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING,
         "entries: export before unload did not start");
   iterate_once();
   CHECK(ent_xfer_calls == 0 && save_items_state_get_ptr()->transfer != NULL,
         "entries: transfer did not stay in flight after one step");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   CHECK(closed(), "entries: content did not close");
   CHECK(ent_xfer_calls == 1
         && ent_xfer_kind == SAVE_ITEMS_EXPORT
         && ent_xfer_result == RETRO_SAVE_RESULT_FAILED,
         "entries: unload abort calls=%u res=%u",
         ent_xfer_calls, ent_xfer_result);
   log  = core_log() + log_mark;
   tend = strstr(log, "transfer_end 0\n");
   unld = strstr(log, "unload\n");
   CHECK(tend && unld && tend < unld,
         "entries: transfer_end 0 before unload:\n%s", log);

   ent_xfer_reset();
   for (i = 0; i < 2; i++)
   {
      free(imp_files[i].name);
      free(imp_files[i].data);
   }
   free(want0);
   free(want1);
   filestream_delete(bin);
   filestream_delete(srm);
   if (save_backups_dir(bak, sizeof(bak), srm))
      folder_clear(bak);
   printf("[%s] entries\n", failures == before ? "ok" : "FAIL");
}

static unsigned scope_calls, scope_outcome, scope_callback_run;
static bool scope_reenter;
static char scope_value[16];

static void scope_callback(const char *id, const char *value, unsigned outcome)
{
   CHECK(!strcmp(id, "card"), "scope: callback ID %s", id);
   CHECK(!runloop_state_get_ptr()->in_core_frame, "scope: callback inside core");
   scope_calls++;
   scope_callback_run = core_runs();
   scope_outcome      = outcome;
   strlcpy(scope_value, value, sizeof(scope_value));
   if (scope_reenter)
   {
      scope_reenter = false;
      CHECK(outcome == SAVE_ITEMS_SCOPE_SWITCHED,
            "scope: removal with copy returned %u", outcome);
      CHECK(runloop_save_items_scope_set(SAVE_ITEMS_SCOPE_REMOVED, "game",
               true, scope_callback) == RETRO_SAVE_RESULT_PENDING,
            "scope: callback could not start switch-back");
      CHECK(!strcmp(id, "card") && !strcmp(value, "none"),
            "scope: callback strings invalidated by re-entry");
   }
}

static void scope_tick(unsigned count)
{
   while (count--)
      iterate_once();
}

static bool scope_switched_back(void)
{
   return scope_calls >= 3;
}

static bool scope_finished(void)
{
   return !save_items_scope_busy();
}

#ifdef HAVE_NETWORKING
static bool scope_netplay_lookup_dispatched(void)
{
   runloop_state_t *rl = runloop_state_get_ptr();
   return rl->content_switching || rl->content_closing || queue_empty();
}
#endif

#if defined(HAVE_NETWORKING) && defined(HAVE_MENU)
static int scope_netplay_menu_action(enum msg_hash_enums label, unsigned type)
{
   menu_file_list_cbs_t cbs;
   memset(&cbs, 0, sizeof(cbs));
   cbs.enum_idx = label;
   if (menu_cbs_init_bind_ok(&cbs, "", "", 0, type, 0, "", 0) != 0
         || !cbs.action_ok)
   {
      CHECK(false, "scope: netplay menu action %u did not bind", (unsigned)label);
      return 0;
   }
   return cbs.action_ok("", "", type, 0, 0);
}

static void scope_netplay_menu_refused(void)
{
   static struct retro_netpacket_callback packets;
   static struct netplay_room room;
   settings_t *settings = config_get_ptr();
   net_driver_state_t *net = networking_state_get_ptr();
   struct retro_netpacket_callback *old_packets = net->core_netpacket_interface;
   struct netplay_room *old_rooms = net->room_list;
   int old_room_count = net->room_count;
   char server[sizeof(settings->paths.netplay_server)];
   strlcpy(server, settings->paths.netplay_server, sizeof(server));
   strlcpy(settings->paths.netplay_server, "127.0.0.1|9", sizeof(server));
   CHECK(scope_netplay_menu_action(MENU_ENUM_LABEL_NETPLAY_ENABLE_CLIENT, 0) < 0,
         "scope: menu client admitted a reload");
   strlcpy(room.address, "127.0.0.1", sizeof(room.address));
   room.port = 9;
   net->room_list = &room;
   net->room_count = 1;
   CHECK(scope_netplay_menu_action(MENU_ENUM_LABEL_CONNECT_NETPLAY_ROOM,
         MENU_SETTINGS_NETPLAY_ROOMS_START) < 0,
         "scope: lobby admitted content lookup");
   net->core_netpacket_interface = &packets;
   CHECK(scope_netplay_menu_action(MENU_ENUM_LABEL_NETPLAY_ENABLE_CLIENT, 0) < 0,
         "scope: menu client admitted an in-place join");
   CHECK(scope_netplay_menu_action(MENU_ENUM_LABEL_CONNECT_NETPLAY_ROOM,
         MENU_SETTINGS_NETPLAY_ROOMS_START) < 0,
         "scope: lobby admitted an in-place join");
   net->room_list = old_rooms;
   net->room_count = old_room_count;
   net->core_netpacket_interface = old_packets;
   strlcpy(settings->paths.netplay_server, server, sizeof(server));
}
#endif

static void lane_scope(void)
{
   static char bin[PATH_MAX_LENGTH], original_card[PATH_MAX_LENGTH];
   static const unsigned char copied[CARD_SIZE] = { 0x63 };
   save_items_state_t *state = save_items_state_get_ptr();
   runloop_state_t *rl = runloop_state_get_ptr();
   unsigned before = failures;
   unsigned card_item, frame, calls, mode_kind;
   unsigned num_others = 99;
   unsigned interval = config_get_ptr()->uints.autosave_interval;
   const struct retro_save_entry *entries;
   unsigned count;
   size_t opt_idx;
   save_items_file_t file = { 0 };
   save_items_scope_target_t targets[4];
   char label[64];
#ifdef HAVE_MENU
   bool menu_pause = config_get_ptr()->bools.menu_pause_libretro;
   unsigned menu_rate = config_get_ptr()->uints.menu_frame_rate;
   const unsigned switch_back_frames = 1;
#else
   /* Without the option display callback, each value is read in retro_run. */
   const unsigned switch_back_frames = 3;
#endif
#ifdef HAVE_RUNAHEAD
   settings_t *settings = config_get_ptr();
   bool ahead = settings->bools.run_ahead_enabled;
   unsigned ahead_frames = settings->uints.run_ahead_frames;
#endif

   config_get_ptr()->uints.autosave_interval = 0;
   mode_start("scope", bin);
   card_item = save_items_find_id("card");
   CHECK(card_item == 2, "scope: card not registered");
   if (card_item != 2)
      goto close;
   strlcpy(original_card, state->current->items[card_item].path,
         sizeof(original_card));
   CHECK(save_items_scope_targets(card_item, rl->core_options, targets, 4) == 4,
         "scope: targets missing");
   runloop_save_items_scope_label(&targets[0], label, sizeof(label));
   CHECK(!strcmp(label, "Per Content"), "scope: content label %s", label);
   runloop_save_items_scope_label(&targets[3], label, sizeof(label));
   CHECK(!strcmp(label, "odd"), "scope: fallback label %s", label);
   targets[0].key_scheme = "serial";
   runloop_save_items_scope_label(&targets[0], label, sizeof(label));
   CHECK(!strcmp(label, "Per Content (Serial)"), "scope: keyed label %s", label);
   CHECK(runloop_save_items_scope_set(card_item, "game", false, scope_callback)
         == RETRO_SAVE_RESULT_DONE && !scope_calls, "scope: current value");
   CHECK(runloop_save_items_scope_set(card_item, "invalid", false, scope_callback)
         == RETRO_SAVE_RESULT_UNSUPPORTED && !scope_calls, "scope: invalid value");
#ifdef HAVE_NETWORKING
   netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
   CHECK(runloop_save_items_scope_set(card_item, "shared", false, scope_callback)
         == RETRO_SAVE_RESULT_REFUSED && !scope_calls, "scope: netplay admission");
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
#endif
   runloop_save_load_hold_only(SAVE_LOAD_HOLD_USE_JOB);
   CHECK(runloop_save_items_scope_set(card_item, "shared", false, scope_callback)
         == RETRO_SAVE_RESULT_REFUSED && !scope_calls, "scope: held admission");
   runloop_save_load_release(SAVE_LOAD_HOLD_USE_JOB);
   CHECK(save_items_entries_list(0, &entries, &count) == RETRO_SAVE_RESULT_DONE
         && count == 1, "scope: entry listing");
   CHECK(save_items_export(0, 0, "box", NULL) == RETRO_SAVE_RESULT_PENDING,
         "scope: export did not start");
   CHECK(state->transfer && runloop_save_items_scope_set(card_item, "shared",
         false, scope_callback) == RETRO_SAVE_RESULT_REFUSED,
         "scope: switch overlapped export");
   save_items_transfer_abort();
   file.name = "entry";
   CHECK(save_items_import(0, "box", "Name", &file, 1, NULL)
         == RETRO_SAVE_RESULT_PENDING, "scope: import did not start");
   CHECK(state->transfer && runloop_save_items_scope_set(card_item, "shared",
         false, scope_callback) == RETRO_SAVE_RESULT_REFUSED,
         "scope: switch overlapped import");
   save_items_transfer_abort();

   frame = core_runs();
   log_mark = strlen(core_log());
   core_scope_behavior(8);
#ifdef HAVE_RUNAHEAD
   settings->bools.run_ahead_enabled = true;
   settings->uints.run_ahead_frames = 2;
#endif
   CHECK(runloop_save_items_scope_change(card_item, RETRO_SAVE_SCOPE_SHARED,
         NULL, true, NULL, 0, &num_others, scope_callback)
         == RETRO_SAVE_RESULT_PENDING && !num_others && !scope_calls,
         "scope: shared switch admission");
#ifdef HAVE_NETWORKING
   {
      bool host = netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_SERVER, NULL);
      bool client = netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL);
      CHECK(!host && !client
            && !netplay_driver_ctl(RARCH_NETPLAY_CTL_IS_ENABLED, NULL),
            "scope: netplay enabled during switch (host=%d client=%d)", host, client);
      if (host || client)
         netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
      else
         CHECK(!command_event(CMD_EVENT_NETPLAY_ENABLE_HOST, NULL),
               "scope: host command admitted during switch");
   }
#endif
   CHECK(save_items_export(0, 0, "box", NULL) == RETRO_SAVE_RESULT_REFUSED
         && save_items_import(0, "box", "Name", &file, 1, NULL)
         == RETRO_SAVE_RESULT_REFUSED, "scope: transfers overlapped switch");
   iterate_once();
   CHECK(core_runs() == frame + 1 && !scope_calls && save_items_scope_busy(),
         "scope: register in one retained frame before callback");
   runloop_save_load_hold_only(SAVE_LOAD_HOLD_USE_JOB);
   scope_tick(2);
   CHECK(core_runs() == frame + 1 && !scope_calls, "scope: filled during hold");
   runloop_save_load_release(SAVE_LOAD_HOLD_USE_JOB);
   run_until_ms(scope_finished, 10000);
   CHECK(scope_calls == 1 && scope_callback_run == frame + 1
         && scope_outcome == SAVE_ITEMS_SCOPE_COPIED,
         "scope: copy at boundary: calls=%u run=%u outcome=%u",
         scope_calls, scope_callback_run, scope_outcome);
   CHECK(strstr(core_log() + log_mark, "loaded 2 99\n")
         && strstr(core_log() + log_mark, "scope frame 99\n"),
         "scope: copied bytes missing in loaded or first retained frame:\n%s",
         core_log() + log_mark);
#ifdef HAVE_RUNAHEAD
   settings->bools.run_ahead_enabled = ahead;
   settings->uints.run_ahead_frames = ahead_frames;
#endif
   if (scope_calls != 1)
      goto close;
   CHECK(!path_is_valid(state->current->items[card_item].path),
         "scope: the fill published a save");
   save_files_wait(state->current->items[card_item].path, copied, sizeof(copied));
   CHECK(file_holds(original_card, copied, sizeof(copied))
         && file_holds(state->current->items[card_item].path, copied, sizeof(copied)),
         "scope: manual save with autosave off lost old or copied bytes");

   core_scope_behavior(4);
   scope_reenter = true;
#ifdef HAVE_MENU
   retroarch_menu_running_finished(false);
   config_get_ptr()->bools.menu_pause_libretro = true;
   command_event(CMD_EVENT_MENU_TOGGLE, NULL);
#else
   command_event(CMD_EVENT_PAUSE, NULL);
#endif
   frame = core_runs();
   CHECK(runloop_save_items_scope_set(card_item, "none", true, scope_callback)
         == RETRO_SAVE_RESULT_PENDING && scope_calls == 1,
         "scope: synchronous SET called done");
   scope_tick(65);
   CHECK(scope_calls == 1 && core_runs() == frame, "scope: paused completion");
#ifdef HAVE_MENU
   retroarch_menu_running_finished(false);
   config_get_ptr()->bools.menu_pause_libretro = menu_pause;
#else
   command_event(CMD_EVENT_UNPAUSE, NULL);
#endif
   run_until(scope_switched_back);
   CHECK(scope_calls == 3 && !strcmp(scope_value, "game")
         && scope_outcome == SAVE_ITEMS_SCOPE_NOT_COPIED
         && core_runs() == frame + switch_back_frames
         && !save_items_scope_removed(NULL) && save_items_find_id("card") == card_item,
         "scope: removal/switch-back: calls=%u value=%s frames=%u",
         scope_calls, scope_value, core_runs() - frame);
   scope_reenter = false;
#ifdef HAVE_MENU
   calls = scope_calls;
   config_get_ptr()->bools.menu_pause_libretro = false;
   config_get_ptr()->uints.menu_frame_rate = MENU_FRAME_RATE_CONTENT;
   command_event(CMD_EVENT_MENU_TOGGLE, NULL);
   core_scope_behavior(0);
   CHECK(runloop_save_items_scope_set(card_item, "odd", false, scope_callback)
         == RETRO_SAVE_RESULT_PENDING, "scope: live menu admission");
   scope_tick(8);
   CHECK(scope_calls == calls + 1 && scope_outcome == SAVE_ITEMS_SCOPE_SWITCHED
         && !strcmp(scope_value, "odd"),
         "scope: unmapped switch in live menu: calls=%u value=%s runs=%u",
         scope_calls, scope_value, core_runs() - frame);
   retroarch_menu_running_finished(false);
   config_get_ptr()->bools.menu_pause_libretro = menu_pause;
   config_get_ptr()->uints.menu_frame_rate = menu_rate;
   if (scope_calls != calls + 1)
      goto close;
#endif

   for (mode_kind = 1; mode_kind <= 2; mode_kind++)
   {
      const char *value = mode_kind == 1 ? "shared" : "odd";
      calls = scope_calls;
      frame = core_runs();
      core_scope_behavior(mode_kind);
      CHECK(runloop_save_items_scope_set(card_item, value, false, scope_callback)
            == RETRO_SAVE_RESULT_PENDING, "scope: timeout admission %u", mode_kind);
      scope_tick(SAVE_ITEMS_SCOPE_FRAMES);
      CHECK(scope_calls == calls && core_runs() == frame + SAVE_ITEMS_SCOPE_FRAMES,
            "scope: early timeout %u", mode_kind);
      iterate_once();
      CHECK(scope_calls == calls + 1 && scope_outcome == (mode_kind == 1
               ? SAVE_ITEMS_SCOPE_REFUSED : SAVE_ITEMS_SCOPE_NOT_APPLIED)
            && core_option_manager_get_idx(rl->core_options, "save_core_card", &opt_idx)
            && !strcmp(core_option_manager_get_val(rl->core_options, opt_idx), value),
            "scope: timeout %u: outcome=%u", mode_kind, scope_outcome);
   }

   calls = scope_calls;
   core_scope_behavior(3);
   CHECK(runloop_save_items_scope_set(card_item, "none", false, scope_callback)
         == RETRO_SAVE_RESULT_PENDING, "scope: refused SET admission");
   scope_tick(2);
   CHECK(scope_calls == calls + 1 && scope_outcome == SAVE_ITEMS_SCOPE_REFUSED
         && !save_items_scope_removed(NULL), "scope: refused SET remembered card");
   CHECK(core_options_create_override(true), "scope: per-game override");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   mode_start("scope", bin);
   CHECK(core_option_manager_get_idx(rl->core_options, "save_core_card", &opt_idx)
         && !strcmp(core_option_manager_get_val(rl->core_options, opt_idx), "none")
         && save_items_find_id("card") == SAVE_ITEMS_NONE
         && !save_items_scope_removed(NULL), "scope: override reload/initial absence");
   CHECK(core_options_remove_override(true), "scope: remove per-game override");
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   mode_start("scope", bin);
   card_item = save_items_find_id("card");
   CHECK(card_item != SAVE_ITEMS_NONE, "scope: card absent after removing override");
   if (card_item != SAVE_ITEMS_NONE)
   {
      static char final_card[PATH_MAX_LENGTH];
      unsigned char image[CARD_SIZE];
      calls = scope_calls;
      frame = core_runs();
      memset(image, 0x65, sizeof(image));
      lane_file(final_card, "scope-chain-5", "card");
      save_plant(final_card, image, sizeof(image));
      core_scope_behavior(5);
      CHECK(runloop_save_items_scope_set(card_item, "shared", false, scope_callback)
            == RETRO_SAVE_RESULT_PENDING, "scope: fill chain admission");
      iterate_once();
      CHECK(!event_save_items_fill_pending() || scope_calls == calls,
            "scope: completed before processing the fill chain");
      iterate_once();
      CHECK(event_save_items_fill_pending() && scope_calls == calls
            && core_runs() == frame + 1,
            "scope: resumed before bounded fill chain settled (calls=%u runs=%u)",
            scope_calls - calls, core_runs() - frame);
      iterate_once();
      CHECK(!event_save_items_fill_pending() && scope_calls == calls + 1
            && scope_outcome == SAVE_ITEMS_SCOPE_SWITCHED && core_runs() == frame + 2
            && !memcmp(core_card(), image, sizeof(image)),
            "scope: final registration did not fill before resuming");
      filestream_delete(final_card);

      calls = scope_calls;
#ifdef HAVE_NETWORKING
      CHECK(task_push_netplay_content_reload("127.0.0.1|9"),
            "scope: netplay lookup did not queue before switch");
#endif
      core_scope_behavior(2);
      CHECK(runloop_save_items_scope_set(card_item, "game", false, scope_callback)
            == RETRO_SAVE_RESULT_PENDING, "scope: unload admission");
#ifdef HAVE_NETWORKING
      CHECK(!init_netplay_deferred("127.0.0.1", 9, ""),
            "scope: deferred endpoint accepted with netplay disabled");
      init_netplay_deferred(NULL, 0, NULL);
      CHECK(!command_event(CMD_EVENT_NETPLAY_INIT_DIRECT_DEFERRED,
               (void*)"127.0.0.1|9")
            && !(networking_state_get_ptr()->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED),
            "scope: deferred startup changed client state during switch");
      init_netplay_deferred(NULL, 0, NULL);
#ifdef HAVE_MENU
      scope_netplay_menu_refused();
      init_netplay_deferred(NULL, 0, NULL);
#endif
      command_event(CMD_EVENT_PAUSE, NULL);
      run_until_ms(scope_netplay_lookup_dispatched, 2000);
      CHECK(queue_empty() && !rl->content_switching && !rl->content_closing
            && save_items_scope_busy() && scope_calls == calls
            && !(networking_state_get_ptr()->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED)
            && !netplay_driver_ctl(RARCH_NETPLAY_CTL_IS_ENABLED, NULL),
            "scope: delayed netplay lookup did not retire cleanly");
      CHECK(!task_push_netplay_content_reload("127.0.0.1|9"),
            "scope: admitted netplay reload during switch");
      command_event(CMD_EVENT_UNPAUSE, NULL);
#endif
      command_event(CMD_EVENT_UNLOAD_CORE, NULL);
      run_until(closed);
      CHECK(scope_calls == calls + 1 && scope_outcome == SAVE_ITEMS_SCOPE_NOT_APPLIED
            && !save_items_scope_busy(), "scope: unload pending request");
   }
close:
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   filestream_delete(bin);
   config_get_ptr()->uints.autosave_interval = interval;
   printf("[%s] scope\n", failures == before ? "ok" : "FAIL");
}

#ifdef HAVE_NETWORKING
static void lane_netplay_bad_endpoint(const char *hostname, unsigned port)
{
   static char bin[PATH_MAX_LENGTH];
   settings_t *settings = config_get_ptr();
   net_driver_state_t *net = networking_state_get_ptr();
   unsigned saved_port = settings->uints.netplay_port;
   unsigned before = failures;
   unsigned runs_before;

   mode_start("bad_endpoint", bin);
   CHECK(netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL)
         && init_netplay_deferred("127.0.0.1", 9, "sentinel"),
         "netplay endpoint: could not stage the existing client");
   settings->uints.netplay_port = port;
   log_mark = strlen(core_log());
   runs_before = core_runs();
   task_push_netplay_content_reload(hostname);
   run_until_ms(queue_empty, 2000);
   passes(2);
   CHECK(queue_empty() && content_running() && core_runs() > runs_before
         && string_is_equal(path_get(RARCH_PATH_CONTENT), bin)
         && !strstr(core_log() + log_mark, "unload\n"),
         "netplay endpoint: refused reload of '%s' closed content", hostname);
   CHECK(netplay_driver_ctl(RARCH_NETPLAY_CTL_IS_ENABLED, NULL)
         && (net->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED)
         && net->server_port_deferred == 9
         && !strcmp(net->server_address_deferred, "127.0.0.1")
         && !strcmp(net->server_session_deferred, "sentinel"),
         "netplay endpoint: refused reload of '%s' replaced the client", hostname);

   settings->uints.netplay_port = saved_port;
   init_netplay_deferred(NULL, 0, NULL);
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   filestream_delete(bin);
   printf("[%s] netplay endpoint: '%s'\n", failures == before ? "ok" : "FAIL",
         hostname);
}

#if defined(HAVE_CONFIGFILE) && defined(HAVE_DYNAMIC)
static void lane_netplay_override_port(const char *hostname, int global_port,
      unsigned override_port, unsigned port)
{
   static char bin[PATH_MAX_LENGTH];
   static char override[PATH_MAX_LENGTH];
   static char base[PATH_MAX_LENGTH], saved_path[PATH_MAX_LENGTH];
   char config[64];
   config_file_t *conf;
   settings_t *settings = config_get_ptr();
   net_driver_state_t *net = networking_state_get_ptr();
   runloop_state_t *rl = runloop_state_get_ptr();
   bool saved_minimal = settings->bools.config_save_minimal;
   unsigned restored_port = global_port < 0 ? 55435 : (unsigned)global_port;
   unsigned direct_port = strchr(hostname, '|') ? port : override_port;
   unsigned before = failures;

   mode_start("override_port", bin);
   strlcpy(saved_path, path_get(RARCH_PATH_CONFIG), sizeof(saved_path));
   lane_file(base, "netplay_base", "cfg");
   conf = config_file_new_from_path_to_string(saved_path);
   CHECK(conf, "netplay endpoint: could not read the base config");
   if (!conf)
      return;
   config_unset(conf, "netplay_ip_port");
   if (global_port < 0)
      config_set_string(conf, "config_save_minimal", "true");
   else
      config_set_uint(conf, "netplay_ip_port", (unsigned)global_port);
   CHECK(config_file_write(conf, base, true) && path_is_valid(base),
         "netplay endpoint: could not write the test base config");
   config_file_free(conf);
   path_set(RARCH_PATH_CONFIG, base);
   lane_file(override, "netplay_port", "cfg");
   snprintf(config, sizeof(config), "netplay_ip_port = \"%u\"\n", override_port);
   CHECK(filestream_write_file(override, config, strlen(config))
         && config_load_override_file(override)
         && (rl->flags & RUNLOOP_FLAG_OVERRIDES_ACTIVE)
         && settings->uints.netplay_port == override_port,
         "netplay endpoint: outgoing override was not applied");

   CHECK(netplay_driver_ctl(RARCH_NETPLAY_CTL_ENABLE_CLIENT, NULL)
         && command_event(CMD_EVENT_NETPLAY_INIT_DIRECT_DEFERRED, (void*)hostname)
            == (direct_port != 0),
         "netplay endpoint: direct join did not use the live override");
   CHECK((rl->flags & RUNLOOP_FLAG_OVERRIDES_ACTIVE) && content_running()
         && (direct_port ? (net->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED)
                              && net->server_port_deferred == direct_port
                         : !(net->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED)),
         "netplay endpoint: direct join staged the wrong fallback");
   init_netplay_deferred(NULL, 0, NULL);
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);

   log_mark = strlen(core_log());
   CHECK(task_push_netplay_content_reload(hostname),
         "netplay endpoint: could not queue reload for '%s'", hostname);
   /* Observe the staged endpoint before the runloop attempts a connection. */
   queue_drain();
   if (port)
   {
      CHECK(!(rl->flags & RUNLOOP_FLAG_OVERRIDES_ACTIVE)
            && settings->uints.netplay_port == restored_port,
            "netplay endpoint: reload did not restore the global port");
      CHECK((net->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED)
            && net->server_port_deferred == port,
            "netplay endpoint: '%s' expected deferred port %u, got %u (flags %u)",
            hostname, port, net->server_port_deferred, (unsigned)net->flags);
   }
   else
      CHECK((rl->flags & RUNLOOP_FLAG_OVERRIDES_ACTIVE) && content_running()
            && string_is_equal(path_get(RARCH_PATH_CONTENT), bin)
            && !strstr(core_log() + log_mark, "unload\n")
            && !(net->flags & NET_DRIVER_ST_FLAG_NETPLAY_CLIENT_DEFERRED),
            "netplay endpoint: reload unloaded content with a zero global port");

   init_netplay_deferred(NULL, 0, NULL);
   netplay_driver_ctl(RARCH_NETPLAY_CTL_DISABLE, NULL);
   if (port && !(rl->flags & RUNLOOP_FLAG_OVERRIDES_ACTIVE))
      run_until(content_running);
   path_set(RARCH_PATH_CONFIG, saved_path);
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until(closed);
   settings->bools.config_save_minimal = saved_minimal;
   settings->uints.netplay_port = 55435;
   filestream_delete(base);
   filestream_delete(override);
   filestream_delete(bin);
   printf("[%s] netplay override port: '%s' (global %d, override %u)\n",
         failures == before ? "ok" : "FAIL", hostname, global_port, override_port);
}
#endif
#endif

static bool foreign_ready(void)
{
   return !(runloop_state_get_ptr()->save_load_hold & SAVE_LOAD_HOLD_FOREIGN);
}

static void foreign_first_frame(const char *bin)
{
   retro_time_t end = cpu_features_get_time_usec() + 10000000;
   switch_begin(bin);
   lane_mark = log_mark;
   /* Don't harvest the registration's task on the frame it was queued. */
   while (!mode_ran() && cpu_features_get_time_usec() < end)
   {
      runloop_iterate();
      if (!mode_ran())
         task_queue_check();
   }
   CHECK(mode_ran(), "foreign host did not run");
}

static bool foreign_second_frame(void)
{
   return core_runs() >= 2;
}

static bool foreign_scope_finished(void)
{
   return !save_items_scope_busy();
}

static bool scope_sibling_loaded(void)
{
   return strstr(core_log() + log_mark, "loaded 2 ") != NULL;
}

static void scope_sibling_copy(void)
{
   static char bin[PATH_MAX_LENGTH], blob[PATH_MAX_LENGTH];
   static char source[PATH_MAX_LENGTH];
   const save_items_state_t *state = save_items_state_get_ptr();
   unsigned card, sibling, registration, calls;

   lane_file(bin, "scope-callback", "bin");
   CHECK(filestream_write_file(bin, "mode:scope", 10),
         "scope sibling: could not plant content");
   switch_to(bin);
   card = save_items_find_id("card");
   CHECK(card != SAVE_ITEMS_NONE, "scope sibling: missing outgoing card");
   if (card == SAVE_ITEMS_NONE)
      return;
   strlcpy(source, state->current->items[card].path, sizeof(source));
   calls = scope_calls;
   log_mark = strlen(core_log());
   core_scope_behavior(9);
   CHECK(runloop_save_items_scope_set(card, "shared", true, scope_callback)
         == RETRO_SAVE_RESULT_PENDING, "scope sibling: copy not admitted");
   iterate_once();
   registration = state->registrations;
   sibling = save_items_find_id("scope-sibling");
   CHECK(sibling != SAVE_ITEMS_NONE, "scope sibling: blob was not registered");
   if (sibling != SAVE_ITEMS_NONE)
   {
      strlcpy(blob, state->current->items[sibling].path, sizeof(blob));
      CHECK(filestream_write_file(blob, "S", 1),
            "scope sibling: could not plant the blob");
   }
   run_until_ms(scope_sibling_loaded, 10000);
   CHECK(scope_sibling_loaded() && state->registrations == registration
         && strstr(core_log() + log_mark, "scope sibling changed option")
         && strstr(core_log() + log_mark, "loaded 2 0\n")
         && !core_card()[0] && scope_calls == calls,
         "scope sibling: expected no scatter (registration %u -> %u, calls %u -> %u):\n%s",
         registration, state->registrations, calls, scope_calls, core_log() + log_mark);
   run_until_ms(scope_finished, 10000);
   CHECK(scope_calls == calls + 1 && scope_outcome == SAVE_ITEMS_SCOPE_NOT_COPIED,
         "scope sibling: cancellation after move did not finish");
   switch_to(idle_bin);
   filestream_delete(source);
   filestream_delete(blob);
   filestream_delete(bin);
}

static void foreign_scope_copy(bool unload, bool after_fill)
{
   static char bin[PATH_MAX_LENGTH];
   static char source[PATH_MAX_LENGTH], dest[PATH_MAX_LENGTH];
   static const unsigned char expected[CARD_SIZE] = { 0x63 };
   unsigned calls, frame, card;
   const save_items_state_t *state = save_items_state_get_ptr();

   lane_file(bin, after_fill ? "scope-filled-close"
         : unload ? "scope-lookup-close" : "scope-lookup", "bin");
   filestream_write_file(bin, "mode:scope", 10);
   switch_to(bin);
   card = save_items_find_id("card");
   if (card == SAVE_ITEMS_NONE
         || state->current->items[card].item.scope != RETRO_SAVE_SCOPE_CONTENT)
   {
      CHECK(runloop_save_items_scope_set(card, "game", false, scope_callback)
            == RETRO_SAVE_RESULT_PENDING, "scope foreign: could not select game");
      run_until_ms(foreign_scope_finished, 10000);
      card = save_items_find_id("card");
   }
   CHECK(card != SAVE_ITEMS_NONE, "scope foreign: no outgoing card");
   if (card == SAVE_ITEMS_NONE)
      return;
   strlcpy(source, state->current->items[card].path, sizeof(source));
   frame = core_runs();
   calls = scope_calls;
   log_mark = strlen(core_log());
   core_scope_behavior(after_fill ? 10 : 7);
   CHECK(runloop_save_items_scope_set(card, "shared", true, scope_callback)
         == RETRO_SAVE_RESULT_PENDING, "scope foreign: copy not admitted");
   runloop_iterate();
   if (after_fill)
   {
      unsigned tick;
      for (tick = 0; tick < 2000 && foreign_ready() && save_items_scope_busy(); tick++)
      {
         task_queue_check();
         runloop_iterate();
         if (foreign_ready())
            retro_sleep(1);
      }
      CHECK(!foreign_ready() && scope_calls == calls && core_runs() == frame + 1
            && core_card()[0] == expected[0]
            && strstr(core_log() + log_mark, "loaded 2 99\n"),
            "scope foreign: loaded() did not carry the copied card into a hold");
   }
   else
   {
      CHECK(!foreign_ready() && scope_calls == calls && core_runs() == frame + 1,
            "scope foreign: sibling lookup did not hold the copy");
      runloop_iterate();
      CHECK(!core_card()[0] && !strstr(core_log() + log_mark, "loaded 2 ")
            && scope_calls == calls, "scope foreign: copy filled during lookup");
   }
   card = save_items_find_id("card");
   if (card != SAVE_ITEMS_NONE)
      strlcpy(dest, state->current->items[card].path, sizeof(dest));
   if (unload)
   {
      command_event(CMD_EVENT_UNLOAD_CORE, NULL);
      run_until_ms(closed, 10000);
      queue_drain();
      CHECK(scope_calls == calls + 1 && !save_items_scope_busy()
            && scope_outcome == (after_fill ? SAVE_ITEMS_SCOPE_COPIED
                  : SAVE_ITEMS_SCOPE_NOT_COPIED),
            "scope foreign: unload while held reported outcome %u (filled=%u)",
            scope_outcome, (unsigned)after_fill);
      CHECK(file_holds(source, expected, sizeof(expected))
            && (after_fill ? file_holds(dest, expected, sizeof(expected))
                  : !path_is_valid(dest)),
            "scope foreign: held unload persisted the wrong card bytes");
      filestream_delete(source);
      filestream_delete(dest);
      filestream_delete(bin);
      return;
   }
   run_until_ms(foreign_scope_finished, 10000);
   card = save_items_find_id("card");
   CHECK(card != SAVE_ITEMS_NONE && scope_calls == calls + 1
         && scope_outcome == SAVE_ITEMS_SCOPE_COPIED
         && scope_callback_run == frame + 1
         && strstr(core_log() + log_mark, "loaded 2 99\n")
         && strstr(core_log() + log_mark, "loaded 3 "),
         "scope foreign: fill did not follow sibling lookup");
   if (card != SAVE_ITEMS_NONE)
   {
      core_scope_behavior(0);
      CHECK(runloop_save_items_scope_set(card, "game", false, scope_callback)
            == RETRO_SAVE_RESULT_PENDING, "scope foreign: could not restore game");
      run_until_ms(foreign_scope_finished, 10000);
   }
   switch_to(idle_bin);
   CHECK(file_holds(source, expected, sizeof(expected))
         && file_holds(dest, expected, sizeof(expected)),
         "scope foreign: unload with autosave off lost one of the cards");
   filestream_delete(source);
   filestream_delete(dest);
   filestream_delete(bin);
}

static void lane_foreign(void)
{
   static const char *const reserved[] = {
      "backups", "records", "system", "cloud-sync"
   };
   static const char *const modes[] = {
      "foreign_late", "foreign_swap", "foreign_dupe", "foreign_stale",
      "foreign_close"
   };
   static char gb[PATH_MAX_LENGTH], old[PATH_MAX_LENGTH];
   static char key[PATH_MAX_LENGTH + 5], stale_key[PATH_MAX_LENGTH + 5];
   static char gearboy[PATH_MAX_LENGTH], save[PATH_MAX_LENGTH];
   static char canonical[PATH_MAX_LENGTH], path[PATH_MAX_LENGTH];
   static char rec_path[PATH_MAX_LENGTH], late[PATH_MAX_LENGTH];
   static char bin[PATH_MAX_LENGTH], host[PATH_MAX_LENGTH];
   static const uint8_t rom[512] = { 0x31, 0xfe, 0xff, 0xc3, 0x50, 1 };
   uint8_t original[32], edited[32];
   int64_t host_size = 0;
   void *host_bytes = NULL;
   unsigned i, before = failures;
   const char *loaded, *second_frame;
   const save_items_set_t *set;
   struct save_record rec;

   lane_file(gb, "Poke", "gb");
   lane_file(canonical, "Poke", "srm");
   lane_file(old, "OldCart", "gb");
   snprintf(key, sizeof(key), "path:%s", gb);
   snprintf(stale_key, sizeof(stale_key), "path:%s", old);
   core_foreign(key, stale_key);
   fill_pathname_join(gearboy, dir, "Gearboy", sizeof(gearboy));
   path_mkdir(gearboy);
   fill_pathname_join(save, gearboy, "Poke.srm", sizeof(save));
   memset(original, 7, 16);
   for (i = 16; i < sizeof(original); i++)
      original[i] = (uint8_t)(0x80 + i);
   memcpy(edited, original, sizeof(edited));
   CHECK(filestream_write_file(gb, rom, sizeof(rom))
         && filestream_write_file(save, original, sizeof(original)),
         "foreign: could not plant cartridge and save");
   for (i = 0; i < ARRAY_SIZE(reserved); i++)
   {
      fill_pathname_join(path, dir, reserved[i], sizeof(path));
      path_mkdir(path);
      fill_pathname_join(path, path, "Poke.srm", sizeof(path));
      CHECK(filestream_write_file(path, "decoy", 5),
            "foreign: could not plant %s", path);
   }
   memset(&rec, 0, sizeof(rec));
   rec.save         = save;
   rec.system       = (char*)"Game Boy";
   rec.content_path = gb;
   rec.core_name    = (char*)"Gearboy";
   rec.core_version = (char*)"1";
   rec.content_size = sizeof(rom);
   rec.type_size    = -1;
   rec.type_cut_size = -1;
   rec.has_crc      = true;
   rec.crc          = encoding_crc32(0, rom, sizeof(rom));
   CHECK(save_backups_record_path(rec_path, sizeof(rec_path), save)
         && save_backups_record_write(rec_path, &rec, NULL, true),
         "foreign: could not plant Gearboy record");

   lane_file(late, "foreign_late", "bin");
   CHECK(filestream_write_file(late, "mode:foreign_late", 17),
         "foreign: could not plant late host");
   config_get_ptr()->bools.run_ahead_enabled = true;
   config_get_ptr()->uints.run_ahead_frames = 1;
   config_get_ptr()->bools.run_ahead_secondary_instance = false;
   foreign_first_frame(late);
   CHECK(runloop_state_get_ptr()->save_load_hold == SAVE_LOAD_HOLD_FOREIGN,
         "foreign: frame-one registration did not hold the host");
   CHECK(core_runs() == 1 && !strstr(core_log() + lane_mark, "tpak_bytes "),
         "foreign: run-ahead ran a second frame before loaded()");
   runloop_iterate();
   CHECK(core_runs() == 1, "foreign: core ran while lookup was held");
   i = core_unserializes();
   run_until_ms(foreign_ready, 10000);
   run_until_ms(foreign_second_frame, 10000);
   loaded = strstr(core_log() + lane_mark, "loaded 3 112\n");
   second_frame = strstr(core_log() + lane_mark, "tpak_bytes 112\n");
   CHECK(loaded && second_frame && loaded < second_frame
         && core_unserializes() > i,
         "foreign: cartridge wasn't filled before the next frame");
   config_get_ptr()->bools.run_ahead_enabled = false;
   switch_to(idle_bin);
   edited[0] = 0x33;
   CHECK(file_holds(save, edited, sizeof(edited)) && !path_is_valid(canonical),
         "foreign: close did not edit Gearboy's save in place with its tail");
   CHECK(save_backups_dir(path, sizeof(path), save)
         && copies_holding(path, save, SAVE_BACKUP_CORE_CHANGED,
               original, sizeof(original)) == 1
         && copies_in(path, save, SAVE_BACKUP_OTHER_CONTENT) == 0,
         "foreign: close did not keep the original as CORE_CHANGED only");
   if (save_backups_record_read(rec_path, &rec))
   {
      CHECK(rec.system && !strcmp(rec.system, "Game Boy")
            && rec.has_crc && rec.crc == encoding_crc32(0, rom, sizeof(rom)),
            "foreign: host write lost the Game Boy identity");
      save_backups_record_free(&rec);
   }
   else
      CHECK(false, "foreign: Gearboy record missing after close");

   mode_start("foreign_swap", bin);
   run_until_ms(foreign_ready, 10000);
   run_until_ms(foreign_second_frame, 10000);
   set = save_items_state_get_ptr()->current;
   loaded = strstr(core_log() + lane_mark, "loaded 3 156\n");
   CHECK(loaded && !strstr(loaded + 1, "loaded 3 ")
         && strstr(loaded, "tpak_bytes 217\n") && set && set->num_items == 4
         && string_is_equal(set->items[3].item.id, "tpak2")
         && set->items[3].item.port == 2
         && save_files_path_equal(set->items[3].path, save),
         "foreign: port move did not carry the same live save without reloading");
   switch_to(idle_bin);
   edited[1] = 0x44;
   CHECK(file_holds(save, edited, sizeof(edited)),
         "foreign: port move lost edits or the tail");

   mode_start("foreign_dupe", bin);
   run_until_ms(foreign_ready, 10000);
   run_until_ms(mode_ran, 10000);
   CHECK(strstr(core_log() + lane_mark, "loaded 3 217\n")
         && strstr(core_log() + lane_mark, "tpak2 no path\n")
         && !strstr(core_log() + lane_mark, "loaded 4 "),
         "foreign: duplicate did not leave the second writer out");
   switch_to(idle_bin);

   CHECK(filestream_write_file(old, "old cartridge", 13),
         "foreign: could not plant the superseded cartridge");
   lane_file(path, "OldCart", "srm");
   CHECK(filestream_write_file(path, original, sizeof(original)),
         "foreign: could not plant the superseded save");
   lane_file(bin, "foreign_stale", "bin");
   CHECK(filestream_write_file(bin, "mode:foreign_stale", 18),
         "foreign: could not plant the replacement host");
   foreign_first_frame(bin);
   CHECK(core_runs() == 1 && !foreign_ready() && !queue_empty(),
         "foreign: replacement lookup did not hold the first frame");
   run_until_ms(foreign_second_frame, 10000);
   queue_drain();
   loaded = strstr(core_log() + lane_mark, "loaded 3 ");
   second_frame = strstr(core_log() + lane_mark, "tpak_bytes 217\n");
   CHECK(queue_empty() && foreign_ready() && loaded && second_frame
         && loaded < second_frame && !strncmp(loaded, "loaded 3 217\n", 13)
         && !strstr(loaded + 1, "loaded 3 "),
         "foreign: replacement did not fill exactly once before frame two");
   switch_to(idle_bin);
   CHECK(file_holds(path, original, sizeof(original)),
         "foreign: superseded registration wrote the old cartridge");
   filestream_delete(path);

   lane_file(host, "foreign_close", "srm");
   lane_file(bin, "foreign_close", "bin");
   CHECK(filestream_write_file(host, pattern, sizeof(pattern))
         && filestream_write_file(bin, "mode:foreign_close", 18),
         "foreign: could not plant legacy host RAM");
   foreign_first_frame(bin);
   CHECK(!foreign_ready() && !queue_empty() && core_wram()[1] == pattern[1],
         "foreign: close fixture did not load the host and start lookup");
   core_wram()[1] = 0x64;
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
   run_until_ms(closed, 10000);
   queue_drain();
   CHECK(closed() && queue_empty() && foreign_ready()
         && !strstr(core_log() + lane_mark, "loaded 3 "),
         "foreign: close delivered stale data or leaked the hold");
   CHECK(filestream_read_file(host, &host_bytes, &host_size) && host_size > 1
         && ((const uint8_t*)host_bytes)[1] == 0x64,
         "foreign: closing mid-lookup did not flush loaded host RAM");
   free(host_bytes);
   foreign_scope_copy(true, false);
   foreign_scope_copy(true, true);
   foreign_scope_copy(false, false);
   scope_sibling_copy();
   scope_calls = 0;
   core_foreign("", "");
   for (i = 0; i < ARRAY_SIZE(reserved); i++)
   {
      fill_pathname_join(path, dir, reserved[i], sizeof(path));
      fill_pathname_join(path, path, "Poke.srm", sizeof(path));
      filestream_delete(path);
      path_basedir(path);
      path_rmdir(path);
   }
   tree_clear(gearboy);
   filestream_delete(gb);
   filestream_delete(old);
   filestream_delete(canonical);
   for (i = 0; i < ARRAY_SIZE(modes); i++)
   {
      lane_file(path, modes[i], "bin");
      filestream_delete(path);
      lane_file(path, modes[i], "srm");
      filestream_delete(path);
   }
   printf("[%s] foreign\n", failures == before ? "ok" : "FAIL");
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
   tree_clear(p);
   fill_pathname_join(p, dir, SAVE_BACKUPS_RECOVERY_DIR, sizeof(p));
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
         || !(core_eep = (core_wram_t)dylib_proc(lib, "save_core_eep"))
         || !(core_late = (core_late_t)dylib_proc(lib,
               "save_core_late_register"))
         || !(core_unserializes = (core_count_t)dylib_proc(lib,
               "save_core_unserializes"))
         || !(core_again = (core_again_t)dylib_proc(lib,
               "save_core_register_again"))
         || !(core_busy = (core_busy_t)dylib_proc(lib, "save_core_set_busy"))
         || !(core_asks = (core_count_t)dylib_proc(lib, "save_core_asks"))
         || !(core_eep_ready = (core_count_t)dylib_proc(lib,
               "save_core_eep_ready"))
         || !(core_snap_arm = (core_again_t)dylib_proc(lib,
               "save_core_snap_arm"))
         || !(core_fps = (core_fps_t)dylib_proc(lib, "save_core_set_fps"))
         || !(core_state_pad = (core_busy_t)dylib_proc(lib,
               "save_core_set_state_pad"))
         || !(core_boot_type = (core_busy_t)dylib_proc(lib,
               "save_core_set_boot_type"))
         || !(core_version = (core_version_t)dylib_proc(lib,
               "save_core_set_version"))
         || !(core_cfile_mem = (core_wram_t)dylib_proc(lib,
               "save_core_cfile_mem"))
         || !(core_cfile_path = (core_log_t)dylib_proc(lib,
               "save_core_cfile_path"))
         || !(core_cfile_flushes = (core_count_t)dylib_proc(lib,
               "save_core_cfile_flushes"))
         || !(core_cfile_reloads = (core_count_t)dylib_proc(lib,
               "save_core_cfile_reloads"))
         || !(core_cfile_runs = (core_count_t)dylib_proc(lib,
               "save_core_cfile_runs"))
         || !(core_runs = (core_count_t)dylib_proc(lib,
               "save_core_runs"))
         || !(core_scope_behavior = (void (*)(unsigned))dylib_proc(lib,
               "save_core_scope_behavior"))
         || !(core_foreign = (core_foreign_t)dylib_proc(lib,
               "save_core_foreign"))
         || !(core_cfile_cfg = (core_cfile_cfg_t)dylib_proc(lib,
               "save_core_cfile_cfg")))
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
      save_plant(cards[i], card_bytes[i], CARD_SIZE);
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
   fprintf(f, "save_file_compression = \"0\"\n");
   fprintf(f, "autosave_interval = \"0\"\n");
   fprintf(f, "netplay_ip_port = \"55435\"\n");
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
   lane_frozen();
   lane_frozen_off();
   lane_snapflag();
   lane_snapleave();
   lane_layout();
   lane_quiet();
   lane_layout2();
   lane_typelost();
   lane_typelost_job();
   lane_typelost_off();
   lane_typelate();
   lane_typeretire();
   lane_snapshot();
   lane_cap();
   lane_sload();
   lane_steep();
   lane_steep_failed();
   lane_steep_rolled();
   lane_steep_reregister();
   lane_steep_ahead();
   lane_replay();
   lane_replay_seek();
   lane_roots();
#ifndef _WIN32
   lane_initname();
#endif
   lane_depart();
#ifdef HAVE_CLOUDSYNC
   lane_held();
#endif
   lane_record_once();
   lane_core_changed_copy();
   lane_other_content_copy();
   lane_record_off_bsv();
   lane_record_type_image();
   lane_type_relaunch_copy();
#ifndef _WIN32
   lane_record_crc_sources();
   lane_crc_patched_none();
   lane_crc_close_while_hashing();
#endif
#ifndef _WIN32
   lane_find_hold_main_loop();
#ifdef HAVE_THREADS
   lane_find_off_netplay_bsv_secondary();
#endif
   lane_find_fresh_card();
   lane_find_empty_file();
   lane_find_no_memory();
   lane_find_unload_while_held();
   lane_replaced_loose_rom();
   lane_moved_loose_rom();
#ifdef HAVE_CLOUDSYNC
   lane_find_after_cloud_sync();
#endif
   lane_find_item_legacy_present();
   lane_find_legacy_zero_stat();
   lane_find_sibling_core();
   lane_find_two_candidates();
   lane_find_size_only();
   lane_find_declined();
   lane_find_expected_appeared();
   lane_find_rtc_with_srm();
   lane_find_player_tag();
   lane_find_layouts();
   lane_cwd_relative_candidate();
   lane_find_reserved_content_dir();
   lane_find_item_names();
   lane_find_beside_content();
   lane_find_archive_form();
   lane_find_m3u_disc();
   lane_find_case_variant();
   lane_find_android_defaults();
   lane_find_common_location();
   lane_find_old_root();
   lane_find_uninstalled_sibling();
   lane_find_history_file();
   lane_find_backups_never_auto();
   lane_find_cut_name_not_offered();
   lane_find_netplay_subsystem_listed();
   lane_find_states_listed();
   lane_nosram_repeat();
   lane_unsaved_repeat();
   lane_fallback_return_offer();
   lane_fallback_offer_names_folder();
   lane_fallback_offer_same_file();
   lane_fallback_note_dropped();
   lane_fallback_blocks_match();
   lane_fallback_beside_content();
   lane_listing_after_load();
   lane_listing_refreshed();
#if defined(HAVE_THREADS) && defined(HAVE_NETWORKING)
   lane_listing_off_netplay();
#endif
   lane_listing_state_undo();
   lane_listing_sliced();
#endif
   lane_core_file_state();
   lane_core_file_r9_and_refusal();
   lane_core_file_replay();
   lane_entries();
   lane_foreign();
   lane_scope();
#ifdef HAVE_NETWORKING
   lane_netplay_bad_endpoint("|", 55435);
   lane_netplay_bad_endpoint("127.0.0.1", 0);
   lane_netplay_bad_endpoint("127.0.0.1", 65536);
#if defined(HAVE_CONFIGFILE) && defined(HAVE_DYNAMIC)
   lane_netplay_override_port("127.0.0.1", 55435, 55436, 55435);
   lane_netplay_override_port("127.0.0.1", 55435, 0, 55435);
   lane_netplay_override_port("127.0.0.1", 0, 55436, 0);
   lane_netplay_override_port("127.0.0.1", -1, 0, 55435);
   lane_netplay_override_port("127.0.0.1|55437", 0, 0, 55437);
#endif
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
