/* Shared save.c harness entry points. The includer can interpose hooks
 * while compiling the implementation, then supply its own core and VFS. */
#ifndef SAVE_IO_STUBS_H
#define SAVE_IO_STUBS_H

#include <stdarg.h>

#include "../../../save.c"

#ifdef filestream_atomic_in_place
#undef filestream_atomic_in_place
bool filestream_atomic_in_place(const char *path);
#endif
#ifdef filestream_write_file_atomic_synced
#undef filestream_write_file_atomic_synced
bool filestream_write_file_atomic_synced(const char *path, const void *data,
      int64_t size);
#endif

static runloop_state_t runloop_st;
static video_driver_state_t video_st;
static const char *scope_copy_id;
static unsigned scope_copy_registration;
static unsigned scope_copy_outcome;
static bool scope_saves_off;
static bool scope_option_changed;
static bool scope_probe_defer;
static struct save_scope_probe *scope_probe_waiting;

bool save_items_scope_copy_requested(const char *id)
{
   return scope_copy_id && string_is_equal(scope_copy_id, id)
      && scope_copy_registration == save_items_state_get_ptr()->registrations;
}

void save_items_scope_copy_result(unsigned outcome)
{
   scope_copy_outcome = outcome;
}

bool save_items_scope_copy_selected(core_option_manager_t *opts)
{
   (void)opts;
   return !scope_option_changed;
}

void save_items_scope_copy_carried(const char *id)
{
   (void)id;
}

static void finish_scope_probe(struct save_scope_probe *probe)
{
   while (save_scope_probe_step(probe))
      ;
   event_save_items_scope_facts(probe->registration, probe->facts);
   save_scope_probe_free(probe);
}

bool task_push_save_scope_probe(struct save_scope_probe *probe)
{
   if (scope_probe_defer)
      scope_probe_waiting = probe;
   else
      finish_scope_probe(probe);
   return true;
}

bool runloop_save_files_off(void)
{
   return scope_saves_off;
}

bool runloop_save_scope_held(const runloop_state_t *runloop_st)
{
   return runloop_st->save_load_hold != 0;
}

static void save_io_log(char level, const char *fmt, va_list args);

void RARCH_LOG(const char *fmt, ...)
{
   va_list args;
   va_start(args, fmt);
   save_io_log('I', fmt, args);
   va_end(args);
}

void RARCH_WARN(const char *fmt, ...)
{
   va_list args;
   va_start(args, fmt);
   save_io_log('W', fmt, args);
   va_end(args);
}

void RARCH_ERR(const char *fmt, ...)
{
   va_list args;
   va_start(args, fmt);
   save_io_log('E', fmt, args);
   va_end(args);
}

runloop_state_t *runloop_state_get_ptr(void)
{
   return &runloop_st;
}

video_driver_state_t *video_state_get_ptr(void)
{
   return &video_st;
}

static void ran(double fps)
{
   runloop_st.core_frames++;
   video_st.av_info.timing.fps = fps;
   event_save_items_ran();
}

/* As task_save.c's */
bool content_finish_tmp(const char *path, bool ok, bool sync)
{
   int  ret;
   char tmp_path[PATH_MAX_LENGTH];
   if (!filestream_atomic_temp_name(tmp_path, sizeof(tmp_path), path))
      return (sync
            ? filestream_finish_atomic_synced(path, ok)
            : filestream_finish_atomic(path, ok)) == 0;
   ret = sync
      ? filestream_finish_atomic_synced(path, ok)
      : filestream_finish_atomic_temp(path, tmp_path, ok);
   if (ret == 1 && path_is_valid(path))
      filestream_delete(tmp_path);
   return ret == 0;
}

#endif
