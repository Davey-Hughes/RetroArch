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
#include <time.h>

#include <compat/strl.h>
#include <encodings/crc32.h>
#ifdef HAVE_COMPRESSION
#include <file/archive_file.h>
#endif
#include <file/config_file.h>
#include <file/file_path.h>
#include <formats/rm3u.h>
#include <lists/dir_list.h>
#include <lists/string_list.h>
#include <queues/task_queue.h>
#include <retro_atomic.h>
#include <retro_dirent.h>
#include <retro_miscellaneous.h>
#include <streams/file_stream.h>
#if defined(HAVE_COMPRESSION)
#include <streams/rzip_stream.h>
#endif
#include <string/stdstring.h>
#include <time/rtime.h>
#include <vfs/vfs_implementation.h>

#include "autosave.h"
#include "command.h"
#include "content.h"
#include "core_info.h"
#include "file_path_special.h"
#include "msg_hash.h"
#include "paths.h"
#include "playlist.h"
#include "runloop.h"
#include "save_backups.h"
#include "save_find.h"
#include "verbosity.h"
#include "tasks/task_content.h"
#include "tasks/tasks_internal.h"
#ifdef HAVE_MENU
#include "menu/menu_driver.h"
#endif
#ifdef HAVE_CHEEVOS
#include "cheevos/cheevos.h"
#endif
#ifdef HAVE_NETWORKING
#include "network/netplay/netplay.h"
#endif
#ifdef HAVE_BSV_MOVIE
#include "input/input_driver.h"
#endif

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

/* save_find_state::own: a row 6 folder is one of this install's */
#define SAVE_FIND_NOT_OWN 1
#define SAVE_FIND_OWN     2

#define SAVE_FOREIGN_ROM_LIMIT (64 * 1024 * 1024)

/* A file's size (-1: none) and mtime */
struct save_find_stat
{
   int64_t size;
   int64_t mtime;
};

/* Rows own references on the main thread. A queued choice retains
 * one until its cleanup, which may follow a worker out of teardown. */
struct save_find_foreign_offer
{
   int64_t foreign_size;
   char *item_id;
   char *foreign_rom;
   char *foreign_dir;
   char *stem;
   char **legacy_exts;
   size_t num_legacy_exts;
   size_t num_rows;
   retro_atomic_int_t refs;
   uint32_t foreign_crc;
   bool foreign_has_crc;
};

struct save_find_foreign_meta
{
   struct save_find_foreign_offer *offer;
   char *record_path;
   size_t token;
   bool crc_conflict;
};

struct save_foreign_candidate
{
   struct save_record record;
   char *path;
   char *record_path;
   struct save_find_stat stat;
   bool has_record;
   bool declined_before;
};

enum save_foreign_decision
{
   SAVE_FOREIGN_UNRESOLVABLE = 0,
   SAVE_FOREIGN_BIND_NEW,
   SAVE_FOREIGN_BIND_IN_PLACE,
   SAVE_FOREIGN_OFFER_AMBIGUOUS
};

struct save_foreign_result
{
   struct save_record canonical;
   struct save_foreign_candidate *candidates;
   size_t num_candidates;
   size_t capacity;
   char **legacy;
   struct save_foreign_facts facts;
   const char *bound;
   char *physical;
   enum save_foreign_decision decision;
   bool has_canonical;
   bool canonical_safe;
   bool reoffer_changed;
};

enum save_foreign_find_phase
{
   SAVE_FOREIGN_READ = 0,
   SAVE_FOREIGN_DIRS,
   SAVE_FOREIGN_PROBE,
   SAVE_FOREIGN_HASH,
   SAVE_FOREIGN_DECIDE
};

struct save_foreign_paths
{
   const struct save_backups_record_roots *roots;
   const struct string_list *owners;
   const char *beside;
   char *const *projected;
   char *projection;
};

struct save_foreign_owner
{
   struct retro_vfs_file_identity id;
   const char *path;
};

struct save_foreign_find
{
   struct save_backups_record_roots roots;
   struct save_foreign_paths paths;
   struct save_foreign_find_input *in;
   struct save_foreign_result *results;
   struct string_list *dirs;
   struct string_list *owners;
   struct RDIR *listing;
   RFILE *rom;
   char *path;
   char *scratch;
   char *resolved;
   uint8_t *hash_buf;
   int64_t remaining;
   size_t item;
   size_t legacy_item;
   size_t dir;
   size_t owner;
   int foreign_gen;
   unsigned scan;
   unsigned phase;
};

struct save_foreign_edit
{
   struct save_record record;
   struct save_record_declined *declined;
   size_t num_declined;
   struct save_foreign_facts facts;
   struct save_find_foreign_offer *offer;
   char *canonical;
   char *canonical_record;
   char *record_resolved;
   char *backup_dir;
   char *chosen;
   char *chosen_record;
   char *physical;
   char **legacy;
   const char *error;
   bool ok;
};

struct save_foreign_action
{
   struct save_backups_record_roots roots;
   struct save_foreign_paths paths;
   struct save_foreign_edit *edits;
   struct string_list *owners;
   size_t num_edits;
   size_t next;
   size_t owner;
   char *core;
   char *buf;
   char *resolved;
   unsigned gen;
   unsigned registrations;
   int foreign_gen;
};

/* The last load's rows, moved here by its callback */
static struct save_found_list save_find_list;
static struct save_find_foreign_meta *save_find_foreign_meta;
static retro_atomic_int_t save_find_foreign_gen
   = RETRO_ATOMIC_INT_INITIALIZER(0);
/* The session files missing at that load */
static struct string_list *save_find_lost;
/* The last listing's, moved here by its callback */
static struct save_listed_list save_find_listed_rows;
/* save_find_count() */
static size_t save_find_num_rows;
/* Listings pushed whose callback has not run */
static unsigned save_find_listings_out;
/* A listing was pushed since the last save_find_clear() */
static bool save_find_listing_armed;
/* save_backups_changes() at the last push or stale check */
static int save_find_listing_changes;
/* save_find_clear()s so far: a task pushed before one is for content
 * that is gone */
static retro_atomic_int_t save_find_clears
   = RETRO_ATOMIC_INT_INITIALIZER(0);

/* A harness's platform; NULL: the running one */
static const struct save_find_platform *save_find_platform_set;

/* Use This Save: the row its confirm is for */
static char *save_find_use_path;
static size_t save_find_offer_serial;
static size_t save_find_use_token;
struct save_find_use
{
   /* Where the copies of @expected go, read at the push: a load while
    * the job runs sets the roots again */
   struct save_backups_places places;
   struct save_backups_places state_places; /* and of @state */
   char *chosen;      /* the row's file */
   char *expected;    /* the session file it replaces */
   char *core;
   char *content;
   char *state;       /* its .state.auto ("" for none) */
   char *state_kept;  /* where the job set it aside */
   void *data;        /* the chosen bytes */
   void *old;         /* the bytes @expected holds, until copied */
   char *kept;        /* a recovery file holding the chosen bytes */
   const char *error; /* the step that failed */
   int64_t len;
   int64_t old_len;
   unsigned gen;      /* the content load it is for */
   unsigned step;
   bool ok;
};
/* The command, waiting for its file's writers */
static struct save_find_use *save_find_use_due;
/* A job pushed whose callback has not run */
static bool save_find_use_out;
/* A disk edit may have crossed its commit point when content closes. */
static bool save_find_foreign_action_out;
/* The relaunch's content: its load takes no entry state */
static char *save_find_relaunch;

enum save_find_phase
{
   SAVE_FIND_FILES = 0,
   SAVE_FIND_FALLBACK,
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
   int clears; /* save_find_clears at the push */
   struct save_found_list list;
   struct save_find_cand *cands; /* by row */
   size_t room;
   /* By file: nothing usable at its expected path */
   bool *missing;
   /* By file: what is there all the same (empty or a fresh card) */
   struct save_find_stat *there;
   /* By dir: 0 not known yet; else SAVE_FIND_OWN or not */
   unsigned char *own;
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
   /* The file this name's plain spelling found */
   struct save_find_stat plain;
   /* A row 6 hit waiting for its folder's check; size 0: none */
   struct save_find_stat held;
   /* This install's save folders resolved so far */
   size_t skip_next;
   /* Uninstalled cores' info files read */
   size_t info;
   /* Subsystem memories, then each states folder's two names */
   size_t exact;
   /* The stand-in folders, then row 9's files, file x dir */
   size_t fallback;
   /* The folder listed, its next entry; the next listing */
   struct string_list *listed;
   size_t entry;
   size_t listing;
   bool all;
   bool done;
};

struct save_find_adoption
{
   const struct save_find_state *state;
   const struct save_find_file *file;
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

static void save_find_foreign_strings_free(char **strings, size_t n)
{
   size_t i;
   for (i = 0; strings && i < n; i++)
      free(strings[i]);
   free(strings);
}

static void save_find_foreign_offer_free(struct save_find_foreign_offer *offer)
{
   if (!offer || retro_atomic_fetch_sub_int(&offer->refs, 1) != 1)
      return;
   free(offer->item_id);
   free(offer->foreign_rom);
   free(offer->foreign_dir);
   free(offer->stem);
   save_find_foreign_strings_free(offer->legacy_exts, offer->num_legacy_exts);
   free(offer);
}

static void save_find_row_drop(size_t i)
{
   struct save_found *row = &save_find_list.found[i];
   if (save_find_foreign_meta)
   {
      if (     save_find_use_token
            && save_find_use_token == save_find_foreign_meta[i].token)
      {
         free(save_find_use_path);
         save_find_use_path = NULL;
      }
      save_find_foreign_offer_free(save_find_foreign_meta[i].offer);
      free(save_find_foreign_meta[i].record_path);
   }
   free(row->path);
   free(row->expected);
   free(row->core);
}

static void save_find_row_keep(size_t to, size_t from)
{
   if (to == from)
      return;
   save_find_list.found[to] = save_find_list.found[from];
   if (save_find_foreign_meta)
      save_find_foreign_meta[to] = save_find_foreign_meta[from];
}

static bool save_find_rows_reserve(size_t add, bool foreign)
{
   size_t num = save_find_list.num;
   size_t n   = num + add;
   struct save_found *rows;
   if (n < num || n > ((size_t)-1) / sizeof(*rows))
      return false;
   if (foreign || save_find_foreign_meta)
   {
      struct save_find_foreign_meta *meta =
            (struct save_find_foreign_meta*)realloc(save_find_foreign_meta,
                  n * sizeof(*meta));
      if (!meta)
         return false;
      if (!save_find_foreign_meta)
         num = 0;
      save_find_foreign_meta = meta;
      memset(meta + num, 0, (n - num) * sizeof(*meta));
   }
   if (!(rows = (struct save_found*)realloc(save_find_list.found,
               n * sizeof(*rows))))
      return false;
   save_find_list.found = rows;
   return true;
}

static void save_find_foreign_meta_trim(void)
{
   size_t i;
   for (i = 0; save_find_foreign_meta && i < save_find_list.num; i++)
      if (save_find_foreign_meta[i].offer)
         return;
   free(save_find_foreign_meta);
   save_find_foreign_meta = NULL;
}

void save_find_set_platform(const struct save_find_platform *p)
{
   save_find_platform_set = p;
}

const struct save_find_platform *save_find_get_platform(void)
{
   return save_find_platform_set;
}

/* @root/@leaf onto @out, unless it is in @skip or @out; @s is scratch */
static void save_find_common_add(struct string_list *out,
      const struct string_list *skip, const char *root, const char *leaf,
      char *s)
{
   size_t i;
   union string_list_elem_attr attr;
   fill_pathname_join(s, root, leaf, PATH_MAX_LENGTH);
   for (i = 0; skip && i < skip->size; i++)
      if (save_files_path_equal(skip->elems[i].data, s))
         return;
   for (i = 0; i < out->size; i++)
      if (save_files_path_equal(out->elems[i].data, s))
         return;
   attr.i = 0;
   string_list_append(out, s, attr);
}

void save_find_common_roots(const struct save_find_platform *p, bool states,
      const struct string_list *skip, struct string_list *out)
{
   static const char *const linux_roots[] = {
      ".config/retroarch",
      ".var/app/org.libretro.RetroArch/config/retroarch",
      "snap/retroarch/current/.config/retroarch",
      ".local/share/Steam/steamapps/common/RetroArch" };
   static const char *const windows_roots[] = {
      "C:\\RetroArch-Win64",
      "C:\\RetroArch",
      "C:\\Program Files (x86)\\Steam\\steamapps\\common\\RetroArch" };
   static const char *const macos_roots[] = {
      "Documents/RetroArch",
      "Library/Application Support/RetroArch" };
   size_t i;
   char *s;
   char *root;
   const char *const *home_roots = NULL;
   size_t num_home_roots         = 0;
   const char *leaf              = states ? "states" : "saves";
   if (!p || !out || !(s = (char*)malloc(2 * PATH_MAX_LENGTH)))
      return;
   root = s + PATH_MAX_LENGTH;
   switch (p->os)
   {
      case SAVE_FIND_OS_LINUX:
         home_roots     = linux_roots;
         num_home_roots = ARRAY_SIZE(linux_roots);
         break;
      case SAVE_FIND_OS_MACOS:
         home_roots     = macos_roots;
         num_home_roots = ARRAY_SIZE(macos_roots);
         break;
      case SAVE_FIND_OS_WINDOWS:
         if (!string_is_empty(p->appdata))
         {
            fill_pathname_join(root, p->appdata, "RetroArch",
                  PATH_MAX_LENGTH);
            save_find_common_add(out, skip, root, leaf, s);
         }
         for (i = 0; i < ARRAY_SIZE(windows_roots); i++)
            save_find_common_add(out, skip, windows_roots[i], leaf, s);
         break;
      case SAVE_FIND_OS_ANDROID:
         if (!string_is_empty(p->android_storage))
         {
            fill_pathname_join(root, p->android_storage, "RetroArch",
                  PATH_MAX_LENGTH);
            save_find_common_add(out, skip, root, leaf, s);
         }
         for (i = 0; i < ARRAY_SIZE(p->packages); i++)
         {
            if (string_is_empty(p->packages[i]))
               continue;
            if (!string_is_empty(p->android_storage))
            {
               fill_pathname_join(root, p->android_storage, "Android/data",
                     PATH_MAX_LENGTH);
               fill_pathname_join(root, root, p->packages[i],
                     PATH_MAX_LENGTH);
               fill_pathname_join(root, root, "files", PATH_MAX_LENGTH);
               save_find_common_add(out, skip, root, leaf, s);
            }
            if (!string_is_empty(p->android_data))
            {
               fill_pathname_join(root, p->android_data, p->packages[i],
                     PATH_MAX_LENGTH);
               save_find_common_add(out, skip, root, leaf, s);
            }
         }
         break;
      default:
         break;
   }
   for (i = 0; !string_is_empty(p->home) && i < num_home_roots; i++)
   {
      fill_pathname_join(root, p->home, home_roots[i], PATH_MAX_LENGTH);
      save_find_common_add(out, skip, root, leaf, s);
   }
   free(s);
}

const struct save_found_list *save_find_found(void)
{
   return save_find_list.num ? &save_find_list : NULL;
}

size_t save_find_missing(void)
{
   return save_find_lost ? save_find_lost->size : 0;
}

static void save_find_listed_free(struct save_listed_list *l)
{
   size_t i;
   for (i = 0; i < l->num; i++)
   {
      free(l->rows[i].path);
      free(l->rows[i].expected);
      free(l->rows[i].core);
   }
   free(l->rows);
   memset(l, 0, sizeof(*l));
}

/* Discovery's offered rows not in the listing, and the listing's */
static void save_find_recount(void)
{
   size_t i, j;
   size_t n = save_find_listed_rows.num;
   for (i = 0; i < save_find_list.num; i++)
   {
      const struct save_found *row = &save_find_list.found[i];
      if (row->flags & SAVE_FOUND_COPIED)
         continue;
      if (row->flags & SAVE_FOUND_FOREIGN)
      {
         n++;
         continue;
      }
      for (j = 0; j < save_find_listed_rows.num; j++)
         if (save_files_path_equal(row->path,
                  save_find_listed_rows.rows[j].path))
            break;
      if (j == save_find_listed_rows.num)
         n++;
   }
   save_find_num_rows = n;
}

/* Save Backups' rows changed. Menu flags are a plain read-modify-write:
 * set here, in a task callback on the main thread. */
static void save_find_menu_refresh(void)
{
#ifdef HAVE_MENU
   struct menu_state *menu_st = menu_state_get_ptr();
   if (menu_st)
      menu_st->flags |= MENU_ST_FLAG_ENTRIES_NEED_REFRESH
                      | MENU_ST_FLAG_PREVENT_POPULATE;
#endif
}

const struct save_listed_list *save_find_listed(void)
{
   return save_find_listed_rows.num ? &save_find_listed_rows : NULL;
}

size_t save_find_count(void)
{
   return save_find_num_rows;
}

void save_find_clear(void)
{
   size_t i;
   retro_atomic_fetch_add_int(&save_find_clears, 1);
   save_find_foreign_cancel();
   for (i = 0; save_find_foreign_meta && i < save_find_list.num; i++)
   {
      save_find_foreign_offer_free(save_find_foreign_meta[i].offer);
      free(save_find_foreign_meta[i].record_path);
   }
   free(save_find_foreign_meta);
   save_find_foreign_meta = NULL;
   save_find_rows_free(&save_find_list);
   save_find_listed_free(&save_find_listed_rows);
   string_list_free(save_find_lost);
   save_find_lost          = NULL;
   save_find_num_rows      = 0;
   save_find_listing_armed = false;
   free(save_find_use_path);
   save_find_use_path      = NULL;
}

void save_find_foreign_cancel(void)
{
   retro_atomic_fetch_add_int(&save_find_foreign_gen, 1);
   runloop_save_load_release(SAVE_LOAD_HOLD_FOREIGN);
}

static unsigned save_find_foreign_item(const struct save_find_foreign_offer *offer,
      const char *expected)
{
   unsigned i;
   const save_items_set_t *set = save_items_state_get_ptr()->current;
   for (i = 0; set && i < set->num_items; i++)
   {
      const save_item_t *it = &set->items[i];
      if (     !it->left_out && it->foreign_ambiguous
            && string_is_equal(it->item.id, offer->item_id)
            && save_files_path_equal(it->foreign_canonical, expected)
            && it->item.game_key
            && string_is_equal(it->item.game_key + STRLEN_CONST("path:"),
                  offer->foreign_rom))
         return i;
   }
   return SAVE_ITEMS_NONE;
}

void save_find_foreign_prune(void)
{
   size_t i, n;
   for (i = n = 0; save_find_foreign_meta && i < save_find_list.num; i++)
   {
      const struct save_find_foreign_offer *offer = save_find_foreign_meta[i].offer;
      if (offer && save_find_foreign_item(offer, save_find_list.found[i].expected)
            == SAVE_ITEMS_NONE)
         save_find_row_drop(i);
      else
         save_find_row_keep(n++, i);
   }
   if (save_find_foreign_meta && n != save_find_list.num)
   {
      save_find_list.num = n;
      save_find_foreign_meta_trim();
      save_find_recount();
      save_find_menu_refresh();
   }
}

/* @mtime as local time into @s, "" when it has none */
static void save_find_time(char *s, int64_t mtime)
{
   struct tm tm_;
   time_t t = (time_t)mtime;
   /* rtime_localtime leaves tm_ unwritten when localtime() fails */
   memset(&tm_, 0, sizeof(tm_));
   rtime_localtime(&t, &tm_);
   if (!strftime(s, 20, "%Y-%m-%d %H:%M:%S", &tm_))
      s[0] = '\0';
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
   for (i = 0; i < in->num_info; i++)
      free(in->info[i]);
   free(in->info);
   free(in->save_root);
   free(in->state_root);
   free(in->subsystem_dir);
   for (i = 0; i < in->num_listings; i++)
      free(in->listings[i]);
   free(in->listings);
   free(in->listing_rows);
   free(in->history);
   free(in->content);
   free(in->core);
   free(in->info_dir);
   free(in->player_tag);
   free(in->m3u);
   free(in->system);
   for (i = 0; i < in->num_fallbacks; i++)
      free(in->fallbacks[i]);
   free(in->fallbacks);
   free(in->fallback_name);
   for (i = 0; i < in->num_gone; i++)
      free(in->gone[i]);
   free(in->gone);
   string_list_free(in->skip);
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

/* @dir is @parent or a folder under it, as the platform compares names;
 * a trailing slash on @parent is ignored */
static bool save_find_dir_under(const char *dir, const char *parent)
{
   char *s;
   bool under;
   size_t _len = strlen(parent);
   while (_len > 1 && PATH_CHAR_IS_SLASH(parent[_len - 1]))
      _len--;
   if (     !_len || strlen(dir) < _len
         || (dir[_len] && !PATH_CHAR_IS_SLASH(dir[_len]))
         || !(s = (char*)malloc(2 * (_len + 1))))
      return false;
   strlcpy(s, dir, _len + 1);
   strlcpy(s + _len + 1, parent, _len + 1);
   under = save_files_path_equal(s, s + _len + 1);
   free(s);
   return under;
}

/* @dir is under a fallback, outside the configured folder when that
 * sits in the fallback */
static bool save_find_stand_in(const struct save_find_input *in,
      const char *dir)
{
   size_t i;
   for (i = 0; i < in->num_fallbacks; i++)
      if (     save_find_dir_under(dir, in->fallbacks[i])
            && !(   in->fallback_name
                 && save_find_dir_under(in->fallback_name, in->fallbacks[i])
                 && save_find_dir_under(dir, in->fallback_name)))
         return true;
   return false;
}

bool save_find_dir_init(const struct save_find_input *in,
      struct save_find_dir *d, const char *dir, const char *root,
      unsigned row, bool states)
{
   size_t i;
   for (i = 0; i < in->num_dirs; i++)
      if (     in->dirs[i].states == states
            && string_is_equal(in->dirs[i].dir, dir))
         return false;
   memset(d, 0, sizeof(*d));
   if (!(d->dir = strdup(dir)) || !(d->root = strdup(root)))
   {
      free(d->dir);
      d->dir = NULL;
      return false;
   }
   d->row       = row;
   d->states    = states;
   d->all_names = row <= 3 && !states;
   d->stand_in  = row != 9 && !states && save_find_stand_in(in, dir);
   return true;
}

bool save_find_history_entry(const struct playlist_entry *e,
      const char *content, const char *core)
{
   return    e
          && !string_is_empty(e->path)
          && !string_is_empty(e->core_path)
          && !string_is_equal(e->core_path, FILE_PATH_DETECT)
          && save_files_path_equal(e->path, content)
          && !core_info_core_file_id_is_equal(e->core_path, core);
}

void save_find_info_add(struct save_find_input *in, const char *info_dir,
      const char *core_path)
{
   size_t i, _len;
   char **info;
   char id[NAME_MAX_LENGTH];
   char *s = NULL;
   if (     string_is_empty(info_dir)
         || !(_len = core_info_get_file_id(
               path_basename_nocompression(core_path), id, sizeof(id)))
         || !(s = (char*)malloc(PATH_MAX_LENGTH)))
      return;
   strlcpy(id + _len, FILE_PATH_CORE_INFO_EXTENSION, sizeof(id) - _len);
   fill_pathname_join_special(s, info_dir, id, PATH_MAX_LENGTH);
   for (i = 0; i < in->num_info; i++)
      if (string_is_equal(in->info[i], s))
         break;
   if (     i < in->num_info
         || !(info = (char**)realloc(in->info,
               (in->num_info + 1) * sizeof(*info))))
   {
      free(s);
      return;
   }
   in->info                 = info;
   in->info[in->num_info++] = s;
}

void save_find_listing_add(struct save_find_input *in, const char *dir,
      unsigned row)
{
   size_t i;
   char **listings;
   unsigned *rows;
   char *s;
   if (string_is_empty(dir))
      return;
   for (i = 0; i < in->num_listings; i++)
      if (string_is_equal(in->listings[i], dir))
         return;
   if (!(listings = (char**)realloc(in->listings,
               (in->num_listings + 1) * sizeof(*listings))))
      return;
   in->listings = listings;
   if (     !(rows = (unsigned*)realloc(in->listing_rows,
               (in->num_listings + 1) * sizeof(*rows)))
         || !(s = strdup(dir)))
   {
      if (rows)
         in->listing_rows = rows;
      return;
   }
   in->listing_rows           = rows;
   listings[in->num_listings] = s;
   rows[in->num_listings++]   = row;
}

/* History's file, none being loaded: this content's cores join the
 * info files, installed or not (the task cannot ask core_info) */
static void save_find_history(struct save_find_state *st)
{
   size_t i;
   playlist_t *history        = NULL;
   struct save_find_input *in = st->in;
   playlist_config_t *cfg     = (playlist_config_t*)calloc(1,
         sizeof(*cfg));
   if (cfg && in->content && in->core && in->info_dir)
   {
      cfg->capacity = in->history_size;
      playlist_config_set_path(cfg, in->history);
      history       = playlist_init(cfg);
   }
   for (i = 0; history && i < playlist_size(history); i++)
   {
      const struct playlist_entry *entry = NULL;
      playlist_get_index(history, i, &entry);
      if (save_find_history_entry(entry, in->content, in->core))
         save_find_info_add(in, in->info_dir, entry->core_path);
   }
   playlist_free(history);
   free(cfg);
   free(in->history);
   in->history = NULL;
}

/* @d into @st's dirs at @at, own moving with them; @d freed when it
 * could not */
static void save_find_dir_insert(struct save_find_state *st,
      struct save_find_dir *d, size_t at)
{
   struct save_find_dir *dirs;
   unsigned char *own;
   struct save_find_input *in = st->in;
   /* own has a slot past the last dir */
   if ((own = (unsigned char*)realloc(st->own, in->num_dirs + 2)))
      st->own = own;
   if (     !own
         || !(dirs = (struct save_find_dir*)realloc(in->dirs,
               (in->num_dirs + 1) * sizeof(*dirs))))
   {
      free(d->dir);
      free(d->root);
      return;
   }
   in->dirs = dirs;
   memmove(&dirs[at + 1], &dirs[at], (in->num_dirs - at) * sizeof(*dirs));
   memmove(&own[at + 1], &own[at], in->num_dirs + 1 - at);
   dirs[at] = *d;
   own[at]  = 0;
   in->num_dirs++;
}

/* An info file's corename's folder joins row 1, ahead of the later
 * rows, and the states' folders; before the search starts */
static void save_find_info(struct save_find_state *st)
{
   size_t at;
   char name[NAME_MAX_LENGTH];
   struct save_find_dir d;
   void *buf                  = NULL;
   int64_t len                = 0;
   config_file_t *conf        = NULL;
   struct save_find_input *in = st->in;
   const char *path           = in->info[st->info++];
   name[0]                    = '\0';
   if (filestream_read_file(path, &buf, &len))
      conf = config_file_new_take_string((char*)buf, (size_t)len, path);
   if (conf)
   {
      /* Cut short, it names another folder */
      if (!config_get_array(conf, "corename", name, sizeof(name)))
         name[0] = '\0';
      config_file_free(conf);
   }
   if (!*name)
      return;
   if (!string_is_empty(in->save_root))
   {
      fill_pathname_join(st->path, in->save_root, name, PATH_MAX_LENGTH);
      if (save_find_dir_init(in, &d, st->path, in->save_root, 1, false))
      {
         at = 0;
         while (     at < in->num_dirs
               && (in->dirs[at].row <= 1 || in->dirs[at].row == 9))
            at++;
         save_find_dir_insert(st, &d, at);
      }
   }
   if (!string_is_empty(in->state_root))
   {
      fill_pathname_join(st->path, in->state_root, name, PATH_MAX_LENGTH);
      if (save_find_dir_init(in, &d, st->path, in->state_root, 1, true))
         save_find_dir_insert(st, &d, in->num_dirs);
   }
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

/* Some providers report a zero stat size when the length is unknown. */
static bool save_find_file_empty(const char *path)
{
   struct retro_vfs_file_identity id;
   char byte;
   RFILE *file;
   bool empty;
   int flags = path_stat(path);
   if (     !(flags & RETRO_VFS_STAT_IS_VALID)
         || (flags & (RETRO_VFS_STAT_IS_DIRECTORY
                    | RETRO_VFS_STAT_IS_CHARACTER_SPECIAL))
         || (   filestream_stat_identity(path, &id) == 1
             && id.type != RETRO_VFS_IDENTITY_REGULAR)
         || !(file = filestream_open(path, RETRO_VFS_FILE_ACCESS_READ,
               RETRO_VFS_FILE_ACCESS_HINT_SEQUENTIAL_BULK)))
      return false;
   empty =    filestream_get_size(file) <= 0
           && filestream_read(file, &byte, 1) == 0
           && !filestream_error(file);
   return filestream_close(file) == 0 && empty;
}

/* The loader tries earlier names even if their contents look fresh. */
static bool save_find_legacy_missing(const char *path)
{
   int64_t size = path_get_size(path);
   return size < 0 ? !path_is_valid(path)
      : size == 0 && save_find_file_empty(path);
}

/* Nothing usable at @f's path: no file, an empty one, or the core's
 * fresh card (its bytes at the push, or all 0x00 or 0xFF). *@there:
 * its size, -1 when there is no file. */
static bool save_find_file_missing(const struct save_find_file *f,
      int64_t *there)
{
   void *buf    = NULL;
   int64_t len  = 0;
   int64_t size = path_get_size(f->path);
   bool fresh;
   if (there)
      *there = size;
   if (size < 0)
      return true;
   if (!size)
      return save_find_file_empty(f->path);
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

/* *@at: the file at @path, size -1 when there is none */
static bool save_find_known(const struct save_find_state *st,
      const char *path, struct save_find_stat *at)
{
   size_t i;
   for (i = 0; i < st->in->num_files; i++)
      if (save_files_path_equal(st->in->files[i].path, path))
      {
         *at = st->there[i];
         return true;
      }
   for (i = 0; i < st->list.num; i++)
      if (save_files_path_equal(st->list.found[i].path, path))
      {
         at->size  = st->list.found[i].size;
         at->mtime = st->list.found[i].mtime;
         return true;
      }
   return false;
}

/* Whether row 6 folder @dir is in one of this install's save folders,
 * into st->own: resolves one path a call, those folders then its root;
 * false once the answer is there */
static bool save_find_own(struct save_find_state *st, size_t dir)
{
   size_t i;
   unsigned char own          = SAVE_FIND_NOT_OWN;
   struct save_find_input *in = st->in;
   const char *root           = in->dirs[dir].root;
   if (st->own[dir])
      return false;
   if (in->skip && st->skip_next < in->skip->size)
   {
      char *s;
      i = st->skip_next++;
      strlcpy(st->rec, in->skip->elems[i].data, PATH_MAX_LENGTH);
      path_resolve_realpath(st->rec, PATH_MAX_LENGTH, true);
      if ((s = strdup(st->rec)))
      {
         free(in->skip->elems[i].data);
         in->skip->elems[i].data = s;
      }
      return true;
   }
   strlcpy(st->rec, root, PATH_MAX_LENGTH);
   path_resolve_realpath(st->rec, PATH_MAX_LENGTH, true);
   for (i = 0; in->skip && i < in->skip->size; i++)
      if (save_files_path_equal(in->skip->elems[i].data, st->rec))
         own = SAVE_FIND_OWN;
   /* Its other layouts, under the same root */
   for (i = 0; i < in->num_dirs; i++)
      if (in->dirs[i].row == 6 && string_is_equal(in->dirs[i].root, root))
         st->own[i] = own;
   return true;
}

static bool save_find_declined(const struct save_record *r,
      const char *path, int64_t size, int64_t mtime, bool *seen)
{
   size_t i;
   for (i = 0; i < r->num_declined; i++)
   {
      const struct save_record_declined *d = &r->declined[i];
      bool same_stat = d->size == size && d->mtime == mtime;
      if ((seen || same_stat) && save_files_path_equal(d->path, path))
      {
         if (seen)
            *seen = true;
         if (same_stat)
            return true;
      }
   }
   return false;
}

/* st->path, the file @at in @d, a row for @file; dropped when @file's
 * record declines it. Its own record is read when @d has a root. */
static void save_find_add(struct save_find_state *st, size_t file,
      const struct save_find_dir *d, unsigned flags,
      const struct save_find_stat *at)
{
   struct save_record r;
   struct save_found *row;
   struct save_find_cand *cand;
   const struct save_find_input *in = st->in;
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
   if (save_find_declined(&st->records[file], st->path, at->size,
            at->mtime, NULL))
      return;
   row->path     = strdup(st->path);
   row->expected = strdup(in->files[file].path);
   row->size     = at->size;
   row->mtime    = at->mtime;
   row->row      = d->row;
   row->flags    = flags;
   save_find_time(row->time, at->mtime);
   if (!row->path || !row->expected)
   {
      free(row->path);
      free(row->expected);
      return;
   }
   cand->file    = file;
   if (     d->root
         && save_backups_record_path_in(st->rec, PATH_MAX_LENGTH, d->root,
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
   if (     !(flags & SAVE_FOUND_STATE)
         && at->size == in->files[file].mem_size && same_system)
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

/* An old cloud sync's backup of the file named @base:
 * "<base>-YYMMDD-HHMMSS" */
static bool save_find_cloud_backup(const char *name, const char *base)
{
   size_t i;
   size_t _len = strlen(base);
   if (strncmp(name, base, _len) || name[_len] != '-')
      return false;
   name += _len + 1;
   for (i = 0; i < 13; i++)
      if (i == 6 ? name[i] != '-' : (name[i] < '0' || name[i] > '9'))
         return false;
   return !name[13];
}

/* The file at st->path, a row for @file in @d, unless it is listed */
static void save_find_stat_add(struct save_find_state *st, size_t file,
      const struct save_find_dir *d, unsigned flags)
{
   struct save_find_stat at;
   if (save_find_known(st, st->path, &at))
      return;
   at.mtime = 0;
   if ((at.size = path_get_size(st->path)) > 0)
   {
      path_get_mtime(st->path, &at.mtime);
      save_find_add(st, file, d, flags, &at);
   }
}

/* Row 8's subsystem memories, then N.state and N.state.auto in each
 * states folder, for the first missing file: one stat a call; false
 * once none is left */
static bool save_find_exact(struct save_find_state *st)
{
   struct save_find_dir d;
   const struct save_find_input *in = st->in;
   size_t first                     = 0;
   while (first < in->num_files && !st->missing[first])
      first++;
   if (first == in->num_files)
      return false;
   for (; st->exact < in->num_files; st->exact++)
   {
      const struct save_find_file *f = &in->files[st->exact];
      if (!f->subsystem || !st->missing[st->exact] || !in->subsystem_dir)
         continue;
      fill_pathname_join(st->path, in->subsystem_dir, path_basename(f->path),
            PATH_MAX_LENGTH);
      memset(&d, 0, sizeof(d));
      d.dir = in->subsystem_dir;
      d.row = 8;
      save_find_stat_add(st, st->exact++, &d, SAVE_FOUND_LISTED);
      return true;
   }
   for (; st->exact < in->num_files + 2 * in->num_dirs; st->exact++)
   {
      size_t k = st->exact - in->num_files;
      if (!in->dirs[k / 2].states)
         continue;
      fill_pathname_join(st->path, in->dirs[k / 2].dir, in->names[0].stem,
            PATH_MAX_LENGTH);
      strlcat(st->path, in->player_tag, PATH_MAX_LENGTH);
      if (strlcat(st->path, (k & 1) ? ".state.auto" : ".state",
               PATH_MAX_LENGTH) < PATH_MAX_LENGTH)
      {
         /* Records are saves' only */
         d      = in->dirs[k / 2];
         d.root = NULL;
         save_find_stat_add(st, first, &d, SAVE_FOUND_STATE);
      }
      st->exact++;
      return true;
   }
   return false;
}

/* A stand-in folder the task found gone */
static bool save_find_gone(const struct save_find_input *in,
      const char *dir)
{
   size_t i;
   for (i = 0; i < in->num_gone; i++)
      if (string_is_equal(in->gone[i], dir))
         return true;
   return false;
}

/* The file at @path holds what @expected holds, either compressed */
static bool save_find_same(const char *path, const char *expected)
{
   bool same;
   void *buf   = NULL;
   int64_t len = 0;
#if defined(HAVE_COMPRESSION)
   if (!rzipstream_read_file(expected, &buf, &len))
#else
   if (!filestream_read_file(expected, &buf, &len))
#endif
      return false;
   same = save_file_matches(path, buf, (size_t)len);
   free(buf);
   return same;
}

/* Row 9 (C3): one stat of each stand-in folder, a gone one to
 * in->gone; then each file under each row 9 folder still there,
 * offered unless the file at the expected path holds the same. One a
 * call; false once none is left */
static bool save_find_fallback(struct save_find_state *st)
{
   struct save_find_input *in = st->in;
   size_t num                 = in->num_files * in->num_dirs;
   if (st->fallback < in->num_fallbacks)
   {
      char **gone;
      const char *dir = in->fallbacks[st->fallback++];
      if (     !path_is_directory(dir)
            && (gone = (char**)realloc(in->gone,
                  (in->num_gone + 1) * sizeof(*gone))))
      {
         in->gone = gone;
         if ((gone[in->num_gone] = strdup(dir)))
            in->num_gone++;
      }
      return true;
   }
   for (; st->fallback - in->num_fallbacks < num; st->fallback++)
   {
      struct save_find_stat at;
      size_t k                      = st->fallback - in->num_fallbacks;
      size_t file                   = k / in->num_dirs;
      const struct save_find_dir *d = &in->dirs[k % in->num_dirs];
      if (d->row != 9 || save_find_gone(in, d->root))
         continue;
      fill_pathname_join(st->path, d->dir,
            path_basename(in->files[file].path), PATH_MAX_LENGTH);
      st->fallback++;
      at.mtime = 0;
      if (     !save_find_known(st, st->path, &at)
            && (at.size = path_get_size(st->path)) > 0
            && (   st->there[file].size < 0
                || !save_find_same(st->path, in->files[file].path)))
      {
         path_get_mtime(st->path, &at.mtime);
         save_find_add(st, file, d, SAVE_FOUND_FALLBACK, &at);
      }
      return true;
   }
   return false;
}

/* Row 7: one folder listed, or the stat of one name there that is a
 * copy of a missing file, never a cut one (C-D20); false once none is
 * left */
static bool save_find_listing(struct save_find_state *st)
{
   size_t i;
   const struct save_find_input *in = st->in;
   for (;;)
   {
      if (!st->listed)
      {
         i = 0;
         while (i < in->num_files && !st->missing[i])
            i++;
         if (i == in->num_files || st->listing >= in->num_listings)
            return false;
         st->entry  = 0;
         st->listed = dir_list_new(in->listings[st->listing++], NULL,
               false, true, false, false);
         return true;
      }
      while (st->entry < st->listed->size)
      {
         struct save_find_stat at;
         struct save_find_dir d;
         const char *name = path_basename_nocompression(
               st->listed->elems[st->entry++].data);
         for (i = 0; i < in->num_files; i++)
            if (     st->missing[i]
                  && (   save_backups_copy_of(name, in->files[i].path)
                      || save_find_cloud_backup(name,
                         path_basename_nocompression(in->files[i].path))))
               break;
         if (i == in->num_files)
            continue;
         strlcpy(st->path, st->listed->elems[st->entry - 1].data,
               PATH_MAX_LENGTH);
         at.mtime = 0;
         if ((at.size = path_get_size(st->path)) > 0)
         {
            path_get_mtime(st->path, &at.mtime);
            memset(&d, 0, sizeof(d));
            d.dir = in->listings[st->listing - 1];
            d.row = in->listing_rows[st->listing - 1];
            save_find_add(st, i, &d, SAVE_FOUND_LISTED, &at);
         }
         return true;
      }
      string_list_free(st->listed);
      st->listed = NULL;
   }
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
                | SAVE_FOUND_FALLBACK | SAVE_FOUND_STAND_IN));
}

static bool save_find_stem_equal(const char *a, const char *b)
{
   size_t len = strlen(a) - strlen(path_get_extension(a));
   return    len == strlen(b) - strlen(path_get_extension(b))
          && !strncmp(a, b, len);
}

/* Closed, or other content loaded, since the push */
static bool save_find_gone_content(const struct save_find_state *st)
{
   return retro_atomic_load_acquire_int(&save_find_clears) != st->clears;
}

static bool save_find_can_adopt(void *userdata)
{
   size_t i;
   const struct save_find_adoption *adopt =
      (const struct save_find_adoption*)userdata;
   if (!save_find_file_missing(adopt->file, NULL))
      return false;
   for (i = 0; i < adopt->file->num_legacy; i++)
      if (!save_find_legacy_missing(adopt->file->legacy[i]))
         return false;
   return !save_find_gone_content(adopt->state);
}

static bool save_find_adopt(const struct save_find_state *st,
      const struct save_find_file *file, const char *source)
{
   struct save_find_adoption adopt;
   adopt.state = st;
   adopt.file  = file;
   return save_find_can_adopt(&adopt)
      && save_backups_copy_synced_if(source, file->path,
            save_find_can_adopt, &adopt);
}

/* Row @r's file to its expected path, unless something usable is
 * there now. An .srm brings the .rtc beside it when the expected .rtc
 * is missing; an .rtc never comes alone. */
static void save_find_copy(struct save_find_state *st, size_t r)
{
   size_t i, j;
   const struct save_find_input *in = st->in;
   const struct save_find_file *f   = &in->files[st->cands[r].file];
   if (!save_find_adopt(st, f, st->list.found[r].path))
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
               && save_find_adopt(st, &in->files[j], st->path))
            st->list.found[i].flags |= SAVE_FOUND_COPIED;
   }
}

/* The content's CRC, which the load compares records by, a slice per
 * call; then the sure matches, one copy (an .srm with its .rtc) per
 * call; true once none is left */
static bool save_find_match(struct save_find_state *st)
{
   struct save_find_input *in = st->in;
   if (!in->has_crc && !in->hashed && in->lend)
   {
      if (content_lend_crc(in->lend, &in->got_crc,
               st->all ? 0 : CONTENT_LEND_STEP))
      {
         in->hashed = true;
         content_lend_return(in->lend);
         in->lend   = NULL;
      }
      return false;
   }
   if (in->offer_only)
      return true;
   for (; st->file < in->num_files; st->file++)
   {
      size_t i;
      size_t one = 0;
      size_t n   = 0;
      if (!st->missing[st->file] || in->files[st->file].rtc)
         continue;
      for (i = 0; i < st->list.num; i++)
      {
         if (st->cands[i].file != st->file)
            continue;
         /* A temporary save folder's: offered, so none is copied */
         if (st->list.found[i].flags
               & (SAVE_FOUND_FALLBACK | SAVE_FOUND_STAND_IN))
            break;
         if (save_find_sure_row(&st->list.found[i]))
         {
            one = i;
            n++;
         }
      }
      if (     i < st->list.num || n != 1 || !st->cands[one].has_crc
            || (!in->has_crc && !in->hashed))
         continue;
      if (st->cands[one].crc == (in->has_crc ? in->crc : in->got_crc))
      {
         save_find_copy(st, one);
         st->file++;
         return false;
      }
   }
   return true;
}

/* Rows 7-8 and other discs' names: offered only; a stand-in's folders
 * as well, and they keep their files from being copied */
static unsigned save_find_flags(const struct save_find_input *in,
      size_t dir, size_t name)
{
   unsigned flags = in->dirs[dir].stand_in ? SAVE_FOUND_STAND_IN : 0;
   if (in->dirs[dir].row >= 7 || in->names[name].offer_only)
      flags |= SAVE_FOUND_LISTED;
   return flags;
}

/* One stat, one path resolved, one folder listed, one expected, history
 * or info file read, one CRC slice or one copy (an .srm with its .rtc);
 * true once there is nothing left to do */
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
         st->phase = SAVE_FIND_FALLBACK;
         return    !per_file && !in->num_listings && !in->subsystem_dir
                && !in->num_fallbacks;
      }
      f = &in->files[st->file];
      /* A picked folder: missing as the push marked it; what is there
       * now, so that no spelling of it is a candidate */
      if (in->extra)
      {
         struct save_find_stat *at = &st->there[st->file];
         if ((at->size = path_get_size(f->path)) >= 0)
            path_get_mtime(f->path, &at->mtime);
         save_find_file_next(st);
         return false;
      }
      if (!st->legacy)
      {
         struct save_find_stat *at = &st->there[st->file];
         if (     (st->missing[st->file] = save_find_file_missing(f,
                     &at->size))
               && at->size >= 0)
            path_get_mtime(f->path, &at->mtime);
         if (st->missing[st->file] && f->num_legacy)
            st->legacy = 1;
         else
            save_find_file_next(st);
         return false;
      }
      /* An earlier name the load would take: present */
      if (!save_find_legacy_missing(f->legacy[st->legacy - 1]))
         st->missing[st->file] = false;
      if (!st->missing[st->file] || st->legacy++ == f->num_legacy)
         save_find_file_next(st);
      return false;
   }

   if (st->phase == SAVE_FIND_FALLBACK)
   {
      if (save_find_fallback(st))
         return false;
      st->phase = SAVE_FIND_SEARCH;
   }

   if (st->phase == SAVE_FIND_SEARCH)
   {
      size_t i  = 0;
      bool read = in->m3u || in->history || st->info < in->num_info;
      /* An .m3u's first disc, the history file and the info files, read
       * only when a file is missing */
      while (read && i < in->num_files && !st->missing[i])
         i++;
      if (read && i < in->num_files)
      {
         if (in->m3u)
            save_find_m3u(st->in);
         else if (in->history)
            save_find_history(st);
         else
            save_find_info(st);
         return false;
      }
      if (st->held.size > 0)
      {
         size_t dir = (st->next / per_dir) % in->num_dirs;
         if (save_find_own(st, dir))
            return false;
         if (st->own[dir] != SAVE_FIND_OWN)
            save_find_add(st, st->next / per_file, &in->dirs[dir],
                  save_find_flags(in, dir,
                     (st->next / per_name) % in->num_names), &st->held);
         st->held.size = 0;
         st->next++;
         return false;
      }
      for (; st->next < in->num_files * per_file; st->next++)
      {
         struct save_find_stat at;
         size_t file = st->next / per_file;
         size_t dir  = (st->next / per_dir) % in->num_dirs;
         size_t name = (st->next / per_name) % in->num_names;
         bool upper  = (st->next % per_name) != 0;
         if (!st->missing[file] || in->files[file].other_rom)
         {
            st->next = (file + 1) * per_file - 1;
            continue;
         }
         if (!upper)
            st->plain.size = -1;
         /* Past rows 1-3: N and the archive form, as written */
         if (     (   !in->dirs[dir].all_names
                   && (upper || (name && !in->names[name].base)))
               || in->dirs[dir].states
               || in->dirs[dir].row == 9
               /* A subsystem memory's there is row 8's */
               || (   in->files[file].subsystem
                   && string_is_equal(in->dirs[dir].dir, in->subsystem_dir))
               || st->own[dir] == SAVE_FIND_OWN
               || !save_find_candidate(st, file, dir, name, upper))
            continue;
         if (save_find_known(st, st->path, &at))
         {
            if (!upper)
               st->plain = at;
            continue;
         }
         at.mtime = 0;
         if ((at.size = path_get_size(st->path)) > 0)
         {
            path_get_mtime(st->path, &at.mtime);
            if (!upper)
               st->plain = at;
            /* Where case is ignored, the plain spelling's file again */
            if (     !upper || at.size != st->plain.size
                  || at.mtime != st->plain.mtime)
            {
               if (in->dirs[dir].row == 6 && !st->own[dir])
               {
                  st->held = at;
                  return false;
               }
               save_find_add(st, file, &in->dirs[dir],
                     save_find_flags(in, dir, name), &at);
            }
         }
         st->next++;
         return false;
      }
      if (save_find_exact(st) || save_find_listing(st))
         return false;
      /* Nothing from a picked folder is copied */
      if (in->extra)
         return true;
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
      if (     (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
            || save_find_gone_content(st))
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

/* @msg naming @name on screen, @path in the log */
static void save_find_notice(enum msg_hash_enums msg, const char *name,
      const char *path)
{
   char s[DIR_MAX_LENGTH + 64];
   int _len;
   char *full;
   const char *fmt = msg_hash_to_str(msg);
   size_t len      = strlen(fmt) + strlen(path) + 1;
   if ((_len = snprintf(s, sizeof(s), fmt, name)) > 0)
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

/* The source's folder */
static void save_find_copied_notice(const char *path)
{
   char dir[NAME_MAX_LENGTH];
   fill_pathname_parent_dir_name(dir, path, sizeof(dir));
   save_find_notice(MSG_SAVE_FOUND_COPIED, dir, path);
}

/* The configured save folder @dir, as its fallback notice shows it */
static void save_find_fallback_notice(const char *dir)
{
   if (!dir)
      dir = "";
   save_find_notice(MSG_SAVE_FALLBACK_OFFER, dir, dir);
}

/* The files @st found missing, for a search of a picked folder */
static void save_find_lost_keep(const struct save_find_state *st)
{
   size_t i;
   union string_list_elem_attr attr;
   attr.i = 0;
   string_list_free(save_find_lost);
   save_find_lost = NULL;
   for (i = 0; i < st->in->num_files; i++)
      if (     st->missing[i]
            && (save_find_lost || (save_find_lost = string_list_new())))
         string_list_append(save_find_lost, st->in->files[i].path, attr);
}

/* A picked folder's rows after those listed, offered only, each path
 * once; for the load it was pushed for only */
static void save_find_append(struct save_find_state *st, unsigned gen)
{
   size_t i, j;
   struct save_found *found;
   struct save_found_list *l = &save_find_list;
   if (     !st->done || st->in->gen != gen || !st->list.num
         || (l->num && l->gen != gen)
         || !save_find_rows_reserve(st->list.num, false))
      return;
   found  = l->found;
   l->gen = gen;
   for (i = 0; i < st->list.num; i++)
   {
      struct save_found *row = &st->list.found[i];
      for (j = 0; j < l->num; j++)
         if (save_files_path_equal(row->path, found[j].path))
            break;
      if (j < l->num)
         continue;
      RARCH_LOG("[SRAM] Found \"%s\" for \"%s\".\n", row->path,
            row->expected);
      found[l->num]        = *row;
      found[l->num].flags |= SAVE_FOUND_SEARCHED;
      l->num++;
      memset(row, 0, sizeof(*row));
   }
   save_find_recount();
   save_find_menu_refresh();
}

/* Main thread. A load other than the one it was pushed for, or none,
 * gets nothing. */
static void save_find_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *err)
{
   size_t i, kept;
   bool offered                = false;
   bool fallback               = false;
   bool told                   = false;
   struct save_find_state *st  = (struct save_find_state*)task->state;
   struct save_find_input *in  = st->in;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   (void)task_data; (void)user_data; (void)err;
   if (in->extra)
   {
      save_find_append(st, runloop_st->save_load_gen);
      return;
   }
   if (     in->gen != runloop_st->save_load_gen
         || !(runloop_st->save_load_hold & SAVE_LOAD_HOLD_PENDING))
      return;
   for (i = kept = 0; i < save_find_list.num; i++)
      if (save_find_list.found[i].flags & SAVE_FOUND_FOREIGN)
         save_find_row_keep(kept++, i);
      else
         save_find_row_drop(i);
   save_find_list.num = kept;
   for (i = 0; i < in->num_gone; i++)
      save_backups_drop_notes(in->gone[i]);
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
      save_find_lost_keep(st);
      if (!kept)
      {
         free(save_find_list.found);
         free(save_find_foreign_meta);
         save_find_foreign_meta = NULL;
         save_find_list = st->list;
         save_find_list.gen = in->gen;
         memset(&st->list, 0, sizeof(st->list));
      }
      else if (st->list.num && save_find_rows_reserve(st->list.num, false))
      {
         memcpy(save_find_list.found + kept, st->list.found,
               st->list.num * sizeof(*st->list.found));
         save_find_list.num += st->list.num;
         save_find_list.gen  = in->gen;
         st->list.num        = 0;
      }
   }
   save_find_recount();
   save_find_menu_refresh();
   for (i = kept; i < save_find_list.num; i++)
   {
      const struct save_found *row = &save_find_list.found[i];
      RARCH_LOG("[SRAM] Found \"%s\" for \"%s\".\n", row->path,
            row->expected);
      if (row->flags & SAVE_FOUND_FALLBACK)
         fallback = true;
      else if (!(row->flags & SAVE_FOUND_COPIED))
      {
         /* States alone are listed, not told */
         if (!(row->flags & SAVE_FOUND_STATE))
            offered = true;
      }
      /* Its .srm names a copy, not the .rtc that came with it */
      else if (!told && !in->files[st->cands[i - kept].file].rtc)
      {
         save_find_copied_notice(row->path);
         told = true;
      }
   }
   if (fallback)
      save_find_fallback_notice(in->fallback_name);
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
   free(st->own);
   string_list_free(st->listed);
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
         || !(st->there = (struct save_find_stat*)calloc(in->num_files + 1,
               sizeof(*st->there)))
         || !(st->own = (unsigned char*)calloc(in->num_dirs + 1, 1))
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
   st->clears      = retro_atomic_load_acquire_int(&save_find_clears);
   if (in->extra)
   {
      size_t i, j;
      /* The files missing at the load, as discovery found them */
      for (i = 0; save_find_lost && i < in->num_files; i++)
         for (j = 0; j < save_find_lost->size; j++)
            if (save_files_path_equal(in->files[i].path,
                     save_find_lost->elems[j].data))
               st->missing[i] = true;
   }
   else
      runloop_save_load_hold(SAVE_LOAD_HOLD_DISCOVERY);
   task_queue_push(task);
   return true;
}

/* The listing: each session file's copies and recovery files, then
 * the old state_undo folder; as discovery's listing, one folder listed
 * a call, then one file found there stat'ed a call */
struct save_find_list_state
{
   struct save_list_input *in;
   struct save_backups_places *places; /* by file, read at the push */
   struct save_listed_list list;
   /* The folder listed: its copies and unsaved files, or the
    * state_undo folder's names; the next of them */
   struct save_backups_entries copies;
   struct save_backups_entries unsaved;
   struct string_list *undo;
   size_t entry;
   size_t room;
   /* The next file x place; past them, the state_undo folder */
   size_t next;
   int clears;      /* save_find_clears at the push */
   bool done;
};

static struct save_listed *save_find_listed_add(
      struct save_find_list_state *st, const char *path, size_t file)
{
   struct save_listed *row;
   if (st->list.num == st->room)
   {
      size_t room = st->room ? st->room * 2 : 8;
      struct save_listed *rows = (struct save_listed*)realloc(
            st->list.rows, room * sizeof(*rows));
      if (!rows)
         return NULL;
      st->list.rows = rows;
      st->room      = room;
   }
   row = &st->list.rows[st->list.num];
   memset(row, 0, sizeof(*row));
   row->path     = strdup(path);
   row->expected = strdup(st->in->files[file]);
   if (!row->path || !row->expected)
   {
      free(row->path);
      free(row->expected);
      return NULL;
   }
   st->list.num++;
   return row;
}

/* @e, found for file @file, stat'ed, as a row of @kind */
static void save_find_listed_take(struct save_find_list_state *st,
      size_t file, struct save_backups_entry *e, unsigned kind)
{
   struct save_listed *row;
   const struct save_backup_name *name = &e->name;
   const char *base = path_basename_nocompression(e->path);
   save_backups_entry_stat(e);
   if (!(row = save_find_listed_add(st, e->path, file)))
      return;
   row->size   = e->size;
   row->mtime  = e->mtime;
   row->kind   = kind;
   row->reason = name->reason < SAVE_BACKUP_REASON_LAST
      ? (int)name->reason : -1;
   if (name->reason == SAVE_BACKUP_REASON_LAST)
      save_find_time(row->time, row->mtime);
   else
   {
      memcpy(row->time, name->time, sizeof(row->time));
      row->time[13] = ':';
      row->time[16] = ':';
   }
   if (     name->reason < SAVE_BACKUP_REASON_LAST && name->core_len
         && (row->core = (char*)malloc(name->core_len + 1)))
   {
      memcpy(row->core, base + name->core_off, name->core_len);
      row->core[name->core_len] = '\0';
   }
}

/* The session file of @file's extension; num_files when none has it */
static size_t save_find_undo_file(const struct save_list_input *in,
      const char *file)
{
   size_t k;
   const char *ext = strrchr(path_basename(file), '.');
   for (k = 0; ext && k < in->num_files; k++)
   {
      const char *e = strrchr(path_basename(in->files[k]), '.');
      if (e && string_is_equal(e, ext))
         return k;
   }
   return in->num_files;
}

/* Part 1's copy @file, "<name>[-<n>]<ext>", for session file @k */
static void save_find_listed_undo(struct save_find_list_state *st,
      const char *file, size_t k)
{
   struct save_listed *row = save_find_listed_add(st, file, k);
   if (!row)
      return;
   row->size   = path_get_size(file);
   if (!path_get_mtime(file, &row->mtime))
      row->mtime = 0;
   row->reason = -1;
   row->kind   = SAVE_LISTED_BACKUP;
   save_find_time(row->time, row->mtime);
}

/* Backups, then unsaved; each newest first */
static int save_find_listed_cmp(const void *a, const void *b)
{
   int c;
   const struct save_listed *x = (const struct save_listed*)a;
   const struct save_listed *y = (const struct save_listed*)b;
   if (x->kind != y->kind)
      return x->kind < y->kind ? -1 : 1;
   if ((c = strcmp(y->time, x->time)))
      return c;
   if (x->mtime != y->mtime)
      return x->mtime > y->mtime ? -1 : 1;
   return strcmp(y->path, x->path);
}

/* One listing or one stat; true when all are done */
static bool save_find_list_step(struct save_find_list_state *st)
{
   size_t i;
   const struct save_list_input *in = st->in;
   size_t pairs = in->num_files * SAVE_BACKUPS_PLACES;
   for (;;)
   {
      if (st->undo)
      {
         while (st->entry < st->undo->size)
         {
            const char *file = st->undo->elems[st->entry++].data;
            size_t k         = save_find_undo_file(in, file);
            if (k < in->num_files)
            {
               save_find_listed_undo(st, file, k);
               return false;
            }
         }
         string_list_free(st->undo);
         st->undo = NULL;
         break;
      }
      if (st->entry < st->copies.num + st->unsaved.num)
      {
         size_t file = (st->next - 1) / SAVE_BACKUPS_PLACES;
         i           = st->entry++;
         if (i < st->copies.num)
            save_find_listed_take(st, file, &st->copies.list[i],
                  SAVE_LISTED_BACKUP);
         else
            save_find_listed_take(st, file,
                  &st->unsaved.list[i - st->copies.num],
                  SAVE_LISTED_UNSAVED);
         return false;
      }
      save_backups_entries_free(&st->copies);
      save_backups_entries_free(&st->unsaved);
      st->entry = 0;
      if (st->next < pairs)
      {
         i = st->next++;
         if (!st->places[i / SAVE_BACKUPS_PLACES].dirs[
               i % SAVE_BACKUPS_PLACES])
            continue;
         save_backups_list_place(in->files[i / SAVE_BACKUPS_PLACES],
               &st->places[i / SAVE_BACKUPS_PLACES],
               (unsigned)(i % SAVE_BACKUPS_PLACES), &st->copies,
               &st->unsaved);
         return false;
      }
      if (     st->next++ == pairs && in->state_undo
            && (st->undo = dir_list_new(in->state_undo, NULL, false, true,
                  false, false)))
         return false;
      break;
   }
   if (st->list.num)
      qsort(st->list.rows, st->list.num, sizeof(*st->list.rows),
            save_find_listed_cmp);
   for (i = 0; i < st->list.num; i++)
      if (st->list.rows[i].kind == SAVE_LISTED_BACKUP)
         st->list.num_backups++;
   return true;
}

static void save_find_list_handler(retro_task_t *task)
{
   struct save_find_list_state *st = (struct save_find_list_state*)
      task->state;
   bool all                        = false;
#ifdef HAVE_THREADS
   all = task_queue_is_threaded();
#endif
   do
   {
      if (     (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
            || retro_atomic_load_acquire_int(&save_find_clears)
               != st->clears)
      {
         task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
         return;
      }
      if (save_find_list_step(st))
      {
         st->done = true;
         task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
         return;
      }
   } while (all);
}

/* Main thread. A load other than the one it was pushed for, or none,
 * gets nothing. */
static void save_find_list_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *err)
{
   struct save_find_list_state *st = (struct save_find_list_state*)
      task->state;
   (void)task_data; (void)user_data; (void)err;
   if (save_find_listings_out)
      save_find_listings_out--;
   if (     !st->done
         || st->in->gen != runloop_state_get_ptr()->save_load_gen
         || retro_atomic_load_acquire_int(&save_find_clears) != st->clears)
      return;
   save_find_listed_free(&save_find_listed_rows);
   save_find_listed_rows     = st->list;
   save_find_listed_rows.gen = st->in->gen;
   memset(&st->list, 0, sizeof(st->list));
   save_find_recount();
   save_find_menu_refresh();
}

static void save_find_list_input_free(struct save_list_input *in)
{
   size_t i;
   if (!in)
      return;
   for (i = 0; i < in->num_files; i++)
      free(in->files[i]);
   free(in->files);
   free(in->state_undo);
   free(in);
}

static void save_find_list_state_free(struct save_find_list_state *st)
{
   size_t i;
   if (!st)
      return;
   for (i = 0; st->places && i < st->in->num_files; i++)
      save_backups_places_free(&st->places[i]);
   free(st->places);
   save_find_list_input_free(st->in);
   save_find_listed_free(&st->list);
   save_backups_entries_free(&st->copies);
   save_backups_entries_free(&st->unsaved);
   string_list_free(st->undo);
   free(st);
}

static void save_find_list_cleanup(retro_task_t *task)
{
   save_find_list_state_free((struct save_find_list_state*)task->state);
}

bool task_push_save_list(struct save_list_input *in)
{
   size_t i;
   retro_task_t *task              = NULL;
   struct save_find_list_state *st = NULL;
   if (     !in
         || !(st = (struct save_find_list_state*)calloc(1, sizeof(*st))))
   {
      save_find_list_input_free(in);
      return false;
   }
   st->in = in;
   if (     !(st->places = (struct save_backups_places*)calloc(
               in->num_files + 1, sizeof(*st->places)))
         || !(task = task_init()))
   {
      save_find_list_state_free(st);
      return false;
   }
   /* The roots, read here: the next load sets them while a task may
    * still list */
   for (i = 0; i < in->num_files; i++)
      save_backups_places_of(in->files[i], &st->places[i]);
   task->handler             = save_find_list_handler;
   task->callback            = save_find_list_callback;
   task->cleanup             = save_find_list_cleanup;
   task->state               = st;
   task->flags              |= RETRO_TASK_FLG_MUTE;
   st->clears                = retro_atomic_load_acquire_int(
         &save_find_clears);
   save_find_listing_changes = in->changes;
   save_find_listing_armed   = true;
   save_find_listings_out++;
   task_queue_push(task);
   return true;
}

bool save_find_listing_stale(void)
{
   int changes;
   if (!save_find_listing_armed || save_find_listings_out)
      return false;
   changes = save_backups_changes();
   if (changes == save_find_listing_changes)
      return false;
   /* Once a move: a start that pushes nothing is not tried each frame */
   save_find_listing_changes = changes;
   return true;
}

static bool save_find_foreign_stale(int gen)
{
   return gen != retro_atomic_load_acquire_int(&save_find_foreign_gen);
}

static bool save_find_foreign_current(unsigned gen, unsigned registrations)
{
   return    gen == runloop_state_get_ptr()->save_load_gen
          && registrations == save_items_state_get_ptr()->registrations;
}

static bool save_find_foreign_cancelled(retro_task_t *task, int gen)
{
   return    save_find_foreign_stale(gen)
          || (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED);
}

static bool save_find_foreign_regular(const char *path)
{
   struct retro_vfs_file_identity id;
   int flags = path_stat(path);
   return    (flags & RETRO_VFS_STAT_IS_VALID)
          && !(flags & (RETRO_VFS_STAT_IS_DIRECTORY
                      | RETRO_VFS_STAT_IS_CHARACTER_SPECIAL))
          && (filestream_stat_identity(path, &id) != 1
              || id.type == RETRO_VFS_IDENTITY_REGULAR);
}

/* The suffix below a root, with the same path comparison as save files. */
static const char *save_find_foreign_below(const char *path, const char *root)
{
   const char *p = path;
   if (string_is_empty(root))
      return NULL;
   for (; *root; p++, root++)
   {
      if (!*p)
      {
         while (PATH_CHAR_IS_SLASH(*root))
            root++;
         return *root ? NULL : p;
      }
      if (PATH_CHAR_IS_SLASH(*p) && PATH_CHAR_IS_SLASH(*root))
         continue;
#if SAVE_FIND_CASES == 1
      if (tolower((unsigned char)*p) != tolower((unsigned char)*root))
#else
      if (*p != *root)
#endif
         return NULL;
   }
   if (*p && !PATH_CHAR_IS_SLASH(*p) && !PATH_CHAR_IS_SLASH(root[-1]))
      return NULL;
   while (PATH_CHAR_IS_SLASH(*p))
      p++;
   return p;
}

static size_t save_find_foreign_trim_dir(char *buf)
{
   size_t n = strlen(buf);
   while (n > 1 && PATH_CHAR_IS_SLASH(buf[n - 1])
         && !(n == 3 && buf[1] == ':'))
      buf[--n] = '\0';
   return n;
}

static const char *save_find_foreign_root(const struct save_foreign_paths *paths,
      unsigned i)
{
   return i < ARRAY_SIZE(paths->roots->dirs) ? paths->roots->dirs[i]
      : paths->beside;
}

/* Keep logical paths for binding and records. For validation, allow
 * the trusted root's projection, never a link in the suffix. */
static bool save_find_foreign_plain_path(const struct save_foreign_paths *paths,
      const char *path, char *buf)
{
   unsigned i;
   size_t n;
   char *projection = paths->projection;
   const char *tail = path;
   unsigned root = ARRAY_SIZE(paths->roots->dirs) + 1;
   if (strlcpy(buf, path, PATH_MAX_LENGTH) >= PATH_MAX_LENGTH
         || !(n = save_find_foreign_trim_dir(buf)))
      return false;
   for (i = 0; i <= ARRAY_SIZE(paths->roots->dirs); i++)
   {
      const char *below = save_find_foreign_below(path,
            save_find_foreign_root(paths, i));
      if (below && below > tail)
      {
         root = i;
         tail = below;
      }
   }
   if (tail != path)
   {
      if (paths->projected)
      {
         if (paths->projected[root])
            strlcpy(projection, paths->projected[root], PATH_MAX_LENGTH);
         else
            tail = path;
      }
      else
      {
         strlcpy(projection, save_find_foreign_root(paths, root), PATH_MAX_LENGTH);
         if (!path_resolve_realpath_weak(projection, PATH_MAX_LENGTH))
            tail = path;
      }
   }
   if (tail == path)
      strlcpy(projection, buf, PATH_MAX_LENGTH);
   else if (*tail && fill_pathname_join(projection, projection, tail,
                PATH_MAX_LENGTH) >= PATH_MAX_LENGTH)
      return false;
   save_find_foreign_trim_dir(projection);
   /* A dangling link below the root can survive weak resolution. Check
    * each component of that suffix before using the resolved spelling. */
   while (n > (size_t)(tail - path))
   {
      if (retro_vfs_path_is_link_impl(buf))
         return false;
      while (n && !PATH_CHAR_IS_SLASH(buf[n - 1]))
         n--;
      while (n && PATH_CHAR_IS_SLASH(buf[n - 1]))
         n--;
      buf[n] = '\0';
   }
   strlcpy(buf, path, PATH_MAX_LENGTH);
   save_find_foreign_trim_dir(buf);
   if (path_resolve_realpath_weak(buf, PATH_MAX_LENGTH))
      return save_files_path_equal(projection, buf);
   if (tail != path)
      return false;
   strlcpy(buf, projection, PATH_MAX_LENGTH);
   return true;
}

static bool save_find_foreign_owner_add(struct string_list *owners,
      const char *path, enum save_find_foreign_owner kind)
{
   union string_list_elem_attr attr;
   attr.i = kind;
   return string_is_empty(path) || string_list_append(owners, path, attr);
}

/* Borrow the registry only while taking the snapshot on the main thread. */
static struct string_list *save_find_foreign_owners(void)
{
   unsigned i;
   char source[PATH_MAX_LENGTH];
   const save_items_set_t *set = save_items_state_get_ptr()->current;
   struct string_list *owners = string_list_new();
   if (!owners)
      return NULL;
   if (!event_save_find_owner_paths(owners))
      goto fail;
   for (i = 0; set && i < set->num_items; i++)
   {
      const save_item_t *it = &set->items[i];
      if (!it->left_out && !save_find_foreign_owner_add(owners, it->path,
               it->item.storage == RETRO_SAVE_STORAGE_CORE_FOLDER
               ? SAVE_FOREIGN_OWNER_FOLDER : SAVE_FOREIGN_OWNER_FILE))
         goto fail;
      if (     it->item.scope == RETRO_SAVE_SCOPE_OTHER_CONTENT
            && string_starts_with(it->item.game_key, "path:"))
      {
         if (save_items_foreign_source(it->item.game_key, source, sizeof(source)))
         {
            if (!save_find_foreign_owner_add(owners, source, SAVE_FOREIGN_OWNER_SOURCE))
               goto fail;
         }
         else if (!it->left_out)
            goto fail;
      }
   }
   for (i = 0; set && set->contents && set->contents[i]; i++)
      if (!save_find_foreign_owner_add(owners, set->contents[i], SAVE_FOREIGN_OWNER_FILE))
         goto fail;
   if (set && (   !save_find_foreign_owner_add(owners, set->savestate, SAVE_FOREIGN_OWNER_FILE)
              || !save_find_foreign_owner_add(owners, set->replay, SAVE_FOREIGN_OWNER_FILE)
              || !save_find_foreign_owner_add(owners, set->disk_index, SAVE_FOREIGN_OWNER_FILE)))
      goto fail;
   return owners;
fail:
   string_list_free(owners);
   return NULL;
}

static bool save_find_foreign_owner_resolve(const struct save_foreign_paths *paths,
      struct string_list_elem *elem, char *buf)
{
   struct retro_vfs_file_identity id;
   struct save_foreign_owner *owner;
   bool physical;
   bool projected;
   size_t len;
   memset(&id, 0, sizeof(id));
   strlcpy(buf, elem->data, PATH_MAX_LENGTH);
   projected = path_resolve_realpath_weak(buf, PATH_MAX_LENGTH)
      ? !save_files_path_equal(buf, elem->data) || !retro_vfs_path_is_link_impl(elem->data)
      : save_find_foreign_plain_path(paths, elem->data, buf);
   if (!projected)
      /* A missing ROM has a name to protect, but no live writer or
       * physical file whose ownership could make other picks unsafe. */
      return elem->attr.i == SAVE_FOREIGN_OWNER_SOURCE
         && filestream_stat_identity(elem->data, &id) == 0;
   if (     elem->attr.i == SAVE_FOREIGN_OWNER_PROTECTED
         || elem->attr.i == SAVE_FOREIGN_OWNER_SOURCE)
      filestream_stat_identity(buf, &id);
   physical = !save_files_path_equal(buf, elem->data);
   if (!physical && !id.type)
      return true;
   len = physical ? strlen(buf) : 0;
   if (!(owner = (struct save_foreign_owner*)malloc(sizeof(*owner) + len + 1)))
      return false;
   owner->id   = id;
   owner->path = physical ? (char*)memcpy(owner + 1, buf, len + 1) : NULL;
   elem->userdata = owner;
   return true;
}

/* A trusted ROM directory may itself point into a reserved directory. */
static bool save_find_foreign_reserved(const struct save_foreign_paths *paths,
      const char *physical)
{
   const char *base = path_basename(physical);
   char *root      = paths->projection;
   bool under_root = false;
   unsigned i;
   char name[16];
   for (i = 0; i < ARRAY_SIZE(paths->roots->dirs); i++)
   {
      const char *p;
      size_t n = 0;
      if (!paths->roots->dirs[i])
         continue;
      if (paths->projected && paths->projected[i])
         strlcpy(root, paths->projected[i], PATH_MAX_LENGTH);
      else
      {
         strlcpy(root, paths->roots->dirs[i], PATH_MAX_LENGTH);
         if (!paths->projected)
            path_resolve_realpath_weak(root, PATH_MAX_LENGTH);
      }
      if (!(p = save_find_foreign_below(physical, root)))
         continue;
      under_root = true;
      while (n < sizeof(name) && p[n] && !PATH_CHAR_IS_SLASH(p[n]))
         n++;
      if (!n || n == sizeof(name))
         continue;
      memcpy(name, p, n);
      name[n] = '\0';
      if ((!i && save_backups_name_reserved(name))
            || string_is_equal_noncase(name, SAVE_BACKUPS_DIR))
         return true;
   }
   /* Outside the configured roots, a save's copies go beside it. */
   if (!under_root && (size_t)(base - physical) > STRLEN_CONST(SAVE_BACKUPS_DIR))
   {
      const char *p = base - 1 - STRLEN_CONST(SAVE_BACKUPS_DIR);
      if ((p == physical || PATH_CHAR_IS_SLASH(p[-1]))
            && string_starts_with_case_insensitive(p, SAVE_BACKUPS_DIR))
         return true;
   }
   return false;
}

/* Plain paths still go through the registry's ordinary collision checks.
 * Compare physical names here if either name uses a linked root. */
static bool save_find_foreign_unaliased(const struct save_foreign_paths *paths,
      const char *path, char *buf)
{
   size_t i;
   bool projected, identified = false;
   struct retro_vfs_file_identity id;
   if (!save_find_foreign_plain_path(paths, path, buf)
         || save_find_foreign_reserved(paths, buf))
      return false;
   projected = !save_files_path_equal(path, buf);
   for (i = 0; i < paths->owners->size; i++)
   {
      const struct string_list_elem *elem = &paths->owners->elems[i];
      const struct save_foreign_owner *owner =
         (const struct save_foreign_owner*)elem->userdata;
      bool owner_projected = owner && owner->path;
      const char *name     = owner_projected ? owner->path : elem->data;
      if (     elem->attr.i == SAVE_FOREIGN_OWNER_PROTECTED
            || elem->attr.i == SAVE_FOREIGN_OWNER_SOURCE)
      {
         if (     save_files_path_equal(path, elem->data)
               || save_files_path_equal(buf, name))
            return false;
         if (owner && owner->id.type == RETRO_VFS_IDENTITY_REGULAR)
         {
            if (!identified)
            {
               filestream_stat_identity(buf, &id);
               identified = true;
            }
            if (     id.type == RETRO_VFS_IDENTITY_REGULAR
                  && id.dev == owner->id.dev
                  && !memcmp(id.id, owner->id.id, sizeof(id.id)))
               return false;
         }
         continue;
      }
      if ((!projected && !owner_projected) || save_files_path_equal(path, elem->data))
         continue;
      if (save_files_path_equal(buf, name)
            || (elem->attr.i == SAVE_FOREIGN_OWNER_FOLDER
                && save_find_foreign_below(buf, name)))
         return false;
   }
   return true;
}

/* Legacy names are derived from the binding itself, never searched
 * across the candidate directories. */
static bool save_find_foreign_legacy(char ***out, const char *path,
      const char *stem, char *const *exts, size_t n, char *buf,
      const struct save_foreign_paths *paths, char *resolved)
{
   size_t i, len;
   if (!n)
      return true;
   if (!(*out = (char**)calloc(n, sizeof(**out))))
      return false;
   len = (size_t)(path_basename(path) - path);
   memcpy(buf, path, len);
   len += strlcpy(buf + len, stem, PATH_MAX_LENGTH - len);
   if (len >= PATH_MAX_LENGTH - 1)
      return true;
   buf[len++] = '.';
   for (i = 0; i < n; i++)
      if (     strlcpy(buf + len, exts[i], PATH_MAX_LENGTH - len)
                  < PATH_MAX_LENGTH - len
            && save_find_foreign_unaliased(paths, buf, resolved)
            && !((*out)[i] = strdup(buf)))
         return false;
   return true;
}

static bool save_find_foreign_dir_add(struct save_foreign_find *st, char *dir)
{
   union string_list_elem_attr attr;
   size_t i;
   struct string_list *dirs = st->dirs;
   save_find_foreign_trim_dir(dir);
   if (!save_find_foreign_plain_path(&st->paths, dir, st->resolved)
         || save_find_foreign_reserved(&st->paths, st->resolved))
      return true;
   for (i = 0; i < dirs->size; i++)
      if (save_files_path_equal(dirs->elems[i].userdata
                  ? (const char*)dirs->elems[i].userdata : dirs->elems[i].data,
               st->resolved))
         return true;
   attr.i = 0;
   if (!string_list_append(dirs, dir, attr))
      return false;
   if (save_files_path_equal(dir, st->resolved))
      return true;
   return (dirs->elems[dirs->size - 1].userdata = strdup(st->resolved)) != NULL;
}

static bool save_find_foreign_dir_name(const char *name)
{
   return name && *name && *name != '.' && !save_backups_name_reserved(name);
}

/* Read one entry (or open one of the two non-recursive walks). */
static bool save_find_foreign_dirs(struct save_foreign_find *st,
      const struct save_foreign_find_item *item)
{
   const char *root = st->in->save_root;
   if (!st->listing)
   {
      if (st->scan == 0)
         strlcpy(st->scratch, root, PATH_MAX_LENGTH);
      else if (     st->scan != 1
                 || !save_find_foreign_dir_name(item->foreign_content_dir_name)
                 || fill_pathname_join(st->scratch, root,
                    item->foreign_content_dir_name, PATH_MAX_LENGTH) >= PATH_MAX_LENGTH)
      {
         st->phase = SAVE_FOREIGN_PROBE;
         if (item->foreign_dir)
         {
            strlcpy(st->path, item->foreign_dir, PATH_MAX_LENGTH);
            return save_find_foreign_dir_add(st, st->path);
         }
         return true;
      }
      st->scan++;
      if (!save_find_foreign_plain_path(&st->paths, st->scratch, st->resolved)
            || save_find_foreign_reserved(&st->paths, st->resolved))
         return true;
      if (!save_find_foreign_dir_add(st, st->scratch))
         return false;
      st->listing = retro_opendir(st->scratch);
      if (!st->listing && path_is_directory(st->scratch))
         return false;
   }
   else if (retro_readdir(st->listing))
   {
      const char *name = retro_dirent_get_name(st->listing);
      if (     save_find_foreign_dir_name(name)
            && retro_dirent_is_dir(st->listing, st->scratch)
            && fill_pathname_join(st->path, st->scratch, name, PATH_MAX_LENGTH)
                  < PATH_MAX_LENGTH)
         return save_find_foreign_dir_add(st, st->path);
   }
   else
   {
      bool error = retro_dirent_error(st->listing);
      retro_closedir(st->listing);
      st->listing = NULL;
      return !error;
   }
   return true;
}

static bool save_find_foreign_probe(struct save_foreign_find *st,
      struct save_foreign_result *r, const struct save_foreign_find_item *item,
      const char *dir)
{
   unsigned c;
   size_t len = fill_pathname_join(st->path, dir, item->stem, PATH_MAX_LENGTH);
   if (len >= PATH_MAX_LENGTH - 1)
      return true;
   st->path[len++] = '.';
   if (strlcpy(st->path + len, item->ext, PATH_MAX_LENGTH - len)
         >= PATH_MAX_LENGTH - len)
      return true;
   for (c = 0; c < SAVE_FIND_CASES; c++)
   {
      int64_t size, mtime = 0;
      bool declined_before = false;
      struct save_foreign_candidate *candidate;
      if (c)
      {
         string_to_upper(st->path + len);
         if (string_is_equal(st->path + len, item->ext))
            break;
      }
      if (     !save_find_foreign_regular(st->path)
            || !save_find_foreign_unaliased(&st->paths, st->path, st->resolved)
            || (size = path_get_size(st->path)) <= 0)
         continue;
      path_get_mtime(st->path, &mtime);
      if (save_find_declined(&r->canonical, st->path, size, mtime, &declined_before))
         continue;
      if (r->num_candidates == r->capacity)
      {
         size_t cap = r->capacity ? r->capacity * 2 : 4;
         if (     cap <= r->capacity
               || cap > ((size_t)-1) / sizeof(*candidate)
               || !(candidate = (struct save_foreign_candidate*)realloc(
                       r->candidates, cap * sizeof(*candidate))))
            return false;
         r->candidates = candidate;
         r->capacity   = cap;
      }
      candidate = &r->candidates[r->num_candidates];
      memset(candidate, 0, sizeof(*candidate));
      if (!(candidate->path = strdup(st->path)))
         return false;
      r->num_candidates++;
      candidate->stat.size  = size;
      candidate->stat.mtime = mtime;
      candidate->declined_before = declined_before;
      save_backups_record_path_snapshot(st->scratch, PATH_MAX_LENGTH,
            st->path, &st->roots);
      if (*st->scratch)
      {
         if (!save_find_foreign_plain_path(&st->paths, st->scratch, st->resolved))
         {
            free(candidate->path);
            r->num_candidates--;
            continue;
         }
         if (!(candidate->record_path = strdup(st->scratch)))
            return false;
         candidate->has_record = save_backups_record_read(st->scratch,
               &candidate->record);
      }
   }
   return true;
}

/* One block per visit, independent of whether tasks have a worker. */
static bool save_find_foreign_hash(struct save_foreign_find *st,
      struct save_foreign_facts *facts)
{
   size_t n;
   int64_t got;
   if (!st->rom)
   {
#ifdef HAVE_COMPRESSION
      if (path_contains_compressed_file(facts->content_path))
      {
         uint64_t size = 0;
         facts->crc = file_archive_get_file_crc32_and_size(facts->content_path,
               &size);
         facts->has_crc = size > 0;
         facts->content_size = size <= INT64_MAX ? (int64_t)size : -1;
         return true;
      }
#endif
      if (!save_find_foreign_regular(facts->content_path))
         return true;
      facts->content_size = path_get_size(facts->content_path);
      if (     facts->content_size <= 0
            || facts->content_size > SAVE_FOREIGN_ROM_LIMIT)
         return true;
      if (!st->hash_buf)
         st->hash_buf = (uint8_t*)malloc(CONTENT_LEND_STEP);
      if (     !st->hash_buf
            || !(st->rom = filestream_open(facts->content_path,
                    RETRO_VFS_FILE_ACCESS_READ,
                    RETRO_VFS_FILE_ACCESS_HINT_SEQUENTIAL_BULK)))
         return true;
      st->remaining = facts->content_size;
   }
   n   = (size_t)MIN(st->remaining, CONTENT_LEND_STEP);
   got = filestream_read(st->rom, st->hash_buf, n);
   if (got == (int64_t)n)
   {
      facts->crc = encoding_crc32(facts->crc, st->hash_buf, n);
      if ((st->remaining -= got) > 0)
         return false;
      /* A growing or shrinking file cannot supply a stable CRC. */
      facts->has_crc = filestream_get_size(st->rom) == facts->content_size;
   }
   filestream_close(st->rom);
   st->rom = NULL;
   return true;
}

/* -1: conflict, 0: unknown, 1: match. */
static int save_find_foreign_match(const struct save_foreign_result *r,
      const struct save_foreign_candidate *c)
{
   if (!r->facts.has_crc || !c->has_record || !c->record.has_crc)
      return 0;
   return r->facts.crc == c->record.crc ? 1 : -1;
}

static void save_find_foreign_decide(struct save_foreign_find *st,
      struct save_foreign_result *r, const struct save_foreign_find_item *item)
{
   struct save_foreign_candidate *chosen = NULL, *persisted = NULL;
   size_t i, matches = 0, unknown = 0;
   bool changed = false;
   for (i = 0; i < r->num_candidates; i++)
   {
      struct save_foreign_candidate *c = &r->candidates[i];
      int match = save_find_foreign_match(r, c);
      if (save_files_path_equal(r->canonical.foreign_target, c->path))
         persisted = c;
      else if (c->declined_before)
         changed = true;
      if (match > 0)
      {
         chosen = c;
         matches++;
      }
      else if (!match)
      {
         if (!matches)
            chosen = c;
         unknown++;
      }
   }
   if (persisted && changed)
   {
      r->reoffer_changed = true;
      r->decision = SAVE_FOREIGN_OFFER_AMBIGUOUS;
      return;
   }
   if (persisted && r->num_candidates == 1)
   {
      chosen = persisted;
      r->facts.preserve_content_record = true;
   }
   else if (!(    (matches == 1 && !unknown)
               || (!matches && unknown == 1 && r->num_candidates == 1)))
      chosen = NULL;
   if (chosen)
   {
      r->bound                 = chosen->path;
      r->decision              = SAVE_FOREIGN_BIND_IN_PLACE;
      r->facts.nonempty_save   = true;
      r->facts.previous_record = chosen->has_record ? &chosen->record : NULL;
   }
   else if (!r->num_candidates)
   {
      if (     !r->canonical_safe
            || !save_find_foreign_unaliased(&st->paths, item->canonical_path, st->resolved)
            || (path_is_valid(item->canonical_path)
                && !save_find_foreign_regular(item->canonical_path)))
         return;
      r->bound                 = item->canonical_path;
      r->decision              = SAVE_FOREIGN_BIND_NEW;
      r->facts.nonempty_save   = path_get_size(r->bound) > 0;
      r->facts.previous_record = r->has_canonical ? &r->canonical : NULL;
   }
   else
      r->decision = SAVE_FOREIGN_OFFER_AMBIGUOUS;
   if (r->bound)
   {
      if (     !save_find_foreign_plain_path(&st->paths, r->bound, st->resolved)
            || (   !save_files_path_equal(r->bound, st->resolved)
                && !(r->physical = strdup(st->resolved)))
            || !save_find_foreign_legacy(&r->legacy, r->bound, item->stem,
                  item->legacy_exts, item->num_legacy_exts, st->path,
                  &st->paths, st->resolved))
         r->decision = SAVE_FOREIGN_UNRESOLVABLE;
   }
}

/* One incremental step; false ends this item's search. */
static bool save_find_foreign_step(struct save_foreign_find *st)
{
   struct save_foreign_result *r = &st->results[st->item];
   const struct save_foreign_find_item *item = &st->in->items[st->item];
   switch (st->phase)
   {
      case SAVE_FOREIGN_READ:
         st->paths.beside = item->foreign_dir;
         r->canonical_safe = !item->canonical_record
            || save_find_foreign_plain_path(&st->paths, item->canonical_record,
                  st->resolved);
         r->has_canonical = r->canonical_safe && item->canonical_record
            && save_backups_record_read(item->canonical_record, &r->canonical);
         if (!st->in->save_root)
         {
            if (     !item->foreign_dir
                  || !(st->listing = retro_opendir(item->foreign_dir)))
               return false;
            retro_closedir(st->listing);
            st->listing = NULL;
         }
         if (!(st->dirs = string_list_new()))
            return false;
         if (!st->in->save_root)
         {
            strlcpy(st->path, item->foreign_dir, PATH_MAX_LENGTH);
            if (!save_find_foreign_dir_add(st, st->path))
               return false;
         }
         st->phase = st->in->save_root ? SAVE_FOREIGN_DIRS : SAVE_FOREIGN_PROBE;
         r->facts.content_path = item->foreign_rom;
         r->facts.content_size = -1;
         return true;
      case SAVE_FOREIGN_DIRS:
         return save_find_foreign_dirs(st, item);
      case SAVE_FOREIGN_PROBE:
         if (st->dir < st->dirs->size)
            return save_find_foreign_probe(st, r, item,
                  st->dirs->elems[st->dir++].data);
         st->phase = SAVE_FOREIGN_HASH;
         return true;
      case SAVE_FOREIGN_HASH:
         if (save_find_foreign_hash(st, &r->facts))
            st->phase = SAVE_FOREIGN_DECIDE;
         return true;
      case SAVE_FOREIGN_DECIDE:
         save_find_foreign_decide(st, r, item);
         return false;
   }
   return false;
}

/* All primary decisions must be visible, including those after this item. */
static void save_find_foreign_filter_legacy(struct save_foreign_find *st, size_t i)
{
   struct save_foreign_result *r = &st->results[i];
   const struct save_foreign_find_item *item = &st->in->items[i];
   size_t k;
   if (!r->legacy || r->decision == SAVE_FOREIGN_UNRESOLVABLE)
      return;
   st->paths.beside = item->foreign_dir;
   for (k = 0; k < item->num_legacy_exts; k++)
   {
      size_t j;
      if (!r->legacy[k])
         continue;
      if (save_find_foreign_plain_path(&st->paths, r->legacy[k], st->resolved))
      {
         for (j = 0; j < st->in->num_items; j++)
         {
            const struct save_foreign_result *other = &st->results[j];
            if (     i != j
                  && (   other->decision == SAVE_FOREIGN_BIND_NEW
                      || other->decision == SAVE_FOREIGN_BIND_IN_PLACE)
                  && save_files_path_equal(st->resolved,
                        other->physical ? other->physical : other->bound))
               break;
         }
         if (j == st->in->num_items)
            continue;
      }
      free(r->legacy[k]);
      r->legacy[k] = NULL;
   }
}

static void save_find_foreign_handler(retro_task_t *task)
{
   struct save_foreign_find *st = (struct save_foreign_find*)task->state;
   nbio_budget_t budget;
   task_nbio_slice_open(&budget);
   do
   {
      if (save_find_foreign_cancelled(task, st->foreign_gen))
         break;
      if (st->owner < st->owners->size)
      {
         if (save_find_foreign_owner_resolve(&st->paths,
                  &st->owners->elems[st->owner++], st->resolved))
            continue;
         st->legacy_item = st->in->num_items;
         break;
      }
      if (st->item == st->in->num_items)
      {
         save_find_foreign_filter_legacy(st, st->legacy_item++);
         if (st->legacy_item == st->in->num_items)
            break;
         continue;
      }
      if (!save_find_foreign_step(st))
      {
         string_list_free(st->dirs);
         st->dirs = NULL;
         if (st->listing)
         {
            retro_closedir(st->listing);
            st->listing = NULL;
         }
         st->dir   = 0;
         st->scan  = 0;
         st->phase = SAVE_FOREIGN_READ;
         st->item++;
      }
      /* Hash at most one block per tick. */
      if (st->rom)
      {
         task_nbio_slice_close(&budget);
         return;
      }
   } while (task_nbio_slice_within_budget(&budget, 0, 0));
   task_nbio_slice_close(&budget);
   if (     st->legacy_item == st->in->num_items
         || save_find_foreign_cancelled(task, st->foreign_gen))
      task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
}

static void save_scope_probe_handler(retro_task_t *task)
{
   struct save_scope_probe *probe = (struct save_scope_probe*)task->state;
   nbio_budget_t budget;
   bool more;
   task_nbio_slice_open(&budget);
   do
      more = !(task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
         && save_scope_probe_step(probe);
   while (more && task_nbio_slice_within_budget(&budget, 0, 0));
   task_nbio_slice_close(&budget);
   if (!more)
      task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
}

static void save_scope_probe_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   const struct save_scope_probe *probe = (const struct save_scope_probe*)task->state;
   event_save_items_scope_facts(probe->registration,
         error || (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
         ? SAVE_SCOPE_UNCERTAIN : probe->facts);
}

static void save_scope_probe_cleanup(retro_task_t *task)
{
   save_scope_probe_free((struct save_scope_probe*)task->state);
}

bool task_push_save_scope_probe(struct save_scope_probe *probe)
{
   retro_task_t *task = task_init();
   if (!task)
      return false;
   task->handler = save_scope_probe_handler;
   task->callback = save_scope_probe_callback;
   task->cleanup = save_scope_probe_cleanup;
   task->state = probe;
   task->flags |= RETRO_TASK_FLG_MUTE;
   if (task_queue_push(task))
      return true;
   free(task);
   return false;
}

static bool save_find_foreign_offer_rows(struct save_foreign_find_item *item,
      struct save_foreign_result *r, unsigned gen)
{
   size_t i, first = save_find_list.num;
   bool viable = false;
   struct save_find_foreign_offer *offer;
   if (     !save_find_rows_reserve(r->num_candidates, true)
         || !(offer = (struct save_find_foreign_offer*)calloc(1, sizeof(*offer))))
      return false;
   for (i = 0; i < r->num_candidates; i++)
      if (save_find_foreign_match(r, &r->candidates[i]) >= 0)
         viable = true;
   retro_atomic_int_init(&offer->refs, 1);
   for (i = 0; i < r->num_candidates; i++)
   {
      struct save_foreign_candidate *c = &r->candidates[i];
      struct save_found *row = &save_find_list.found[save_find_list.num];
      int match = save_find_foreign_match(r, c);
      if (     viable && match < 0
            && !(r->reoffer_changed && (c->declined_before
                 || save_files_path_equal(r->canonical.foreign_target, c->path))))
         continue;
      memset(row, 0, sizeof(*row));
      if (!(row->expected = strdup(item->canonical_path)))
         break;
      row->path = c->path;
      c->path   = NULL;
      row->core = c->record.core_name;
      c->record.core_name = NULL;
      row->flags = SAVE_FOUND_FOREIGN | (match > 0 ? SAVE_FOUND_LIKELY : 0);
      row->size  = c->stat.size;
      row->mtime = c->stat.mtime;
      save_find_time(row->time, row->mtime);
      save_find_foreign_meta[save_find_list.num].offer = offer;
      save_find_foreign_meta[save_find_list.num].record_path = c->record_path;
      if (++save_find_offer_serial == 0)
         ++save_find_offer_serial;
      save_find_foreign_meta[save_find_list.num].token = save_find_offer_serial;
      c->record_path = NULL;
      save_find_foreign_meta[save_find_list.num++].crc_conflict = match < 0;
      retro_atomic_fetch_add_int(&offer->refs, 1);
      offer->num_rows++;
   }
   if (i != r->num_candidates)
      while (save_find_list.num > first)
         save_find_row_drop(--save_find_list.num);
   else
   {
      offer->item_id         = item->item_id;
      offer->foreign_rom     = item->foreign_rom;
      offer->foreign_dir     = item->foreign_dir;
      offer->stem            = item->stem;
      offer->legacy_exts     = item->legacy_exts;
      offer->num_legacy_exts = item->num_legacy_exts;
      offer->foreign_size    = r->facts.content_size;
      offer->foreign_crc     = r->facts.crc;
      offer->foreign_has_crc = r->facts.has_crc;
      item->item_id          = NULL;
      item->foreign_rom      = NULL;
      item->foreign_dir      = NULL;
      item->stem             = NULL;
      item->legacy_exts      = NULL;
      save_find_list.gen     = gen;
   }
   save_find_foreign_offer_free(offer);
   return save_find_list.num > first;
}

static void save_find_foreign_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *error)
{
   size_t i;
   bool offered = false;
   struct save_foreign_find *st = (struct save_foreign_find*)task->state;
   struct save_foreign_find_input *in = st->in;
   const save_items_set_t *set = save_items_state_get_ptr()->current;
   (void)task_data; (void)user_data; (void)error;
   if (save_find_foreign_stale(st->foreign_gen))
      return; /* The hold now belongs to another request (or no one). */
   if (save_find_foreign_current(in->gen, in->registrations))
      for (i = 0; set && i < in->num_items; i++)
      {
         struct save_foreign_find_item *item = &in->items[i];
         struct save_foreign_result *r = &st->results[i];
         unsigned idx = item->item_idx;
         if (     idx >= set->num_items || !set->items[idx].foreign_pending
               || !string_is_equal(item->item_id, set->items[idx].item.id))
            continue;
         if (!(task_get_flags(task) & RETRO_TASK_FLG_CANCELLED))
         {
            switch (r->decision)
            {
               case SAVE_FOREIGN_BIND_NEW:
               case SAVE_FOREIGN_BIND_IN_PLACE:
               {
                  size_t j;
                  const char *bound = r->bound;
                  const char *physical = r->physical ? r->physical : bound;
                  for (j = 0; j < i; j++)
                  {
                     const struct save_foreign_result *prior = &st->results[j];
                     unsigned prior_idx = in->items[j].item_idx;
                     const char *other;
                     if (prior_idx >= set->num_items || !prior->bound)
                        continue;
                     other = set->items[prior_idx].path;
                     if (     other
                           && (r->physical || prior->physical)
                           && save_files_path_equal(physical,
                                 prior->physical ? prior->physical : other))
                     {
                        /* Use the first owner's spelling to report this
                         * duplicate through the normal registry check. */
                        bound = other;
                        break;
                     }
                  }
                  if (save_items_bind_foreign(idx, bound,
                           (const char *const*)r->legacy,
                           (unsigned)item->num_legacy_exts))
                     event_save_items_foreign_bound(idx, &r->facts);
                  break;
               }
               case SAVE_FOREIGN_OFFER_AMBIGUOUS:
                  if (save_find_foreign_offer_rows(item, r, in->gen))
                  {
                     save_items_mark_foreign_ambiguous(idx);
                     offered = true;
                  }
                  break;
               case SAVE_FOREIGN_UNRESOLVABLE:
                  break;
            }
         }
         save_items_clear_foreign_pending(idx);
      }
   save_find_foreign_meta_trim();
   if (offered)
   {
      const char *msg = msg_hash_to_str(MSG_SAVES_FOUND_ELSEWHERE);
      save_find_recount();
      save_find_menu_refresh();
      RARCH_LOG("[SRAM] %s\n", msg);
      runloop_msg_queue_push(msg, strlen(msg), 1, 180, false, NULL,
            MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_INFO);
   }
   runloop_save_load_release(SAVE_LOAD_HOLD_FOREIGN);
}

void save_find_foreign_input_free(struct save_foreign_find_input *in)
{
   size_t i;
   if (!in)
      return;
   for (i = 0; i < in->num_items; i++)
   {
      struct save_foreign_find_item *item = &in->items[i];
      free(item->item_id);
      free(item->foreign_rom);
      free(item->stem);
      free(item->ext);
      free(item->canonical_path);
      free(item->canonical_record);
      free(item->foreign_content_dir_name);
      free(item->foreign_dir);
      save_find_foreign_strings_free(item->legacy_exts, item->num_legacy_exts);
   }
   free(in->items);
   free(in->save_root);
   free(in);
}

static void save_find_foreign_free(struct save_foreign_find *st)
{
   size_t i, j;
   for (i = 0; st->results && i < st->in->num_items; i++)
   {
      struct save_foreign_result *r = &st->results[i];
      for (j = 0; j < r->num_candidates; j++)
      {
         free(r->candidates[j].path);
         free(r->candidates[j].record_path);
         save_backups_record_free(&r->candidates[j].record);
      }
      free(r->candidates);
      free(r->physical);
      save_backups_record_free(&r->canonical);
      save_find_foreign_strings_free(r->legacy, st->in->items[i].num_legacy_exts);
   }
   if (st->rom)
      filestream_close(st->rom);
   if (st->listing)
      retro_closedir(st->listing);
   string_list_free(st->dirs);
   string_list_free(st->owners);
   save_backups_record_roots_free(&st->roots);
   free(st->results);
   free(st->path);
   free(st->scratch);
   free(st->resolved);
   free(st->paths.projection);
   free(st->hash_buf);
   save_find_foreign_input_free(st->in);
   free(st);
}

static void save_find_foreign_cleanup(retro_task_t *task)
{
   save_find_foreign_free((struct save_foreign_find*)task->state);
}

bool task_push_save_foreign_find(struct save_foreign_find_input *in)
{
   retro_task_t *task;
   struct save_foreign_find *st;
   if (     !in || !in->num_items
         || (runloop_state_get_ptr()->save_load_hold & SAVE_LOAD_HOLD_FOREIGN)
         || !(st = (struct save_foreign_find*)calloc(1, sizeof(*st))))
   {
      save_find_foreign_input_free(in);
      return false;
   }
   st->in = in;
   if (     !(st->results = (struct save_foreign_result*)calloc(in->num_items,
               sizeof(*st->results)))
         || !(st->path = (char*)malloc(PATH_MAX_LENGTH))
         || !(st->scratch = (char*)malloc(PATH_MAX_LENGTH))
         || !(st->resolved = (char*)malloc(PATH_MAX_LENGTH))
         || !(st->paths.projection = (char*)malloc(PATH_MAX_LENGTH))
         || !(st->owners = save_find_foreign_owners())
         || !save_backups_record_roots_copy(&st->roots)
         || !(task = task_init()))
   {
      save_find_foreign_free(st);
      return false;
   }
   st->paths.roots  = &st->roots;
   st->paths.owners = st->owners;
   st->foreign_gen = retro_atomic_load_acquire_int(&save_find_foreign_gen);
   task->handler   = save_find_foreign_handler;
   task->callback  = save_find_foreign_callback;
   task->cleanup   = save_find_foreign_cleanup;
   task->state     = st;
   task->flags    |= RETRO_TASK_FLG_MUTE;
   if (!task_queue_push(task))
   {
      save_find_foreign_free(st);
      free(task);
      return false;
   }
   if (in->initial_load)
      runloop_save_load_hold(SAVE_LOAD_HOLD_FOREIGN);
   else
      runloop_save_load_hold_only(SAVE_LOAD_HOLD_FOREIGN);
   return true;
}

size_t save_find_offer_token(size_t row)
{
   return save_find_foreign_meta && row < save_find_list.num
      ? save_find_foreign_meta[row].token : 0;
}

/* Without a token the path must name only one foreign offer. */
static size_t save_find_foreign_row(const char *path, size_t token)
{
   size_t i, row = save_find_list.num;
   for (i = 0; save_find_foreign_meta && i < save_find_list.num; i++)
      if (     save_find_foreign_meta[i].offer
            && (!token || save_find_foreign_meta[i].token == token)
            && save_files_path_equal(save_find_list.found[i].path, path))
      {
         if (row != save_find_list.num)
            return save_find_list.num;
         row = i;
      }
   return row;
}

static bool save_find_host_row_of(const char *path, char *expected, size_t len,
      unsigned *flags)
{
   size_t i;
   for (i = 0; i < save_find_listed_rows.num; i++)
      if (save_files_path_equal(save_find_listed_rows.rows[i].path, path))
      {
         strlcpy(expected, save_find_listed_rows.rows[i].expected, len);
         *flags = 0;
         return true;
      }
   for (i = 0; i < save_find_list.num; i++)
   {
      const struct save_found *row = &save_find_list.found[i];
      if (     !(row->flags & (SAVE_FOUND_COPIED | SAVE_FOUND_FOREIGN))
            && save_files_path_equal(row->path, path))
      {
         strlcpy(expected, row->expected, len);
         *flags = row->flags;
         return true;
      }
   }
   return false;
}

bool save_find_row_of(const char *path, char *expected, size_t len,
      unsigned *flags)
{
   size_t row;
   if (save_find_host_row_of(path, expected, len, flags))
      return true;
   row = save_find_foreign_row(path, 0);
   if (row == save_find_list.num)
      return false;
   strlcpy(expected, save_find_list.found[row].expected, len);
   *flags = save_find_list.found[row].flags;
   return true;
}

void save_find_use_select(const char *path)
{
   size_t row;
   unsigned flags;
   char ignored[1];
   free(save_find_use_path);
   save_find_use_path = path ? strdup(path) : NULL;
   save_find_use_token = 0;
   if (     path && !save_find_host_row_of(path, ignored, sizeof(ignored), &flags)
         && (row = save_find_foreign_row(path, 0)) < save_find_list.num)
      save_find_use_token = save_find_offer_token(row);
}

void save_find_use_select_entry(const char *path, size_t token)
{
   free(save_find_use_path);
   save_find_use_path  = path ? strdup(path) : NULL;
   save_find_use_token = token;
}

static void save_find_use_notice(const char *why, const char *chosen,
      const char *expected, const char *moved);

static bool save_find_foreign_merge(struct save_record *r,
      struct save_foreign_edit *edit)
{
   size_t i, j, n = r->num_declined + edit->num_declined;
   struct save_record_declined *all = NULL;
   if (     n < r->num_declined || n > ((size_t)-1) / sizeof(*all)
         || (   n && !(all = (struct save_record_declined*)realloc(
                         r->declined, n * sizeof(*all)))))
      return false;
   if (n)
      r->declined = all;
   for (i = 0; i < edit->num_declined; i++)
   {
      struct save_record_declined *d = &edit->declined[i];
      for (j = 0; j < r->num_declined; j++)
         if (save_files_path_equal(r->declined[j].path, d->path))
            break;
      if (j < r->num_declined)
         free(r->declined[j].path);
      else
         r->num_declined++;
      r->declined[j] = *d;
      d->path = NULL;
   }
   if (edit->chosen)
   {
      for (i = j = 0; i < r->num_declined; i++)
         if (save_files_path_equal(r->declined[i].path, edit->chosen))
            free(r->declined[i].path);
         else
            r->declined[j++] = r->declined[i];
      r->num_declined = j;
   }
   free(r->foreign_target);
   r->foreign_target = edit->chosen ? strdup(edit->chosen) : NULL;
   return !edit->chosen || r->foreign_target;
}

static const char *save_find_foreign_write_edit(struct save_foreign_action *action,
      struct save_foreign_edit *edit, const struct save_record *record)
{
   bool moved = false;
   const char *error = "the foreign save or its backup location changed";
   const char *path = edit->physical ? edit->physical : edit->canonical;
   const char *record_path = edit->record_resolved
      ? edit->record_resolved : edit->canonical_record;
   if (!edit->chosen && path_is_valid(path))
   {
      int claim;
      enum save_backup_result result;
      if (!save_find_foreign_regular(path))
         return "the existing save is not a regular file";
      if (!save_find_foreign_plain_path(&action->paths, edit->backup_dir,
               action->resolved))
         return "the backup location changed";
      result = save_backups_move_begin(action->resolved, path, action->core,
            SAVE_BACKUP_REPLACED, action->buf, PATH_MAX_LENGTH, NULL, NULL,
            &claim);
      if (result == SAVE_BACKUP_COPY_OWED)
      {
         if (     save_backups_copy_synced(path, action->buf)
               && save_backups_move_finish(path, action->buf))
         {
            result = SAVE_BACKUP_MADE;
            save_backups_changed();
         }
         save_backups_unclaim(claim);
      }
      if (result != SAVE_BACKUP_MADE)
         return "the existing save could not be backed up";
      moved = true;
   }
   if (     save_find_foreign_plain_path(&action->paths, edit->canonical,
               action->resolved)
         && save_find_foreign_plain_path(&action->paths, edit->canonical_record,
               action->resolved)
         && (!moved || save_find_foreign_plain_path(&action->paths,
               edit->backup_dir, action->resolved))
         && (!edit->chosen || save_find_foreign_plain_path(&action->paths,
               edit->chosen, action->resolved))
         && (!edit->chosen_record || save_find_foreign_plain_path(&action->paths,
               edit->chosen_record, action->resolved)))
   {
      if (save_backups_record_write(record_path, record, NULL, true))
         return NULL;
      error = "the foreign save record could not be written";
   }
   if (moved)
   {
      /* Roll back to the original directory even if its alias was retargeted. */
      if (     save_find_foreign_plain_path(&action->paths, path, action->resolved)
            && save_files_path_equal(path, action->resolved)
            && retro_vfs_file_restore_noreplace_impl(action->buf, path) == 0)
         moved = false;
      if (moved)
         RARCH_ERR("[Save] Could not restore \"%s\"; its bytes remain in \"%s\".\n",
               path, action->buf);
   }
   return error;
}

static const char *save_find_foreign_edit_disk(retro_task_t *task,
      struct save_foreign_action *action, struct save_foreign_edit *edit)
{
   struct save_record control;
   const char *error = NULL;
   const char *record_path;
   bool canonical = !edit->chosen
      || save_files_path_equal(edit->chosen, edit->canonical);
   if (!save_find_foreign_unaliased(&action->paths, edit->canonical, action->resolved))
      return "the foreign save location is aliased";
   if (!edit->chosen)
   {
      size_t i;
      for (i = 0; &action->edits[i] != edit; i++)
      {
         const struct save_foreign_edit *prior = &action->edits[i];
         if (     prior->ok
               && save_files_path_equal(action->resolved,
                     prior->physical ? prior->physical : prior->canonical))
            return "the canonical save is already being replaced";
      }
      if (     !save_files_path_equal(edit->canonical, action->resolved)
            && !(edit->physical = strdup(action->resolved)))
         return "out of memory";
   }
   if (!save_find_foreign_plain_path(&action->paths, edit->canonical_record,
            action->resolved))
      return "the foreign save or its backup location is aliased";
   if (     !save_files_path_equal(edit->canonical_record, action->resolved)
         && !(edit->record_resolved = strdup(action->resolved)))
      return "out of memory";
   record_path = edit->record_resolved ? edit->record_resolved : edit->canonical_record;
   if (edit->chosen)
   {
      RFILE *file;
      char byte;
      bool readable;
      if (     !save_find_foreign_unaliased(&action->paths, edit->chosen,
                  action->resolved)
            || !save_find_foreign_regular(action->resolved)
            || !(file = filestream_open(action->resolved, RETRO_VFS_FILE_ACCESS_READ,
                        RETRO_VFS_FILE_ACCESS_HINT_NONE)))
         return "the chosen save could not be read";
      edit->facts.nonempty_save = filestream_get_size(file) > 0;
      readable = edit->facts.nonempty_save && filestream_read(file, &byte, 1) == 1;
      if (filestream_close(file) || !readable)
         return "the chosen save is empty or unreadable";
      if (!save_find_foreign_legacy(&edit->legacy, edit->chosen,
               edit->offer->stem, edit->offer->legacy_exts,
               edit->offer->num_legacy_exts, action->buf, &action->paths,
               action->resolved))
         return "out of memory";
      if (edit->chosen_record)
      {
         if (!save_find_foreign_plain_path(&action->paths, edit->chosen_record,
                  action->resolved))
            return "the chosen save record or its location changed";
         if (!canonical && save_backups_record_read(action->resolved, &edit->record))
            edit->facts.previous_record = &edit->record;
      }
   }
   if (!save_backups_record_read(record_path, &control))
   {
      if (path_is_valid(record_path))
         return "the foreign save record could not be read";
      control.content_size  = -1;
      control.type_size     = -1;
      control.type_cut_size = -1;
   }
   if (     (!control.save && !(control.save = strdup(edit->canonical)))
         || !save_find_foreign_merge(&control, edit))
      error = "out of memory";
   else if (save_find_foreign_cancelled(task, action->foreign_gen))
      error = "the save session changed";
   else
      error = save_find_foreign_write_edit(action, edit, &control);
   if (!error && canonical)
   {
      edit->record = control;
      edit->facts.previous_record = &edit->record;
      memset(&control, 0, sizeof(control));
   }
   if (     !error && edit->chosen && edit->facts.has_crc
         && edit->facts.previous_record && edit->record.has_crc
         && edit->facts.crc != edit->record.crc)
      edit->facts.preserve_content_record = true;
   save_backups_record_free(&control);
   return error;
}

static const char *save_find_foreign_edit_projected(retro_task_t *task,
      struct save_foreign_action *action, struct save_foreign_edit *edit)
{
   char *projected[ARRAY_SIZE(action->roots.dirs) + 1] = { NULL };
   const char *error = "out of memory";
   unsigned i;
   action->paths.beside = edit->offer->foreign_dir;
   for (i = 0; i < ARRAY_SIZE(projected); i++)
   {
      const char *root = save_find_foreign_root(&action->paths, i);
      if (     root && strlcpy(action->resolved, root, PATH_MAX_LENGTH) < PATH_MAX_LENGTH
            && path_resolve_realpath_weak(action->resolved, PATH_MAX_LENGTH)
            && !(projected[i] = strdup(action->resolved)))
         break;
   }
   if (i == ARRAY_SIZE(projected))
   {
      /* Keep the save, backup and control record on one mapping until
       * the edit commits or rolls back. */
      action->paths.projected = projected;
      error = save_find_foreign_edit_disk(task, action, edit);
      action->paths.projected = NULL;
   }
   while (i)
      free(projected[--i]);
   return error;
}

static void save_find_foreign_action_handler(retro_task_t *task)
{
   struct save_foreign_action *action = (struct save_foreign_action*)task->state;
   nbio_budget_t budget;
   task_nbio_slice_open(&budget);
   do
   {
      struct save_foreign_edit *edit;
      if (save_find_foreign_cancelled(task, action->foreign_gen))
         break;
      if (action->owner < action->owners->size)
      {
         if (save_find_foreign_owner_resolve(&action->paths,
                  &action->owners->elems[action->owner++], action->resolved))
            continue;
         for (; action->next < action->num_edits; action->next++)
            action->edits[action->next].error = "could not check path ownership";
         break;
      }
      edit = &action->edits[action->next++];
      edit->error = save_find_foreign_edit_projected(task, action, edit);
      edit->ok    = !edit->error;
   } while (action->next < action->num_edits
         && task_nbio_slice_within_budget(&budget, 0, 0));
   task_nbio_slice_close(&budget);
   if (     action->next == action->num_edits
         || save_find_foreign_cancelled(task, action->foreign_gen))
      task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
}

static void save_find_foreign_action_callback(retro_task_t *task,
      void *task_data, void *user_data, const char *error)
{
   size_t i;
   struct save_foreign_action *action = (struct save_foreign_action*)task->state;
   (void)task_data; (void)user_data; (void)error;
   save_find_foreign_action_out = false;
   /* No host replacement can overlap this action. */
   runloop_save_load_release(SAVE_LOAD_HOLD_USE_JOB);
   if (save_find_foreign_stale(action->foreign_gen))
      return;
   runloop_save_load_release(SAVE_LOAD_HOLD_FOREIGN);
   if (     !save_find_foreign_current(action->gen, action->registrations)
         || (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED))
      return;
   for (i = 0; i < action->num_edits; i++)
   {
      struct save_foreign_edit *edit = &action->edits[i];
      unsigned idx = save_find_foreign_item(edit->offer, edit->canonical);
      if (!edit->ok)
         save_find_use_notice(edit->error, edit->chosen, edit->canonical, NULL);
      else if (idx != SAVE_ITEMS_NONE)
      {
         const save_item_t *it = &save_items_state_get_ptr()->current->items[idx];
         if (save_items_bind_foreign(idx,
                  edit->chosen ? edit->chosen : edit->canonical,
                  (const char *const*)edit->legacy,
                  edit->chosen ? (unsigned)edit->offer->num_legacy_exts : 0))
         {
            event_save_items_foreign_bound(idx, &edit->facts);
            if (edit->chosen && (it->item.flags & RETRO_SAVE_FLAG_RELOAD_NEEDS_RESET))
               event_save_items_foreign_reset(idx);
            else if (!edit->chosen)
            {
               size_t row;
               /* A shared canonical path has one writer. Use the
                * binding check to report the losing items. */
               for (row = 0; row < save_find_list.num; row++)
               {
                  const struct save_find_foreign_offer *offer =
                        save_find_foreign_meta[row].offer;
                  if (     offer && offer != edit->offer
                        && save_files_path_equal(save_find_list.found[row].expected,
                              edit->canonical))
                  {
                     unsigned other = save_find_foreign_item(offer, edit->canonical);
                     if (other != SAVE_ITEMS_NONE)
                        save_items_bind_foreign(other, edit->canonical, NULL, 0);
                  }
               }
            }
         }
         else
            save_find_use_notice("the foreign save could not be bound",
                  edit->chosen, edit->canonical, NULL);
      }
   }
   save_find_foreign_prune();
}

static void save_find_foreign_edit_free(struct save_foreign_edit *edit)
{
   size_t i;
   for (i = 0; i < edit->num_declined; i++)
      free(edit->declined[i].path);
   free(edit->declined);
   free(edit->canonical);
   free(edit->canonical_record);
   free(edit->record_resolved);
   free(edit->backup_dir);
   free(edit->chosen);
   free(edit->chosen_record);
   free(edit->physical);
   save_backups_record_free(&edit->record);
   if (edit->offer)
   {
      save_find_foreign_strings_free(edit->legacy, edit->offer->num_legacy_exts);
      save_find_foreign_offer_free(edit->offer);
   }
   memset(edit, 0, sizeof(*edit));
}

static void save_find_foreign_action_free(struct save_foreign_action *action)
{
   size_t i;
   for (i = 0; i < action->num_edits; i++)
      save_find_foreign_edit_free(&action->edits[i]);
   free(action->edits);
   free(action->core);
   free(action->buf);
   free(action->resolved);
   free(action->paths.projection);
   save_backups_record_roots_free(&action->roots);
   string_list_free(action->owners);
   free(action);
}

static void save_find_foreign_action_cleanup(retro_task_t *task)
{
   save_find_foreign_action_free((struct save_foreign_action*)task->state);
}

static const char *save_find_foreign_edit_snapshot(struct save_foreign_action *action,
      struct save_foreign_edit *edit, size_t row, bool fresh)
{
   size_t i;
   const struct save_found *selected = &save_find_list.found[row];
   const struct save_find_foreign_meta *meta = &save_find_foreign_meta[row];
   struct save_find_foreign_offer *offer = meta->offer;
   const char *canonical = selected->expected;
   unsigned idx = save_find_foreign_item(offer, canonical);
   size_t declines = 0;
   if (     idx == SAVE_ITEMS_NONE
         || content_savefile_is_live(canonical)
         || !save_items_can_bind_foreign(idx, canonical)
         || (   !fresh && !save_files_path_equal(canonical, selected->path)
             && (   content_savefile_is_live(selected->path)
                 || !save_items_can_bind_foreign(idx, selected->path))))
      return "the path is already owned or no longer available";
   if (!autosave_quiet(canonical))
      return "a save writer is still active";
   if (!save_backups_record_path(action->buf, PATH_MAX_LENGTH, canonical))
      return "the foreign save record has no path";
   for (i = 0; fresh && i < save_find_list.num; i++)
      if (     save_find_foreign_meta[i].offer
            && save_files_path_equal(save_find_list.found[i].expected, canonical))
         declines++;
   if (!fresh)
      declines = offer->num_rows - 1;
   if (     !(edit->canonical = strdup(canonical))
         || !(edit->canonical_record = strdup(action->buf))
         || (declines && !(edit->declined = (struct save_record_declined*)calloc(
                  declines, sizeof(*edit->declined)))))
      return "out of memory";
   if (fresh)
   {
      if (!save_backups_dir(action->buf, PATH_MAX_LENGTH, canonical))
         return "the existing save has no backup folder";
      if (!(edit->backup_dir = strdup(action->buf)))
         return "out of memory";
   }
   else if (     !(edit->chosen = strdup(selected->path))
              || (meta->record_path && !(edit->chosen_record = strdup(meta->record_path))))
      return "out of memory";
   for (i = 0; i < save_find_list.num; i++)
      if (     save_find_foreign_meta[i].offer
            && (fresh ? save_files_path_equal(save_find_list.found[i].expected, canonical)
                     : (save_find_foreign_meta[i].offer == offer && i != row)))
      {
         const struct save_found *other = &save_find_list.found[i];
         struct save_record_declined *d = &edit->declined[edit->num_declined++];
         if (!(d->path = strdup(other->path)))
            return "out of memory";
         d->size  = other->size;
         d->mtime = other->mtime;
      }
   retro_atomic_fetch_add_int(&offer->refs, 1);
   edit->offer = offer;
   edit->facts.content_path = offer->foreign_rom;
   edit->facts.content_size = offer->foreign_size;
   edit->facts.crc          = offer->foreign_crc;
   edit->facts.has_crc      = offer->foreign_has_crc;
   edit->facts.preserve_content_record = !fresh && meta->crc_conflict;
   return NULL;
}

static bool save_find_foreign_action_push(size_t row, bool fresh)
{
   size_t i, j;
   retro_task_t *task;
   const char *error = "out of memory";
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   struct save_foreign_action *action =
         (struct save_foreign_action*)calloc(1, sizeof(*action));
   if (!action)
      goto failed;
   if (     !(action->buf = (char*)malloc(PATH_MAX_LENGTH))
         || !(action->resolved = (char*)malloc(PATH_MAX_LENGTH))
         || !(action->paths.projection = (char*)malloc(PATH_MAX_LENGTH))
         || !(action->owners = save_find_foreign_owners())
         || !save_backups_record_roots_copy(&action->roots)
         || !(action->core = strdup(runloop_st->system.info.library_name))
         || !(action->edits = (struct save_foreign_edit*)calloc(
                  fresh ? save_find_list.num : 1, sizeof(*action->edits))))
      goto failed;
   action->paths.roots  = &action->roots;
   action->paths.owners = action->owners;
   for (i = row; i < (fresh ? save_find_list.num : row + 1); i++)
   {
      const struct save_found *selected = &save_find_list.found[i];
      const struct save_find_foreign_offer *offer = save_find_foreign_meta[i].offer;
      struct save_foreign_edit *edit = &action->edits[action->num_edits];
      if (!offer)
         continue;
      if (fresh)
      {
         for (j = row; j < i; j++)
            if (save_find_foreign_meta[j].offer == offer)
               break;
         if (j != i)
            continue;
         for (j = 0; j < action->num_edits; j++)
            if (save_files_path_equal(action->edits[j].canonical, selected->expected))
               break;
         if (j != action->num_edits)
            continue;
      }
      error = save_find_foreign_edit_snapshot(action, edit, i, fresh);
      if (!error)
         action->num_edits++;
      else
      {
         save_find_use_notice(error, fresh ? NULL : selected->path,
               selected->expected, NULL);
         save_find_foreign_edit_free(edit);
      }
   }
   if (!action->num_edits)
   {
      save_find_foreign_action_free(action);
      return false;
   }
   error = "could not queue the foreign save task";
   if (!(task = task_init()))
      goto failed;
   action->gen           = runloop_st->save_load_gen;
   action->registrations = save_items_state_get_ptr()->registrations;
   action->foreign_gen   = retro_atomic_load_acquire_int(&save_find_foreign_gen);
   task->handler         = save_find_foreign_action_handler;
   task->callback        = save_find_foreign_action_callback;
   task->cleanup         = save_find_foreign_action_cleanup;
   task->state           = action;
   task->flags          |= RETRO_TASK_FLG_MUTE;
   if (!task_queue_push(task))
   {
      free(task);
      goto failed;
   }
   save_find_foreign_action_out = true;
   runloop_save_load_hold_only(SAVE_LOAD_HOLD_FOREIGN);
   return true;

failed:
   if (action)
      save_find_foreign_action_free(action);
   save_find_use_notice(error, NULL, save_find_list.found[row].expected, NULL);
   return false;
}

static bool save_find_use_busy(void)
{
   bool busy = false;
#ifdef HAVE_NETWORKING
   busy = netplay_driver_ctl(RARCH_NETPLAY_CTL_IS_ENABLED, NULL);
#endif
#ifdef HAVE_BSV_MOVIE
   busy = busy || (input_state_get_ptr()->bsv_movie_state.flags
         & (  BSV_FLAG_MOVIE_START_RECORDING | BSV_FLAG_MOVIE_START_PLAYBACK
            | BSV_FLAG_MOVIE_RECORDING | BSV_FLAG_MOVIE_PLAYBACK)) != 0;
#endif
#ifdef HAVE_CLOUDSYNC
   busy = busy || task_cloud_sync_in_progress();
#endif
   return busy;
}

bool save_find_start_fresh(void)
{
   size_t i, j, n;
   bool stored                    = false;
   struct save_found *rows        = save_find_list.found;
   size_t num                     = save_find_list.num;
   struct save_record_declined *d = NULL;
   /* Per row: 1 its expected file tried, 2 declined */
   unsigned char *done            = NULL;
   if (     !num
         || !(d = (struct save_record_declined*)malloc(num * sizeof(*d)))
         || !(done = (unsigned char*)calloc(num, 1)))
   {
      free(d);
      return false;
   }
   if (     save_find_foreign_meta && !runloop_state_get_ptr()->save_load_hold
         && !save_find_use_due && !save_find_use_running()
         && !save_find_use_busy() && !runloop_save_files_off()
         && !(runloop_state_get_ptr()->flags & RUNLOOP_FLAG_IS_SRAM_SAVE_DISABLED)
         && !save_items_state_get_ptr()->read_only
#ifdef HAVE_CHEEVOS
         && !rcheevos_hardcore_active()
#endif
      )
      for (i = 0; i < num; i++)
         if (rows[i].flags & SAVE_FOUND_FOREIGN)
         {
            stored = save_find_foreign_action_push(i, true);
            break;
         }
   for (i = 0; i < num; i++)
   {
      if (done[i] || (rows[i].flags & (SAVE_FOUND_COPIED | SAVE_FOUND_FOREIGN)))
         continue;
      for (n = 0, j = i; j < num; j++)
         if (     !(rows[j].flags & (SAVE_FOUND_COPIED | SAVE_FOUND_FOREIGN))
               && save_files_path_equal(rows[j].expected, rows[i].expected))
         {
            d[n].path  = rows[j].path;
            d[n].size  = rows[j].size;
            d[n].mtime = rows[j].mtime;
            done[j]    = 1;
            n++;
         }
      if (!event_save_records_decline(rows[i].expected, d, n))
      {
         RARCH_WARN("[SRAM] Could not decline the saves found for \"%s\".\n",
               rows[i].expected);
         continue;
      }
      stored = true;
      for (j = i; j < num; j++)
         if (     done[j] == 1
               && save_files_path_equal(rows[j].expected, rows[i].expected))
            done[j] = 2;
   }
   for (i = j = 0; i < num; i++)
   {
      if (done[i] == 2)
      {
         RARCH_LOG("[SRAM] Declined \"%s\" for \"%s\".\n", rows[i].path,
               rows[i].expected);
         save_find_row_drop(i);
      }
      else
         save_find_row_keep(j++, i);
   }
   save_find_list.num = j;
   save_find_foreign_meta_trim();
   save_find_recount();
   free(d);
   free(done);
   return stored;
}

static void save_find_use_free(struct save_find_use *u)
{
   if (!u)
      return;
   free(u->chosen);
   free(u->expected);
   free(u->core);
   free(u->content);
   free(u->data);
   free(u->old);
   free(u->kept);
   free(u->state);
   free(u->state_kept);
   save_backups_places_free(&u->places);
   save_backups_places_free(&u->state_places);
   free(u);
}

/* MSG_SAVE_USE_FAILED on screen, or with @moved the folder the old
 * auto state went to; both files in the log */
static void save_find_use_notice(const char *why, const char *chosen,
      const char *expected, const char *moved)
{
   char msg[256];
   RARCH_ERR("[Save] Couldn't use \"%s\" for \"%s\": %s.\n",
         chosen ? chosen : "", expected ? expected : "", why);
   if (moved)
      snprintf(msg, sizeof(msg),
            msg_hash_to_str(MSG_SAVE_USE_FAILED_STATE_MOVED), moved);
   else
      strlcpy(msg, msg_hash_to_str(MSG_SAVE_USE_FAILED), sizeof(msg));
   runloop_msg_queue_push(msg, strlen(msg), 1, 180, true, NULL,
         MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
}

/* The save stays as it was, but for an auto state already set aside */
static void save_find_use_failed(const struct save_find_use *u)
{
   char *name = NULL;
   char *dir  = u->state_kept ? strdup(u->state_kept) : NULL;
   if (u->kept)
      RARCH_LOG("[Save] \"%s\" kept as \"%s\".\n", u->chosen, u->kept);
   if (dir && (name = (char*)path_basename_nocompression(dir)) > dir)
      name[-1] = '\0';
   save_find_use_notice(u->error ? u->error : "out of memory", u->chosen,
         u->expected, dir ? dir : u->state_kept);
   free(dir);
}

static bool save_find_use_target(char *target, size_t len, const char *path)
{
   bool link = retro_vfs_path_is_link_impl(path);
#if defined(_WIN32) && !defined(__WINRT__) && !defined(_XBOX)
   /* _wfullpath() alone does not follow the save's link. */
   if (     !strstr(path, "://")
         && (   link
             || !(PATH_CHAR_IS_SLASH(path[0]) && PATH_CHAR_IS_SLASH(path[1])))
         && strlcpy(target, path, len) < len
         && path_resolve_realpath_weak(target, len))
      return !link || (   !retro_vfs_path_is_link_impl(target)
                       && path_is_valid(target));
#elif !defined(_WIN32)
   if (link)
      return    strlcpy(target, path, len) < len
             && path_resolve_realpath(target, len, true)
             && strlen(target) + 1 < len;
#endif
   return !link && content_write_target(target, len, path);
}

bool save_find_use_relaunches(void)
{
#ifdef HAVE_MENU
   return    !runloop_state_get_ptr()->subsystem_current_count
          && !string_is_empty(path_get(RARCH_PATH_CONTENT));
#else
   return false;
#endif
}

bool save_find_use(void)
{
   size_t token                = save_find_use_token;
   size_t foreign_row          = save_find_list.num;
   unsigned flags              = 0;
   const char *why             = NULL;
   bool relaunch               = false;
   char *path                  = save_find_use_path;
   char *expected              = (char*)malloc(PATH_MAX_LENGTH);
   struct save_find_use *u     = NULL;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
   save_find_use_path          = NULL;
   save_find_use_token         = 0;
#ifdef HAVE_CHEEVOS
   if (rcheevos_hardcore_active())
   {
      const char *_msg = msg_hash_to_str(
            MSG_CHEEVOS_LOAD_SAVEFILE_PREVENTED_BY_HARDCORE_MODE);
      runloop_msg_queue_push(_msg, strlen(_msg), 0, 180, true, NULL,
            MESSAGE_QUEUE_ICON_DEFAULT, MESSAGE_QUEUE_CATEGORY_WARNING);
      free(expected);
      free(path);
      return false;
   }
#endif
   relaunch = save_find_use_relaunches();
   if (expected)
      expected[0] = '\0';
   if (path && token)
      foreign_row = save_find_foreign_row(path, token);
   if (foreign_row < save_find_list.num && expected)
   {
      const struct save_found *row = &save_find_list.found[foreign_row];
      strlcpy(expected, row->expected, PATH_MAX_LENGTH);
      flags = row->flags;
   }
   if (     !expected || !path
         || (   foreign_row == save_find_list.num
             && (   token
                 || !save_find_host_row_of(path, expected, PATH_MAX_LENGTH, &flags))))
      why = "no such row";
   else if (flags & SAVE_FOUND_STATE)
      why = "a state";
   else if (runloop_st->save_load_hold || save_find_use_due
         || save_find_use_running())
      why = "its saves are held";
   else if (save_find_use_busy())
      why = "netplay, a replay or a cloud sync";
   else if (     runloop_save_files_off()
              || (runloop_st->flags & RUNLOOP_FLAG_IS_SRAM_SAVE_DISABLED)
              || ((flags & SAVE_FOUND_FOREIGN) && save_items_state_get_ptr()->read_only))
      why = "saves are off";
   else if (flags & SAVE_FOUND_FOREIGN)
   {
      bool pushed = save_find_foreign_action_push(foreign_row, false);
      free(expected);
      free(path);
      return pushed;
   }
   else if (!relaunch)
      why = "no relaunch";
   else if (   !(u = (struct save_find_use*)calloc(1, sizeof(*u)))
            || !(u->expected = strdup(expected))
            || !(u->core     = strdup(path_get(RARCH_PATH_CORE)))
            || !(u->content  = strdup(path_get(RARCH_PATH_CONTENT)))
            || !(u->state    = (char*)malloc(PATH_MAX_LENGTH)))
      why = "out of memory";
   /* Check before either flush can write to disk. */
   else if (     retro_vfs_path_is_link_impl(expected)
              && !save_find_use_target(u->state, PATH_MAX_LENGTH, expected))
      why = "its save link could not be resolved";
   /* Set aside a pending Auto state along with the old save. */
   else if (     content_ram_state_pending()
              && (   !runloop_get_current_savestate_path(u->state,
                        PATH_MAX_LENGTH)
                  || !command_event_ram_state_to_file(u->state, true)))
      why = "its pending state could not be saved";
   if (why)
   {
      save_find_use_notice(why, path, expected, NULL);
      save_find_use_free(u);
      free(expected);
      free(path);
      return false;
   }
   free(expected);
   if (!runloop_get_savestate_path(u->state, PATH_MAX_LENGTH, -1))
      u->state[0]    = '\0';
   u->chosen         = path;
   u->gen            = runloop_st->save_load_gen;
   save_find_use_due = u;
   content_savefile_set_replacing(u->expected);
   runloop_flush_save_files();
   runloop_st->save_load_hold |= SAVE_LOAD_HOLD_REPLACED;
   save_find_use_check();
   return true;
}

/* The content's .state.auto moved to its backups as a "replaced" copy
 * (kept), as a not-loaded one is, before the chosen save lands: no
 * state of the old save loads over it, after a crash or a quit too.
 * True when none is left in its place. */
static bool save_find_use_set_aside(struct save_find_use *u)
{
   unsigned i;
   int claim;
   enum save_backup_result r = SAVE_BACKUP_FAILED;
   char *s                   = NULL;
   if (!*u->state || !path_is_valid(u->state))
      return true;
   if (!(s = (char*)malloc(2 * PATH_MAX_LENGTH)))
      return false;
   /* The backups, else where its recovery files go */
   for (i = 0; r == SAVE_BACKUP_FAILED && i < 3; i++)
   {
      const char *dir = u->state_places.dirs[i];
      if (string_is_empty(dir))
         continue;
      r = save_backups_move_begin(dir, u->state, u->state_places.core,
            SAVE_BACKUP_REPLACED, s, PATH_MAX_LENGTH, NULL, NULL, &claim);
      /* Across drives: copied synced, then it goes */
      if (r == SAVE_BACKUP_COPY_OWED)
         r = (  save_backups_copy_synced(u->state, s)
             && save_backups_move_finish(u->state, s))
            ? SAVE_BACKUP_MADE : SAVE_BACKUP_FAILED;
      else if (r == SAVE_BACKUP_MADE)
         retro_vfs_dir_sync_impl(dir);
      else if (r == SAVE_BACKUP_FAILED && i)
         path_rmdir(dir);
      save_backups_unclaim(claim);
   }
   if (r == SAVE_BACKUP_MADE)
   {
      /* Gone from its folder on the disk before the save is written */
      fill_pathname_basedir(s + PATH_MAX_LENGTH, u->state, PATH_MAX_LENGTH);
      retro_vfs_dir_sync_impl(s + PATH_MAX_LENGTH);
      u->state_kept = s;
      return true;
   }
   free(s);
   return r == SAVE_BACKUP_NO_FILE;
}

static bool save_find_use_write(const struct save_find_use *u)
{
   char target[PATH_MAX_LENGTH];
   return save_find_use_target(target, sizeof(target), u->expected)
       && filestream_write_file_atomic_synced(target, u->data, u->len);
}

/* One read or one write a call: the chosen file, the save, the save's
 * "replaced" copy, the old auto state aside, the chosen bytes over the
 * save. A cancel ends it before the copy; after it, as a failed step,
 * it keeps the chosen bytes in a recovery file, since retention may have
 * pruned their file. */
static void save_find_use_handler(retro_task_t *task)
{
   enum save_backup_result r;
   struct save_find_use *u = (struct save_find_use*)task->state;
   bool cancelled          =
      (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED) != 0;
   bool end                = true;
   if (cancelled && u->step < 3)
      u->error = "cancelled";
   else if (u->step == 0)
   {
      if (filestream_read_file(u->chosen, &u->data, &u->len))
         end = false;
      else
         u->error = "unreadable";
   }
   else if (u->step == 1)
   {
      char target[PATH_MAX_LENGTH];
      /* No save yet: nothing to copy */
      if (!save_find_use_target(target, sizeof(target), u->expected))
         u->error = "its save link could not be resolved";
      else if (     filestream_read_file(u->expected, &u->old, &u->old_len)
                 || !path_is_valid(u->expected))
         end = false;
      else
         u->error = "its save is unreadable";
   }
   else if (u->step == 2)
   {
      r = u->old
         ? save_backups_copy_image_places(u->expected, &u->places,
               SAVE_BACKUP_REPLACED, u->old, (size_t)u->old_len, true)
         : SAVE_BACKUP_NO_FILE;
      free(u->old);
      u->old = NULL;
      if (r == SAVE_BACKUP_MADE || r == SAVE_BACKUP_NO_FILE)
         end = false;
      else
         u->error = "no backup";
   }
   else if (u->step == 3 && !cancelled && save_find_use_set_aside(u))
      end = false;
   else if (u->step == 4 && !cancelled && save_find_use_write(u))
      u->ok = true;
   else
   {
      char *s = (char*)malloc(PATH_MAX_LENGTH);
      if (s && save_backups_recover_places(s, PATH_MAX_LENGTH, u->expected,
               &u->places, u->data, (size_t)u->len, true))
         u->kept = s;
      else
         free(s);
      u->error = cancelled ? "cancelled"
         : u->step == 3   ? "its auto state could not be set aside"
         : "unwritable";
   }
   u->step++;
   if (end)
      task_set_flags(task, RETRO_TASK_FLG_FINISHED, true);
}

static void save_find_use_callback(retro_task_t *task, void *task_data,
      void *user_data, const char *err)
{
   struct save_find_use *u     = (struct save_find_use*)task->state;
   runloop_state_t *runloop_st = runloop_state_get_ptr();
#ifdef HAVE_MENU
   content_ctx_info_t info;
#endif
   (void)task_data; (void)user_data; (void)err;
   save_find_use_out = false;
   content_savefile_set_replacing(NULL);
   if (u->state_kept)
      RARCH_LOG("[Save] \"%s\" set aside as \"%s\".\n", u->state,
            u->state_kept);
   /* Closed meanwhile: the close let the hold go; a load that waited
    * for the file goes on */
   if (     u->gen != runloop_st->save_load_gen
         || !(runloop_st->save_load_hold & SAVE_LOAD_HOLD_REPLACED))
   {
      if (runloop_st->save_load_hold & SAVE_LOAD_HOLD_USE_JOB)
         runloop_save_load_release(SAVE_LOAD_HOLD_USE_JOB);
      if (!u->ok)
         save_find_use_failed(u);
      return;
   }
   if (!u->ok)
   {
      runloop_save_load_release(SAVE_LOAD_HOLD_REPLACED);
      save_find_use_failed(u);
      return;
   }
   /* A quit's: the chosen bytes are in place, held until the close */
   if (task_get_flags(task) & RETRO_TASK_FLG_CANCELLED)
   {
      RARCH_LOG("[Save] Used \"%s\" for \"%s\"; cancelled, not "
            "relaunched.\n", u->chosen, u->expected);
      return;
   }
#ifdef HAVE_MENU
   memset(&info, 0, sizeof(info));
   free(save_find_relaunch);
   if (     (save_find_relaunch = strdup(u->content))
         && task_push_load_content_with_new_core_from_menu(u->core,
            u->content, &info, CORE_TYPE_PLAIN, NULL, NULL))
      return;
   free(save_find_relaunch);
   save_find_relaunch = NULL;
#endif
   /* The chosen bytes are in place: held, nothing writes them until
    * the close */
   RARCH_ERR("[Save] Couldn't relaunch \"%s\" after using \"%s\".\n",
         u->content, u->chosen);
   command_event(CMD_EVENT_UNLOAD_CORE, NULL);
}

static void save_find_use_cleanup(retro_task_t *task)
{
   save_find_use_free((struct save_find_use*)task->state);
}

void save_find_use_check(void)
{
   retro_task_t *task          = NULL;
   struct save_find_use *u     = save_find_use_due;
   runloop_state_t *runloop_st = NULL;
   if (!u)
      return;
   runloop_st = runloop_state_get_ptr();
   if (     u->gen != runloop_st->save_load_gen
         || !(runloop_st->save_load_hold & SAVE_LOAD_HOLD_REPLACED))
   {
      save_find_use_due = NULL;
      content_savefile_set_replacing(NULL);
      save_find_use_free(u);
      return;
   }
   /* A state task pushed before the hold may yet write the .state.auto
    * (a save over a file loads the old one for undo first) */
   if (     !autosave_quiet(u->expected)
         || content_save_state_in_progress(NULL)
         || content_load_state_in_progress(NULL))
      return;
   save_find_use_due = NULL;
   if (     !save_backups_places_of(u->expected, &u->places)
         || (   *u->state
             && !save_backups_places_of(u->state, &u->state_places))
         || !(task = task_init()))
   {
      content_savefile_set_replacing(NULL);
      runloop_save_load_release(SAVE_LOAD_HOLD_REPLACED);
      save_find_use_failed(u);
      save_find_use_free(u);
      return;
   }
   task->handler     = save_find_use_handler;
   task->callback    = save_find_use_callback;
   task->cleanup     = save_find_use_cleanup;
   task->state       = u;
   task->flags      |= RETRO_TASK_FLG_MUTE;
   save_find_use_out = true;
   task_queue_push(task);
}

bool save_find_use_running(void)
{
   return save_find_use_out || save_find_foreign_action_out;
}

bool save_find_use_reload(void)
{
   bool same =    save_find_relaunch
               && string_is_equal(save_find_relaunch,
                     path_get(RARCH_PATH_CONTENT));
   free(save_find_relaunch);
   save_find_relaunch = NULL;
   return same;
}
