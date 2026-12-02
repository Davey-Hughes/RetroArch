/*  RetroArch - A frontend for libretro.
 *  Copyright (C) 2026 - The RetroArch team
 *
 *  RetroArch is free software: you can redistribute it and/or modify it under the terms
 *  of the GNU General Public License as published by the Free Software Found-
 *  ation, either version 3 of the License, or (at your option) any later version.
 *
 *  RetroArch is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 *  without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 *  PURPOSE.  See the GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along with RetroArch.
 *  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <string.h>

#include <compat/strl.h>
#include <encodings/crc32.h>
#include <file/file_path.h>
#include <queues/task_queue.h>
#include <retro_miscellaneous.h>
#include <streams/file_stream.h>
#if defined(HAVE_COMPRESSION)
#include <streams/rzip_stream.h>
#endif
#include <string/stdstring.h>

#include "msg_hash.h"
#include "runloop.h"
#include "save_find.h"
#include "verbosity.h"
#include "tasks/tasks_internal.h"

/* The last load's rows, moved here by its callback */
static struct save_found_list save_find_list;

struct save_find_state
{
   struct save_find_input *in;
   struct save_found_list list;
   size_t room;
   /* By file: nothing usable at its expected path */
   bool *missing;
   char *path;
   /* Expected files: file, then 1 + its legacy name's index */
   size_t file;
   size_t legacy;
   /* Candidates: file x dir x name, flattened */
   size_t next;
   bool searching;
   bool done;
};

static void save_find_rows_free(struct save_found_list *l)
{
   size_t i;
   for (i = 0; i < l->num; i++)
   {
      free(l->found[i].path);
      free(l->found[i].expected);
      free(l->found[i].core);
   }
   free(l->found);
   memset(l, 0, sizeof(*l));
}

const struct save_found_list *save_find_found(void)
{
   return save_find_list.num ? &save_find_list : NULL;
}

void save_find_clear(void)
{
   save_find_rows_free(&save_find_list);
}

void save_find_input_free(struct save_find_input *in)
{
   size_t i, k;
   if (!in)
      return;
   for (i = 0; i < in->num_files; i++)
   {
      free(in->files[i].path);
      free(in->files[i].record);
      for (k = 0; k < in->files[i].num_legacy; k++)
         free(in->files[i].legacy[k]);
      free(in->files[i].legacy);
   }
   for (i = 0; i < in->num_dirs; i++)
   {
      free(in->dirs[i].dir);
      free(in->dirs[i].root);
   }
   for (i = 0; i < in->num_names; i++)
      free(in->names[i].stem);
   free(in->files);
   free(in->dirs);
   free(in->names);
   free(in->player_tag);
   free(in->system);
   free(in);
}

#if defined(HAVE_COMPRESSION)
static bool save_find_compressed(const char *path)
{
   bool rzip       = false;
   rzipstream_t *s = rzipstream_open(path, RETRO_VFS_FILE_ACCESS_READ);
   if (s)
   {
      rzip = rzipstream_is_compressed(s);
      rzipstream_close(s);
   }
   return rzip;
}
#endif

/* Nothing usable at @f's path: no file, an empty one, or the core's
 * fresh card (its bytes at the push, or all 0x00 or 0xFF) */
static bool save_find_file_missing(const struct save_find_file *f)
{
   void *buf    = NULL;
   int64_t len  = 0;
   int64_t size = path_get_size(f->path);
   bool fresh;
   if (size <= 0)
      return true;
   if (f->mem_size <= 0)
      return false;
#if defined(HAVE_COMPRESSION)
   /* Raw, a fresh card is the core's size; compressed, any size */
   if (size != f->mem_size && !save_find_compressed(f->path))
      return false;
   if (!rzipstream_read_file(f->path, &buf, &len))
#else
   if (size != f->mem_size || !filestream_read_file(f->path, &buf, &len))
#endif
      return false;
   fresh =    len == f->mem_size
           && (   (f->fresh && encoding_crc32(0, (const uint8_t*)buf,
                    (size_t)len) == f->fresh_crc)
               || save_image_blank(buf, (size_t)len));
   free(buf);
   return fresh;
}

static bool save_find_listed(const struct save_find_state *st,
      const char *path)
{
   size_t i;
   for (i = 0; i < st->in->num_files; i++)
      if (save_files_path_equal(st->in->files[i].path, path))
         return true;
   for (i = 0; i < st->list.num; i++)
      if (save_files_path_equal(st->list.found[i].path, path))
         return true;
   return false;
}

static void save_find_add(struct save_find_state *st, size_t file,
      size_t dir, size_t name, int64_t size)
{
   struct save_found *row;
   if (st->list.num == st->room)
   {
      size_t room = st->room ? st->room * 2 : 4;
      struct save_found *found = (struct save_found*)realloc(
            st->list.found, room * sizeof(*found));
      if (!found)
         return;
      st->list.found = found;
      st->room       = room;
   }
   row           = &st->list.found[st->list.num];
   memset(row, 0, sizeof(*row));
   row->path     = strdup(st->path);
   row->expected = strdup(st->in->files[file].path);
   row->size     = size;
   row->row      = st->in->dirs[dir].row;
   if (st->in->names[name].offer_only)
      row->flags |= SAVE_FOUND_LISTED;
   if (!row->path || !row->expected)
   {
      free(row->path);
      free(row->expected);
      return;
   }
   path_get_mtime(st->path, &row->mtime);
   st->list.num++;
}

/* The candidate's path in st->path; false when it does not fit */
static bool save_find_candidate(struct save_find_state *st, size_t file,
      size_t dir, size_t name)
{
   const struct save_find_input *in = st->in;
   const char *ext = path_get_extension(in->files[file].path);
   fill_pathname_join(st->path, in->dirs[dir].dir, in->names[name].stem,
         PATH_MAX_LENGTH);
   strlcat(st->path, in->player_tag, PATH_MAX_LENGTH);
   if (*ext)
   {
      strlcat(st->path, ".", PATH_MAX_LENGTH);
      if (strlcat(st->path, ext, PATH_MAX_LENGTH) >= PATH_MAX_LENGTH)
         return false;
   }
   return strlen(st->path) < PATH_MAX_LENGTH - 1;
}

/* One stat, or one expected file read; true once there is nothing
 * left to do */
static bool save_find_step(struct save_find_state *st)
{
   const struct save_find_input *in = st->in;
   size_t per_file                  = in->num_dirs * in->num_names;

   if (!st->searching)
   {
      const struct save_find_file *f;
      if (st->file >= in->num_files)
      {
         st->searching = true;
         return !per_file;
      }
      f = &in->files[st->file];
      if (!st->legacy)
      {
         if (     (st->missing[st->file] = save_find_file_missing(f))
               && f->num_legacy)
            st->legacy = 1;
         else
            st->file++;
         return false;
      }
      /* An earlier name the load would take: present */
      if (path_get_size(f->legacy[st->legacy - 1]) > 0)
         st->missing[st->file] = false;
      if (!st->missing[st->file] || st->legacy++ == f->num_legacy)
      {
         st->legacy = 0;
         st->file++;
      }
      return false;
   }

   for (; st->next < in->num_files * per_file; st->next++)
   {
      int64_t size;
      size_t file = st->next / per_file;
      size_t dir  = (st->next / in->num_names) % in->num_dirs;
      size_t name = st->next % in->num_names;
      if (!st->missing[file])
      {
         st->next = (file + 1) * per_file - 1;
         continue;
      }
      if (     !save_find_candidate(st, file, dir, name)
            || save_find_listed(st, st->path))
         continue;
      if ((size = path_get_size(st->path)) > 0)
         save_find_add(st, file, dir, name, size);
      return ++st->next >= in->num_files * per_file;
   }
   return true;
}

/* With threads all at once; without, one stat per call */
static void save_find_handler(retro_task_t *task)
{
   struct save_find_state *st = (struct save_find_state*)task->state;
   bool all                   = false;
#ifdef HAVE_THREADS
   all = task_queue_is_threaded();
#endif
   do
   {
      if (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
      {
         task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
         return;
      }
      if (save_find_step(st))
      {
         st->done = true;
         task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
         return;
      }
   } while (all);
}

/* Main thread. A load other than the one it was pushed for, or none,
 * gets nothing. */
static void save_find_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *err)
{
   size_t i;
   bool offered                = false;
   struct save_find_state *st  = (struct save_find_state*)task->state;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   (void)task_data; (void)user_data; (void)err;
   if (     st->in->gen != runloop_st->save_load_gen
         || !(runloop_st->save_load_hold & SAVE_LOAD_HOLD_PENDING))
      return;
   save_find_clear();
   if (st->done)
   {
      save_find_list     = st->list;
      save_find_list.gen = st->in->gen;
      memset(&st->list, 0, sizeof(st->list));
   }
   for (i = 0; i < save_find_list.num; i++)
   {
      const struct save_found *row = &save_find_list.found[i];
      RARCH_LOG("[SRAM] Found \"%s\" for \"%s\".\n", row->path,
            row->expected);
      if (!(row->flags & SAVE_FOUND_COPIED))
         offered = true;
   }
   if (offered)
   {
      const char *_msg = msg_hash_to_str(MSG_SAVES_FOUND_ELSEWHERE);
      RARCH_LOG("[SRAM] %s\n", _msg);
      runloop_msg_queue_push(_msg, strlen(_msg), 1, 180, false, NULL,
            MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   }
   runloop_save_load_release(SAVE_LOAD_HOLD_DISCOVERY);
}

static void save_find_state_free(struct save_find_state *st)
{
   if (!st)
      return;
   save_find_input_free(st->in);
   save_find_rows_free(&st->list);
   free(st->missing);
   free(st->path);
   free(st);
}

static void save_find_cleanup(retro_task_t *task)
{
   save_find_state_free((struct save_find_state*)task->state);
}

bool task_push_save_find(struct save_find_input *in)
{
   retro_task_t *task         = NULL;
   struct save_find_state *st = NULL;
   if (     !in
         || !(st = (struct save_find_state*)calloc(1, sizeof(*st))))
   {
      save_find_input_free(in);
      return false;
   }
   st->in = in;
   if (     !(st->missing = (bool*)calloc(in->num_files + 1, sizeof(bool)))
         || !(st->path = (char*)malloc(PATH_MAX_LENGTH))
         || !(task = task_init()))
   {
      save_find_state_free(st);
      return false;
   }
   task->handler   = save_find_handler;
   task->callback  = save_find_callback;
   task->cleanup   = save_find_cleanup;
   task->state     = st;
   task->flags    |= RETRO_TASK_FLG_MUTE;
   runloop_save_load_hold(SAVE_LOAD_HOLD_DISCOVERY);
   task_queue_push(task);
   return true;
}
