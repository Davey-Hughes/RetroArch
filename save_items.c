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
#include <retro_miscellaneous.h>
#include <string/stdstring.h>
#ifdef __MACH__
#include <TargetConditionals.h>
#endif

#include <encodings/crc32.h>

#include "file_path_special.h"
#include "save_backups.h"
#include "save_items.h"
#include "verbosity.h"

/* Main-thread data: every call arrives on the core's thread. */
static save_items_state_t save_items_st;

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
   "role", "state_relation", "write_timing", "num_segments", "scope_option"
};

/* One registration's findings. */
typedef struct save_items_check
{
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
   bool probe;
   /* A finding past the lines logged is not IGNORED. */
   bool more_err;
   /* The item being checked was left out. */
   bool left;
} save_items_check_t;

struct save_items_transfer
{
   /* The entry interface the transfer began with. */
   struct retro_save_entry_interface entries;
   save_items_file_t *files;
   void *op;
   char *id;
   save_items_transfer_done_t done;
   /* Bytes held for the export file being made. */
   size_t cap;
   /* Bytes of the import file handed over. */
   size_t off;
   unsigned kind;
   unsigned num_files;
   /* The file being made or handed over. */
   unsigned file;
   /* That file has been named to the core. */
   bool started;
};

save_items_state_t *save_items_state_get_ptr(void)
{
   return &save_items_st;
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

void save_items_scope_option_free(const struct retro_save_scope_option *opt)
{
   unsigned i;
   if (!opt)
      return;
   for (i = 0; i < opt->num_choices; i++)
   {
      free((void*)opt->choices[i].value);
      free((void*)opt->choices[i].key_scheme);
   }
   free((void*)opt->choices);
   free((void*)opt->key);
   free((void*)opt);
}

const struct retro_save_scope_option *save_items_scope_option_dup(
      const struct retro_save_scope_option *src, bool *ok)
{
   unsigned i, j;
   struct retro_save_scope_option *opt;
   struct retro_save_scope_choice *choices;

   if (     !src || string_is_empty(src->key) || !src->choices
         || !src->num_choices
         || src->num_choices > RETRO_NUM_CORE_OPTION_VALUES_MAX)
      return NULL;
   if (!(opt = (struct retro_save_scope_option*)malloc(sizeof(*opt))))
   {
      *ok = false;
      return NULL;
   }
   opt->num_choices = 0;
   opt->choices     = choices = (struct retro_save_scope_choice*)
         malloc(src->num_choices * sizeof(*choices));
   opt->key         = save_items_strdup(src->key, ok);
   if (!choices)
      *ok = false;
   for (i = 0; *ok && i < src->num_choices; i++)
   {
      const struct retro_save_scope_choice *choice = &src->choices[i];
      if (!choice->value)
         continue;
      for (j = 0; j < opt->num_choices; j++)
         if (string_is_equal(choices[j].value, choice->value))
            break;
      if (j < opt->num_choices)
         continue;
      choices[j].value      = save_items_strdup(choice->value, ok);
      choices[j].key_scheme = save_items_strdup(choice->key_scheme, ok);
      choices[j].scope      = choice->scope;
      opt->num_choices++;
   }
   if (*ok && opt->num_choices)
      return opt;
   save_items_scope_option_free(opt);
   return NULL;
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
   dst->scope_option   = save_items_scope_option_dup(src->scope_option, &ok);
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
   save_items_scope_option_free(item->scope_option);
}

static void save_items_entries_free(struct retro_save_entry *entries,
      unsigned n)
{
   unsigned i;
   if (!entries)
      return;
   for (i = 0; i < n; i++)
   {
      free((void*)entries[i].handle);
      free((void*)entries[i].title);
      free((void*)entries[i].detail);
      free((void*)entries[i].game_id);
      free((void*)entries[i].version);
   }
   free(entries);
}

static void save_items_set_free(save_items_set_t *set)
{
   unsigned i;
   if (!set)
      return;
   for (i = 0; i < set->num_items; i++)
   {
      save_items_free_item(&set->items[i].item);
      save_items_entries_free(set->items[i].entries,
            set->items[i].num_entries);
      free(set->items[i].path);
      free(set->items[i].redirect);
      save_items_strv_free((const char *const *)set->items[i].legacy);
      free(set->items[i].foreign_canonical);
      free(set->items[i].tail);
   }
   free(set->items);
   free(set->legacy_names);
   save_items_strv_free((const char *const *)set->contents);
   free(set->savestate);
   free(set->replay);
   free(set->disk_index);
   free(set);
}

/* The optional pointer can occupy padding in an older core's stride. */
static void save_items_read_item(struct retro_save_item *out,
      const struct retro_save_interface *iface, unsigned i)
{
   const unsigned char *row = (const unsigned char*)iface->items
         + (size_t)i * iface->item_size;
   size_t offset = offsetof(struct retro_save_item, scope_option);
   memcpy(out, row, SAVE_ITEMS_ITEM_MIN_SIZE);
   out->scope_option = NULL;
   if (     (out->flags & RETRO_SAVE_FLAG_SCOPE_OPTION)
         && iface->item_size >= offset + sizeof(out->scope_option))
      memcpy(&out->scope_option, row + offset, sizeof(out->scope_option));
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

static void save_items_issues_free(void)
{
   unsigned i;
   for (i = 0; i < save_items_st.num_issues; i++)
      free((char*)save_items_st.issues[i].text);
   free(save_items_st.issues);
   save_items_st.issues      = NULL;
   save_items_st.num_issues  = 0;
   save_items_st.issues_room = 0;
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

   if (c->probe)
      return;
   va_start(ap, fmt);
   vsnprintf(what, sizeof(what), fmt, ap);
   va_end(ap);
   if (i == RETRO_SAVE_ISSUE_NO_ITEM)
      strlcpy(who, "save registration", sizeof(who));
   else if (c->fixed && item->scope == RETRO_SAVE_SCOPE_OTHER_CONTENT && item->id)
      snprintf(who, sizeof(who), "save item %u \"%s\" (port %u)", i,
            item->id, item->port);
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
   if (save_items_seen(&save_items_st.logged, &save_items_st.num_logged,
         line))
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
      free(order);
      return;
   }
   for (i = 0; i < c->num_issues; i++)
      order[i] = &c->issues[i];
   qsort((void*)order, c->num_issues, sizeof(*order),
         save_items_issue_cmp);
   for (i = 0; i < c->num_issues; i++)
      sorted[i] = *order[i];
   free(order);
   free(c->issues);
   c->issues = sorted;
}

/* The findings become the list get_issues returns. */
static void save_items_check_end(save_items_check_t *c)
{
   if (c->more && c->more_err)
      RARCH_ERR("[SRAM] %s: and %u more save item findings.\n",
            string_is_empty(c->core) ? "Core" : c->core, c->more);
   else if (c->more)
      RARCH_WARN("[SRAM] %s: and %u more save item findings.\n",
            string_is_empty(c->core) ? "Core" : c->core, c->more);
   save_items_issues_sort(c);
   save_items_issues_free();
   save_items_st.issues     = c->issues;
   save_items_st.num_issues = c->num_issues;
   c->issues                = NULL;
}

/* Room after the findings for those the first fill may add, one per
 * item it may leave out, so the list never moves after the call. */
static void save_items_issues_reserve(const save_items_set_t *set)
{
   unsigned i;
   unsigned room = 0;
   struct retro_save_issue *grown;
   for (i = 0; i < set->num_items; i++)
       if (     !set->items[i].left_out
             && (   set->items[i].legacy_unreported
                 || set->items[i].foreign_pending
                 || (   save_items_frontend_owned(&set->items[i])
                     && set->items[i].item.scope == RETRO_SAVE_SCOPE_OTHER_CONTENT)))
         room++;
   if (     room
         && (grown = (struct retro_save_issue*)realloc(save_items_st.issues,
            (save_items_st.num_issues + room) * sizeof(*grown))))
   {
      save_items_st.issues      = grown;
      save_items_st.issues_room = room;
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
   if (iface->entries)
   {
      const struct retro_save_entry_interface *e = iface->entries;
      if (!e->interface_version)
         save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
               RETRO_SAVE_FIELD_ENTRIES, RETRO_SAVE_VERDICT_REFUSED,
               "struct retro_save_entry_interface",
               "interface_version 0: it is 1 or more");
      if (     e->entry_size < SAVE_ITEMS_ENTRY_MIN_SIZE
            || e->entry_size > SAVE_ITEMS_ENTRY_MAX_SIZE)
         save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
               RETRO_SAVE_FIELD_ENTRIES, RETRO_SAVE_VERDICT_REFUSED,
               "struct retro_save_entry_interface",
               "entry_size %lu: must be %lu..%u",
               (unsigned long)e->entry_size,
               (unsigned long)SAVE_ITEMS_ENTRY_MIN_SIZE,
               SAVE_ITEMS_ENTRY_MAX_SIZE);
      if (!e->list)
         save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
               RETRO_SAVE_FIELD_ENTRIES, RETRO_SAVE_VERDICT_REFUSED,
               "struct retro_save_entry_interface",
               "list NULL: entries requires list");
      if (     e->export_begin
            && (!e->export_file || !e->export_step || !e->transfer_end))
         save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
               RETRO_SAVE_FIELD_ENTRIES, RETRO_SAVE_VERDICT_REFUSED,
               "struct retro_save_entry_interface",
               "export_begin without export_file, export_step and "
               "transfer_end");
      if (     e->import_begin
            && (!e->import_file || !e->import_step || !e->transfer_end))
         save_items_find(c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
               RETRO_SAVE_FIELD_ENTRIES, RETRO_SAVE_VERDICT_REFUSED,
               "struct retro_save_entry_interface",
               "import_begin without import_file, import_step and "
               "transfer_end");
   }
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

static void save_items_check_foreign(save_items_check_t *c, unsigned i,
      const struct retro_save_item *src, bool frontend_owned)
{
   const char *colon = src->game_key ? strchr(src->game_key, ':') : NULL;
   if (!(save_items_st.features & RETRO_SAVE_FEATURE_FOREIGN))
      save_items_find(c, i, src, RETRO_SAVE_FIELD_SCOPE,
            RETRO_SAVE_VERDICT_LEFT_OUT, "RETRO_SAVE_FEATURE_FOREIGN",
            "%u: OTHER_CONTENT needs RETRO_SAVE_FEATURE_FOREIGN negotiated",
            src->scope);
   else if (src->storage == RETRO_SAVE_STORAGE_IN_CONTENT)
      save_items_find(c, i, src, RETRO_SAVE_FIELD_STORAGE,
            RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
            "OTHER_CONTENT cannot use IN_CONTENT");
   else if (!colon || colon == src->game_key || !colon[1])
      save_items_find(c, i, src, RETRO_SAVE_FIELD_GAME_KEY,
            RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
            "\"%s\": OTHER_CONTENT needs a non-empty scheme and value",
            src->game_key ? src->game_key : "");
   else if (src->root == RETRO_SAVE_ROOT_FRONTEND)
   {
      char *stem;
      if (!frontend_owned)
      {
         save_items_find(c, i, src, RETRO_SAVE_FIELD_STORAGE,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
               "OTHER_CONTENT with ROOT_FRONTEND needs frontend-owned storage");
         return;
      }
      stem = (char*)malloc(PATH_MAX_LENGTH);
      if (!save_items_foreign_stem(src->game_key, stem, PATH_MAX_LENGTH,
            NULL, 0))
         save_items_find(c, i, src, RETRO_SAVE_FIELD_GAME_KEY,
               RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
               "\"%s\": OTHER_CONTENT with ROOT_FRONTEND needs a path: key "
               "with a usable file stem", src->game_key);
      free(stem);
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
             indexed = src->scope != RETRO_SAVE_SCOPE_OTHER_CONTENT;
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
          {
             const char *legacy = src->legacy_paths[k];
             if (save_items_part_end_dropped(save_items_tidied(buf, legacy)))
             {
               save_items_find(c, i, src, RETRO_SAVE_FIELD_LEGACY_PATHS,
                     RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                     "\"%s\": no part of it ends in '.' or ' ', which "
                      "Windows drops", legacy);
               break;
            }
             if (     src->scope == RETRO_SAVE_SCOPE_OTHER_CONTENT
                   && src->root == RETRO_SAVE_ROOT_FRONTEND
                   && (!save_items_safe_name(legacy) || legacy[0] == '.'))
             {
                save_items_find(c, i, src, RETRO_SAVE_FIELD_LEGACY_PATHS,
                      RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
                      "\"%s\": under ROOT_FRONTEND it is an extension "
                      "without a leading dot", legacy);
                break;
             }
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
   else if (src->scope == RETRO_SAVE_SCOPE_OTHER_CONTENT)
      save_items_check_foreign(c, i, src, buffer || blob);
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
   if (src->flags & RETRO_SAVE_FLAG_SCOPE_OPTION)
   {
      if (!it->scope_option)
         save_items_find(c, i, src, RETRO_SAVE_FIELD_SCOPE_OPTION,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "missing mapping, key or usable choices");
      else if (it->scope_option->num_choices < src->scope_option->num_choices)
         save_items_find(c, i, src, RETRO_SAVE_FIELD_SCOPE_OPTION,
               RETRO_SAVE_VERDICT_IGNORED, NULL,
               "choices with NULL or repeated values are dropped");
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
   if (it->format && !save_items_tag_valid(it->format))
   {
      save_items_find(c, i, src, RETRO_SAVE_FIELD_FORMAT,
            RETRO_SAVE_VERDICT_IGNORED, NULL,
            "\"%s\": not a tag (\"<system>:<memory>[+<memory>...]\")",
            it->format);
      free((void*)it->format);
      it->format = NULL;
   }
   if (it->accepts)
   {
      char **v   = (char**)it->accepts;
      unsigned n = 0;
      for (k = 0; v[k]; k++)
      {
         if (save_items_tag_valid(v[k]))
            v[n++] = v[k];
         else
         {
            save_items_find(c, i, src, RETRO_SAVE_FIELD_ACCEPTS,
                  RETRO_SAVE_VERDICT_IGNORED, NULL,
                  "\"%s\": not a tag (\"<system>:<memory>[+<memory>...]\")",
                  v[k]);
            free(v[k]);
         }
      }
      v[n] = NULL;
   }
   set->items[i].left_out = c->left;
}

static const char *save_items_content_path(
      const struct save_items_paths *paths, unsigned index)
{
   if (paths->subsystem)
      return index < paths->subsystem->size
         ? paths->subsystem->elems[index].data : NULL;
   return index == 0 ? paths->content : NULL;
}

/* A file name character no platform treats specially. */
static bool save_items_safe_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
      || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

/* Windows drops terminal dots and spaces from path components. */
static bool save_items_windows_drops_suffix(const char *path)
{
   const char *s;
   const char *part;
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

/* An absolute path's folders may be the user's own. */
static bool save_items_part_end_dropped(const char *path)
{
   return path && !path_is_absolute(path) && save_items_windows_drops_suffix(path);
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

/* Like path_get_archive_delim(), including '#' in an ordinary name. */
static const char *save_items_foreign_archive(const char *path)
{
   static const char *const suffixes[] = { ".7z#", ".zip#", ".zst#",
      ".apk#", ".rar#", ".bz2#" };
   const char *hash;
   for (hash = strchr(path, '#'); hash; hash = strchr(hash + 1, '#'))
   {
      unsigned i;
      for (i = 0; i < ARRAY_SIZE(suffixes); i++)
      {
         size_t len = strlen(suffixes[i]) - 1;
         if (     (size_t)(hash - path) > len
               && string_starts_with_case_insensitive(hash - len, suffixes[i]))
            return hash;
      }
   }
   return NULL;
}

bool save_items_foreign_source(const char *game_key, char *buf, size_t len)
{
   const char *path;
   const char *archive;
   size_t n;
   if (!game_key || !string_starts_with(game_key, "path:"))
      return false;
   path    = game_key + STRLEN_CONST("path:");
   archive = save_items_foreign_archive(path);
   n       = archive ? (size_t)(archive - path) : strlen(path);
   if (!n || n >= len)
      return false;
   memcpy(buf, path, n);
   buf[n] = '\0';
   return true;
}

bool save_items_foreign_stem(const char *game_key, char *stem,
      size_t stem_len, char *dir, size_t dir_len)
{
   const char *path;
   const char *archive;
   const char *base;
   const char *end;
   const char *s;
   size_t len;
   if (     !stem || !stem_len || !game_key
         || strncmp(game_key, "path:", STRLEN_CONST("path:")))
      return false;
   path    = game_key + STRLEN_CONST("path:");
   archive = save_items_foreign_archive(path);
   base    = archive ? archive + 1 : path;
   for (s = base; *s; s++)
      if (PATH_CHAR_IS_SLASH(*s))
         base = s + 1;
   end = strrchr(base, '.');
   if (!end)
      end = s;
   len = (size_t)(end - base);
   if (     !len || len >= stem_len
         || (len == 1 && base[0] == '.')
         || (len == 2 && base[0] == '.' && base[1] == '.'))
      return false;
   for (s = base; s < end; s++)
      *stem++ = (unsigned char)*s < 0x20 || strchr("<>:\"/\\|?*", *s)
         ? '_' : *s;
   *stem = '\0';
   if (save_items_part_end_dropped(stem - len))
      return false;
   if (dir && dir_len)
   {
      s = archive ? archive : base;
      while (s > path && !PATH_CHAR_IS_SLASH(s[-1]))
         s--;
      len = (size_t)(s - path);
      if (len > 1 && !(len == 3 && path[1] == ':'))
         len--;
      if (len >= dir_len)
         return false;
      memcpy(dir, path, len);
      dir[len] = '\0';
   }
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

static bool save_items_foreign_frontend(const struct retro_save_item *item)
{
   return   item->scope == RETRO_SAVE_SCOPE_OTHER_CONTENT
         && item->root == RETRO_SAVE_ROOT_FRONTEND;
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
         if (save_items_foreign_frontend(item))
            return 0;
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
            fill_pathname_basedir(dir, content, PATH_MAX_LENGTH);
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

/* Whether item @i of @set held its file at the previous call. */
static bool save_items_held(const save_items_set_t *set, unsigned i,
      const save_items_set_t *cur)
{
   unsigned j;
   for (j = 0; cur && j < cur->num_items; j++)
      if (     string_is_equal(cur->items[j].item.id, set->items[i].item.id)
            && cur->items[j].path
            && string_is_equal_noncase(cur->items[j].path,
               set->items[i].path))
         return true;
   return false;
}

/* Both separator spellings name the same file on Windows. */
static bool save_items_path_prefix(const char *path, const char *prefix)
{
#ifdef _WIN32
   for (; *prefix; path++, prefix++)
      if (     !(PATH_CHAR_IS_SLASH(*path) && PATH_CHAR_IS_SLASH(*prefix))
            && tolower((unsigned char)*path) != tolower((unsigned char)*prefix))
         return false;
   return true;
#else
   return string_starts_with_case_insensitive(path, prefix);
#endif
}

static bool save_items_path_equal(const char *a, const char *b)
{
   return a && b && save_items_path_prefix(a, b) && !a[strlen(b)];
}

/* @path is inside folder @dir. */
static bool save_items_inside(const char *path, const char *dir)
{
   size_t len = strlen(dir);
   return   len
         && save_items_path_prefix(path, dir)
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
         && save_items_path_prefix(path, dir)
         && (n == len || path[n] == '/' || path[n] == '\\');
}

/* What follows folder @dir in @path; NULL when @path is not inside
 * it. A root such as "/" ends in its separator. */
static const char *save_items_rest(const char *path, const char *dir)
{
   size_t len = strlen(dir);
   if (!len || !save_items_path_prefix(path, dir))
      return NULL;
   if (dir[len - 1] == '/' || dir[len - 1] == '\\')
      return path + len;
   return (path[len] == '/' || path[len] == '\\') ? path + len + 1 : NULL;
}

/* The folder save_items_reserved() names that @path, inside @dir, is
 * in; NULL when none, or when the system directory is in that folder
 * and holds @path: its copies go where the system directory's do. */
static const char *save_items_reserved_in(const char *path,
      const char *dir)
{
   const char *sys = save_items_st.system_dir;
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
static bool save_items_backups_beside(const char *path)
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
   roots[0] = save_items_st.save_dir;
   roots[1] = save_items_st.state_dir;
   roots[2] = save_items_st.content_dir;
   roots[3] = save_items_st.system_dir;
   for (k = 0; k < ARRAY_SIZE(roots); k++)
      if (     save_items_root_holds(path, start, roots[k])
            && strlen(roots[k]) > root_len)
      {
         root_len = strlen(roots[k]);
         which    = (int)k;
      }
   return which < 0 || (which == 3 && !roots[0]);
}

/* The folder the frontend keeps that @path is in, as save_backups.c
 * writes its copies and records there: one the save root or the save
 * directory keeps, the "backups" folder of the savestate root or the
 * content's directory, or one beside a file under none of those. NULL
 * when none. */
static const char *save_items_kept_folder(const char *path)
{
   const char *kept;
   if (     (kept = save_items_reserved_in(path, save_items_st.save_dir))
         || (kept = save_items_reserved_in(path,
               save_items_st.savefile_dir)))
      return kept;
   if (     string_is_equal(save_items_reserved_in(path,
               save_items_st.state_dir), SAVE_BACKUPS_DIR)
         || string_is_equal(save_items_reserved_in(path,
               save_items_st.content_dir), SAVE_BACKUPS_DIR)
         || save_items_backups_beside(path))
      return SAVE_BACKUPS_DIR;
   return NULL;
}

/* Folder item @f holds @path: it is inside, and selected. */
static bool save_items_holds(const save_item_t *f, const char *path,
      char *buf)
{
   return   f->path && !save_items_kept_folder(path)
         && save_items_inside(path, f->path)
         && save_items_selects(f, path + strlen(f->path) + 1, buf);
}

/* The temps the frontend writes a file through, as save.c names them:
 * its own writes, then the autosave worker's. */
static const char *const save_items_temps[] = { ".tmp", ".auto.tmp", NULL };

/* Whether @path is item @f's file, or its folder holds it. */
static bool save_items_has_file(const save_item_t *f, const char *path,
      char *buf)
{
   if (f->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER)
      return save_items_holds(f, path, buf);
   return save_items_path_equal(f->path, path);
}

/* Whether item @f has @name, of @len characters, with one of @ends
 * added, as save_items_has_file() says: then @name names that file.
 * @buf as for save_items_match(). */
static bool save_items_holds_ends(const save_item_t *f, char *name,
      size_t len, const char *const *ends, char *buf)
{
   for (; *ends; ends++)
      if (     strlcpy(name + len, *ends, PATH_MAX_LENGTH - len)
               < PATH_MAX_LENGTH - len
            && save_items_has_file(f, name, buf))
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

static void save_items_check_content_file(save_items_check_t *c,
      save_items_set_t *set, unsigned i, const char *content)
{
   save_item_t *it = &set->items[i];
   if (!save_items_path_equal(it->path, content))
      return;
   save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"In content\"",
         "\"%s\": it is the content file, which a frontend never writes",
         it->path);
   it->left_out = true;
}

static void save_items_filter_legacy_path(save_item_t *it, const char *path)
{
   unsigned i, n;
   for (i = n = 0; it->legacy && it->legacy[i]; i++)
      if (save_items_path_equal(it->legacy[i], path))
         free(it->legacy[i]);
      else
         it->legacy[n++] = it->legacy[i];
   if (it->legacy)
      it->legacy[n] = NULL;
}

static bool save_items_foreign_source_name(const save_item_t *it, char *buf)
{
   if (     it->item.scope != RETRO_SAVE_SCOPE_OTHER_CONTENT
         || !save_items_foreign_source(it->item.game_key, buf, PATH_MAX_LENGTH))
      return false;
   save_items_tidy_path(buf);
   return true;
}

static void save_items_check_foreign_sources(save_items_check_t *c,
      save_items_set_t *set, unsigned i, char *buf)
{
   unsigned j;
   save_item_t *it = &set->items[i];
   for (j = 0; buf && !it->left_out && j < set->num_items; j++)
      if (save_items_foreign_source_name(&set->items[j], buf))
      {
         save_items_check_content_file(c, set, i, buf);
         if (!it->left_out)
            save_items_filter_legacy_path(it, buf);
      }
}

static void save_items_check_file_pair(save_items_check_t *c,
      save_items_set_t *set, unsigned i, unsigned j,
      const save_items_set_t *cur, char *buf, bool late)
{
   save_item_t *a = &set->items[i];
   save_item_t *b = &set->items[j];
   char *temp     = buf ? buf + 2 * PATH_MAX_LENGTH : NULL;
   bool fa        = save_items_frontend_owned(a);
   bool fb        = save_items_frontend_owned(b);
   const char *why;
   unsigned k;
   if (j == i || b->left_out || !b->path)
      return;
   if ((fa || fb) && save_items_path_equal(a->path, b->path))
   {
      bool a_loses;
      if (late)
         a_loses = true;
      else if (fa != fb)
         a_loses = fa;
      else if (save_items_held(set, i, cur) != save_items_held(set, j, cur))
         a_loses = save_items_held(set, j, cur);
      else
         a_loses = i > j;
      if (a_loses)
         save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_PATH,
               a->path, "the file of");
      else
         save_items_leave_file(c, set, j, i, RETRO_SAVE_FIELD_PATH,
               b->path, "the file of");
      return;
   }
   if (     fa && b->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
         && save_items_holds(b, a->path, buf))
   {
      save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_PATH,
            a->path, b->item.include || b->item.exclude
            ? "inside the folder and patterns of" : "inside the folder of");
      return;
   }
   if (     fa && temp
         && save_items_holds_ends(b, temp,
            strlcpy(temp, a->path, PATH_MAX_LENGTH), save_items_temps, buf))
   {
      why = b->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
         ? "inside the folder and patterns of" : "the file of";
      save_items_find(c, i, &a->item, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"Ownership\"",
            "\"%s\": the frontend writes it through \"%s\", %s "
            "item %u \"%s\", and a file has one writer", a->path,
            temp, why, j, save_items_id(&b->item));
      a->left_out = true;
      return;
   }
   if (     late && fb && temp
         && save_items_holds_ends(a, temp,
            strlcpy(temp, b->path, PATH_MAX_LENGTH), save_items_temps, buf))
   {
      save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_PATH,
            a->path, "a write temporary of");
      return;
   }
   for (k = 0; a->legacy && a->legacy[k];)
   {
      if (!save_items_path_equal(a->legacy[k], b->path))
         k++;
      else if (late)
      {
         unsigned n = k;
         free(a->legacy[k]);
         do
         {
            a->legacy[n] = a->legacy[n + 1];
         } while (a->legacy[n++]);
      }
      else
      {
         save_items_leave_file(c, set, i, j, RETRO_SAVE_FIELD_LEGACY_PATHS,
               a->legacy[k], "an earlier name is the file of");
         break;
      }
   }
}

/* Checks the resolved files: a frontend-owned item's is not the
 * content, nor another item's or inside its folder, and no item lists
 * another item's file among its earlier names. Of two items at one
 * file, the one that held it at the previous call, or a core-written
 * one, or else the first, keeps it. */
static void save_items_check_files(save_items_check_t *c,
      save_items_set_t *set, const save_items_set_t *cur,
      const struct save_items_paths *paths)
{
   unsigned i, j, k;
   char *buf  = (char*)malloc(3 * PATH_MAX_LENGTH);
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *a = &set->items[i];
      if (a->left_out || !save_items_frontend_owned(a))
         continue;
      if (paths->subsystem)
      {
         for (k = 0; !a->left_out && k < paths->subsystem->size; k++)
            save_items_check_content_file(c, set, i,
                  paths->subsystem->elems[k].data);
      }
      else
         save_items_check_content_file(c, set, i, paths->content);
      if (!a->left_out && a->item.scope == RETRO_SAVE_SCOPE_OTHER_CONTENT)
      {
         save_items_check_foreign_sources(c, set, i, buf);
         for (k = 0; !a->left_out && paths->subsystem_saves
               && k < paths->subsystem_saves->size; k++)
         {
            const char *owner = save_items_tidied(buf,
                  paths->subsystem_saves->elems[k].data);
            if (save_items_path_equal(a->path, owner))
            {
               save_items_find(c, i, &a->item, RETRO_SAVE_FIELD_PATH,
                     RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"Ownership\"",
                     "\"%s\": the subsystem owns this save", a->path);
               a->left_out = true;
            }
            else
               save_items_filter_legacy_path(a, owner);
         }
      }
   }
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *a = &set->items[i];
      for (j = 0; !a->left_out && a->path && j < set->num_items; j++)
         save_items_check_file_pair(c, set, i, j, cur, buf, false);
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

/* A kept item of @set, or an earlier set, retired legacy memory @mem. */
static bool save_items_memory_retired(const save_items_set_t *set,
      unsigned mem)
{
   unsigned k;
   for (k = 0; k < set->num_items; k++)
      if (!set->items[k].left_out && set->items[k].item.legacy_memory == mem)
         return true;
   for (k = 0; k < save_items_st.num_retired; k++)
      if (save_items_st.retired[k] == mem)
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

static void save_items_check_legacy_file(save_items_check_t *c,
      save_items_set_t *set, unsigned i, const char *names, const bool *live)
{
   unsigned mem;
   save_item_t *it = &set->items[i];
   for (mem = 0; names && mem < 2 && !it->left_out && it->path; mem++)
   {
      const char *name = names + mem * PATH_MAX_LENGTH;
      if (!save_items_path_equal(it->path, name))
         continue;
      /* Late checks have one issue slot, reserved for leaving the item out. */
      if (!c->fixed && it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB)
         save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
               RETRO_SAVE_VERDICT_IGNORED,
               "SET_SAVE_INTERFACE, \"Cross-core compatibility\"",
               "\"%s\": the frontend writes %s raw there, and a core "
               "never moves an existing raw file to a blob", name,
               mem ? "RETRO_MEMORY_RTC" : "RETRO_MEMORY_SAVE_RAM");
      if (save_items_memory_retired(set, mem))
         continue;
      /* Without that memory the frontend writes no file there. */
      if (!live[mem])
         it->legacy_unreported |= 1 << mem;
      else
         save_items_leave_legacy(c, set, i, mem, name);
   }
}

/* The legacy memories the kept items retire: known ones, one item
 * each, and each written by its item. */
static void save_items_check_legacy(save_items_check_t *c,
      save_items_set_t *set, const struct save_items_paths *paths)
{
   unsigned i, j;
   char *owned_names = NULL;
   const char *names = set->legacy_names;
   if (!names)
      names = owned_names = save_items_legacy_names(paths);
   for (i = 0; names && i < set->num_items; i++)
      save_items_check_legacy_file(c, set, i, names, paths->legacy_live);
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
         bool listed     = string_is_equal_noncase(it->path, old);
         for (n = 0; !listed && it->legacy && it->legacy[n]; n++)
            listed = string_is_equal_noncase(it->legacy[n], old);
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
   free(owned_names);
}

/* Whether folder item @f holds legacy file @name or its write temp:
 * then @buf, of three PATH_MAX_LENGTH parts, names it. */
static bool save_items_holds_legacy(const save_item_t *f, const char *name,
      char *buf)
{
   static const char *const ends[] = { "", ".tmp", NULL };
   return save_items_holds_ends(f, buf, strlcpy(buf, name, PATH_MAX_LENGTH),
         ends, buf + PATH_MAX_LENGTH);
}

/* Whether item @f has @base plus a slot and one of @ends, as
 * save_items_has_file() says: each of @forms, then the numbers @from
 * to 999, where the slot hotkeys wrap. Then @buf, of three
 * PATH_MAX_LENGTH parts, names it. */
static bool save_items_holds_slot(const save_item_t *f, const char *base,
      const char *const *forms, unsigned from, const char *const *ends,
      char *buf)
{
   unsigned k;
   size_t len;
   strlcpy(buf, base, PATH_MAX_LENGTH);
   save_items_tidy_path(buf);
   len = strlen(buf);
   if (     len + 16 >= PATH_MAX_LENGTH
         || !(f->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
            ? save_items_inside(buf, f->path)
             : save_items_path_prefix(f->path, buf)))
      return false;
   for (; *forms; forms++)
      if (save_items_holds_ends(f, buf,
            len + strlcpy(buf + len, *forms, PATH_MAX_LENGTH - len), ends,
            buf + PATH_MAX_LENGTH))
         return true;
   for (k = from; k <= 999; k++)
      if (save_items_holds_ends(f, buf, len + (size_t)snprintf(buf + len,
            PATH_MAX_LENGTH - len, "%u", k), ends, buf + PATH_MAX_LENGTH))
         return true;
   return false;
}

/* Whether item @f is, or its folder holds, a file the frontend writes
 * or reads for this content beside its .srm and .rtc: then @buf, as
 * for save_items_holds_slot(), names it, and the result says what for. */
static const char *save_items_holds_own(const save_item_t *f,
      const struct save_items_paths *paths, char *buf)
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
      if (save_items_holds_slot(f, paths->savestate, state_forms, 1,
            state_ends, buf))
         return "writes for savestates";
      if (save_items_holds_slot(f, paths->savestate, none, 0, entry_ends,
            buf))
         return "loads as an entry state";
   }
   if (     !string_is_empty(paths->replay)
         && save_items_holds_slot(f, paths->replay, bare, 0, bare, buf))
      return "writes for replays";
   if (     !string_is_empty(paths->disk_index)
         && save_items_holds_slot(f, paths->disk_index, bare, 1000,
            disk_ends, buf))
      return "writes for the disk index";
   return NULL;
}

static void save_items_check_own_file(save_items_check_t *c,
      save_item_t *it, unsigned i, const struct save_items_paths *paths,
      char *buf)
{
   const char *what = save_items_holds_own(it, paths, buf);
   if (!what)
      return;
   if (it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER)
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
               || !save_items_holds_legacy(it,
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
      if (!it->left_out)
         save_items_check_own_file(c, it, i, paths, buf);
   }
   free(names);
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
                  && save_items_holds_legacy(it, name, buf))
               name = buf;
            else if (!string_is_equal_noncase(it->path, name))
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
       if (     it->left_out || it->path || it->foreign_pending
             || (paths->foreign_saves_off && save_items_foreign_frontend(&it->item))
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
      if (!save_items_seen(&save_items_st.logged,
            &save_items_st.num_logged, buf))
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

/* Drops "." components and doubled separators past a leading "//",
 * ".." with the component before it, and a trailing separator, so one
 * file has one spelling. */
static void save_items_tidy_path(char *s)
{
   char *in   = s;
   char *out  = s;
   char *root;
   bool named = *s != '\0';
   if (*in == '/' || *in == '\\')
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
   if (out > s + 1 && (out[-1] == '/' || out[-1] == '\\'))
      out--;
   /* "x/.." names the directory it is in. */
   if (out == s && named)
      *out++ = '.';
   *out = '\0';
}

static const save_item_t *save_items_foreign_match(const save_item_t *it,
      const save_items_set_t *cur)
{
   unsigned j;
   const save_item_t *match = NULL;
   for (j = 0; cur && j < cur->num_items; j++)
   {
      const save_item_t *old = &cur->items[j];
      if (     old->left_out || old->foreign_pending || !old->path
            || !save_items_foreign_frontend(&old->item)
            || !string_is_equal(it->item.game_key, old->item.game_key)
            || !string_is_equal(it->item.path, old->item.path))
         continue;
      if (string_is_equal(it->item.id, old->item.id))
         return old;
      if (!match)
         match = old;
   }
   return match;
}

static void save_items_resolve_foreign(save_item_t *it,
      const struct save_items_paths *paths, const save_items_set_t *cur,
      char *buf)
{
   const char *dir  = paths->foreign_netplay
      ? paths->savefile_dir : paths->savefile_root;
   char *filename  = buf + PATH_MAX_LENGTH;
   size_t len, ext, n, k;
   const save_item_t *old;
   bool ok = true;
   if (paths->foreign_saves_off)
      return;
   if (string_is_empty(dir) && !paths->foreign_netplay)
   {
      if (     !save_items_foreign_stem(it->item.game_key, filename,
                   PATH_MAX_LENGTH, buf, PATH_MAX_LENGTH)
            || !path_is_absolute(buf))
         return;
      dir = buf;
   }
   else if (     string_is_empty(dir)
              || !save_items_foreign_stem(it->item.game_key, filename,
                   PATH_MAX_LENGTH, NULL, 0))
      return;
   len = strlen(filename);
   if (     len + 1 >= PATH_MAX_LENGTH
         || strlen(dir) >= PATH_MAX_LENGTH)
      return;
   filename[len++] = '.';
   if (     strlcpy(filename + len, it->item.path, PATH_MAX_LENGTH - len)
               >= PATH_MAX_LENGTH - len
         || fill_pathname_join(buf, dir, filename, PATH_MAX_LENGTH)
               >= PATH_MAX_LENGTH)
      return;
   save_items_tidy_path(buf);
   if (!(it->foreign_canonical = strdup(buf)))
      return;

   old = cur && cur->foreign_netplay == paths->foreign_netplay
      ? save_items_foreign_match(it, cur) : NULL;
   if (old && (!paths->foreign_netplay || string_is_equal(old->path, buf)))
   {
      it->path   = save_items_strdup(old->path, &ok);
      it->legacy = (char**)save_items_strv_dup(
            (const char *const *)old->legacy, &ok);
      if (!ok)
      {
         free(it->path);
         save_items_strv_free((const char *const *)it->legacy);
         it->path   = NULL;
         it->legacy = NULL;
      }
      return;
   }
   if (!paths->foreign_netplay && !paths->foreign_no_lookup)
   {
      it->foreign_pending = true;
      return;
   }
   if (!(it->path = strdup(buf)) || !it->item.legacy_paths)
      return;
   ext = strlen(buf) - strlen(it->item.path);
   for (n = 0; it->item.legacy_paths[n]; n++) { }
   if (!n || !(it->legacy = (char**)calloc(n + 1, sizeof(*it->legacy))))
      return;
   for (n = k = 0; it->item.legacy_paths[n]; n++)
      if (     strlcpy(buf + ext, it->item.legacy_paths[n],
                  PATH_MAX_LENGTH - ext) < PATH_MAX_LENGTH - ext
            && (it->legacy[k] = strdup(buf)))
         k++;
}

static void save_items_resolve_set(save_items_set_t *set,
      const struct save_items_paths *paths, const save_items_set_t *cur)
{
   unsigned i;
   char *buf = (char*)malloc(2 * PATH_MAX_LENGTH);
   if (!buf)
      RARCH_ERR("[SRAM] No memory to name save items.\n");
   for (i = 0; i < set->num_items; i++)
   {
      size_t len;
      save_item_t *it = &set->items[i];
      free(it->path);
      it->path        = NULL;
      if (it->left_out)
         continue;
      if (save_items_foreign_frontend(&it->item))
      {
         if (buf)
            save_items_resolve_foreign(it, paths, cur, buf);
         continue;
      }
      /* A cut name is another file. */
      if (     buf
            && (len = save_items_name(buf, &it->item, paths)) > 0
            && len < PATH_MAX_LENGTH)
      {
         save_items_tidy_path(buf);
         if (!(it->path = strdup(buf)))
            RARCH_ERR("[SRAM] No memory for the path of \"%s\".\n",
                  it->item.id);
      }
      save_items_strv_free((const char *const *)it->legacy);
      it->legacy      = buf
         ? save_items_resolve_legacy(&it->item, paths, buf) : NULL;
   }
   free(buf);
}

static size_t RETRO_CALLCONV save_items_get_path(unsigned item,
      char *buf, size_t len)
{
   const save_items_set_t *set = save_items_st.current;
   const char *path;
   if (!set || item >= set->num_items || !(path = set->items[item].path))
      return 0;
   if (!buf || !len)
      return strlen(path);
   return strlcpy(buf, path, len);
}

static void RETRO_CALLCONV save_items_notify(unsigned event, unsigned item)
{
   save_items_set_t *set = save_items_st.current;
   if (!set || item >= set->num_items || set->items[item].left_out)
      return;
   if (event == RETRO_SAVE_EVENT_CONTENTS_CHANGED)
      set->items[item].changed = true;
   else if (event == RETRO_SAVE_EVENT_ENTRIES_CHANGED)
      set->items[item].entries_valid = false;
}

static void RETRO_CALLCONV save_items_notify_secondary(unsigned event,
      unsigned item)
{
   (void)event;
   (void)item;
}

static unsigned RETRO_CALLCONV save_items_get_issues(
      const struct retro_save_issue **issues)
{
   if (issues)
      *issues = save_items_st.issues;
   return save_items_st.num_issues;
}

/* The secondary instance's findings are not listed. */
static unsigned RETRO_CALLCONV save_items_get_no_issues(
      const struct retro_save_issue **issues)
{
   if (issues)
      *issues = NULL;
   return 0;
}

bool save_items_get_frontend_interface(
      struct retro_save_frontend_interface *fi, unsigned instance,
      unsigned compression)
{
   if (!fi)
      return true;
   if (!fi->interface_version)
      return false;
   if (fi->interface_version > SAVE_ITEMS_INTERFACE_VERSION)
      fi->interface_version = SAVE_ITEMS_INTERFACE_VERSION;
   fi->instance          = instance;
   fi->storage_kinds    &= SAVE_ITEMS_STORAGE_KINDS;
   fi->item_flags       &= SAVE_ITEMS_ITEM_FLAGS;
   fi->features         &= SAVE_ITEMS_FEATURES;
   if (instance == RETRO_SAVE_INSTANCE_PRIMARY)
   {
      save_items_st.features    = fi->features;
      save_items_st.compression = compression;
      save_items_st.asked       = true;
      save_items_st.read_only   = false;
   }
   else if (instance == RETRO_SAVE_INSTANCE_READ_ONLY)
      save_items_st.read_only   = true;
   fi->get_path          = save_items_get_path;
   fi->notify            = instance == RETRO_SAVE_INSTANCE_PRIMARY
      ? save_items_notify : save_items_notify_secondary;
   fi->get_issues        = instance == RETRO_SAVE_INSTANCE_PRIMARY
      ? save_items_get_issues : save_items_get_no_issues;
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

bool save_items_tag_valid(const char *tag)
{
   const char *c;
   bool colon = false;
   bool word  = false;
   if (!tag)
      return false;
   for (c = tag; *c; c++)
   {
      if (save_items_safe_char(*c))
         word = true;
      else if (*c == ':' && !colon && word)
      {
         colon = true;
         word  = false;
      }
      else if (*c == '+' && colon && word)
         word = false;
      else
         return false;
   }
   return colon && word;
}

unsigned save_items_compare(const char *from, unsigned from_version,
      const char *to, unsigned to_version, const char *const *accepts)
{
   if (!save_items_tag_valid(from))
      return SAVE_ITEMS_COMPARE_UNKNOWN;
   if (!save_items_tag_valid(to))
      to = NULL;
   if (to)
   {
      if (string_is_equal(from, to))
         return (from_version && to_version && from_version != to_version)
            ? SAVE_ITEMS_COMPARE_UNKNOWN : SAVE_ITEMS_COMPARE_VERIFIED;
      if (!save_items_tags_unrelated(from, to))
         return SAVE_ITEMS_COMPARE_VERIFIED;
   }
   if (accepts)
   {
      for (; *accepts; accepts++)
         if (     save_items_tag_valid(*accepts)
               && !save_items_tags_unrelated(*accepts, from))
            return SAVE_ITEMS_COMPARE_VERIFIED;
   }
   return to ? SAVE_ITEMS_COMPARE_MISMATCH : SAVE_ITEMS_COMPARE_UNKNOWN;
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

static void save_items_retire(unsigned memory_type)
{
   unsigned i;
   unsigned *list;
   if (memory_type == RETRO_SAVE_NO_LEGACY_MEMORY)
      return;
   for (i = 0; i < save_items_st.num_retired; i++)
      if (save_items_st.retired[i] == memory_type)
         return;
   if (!(list = (unsigned*)realloc(save_items_st.retired,
               (save_items_st.num_retired + 1) * sizeof(*list))))
   {
      RARCH_ERR("[SRAM] No memory to keep a save memory retired.\n");
      return;
   }
   list[save_items_st.num_retired++] = memory_type;
   save_items_st.retired             = list;
}

/* Fires FAILED for every pending request left in @set and keeps
 * save_items_st.requests exact before any callback runs. */
static void save_items_fail_requests(save_items_set_t *set)
{
   unsigned i;
   if (!set || !save_items_st.requests)
      return;
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *it = &set->items[i];
      if (it->request_op == SAVE_ITEMS_NONE)
         continue;
      save_items_st.requests--;
      if (!it->request_done)
      {
         it->request_op   = SAVE_ITEMS_NONE;
         it->request_user = NULL;
      }
   }
   for (i = 0; i < set->num_items; i++)
   {
      save_item_t *it = &set->items[i];
      unsigned op     = it->request_op;
      save_items_done_t done;
      void *user;
      if (op == SAVE_ITEMS_NONE)
         continue;
      done             = it->request_done;
      user             = it->request_user;
      it->request_op   = SAVE_ITEMS_NONE;
      it->request_done = NULL;
      it->request_user = NULL;
      done(it->item.id, op, RETRO_SAVE_RESULT_FAILED, user);
   }
}

/* A refusal ends the current set as a replacement would: it becomes
 * previous, read during this call only, and every legacy memory goes
 * back to the frontend's own saving. Frees @set. */
static bool save_items_refuse(save_items_set_t *set)
{
   save_items_set_t *cur = save_items_st.current;
   save_items_set_free(set);
   free(save_items_st.retired);
   save_items_st.retired     = NULL;
   save_items_st.num_retired = 0;
   save_items_set_free(save_items_st.previous);
   save_items_st.previous = NULL;
   save_items_st.current  = NULL;
   save_items_st.refused  = true;
   save_items_st.dropped  = cur != NULL;
   save_items_st.registrations++;
   if (cur)
   {
      unsigned reg = save_items_st.registrations;
      save_items_fail_requests(cur);
      if (     save_items_st.registrations == reg
            && !save_items_st.current
            && !save_items_st.previous)
         save_items_st.previous = cur;
      else
         save_items_set_free(cur);
   }
   return false;
}

static size_t save_items_head_size(const struct retro_save_item *item)
{
   unsigned k;
   size_t len = 0;
   for (k = 0; k < item->num_segments; k++)
      len += item->segments[k].size;
   return len;
}

/* A re-registration that cuts a buffer keeps the cut bytes in front of
 * its tail. @old's segments stand only during this SET call. False
 * when there is no memory for them. */
static bool save_items_keep_cut(save_item_t *it, const save_item_t *old)
{
   unsigned k;
   unsigned char *tail;
   size_t off = 0;
   size_t own = save_items_head_size(&it->item);
   size_t had = save_items_head_size(&old->item);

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
   bool unload_writes = false;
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
      char line[256];
      snprintf(line, sizeof(line), "%s: items flagged UNLOAD_WRITES are "
            "read after retro_unload_game returns, so a core keeps them "
            "until retro_deinit. See libretro.h, SET_SAVE_INTERFACE, "
            "\"Ordering at unload\".", core);
      if (!save_items_seen(&save_items_st.logged,
            &save_items_st.num_logged, line))
         RARCH_LOG("[SRAM] %s\n", line);
   }
}

/* @dir, or the directory of file @in when @dir is empty, tidied into
 * @s of PATH_MAX_LENGTH; NULL when neither is known. */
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
   save_items_tidy_path(s);
   return *s ? s : NULL;
}

/* @dir, as save_items_dir() takes it, into @s. */
static void save_items_keep_dir(char **s, const char *dir, const char *in,
      char *buf)
{
   free(*s);
   *s = NULL;
   if (save_items_dir(buf, dir, in))
      *s = strdup(buf);
}

/* Keeps the directories save_items_kept_folder() tests, as
 * save_backups.c takes its roots: the save root is the content's
 * directory when it is empty. */
static void save_items_set_dirs(const struct save_items_paths *paths)
{
   char *buf = (char*)malloc(PATH_MAX_LENGTH);
   save_items_keep_dir(&save_items_st.save_dir, paths->save_root,
         paths->content, buf);
   save_items_keep_dir(&save_items_st.savefile_dir, paths->savefile_dir,
         NULL, buf);
   save_items_keep_dir(&save_items_st.state_dir, paths->state_root, NULL,
         buf);
   save_items_keep_dir(&save_items_st.content_dir, NULL, paths->content,
         buf);
   save_items_keep_dir(&save_items_st.system_dir, paths->system_dir, NULL,
         buf);
   free(buf);
}

/* Leaves out an item whose file is in a folder the frontend keeps in
 * the save root, or in the save directory, whatever its root. A folder
 * at one of those two that is not the directory of its own root, as ""
 * is, is checked as one there. */
static void save_items_check_kept_item(save_items_check_t *c,
      save_item_t *it, unsigned i, char *buf)
{
   bool foreign = save_items_foreign_frontend(&it->item);
   const char *dir = save_items_st.savefile_dir;
   const char *reserved;
   if (it->left_out || !it->path)
      return;
   if (foreign)
      reserved = save_items_kept_folder(it->path);
   else if (!(reserved = save_items_reserved_in(it->path,
             save_items_st.save_dir)))
      reserved = save_items_reserved_in(it->path, dir);
   if (reserved)
   {
      save_items_find(c, i, &it->item, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT,
            "SET_SAVE_INTERFACE, \"Frontend-owned files\"",
            "\"%s\": the save directory's \"%s\" folder is kept for "
            "the frontend's own files", foreign ? it->path : it->item.path,
            reserved);
      it->left_out = true;
   }
   else if (buf
         && it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
         && (   string_is_equal_noncase(it->path, save_items_st.save_dir)
             || string_is_equal_noncase(it->path, dir))
         && !save_items_names_own_root(&it->item, buf))
   {
      c->left = false;
      save_items_check_root_folder(c, i, &it->item);
      it->left_out = c->left;
   }
}

static void save_items_check_kept(save_items_check_t *c,
      save_items_set_t *set)
{
   unsigned i;
   char *buf = (char*)malloc(PATH_MAX_LENGTH);
   for (i = 0; i < set->num_items; i++)
      save_items_check_kept_item(c, &set->items[i], i, buf);
   free(buf);
}

/* The resolver can return after registration's borrowed paths expire. */
static bool save_items_keep_foreign_paths(save_items_set_t *set,
      const struct save_items_paths *paths)
{
   bool ok = true;
   size_t n, i, k;
   set->savestate  = save_items_strdup(paths->savestate, &ok);
   set->replay     = save_items_strdup(paths->replay, &ok);
   set->disk_index = save_items_strdup(paths->disk_index, &ok);
   if (!paths->subsystem && !string_is_empty(paths->savefile))
   {
      if (!(set->legacy_names = save_items_legacy_names(paths)))
         return false;
      for (i = 0; i < ARRAY_SIZE(set->legacy_live); i++)
         set->legacy_live[i] = paths->legacy_live[i];
   }
   n = paths->subsystem ? paths->subsystem->size : (size_t)(paths->content != NULL);
   if (!n)
      return ok;
   if (!(set->contents = (char**)calloc(n + 1, sizeof(*set->contents))))
      return false;
   for (i = k = 0; ok && i < n; i++)
   {
      const char *content = paths->subsystem
         ? paths->subsystem->elems[i].data : paths->content;
      if ((set->contents[k] = save_items_strdup(content, &ok)))
         save_items_tidy_path(set->contents[k++]);
   }
   return ok;
}

static void save_items_discard_paths(save_item_t *it)
{
   free(it->path);
   free(it->foreign_canonical);
   save_items_strv_free((const char *const *)it->legacy);
   it->path               = NULL;
   it->foreign_canonical  = NULL;
   it->legacy             = NULL;
   it->foreign_pending    = false;
   it->foreign_ambiguous  = false;
   it->item.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
}

static bool save_items_redirectable(const save_item_t *it, bool saves_off)
{
   if (     it->left_out
         || (   it->item.storage != RETRO_SAVE_STORAGE_CORE_FILE
             && it->item.storage != RETRO_SAVE_STORAGE_CORE_FOLDER))
      return false;
   if (saves_off)
      return true;
   return   it->item.root == RETRO_SAVE_ROOT_SYSTEM_DIR
         || it->item.root == RETRO_SAVE_ROOT_CONTENT_DIR
         || it->item.root == RETRO_SAVE_ROOT_ABSOLUTE;
}

bool save_items_register(const struct retro_save_interface *iface,
      const struct save_items_paths *paths)
{
   unsigned i, j;
   save_items_check_t c;
   save_items_set_t *set;
   save_items_set_t *cur = save_items_st.current;

   memset(&c, 0, sizeof(c));
   c.core                = paths->core;
   save_items_st.refused = false;
   if (     !string_is_empty(paths->core)
         && !string_is_equal(paths->core, save_items_st.core))
   {
      free(save_items_st.core);
      save_items_st.core = strdup(paths->core);
   }
   save_items_st.dropped = false;
   if (!save_items_check_call(&c, iface))
   {
      save_items_check_end(&c);
      return save_items_refuse(NULL);
   }
   if (!(set = (save_items_set_t*)calloc(1, sizeof(*set))))
   {
      RARCH_ERR("[SRAM] No memory for save items.\n");
      save_items_check_end(&c);
      return save_items_refuse(NULL);
   }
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
      return save_items_refuse(NULL);
   }
   set->num_items = iface->num_items;
   set->foreign_netplay = paths->foreign_netplay;

   for (i = 0; i < set->num_items; i++)
   {
      struct retro_save_item src;
      save_items_read_item(&src, iface, i);
      set->items[i].prev       = SAVE_ITEMS_NONE;
      set->items[i].next       = SAVE_ITEMS_NONE;
      set->items[i].request_op = SAVE_ITEMS_NONE;
      if (!save_items_copy_item(&set->items[i].item, &src))
      {
         RARCH_ERR("[SRAM] No memory for save items.\n");
         save_items_check_end(&c);
         return save_items_refuse(set);
      }
      save_items_check_item(&c, iface, set, i, &src, paths);
   }

   save_items_set_dirs(paths);
   save_items_resolve_set(set, paths, cur);
   for (i = 0; i < set->num_items; i++)
      if (set->items[i].foreign_pending)
      {
         if (!save_items_keep_foreign_paths(set, paths))
         {
            RARCH_ERR("[SRAM] No memory to keep paths for foreign save items.\n");
            save_items_check_end(&c);
            return save_items_refuse(set);
         }
         break;
      }
   save_items_check_kept(&c, set);
   save_items_check_unnamed(&c, set, paths);
   save_items_check_files(&c, set, cur, paths);
   save_items_check_legacy(&c, set, paths);
   save_items_check_frontend_files(&c, set, paths);
   save_items_check_given_back(&c, set, paths);
   for (i = 0; !set->legacy_names && i < set->num_items; i++)
      if (!set->items[i].left_out && set->items[i].legacy_unreported)
      {
         set->legacy_names = save_items_legacy_names(paths);
         break;
      }
   if (c.refused)
   {
      save_items_check_end(&c);
      return save_items_refuse(set);
   }

   /* Described only: no file, and it retires nothing. */
   for (i = 0; i < set->num_items; i++)
      if (set->items[i].left_out)
         save_items_discard_paths(&set->items[i]);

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
                  save_items_retire(cur->items[j].item.legacy_memory);
                  break;
               }
               set->items[i].prev = j;
               cur->items[j].next = i;
               if (cur->items[j].request_op != SAVE_ITEMS_NONE && set->iface.get_result)
               {
                  set->items[i].request_op   = cur->items[j].request_op;
                  set->items[i].request_done = cur->items[j].request_done;
                  set->items[i].request_user = cur->items[j].request_user;
                  cur->items[j].request_op   = SAVE_ITEMS_NONE;
                  cur->items[j].request_done = NULL;
                  cur->items[j].request_user = NULL;
               }
               if (     cur->items[j].changed
                     && set->items[i].item.storage == cur->items[j].item.storage
                     && string_is_equal(set->items[i].path, cur->items[j].path))
                  set->items[i].changed = true;
               if (     save_items_redirectable(&set->items[i],
                           save_items_st.redirect_saves_off)
                     && set->items[i].item.storage == cur->items[j].item.storage
                     && string_is_equal(set->items[i].path, cur->items[j].path)
                     && (   set->items[i].path
                         || string_is_equal(set->items[i].item.path,
                            cur->items[j].item.path)))
               {
                  set->items[i].redirect        = cur->items[j].redirect;
                  cur->items[j].redirect        = NULL;
                  set->items[i].redirect_warned = cur->items[j].redirect_warned;
               }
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
               if (set->iface.entries)
               {
                  /* Handles last until ENTRIES_CHANGED, not a SET. */
                  set->items[i].entries       = cur->items[j].entries;
                  set->items[i].num_entries   = cur->items[j].num_entries;
                  set->items[i].entries_valid = cur->items[j].entries_valid;
                  cur->items[j].entries       = NULL;
                  cur->items[j].num_entries   = 0;
                  cur->items[j].entries_valid = false;
               }
               break;
            }

   if (cur)
   {
      save_items_match_moves(set, cur);
      save_items_find_format_changes(&c, set, cur);
   }

   save_items_check_end(&c);
   save_items_issues_reserve(set);
   save_items_summary(paths->core, set, cur);
   save_items_set_free(save_items_st.previous);
   save_items_st.previous = NULL;
   save_items_st.current  = set;
   save_items_st.registrations++;
   if (cur)
   {
      save_items_fail_requests(cur);
      if (save_items_st.current == set && !save_items_st.previous)
         save_items_st.previous = cur;
      else
         save_items_set_free(cur);
   }
   return true;
}

bool save_items_has_foreign_pending(void)
{
   unsigned i;
   const save_items_set_t *set = save_items_st.current;
   for (i = 0; set && i < set->num_items; i++)
      if (!set->items[i].left_out && set->items[i].foreign_pending)
         return true;
   return false;
}

void save_items_clear_foreign_pending(unsigned idx)
{
   save_items_set_t *set = save_items_st.current;
   if (set && idx < set->num_items)
      set->items[idx].foreign_pending = false;
}

void save_items_mark_foreign_ambiguous(unsigned idx)
{
   save_items_set_t *set = save_items_st.current;
   if (set && idx < set->num_items && set->items[idx].foreign_pending)
   {
      set->items[idx].foreign_pending   = false;
      set->items[idx].foreign_ambiguous = true;
   }
}

static bool save_items_bind_foreign_path(unsigned idx,
      const char *resolved_path, const char *const *resolved_legacy,
      unsigned num_legacy, bool probe)
{
   unsigned i, n;
   unsigned unreported;
   char *buf;
   save_item_t *it;
   save_items_check_t c;
   struct save_items_paths paths;
   save_items_set_t *set = save_items_st.current;
   if (!set || idx >= set->num_items || (num_legacy && !resolved_legacy))
      return false;
   it = &set->items[idx];
   if (     it->left_out || it->path
         || !(it->foreign_pending || it->foreign_ambiguous))
      return false;
   unreported   = it->legacy_unreported;

   memset(&c, 0, sizeof(c));
   c.core       = save_items_st.core;
   c.issues     = save_items_st.issues;
   c.num_issues = save_items_st.num_issues;
   c.room       = save_items_st.issues_room;
   c.fixed      = true;
   c.probe      = probe;
   if (string_is_empty(resolved_path) || strlen(resolved_path) >= PATH_MAX_LENGTH)
   {
      save_items_find(&c, idx, &it->item, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
            "the resolved foreign path is empty or too long");
      it->left_out = true;
   }
#ifdef _WIN32
   else if (save_items_windows_drops_suffix(resolved_path))
   {
      save_items_find(&c, idx, &it->item, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT, NULL,
            "\"%s\": Windows drops trailing dots or spaces from its components",
            resolved_path);
      it->left_out = true;
   }
#endif
   else
   {
      buf = (char*)malloc(3 * PATH_MAX_LENGTH);
      if (!buf)
         return false;
      it->path = strdup(resolved_path);
      if (!it->path)
      {
         free(buf);
         return false;
      }
      save_items_tidy_path(it->path);
      save_items_check_kept_item(&c, it, idx, buf);
      for (i = 0; !it->left_out && set->contents && set->contents[i]; i++)
         save_items_check_content_file(&c, set, idx, set->contents[i]);
      if (!it->left_out)
      {
         memset(&paths, 0, sizeof(paths));
         paths.savestate   = set->savestate;
         paths.replay      = set->replay;
         paths.disk_index  = set->disk_index;
         save_items_check_own_file(&c, it, idx, &paths, buf);
      }
      if (!it->left_out && num_legacy && (size_t)num_legacy + 1 != 0)
      {
         it->legacy = (char**)calloc((size_t)num_legacy + 1, sizeof(*it->legacy));
         for (i = n = 0; it->legacy && i < num_legacy; i++)
            if (     !string_is_empty(resolved_legacy[i])
                  && strlen(resolved_legacy[i]) < PATH_MAX_LENGTH
                  && (it->legacy[n] = strdup(resolved_legacy[i])))
               save_items_tidy_path(it->legacy[n++]);
      }
      if (!it->left_out)
         save_items_check_foreign_sources(&c, set, idx, buf);
      for (i = 0; !it->left_out && i < set->num_items; i++)
         save_items_check_file_pair(&c, set, idx, i, NULL, buf, true);
      save_items_check_legacy_file(&c, set, idx, set->legacy_names,
            set->legacy_live);
      free(buf);
   }
   save_items_st.num_issues  = c.num_issues;
   save_items_st.issues_room = c.room;
   if (probe)
   {
      bool ok = !it->left_out;
      free(it->path);
      it->path              = NULL;
      it->legacy_unreported = unreported;
      it->left_out          = false;
      return ok;
   }
   if (it->left_out)
   {
      save_items_discard_paths(it);
      return false;
   }
   it->foreign_pending   = false;
   it->foreign_ambiguous = false;
   return true;
}

bool save_items_bind_foreign(unsigned idx, const char *resolved_path,
      const char *const *resolved_legacy, unsigned num_legacy)
{
   return save_items_bind_foreign_path(idx, resolved_path, resolved_legacy,
         num_legacy, false);
}

bool save_items_can_bind_foreign(unsigned idx, const char *resolved_path)
{
   return save_items_bind_foreign_path(idx, resolved_path, NULL, 0, true);
}

void save_items_reject_foreign_path(unsigned idx, const char *path,
      const char *owner)
{
   save_items_check_t c;
   save_item_t *it = &save_items_st.current->items[idx];
   if (path != it->path)
   {
      char **legacy = it->legacy;
      while (*legacy != path)
         legacy++;
      free(*legacy);
      for (; legacy[1]; legacy++)
         *legacy = legacy[1];
      *legacy = NULL;
      return;
   }
   memset(&c, 0, sizeof(c));
   c.core       = save_items_st.core;
   c.issues     = save_items_st.issues;
   c.num_issues = save_items_st.num_issues;
   c.room       = save_items_st.issues_room;
   c.fixed      = true;
   save_items_find(&c, idx, &it->item, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, "SET_SAVE_INTERFACE, \"Ownership\"",
         "\"%s\": it aliases the protected file \"%s\"", it->path, owner);
   save_items_st.num_issues  = c.num_issues;
   save_items_st.issues_room = c.room;
   it->left_out = true;
   save_items_discard_paths(it);
}

bool save_items_check_reported(unsigned i, const bool *live)
{
   unsigned mem;
   char *buf;
   save_items_check_t c;
   save_item_t *it;
   save_items_set_t *set = save_items_st.current;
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
   c.core       = save_items_st.core;
   c.issues     = save_items_st.issues;
   c.num_issues = save_items_st.num_issues;
   c.room       = save_items_st.issues_room;
   c.fixed      = true;
   buf          = (char*)malloc(3 * PATH_MAX_LENGTH);
   for (mem = 0; mem < 2 && !it->left_out; mem++)
      if (     (it->legacy_unreported & (1 << mem)) && live[mem]
            && !save_items_memory_retired(set, mem))
      {
         const char *name = set->legacy_names + mem * PATH_MAX_LENGTH;
         if (     it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER && buf
               && save_items_holds_legacy(it, name, buf))
            name = buf;
         save_items_leave_legacy(&c, set, i, mem, name);
      }
   free(buf);
   it->legacy_unreported     = 0;
   save_items_st.num_issues  = c.num_issues;
   save_items_st.issues_room = c.room;
   if (!it->left_out)
      return false;
   save_items_discard_paths(it);
   return true;
}

bool save_items_check(const struct retro_save_interface *iface,
      const char *core)
{
   unsigned i;
   save_items_check_t c;
   memset(&c, 0, sizeof(c));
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

void save_items_drop_previous(void)
{
   save_items_set_free(save_items_st.previous);
   save_items_st.previous = NULL;
   save_items_st.dropped  = false;
}

bool save_items_legacy_retired(unsigned memory_type)
{
   unsigned i;
   const save_items_set_t *set = save_items_st.current;
   if (memory_type == RETRO_SAVE_NO_LEGACY_MEMORY)
      return false;
   for (i = 0; set && i < set->num_items; i++)
      if (set->items[i].item.legacy_memory == memory_type)
         return true;
   for (i = 0; i < save_items_st.num_retired; i++)
      if (save_items_st.retired[i] == memory_type)
         return true;
   return false;
}

unsigned save_items_check_memory(unsigned memory_type, const char *path)
{
   unsigned i;
   char *buf;
   const save_items_set_t *set = save_items_st.current;
   unsigned held               = SAVE_ITEMS_NONE;
   if (     !set || string_is_empty(path)
         || save_items_legacy_retired(memory_type)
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
            ? save_items_holds(it, buf, buf + PATH_MAX_LENGTH)
            : string_is_equal_noncase(it->path, buf))
         held = i;
   }
   free(buf);
   if (held != SAVE_ITEMS_NONE)
      save_items_retire(memory_type);
   return held;
}

void save_items_unretire(unsigned memory_type)
{
   unsigned i;
   for (i = 0; i < save_items_st.num_retired; i++)
      if (save_items_st.retired[i] == memory_type)
      {
         save_items_st.retired[i] =
            save_items_st.retired[--save_items_st.num_retired];
         return;
      }
}

bool save_items_frontend_owned(const save_item_t *it)
{
   return it->path
      && (   it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER
          || it->item.storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB);
}

bool save_items_can_legacy_load(void)
{
   return save_items_st.current
      && save_items_st.current->iface.legacy_load
      && (save_items_st.features & RETRO_SAVE_FEATURE_LEGACY_LOAD) != 0;
}

bool save_items_take_refusal(void)
{
   if (!save_items_st.refused || save_items_st.refusal_shown)
      return false;
   save_items_st.refusal_shown = true;
   return true;
}

void save_items_check_caller(const char *core, bool other_thread)
{
   if (string_is_empty(core))
      core = "Core";
   if (!save_items_st.asked && !save_items_st.unasked_told)
   {
      save_items_st.unasked_told = true;
      RARCH_WARN("[SRAM] %s: SET_SAVE_INTERFACE came before "
            "GET_SAVE_FRONTEND_INTERFACE, which a core calls first to "
            "learn what this frontend takes. See libretro.h, "
            "GET_SAVE_FRONTEND_INTERFACE.\n", core);
   }
   if (other_thread && !save_items_st.thread_told)
   {
      save_items_st.thread_told = true;
      RARCH_WARN("[SRAM] %s: SET_SAVE_INTERFACE came from a thread other "
            "than the core's. See libretro.h, SET_SAVE_INTERFACE, "
            "\"Threads\".\n", core);
   }
}

void save_items_who(char *s, size_t len, const save_items_set_t *set,
      unsigned i)
{
   const struct retro_save_item *item = &set->items[i].item;
   const char *core = string_is_empty(save_items_st.core)
      ? "Core" : save_items_st.core;
   if (item->label)
      snprintf(s, len, "%s: save item %u \"%s\" (\"%s\")", core, i,
            save_items_id(item), item->label);
   else
      snprintf(s, len, "%s: save item %u \"%s\"", core, i,
            save_items_id(item));
}

const char *save_items_take_left_out(void)
{
   unsigned i;
   const save_items_set_t *set = save_items_st.current;
   for (i = 0; set && i < set->num_items; i++)
   {
      const struct retro_save_item *item = &set->items[i].item;
      if (     set->items[i].left_out
            && save_items_frontend_writes(item->storage)
            && !save_items_seen(&save_items_st.told, &save_items_st.num_told,
               item->id))
         return item->label ? item->label : item->id;
   }
   return NULL;
}

bool save_items_can_register(void)
{
   save_items_check_t c;
   unsigned room;
   struct retro_save_issue *grown;
   if (!save_items_st.callback)
      return true;
   /* The set registered stays: so does the room its first fill may
    * take. */
   room   = save_items_st.issues_room;
   memset(&c, 0, sizeof(c));
   c.core = save_items_st.core;
   save_items_find(&c, RETRO_SAVE_ISSUE_NO_ITEM, NULL,
         RETRO_SAVE_FIELD_NONE, RETRO_SAVE_VERDICT_REFUSED,
         "SET_SAVE_INTERFACE", "made from inside the core's %s(), which "
         "reads the current set; a core makes it from retro_run()",
         save_items_st.callback);
   save_items_check_end(&c);
   if (     room
         && (grown = (struct retro_save_issue*)realloc(save_items_st.issues,
            (save_items_st.num_issues + room) * sizeof(*grown))))
   {
      save_items_st.issues      = grown;
      save_items_st.issues_room = room;
   }
   return false;
}

void save_items_unloading(void)
{
   save_items_st.unloading = true;
}

void save_items_loading(void)
{
   save_items_st.unloading = false;
}

static void save_items_transfer_finish(unsigned result, bool tell_core);

void save_items_clear(void)
{
   save_items_set_t *cur = save_items_st.current;
   free(save_items_st.save_dir);
   free(save_items_st.redirect_dir);
   free(save_items_st.savefile_dir);
   free(save_items_st.state_dir);
   free(save_items_st.content_dir);
   free(save_items_st.system_dir);
   save_items_st.save_dir           = NULL;
   save_items_st.redirect_dir       = NULL;
   save_items_st.redirect_saves_off = false;
   save_items_st.read_only          = false;
   save_items_st.savefile_dir       = NULL;
   save_items_st.state_dir    = NULL;
   save_items_st.content_dir  = NULL;
   save_items_st.system_dir   = NULL;
   save_items_drop_previous();
   save_items_st.current       = NULL;
   free(save_items_st.retired);
   save_items_st.retired       = NULL;
   save_items_st.num_retired   = 0;
   save_items_st.features      = 0;
   save_items_st.event_pending = false;
   save_items_st.refused       = false;
   save_items_st.dropped       = false;
   save_items_st.refusal_shown = false;
   save_items_st.asked         = false;
   save_items_st.unasked_told  = false;
   save_items_st.thread_told   = false;
   save_items_st.unloading     = true;
   save_items_st.registrations++;
   free(save_items_st.core);
   save_items_st.core          = NULL;
   save_items_issues_free();
   save_items_strs_free(&save_items_st.logged, &save_items_st.num_logged);
   save_items_strs_free(&save_items_st.told, &save_items_st.num_told);
   if (cur)
   {
      save_items_fail_requests(cur);
      save_items_set_free(cur);
   }
   /* Past retro_unload_game(): nothing more is asked of the core. */
   save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, false);
}

unsigned save_items_find_id(const char *id)
{
   unsigned i;
   const save_items_set_t *set = save_items_st.current;
   if (!set || !id)
      return SAVE_ITEMS_NONE;
   for (i = 0; i < set->num_items; i++)
      if (!set->items[i].left_out && string_is_equal(set->items[i].item.id, id))
         return i;
   return SAVE_ITEMS_NONE;
}

bool save_items_can_request(unsigned i)
{
   const save_items_set_t *set = save_items_st.current;
   return   (save_items_st.features & RETRO_SAVE_FEATURE_REQUESTS) != 0
         && !save_items_st.read_only
         && set && i < set->num_items
         && !set->items[i].left_out
         && set->iface.request && set->iface.get_result
         && set->items[i].request_op == SAVE_ITEMS_NONE;
}

unsigned save_items_request(unsigned i, unsigned op,
      save_items_done_t done, void *user)
{
   unsigned res;
   const char *was;
   save_items_set_t *set = save_items_st.current;
   if (     !(save_items_st.features & RETRO_SAVE_FEATURE_REQUESTS)
         || save_items_st.read_only
         || !set || i >= set->num_items || set->items[i].left_out
         || !set->iface.request || !set->iface.get_result)
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   if (set->items[i].request_op != SAVE_ITEMS_NONE)
      return RETRO_SAVE_RESULT_REFUSED;
   was                    = save_items_st.callback;
   save_items_st.callback = "request";
   res                    = set->iface.request(i, op);
   save_items_st.callback = was;
   if (save_items_st.current != set)
      return res == RETRO_SAVE_RESULT_PENDING
         ? RETRO_SAVE_RESULT_FAILED : res;
   if (res == RETRO_SAVE_RESULT_PENDING)
   {
      save_item_t *it  = &set->items[i];
      it->request_op   = op;
      it->request_done = done;
      it->request_user = user;
      save_items_st.requests++;
   }
   return res;
}

void save_items_poll(void)
{
   unsigned i;
   save_items_set_t *set;
   if (!save_items_st.requests || !(set = save_items_st.current))
      return;
   for (i = 0; save_items_st.requests && save_items_st.current == set
         && i < set->num_items; i++)
   {
      save_item_t *it = &set->items[i];
      unsigned op     = it->request_op;
      unsigned res;
      const char *was;
      if (op == SAVE_ITEMS_NONE)
         continue;
      if (!set->iface.get_result)
         res = RETRO_SAVE_RESULT_FAILED;
      else
      {
         was                    = save_items_st.callback;
         save_items_st.callback = "get_result";
         res                    = set->iface.get_result(i, op);
         save_items_st.callback = was;
      }
      if (save_items_st.current != set)
         break;
      if (res != RETRO_SAVE_RESULT_PENDING)
      {
         const char *id         = it->item.id;
         save_items_done_t done = it->request_done;
         void *user             = it->request_user;
         it->request_op         = SAVE_ITEMS_NONE;
         it->request_done       = NULL;
         it->request_user       = NULL;
         save_items_st.requests--;
         if (done)
            done(id, op, res, user);
      }
   }
}

bool save_items_is_changed(unsigned i)
{
   const save_items_set_t *set = save_items_st.current;
   return set && i < set->num_items && !set->items[i].left_out
      && set->items[i].changed;
}

void save_items_clear_changed(unsigned i)
{
   save_items_set_t *set = save_items_st.current;
   if (set && i < set->num_items)
      set->items[i].changed = false;
}

static bool save_items_state_item_relevant(const save_item_t *it)
{
   const char *path;
   if (it->left_out || it->item.storage != RETRO_SAVE_STORAGE_CORE_FILE)
      return false;
   if (     it->item.state_relation != RETRO_SAVE_STATE_LOAD_OVERWRITES
         && it->item.state_relation != RETRO_SAVE_STATE_LOAD_WRITES_FILE)
      return false;
   path = !string_is_empty(it->redirect) ? it->redirect : it->path;
   return !string_is_empty(path);
}

static bool save_items_state_scope_restores(const save_item_t *it,
      bool block_sram_overwrite)
{
   switch (it->item.scope)
   {
      case RETRO_SAVE_SCOPE_SHARED:
      case RETRO_SAVE_SCOPE_ACCESSORY:
      case RETRO_SAVE_SCOPE_CONSOLE:
      case RETRO_SAVE_SCOPE_OTHER_CONTENT:
         return true;
      default:
         break;
   }
   return block_sram_overwrite;
}

void save_items_state_snapshots_free(struct save_item_state_entry *list,
      unsigned count)
{
   unsigned i;
   if (!list)
      return;
   for (i = 0; i < count; i++)
   {
      free(list[i].id);
      free(list[i].label);
      free(list[i].path);
   }
   free(list);
}

unsigned save_items_state_snapshots(struct save_item_state_entry **out,
      bool block_sram_overwrite)
{
   unsigned i, k;
   unsigned count = 0;
   const save_items_set_t *set;
   struct save_item_state_entry *list;

   if (!out)
      return 0;
   *out = NULL;
   if (     !(save_items_st.features & RETRO_SAVE_FEATURE_REQUESTS)
         || save_items_st.read_only
         || !(set = save_items_st.current)
         || !set->num_items)
      return 0;

   for (i = 0; i < set->num_items; i++)
      if (save_items_state_item_relevant(&set->items[i]))
         count++;
   if (!count)
      return 0;

   if (!(list = (struct save_item_state_entry*)calloc(count, sizeof(*list))))
      return 0;

   for (i = 0, k = 0; i < set->num_items && k < count; i++)
   {
      const save_item_t *it = &set->items[i];
      const char *id;
      const char *label;
      const char *path;
      if (!save_items_state_item_relevant(it))
         continue;
      path  = !string_is_empty(it->redirect) ? it->redirect : it->path;
      id    = !string_is_empty(it->item.id) ? it->item.id : "";
      label = !string_is_empty(it->item.label) ? it->item.label : id;
      list[k].id    = strdup(id);
      list[k].label = strdup(label);
      list[k].path  = strdup(path);
      if (!list[k].id || !list[k].label || !list[k].path)
      {
         save_items_state_snapshots_free(list, k + 1);
         return 0;
      }
      list[k].item_index  = i;
      list[k].restore     = save_items_state_scope_restores(it,
            block_sram_overwrite);
      list[k].writes_file =
         (it->item.state_relation == RETRO_SAVE_STATE_LOAD_WRITES_FILE);
      list[k].needs_flush =
         (it->item.write_timing != RETRO_SAVE_WRITE_THROUGH);
      list[k].can_reload  =
         (set->iface.request != NULL && set->iface.get_result != NULL);
      k++;
   }

   *out = list;
   return k;
}

static bool save_items_redirect_same_path(const char *a, const char *b)
{
   if (!a || !b)
      return a == b;
   for (; *a && *b; a++, b++)
   {
      unsigned char ca = (unsigned char)*a;
      unsigned char cb = (unsigned char)*b;
      if ((ca == '/' || ca == '\\') && (cb == '/' || cb == '\\'))
         continue;
      if (tolower(ca) != tolower(cb))
         return false;
   }
   return !*a && !*b;
}

static bool save_items_redirect_used(const save_items_set_t *set,
      unsigned skip, const char *dst)
{
   unsigned k;
   for (k = 0; k < set->num_items; k++)
   {
      const save_item_t *other;
      if (k == skip)
         continue;
      other = &set->items[k];
      if (     (other->redirect && save_items_redirect_same_path(other->redirect, dst))
            || (!other->left_out && other->path
               && save_items_redirect_same_path(other->path, dst)))
         return true;
   }
   return false;
}

static bool save_items_redirect_dest(const save_items_set_t *set, unsigned i,
      const char *dir, char *dst, size_t dst_len)
{
   const save_item_t *it = &set->items[i];
   const char *src       = it->path ? it->path : it->item.path;
   const char *raw_base  = !string_is_empty(src) ? path_basename(src) : NULL;
   char base[NAME_MAX_LENGTH];
   char ext[NAME_MAX_LENGTH];
   char cand[NAME_MAX_LENGTH];
   char suffix[32];
   size_t dir_len, max_name, base_len, ext_len;
   const char *dot;
   unsigned n;
   bool has_sep;
   char sep;

   if (string_is_empty(dir) || !dst || dst_len < 4)
      return false;
   sep = PATH_DEFAULT_SLASH_C();
   if (strchr(dir, '\\') && !strchr(dir, '/'))
      sep = '\\';
   else if (strchr(dir, '/'))
      sep = '/';
   dir_len = strlen(dir);
   has_sep = dir[dir_len - 1] == '/' || dir[dir_len - 1] == '\\';
   if (dir_len + (has_sep ? 0 : 1) + 2 > dst_len)
      return false;
   max_name = dst_len - 1 - dir_len - (has_sep ? 0 : 1);
   if (max_name >= NAME_MAX_LENGTH)
      max_name = NAME_MAX_LENGTH - 1;

   if (     string_is_empty(raw_base)
         || string_is_equal(raw_base, ".")
         || string_is_equal(raw_base, ".."))
      raw_base = !string_is_empty(it->item.id) ? it->item.id : "save";

   dot = strrchr(raw_base, '.');
   if (dot == raw_base)
      dot = NULL;
   if (dot && strlen(dot) < NAME_MAX_LENGTH - 16)
   {
      strlcpy(ext, dot, sizeof(ext));
      ext_len = strlen(ext);
      while (ext_len > 0 && (ext[ext_len - 1] == '.'
               || ext[ext_len - 1] == ' '))
         ext[--ext_len] = '\0';
      base_len = (size_t)(dot - raw_base);
   }
   else
   {
      ext[0]   = '\0';
      ext_len  = 0;
      base_len = strlen(raw_base);
   }

   if (base_len >= sizeof(base))
      base_len = sizeof(base) - 1;
   memcpy(base, raw_base, base_len);
   base[base_len] = '\0';

   for (n = 0; n < (unsigned)base_len; n++)
      if (base[n] == '/' || base[n] == '\\' || base[n] == ':')
         base[n] = '_';
   for (n = 0; n < (unsigned)ext_len; n++)
      if (ext[n] == '/' || ext[n] == '\\' || ext[n] == ':')
         ext[n] = '_';

   if (!ext_len)
   {
      while (base_len > 0 && (base[base_len - 1] == '.'
               || base[base_len - 1] == ' '))
         base[--base_len] = '\0';
      if (string_is_equal(base, ".") || string_is_equal(base, ".."))
         base_len = 0;
   }

   if (!base_len && !ext_len)
   {
      strlcpy(base, "save", sizeof(base));
      base_len = 4;
   }

   for (n = 1; n <= set->num_items * 2 + 2; n++)
   {
      size_t suf_len, avail, take;
      if (n == 1)
      {
         suffix[0] = '\0';
         suf_len   = 0;
      }
      else
      {
         snprintf(suffix, sizeof(suffix), "-%u", n);
         suf_len = strlen(suffix);
      }
      if (max_name < suf_len + ext_len + (base_len ? 1 : 0))
         return false;
      avail = max_name - suf_len - ext_len;
      take  = base_len < avail ? base_len : avail;
      memcpy(cand, base, take);
      memcpy(cand + take, suffix, suf_len);
      memcpy(cand + take + suf_len, ext, ext_len);
      cand[take + suf_len + ext_len] = '\0';

      if (n == 1 && !ext_len)
      {
         size_t clen = strlen(cand);
         while (clen > 0 && (cand[clen - 1] == '.' || cand[clen - 1] == ' '))
            cand[--clen] = '\0';
         if (!clen || string_is_equal(cand, ".") || string_is_equal(cand, ".."))
         {
            size_t flen = max_name < 4 ? max_name : 4;
            memcpy(cand, "save", flen);
            cand[flen] = '\0';
         }
      }

      if (     string_is_equal(cand, ".")
            || string_is_equal(cand, "..")
            || save_items_part_end_dropped(cand))
         continue;

      if (has_sep)
         snprintf(dst, dst_len, "%s%s", dir, cand);
      else
         snprintf(dst, dst_len, "%s%c%s", dir, sep, cand);
      if (!save_items_redirect_used(set, i, dst))
         return true;
   }
   return false;
}

static void save_items_redirect_apply(save_items_redirected_t cb, void *user)
{
   unsigned i;
   char *dst;
   save_items_set_t *set = save_items_st.current;
   bool saves_off        = save_items_st.redirect_saves_off;
   const char *dir       = save_items_st.redirect_dir;

   if (!set || save_items_st.read_only || (!saves_off && !dir))
      return;

   dst = !saves_off ? (char*)malloc(PATH_MAX_LENGTH) : NULL;
   for (i = 0; save_items_st.current == set && i < set->num_items; i++)
   {
      save_item_t *it  = &set->items[i];
      const char *name;
      const char *was;
      unsigned res;

      if (     !save_items_redirectable(it, saves_off)
            || it->redirect || it->redirect_warned)
         continue;

      name = !string_is_empty(it->item.label) ? it->item.label : it->item.id;
      if (saves_off)
      {
         it->redirect_warned = true;
         if (cb)
            cb(name, user);
         continue;
      }

      if (     !set->iface.redirect || !dst
            || !save_items_redirect_dest(set, i, dir, dst, PATH_MAX_LENGTH))
      {
         it->redirect_warned = true;
         if (cb)
            cb(name, user);
         continue;
      }

      was                    = save_items_st.callback;
      save_items_st.callback = "redirect";
      res                    = set->iface.redirect(i, dst);
      save_items_st.callback = was;
      if (save_items_st.current != set)
         break;

      if (res == RETRO_SAVE_RESULT_DONE)
      {
         if (!(it->redirect = strdup(dst)))
         {
            RARCH_ERR("[SRAM] No memory for redirected path of \"%s\".\n",
                  save_items_id(&it->item));
            it->redirect_warned = true;
            if (cb)
               cb(name, user);
         }
      }
      else
      {
         it->redirect_warned = true;
         if (cb)
            cb(name, user);
      }
   }
   free(dst);
}

void save_items_redirect_session(const char *dir, bool saves_off,
      save_items_redirected_t cb, void *user)
{
   char *tidied          = NULL;
   const char *new_dir   = NULL;
   save_items_set_t *cur = save_items_st.current;
   bool changed;

   if (!saves_off && !string_is_empty(dir))
   {
      tidied  = (char*)malloc(PATH_MAX_LENGTH);
      new_dir = tidied ? save_items_tidied(tidied, dir) : dir;
   }

   changed = save_items_st.redirect_saves_off != saves_off
      || !string_is_equal(save_items_st.redirect_dir, new_dir);

   if (changed)
   {
      unsigned i;
      free(save_items_st.redirect_dir);
      save_items_st.redirect_dir       = new_dir ? strdup(new_dir) : NULL;
      save_items_st.redirect_saves_off = saves_off;
      if (new_dir && !save_items_st.redirect_dir)
      {
         RARCH_ERR("[SRAM] No memory for session save redirect path.\n");
         save_items_st.redirect_saves_off = true;
      }
      for (i = 0; cur && i < cur->num_items; i++)
      {
         free(cur->items[i].redirect);
         cur->items[i].redirect        = NULL;
         cur->items[i].redirect_warned = false;
      }
   }
   free(tidied);

   if (!save_items_st.redirect_saves_off && !save_items_st.redirect_dir)
      return;

   save_items_redirect_apply(cb, user);
}

void save_items_redirect_new(save_items_redirected_t cb, void *user)
{
   save_items_redirect_apply(cb, user);
}

size_t save_items_blob_size(const save_items_set_t *set, unsigned i)
{
   size_t len;
   const char *was        = save_items_st.callback;
   save_items_st.callback = "blob_size";
   len                    = set->iface.blob_size(i);
   save_items_st.callback = was;
   return len;
}

static bool save_items_blob_save(const save_items_set_t *set, unsigned i,
      void *buf, size_t len)
{
   bool ok;
   const char *was        = save_items_st.callback;
   save_items_st.callback = "blob_save";
   ok                     = set->iface.blob_save(i, buf, len);
   save_items_st.callback = was;
   return ok;
}

uint64_t save_items_generation(const save_items_set_t *set, unsigned i)
{
   uint64_t gen;
   const char *was;
   if (!set->iface.get_generation)
      return 0;
   was                    = save_items_st.callback;
   save_items_st.callback = "get_generation";
   gen                    = set->iface.get_generation(i);
   save_items_st.callback = was;
   return gen;
}

bool save_items_can_snapshot(const save_items_set_t *set, unsigned i)
{
   bool ready;
   const char *was;
   if (!set->iface.can_snapshot)
      return true;
   was                    = save_items_st.callback;
   save_items_st.callback = "can_snapshot";
   ready                  = set->iface.can_snapshot(i);
   save_items_st.callback = was;
   return ready;
}

void save_items_frontend_event(unsigned event, uint64_t value)
{
   const save_items_set_t *set = save_items_st.current;
   if (!set || !set->iface.frontend_event)
      return;
   if (save_items_st.callback)
   {
      save_items_st.event         = event;
      save_items_st.event_value   = value;
      save_items_st.event_pending = true;
      return;
   }
   /* Newer than one still waiting */
   save_items_st.event_pending = false;
   if (event == RETRO_SAVE_FRONTEND_EVENT_COMPRESSION_CHANGED)
      save_items_st.compression = (unsigned)value;
   save_items_st.callback      = "frontend_event";
   set->iface.frontend_event(event, value);
   save_items_st.callback = NULL;
}

void save_items_ran(void)
{
   if (!save_items_st.event_pending || save_items_st.callback)
      return;
   save_items_st.event_pending = false;
   save_items_frontend_event(save_items_st.event,
         save_items_st.event_value);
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
   return save_items_head_size(&it->item) + it->tail_size;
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
      return set->iface.blob_load(i, buf, len);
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

void save_items_keep_tail(unsigned i, const void *buf, size_t len)
{
   size_t own;
   save_item_t *it;
   save_items_set_t *set = save_items_st.current;
   if (!set || i >= set->num_items)
      return;
   it = &set->items[i];
   save_items_drop_tail(i);
   if (it->item.storage != RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
      return;
   own = save_items_head_size(&it->item);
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

void save_items_drop_tail(unsigned i)
{
   save_items_set_t *set = save_items_st.current;
   if (!set || i >= set->num_items)
      return;
   free(set->items[i].tail);
   set->items[i].tail      = NULL;
   set->items[i].tail_size = 0;
}

void save_items_cut_tail(unsigned i, size_t at, size_t len)
{
   save_item_t *it;
   save_items_set_t *set = save_items_st.current;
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
      save_items_drop_tail(i);
}

size_t save_items_grow_from_tail(unsigned i, size_t from)
{
   unsigned k;
   size_t n;
   size_t off            = 0;
   save_items_set_t *set = save_items_st.current;
   save_item_t *it;
   if (!set || i >= set->num_items || !set->items[i].tail_size)
      return 0;
   it = &set->items[i];
   n  = save_items_head_size(&it->item);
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
      save_items_drop_tail(i);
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
static bool save_items_live(const char *path, bool core_only, bool exact)
{
   unsigned i;
   char *buf                   = NULL;
   char *tidied                = NULL;
   bool live                   = false;
   const save_items_set_t *set = save_items_st.current;
   if (!set || string_is_empty(path))
      return false;
   /* Spelled as item paths are; as given without the memory */
   if ((tidied = (char*)malloc(PATH_MAX_LENGTH)))
   {
      strlcpy(tidied, path, PATH_MAX_LENGTH);
      save_items_tidy_path(tidied);
      path = tidied;
   }
   for (i = 0; !live && i < set->num_items; i++)
   {
      size_t len;
      const save_item_t *it = &set->items[i];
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
            live =    string_is_equal_case_insensitive(it->path, path)
                   && !(exact
                      && SAVE_ITEMS_CASE_APART(it->path, path, strlen(path)));
            break;
         case RETRO_SAVE_STORAGE_CORE_FOLDER:
            /* The folder, and the files in it its patterns select;
             * without memory to match, every file. */
            len = strlen(it->path);
            if (     !len || save_items_kept_folder(path)
                  || !string_starts_with_case_insensitive(path, it->path)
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

bool save_items_path_is_live(const char *path)
{
   return save_items_live(path, false, false);
}

bool save_items_core_written_live(const char *path)
{
   return save_items_live(path, true, false);
}

bool save_items_core_written_file(const char *path)
{
   return save_items_live(path, true, true);
}

bool save_items_can_entries(void)
{
   return save_items_st.current
      && save_items_st.current->iface.entries
      && (save_items_st.features & RETRO_SAVE_FEATURE_ENTRIES) != 0;
}

bool save_items_in_archive(const save_item_t *it)
{
   return it && it->item.storage == RETRO_SAVE_STORAGE_IN_CONTENT
      && it->path
      && path_contains_compressed_file(it->path);
}

/* Entry @i of the core's array, read at its stride, strings copied. */
static bool save_items_entry_copy(struct retro_save_entry *dst,
      const struct retro_save_entry *list, size_t stride, unsigned i)
{
   bool ok     = true;
   size_t size = stride < sizeof(*dst) ? stride : sizeof(*dst);
   memset(dst, 0, sizeof(*dst));
   memcpy(dst, (const unsigned char*)list + (size_t)i * stride, size);
   dst->handle  = save_items_strdup(dst->handle,  &ok);
   dst->title   = save_items_strdup(dst->title,   &ok);
   dst->detail  = save_items_strdup(dst->detail,  &ok);
   dst->game_id = save_items_strdup(dst->game_id, &ok);
   dst->version = save_items_strdup(dst->version, &ok);
   if (!dst->num_files)
      dst->num_files = 1;
   return ok;
}

unsigned save_items_entries_list(unsigned item,
      const struct retro_save_entry **entries, unsigned *count)
{
   unsigned i;
   unsigned n                           = 0;
   const struct retro_save_entry *list  = NULL;
   struct retro_save_entry *copy        = NULL;
   save_items_set_t *set                = save_items_st.current;
   save_item_t *it;

   if (entries)
      *entries = NULL;
   if (count)
      *count   = 0;
   if (!entries || !count)
      return RETRO_SAVE_RESULT_FAILED;
   if (     !save_items_can_entries() || item >= set->num_items
         || set->items[item].left_out)
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   it = &set->items[item];
   if (!it->entries_valid)
   {
      const char *was        = save_items_st.callback;
      unsigned result;
      save_items_st.callback = "entries.list";
      result                 = set->entries.list(item, &list, &n);
      save_items_st.callback = was;
      /* A registration inside list() replaced the set. */
      if (set != save_items_st.current)
         return RETRO_SAVE_RESULT_PENDING;
      if (result != RETRO_SAVE_RESULT_DONE)
         return result;
      if (     n > SAVE_ITEMS_MAX_ENTRIES
            || (n && (!list || !(copy = (struct retro_save_entry*)
                     calloc(n, sizeof(*copy))))))
         return RETRO_SAVE_RESULT_FAILED;
      for (i = 0; i < n; i++)
      {
         if (!save_items_entry_copy(&copy[i], list,
                  set->entries.entry_size, i))
            break;
         if (!copy[i].handle)
         {
            RARCH_ERR("[SRAM] Entries of \"%s\" refused: "
                  "an entry has no handle.\n", it->item.id);
            break;
         }
      }
      if (i < n)
      {
         save_items_entries_free(copy, n);
         return RETRO_SAVE_RESULT_FAILED;
      }
      save_items_entries_free(it->entries, it->num_entries);
      it->entries       = copy;
      it->num_entries   = n;
      it->entries_valid = true;
   }
   *entries = it->entries;
   *count   = it->num_entries;
   return RETRO_SAVE_RESULT_DONE;
}

/* Entry @entry of @item's list while its handles last, else NULL. */
static const struct retro_save_entry *save_items_entry(unsigned item,
      unsigned entry)
{
   const save_items_set_t *set = save_items_st.current;
   if (     !save_items_can_entries()
         || item >= set->num_items
         || set->items[item].left_out
         || !set->items[item].entries_valid
         || entry >= set->items[item].num_entries)
      return NULL;
   return &set->items[item].entries[entry];
}

bool save_items_entry_icon(unsigned item, unsigned entry,
      struct retro_save_icon *icon)
{
   const struct retro_save_entry *e;
   const save_items_set_t *set;
   const char *was;
   bool ok;
   if (!icon)
      return false;
   memset(icon, 0, sizeof(*icon));
   e   = save_items_entry(item, entry);
   set = save_items_st.current;
   if (!e || !set->entries.get_icon)
      return false;
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.get_icon";
   ok                     = set->entries.get_icon(item, e->handle, icon);
   save_items_st.callback = was;
   if (!ok || !icon->pixels || !icon->width || !icon->height || !icon->frames)
   {
      memset(icon, 0, sizeof(*icon));
      return false;
   }
   return true;
}

unsigned save_items_entry_remove(unsigned item, unsigned entry)
{
   unsigned k, result;
   char *id;
   const char *was;
   save_items_set_t *set            = save_items_st.current;
   const struct retro_save_entry *e = save_items_entry(item, entry);

   if (     !save_items_can_entries() || item >= set->num_items
         || set->items[item].left_out || !set->entries.remove)
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   if (     save_items_st.read_only
         || !e || e->kind == RETRO_SAVE_ENTRY_KIND_SYSTEM)
      return RETRO_SAVE_RESULT_REFUSED;
   if (!(id = strdup(set->items[item].item.id)))
      return RETRO_SAVE_RESULT_FAILED;
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.remove";
   result                 = set->entries.remove(item, e->handle);
   save_items_st.callback = was;
   /* The copy's handles may be gone either way. */
   if ((k = save_items_find_id(id)) != SAVE_ITEMS_NONE)
      save_items_st.current->items[k].entries_valid = false;
   free(id);
   return result;
}

static void save_items_files_free(save_items_file_t *files, unsigned n)
{
   unsigned i;
   if (!files)
      return;
   for (i = 0; i < n; i++)
   {
      free(files[i].name);
      free(files[i].data);
   }
   free(files);
}

static struct save_items_transfer *save_items_transfer_new(
      const save_items_set_t *set, unsigned item, unsigned kind,
      save_items_transfer_done_t done)
{
   struct save_items_transfer *t = (struct save_items_transfer*)
      calloc(1, sizeof(*t));
   if (!t)
      return NULL;
   if (!(t->id = strdup(set->items[item].item.id)))
   {
      free(t);
      return NULL;
   }
   t->entries = set->entries;
   t->kind    = kind;
   t->done    = done;
   return t;
}

static void save_items_transfer_free(struct save_items_transfer *t)
{
   save_items_files_free(t->files, t->num_files);
   free(t->id);
   free(t);
}

/* A *_begin() refusal; DONE or PENDING with no handle is none. */
static unsigned save_items_begin_refused(unsigned why)
{
   if (why == RETRO_SAVE_RESULT_DONE || why == RETRO_SAVE_RESULT_PENDING)
      return RETRO_SAVE_RESULT_FAILED;
   return why;
}

/* An answer given before the transfer started, told at once. */
static unsigned save_items_transfer_refused(struct save_items_transfer *t,
      const char *id, unsigned kind, unsigned result,
      save_items_transfer_done_t done)
{
   if (done)
      done(t ? t->id : id, kind, result, NULL, 0);
   if (t)
      save_items_transfer_free(t);
   return result;
}

/* Ends the transfer in flight: committed through transfer_end() when
 * @result is DONE, whose answer is then the result. */
static void save_items_transfer_finish(unsigned result, bool tell_core)
{
   bool files;
   struct save_items_transfer *t = save_items_st.transfer;
   if (!t)
      return;
   save_items_st.transfer = NULL;
   if (tell_core)
   {
      const char *was        = save_items_st.callback;
      unsigned end;
      save_items_st.callback = "entries.transfer_end";
      end                    = t->entries.transfer_end(t->op,
            result == RETRO_SAVE_RESULT_DONE);
      save_items_st.callback = was;
      if (result == RETRO_SAVE_RESULT_DONE)
         result = end;
   }
   files = t->kind == SAVE_ITEMS_EXPORT && result == RETRO_SAVE_RESULT_DONE;
   if (t->done)
      t->done(t->id, t->kind, result, files ? t->files : NULL,
            files ? t->num_files : 0);
   save_items_transfer_free(t);
}

unsigned save_items_export(unsigned item, unsigned entry,
      const char *format, save_items_transfer_done_t done)
{
   unsigned why                     = RETRO_SAVE_RESULT_REFUSED;
   const char *was;
   struct save_items_transfer *t    = NULL;
   save_items_set_t *set            = save_items_st.current;
   const struct retro_save_entry *e = save_items_entry(item, entry);
   const char *id                   = (set && item < set->num_items)
      ? set->items[item].item.id : NULL;

   if (save_items_st.scope_switch_pending)
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_EXPORT,
            RETRO_SAVE_RESULT_REFUSED, done);
   if (     !save_items_can_entries() || item >= set->num_items
         || set->items[item].left_out || !set->entries.export_begin)
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_EXPORT,
            RETRO_SAVE_RESULT_UNSUPPORTED, done);
   if (save_items_st.transfer || !e)
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_EXPORT,
            RETRO_SAVE_RESULT_REFUSED, done);
   if (!(t = save_items_transfer_new(set, item, SAVE_ITEMS_EXPORT, done)))
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_EXPORT,
            RETRO_SAVE_RESULT_FAILED, done);
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.export_begin";
   t->op                  = set->entries.export_begin(item, e->handle,
         format, &why);
   save_items_st.callback = was;
   if (!t->op)
      return save_items_transfer_refused(t, NULL, SAVE_ITEMS_EXPORT,
            save_items_begin_refused(why), done);
   save_items_st.transfer = t;
   return RETRO_SAVE_RESULT_PENDING;
}

unsigned save_items_import(unsigned item, const char *format,
      const char *name_hint, const save_items_file_t *files,
      unsigned num_files, save_items_transfer_done_t done)
{
   unsigned i;
   unsigned why                  = RETRO_SAVE_RESULT_REFUSED;
   const char *was;
   struct save_items_transfer *t = NULL;
   save_items_set_t *set         = save_items_st.current;
   const char *id                = (set && item < set->num_items)
      ? set->items[item].item.id : NULL;

   if (save_items_st.scope_switch_pending)
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_IMPORT,
            RETRO_SAVE_RESULT_REFUSED, done);
   if (     !save_items_can_entries()
         || item >= set->num_items
         || set->items[item].left_out
         || !set->entries.import_begin)
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_IMPORT,
            RETRO_SAVE_RESULT_UNSUPPORTED, done);
   /* An import into an extracted copy would be lost at close. */
   if (     save_items_st.read_only
         || save_items_st.transfer
         || !files || !num_files
         || num_files > SAVE_ITEMS_TRANSFER_MAX_FILES
         || save_items_in_archive(&set->items[item]))
      return save_items_transfer_refused(NULL, id, SAVE_ITEMS_IMPORT,
            RETRO_SAVE_RESULT_REFUSED, done);
   for (i = 0; i < num_files; i++)
      if (     string_is_empty(files[i].name)
            || (files[i].size && !files[i].data)
            || files[i].size > SAVE_ITEMS_TRANSFER_MAX)
         return save_items_transfer_refused(NULL, id, SAVE_ITEMS_IMPORT,
               RETRO_SAVE_RESULT_REFUSED, done);
   if (     !(t = save_items_transfer_new(set, item, SAVE_ITEMS_IMPORT,
               done))
         || !(t->files = (save_items_file_t*)calloc(num_files,
               sizeof(*t->files))))
      return save_items_transfer_refused(t, id, SAVE_ITEMS_IMPORT,
            RETRO_SAVE_RESULT_FAILED, done);
   t->num_files = num_files;
   for (i = 0; i < num_files; i++)
   {
      save_items_file_t *f = &t->files[i];
      if (!(f->name = strdup(files[i].name)))
         break;
      if (files[i].size)
      {
         if (!(f->data = malloc(files[i].size)))
            break;
         memcpy(f->data, files[i].data, files[i].size);
         f->size = files[i].size;
      }
   }
   if (i < num_files)
      return save_items_transfer_refused(t, NULL, SAVE_ITEMS_IMPORT,
            RETRO_SAVE_RESULT_FAILED, done);
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.import_begin";
   t->op                  = set->entries.import_begin(item, format,
         name_hint, &why);
   save_items_st.callback = was;
   if (!t->op)
      return save_items_transfer_refused(t, NULL, SAVE_ITEMS_IMPORT,
            save_items_begin_refused(why), done);
   save_items_st.transfer = t;
   return RETRO_SAVE_RESULT_PENDING;
}

/* The core's name for an export file without directories or unsafe
 * characters; "<file>.bin" when nothing is left. */
static char *save_items_file_name(const char *suggested, unsigned file)
{
   char fallback[32];
   const char *base = suggested ? path_basename_nocompression(suggested) : "";
   const char *p;
   char *name;
   for (p = base; *p; p++)
      if (*p == '/' || *p == '\\')
         base = p + 1;
   name = *base ? sanitize_path_part(base, strlen(base)) : NULL;
   if (     name && *name
         && !string_is_equal(name, ".") && !string_is_equal(name, "..")
         && !save_items_part_end_dropped(name))
      return name;
   free(name);
   snprintf(fallback, sizeof(fallback), "%u.bin", file);
   return strdup(fallback);
}

static bool save_items_export_step(struct save_items_transfer *t)
{
   unsigned result;
   size_t want;
   size_t written = 0;
   const char *was;
   save_items_file_t *f;

   if (!t->started)
   {
      char name[NAME_MAX_LENGTH];
      save_items_file_t *files;
      bool has_file;
      name[0]                = '\0';
      was                    = save_items_st.callback;
      save_items_st.callback = "entries.export_file";
      has_file               = t->entries.export_file(t->op, t->file,
            name, sizeof(name));
      save_items_st.callback = was;
      if (!has_file)
      {
         save_items_transfer_finish(t->num_files
               ? RETRO_SAVE_RESULT_DONE : RETRO_SAVE_RESULT_FAILED, true);
         return false;
      }
      if (t->num_files >= SAVE_ITEMS_TRANSFER_MAX_FILES)
      {
         save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
         return false;
      }
      name[sizeof(name) - 1] = '\0';
      if (!(files = (save_items_file_t*)realloc(t->files,
            (t->num_files + 1) * sizeof(*files))))
      {
         save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
         return false;
      }
      t->files = files;
      f        = &t->files[t->num_files++];
      memset(f, 0, sizeof(*f));
      if (!(f->name = save_items_file_name(name, t->file)))
      {
         save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
         return false;
      }
      t->cap     = 0;
      t->started = true;
      return true;
   }

   f = &t->files[t->num_files - 1];
   if (     t->cap - f->size < SAVE_ITEMS_TRANSFER_CHUNK
         && t->cap < SAVE_ITEMS_TRANSFER_MAX)
   {
      void *data;
      size_t cap = t->cap ? t->cap * 2 : SAVE_ITEMS_TRANSFER_CHUNK;
      if (cap > SAVE_ITEMS_TRANSFER_MAX || cap < t->cap)
         cap = SAVE_ITEMS_TRANSFER_MAX;
      if (!(data = realloc(f->data, cap)))
      {
         save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
         return false;
      }
      f->data = data;
      t->cap  = cap;
   }
   want = t->cap - f->size;
   if (want > SAVE_ITEMS_TRANSFER_CHUNK)
      want = SAVE_ITEMS_TRANSFER_CHUNK;
   if (!want)
   {
      save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
      return false;
   }
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.export_step";
   result                 = t->entries.export_step(t->op,
         (unsigned char*)f->data + f->size, want, &written);
   save_items_st.callback = was;
   if (written > want)
      written = want;
   f->size += written;
   if (result == RETRO_SAVE_RESULT_DONE)
   {
      t->file++;
      t->started = false;
      return true;
   }
   if (result == RETRO_SAVE_RESULT_PENDING)
      return written != 0;
   save_items_transfer_finish(result, true);
   return false;
}

/* PENDING means call again; DONE means the core has the whole file,
 * at the latest in answer to the end mark, a call with no bytes. */
static bool save_items_import_step(struct save_items_transfer *t)
{
   size_t n;
   unsigned result;
   const char *was;
   save_items_file_t *f;

   if (t->file >= t->num_files)
   {
      save_items_transfer_finish(RETRO_SAVE_RESULT_DONE, true);
      return false;
   }
   f = &t->files[t->file];
   if (!t->started)
   {
      was                    = save_items_st.callback;
      save_items_st.callback = "entries.import_file";
      result                 = t->entries.import_file(t->op, t->file,
            f->name);
      save_items_st.callback = was;
      t->started             = true;
      t->off                 = 0;
      if (     result != RETRO_SAVE_RESULT_DONE
            && result != RETRO_SAVE_RESULT_PENDING)
      {
         save_items_transfer_finish(result, true);
         return false;
      }
      return true;
   }
   n = f->size - t->off;
   if (n > SAVE_ITEMS_TRANSFER_CHUNK)
      n = SAVE_ITEMS_TRANSFER_CHUNK;
   was                    = save_items_st.callback;
   save_items_st.callback = "entries.import_step";
   result                 = t->entries.import_step(t->op,
         n ? (const unsigned char*)f->data + t->off : NULL, n);
   save_items_st.callback = was;
   t->off += n;
   if (     result != RETRO_SAVE_RESULT_DONE
         && result != RETRO_SAVE_RESULT_PENDING)
   {
      save_items_transfer_finish(result, true);
      return false;
   }
   /* Still at work after the end mark: ask again next pass. */
   if (result == RETRO_SAVE_RESULT_PENDING)
      return n != 0;
   if (t->off < f->size)
   {
      save_items_transfer_finish(RETRO_SAVE_RESULT_BAD_FORMAT, true);
      return false;
   }
   t->file++;
   t->started = false;
   return true;
}

bool save_items_transfer_step(void)
{
   struct save_items_transfer *t = save_items_st.transfer;
   if (!t)
      return false;
   if (t->kind == SAVE_ITEMS_EXPORT)
      return save_items_export_step(t);
   return save_items_import_step(t);
}

void save_items_transfer_abort(void)
{
   save_items_transfer_finish(RETRO_SAVE_RESULT_FAILED, true);
}
