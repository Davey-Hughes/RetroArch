/* Copyright  (C) 2010-2026 The RetroArch team
 *
 * ---------------------------------------------------------------------------------------
 * The following license statement only applies to this file (save_state_io_test.c).
 * ---------------------------------------------------------------------------------------
 *
 * Permission is hereby granted, free of charge,
 * to any person obtaining a copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/* Regression oracle for tasks/task_save.c's file I/O.
 *
 * The unit under test is the shipping tasks/task_save.c translation
 * unit, compiled from the tree, driven through the real task queue
 * against a stub frontend.  The core, the settings and the clock are
 * the test's; everything on the I/O path - task_save_handler,
 * task_load_handler, the rastate writer and the rastate block walker,
 * intfstream, the VFS - is production code.
 *
 * Why these properties
 * --------------------
 * The save and load handlers used to transfer exactly one
 * SAVE_STATE_CHUNK per queue tick.  That made throughput a function
 * of the tick rate rather than of the device: SAVE_STATE_CHUNK *
 * 60Hz is about 6 MB/s no matter what the storage can do, so a 16 MB
 * state took 164 ticks - 2.7 seconds at 60Hz - while spending 99.6%
 * of each frame idle (one 100 KB write measures ~62us of a 16667us
 * frame on NVMe).  A tick is now bounded by a wall-clock budget and
 * transfers as many quanta as fit in it.
 *
 * A time budget is only an improvement if it cannot be worse than
 * the fixed count it replaced, so that is asserted directly rather
 * than argued: with a clock that consumes the whole budget on its
 * first observation, the handler must still transfer exactly one
 * quantum per tick and still produce a correct file.  That is the old
 * behaviour, reached through the new code, and it is what a device
 * slow enough to blow the budget on a single write will see.
 *
 * The rest are correctness properties the throughput work must not
 * be allowed to trade away, and three bugs the audit turned up:
 *
 *  - A truncated state file overread the buffer.  The block walker's
 *    loop bound was 'input < stop', so it could enter the body with
 *    one byte left and then read the block length out of input[4..7]
 *    - six bytes past the end.  ASan reports it for any state
 *    truncated to 9..15 bytes.  content_deserialize_state had the
 *    same shape one level up: it reads seven bytes for the magic and
 *    input[7] for the version with no length check at all.
 *    Savestates are shared, synced and recovered off failing media,
 *    and the load handler's own short-read path produces exactly this
 *    buffer, so this is a file-format parser being handed hostile
 *    input.
 *
 *  - A block's declared 32-bit length was never checked against the
 *    bytes actually remaining, and was then passed to core_unserialize
 *    as the size of the buffer at that offset.
 *
 *  - A failed core_serialize left state->data NULL and state->size 0,
 *    at which point every test in the handler read as success
 *    (remaining == 0 == written, written == size) and the task
 *    reported a COMPLETED save.  The file had already been opened and
 *    truncated, so the slot was left holding zero bytes and the user
 *    was told the save succeeded.
 *
 *  - A failed open was a bare return: not errored, not finished.  The
 *    queue re-entered the task on the next tick and it retried the
 *    open forever.  Save tasks are TASK_TYPE_BLOCKING, so that one
 *    task wedged every other blocking task for the rest of the
 *    session.
 *
 * What this test does NOT assert
 * ------------------------------
 * Little about compressed (rzip) states: HAVE_COMPRESSION is off for
 * the default binary, so the uncompressed intfstream path is the one
 * under test.  The RZIP=1 build turns it on, runs every lane through
 * rzip with compression off, and adds the one that needs it (13).
 * Nothing about cheevos or replay blocks, which are compiled out.
 *
 * The clock
 * ---------
 * cpu_features_get_time_usec() is provided here rather than linked
 * from features_cpu.c, and advances a fixed step per observation.
 * That is what makes the budget assertable: step 0 means the budget
 * never expires (one tick for the whole transfer), step >=
 * SAVE_STATE_TICK_BUDGET_US means it expires on first observation
 * (one quantum per tick).  Both are exact, and neither depends on how
 * many times anything else reads the clock, because extra reads can
 * only advance it further.
 *
 * The two lanes
 * -------------
 * The threaded queue is a lane of this binary rather than a separate
 * one.  The pacing protocol is identical with and without
 * HAVE_THREADS - the locks only serialise it - so every tick-count
 * assertion belongs to the default lane, which initialises the queue
 * unthreaded and is therefore exactly reproducible.  What the "conc"
 * lane adds is a target for TSan: under a threaded queue the transfer
 * loop this change rewrote runs on the worker while
 * content_deserialize_state and the undo bookkeeping run on whichever
 * thread calls task_queue_check(), and the question worth asking of a
 * loop that newly carries a deadline across iterations is whether any
 * of it ended up shared.
 *
 * Build:  make            (SANITIZER=address,undefined, or
 *                          SANITIZER=thread, for a checked run)
 * Run:    ./save_state_io_test        default lane
 *         ./save_state_io_test conc   threaded queue
 *         make sweep                  both lanes under all three
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>
#include <stdarg.h>
#include <time.h>
#include <compat/strl.h>

#include <retro_common_api.h>
#include <compat/strl.h>
#include <encodings/crc32.h>
#include <queues/message_queue.h>
#include <queues/task_queue.h>
#include <streams/file_stream.h>
#include <file/file_path.h>
#include <lists/dir_list.h>
#include <string/stdstring.h>
#include <vfs/vfs_implementation.h>
#include <retro_timers.h>
#include <rthreads/rthreads.h>

#include "../../../content.h"
#include "../../../configuration.h"
#include "../../../runloop.h"
#include "../../../core.h"
#include "../../../msg_hash.h"
#include "../../../save_backups.h"
#include "../../../save_items.h"
#include "../../../tasks/tasks_internal.h"
#include "../../../gfx/video_driver.h"

/* Must match tasks/task_save.c.  Duplicated rather than exported: the
 * constants are an implementation detail of the handler and a test
 * that forced them into a header would be asserting against its own
 * mirror.  A drift here shows up as a failing tick-count assertion,
 * which is the intended way to find out. */
#define TEST_SAVE_STATE_CHUNK        (100 * 1024)
#define TEST_TICK_BUDGET_US          2000

static int failures = 0;

static void ok(const char *what)   { printf("[ok]   %s\n", what); }
static void fail(const char *what) { printf("[FAIL] %s\n", what); failures = 1; }

static void okf(int cond, const char *what)
{
   if (cond) ok(what); else fail(what);
}

/* -----------------------------------------------------------------
 * Deterministic clock
 * ----------------------------------------------------------------- */
static uint64_t clock_now  = 1000000;
static uint64_t clock_step = 0;

retro_time_t cpu_features_get_time_usec(void)
{
   /* Atomic: with a task parked, the worker's queue reads the clock
    * while this thread's gather may too. */
   return (retro_time_t)__atomic_fetch_add(&clock_now,
         __atomic_load_n(&clock_step, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
}

retro_perf_tick_t cpu_features_get_perf_counter(void)
{
   return (retro_perf_tick_t)cpu_features_get_time_usec();
}

retro_time_t cpu_features_perf_to_usec(retro_perf_tick_t ticks)
{
   return (retro_time_t)ticks;
}

retro_perf_tick_t cpu_features_perf_from_usec(retro_time_t usec)
{
   return (retro_perf_tick_t)usec;
}

#ifdef HAVE_COMPRESSION
/* rzip sizes its chunk compressor's pool from this; the rest of
 * features_cpu.c is not linked, the clock above being the test's */
unsigned cpu_features_get_core_amount(void) { return 2; }
#endif

/* The other half of not linking features_cpu.c.  intfstream_get_crc()
 * pulls in encoding_crc32.c, which dispatches on this; nothing on the
 * savestate path calls it, and reporting no features keeps the scalar
 * table path if anything ever does. */
uint64_t cpu_features_get(void) { return 0; }

/* -----------------------------------------------------------------
 * Stub core
 * ----------------------------------------------------------------- */
static size_t   core_len       = 0;
static uint8_t *core_mem       = NULL;
static int      core_ser_fails = 0;

static void core_fill(size_t n)
{
   size_t i;
   free(core_mem);
   core_len = n;
   core_mem = n ? (uint8_t*)malloc(n) : NULL;
   for (i = 0; i < n; i++)
      core_mem[i] = (uint8_t)(i * 31u + 7u);
}

size_t core_serialize_size(void) { return core_len; }

/* Counting allocator, for the one property here that cannot be seen
 * any other way.
 *
 * The undo snapshot keeps its allocation between captures instead of
 * freeing and remallocing it.  Pointer identity cannot observe that:
 * a state-sized block goes to mmap, munmap on free hands the region
 * back, and the next request of the same size is usually handed the
 * same address - so a run of captures looks identical whether the
 * buffer was reused or reallocated, while the page faults that make
 * it expensive are only paid in one of them.  Counting the calls is
 * the discriminator.
 *
 * Only state-sized requests are counted, so the frontend's small
 * incidental allocations (task structs, titles, paths) do not drown
 * the signal.  Linked with -Wl,--wrap so this sees the calls made by
 * the unit under test, not just by this file; under a sanitizer
 * __real_malloc resolves to the sanitizer's allocator, which is what
 * we want - the count is of calls, not of pages. */
#define BIG_ALLOC_BYTES (64 * 1024)

static int big_allocs     = 0;
static int alloc_count_on = 0;
/* Refuse the state's calloc (1) or task_init's malloc (2), once. */
static int alloc_fail_at_push = 0;

extern void *__real_malloc(size_t n);

void *__wrap_malloc(size_t n)
{
   if (alloc_fail_at_push == 2 && n == sizeof(retro_task_t))
   {
      alloc_fail_at_push = 0;
      return NULL;
   }
   if (alloc_count_on && n >= BIG_ALLOC_BYTES)
      big_allocs++;
   return __real_malloc(n);
}

static void alloc_count_begin(void)
{
   big_allocs     = 0;
   alloc_count_on = 1;
}

static void alloc_count_end(void) { alloc_count_on = 0; }

/* While set, every calloc() of a path-carrying size fails: what a
 * save or load task allocating its result when it finishes would ask
 * for.  The task's own state is allocated when it is pushed, before
 * this is set. */
static int calloc_fail_big = 0;

extern void *__real_calloc(size_t n, size_t size);

void *__wrap_calloc(size_t n, size_t size)
{
   if (alloc_fail_at_push == 1 && size && n >= PATH_MAX_LENGTH / size)
   {
      alloc_fail_at_push = 0;
      return NULL;
   }
   if (calloc_fail_big && size && n >= PATH_MAX_LENGTH / size)
      return NULL;
   return __real_calloc(n, size);
}

static int ser_dest_calls = 0;

static void ser_dest_reset(void) { ser_dest_calls = 0; }
static void ser_dest_note(void *p) { (void)p; ser_dest_calls++; }

static unsigned core_ser_calls;

bool core_serialize(retro_ctx_serialize_info_t *info)
{
   core_ser_calls++;
   if (core_ser_fails || !info || info->size < core_len)
      return false;
   ser_dest_note((void*)info->data);
   memcpy((void*)info->data, core_mem, core_len);
   return true;
}

static unsigned core_unser_calls;
static bool     core_unser_fails;
static const char *core_unser_write_path;
static uint8_t     core_unser_write_byte;
static size_t      core_unser_write_len;
static void (*core_unser_hook)(void);

bool core_unserialize(retro_ctx_serialize_info_t *info)
{
   const uint8_t   *src;
   volatile uint8_t sink = 0;
   size_t           i;

   core_unser_calls++;
   if (core_unser_fails)
      return false;
   if (!info)
      return false;
   if (!(src = (const uint8_t*)(info->data_const
               ? info->data_const : info->data)))
      return false;

   /* Read every byte the caller says the buffer holds, before
    * deciding whether the size is one this core likes.  That is what
    * a real core does, and it is the entire hazard in an unchecked
    * block length: task_save.c hands core_unserialize a size taken
    * verbatim from the file.  Touching the bytes here is what makes
    * ASan - rather than this stub's own opinion of the size - the
    * thing that catches a block that declares more than the state
    * contains.  A stub that checked the size first would report the
    * over-long block as refused while the read never happened, and
    * would pass against the unfixed walker. */
   for (i = 0; i < info->size; i++)
      sink ^= src[i];
   (void)sink;

   if (info->size != core_len)
      return false;
   memcpy(core_mem, src, core_len);
   if (core_unser_write_path && core_unser_write_len)
   {
      uint8_t *ov = (uint8_t*)malloc(core_unser_write_len);
      if (ov)
      {
         memset(ov, core_unser_write_byte, core_unser_write_len);
         filestream_write_file(core_unser_write_path, ov,
               (int64_t)core_unser_write_len);
         free(ov);
      }
   }
   if (core_unser_hook)
      core_unser_hook();
   return true;
}

bool core_get_memory(retro_ctx_memory_info_t *info)
{
   if (info) { info->data = NULL; info->size = 0; }
   return false;
}

bool core_info_current_supports_savestate(void) { return true; }

/* -----------------------------------------------------------------
 * Stub frontend
 * ----------------------------------------------------------------- */
static settings_t           stub_settings;
static runloop_state_t      stub_runloop;
static video_driver_state_t stub_video;

settings_t *config_get_ptr(void) { return &stub_settings; }
runloop_state_t *runloop_state_get_ptr(void) { return &stub_runloop; }
video_driver_state_t *video_state_get_ptr(void) { return &stub_video; }
bool video_driver_cached_frame_is_hw_render(void) { return false; }
void *savefile_ptr_get(void) { return NULL; }

/* The flushes asked for before state loads, and what they owed */
static unsigned flushes;
static int flushes_owed;
void event_flush_save_files(bool sram_used, unsigned compression, int owed)
{
   (void)sram_used;
   (void)compression;
   flushes++;
   flushes_owed |= owed;
}
/* The flushes of the save items alone, and what they owed */
static unsigned item_flushes;
static int item_flushes_owed;
void event_flush_save_items(bool sram_used, unsigned compression, int owed)
{
   (void)sram_used;
   (void)compression;
   item_flushes++;
   item_flushes_owed |= owed;
}
/* The item put-backs armed before state loads, and those run after */
static unsigned backs_armed;
static unsigned backs_put;
static bool backs_game;
void event_save_items_back_begin(bool game)
{
   backs_armed++;
   backs_game = game;
}
void event_save_items_back_take(void) { }
void event_save_items_back_put(bool loaded) { (void)loaded; backs_put++; }
/* Save writes that have landed, for cloud sync's copies */
static unsigned save_writes;
void content_save_written(void) { save_writes++; }
bool audio_driver_jump_fade_begin(void) { return false; }
void audio_driver_jump_fade_end(bool ramped) { (void)ramped; }

/* The Auto slot's file, when a lane names one */
static const char *auto_slot_path;
bool runloop_get_savestate_path(char *path, size_t len, int slot)
{
   if (slot < 0 && auto_slot_path)
      strlcpy(path, auto_slot_path, len);
   else
      snprintf(path, len, "save_state_io_test_auto_%d.state", slot);
   return true;
}

/* A translation a lane sets, else one short text for all; the message
 * a lane marks reads "marked %s in %s" */
static const char *msg_text;
static int msg_marked = MSG_UNKNOWN;
const char *msg_hash_to_str(enum msg_hash_enums msg)
{
   if (     msg != MSG_UNKNOWN
         && (int)msg == __atomic_load_n(&msg_marked, __ATOMIC_RELAXED))
      return "marked %s in %s";
   if (msg == MSG_SAVED_STATE_TO_SLOT)
      return "saved state %d";
   if (msg_text)
      return msg_text;
   switch (msg)
   {
      case MSG_SAVE_ITEM_STATE_ROLLBACK:
         return "%s may be rolled back by loading this state; a backup was saved.";
      case MSG_SAVE_ITEM_STATE_ROLLED_BACK:
         return "%s could not be reloaded after loading the state; a backup was saved.";
      case MSG_SAVE_ITEM_STATE_REFUSED:
         return "State not loaded: \"%s\" could not be copied first.";
      default:
         break;
   }
   return "state message";
}

void RARCH_LOG(const char *fmt, ...)  { (void)fmt; }
void RARCH_WARN(const char *fmt, ...) { (void)fmt; }
static unsigned errors_logged;
static unsigned load_errors;
void RARCH_ERR(const char *fmt, ...)
{
   errors_logged++;
   if (strcmp(fmt, "[State] %s \"%s\".\n") == 0)
      load_errors++;
}

/* A thumbnail: "<state>.png" holding "new"; none when @shot_fails.
 * @png_at_shot: whether the slot still had one when it was taken. */
static unsigned shots;
static bool     shot_fails;
static bool     png_at_shot;
bool take_screenshot(const char *screenshot_dir, const char *path,
      bool silence, bool has_valid_framebuffer, bool fullpath,
      bool use_thread)
{
   char png[PATH_MAX_LENGTH];
   (void)screenshot_dir; (void)silence; (void)has_valid_framebuffer;
   (void)fullpath; (void)use_thread;
   shots++;
   snprintf(png, sizeof(png), "%s.png", path);
   png_at_shot = path_is_valid(png);
   if (shot_fails)
      return false;
   return filestream_write_file(png, "new", 3);
}

/* The shots asked to stop: the last one's file */
static unsigned shots_cancelled;
static char     shot_cancelled[PATH_MAX_LENGTH];
void take_screenshot_cancel(const char *path)
{
   shots_cancelled++;
   strlcpy(shot_cancelled, path, sizeof(shot_cancelled));
}

static unsigned msgs_pushed;
static char     msg_last[256];
static void msg_push_stub(retro_task_t *task, const char *msg,
      unsigned prio, unsigned dur, bool flush)
{
   (void)task; (void)prio; (void)dur; (void)flush;
   /* Every finished task pushes, an empty one when it says nothing */
   if (msg && *msg)
   {
      msgs_pushed++;
      strlcpy(msg_last, msg, sizeof(msg_last));
   }
}

/* The frontend's own notices, and the last one's text */
static unsigned notices_pushed;
static char     notice_last[PATH_MAX_LENGTH];
void runloop_msg_queue_push(const char *msg, size_t len, unsigned prio,
      unsigned duration, bool flush, char *title,
      enum message_queue_icon icon, enum message_queue_category category)
{
   (void)len; (void)prio; (void)duration; (void)flush;
   (void)title; (void)icon; (void)category;
   notices_pushed++;
   strlcpy(notice_last, msg, sizeof(notice_last));
}

/* Renames refused at the VFS: the .auto's move into its backups, as
 * across drives; a copy landing there; the new state over the .auto;
 * a held name or a moved one put back. */
#define REFUSE_MOVE   1
#define REFUSE_LAND   2
#define REFUSE_FINISH 4
#define REFUSE_BACK   8
static int      refuse_renames;
static const char *refuse_copy_match;
static const char *refuse_recover_match;
static const char *refuse_w2_path;
static unsigned file_syncs;
/* The next temp move in waits here: 1 armed, 2 waiting, 0 let go */
static int      hold_temp_move;
/* Holds or refuses a rename as the lane asks; false to refuse */
static bool rename_allowed(const char *old_path, const char *new_path)
{
   int    refuse = __atomic_load_n(&refuse_renames, __ATOMIC_RELAXED);
   const char *copy_m = __atomic_load_n(&refuse_copy_match, __ATOMIC_ACQUIRE);
   const char *rec_m  = __atomic_load_n(&refuse_recover_match, __ATOMIC_ACQUIRE);
   const char *w2_p   = __atomic_load_n(&refuse_w2_path, __ATOMIC_ACQUIRE);
   int    armed  = 1;
   size_t _len   = strlen(old_path);
   bool   temp   = _len > 4 && !strcmp(old_path + _len - 4, ".tmp");
   bool   into   = strstr(new_path, "backups") != NULL;
   bool   held   = _len > 5 && !strcmp(old_path + _len - 5, ".prev");
   bool   out    = strstr(old_path, "backups") != NULL;
   if (     temp
         && __atomic_compare_exchange_n(&hold_temp_move, &armed, 2, false,
               __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      while (__atomic_load_n(&hold_temp_move, __ATOMIC_ACQUIRE) == 2)
         retro_sleep(1);
   if (copy_m && strstr(new_path, copy_m)
         && strstr(new_path, "before-state-load"))
      return false;
   if (rec_m && strstr(new_path, rec_m) && strstr(new_path, " - unsaved"))
      return false;
   if (w2_p && string_is_equal(new_path, w2_p))
      return false;
   if (     ((refuse & REFUSE_MOVE)   &&  into && !temp)
         || ((refuse & REFUSE_LAND)   &&  into &&  temp)
         || ((refuse & REFUSE_FINISH) && !into &&  temp)
         || ((refuse & REFUSE_BACK)   && !into && (held || out)))
      return false;
   return true;
}
int __real_retro_vfs_file_rename_impl(const char *old_path,
      const char *new_path);
int __wrap_retro_vfs_file_rename_impl(const char *old_path,
      const char *new_path)
{
   if (!rename_allowed(old_path, new_path))
      return -1;
   return __real_retro_vfs_file_rename_impl(old_path, new_path);
}
/* A synced write's rename (a threaded queue) */
int __real_retro_vfs_file_rename_synced_impl(const char *old_path,
      const char *new_path);
int __wrap_retro_vfs_file_rename_synced_impl(const char *old_path,
      const char *new_path)
{
   if (!rename_allowed(old_path, new_path))
      return -1;
   return __real_retro_vfs_file_rename_synced_impl(old_path, new_path);
}
int __real_retro_vfs_file_sync_impl(libretro_vfs_implementation_file *stream);
/* Set: every sync fails, as on a full or failing disk */
static int fail_syncs;
/* Set when a sync, as a power cut there, finds sync_slot empty */
static const char *sync_slot;
static int         sync_slot_empty;
int __wrap_retro_vfs_file_sync_impl(libretro_vfs_implementation_file *stream)
{
   const char *slot = __atomic_load_n(&sync_slot, __ATOMIC_RELAXED);
   if (slot && !path_is_valid(slot))
      __atomic_store_n(&sync_slot_empty, 1, __ATOMIC_RELAXED);
   __atomic_fetch_add(&file_syncs, 1, __ATOMIC_RELAXED);
   if (__atomic_load_n(&fail_syncs, __ATOMIC_RELAXED))
      return -1;
   return __real_retro_vfs_file_sync_impl(stream);
}
int __real_retro_vfs_dir_sync_impl(const char *dir);
/* Syncs of a backups folder */
static unsigned backups_syncs;
int __wrap_retro_vfs_dir_sync_impl(const char *dir)
{
   if (dir && strstr(dir, "backups"))
      __atomic_fetch_add(&backups_syncs, 1, __ATOMIC_RELAXED);
   return __real_retro_vfs_dir_sync_impl(dir);
}

static const char *open_fail_path;
libretro_vfs_implementation_file *__real_retro_vfs_file_open_impl(
      const char *path, unsigned mode, unsigned hints);
libretro_vfs_implementation_file *__wrap_retro_vfs_file_open_impl(
      const char *path, unsigned mode, unsigned hints)
{
   const char *blocked = __atomic_load_n(&open_fail_path, __ATOMIC_ACQUIRE);
   if (blocked && path && string_is_equal(path, blocked))
      return NULL;
   return __real_retro_vfs_file_open_impl(path, mode, hints);
}

static const char *keep_read_path;
enum keep_read_fault
{
   KEEP_READ_NORMAL = 0,
   KEEP_READ_EARLY_EOF,
   KEEP_READ_ERROR,
   KEEP_READ_UNKNOWN_SIZE,
   KEEP_READ_ERROR_AT_EOF,
   KEEP_READ_EXTRA_BYTE
};
static enum keep_read_fault keep_read_fault;
static bool keep_read_injected(libretro_vfs_implementation_file *stream)
{
   const char *path = __atomic_load_n(&keep_read_path, __ATOMIC_ACQUIRE);
   return path && string_is_equal(retro_vfs_file_get_path_impl(stream), path);
}
int64_t __real_retro_vfs_file_read_impl(libretro_vfs_implementation_file *stream,
      void *buf, uint64_t len);
int64_t __wrap_retro_vfs_file_read_impl(libretro_vfs_implementation_file *stream,
      void *buf, uint64_t len)
{
   if (len && keep_read_injected(stream))
   {
      int64_t pos = retro_vfs_file_tell_impl(stream);
      switch (keep_read_fault)
      {
         case KEEP_READ_EARLY_EOF:
            if (pos > 0)
               return 0;
            len = 1;
            break;
         case KEEP_READ_ERROR:
            if (pos > 0)
               return -1;
            len = 1;
            break;
         case KEEP_READ_UNKNOWN_SIZE:
            len = 1;
            break;
         case KEEP_READ_ERROR_AT_EOF:
            return -1;
         case KEEP_READ_EXTRA_BYTE:
            if (pos == 3)
            {
               *(char*)buf = '!';
               return 1;
            }
            break;
         default:
            break;
      }
   }
   return __real_retro_vfs_file_read_impl(stream, buf, len);
}
int64_t __real_retro_vfs_file_size_impl(libretro_vfs_implementation_file *stream);
int64_t __wrap_retro_vfs_file_size_impl(libretro_vfs_implementation_file *stream)
{
   if (keep_read_injected(stream) && keep_read_fault == KEEP_READ_UNKNOWN_SIZE)
      return -1;
   return __real_retro_vfs_file_size_impl(stream);
}

/* Listings, mkdirs and stats made on the thread fs_watch() started */
static int       fs_watching;
static uintptr_t fs_watcher;
static unsigned  fs_calls;
static void fs_count(void)
{
   if (     __atomic_load_n(&fs_watching, __ATOMIC_ACQUIRE)
         && sthread_get_current_thread_id() == fs_watcher)
      fs_calls++;
}
/* Starts counting on this thread; stopped, returns the count */
static unsigned fs_watch(bool on)
{
   if (on)
   {
      fs_calls   = 0;
      fs_watcher = sthread_get_current_thread_id();
   }
   __atomic_store_n(&fs_watching, on, __ATOMIC_RELEASE);
   return fs_calls;
}
libretro_vfs_implementation_dir *__real_retro_vfs_opendir_impl(
      const char *dir, bool include_hidden);
libretro_vfs_implementation_dir *__wrap_retro_vfs_opendir_impl(
      const char *dir, bool include_hidden)
{
   fs_count();
   return __real_retro_vfs_opendir_impl(dir, include_hidden);
}
int __real_retro_vfs_mkdir_impl(const char *dir);
int __wrap_retro_vfs_mkdir_impl(const char *dir)
{
   fs_count();
   return __real_retro_vfs_mkdir_impl(dir);
}
int __real_retro_vfs_stat_64_impl(const char *path, int64_t *size);
int __wrap_retro_vfs_stat_64_impl(const char *path, int64_t *size)
{
   fs_count();
   return __real_retro_vfs_stat_64_impl(path, size);
}

static void frontend_reset(void)
{
   memset(&stub_settings, 0, sizeof(stub_settings));
   memset(&stub_runloop,  0, sizeof(stub_runloop));
   memset(&stub_video,    0, sizeof(stub_video));
   stub_video.frame_count      = 1000;   /* past the readiness gate */
   stub_settings.ints.state_slot = 3;
   core_ser_fails              = 0;
   clock_now                   = 1000000;
   clock_step                  = 0;
}

/* -----------------------------------------------------------------
 * Queue driving
 * ----------------------------------------------------------------- */
static bool any_task(retro_task_t *t, void *ud)
{
   (void)t; (void)ud;
   return true;
}

static bool queue_busy(void)
{
   task_finder_data_t fd;
   fd.func     = any_task;
   fd.userdata = NULL;
   return task_queue_find(&fd);
}

/* Ticks the queue until it drains or 'limit' is reached.  Returns the
 * tick count; reaching 'limit' with the queue still busy is itself a
 * finding (a task that never terminates), so callers check for it. */
static int pump(int limit)
{
   int ticks = 0;
   while (ticks < limit)
   {
      task_queue_check();
      ticks++;
      if (!queue_busy())
         break;
   }
   return ticks;
}

static long file_size(const char *p)
{
   RFILE *f = filestream_open(p, RETRO_VFS_FILE_ACCESS_READ,
         RETRO_VFS_FILE_ACCESS_HINT_NONE);
   int64_t n;
   if (!f)
      return -1;
   n = filestream_get_size(f);
   filestream_close(f);
   return (long)n;
}

/* -----------------------------------------------------------------
 * 1. A budget that never expires transfers the whole state in one
 *    tick - the point of the change.
 * ----------------------------------------------------------------- */
static void test_budget_unlimited(void)
{
   const char *path = "sst_budget_full.state";
   size_t sz        = 64 * TEST_SAVE_STATE_CHUNK;   /* 6.25 MB */
   int ticks;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   clock_step = 0;   /* clock never advances: budget never expires */
   save_writes = 0;

   content_save_state(path, true);
   ticks = pump(1000);

   okf(ticks == 1,
       "unexpired budget writes a 64-quantum state in a single tick");
   okf(save_writes == 1, "the state written counts as a save write");
   if (ticks != 1)
      printf("       (took %d ticks)\n", ticks);

   okf(file_size(path) == (long)content_get_serialized_size(),
       "budgeted write produces a full-length file");

   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 2. A budget that expires on first observation degrades to exactly
 *    one quantum per tick.  This is the no-worst-case-regression
 *    property: it is the behaviour the handler had before the budget
 *    existed, and it is what the slowest supported storage gets.
 * ----------------------------------------------------------------- */
static void test_budget_exhausted(void)
{
   const char *path = "sst_budget_none.state";
   size_t quanta    = 12;
   size_t sz        = quanta * TEST_SAVE_STATE_CHUNK;
   size_t total;
   int    ticks, expect;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   /* One observation spends the entire budget. */
   clock_step = TEST_TICK_BUDGET_US;

   total  = content_get_serialized_size();
   expect = (int)((total + TEST_SAVE_STATE_CHUNK - 1)
                  / TEST_SAVE_STATE_CHUNK);

   content_save_state(path, true);
   ticks = pump(1000);

   okf(ticks == expect,
       "exhausted budget falls back to exactly one quantum per tick");
   if (ticks != expect)
      printf("       (expected %d ticks, took %d)\n", expect, ticks);

   okf(file_size(path) == (long)total,
       "one-quantum-per-tick path still writes the whole file");

   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 3. Round-trip under both pacings.  Throughput work that corrupts
 *    the payload is worse than the slow path it replaced.
 * ----------------------------------------------------------------- */
static void test_roundtrip(uint64_t step, const char *label)
{
   const char *path = "sst_roundtrip.state";
   size_t sz        = 7 * TEST_SAVE_STATE_CHUNK + 1234; /* unaligned tail */
   uint8_t *expect;

   frontend_reset();
   core_fill(sz);
   expect = (uint8_t*)malloc(sz);
   memcpy(expect, core_mem, sz);
   filestream_delete(path);
   clock_step = step;

   content_save_state(path, true);
   pump(1000);

   /* Refill the core with a different pattern so a load that does
    * nothing at all cannot pass. */
   memset(core_mem, 0xA5, sz);

   content_load_state(path, false, false);
   pump(1000);

   okf(memcmp(expect, core_mem, sz) == 0, label);

   free(expect);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 4. A failed serialize must fail the task and must not leave a
 *    zero-byte file in the slot.
 * ----------------------------------------------------------------- */
static void test_serialize_failure(void)
{
   const char *path = "sst_serfail.state";
   int ticks;

   frontend_reset();
   core_fill(256 * 1024);
   filestream_delete(path);

   /* Defer serialization into the handler, then refuse it there. */
   set_save_state_in_background(true);
   core_ser_fails = 1;

   content_save_state(path, true);
   ticks = pump(1000);

   core_ser_fails = 0;
   set_save_state_in_background(false);

   okf(ticks < 1000, "failed serialize terminates the save task");
   okf(file_size(path) < 0,
       "failed serialize leaves no file (not a zero-byte one)");
   if (file_size(path) == 0)
      printf("       (a zero-byte state file was left in the slot)\n");

   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * A save is written beside its slot and moved in only once whole: a
 * save that fails over an existing state leaves that state as it was,
 * and none leaves its temporary file behind.
 * ----------------------------------------------------------------- */
/* Temporaries left in @dir */
static unsigned temps_in(const char *dir)
{
   unsigned i, n = 0;
   struct string_list *list = dir_list_new(dir, NULL, false, true, false,
         false);
   for (i = 0; list && i < list->size; i++)
      if (string_ends_with(list->elems[i].data, ".tmp"))
         n++;
   if (list)
      dir_list_free(list);
   return n;
}

static bool tmp_exists(const char *path)
{
   char tmp[256];
   snprintf(tmp, sizeof(tmp), "%s.tmp", path);
   return file_size(tmp) >= 0;
}

/* The slot no longer holds @old: a write into it has begun. */
static bool written_into(const char *path, const void *old, int64_t n_old)
{
   void   *now = NULL;
   int64_t n   = 0;
   bool    changed;
   if (!filestream_read_file(path, &now, &n))
      return true;
   changed = n != n_old || memcmp(now, old, (size_t)n_old);
   free(now);
   return changed;
}

static void test_failed_save_keeps_old(void)
{
   const char *path = "sst_keep.state";
   size_t   sz      = 12 * TEST_SAVE_STATE_CHUNK;
   void    *before  = NULL, *after = NULL;
   int64_t  n_before = 0, n_after = 0;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   content_save_state(path, true);
   pump(1000);
   okf(!tmp_exists(path), "a save leaves nothing beside its slot");
   if (!filestream_read_file(path, &before, &n_before))
      n_before = -1;

   /* A quantum a tick, cancelled two ticks into the write: whatever
    * the save does first (keeping the old state for undo), the write
    * has begun once the slot is open, beside it or in it. */
   memset(core_mem, 0x5A, sz);
   clock_step = TEST_TICK_BUDGET_US;
   content_save_state(path, true);
   {
      int i;
      for (i = 0; i < 1000 && !tmp_exists(path) && !written_into(path, before, n_before); i++)
         task_queue_check();
   }
   task_queue_check();
   task_queue_check();
   task_queue_reset();
   pump(1000);
   clock_step = 0;

   if (!filestream_read_file(path, &after, &n_after))
      n_after = -2;
   okf(n_before > 0 && n_after == n_before && !memcmp(before, after, (size_t)n_before),
       "a save cancelled part-way over a state leaves that state as it was");
   okf(!tmp_exists(path), "a cancelled save leaves nothing beside its slot");

   free(before);
   free(after);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * A background save defers only the core's serialize to the handler
 * - that deferral is the whole point of the core's
 * SET_SAVE_STATE_IN_BACKGROUND request - and a foreground save pays
 * it at push. Where the serialize runs is the contract the thread
 * audit holds from the other side: the handler's path reads no live
 * frontend state, so the core call is the only work left in it.
 * ----------------------------------------------------------------- */
static void test_background_serialize_timing(void)
{
   const char *path = "sst_bg_timing.state";
   unsigned before;

   frontend_reset();
   core_fill(128 * 1024);
   filestream_delete(path);

   set_save_state_in_background(true);
   before = core_ser_calls;
   content_save_state(path, true);
   okf(core_ser_calls == before,
       "a background push serializes nothing at push");
   pump(1000);
   okf(core_ser_calls == before + 1,
       "the handler serializes the core exactly once");
   okf(file_size(path) > 0, "and the state landed");
   set_save_state_in_background(false);
   filestream_delete(path);

   before = core_ser_calls;
   content_save_state(path, true);
   okf(core_ser_calls == before + 1,
       "a foreground push serializes at push");
   pump(1000);
   okf(core_ser_calls == before + 1,
       "and the handler only writes what the push made");
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 5. A failed open must terminate the task, not retry forever.  Save
 *    tasks are blocking, so a task that never finishes takes the
 *    whole blocking queue with it.
 * ----------------------------------------------------------------- */
static void test_open_failure(void)
{
   /* A path whose parent directory does not exist: open fails and
    * will keep failing, which is the case the old bare-return
    * retried on every tick for the rest of the session. */
   const char *path = "sst_no_such_dir/deeper/still/x.state";
   int ticks;

   frontend_reset();
   core_fill(128 * 1024);

   content_save_state(path, true);
   ticks = pump(500);

   okf(ticks < 500, "failed open terminates the save task");
   if (ticks >= 500)
      printf("       (task still queued after 500 ticks - it is "
             "retrying the open, and it is blocking)\n");
}

/* -----------------------------------------------------------------
 * 6. Truncated state files.  Under ASan an overread aborts the
 *    process, so reaching the end of this function at all is half the
 *    assertion; the other half is that each truncation is rejected
 *    rather than accepted as a valid state.
 * ----------------------------------------------------------------- */
static void test_truncated_state(void)
{
   size_t   sz = 4096;
   size_t   full;
   uint8_t *good;
   size_t   cut;
   int      all_rejected = 1;

   frontend_reset();
   core_fill(sz);

   full = content_get_serialized_size();
   good = (uint8_t*)malloc(full);
   content_serialize_state_rewind(good, full);

   /* 0..16 spans: shorter than the magic, shorter than the version
    * byte, and the 9..15 range where the walker used to read a block
    * length that was not there. */
   for (cut = 0; cut <= 16 && cut < full; cut++)
   {
      uint8_t *slice = (uint8_t*)malloc(cut ? cut : 1);
      if (cut)
         memcpy(slice, good, cut);
      if (content_deserialize_state(slice, cut))
      {
         printf("       (a %zu-byte truncation was accepted)\n", cut);
         all_rejected = 0;
      }
      free(slice);
   }

   okf(all_rejected,
       "state files truncated to 0..16 bytes are rejected, not parsed");

   /* A well-formed header whose first block claims far more bytes
    * than the buffer holds.  Rejection must come from the extent
    * check, not from the core happening to dislike the size. */
   {
      uint8_t *evil = (uint8_t*)malloc(full);
      memcpy(evil, good, full);
      evil[8 + 4] = 0xFF;
      evil[8 + 5] = 0xFF;
      evil[8 + 6] = 0xFF;
      evil[8 + 7] = 0x0F;              /* ~256 MB in a 4 KB buffer */
      okf(!content_deserialize_state(evil, full),
          "a block longer than the buffer is refused");
      free(evil);
   }

   /* A length that overflows when aligned up to 8 on a 32-bit
    * size_t.  Must be refused by the extent check before the
    * alignment arithmetic runs. */
   {
      uint8_t *evil = (uint8_t*)malloc(full);
      memcpy(evil, good, full);
      evil[8 + 4] = 0xFF;
      evil[8 + 5] = 0xFF;
      evil[8 + 6] = 0xFF;
      evil[8 + 7] = 0xFF;              /* UINT32_MAX */
      okf(!content_deserialize_state(evil, full),
          "a block length of UINT32_MAX is refused before alignment");
      free(evil);
   }

   free(good);
}

/* -----------------------------------------------------------------
 * 7. A state file that is shorter than its own contents claim must
 *    fail the load, not half-apply it.
 * ----------------------------------------------------------------- */
static void test_short_file(void)
{
   const char *path = "sst_short.state";
   size_t sz        = 3 * TEST_SAVE_STATE_CHUNK;
   uint8_t *expect;
   RFILE *f;
   int64_t full;
   uint8_t *raw;

   frontend_reset();
   core_fill(sz);
   expect = (uint8_t*)malloc(sz);
   memcpy(expect, core_mem, sz);
   filestream_delete(path);

   content_save_state(path, true);
   pump(1000);

   /* Rewrite the file with its last quantum missing. */
   full = file_size(path);
   raw  = (uint8_t*)malloc((size_t)full);
   f    = filestream_open(path, RETRO_VFS_FILE_ACCESS_READ,
         RETRO_VFS_FILE_ACCESS_HINT_NONE);
   filestream_read(f, raw, full);
   filestream_close(f);
   filestream_delete(path);
   f = filestream_open(path, RETRO_VFS_FILE_ACCESS_WRITE,
         RETRO_VFS_FILE_ACCESS_HINT_NONE);
   filestream_write(f, raw, full - TEST_SAVE_STATE_CHUNK);
   filestream_close(f);
   free(raw);

   memset(core_mem, 0x5A, sz);

   content_load_state(path, false, false);
   pump(1000);

   {
      size_t i;
      int untouched = 1;
      for (i = 0; i < sz; i++)
         if (core_mem[i] != 0x5A) { untouched = 0; break; }
      okf(untouched,
          "a truncated state file is refused, not partially applied");
   }

   free(expect);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 8. Mutual exclusion between save/load tasks.
 *
 *    Every task this file pushes is TASK_TYPE_BLOCKING, so the queue
 *    admits at most one of them at a time.  The rest are held behind
 *    it, in order, up to a bound, and refused past it.  Two of the
 *    fixes above rest on that rule and one of them is only severe
 *    because of it - a save task that retried a failed open forever
 *    did not merely fail to save, it held the single blocking slot for
 *    the rest of the session, so no state could be saved or loaded
 *    again without a restart.
 *
 *    The refusal path is also where task_push_save_state has to undo
 *    everything it built - the task, its title, the state struct, and
 *    the caller's serialized buffer, which it took ownership of.
 *    LeakSan is the assertion for that half; reaching the end of this
 *    function with the queue drained is the assertion for the rest.
 * ----------------------------------------------------------------- */
static void test_blocking_exclusion(void)
{
   const char *first  = "sst_excl_a.state";
   const char *second = "sst_excl_b.state";
   int         i, accepted;

   frontend_reset();
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(first);
   filestream_delete(second);

   /* One observation spends the budget, so the first save needs ~40
    * ticks and is still in flight for the whole of this test. */
   clock_step = TEST_TICK_BUDGET_US;

   content_save_state(first, true);
   task_queue_check();                 /* first save now running */

   okf(queue_busy(), "the first blocking task is running");

   /* Push several more while it runs.  The first few are held behind
    * it, the rest refused, and each refusal must free everything it
    * allocated. */
   for (i = 0, accepted = 0; i < 8; i++)
   {
      if (content_save_state(second, true))
         accepted++;
      task_queue_check();
   }

   okf(accepted > 0 && accepted < 8,
       "saves behind one in flight are held up to a bound, then refused");
   okf(file_size(second) == -1,
       "a held save waits for the one in flight");

   /* A load refused the same way leaves no load pending: left set, the
    * flag held a content close and a movie recording waiting forever on
    * a load that never comes. LeakSan covers what the refusal frees. */
   {
      const char *third = "sst_excl_c.state";
      FILE       *f     = fopen(third, "wb");
      bool        ok;
      if (f)
      {
         fputs("not a state, never read", f);
         fclose(f);
      }
      ok = content_load_state(third, false, false);
      okf(!ok, "a load is refused while the hold is full");
      okf(!content_load_state_in_progress(NULL),
          "the refused load is not left pending");
      filestream_delete(third);
   }

   pump(1000);

   okf(!queue_busy(), "the queue drains after the refusals");
   okf(file_size(first) == (long)content_get_serialized_size(),
       "the admitted save completes intact despite the refusals");
   okf(file_size(second) == (long)content_get_serialized_size(),
       "the held saves run once the first is through");

   filestream_delete(first);
   filestream_delete(second);
}

/* -----------------------------------------------------------------
 * The threaded lane.
 *
 * Under HAVE_THREADS the queue runs handlers on its worker thread and
 * retires them - callbacks included - on whichever thread calls
 * task_queue_check().  So the budgeted transfer loop this change
 * rewrote executes off the main thread in production, while
 * content_deserialize_state and the undo bookkeeping stay on it.
 * That split is what TSan is pointed at here: the loop now reads a
 * clock and carries a deadline across iterations, and the question is
 * whether any of that ended up shared.
 *
 * It is deliberately one task at a time.  That is not a simplification
 * - it is the shape the queue enforces, per test_blocking_exclusion
 * above, and a lane that pushed concurrent save tasks would be
 * asserting against a configuration the frontend cannot produce.
 * What runs concurrently here is the handler against the main thread's
 * gather, pump and verification, which is exactly production.
 *
 * The fake clock is left at step 0 for this lane: it is read only by
 * the handler, i.e. only from the worker, so it stays a
 * single-threaded object even though the process is not.  A lane that
 * made the budget expire would have the main thread's frontend_reset
 * writing what the worker reads, and TSan would be reporting the
 * test's own scaffolding rather than the unit.
 * ----------------------------------------------------------------- */
static void pump_threaded(void)
{
   int spins = 0;
   /* The worker owns progress; this thread only gathers.  Bounded so
    * a handler that never terminates fails the run instead of hanging
    * CI. */
   while (spins++ < 20000)
   {
      task_queue_check();
      if (!queue_busy())
         return;
      retro_sleep(1);
   }
   fail("threaded queue drained within the spin bound");
}

static void test_threaded_roundtrip(void)
{
   const char *path = "sst_threaded.state";
   size_t sz        = 9 * TEST_SAVE_STATE_CHUNK + 77;
   uint8_t *expect;

   frontend_reset();
   core_fill(sz);
   expect = (uint8_t*)malloc(sz);
   memcpy(expect, core_mem, sz);
   filestream_delete(path);

   content_save_state(path, true);
   pump_threaded();

   okf(file_size(path) == (long)content_get_serialized_size(),
       "threaded queue: the save task writes a full-length file");

   memset(core_mem, 0xA5, sz);

   content_load_state(path, false, false);
   pump_threaded();

   okf(memcmp(expect, core_mem, sz) == 0,
       "threaded queue: round-trip is byte-exact");

   free(expect);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * 9. The undo snapshot reuses its allocation.
 *
 *    content_load_state_cb retakes the undo snapshot on every single
 *    state load, so this is the hottest serialize the frontend does,
 *    and it used to free its destination and malloc a new one each
 *    time.  A state-sized allocation is served by mmap, so the free
 *    hands the pages back to the kernel and the next serialize faults
 *    every one of them in on first touch - measured at 63% of the
 *    cost of a 16 MiB serialize, more than the copy it exists to
 *    hold.
 *
 *    The snapshot now keeps the outgoing allocation as a spare and
 *    swaps the two, so a run of snapshots at a fixed state size must
 *    settle onto exactly two buffers.  Two rather than one because it
 *    is a swap, which is what preserves the failure semantics tested
 *    below; a third would mean something is still reallocating.
 * ----------------------------------------------------------------- */
static void test_undo_snapshot_reuses(void)
{
   int i, taken = 0;

   frontend_reset();
   core_fill(8 * TEST_SAVE_STATE_CHUNK);
   content_reset_savestate_backups();
   ser_dest_reset();

   alloc_count_begin();
   for (i = 0; i < 8; i++)
      if (content_save_state("RAM", false))
         taken++;
   alloc_count_end();

   okf(taken == 8, "eight consecutive undo snapshots all succeed");
   okf(ser_dest_calls == 8, "eight snapshots ran eight serializes");

   /* Two, not one: it is a swap, and the second capture has to build
    * its snapshot somewhere while the first is still the live one.
    * From the third onwards the two allocations ping-pong and nothing
    * further is requested.  Reallocating per capture - what this
    * replaced - measures eight. */
   okf(big_allocs == 2,
       "eight snapshots allocate two state-sized buffers, not eight");
   if (big_allocs != 2)
      printf("       (%d state-sized allocations for 8 snapshots)\n",
            big_allocs);

   content_reset_savestate_backups();
}

/* -----------------------------------------------------------------
 * 10. The reused buffer still grows, and a grown snapshot is correct.
 *
 *     The serialized length is not fixed - it tracks the core's state
 *     size, which changes when content changes.  A reused buffer that
 *     failed to grow would be an overflow, and one that grew but kept
 *     a stale length would be a truncated snapshot.  Undoing back to
 *     each size is what checks both.
 * ----------------------------------------------------------------- */
static void test_undo_snapshot_grows(void)
{
   size_t   small = 3 * TEST_SAVE_STATE_CHUNK;
   size_t   big   = 11 * TEST_SAVE_STATE_CHUNK;
   uint8_t *expect;

   frontend_reset();
   content_reset_savestate_backups();

   /* Small state, snapshot it, then grow the core and snapshot again:
    * the second snapshot must not be served out of the first, smaller
    * allocation. */
   core_fill(small);
   okf(content_save_state("RAM", false), "snapshot at the smaller size");

   core_fill(big);
   expect = (uint8_t*)malloc(big);
   memcpy(expect, core_mem, big);
   okf(content_save_state("RAM", false), "snapshot after the state grew");

   memset(core_mem, 0x3C, big);
   okf(content_undo_load_state(), "undo of the grown snapshot succeeds");
   okf(memcmp(expect, core_mem, big) == 0,
       "a grown snapshot restores byte-exactly");

   free(expect);
   content_reset_savestate_backups();
}

/* -----------------------------------------------------------------
 * 11. A failed serialize leaves the previous snapshot intact.
 *
 *     This is the property the swap exists to preserve, and the one
 *     that an in-place rewrite of the live snapshot would have
 *     silently broken: serializing straight over the buffer would
 *     leave a half-written snapshot that still looks valid, so an
 *     undo after a failed capture would restore garbage.  Filling the
 *     spare and only then swapping means the live snapshot is
 *     untouched until a full one is ready to replace it.
 * ----------------------------------------------------------------- */
static void test_undo_snapshot_failure_keeps_previous(void)
{
   size_t   sz = 5 * TEST_SAVE_STATE_CHUNK;
   uint8_t *expect;

   frontend_reset();
   core_fill(sz);
   content_reset_savestate_backups();

   expect = (uint8_t*)malloc(sz);
   memcpy(expect, core_mem, sz);

   okf(content_save_state("RAM", false), "a good snapshot is taken");

   /* Move the core on, then fail the next capture. */
   memset(core_mem, 0x77, sz);
   core_ser_fails = 1;
   okf(!content_save_state("RAM", false),
       "a failed serialize reports failure");
   core_ser_fails = 0;

   /* The snapshot that survives must be the good one, not a partial
    * overwrite of it. */
   memset(core_mem, 0x11, sz);
   okf(content_undo_load_state(),
       "the previous snapshot is still undoable after a failure");
   okf(memcmp(expect, core_mem, sz) == 0,
       "a failed capture leaves the previous snapshot byte-exact");

   free(expect);
   content_reset_savestate_backups();
}

/* -----------------------------------------------------------------
 * 12. Undo allocates nothing in steady state.
 *
 *     content_undo_load_state has to hold on to the snapshot it is
 *     restoring while it captures the current state over the top of
 *     it, and it used to do that by malloc'ing a full-size temporary
 *     and copying the whole state into it - a second state-sized
 *     allocation and a second full copy, on top of the capture's own.
 *     It now detaches the snapshot's allocation instead, and hands it
 *     to the spare afterwards.
 *
 *     So a run of undos, each of which also takes a capture, must
 *     allocate nothing at all once the two buffers exist: the
 *     snapshot being restored becomes the next spare, and the spare
 *     becomes the next snapshot.  Before the change each undo cost
 *     one temporary, and before the capture change it cost a second.
 * ----------------------------------------------------------------- */
static void test_undo_allocates_nothing(void)
{
   size_t   sz = 6 * TEST_SAVE_STATE_CHUNK;
   uint8_t *first;
   int      i, undone = 0;

   frontend_reset();
   core_fill(sz);
   content_reset_savestate_backups();

   first = (uint8_t*)malloc(sz);
   memcpy(first, core_mem, sz);

   /* Reach steady state first: one capture, then one undo.  The undo
    * is what leaves both allocations in play - the snapshot it built
    * and the one it detached and handed to the spare - so only the
    * undos after it are measuring a system that has stopped growing.
    * The core alternates between the two states from here on. */
   content_save_state("RAM", false);
   memset(core_mem, 0x21, sz);
   content_undo_load_state();

   alloc_count_begin();
   for (i = 0; i < 6; i++)
      if (content_undo_load_state())
         undone++;
   alloc_count_end();

   okf(undone == 6, "six consecutive undos all succeed");
   okf(big_allocs == 0,
       "undo allocates no state-sized buffer in steady state");
   if (big_allocs != 0)
      printf("       (%d state-sized allocations for 6 undos)\n",
            big_allocs);

   /* An even number of undos of a two-state alternation lands back
    * where it started, which is what proves the buffers were actually
    * swapped and not merely not-allocated. */
   okf(memcmp(first, core_mem, sz) == 0,
       "an even number of undos returns the original state");

   free(first);
   content_reset_savestate_backups();
}

/* -----------------------------------------------------------------
 * Closing content while a save is in flight.
 *
 * runloop_event_deinit_core() unloads the core's dylib, and the save
 * and load handlers call into it - retro_serialize via
 * content_get_serialized_data, retro_unserialize via
 * core_unserialize.  A worker still inside one of those when the
 * library goes away dispatches into freed code.  That is why closing
 * content calls content_wait_for_save_state_task(), and why that
 * wait cannot simply be deleted the way the other blocking waits in
 * this series were.
 *
 * What this pins is the property the unload depends on: the wait
 * does not return until the save has actually finished.  If it ever
 * returned early - on a budget boundary, say - the unload would land
 * while a worker was still inside the core.
 *
 * The file is checked incomplete before the wait and complete after,
 * so a wait that silently became a no-op fails here rather than
 * turning into a crash on a device.
 * ----------------------------------------------------------------- */
static void test_close_waits_for_save(void)
{
   const char *path = "sst_close_wait.state";
   size_t sz        = 64 * TEST_SAVE_STATE_CHUNK;   /* 6.25 MB */
   long   before;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   /* One quantum per tick: the slow-storage case, where a close is
    * long enough for the user to feel it. */
   clock_step = TEST_TICK_BUDGET_US;

   content_save_state(path, true);

   before = file_size(path);
   okf(before != (long)content_get_serialized_size(),
       "the save is genuinely unfinished when the close begins");

   /* Exactly what closing content does. */
   content_wait_for_save_state_task();

   okf(file_size(path) == (long)content_get_serialized_size(),
       "closing content waits for the save to finish before "
       "the core could be unloaded");

   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * A caller of content_save_state_notify / content_load_state_notify
 * is told how its task ended even when nothing more can be
 * allocated by then: a finishing task hands its own state to the
 * callback rather than allocating a copy that may fail.
 * ----------------------------------------------------------------- */
static unsigned told_calls;
static int      told_error;
static char     told_path[PATH_MAX_LENGTH];
static int      told_slot;

static void told_cb(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   (void)task; (void)user_data;
   told_calls++;
   told_error = error != NULL;
   strlcpy(told_path, task_data ? (const char*)task_data : "",
         sizeof(told_path));
}

static void told_slot_cb(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   const char *title = task ? task_get_title(task) : NULL;
   told_cb(task, task_data, user_data, error);
   if (title)
      sscanf(title, "saved state %d", &told_slot);
}

static void test_overwrite_keeps_slot(bool threaded)
{
   const char *path = "sst_slot.state";
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   content_save_state(path, true);
   if (threaded)
      pump_threaded();
   else
      pump(1000);

   stub_settings.bools.notification_show_save_state = true;
   stub_settings.ints.state_slot = 7;
   told_calls = 0;
   told_slot = -1;
   okf(content_save_state_notify(path, true, told_slot_cb, NULL),
         "slot: the overwrite was accepted");
   okf(content_load_state_in_progress(NULL),
         "slot: its backup read is pending before the selection changes");
   okf(content_state_file_in_use(path),
         "slot: the pending backup protects the existing file");
   stub_settings.ints.state_slot = 9;
   if (threaded)
      pump_threaded();
   else
      pump(20000);
   okf(told_calls == 1 && !told_error && told_slot == 7,
         "slot: the completed overwrite reports its original slot");
   okf(!content_state_file_in_use(path),
         "slot: completing the chained write releases the file");
   filestream_delete(path);
}

static void test_notify_without_allocation(void)
{
   const char *path = "sst_notify.state";

   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   clock_step = 0;

   told_calls = 0;
   okf(content_save_state_notify(path, true, told_cb, NULL),
         "notified save is pushed");
   calloc_fail_big = 1;
   pump(1000);
   calloc_fail_big = 0;
   okf(told_calls == 1 && !told_error && !strcmp(told_path, path),
         "notified save is told it was written, allocation failing");

   told_calls = 0;
   okf(content_load_state_notify(path, false, false, told_cb, NULL),
         "notified load is pushed");
   calloc_fail_big = 1;
   pump(1000);
   calloc_fail_big = 0;
   okf(told_calls == 1 && !told_error && !strcmp(told_path, path),
         "notified load is told it was applied, allocation failing");

   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * Load State pressed while a save is still writing.
 *
 *    It was turned away by the queue and dropped without a word: the
 *    hotkey did nothing. It is held behind the save now and runs when
 *    the save is through - after it, so it loads what the save wrote,
 *    not the file the save replaced.
 * ----------------------------------------------------------------- */
static void test_load_held_behind_save(void)
{
   const char *path = "sst_held.state";
   size_t      n    = 40 * TEST_SAVE_STATE_CHUNK;

   frontend_reset();
   core_fill(n);
   filestream_delete(path);
   clock_step = 0;

   /* an older state in the file, so the next save backs it up first */
   content_save_state(path, true);
   pump(1000);
   okf(file_size(path) > 0, "held: the first save is written");

   /* the save in flight for a while: one observation spends the budget */
   clock_step = TEST_TICK_BUDGET_US;
   memset(core_mem, 0x11, n);
   okf(content_save_state(path, true), "held: the second save is pushed");
   task_queue_check();
   /* its backup read of the older state first, then the write */
   okf(queue_busy(), "held: the second save is in flight");

   memset(core_mem, 0x22, n);
   told_calls = 0;
   okf(content_load_state_notify(path, false, false, told_cb, NULL),
       "held: Load State during the save is taken, not refused");
   okf(content_load_state_in_progress(NULL),
       "held: and counts as pending, for a close to wait on");

   pump(20000);
   okf(!queue_busy() && !content_load_state_in_progress(NULL)
         && !content_save_state_in_progress(NULL),
       "held: the save and the load both finish");
   okf(told_calls == 1 && !told_error,
       "held: the load is told it was applied");
   okf(core_mem[0] == 0x11 && core_mem[n - 1] == 0x11,
       "held: the load runs after the save and loads what it wrote");

   clock_step = 0;
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * Undo Save reverts only the last save, in its own slot: a save to
 * another slot leaves nothing to undo.
 * ----------------------------------------------------------------- */
static void test_undo_save_slot(void)
{
   const char *one = "sst_undo_one.state";
   const char *two = "sst_undo_two.state";
   void   *was = NULL, *now = NULL;
   int64_t n_was = -1, n_now = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(one);
   filestream_delete(two);
   core_fill(2 * TEST_SAVE_STATE_CHUNK + 7);
   content_save_state(one, true);
   pump(1000);
   memset(core_mem, 0x33, core_len);
   content_save_state(one, true);
   pump(1000);
   okf(!content_undo_save_buf_is_empty(),
       "undo slot: a save over slot one can be undone");
   if (!filestream_read_file(one, &was, &n_was))
      n_was = -1;

   memset(core_mem, 0x44, core_len);
   content_save_state(two, true);
   pump(1000);
   okf(content_undo_save_buf_is_empty(),
       "undo slot: after a save to slot two, nothing to undo");
   okf(!content_undo_save_state(), "undo slot: the undo is refused");
   pump(1000);
   if (!filestream_read_file(one, &now, &n_now))
      n_now = -2;
   okf(n_was > 0 && n_now == n_was && !memcmp(was, now, (size_t)n_was),
       "undo slot: slot one keeps the save made over it");

   free(was);
   free(now);
   filestream_delete(one);
   filestream_delete(two);
}

/* -----------------------------------------------------------------
 * An Undo Save turned away (the hold behind a state task is full)
 * keeps its buffer: twice, then the queue drains, under ASan, and the
 * retry writes that buffer. Loads fill the hold: a save's backup read
 * would turn the undo away before the hold, and replace the buffer.
 * ----------------------------------------------------------------- */
static void test_undo_save_refused_push(void)
{
   const char *path = "sst_undo_refused.state";
   void   *was      = NULL;
   int64_t n_was    = -1;
   unsigned i;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   content_save_state(path, true);
   pump(1000);
   if (!filestream_read_file(path, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x55, core_len);
   content_save_state(path, true);
   pump(1000);

   /* one load in flight, four held behind it */
   clock_step = TEST_TICK_BUDGET_US;
   for (i = 0; i < 5; i++)
   {
      content_load_state(path, false, false);
      task_queue_check();
   }
   okf(!content_undo_save_state(), "undo refused: turned away once");
   okf(!content_undo_save_state(), "undo refused: turned away twice");
   okf(!content_undo_save_buf_is_empty(),
       "undo refused: the undo is still there");
   pump(100000);
   okf(!queue_busy(), "undo refused: the queue drains");
   okf(content_undo_save_state(), "undo refused: taken once there is room");
   pump(1000);
   okf(n_was > 0 && !written_into(path, was, n_was),
       "undo refused: the retry writes the buffer it kept");
   clock_step = 0;
   free(was);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * Undo Save pressed while the save it undoes still writes waits
 * behind it, and the slot ends with the file from before that save.
 * ----------------------------------------------------------------- */
static void test_undo_save_during_write(void)
{
   const char *path = "sst_undo_write.state";
   void   *before   = NULL;
   int64_t n_before = -1;
   int i;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   content_save_state(path, true);
   pump(1000);
   if (!filestream_read_file(path, &before, &n_before))
      n_before = -1;

   /* the save over it past its backup read, still writing */
   clock_step = TEST_TICK_BUDGET_US;
   memset(core_mem, 0x99, core_len);
   content_save_state(path, true);
   for (i = 0; i < 1000 && content_load_state_in_progress(NULL); i++)
      task_queue_check();
   okf(!content_load_state_in_progress(NULL)
         && content_save_state_in_progress(NULL),
       "undo during write: the save is writing");
   okf(content_undo_save_state(), "undo during write: Undo Save is taken");
   pump(1000);
   okf(!queue_busy(), "undo during write: the queue drains");
   okf(n_before > 0 && !written_into(path, before, n_before),
       "undo during write: the slot holds the state from before the save");
   okf(content_undo_save_buf_is_empty(),
       "undo during write: nothing is left to undo");
   clock_step = 0;
   free(before);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * load_sweeps_state_temps: the content load sweeps the states' temps
 * and their thumbnails' older than the session while their state is
 * there, and none while a state task writes.
 * ----------------------------------------------------------------- */
static void test_load_sweeps_state_temps(void)
{
   static const char *const swept[] = { "sst_sweep.state.tmp",
      "sst_sweep.state1.ram.tmp", "sst_sweep.state.auto.auto.tmp",
      "sst_sweep.state.auto.tmp", "sst_sweep.state1.png.tmp",
      "sst_sweep.state.png.tmp", "sst_sweep.state.auto.png.direct.tmp" };
   static const char *const finals[] = { "sst_sweep.state",
      "sst_sweep.state1", "sst_sweep.state.auto", "sst_sweep.state1.png",
      "sst_other.state" };
   const char *missing = "sst_sweep.state2.tmp";
   const char *newer   = "sst_sweep.state1.tmp";
   const char *thumb   = "sst_sweep.state2.png.tmp";
   const char *other   = "sst_other.state.tmp";
   int64_t now         = (int64_t)time(NULL);
   unsigned i;
   char msg[96];

   frontend_reset();
   for (i = 0; i < 5; i++)
      filestream_write_file(finals[i], "s", 1);
   for (i = 0; i < 7; i++)
      filestream_write_file(swept[i], "t", 1);
   filestream_write_file(missing, "t", 1);
   filestream_write_file(newer, "t", 1);
   filestream_write_file(thumb, "t", 1);
   filestream_write_file(other, "t", 1);
   for (i = 0; i < 7; i++)
      path_set_mtime(swept[i], now - 60);
   path_set_mtime(missing, now - 60);
   path_set_mtime(thumb, now - 60);
   path_set_mtime(other, now - 60);
   content_sweep_state_temps("sst_sweep.state", now);
   for (i = 0; i < 7; i++)
   {
      snprintf(msg, sizeof(msg), "sweep: %s left", swept[i]);
      okf(!path_is_valid(swept[i]), msg);
   }
   okf(path_is_valid(missing), "sweep: swept while its state is missing");
   okf(path_is_valid(newer), "sweep: a temp newer than the session swept");
   okf(path_is_valid(thumb),
       "sweep: a thumbnail's temp swept while its state is missing");
   okf(path_is_valid(other), "sweep: another game's state temp swept");

   /* A state task writing: nothing is swept */
   path_set_mtime(newer, now - 60);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   clock_step = TEST_TICK_BUDGET_US;
   content_save_state("sst_sweep.state", true);
   task_queue_check();
   okf(content_save_state_in_progress(NULL), "sweep: the save not writing");
   content_sweep_state_temps("sst_sweep.state", now + 120);
   okf(path_is_valid(newer), "sweep: swept while a state task writes");
   pump(1000);
   clock_step = 0;
   okf(file_size("sst_sweep.state") == (long)content_get_serialized_size(),
       "sweep: the state not written");
   for (i = 0; i < 7; i++)
      filestream_delete(swept[i]);
   for (i = 0; i < 5; i++)
      filestream_delete(finals[i]);
   filestream_delete(missing);
   filestream_delete(newer);
   filestream_delete(thumb);
   filestream_delete(other);
}

/* -----------------------------------------------------------------
 * undo_save_write_fails: an Undo Save whose write fails keeps the
 * state it would have put back, and a second Undo puts it back.
 * ----------------------------------------------------------------- */
static void test_undo_save_write_fails(bool threaded)
{
   const char *path = "sst_undo_fails.state";
   void   *was      = NULL, *over = NULL;
   int64_t n_was    = -1, n_over = -2;
   int     spins;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   core_fill(3 * TEST_SAVE_STATE_CHUNK + 5);
   content_save_state(path, true);
   threaded ? pump_threaded() : pump(1000);
   if (!filestream_read_file(path, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x77, core_len);
   content_save_state(path, true);
   threaded ? pump_threaded() : pump(1000);
   if (!filestream_read_file(path, &over, &n_over))
      n_over = -2;

   /* the undo's own file is not moved into place */
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   okf(content_undo_save_state(), "undo fails: the undo is pushed");
   /* Waits without syncing with the worker, so TSan sees any
    * undo_save_buf access the worker makes */
   for (spins = 0; threaded && spins < 100
         && content_undo_save_buf_is_empty(); spins++)
      retro_sleep(1);
   threaded ? pump_threaded() : pump(1000);
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(n_over > 0 && !written_into(path, over, n_over),
       "undo fails: the slot keeps the save");
   okf(!content_undo_save_buf_is_empty(),
       "undo fails: the state it would put back is kept");
   okf(content_undo_save_state(), "undo fails: a second Undo is taken");
   threaded ? pump_threaded() : pump(1000);
   okf(n_was > 0 && !written_into(path, was, n_was),
       "undo fails: the second Undo puts the state back");
   okf(content_undo_save_buf_is_empty(),
       "undo fails: then nothing is left to undo");

   free(was);
   free(over);
   filestream_delete(path);
   filestream_delete("sst_undo_fails.state.tmp");
}

/* -----------------------------------------------------------------
 * A backup read counts against Undo Save until it is through: also
 * one the reset discards while held, and one pushed through
 * content_load_state().
 * ----------------------------------------------------------------- */
static void test_undo_save_count(void)
{
   const char *path = "sst_undo_count.state";
   void   *before   = NULL;
   int64_t n_before = -1;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   content_save_state(path, true);
   pump(1000);

   /* a save's backup read held behind a load, then discarded */
   clock_step = TEST_TICK_BUDGET_US;
   content_load_state(path, false, false);
   task_queue_check();
   memset(core_mem, 0xAA, core_len);
   content_save_state(path, true);
   okf(content_undo_save_buf_in_use(), "undo count: the backup read is held");
   content_reset_savestate_backups();
   pump(1000);
   clock_step = 0;
   okf(!content_undo_save_buf_in_use(),
       "undo count: the discarded one is let go");

   if (!filestream_read_file(path, &before, &n_before))
      n_before = -1;
   memset(core_mem, 0xBB, core_len);
   content_save_state(path, true);
   pump(1000);
   okf(content_undo_save_state(), "undo count: Undo Save is taken after it");
   pump(1000);
   okf(n_before > 0 && !written_into(path, before, n_before),
       "undo count: and puts back the state from before the save");

   content_load_state(path, true, false);
   okf(content_undo_save_buf_in_use(),
       "undo count: a backup read through content_load_state() counts");
   pump(1000);
   okf(!content_undo_save_buf_in_use(),
       "undo count: and is let go once read");
   free(before);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * Undo Save pressed while a task that frees or replaces its buffer
 * runs is turned away. Held behind the task, it wrote its buffer into
 * the slot after the task had freed it: here the first of two undos
 * in a row, below the backup read of a save over the slot.
 * ----------------------------------------------------------------- */
static void test_undo_save_twice(void)
{
   const char *path = "sst_undo_twice.state";
   void   *was      = NULL;
   int64_t n_was    = -1;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   content_save_state(path, true);
   pump(1000);
   if (!filestream_read_file(path, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x66, core_len);
   content_save_state(path, true);
   pump(1000);

   /* the first undo still writing */
   clock_step = TEST_TICK_BUDGET_US;
   okf(content_undo_save_state(), "undo twice: the first is pushed");
   task_queue_check();
   okf(!content_undo_save_state(),
       "undo twice: the second, while the first writes, is turned away");
   pump(1000);
   okf(!queue_busy(), "undo twice: the queue drains");
   okf(n_was > 0 && !written_into(path, was, n_was),
       "undo twice: the slot holds the state from before the save");
   okf(!content_undo_save_state(),
       "undo twice: a retry finds the save already undone");
   pump(1000);
   okf(n_was > 0 && !written_into(path, was, n_was),
       "undo twice: and the slot still holds it");
   clock_step = 0;
   free(was);
   filestream_delete(path);
}

static void test_undo_save_during_backup(void)
{
   const char *path  = "sst_undo_backup.state";
   const char *ref   = "sst_undo_backup_ref.state";
   void   *before    = NULL, *last = NULL;
   int64_t n_before  = -1, n_last = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   filestream_delete(ref);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   content_save_state(path, true);
   pump(1000);
   /* what the save in flight below writes */
   memset(core_mem, 0x88, core_len);
   content_save_state(ref, true);
   pump(1000);
   if (!filestream_read_file(ref, &last, &n_last))
      n_last = -2;
   memset(core_mem, 0x77, core_len);
   content_save_state(path, true);
   pump(1000);
   if (!filestream_read_file(path, &before, &n_before))
      n_before = -1;

   /* the next save's backup read of the slot still running */
   clock_step = TEST_TICK_BUDGET_US;
   memset(core_mem, 0x88, core_len);
   content_save_state(path, true);
   task_queue_check();
   okf(content_load_state_in_progress(NULL),
       "undo during save: the backup read is in flight");
   okf(!content_undo_save_state(),
       "undo during save: Undo Save is turned away");
   pump(1000);
   okf(!queue_busy(), "undo during save: the queue drains");
   okf(n_last > 0 && !written_into(path, last, n_last),
       "undo during save: the slot holds the save");
   okf(content_undo_save_state(), "undo during save: a retry is taken");
   pump(1000);
   okf(n_before > 0 && !written_into(path, before, n_before),
       "undo during save: and puts back the state from before it");
   clock_step = 0;
   free(before);
   free(last);
   filestream_delete(path);
   filestream_delete(ref);
}

/* -----------------------------------------------------------------
 * A save over a slot that backs nothing up (its backup read fails, or
 * the core turned undo off) leaves nothing to undo: the buffer holds
 * the file from before an earlier save, an older state.
 * ----------------------------------------------------------------- */
static void test_undo_save_not_backed_up(void)
{
   const char *path = "sst_undo_stale.state";
   int k;

   for (k = 0; k < 2; k++)
   {
      void   *last   = NULL;
      int64_t n_last = -1;

      frontend_reset();
      content_reset_savestate_backups();
      filestream_delete(path);
      core_fill(4096);
      content_save_state(path, true);
      pump(1000);
      memset(core_mem, 0x33, core_len);
      content_save_state(path, true);
      pump(1000);

      memset(core_mem, 0x44, core_len);
      if (k)
         set_save_state_disable_undo(true);
      content_save_state(path, true);
      /* the backup read finds no file */
      if (!k)
         filestream_delete(path);
      pump(1000);
      set_save_state_disable_undo(false);
      if (!filestream_read_file(path, &last, &n_last))
         n_last = -1;

      okf(content_undo_save_buf_is_empty(),
          k ? "undo stale: after a save with undo off, nothing to undo"
            : "undo stale: after a failed backup read, nothing to undo");
      okf(!content_undo_save_state(),
          k ? "undo stale: undo off, the undo is refused"
            : "undo stale: failed read, the undo is refused");
      pump(1000);
      okf(n_last > 0 && !written_into(path, last, n_last),
          k ? "undo stale: undo off, the slot keeps the last save"
            : "undo stale: failed read, the slot keeps the last save");
      free(last);
   }
   filestream_delete(path);
}

static void test_pending_file_ownership(void)
{
   char paths[6][64];
   unsigned i;
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   for (i = 0; i < 6; i++)
   {
      bool accepted;
      snprintf(paths[i], sizeof(paths[i]), "sst_pending%u.state", i);
      filestream_delete(paths[i]);
      accepted = content_save_state(paths[i], true);
      okf(accepted == (i < 5), "pending: admission reaches the held-task limit");
      okf(content_state_file_in_use(paths[i]) == accepted,
            "pending: ownership includes accepted work only");
   }
   content_reset_savestate_backups();
   okf(content_state_file_in_use(paths[0]),
         "pending: resetting held work preserves the active file");
   for (i = 1; i < 6; i++)
      okf(!content_state_file_in_use(paths[i]),
            "pending: discarded and refused work owns no file");
   task_queue_reset();
   pump(1000);
   okf(!content_state_file_in_use(paths[0]),
         "pending: the cancelled active task releases its file");
   filestream_delete(paths[0]);
}

struct prune_fixture
{
   const char *path;
   bool explicit_load;
};

static void prune_queued_backup_cb(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   struct prune_fixture *fixture = (struct prune_fixture*)user_data;
   (void)task; (void)task_data;
   okf(!error, "queued: the preceding save committed");
   okf(content_state_file_in_use(fixture->path) == fixture->explicit_load,
         "queued: only a required consumer prevents retention");
   if (!fixture->explicit_load)
      filestream_delete(fixture->path);
}

static void test_pruned_queued_backup(void)
{
   unsigned explicit_load;
   const char *preceding = "sst_preceding.state";
   const char *older = "sst_older_backup.state";
   struct prune_fixture fixture = {"sst_queued.state", false};
   for (explicit_load = 0; explicit_load < 2; explicit_load++)
   {
      frontend_reset();
      content_reset_savestate_backups();
      core_fill(3 * TEST_SAVE_STATE_CHUNK);
      fixture.explicit_load = explicit_load != 0;
      filestream_delete(preceding);
      filestream_delete(fixture.path);
      filestream_delete(older);
      memset(core_mem, 0x11, core_len);
      content_save_state(fixture.path, true);
      pump(1000);
      /* A skipped backup leaves this earlier undo entry intact. */
      memset(core_mem, 0x22, core_len);
      content_save_state(older, true);
      pump(1000);
      memset(core_mem, 0x33, core_len);
      content_save_state(older, true);
      pump(1000);
      content_save_state_notify(preceding, true, prune_queued_backup_cb, &fixture);
      memset(core_mem, 0x66, core_len);
      told_calls = load_errors = 0;
      okf(content_save_state_notify(fixture.path, true, told_cb, NULL),
            "queued: the overwrite waits behind the preceding save");
      if (fixture.explicit_load)
      {
         stub_video.frame_count = 1;
         okf(content_load_state(fixture.path, false, false),
               "queued: an explicit load waits for that overwrite");
      }
      memset(core_mem, 0x88, core_len);
      pump(10000);
      okf(told_calls == 1 && !told_error && !load_errors,
            "queued: optional pruning produces no failed backup read");
      if (fixture.explicit_load)
      {
         okf(content_load_state_in_progress(NULL)
               && content_state_file_in_use(fixture.path)
               && core_mem[0] == 0x88,
               "queued: the load still owns the file before frame two");
         stub_video.frame_count = 2;
         pump(1000);
         okf(!content_load_state_in_progress(NULL)
               && core_mem[0] == 0x66 && core_mem[core_len - 1] == 0x66,
               "queued: frame two loads the completed overwrite");
      }
      memset(core_mem, 0x88, core_len);
      content_load_state(fixture.path, false, false);
      pump(1000);
      okf(core_mem[0] == 0x66 && core_mem[core_len - 1] == 0x66,
            "queued: the actual consumer receives the queued save");
      /* Undo Save reverts only the last save: one that replaced
       * nothing leaves nothing to undo */
      okf(content_undo_save_state() == fixture.explicit_load,
            "queued: only the pinned overwrite's backup is undoable");
      pump(1000);
      memset(core_mem, 0x88, core_len);
      content_load_state(fixture.explicit_load ? fixture.path : older, false, false);
      pump(1000);
      okf(core_mem[0] == (fixture.explicit_load ? 0x11 : 0x33)
            && core_mem[core_len - 1] == core_mem[0],
            "queued: undo restores the pinned backup; older keeps its save");
      memset(core_mem, 0x88, core_len);
      content_load_state(fixture.explicit_load ? older : fixture.path, false, false);
      pump(1000);
      okf(core_mem[0] == (fixture.explicit_load ? 0x33 : 0x66)
            && core_mem[core_len - 1] == core_mem[0],
            "queued: undo leaves the other file's completed save intact");
   }
   filestream_delete(preceding);
   filestream_delete(fixture.path);
   filestream_delete(older);
}

struct cycle_result
{
   unsigned calls;
   unsigned errors;
};

static void cycle_done(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   struct cycle_result *result = (struct cycle_result*)user_data;
   (void)task; (void)task_data;
   result->calls++;
   if (error)
      result->errors++;
}

static void drain_states(bool threaded)
{
   if (threaded)
      pump_threaded();
   else
      pump(20000);
   okf(!queue_busy() && !content_save_state_in_progress(NULL)
         && !content_load_state_in_progress(NULL),
         "cycles: tasks and both pending counts drain");
}

static void failed_conversion_cb(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   told_cb(task, task_data, user_data, error);
   calloc_fail_big = 0;
}

static void prune_and_fail_cb(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   prune_queued_backup_cb(task, task_data, user_data, error);
   calloc_fail_big = 1;
}

static void test_queued_conversion_failure(void)
{
   const char *first = "sst_conversion_first.state";
   const char *other = "sst_conversion_other.state";
   struct prune_fixture fixture = {"sst_conversion_target.state", false};
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   content_save_state(fixture.path, true);
   pump(1000);
   content_save_state_notify(first, true, prune_and_fail_cb, &fixture);
   told_calls = 0;
   okf(content_save_state_notify(fixture.path, true, failed_conversion_cb, NULL),
         "conversion: the overwrite is held before allocation fails");
   memset(core_mem, 0x77, core_len);
   okf(content_save_state(other, true), "conversion: an unrelated save is held");
   drain_states(false);
   okf(told_calls == 1 && told_error && !calloc_fail_big,
         "conversion: the failed transition reports once and clears the injection");
   okf(!content_state_file_in_use(fixture.path),
         "conversion: the failed transition releases ownership");
   memset(core_mem, 0x88, core_len);
   content_load_state(other, false, false);
   drain_states(false);
   okf(core_mem[0] == 0x77 && core_mem[core_len - 1] == 0x77,
         "conversion: unrelated saved bytes still reach the consumer");
   okf(content_save_state(fixture.path, true), "conversion: the failed target retries");
   drain_states(false);
   okf(file_size(fixture.path) > 0, "conversion: the retry writes its file");
   filestream_delete(first);
   filestream_delete(other);
   filestream_delete(fixture.path);
}

static void test_state_task_cycles(bool threaded)
{
   const char *path = "sst_cycles.state";
   const char *other = "sst_cycles_other.state";
   struct cycle_result result;
   unsigned round;
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK + 17);
   set_save_state_in_background(false);
   filestream_delete(path);
   filestream_delete(other);
   clock_step = TEST_TICK_BUDGET_US;
   for (round = 0; round < 64; round++)
   {
      uint8_t value = (uint8_t)(round + 1);
      memset(&result, 0, sizeof(result));
      memset(core_mem, value, core_len);
      okf(content_save_state_notify(path, true, cycle_done, &result),
            "cycles: a new or overwritten save is accepted");
      okf(content_load_state_notify(path, false, false, cycle_done, &result),
            "cycles: a load behind the save is accepted");
      okf(content_load_state_in_progress(NULL),
            "cycles: the load is pending before callbacks run");
      okf(content_save_state_notify(other, true, cycle_done, &result),
            "cycles: another save is accepted behind the load");
      memset(core_mem, 0xa5, core_len);
      drain_states(threaded);
      okf(result.calls == 3 && result.errors == 0,
            "cycles: each accepted request completes once");
      okf(core_mem[0] == value && core_mem[core_len - 1] == value,
            "cycles: the load consumes the preceding save's bytes");
      okf(!content_state_file_in_use(path) && !content_state_file_in_use(other),
            "cycles: completed requests release both files");
      if (round % 8 == 7)
         content_reset_savestate_backups();
   }
   filestream_delete(path);
   filestream_delete(other);
}

static void test_close_with_pending_load(bool threaded)
{
   const char *path = "sst_close_held.state";
   struct cycle_result result = {0, 0};
   frontend_reset();
   core_fill(32 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   clock_step = TEST_TICK_BUDGET_US;
   okf(content_save_state_notify(path, true, cycle_done, &result),
         "close: the save is accepted");
   okf(content_load_state_notify(path, false, false, cycle_done, &result),
         "close: a load is accepted behind it");
   okf(content_save_state_in_progress(NULL) && content_load_state_in_progress(NULL),
         "close: both requests are pending before the close waits");
   content_wait_for_load_state_task();
   content_wait_for_save_state_task();
   drain_states(threaded);
   okf(result.calls == 2 && !result.errors,
         "close: the close waits complete the save and its held load");
   content_reset_savestate_backups();
   okf(!content_state_file_in_use(path), "close: the closed content owns no file");
   filestream_delete(path);
   test_state_task_cycles(threaded);
}

static void test_close_after_backup(bool threaded)
{
   const char *path = "sst_close_backup.state";
   struct cycle_result result = {0, 0};
   frontend_reset();
   core_fill(32 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   memset(core_mem, 0x11, core_len);
   content_save_state(path, true);
   drain_states(threaded);
   memset(core_mem, 0x22, core_len);
   clock_step = TEST_TICK_BUDGET_US;
   okf(content_save_state_notify(path, true, cycle_done, &result),
         "close backup: the overwrite is accepted");
   okf(content_load_state_in_progress(NULL),
         "close backup: its backup is pending before the waits");
   content_wait_for_load_state_task();
   content_wait_for_save_state_task();
   okf(!content_save_state_in_progress(NULL) && !content_load_state_in_progress(NULL),
         "close backup: both waits include the chained write");
   okf(result.calls == 1 && !result.errors,
         "close backup: the write completed before the core could close");
   memset(core_mem, 0x33, core_len);
   content_load_state(path, false, false);
   drain_states(threaded);
   okf(core_mem[0] == 0x22 && core_mem[core_len - 1] == 0x22,
         "close backup: the consumer receives the completed replacement");
   content_reset_savestate_backups();
   filestream_delete(path);
}

static void test_task_failure_recovery(bool threaded)
{
   const char *path = "sst_recovery.state";
   const char *missing = "sst_absent_review_directory/state";
   struct cycle_result result;
   unsigned attempt, allocation;
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   assert(!path_is_valid("sst_absent_review_directory"));
   okf(content_save_state(path, true), "recovery: the initial save is accepted");
   drain_states(threaded);
   for (attempt = 0; attempt < 2; attempt++)
   {
      memset(&result, 0, sizeof(result));
      okf(content_save_state_notify(missing, true, cycle_done, &result),
            "recovery: the write which will fail is accepted");
      okf(content_load_state_notify(path, false, false, cycle_done, &result),
            "recovery: an unrelated load is accepted after it");
      drain_states(threaded);
      okf(result.calls == 2 && result.errors == 1,
            "recovery: the write fails once and the unrelated load succeeds");
      for (allocation = 0; allocation < 2; allocation++)
      {
         memset(core_mem, 0x44, core_len);
         alloc_fail_at_push = (int)allocation + 1;
         okf(!content_save_state(path, true) && !alloc_fail_at_push,
               "recovery: each overwrite allocation failure refuses the request");
         okf(!content_save_state_in_progress(NULL)
               && !content_load_state_in_progress(NULL)
               && !content_state_file_in_use(path),
               "recovery: a refused overwrite owns no task or file");
         okf(content_load_state(path, false, false),
               "recovery: the earlier disk save remains loadable");
         drain_states(threaded);
         okf(core_mem[0] == 7
               && core_mem[core_len - 1] == (uint8_t)((core_len - 1) * 31u + 7u),
               "recovery: the consumer receives the earlier disk save's bytes");
      }
      okf(content_save_state(path, true), "recovery: a later save is accepted");
      drain_states(threaded);
   }
   filestream_delete(path);
}

static void test_ram_flush_retry(bool threaded)
{
   const char *path = "sst_ram_flush.state";
   frontend_reset();
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   memset(core_mem, 0x11, core_len);
   filestream_delete(path);
   okf(content_save_state(path, true), "RAM: an existing disk save is created");
   drain_states(threaded);
   memset(core_mem, 0x22, core_len);
   okf(content_save_state_to_ram() && content_ram_state_pending(),
         "RAM: a new snapshot is pending in memory");
   okf(!content_ram_state_to_file("sst_absent_review_directory/state", false)
         && content_ram_state_pending(),
         "RAM: a failed flush preserves the pending snapshot");
   memset(core_mem, 0x33, core_len);
   content_load_state(path, false, false);
   drain_states(threaded);
   okf(core_mem[0] == 0x11 && core_mem[core_len - 1] == 0x11,
         "RAM: the earlier disk save still reaches the consumer");
   stub_settings.uints.save_file_compression = SAVE_FILE_COMPRESSION_STANDARD;
   okf(content_ram_state_to_file(path, false) && !content_ram_state_pending(),
         "RAM: retry commits the pending snapshot");
   content_load_state(path, false, false);
   drain_states(threaded);
   okf(core_mem[0] == 0x22 && core_mem[core_len - 1] == 0x22,
         "RAM: the actual consumer receives the retried snapshot");
   filestream_delete(path);
}

#ifdef HAVE_COMPRESSION
/* -----------------------------------------------------------------
 * 13. Undo puts back the file a save replaced, as it was.
 *
 *     A save over a slot first keeps the file there, for undo. That
 *     backup used to be read through rzip - the old state inflated -
 *     and an undo wrote it back through rzip again, deflated afresh
 *     under whatever the compression setting had since become. It is
 *     now the file's own bytes, read and written back as they are:
 *     nothing inflated on every save over a slot, nothing deflated on
 *     undo, and the slot comes back as it was. The setting is turned
 *     between the save and the one over it, both ways, so a backup
 *     that went through rzip would come back in the other form.
 * ----------------------------------------------------------------- */
static void test_undo_save_restores_file(bool threaded)
{
   const char *path = "sst_undo_file.state";
   int z;

   for (z = 0; z < 2; z++)
   {
      void   *was = NULL, *over = NULL, *back = NULL;
      int64_t n_was = -1, n_over = -2, n_back = -3;

      frontend_reset();
      filestream_delete(path);
      core_fill(3 * TEST_SAVE_STATE_CHUNK + 123);
      stub_settings.bools.savestate_file_compression = z;
      content_save_state(path, true);
      drain_states(threaded);
      if (!filestream_read_file(path, &was, &n_was))
         n_was = -1;

      stub_settings.bools.savestate_file_compression = !z;
      memset(core_mem, 0x5A, core_len);
      content_save_state(path, true);
      drain_states(threaded);
      if (!filestream_read_file(path, &over, &n_over))
         n_over = -2;
      okf(n_over > 0 && (n_over != n_was || memcmp(was, over, (size_t)n_was)),
          z ? "a plain save over a compressed slot replaces it"
            : "a compressed save over a plain slot replaces it");

      okf(content_undo_save_state(), "the undo of that save is pushed");
      okf(content_state_file_in_use(path) && content_save_state_in_progress(NULL),
            "undo owns its file before completion");
      drain_states(threaded);
      okf(!content_state_file_in_use(path), "undo releases its completed file");
      if (!filestream_read_file(path, &back, &n_back))
         n_back = -3;
      okf(n_was > 0 && n_back == n_was && !memcmp(was, back, (size_t)n_was),
          z ? "undo puts the compressed slot back byte for byte"
            : "undo puts the plain slot back byte for byte");

      free(was);
      free(over);
      free(back);
   }
   filestream_delete(path);
}
#endif

/* -----------------------------------------------------------------
 * The user's state loads (a file: hotkey, menu, entry slot, auto-load,
 * the network command; Undo Load; a load from RAM) ask for a flush
 * that owes a before-state-load copy, and put the save items back. The
 * backup load of a slot about to be saved over, a failed read, and the
 * direct unserialize run-ahead, rewind, netplay and replays use do not.
 * ----------------------------------------------------------------- */
static void test_state_load_kinds(void)
{
   const char *path = "sst_kinds.state";
   size_t sz        = 4096;
   void *buf        = NULL;
   int64_t len      = 0;
   const int bsl    = 1 << SAVE_BACKUP_BEFORE_STATE_LOAD;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   content_save_state(path, true);
   pump(1000);
   flushes      = 0;
   flushes_owed = 0;
   backs_armed  = 0;
   backs_put    = 0;

   content_load_state(path, false, false);
   pump(1000);
   okf(flushes == 1 && flushes_owed == bsl,
         "kinds: a load from a file asks one before-state-load flush");
   content_load_state(path, false, true);
   pump(1000);
   okf(flushes == 2, "kinds: the auto-load and entry-slot form flushes");
   okf(content_undo_load_state() && flushes == 3, "kinds: Undo Load flushes");
   okf(content_save_state_to_ram() && content_load_state_from_ram()
         && flushes == 4, "kinds: a load from RAM flushes");
   okf(backs_armed == 4 && backs_put == 4 && !backs_game,
         "kinds: the user's loads do not put the items back once each");

   content_save_state(path, true);
   pump(1000);
   okf(flushes == 4, "kinds: the backup load before a save flushed");
   content_load_state("sst_kinds_missing.state", false, false);
   pump(1000);
   okf(flushes == 4, "kinds: a load that read nothing flushed");
   okf(filestream_read_file(path, &buf, &len)
         && content_deserialize_state(buf, (size_t)len) && flushes == 4,
         "kinds: a direct unserialize flushed");
   okf(backs_armed == 4 && backs_put == 4,
         "kinds: other loads put the items back");
   free(buf);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * A load that puts save RAM back (block_sram_overwrite: from a file
 * and Undo Load) rolls it back no further and flushes the save items
 * alone; a load from RAM does not put it back. Undo Load with nothing to undo flushes nothing.
 * ----------------------------------------------------------------- */
static void test_state_load_guards(void)
{
   const char *path = "sst_guards.state";
   size_t sz        = 4096;
   const int bsl    = 1 << SAVE_BACKUP_BEFORE_STATE_LOAD;

   frontend_reset();
   core_fill(sz);
   filestream_delete(path);
   content_reset_savestate_backups();
   flushes = 0;
   content_undo_load_state();
   okf(flushes == 0, "guards: Undo Load with nothing to undo flushed");

   content_save_state(path, true);
   pump(1000);
   stub_settings.bools.block_sram_overwrite = true;
   flushes           = 0;
   flushes_owed      = 0;
   item_flushes      = 0;
   item_flushes_owed = 0;
   content_load_state(path, false, false);
   pump(1000);
   okf(flushes == 0, "guards: a blocked load from a file flushed");
   okf(item_flushes == 1 && item_flushes_owed == bsl,
         "guards: a blocked load from a file owes the items no copy");
   okf(backs_game, "guards: a blocked load puts no per-game item back");
   okf(content_undo_load_state() && flushes == 0,
         "guards: a blocked Undo Load flushed");
   okf(item_flushes == 2, "guards: a blocked Undo Load owes the items no copy");
   okf(content_save_state_to_ram() && content_load_state_from_ram()
         && flushes == 1 && flushes_owed == bsl,
         "guards: a load from RAM owes its copy, blocked or not");
   stub_settings.bools.block_sram_overwrite = false;
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * Undo Save State writing the slot back, and a RAM state written to
 * its file, each count as one save write, as cloud sync's copies
 * watch for.
 * ----------------------------------------------------------------- */
static void test_writes_counted(void)
{
   const char *path     = "sst_writes.state";
   const char *ram_path = "sst_writes_ram.state";

   frontend_reset();
   core_fill(4096);
   filestream_delete(path);
   filestream_delete(ram_path);
   content_save_state(path, true);
   pump(1000);
   memset(core_mem, 0x5A, core_len);
   content_save_state(path, true);
   pump(1000);
   save_writes = 0;
   okf(content_undo_save_state(), "writes: the undo of a save is pushed");
   pump(1000);
   okf(save_writes == 1, "writes: Undo Save State counts as a save write");

   okf(content_save_state_to_ram(), "writes: a state is kept in RAM");
   save_writes = 0;
   okf(content_ram_state_to_file(ram_path, false) && save_writes == 1,
         "writes: a RAM state written to file counts as a save write");
   filestream_delete(path);
   filestream_delete(ram_path);
}

/* -----------------------------------------------------------------
 * Automatic state saves: the interval counts from the auto-load, and
 * an .auto the session wanted and did not load goes to the backups
 * before the first write over it.
 * ----------------------------------------------------------------- */
/* Not-loaded copies in @dir holding @want; NULL @want: any content */
static unsigned auto_backups_in(const char *dir, const char *want,
      enum save_backup_reason reason)
{
   unsigned i, n = 0;
   struct string_list *list;
   struct save_backup_name name;

   if (!(list = dir_list_new(dir, NULL, false, true, false, false)))
      return 0;
   for (i = 0; i < list->size; i++)
   {
      void   *data = NULL;
      int64_t len  = 0;
      if (     save_backups_parse(path_basename(list->elems[i].data), &name)
            && name.reason == reason
            && (  !want
               || (  filestream_read_file(list->elems[i].data, &data, &len)
                  && len == (int64_t)strlen(want)
                  && !memcmp(data, want, (size_t)len))))
         n++;
      free(data);
   }
   dir_list_free(list);
   return n;
}

static unsigned auto_backups(const char *auto_path, const char *want)
{
   char dir[PATH_MAX_LENGTH];
   if (!save_backups_dir(dir, sizeof(dir), auto_path))
      return 0;
   return auto_backups_in(dir, want, SAVE_BACKUP_NOT_LOADED);
}

static unsigned session_backups(const char *auto_path, const char *want)
{
   char dir[PATH_MAX_LENGTH];
   if (!save_backups_dir(dir, sizeof(dir), auto_path))
      return 0;
   return auto_backups_in(dir, want, SAVE_BACKUP_PREVIOUS_SESSION);
}

static void auto_state_clear(const char *dir)
{
   unsigned i;
   char backups[PATH_MAX_LENGTH];
   struct string_list *list;
   fill_pathname_join(backups, dir, "backups", sizeof(backups));
   if ((list = dir_list_new(backups, NULL, false, true, false, false)))
   {
      for (i = 0; i < list->size; i++)
         filestream_delete(list->elems[i].data);
      dir_list_free(list);
   }
   filestream_delete(backups);
   if ((list = dir_list_new(dir, NULL, false, true, false, false)))
   {
      for (i = 0; i < list->size; i++)
         filestream_delete(list->elems[i].data);
      dir_list_free(list);
   }
   filestream_delete(dir);
}

static void test_auto_state(void)
{
   const char *dir  = "sst_auto";
   const char *path = "sst_auto/Game.state.auto";
   const char *auto_slot = "save_state_io_test_auto_-1.state";

   frontend_reset();
   core_fill(TEST_SAVE_STATE_CHUNK);
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   save_backups_set_roots(NULL, dir, NULL, NULL, NULL, NULL, "Core");

   /* interval_after_autoload: from the auto-load on, a whole interval */
   stub_settings.uints.savestate_automatic_interval = 1;
   okf(!content_save_state_automatic(10000000),
       "auto state: no interval save before the auto-load");
   stub_runloop.auto_state_save_ready = true;
   okf(!content_save_state_automatic(10500000),
       "auto state: none until an interval after it");
   okf(content_save_state_automatic(11000000) && file_size(auto_slot) > 0,
       "auto state: one an interval after it");
   filestream_delete(auto_slot);

   /* the next content, its auto-load skipped before any frame: the
    * interval counts from its first frame, not the last content's */
   stub_runloop.auto_state_interval_started = false;
   okf(!content_save_state_automatic(20000000),
       "auto state: skipped, no interval save on the first frame");
   okf(!content_save_state_automatic(20500000),
       "auto state: skipped, none until an interval after it");
   okf(content_save_state_automatic(21000000) && file_size(auto_slot) > 0,
       "auto state: skipped, one an interval after it");
   filestream_delete(auto_slot);

   /* auto_not_loaded_backed_up */
   stub_runloop.auto_state_owned           = false;
   stub_runloop.auto_state_wanted          = true;
   filestream_write_file(path, "old", 3);
   okf(content_auto_save_state(path), "auto state: the save is written");
   okf(file_size(path) > (long)core_len, "auto state: holds the new state");
   okf(auto_backups(path, "old") == 1,
       "auto state: the unloaded one is in the backups, not-loaded");
   okf(content_auto_save_state(path) && auto_backups(path, NULL) == 1,
       "auto state: once a session");

   /* auto_load_turned_on: off at the load, on at the close */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned           = false;
   stub_runloop.auto_state_wanted          = false;
   stub_settings.bools.savestate_auto_load = true;
   filestream_write_file(path, "old", 3);
   okf(content_auto_save_state(path) && file_size(path) > (long)core_len,
       "auto state: turned on, the save is written");
   okf(auto_backups(path, "old") == 1,
       "auto state: turned on, the unloaded one is in the backups");
   okf(content_auto_save_state(path) && auto_backups(path, NULL) == 1,
       "auto state: turned on, once a session");
   stub_settings.bools.savestate_auto_load = false;

   /* loaded (the core may have ignored it), or Auto Load State off:
    * copied before the session's first automatic save over it */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   stub_runloop.auto_state_wanted = false;
   stub_runloop.auto_state_kept  = false;
   filestream_write_file(path, "old", 3);
   okf(content_auto_save_state(path) && session_backups(path, "old") == 1
         && auto_backups(path, NULL) == 0,
       "auto state: copied without Auto Load State");
   stub_runloop.auto_state_owned = true;
   stub_runloop.auto_state_wanted = true;
   stub_runloop.auto_state_kept  = false;
   filestream_write_file(path, "old2", 4);
   okf(content_auto_save_state(path) && session_backups(path, "old2") == 1,
       "auto state: the one loaded is copied");
   filestream_write_file(path, "old3", 4);
   okf(content_auto_save_state(path) && session_backups(path, NULL) == 2,
       "auto state: the one loaded, once a session");
   stub_runloop.auto_state_kept  = false;
   filestream_write_file(path, "old2", 4);
   okf(content_auto_save_state(path) && session_backups(path, NULL) == 2,
       "auto state: the one loaded, not when a copy holds it");
   stub_runloop.auto_state_kept  = false;
   okf(content_auto_save_state(path) && session_backups(path, NULL) == 2
         && stub_runloop.auto_state_kept,
       "auto state: not when it holds the state written");
   filestream_write_file(path, "old4", 4);
   okf(content_auto_save_state(path) && session_backups(path, NULL) == 2,
       "auto state: none later in a session it held the state");

   /* no backups folder to keep it in: the unloaded one stays */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   filestream_write_file("sst_auto/backups", "file", 4);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   okf(!content_auto_save_state(path) && file_size(path) == 3,
       "auto state: not kept, not written over");
   stub_runloop.auto_state_owned = true;
   stub_runloop.auto_state_kept  = false;
   okf(!content_auto_save_state(path) && file_size(path) == 3,
       "auto state: the one loaded not kept, not written over");

   auto_state_clear(dir);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

static void deep_rm(const char *dir)
{
   unsigned i;
   struct string_list *list = dir_list_new(dir, NULL, true, true, false,
         false);
   for (i = 0; list && i < list->size; i++)
   {
      if (path_is_directory(list->elems[i].data))
         deep_rm(list->elems[i].data);
      else
         filestream_delete(list->elems[i].data);
   }
   if (list)
      dir_list_free(list);
   path_rmdir(dir);
}

/* auto_not_loaded_no_room: an .auto so deep that no copy name fits in
 * its backups is set aside in its own folder in <config>/recovery */
static void test_auto_state_no_room(void)
{
   unsigned k;
   size_t _len;
   static char path[PATH_MAX_LENGTH], dir[PATH_MAX_LENGTH];
   static char held[PATH_MAX_LENGTH];

   frontend_reset();
   core_fill(TEST_SAVE_STATE_CHUNK);
   deep_rm("sst_deep");
   deep_rm("sst_deepcfg");
   _len = strlcpy(path, "sst_deep", sizeof(path));
   for (k = 0; k < 9; k++)
   {
      path[_len++] = '/';
      memset(path + _len, 'd', 220);
      _len        += 220;
      path[_len]   = '\0';
   }
   path_mkdir(path);
   strlcpy(path + _len, "/Game.state.auto", sizeof(path) - _len);
   snprintf(dir, sizeof(dir), "sst_deepcfg/recovery/%08lx", (unsigned long)
         encoding_crc32(0, (const uint8_t*)path, strlen(path)));
   save_backups_set_roots(NULL, "sst_deep", NULL, NULL, "sst_deepcfg", NULL,
         "Core");
   stub_runloop.auto_state_owned  = false;
   stub_runloop.auto_state_wanted = true;
   filestream_write_file(path, "old", 3);
   okf(content_auto_save_state(path) && file_size(path) > (long)core_len,
       "auto state: no room, the save is written");
   okf(auto_backups_in(dir, "old", SAVE_BACKUP_NOT_LOADED) == 1,
       "auto state: no room, the unloaded one is in its recovery folder");

   /* the new one not moved in: the old one back from there */
   deep_rm("sst_deepcfg");
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   okf(!content_auto_save_state(path) && file_size(path) == 3
         && auto_backups_in(dir, NULL, SAVE_BACKUP_NOT_LOADED) == 0,
       "auto state: no room, a failed finish puts it back from there");
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);

   /* held beside it: its task copies it there */
   deep_rm("sst_deepcfg");
   save_backups_held_name(held, sizeof(held), path, 1);
   filestream_write_file(held, "held", 4);
   content_auto_state_keep(path);
   pump(100);
   okf(auto_backups_in(dir, "held", SAVE_BACKUP_NOT_LOADED) == 1,
       "auto state: no room, a held one is copied to its recovery folder");
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   deep_rm("sst_deep");
   deep_rm("sst_deepcfg");
}

/* auto_state_close_synced: the close's Auto save, the move of an
 * unloaded .auto it makes and the RAM state written at a close are on
 * the disk when they return; the interval's Auto save is not synced */
static void test_auto_state_close_synced(void)
{
   const char *dir  = "sst_auto";
   const char *path = "sst_auto/Game.state.auto";
   const char *ram  = "sst_auto/Game.state";
   unsigned syncs, dirs;
   bool failed;

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   save_backups_set_roots(NULL, dir, NULL, NULL, NULL, NULL, "Core");
   auto_slot_path = path;

   stub_settings.uints.savestate_automatic_interval = 1;
   stub_runloop.auto_state_save_ready = true;
   stub_runloop.auto_state_owned      = true;
   content_save_state_automatic(10000000);
   syncs = file_syncs;
   okf(     content_save_state_automatic(11000000)
         && file_size(path) > (long)core_len && file_syncs == syncs,
       "close synced: the interval's Auto save is not synced");

   stub_runloop.auto_state_owned  = false;
   stub_runloop.auto_state_wanted = true;
   filestream_write_file(path, "old", 3);
   syncs = file_syncs;
   dirs  = backups_syncs;
   okf(     content_auto_save_state(path) && auto_backups(path, "old") == 1
         && file_syncs == syncs + 1 && backups_syncs > dirs,
       "close synced: the close's Auto save, synced once, and its move");
   syncs = file_syncs;
   okf(content_auto_save_state(path) && file_syncs == syncs + 1,
       "close synced: over its own .auto, synced once");

   content_save_state_to_ram();
   syncs = file_syncs;
   okf(content_ram_state_to_file(ram, false) && file_syncs == syncs,
       "close synced: a RAM state written in play is not synced");
   content_save_state_to_ram();
   syncs = file_syncs;
   okf(content_ram_state_to_file(ram, true) && file_syncs == syncs + 1,
       "close synced: a RAM state written at a close is synced once");
   content_save_state_to_ram();
   filestream_write_file(ram, "old", 3);
   __atomic_store_n(&fail_syncs, 1, __ATOMIC_RELAXED);
   failed = !content_ram_state_to_file(ram, true);
   __atomic_store_n(&fail_syncs, 0, __ATOMIC_RELAXED);
   okf(     failed && filestream_matches_buf(ram, "old", 3)
         && file_size("sst_auto/Game.state.ram.tmp") < 0,
       "close synced: a failed sync of the RAM state leaves the old one");
   okf(content_ram_state_to_file(ram, true) && file_size(ram) > 3,
       "close synced: the RAM state not written is written next time");

   /* the new one synced before the unloaded one moves: a sync that
    * fails, or a power cut there, finds the old one in its slot */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   __atomic_store_n(&sync_slot_empty, 0, __ATOMIC_RELAXED);
   __atomic_store_n(&sync_slot, path, __ATOMIC_RELAXED);
   __atomic_store_n(&fail_syncs, 1, __ATOMIC_RELAXED);
   failed = !content_auto_save_state(path);
   __atomic_store_n(&fail_syncs, 0, __ATOMIC_RELAXED);
   __atomic_store_n(&sync_slot, NULL, __ATOMIC_RELAXED);
   okf(     failed && filestream_matches_buf(path, "old", 3)
         && auto_backups(path, NULL) == 0
         && !__atomic_load_n(&sync_slot_empty, __ATOMIC_RELAXED),
       "close synced: a failed sync leaves the unloaded one in its slot");

   auto_slot_path = NULL;
   content_reset_savestate_backups();
   auto_state_clear(dir);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* The "unsaved" recovery files of @path holding a whole state */
static unsigned unsaved_states(const char *path)
{
   char dir[PATH_MAX_LENGTH];
   unsigned i, n = 0;
   struct string_list *list;
   struct save_backup_name name;
   if (     !save_backups_dir(dir, sizeof(dir), path)
         || !(list = dir_list_new(dir, NULL, false, true, false, false)))
      return 0;
   for (i = 0; i < list->size; i++)
      if (     save_backups_parse(path_basename(list->elems[i].data), &name)
            && name.reason == SAVE_BACKUP_UNSAVED
            && file_size(list->elems[i].data) > (long)core_len)
         n++;
   dir_list_free(list);
   return n;
}

/* auto_state_close_fail_notice: an interval or close Auto save that
 * cannot be written keeps the old .auto and is shown once a session;
 * at a close the new state goes to a recovery file */
static void test_auto_state_close_fail_notice(void)
{
   const char *dir  = "sst_auto";
   const char *path = "sst_auto/Game.state.auto";
   char rec_dir[PATH_MAX_LENGTH];
   char want[PATH_MAX_LENGTH + 32];
   unsigned notices;

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   save_backups_set_roots(NULL, dir, NULL, NULL, NULL, NULL, "Core");
   auto_slot_path = path;
   filestream_write_file(path, "old", 3);

   stub_settings.uints.savestate_automatic_interval = 1;
   stub_runloop.auto_state_save_ready = true;
   stub_runloop.auto_state_owned      = true;
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   content_save_state_automatic(10000000);
   notices = notices_pushed;
   okf(     !content_save_state_automatic(11000000)
         && filestream_matches_buf(path, "old", 3) && notices_pushed == notices + 1
         && !unsaved_states(path),
       "close fail: the interval's failure is shown, the old one kept");
   okf(     !content_save_state_automatic(12000000)
         && notices_pushed == notices + 1,
       "close fail: shown once a session");

   /* the close, before the session's end resets: its recovery file is
    * shown all the same, by its folder, which Save Backups does not
    * list */
   save_backups_dir(rec_dir, sizeof(rec_dir), path);
   snprintf(want, sizeof(want), "marked Game.state.auto in %s", rec_dir);
   __atomic_store_n(&msg_marked, (int)MSG_STATE_WRITE_RECOVERED,
         __ATOMIC_RELAXED);
   okf(     !content_auto_save_state(path) && filestream_matches_buf(path, "old", 3)
         && unsaved_states(path) == 1 && notices_pushed == notices + 2,
       "close fail: the close's state goes to a recovery file, shown");
   if (!string_is_equal(notice_last, want))
      printf("  told \"%s\", want \"%s\"\n", notice_last, want);
   okf(string_is_equal(notice_last, want),
       "close fail: the recovery file's notice names its folder");
   __atomic_store_n(&msg_marked, (int)MSG_UNKNOWN, __ATOMIC_RELAXED);
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);

   auto_slot_path = NULL;
   content_reset_savestate_backups();
   auto_state_clear(dir);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* -----------------------------------------------------------------
 * manual_auto_slot_sets_aside: Save State to the Auto slot over an
 * .auto the session did not load keeps that one in the backups
 * first, as the automatic saves do. Undo Save still puts it back. A
 * RAM state written there does the same.
 * ----------------------------------------------------------------- */
static void test_manual_auto_slot_sets_aside(void)
{
   const char *dir  = "sst_auto";
   const char *path = "sst_auto/Game.state.auto";
   int d;

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   save_backups_set_roots(NULL, dir, NULL, NULL, NULL, NULL, "Core");
   auto_slot_path = path;

   /* with the backup read for Undo Save, and without */
   for (d = 0; d < 2; d++)
   {
      auto_state_clear(dir);
      retro_vfs_mkdir_impl(dir);
      set_save_state_disable_undo(d);
      stub_runloop.auto_state_owned  = false;
      stub_runloop.auto_state_wanted = true;
      filestream_write_file(path, "old", 3);
      okf(content_save_state(path, true), d
            ? "manual auto (no undo): pushed" : "manual auto: pushed");
      pump(1000);
      okf(file_size(path) > (long)core_len, d
            ? "manual auto (no undo): the slot holds the new state"
            : "manual auto: the slot holds the new state");
      okf(auto_backups(path, "old") == 1, d
            ? "manual auto (no undo): the unloaded one is in the backups"
            : "manual auto: the unloaded one is in the backups");
      okf(stub_runloop.auto_state_owned, d
            ? "manual auto (no undo): the .auto is the session's"
            : "manual auto: the .auto is the session's");
      content_save_state(path, true);
      pump(1000);
      okf(auto_backups(path, NULL) == 1, d
            ? "manual auto (no undo): the session's own is saved over"
            : "manual auto: the session's own is saved over");
   }
   set_save_state_disable_undo(false);

   /* across drives: held beside it, copied on a task */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   __atomic_store_n(&refuse_renames, REFUSE_MOVE, __ATOMIC_RELAXED);
   content_save_state(path, true);
   pump(1000);
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(file_size(path) > (long)core_len && auto_backups(path, "old") == 1,
       "manual auto: across drives, the unloaded one is copied over");

   /* Undo Save puts the unloaded one back */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   content_reset_savestate_backups();
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   content_save_state(path, true);
   pump(1000);
   okf(content_undo_save_state(), "manual auto: Undo Save is pushed");
   pump(1000);
   okf(file_size(path) == 3 && auto_backups(path, "old") == 1,
       "manual auto: Undo Save puts the unloaded one back");

   /* Auto Load State off: kept all the same */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned  = false;
   stub_runloop.auto_state_wanted = false;
   filestream_write_file(path, "old", 3);
   content_save_state(path, true);
   pump(1000);
   okf(file_size(path) > (long)core_len && auto_backups(path, "old") == 1,
       "manual auto: kept with Auto Load State off too");

   /* the write fails: nothing set aside, the old one in its slot */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned  = false;
   stub_runloop.auto_state_wanted = true;
   filestream_write_file(path, "old", 3);
   set_save_state_in_background(true);
   core_ser_fails = 1;
   content_save_state(path, true);
   pump(1000);
   core_ser_fails = 0;
   set_save_state_in_background(false);
   okf(     file_size(path) == 3 && auto_backups(path, NULL) == 0
         && !stub_runloop.auto_state_owned,
       "manual auto: a failed write leaves the old one in place, no copy");

   /* turned away, the hold full behind loads in flight */
   for (d = 0; d < 2; d++)
   {
      unsigned i;
      auto_state_clear(dir);
      retro_vfs_mkdir_impl(dir);
      core_fill(40 * TEST_SAVE_STATE_CHUNK);
      content_save_state("sst_auto/hold.state", true);
      pump(1000);
      filestream_write_file(path, "old", 3);
      stub_runloop.auto_state_owned = false;
      set_save_state_disable_undo(d);
      clock_step = TEST_TICK_BUDGET_US;
      for (i = 0; i < 5; i++)
      {
         content_load_state("sst_auto/hold.state", false, false);
         task_queue_check();
      }
      okf(!content_save_state(path, true), d
            ? "manual auto (no undo): turned away"
            : "manual auto: turned away");
      pump(100000);
      clock_step = 0;
      okf(file_size(path) == 3 && auto_backups(path, NULL) == 0, d
            ? "manual auto (no undo): turned away, the old one in place"
            : "manual auto: turned away, the old one in place");
   }
   set_save_state_disable_undo(false);
   core_fill(TEST_SAVE_STATE_CHUNK);

   /* nowhere to keep it: not written over, and said */
   stub_settings.bools.notification_show_save_state = true;
   for (d = 0; d < 2; d++)
   {
      auto_state_clear(dir);
      retro_vfs_mkdir_impl(dir);
      filestream_write_file("sst_auto/backups", "file", 4);
      stub_runloop.auto_state_owned  = false;
      filestream_write_file(path, "old", 3);
      set_save_state_disable_undo(d);
      msg_last[0] = '\0';
      content_save_state(path, true);
      pump(1000);
      okf(file_size(path) == 3, d
            ? "manual auto (no undo): not kept, not written over"
            : "manual auto: not kept, not written over");
      okf(!strncmp(msg_last, "Task failed", 11), d
            ? "manual auto (no undo): the failure is shown"
            : "manual auto: the failure is shown");
   }
   set_save_state_disable_undo(false);

   /* the new one not moved in after a same-drive move: the old one back */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   msg_last[0] = '\0';
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   content_save_state(path, true);
   pump(1000);
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(     file_size(path) == 3 && auto_backups(path, NULL) == 0
         && !temps_in(dir) && !strncmp(msg_last, "Task failed", 11),
       "manual auto: a refused rename puts the old one back, shown");

   /* no room to record the move: not moved, not saved over */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   content_save_state(path, true);
   calloc_fail_big = 1;
   pump(1000);
   calloc_fail_big = 0;
   okf(file_size(path) == 3 && auto_backups(path, NULL) == 0
         && !temps_in(dir),
       "manual auto: a move that cannot be recorded is not made");

   /* a translation longer than the notice and the handler's frame */
   {
      char *text = (char*)malloc(3 * PATH_MAX_LENGTH);
      memset(text, 'x', 3 * PATH_MAX_LENGTH - 1);
      text[3 * PATH_MAX_LENGTH - 1] = '\0';
      auto_state_clear(dir);
      retro_vfs_mkdir_impl(dir);
      filestream_write_file("sst_auto/backups", "file", 4);
      stub_runloop.auto_state_owned = false;
      filestream_write_file(path, "old", 3);
      msg_last[0] = '\0';
      msg_text    = text;
      content_save_state(path, true);
      pump(1000);
      msg_text    = NULL;
      free(text);
      okf(file_size(path) == 3 && !strncmp(msg_last, "Task failed", 11),
          "manual auto: a long translation is cut in the notice");
   }
   stub_settings.bools.notification_show_save_state = false;

   /* a RAM state written to the Auto slot (3DS), unsynced and synced */
   for (d = 0; d < 2; d++)
   {
      auto_state_clear(dir);
      retro_vfs_mkdir_impl(dir);
      stub_runloop.auto_state_owned = false;
      filestream_write_file(path, "old", 3);
      okf(     content_save_state_to_ram()
            && content_ram_state_to_file(path, d)
            && file_size(path) > (long)core_len
            && auto_backups(path, "old") == 1
            && stub_runloop.auto_state_owned, d
            ? "manual auto (RAM, synced): the unloaded one is kept first"
            : "manual auto (RAM): the unloaded one is kept first");
   }

   /* across drives: held beside it, copied on a task */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   content_save_state_to_ram();
   __atomic_store_n(&refuse_renames, REFUSE_MOVE, __ATOMIC_RELAXED);
   okf(content_ram_state_to_file(path, false),
       "manual auto (RAM): across drives, written");
   pump(1000);
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(file_size(path) > (long)core_len && auto_backups(path, "old") == 1,
       "manual auto (RAM): across drives, the unloaded one is copied over");

   /* the new one not moved in: the old one back, no copy */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   content_save_state_to_ram();
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   okf(     !content_ram_state_to_file(path, false)
         && file_size(path) == 3 && auto_backups(path, NULL) == 0
         && !temps_in(dir) && !stub_runloop.auto_state_owned,
       "manual auto (RAM): a refused rename puts the old one back");
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);

   /* nowhere to keep it: not written over */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   filestream_write_file("sst_auto/backups", "file", 4);
   filestream_write_file(path, "old", 3);
   okf(     !content_ram_state_to_file(path, false)
         && file_size(path) == 3 && !temps_in(dir),
       "manual auto (RAM): not kept, not written over");

   auto_slot_path = NULL;
   content_reset_savestate_backups();
   auto_state_clear(dir);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* -----------------------------------------------------------------
 * Undo Save or Undo Load of the .auto hands it back: the next
 * automatic save keeps it again. An undo of another slot does not.
 * ----------------------------------------------------------------- */
static void test_auto_state_undo(void)
{
   const char *auto_slot = "save_state_io_test_auto_-1.state";
   const char *other     = "sst_auto_undo.state";
   void   *was = NULL, *back = NULL;
   int64_t n_was = -1, n_back = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(auto_slot);
   filestream_delete(other);
   core_fill(TEST_SAVE_STATE_CHUNK);

   content_save_state(auto_slot, true);
   pump(1000);
   if (!filestream_read_file(auto_slot, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x33, core_len);
   content_save_state(auto_slot, true);
   pump(1000);
   stub_runloop.auto_state_owned = true;
   okf(content_undo_save_state(), "auto undo: Undo Save of the .auto is pushed");
   okf(!stub_runloop.auto_state_owned,
       "auto undo: the .auto is handed back at the push");
   /* An automatic save before the write takes it again */
   stub_runloop.auto_state_owned = true;
   pump(1000);
   if (!filestream_read_file(auto_slot, &back, &n_back))
      n_back = -2;
   okf(n_was > 0 && n_back == n_was && !memcmp(was, back, (size_t)n_was)
         && !stub_runloop.auto_state_owned,
       "auto undo: the .auto put back is not the session's");

   stub_runloop.auto_state_owned = true;
   content_load_state(auto_slot, false, false);
   pump(1000);
   stub_runloop.auto_state_owned = true;
   okf(content_undo_load_state() && !stub_runloop.auto_state_owned,
       "auto undo: Undo Load of the .auto hands it back");
   stub_runloop.auto_state_owned = true;
   okf(content_undo_load_state() && stub_runloop.auto_state_owned,
       "auto undo: undoing that undo keeps the .auto the session's");

   stub_runloop.auto_state_owned = true;
   content_save_state(other, true);
   pump(1000);
   content_save_state(other, true);
   pump(1000);
   okf(content_undo_save_state(), "auto undo: Undo Save of a slot is pushed");
   pump(1000);
   okf(stub_runloop.auto_state_owned,
       "auto undo: Undo Save of a slot keeps the .auto the session's");
   content_load_state(auto_slot, false, false);
   pump(1000);
   content_load_state(other, false, false);
   pump(1000);
   okf(content_undo_load_state() && stub_runloop.auto_state_owned,
       "auto undo: Undo Load of a slot keeps the .auto the session's");

   free(was);
   free(back);
   filestream_delete(auto_slot);
   filestream_delete(other);
}

/* -----------------------------------------------------------------
 * The interval save skips its tick while another state save is still
 * writing, as both write the .auto's temp, or a load reads it; the
 * next frame tries again.
 * ----------------------------------------------------------------- */
static void test_auto_state_skip_tick(void)
{
   const char *auto_slot = "save_state_io_test_auto_-1.state";
   const char *other     = "sst_skip_tick.state";
   void   *before = NULL, *landed = NULL;
   int64_t n_before = -1, n_landed = -1;
   int i;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(auto_slot);
   filestream_delete(other);
   core_fill(40 * TEST_SAVE_STATE_CHUNK);
   stub_settings.uints.savestate_automatic_interval = 1;
   stub_runloop.auto_state_save_ready = true;
   /* only the save is skipped: the interval starts on its frame */
   content_save_state(other, true);
   content_save_state_automatic(10000000);
   pump(1000);
   okf(content_save_state_automatic(11000000) && file_size(auto_slot) > 0,
       "skip tick: nothing writing, the interval save writes");
   if (!filestream_read_file(auto_slot, &before, &n_before))
      n_before = -1;

   /* a save to the Auto slot past its backup read, still writing */
   clock_step = TEST_TICK_BUDGET_US;
   memset(core_mem, 0x99, core_len);
   content_save_state(auto_slot, true);
   for (i = 0; i < 1000 && content_load_state_in_progress(NULL); i++)
      task_queue_check();
   task_queue_check();
   okf(content_save_state_in_progress(NULL) && tmp_exists(auto_slot),
       "skip tick: the Auto slot save is writing");
   okf(!content_save_state_automatic(12000000)
         && n_before > 0 && !written_into(auto_slot, before, n_before),
       "skip tick: the interval save skips its tick");
   pump(1000);
   clock_step = 0;
   if (!filestream_read_file(auto_slot, &landed, &n_landed))
      n_landed = -1;
   memset(core_mem, 0x55, core_len);
   okf(content_save_state_automatic(12016000)
         && n_landed > 0 && written_into(auto_slot, landed, n_landed),
       "skip tick: the next frame saves");

   /* a load of the Auto slot still reading it */
   free(landed);
   landed = NULL;
   if (!filestream_read_file(auto_slot, &landed, &n_landed))
      n_landed = -1;
   clock_step = TEST_TICK_BUDGET_US;
   content_load_state(auto_slot, false, false);
   task_queue_check();
   memset(core_mem, 0x66, core_len);
   okf(     content_load_state_in_progress(NULL)
         && !content_save_state_in_progress(NULL),
       "skip tick: a load of the Auto slot is reading");
   okf(!content_save_state_automatic(13016000)
         && n_landed > 0 && !written_into(auto_slot, landed, n_landed),
       "skip tick: the interval save skips its tick during a load");
   pump(1000);
   clock_step = 0;
   memset(core_mem, 0x66, core_len);
   okf(content_save_state_automatic(13032000)
         && written_into(auto_slot, landed, n_landed),
       "skip tick: the next frame saves after the load");

   free(before);
   free(landed);
   filestream_delete(auto_slot);
   filestream_delete(other);
}

/* -----------------------------------------------------------------
 * A not-loaded .auto that cannot move into its backups (across drives)
 * waits beside itself under a held name while a task copies it there.
 * ----------------------------------------------------------------- */
#define KEEP_DIR   "sst_keep"
#define KEEP_AUTO  "sst_keep/Game.state.auto"
#define KEEP_AUTO2 "sst_keep/Other.state.auto"

static void keep_held(char *s, size_t len, const char *path, unsigned n)
{
   char base[256];
   snprintf(base, sizeof(base), "%s.not-loaded", path);
   fill_pathname_aside(s, base, n, len);
}

static bool keep_holds(const char *path, const char *text)
{
   return filestream_matches_buf(path, text, strlen(text));
}

static void keep_put(const char *path, const char *text)
{
   filestream_write_file(path, text, (int64_t)strlen(text));
}

static void keep_reset(void)
{
   frontend_reset();
   core_fill(TEST_SAVE_STATE_CHUNK);
   auto_state_clear(KEEP_DIR);
   retro_vfs_mkdir_impl(KEEP_DIR);
   save_backups_set_roots(NULL, KEEP_DIR, NULL, NULL, NULL, NULL, "Core");
   stub_runloop.system.info.library_name   = "Core";
   stub_runloop.auto_state_wanted          = true;
   __atomic_store_n(&refuse_renames, REFUSE_MOVE, __ATOMIC_RELAXED);
}

/* Files in the backups whose names end ".tmp" */
static unsigned keep_temps(void)
{
   unsigned i, n = 0;
   struct string_list *list = dir_list_new(KEEP_DIR "/backups", NULL,
         false, true, false, false);
   for (i = 0; list && i < list->size; i++)
      if (string_ends_with(list->elems[i].data, ".tmp"))
         n++;
   if (list)
      dir_list_free(list);
   return n;
}

/* The not-loaded copy of @path holding @text, into @s */
static bool keep_copy(char *s, size_t len, const char *path,
      const char *text)
{
   unsigned i;
   bool found = false;
   char dir[256];
   struct string_list *list;
   if (!save_backups_dir(dir, sizeof(dir), path)
         || !(list = dir_list_new(dir, NULL, false, true, false, false)))
      return false;
   for (i = 0; !found && i < list->size; i++)
      if (     !string_ends_with(list->elems[i].data, ".tmp")
            && keep_holds(list->elems[i].data, text))
      {
         strlcpy(s, list->elems[i].data, len);
         found = true;
      }
   dir_list_free(list);
   return found;
}

/* Every file in the backups a minute old */
static void keep_age(void)
{
   unsigned i;
   struct string_list *list = dir_list_new(KEEP_DIR "/backups", NULL,
         false, true, false, false);
   for (i = 0; list && i < list->size; i++)
      path_set_mtime(list->elems[i].data, (int64_t)time(NULL) - 61);
   if (list)
      dir_list_free(list);
}

static bool keep_count_task(retro_task_t *t, void *ud)
{
   (void)t;
   (*(unsigned*)ud)++;
   return false;
}

static unsigned keep_tasks(void)
{
   unsigned n = 0;
   task_finder_data_t fd;
   fd.func     = keep_count_task;
   fd.userdata = &n;
   task_queue_find(&fd);
   return n;
}

/* -----------------------------------------------------------------
 * auto_state_policy_chain: eleven sessions whose auto-load policy
 * skipped (hardcore, netplay, a replay, an entry slot) write no
 * interval save over the .auto and keep no copies of it.
 * ----------------------------------------------------------------- */
static void test_auto_state_policy_chain(void)
{
   const char *path = "save_state_io_test_auto_-1.state";
   retro_time_t now = 10000000;
   unsigned i, kept;

   frontend_reset();
   core_fill(TEST_SAVE_STATE_CHUNK);
   stub_settings.uints.savestate_automatic_interval = 1;
   filestream_write_file(path, "old", 3);
   /* Earlier lanes' copies of the same slot */
   kept = auto_backups(path, NULL);

   for (i = 0; i < 11; i++)
   {
      stub_runloop.auto_state_save_ready       = true;
      stub_runloop.auto_state_interval_started = false;
      stub_runloop.auto_state_owned            = false;
      stub_runloop.auto_state_wanted           = true;
      stub_runloop.auto_state_refused          = true;
      content_save_state_automatic(now);
      content_save_state_automatic(now + 1000000);
      now += 10000000;
   }
   okf(file_size(path) == 3 && auto_backups(path, NULL) == kept,
       "policy chain: no interval save over it, no copies");

   /* the Auto slot saved or loaded by hand: the session's */
   stub_runloop.auto_state_owned = true;
   content_save_state_automatic(now);
   okf(content_save_state_automatic(now + 1000000)
         && file_size(path) > (long)core_len,
       "policy chain: the session's own .auto is saved at the interval");

   filestream_delete(path);
}

/* keep_push_names_only: a held .auto's copy, pushed on the main thread,
 * only names folders there: the task lists, makes and reads them,
 * however full the backups */
static void test_auto_state_keep_push(void)
{
   unsigned k, calls;
   char h[256], name[256], copy[256];

   keep_reset();
   save_backups_set_roots(NULL, KEEP_DIR, NULL, NULL, KEEP_DIR "/cfg", NULL,
         "Core");
   retro_vfs_mkdir_impl(KEEP_DIR "/backups");
   for (k = 0; k < 200; k++)
   {
      snprintf(name, sizeof(name), KEEP_DIR "/backups/Other %u - 2000-01-01 "
            "00-00-00 - Core - not-loaded.state.auto", k);
      keep_put(name, "x");
   }
   keep_held(h, sizeof(h), KEEP_AUTO, 1);
   keep_put(h, "old");
   fs_watch(true);
   content_auto_state_keep(KEEP_AUTO);
   calls = fs_watch(false);
   okf(calls == 0,
       "keep: the push lists, makes and reads no folder on the main thread");
   pump(100);
   okf(keep_copy(copy, sizeof(copy), KEEP_AUTO, "old"),
       "keep: the task copies it into the backups");
   auto_state_clear(KEEP_DIR);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

static void test_auto_state_keep(void)
{
   int claim = -1;
   unsigned k;
   int ticks;
   unsigned syncs, errors, msgs, finish_errors;
   bool once;
   char h[SAVE_BACKUPS_HELD_MAX + 1][256];
   char copy[256], name[256], dir[256];
   char *big = (char*)malloc(4 * TEST_SAVE_STATE_CHUNK + 2);

   for (k = 1; k <= SAVE_BACKUPS_HELD_MAX; k++)
      keep_held(h[k], sizeof(h[k]), KEEP_AUTO, k);
   memset(big, 'b', 4 * TEST_SAVE_STATE_CHUNK + 1);
   big[4 * TEST_SAVE_STATE_CHUNK + 1] = '\0';

   /* across drives: the new state at once, the old one held beside it
    * and copied on a task, which counts it in the newest 10 */
   keep_reset();
   retro_vfs_mkdir_impl(KEEP_DIR "/backups");
   for (k = 0; k < 10; k++)
   {
      char text[4];
      snprintf(name, sizeof(name), KEEP_DIR "/backups/Game - 2000-01-01 "
            "00-00-0%u - Core - not-loaded.state.auto", k);
      snprintf(text, sizeof(text), "p%u", k);
      keep_put(name, text);
   }
   keep_put(KEEP_AUTO, "old");
   errors = errors_logged;
   msgs   = msgs_pushed;
   okf(content_auto_save_state(KEEP_AUTO)
         && file_size(KEEP_AUTO) > (long)core_len,
       "keep: across drives, the new state is written at once");
   syncs  = file_syncs;
   okf(keep_holds(h[1], "old") && auto_backups(KEEP_AUTO, "old") == 0
         && stub_runloop.auto_state_owned && keep_tasks() == 1,
       "keep: the old one is held beside it, its copy on a task");
   pump(100);
   okf(keep_copy(copy, sizeof(copy), KEEP_AUTO, "old")
         && auto_backups(KEEP_AUTO, NULL) == 10
         && !path_is_valid(KEEP_DIR "/backups/Game - 2000-01-01 00-00-00 "
            "- Core - not-loaded.state.auto"),
       "keep: the copy lands, counted in the newest 10");
   okf(keep_holds(h[1], "old") && file_syncs == syncs,
       "keep: unthreaded, no sync, and the held one stays");
   okf(errors_logged == errors && msgs_pushed == msgs && !keep_temps(),
       "keep: nothing logged or shown, no temp left");

   /* one piece a tick */
   for (k = 0; k < 2; k++)
   {
      keep_reset();
      keep_put(KEEP_AUTO, big);
      clock_step = k ? TEST_TICK_BUDGET_US : 0;
      content_auto_save_state(KEEP_AUTO);
      ticks = pump(100);
      okf(auto_backups(KEEP_AUTO, big) == 1 && (k ? ticks >= 7 : ticks <= 4),
          k ? "keep: a spent budget copies one piece a tick"
            : "keep: an open budget copies it in one tick");
   }

   /* a failed copy: the held one stays, the error logged, no notice */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, REFUSE_MOVE | REFUSE_LAND,
         __ATOMIC_RELAXED);
   errors = errors_logged;
   msgs   = msgs_pushed;
   content_auto_save_state(KEEP_AUTO);
   pump(100);
   okf(keep_holds(h[1], "old") && auto_backups(KEEP_AUTO, NULL) == 0
         && !keep_temps(),
       "keep: a failed copy keeps the held one");
   okf(errors_logged > errors && msgs_pushed == msgs,
       "keep: a failed copy is logged, not shown");

   /* the new state could not take its place: the old one goes back */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, REFUSE_MOVE | REFUSE_FINISH,
         __ATOMIC_RELAXED);
   errors = errors_logged;
   okf(!content_auto_save_state(KEEP_AUTO) && keep_holds(KEEP_AUTO, "old")
         && !path_is_valid(h[1]) && !stub_runloop.auto_state_owned
         && !keep_tasks(),
       "keep: a failed finish puts the held one back");
   finish_errors = errors_logged - errors;

   /* nor put back: logged, held for the next load */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, REFUSE_MOVE | REFUSE_FINISH
         | REFUSE_BACK, __ATOMIC_RELAXED);
   errors = errors_logged;
   okf(!content_auto_save_state(KEEP_AUTO) && keep_holds(h[1], "old")
         && !path_is_valid(KEEP_AUTO) && !stub_runloop.auto_state_owned
         && errors_logged - errors == finish_errors + 1,
       "keep: a failed put-back is logged, the held one kept");

   /* same drive: moved into the backups, then the new one not moved
    * in: the old one back in its slot, no copy, no temporary */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, REFUSE_FINISH, __ATOMIC_RELAXED);
   okf(!content_auto_save_state(KEEP_AUTO) && keep_holds(KEEP_AUTO, "old"),
       "keep: same drive, a failed finish puts the moved one back");
   okf(     auto_backups(KEEP_AUTO, NULL) == 0 && !temps_in(KEEP_DIR)
         && !stub_runloop.auto_state_owned,
       "keep: same drive, no copy and no temporary left");

   /* nor put back: logged, the old one in the backups, the new one in
    * its temporary */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, REFUSE_FINISH | REFUSE_BACK,
         __ATOMIC_RELAXED);
   errors = errors_logged;
   okf(     !content_auto_save_state(KEEP_AUTO)
         && auto_backups(KEEP_AUTO, "old") == 1 && !path_is_valid(KEEP_AUTO)
         && temps_in(KEEP_DIR) == 1 && errors_logged > errors
         && !stub_runloop.auto_state_owned,
       "keep: same drive, a failed put-back is logged, the old one kept");

   /* no room to record the move: not moved, not saved over */
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   calloc_fail_big = 1;
   okf(     !content_auto_save_state(KEEP_AUTO)
         && keep_holds(KEEP_AUTO, "old") && auto_backups(KEEP_AUTO, NULL) == 0
         && !temps_in(KEEP_DIR),
       "keep: a move that cannot be recorded is not made");
   calloc_fail_big = 0;

   /* the first free held name; all nine taken, an inline copy */
   keep_reset();
   keep_put(h[1], "held1");
   keep_put(KEEP_AUTO, "old");
   content_auto_save_state(KEEP_AUTO);
   okf(keep_holds(h[1], "held1") && keep_holds(h[2], "old"),
       "keep: a held name in use, the next one");
   pump(100);
   okf(auto_backups(KEEP_AUTO, "held1") == 1
         && auto_backups(KEEP_AUTO, "old") == 1,
       "keep: both held ones copied");
   keep_reset();
   for (k = 1; k <= SAVE_BACKUPS_HELD_MAX; k++)
      keep_put(h[k], "held");
   keep_put(KEEP_AUTO, "old");
   okf(content_auto_save_state(KEEP_AUTO)
         && file_size(KEEP_AUTO) > (long)core_len
         && auto_backups(KEEP_AUTO, "old") == 1 && !keep_tasks()
         && keep_holds(h[SAVE_BACKUPS_HELD_MAX], "held"),
       "keep: all nine taken, copied inline and written");

   /* one task at a time; a path asked for twice is copied once */
   keep_reset();
   keep_put(KEEP_AUTO, "old1");
   keep_put(KEEP_AUTO2, "old2");
   content_auto_save_state(KEEP_AUTO);
   stub_runloop.auto_state_owned = false;
   content_auto_save_state(KEEP_AUTO2);
   content_auto_state_keep(KEEP_AUTO);
   okf(keep_tasks() == 1, "keep: a second path waits its turn");
   pump(100);
   /* the folder's not-loaded copies, of either game */
   okf(auto_backups(KEEP_AUTO, NULL) == 2
         && auto_backups(KEEP_AUTO, "old1") == 1
         && auto_backups(KEEP_AUTO2, "old2") == 1,
       "keep: each copied once");

   /* exit cancels: the temp goes, the held one stays */
   keep_reset();
   keep_put(KEEP_AUTO, big);
   clock_step = TEST_TICK_BUDGET_US;
   content_auto_save_state(KEEP_AUTO);
   task_queue_check();
   task_queue_check();
   okf(keep_temps() == 1, "keep: cancel, the copy under way");
   keep_held(name, sizeof(name), KEEP_AUTO2, 1);
   keep_put(name, "old2");
   content_auto_state_keep(KEEP_AUTO2);
   task_queue_reset();
   pump(100);
   okf(!keep_temps() && !auto_backups(KEEP_AUTO, NULL)
         && keep_holds(h[1], big),
       "keep: cancel, the temp goes and the held one stays");
   okf(keep_holds(name, "old2") && !keep_tasks(),
       "keep: cancel, the path owed waits for its next load");

   /* content load: nothing held, no task */
   keep_reset();
   content_auto_state_sweep(KEEP_AUTO);
   okf(!keep_tasks(), "keep: nothing held, nothing to do");

   /* left held, no copy; the .auto gone and never put back */
   keep_put(h[1], "old");
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(keep_copy(copy, sizeof(copy), KEEP_AUTO, "old")
         && keep_holds(h[1], "old") && !path_is_valid(KEEP_AUTO),
       "keep: a load copies one left held, never back as the .auto");

   /* left held with its copy made: kept until that copy is a minute
    * old, unthreaded, then deleted without another copy */
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(keep_holds(h[1], "old") && auto_backups(KEEP_AUTO, NULL) == 1,
       "keep: its copy too new, the held one stays");
   path_set_mtime(copy, (int64_t)time(NULL) - 61);
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(!path_is_valid(h[1]) && auto_backups(KEEP_AUTO, NULL) == 1,
       "keep: its copy a minute old, the held one goes, no new copy");

   /* a partial copy: its temp goes, a fresh copy */
   snprintf(name, sizeof(name), KEEP_DIR "/backups/Game - 2001-01-01 "
         "00-00-00 - Core - not-loaded.state.auto.tmp");
   keep_put(name, "part");
   keep_put(KEEP_DIR "/backups/Other - 2001-01-01 00-00-00 - Core - "
         "not-loaded.state.auto.tmp", "part");
   keep_put(h[1], "old2");
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(!path_is_valid(name) && keep_temps() == 1
         && keep_copy(copy, sizeof(copy), KEEP_AUTO, "old2"),
       "keep: a partial copy's temp goes, copied afresh");

   /* two left held: the one its newest copy holds goes, the other is
    * copied */
   path_set_mtime(copy, (int64_t)time(NULL) - 61);
   keep_put(h[2], "new2");
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(!path_is_valid(h[1]) && auto_backups(KEEP_AUTO, "old2") == 1
         && auto_backups(KEEP_AUTO, "new2") == 1 && keep_holds(h[2], "new2"),
       "keep: two left held, each taken in turn");

   /* the lower held name newer than the higher, over several loads:
    * each compared with all its copies, so none copied twice and both
    * go once their copies are a minute old */
   keep_reset();
   retro_vfs_mkdir_impl(KEEP_DIR "/backups");
   keep_put(KEEP_DIR "/backups/Game - 2000-01-01 00-00-00 - Core - "
         "not-loaded.state.auto", "Y");
   keep_put(h[1], "Z");
   keep_put(h[2], "Y");
   once = true;
   for (k = 0; k < 4; k++)
   {
      keep_age();
      content_auto_state_sweep(KEEP_AUTO);
      pump(100);
      if (     auto_backups(KEEP_AUTO, "Y") != 1
            || auto_backups(KEEP_AUTO, "Z") != 1)
         once = false;
   }
   okf(once, "keep: held ones older and newer, none copied twice");
   okf(!path_is_valid(h[1]) && !path_is_valid(h[2]),
       "keep: held ones older and newer, both go");

   /* a longer copy that starts the same is no copy of it */
   keep_reset();
   retro_vfs_mkdir_impl(KEEP_DIR "/backups");
   keep_put(KEEP_DIR "/backups/Game - 2000-01-01 00-00-00 - Core - "
         "not-loaded.state.auto", "YY");
   keep_put(h[1], "Y");
   keep_age();
   content_auto_state_sweep(KEEP_AUTO);
   pump(100);
   okf(auto_backups(KEEP_AUTO, "Y") == 1 && keep_holds(h[1], "Y"),
       "keep: a longer copy that starts the same is no copy");

   /* named as the copy starts, after a compare: never over a copy made
    * meanwhile */
   keep_reset();
   retro_vfs_mkdir_impl(KEEP_DIR "/backups");
   keep_put(KEEP_DIR "/backups/Game - 2000-01-01 00-00-00 - Core - "
         "not-loaded.state.auto", big);
   big[4 * TEST_SAVE_STATE_CHUNK] = 'c';
   keep_put(h[1], big);
   clock_step = TEST_TICK_BUDGET_US;
   content_auto_state_sweep(KEEP_AUTO);
   task_queue_check();
   task_queue_check();
   okf(save_backups_dir(dir, sizeof(dir), KEEP_AUTO)
         && save_backups_name_copy(name, sizeof(name), dir, KEEP_AUTO,
            "Core", SAVE_BACKUP_NOT_LOADED, &claim) == SAVE_BACKUP_MADE,
       "keep: a copy named meanwhile");
   keep_put(name, "made");
   save_backups_unclaim(claim);
   pump(100);
   clock_step = 0;
   okf(keep_holds(name, "made") && auto_backups(KEEP_AUTO, big) == 1,
       "keep: the copy named as it starts, not over one made meanwhile");
   big[4 * TEST_SAVE_STATE_CHUNK] = 'b';

   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   clock_step = 0;
   auto_state_clear(KEEP_DIR);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   free(big);
}

/* manual_auto_slot_sets_aside on the threaded queue: the worker moves
 * the .auto aside, the callback starts the cross-drive copy */
static void test_manual_auto_slot_threaded(void)
{
   const char *dir  = "sst_auto";
   const char *path = "sst_auto/Game.state.auto";
   unsigned errors, syncs, files;

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(4 * TEST_SAVE_STATE_CHUNK);
   save_backups_set_roots(NULL, dir, NULL, NULL, NULL, NULL, "Core");
   auto_slot_path = path;
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_wanted = true;
   filestream_write_file(path, "old", 3);
   syncs = __atomic_load_n(&backups_syncs, __ATOMIC_RELAXED);
   files = __atomic_load_n(&file_syncs, __ATOMIC_RELAXED);
   okf(content_save_state(path, true), "threaded manual auto: pushed");
   pump_threaded();
   okf(     file_size(path) > (long)core_len
         && auto_backups(path, "old") == 1 && stub_runloop.auto_state_owned,
       "threaded manual auto: the unloaded one kept, the new one in place");
   okf(__atomic_load_n(&backups_syncs, __ATOMIC_RELAXED) > syncs,
       "threaded manual auto: the move is synced in the backups folder");
   okf(__atomic_load_n(&file_syncs, __ATOMIC_RELAXED) == files + 1,
       "threaded manual auto: the new one synced once");

   /* across drives: held by the worker, copied on a task */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   __atomic_store_n(&refuse_renames, REFUSE_MOVE, __ATOMIC_RELAXED);
   content_save_state(path, true);
   pump_threaded();
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(file_size(path) > (long)core_len && auto_backups(path, "old") == 1,
       "threaded manual auto: across drives, the unloaded one copied over");

   /* same drive, then the sync fails, or the rename: the old one in
    * its slot, no copy, no temporary, the failure shown */
   stub_settings.bools.notification_show_save_state = true;
   {
      int k;
      for (k = 0; k < 2; k++)
      {
         auto_state_clear(dir);
         retro_vfs_mkdir_impl(dir);
         stub_runloop.auto_state_owned = false;
         filestream_write_file(path, "old", 3);
         msg_last[0] = '\0';
         if (k)
            __atomic_store_n(&refuse_renames, REFUSE_FINISH,
                  __ATOMIC_RELAXED);
         else
            __atomic_store_n(&fail_syncs, 1, __ATOMIC_RELAXED);
         content_save_state(path, true);
         pump_threaded();
         __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
         __atomic_store_n(&fail_syncs, 0, __ATOMIC_RELAXED);
         okf(     file_size(path) == 3 && auto_backups(path, NULL) == 0
               && !temps_in(dir) && !strncmp(msg_last, "Task failed", 11),
             k ? "threaded manual auto: a refused rename puts the old one back"
               : "threaded manual auto: a failed sync leaves the old one");
      }
   }

   /* nor put back: logged, the old one in the backups, the new one in
    * its temporary, the failure shown */
   auto_state_clear(dir);
   retro_vfs_mkdir_impl(dir);
   stub_runloop.auto_state_owned = false;
   filestream_write_file(path, "old", 3);
   msg_last[0] = '\0';
   errors      = errors_logged;
   __atomic_store_n(&refuse_renames, REFUSE_FINISH | REFUSE_BACK,
         __ATOMIC_RELAXED);
   content_save_state(path, true);
   pump_threaded();
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   okf(     auto_backups(path, "old") == 1 && !path_is_valid(path)
         && temps_in(dir) == 1 && errors_logged > errors
         && !strncmp(msg_last, "Task failed", 11),
       "threaded manual auto: a failed put-back is logged, the old one kept");
   stub_settings.bools.notification_show_save_state = false;

   auto_slot_path = NULL;
   content_reset_savestate_backups();
   auto_state_clear(dir);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* Threaded: the copy is synced, then the held one goes. Asserted only
 * once the queue has drained, or on what the worker cannot touch. */
static void test_auto_state_keep_threaded(void)
{
   unsigned syncs;
   char h1[256];

   keep_held(h1, sizeof(h1), KEEP_AUTO, 1);
   keep_reset();
   keep_put(KEEP_AUTO, "old");
   syncs = __atomic_load_n(&file_syncs, __ATOMIC_RELAXED);
   okf(content_auto_save_state(KEEP_AUTO)
         && file_size(KEEP_AUTO) > (long)core_len,
       "threaded keep: the new state is written at once");
   pump_threaded();
   okf(auto_backups(KEEP_AUTO, "old") == 1 && !path_is_valid(h1)
         && __atomic_load_n(&file_syncs, __ATOMIC_RELAXED) > syncs,
       "threaded keep: the copy synced, the held one gone");

   /* left held with its copy made by an unthreaded session */
   keep_put(h1, "old");
   syncs = __atomic_load_n(&file_syncs, __ATOMIC_RELAXED);
   content_auto_state_sweep(KEEP_AUTO);
   pump_threaded();
   okf(!path_is_valid(h1) && auto_backups(KEEP_AUTO, NULL) == 1
         && __atomic_load_n(&file_syncs, __ATOMIC_RELAXED) > syncs,
       "threaded keep: its copy synced, the held one gone, no new copy");

   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   auto_state_clear(KEEP_DIR);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

static void test_auto_state_keep_read_fault(bool threaded)
{
   static const struct
   {
      const char *previous;
      const char *held;
      const char *name;
      enum keep_read_fault fault;
      bool read_copy;
      bool settles;
   } lanes[] = {
      { "previous", "old", "keep read: early EOF aborts copy",
         KEEP_READ_EARLY_EOF, false, false },
      { "previous", "old", "keep read: I/O error aborts copy",
         KEEP_READ_ERROR, false, false },
      { "old", "old", "keep read: early EOF aborts comparison",
         KEEP_READ_EARLY_EOF, false, false },
      { "old", "old", "keep read: I/O error aborts comparison",
         KEEP_READ_ERROR, true, false },
      { "old", "old", "keep read: short reads compare through clean EOF",
         KEEP_READ_UNKNOWN_SIZE, true, true },
      { "", "", "keep read: error at backup EOF prevents settling",
         KEEP_READ_ERROR_AT_EOF, true, false },
      { "", "", "keep read: matching empty files settle",
         KEEP_READ_NORMAL, true, true },
      { "old", "old", "keep read: extra byte at backup EOF prevents settling",
         KEEP_READ_EXTRA_BYTE, true, false }
   };
   char held[256], copy[256];
   unsigned lane;

   keep_held(held, sizeof(held), KEEP_AUTO, 1);
   for (lane = 0; lane < ARRAY_SIZE(lanes); lane++)
   {
      keep_reset();
      keep_put(held, lanes[lane].previous);
      content_auto_state_keep(KEEP_AUTO);
      if (threaded)
         pump_threaded();
      else
         pump(1000);
      if (!keep_copy(copy, sizeof(copy), KEEP_AUTO, lanes[lane].previous))
      {
         okf(false, "keep read: prior backup exists");
         continue;
      }
      keep_age();
      keep_put(held, lanes[lane].held);
      keep_read_fault = lanes[lane].fault;
      __atomic_store_n(&keep_read_path, lanes[lane].read_copy ? copy : held,
            __ATOMIC_RELEASE);
      content_auto_state_keep(KEEP_AUTO);
      if (threaded)
         pump_threaded();
      else
         pump(1000);
      __atomic_store_n(&keep_read_path, NULL, __ATOMIC_RELEASE);
      okf((lanes[lane].settles ? !path_is_valid(held)
               : keep_holds(held, lanes[lane].held))
            && keep_holds(copy, lanes[lane].previous)
            && auto_backups(KEEP_AUTO, NULL) == 1 && !keep_temps(),
            lanes[lane].name);
   }
   __atomic_store_n(&refuse_renames, 0, __ATOMIC_RELAXED);
   auto_state_clear(KEEP_DIR);
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

/* The worker waiting at its temp's move; the frame keeps gathering */
static bool temp_move_waits(void)
{
   int spins = 0;
   while (__atomic_load_n(&hold_temp_move, __ATOMIC_ACQUIRE) != 2)
   {
      if (spins++ >= 20000)
         return false;
      task_queue_check();
      retro_sleep(1);
   }
   return true;
}

static void test_auto_state_skip_tick_threaded(void)
{
   const char *auto_slot = "save_state_io_test_auto_-1.state";
   void   *was = NULL, *cur = NULL;
   int64_t n_was = -1, n_cur = -1;
   bool    waits;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(auto_slot);
   core_fill(TEST_SAVE_STATE_CHUNK);
   stub_settings.uints.savestate_automatic_interval = 1;
   stub_runloop.auto_state_save_ready = true;
   content_save_state_automatic(10000000);

   memset(core_mem, 0x11, core_len);
   content_save_state(auto_slot, true);
   pump_threaded();
   if (!filestream_read_file(auto_slot, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x33, core_len);
   content_save_state(auto_slot, true);
   pump_threaded();
   if (!filestream_read_file(auto_slot, &cur, &n_cur))
      n_cur = -1;

   /* Undo Save of the .auto, held at its move into place */
   __atomic_store_n(&hold_temp_move, 1, __ATOMIC_RELEASE);
   okf(content_undo_save_state(), "threaded skip tick: Undo Save is pushed");
   waits = temp_move_waits();
   okf(waits && !content_save_state_automatic(11000000)
         && n_cur > 0 && !written_into(auto_slot, cur, n_cur),
       "threaded skip tick: no interval save during the undo");
   __atomic_store_n(&hold_temp_move, 0, __ATOMIC_RELEASE);
   pump_threaded();
   okf(n_was > 0 && !written_into(auto_slot, was, n_was),
       "threaded skip tick: the undo lands");
   memset(core_mem, 0x55, core_len);
   okf(content_save_state_automatic(11016000)
         && written_into(auto_slot, was, n_was),
       "threaded skip tick: the next frame saves after the undo");

   /* Save State to the Auto slot, held the same way */
   free(cur);
   cur = NULL;
   if (!filestream_read_file(auto_slot, &cur, &n_cur))
      n_cur = -1;
   memset(core_mem, 0x77, core_len);
   __atomic_store_n(&hold_temp_move, 1, __ATOMIC_RELEASE);
   content_save_state(auto_slot, true);
   waits = temp_move_waits();
   okf(waits && !content_save_state_automatic(12016000)
         && n_cur > 0 && !written_into(auto_slot, cur, n_cur),
       "threaded skip tick: no interval save during the Auto slot save");
   __atomic_store_n(&hold_temp_move, 0, __ATOMIC_RELEASE);
   pump_threaded();
   free(was);
   was = NULL;
   if (!filestream_read_file(auto_slot, &was, &n_was))
      n_was = -1;
   memset(core_mem, 0x55, core_len);
   okf(content_save_state_automatic(12032000)
         && n_was > 0 && written_into(auto_slot, was, n_was),
       "threaded skip tick: the next frame saves after the Auto slot save");

   free(was);
   free(cur);
   filestream_delete(auto_slot);
}

/* -----------------------------------------------------------------
 * A save that fails takes no thumbnail: the slot's old one stays.
 * ----------------------------------------------------------------- */
static void test_thumbnail_on_success(void)
{
   const char *path = "sst_thumb.state";
   const char *png  = "sst_thumb.state.png";
   void   *data     = NULL;
   int64_t len      = 0;

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   filestream_write_file(png, "old", 3);
   stub_settings.bools.savestate_thumbnail_enable = true;
   shots = 0;
   set_save_state_in_background(true);
   core_ser_fails = 1;
   content_save_state(path, true);
   pump(1000);
   core_ser_fails = 0;
   set_save_state_in_background(false);
   okf(shots == 0, "thumbnail: none for a save that failed");
   okf(     filestream_read_file(png, &data, &len) && len == 3
         && !memcmp(data, "old", 3), "thumbnail: the old one stays");
   free(data);
   content_save_state(path, true);
   pump(1000);
   okf(shots == 1, "thumbnail: one for a save that was written");
   filestream_delete(path);
   filestream_delete(png);
}

static bool holds_text(const char *path, const char *text)
{
   void   *data = NULL;
   int64_t len  = 0;
   bool    ok   = filestream_read_file(path, &data, &len)
         && len == (int64_t)strlen(text) && !memcmp(data, text, (size_t)len);
   free(data);
   return ok;
}

/* -----------------------------------------------------------------
 * A written state whose new thumbnail fails keeps none: never a
 * picture of an older state beside it.
 * ----------------------------------------------------------------- */
static void test_thumbnail_fails(void)
{
   const char *path = "sst_thumbfail.state";
   const char *png  = "sst_thumbfail.state.png";

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);

   filestream_write_file(png, "old", 3);
   content_save_state(path, true);
   pump(1000);
   okf(file_size(path) > 0 && holds_text(png, "old"),
       "thumbnail: off, the slot's picture is left alone");

   stub_settings.bools.savestate_thumbnail_enable = true;
   shot_fails      = true;
   shots_cancelled = 0;
   content_save_state(path, true);
   pump(1000);
   okf(file_size(png) < 0,
       "thumbnail: a failed one leaves none beside a written state");
   filestream_write_file(png, "old", 3);
   okf(content_auto_save_state(path) && file_size(png) < 0,
       "thumbnail: a failed one leaves none beside an auto save");
   okf(shots_cancelled == 0,
       "thumbnail: a failed one stops no other shot of the slot");
   shot_fails = false;
   filestream_write_file(png, "old", 3);
   okf(content_auto_save_state(path) && holds_text(png, "new"),
       "thumbnail: an auto save's replaces the old one");
   filestream_delete(path);
   filestream_delete(png);
}

/* -----------------------------------------------------------------
 * A written state's slot keeps its picture until the new one is
 * taken: the old one goes only when that fails.
 * ----------------------------------------------------------------- */
static void test_thumbnail_kept_until_shot(void)
{
   const char *path = "sst_thumbkeep.state";
   const char *png  = "sst_thumbkeep.state.png";

   frontend_reset();
   content_reset_savestate_backups();
   core_fill(TEST_SAVE_STATE_CHUNK);
   filestream_delete(path);
   filestream_write_file(png, "old", 3);
   stub_settings.bools.savestate_thumbnail_enable = true;
   shots       = 0;
   png_at_shot = false;
   content_save_state(path, true);
   pump(1000);
   okf(shots == 1 && png_at_shot,
       "thumbnail: the old one stays until the new one is taken");
   okf(holds_text(png, "new"), "thumbnail: the new one replaces it");
   filestream_delete(path);
   filestream_delete(png);
}

/* -----------------------------------------------------------------
 * Undo Save and the RAM state written at close put a state of another
 * moment in the slot: with thumbnails on, its picture goes once the
 * state is written.
 * ----------------------------------------------------------------- */
static void test_thumbnail_other_moment(void)
{
   const char *path = "sst_thumbmoment.state";
   const char *png  = "sst_thumbmoment.state.png";
   const char *tmp  = "sst_thumbmoment.state.tmp";
   const char *rtmp = "sst_thumbmoment.state.ram.tmp";
   int i;

   for (i = 0; i < 3; i++)
   {
      frontend_reset();
      content_reset_savestate_backups();
      core_fill(TEST_SAVE_STATE_CHUNK);
      filestream_delete(path);
      content_save_state(path, true);
      pump(1000);
      memset(core_mem, 0x33, core_len);
      content_save_state(path, true);
      pump(1000);
      stub_settings.bools.savestate_thumbnail_enable = (i > 0);
      filestream_write_file(png, "new", 3);
      /* the third undo cannot write its temporary */
      if (i == 2)
         path_mkdir(tmp);
      shots_cancelled = 0;
      okf(content_undo_save_state(), "thumbnail: Undo Save is taken");
      pump(1000);
      if (i == 2)
         path_rmdir(tmp);
      okf(shots_cancelled == (i == 1)
            && (i != 1 || string_is_equal(shot_cancelled, png)),
          "thumbnail: Undo Save stops a shot of the slot only when it drops");
      if (i == 0)
         okf(holds_text(png, "new"),
             "thumbnail: off, Undo Save leaves the picture alone");
      else if (i == 1)
         okf(file_size(png) < 0,
             "thumbnail: Undo Save drops the undone save's picture");
      else
         okf(holds_text(png, "new"),
             "thumbnail: an Undo Save that fails leaves the picture");
   }

   for (i = 0; i < 3; i++)
   {
      frontend_reset();
      core_fill(TEST_SAVE_STATE_CHUNK);
      stub_settings.bools.savestate_thumbnail_enable = (i > 0);
      filestream_write_file(png, "new", 3);
      okf(content_save_state_to_ram(), "thumbnail: the RAM state is kept");
      /* the third cannot write either temporary */
      if (i == 2)
      {
         path_mkdir(rtmp);
         path_mkdir(tmp);
      }
      shots_cancelled = 0;
      okf(content_ram_state_to_file(path, false) == (i < 2),
          "thumbnail: the RAM state is written, or fails");
      if (i == 2)
      {
         path_rmdir(rtmp);
         path_rmdir(tmp);
      }
      okf(shots_cancelled == (i == 1)
            && (i != 1 || string_is_equal(shot_cancelled, png)),
          "thumbnail: the RAM state stops a shot of the slot only when it drops");
      if (i == 0)
         okf(holds_text(png, "new"),
             "thumbnail: off, the RAM state leaves the picture alone");
      else if (i == 1)
         okf(file_size(png) < 0,
             "thumbnail: the RAM state drops the slot's picture");
      else
         okf(holds_text(png, "new"),
             "thumbnail: a RAM state that fails leaves the picture");
   }
   filestream_delete(path);
   filestream_delete(png);
}

/* -----------------------------------------------------------------
 * A state task and the synchronous auto save writing one file at once
 * each write their own temporary: both files whole, none left.
 * ----------------------------------------------------------------- */
static void test_state_temps_distinct(void)
{
   const char *path = "sst_temps.state";
   const char *ref  = "sst_temps_ref.state";
   void   *a = NULL, *b = NULL;
   int64_t n_a = -1, n_b = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   filestream_delete(ref);
   core_fill(20 * TEST_SAVE_STATE_CHUNK);
   content_save_state(ref, true);
   pump(1000);

   /* the task's temporary open, one quantum written */
   clock_step = TEST_TICK_BUDGET_US;
   content_save_state(path, true);
   task_queue_check();
   memset(core_mem, 0x77, core_len);
   okf(content_auto_save_state(path),
       "temps: the synchronous auto save is written");
   pump(100000);
   clock_step = 0;

   if (!filestream_read_file(path, &a, &n_a))
      n_a = -1;
   if (!filestream_read_file(ref, &b, &n_b))
      n_b = -2;
   okf(n_a > 0 && n_a == n_b && !memcmp(a, b, (size_t)n_a),
       "temps: the task's state is written whole");
   okf(!tmp_exists(path) && file_size("sst_temps.state.auto.tmp") < 0,
       "temps: no temporary left");
   free(a);
   free(b);
   filestream_delete(path);
   filestream_delete(ref);
}

/* -----------------------------------------------------------------
 * A state task and the RAM state written at close, one file at once:
 * each its own temporary, the task's state whole, none left.
 * ----------------------------------------------------------------- */
static void test_ram_state_temp_distinct(void)
{
   const char *path = "sst_ramtemps.state";
   const char *ref  = "sst_ramtemps_ref.state";
   void   *a = NULL, *b = NULL;
   int64_t n_a = -1, n_b = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   filestream_delete(ref);
   core_fill(20 * TEST_SAVE_STATE_CHUNK);
   content_save_state(ref, true);
   pump(1000);

   /* the task's temporary open, one quantum written */
   clock_step = TEST_TICK_BUDGET_US;
   content_save_state(path, true);
   task_queue_check();
   memset(core_mem, 0x66, core_len);
   okf(content_save_state_to_ram() && content_ram_state_to_file(path, false),
       "ram temps: the RAM state is written");
   pump(100000);
   clock_step = 0;

   if (!filestream_read_file(path, &a, &n_a))
      n_a = -1;
   if (!filestream_read_file(ref, &b, &n_b))
      n_b = -2;
   okf(n_a > 0 && n_a == n_b && !memcmp(a, b, (size_t)n_a),
       "ram temps: the task's state is written whole");
   okf(!tmp_exists(path) && file_size("sst_ramtemps.state.ram.tmp") < 0,
       "ram temps: no temporary left");
   free(a);
   free(b);
   filestream_delete(path);
   filestream_delete(ref);
}

/* -----------------------------------------------------------------
 * The RAM state written at close replaces the slot's file, whole,
 * through its own temporary, with the state kept in RAM.
 * ----------------------------------------------------------------- */
static void test_ram_state_file(void)
{
   const char *path = "sst_ram.state";
   const char *ref  = "sst_ram_ref.state";
   void   *a = NULL, *b = NULL;
   int64_t n_a = -1, n_b = -2;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(ref);
   filestream_write_file(path, "old", 3);
   core_fill(4 * TEST_SAVE_STATE_CHUNK);
   content_save_state(ref, true);
   pump(1000);
   okf(content_save_state_to_ram(), "ram state: kept in RAM");
   memset(core_mem, 0x66, core_len);
   okf(content_ram_state_to_file(path, false), "ram state: written to its file");

   if (!filestream_read_file(path, &a, &n_a))
      n_a = -1;
   if (!filestream_read_file(ref, &b, &n_b))
      n_b = -2;
   okf(n_a > 0 && n_a == n_b && !memcmp(a, b, (size_t)n_a),
       "ram state: the file holds the state kept in RAM");
   okf(!tmp_exists(path) && file_size("sst_ram.state.ram.tmp") < 0,
       "ram state: no temporary left");
   free(a);
   free(b);
   filestream_delete(path);
   filestream_delete(ref);
}

/* The longest name this directory takes: 0 if none fits in the probe */
static size_t longest_name(void)
{
   char   name[1024];
   size_t lo = 0, hi = sizeof(name) - 1;
   memset(name, 'n', sizeof(name));
   /* @lo opens, @hi does not */
   while (hi - lo > 1)
   {
      size_t mid = (lo + hi) / 2;
      RFILE *f;
      name[mid] = '\0';
      if ((f = filestream_open(name, RETRO_VFS_FILE_ACCESS_WRITE,
            RETRO_VFS_FILE_ACCESS_HINT_NONE)))
      {
         filestream_close(f);
         filestream_delete(name);
         lo = mid;
      }
      else
         hi = mid;
      name[mid] = 'n';
   }
   return lo;
}

static bool files_equal(const char *a, const char *b)
{
   void   *x = NULL, *y = NULL;
   int64_t n_x = -1, n_y = -2;
   bool    ok;
   if (!filestream_read_file(a, &x, &n_x))
      n_x = -1;
   if (!filestream_read_file(b, &y, &n_y))
      n_y = -2;
   ok = n_x > 0 && n_x == n_y && !memcmp(x, y, (size_t)n_x);
   free(x);
   free(y);
   return ok;
}

/* -----------------------------------------------------------------
 * A slot name too long for the auto save's or the RAM state's own
 * temporary saves through "<path>.tmp", as before; the RAM state never
 * while a state task writes that one.
 * ----------------------------------------------------------------- */
static void test_long_names(void)
{
   const char *ref = "sst_long_ref.state";
   char   path[1024], tmp[1040], atmp[1040], rtmp[1040];
   size_t n = longest_name();

   if (n < 16 || n + 8 >= sizeof(path))
   {
      printf("       (longest name %u bytes)\n", (unsigned)n);
      okf(false, "long names: no name length limit found");
      return;
   }
   /* "<path>.tmp" is the longest name the directory takes */
   memset(path, 'L', n - 4);
   path[n - 4] = '\0';
   snprintf(tmp,  sizeof(tmp),  "%s.tmp", path);
   snprintf(atmp, sizeof(atmp), "%s.auto.tmp", path);
   snprintf(rtmp, sizeof(rtmp), "%s.ram.tmp", path);
   printf("       (longest name %u bytes)\n", (unsigned)n);

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   filestream_delete(ref);
   core_fill(4 * TEST_SAVE_STATE_CHUNK);
   content_save_state(ref, true);
   pump(1000);
   okf(content_auto_save_state(path) && files_equal(path, ref),
       "long names: the auto save is written");
   okf(file_size(tmp) < 0 && file_size(atmp) < 0,
       "long names: the auto save leaves no temporary");

   filestream_delete(path);
   okf(content_save_state_to_ram(), "long names: the RAM state is kept");
   memset(core_mem, 0x66, core_len);
   okf(content_ram_state_to_file(path, false) && files_equal(path, ref),
       "long names: the RAM state is written");
   okf(file_size(tmp) < 0 && file_size(rtmp) < 0,
       "long names: the RAM state leaves no temporary");

   /* the task's "<path>.tmp" open, one quantum written */
   filestream_delete(path);
   core_fill(20 * TEST_SAVE_STATE_CHUNK);
   memset(core_mem, 0x66, core_len);
   okf(content_save_state_to_ram(), "long names: the RAM state is kept");
   core_fill(20 * TEST_SAVE_STATE_CHUNK);
   content_save_state(ref, true);
   pump(1000);
   clock_step = TEST_TICK_BUDGET_US;
   content_save_state(path, true);
   task_queue_check();
   okf(!content_ram_state_to_file(path, false),
       "long names: the RAM state does not share a state task's temporary");
   pump(100000);
   clock_step = 0;
   okf(files_equal(path, ref) && file_size(tmp) < 0,
       "long names: the task's state is written whole");

   filestream_delete(path);
   filestream_delete(ref);
}

/* -----------------------------------------------------------------
 * Backup ownership.
 *
 *     An undo takes the backup it writes with it when it is pushed,
 *     and an overwrite's backup read is lent the allocation of the
 *     backup it replaces.  An undo asked while that read is pending
 *     used to borrow the very allocation the read's completion then
 *     freed, and wrote and freed it again: with ASan here, a
 *     use-after-free.  Steady overwrite saves allocate their
 *     serialized state and nothing for the backup.
 * ----------------------------------------------------------------- */
static void test_backup_ownership(bool threaded)
{
   const char *path = "sst_backup_lend.state";
   void   *before   = NULL, *back = NULL;
   int64_t n_before = -1, n_back = -2;
   int i;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
#ifdef HAVE_COMPRESSION
   stub_settings.bools.savestate_file_compression = 0;
#endif
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   memset(core_mem, 0x11, core_len);
   content_save_state(path, true);
   drain_states(threaded);
   memset(core_mem, 0x22, core_len);
   content_save_state(path, true);
   drain_states(threaded);
   if (!filestream_read_file(path, &before, &n_before))
      n_before = -1;

   memset(core_mem, 0x33, core_len);
   okf(content_save_state(path, true), "lend: the overwrite is pushed");
   okf(!content_undo_save_state(),
         "lend: no undo while its backup is lent to the pending read");
   drain_states(threaded);
   okf(content_undo_save_state(), "lend: the new backup is undoable");
   okf(!content_undo_save_state(), "lend: a second undo finds nothing");
   drain_states(threaded);
   if (!filestream_read_file(path, &back, &n_back))
      n_back = -2;
   okf(n_before > 0 && n_back == n_before
         && !memcmp(before, back, (size_t)n_before),
         "lend: the undo put the overwritten file back");

   /* one overwrite to have a backup to lend from */
   memset(core_mem, 0x44, core_len);
   content_save_state(path, true);
   drain_states(threaded);
   alloc_count_begin();
   for (i = 0; i < 4; i++)
   {
      memset(core_mem, 0x50 + i, core_len);
      content_save_state(path, true);
      drain_states(threaded);
   }
   alloc_count_end();
   if (big_allocs != 4)
      printf("   %d state-sized allocations for 4 overwrite saves\n",
            big_allocs);
   okf(big_allocs == 4,
         "reuse: an overwrite save allocates its state, its backup nothing");

   free(before);
   free(back);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * A load into the core waits for the core's second frame.
 *
 *     Held on the frame thread, with a task of that thread's looking
 *     at the frame count once a check: the load's own handler, on the
 *     task thread, used to read the count itself as the frame loop
 *     wrote it. Under either queue.
 * ----------------------------------------------------------------- */
static void gate_checks(bool threaded, int n)
{
   int i;
   for (i = 0; i < n; i++)
   {
      task_queue_check();
      /* time for a task thread to do what it should not */
      if (threaded)
         retro_sleep(1);
   }
}

static void gate_settle(bool threaded)
{
   if (threaded)
      pump_threaded();
   else
      pump(20000);
}

static void okl(int cond, const char *lane, const char *what)
{
   char msg[160];
   snprintf(msg, sizeof(msg), "%s: %s", lane, what);
   okf(cond, msg);
}

static void test_load_waits_for_frames(bool threaded)
{
   const char *path = "sst_gate.state";
   const char *lane = threaded ? "threaded queue" : "queue";
   size_t sz        = 3 * TEST_SAVE_STATE_CHUNK + 5;
   uint8_t *expect;

   frontend_reset();
   core_fill(sz);
   expect = (uint8_t*)malloc(sz);
   memcpy(expect, core_mem, sz);
   filestream_delete(path);

   content_save_state(path, true);
   gate_settle(threaded);
   memset(core_mem, 0xA5, sz);

   /* into the undo buffer is not into the core: no wait */
   stub_video.frame_count = 0;
   okl(content_load_state(path, true, false),
       lane, "a load into the undo buffer is taken before the second frame");
   gate_settle(threaded);
   okl(!queue_busy() && !content_load_state_in_progress(NULL),
       lane, "and does not wait for it");

   told_calls = 0;
   okl(content_load_state_notify(path, false, false, told_cb, NULL),
       lane, "a load before the second frame is taken");
   okl(content_load_state_in_progress(NULL),
       lane, "and counts as pending");
   gate_checks(threaded, 50);
   okl(memcmp(expect, core_mem, sz) != 0 && !told_calls,
       lane, "nothing is loaded before the first frame");
   stub_video.frame_count = 1;
   gate_checks(threaded, 50);
   okl(memcmp(expect, core_mem, sz) != 0 && !told_calls
         && content_load_state_in_progress(NULL),
       lane, "nor before the second");

   stub_video.frame_count = 2;
   gate_settle(threaded);
   okl(memcmp(expect, core_mem, sz) == 0,
       lane, "the state loads once the second frame is in");
   okl(told_calls == 1 && !told_error && !queue_busy()
         && !content_load_state_in_progress(NULL),
       lane, "its caller is told, and nothing is left waiting");

   /* content closed while one waits: its caller is told it did not
    * happen, and the next load is not kept waiting by what is left */
   memset(core_mem, 0xA5, sz);
   stub_video.frame_count = 0;
   told_calls = 0;
   okl(content_load_state_notify(path, false, false, told_cb, NULL),
       lane, "a second load before the second frame is taken");
   gate_checks(threaded, 5);
   content_reset_savestate_backups();
   okl(told_calls == 1 && told_error
         && !content_load_state_in_progress(NULL),
       lane, "a waiting load is told when the content goes");
   stub_video.frame_count = 1000;
   gate_settle(threaded);
   okl(!queue_busy() && memcmp(expect, core_mem, sz) != 0,
       lane, "and is not loaded afterwards");
   told_calls = 0;
   okl(content_load_state_notify(path, false, false, told_cb, NULL),
       lane, "a load after that is taken");
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error
         && memcmp(expect, core_mem, sz) == 0,
       lane, "and loads");

   free(expect);
   filestream_delete(path);
}

/* -----------------------------------------------------------------
 * skip_backup_undo: an overwrite whose held backup read is skipped,
 * its file gone meanwhile, replaced nothing, so there is nothing for
 * Undo Save to put back.
 * ----------------------------------------------------------------- */
static void test_skip_backup_undo(void)
{
   const char *path  = "sst_skip_undo.state";
   const char *other = "sst_skip_other.state";
   bool undone;

   frontend_reset();
   content_reset_savestate_backups();
   filestream_delete(path);
   filestream_delete(other);
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   memset(core_mem, 0x11, core_len);
   content_save_state(other, true);
   pump(1000);
   content_save_state(path, true);
   pump(1000);
   memset(core_mem, 0x22, core_len);
   content_save_state(path, true);
   pump(1000);
   stub_video.frame_count = 1;
   okf(content_load_state(other, false, false), "skip: a load waits for frame two");
   memset(core_mem, 0x33, core_len);
   okf(content_save_state(path, true), "skip: the overwrite is held behind it");
   filestream_delete(path);
   stub_video.frame_count = 2;
   pump(10000);
   undone = content_undo_save_state();
   pump(1000);
   memset(core_mem, 0x88, core_len);
   content_load_state(path, false, false);
   pump(1000);
   okf(!undone && core_mem[0] == 0x33,
         "skip: the last save replaced nothing, so nothing is undone");
   filestream_delete(path);
   filestream_delete(other);
}

/* -----------------------------------------------------------------
 * Core-written save items during state loads (FLUSH / copy / W2 / RELOAD)
 * ----------------------------------------------------------------- */
static void si_rmtree(const char *dir)
{
   size_t i;
   struct string_list *list = dir_list_new(dir, NULL, true, true,
         false, false);
   if (list)
   {
      for (i = 0; i < list->size; i++)
      {
         const char *p = list->elems[i].data;
         if (path_is_directory(p))
            si_rmtree(p);
         else
            filestream_delete(p);
      }
      dir_list_free(list);
   }
   path_rmdir(dir);
}

static bool si_file_holds(const char *path, uint8_t byte, size_t len)
{
   void *buf = NULL;
   int64_t n = 0;
   size_t i;
   bool ok;
   if (!filestream_read_file(path, &buf, &n) || n != (int64_t)len)
   {
      free(buf);
      return false;
   }
   ok = true;
   for (i = 0; i < len; i++)
      if (((const uint8_t*)buf)[i] != byte)
      {
         ok = false;
         break;
      }
   free(buf);
   return ok;
}

static unsigned si_count_dir(const char *dir, enum save_backup_reason reason,
      uint8_t byte, size_t len)
{
   unsigned i, n = 0;
   struct string_list *list = dir_list_new(dir, NULL, false, true,
         false, false);
   struct save_backup_name name;
   if (!list)
      return 0;
   for (i = 0; i < list->size; i++)
   {
      const char *p = list->elems[i].data;
      if (     save_backups_parse(path_basename(p), &name)
            && name.reason == reason
            && (len == 0 || si_file_holds(p, byte, len)))
         n++;
   }
   dir_list_free(list);
   return n;
}

static unsigned si_count_recovery_dir(const char *dir, const char *path,
      uint8_t byte, size_t len, bool del)
{
   unsigned i, n = 0;
   struct string_list *list = dir_list_new(dir, NULL, false, true,
         false, false);
   struct save_backup_name name;
   const char *base = path_basename(path);
   if (!list)
      return 0;
   for (i = 0; i < list->size; i++)
   {
      const char *p  = list->elems[i].data;
      const char *fn = path_basename(p);
      if (     save_backups_parse(fn, &name)
            && name.reason == SAVE_BACKUP_UNSAVED
            && !strncmp(fn, base, name.game_len)
            && (len == 0 || si_file_holds(p, byte, len)))
      {
         n++;
         if (del)
            filestream_delete(p);
      }
   }
   dir_list_free(list);
   return n;
}

static unsigned si_count_recovery(const char *path, uint8_t byte, size_t len)
{
   char p[PATH_MAX_LENGTH];
   unsigned n = 0;
   if (save_backups_dir(p, sizeof(p), path))
      n += si_count_recovery_dir(p, path, byte, len, false);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_CONFIG, false))
      n += si_count_recovery_dir(p, path, byte, len, false);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_APP_DATA, false))
      n += si_count_recovery_dir(p, path, byte, len, false);
   return n;
}

static void si_clear_recovery(const char *path)
{
   char p[PATH_MAX_LENGTH];
   if (save_backups_dir(p, sizeof(p), path))
      si_count_recovery_dir(p, path, 0, 0, true);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_CONFIG, false))
      si_count_recovery_dir(p, path, 0, 0, true);
   if (save_backups_place_dir(p, sizeof(p), path,
            SAVE_BACKUPS_PLACE_APP_DATA, false))
      si_count_recovery_dir(p, path, 0, 0, true);
}

#define TEST_CF_MAX 4
static struct
{
   char path[TEST_CF_MAX][PATH_MAX_LENGTH];
   uint8_t mem[TEST_CF_MAX][64];
   size_t len[TEST_CF_MAX];
   int flush_polls[TEST_CF_MAX];
   int flush_left[TEST_CF_MAX];
   unsigned flush_res[TEST_CF_MAX];
   int reload_polls[TEST_CF_MAX];
   int reload_left[TEST_CF_MAX];
   unsigned reload_res[TEST_CF_MAX];
   unsigned flush_calls;
   unsigned reload_calls;
   unsigned last_reload_item;
   bool flushing_writes[TEST_CF_MAX];
} cf_st;

static void cf_reset(void)
{
   memset(&cf_st, 0, sizeof(cf_st));
   core_unser_calls      = 0;
   core_unser_fails      = false;
   core_unser_write_path = NULL;
   core_unser_write_byte = 0;
   core_unser_write_len  = 0;
   core_unser_hook       = NULL;
   __atomic_store_n(&open_fail_path, NULL, __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_recover_match, NULL, __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_w2_path, NULL, __ATOMIC_RELEASE);
   notices_pushed = 0;
   notice_last[0] = '\0';
}

static unsigned RETRO_CALLCONV cf_request(unsigned item, unsigned op)
{
   if (item >= TEST_CF_MAX)
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   if (op == RETRO_SAVE_OP_FLUSH)
   {
      cf_st.flush_calls++;
      if (cf_st.flush_polls[item] > 0)
      {
         cf_st.flush_left[item] = cf_st.flush_polls[item];
         return RETRO_SAVE_RESULT_PENDING;
      }
      if (cf_st.flush_res[item] == RETRO_SAVE_RESULT_DONE
            && cf_st.flushing_writes[item] && cf_st.len[item])
         filestream_write_file(cf_st.path[item], cf_st.mem[item],
               (int64_t)cf_st.len[item]);
      return cf_st.flush_res[item];
   }
   if (op == RETRO_SAVE_OP_RELOAD)
   {
      cf_st.reload_calls++;
      cf_st.last_reload_item = item;
      if (cf_st.reload_polls[item] > 0)
      {
         cf_st.reload_left[item] = cf_st.reload_polls[item];
         return RETRO_SAVE_RESULT_PENDING;
      }
      if (cf_st.reload_res[item] == RETRO_SAVE_RESULT_DONE && cf_st.len[item])
      {
         void *buf = NULL;
         int64_t n = 0;
         if (filestream_read_file(cf_st.path[item], &buf, &n)
               && n == (int64_t)cf_st.len[item])
            memcpy(cf_st.mem[item], buf, cf_st.len[item]);
         free(buf);
      }
      return cf_st.reload_res[item];
   }
   return RETRO_SAVE_RESULT_UNSUPPORTED;
}

static unsigned RETRO_CALLCONV cf_get_result(unsigned item, unsigned op)
{
   if (item >= TEST_CF_MAX)
      return RETRO_SAVE_RESULT_FAILED;
   if (op == RETRO_SAVE_OP_FLUSH)
   {
      if (--cf_st.flush_left[item] > 0)
         return RETRO_SAVE_RESULT_PENDING;
      if (cf_st.flush_res[item] == RETRO_SAVE_RESULT_DONE
            && cf_st.flushing_writes[item] && cf_st.len[item])
         filestream_write_file(cf_st.path[item], cf_st.mem[item],
               (int64_t)cf_st.len[item]);
      return cf_st.flush_res[item];
   }
   if (op == RETRO_SAVE_OP_RELOAD)
   {
      if (--cf_st.reload_left[item] > 0)
         return RETRO_SAVE_RESULT_PENDING;
      if (cf_st.reload_res[item] == RETRO_SAVE_RESULT_DONE && cf_st.len[item])
      {
         void *buf = NULL;
         int64_t n = 0;
         if (filestream_read_file(cf_st.path[item], &buf, &n)
               && n == (int64_t)cf_st.len[item])
            memcpy(cf_st.mem[item], buf, cf_st.len[item]);
         free(buf);
      }
      return cf_st.reload_res[item];
   }
   return RETRO_SAVE_RESULT_FAILED;
}

static unsigned RETRO_CALLCONV cf_redirect(unsigned item, const char *path)
{
   if (item >= TEST_CF_MAX)
      return RETRO_SAVE_RESULT_FAILED;
   strlcpy(cf_st.path[item], path, sizeof(cf_st.path[item]));
   return RETRO_SAVE_RESULT_DONE;
}

static struct retro_save_item cf_make_item(const char *id, const char *label,
      const char *path, unsigned scope, unsigned rel, unsigned timing)
{
   struct retro_save_item it;
   memset(&it, 0, sizeof(it));
   it.id             = id;
   it.label          = label;
   it.storage        = RETRO_SAVE_STORAGE_CORE_FILE;
   it.root           = RETRO_SAVE_ROOT_ABSOLUTE;
   it.path           = path;
   it.scope          = scope;
   it.state_relation = rel;
   it.write_timing   = timing;
   return it;
}

static void cf_setup_paths(struct save_items_paths *p, const char *dir,
      const char *cfg)
{
   memset(p, 0, sizeof(*p));
   p->core         = "Core";
   p->save_root    = dir;
   p->savefile_dir = dir;
   p->state_root   = dir;
   p->system_dir   = dir;
   save_backups_set_roots(dir, dir, NULL, dir, cfg, NULL, "Core");
}

static void cf_register_one(const char *dir, const char *cfg,
      const char *id, const char *label, const char *path,
      unsigned scope, unsigned rel, unsigned timing, bool with_req)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item item;
   struct save_items_paths p;

   save_items_clear();
   save_items_loading();
   memset(&fi, 0, sizeof(fi));
   fi.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   fi.storage_kinds     = RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE);
   fi.features          = RETRO_SAVE_FEATURE_REQUESTS;
   okf(save_items_get_frontend_interface(&fi, RETRO_SAVE_INSTANCE_PRIMARY,
            RETRO_SAVE_COMPRESSION_OFF), "si: got primary interface");

   item = cf_make_item(id, label, path, scope, rel, timing);
   memset(&iface, 0, sizeof(iface));
   iface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   iface.num_items         = 1;
   iface.item_size         = sizeof(item);
   iface.items             = &item;
   iface.request           = with_req ? cf_request : NULL;
   iface.get_result        = with_req ? cf_get_result : NULL;
   iface.redirect          = cf_redirect;
   cf_setup_paths(&p, dir, cfg);
   okf(save_items_register(&iface, &p), "si: registered item");
   save_items_drop_previous();
}

static void si_poll_requests(void)
{
   int i;
   for (i = 0; i < 16 && save_items_state_get_ptr()->requests; i++)
      save_items_poll();
}

/* -----------------------------------------------------------------
 * Snapshot API & core-file state-load FLUSH / copy / W2 / RELOAD
 * ----------------------------------------------------------------- */
static void test_state_items_flush_copy_reload(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_flush";
   const char *cfg  = "sst_si_flush/cfg";
   const char *redir = "sst_si_flush/net";
   const char *st   = "sst_si_flush/test.state";
   const char *card = "sst_si_flush/card.mcd";
   const char *bak  = "sst_si_flush/backups";
   struct save_item_state_entry *snaps = NULL;
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[4];
   struct save_items_paths p;
   unsigned count, i;
   int spins;

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   retro_vfs_mkdir_impl(redir);

   /* 1. Snapshot descriptor API checks: read_only, scopes, redirect, request */
   save_items_clear();
   save_items_loading();
   memset(&fi, 0, sizeof(fi));
   fi.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   fi.storage_kinds     = RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE);
   fi.features          = RETRO_SAVE_FEATURE_REQUESTS;
   save_items_get_frontend_interface(&fi, RETRO_SAVE_INSTANCE_PRIMARY,
         RETRO_SAVE_COMPRESSION_OFF);
   items[0] = cf_make_item("shared_wf", "Shared Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_DEBOUNCED);
   items[1] = cf_make_item("game_ov", "Game File", "sst_si_flush/game.bin",
         RETRO_SAVE_SCOPE_GAME, RETRO_SAVE_STATE_LOAD_OVERWRITES,
         RETRO_SAVE_WRITE_THROUGH);
   items[2] = cf_make_item("none_rel", NULL, "sst_si_flush/none.bin",
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_NOT_IN_STATE,
         RETRO_SAVE_WRITE_DEBOUNCED);
   items[3] = cf_make_item("ro_card", NULL, "sst_si_flush/ro.bin",
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_DEBOUNCED);
   items[3].storage = RETRO_SAVE_STORAGE_CORE_FOLDER;
   memset(&iface, 0, sizeof(iface));
   iface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   iface.num_items         = 4;
   iface.item_size         = sizeof(items[0]);
   iface.items             = items;
   iface.request           = cf_request;
   iface.get_result        = cf_get_result;
   iface.redirect          = cf_redirect;
   cf_setup_paths(&p, dir, cfg);
   save_items_register(&iface, &p);
   save_items_drop_previous();

   count = save_items_state_snapshots(&snaps, false);
   okl(count == 2 && snaps != NULL, lane,
         "snapshots: collects only CORE_FILE LOAD_* items");
   if (count == 2)
   {
      okl(     !strcmp(snaps[0].id, "shared_wf")
            && snaps[0].restore && snaps[0].writes_file
            && snaps[0].needs_flush && snaps[0].can_reload
            && !strcmp(snaps[1].id, "game_ov")
            && !snaps[1].restore && !snaps[1].writes_file
            && !snaps[1].needs_flush && snaps[1].can_reload,
            lane, "snapshots: block=false scope & flags exact");
   }
   save_items_state_snapshots_free(snaps, count);
   snaps = NULL;
   count = save_items_state_snapshots(&snaps, true);
   okl(count == 2 && snaps[1].restore, lane,
         "snapshots: block=true restores GAME item too");
   save_items_state_snapshots_free(snaps, count);

   /* Redirect prefers it->redirect over it->path */
   save_items_redirect_session(redir, false, NULL, NULL);
   snaps = NULL;
   count = save_items_state_snapshots(&snaps, false);
   okl(count == 2 && strstr(snaps[0].path, "net") != NULL, lane,
         "snapshots: uses it->redirect when redirected");
   save_items_state_snapshots_free(snaps, count);
   save_items_redirect_session(NULL, false, NULL, NULL);

   /* READ_ONLY returns 0 and never calls request */
   save_items_get_frontend_interface(&fi, RETRO_SAVE_INSTANCE_READ_ONLY,
         RETRO_SAVE_COMPRESSION_OFF);
   okl(save_items_state_snapshots(&snaps, true) == 0 && snaps == NULL
         && !save_items_can_request(0),
         lane, "snapshots: READ_ONLY disables snapshots and requests");
   save_items_clear();

   /* 2. Full FLUSH (PENDING x2) -> frame hold -> copy -> W2 -> RELOAD */
   core_fill(3 * TEST_SAVE_STATE_CHUNK);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);
   memset(core_mem, 0x99, core_len);

   cf_register_one(dir, cfg, "card", "Memory Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_DEBOUNCED, true);
   strlcpy(cf_st.path[0], card, sizeof(cf_st.path[0]));
   cf_st.len[0]             = 32;
   memset(cf_st.mem[0], 0x22, cf_st.len[0]);
   memset(cf_st.mem[1], 0x10, 32);
   filestream_write_file(card, cf_st.mem[1], 32); /* stale on-disk bytes */
   cf_st.flush_polls[0]     = 3;
   cf_st.flush_res[0]       = RETRO_SAVE_RESULT_DONE;
   cf_st.flushing_writes[0] = true;
   cf_st.reload_res[0]      = RETRO_SAVE_RESULT_DONE;
   core_unser_write_path    = card;
   core_unser_write_byte    = 0x44;
   core_unser_write_len     = 32;

   told_calls = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "flush_copy_reload: load pushed");
   okl(content_load_state_holds_frames(), lane,
         "flush_copy_reload: holds frames while FLUSH is pending");
   okl(cf_st.flush_calls == 1 && !core_unser_calls, lane,
         "flush_copy_reload: FLUSH requested before worker copy/load");

   /* Let state_flush_gate_handler poll FLUSH: first poll still leaves it PENDING */
   task_queue_check();
   okl(content_load_state_holds_frames() && !core_unser_calls
         && cf_st.flush_left[0] == 2, lane,
         "flush_copy_reload: gate polls FLUSH and keeps hold while pending");

   /* Gate + worker + apply + RELOAD finish without external save_items_poll() */
   for (spins = 0; spins < 20000 && content_load_state_in_progress(NULL); spins++)
   {
      task_queue_check();
      if (threaded)
         retro_sleep(1);
   }
   okl(!content_load_state_in_progress(NULL) && !content_load_state_holds_frames(),
         lane, "flush_copy_reload: load finished and frame hold cleared");
   okl(told_calls == 1 && !told_error && core_unser_calls == 1,
         lane, "flush_copy_reload: callback notified with no error");
   okl(si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x22, 32) == 1,
         lane, "flush_copy_reload: backup holds flushed bytes 0x22");
   okl(si_file_holds(card, 0x22, 32), lane,
         "flush_copy_reload: W2 overwrote core's 0x44 back to 0x22");
   okl(cf_st.reload_calls == 1 && !tmp_exists(card), lane,
         "flush_copy_reload: RELOAD requested and no .tmp leftover");
   for (i = 0; i < 32 && cf_st.mem[0][i] == 0x22; i++);
   okl(i == 32, lane, "flush_copy_reload: core buffer untouched/reloaded 0x22");

   /* 3. LOAD_OVERWRITES calls RELOAD without W2 file writeback */
   core_unser_write_path = NULL;
   cf_register_one(dir, cfg, "ov", "Override Item", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_OVERWRITES,
         RETRO_SAVE_WRITE_THROUGH, true);
   memset(cf_st.mem[0], 0x55, 32);
   cf_st.reload_calls = 0;
   told_calls         = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "flush_copy_reload: LOAD_OVERWRITES pushed");
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && cf_st.reload_calls == 1
         && si_file_holds(card, 0x22, 32) && cf_st.mem[0][0] == 0x22,
         lane, "flush_copy_reload: LOAD_OVERWRITES reloaded without rewrite");

   /* 4. GAME scope with block_sram_overwrite=false copies without W2/RELOAD */
   cf_register_one(dir, cfg, "gm", "Game Item", card,
         RETRO_SAVE_SCOPE_GAME, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_THROUGH, true);
   core_unser_write_path = card;
   core_unser_write_byte = 0x77;
   core_unser_write_len  = 32;
   stub_settings.bools.block_sram_overwrite = false;
   cf_st.reload_calls = 0;
   okl(content_load_state(st, false, false),
         lane, "flush_copy_reload: GAME scope pushed");
   gate_settle(threaded);
   okl(cf_st.reload_calls == 0 && si_file_holds(card, 0x77, 32),
         lane, "flush_copy_reload: GAME scope with block=false skips W2/RELOAD");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_unreadable(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_unread";
   const char *cfg  = "sst_si_unread/cfg";
   const char *st   = "sst_si_unread/test.state";
   const char *card = "sst_si_unread/card.mcd";
   const char *bak  = "sst_si_unread/backups";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);
   memset(core_mem, 0x77, core_len);

   cf_register_one(dir, cfg, "card", "Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_THROUGH, true);
   filestream_write_file(card, "NONEMPTY", 8);
   __atomic_store_n(&open_fail_path, card, __ATOMIC_RELEASE);

   told_calls = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "unreadable: load accepted before read check");
   gate_settle(threaded);
   __atomic_store_n(&open_fail_path, NULL, __ATOMIC_RELEASE);

   okl(told_calls == 1 && told_error && !core_unser_calls
         && core_mem[0] == 0x77 && !content_load_state_holds_frames(),
         lane, "unreadable: load refused before unserialize and hold cleared");
   okl(si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0, 0) == 0,
         lane, "unreadable: no backup copy written");
   okl(notices_pushed > 0 && strstr(notice_last, "State not loaded") != NULL,
         lane, "unreadable: MSG_SAVE_ITEM_STATE_REFUSED emitted");

   /* Missing / 0-byte files are not refused (e->empty = true) */
   filestream_delete(card);
   core_unser_calls = 0;
   told_calls       = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "unreadable: missing core file pushed");
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && core_unser_calls == 1
         && core_mem[0] == 0x11,
         lane, "unreadable: missing core file allowed as empty");

   filestream_write_file(card, "", 0);
   memset(core_mem, 0x88, core_len);
   core_unser_calls = 0;
   told_calls       = 0;
   content_load_state_notify(st, false, false, told_cb, NULL);
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && core_unser_calls == 1
         && core_mem[0] == 0x11,
         lane, "unreadable: 0-byte core file allowed as empty");

   /* Directory at e->path is refused before opening/allocating */
   filestream_delete(card);
   retro_vfs_mkdir_impl(card);
   memset(core_mem, 0x99, core_len);
   core_unser_calls = 0;
   told_calls       = 0;
   notices_pushed   = 0;
   notice_last[0]   = '\0';
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "unreadable: directory path accepted before read check");
   gate_settle(threaded);
   okl(told_calls == 1 && told_error && !core_unser_calls
         && core_mem[0] == 0x99 && !content_load_state_holds_frames(),
         lane, "unreadable: directory path refused before unserialize and hold cleared");
   okl(si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0, 0) == 0,
         lane, "unreadable: directory path wrote no backup copy");
   okl(notices_pushed > 0 && strstr(notice_last, "State not loaded") != NULL,
         lane, "unreadable: directory path emitted MSG_SAVE_ITEM_STATE_REFUSED");
   si_rmtree(card);

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_uncopyable(bool threaded)
{
   const char *lane  = threaded ? "threaded queue" : "queue";
   const char *dir   = "sst_si_uncopy";
   const char *cfg   = "sst_si_uncopy/cfg";
   const char *st    = "sst_si_uncopy/test.state";
   const char *card0 = "sst_si_uncopy/card0.mcd";
   const char *card1 = "sst_si_uncopy/card1.mcd";
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p;
   int changes_before;

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);
   memset(core_mem, 0x77, core_len);

   save_items_clear();
   save_items_loading();
   memset(&fi, 0, sizeof(fi));
   fi.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   fi.storage_kinds     = RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE);
   fi.features          = RETRO_SAVE_FEATURE_REQUESTS;
   save_items_get_frontend_interface(&fi, RETRO_SAVE_INSTANCE_PRIMARY,
         RETRO_SAVE_COMPRESSION_OFF);
   items[0] = cf_make_item("c0", "Card 0", card0, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_THROUGH);
   items[1] = cf_make_item("c1", "Card 1", card1, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_THROUGH);
   memset(&iface, 0, sizeof(iface));
   iface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   iface.num_items         = 2;
   iface.item_size         = sizeof(items[0]);
   iface.items             = items;
   iface.request           = cf_request;
   iface.get_result        = cf_get_result;
   cf_setup_paths(&p, dir, cfg);
   save_items_register(&iface, &p);
   save_items_drop_previous();

   filestream_write_file(card0, "AAAA", 4);
   filestream_write_file(card1, "BBBB", 4);
   /* Block backups copy on both; block recovery only on card1 -> card0
    * writes a recovery file first, then card1 fails OPEN 2 (b) so card0's
    * recovery file MUST be deleted. */
   __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_recover_match, "card1", __ATOMIC_RELEASE);
   changes_before = save_backups_changes();

   told_calls = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "uncopyable: load accepted");
   gate_settle(threaded);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_recover_match, NULL, __ATOMIC_RELEASE);

   okl(told_calls == 1 && told_error && !core_unser_calls
         && core_mem[0] == 0x77 && !content_load_state_holds_frames(),
         lane, "uncopyable: load refused without unserialize");
   okl(si_count_recovery(card0, 0, 0) == 0
         && save_backups_changes() > changes_before,
         lane, "uncopyable: OPEN 2 (b) deleted earlier recovery file and bumped changes");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_r9_reload_done_and_fail(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_r9";
   const char *cfg  = "sst_si_r9/cfg";
   const char *st   = "sst_si_r9/test.state";
   const char *card = "sst_si_r9/card.mcd";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);

   /* (a) Copy fails -> recovery written -> RELOAD PENDING x2 -> DONE deletes recovery */
   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_THROUGH, true);
   cf_st.len[0]          = 16;
   cf_st.reload_polls[0] = 2;
   cf_st.reload_res[0]   = RETRO_SAVE_RESULT_DONE;
   memset(cf_st.mem[1], 0x22, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   core_unser_write_path = card;
   core_unser_write_byte = 0x55;
   core_unser_write_len  = 16;
   __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);

   told_calls = 0;
   content_load_state_notify(st, false, false, told_cb, NULL);
   gate_settle(threaded);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);

   okl(told_calls == 1 && !told_error && si_file_holds(card, 0x22, 16),
         lane, "r9_done: load and W2 succeeded");
   okl(save_items_state_get_ptr()->requests == 1
         && si_count_recovery(card, 0x22, 16) == 1,
         lane, "r9_done: recovery file KEPT while RELOAD is PENDING");
   save_items_poll(); /* poll 1: still PENDING */
   okl(save_items_state_get_ptr()->requests == 1
         && si_count_recovery(card, 0x22, 16) == 1,
         lane, "r9_done: recovery file still kept until DONE");
   save_items_poll(); /* poll 2: DONE */
   okl(save_items_state_get_ptr()->requests == 0
         && si_count_recovery(card, 0x22, 16) == 0,
         lane, "r9_done: recovery file deleted ONLY after RELOAD DONE");

   /* (b) RELOAD PENDING -> FAILED keeps recovery file and shows ROLLED_BACK */
   cf_st.reload_polls[0] = 2;
   cf_st.reload_res[0]   = RETRO_SAVE_RESULT_FAILED;
   notices_pushed        = 0;
   notice_last[0]        = '\0';
   __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);
   content_load_state_notify(st, false, false, told_cb, NULL);
   gate_settle(threaded);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);
   si_poll_requests();
   okl(si_count_recovery(card, 0x22, 16) == 1
         && notices_pushed > 0 && strstr(notice_last, "could not be reloaded") != NULL,
         lane, "r9_fail: recovery file KEPT and MSG_SAVE_ITEM_STATE_ROLLED_BACK shown");

   /* (c) W2 commit failure keeps recovery file and skips RELOAD */
   si_clear_recovery(card);
   cf_st.reload_polls[0] = 0;
   cf_st.reload_res[0]   = RETRO_SAVE_RESULT_DONE;
   cf_st.reload_calls    = 0;
   notices_pushed        = 0;
   notice_last[0]        = '\0';
   __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_w2_path, card, __ATOMIC_RELEASE);
   content_load_state_notify(st, false, false, told_cb, NULL);
   gate_settle(threaded);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);
   __atomic_store_n(&refuse_w2_path, NULL, __ATOMIC_RELEASE);
   okl(cf_st.reload_calls == 0 && !tmp_exists(card)
         && si_count_recovery(card, 0x22, 16) == 1
         && notices_pushed > 0 && strstr(notice_last, "could not be reloaded") != NULL,
         lane, "r9_w2_fail: recovery kept, no RELOAD, no .tmp leftover");

   /* (d) Pre-existing recovery file with same bytes is NOT deleted by RELOAD DONE */
   {
      char prior_rec[PATH_MAX_LENGTH];
      size_t prior_len;
      si_clear_recovery(card);
      prior_len = save_backups_recover_new(prior_rec, sizeof(prior_rec), card,
            cf_st.mem[1], 16, true);
      okl(prior_len > 0 && si_count_recovery(card, 0x22, 16) == 1,
            lane, "r9_prior: pre-existing recovery file created");
      cf_st.reload_polls[0] = 0;
      cf_st.reload_res[0]   = RETRO_SAVE_RESULT_DONE;
      cf_st.reload_calls    = 0;
      __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);
      content_load_state_notify(st, false, false, told_cb, NULL);
      gate_settle(threaded);
      __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);
      okl(cf_st.reload_calls == 1
            && si_count_recovery(card, 0x22, 16) == 1
            && path_is_valid(prior_rec),
            lane, "r9_prior: pre-existing recovery file kept after RELOAD DONE");
   }

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_reload_clear(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_rclear";
   const char *cfg  = "sst_si_rclear/cfg";
   const char *st   = "sst_si_rclear/test.state";
   const char *card = "sst_si_rclear/card.mcd";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);

   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_THROUGH, true);
   cf_st.len[0]          = 16;
   cf_st.reload_polls[0] = 5;
   cf_st.reload_res[0]   = RETRO_SAVE_RESULT_DONE;
   memset(cf_st.mem[1], 0x22, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   __atomic_store_n(&refuse_copy_match, "card", __ATOMIC_RELEASE);

   content_load_state_notify(st, false, false, told_cb, NULL);
   gate_settle(threaded);
   __atomic_store_n(&refuse_copy_match, NULL, __ATOMIC_RELEASE);

   okl(save_items_state_get_ptr()->requests == 1, lane,
         "reload_clear: RELOAD request is pending");
   notices_pushed = 0;
   notice_last[0] = '\0';
   /* Close/teardown while RELOAD is PENDING */
   save_items_clear();
   okl(si_count_recovery(card, 0x22, 16) == 1
         && notices_pushed > 0 && strstr(notice_last, "could not be reloaded") != NULL,
         lane, "reload_clear: save_items_clear keeps recovery and frees ctx");

   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_undo_and_ram_async(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_async";
   const char *cfg  = "sst_si_async/cfg";
   const char *st   = "sst_si_async/test.state";
   const char *card = "sst_si_async/card.mcd";
   const char *bak  = "sst_si_async/backups";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);

   /* 1. Sync path when 0 core-written LOAD_* snapshots exist */
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);
   memset(core_mem, 0x22, core_len);
   content_load_state(st, false, false);
   gate_settle(threaded);
   okl(!content_undo_load_buf_is_empty() && core_mem[0] == 0x11,
         lane, "undo_ram_async: baseline undo_load_buf ready");
   told_calls = 0;
   okl(content_undo_load_state_notify(told_cb, NULL) && told_calls == 1
         && !told_error && core_mem[0] == 0x22
         && !content_load_state_holds_frames(),
         lane, "undo_ram_async: sync undo_load runs callback inline when 0 items");

   memset(core_mem, 0x33, core_len);
   okl(content_save_state_to_ram(), lane, "undo_ram_async: saved to RAM");
   memset(core_mem, 0x44, core_len);
   told_calls = 0;
   okl(content_load_state_from_ram_notify(told_cb, NULL) && told_calls == 1
         && !told_error && core_mem[0] == 0x33
         && !content_load_state_holds_frames(),
         lane, "undo_ram_async: sync ram_load runs callback inline when 0 items");

   /* 2. Async held path when CORE_FILE LOAD_WRITES_FILE is registered */
   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_DEBOUNCED, true);
   strlcpy(cf_st.path[0], card, sizeof(cf_st.path[0]));
   cf_st.len[0]             = 16;
   memset(cf_st.mem[0], 0x55, 16);
   filestream_write_file(card, cf_st.mem[0], 16);
   cf_st.flush_polls[0]     = 2;
   cf_st.flush_res[0]       = RETRO_SAVE_RESULT_DONE;
   cf_st.flushing_writes[0] = true;
   cf_st.reload_res[0]      = RETRO_SAVE_RESULT_DONE;
   core_unser_write_path    = card;
   core_unser_write_byte    = 0xAA;
   core_unser_write_len     = 16;

   /* Test refusal keeps undo_load_buf intact */
   __atomic_store_n(&open_fail_path, card, __ATOMIC_RELEASE);
   told_calls = 0;
   okl(content_undo_load_state_notify(told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "undo_ram_async: undo_load queues async and holds frames");
   gate_settle(threaded);
   __atomic_store_n(&open_fail_path, NULL, __ATOMIC_RELEASE);
   okl(told_calls == 1 && told_error && !content_undo_load_buf_is_empty()
         && !content_load_state_holds_frames() && core_mem[0] == 0x33,
         lane, "undo_ram_async: refused undo_load keeps undo_load_buf intact");

   /* Now allow undo_load to succeed asynchronously */
   told_calls       = 0;
   cf_st.flush_calls  = 0;
   cf_st.reload_calls = 0;
   okl(content_undo_load_state_notify(told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "undo_ram_async: retry undo_load holds frames");
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && !content_load_state_holds_frames()
         && core_mem[0] == 0x44 && cf_st.flush_calls >= 1
         && cf_st.reload_calls == 1 && si_file_holds(card, 0x55, 16)
         && si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x55, 16) >= 1,
         lane, "undo_ram_async: async undo_load flushed, copied, W2 wrote, RELOADed");

   /* Async RAM load: refusal leaves ram_buf intact; retry succeeds */
   __atomic_store_n(&open_fail_path, card, __ATOMIC_RELEASE);
   told_calls = 0;
   okl(content_load_state_from_ram_notify(told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "undo_ram_async: ram_load queues async and holds frames");
   gate_settle(threaded);
   __atomic_store_n(&open_fail_path, NULL, __ATOMIC_RELEASE);
   okl(told_calls == 1 && told_error && core_mem[0] == 0x44,
         lane, "undo_ram_async: refused ram_load keeps core unchanged");

   told_calls       = 0;
   cf_st.reload_calls = 0;
   okl(content_load_state_from_ram_notify(told_cb, NULL),
         lane, "undo_ram_async: retry ram_load still has intact ram_buf");
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && core_mem[0] == 0x33
         && cf_st.reload_calls == 1 && si_file_holds(card, 0x55, 16),
         lane, "undo_ram_async: retry ram_load restored 0x33 and RELOADed");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_flush_pending_wait(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_wait";
   const char *cfg  = "sst_si_wait/cfg";
   const char *st   = "sst_si_wait/test.state";
   const char *card = "sst_si_wait/card.mcd";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);

   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);
   memset(core_mem, 0x88, core_len);

   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_DEBOUNCED, true);
   strlcpy(cf_st.path[0], card, sizeof(cf_st.path[0]));
   cf_st.len[0]             = 16;
   memset(cf_st.mem[0], 0x22, 16);
   memset(cf_st.mem[1], 0x10, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   cf_st.flush_polls[0]     = 4;
   cf_st.flush_res[0]       = RETRO_SAVE_RESULT_DONE;
   cf_st.flushing_writes[0] = true;
   cf_st.reload_res[0]      = RETRO_SAVE_RESULT_DONE;
   core_unser_write_path    = card;
   core_unser_write_byte    = 0x66;
   core_unser_write_len     = 16;

   told_calls = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "flush_wait: load started with PENDING FLUSH");
   content_wait_for_load_state_task();
   okl(!content_load_state_in_progress(NULL)
         && !content_load_state_holds_frames()
         && told_calls == 1 && !told_error && core_mem[0] == 0x11
         && cf_st.reload_calls == 1 && si_file_holds(card, 0x22, 16),
         lane, "flush_wait: content_wait_for_load_state_task drained PENDING FLUSH");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_failed_load_and_backup_load(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_fail";
   const char *cfg  = "sst_si_fail/cfg";
   const char *st   = "sst_si_fail/test.state";
   const char *card = "sst_si_fail/card.mcd";
   const char *bak  = "sst_si_fail/backups";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);

   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);

   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_DEBOUNCED, true);
   cf_st.len[0]             = 16;
   memset(cf_st.mem[0], 0x22, 16);
   filestream_write_file(card, cf_st.mem[0], 16);
   cf_st.flush_res[0]       = RETRO_SAVE_RESULT_DONE;
   cf_st.reload_res[0]      = RETRO_SAVE_RESULT_DONE;

   /* 1. SAVE_TASK_FLAG_LOAD_TO_BACKUP_BUFF skips snapshot/flush/hold/copy */
   okl(content_load_state(st, true, false)
         && !content_load_state_holds_frames(),
         lane, "fail_backup: backup load does not hold frames");
   gate_settle(threaded);
   okl(cf_st.flush_calls == 0 && cf_st.reload_calls == 0
         && si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0, 0) == 0,
         lane, "fail_backup: backup load skipped FLUSH/copy/RELOAD");

   /* 2. retro_unserialize returning false deletes W2 .tmp and skips RELOAD */
   core_unser_fails = true;
   told_calls       = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "fail_backup: failed-unserialize load pushed");
   gate_settle(threaded);
   core_unser_fails = false;
   okl(told_calls == 1 && told_error && !content_load_state_holds_frames()
         && !tmp_exists(card) && cf_st.reload_calls == 0
         && si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x22, 16) == 1,
         lane, "fail_backup: failed unserialize kept backup, deleted .tmp, skipped RELOAD");

   /* 3. Cancel/discard held load while FLUSH is PENDING: ASan UAF & leak check */
   cf_st.flush_polls[0] = 10;
   told_calls           = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "fail_backup: held load waiting on PENDING FLUSH");
   content_reset_savestate_backups();
   okl(told_calls == 1 && told_error && !content_load_state_holds_frames(),
         lane, "fail_backup: reset discarded held load and cleared hold");
   save_items_clear(); /* fails pending FLUSH -> must not UAF undo! */
   gate_settle(threaded);
   okl(!content_load_state_in_progress(NULL), lane,
         "fail_backup: stale gate settles cleanly after reset");

   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static void test_state_items_replay_first_load(void)
{
   const char *dir  = "sst_si_replay";
   const char *cfg  = "sst_si_replay/cfg";
   const char *card = "sst_si_replay/card.mcd";
   const char *bak  = "sst_si_replay/backups";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);

   /* With request/get_result -> FLUSH + copy, never RELOAD */
   cf_register_one(dir, cfg, "card", "Card", card, RETRO_SAVE_SCOPE_SHARED,
         RETRO_SAVE_STATE_LOAD_WRITES_FILE, RETRO_SAVE_WRITE_DEBOUNCED, true);
   strlcpy(cf_st.path[0], card, sizeof(cf_st.path[0]));
   cf_st.len[0]             = 16;
   memset(cf_st.mem[0], 0x22, 16);
   memset(cf_st.mem[1], 0x10, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   cf_st.flush_polls[0]     = 0;
   cf_st.flush_res[0]       = RETRO_SAVE_RESULT_DONE;
   cf_st.flushing_writes[0] = true;
   cf_st.reload_res[0]      = RETRO_SAVE_RESULT_DONE;

   content_flush_saves_before_replay_load();
   okf(cf_st.flush_calls == 1 && cf_st.reload_calls == 0
         && !tmp_exists(card)
         && si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x22, 16) == 1
         && notices_pushed == 0,
         "replay_first: flushed and copied core file without RELOAD or warning");

   /* Without request/get_result -> copy + warn MSG_SAVE_ITEM_STATE_ROLLBACK */
   cf_register_one(dir, cfg, "card2", "Replay Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_DEBOUNCED, false);
   memset(cf_st.mem[0], 0x33, 16);
   filestream_write_file(card, cf_st.mem[0], 16);
   notices_pushed = 0;
   notice_last[0] = '\0';
   content_flush_saves_before_replay_load();
   okf(si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x33, 16) == 1
         && notices_pushed > 0 && strstr(notice_last, "may be rolled back") != NULL
         && cf_st.reload_calls == 0,
         "replay_first: copied core file and warned ROLLBACK when !can_reload");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static const char *unser_rereg_dir;
static const char *unser_rereg_cfg;
static const char *unser_rereg_card;

static void unser_reregister_cb(void)
{
   struct retro_save_interface iface;
   struct retro_save_item item;
   struct save_items_paths p;

   item = cf_make_item("card", "Card", unser_rereg_card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_THROUGH);
   memset(&iface, 0, sizeof(iface));
   iface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   iface.num_items         = 1;
   iface.item_size         = sizeof(item);
   iface.items             = &item;
   iface.request           = cf_request;
   iface.get_result        = cf_get_result;
   iface.redirect          = cf_redirect;
   cf_setup_paths(&p, unser_rereg_dir, unser_rereg_cfg);
   save_items_register(&iface, &p);
   save_items_drop_previous();
}

static void test_state_items_reregister_during_unserialize(bool threaded)
{
   const char *lane = threaded ? "threaded queue" : "queue";
   const char *dir  = "sst_si_rereg";
   const char *cfg  = "sst_si_rereg/cfg";
   const char *st   = "sst_si_rereg/test.state";
   const char *card = "sst_si_rereg/card.mcd";
   const char *bak  = "sst_si_rereg/backups";

   frontend_reset();
   content_reset_savestate_backups();
   cf_reset();
   si_rmtree(dir);
   retro_vfs_mkdir_impl(dir);
   retro_vfs_mkdir_impl(cfg);
   core_fill(4096);
   memset(core_mem, 0x11, core_len);
   content_save_state(st, true);
   gate_settle(threaded);

   unser_rereg_dir  = dir;
   unser_rereg_cfg  = cfg;
   unser_rereg_card = card;

   /* 1. SET_SAVE_INTERFACE inside retro_unserialize() aborts W2/RELOAD
    *    and leaves the backup intact even when item id matches. */
   cf_register_one(dir, cfg, "card", "Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_THROUGH, true);
   cf_st.len[0]        = 16;
   cf_st.reload_res[0] = RETRO_SAVE_RESULT_DONE;
   memset(cf_st.mem[1], 0x22, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   core_unser_write_path = card;
   core_unser_write_byte = 0x55;
   core_unser_write_len  = 16;
   core_unser_hook       = unser_reregister_cb;
   told_calls            = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL),
         lane, "rereg_unser: load pushed");
   gate_settle(threaded);
   core_unser_hook = NULL;
   okl(told_calls == 1 && !told_error && core_unser_calls == 1,
         lane, "rereg_unser: unserialize ran and notified");
   okl(si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x22, 16) == 1
         && si_file_holds(card, 0x55, 16) && !tmp_exists(card)
         && cf_st.reload_calls == 0,
         lane, "rereg_unser: backup intact, W2 skipped, .tmp cleaned, RELOAD skipped");

   /* 2. Drift between content_state_undo_prepare() and apply() (while FLUSH
    *    is PENDING) also aborts W2/RELOAD and leaves backup intact. */
   si_rmtree(bak);
   cf_reset();
   cf_register_one(dir, cfg, "card", "Card", card,
         RETRO_SAVE_SCOPE_SHARED, RETRO_SAVE_STATE_LOAD_WRITES_FILE,
         RETRO_SAVE_WRITE_DEBOUNCED, true);
   cf_st.len[0]         = 16;
   cf_st.flush_polls[0] = 3;
   cf_st.flush_res[0]   = RETRO_SAVE_RESULT_DONE;
   cf_st.reload_res[0]  = RETRO_SAVE_RESULT_DONE;
   memset(cf_st.mem[1], 0x33, 16);
   filestream_write_file(card, cf_st.mem[1], 16);
   core_unser_write_path = card;
   core_unser_write_byte = 0x66;
   core_unser_write_len  = 16;
   told_calls            = 0;
   okl(content_load_state_notify(st, false, false, told_cb, NULL)
         && content_load_state_holds_frames(),
         lane, "rereg_prepare: load held on PENDING FLUSH");
   unser_reregister_cb();
   gate_settle(threaded);
   okl(told_calls == 1 && !told_error && !content_load_state_holds_frames()
         && si_count_dir(bak, SAVE_BACKUP_BEFORE_STATE_LOAD, 0x33, 16) == 1
         && si_file_holds(card, 0x66, 16) && !tmp_exists(card)
         && cf_st.reload_calls == 0,
         lane, "rereg_prepare: prepare->apply drift kept backup and skipped W2/RELOAD");

   save_items_clear();
   save_backups_set_roots(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
   si_rmtree(dir);
}

static int run_default_lane(void)
{
   printf("== task_save.c I/O regression oracle ==\n");
   printf("   quantum %d B, tick budget %d us\n\n",
         TEST_SAVE_STATE_CHUNK, TEST_TICK_BUDGET_US);

   task_queue_init(false, msg_push_stub);

   test_budget_unlimited();
   test_budget_exhausted();
   test_roundtrip(0, "round-trip is byte-exact with an unexpired budget");
   test_roundtrip(TEST_TICK_BUDGET_US,
         "round-trip is byte-exact at one quantum per tick");
   test_close_waits_for_save();
   test_serialize_failure();
   test_failed_save_keeps_old();
   test_background_serialize_timing();
   test_open_failure();
   test_truncated_state();
   test_short_file();
   test_blocking_exclusion();
   test_undo_snapshot_reuses();
   test_undo_snapshot_grows();
   test_undo_snapshot_failure_keeps_previous();
   test_undo_allocates_nothing();
   test_notify_without_allocation();
   test_overwrite_keeps_slot(false);
   test_load_held_behind_save();
   test_state_load_kinds();
   test_state_load_guards();
   test_writes_counted();
   test_undo_save_slot();
   test_undo_save_refused_push();
   test_undo_save_during_write();
   test_load_sweeps_state_temps();
   test_undo_save_write_fails(false);
   test_undo_save_count();
   test_undo_save_twice();
   test_undo_save_during_backup();
   test_undo_save_not_backed_up();
   test_auto_state();
   test_auto_state_no_room();
   test_auto_state_close_synced();
   test_auto_state_close_fail_notice();
   test_auto_state_undo();
   test_manual_auto_slot_sets_aside();
   test_auto_state_skip_tick();
   test_auto_state_keep_push();
   test_auto_state_keep();
   test_auto_state_keep_read_fault(false);
   test_auto_state_policy_chain();
   test_thumbnail_on_success();
   test_thumbnail_fails();
   test_thumbnail_kept_until_shot();
   test_thumbnail_other_moment();
   test_long_names();
   test_state_temps_distinct();
   test_ram_state_temp_distinct();
   test_ram_state_file();
   test_load_waits_for_frames(false);
   test_pending_file_ownership();
   test_pruned_queued_backup();
   test_skip_backup_undo();
   test_queued_conversion_failure();
   test_close_with_pending_load(false);
   test_close_after_backup(false);
   test_task_failure_recovery(false);
   test_ram_flush_retry(false);
#ifdef HAVE_COMPRESSION
   test_undo_save_restores_file(false);
#endif
   test_backup_ownership(false);
   test_state_items_flush_copy_reload(false);
   test_state_items_unreadable(false);
   test_state_items_uncopyable(false);
   test_state_items_r9_reload_done_and_fail(false);
   test_state_items_reload_clear(false);
   test_state_items_undo_and_ram_async(false);
   test_state_items_flush_pending_wait(false);
   test_state_items_failed_load_and_backup_load(false);
   test_state_items_replay_first_load();
   test_state_items_reregister_during_unserialize(false);

   content_reset_savestate_backups();
   task_queue_deinit();
   free(core_mem);
   core_mem = NULL;
   return failures;
}

static int run_threaded_lane(void)
{
   printf("== task_save.c I/O regression oracle (threaded queue) ==\n\n");

   task_queue_init(true, msg_push_stub);

   test_threaded_roundtrip();
   test_auto_state_keep_threaded();
   test_auto_state_keep_read_fault(true);
   test_manual_auto_slot_threaded();
   test_auto_state_skip_tick_threaded();
   test_load_waits_for_frames(true);
   test_overwrite_keeps_slot(true);
   test_close_with_pending_load(true);
   test_close_after_backup(true);
   test_task_failure_recovery(true);
   test_ram_flush_retry(true);
#ifdef HAVE_COMPRESSION
   test_undo_save_restores_file(true);
#endif
   test_backup_ownership(true);
   test_undo_save_write_fails(true);
   test_state_items_flush_copy_reload(true);
   test_state_items_unreadable(true);
   test_state_items_uncopyable(true);
   test_state_items_r9_reload_done_and_fail(true);
   test_state_items_reload_clear(true);
   test_state_items_undo_and_ram_async(true);
   test_state_items_flush_pending_wait(true);
   test_state_items_failed_load_and_backup_load(true);
   test_state_items_reregister_during_unserialize(true);

   content_reset_savestate_backups();
   task_queue_deinit();
   free(core_mem);
   core_mem = NULL;
   return failures;
}

int main(int argc, char *argv[])
{
   if (argc > 1 && strcmp(argv[1], "conc") == 0)
      run_threaded_lane();
   else
      run_default_lane();

   printf("\n%s\n", failures ? "FAILURES" : "all checks passed");
   return failures;
}
