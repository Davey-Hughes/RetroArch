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

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <compat/strl.h>
#include <file/file_path.h>
#include <retro_atomic.h>
#include <retro_miscellaneous.h>
#include <string/stdstring.h>
#ifdef __MACH__
#include <TargetConditionals.h>
#endif

#include <encodings/crc32.h>

#include "autosave.h"
#include "core_session.h"
#include "file_path_special.h"
#include "runloop.h"
#include "save_backups.h"
#include "save_items.h"
#include "verbosity.h"

/* By session console. Main-thread data: every call arrives on the
 * core's thread. */
static save_items_state_t save_items_st[SAVE_ITEMS_MAX_CONSOLES];

/* One console's items in a view, with the directories they are tested
 * against. */
typedef struct save_items_view_part
{
   save_item_t *items;
   save_items_dirs_t dirs;
   unsigned num_items;
} save_items_view_part_t;

/* What save_items_path_is_live() and the like read, on any thread: a
 * copy of the registered items' paths, storage and patterns, of the
 * directories and of the pending files, never changed once published.
 * Cloud sync asks from its own thread while the main thread replaces
 * and frees what the copy was made from. */
typedef struct save_items_view
{
   struct save_items_view *next;
   const char *const *pending;
   /* By console; empty for one with no items or a read-only one, which
    * writes no file. */
   save_items_view_part_t parts[SAVE_ITEMS_MAX_CONSOLES];
} save_items_view_t;

/* The published view, 0 for none; &save_items_all, which holds every
 * file, when there was no memory for one. */
static retro_atomic_size_t save_items_published;
static save_items_view_t save_items_all;
/* Readers inside a view, and the views replaced but not yet freed */
static retro_atomic_int_t save_items_readers;
static save_items_view_t *save_items_dead;
/* Counts, from 1, the views published, as any change of a console's items
 * publishes one, and the instances reset. Main thread. */
static unsigned save_items_changes = 1;
/* save_items_pending()'s files; unknown when they could not be listed */
static const char *const *save_items_pending_files;
static bool save_items_pending_unknown;

/* Lines one registration logs; the rest are counted. */
#define SAVE_ITEMS_MAX_LINES 32
/* Findings and told ids remembered per content load. */
#define SAVE_ITEMS_MAX_SEEN 256

/* By enum retro_save_field. */
static const char *const save_items_field_names[] = {
   "registration", "interface_version", "num_items", "item_size", "items",
   "request", "get_result", "get_generation", "can_snapshot", "loaded",
   "legacy_load", "redirect", "blob_size", "blob_save", "blob_load",
   "entries", "flags", "id", "label", "group", "scope_key", "game_key",
   "path", "legacy_paths", "include", "exclude", "format", "accepts",
   "base_hash", "segments", "max_size", "storage", "scope",
   "content_index", "port", "root", "legacy_memory", "format_version",
   "role", "state_relation", "write_timing", "num_segments"
};

/* One registration's findings. */
typedef struct save_items_check
{
   /* The registry of the console whose set is checked. */
   save_items_state_t *st;
   const char *core;
   struct retro_save_issue *issues;
   unsigned num_issues;
   /* Slots left after the findings. */
   unsigned room;
   unsigned lines;
   unsigned more;
   bool refused;
   /* The list may not move: findings only take the room left. */
   bool fixed;
   /* A finding past the lines logged is not IGNORED. */
   bool more_err;
   /* The item being checked was left out. */
   bool left;
} save_items_check_t;

save_items_state_t *save_items_state_get(unsigned console)
{
   return console < SAVE_ITEMS_MAX_CONSOLES ? &save_items_st[console] : NULL;
}

save_items_state_t *save_items_state_get_ptr(void)
{
   return &save_items_st[0];
}

static char *save_items_strdup(const char *s, bool *ok)
{
   char *copy;
   if (!s)
      return NULL;
   if (!(copy = strdup(s)))
      *ok = false;
   return copy;
}

static void save_items_strv_free(const char *const *v)
{
   size_t i;
   if (!v)
      return;
   for (i = 0; v[i]; i++)
      free((void*)v[i]);
   free((void*)v);
}

static const char *const *save_items_strv_dup(const char *const *v,
      bool *ok)
{
   size_t i;
   size_t n = 0;
   char **copy;
   if (!v)
      return NULL;
   while (v[n])
      n++;
   if (!(copy = (char**)calloc(n + 1, sizeof(*copy))))
   {
      *ok = false;
      return NULL;
   }
   for (i = 0; i < n; i++)
      if (!(copy[i] = strdup(v[i])))
      {
         *ok = false;
         break;
      }
   return (const char *const *)copy;
}

static const struct retro_save_segment *save_items_segments_dup(
      const struct retro_save_segment *segments, unsigned num, bool *ok)
{
   struct retro_save_segment *copy;
   if (!segments || !num || num > SAVE_ITEMS_MAX_SEGMENTS)
      return NULL;
   if (!(copy = (struct retro_save_segment*)
         malloc(num * sizeof(*copy))))
   {
      *ok = false;
      return NULL;
   }
   memcpy(copy, segments, num * sizeof(*copy));
   return copy;
}

/* Assigns every pointer member, so a failed copy still frees cleanly. */
static bool save_items_copy_item(struct retro_save_item *dst,
      const struct retro_save_item *src)
{
   bool ok             = true;
   *dst                = *src;
   dst->id             = save_items_strdup(src->id,        &ok);
   dst->label          = save_items_strdup(src->label,     &ok);
   dst->group          = save_items_strdup(src->group,     &ok);
   dst->scope_key      = save_items_strdup(src->scope_key, &ok);
   dst->game_key       = save_items_strdup(src->game_key,  &ok);
   dst->path           = save_items_strdup(src->path,      &ok);
   dst->format         = save_items_strdup(src->format,    &ok);
   dst->base_hash      = save_items_strdup(src->base_hash, &ok);
   dst->legacy_paths   = save_items_strv_dup(src->legacy_paths, &ok);
   dst->include        = save_items_strv_dup(src->include,      &ok);
   dst->exclude        = save_items_strv_dup(src->exclude,      &ok);
   dst->accepts        = save_items_strv_dup(src->accepts,      &ok);
   dst->segments       = save_items_segments_dup(src->segments,
         src->num_segments, &ok);
   if (!dst->segments)
      dst->num_segments = 0;
   return ok;
}

static void save_items_free_item(struct retro_save_item *item)
{
   free((void*)item->id);
   free((void*)item->label);
   free((void*)item->group);
   free((void*)item->scope_key);
   free((void*)item->game_key);
   free((void*)item->path);
   free((void*)item->format);
   free((void*)item->base_hash);
   save_items_strv_free(item->legacy_paths);
   save_items_strv_free(item->include);
   save_items_strv_free(item->exclude);
   save_items_strv_free(item->accepts);
   free((void*)item->segments);
}

static void save_items_set_free(save_items_set_t *set)
{
   unsigned i;
   if (!set)
      return;
   for (i = 0; i < set->num_items; i++)
   {
      save_items_free_item(&set->items[i].item);
      free(set->items[i].path);
      free(set->items[i].real);
      save_items_strv_free((const char *const *)set->items[i].legacy);
      free(set->items[i].tail);
   }
   free(set->items);
   free(set->legacy_names);
   free(set);
}

static void save_items_view_free(save_items_view_t *v)
{
   unsigned i, k;
   for (k = 0; k < SAVE_ITEMS_MAX_CONSOLES; k++)
   {
      save_items_view_part_t *part = &v->parts[k];
      for (i = 0; i < part->num_items; i++)
      {
         free(part->items[i].path);
         save_items_strv_free(part->items[i].item.include);
         save_items_strv_free(part->items[i].item.exclude);
      }
      free(part->items);
      free(part->dirs.savefile_dir);
      free(part->dirs.state_dir);
      free(part->dirs.content_dir);
      free(part->dirs.system_dir);
      free(part->dirs.save_dir);
   }
   save_items_strv_free(v->pending);
   free(v);
}

static char *save_items_view_dup(const char *s, bool *ok)
{
   char *copy;
   if (!s)
      return NULL;
   if (!(copy = strdup(s)))
      *ok = false;
   return copy;
}

/* Fills @part from registry @st as it is now; false without the memory.
 * The set a registration replaced counts until it is dropped: its
 * leaving items are pending only once event_save_items_registered() has
 * run. */
static bool save_items_view_fill(save_items_view_part_t *part,
      const save_items_state_t *st)
{
   unsigned i;
   bool ok                     = true;
   const save_items_set_t *set = st->current;
   const save_items_set_t *old = st->previous;
   unsigned num_set            = set ? set->num_items : 0;
   unsigned num                = num_set + (old ? old->num_items : 0);
   if (!num)
      return true;
   if (!(part->items = (save_item_t*)calloc(num, sizeof(*part->items))))
      return false;
   for (i = 0; ok && i < num; i++)
   {
      const save_item_t *it = i < num_set
            ? &set->items[i] : &old->items[i - num_set];
      save_item_t *copy;
      if (!it->path)
         continue;
      copy               = &part->items[part->num_items++];
      copy->item.storage = it->item.storage;
      copy->path         = save_items_view_dup(it->path, &ok);
      if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER)
      {
         copy->item.include = save_items_strv_dup(it->item.include, &ok);
         copy->item.exclude = save_items_strv_dup(it->item.exclude, &ok);
      }
   }
   part->dirs.savefile_dir = save_items_view_dup(st->dirs.savefile_dir, &ok);
   part->dirs.state_dir    = save_items_view_dup(st->dirs.state_dir, &ok);
   part->dirs.content_dir  = save_items_view_dup(st->dirs.content_dir, &ok);
   part->dirs.system_dir   = save_items_view_dup(st->dirs.system_dir, &ok);
   part->dirs.save_dir     = save_items_view_dup(st->dirs.save_dir, &ok);
   return ok;
}

/* The registries as they are now; NULL without the memory. */
static save_items_view_t *save_items_view_new(void)
{
   unsigned k;
   bool ok              = true;
   save_items_view_t *v = (save_items_view_t*)calloc(1, sizeof(*v));
   if (!v || save_items_pending_unknown)
   {
      free(v);
      return NULL;
   }
   for (k = 0; ok && k < SAVE_ITEMS_MAX_CONSOLES; k++)
      if (save_items_st[k].instance == RETRO_SAVE_INSTANCE_PRIMARY)
         ok = save_items_view_fill(&v->parts[k], &save_items_st[k]);
   v->pending = save_items_strv_dup(save_items_pending_files, &ok);
   if (ok)
      return v;
   save_items_view_free(v);
   return NULL;
}

/* Publishes the registries as they are now. A view it replaces is freed
 * once no reader is inside one: the count is read by an exchange after
 * the store, so a reader it does not count finds the new view. */
static void save_items_publish(void)
{
   save_items_view_t *old = (save_items_view_t*)
      retro_atomic_load_acquire_size(&save_items_published);
   save_items_view_t *v   = save_items_view_new();
   if (!v)
   {
      RARCH_ERR("[SRAM] No memory to copy the save items for other "
            "threads: every file counts as live.\n");
      v = &save_items_all;
   }
   retro_atomic_store_release_size(&save_items_published, (size_t)v);
   save_items_changes++;
   if (old && old != &save_items_all)
   {
      old->next       = save_items_dead;
      save_items_dead = old;
   }
   if (retro_atomic_fetch_add_int(&save_items_readers, 0))
      return;
   while (save_items_dead)
   {
      save_items_view_t *dead = save_items_dead;
      save_items_dead         = dead->next;
      save_items_view_free(dead);
   }
}

/* Item i of the core's array, read at the core's stride; members its
 * header lacks stay zero. */
static void save_items_read_item(struct retro_save_item *out,
      const struct retro_save_interface *iface, unsigned i)
{
   size_t size = iface->item_size < sizeof(*out)
      ? iface->item_size : sizeof(*out);
   memset(out, 0, sizeof(*out));
   memcpy(out, (const unsigned char*)iface->items
         + (size_t)i * iface->item_size, size);
}

static bool save_items_safe_name(const char *s);
static bool save_items_part_end_dropped(const char *path);
static void save_items_tidy_path(char *s);

/* @path as save_items_tidy_path() leaves it, in @buf of PATH_MAX_LENGTH;
 * @path itself without @buf or room. */
static const char *save_items_tidied(char *buf, const char *path)
{
   if (!buf || !path || strlcpy(buf, path, PATH_MAX_LENGTH) >= PATH_MAX_LENGTH)
      return path;
   save_items_tidy_path(buf);
   return buf;
}

/* An id for a line; NULL only in a refused set. */
static const char *save_items_id(const struct retro_save_item *item)
{
   return item->id ? item->id : "";
}

/* Whether @key was said since the content loaded; remembered if not.
 * A key that cannot be remembered counts as said, so nothing repeats. */
static bool save_items_seen(char ***list, unsigned *num, const char *key)
{
   unsigned i;
   char **grown;
   for (i = 0; i < *num; i++)
      if (string_is_equal((*list)[i], key))
         return true;
   if (     *num >= SAVE_ITEMS_MAX_SEEN
         || !(grown = (char**)realloc(*list, (*num + 1) * sizeof(*grown))))
      return true;
   *list = grown;
   if (!(grown[*num] = strdup(key)))
      return true;
   (*num)++;
   return false;
}

static void save_items_strs_free(char ***list, unsigned *num)
{
   unsigned i;
   for (i = 0; i < *num; i++)
      free((*list)[i]);
   free(*list);
   *list = NULL;
   *num  = 0;
}

static void save_items_issues_free(save_items_state_t *st)
{
   unsigned i;
   for (i = 0; i < st->num_issues; i++)
      free((char*)st->issues[i].text);
   free(st->issues);
   st->issues      = NULL;
   st->num_issues  = 0;
   st->issues_room = 0;
}

/* The frontend, not the core, writes an item of @storage; an unknown
 * one counts, as the core meant the frontend to keep it. */
static bool save_items_frontend_writes(unsigned storage)
{
   return   storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB
         || storage >  RETRO_SAVE_STORAGE_NOT_PERSISTED;
}

/* A finding about item @i (RETRO_SAVE_ISSUE_NO_ITEM: the call), as the
 * core gave it in @item: listed for get_issues, and logged once per
 * content load. @fmt gives the value, then the rule. @place NULL names
 * the member. */
static void save_items_find(save_items_check_t *c, unsigned i,
      const struct retro_save_item *item, unsigned field, unsigned verdict,
      const char *place, const char *fmt, ...)
{
   static const char *const actions[] = {
      "Registration refused.",
      "Item left out; it is not saved.",
      "Ignored.",
      "Item left out; the frontend makes no copies or backups of it."
   };
   unsigned action = verdict;
   char what[320];
   char who[160];
   char member[48];
   char line[768];
   va_list ap;
   struct retro_save_issue *grown;

   va_start(ap, fmt);
   vsnprintf(what, sizeof(what), fmt, ap);
   va_end(ap);
   if (i == RETRO_SAVE_ISSUE_NO_ITEM)
      strlcpy(who, "save registration", sizeof(who));
   else if (item->id && item->label)
      snprintf(who, sizeof(who), "save item %u \"%s\" (\"%s\")", i,
            item->id, item->label);
   else if (item->id)
      snprintf(who, sizeof(who), "save item %u \"%s\"", i, item->id);
   else
      snprintf(who, sizeof(who), "save item %u", i);
   if (     verdict == RETRO_SAVE_VERDICT_LEFT_OUT
         && !save_items_frontend_writes(item->storage))
      action = 3;
   if (!place)
   {
      snprintf(member, sizeof(member), "%s::%s",
            field >= RETRO_SAVE_FIELD_FLAGS
            ? "retro_save_item" : "retro_save_interface",
            save_items_field_names[field]);
      place = member;
   }
   snprintf(line, sizeof(line), "%s: %s: %s = %s. See libretro.h, %s. %s",
         string_is_empty(c->core) ? "Core" : c->core, who,
         save_items_field_names[field], what, place, actions[action]);

   if (verdict == RETRO_SAVE_VERDICT_REFUSED)
      c->refused = true;
   else if (verdict == RETRO_SAVE_VERDICT_LEFT_OUT)
      c->left    = true;
   if (     !c->room && !c->fixed
         && (grown = (struct retro_save_issue*)realloc(c->issues,
            (c->num_issues + 1) * sizeof(*grown))))
   {
      c->issues = grown;
      c->room   = 1;
   }
   if (c->room)
   {
      struct retro_save_issue *issue = &c->issues[c->num_issues];
      issue->item    = i;
      issue->field   = field;
      issue->verdict = verdict;
      if ((issue->text = strdup(line)))
      {
         c->num_issues++;
         c->room--;
      }
   }
   if (save_items_seen(&c->st->logged, &c->st->num_logged, line))
      return;
   if (c->lines >= SAVE_ITEMS_MAX_LINES)
   {
      c->more++;
      if (verdict != RETRO_SAVE_VERDICT_IGNORED)
         c->more_err = true;
      return;
   }
   c->lines++;
   if (verdict == RETRO_SAVE_VERDICT_IGNORED)
      RARCH_WARN("[SRAM] %s\n", line);
   else
      RARCH_ERR("[SRAM] %s\n", line);
}

/* By item, the call's own first; in finding order within one. */
static int save_items_issue_cmp(const void *a, const void *b)
{
   const struct retro_save_issue *x = *(const struct retro_save_issue**)a;
   const struct retro_save_issue *y = *(const struct retro_save_issue**)b;
   /* RETRO_SAVE_ISSUE_NO_ITEM wraps to 0. */
   unsigned kx = x->item + 1;
   unsigned ky = y->item + 1;
   if (kx != ky)
      return kx < ky ? -1 : 1;
   return x < y ? -1 : x > y ? 1 : 0;
}

/* The checks after the paths resolve add findings out of item order. */
static void save_items_issues_sort(save_items_check_t *c)
{
   unsigned i;
   const struct retro_save_issue **order;
   struct retro_save_issue *sorted;
   for (i = 1; i < c->num_issues; i++)
      if (c->issues[i].item + 1 < c->issues[i - 1].item + 1)
         break;
   if (i >= c->num_issues)
      return;
   if (!(order = (const struct retro_save_issue**)malloc(
         c->num_issues * sizeof(*order))))
      return;
   if (!(sorted = (struct retro_save_issue*)malloc(
         c->num_issues * sizeof(*sorted))))
   {
      free((void*)order);
      return;
   }
   for (i = 0; i < c->num_issues; i++)
      order[i] = &c->issues[i];
   qsort((void*)order, c->num_issues, sizeof(*order),
         save_items_issue_cmp);
   for (i = 0; i < c->num_issues; i++)
      sorted[i] = *order[i];
   free((void*)order);
   free(c->issues);
   c->issues = sorted;
}

/* The findings become the list get_issues returns. */
static void save_items_check_end(save_items_check_t *c)
{
   save_items_state_t *st = c->st;
   if (c->more && c->more_err)
      RARCH_ERR("[SRAM] %s: and %u more save item findings.\n",
            string_is_empty(c->core) ? "Core" : c->core, c->more);
   else if (c->more)
      RARCH_WARN("[SRAM] %s: and %u more save item findings.\n",
            string_is_empty(c->core) ? "Core" : c->core, c->more);
   save_items_issues_sort(c);
   save_items_issues_free(st);
   st->issues     = c->issues;
   st->num_issues = c->num_issues;
   c->issues      = NULL;
}

/* Room after the findings for those the first fill may add, one per
 * item it may leave out, so the list never moves after the call. */
static void save_items_issues_reserve(save_items_state_t *st,
      const save_items_set_t *set)
{
   unsigned i;
   unsigned room = 0;
   struct retro_save_issue *grown;
   for (i = 0; i < set->num_items; i++)
      if (!set->items[i].left_out && set->items[i].legacy_unreported)
         room++;
   if (     room
         && (grown = (struct retro_save_issue*)realloc(st->issues,
            (st->num_issues + room) * sizeof(*grown))))
   {
      st->issues      = grown;
      st->issues_room = room;
   }
}

/* False when the item array cannot be read: nothing after is checked. */
static bool save_items_check_call(save_items_check_t *c,
      const struct retro_save_interface *iface)
{
   if (!iface)
   {
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_NONE, RETRO_SAVE_VERDICT_REFUSED,
            "RETRO_ENVIRONMENT_SET_SAVE_INTERFACE",
            "NULL: data is the core's struct retro_save_interface");
      return false;
   }
   if (iface->num_items > SAVE_ITEMS_MAX_ITEMS)
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_NUM_ITEMS, RETRO_SAVE_VERDICT_REFUSED, NULL,
            "%u: more than %u items is taken as garbage",
            iface->num_items, SAVE_ITEMS_MAX_ITEMS);
   else if (iface->num_items && !iface->items)
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_ITEMS, RETRO_SAVE_VERDICT_REFUSED, NULL,
            "NULL: num_items is %u", iface->num_items);
   else if (     iface->num_items
            && (   iface->item_size < SAVE_ITEMS_ITEM_MIN_SIZE
                || iface->item_size > SAVE_ITEMS_ITEM_MAX_SIZE))
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_ITEM_SIZE, RETRO_SAVE_VERDICT_REFUSED, NULL,
            "%lu: it is sizeof(struct retro_save_item) in the core's "
            "build, %lu or more and at most %u",
            (unsigned long)iface->item_size,
            (unsigned long)SAVE_ITEMS_ITEM_MIN_SIZE,
            SAVE_ITEMS_ITEM_MAX_SIZE);
   if (c->refused)
      return false;
   if (!iface->interface_version)
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_INTERFACE_VERSION, RETRO_SAVE_VERDICT_REFUSED,
            NULL, "0: it is the version the core was built for, 1 or "
            "more");
   if (iface->request && !iface->get_result)
      save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
            RETRO_SAVE_FIELD_GET_RESULT, RETRO_SAVE_VERDICT_REFUSED, NULL,
            "NULL: it is required with request");
   return true;
}

/* Whether content @index is loaded. */
static bool save_items_content_known(const struct save_items_paths *paths,
      unsigned index)
{
   return paths->subsystem ? index < paths->subsystem->size : index == 0;
}

/* @path names its root directory itself, as "" and "." do. */
static bool save_items_names_root(const char *path)
{
   const char *s;
   if (!path || path_is_absolute(path))
      return false;
   for (s = path; *s; s++)
      if (     *s != '/' && *s != '\\'
            && !(   *s == '.'
                 && (s == path || s[-1] == '/' || s[-1] == '\\')
                 && (!s[1] || s[1] == '/' || s[1] == '\\')))
         return false;
   return true;
}

/* Folder @item is the directory of its own root, as "" and "x/.." are
 * there. @buf, of PATH_MAX_LENGTH, is scratch. */
static bool save_items_names_own_root(const struct retro_save_item *item,
      char *buf)
{
   return   item->storage == RETRO_SAVE_STORAGE_CORE_FOLDER
         && (   item->root == RETRO_SAVE_ROOT_CONTENT_DIR
             || item->root == RETRO_SAVE_ROOT_SAVE_DIR
             || item->root == RETRO_SAVE_ROOT_SYSTEM_DIR)
         && save_items_names_root(save_items_tidied(buf, item->path));
}

/* @pattern matches every name: '*'s, and at most one '?', as no name
 * is empty. */
static bool save_items_matches_all(const char *pattern)
{
   unsigned stars = 0;
   unsigned any   = 0;
   for (; *pattern; pattern++)
   {
      if (*pattern == '*')
         stars++;
      else if (*pattern == '?')
         any++;
      else
         return false;
   }
   return stars && any <= 1;
}

/* Folder item @i is its root directory itself, which holds files the
 * core does not write, so it names its own. */
static void save_items_check_root_folder(save_items_check_t *c, unsigned i,
      const struct retro_save_item *src)
{
   const char *const *k;
   if (!src->include || !src->include[0])
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_INCLUDE,
            RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
            "%s: a folder at the root directory itself names its own "
            "files, as that directory also holds files the core does not "
            "write", src->include ? "{ NULL }" : "NULL");
      return;
   }
   for (k = src->include; *k; k++)
      if (save_items_matches_all(*k))
      {
         save_items_find(c, i, src, RETRO_SAVE_FIELD_INCLUDE,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "\"%s\": it selects every file of the root directory "
               "itself, which also holds files the core does not write",
               *k);
         return;
      }
}

/* The folder of the save directory that @path, under it, starts in,
 * when the frontend keeps that folder for its own files, as runloop.c
 * keeps it from save folders; NULL otherwise. */
static const char *save_items_reserved(const char *path)
{
   static const char *const names[] = { SAVE_BACKUPS_DIR,
      SAVE_BACKUPS_RECORDS_DIR, SAVE_BACKUPS_SYSTEM_DIR,
      SAVE_BACKUPS_CORE_CLOUD_SYNC };
   char part[16];
   size_t len;
   unsigned k;
   if (!path || path_is_absolute(path))
      return NULL;
   for (;;)
   {
      while (*path == '/' || *path == '\\')
         path++;
      if (     path[0] != '.'
            || (path[1] && path[1] != '/' && path[1] != '\\'))
         break;
      path++;
   }
   if ((len = strcspn(path, "/\\")) >= sizeof(part))
      return NULL;
   memcpy(part, path, len);
   part[len] = '\0';
   for (k = 0; k < ARRAY_SIZE(names); k++)
      if (string_is_equal_noncase(part, names[k]))
         return names[k];
   return NULL;
}

/* Item @i's id against those of the items before it. */
static void save_items_check_id(save_items_check_t *c,
      const struct retro_save_interface *iface, unsigned i,
      const struct retro_save_item *src)
{
   unsigned j;
   if (!src->id)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_ID,
            RETRO_SAVE_VERDICT_REFUSED, NULL,
            "NULL: every item needs one");
   for (j = 0; src->id && j < i; j++)
   {
      struct retro_save_item other;
      save_items_read_item(&other, iface, j);
      if (string_is_equal(other.id, src->id))
         save_items_find(c, i, src, RETRO_SAVE_FIELD_ID,
               RETRO_SAVE_VERDICT_REFUSED, NULL,
               "\"%s\": item %u has it too, and a frontend matches items "
               "by id", src->id, j);
      else if (other.id && string_is_equal_noncase(other.id, src->id))
         save_items_find(c, i, src, RETRO_SAVE_FIELD_ID,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "\"%s\": item %u's \"%s\" differs only in case", src->id,
               j, other.id);
   }
}

/* Checks item @i as the core gave it in @src; the frontend's copy,
 * in @set, reads unknown descriptive values as UNKNOWN. */
static void save_items_check_item(save_items_check_t *c,
      const struct retro_save_interface *iface, save_items_set_t *set,
      unsigned i, const struct retro_save_item *src,
      const struct save_items_paths *paths)
{
   unsigned k;
   struct retro_save_item *it = &set->items[i].item;
   uint64_t unknown           = src->flags & ~(uint64_t)SAVE_ITEMS_ITEM_FLAGS;
   bool buffer = src->storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
   bool blob   = src->storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   bool core   =  src->storage == RETRO_SAVE_STORAGE_CORE_FILE
               || src->storage == RETRO_SAVE_STORAGE_CORE_FOLDER;
   bool needs_path = core || buffer || blob
               || src->storage == RETRO_SAVE_STORAGE_IN_CONTENT;
   /* What contradicts the storage says nothing more of an unknown one. */
   bool known  = src->storage <= RETRO_SAVE_STORAGE_NOT_PERSISTED;

   c->left = false;
   save_items_check_id(c, iface, i, src);
   if (!src->label)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_LABEL,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "NULL: it is the name the user sees");

   switch (src->storage)
   {
      case RETRO_SAVE_STORAGE_FRONTEND_BUFFER:
      {
         size_t total = 0;
         if (!src->segments || !src->num_segments)
         {
            save_items_find(c, i, src, src->segments
                  ? RETRO_SAVE_FIELD_NUM_SEGMENTS : RETRO_SAVE_FIELD_SEGMENTS,
                  RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                  "%s: a FRONTEND_BUFFER item needs at least one segment",
                  src->segments ? "0" : "NULL");
            break;
         }
         if (src->num_segments > SAVE_ITEMS_MAX_SEGMENTS)
         {
            save_items_find(c, i, src, RETRO_SAVE_FIELD_NUM_SEGMENTS,
                  RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                  "%u: more than %u segments is taken as garbage",
                  src->num_segments, SAVE_ITEMS_MAX_SEGMENTS);
            break;
         }
         for (k = 0; k < src->num_segments; k++)
         {
            size_t size = src->segments[k].size;
            if (size && !src->segments[k].data)
               save_items_find(c, i, src, RETRO_SAVE_FIELD_SEGMENTS,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "segment %u data NULL: a segment of %lu bytes needs "
                     "its memory", k, (unsigned long)size);
            else if (size > (size_t)-1 - total)
               save_items_find(c, i, src, RETRO_SAVE_FIELD_SEGMENTS,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "segment %u size %lu: the sizes add up past the "
                     "largest size", k, (unsigned long)size);
            else
            {
               total += size;
               continue;
            }
            break;
         }
         break;
      }
      case RETRO_SAVE_STORAGE_FRONTEND_BLOB:
         if (!iface->blob_size || !iface->blob_save || !iface->blob_load)
            save_items_find(c, i, src, !iface->blob_size
                  ? RETRO_SAVE_FIELD_BLOB_SIZE : !iface->blob_save
                  ? RETRO_SAVE_FIELD_BLOB_SAVE : RETRO_SAVE_FIELD_BLOB_LOAD,
                  RETRO_SAVE_VERDICT_LEFT_OUT,
                  "struct retro_save_interface",
                  "NULL: a FRONTEND_BLOB item needs blob_size, blob_save "
                  "and blob_load");
         break;
      case RETRO_SAVE_STORAGE_CORE_FILE:
      case RETRO_SAVE_STORAGE_CORE_FOLDER:
      case RETRO_SAVE_STORAGE_IN_CONTENT:
      case RETRO_SAVE_STORAGE_EXTERNAL:
      case RETRO_SAVE_STORAGE_NOT_PERSISTED:
         break;
      default:
         save_items_find(c, i, src, RETRO_SAVE_FIELD_STORAGE,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
               "%u: not an enum retro_save_storage value", src->storage);
         needs_path = false;
         break;
   }
   if (known && !buffer && src->segments)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_SEGMENTS,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "set: only a FRONTEND_BUFFER item has segments");

   if (needs_path)
   {
      bool indexed         = false;
      const char *reserved = NULL;
      char *buf            = (char*)malloc(PATH_MAX_LENGTH);
      const char *tidied   = save_items_tidied(buf, src->path);
      if (src->storage == RETRO_SAVE_STORAGE_IN_CONTENT)
      {
         if (src->root == RETRO_SAVE_ROOT_CONTENT_FILE)
            indexed = true;
         else if (src->root <= RETRO_SAVE_ROOT_ABSOLUTE)
            save_items_find(c, i, src, RETRO_SAVE_FIELD_ROOT,
                  RETRO_SAVE_VERDICT_LEFT_OUT,
                  "SET_SAVE_INTERFACE, \"In content\"",
                  "%u: an IN_CONTENT item uses ROOT_CONTENT_FILE",
                  src->root);
         else
            save_items_find(c, i, src, RETRO_SAVE_FIELD_ROOT,
                  RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                  "%u: not an enum retro_save_root value", src->root);
      }
      else switch (src->root)
      {
         case RETRO_SAVE_ROOT_FRONTEND:
            indexed = true;
            if (!save_items_safe_name(src->path))
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     src->path ? "\"%s\": under ROOT_FRONTEND it is an "
                     "extension of letters, digits, '_', '-' and '.'"
                     : "%s: under ROOT_FRONTEND it is the extension",
                     src->path ? src->path : "NULL");
            else if (src->path[0] == '.')
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": under ROOT_FRONTEND it is the extension "
                     "without a dot (\"%s\")", src->path, src->path + 1);
            /* Windows drops it: "srm." would name the .srm */
            else if (src->path[strlen(src->path) - 1] == '.')
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": under ROOT_FRONTEND it is an extension that "
                     "does not end in '.', which Windows drops", src->path);
            break;
         case RETRO_SAVE_ROOT_CONTENT_DIR:
            indexed = true;
            /* fall through */
         case RETRO_SAVE_ROOT_SAVE_DIR:
         case RETRO_SAVE_ROOT_SYSTEM_DIR:
            /* A folder may be the directory itself. */
            if (     src->storage == RETRO_SAVE_STORAGE_CORE_FOLDER
                  && save_items_names_root(tidied))
            {
               save_items_check_root_folder(c, i, src);
               break;
            }
            /* fall through */
         case RETRO_SAVE_ROOT_ABSOLUTE:
            if (string_is_empty(src->path))
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "%s: this root needs a path",
                     src->path ? "\"\"" : "NULL");
            /* Else under the folder RetroArch was started in. A drive
             * or a device ("sd:/") is absolute on any platform. */
            else if (   src->root == RETRO_SAVE_ROOT_ABSOLUTE
                     && src->path[0] != '/' && src->path[0] != '\\'
                     && src->path[strcspn(src->path, "/\\:")] != ':')
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": under ROOT_ABSOLUTE it is an absolute path",
                     src->path);
            else if (   src->root != RETRO_SAVE_ROOT_ABSOLUTE
                     && save_items_part_end_dropped(tidied))
               save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": no part of it ends in '.' or ' ', which "
                     "Windows drops", src->path);
            break;
         case RETRO_SAVE_ROOT_CONTENT_FILE:
            indexed = true;
            if (buffer || blob)
               save_items_find(c, i, src, RETRO_SAVE_FIELD_ROOT,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "ROOT_CONTENT_FILE: a frontend-owned item there would "
                     "be written over the content file");
            else
               save_items_find(c, i, src, RETRO_SAVE_FIELD_ROOT,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "ROOT_CONTENT_FILE: it is for "
                     "RETRO_SAVE_STORAGE_IN_CONTENT only");
            break;
         default:
            save_items_find(c, i, src, RETRO_SAVE_FIELD_ROOT,
                  RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                  "%u: not an enum retro_save_root value", src->root);
            break;
      }
      if (indexed && !save_items_content_known(paths, src->content_index))
         save_items_find(c, i, src, RETRO_SAVE_FIELD_CONTENT_INDEX,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
               "%u: no content is loaded at that index",
               src->content_index);
      /* "system" with a save directory is the resolved file's to
       * decide: it may be the system directory's own */
      if (     src->storage != RETRO_SAVE_STORAGE_IN_CONTENT
            && src->root == RETRO_SAVE_ROOT_SAVE_DIR
            && (reserved = save_items_reserved(tidied))
            && (   !string_is_equal(reserved, SAVE_BACKUPS_SYSTEM_DIR)
                || string_is_empty(paths->savefile_dir)))
         save_items_find(c, i, src, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT,
               "SET_SAVE_INTERFACE, \"Frontend-owned files\"",
               "\"%s\": the save directory's \"%s\" folder is kept for "
               "the frontend's own files", src->path, reserved);
      if (     src->storage != RETRO_SAVE_STORAGE_IN_CONTENT
            && src->root < RETRO_SAVE_ROOT_CONTENT_FILE
            && src->legacy_paths)
         for (k = 0; src->legacy_paths[k]; k++)
            if (save_items_part_end_dropped(
                  save_items_tidied(buf, src->legacy_paths[k])))
            {
               save_items_find(c, i, src, RETRO_SAVE_FIELD_LEGACY_PATHS,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": no part of it ends in '.' or ' ', which "
                     "Windows drops", src->legacy_paths[k]);
               break;
            }
      free(buf);
   }

   if (src->scope > RETRO_SAVE_SCOPE_OTHER_CONTENT)
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_SCOPE,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "%u: not an enum retro_save_scope value; read as UNKNOWN",
            src->scope);
      it->scope = RETRO_SAVE_SCOPE_UNKNOWN;
   }
   /* Its file would be named as this content's own */
   else if (   src->scope == RETRO_SAVE_SCOPE_OTHER_CONTENT
            && !(c->st->features & RETRO_SAVE_FEATURE_FOREIGN))
      save_items_find(c, i, src, RETRO_SAVE_FIELD_SCOPE,
            RETRO_SAVE_VERDICT_LEFT_OUT, "RETRO_SAVE_FEATURE_FOREIGN",
            "%u: OTHER_CONTENT needs RETRO_SAVE_FEATURE_FOREIGN negotiated",
            src->scope);
   if (src->role > RETRO_SAVE_ROLE_CACHE)
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_ROLE,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "%u: not an enum retro_save_role value; read as UNKNOWN",
            src->role);
      it->role = RETRO_SAVE_ROLE_UNKNOWN;
   }
   if (src->state_relation > RETRO_SAVE_STATE_STORED_IGNORED)
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_STATE_RELATION,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "%u: not an enum retro_save_state_relation value; read as "
            "UNKNOWN", src->state_relation);
      it->state_relation = RETRO_SAVE_STATE_UNKNOWN;
   }
   else if ((buffer || blob)
         && src->state_relation == RETRO_SAVE_STATE_LOAD_WRITES_FILE)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_STATE_RELATION,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "LOAD_WRITES_FILE: only a core-written item writes its file "
            "when a state loads");
   if (src->write_timing > RETRO_SAVE_WRITE_FRONTEND)
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_WRITE_TIMING,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "%u: not an enum retro_save_write_timing value; read as "
            "UNKNOWN", src->write_timing);
      it->write_timing = RETRO_SAVE_WRITE_UNKNOWN;
   }
   else if ((buffer || blob)
         && src->write_timing != RETRO_SAVE_WRITE_FRONTEND
         && src->write_timing != RETRO_SAVE_WRITE_UNKNOWN)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_WRITE_TIMING,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "%u: a frontend-owned item's is FRONTEND", src->write_timing);
   else if (core && src->write_timing == RETRO_SAVE_WRITE_FRONTEND)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_WRITE_TIMING,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "FRONTEND: only a frontend-owned item's is FRONTEND");

   if (unknown)
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_FLAGS,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "0x%08lx%08lx: bits this frontend does not know are dropped",
            (unsigned long)(unknown >> 32),
            (unsigned long)(unknown & 0xffffffffu));
      it->flags &= SAVE_ITEMS_ITEM_FLAGS;
   }
   if (known && (src->flags & RETRO_SAVE_FLAG_EXACT_SIZE) && !buffer)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_FLAGS,
            RETRO_SAVE_VERDICT_IGNORED, "RETRO_SAVE_FLAG_EXACT_SIZE",
            "EXACT_SIZE: it applies only to FRONTEND_BUFFER items");
   if (     known
         && (src->flags & RETRO_SAVE_FLAG_RAW_ONLY)
         && !buffer && !blob)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_FLAGS,
            RETRO_SAVE_VERDICT_IGNORED, "RETRO_SAVE_FLAG_RAW_ONLY",
            "RAW_ONLY: it applies only to frontend-owned items");
   if (known && (src->flags & RETRO_SAVE_FLAG_CORE_ENCODES) && !blob)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_FLAGS,
            RETRO_SAVE_VERDICT_IGNORED, "RETRO_SAVE_FLAG_CORE_ENCODES",
            "CORE_ENCODES: it applies only to FRONTEND_BLOB items");
   if ((src->flags & RETRO_SAVE_FLAG_DIFF_OF_CONTENT) && !src->base_hash)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_BASE_HASH,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "NULL: a DIFF_OF_CONTENT item names the content it applies to");
   else if (!(src->flags & RETRO_SAVE_FLAG_DIFF_OF_CONTENT) && src->base_hash)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_BASE_HASH,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "\"%s\": only a DIFF_OF_CONTENT item has one", src->base_hash);
   if (     known && (src->include || src->exclude)
         && src->storage != RETRO_SAVE_STORAGE_CORE_FOLDER)
      save_items_find(c, i, src, src->include
            ? RETRO_SAVE_FIELD_INCLUDE : RETRO_SAVE_FIELD_EXCLUDE,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "set: only a CORE_FOLDER item has patterns");
   set->items[i].left_out = c->left;
}

static const char *save_items_content_path(
      const struct save_items_paths *paths, unsigned index)
{
   if (paths->subsystem)
      return index < paths->subsystem->size
         ? subsystem_path_at(paths->subsystem, index) : NULL;
   return index == 0 ? paths->content : NULL;
}

/* A file name character no platform treats specially. */
static bool save_items_safe_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
      || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

/* A part of relative @path, other than "." and "..", ends in '.' or
 * ' ', which Windows drops. An absolute path's folders may be the
 * user's, so it has none. */
static bool save_items_part_end_dropped(const char *path)
{
   const char *s;
   const char *part;
   if (!path || path_is_absolute(path))
      return false;
   for (s = part = path; ; s++)
   {
      if (*s && *s != '/' && *s != '\\')
         continue;
      if (     s > part
            && (s[-1] == '.' || s[-1] == ' ')
            && !(s - part == 1 && part[0] == '.')
            && !(s - part == 2 && part[0] == '.' && part[1] == '.'))
         return true;
      if (!*s)
         return false;
      part = s + 1;
   }
}

/* Safe characters only, so no separator, and not "." or "..": joined
 * to a directory, it names something inside it. */
static bool save_items_safe_name(const char *s)
{
   const char *c;
   if (     string_is_empty(s)
         || string_is_equal(s, ".")
         || string_is_equal(s, ".."))
      return false;
   for (c = s; *c; c++)
      if (!save_items_safe_char(*c))
         return false;
   return true;
}

/* The name the frontend gives an extension, as save RAM gets its own:
 * beside content 0's .srm, or per content in a subsystem session.
 * @s holds two PATH_MAX_LENGTH halves; the second is scratch. */
static size_t save_items_name_frontend(char *s,
      const struct save_items_paths *paths, unsigned index,
      const char *ext)
{
   char *savename = s + PATH_MAX_LENGTH;
   const char *content;
   if (!paths->subsystem)
   {
      if (index != 0 || string_is_empty(paths->savefile))
         return 0;
      /* A --save override names save RAM whatever its extension. */
      if (string_is_equal(ext, FILE_PATH_SRM_EXTENSION))
         return strlcpy(s, paths->savefile, PATH_MAX_LENGTH);
      return fill_pathname(s, paths->savefile, ext, PATH_MAX_LENGTH);
   }
   if (string_is_empty(content = save_items_content_path(paths, index)))
      return 0;
   fill_pathname(savename, content, "", NAME_MAX_LENGTH);
   if (paths->savefile_dir_is_dir)
   {
      strlcpy(s, paths->savefile_dir, PATH_MAX_LENGTH);
      return fill_pathname_dir(s, savename, ext, PATH_MAX_LENGTH);
   }
   return fill_pathname(s, savename, ext, PATH_MAX_LENGTH);
}

static size_t save_items_join(char *s, const char *dir, const char *path)
{
   if (!path)
      return 0;
   if (path_is_absolute(path))
      return strlcpy(s, path, PATH_MAX_LENGTH);
   if (string_is_empty(dir))
      return 0;
   return fill_pathname_join(s, dir, path, PATH_MAX_LENGTH);
}

/* @s as for save_items_name_frontend(). Returns 0 when there is
 * no path. */
static size_t save_items_name(char *s, const struct retro_save_item *item,
      const struct save_items_paths *paths)
{
   const char *content;
   s[0] = '\0';
   switch (item->root)
   {
      case RETRO_SAVE_ROOT_FRONTEND:
         /* No name rather than one outside the save dir. */
         if (!save_items_safe_name(item->path))
            return 0;
         {
            char ext[NAME_MAX_LENGTH];
            ext[0] = '.';
            if (strlcpy(ext + 1, item->path, sizeof(ext) - 1)
                  >= sizeof(ext) - 1)
               return 0;
            return save_items_name_frontend(s, paths,
                  item->content_index, ext);
         }
      case RETRO_SAVE_ROOT_SAVE_DIR:
         return save_items_join(s, paths->savefile_dir, item->path);
      case RETRO_SAVE_ROOT_SYSTEM_DIR:
         return save_items_join(s, paths->system_dir, item->path);
      case RETRO_SAVE_ROOT_CONTENT_DIR:
         if (string_is_empty(content = save_items_content_path(paths,
               item->content_index)))
            return 0;
         {
            char *dir = s + PATH_MAX_LENGTH;
            strlcpy(dir, content, PATH_MAX_LENGTH);
            path_basedir_wrapper(dir);
            return save_items_join(s, dir, item->path);
         }
      case RETRO_SAVE_ROOT_CONTENT_FILE:
         if (string_is_empty(content = save_items_content_path(paths,
               item->content_index)))
            return 0;
         return strlcpy(s, content, PATH_MAX_LENGTH);
      case RETRO_SAVE_ROOT_ABSOLUTE:
         if (string_is_empty(item->path))
            return 0;
         return strlcpy(s, item->path, PATH_MAX_LENGTH);
      default:
         break;
   }
   return 0;
}

/* The earlier names an item is read from when its own is missing,
 * under the same root. @buf as for save_items_name(). */
static char **save_items_resolve_legacy(const struct retro_save_item *item,
      const struct save_items_paths *paths, char *buf)
{
   size_t n = 0;
   size_t k = 0;
   char **out;
   struct retro_save_item named;

   if (     !item->legacy_paths
         || !item->legacy_paths[0]
         || item->root == RETRO_SAVE_ROOT_CONTENT_FILE)
      return NULL;
   while (item->legacy_paths[n])
      n++;
   if (!(out = (char**)calloc(n + 1, sizeof(*out))))
      return NULL;
   named = *item;
   for (n = 0; item->legacy_paths[n]; n++)
   {
      size_t len;
      named.path = item->legacy_paths[n];
      /* A cut name is another file. */
      if (     !(len = save_items_name(buf, &named, paths))
            || len >= PATH_MAX_LENGTH)
         continue;
      save_items_tidy_path(buf);
      if ((out[k] = strdup(buf)))
         k++;
   }
   return out;
}

/* @path begins with @dir, case aside; Windows takes either separator */
static bool save_items_path_starts(const char *path, const char *dir)
{
   if (!path || !dir)
      return false;
   for (; *dir; path++, dir++)
      if (     tolower((unsigned char)*path) != tolower((unsigned char)*dir)
            && !(PATH_CHAR_IS_SLASH(*path) && PATH_CHAR_IS_SLASH(*dir)))
         return false;
   return true;
}

static bool save_items_path_equal(const char *a, const char *b)
{
   return save_items_path_starts(a, b) && !a[strlen(b)];
}

static bool save_items_session_name(char **path, const char *dir, char *buf);

/* Whether frontend-owned item @i of @set held its file at the previous
 * call, in a session by its name in folder @dir. */
static bool save_items_held(const save_items_set_t *set, unsigned i,
      const save_items_set_t *cur, const char *dir)
{
   unsigned j;
   bool held  = false;
   char *path = strdup(set->items[i].path);
   char *buf  = dir ? (char*)malloc(PATH_MAX_LENGTH) : NULL;
   if (path && buf)
      save_items_session_name(&path, dir, buf);
   for (j = 0; path && cur && !held && j < cur->num_items; j++)
      held =   string_is_equal(cur->items[j].item.id, set->items[i].item.id)
            && cur->items[j].path
            && save_items_path_equal(cur->items[j].path, path);
   free(path);
   free(buf);
   return held;
}

/* @path is inside folder @dir. */
static bool save_items_inside(const char *path, const char *dir)
{
   size_t len = strlen(dir);
   return   len
         && save_items_path_starts(path, dir)
         && (path[len] == '/' || path[len] == '\\');
}

/* The length of pattern token @p when it matches character @c, else
 * 0: a list or an escape left open matches nothing. */
static size_t save_items_token(const char *p, char c)
{
   const char *q;
   bool listed = false;
   switch (*p)
   {
      case '\0':
         return 0;
      case '?':
         return 1;
      case '\\':
         return p[1] == c ? 2 : 0;
      case '[':
         for (q = p + 1; *q != ']'; q++)
         {
            if (*q == '\\' && q[1])
               q++;
            if (!*q)
               return 0;
            if (*q == c)
               listed = true;
         }
         return listed ? (size_t)(q - p) + 1 : 0;
      default:
         break;
   }
   return *p == c ? 1 : 0;
}

/* Whether @p matches the whole of @s. A mismatch goes back only to the
 * last '*', which takes one more character, so the cost stays within
 * pattern length times name length. */
static bool save_items_glob(const char *p, const char *s)
{
   const char *star = NULL;
   const char *from = NULL;
   for (;;)
   {
      size_t len;
      if (*p == '*')
      {
         while (*p == '*')
            p++;
         if (!*p)
            return true;
         star = p;
         from = s;
         continue;
      }
      if (!*s && !*p)
         return true;
      if (*s && (len = save_items_token(p, *s)))
      {
         p += len;
         s++;
         continue;
      }
      if (!star || !*from)
         return false;
      p = star;
      s = ++from;
   }
}

/* Whether a pattern of @list matches @name, a path inside a folder,
 * compared as paths are here: case aside, and '\\' read as '/'.
 * @buf holds two PATH_MAX_LENGTH halves. */
static bool save_items_match(const char *const *list, const char *name,
      char *buf)
{
   char *pattern = buf + PATH_MAX_LENGTH;
   char *s;
   strlcpy(buf, name, PATH_MAX_LENGTH);
   for (s = buf; *s; s++)
      *s = *s == '\\' ? '/' : (char)tolower((unsigned char)*s);
   for (; *list; list++)
   {
      strlcpy(pattern, *list, PATH_MAX_LENGTH);
      for (s = pattern; *s; s++)
         *s = (char)tolower((unsigned char)*s);
      if (save_items_glob(pattern, buf))
         return true;
   }
   return false;
}

/* Folder item @f's patterns select @name, a path inside it: an include
 * pattern (no or an empty list: everything) matches and no exclude one.
 * @buf as for save_items_match(); without it, everything is selected. */
static bool save_items_selects(const save_item_t *f, const char *name,
      char *buf)
{
   bool include = f->item.include && f->item.include[0];
   if (!buf || (!include && !f->item.exclude))
      return true;
   if (include && !save_items_match(f->item.include, name, buf))
      return false;
   return !f->item.exclude || !save_items_match(f->item.exclude, name, buf);
}

/* The first @len characters of @path are @dir or inside it. */
static bool save_items_within(const char *path, size_t len,
      const char *dir)
{
   size_t n = dir ? strlen(dir) : 0;
   return   n && n <= len
         && save_items_path_starts(path, dir)
         && (n == len || path[n] == '/' || path[n] == '\\');
}

/* What follows folder @dir in @path; NULL when @path is not inside
 * it. A root such as "/" ends in its separator. */
static const char *save_items_rest(const char *path, const char *dir)
{
   size_t len = strlen(dir);
   if (!len || !save_items_path_starts(path, dir))
      return NULL;
   if (dir[len - 1] == '/' || dir[len - 1] == '\\')
      return path + len;
   return (path[len] == '/' || path[len] == '\\') ? path + len + 1 : NULL;
}

/* The folder save_items_reserved() names that @path, inside @dir, is
 * in; NULL when none, or when the system directory is in that folder
 * and holds @path: its copies go where the system directory's do. */
static const char *save_items_reserved_in(const save_items_dirs_t *dirs,
      const char *path, const char *dir)
{
   const char *sys = dirs->system_dir;
   const char *rest;
   if (!dir || !(rest = save_items_rest(path, dir)))
      return NULL;
   if (     sys
         && string_is_equal(save_items_reserved(save_items_rest(sys, dir)),
               SAVE_BACKUPS_SYSTEM_DIR)
         && save_items_within(path, strlen(path), sys))
      return NULL;
   return save_items_reserved(rest);
}

/* A file in the directory the first @len characters of @path name is
 * under @root, compared as save_backups.c compares its roots: case and
 * all. @path[@len] is a separator. */
static bool save_items_root_holds(const char *path, size_t len,
      const char *root)
{
   size_t i;
   if (!root || !*root)
      return false;
   for (i = 0; root[i]; i++)
      if (     i > len
            || (     root[i] != path[i]
                  && !(PATH_CHAR_IS_SLASH(root[i])
                     && PATH_CHAR_IS_SLASH(path[i]))))
         return false;
   return PATH_CHAR_IS_SLASH(root[i - 1]) || PATH_CHAR_IS_SLASH(path[i]);
}

/* @path is in the "backups" folder save_backups.c keeps beside a file
 * under none of its roots, which it picks as save_backups_dir() does:
 * the longest that holds the file, the system directory only with a
 * save root. */
static bool save_items_backups_beside(const save_items_dirs_t *dirs,
      const char *path)
{
   unsigned k;
   size_t start;
   size_t root_len = 0;
   int which       = -1;
   const char *roots[4];
   size_t end      = strlen(path);
   while (end && path[end - 1] != '/' && path[end - 1] != '\\')
      end--;
   if (!end--)
      return false;
   for (start = end; start; start--)
      if (path[start - 1] == '/' || path[start - 1] == '\\')
         break;
   if (     !start
         || end - start != STRLEN_CONST(SAVE_BACKUPS_DIR)
         || !string_starts_with_case_insensitive(path + start,
               SAVE_BACKUPS_DIR))
      return false;
   start--;
   roots[0] = dirs->save_dir;
   roots[1] = dirs->state_dir;
   roots[2] = dirs->content_dir;
   roots[3] = dirs->system_dir;
   for (k = 0; k < ARRAY_SIZE(roots); k++)
      if (     save_items_root_holds(path, start, roots[k])
            && strlen(roots[k]) > root_len)
      {
         root_len = strlen(roots[k]);
         which    = (int)k;
      }
   return which < 0 || (which == 3 && !roots[0]);
}

/* @path is in a folder a netplay session keeps in the save directories
 * for the frontend's files from elsewhere. Only what follows the inner
 * one counts: a save folder may be in an earlier session's itself. */
static bool save_items_in_session(const save_items_dirs_t *dirs,
      const char *path)
{
   const char *dir = NULL;
   if (dirs->save_dir && save_items_rest(path, dirs->save_dir))
      dir = dirs->save_dir;
   if (     dirs->savefile_dir
         && save_items_rest(path, dirs->savefile_dir)
         && (!dir || strlen(dirs->savefile_dir) > strlen(dir)))
      dir = dirs->savefile_dir;
   if (!dir)
      return false;
   path += strlen(dir);
   /* A session's own save directory */
   if (string_is_equal(path_basename_nocompression(dir), ".netplay"))
      path -= STRLEN_CONST(".netplay");
   while (!save_items_path_starts(path, ".netplay" SAVE_ITEMS_SESSION_DIR))
   {
      while (*path && !PATH_CHAR_IS_SLASH(*path))
         path++;
      if (!*path++)
         return false;
   }
   return true;
}

/* The folder the frontend keeps that @path is in, as save_backups.c
 * writes its copies and records there: one the save root or the save
 * directory keeps, the "backups" folder of the savestate root or the
 * content's directory, or one beside a file under none of those. NULL
 * when none. */
static const char *save_items_kept_folder(const save_items_dirs_t *dirs,
      const char *path)
{
   const char *kept;
   if (save_items_in_session(dirs, path))
      return ".netplay";
   if (     (kept = save_items_reserved_in(dirs, path, dirs->save_dir))
         || (kept = save_items_reserved_in(dirs, path,
               dirs->savefile_dir)))
      return kept;
   if (     string_is_equal(save_items_reserved_in(dirs, path,
               dirs->state_dir), SAVE_BACKUPS_DIR)
         || string_is_equal(save_items_reserved_in(dirs, path,
               dirs->content_dir), SAVE_BACKUPS_DIR)
         || save_items_backups_beside(dirs, path))
      return SAVE_BACKUPS_DIR;
   return NULL;
}

/* Folder item @f holds @path: it is inside, and selected. @dirs are
 * @f's console's. */
static bool save_items_holds(const save_items_dirs_t *dirs,
      const save_item_t *f, const char *path, char *buf)
{
   return   f->path && !save_items_kept_folder(dirs, path)
         && save_items_inside(path, f->path)
         && save_items_selects(f, path + strlen(f->path) + 1, buf);
}

/* Pattern @p may match a name that starts with @s: they agree up to
 * the pattern's first wildcard. */
static bool save_items_pattern_reaches(const char *p, const char *s)
{
   for (; *s; s++, p++)
   {
      if (*p == '*' || *p == '?' || *p == '[')
         return true;
      if (*p == '\\' && p[1])
         p++;
      if (tolower((unsigned char)*p) != tolower((unsigned char)*s))
         return false;
   }
   return true;
}

/* Folder item @f may hold files of folder @dir: @dir is its own, or is
 * inside it where its patterns may select a file. In doubt it may: an
 * include pattern counts from its first wildcard on, and an exclude one
 * only when it covers everything in @dir. A pattern that is just @dir's
 * name matches a file of that name, not the folder. @buf holds three
 * PATH_MAX_LENGTH parts. */
static bool save_items_folder_reaches(const save_item_t *f,
      const char *dir, char *buf)
{
   char *s;
   const char *rest;
   const char *const *p;
   char *name = buf + 2 * PATH_MAX_LENGTH;
   if (save_items_path_equal(dir, f->path))
      return true;
   if (!(rest = save_items_rest(dir, f->path)))
      return false;
   strlcpy(name, rest, PATH_MAX_LENGTH);
   strlcat(name, "/", PATH_MAX_LENGTH);
   for (s = name; *s; s++)
      if (*s == '\\')
         *s = '/';
   for (p = f->item.exclude; p && *p; p++)
   {
      const char *one[2];
      size_t len = strlen(*p);
      one[0]     = *p;
      one[1]     = NULL;
      if (     len && (*p)[len - 1] == '*'
            && save_items_match(one, name, buf))
         return false;
   }
   if (!(p = f->item.include) || !*p)
      return true;
   for (; *p; p++)
      if (save_items_pattern_reaches(*p, name))
         return true;
   return false;
}

/* Whether @path is item @f's file, or its folder holds it. */
static bool save_items_has_file(const save_items_dirs_t *dirs,
      const save_item_t *f, const char *path, char *buf)
{
   if (f->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER)
      return save_items_holds(dirs, f, path, buf);
   return save_items_path_equal(f->path, path);
}

/* Someone writes a file for item @it. */
static bool save_items_written(const save_item_t *it)
{
   return   !it->left_out && it->path
         && it->item.storage != RETRO_SAVE_STORAGE_EXTERNAL
         && it->item.storage != RETRO_SAVE_STORAGE_NOT_PERSISTED;
}

/* What item @a is to item @b of another console when both may write one
 * file, for a line that names @b next; NULL when they may not. @da and
 * @db are their consoles' directories, and @buf holds three
 * PATH_MAX_LENGTH parts. */
static const char *save_items_meets(const save_items_dirs_t *da,
      const save_item_t *a, const save_items_dirs_t *db,
      const save_item_t *b, char *buf)
{
   bool fa = a->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER;
   bool fb = b->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER;
   if (save_items_path_equal(a->path, b->path))
      return fa ? "the folder of" : "the file of";
   if (fa && fb)
   {
      if (     save_items_folder_reaches(a, b->path, buf)
            || save_items_folder_reaches(b, a->path, buf))
         return "a folder that may hold files of";
   }
   else if (fa && save_items_holds(da, a, b->path, buf))
      return "a folder that holds the file of";
   else if (fb && save_items_holds(db, b, a->path, buf))
      return "inside the folder of";
   return NULL;
}

/* Whether item @f has @name, of @len characters, with one of @ends
 * added, as save_items_has_file() says: then @name names that file.
 * @buf as for save_items_match(). */
static bool save_items_holds_ends(const save_items_dirs_t *dirs,
      const save_item_t *f, char *name, size_t len,
      const char *const *ends, char *buf)
{
   for (; *ends; ends++)
      if (     strlcpy(name + len, *ends, PATH_MAX_LENGTH - len)
               < PATH_MAX_LENGTH - len
            && save_items_has_file(dirs, f, name, buf))
         return true;
   return false;
}

/* Leaves out item @i for its file, @why naming item @j. */
static void save_items_leave_file(save_items_check_t *c,
      save_items_set_t *set, unsigned i, unsigned j, unsigned field,
      const char *name, const char *why)
{
   save_items_find(c, i, &set->items[i].item, field,
         RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"Ownership\"",
         "\"%s\": %s item %u \"%s\", and a file has one writer", name, why,
         j, save_items_id(&set->items[j].item));
   set->items[i].left_out = true;
}

/* Checks the resolved files: a frontend-owned item's is not the
 * content, nor another item's or inside its folder, and no item lists
 * another item's file among its earlier names. Of two items at one
 * file, a core-written one keeps it, else the frontend-owned one, else
 * the one that held it at the previous call, else the first. */
static void save_items_check_files(save_items_check_t *c,
      save_items_set_t *set, const save_items_set_t *cur,
      const struct save_items_paths *paths)
{
   unsigned i, j, k;
   char *buf  = (char*)malloc(3 * PATH_MAX_LENGTH);
   char *temp = buf ? buf + 2 * PATH_MAX_LENGTH : NULL;
   const char *session = paths->session
      ? c->st->dirs.savefile_dir : NULL;
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *a = &set->items[i];
      bool content   = false;
      if (a->left_out || !save_items_frontend_owned(a))
         continue;
      if (paths->subsystem)
      {
         for (k = 0; k < paths->subsystem->size; k++)
            if (save_items_path_equal(subsystem_path_at(paths->subsystem, k),
                  a->path))
               content = true;
      }
      else if (paths->content)
         content = save_items_path_equal(paths->content, a->path);
      if (content)
      {
         save_items_find(c, i, &a->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"In content\"",
               "\"%s\": it is the content file, which a frontend never "
               "writes", a->path);
         a->left_out = true;
      }
   }
   for (i = 0; i < set->num_items; i++)
   {
      /* The frontend's own writes go through the first, the autosave
       * worker's through the second */
      const char *temps[3];
      save_item_t *a = &set->items[i];
      if (a->left_out || !a->path)
         continue;
      temps[0] = ".tmp";
      temps[1] = autosave_tmp_suffix(a->path);
      temps[2] = NULL;
      for (j = 0; !a->left_out && j < set->num_items; j++)
      {
         save_item_t *b = &set->items[j];
         bool fa        = save_items_frontend_owned(a);
         bool fb        = save_items_frontend_owned(b);
         if (j == i || b->left_out || !b->path)
            continue;
         if ((fa || fb) && save_items_path_equal(a->path, b->path))
         {
            bool a_loses;
            /* One that only describes it has nothing to write there */
            if (fa != fb)
            {
               unsigned other = fa ? b->item.storage : a->item.storage;
               a_loses        = fa
                  == (     other == RETRO_SAVE_STORAGE_CORE_FILE
                        || other == RETRO_SAVE_STORAGE_CORE_FOLDER);
            }
            else if (save_items_held(set, i, cur, session)
                  != save_items_held(set, j, cur, session))
               a_loses = save_items_held(set, j, cur, session);
            else
               a_loses = i > j;
            if (a_loses)
               save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_PATH,
                     a->path, "the file of");
            else
               save_items_leave_file(c, set, j, i, RETRO_SAVE_FIELD_PATH,
                     b->path, "the file of");
            continue;
         }
         if (     fa
               && b->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
               && save_items_holds(&c->st->dirs, b, a->path, buf))
         {
            save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_PATH,
                  a->path, b->item.include || b->item.exclude
                  ? "inside the folder and patterns of"
                  : "inside the folder of");
            continue;
         }
         if (     fa && temp
               && save_items_holds_ends(&c->st->dirs, b, temp,
                  strlcpy(temp, a->path, PATH_MAX_LENGTH),
                  temps, buf))
         {
            save_items_find(c, i, &a->item, RETRO_SAVE_FIELD_PATH,
                  RETRO_SAVE_VERDICT_LEFT_OUT,
                  "SET_SAVE_INTERFACE, \"Ownership\"",
                  "\"%s\": the frontend writes it through \"%s\", %s "
                  "item %u \"%s\", and a file has one writer", a->path,
                  temp, b->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
                  ? "inside the folder and patterns of" : "the file of", j,
                  save_items_id(&b->item));
            a->left_out = true;
            continue;
         }
         for (k = 0; a->legacy && a->legacy[k]; k++)
            if (save_items_path_equal(a->legacy[k], b->path))
            {
               save_items_leave_file(c, set, i, j,
                     RETRO_SAVE_FIELD_LEGACY_PATHS, a->legacy[k],
                     "an earlier name is the file of");
               break;
            }
      }
   }
   free(buf);
}

/* Where the frontend writes save RAM and RTC itself, in two
 * PATH_MAX_LENGTH halves; NULL in a subsystem session, whose names
 * are not known yet. */
static char *save_items_legacy_names(const struct save_items_paths *paths)
{
   char *names;
   if (     paths->subsystem || string_is_empty(paths->savefile)
         || !(names = (char*)malloc(2 * PATH_MAX_LENGTH)))
      return NULL;
   strlcpy(names, paths->savefile, PATH_MAX_LENGTH);
   fill_pathname(names + PATH_MAX_LENGTH, paths->savefile, ".rtc",
         PATH_MAX_LENGTH);
   save_items_tidy_path(names);
   save_items_tidy_path(names + PATH_MAX_LENGTH);
   return names;
}

/* @path into @s of PATH_MAX_LENGTH, tidied, for a comparison with another
 * console's; with @real, as the disk has it, or as given when that cannot
 * be told. @path is resolved as its writer spells it: after a link, ".."
 * is not the folder its text says. */
static void save_items_put(char *s, const char *path,
      const struct save_items_paths *paths, bool real)
{
   strlcpy(s, path, PATH_MAX_LENGTH);
   /* A failed one may leave part of an answer */
   if (real && !paths->resolve(s, PATH_MAX_LENGTH))
      strlcpy(s, path, PATH_MAX_LENGTH);
   save_items_tidy_path(s);
}

/* Keeps @path in @s as the disk has it, in a session. @buf holds
 * PATH_MAX_LENGTH. */
static void save_items_keep_real(char **s, const char *path,
      const struct save_items_paths *paths, char *buf)
{
   free(*s);
   *s = NULL;
   if (!path || !buf || !paths->resolve)
      return;
   save_items_put(buf, path, paths, true);
   *s = strdup(buf);
}

/* What save_items_legacy_names() made @names of, as the disk has it; NULL
 * without them or outside a session. */
static char *save_items_real_names(const char *names,
      const struct save_items_paths *paths)
{
   char *real;
   char *rtc;
   if (     !names || !paths->resolve
         || !(real = (char*)malloc(3 * PATH_MAX_LENGTH)))
      return NULL;
   rtc = real + 2 * PATH_MAX_LENGTH;
   fill_pathname(rtc, paths->savefile, ".rtc", PATH_MAX_LENGTH);
   save_items_put(real, paths->savefile, paths, true);
   save_items_put(real + PATH_MAX_LENGTH, rtc, paths, true);
   return real;
}

/* @it for a comparison with another console's: with @real, a copy in @s
 * at its file as the disk has it. */
static const save_item_t *save_items_as(save_item_t *s,
      const save_item_t *it, bool real)
{
   if (!real || !it->real)
      return it;
   *s      = *it;
   s->path = it->real;
   return s;
}

/* A kept item of @set, or an earlier set, retired legacy memory @mem. */
static bool save_items_memory_retired(const save_items_set_t *set,
      unsigned mem)
{
   unsigned k;
   const save_items_state_t *st = &save_items_st[set->console];
   for (k = 0; k < set->num_items; k++)
      if (!set->items[k].left_out && set->items[k].item.legacy_memory == mem)
         return true;
   for (k = 0; k < st->num_retired; k++)
      if (st->retired[k] == mem)
         return true;
   return false;
}

/* Leaves out item @i, at legacy memory @mem's file @name or a folder
 * holding it, while the core reports that memory. */
static void save_items_leave_legacy(save_items_check_t *c,
      save_items_set_t *set, unsigned i, unsigned mem, const char *name)
{
   char value[32];
   save_item_t *it   = &set->items[i];
   const char *which = mem ? "RETRO_MEMORY_RTC" : "RETRO_MEMORY_SAVE_RAM";
   if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER)
      save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT,
            "SET_SAVE_INTERFACE, \"Ownership\"",
            "\"%s\": the folder holds \"%s\", where the frontend "
            "writes %s, which the core reports and no item replaces, "
            "and a file has one writer; exclude it, or name that memory "
            "in legacy_memory", it->item.path, name, which);
   else
   {
      if (it->item.legacy_memory == RETRO_SAVE_NO_LEGACY_MEMORY)
         strlcpy(value, "RETRO_SAVE_NO_LEGACY_MEMORY", sizeof(value));
      else
         snprintf(value, sizeof(value), "%u", it->item.legacy_memory);
      save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_LEGACY_MEMORY,
            RETRO_SAVE_VERDICT_LEFT_OUT,
            "SET_SAVE_INTERFACE, \"Ownership\"",
            "%s: the file \"%s\" is where the frontend writes %s, "
            "which the core reports and no item replaces, and a file "
            "has one writer", value, name, which);
   }
   it->left_out = true;
}

/* The legacy memories the kept items retire: known ones, one item
 * each, and each written by its item. */
static void save_items_check_legacy(save_items_check_t *c,
      save_items_set_t *set, const struct save_items_paths *paths)
{
   unsigned i, j;
   char *names = save_items_legacy_names(paths);
   for (i = 0; names && i < set->num_items; i++)
   {
      unsigned t;
      save_item_t *it = &set->items[i];
      if (it->left_out || !it->path)
         continue;
      for (t = 0; t < 2; t++)
      {
         unsigned mem     = t ? RETRO_MEMORY_RTC : RETRO_MEMORY_SAVE_RAM;
         const char *name = names + t * PATH_MAX_LENGTH;
         if (!save_items_path_equal(it->path, name))
            continue;
         if (it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
            save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
                  RETRO_SAVE_VERDICT_IGNORED,
                  "SET_SAVE_INTERFACE, \"Cross-core compatibility\"",
                  "\"%s\": the frontend writes %s raw there, and a core "
                  "never moves an existing raw file to a blob", name,
                  t ? "RETRO_MEMORY_RTC" : "RETRO_MEMORY_SAVE_RAM");
         if (     it->item.legacy_memory == mem
               || save_items_memory_retired(set, mem))
            continue;
         /* Without that memory the frontend writes no file there. */
         if (!paths->legacy_live[mem])
            it->legacy_unreported |= 1 << mem;
         else
            save_items_leave_legacy(c, set, i, mem, name);
      }
   }
   for (i = 0; i < set->num_items; i++)
   {
      const save_item_t *it = &set->items[i];
      unsigned mem          = it->item.legacy_memory;
      if (it->left_out || mem == RETRO_SAVE_NO_LEGACY_MEMORY)
         continue;
      for (j = 0; j < i; j++)
         if (     !set->items[j].left_out
               && set->items[j].item.legacy_memory == mem)
         {
            save_items_find(c, i, &it->item,
                  RETRO_SAVE_FIELD_LEGACY_MEMORY,
                  RETRO_SAVE_VERDICT_IGNORED, NULL,
                  "%u: item %u \"%s\" replaces it too, and one item "
                  "replaces each memory%s", mem, j,
                  save_items_id(&set->items[j].item),
                  mem == RETRO_MEMORY_SAVE_RAM
                  ? "; 0 is RETRO_MEMORY_SAVE_RAM" : "");
            break;
         }
      /* Its old file is read only through its own name or legacy_paths. */
      if (     j == i && names && it->path
            && (mem == RETRO_MEMORY_SAVE_RAM || mem == RETRO_MEMORY_RTC))
      {
         unsigned n;
         const char *old = names
            + (mem == RETRO_MEMORY_RTC ? PATH_MAX_LENGTH : 0);
         bool listed     = save_items_path_equal(it->path, old);
         for (n = 0; !listed && it->legacy && it->legacy[n]; n++)
            listed = save_items_path_equal(it->legacy[n], old);
         if (!listed)
            save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_LEGACY_PATHS,
                  RETRO_SAVE_VERDICT_IGNORED,
                  "SET_SAVE_INTERFACE, \"Cross-core compatibility\"",
                  "%s: \"%s\", where the frontend saved this memory "
                  "before, is not among them, so a save there is not "
                  "loaded%s", it->legacy ? "set" : "NULL", old,
                  mem == RETRO_MEMORY_SAVE_RAM
                  ? "; 0 is RETRO_MEMORY_SAVE_RAM" : "");
      }
      if (     mem != RETRO_MEMORY_SAVE_RAM
            && mem != RETRO_MEMORY_RTC
            && mem < 0x100)
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_LEGACY_MEMORY,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "%u: not RETRO_MEMORY_SAVE_RAM, RETRO_MEMORY_RTC or a "
               "subsystem memory type", mem);
      if (     it->item.storage == RETRO_SAVE_STORAGE_EXTERNAL
            || it->item.storage == RETRO_SAVE_STORAGE_NOT_PERSISTED
            || (   (   it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
                    || it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
                && !it->path))
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_LEGACY_MEMORY,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "%u: this item keeps no file, so that memory is no longer "
               "saved%s", mem, mem == RETRO_MEMORY_SAVE_RAM
               ? "; 0 is RETRO_MEMORY_SAVE_RAM" : "");
   }
   free(names);
}

/* Whether folder item @f holds legacy file @name or its write temp:
 * then @buf, of three PATH_MAX_LENGTH parts, names it. */
static bool save_items_holds_legacy(const save_items_dirs_t *dirs,
      const save_item_t *f, const char *name, char *buf)
{
   static const char *const ends[] = { "", ".tmp", NULL };
   return save_items_holds_ends(dirs, f, buf,
         strlcpy(buf, name, PATH_MAX_LENGTH), ends, buf + PATH_MAX_LENGTH);
}

/* Whether item @f has @base plus a slot and one of @ends, as
 * save_items_has_file() says: each of @forms, then the numbers @from
 * to 999, where the slot hotkeys wrap. Then @buf, of three
 * PATH_MAX_LENGTH parts, names it. */
static bool save_items_holds_slot(const save_items_dirs_t *dirs,
      const save_item_t *f, const char *base, const char *const *forms,
      unsigned from, const char *const *ends, char *buf)
{
   unsigned k;
   size_t len;
   strlcpy(buf, base, PATH_MAX_LENGTH);
   save_items_tidy_path(buf);
   len = strlen(buf);
   if (     len + 16 >= PATH_MAX_LENGTH
         || !(f->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            ? save_items_inside(buf, f->path)
            : save_items_path_starts(f->path, buf)))
      return false;
   for (; *forms; forms++)
      if (save_items_holds_ends(dirs, f, buf,
            len + strlcpy(buf + len, *forms, PATH_MAX_LENGTH - len), ends,
            buf + PATH_MAX_LENGTH))
         return true;
   for (k = from; k <= 999; k++)
      if (save_items_holds_ends(dirs, f, buf,
            len + (size_t)snprintf(buf + len, PATH_MAX_LENGTH - len, "%u",
               k), ends, buf + PATH_MAX_LENGTH))
         return true;
   return false;
}

/* Whether item @f is, or its folder holds, a file the frontend writes
 * or reads for this content beside its .srm and .rtc: then @buf, as
 * for save_items_holds_slot(), names it, and the result says what for. */
static const char *save_items_holds_own(const save_items_dirs_t *dirs,
      const save_item_t *f, const struct save_items_paths *paths, char *buf)
{
   static const char *const state_forms[] = { "", ".auto", NULL };
   static const char *const state_ends[]  = { "", FILE_PATH_PNG_EXTENSION,
      ".tmp", NULL };
   static const char *const entry_ends[]  = { ".entry", NULL };
   static const char *const bare[]        = { "", NULL };
   static const char *const none[]        = { NULL };
   static const char *const disk_ends[]   = { "", ".tmp", NULL };
   if (!string_is_empty(paths->savestate))
   {
      if (save_items_holds_slot(dirs, f, paths->savestate, state_forms, 1,
            state_ends, buf))
         return "writes for savestates";
      if (save_items_holds_slot(dirs, f, paths->savestate, none, 0,
            entry_ends, buf))
         return "loads as an entry state";
   }
   if (     !string_is_empty(paths->replay)
         && save_items_holds_slot(dirs, f, paths->replay, bare, 0, bare,
            buf))
      return "writes for replays";
   if (     !string_is_empty(paths->disk_index)
         && save_items_holds_slot(dirs, f, paths->disk_index, bare, 1000,
            disk_ends, buf))
      return "writes for the disk index";
   return NULL;
}

/* Leaves out an item at a file the frontend writes itself, or a folder
 * holding one, as that writer is not an item: this content's
 * savestates, thumbnails, entry states, replays and disk index, the
 * write temps of these and, for a folder, the live .srm and .rtc
 * (save_items_check_legacy() checks a file's). */
static void save_items_check_frontend_files(save_items_check_t *c,
      save_items_set_t *set, const struct save_items_paths *paths)
{
   unsigned i, t;
   char *names = save_items_legacy_names(paths);
   char *buf   = (char*)malloc(3 * PATH_MAX_LENGTH);
   for (i = 0; buf && i < set->num_items; i++)
   {
      const char *what;
      save_item_t *it = &set->items[i];
      bool folder     = it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER;
      if (     it->left_out || !it->path
            || (   !folder && !save_items_frontend_owned(it)
                && it->item.storage != RETRO_SAVE_STORAGE_CORE_FILE))
         continue;
      for (t = 0; folder && names && t < 2; t++)
      {
         unsigned mem = t ? RETRO_MEMORY_RTC : RETRO_MEMORY_SAVE_RAM;
         if (     save_items_memory_retired(set, mem)
               || !save_items_holds_legacy(&c->st->dirs, it,
                  names + t * PATH_MAX_LENGTH, buf))
            continue;
         if (!paths->legacy_live[mem])
            it->legacy_unreported |= 1 << mem;
         else
         {
            save_items_leave_legacy(c, set, i, mem, buf);
            break;
         }
      }
      if (     it->left_out
            || !(what = save_items_holds_own(&c->st->dirs, it, paths, buf)))
         continue;
      if (folder)
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT,
               "SET_SAVE_INTERFACE, \"Ownership\"",
               "\"%s\": the folder holds \"%s\", which the frontend %s, "
               "and a file has one writer; exclude it", it->item.path, buf,
               what);
      else
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT,
               "SET_SAVE_INTERFACE, \"Ownership\"",
               "\"%s\": \"%s\" is a file the frontend %s, and a file has "
               "one writer", it->item.path, buf, what);
      it->left_out = true;
   }
   free(names);
   free(buf);
}

/* What item @a is to item @b of another console, as save_items_meets()
 * says, or when the frontend's write temps of either are the other's
 * file. @buf holds four PATH_MAX_LENGTH parts. */
static const char *save_items_takes(const save_items_dirs_t *da,
      const save_item_t *a, const save_items_dirs_t *db,
      const save_item_t *b, char *buf)
{
   const char *temps[3];
   char *temp      = buf + 3 * PATH_MAX_LENGTH;
   const char *why = save_items_meets(da, a, db, b, buf);
   if (why)
      return why;
   temps[0] = ".tmp";
   temps[1] = autosave_tmp_suffix(a->path);
   temps[2] = NULL;
   if (     save_items_frontend_owned(a)
         && save_items_holds_ends(db, b, temp,
            strlcpy(temp, a->path, PATH_MAX_LENGTH), temps, buf))
      return "its write temp is a file of";
   temps[1] = autosave_tmp_suffix(b->path);
   if (     save_items_frontend_owned(b)
         && save_items_holds_ends(da, a, temp,
            strlcpy(temp, b->path, PATH_MAX_LENGTH), temps, buf))
      return "it takes the write temp of";
   return NULL;
}

/* Leaves out item @i, @why naming @b of console @owner. */
static void save_items_leave_other(save_items_check_t *c,
      save_items_set_t *set, unsigned i, unsigned owner,
      const save_item_t *b, unsigned field, const char *name,
      const char *why)
{
   save_item_t *a = &set->items[i];
   a->shared      = field == RETRO_SAVE_FIELD_PATH
         && !save_items_frontend_writes(a->item.storage);
   save_items_find(c, i, &a->item, field, RETRO_SAVE_VERDICT_LEFT_OUT,
         "SET_SAVE_INTERFACE, \"Ownership\"",
         "\"%s\": %s \"%s\" of Player %u, and a file has one writer%s",
         name, why, save_items_id(&b->item), owner + 1, a->shared
         ? "; the core may still write it" : "");
   a->left_out    = true;
}

/* Whether an item of @cur has a file of @b, as save_items_takes()
 * says. */
static bool save_items_had(const save_items_dirs_t *dirs,
      const save_items_set_t *cur, const save_items_dirs_t *db,
      const save_item_t *b, char *buf, bool real)
{
   unsigned i;
   save_item_t as;
   for (i = 0; cur && i < cur->num_items; i++)
      if (     save_items_written(&cur->items[i])
            && save_items_takes(dirs, save_items_as(&as, &cur->items[i],
                  real), db, b, buf))
         return true;
   return false;
}

/* Leaves out an item that may write a file another primary console has,
 * its .srm and .rtc included, or that lists the file of another's item
 * among its earlier names. Whoever had a file first keeps it: another's
 * items gave way to those of @cur when they were registered, and its
 * .srm and .rtc do here. Paths are compared as given, then, in a session,
 * as the disk has them; every item's own before the earlier names, as a
 * core still writes the first. */
static void save_items_check_consoles(save_items_check_t *c,
      save_items_set_t *set, const save_items_set_t *cur,
      const struct save_items_paths *paths)
{
   unsigned i, j, k, n, pass;
   save_item_t legacy[2];
   save_item_t as, bs;
   char *buf  = (char*)malloc(4 * PATH_MAX_LENGTH);
   char *name = buf ? buf + 2 * PATH_MAX_LENGTH : NULL;
   const char *session = paths->session
      ? c->st->dirs.savefile_dir : NULL;
   memset(legacy, 0, sizeof(legacy));
   legacy[RETRO_MEMORY_SAVE_RAM].item.id = "RETRO_MEMORY_SAVE_RAM";
   legacy[RETRO_MEMORY_RTC].item.id      = "RETRO_MEMORY_RTC";
   legacy[0].item.storage = RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
   legacy[1].item.storage = RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
   for (pass = 0; buf && pass < 4; pass++)
   {
      bool real                   = (pass & 1) != 0;
      bool earlier                = pass > 1;
      const save_items_dirs_t *da = real ? &c->st->real_dirs : &c->st->dirs;
      if (real && !paths->resolve)
         continue;
      for (j = 0; j < SAVE_ITEMS_MAX_CONSOLES; j++)
      {
         const save_items_state_t *st = &save_items_st[j];
         const save_items_dirs_t *db  = real ? &st->real_dirs : &st->dirs;
         const save_items_set_t *held = st->current;
         unsigned num                 = held ? held->num_items : 0;
         char *names                  = st->in_use && !earlier
            ? c->st->others[j][real ? 1 : 0] : NULL;
         if (     j == set->console
               || st->instance == RETRO_SAVE_INSTANCE_READ_ONLY)
            continue;
         for (k = 0; k < 2; k++)
         {
            legacy[k].path = names ? names + k * PATH_MAX_LENGTH : NULL;
            if (     names
                  && (   save_items_legacy_retired(j, k)
                      || save_items_had(da, cur, db, &legacy[k], buf, real)))
               legacy[k].path = NULL;
         }
         for (i = 0; i < set->num_items; i++)
         {
            const char *why;
            const save_item_t *b;
            const save_item_t *a = &set->items[i];
            const save_item_t *f = save_items_as(&as, a, real);
            for (k = 0; !earlier && k < num && save_items_written(a); k++)
            {
               b = &held->items[k];
               if (     save_items_written(b)
                     && (why = save_items_takes(da, f, db,
                           save_items_as(&bs, b, real), buf)))
                  save_items_leave_other(c, set, i, j, b,
                        RETRO_SAVE_FIELD_PATH, a->path, why);
            }
            for (k = 0; k < 2 && save_items_written(a); k++)
               if (     legacy[k].path
                     && (why = save_items_takes(da, f, db, &legacy[k], buf)))
                  save_items_leave_other(c, set, i, j, &legacy[k],
                        RETRO_SAVE_FIELD_PATH, a->path, why);
            for (n = 0; earlier && save_items_written(a) && a->legacy
                  && a->legacy[n] && !save_items_held(set, i, cur, session);
                  n++)
            {
               save_items_put(name, a->legacy[n], paths, real);
               for (k = 0; k < num && !a->left_out; k++)
               {
                  b = &held->items[k];
                  if (     save_items_written(b)
                        && save_items_has_file(db,
                           save_items_as(&bs, b, real), name, buf))
                     save_items_leave_other(c, set, i, j, b,
                           RETRO_SAVE_FIELD_LEGACY_PATHS, a->legacy[n],
                           "an earlier name is a file of");
               }
            }
         }
      }
   }
   free(buf);
}

/* An item left out after it was counted on gives back the memory it
 * retired: kept items at that memory's file, or folders holding it, are
 * checked again until no more is left out. */
static void save_items_check_given_back(save_items_check_t *c,
      save_items_set_t *set, const struct save_items_paths *paths)
{
   unsigned i, t;
   bool again  = true;
   char *names = save_items_legacy_names(paths);
   char *buf   = (char*)malloc(3 * PATH_MAX_LENGTH);
   while (names && buf && again)
   {
      again = false;
      for (i = 0; i < set->num_items; i++)
      {
         save_item_t *it = &set->items[i];
         for (t = 0; t < 2 && !it->left_out && it->path; t++)
         {
            unsigned mem     = t ? RETRO_MEMORY_RTC : RETRO_MEMORY_SAVE_RAM;
            const char *name = names + t * PATH_MAX_LENGTH;
            if (save_items_memory_retired(set, mem))
               continue;
            if (     it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
                  && save_items_holds_legacy(&c->st->dirs, it, name, buf))
               name = buf;
            else if (!save_items_path_equal(it->path, name))
               continue;
            if (!paths->legacy_live[mem])
               it->legacy_unreported |= 1 << mem;
            else
            {
               save_items_leave_legacy(c, set, i, mem, name);
               again = true;
            }
         }
      }
   }
   free(names);
   free(buf);
}

/* A frontend-owned item that resolved to no file: left out when its
 * name is too long; otherwise its directory or content is not known,
 * the user's setup rather than the core's mistake, so only logged. */
static void save_items_check_unnamed(save_items_check_t *c,
      save_items_set_t *set, const struct save_items_paths *paths)
{
   unsigned i;
   char *buf = NULL;
   for (i = 0; i < set->num_items; i++)
   {
      size_t len;
      save_item_t *it = &set->items[i];
      if (     it->left_out || it->path
            || (   it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
                && it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BLOB))
         continue;
      if (!buf && !(buf = (char*)malloc(2 * PATH_MAX_LENGTH)))
         return;
      if ((len = save_items_name(buf, &it->item, paths)) >= PATH_MAX_LENGTH)
      {
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
               "\"%s\": the file name it gives is %lu characters, over "
               "the frontend's limit of %u", it->item.path
               ? it->item.path : "", (unsigned long)len,
               (unsigned)PATH_MAX_LENGTH - 1);
         it->left_out = true;
         continue;
      }
      snprintf(buf, PATH_MAX_LENGTH, "%s: save item %u \"%s\" has no "
            "file: its directory or content is not known. It is not "
            "saved.", string_is_empty(c->core) ? "Core" : c->core, i,
            save_items_id(&it->item));
      if (!save_items_seen(&c->st->logged, &c->st->num_logged, buf))
         RARCH_WARN("[SRAM] %s\n", buf);
   }
   free(buf);
}

/* A ".." at @*out takes back the component before it. At the root, or
 * after a drive, it names that and is dropped. After "." or "..", or at
 * the start of a relative path, it stays: false. */
static bool save_items_tidy_up(const char *s, const char *root, char **out)
{
   char *end, *p;
   if (*out == root)
      return root > s;
   end = *out - 1;
   p   = end;
   while (p > root && !PATH_CHAR_IS_SLASH(p[-1]))
      p--;
   if (     p == end
         || (p[0] == '.' && (p + 1 == end || (p[1] == '.' && p + 2 == end))))
      return false;
   if (p != s || end[-1] != ':')
      *out = p;
   return true;
}

/* Drops "." components and doubled separators past a leading "//" or
 * a "scheme://", ".." with the component before it, and a trailing
 * separator, so one file has one spelling. */
static void save_items_tidy_path(char *s)
{
   char *in        = s;
   char *out       = s;
   char *root;
   size_t kept     = 1;
   bool named      = *s != '\0';
   const char *url = strstr(s, "://");
   /* The first component's, and not a drive's "C://" */
   if (     url && url - s > 1
         && strcspn(s, "/\\") == (size_t)(url - s) + 1)
   {
      kept = (size_t)(url - s) + STRLEN_CONST("://");
      in   = out = s + kept;
   }
   else if (*in == '/' || *in == '\\')
   {
      *out++ = *in++;
      if (*in == '/' || *in == '\\')
         *out++ = *in++;
   }
   root = out;
   while (*in)
   {
      bool sep = out > s && (out[-1] == '/' || out[-1] == '\\');
      if (sep && (*in == '/' || *in == '\\'))
         in++;
      else if (sep && in[0] == '.' && (in[1] == '/' || in[1] == '\\'))
         in += 2;
      else if (sep && in[0] == '.' && !in[1])
         in++;
      else if (   in[0] == '.' && in[1] == '.'
               && (!in[2] || PATH_CHAR_IS_SLASH(in[2]))
               && (out == root || PATH_CHAR_IS_SLASH(out[-1]))
               && save_items_tidy_up(s, root, &out))
      {
         in += 2;
         while (*in == '/' || *in == '\\')
            in++;
      }
      else
         *out++ = *in++;
   }
   if (out > s + kept && (out[-1] == '/' || out[-1] == '\\'))
      out--;
   /* "x/.." names the directory it is in. */
   if (out == s && named)
      *out++ = '.';
   *out = '\0';
}

static void save_items_resolve_set(save_items_set_t *set,
      const struct save_items_paths *paths)
{
   unsigned i;
   char *buf = (char*)malloc(2 * PATH_MAX_LENGTH);
   if (!buf)
      RARCH_ERR("[SRAM] No memory to name save items.\n");
   for (i = 0; i < set->num_items; i++)
   {
      size_t len;
      char *tidy      = buf ? buf + PATH_MAX_LENGTH : NULL;
      save_item_t *it = &set->items[i];
      free(it->path);
      it->path        = NULL;
      if (it->left_out)
         continue;
      /* A cut name is another file. */
      if (     buf
            && (len = save_items_name(buf, &it->item, paths)) > 0
            && len < PATH_MAX_LENGTH)
      {
         strlcpy(tidy, buf, PATH_MAX_LENGTH);
         save_items_tidy_path(tidy);
         if (!(it->path = strdup(tidy)))
            RARCH_ERR("[SRAM] No memory for the path of \"%s\".\n",
                  it->item.id);
      }
      /* The frontend writes at the tidied name, a core at its own */
      save_items_keep_real(&it->real,
            !it->path || save_items_frontend_owned(it) ? it->path : buf,
            paths, tidy);
      save_items_strv_free((const char *const *)it->legacy);
      it->legacy      = buf
         ? save_items_resolve_legacy(&it->item, paths, buf) : NULL;
   }
   free(buf);
}

/* Names *@path, the player's file, in session folder @dir unless it is
 * there, by the CRC of its folder, so files of one name don't meet. False
 * without memory or room for the name. @buf holds PATH_MAX_LENGTH. */
static bool save_items_session_name(char **path, const char *dir, char *buf)
{
   int len;
   uint32_t crc;
   char *name = NULL;
   if (save_items_inside(*path, dir))
      return true;
   /* The app's folder or the home may be elsewhere next time */
   fill_pathname_abbreviate_special(buf, *path, PATH_MAX_LENGTH);
#ifdef _WIN32
   for (name = buf; *name; name++)
      *name = PATH_CHAR_IS_SLASH(*name)
         ? '/' : (char)tolower((unsigned char)*name);
#endif
   crc = encoding_crc32(0, (const uint8_t*)buf,
         (size_t)(path_basename_nocompression(buf) - buf));
   len = snprintf(buf, PATH_MAX_LENGTH, "%s" SAVE_ITEMS_SESSION_DIR "%08x%s%s",
         dir, (unsigned)crc, PATH_DEFAULT_SLASH(),
         path_basename_nocompression(*path));
   if (len < 0 || len >= PATH_MAX_LENGTH || !(name = strdup(buf)))
      return false;
   free(*path);
   *path = name;
   return true;
}

/* The frontend's items and their earlier names go to session folder
 * @dir, once the player's own names are checked. */
static void save_items_enter_session(save_items_check_t *c,
      save_items_set_t *set, const char *dir)
{
   unsigned i;
   char *buf = (char*)malloc(PATH_MAX_LENGTH);
   for (i = 0; i < set->num_items; i++)
   {
      char **s, **to;
      save_item_t *it = &set->items[i];
      if (it->left_out || !it->path || !save_items_frontend_owned(it))
         continue;
      it->left_out    = !buf || !dir
         || !save_items_session_name(&it->path, dir, buf);
      /* No session wrote one there is no room for */
      for (s = to = it->legacy; s && *s; s++)
         if (!it->left_out && save_items_session_name(s, dir, buf))
            *to++     = *s;
         else
            free(*s);
      if (to)
         *to          = NULL;
      if (it->left_out)
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL, "\"%s\": the netplay "
               "session's folder has no room for its name", it->path);
   }
   free(buf);
}

static size_t save_items_get_path_inst(unsigned console, unsigned item,
      char *buf, size_t len)
{
   const save_items_set_t *set = save_items_st[console].current;
   const char *path;
   if (!set || item >= set->num_items || !(path = set->items[item].path))
      return 0;
   if (!buf || !len)
      return strlen(path);
   return strlcpy(buf, path, len);
}

static void save_items_notify_inst(unsigned console, unsigned event,
      unsigned item)
{
   (void)console;
   (void)event;
   (void)item;
}

static unsigned save_items_get_issues_inst(unsigned console,
      const struct retro_save_issue **issues)
{
   if (issues)
      *issues = save_items_st[console].issues;
   return save_items_st[console].num_issues;
}

/* The secondary instance's findings are not listed. */
static unsigned RETRO_CALLCONV save_items_get_no_issues(
      const struct retro_save_issue **issues)
{
   if (issues)
      *issues = NULL;
   return 0;
}

/* The callbacks carry no context, so each console has its own. */
#define SAVE_ITEMS_CONSOLE_CALLBACKS(k) \
static size_t RETRO_CALLCONV save_items_get_path_console##k(unsigned item, \
      char *buf, size_t len) \
{ \
   return save_items_get_path_inst(k, item, buf, len); \
} \
static void RETRO_CALLCONV save_items_notify_console##k(unsigned event, \
      unsigned item) \
{ \
   save_items_notify_inst(k, event, item); \
} \
static unsigned RETRO_CALLCONV save_items_get_issues_console##k( \
      const struct retro_save_issue **issues) \
{ \
   return save_items_get_issues_inst(k, issues); \
}
#if SAVE_ITEMS_MAX_CONSOLES > 1
#define SAVE_ITEMS_FOR_CONSOLES(m) m(0) m(1) m(2) m(3)
#define SAVE_ITEMS_CONSOLE_FNS(fn) \
   { fn##_console0, fn##_console1, fn##_console2, fn##_console3 }
#else
#define SAVE_ITEMS_FOR_CONSOLES(m) m(0)
#define SAVE_ITEMS_CONSOLE_FNS(fn) { fn##_console0 }
#endif
SAVE_ITEMS_FOR_CONSOLES(SAVE_ITEMS_CONSOLE_CALLBACKS)

bool save_items_get_frontend_interface(unsigned console,
      struct retro_save_frontend_interface *fi, unsigned instance,
      unsigned compression)
{
   static const retro_save_get_path_t get_path[SAVE_ITEMS_MAX_CONSOLES] =
      SAVE_ITEMS_CONSOLE_FNS(save_items_get_path);
   static const retro_save_notify_t notify[SAVE_ITEMS_MAX_CONSOLES] =
      SAVE_ITEMS_CONSOLE_FNS(save_items_notify);
   static const retro_save_get_issues_t get_issues[SAVE_ITEMS_MAX_CONSOLES] =
      SAVE_ITEMS_CONSOLE_FNS(save_items_get_issues);
   save_items_state_t *st = &save_items_st[console];
   if (!fi)
      return true;
   if (!fi->interface_version)
      return false;
   if (fi->interface_version > SAVE_ITEMS_INTERFACE_VERSION)
      fi->interface_version = SAVE_ITEMS_INTERFACE_VERSION;
   fi->storage_kinds    &= SAVE_ITEMS_STORAGE_KINDS;
   fi->item_flags       &= SAVE_ITEMS_ITEM_FLAGS;
   fi->features         &= SAVE_ITEMS_FEATURES;
   /* Nothing is kept of a call from retro_deinit() */
   if (instance != RETRO_SAVE_INSTANCE_SECONDARY && st->in_use)
   {
      if (!st->instance_set)
         st->instance  = instance;
      st->instance_set = true;
      st->features     = fi->features;
      st->compression  = compression;
      st->asked        = true;
      instance         = st->instance;
   }
   fi->instance          = instance;
   fi->get_path          = get_path[console];
   fi->notify            = notify[console];
   fi->get_issues        = instance == RETRO_SAVE_INSTANCE_SECONDARY
      ? save_items_get_no_issues : get_issues[console];
   fi->compression       = compression;
   return true;
}

static size_t save_items_buffer_size(const struct retro_save_item *item)
{
   unsigned k;
   size_t len = 0;
   for (k = 0; k < item->num_segments; k++)
      len += item->segments[k].size;
   return len;
}

/* Whether two items keep one file the same way: the same storage, the
 * same format when both are tagged and, for a buffer, the same size.
 * Blobs have no size here: blob_load() refuses what it cannot read. */
static bool save_items_same_type(const struct retro_save_item *a,
      const struct retro_save_item *b)
{
   if (a->storage != b->storage)
      return false;
   if (a->format && b->format && !string_is_equal(a->format, b->format))
      return false;
   return   a->storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || save_items_buffer_size(a) == save_items_buffer_size(b);
}

/* A new id at the file of a replaced item whose id is gone, kept the
 * same way, is that save under another name (a Transfer Pak cart
 * moving port): linked as a kept id is, so its record carries over. */
static void save_items_match_moves(save_items_set_t *set,
      save_items_set_t *cur)
{
   unsigned i, j;
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *it = &set->items[i];
      if (it->prev != SAVE_ITEMS_NONE || !save_items_frontend_owned(it))
         continue;
      for (j = 0; j < cur->num_items; j++)
         if (     cur->items[j].next == SAVE_ITEMS_NONE
               && save_items_frontend_owned(&cur->items[j])
               && string_is_equal(cur->items[j].path, it->path)
               && save_items_same_type(&cur->items[j].item, &it->item))
         {
            it->prev                = j;
            cur->items[j].next      = i;
            it->tail                = cur->items[j].tail;
            it->tail_size           = cur->items[j].tail_size;
            cur->items[j].tail      = NULL;
            cur->items[j].tail_size = 0;
            break;
         }
   }
}

/* Neither format tag is the other with "+<memory>" parts appended. */
static bool save_items_tags_unrelated(const char *a, const char *b)
{
   size_t len;
   if (!a || !b)
      return false;
   if (strlen(a) > strlen(b))
   {
      const char *t = a;
      a             = b;
      b             = t;
   }
   len = strlen(a);
   return strncmp(a, b, len) || (b[len] && b[len] != '+');
}

void save_items_held_free(save_items_held_t *held)
{
   free(held->id);
   free(held->format);
   free(held->cut_format);
   memset(held, 0, sizeof(*held));
}

static size_t save_items_held_size(const save_item_t *it)
{
   return it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
      ? save_items_buffer_size(&it->item) : 0;
}

void save_items_held_set(save_items_held_t *held, const save_item_t *it)
{
   save_items_held_free(held);
   held->id      = it->item.id ? strdup(it->item.id) : NULL;
   held->format  = it->item.format ? strdup(it->item.format) : NULL;
   held->size    = save_items_held_size(it);
   held->storage = it->item.storage;
   held->known   = true;
}

bool save_items_held_other(const save_items_held_t *held,
      const save_item_t *it)
{
   const char *f = it->item.format;
   size_t size   = save_items_held_size(it);
   bool tagged   = held->format && f;
   if (!held->known)
      return false;
   if (held->storage != it->item.storage)
      return true;
   if (tagged && save_items_tags_unrelated(held->format, f))
      return true;
   /* Another id keeps the file the same way or is another type */
   if (!held->id || !it->item.id || strcmp(held->id, it->item.id))
      return (tagged && strcmp(held->format, f)) || held->size != size;
   /* A tag names exactly one layout */
   return tagged
      && (     (!strcmp(held->format, f) && held->size != size)
            || (     held->cut_format && !strcmp(held->cut_format, f)
                  && held->cut_size != size));
}

void save_items_held_cut(save_items_held_t *held, const save_item_t *it)
{
   const char *f = it->item.format;
   size_t size   = save_items_held_size(it);
   if (     !f || !held->format
         || it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || held->storage    != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || strlen(f) >= strlen(held->format)
         || save_items_tags_unrelated(held->format, f)
         || (held->cut_format && held->cut_size <= size))
      return;
   free(held->cut_format);
   held->cut_format = strdup(f);
   held->cut_size   = held->cut_format ? size : 0;
}

size_t save_items_held_kept(const save_items_held_t *held,
      const save_item_t *it)
{
   const char *f = it->item.format;
   size_t len;
   if (     !held->cut_format || !f
         || it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || !save_items_held_other(held, it))
      return 0;
   len = strlen(held->cut_format);
   if (strncmp(f, held->cut_format, len) || f[len] != '+')
      return 0;
   return held->cut_size;
}

void save_items_held_follow(save_items_held_t *held, const save_item_t *it)
{
   const char *f = it->item.format;
   char *id;
   if (!held->known)
   {
      save_items_held_set(held, it);
      return;
   }
   id = it->item.id ? strdup(it->item.id) : NULL;
   free(held->id);
   held->id = id;
   /* The file keeps a cut's bytes, and so its longer tag */
   if (     f && held->format && strlen(f) < strlen(held->format)
         && it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         && !(it->item.flags & RETRO_SAVE_FLAG_EXACT_SIZE))
   {
      save_items_held_cut(held, it);
      return;
   }
   if (f)
   {
      free(held->format);
      held->format = strdup(f);
      held->size   = save_items_held_size(it);
      /* An EXACT_SIZE cut gave those bytes up */
      if (     held->cut_format && strlen(held->cut_format) > strlen(f)
            && held->size < held->cut_size)
      {
         free(held->cut_format);
         held->cut_format = NULL;
         held->cut_size   = 0;
      }
   }
   else if (!held->format)
      held->size = save_items_held_size(it);
}

/* Finds each frontend-owned item of @set whose own kept id changed its
 * format at its file other than by appending or cutting. */
static void save_items_find_format_changes(save_items_check_t *c,
      const save_items_set_t *set, const save_items_set_t *cur)
{
   unsigned i;
   for (i = 0; i < set->num_items; i++)
   {
      const save_item_t *it = &set->items[i];
      if (     save_items_frontend_owned(it)
            && it->prev != SAVE_ITEMS_NONE
            && string_is_equal(cur->items[it->prev].path, it->path)
            && save_items_tags_unrelated(cur->items[it->prev].item.format,
                  it->item.format))
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_FORMAT,
               RETRO_SAVE_VERDICT_IGNORED,
               "SET_SAVE_INTERFACE, \"Layout changes\"",
               "\"%s\": it was \"%s\" at this file, and a layout changes "
               "only by a trailing \"+<memory>\"; a copy of the file is "
               "kept", it->item.format, cur->items[it->prev].item.format);
   }
}

static void save_items_retire(save_items_state_t *st, unsigned memory_type)
{
   unsigned i;
   unsigned *list;
   if (memory_type == RETRO_SAVE_NO_LEGACY_MEMORY)
      return;
   for (i = 0; i < st->num_retired; i++)
      if (st->retired[i] == memory_type)
         return;
   if (!(list = (unsigned*)realloc(st->retired,
               (st->num_retired + 1) * sizeof(*list))))
   {
      RARCH_ERR("[SRAM] No memory to keep a save memory retired.\n");
      return;
   }
   list[st->num_retired++] = memory_type;
   st->retired             = list;
}

/* A refusal ends the current set as a replacement would: it becomes
 * previous, read during this call only, and every legacy memory goes
 * back to the frontend's own saving. Frees @set. */
static bool save_items_refuse(save_items_state_t *st, save_items_set_t *set)
{
   save_items_set_t *cur = st->current;
   save_items_set_free(set);
   free(st->retired);
   st->retired     = NULL;
   st->num_retired = 0;
   save_items_set_free(st->previous);
   st->previous = cur;
   st->current  = NULL;
   st->refused  = true;
   st->dropped  = cur != NULL;
   save_items_publish();
   return false;
}

/* A re-registration that cuts a buffer keeps the cut bytes in front of
 * its tail. @old's segments stand only during this SET call. False
 * when there is no memory for them. */
static bool save_items_keep_cut(save_item_t *it, const save_item_t *old)
{
   unsigned k;
   unsigned char *tail;
   size_t off = 0;
   size_t own = save_items_buffer_size(&it->item);
   size_t had = save_items_buffer_size(&old->item);

   if (     it->item.storage  != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || old->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER
         || had <= own)
      return true;
   if (!(tail = (unsigned char*)malloc(had - own + it->tail_size)))
   {
      RARCH_ERR("[SRAM] No memory to keep what \"%s\" was cut by.\n",
            it->item.id);
      return false;
   }
   for (k = 0; k < old->item.num_segments; k++)
   {
      size_t end = off + old->item.segments[k].size;
      if (end > own)
      {
         size_t from = off > own ? off : own;
         memcpy(tail + (from - own),
               (const unsigned char*)old->item.segments[k].data
               + (from - off), end - from);
      }
      off = end;
   }
   if (it->tail_size)
      memcpy(tail + (had - own), it->tail, it->tail_size);
   free(it->tail);
   it->tail       = tail;
   it->tail_size += had - own;
   return true;
}

static const char *save_items_storage_name(unsigned storage)
{
   static const char *const names[] = {
      "core file", "core folder", "buffer", "blob", "in content",
      "external", "not persisted"
   };
   return storage <= RETRO_SAVE_STORAGE_NOT_PERSISTED
      ? names[storage] : "unknown storage";
}

/* What registered, for a new item or one whose storage, file or size
 * changed. */
static void save_items_summary(const char *core, const save_items_set_t *set,
      const save_items_set_t *cur)
{
   unsigned i;
   save_items_state_t *st = &save_items_st[set->console];
   bool unload_writes     = false;
   if (string_is_empty(core))
      core = "Core";
   for (i = 0; i < set->num_items; i++)
   {
      char size[64];
      char memory[32];
      char names[32];
      unsigned n                    = 0;
      const save_item_t *it         = &set->items[i];
      const struct retro_save_item *item = &it->item;
      const save_item_t *was        = (cur && it->prev != SAVE_ITEMS_NONE)
         ? &cur->items[it->prev] : NULL;
      if (it->left_out)
         continue;
      if (     (item->flags & RETRO_SAVE_FLAG_UNLOAD_WRITES)
            && save_items_frontend_owned(it))
         unload_writes = true;
      if (     was
            && was->item.storage == item->storage
            && string_is_equal(was->path, it->path)
            && save_items_buffer_size(&was->item)
               == save_items_buffer_size(item))
         continue;
      size[0] = memory[0] = names[0] = '\0';
      if (item->storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
         snprintf(size, sizeof(size), ", %lu bytes in %u segment%s",
               (unsigned long)save_items_buffer_size(item),
               item->num_segments, item->num_segments == 1 ? "" : "s");
      else if (item->storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
      {
         if (item->max_size)
            snprintf(size, sizeof(size), ", up to %lu bytes",
                  (unsigned long)item->max_size);
         else
            strlcpy(size, ", size unknown", sizeof(size));
      }
      if (item->legacy_memory == RETRO_MEMORY_SAVE_RAM)
         strlcpy(memory, ", replaces SAVE_RAM", sizeof(memory));
      else if (item->legacy_memory == RETRO_MEMORY_RTC)
         strlcpy(memory, ", replaces RTC", sizeof(memory));
      else if (item->legacy_memory != RETRO_SAVE_NO_LEGACY_MEMORY)
         snprintf(memory, sizeof(memory), ", replaces memory %u",
               item->legacy_memory);
      while (it->legacy && it->legacy[n])
         n++;
      if (n)
         snprintf(names, sizeof(names), ", earlier names %u", n);
      RARCH_LOG("[SRAM] %s: save item %u \"%s\" (\"%s\"): %s%s, %s%s%s%s%s."
            "\n", core, i, item->id,
            item->label ? item->label : "", save_items_storage_name(
               item->storage), size, it->path ? "file \"" : "no file",
            it->path ? it->path : "", it->path ? "\"" : "", memory, names);
   }
   if (unload_writes)
   {
      char line[512];
      snprintf(line, sizeof(line), "%s: items flagged UNLOAD_WRITES are "
            "read after retro_unload_game returns, so a core keeps them "
            "until retro_deinit. See libretro.h, SET_SAVE_INTERFACE, "
            "\"Ordering at unload\".", core);
      if (!save_items_seen(&st->logged, &st->num_logged, line))
         RARCH_LOG("[SRAM] %s\n", line);
   }
}

/* @dir, or the directory of file @in when @dir is empty, into @s of
 * PATH_MAX_LENGTH; NULL when neither is known. */
static char *save_items_dir(char *s, const char *dir, const char *in)
{
   if (!s)
      return NULL;
   if (!string_is_empty(dir))
      strlcpy(s, dir, PATH_MAX_LENGTH);
   else if (!string_is_empty(in))
      fill_pathname_basedir(s, in, PATH_MAX_LENGTH);
   else
      return NULL;
   return *s ? s : NULL;
}

/* @dir, as save_items_dir() takes it, tidied into @s and as the disk has
 * it into @real. @buf holds two PATH_MAX_LENGTH parts. */
static void save_items_keep_dir(char **s, char **real, const char *dir,
      const char *in, const struct save_items_paths *paths, char *buf)
{
   dir = save_items_dir(buf, dir, in);
   save_items_keep_real(real, dir, paths,
         buf ? buf + PATH_MAX_LENGTH : NULL);
   free(*s);
   *s  = NULL;
   if (dir)
   {
      save_items_tidy_path(buf);
      *s = strdup(buf);
   }
}

/* Keeps the directories save_items_kept_folder() tests, as
 * save_backups.c takes its roots: the save root is the content's
 * directory when it is empty. */
static void save_items_set_dirs(save_items_dirs_t *dirs,
      save_items_dirs_t *real, const struct save_items_paths *paths)
{
   char *buf = (char*)malloc(2 * PATH_MAX_LENGTH);
   save_items_keep_dir(&dirs->save_dir, &real->save_dir, paths->save_root,
         paths->content, paths, buf);
   save_items_keep_dir(&dirs->savefile_dir, &real->savefile_dir,
         paths->savefile_dir, NULL, paths, buf);
   save_items_keep_dir(&dirs->state_dir, &real->state_dir,
         paths->state_root, NULL, paths, buf);
   save_items_keep_dir(&dirs->content_dir, &real->content_dir, NULL,
         paths->content, paths, buf);
   save_items_keep_dir(&dirs->system_dir, &real->system_dir,
         paths->system_dir, NULL, paths, buf);
   free(buf);
}

/* Keeps the .srm and .rtc names @paths gives of the other consoles. */
static void save_items_set_others(save_items_state_t *st,
      const struct save_items_paths *paths)
{
   unsigned i;
   struct save_items_paths theirs = *paths;
   for (i = 0; i < SAVE_ITEMS_MAX_CONSOLES; i++)
   {
      free(st->others[i][0]);
      free(st->others[i][1]);
      theirs.savefile  = paths->savefiles[i];
      st->others[i][0] = save_items_legacy_names(&theirs);
      st->others[i][1] = save_items_real_names(st->others[i][0], &theirs);
   }
}

/* What item @it, of a primary console with registry @st, is to a console
 * with @paths that may write its file too; NULL when it may not.
 * @names are that console's save_items_legacy_names(), and @buf holds
 * four PATH_MAX_LENGTH parts. With @real, both consoles' paths, @names
 * too, are compared as the disk has them. An item counts as shared when
 * memory for these or for its own directory ran out. */
static const char *save_items_shared(const save_items_state_t *st,
      const save_item_t *it, const struct save_items_paths *paths,
      const char *names, char *buf, bool real)
{
   const char *dir;
   save_item_t as, bs;
   save_item_t mine              = *it;
   const save_items_dirs_t *dirs = real ? &st->real_dirs : &st->dirs;
   const save_item_t *own        = save_items_as(&as, it, real);
   char *at                      = buf ? buf + 3 * PATH_MAX_LENGTH : NULL;
   if (!save_items_written(it))
      return NULL;
   if (it->item.root == RETRO_SAVE_ROOT_SYSTEM_DIR)
      return "is in the system directory";
   if (it->item.root == RETRO_SAVE_ROOT_ABSOLUTE)
      return "is at an absolute path";
   if (     !buf
         || (   !names && !paths->subsystem
             && !string_is_empty(paths->savefile))
         || (real && !it->real)
         || (   it->item.root == RETRO_SAVE_ROOT_CONTENT_DIR
             && !dirs->content_dir))
      return "could not be compared, for want of memory";
   /* Every console runs one core, so the other is taken to have this item
    * too, named from its own directories. An absolute path inside the
    * owner's directory is taken as made from that directory. */
   if (     it->item.root == RETRO_SAVE_ROOT_SAVE_DIR
         || it->item.root == RETRO_SAVE_ROOT_CONTENT_DIR)
   {
      dir = it->item.root == RETRO_SAVE_ROOT_SAVE_DIR
            ? st->dirs.savefile_dir : st->dirs.content_dir;
      if (     path_is_absolute(it->item.path)
            && save_items_within(it->path, strlen(it->path), dir)
            && !(mine.item.path = save_items_rest(it->path, dir)))
         mine.item.path = "";
      if (save_items_name(buf, &mine.item, paths))
      {
         unsigned k;
         if (save_items_frontend_owned(it))
            save_items_tidy_path(buf);
         save_items_put(at, buf, paths, real);
         if (save_items_path_equal(at, own->path))
            return "is at the same path for both";
         mine.path = at;
         /* One that the frontend writes can be left out later. */
         for (k = 0; !save_items_frontend_owned(it)
               && k < st->current->num_items; k++)
            if (     save_items_written(&st->current->items[k])
                  && save_items_meets(dirs, &mine, dirs, save_items_as(&bs,
                        &st->current->items[k], real), buf))
               return "would reach its files from the other's directory";
      }
   }
   if (     it->item.storage == RETRO_SAVE_STORAGE_IN_CONTENT
         && !string_is_empty(paths->content))
   {
      save_items_put(at, paths->content, paths, real);
      if (save_items_path_equal(at, own->path))
         return "is the content file of both";
   }
   if (     names
         && (   save_items_holds_legacy(dirs, own, names, buf)
             || save_items_holds_legacy(dirs, own,
                names + PATH_MAX_LENGTH, buf)))
      return "takes the .srm or .rtc file of the other";
   if (save_items_dir(buf, paths->savefile_dir, NULL))
   {
      save_items_put(at, buf, paths, real);
      if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            ? save_items_folder_reaches(own, at, buf)
            : it->item.storage == RETRO_SAVE_STORAGE_CORE_FILE
               && save_items_inside(own->path, at))
         return "may write into the other's save directory";
   }
   if (     it->item.root == RETRO_SAVE_ROOT_CONTENT_DIR
         && !string_is_empty(paths->content))
   {
      /* As save_items_name() takes it: an archive's folder is no
       * directory. */
      strlcpy(buf, paths->content, PATH_MAX_LENGTH);
      path_basedir_wrapper(buf);
      save_items_put(at, buf, paths, real);
      /* One above the owner's has every file of the owner's inside: the
       * paths compared above decide then. */
      if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            ? save_items_folder_reaches(own, at, buf)
            : it->item.storage == RETRO_SAVE_STORAGE_CORE_FILE
               && save_items_inside(own->path, at)
               && !save_items_within(dirs->content_dir,
                  strlen(dirs->content_dir), at))
         return "may write into the other's content directory";
   }
   return NULL;
}

unsigned save_items_decide_instance(unsigned console,
      const struct save_items_paths *paths)
{
   unsigned i, j, real;
   char *names[2];
   char *buf;
   const char *why        = NULL;
   save_items_state_t *st = &save_items_st[console];
   if (st->instance_set)
      return st->instance;
   if (!st->in_use)
      return st->ended_read_only ? RETRO_SAVE_INSTANCE_READ_ONLY
         : RETRO_SAVE_INSTANCE_PRIMARY;
   names[0] = save_items_legacy_names(paths);
   names[1] = save_items_real_names(names[0], paths);
   buf      = (char*)malloc(4 * PATH_MAX_LENGTH);
   for (j = 0; !why && j < console; j++)
   {
      const save_items_set_t *set = save_items_st[j].current;
      if (!set || save_items_st[j].instance != RETRO_SAVE_INSTANCE_PRIMARY)
         continue;
      for (i = 0; !why && i < set->num_items; i++)
      {
         char who[256];
         char line[512];
         for (real = 0; !why && real < (paths->resolve ? 2u : 1u); real++)
            why = save_items_shared(&save_items_st[j], &set->items[i],
                  paths, names[real], buf, real != 0);
         if (!why)
            continue;
         /* It names a player above 1 itself */
         save_items_who(who, sizeof(who), set, i);
         snprintf(line, sizeof(line), "%s%s %s: player %u loads its saves "
               "and writes none. See libretro.h, SET_SAVE_INTERFACE, "
               "\"Instances\".", who, j ? "" : " of player 1", why,
               console + 1);
         if (!save_items_seen(&st->logged, &st->num_logged, line))
            RARCH_WARN("[SRAM] %s\n", line);
      }
   }
   free(names[0]);
   free(names[1]);
   free(buf);
   return why ? RETRO_SAVE_INSTANCE_READ_ONLY : RETRO_SAVE_INSTANCE_PRIMARY;
}

/* Leaves out an item whose file is in a folder the frontend keeps in
 * the save root, or in the save directory, whatever its root. A folder
 * at one of those two that is not the directory of its own root, as ""
 * is, is checked as one there. */
static void save_items_check_kept(save_items_check_t *c,
      save_items_set_t *set)
{
   unsigned i;
   char *buf                     = (char*)malloc(PATH_MAX_LENGTH);
   const save_items_dirs_t *dirs = &c->st->dirs;
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *it      = &set->items[i];
      const char *reserved = NULL;
      if (it->left_out || !it->path)
         continue;
      if (!(reserved = save_items_reserved_in(dirs, it->path,
               dirs->save_dir)))
         reserved = save_items_reserved_in(dirs, it->path,
               dirs->savefile_dir);
      if (reserved)
      {
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_LEFT_OUT,
               "SET_SAVE_INTERFACE, \"Frontend-owned files\"",
               "\"%s\": the save directory's \"%s\" folder is kept for "
               "the frontend's own files", it->item.path, reserved);
         it->left_out = true;
      }
      else if (buf
            && it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            && (   save_items_path_equal(it->path, dirs->save_dir)
                || save_items_path_equal(it->path, dirs->savefile_dir))
            && !save_items_names_own_root(&it->item, buf))
      {
         c->left = false;
         save_items_check_root_folder(c, i, &it->item);
         it->left_out = c->left;
      }
   }
   free(buf);
}

/* What a line about @console's core begins with: every console of a
 * session runs the same @core, so a later one's names its player. */
static const char *save_items_log_core(char *s, size_t len,
      unsigned console, const char *core)
{
   if (string_is_empty(core))
      core = "Core";
   if (!console)
      return core;
   snprintf(s, len, "%s (Player %u)", core, console + 1);
   return s;
}

bool save_items_register(unsigned console,
      const struct retro_save_interface *iface,
      const struct save_items_paths *paths)
{
   unsigned i, j;
   char name[256];
   const char *core;
   save_items_check_t c;
   save_items_set_t *set;
   save_items_state_t *st = &save_items_st[console];
   save_items_set_t *cur  = st->current;

   memset(&c, 0, sizeof(c));
   c.st             = st;
   core             = save_items_log_core(name, sizeof(name), console,
         paths->core);
   c.core           = core;
   /* A later GET may not turn a console that registered as the primary
    * into a read-only one. */
   st->instance_set = true;
   st->refused      = false;
   if (!string_is_equal(core, st->core))
   {
      free(st->core);
      st->core = strdup(core);
   }
   st->dropped = false;
   if (!save_items_check_call(&c, iface))
   {
      save_items_check_end(&c);
      return save_items_refuse(st, NULL);
   }
   if (!(set = (save_items_set_t*)calloc(1, sizeof(*set))))
   {
      RARCH_ERR("[SRAM] No memory for save items.\n");
      save_items_check_end(&c);
      return save_items_refuse(st, NULL);
   }
   set->console     = console;
   set->iface       = *iface;
   set->iface.items = NULL;
   if (iface->entries)
   {
      set->entries       = *iface->entries;
      set->iface.entries = &set->entries;
   }
   if (     iface->num_items
         && !(set->items = (save_item_t*)calloc(iface->num_items,
               sizeof(*set->items))))
   {
      RARCH_ERR("[SRAM] No memory for save items.\n");
      free(set);
      save_items_check_end(&c);
      return save_items_refuse(st, NULL);
   }
   set->num_items = iface->num_items;

   for (i = 0; i < set->num_items; i++)
   {
      struct retro_save_item src;
      save_items_read_item(&src, iface, i);
      set->items[i].prev = SAVE_ITEMS_NONE;
      set->items[i].next = SAVE_ITEMS_NONE;
      if (!save_items_copy_item(&set->items[i].item, &src))
      {
         RARCH_ERR("[SRAM] No memory for save items.\n");
         save_items_check_end(&c);
         return save_items_refuse(st, set);
      }
      save_items_check_item(&c, iface, set, i, &src, paths);
   }

   save_items_set_dirs(&st->dirs, &st->real_dirs, paths);
   save_items_set_others(st, paths);
   save_items_resolve_set(set, paths);
   save_items_check_kept(&c, set);
   save_items_check_unnamed(&c, set, paths);
   save_items_check_files(&c, set, cur, paths);
   save_items_check_legacy(&c, set, paths);
   save_items_check_frontend_files(&c, set, paths);
   if (st->instance != RETRO_SAVE_INSTANCE_READ_ONLY)
      save_items_check_consoles(&c, set, cur, paths);
   save_items_check_given_back(&c, set, paths);
   if (paths->session)
      save_items_enter_session(&c, set, st->dirs.savefile_dir);
   for (i = 0; i < set->num_items; i++)
      if (!set->items[i].left_out && set->items[i].legacy_unreported)
      {
         set->legacy_names = save_items_legacy_names(paths);
         break;
      }
   if (c.refused)
   {
      save_items_check_end(&c);
      return save_items_refuse(st, set);
   }

   /* Described only: no file, and it retires nothing. */
   for (i = 0; i < set->num_items; i++)
      if (set->items[i].left_out)
      {
         save_item_t *it = &set->items[i];
         free(it->path);
         free(it->real);
         it->path               = NULL;
         it->real               = NULL;
         save_items_strv_free((const char *const *)it->legacy);
         it->legacy             = NULL;
         it->item.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
      }

   if (cur)
      for (i = 0; i < set->num_items; i++)
         for (j = 0; j < cur->num_items; j++)
            if (string_is_equal(set->items[i].item.id,
                     cur->items[j].item.id))
            {
               /* Closed as an item that left, and what it retired
                * stays retired. */
               if (set->items[i].left_out)
               {
                  save_items_retire(st, cur->items[j].item.legacy_memory);
                  break;
               }
               set->items[i].prev = j;
               cur->items[j].next = i;
               /* Only a buffer keeps a tail: a blob leaves it in the
                * replaced item's last image. */
               if (     set->items[i].path
                     && string_is_equal(set->items[i].path,
                           cur->items[j].path)
                     && set->items[i].item.storage
                        == RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
               {
                  set->items[i].tail      = cur->items[j].tail;
                  set->items[i].tail_size = cur->items[j].tail_size;
                  cur->items[j].tail      = NULL;
                  cur->items[j].tail_size = 0;
                  /* Without memory for the cut bytes the end stays with the
                   * replaced item: its last image is whole. */
                  if (!save_items_keep_cut(&set->items[i],
                           &cur->items[j]))
                  {
                     cur->items[j].tail      = set->items[i].tail;
                     cur->items[j].tail_size = set->items[i].tail_size;
                     set->items[i].tail      = NULL;
                     set->items[i].tail_size = 0;
                  }
               }
               break;
            }

   if (cur)
   {
      save_items_match_moves(set, cur);
      save_items_find_format_changes(&c, set, cur);
   }

   save_items_check_end(&c);
   save_items_issues_reserve(st, set);
   save_items_summary(core, set, cur);
   save_items_set_free(st->previous);
   st->previous = cur;
   st->current  = set;
   save_items_publish();
   return true;
}

bool save_items_check_reported(unsigned console, unsigned i,
      const bool *live)
{
   unsigned mem;
   char *buf;
   save_items_check_t c;
   save_item_t *it;
   save_items_state_t *st = &save_items_st[console];
   save_items_set_t *set  = st->current;
   if (!set || i >= set->num_items)
      return false;
   it = &set->items[i];
   if (it->left_out || !it->legacy_unreported || !set->legacy_names)
   {
      it->legacy_unreported = 0;
      return false;
   }
   /* The finding takes room kept after the call's, so the list a core
    * holds does not move. */
   memset(&c, 0, sizeof(c));
   c.st         = st;
   c.core       = st->core;
   c.issues     = st->issues;
   c.num_issues = st->num_issues;
   c.room       = st->issues_room;
   c.fixed      = true;
   buf          = (char*)malloc(3 * PATH_MAX_LENGTH);
   for (mem = 0; mem < 2 && !it->left_out; mem++)
      if (     (it->legacy_unreported & (1 << mem)) && live[mem]
            && !save_items_memory_retired(set, mem))
      {
         const char *name = set->legacy_names + mem * PATH_MAX_LENGTH;
         if (     it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER && buf
               && save_items_holds_legacy(&st->dirs, it, name, buf))
            name = buf;
         save_items_leave_legacy(&c, set, i, mem, name);
      }
   free(buf);
   it->legacy_unreported = 0;
   st->num_issues        = c.num_issues;
   st->issues_room       = c.room;
   if (!it->left_out)
      return false;
   free(it->path);
   free(it->real);
   it->path               = NULL;
   it->real               = NULL;
   save_items_strv_free((const char *const *)it->legacy);
   it->legacy             = NULL;
   it->item.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   save_items_publish();
   return true;
}

bool save_items_check(const struct retro_save_interface *iface,
      const char *core)
{
   unsigned i;
   save_items_check_t c;
   memset(&c, 0, sizeof(c));
   c.st   = &save_items_st[0];
   c.core = core;
   if (save_items_check_call(&c, iface))
      for (i = 0; i < iface->num_items; i++)
      {
         struct retro_save_item src;
         save_items_read_item(&src, iface, i);
         save_items_check_id(&c, iface, i, &src);
      }
   for (i = 0; i < c.num_issues; i++)
      free((char*)c.issues[i].text);
   free(c.issues);
   return !c.refused;
}

void save_items_drop_previous(unsigned console)
{
   save_items_state_t *st     = &save_items_st[console];
   save_items_set_t *previous = st->previous;
   st->previous               = NULL;
   st->dropped                = false;
   if (!previous)
      return;
   save_items_set_free(previous);
   save_items_publish();
}

bool save_items_legacy_retired(unsigned console, unsigned memory_type)
{
   unsigned i;
   const save_items_state_t *st = &save_items_st[console];
   const save_items_set_t *set  = st->current;
   if (memory_type == RETRO_SAVE_NO_LEGACY_MEMORY)
      return false;
   for (i = 0; set && i < set->num_items; i++)
      if (set->items[i].item.legacy_memory == memory_type)
         return true;
   for (i = 0; i < st->num_retired; i++)
      if (st->retired[i] == memory_type)
         return true;
   return false;
}

unsigned save_items_check_memory(unsigned console, unsigned memory_type,
      const char *path)
{
   unsigned i;
   char *buf;
   save_items_state_t *st      = &save_items_st[console];
   const save_items_set_t *set = st->current;
   unsigned held               = SAVE_ITEMS_NONE;
   if (     !set || string_is_empty(path)
         || save_items_legacy_retired(console, memory_type)
         || !(buf = (char*)malloc(3 * PATH_MAX_LENGTH)))
      return SAVE_ITEMS_NONE;
   strlcpy(buf, path, PATH_MAX_LENGTH);
   save_items_tidy_path(buf);
   for (i = 0; held == SAVE_ITEMS_NONE && i < set->num_items; i++)
   {
      const save_item_t *it = &set->items[i];
      if (it->left_out || !it->path)
         continue;
      if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            ? save_items_holds(&st->dirs, it, buf, buf + PATH_MAX_LENGTH)
            : save_items_path_equal(it->path, buf))
         held = i;
   }
   free(buf);
   if (held != SAVE_ITEMS_NONE)
      save_items_retire(st, memory_type);
   return held;
}

bool save_items_other_owner(unsigned console, const char *path,
      save_items_owner_t *owner)
{
   unsigned i, j;
   save_item_t as;
   char *buf = NULL;
   if (owner->asked == save_items_changes)
      return owner->item != SAVE_ITEMS_NONE;
   owner->asked = 0;
   owner->item  = SAVE_ITEMS_NONE;
   if (string_is_empty(path))
      return false;
   for (j = 0; owner->item == SAVE_ITEMS_NONE && j < SAVE_ITEMS_MAX_CONSOLES;
         j++)
   {
      const char *real             = NULL;
      const save_items_state_t *st = &save_items_st[j];
      const save_items_set_t *set  = st->current;
      if (     j == console || !set
            || st->instance == RETRO_SAVE_INSTANCE_READ_ONLY)
         continue;
      if (!buf)
      {
         if (!(buf = (char*)malloc(3 * PATH_MAX_LENGTH)))
            return true;
         strlcpy(buf, path, PATH_MAX_LENGTH);
         save_items_tidy_path(buf);
      }
      /* As the disk has it, resolved at that console's SET: never here,
       * where a frame may be running */
      if (console < SAVE_ITEMS_MAX_CONSOLES && st->others[console][1])
         for (i = 0; i < 2; i++)
            if (save_items_path_equal(buf,
                     st->others[console][0] + i * PATH_MAX_LENGTH))
               real = st->others[console][1] + i * PATH_MAX_LENGTH;
      for (i = 0; owner->item == SAVE_ITEMS_NONE && i < set->num_items; i++)
         if (     save_items_written(&set->items[i])
               && (   save_items_has_file(&st->dirs, &set->items[i], buf,
                        buf + PATH_MAX_LENGTH)
                   || (   real
                       && save_items_has_file(&st->real_dirs,
                          save_items_as(&as, &set->items[i], true), real,
                          buf + PATH_MAX_LENGTH))))
         {
            owner->console = j;
            owner->item    = i;
         }
   }
   free(buf);
   owner->asked = save_items_changes;
   return owner->item != SAVE_ITEMS_NONE;
}

void save_items_unretire(unsigned console, unsigned memory_type)
{
   unsigned i;
   save_items_state_t *st = &save_items_st[console];
   for (i = 0; i < st->num_retired; i++)
      if (st->retired[i] == memory_type)
      {
         st->retired[i] = st->retired[--st->num_retired];
         return;
      }
}

bool save_items_frontend_owned(const save_item_t *it)
{
   return it->path
      && (   it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
          || it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB);
}

bool save_items_can_legacy_load(unsigned console)
{
   const save_items_state_t *st = &save_items_st[console];
   return st->current
      && st->current->iface.legacy_load
      && (st->features & RETRO_SAVE_FEATURE_LEGACY_LOAD) != 0;
}

bool save_items_is_read_only(unsigned console)
{
   return save_items_st[console].instance == RETRO_SAVE_INSTANCE_READ_ONLY;
}

bool save_items_take_read_only_notice(unsigned console)
{
   save_items_state_t *st = &save_items_st[console];
   if (!save_items_is_read_only(console) || st->read_only_notified)
      return false;
   st->read_only_notified = true;
   return true;
}

bool save_items_take_refusal(unsigned console)
{
   save_items_state_t *st = &save_items_st[console];
   if (!st->refused || st->refusal_shown)
      return false;
   st->refusal_shown = true;
   return true;
}

void save_items_check_caller(unsigned console, const char *core,
      bool other_thread)
{
   char name[256];
   save_items_state_t *st = &save_items_st[console];
   core = save_items_log_core(name, sizeof(name), console, core);
   if (!st->asked && !st->unasked_told)
   {
      st->unasked_told = true;
      RARCH_WARN("[SRAM] %s: SET_SAVE_INTERFACE came before "
            "GET_SAVE_FRONTEND_INTERFACE, which a core calls first to "
            "learn what this frontend takes. See libretro.h, "
            "GET_SAVE_FRONTEND_INTERFACE.\n", core);
   }
   if (other_thread && !st->thread_told)
   {
      st->thread_told = true;
      RARCH_WARN("[SRAM] %s: SET_SAVE_INTERFACE came from a thread other "
            "than the core's. See libretro.h, SET_SAVE_INTERFACE, "
            "\"Threads\".\n", core);
   }
}

void save_items_who(char *s, size_t len, const save_items_set_t *set,
      unsigned i)
{
   const struct retro_save_item *item = &set->items[i].item;
   const save_items_state_t *st       = &save_items_st[set->console];
   const char *core = string_is_empty(st->core) ? "Core" : st->core;
   if (item->label)
      snprintf(s, len, "%s: save item %u \"%s\" (\"%s\")", core, i,
            save_items_id(item), item->label);
   else
      snprintf(s, len, "%s: save item %u \"%s\"", core, i,
            save_items_id(item));
}

const char *save_items_take_left_out(unsigned console)
{
   unsigned i;
   save_items_state_t *st      = &save_items_st[console];
   const save_items_set_t *set = st->current;
   for (i = 0; set && i < set->num_items; i++)
   {
      const struct retro_save_item *item = &set->items[i].item;
      if (     set->items[i].left_out
            && save_items_frontend_writes(item->storage)
            && !save_items_seen(&st->told, &st->num_told,
               item->id))
         return item->label ? item->label : item->id;
   }
   return NULL;
}

const char *save_items_take_shared_conflict(unsigned console)
{
   unsigned i;
   save_items_state_t *st      = &save_items_st[console];
   const save_items_set_t *set = st->current;
   if (st->shared_conflict_notified)
      return NULL;
   for (i = 0; set && i < set->num_items; i++)
   {
      const struct retro_save_item *item = &set->items[i].item;
      if (!set->items[i].shared)
         continue;
      st->shared_conflict_notified = true;
      return item->label ? item->label : item->id;
   }
   return NULL;
}

bool save_items_can_register(unsigned console)
{
   save_items_check_t c;
   unsigned room;
   struct retro_save_issue *grown;
   save_items_state_t *st = &save_items_st[console];
   if (!st->callback)
      return true;
   /* The set registered stays: so does the room its first fill may
    * take. */
   room   = st->issues_room;
   memset(&c, 0, sizeof(c));
   c.st   = st;
   c.core = st->core;
   save_items_find(&c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
         RETRO_SAVE_FIELD_NONE, RETRO_SAVE_VERDICT_REFUSED,
         "SET_SAVE_INTERFACE", "made from inside the core's %s(), while "
         "the current set is in use; a core makes it from retro_run()",
         st->callback);
   save_items_check_end(&c);
   if (     room
         && (grown = (struct retro_save_issue*)realloc(st->issues,
            (st->num_issues + room) * sizeof(*grown))))
   {
      st->issues      = grown;
      st->issues_room = room;
   }
   return false;
}

void save_items_unloading(unsigned console)
{
   save_items_st[console].unloading = true;
}

static void save_items_reset_instance(save_items_state_t *st)
{
   st->instance                 = RETRO_SAVE_INSTANCE_PRIMARY;
   st->instance_set             = false;
   st->read_only_notified       = false;
   st->shared_conflict_notified = false;
   save_items_changes++;
}

void save_items_loading(unsigned console)
{
   save_items_st[console].unloading       = false;
   save_items_st[console].in_use          = true;
   save_items_st[console].ended_read_only = false;
   save_items_reset_instance(&save_items_st[console]);
}

static void save_items_dirs_free(save_items_dirs_t *dirs)
{
   free(dirs->save_dir);
   free(dirs->savefile_dir);
   free(dirs->state_dir);
   free(dirs->content_dir);
   free(dirs->system_dir);
   memset(dirs, 0, sizeof(*dirs));
}

void save_items_clear(unsigned console)
{
   unsigned i;
   save_items_state_t *st = &save_items_st[console];
   save_items_dirs_free(&st->dirs);
   save_items_dirs_free(&st->real_dirs);
   for (i = 0; i < SAVE_ITEMS_MAX_CONSOLES; i++)
   {
      free(st->others[i][0]);
      free(st->others[i][1]);
      st->others[i][0]   = NULL;
      st->others[i][1]   = NULL;
   }
   save_items_drop_previous(console);
   save_items_set_free(st->current);
   st->current       = NULL;
   save_items_publish();
   free(st->retired);
   st->retired       = NULL;
   st->num_retired   = 0;
   st->features      = 0;
   st->event_pending = false;
   st->refused       = false;
   st->dropped       = false;
   st->refusal_shown = false;
   st->asked         = false;
   st->unasked_told  = false;
   st->thread_told   = false;
   st->unloading     = true;
   st->in_use        = false;
   if (st->instance == RETRO_SAVE_INSTANCE_READ_ONLY)
      st->ended_read_only = true;
   save_items_reset_instance(st);
   free(st->core);
   st->core          = NULL;
   save_items_issues_free(st);
   save_items_strs_free(&st->logged, &st->num_logged);
   save_items_strs_free(&st->told, &st->num_told);
}

size_t save_items_blob_size(const save_items_set_t *set, unsigned i)
{
   size_t len;
   save_items_state_t *st = &save_items_st[set->console];
   const char *was        = st->callback;
   st->callback           = "blob_size";
   CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), set->console);
   len                    = set->iface.blob_size(i);
   CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), set->console);
   st->callback           = was;
   return len;
}

static bool save_items_blob_save(const save_items_set_t *set, unsigned i,
      void *buf, size_t len)
{
   bool ok;
   save_items_state_t *st = &save_items_st[set->console];
   const char *was        = st->callback;
   st->callback           = "blob_save";
   CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), set->console);
   ok                     = set->iface.blob_save(i, buf, len);
   CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), set->console);
   st->callback           = was;
   return ok;
}

uint64_t save_items_generation(const save_items_set_t *set, unsigned i)
{
   uint64_t gen;
   const char *was;
   save_items_state_t *st = &save_items_st[set->console];
   if (!set->iface.get_generation)
      return 0;
   was          = st->callback;
   st->callback = "get_generation";
   CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), set->console);
   gen          = set->iface.get_generation(i);
   CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), set->console);
   st->callback = was;
   return gen;
}

bool save_items_can_snapshot(const save_items_set_t *set, unsigned i)
{
   bool ready;
   const char *was;
   save_items_state_t *st = &save_items_st[set->console];
   if (!set->iface.can_snapshot)
      return true;
   was          = st->callback;
   st->callback = "can_snapshot";
   CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), set->console);
   ready        = set->iface.can_snapshot(i);
   CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), set->console);
   st->callback = was;
   return ready;
}

void save_items_frontend_event(unsigned console, unsigned event,
      uint64_t value)
{
   save_items_state_t *st      = &save_items_st[console];
   const save_items_set_t *set = st->current;
   if (     !set || !set->iface.frontend_event
         || save_items_is_read_only(console))
      return;
   if (st->callback)
   {
      st->event         = event;
      st->event_value   = value;
      st->event_pending = true;
      return;
   }
   /* Newer than one still waiting */
   st->event_pending = false;
   if (event == RETRO_SAVE_FRONTEND_EVENT_COMPRESSION_CHANGED)
      st->compression = (unsigned)value;
   st->callback = "frontend_event";
   CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), console);
   set->iface.frontend_event(event, value);
   CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), console);
   st->callback = NULL;
}

void save_items_ran(unsigned console)
{
   save_items_state_t *st = &save_items_st[console];
   if (!st->event_pending || st->callback)
      return;
   st->event_pending = false;
   save_items_frontend_event(console, st->event, st->event_value);
}

size_t save_items_size(const save_items_set_t *set, unsigned i)
{
   size_t len;
   const save_item_t *it = &set->items[i];
   if (it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
   {
      len = save_items_blob_size(set, i);
      return (it->item.max_size && len > it->item.max_size) ? 0 : len;
   }
   return save_items_buffer_size(&it->item) + it->tail_size;
}

bool save_items_copy_out_head(const save_items_set_t *set, unsigned i,
      void *buf, size_t len)
{
   unsigned k;
   size_t off                         = 0;
   const struct retro_save_item *item = &set->items[i].item;
   if (item->storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
      return save_items_blob_save(set, i, buf, len);
   for (k = 0; k < item->num_segments; k++)
   {
      size_t n = item->segments[k].size;
      if (n > len - off)
         return false;
      if (n)
         memcpy((unsigned char*)buf + off, item->segments[k].data, n);
      off += n;
   }
   return off == len;
}

bool save_items_copy_out(const save_items_set_t *set, unsigned i,
      void *buf, size_t len)
{
   const save_item_t *it = &set->items[i];
   if (it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
      return save_items_blob_save(set, i, buf, len);
   if (     len < it->tail_size
         || !save_items_copy_out_head(set, i, buf, len - it->tail_size))
      return false;
   if (it->tail_size)
      memcpy((unsigned char*)buf + len - it->tail_size, it->tail,
            it->tail_size);
   return true;
}

uint32_t save_items_crc(const save_items_set_t *set, unsigned i)
{
   unsigned k;
   uint32_t crc                       = 0;
   const save_item_t *it              = &set->items[i];
   const struct retro_save_item *item = &it->item;
   for (k = 0; k < item->num_segments; k++)
      if (item->segments[k].size)
         crc = encoding_crc32(crc, (const uint8_t*)item->segments[k].data,
               item->segments[k].size);
   if (it->tail_size)
      crc = encoding_crc32(crc, (const uint8_t*)it->tail, it->tail_size);
   return crc;
}

bool save_items_copy_in(const save_items_set_t *set, unsigned i,
      const void *buf, size_t len)
{
   unsigned k;
   size_t off                         = 0;
   const struct retro_save_item *item = &set->items[i].item;
   if (item->storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
   {
      /* blob_load() may register, which frees @set */
      bool ok;
      unsigned console = set->console;
      CORE_SESSION_CONSOLE_ENTER(runloop_state_get_ptr(), console);
      ok = set->iface.blob_load(i, buf, len);
      CORE_SESSION_CONSOLE_LEAVE(runloop_state_get_ptr(), console);
      return ok;
   }
   for (k = 0; k < item->num_segments && off < len; k++)
   {
      size_t n = item->segments[k].size;
      if (n > len - off)
         n = len - off;
      if (n)
         memcpy(item->segments[k].data,
               (const unsigned char*)buf + off, n);
      off += n;
   }
   return true;
}

void save_items_keep_tail(unsigned console, unsigned i, const void *buf,
      size_t len)
{
   size_t own;
   save_item_t *it;
   save_items_set_t *set = save_items_st[console].current;
   if (!set || i >= set->num_items)
      return;
   it = &set->items[i];
   save_items_drop_tail(console, i);
   if (it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
      return;
   own = save_items_buffer_size(&it->item);
   if (len <= own)
      return;
   if (!(it->tail = malloc(len - own)))
   {
      RARCH_ERR("[SRAM] No memory to keep the end of \"%s\".\n", it->path);
      return;
   }
   memcpy(it->tail, (const unsigned char*)buf + own, len - own);
   it->tail_size = len - own;
}

void save_items_drop_tail(unsigned console, unsigned i)
{
   save_items_set_t *set = save_items_st[console].current;
   if (!set || i >= set->num_items)
      return;
   free(set->items[i].tail);
   set->items[i].tail      = NULL;
   set->items[i].tail_size = 0;
}

void save_items_cut_tail(unsigned console, unsigned i, size_t at,
      size_t len)
{
   save_item_t *it;
   save_items_set_t *set = save_items_st[console].current;
   if (!set || i >= set->num_items)
      return;
   it = &set->items[i];
   if (at >= it->tail_size)
      return;
   if (len > it->tail_size - at)
      len = it->tail_size - at;
   memmove((unsigned char*)it->tail + at,
         (const unsigned char*)it->tail + at + len,
         it->tail_size - at - len);
   if (!(it->tail_size -= len))
      save_items_drop_tail(console, i);
}

size_t save_items_grow_from_tail(unsigned console, unsigned i, size_t from)
{
   unsigned k;
   size_t n;
   size_t off            = 0;
   save_items_set_t *set = save_items_st[console].current;
   save_item_t *it;
   if (!set || i >= set->num_items || !set->items[i].tail_size)
      return 0;
   it = &set->items[i];
   n  = save_items_buffer_size(&it->item);
   if (n <= from)
      return 0;
   n -= from;
   if (n > it->tail_size)
      n = it->tail_size;
   for (k = 0; k < it->item.num_segments; k++)
   {
      size_t end = off + it->item.segments[k].size;
      size_t s   = off > from ? off : from;
      size_t e   = end < from + n ? end : from + n;
      if (s < e)
         memcpy((unsigned char*)it->item.segments[k].data + (s - off),
               (const unsigned char*)it->tail + (s - from), e - s);
      off = end;
   }
   if (n == it->tail_size)
      save_items_drop_tail(console, i);
   else
   {
      memmove(it->tail, (const unsigned char*)it->tail + n,
            it->tail_size - n);
      it->tail_size -= n;
   }
   return n;
}

/* The first @n characters differ by case on a filesystem that keeps
 * such names apart. */
#if defined(_WIN32) || (defined(__APPLE__) && !TARGET_OS_IPHONE)
#define SAVE_ITEMS_CASE_APART(a, b, n) false
#else
#define SAVE_ITEMS_CASE_APART(a, b, n) (strncmp(a, b, n) != 0)
#endif

/* With @exact, names the filesystem keeps apart are different files. */
static bool save_items_live(const save_item_t *items, unsigned num_items,
      const save_items_dirs_t *dirs, const char *path, bool core_only,
      bool exact)
{
   unsigned i;
   char *buf    = NULL;
   char *tidied = NULL;
   bool live    = false;
   if (!num_items || string_is_empty(path))
      return false;
   /* Spelled as item paths are; as given without the memory */
   if ((tidied = (char*)malloc(PATH_MAX_LENGTH)))
   {
      strlcpy(tidied, path, PATH_MAX_LENGTH);
      save_items_tidy_path(tidied);
      path = tidied;
   }
   for (i = 0; !live && i < num_items; i++)
   {
      size_t len;
      const save_item_t *it = &items[i];
      if (!it->path)
         continue;
      switch (it->item.storage)
      {
         case RETRO_SAVE_STORAGE_FRONTEND_BUFFER:
         case RETRO_SAVE_STORAGE_FRONTEND_BLOB:
            if (core_only)
               break;
            /* fall through */
         case RETRO_SAVE_STORAGE_CORE_FILE:
            live =    save_items_path_equal(it->path, path)
                   && !(exact
                      && SAVE_ITEMS_CASE_APART(it->path, path, strlen(path)));
            break;
         case RETRO_SAVE_STORAGE_CORE_FOLDER:
            /* The folder, and the files in it its patterns select;
             * without memory to match, every file. */
            len = strlen(it->path);
            if (     !len || save_items_kept_folder(dirs, path)
                  || !save_items_path_starts(path, it->path)
                  || (exact && SAVE_ITEMS_CASE_APART(path, it->path, len)))
               break;
            if (!path[len])
               live = true;
            else if (PATH_CHAR_IS_SLASH(path[len]))
            {
               if (!buf)
                  buf = (char*)malloc(2 * PATH_MAX_LENGTH);
               live = save_items_selects(it, path + len + 1, buf);
            }
            else if (PATH_CHAR_IS_SLASH(it->path[len - 1]))
            {
               if (!buf)
                  buf = (char*)malloc(2 * PATH_MAX_LENGTH);
               live = save_items_selects(it, path + len, buf);
            }
            break;
         default:
            break;
      }
   }
   free(buf);
   free(tidied);
   return live;
}

/* In the published view; with @pending, among the pending files too,
 * both from that one view. */
static bool save_items_view_live(const char *path, bool core_only,
      bool pending)
{
   bool live = false;
   const save_items_view_t *v;
   retro_atomic_fetch_add_int(&save_items_readers, 1);
   v = (const save_items_view_t*)
      retro_atomic_load_acquire_size(&save_items_published);
   if (!v || string_is_empty(path))
      live = false;
   else if (v == &save_items_all)
      live = true;
   else
   {
      unsigned k;
      const char *const *f;
      for (k = 0; !live && k < SAVE_ITEMS_MAX_CONSOLES; k++)
         live = save_items_live(v->parts[k].items, v->parts[k].num_items,
               &v->parts[k].dirs, path, core_only, false);
      for (f = pending ? v->pending : NULL; !live && f && *f; f++)
         live = save_items_path_equal(*f, path);
   }
   retro_atomic_fetch_sub_int(&save_items_readers, 1);
   return live;
}

static bool save_items_set_live(const char *path, bool exact)
{
   unsigned k;
   bool live = false;
   for (k = 0; !live && k < SAVE_ITEMS_MAX_CONSOLES; k++)
   {
      const save_items_state_t *st = &save_items_st[k];
      const save_items_set_t *set  = st->current;
      live = set && st->instance != RETRO_SAVE_INSTANCE_READ_ONLY
         && save_items_live(set->items, set->num_items, &st->dirs, path,
            true, exact);
   }
   return live;
}

bool save_items_path_is_live(const char *path)
{
   return save_items_view_live(path, false, false);
}

bool save_items_core_path_is_live(const char *path)
{
   return save_items_view_live(path, true, false);
}

bool save_items_path_or_pending_is_live(const char *path)
{
   return save_items_view_live(path, false, true);
}

void save_items_pending(const char *const *paths, unsigned num)
{
   unsigned i;
   bool ok     = true;
   char **copy = NULL;
   if (paths && !(copy = (char**)calloc(num + 1, sizeof(*copy))))
      ok = false;
   for (i = 0; ok && copy && i < num; i++)
      copy[i] = save_items_view_dup(paths[i], &ok);
   save_items_strv_free(save_items_pending_files);
   save_items_pending_files   = (const char *const *)copy;
   save_items_pending_unknown = !ok || (!paths && num);
   save_items_publish();
}

bool save_items_core_written_live(const char *path)
{
   return save_items_set_live(path, false);
}

bool save_items_core_written_file(const char *path)
{
   return save_items_set_live(path, true);
}
