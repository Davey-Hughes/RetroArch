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
#include <formats/rm3u.h>
#include <queues/task_queue.h>
#include <retro_miscellaneous.h>
#include <streams/file_stream.h>
#if defined(HAVE_COMPRESSION)
#include <streams/rzip_stream.h>
#endif
#include <string/stdstring.h>

#include "content.h"
#include "msg_hash.h"
#include "runloop.h"
#include "save_backups.h"
#include "save_find.h"
#include "verbosity.h"
#include "tasks/tasks_internal.h"

#ifdef __MACH__
#include <TargetConditionals.h>
#endif

/* A later console's tag on its save names (local multiplayer) */
#define SAVE_FIND_PLAYER_TAG " (P%u)"

/* Where case counts, a second stat with the extension upper-cased */
#if defined(_WIN32) || (defined(__APPLE__) && !TARGET_OS_IPHONE)
#define SAVE_FIND_CASES 1
#else
#define SAVE_FIND_CASES 2
#endif

/* The last load's rows, moved here by its callback */
static struct save_found_list save_find_list;

enum save_find_phase
{
   SAVE_FIND_FILES = 0,
   SAVE_FIND_SEARCH,
   SAVE_FIND_MATCH
};

/* What the match needs of a row */
struct save_find_cand
{
   size_t file;
   uint32_t crc;   /* its record's, when has_crc */
   bool has_crc;
};

struct save_find_state
{
   struct save_find_input *in;
   struct save_found_list list;
   struct save_find_cand *cands; /* by row */
   size_t room;
   /* By file: nothing usable at its expected path */
   bool *missing;
   /* By file: a file there all the same (empty or a fresh card) */
   bool *there;
   /* By file: its record when missing, for what it declines */
   struct save_record *records;
   char *path;
   char *rec;
   /* Expected files and the match: file; then 1 + its legacy name's
    * index */
   size_t file;
   size_t legacy;
   /* Candidates: file x dir x name, flattened */
   size_t next;
   unsigned phase;
   /* This name's plain spelling found a file */
   bool plain;
   bool all;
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
      free(in->files[i].suffix);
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
   free(in->m3u);
   free(in->system);
   content_lend_return(in->lend);
   free(in);
}

bool save_find_name_add(struct save_find_input *in, const char *stem,
      bool base, bool offer_only)
{
   size_t i;
   struct save_find_name *names;
   for (i = 0; i < in->num_names; i++)
      if (string_is_equal(in->names[i].stem, stem))
         return true;
   if (     !*stem
         || !(names = (struct save_find_name*)realloc(in->names,
               (in->num_names + 1) * sizeof(*names))))
      return false;
   in->names = names;
   if (!(names[in->num_names].stem = strdup(stem)))
      return false;
   names[in->num_names].base       = base;
   names[in->num_names].offer_only = offer_only;
   in->num_names++;
   return true;
}

/* The .m3u's first disc's name, offered only */
static void save_find_m3u(struct save_find_input *in)
{
   char stem[NAME_MAX_LENGTH];
   void *buf           = NULL;
   int64_t len         = 0;
   rm3u_t *m3u         = NULL;
   rm3u_entry_t *entry = NULL;
   if (     filestream_read_file(in->m3u, &buf, &len)
         && (m3u = rm3u_init(in->m3u))
         && rm3u_parse(m3u, (const char*)buf)
         && rm3u_get_entry(m3u, 0, &entry)
         && entry->path)
   {
      strlcpy(stem, path_basename(entry->path), sizeof(stem));
      path_remove_extension(stem);
      save_find_name_add(in, stem, false, true);
   }
   rm3u_free(m3u);
   free(buf);
   free(in->m3u);
   in->m3u = NULL;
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
 * fresh card (its bytes at the push, or all 0x00 or 0xFF). *@there:
 * a file is there. */
static bool save_find_file_missing(const struct save_find_file *f,
      bool *there)
{
   void *buf    = NULL;
   int64_t len  = 0;
   int64_t size = path_get_size(f->path);
   bool fresh;
   if (there)
      *there = size >= 0;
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

/* *@there: a file is at @path */
static bool save_find_listed(const struct save_find_state *st,
      const char *path, bool *there)
{
   size_t i;
   for (i = 0; i < st->in->num_files; i++)
      if (save_files_path_equal(st->in->files[i].path, path))
      {
         *there = st->there[i];
         return true;
      }
   for (i = 0; i < st->list.num; i++)
      if (save_files_path_equal(st->list.found[i].path, path))
      {
         *there = true;
         return true;
      }
   return false;
}

static bool save_find_declined(const struct save_record *r,
      const char *path, int64_t size, int64_t mtime)
{
   size_t i;
   for (i = 0; i < r->num_declined; i++)
      if (     r->declined[i].size  == size
            && r->declined[i].mtime == mtime
            && r->declined[i].path
            && save_files_path_equal(r->declined[i].path, path))
         return true;
   return false;
}

/* st->path, @size bytes, a row for @file; dropped when @file's record
 * declines it */
static void save_find_add(struct save_find_state *st, size_t file,
      size_t dir, size_t name, int64_t size)
{
   struct save_record r;
   struct save_found *row;
   struct save_find_cand *cand;
   const struct save_find_input *in = st->in;
   const struct save_find_dir *d    = &in->dirs[dir];
   bool same_system                 = true;
   if (st->list.num == st->room)
   {
      size_t room = st->room ? st->room * 2 : 4;
      struct save_found *found = (struct save_found*)realloc(
            st->list.found, room * sizeof(*found));
      struct save_find_cand *cands;
      if (!found)
         return;
      st->list.found = found;
      if (!(cands = (struct save_find_cand*)realloc(st->cands,
                  room * sizeof(*cands))))
         return;
      st->cands      = cands;
      st->room       = room;
   }
   row           = &st->list.found[st->list.num];
   cand          = &st->cands[st->list.num];
   memset(row, 0, sizeof(*row));
   memset(cand, 0, sizeof(*cand));
   path_get_mtime(st->path, &row->mtime);
   if (save_find_declined(&st->records[file], st->path, size, row->mtime))
      return;
   row->path     = strdup(st->path);
   row->expected = strdup(in->files[file].path);
   row->size     = size;
   row->row      = d->row;
   if (in->names[name].offer_only)
      row->flags |= SAVE_FOUND_LISTED;
   if (!row->path || !row->expected)
   {
      free(row->path);
      free(row->expected);
      return;
   }
   cand->file    = file;
   if (     save_backups_record_path_in(st->rec, PATH_MAX_LENGTH, d->root,
               st->path)
         && save_backups_record_read(st->rec, &r))
   {
      cand->crc     = r.crc;
      cand->has_crc = r.has_crc;
      same_system   = string_is_equal(r.system, in->system);
      if (r.core_name)
         row->core  = strdup(r.core_name);
      save_backups_record_free(&r);
   }
   if (!row->core && d->row <= 2 && *path_basename(d->dir))
      row->core     = strdup(path_basename(d->dir));
   if (size == in->files[file].mem_size && same_system)
      row->flags   |= SAVE_FOUND_LIKELY;
   st->list.num++;
}

/* The candidate's path in st->path, @upper with its last extension
 * upper-cased; false when it does not fit or @upper changes nothing */
static bool save_find_candidate(struct save_find_state *st, size_t file,
      size_t dir, size_t name, bool upper)
{
   char *s;
   bool changed                     = false;
   const struct save_find_input *in = st->in;
   fill_pathname_join(st->path, in->dirs[dir].dir, in->names[name].stem,
         PATH_MAX_LENGTH);
   strlcat(st->path, in->player_tag, PATH_MAX_LENGTH);
   if (     strlcat(st->path, in->files[file].suffix, PATH_MAX_LENGTH)
            >= PATH_MAX_LENGTH
         || strlen(st->path) >= PATH_MAX_LENGTH - 1)
      return false;
   if (!upper)
      return true;
   if (!(s = strrchr(st->path, '.')))
      return false;
   for (s++; *s; s++)
      if (*s >= 'a' && *s <= 'z')
      {
         *s     -= 'a' - 'A';
         changed = true;
      }
   return changed;
}

/* @st->file is decided; its record is read when it is missing */
static void save_find_file_next(struct save_find_state *st)
{
   const struct save_find_file *f = &st->in->files[st->file];
   if (st->missing[st->file] && f->record)
      save_backups_record_read(f->record, &st->records[st->file]);
   st->legacy = 0;
   st->file++;
}

/* Rows 1-6, under this game's own name, not a state */
static bool save_find_sure_row(const struct save_found *row)
{
   return    row->row >= 1 && row->row <= 6
          && !(row->flags & (SAVE_FOUND_LISTED | SAVE_FOUND_STATE
                | SAVE_FOUND_FALLBACK));
}

static bool save_find_stem_equal(const char *a, const char *b)
{
   size_t len = strlen(a) - strlen(path_get_extension(a));
   return    len == strlen(b) - strlen(path_get_extension(b))
          && !strncmp(a, b, len);
}

/* Row @r's file to its expected path, unless something usable is
 * there now. An .srm brings the .rtc beside it when the expected .rtc
 * is missing; an .rtc never comes alone. */
static void save_find_copy(struct save_find_state *st, size_t r)
{
   size_t i, j;
   const struct save_find_input *in = st->in;
   const struct save_find_file *f   = &in->files[st->cands[r].file];
   if (     !save_find_file_missing(f, NULL)
         || !save_backups_copy_synced(st->list.found[r].path, f->path))
      return;
   st->list.found[r].flags |= SAVE_FOUND_COPIED;
   if (!string_is_equal_noncase(path_get_extension(f->path), "srm"))
      return;
   fill_pathname(st->path, st->list.found[r].path, ".rtc", PATH_MAX_LENGTH);
   for (j = 0; j < in->num_files; j++)
   {
      if (     !in->files[j].rtc || !st->missing[j]
            || !save_find_stem_equal(in->files[j].path, f->path))
         continue;
      for (i = 0; i < st->list.num; i++)
         if (     st->cands[i].file == j
               && save_files_path_equal(st->list.found[i].path, st->path)
               && save_find_file_missing(&in->files[j], NULL)
               && save_backups_copy_synced(st->path, in->files[j].path))
            st->list.found[i].flags |= SAVE_FOUND_COPIED;
   }
}

/* The sure matches: one CRC slice or one copy (an .srm with its
 * .rtc) per call; true once none is left */
static bool save_find_match(struct save_find_state *st)
{
   struct save_find_input *in = st->in;
   for (; st->file < in->num_files; st->file++)
   {
      size_t i;
      size_t one = 0;
      size_t n   = 0;
      if (!st->missing[st->file] || in->files[st->file].rtc)
         continue;
      for (i = 0; i < st->list.num; i++)
         if (     st->cands[i].file == st->file
               && save_find_sure_row(&st->list.found[i]))
         {
            one = i;
            n++;
         }
      if (n != 1 || !st->cands[one].has_crc)
         continue;
      if (!in->has_crc && !in->hashed)
      {
         if (!in->lend)
            continue;
         if (content_lend_crc(in->lend, &in->got_crc,
                  st->all ? 0 : CONTENT_LEND_STEP))
         {
            in->hashed = true;
            content_lend_return(in->lend);
            in->lend   = NULL;
         }
         return false;
      }
      if (st->cands[one].crc == (in->has_crc ? in->crc : in->got_crc))
      {
         save_find_copy(st, one);
         st->file++;
         return false;
      }
   }
   return true;
}

/* One stat, one expected file read, one CRC slice or one copy (an
 * .srm with its .rtc); true once there is nothing left to do */
static bool save_find_step(struct save_find_state *st)
{
   const struct save_find_input *in = st->in;
   size_t per_name                  = SAVE_FIND_CASES;
   size_t per_dir                   = in->num_names * per_name;
   size_t per_file                  = in->num_dirs * per_dir;

   if (st->phase == SAVE_FIND_FILES)
   {
      const struct save_find_file *f;
      if (st->file >= in->num_files)
      {
         st->phase = SAVE_FIND_SEARCH;
         return !per_file;
      }
      f = &in->files[st->file];
      if (!st->legacy)
      {
         if (     (st->missing[st->file] = save_find_file_missing(f,
                     &st->there[st->file]))
               && f->num_legacy)
            st->legacy = 1;
         else
            save_find_file_next(st);
         return false;
      }
      /* An earlier name the load would take: present */
      if (path_get_size(f->legacy[st->legacy - 1]) > 0)
         st->missing[st->file] = false;
      if (!st->missing[st->file] || st->legacy++ == f->num_legacy)
         save_find_file_next(st);
      return false;
   }

   if (st->phase == SAVE_FIND_SEARCH)
   {
      size_t i = 0;
      /* An .m3u's first disc, read only when a file is missing */
      while (in->m3u && i < in->num_files && !st->missing[i])
         i++;
      if (in->m3u && i < in->num_files)
      {
         save_find_m3u(st->in);
         return false;
      }
      for (; st->next < in->num_files * per_file; st->next++)
      {
         int64_t size;
         size_t file = st->next / per_file;
         size_t dir  = (st->next / per_dir) % in->num_dirs;
         size_t name = (st->next / per_name) % in->num_names;
         bool upper  = (st->next % per_name) != 0;
         bool there;
         if (!st->missing[file])
         {
            st->next = (file + 1) * per_file - 1;
            continue;
         }
         /* Where case is ignored, the plain spelling's file again */
         if (upper && st->plain)
            continue;
         st->plain = false;
         /* Past rows 1-3: N and the archive form, as written */
         if (     (   !in->dirs[dir].all_names
                   && (upper || (name && !in->names[name].base)))
               || !save_find_candidate(st, file, dir, name, upper))
            continue;
         if (save_find_listed(st, st->path, &there))
         {
            st->plain = !upper && there;
            continue;
         }
         if ((size = path_get_size(st->path)) > 0)
         {
            st->plain = !upper;
            save_find_add(st, file, dir, name, size);
         }
         st->next++;
         return false;
      }
      st->phase = SAVE_FIND_MATCH;
      st->file  = 0;
   }
   return save_find_match(st);
}

unsigned save_find_player_tag(const char *stem, char *rest, size_t len)
{
   char tag[32];
   int tag_len;
   unsigned n      = 0;
   size_t _len     = strlen(stem);
   const char *d   = stem + _len;
   const char *e;
   /* The last number in @stem, whose tag must end it */
   while (d > stem && (d[-1] < '0' || d[-1] > '9'))
      d--;
   e = d;
   while (d > stem && d[-1] >= '0' && d[-1] <= '9')
      d--;
   if (     e > d && e - d < 10
         && (n = (unsigned)strtoul(d, NULL, 10))
         && (tag_len = snprintf(tag, sizeof(tag), SAVE_FIND_PLAYER_TAG, n))
            > 0
         && (size_t)tag_len < _len
         && string_is_equal(stem + _len - tag_len, tag))
      _len -= (size_t)tag_len;
   else
      n     = 0;
   if (len)
      strlcpy(rest, stem, _len < len ? _len + 1 : len);
   return n;
}

/* Digits at *@p, moved past; false when there are none */
static bool save_find_number(const char **p, unsigned *n)
{
   const char *s = *p;
   for (*n = 0; *s >= '0' && *s <= '9' && s - *p < 9; s++)
      *n = *n * 10 + (unsigned)(*s - '0');
   if (s == *p)
      return false;
   *p = s;
   return true;
}

bool save_find_disc_tag(const char *stem, size_t *at, size_t *end,
      unsigned *disc, unsigned *of)
{
   const char *s;
   for (s = stem; (s = strstr(s, " (Dis")); s++)
   {
      unsigned n;
      unsigned m    = 0;
      const char *p = s + 6;
      if (     (s[5] != 'c' && s[5] != 'k') || *p++ != ' '
            || !save_find_number(&p, &n))
         continue;
      if (!strncmp(p, " of ", 4))
      {
         p += 4;
         if (!save_find_number(&p, &m))
            continue;
      }
      if (*p != ')')
         continue;
      *at   = (size_t)(s - stem);
      *end  = (size_t)(p + 1 - stem);
      *disc = n;
      *of   = m;
      return true;
   }
   return false;
}

/* With threads all at once; without, one step per call */
static void save_find_handler(retro_task_t *task)
{
   struct save_find_state *st = (struct save_find_state*)task->state;
   bool all                   = false;
#ifdef HAVE_THREADS
   all = task_queue_is_threaded();
#endif
   st->all = all;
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

/* The source's folder on screen, its full path in the log */
static void save_find_copied_notice(const char *path)
{
   char dir[NAME_MAX_LENGTH];
   char s[NAME_MAX_LENGTH + 64];
   int _len;
   char *full;
   const char *fmt = msg_hash_to_str(MSG_SAVE_FOUND_COPIED);
   size_t len      = strlen(fmt) + strlen(path) + 1;
   fill_pathname_parent_dir_name(dir, path, sizeof(dir));
   if ((_len = snprintf(s, sizeof(s), fmt, dir)) > 0)
   {
      if ((size_t)_len >= sizeof(s))
         _len = (int)sizeof(s) - 1;
      runloop_msg_queue_push(s, (size_t)_len, 1, 180, false, NULL,
            MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   }
   if ((full = (char*)malloc(len)))
   {
      snprintf(full, len, fmt, path);
      RARCH_LOG("[SRAM] %s\n", full);
      free(full);
   }
}

/* Main thread. A load other than the one it was pushed for, or none,
 * gets nothing. */
static void save_find_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *err)
{
   size_t i;
   bool offered                = false;
   bool told                   = false;
   struct save_find_state *st  = (struct save_find_state*)task->state;
   struct save_find_input *in  = st->in;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   (void)task_data; (void)user_data; (void)err;
   if (     in->gen != runloop_st->save_load_gen
         || !(runloop_st->save_load_hold & SAVE_LOAD_HOLD_PENDING))
      return;
   save_find_clear();
   /* Before the release: the save load compares records with it */
   if (in->hashed)
      event_save_records_crc(in->got_crc, in->gen);
   else if (in->lend)
   {
      task_push_save_crc(in->lend, in->gen);
      in->lend = NULL;
   }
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
      /* Its .srm names a copy, not the .rtc that came with it */
      else if (!told && !in->files[st->cands[i].file].rtc)
      {
         save_find_copied_notice(row->path);
         told = true;
      }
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
   if (st->records)
   {
      size_t i;
      for (i = 0; i < st->in->num_files; i++)
         save_backups_record_free(&st->records[i]);
      free(st->records);
   }
   save_find_input_free(st->in);
   save_find_rows_free(&st->list);
   free(st->cands);
   free(st->missing);
   free(st->there);
   free(st->path);
   free(st->rec);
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
         || !(st->there = (bool*)calloc(in->num_files + 1, sizeof(bool)))
         || !(st->records = (struct save_record*)calloc(in->num_files + 1,
               sizeof(*st->records)))
         || !(st->path = (char*)malloc(PATH_MAX_LENGTH))
         || !(st->rec = (char*)malloc(PATH_MAX_LENGTH))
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
