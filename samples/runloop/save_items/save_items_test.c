/* The save item registry: negotiation, validation, deep copy, matching
 * by id, naming, earlier names, file conflicts and legacy retirement.
 * save_items.c is linked as it is; the logger is captured. */
/* The checks are asserts: keep them in every build. */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <compat/strl.h>
#include <file/file_path.h>
#include <lists/string_list.h>
#include <retro_miscellaneous.h>

#include "../../../save_items.h"

/* save_items_header.c, built as C89 */
unsigned header_sum_values(void);
void header_fill_frontend(struct retro_save_frontend_interface *fi);
void header_fill_item(struct retro_save_item *item,
      const struct retro_save_segment *segments, unsigned num_segments);
void header_fill_interface(struct retro_save_interface *iface,
      const struct retro_save_item *items, unsigned num_items);
void header_fill_entry(struct retro_save_entry *entry,
      struct retro_save_icon *icon);

/* Lines logged since logs_clear(), with their level: L, W or E. */
static char logs[64][1024];
static char log_levels[64];
static unsigned num_logs;

static void log_line(char level, const char *fmt, va_list ap)
{
   if (num_logs >= 64)
      return;
   vsnprintf(logs[num_logs], sizeof(logs[0]), fmt, ap);
   log_levels[num_logs++] = level;
}

void RARCH_LOG(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   log_line('L', fmt, ap);
   va_end(ap);
}

void RARCH_WARN(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   log_line('W', fmt, ap);
   va_end(ap);
}

void RARCH_ERR(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   log_line('E', fmt, ap);
   va_end(ap);
}

static void logs_clear(void)
{
   num_logs = 0;
}

/* Lines at @level since logs_clear(). */
static unsigned logs_at(char level)
{
   unsigned i, n = 0;
   for (i = 0; i < num_logs; i++)
      if (log_levels[i] == level)
         n++;
   return n;
}

/* "[SRAM] @line\n" was logged at @level since logs_clear(), once. */
static bool logged_once(char level, const char *line)
{
   unsigned i, n = 0;
   char want[1024];
   snprintf(want, sizeof(want), "[SRAM] %s\n", line);
   for (i = 0; i < num_logs; i++)
      if (log_levels[i] == level && !strcmp(logs[i], want))
         n++;
   return n == 1;
}

static unsigned char wram[64];
static unsigned char iram[128];
static struct retro_save_segment segs[2];

static bool RETRO_CALLCONV test_legacy_load(unsigned item, unsigned index,
      const char *format, const void *buf, size_t len)
{
   (void)item;
   (void)index;
   (void)format;
   (void)buf;
   (void)len;
   return true;
}

static struct save_items_paths plain_paths(void)
{
   struct save_items_paths p;
   memset(&p, 0, sizeof(p));
   p.core                = "TestCore";
   p.savefile            = "/saves/Game.v1.2.srm";
   p.savefile_dir        = "/saves";
   p.save_root           = "/saves";
   p.state_root          = "/states";
   p.system_dir          = "/bios";
   p.content             = "/roms/nes/Game.v1.2.nes";
   p.savestate           = "/states/Game.v1.2.state";
   p.replay              = "/states/Game.v1.2.replay";
   p.disk_index          = "/saves/Game.v1.2.ldci";
   p.savefile_dir_is_dir = true;
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = true;
   p.legacy_live[RETRO_MEMORY_RTC]      = true;
   return p;
}

static struct retro_save_item item_named(const char *id)
{
   struct retro_save_item it;
   header_fill_item(&it, segs, 2);
   it.id = id;
   return it;
}

/* The .srm of plain_paths(), as an earlier name. */
static const char *const legacy_srm[] = { "srm", NULL };
/* Earlier names Windows would read without their last '.' or ' '. */
static const char *const dropped_ext[] = { "sav.", NULL };
static const char *const dropped_dir[] = { "old /x.sav", NULL };

/* An item no check finds anything in. */
static struct retro_save_item clean_item(const char *id)
{
   struct retro_save_item it = item_named(id);
   it.include      = NULL;
   it.exclude      = NULL;
   it.legacy_paths = NULL;
   return it;
}

static void iface_of(struct retro_save_interface *iface,
      const struct retro_save_item *items, unsigned n)
{
   header_fill_interface(iface, items, n);
}

static const save_items_set_t *cur(void)
{
   return save_items_state_get_ptr()->current;
}

static const save_items_set_t *prev(void)
{
   return save_items_state_get_ptr()->previous;
}

static void test_negotiate(void)
{
   struct retro_save_frontend_interface fi;

   assert(save_items_get_frontend_interface(NULL,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   header_fill_frontend(&fi);
   fi.interface_version = 0;
   assert(!save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   header_fill_frontend(&fi);
   fi.interface_version = 2;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.interface_version == 1);
   assert(fi.compression == RETRO_SAVE_COMPRESSION_OFF);

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_STANDARD));
   assert(fi.compression == RETRO_SAVE_COMPRESSION_STANDARD);
   assert(fi.interface_version == 1);
   assert(fi.instance == RETRO_SAVE_INSTANCE_PRIMARY);
   assert(fi.storage_kinds == SAVE_ITEMS_STORAGE_KINDS);
   assert(fi.storage_kinds == 0x7f);
   assert(fi.item_flags == SAVE_ITEMS_ITEM_FLAGS);
   assert(fi.item_flags == 0x1fff);
   assert(fi.features == SAVE_ITEMS_FEATURES);
   assert(fi.features == 0x1f);
   assert(fi.features == (RETRO_SAVE_FEATURE_LEGACY_LOAD
         | RETRO_SAVE_FEATURE_REQUESTS | RETRO_SAVE_FEATURE_EVENTS
         | RETRO_SAVE_FEATURE_FOREIGN | RETRO_SAVE_FEATURE_ENTRIES));
   assert(fi.get_path && fi.notify);

   /* The frontend only clears bits. */
   header_fill_frontend(&fi);
   fi.storage_kinds = RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE);
   fi.item_flags    = 0;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.storage_kinds
         == RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE));
   assert(fi.item_flags == 0);
   assert(fi.instance == RETRO_SAVE_INSTANCE_SECONDARY);
}

/* Refused: nothing is current, and the set that was is previous,
 * dropped, until the end of the call. */
static void expect_refused(const struct retro_save_interface *iface)
{
   struct save_items_paths p = plain_paths();
   const save_items_set_t *before = cur();
   assert(!save_items_register(iface, &p));
   assert(!cur());
   assert(prev() == before);
   assert(save_items_state_get_ptr()->dropped == (before != NULL));
   save_items_drop_previous();
   assert(!prev() && !save_items_state_get_ptr()->dropped);
}

/* Registered, with item @i left out: no file, no retirement. */
static void expect_left_out(const struct retro_save_interface *iface,
      unsigned i)
{
   struct save_items_paths p = plain_paths();
   assert(save_items_register(iface, &p));
   assert(cur()->items[i].left_out && !cur()->items[i].path);
   assert(!save_items_frontend_owned(&cur()->items[i]));
   assert(cur()->items[i].item.legacy_memory == RETRO_SAVE_NO_LEGACY_MEMORY);
   assert(!save_items_take_refusal());
   save_items_drop_previous();
}

static void test_validation(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct retro_save_segment bad[1];
   struct save_items_paths p = plain_paths();

   /* Twice, so a refusal has a previous set to leave alone too. */
   items[0] = item_named("base");
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(save_items_register(&iface, &p));
   assert(cur() && cur()->num_items == 1);
   assert(prev() && prev()->num_items == 1);

   expect_refused(NULL);

   iface_of(&iface, items, 1);
   iface.item_size = SAVE_ITEMS_ITEM_MIN_SIZE - 1;
   expect_refused(&iface);

   iface_of(&iface, NULL, 1);
   expect_refused(&iface);

   items[0] = item_named(NULL);
   iface_of(&iface, items, 1);
   expect_refused(&iface);

   items[0] = item_named("same");
   items[1] = item_named("same");
   iface_of(&iface, items, 2);
   expect_refused(&iface);

   items[0] = item_named("buf");
   items[0].segments = NULL;
   iface_of(&iface, items, 1);
   expect_left_out(&iface, 0);

   items[0] = item_named("buf");
   items[0].num_segments = 0;
   iface_of(&iface, items, 1);
   expect_left_out(&iface, 0);

   bad[0].data = NULL;
   bad[0].size = 16;
   items[0] = item_named("buf");
   items[0].segments     = bad;
   items[0].num_segments = 1;
   iface_of(&iface, items, 1);
   expect_left_out(&iface, 0);

   items[0] = item_named("blob");
   items[0].storage = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   iface_of(&iface, items, 1);
   iface.blob_save = NULL;
   expect_left_out(&iface, 0);

   items[0] = item_named("req");
   iface_of(&iface, items, 1);
   iface.get_result = NULL;
   expect_refused(&iface);

   /* Zero items is a set; a core file needs no callbacks. */
   iface_of(&iface, NULL, 0);
   assert(save_items_register(&iface, &p));
   assert(cur()->num_items == 0);
   items[0] = item_named("card");
   items[0].storage  = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments = NULL;
   iface_of(&iface, items, 1);
   iface.request    = NULL;
   iface.get_result = NULL;
   iface.blob_size  = NULL;
   iface.blob_save  = NULL;
   iface.blob_load  = NULL;
   assert(save_items_register(&iface, &p));
   save_items_clear();
   assert(!cur() && !prev());
}

static char *dup_str(const char *s)
{
   char *d = (char*)malloc(strlen(s) + 1);
   assert(d);
   strcpy(d, s);
   return d;
}

static void test_deep_copy(void)
{
   struct
   {
      struct retro_save_item item;
      uint64_t newer_member;
   } wide[2];
   struct retro_save_interface iface;
   struct retro_save_scope_option *option;
   struct retro_save_scope_choice *choices;
   struct retro_save_segment *heap_segs;
   const char **legacy;
   char *id;
   char *label;
   const struct retro_save_item *c;
   struct save_items_paths p = plain_paths();

   heap_segs = (struct retro_save_segment*)malloc(2 * sizeof(*heap_segs));
   legacy    = (const char**)malloc(3 * sizeof(*legacy));
   option    = (struct retro_save_scope_option*)malloc(sizeof(*option));
   choices   = (struct retro_save_scope_choice*)malloc(2 * sizeof(*choices));
   assert(heap_segs && legacy && option && choices);
   choices[0].value      = dup_str("per-game");
   choices[0].key_scheme = dup_str("serial");
   choices[0].scope      = RETRO_SAVE_SCOPE_GAME;
   choices[1].value      = dup_str("disabled");
   choices[1].key_scheme = NULL;
   choices[1].scope      = RETRO_SAVE_SCOPE_NONE;
   option->key           = dup_str("card_mode");
   option->choices       = choices;
   option->num_choices   = 2;
   heap_segs[0].data = wram;
   heap_segs[0].size = sizeof(wram);
   heap_segs[1].data = iram;
   heap_segs[1].size = sizeof(iram);
   legacy[0] = dup_str("sav");
   legacy[1] = dup_str("old");
   legacy[2] = NULL;
   id        = dup_str("wram");
   label     = dup_str("Battery RAM");

   /* A core built against a newer header: a wider stride. */
   memset(wide, 0xa5, sizeof(wide));
   header_fill_item(&wide[0].item, heap_segs, 2);
   wide[0].item.flags       |= RETRO_SAVE_FLAG_EXACT_SIZE
                             | RETRO_SAVE_FLAG_UNLOAD_WRITES
                             | RETRO_SAVE_FLAG_SCOPE_OPTION;
   wide[0].item.scope_option = option;
   wide[0].item.id           = id;
   wide[0].item.label        = label;
   wide[0].item.legacy_paths = legacy;
   header_fill_item(&wide[1].item, segs, 2);
   wide[1].item.id           = "rtc";
   wide[1].item.storage      = RETRO_SAVE_STORAGE_CORE_FILE;
   wide[1].item.root         = RETRO_SAVE_ROOT_SYSTEM_DIR;
   wide[1].item.path         = "clock.bin";
   wide[1].item.legacy_memory = RETRO_MEMORY_RTC;
   wide[1].item.scope_option  = (const struct retro_save_scope_option*)
         (uintptr_t)1;
   header_fill_interface(&iface, &wide[0].item, 2);
   iface.item_size   = sizeof(wide[0]);
   iface.legacy_load = test_legacy_load;

   assert(save_items_register(&iface, &p));
   c = &cur()->items[0].item;
   assert(c->scope_option && c->scope_option != option);
   assert(c->scope_option->choices != choices);
   assert(c->scope_option->key != option->key);
   assert(c->scope_option->choices[0].value != choices[0].value);
   assert(c->scope_option->choices[0].key_scheme != choices[0].key_scheme);
   assert(!cur()->items[1].item.scope_option);

   /* Everything the core owned may go now; only segment data stays.
    * Scribbled first, so a shallow copy fails without ASan too. */
   memset((void*)legacy[0], 'X', strlen(legacy[0]));
   memset((void*)legacy[1], 'X', strlen(legacy[1]));
   memset(id, 'X', strlen(id));
   memset(label, 'X', strlen(label));
   free((void*)legacy[0]);
   free((void*)legacy[1]);
   free((void*)legacy);
   free(id);
   free(label);
   memset(heap_segs, 0, 2 * sizeof(*heap_segs));
   free(heap_segs);
   memset((void*)option->key, 'X', strlen(option->key));
   memset((void*)choices[0].value, 'X', strlen(choices[0].value));
   memset((void*)choices[0].key_scheme, 'X', strlen(choices[0].key_scheme));
   free((void*)option->key);
   free((void*)choices[0].value);
   free((void*)choices[0].key_scheme);
   free((void*)choices[1].value);
   memset(choices, 0, 2 * sizeof(*choices));
   memset(option, 0, sizeof(*option));
   free(choices);
   free(option);
   memset(wide, 0, sizeof(wide));

   assert(cur()->num_items == 2);
   assert(cur()->iface.items == NULL);
   assert(cur()->iface.entries == &cur()->entries);
   assert(cur()->entries.list != NULL);
   assert(cur()->iface.request && cur()->iface.blob_load);
   assert(cur()->iface.legacy_load == test_legacy_load);
   assert(!strcmp(cur()->items[0].legacy[0], "/saves/Game.v1.2.sav"));
   assert(!strcmp(cur()->items[0].legacy[1], "/saves/Game.v1.2.old"));
   assert(!cur()->items[0].legacy[2]);
   assert(!strcmp(cur()->items[1].legacy[0], "/bios/old"));
   assert(!strcmp(cur()->items[1].legacy[1], "/bios/older"));

   c = &cur()->items[0].item;
   assert(!strcmp(c->id, "wram"));
   assert(!strcmp(c->label, "Battery RAM"));
   assert(!strcmp(c->group, "cart"));
   assert(!strcmp(c->scope_key, "us"));
   assert(!strcmp(c->game_key, "serial:SLUS-00594"));
   assert(!strcmp(c->path, "srm"));
   assert(!strcmp(c->format, "nes:wram+n163"));
   assert(!strcmp(c->base_hash, "sha1:00"));
   assert(!strcmp(c->legacy_paths[0], "sav"));
   assert(!strcmp(c->legacy_paths[1], "old"));
   assert(c->legacy_paths[2] == NULL);
   assert(!strcmp(c->include[0], "slot1") && !c->include[1]);
   assert(!strcmp(c->exclude[0], "cache") && !c->exclude[1]);
   assert(!strcmp(c->accepts[0], "nes:wram") && !c->accepts[1]);
   assert(c->num_segments == 2);
   assert(c->segments[0].data == wram);
   assert(c->segments[0].size == sizeof(wram));
   assert(c->segments[1].data == iram);
   assert(c->storage == RETRO_SAVE_STORAGE_FRONTEND_BUFFER);
   assert(c->legacy_memory == RETRO_MEMORY_SAVE_RAM);
   assert(c->write_timing == RETRO_SAVE_WRITE_FRONTEND);
   assert(c->flags
         == (SAVE_ITEMS_ITEM_FLAGS & ~RETRO_SAVE_FLAG_CORE_ENCODES));
   assert(!strcmp(c->scope_option->key, "card_mode"));
   assert(c->scope_option->num_choices == 2);
   assert(!strcmp(c->scope_option->choices[0].value, "per-game"));
   assert(!strcmp(c->scope_option->choices[0].key_scheme, "serial"));
   assert(c->scope_option->choices[0].scope == RETRO_SAVE_SCOPE_GAME);
   assert(!strcmp(c->scope_option->choices[1].value, "disabled"));
   assert(!c->scope_option->choices[1].key_scheme);
   assert(c->scope_option->choices[1].scope == RETRO_SAVE_SCOPE_NONE);

   c = &cur()->items[1].item;
   assert(!strcmp(c->id, "rtc"));
   assert(c->legacy_memory == RETRO_MEMORY_RTC);
   assert(!strcmp(cur()->items[1].path, "/bios/clock.bin"));

   wide[0].item = clean_item("wram");
   iface_of(&iface, &wide[0].item, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].item.scope_option);
   assert(!strcmp(prev()->items[0].item.scope_option->key, "card_mode"));
   save_items_drop_previous();
   assert(!prev());
   save_items_clear();
}

static void register_ids(const char *const *ids, unsigned n)
{
   unsigned i;
   struct retro_save_interface iface;
   struct retro_save_item items[4];
   struct save_items_paths p = plain_paths();
   for (i = 0; i < n; i++)
   {
      items[i]      = item_named(ids[i]);
      items[i].path = ids[i];
   }
   iface_of(&iface, items, n);
   assert(save_items_register(&iface, &p));
}

static void test_matching(void)
{
   static const char *const a[] = { "wram", "rtc", "card" };
   static const char *const b[] = { "card", "wram" };
   static const char *const c[] = { "x", "card", "wram", "y" };

   register_ids(a, 3);
   assert(!prev());
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);

   register_ids(b, 2);
   assert(cur()->num_items == 2);
   assert(cur()->items[0].prev == 2);
   assert(cur()->items[1].prev == 0);
   assert(prev() && prev()->num_items == 3);
   assert(prev()->items[0].next == 1);
   assert(prev()->items[1].next == SAVE_ITEMS_NONE);
   assert(prev()->items[2].next == 0);
   /* The replaced set's buffers are still there to be read. */
   assert(prev()->items[1].item.segments[0].data == wram);
   save_items_drop_previous();
   assert(!prev());

   register_ids(c, 4);
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);
   assert(cur()->items[1].prev == 0);
   assert(cur()->items[2].prev == 1);
   assert(cur()->items[3].prev == SAVE_ITEMS_NONE);

   /* A set nobody dropped goes with the next registration. */
   register_ids(a, 3);
   assert(prev()->num_items == 4);
   assert(prev()->items[0].next == SAVE_ITEMS_NONE);
   assert(prev()->items[2].next == 0);

   save_items_clear();
   assert(!cur() && !prev());
}

/* RetroArch's own naming for one subsystem memory, as
 * runloop_path_init_subsystem() writes it. */
static void subsystem_oracle(char *out, size_t len, const char *content,
      const char *savefile_dir, bool dir_is_dir, const char *ext)
{
   char savename[NAME_MAX_LENGTH];
   fill_pathname(savename, content, "", sizeof(savename));
   if (dir_is_dir)
   {
      strlcpy(out, savefile_dir, len);
      fill_pathname_dir(out, savename, ext, len);
   }
   else
      fill_pathname(out, savename, ext, len);
}

static const char *path_of(unsigned root, const char *path,
      unsigned content_index, const struct save_items_paths *p)
{
   static char buf[PATH_MAX_LENGTH];
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   size_t need;

   items[0]               = item_named("x");
   items[0].storage       = root == RETRO_SAVE_ROOT_CONTENT_FILE
      ? RETRO_SAVE_STORAGE_IN_CONTENT : RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].root          = root;
   items[0].path          = path;
   items[0].content_index = content_index;
   /* At the .rtc name an item replaces RTC, or two would write it. */
   if (path && !strcmp(path, "rtc"))
      items[0].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, p));
   save_items_drop_previous();

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   need = fi.get_path(0, NULL, 0);
   if (!need)
      return NULL;
   assert(fi.get_path(0, buf, sizeof(buf)) == need);
   assert(strlen(buf) == need);
   return buf;
}

static void test_naming(void)
{
   static char want[PATH_MAX_LENGTH];
   static char long_content[PATH_MAX_LENGTH];
   static char long_ext[NAME_MAX_LENGTH];
   char tiny[8];
   unsigned i, j;
   size_t _len;
   const char *got;
   struct retro_save_frontend_interface fi;
   struct save_items_paths p = plain_paths();
   struct string_list *subsystem;
   union string_list_elem_attr attr;
   static const char *const exts[] = { ".srm", ".rtc", ".sav2" };

   /* Beside content 0's .srm, the way .rtc is named. */
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 0, &p),
         "/saves/Game.v1.2.srm"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "rtc", 0, &p),
         "/saves/Game.v1.2.rtc"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm2", 0, &p),
         "/saves/Game.v1.2.srm2"));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 1, &p));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, NULL, 0, &p));
   /* An extension that would leave the save dir gets no name. */
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "srm/../../x", 0, &p));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "/tmp/x", 0, &p));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "srm\\x", 0, &p));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "..", 0, &p));
   /* So does one too long to keep whole. */
   memset(long_ext, 'a', NAME_MAX_LENGTH - 2);
   long_ext[NAME_MAX_LENGTH - 2] = '\0';
   assert((got = path_of(RETRO_SAVE_ROOT_FRONTEND, long_ext, 0, &p)));
   assert(strlen(got) == strlen("/saves/Game.v1.2.") + NAME_MAX_LENGTH - 2);
   long_ext[NAME_MAX_LENGTH - 2] = 'a';
   long_ext[NAME_MAX_LENGTH - 1] = '\0';
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, long_ext, 0, &p));

   /* A --save override is save RAM's name whatever it ends in. */
   p.savefile = "/elsewhere/mine.sav";
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 0, &p),
         "/elsewhere/mine.sav"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "rtc", 0, &p),
         "/elsewhere/mine.rtc"));
   p = plain_paths();

   /* Per content in a subsystem session, as save RAM is named there. */
   attr.i    = 0;
   subsystem = string_list_new();
   assert(subsystem);
   assert(string_list_append(subsystem, "/roms/gb/Pokemon Red.gb", attr));
   assert(string_list_append(subsystem, "/roms/gb/Tetris.v1.1.gb", attr));
   p.subsystem = subsystem;
   for (j = 0; j < 2; j++)
   {
      p.savefile_dir_is_dir = j == 0;
      for (i = 0; i < 2; i++)
      {
         unsigned e;
         for (e = 0; e < 3; e++)
         {
            subsystem_oracle(want, sizeof(want), subsystem->elems[i].data,
                  p.savefile_dir, p.savefile_dir_is_dir, exts[e]);
            assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND,
                  exts[e] + 1, i, &p), want));
         }
      }
   }
   p.savefile_dir_is_dir = true;
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 1, &p),
         "/saves/Tetris.v1.1.srm"));
   p.savefile_dir_is_dir = false;
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 1, &p),
         "/roms/gb/Tetris.v1.srm"));
   assert(!path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 2, &p));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_CONTENT_DIR, "Tetris.sav", 1,
         &p), "/roms/gb/Tetris.sav"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_CONTENT_FILE, NULL, 1, &p),
         "/roms/gb/Tetris.v1.1.gb"));
   p.subsystem = NULL;
   string_list_free(subsystem);

   /* A long content name keeps the NAME_MAX_LENGTH stem runloop keeps. */
   _len = strlcpy(long_content, "/roms/gb/", sizeof(long_content));
   memset(long_content + _len, 'L', 2 * NAME_MAX_LENGTH);
   strlcpy(long_content + _len + 2 * NAME_MAX_LENGTH, ".gb",
         sizeof(long_content) - _len - 2 * NAME_MAX_LENGTH);
   subsystem = string_list_new();
   assert(subsystem);
   assert(string_list_append(subsystem, long_content, attr));
   p.subsystem           = subsystem;
   p.savefile_dir_is_dir = true;
   subsystem_oracle(want, sizeof(want), long_content, p.savefile_dir,
         true, ".srm");
   assert(strlen(want) == strlen("/saves/") + NAME_MAX_LENGTH - 1
         - strlen("/roms/gb/") + strlen(".srm"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 0, &p), want));
   p.savefile_dir_is_dir = false;
   subsystem_oracle(want, sizeof(want), long_content, p.savefile_dir,
         false, ".srm");
   assert(strlen(want) == NAME_MAX_LENGTH - 1 + strlen(".srm"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_FRONTEND, "srm", 0, &p), want));
   p.subsystem = NULL;
   string_list_free(subsystem);

   /* The other roots. */
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_SAVE_DIR, "core/card1.mcd", 0,
         &p), "/saves/core/card1.mcd"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_SYSTEM_DIR, "dc/vmu_a1.bin", 0,
         &p), "/bios/dc/vmu_a1.bin"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_SYSTEM_DIR, "/abs/vmu.bin", 0,
         &p), "/abs/vmu.bin"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_CONTENT_DIR, "Game.sav", 0, &p),
         "/roms/nes/Game.sav"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_CONTENT_FILE, NULL, 0, &p),
         "/roms/nes/Game.v1.2.nes"));
   assert(!strcmp(path_of(RETRO_SAVE_ROOT_ABSOLUTE, "/ini/saves", 0, &p),
         "/ini/saves"));
   assert(!path_of(RETRO_SAVE_ROOT_ABSOLUTE, NULL, 0, &p));
   assert(!path_of(RETRO_SAVE_ROOT_CONTENT_FILE, NULL, 1, &p));
   assert(!path_of(RETRO_SAVE_ROOT_DUMMY, "x", 0, &p));
   p.system_dir = NULL;
   assert(!path_of(RETRO_SAVE_ROOT_SYSTEM_DIR, "dc/vmu_a1.bin", 0, &p));

   /* Truncated as strlcpy truncates; the length still says it all. */
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   p = plain_paths();
   path_of(RETRO_SAVE_ROOT_SAVE_DIR, "core/card1.mcd", 0, &p);
   assert(fi.get_path(0, tiny, sizeof(tiny))
         == strlen("/saves/core/card1.mcd"));
   assert(!strcmp(tiny, "/saves/"));
   assert(fi.get_path(1, tiny, sizeof(tiny)) == 0);

   save_items_clear();
   assert(fi.get_path(0, tiny, sizeof(tiny)) == 0);
}

static void test_legacy(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));

   items[0] = item_named("srm");
   items[1] = item_named("card");
   items[1].storage       = RETRO_SAVE_STORAGE_CORE_FILE;
   items[1].path          = "card";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));
   assert(!save_items_legacy_retired(RETRO_SAVE_NO_LEGACY_MEMORY));

   /* A subsystem memory type, and a core file retiring RTC. */
   items[0].legacy_memory = 0x101;
   items[0].path          = "s101";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(save_items_legacy_retired(0x101));
   assert(save_items_legacy_retired(RETRO_MEMORY_RTC));

   save_items_clear();
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));
}

static void test_legacy_load_feature(void)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   /* Kept for the primary instance only. */
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_state_get_ptr()->features
         == (RETRO_SAVE_FEATURE_LEGACY_LOAD
             | RETRO_SAVE_FEATURE_REQUESTS | RETRO_SAVE_FEATURE_EVENTS
             | RETRO_SAVE_FEATURE_FOREIGN | RETRO_SAVE_FEATURE_ENTRIES));
   header_fill_frontend(&fi);
   fi.features = 0;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_state_get_ptr()->features
         == (RETRO_SAVE_FEATURE_LEGACY_LOAD
             | RETRO_SAVE_FEATURE_REQUESTS | RETRO_SAVE_FEATURE_EVENTS
             | RETRO_SAVE_FEATURE_FOREIGN | RETRO_SAVE_FEATURE_ENTRIES));

   /* Called only with the bit negotiated and the callback set. */
   items[0] = item_named("srm");
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->iface.legacy_load);
   assert(!save_items_can_legacy_load());
   iface.legacy_load = test_legacy_load;
   assert(save_items_register(&iface, &p));
   assert(save_items_can_legacy_load());
   header_fill_frontend(&fi);
   fi.features = 0;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.features == 0);
   assert(!save_items_can_legacy_load());

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   save_items_clear();
   assert(save_items_state_get_ptr()->features == 0);
   assert(!save_items_can_legacy_load());
}

static void test_legacy_names(void)
{
   static const char *const names[] = { "sav", "../x", "old", NULL };
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   const save_item_t *it;

   items[0] = item_named("srm");
   items[0].legacy_paths = names;
   items[1] = item_named("disk");
   items[1].storage      = RETRO_SAVE_STORAGE_IN_CONTENT;
   items[1].root         = RETRO_SAVE_ROOT_CONTENT_FILE;
   items[1].path         = NULL;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));

   /* An unsafe name is left out; the content file has no earlier name. */
   it = &cur()->items[0];
   assert(!strcmp(it->legacy[0], "/saves/Game.v1.2.sav"));
   assert(!strcmp(it->legacy[1], "/saves/Game.v1.2.old"));
   assert(!it->legacy[2]);
   assert(!cur()->items[1].legacy);

   save_items_clear();
}

/* A registered set, which the refusal that follows ends. */
static void conflict_start(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();
   save_items_clear();
   items[0] = item_named("srm");
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
}

/* Item @i alone is left out, for its file, and told once. */
static void expect_conflict(const struct retro_save_interface *iface,
      unsigned i, unsigned field)
{
   unsigned k, n = 0;
   const save_items_state_t *st = save_items_state_get_ptr();
   expect_left_out(iface, i);
   assert(!cur()->items[1 - i].left_out && cur()->items[1 - i].path);
   for (k = 0; k < st->num_issues; k++)
      if (st->issues[k].verdict == RETRO_SAVE_VERDICT_LEFT_OUT)
      {
         assert(st->issues[k].item == i && st->issues[k].field == field);
         n++;
      }
   assert(n == 1);
   assert(save_items_take_left_out());
   assert(!save_items_take_left_out());
   expect_left_out(iface, i);
   assert(!save_items_take_left_out());
}

static void test_conflict(void)
{
   static const char *const eep[]  = { "eep", NULL };
   static const char *const card[] = { "/abs/card.bin", NULL };
   static const char *const own[]  = { "/abs/a.bin", NULL };
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   /* Two frontend-owned items, one file. */
   conflict_start();
   items[0] = item_named("srm");
   items[1] = item_named("blob");
   items[1].storage = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 1, RETRO_SAVE_FIELD_PATH);

   /* The item that held the file keeps it, whatever its index. */
   conflict_start();
   items[1] = items[0];
   items[0] = item_named("blob");
   items[0].storage = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 0, RETRO_SAVE_FIELD_PATH);
   items[0] = items[1];

   /* A frontend-owned file that a core file names, in any case: the
    * core writes it. */
   conflict_start();
   items[1] = item_named("card");
   items[1].storage = RETRO_SAVE_STORAGE_CORE_FILE;
   items[1].root    = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path    = "GAME.V1.2.SRM";
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 0, RETRO_SAVE_FIELD_PATH);

   /* One file spelled two ways. */
   conflict_start();
   items[0] = item_named("a");
   items[0].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path = "/abs//x/./a.bin";
   items[1] = item_named("b");
   items[1].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[1].path = "/abs/x/a.bin/";
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 1, RETRO_SAVE_FIELD_PATH);
   assert(!strcmp(cur()->items[0].path, "/abs/x/a.bin"));

   /* A frontend file inside a core folder. */
   conflict_start();
   items[1] = item_named("dir");
   items[1].storage = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[1].root    = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path    = "card";
   items[1].include = NULL;
   items[1].exclude = NULL;
   items[0] = item_named("a");
   items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path = "card/a.bin";
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 0, RETRO_SAVE_FIELD_PATH);
   /* Nearest valid: a sibling folder. */
   items[0].path = "cards/a.bin";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].left_out && cur()->items[0].path);

   /* An earlier name that is another item's file. */
   conflict_start();
   items[0] = item_named("srm");
   items[0].legacy_paths = eep;
   items[1] = item_named("eep");
   items[1].path = "eep";
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 0, RETRO_SAVE_FIELD_LEGACY_PATHS);

   conflict_start();
   items[0] = item_named("a");
   items[0].root         = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path         = "/abs/a.bin";
   items[0].legacy_paths = card;
   items[1] = item_named("card");
   items[1].storage = RETRO_SAVE_STORAGE_CORE_FILE;
   items[1].root    = RETRO_SAVE_ROOT_ABSOLUTE;
   items[1].path    = "/abs/card.bin";
   iface_of(&iface, items, 2);
   expect_conflict(&iface, 0, RETRO_SAVE_FIELD_LEGACY_PATHS);

   /* Not conflicts: two descriptions of one core file, an item's own
    * file among its earlier names, a shared earlier name. */
   conflict_start();
   items[0] = item_named("card1");
   items[0].storage = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].root    = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path    = "/abs/card.bin";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   items[0] = item_named("a");
   items[0].root         = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path         = "/abs/a.bin";
   items[0].legacy_paths = own;
   items[1] = item_named("b");
   items[1].path = "b";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!save_items_take_refusal());

   /* A refusal for another reason is reported too, once. */
   items[1].id = "a";
   iface_of(&iface, items, 2);
   expect_refused(&iface);
   assert(save_items_take_refusal());
   assert(!save_items_take_refusal());

   save_items_clear();
}

/* A refusal ends the current set; what it retired stays retired until
 * the content unloads, whatever later sets name. */
static void test_dropped(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   items[0] = item_named("srm");
   items[0].legacy_paths  = NULL;
   items[1] = item_named("rtc");
   items[1].path          = "rtc";
   items[1].legacy_paths  = NULL;
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   /* Refused for a duplicate id: the set ends, and the memories it
    * retired go back to the frontend's own saving. */
   items[1].id = "srm";
   iface_of(&iface, items, 2);
   expect_refused(&iface);
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));
   assert(!save_items_legacy_retired(RETRO_SAVE_NO_LEGACY_MEMORY));
   assert(save_items_state_get_ptr()->num_retired == 0);

   /* Refused again with nothing current: nothing more to end. */
   expect_refused(&iface);
   assert(save_items_state_get_ptr()->num_retired == 0);

   /* A later set starts anew and retires only what it names. */
   items[0].legacy_memory = 0x101;
   items[0].path          = "srm2";
   items[1].id            = "eep";
   items[1].path          = "eep";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!prev() && !save_items_state_get_ptr()->dropped);
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);
   assert(save_items_legacy_retired(0x101));
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));

   /* At the .srm name it is left out: save RAM is the frontend's again,
    * and the core reports it. */
   save_items_drop_previous();
   items[0].path = "srm";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].left_out);
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   save_items_drop_previous();

   /* What an item a later set left out kept retired goes back too. */
   save_items_clear();
   items[0] = item_named("srm");
   items[0].legacy_paths = NULL;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   items[0].root = 6;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(cur()->items[0].left_out);
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(save_items_state_get_ptr()->num_retired == 1);
   items[1] = items[0];
   iface_of(&iface, items, 2);
   expect_refused(&iface);
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(save_items_state_get_ptr()->num_retired == 0);

   save_items_clear();
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));
   assert(!save_items_state_get_ptr()->retired);
   assert(save_items_state_get_ptr()->num_retired == 0);
}

static save_item_t held_item(const char *id, const char *format,
      unsigned num_segments, unsigned storage)
{
   save_item_t it;
   memset(&it, 0, sizeof(it));
   it.item              = item_named(id);
   it.item.format       = format;
   it.item.num_segments = num_segments;
   it.item.storage      = storage;
   return it;
}

/* The type a file holds against the item that takes it, and what the
 * file holds after an item of the same type took it. */
static void test_held_type(void)
{
   enum
   {
      BUF  = RETRO_SAVE_STORAGE_FRONTEND_BUFFER,
      BLOB = RETRO_SAVE_STORAGE_FRONTEND_BLOB
   };
   static const struct
   {
      const char *id;
      const char *format;
      unsigned num;
      unsigned storage;
      const char *now_id;
      const char *now_format;
      unsigned now_num;
      unsigned now_storage;
      bool other;
   } cases[] = {
      /* Another storage kind */
      { "a", "core:a",      2, BUF, "a", "core:a",      2, BLOB, true  },
      /* Both tagged, neither an extension of the other */
      { "a", "core:a",      2, BUF, "a", "core:b",      2, BUF,  true  },
      { "a", "core:a",      2, BUF, "b", "core:b",      2, BUF,  true  },
      { "a", "core:a+card", 2, BUF, "a", "core:a+rtc",  2, BUF,  true  },
      /* A moved id keeping the file the same way */
      { "a", "core:a",      2, BUF, "b", "core:a",      2, BUF,  false },
      { "a", NULL,          2, BUF, "b", "core:a",      2, BUF,  false },
      { "a", "core:a",      2, BUF, "b", NULL,          2, BUF,  false },
      /* Another id, another tag or size */
      { "a", "core:a",      2, BUF, "b", "core:a+card", 2, BUF,  true  },
      { "a", "core:a",      2, BUF, "b", "core:a",      1, BUF,  true  },
      { "a", NULL,          2, BUF, "b", NULL,          1, BUF,  true  },
      /* The same id appending or cutting */
      { "a", "core:a",      1, BUF, "a", "core:a+card", 2, BUF,  false },
      { "a", "core:a+card", 2, BUF, "a", "core:a",      1, BUF,  false },
      /* The same id and tag: one layout, one size */
      { "a", "core:a",      2, BUF, "a", "core:a",      2, BUF,  false },
      { "a", "core:a",      2, BUF, "a", "core:a",      1, BUF,  true  },
      /* The same id, either untagged */
      { "a", NULL,          2, BUF, "a", NULL,          1, BUF,  false },
      { "a", "core:a",      2, BUF, "a", NULL,          1, BUF,  false },
      { "a", NULL,          2, BUF, "a", "core:a",      1, BUF,  false }
   };
   unsigned i;
   size_t one, two;
   save_item_t it;
   save_items_held_t held;

   memset(&held, 0, sizeof(held));
   it = held_item("a", "core:a", 2, BUF);
   assert(!save_items_held_other(&held, &it));

   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      it = held_item(cases[i].id, cases[i].format, cases[i].num,
            cases[i].storage);
      save_items_held_set(&held, &it);
      it = held_item(cases[i].now_id, cases[i].now_format, cases[i].now_num,
            cases[i].now_storage);
      assert(save_items_held_other(&held, &it) == cases[i].other);
      save_items_held_free(&held);
   }

   it = held_item("a", NULL, 1, BUF);
   save_items_held_follow(&held, &it);
   assert(held.known && !held.format);
   one = held.size;
   save_items_held_free(&held);
   it = held_item("a", NULL, 2, BUF);
   save_items_held_set(&held, &it);
   two = held.size;
   assert(one < two);

   /* Untagged, the size follows the item */
   it = held_item("a", NULL, 1, BUF);
   save_items_held_follow(&held, &it);
   assert(!held.format && held.size == one);
   save_items_held_free(&held);

   /* An untagged item leaves the tag and its size */
   it = held_item("a", "core:a", 2, BUF);
   save_items_held_set(&held, &it);
   it = held_item("a", NULL, 1, BUF);
   save_items_held_follow(&held, &it);
   assert(!strcmp(held.format, "core:a") && held.size == two);
   save_items_held_free(&held);

   /* An append takes the longer tag and size */
   it = held_item("a", "core:a", 1, BUF);
   save_items_held_set(&held, &it);
   it = held_item("a", "core:a+card", 2, BUF);
   save_items_held_follow(&held, &it);
   assert(!strcmp(held.format, "core:a+card") && held.size == two);
   save_items_held_free(&held);

   /* The shortest cut decides what a memory appended after it loads */
   it = held_item("a", "core:a+b+c", 2, BUF);
   save_items_held_set(&held, &it);
   it = held_item("a", "core:a", 1, BUF);
   save_items_held_cut(&held, &it);
   it = held_item("a", "core:a+b", 2, BUF);
   save_items_held_cut(&held, &it);
   it = held_item("a", "core:a+rtc", 2, BUF);
   assert(save_items_held_kept(&held, &it) == one);
   it = held_item("a", "core:b+rtc", 2, BUF);
   assert(!save_items_held_kept(&held, &it));
   it = held_item("a", "core:a+b+c", 2, BUF);
   assert(!save_items_held_kept(&held, &it));
   save_items_held_free(&held);

   /* A cut leaves its bytes in the file, and so the longer tag */
   it = held_item("a", "core:a+card", 2, BUF);
   save_items_held_set(&held, &it);
   it = held_item("a", "core:a", 1, BUF);
   save_items_held_follow(&held, &it);
   assert(!strcmp(held.format, "core:a+card") && held.size == two);

   /* Unless the item gives them up */
   it.item.flags |= RETRO_SAVE_FLAG_EXACT_SIZE;
   save_items_held_follow(&held, &it);
   assert(!strcmp(held.format, "core:a") && held.size == one);
   save_items_held_free(&held);
}

/* A new id at the file of a replaced item whose id is gone, kept the
 * same way, is linked to it as a kept id is (a Transfer Pak cart moving
 * port); another tag or size at that file is not linked. */
static void test_port_move(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   items[0]              = item_named("tpak1");
   items[0].legacy_paths = NULL;
   items[0].root         = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path         = "/abs/cart.sav";
   items[0].format       = "gb:sram";
   items[0].port         = 1;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));

   /* The cart moves to port 2: linked. */
   items[0].id   = "tpak2";
   items[0].port = 2;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0 && prev()->items[0].next == 0);

   /* Another tag at that file: not linked. */
   items[0].id     = "tpak1";
   items[0].format = "gb:rtc";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);
   assert(prev()->items[0].next == SAVE_ITEMS_NONE);

   /* The same tag at another size: not linked. */
   items[0].id           = "tpak2";
   items[0].num_segments = 1;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);

   /* Untagged, the same size: linked. */
   items[0].id     = "tpak1";
   items[0].format = NULL;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0);

   /* A new id at a new file: not linked. */
   items[0].id   = "tpak2";
   items[0].path = "/abs/other.sav";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);

   /* The id is kept at another file: a kept id wins, so the new id at
    * its old file is not linked. */
   items[1]      = items[0];
   items[0].path = "/abs/x.sav";
   items[1].id   = "tpak1";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0);
   assert(cur()->items[1].prev == SAVE_ITEMS_NONE);

   /* After a refusal nothing is replaced, so nothing is linked. */
   items[1].id = "tpak2";
   iface_of(&iface, items, 2);
   expect_refused(&iface);
   items[1].id = "tpak1";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == SAVE_ITEMS_NONE);
   assert(cur()->items[1].prev == SAVE_ITEMS_NONE);

   save_items_clear();
}

/* A kept id stays linked wherever it moves; at its own file a format
 * changed other than by appending or cutting is logged. */
static void test_kept_move(void)
{
   unsigned i;
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   items[0]              = item_named("cart");
   items[0].legacy_paths = NULL;
   items[0].root         = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path         = "/abs/cart.sav";
   items[0].format       = "gb:sram";
   items[1]              = items[0];
   items[1].id           = "rtc";
   items[1].path         = "/abs/rtc.sav";
   items[1].format       = "gb:rtc";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));

   /* The cart moves onto the file of the gone rtc. */
   items[0].path = "/abs/rtc.sav";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0);

   /* It moves back, to a file no item had; the rtc comes back new. */
   items[0].path = "/abs/cart.sav";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));

   /* Two kept ids swap files of different types. */
   items[0].path = "/abs/rtc.sav";
   items[1].path = "/abs/cart.sav";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0 && cur()->items[1].prev == 1);

   /* Kept at their own files, a format grown by "+<memory>": no
    * finding. */
   items[0].format = "gb:sram+rtc";
   items[1].format = "gb:rtc";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   for (i = 0; i < save_items_state_get_ptr()->num_issues; i++)
      assert(save_items_state_get_ptr()->issues[i].field
            != RETRO_SAVE_FIELD_FORMAT);

   /* Any other format change there is a new layout: logged. */
   items[0].format = "gb:rtc";
   items[1].format = "gb:sram";
   iface_of(&iface, items, 2);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logged_once('W', "TestCore: save item 0 \"cart\" (\"Battery "
         "RAM\"): format = \"gb:rtc\": it was \"gb:sram+rtc\" at this file, and a layout "
         "changes only by a trailing \"+<memory>\"; a copy of the file is "
         "kept. See libretro.h, SET_SAVE_INTERFACE, \"Layout changes\". "
         "Ignored."));
   for (i = 0; i < save_items_state_get_ptr()->num_issues; i++)
      if (save_items_state_get_ptr()->issues[i].field
            == RETRO_SAVE_FIELD_FORMAT)
         break;
   assert(i < save_items_state_get_ptr()->num_issues);
   assert(save_items_state_get_ptr()->issues[i].item == 0);

   /* Swapping files kept the same way: linked. */
   items[0].path   = "/abs/cart.sav";
   items[0].format = "gb:sram";
   items[1].path   = "/abs/rtc.sav";
   items[1].format = "gb:rtc";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].prev == 0 && cur()->items[1].prev == 1);

   save_items_clear();
}

static void test_header(void)
{
   struct retro_save_entry entry;
   struct retro_save_icon icon;
   header_fill_entry(&entry, &icon);
   assert(entry.num_files == 1 && icon.frames == 1);
   assert(header_sum_values() == 1084);
}


/* A fresh content load with @n items, checked: @ok whether it
 * registered, then exactly one finding, (@item, @field, @verdict), and
 * its line logged once at its level as "[SRAM] TestCore: @line". */
static void expect_finding(struct retro_save_interface *iface, bool ok,
      unsigned item, unsigned field, unsigned verdict, const char *line)
{
   char text[1024];
   struct save_items_paths p = plain_paths();
   const save_items_state_t *st = save_items_state_get_ptr();
   save_items_clear();
   logs_clear();
   assert(save_items_register(iface, &p) == ok);
   snprintf(text, sizeof(text), "TestCore: %s", line);
   assert(st->num_issues == 1);
   assert(st->issues[0].item == item);
   assert(st->issues[0].field == field);
   assert(st->issues[0].verdict == verdict);
   assert(!strcmp(st->issues[0].text, text));
   assert(logged_once(verdict == RETRO_SAVE_VERDICT_IGNORED ? 'W' : 'E',
         text));
   assert(logs_at('W') + logs_at('E') == 1);
   if (verdict == RETRO_SAVE_VERDICT_LEFT_OUT)
   {
      assert(cur()->items[item].left_out && !cur()->items[item].path);
      assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM)
            || item != 0);
   }
   save_items_drop_previous();
}

#define WHO "save item 0 \"x\" (\"Battery RAM\"): "
#define LEFT " Item left out; it is not saved."
#define LEFT_CORE " Item left out; the frontend makes no copies or backups " \
   "of it."

/* One case per rule, the nearest valid case first. */
static void test_rules(void)
{
   char line[512];
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct retro_save_segment bad[1];
   struct retro_save_segment zero_segs[2];
   struct save_items_paths p = plain_paths();

   items[0] = clean_item("x");
   iface_of(&iface, items, 1);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(logs_at('W') == 0 && logs_at('E') == 0);
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));

   /* Refused. */
   iface_of(&iface, items, 1);
   iface.interface_version = 0;
   expect_finding(&iface, false, RETRO_SAVE_ISSUE_NO_ITEM,
         RETRO_SAVE_FIELD_INTERFACE_VERSION, RETRO_SAVE_VERDICT_REFUSED,
         "save registration: interface_version = 0: it is the version the "
         "core was built for, 1 or more. See libretro.h, "
         "retro_save_interface::interface_version. Registration refused.");
   iface_of(&iface, items, 1);
   iface.num_items = SAVE_ITEMS_MAX_ITEMS + 1;
   expect_finding(&iface, false, RETRO_SAVE_ISSUE_NO_ITEM,
         RETRO_SAVE_FIELD_NUM_ITEMS, RETRO_SAVE_VERDICT_REFUSED,
         "save registration: num_items = 4097: more than 4096 items is "
         "taken as garbage. See libretro.h, retro_save_interface::"
         "num_items. Registration refused.");
   iface_of(&iface, items, 1);
   iface.item_size = SAVE_ITEMS_ITEM_MAX_SIZE + 1;
   snprintf(line, sizeof(line), "save registration: item_size = 4097: it "
         "is sizeof(struct retro_save_item) in the core's build, %lu or "
         "more and at most 4096. See libretro.h, retro_save_interface::"
         "item_size. Registration refused.",
         (unsigned long)SAVE_ITEMS_ITEM_MIN_SIZE);
   expect_finding(&iface, false, RETRO_SAVE_ISSUE_NO_ITEM,
         RETRO_SAVE_FIELD_ITEM_SIZE, RETRO_SAVE_VERDICT_REFUSED, line);
   iface_of(&iface, items, 1);
   iface.get_result = NULL;
   expect_finding(&iface, false, RETRO_SAVE_ISSUE_NO_ITEM,
         RETRO_SAVE_FIELD_GET_RESULT, RETRO_SAVE_VERDICT_REFUSED,
         "save registration: get_result = NULL: it is required with "
         "request. See libretro.h, retro_save_interface::get_result. "
         "Registration refused.");
   items[1] = clean_item("x");
   items[1].path          = "sav";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   expect_finding(&iface, false, 1, RETRO_SAVE_FIELD_ID,
         RETRO_SAVE_VERDICT_REFUSED, "save item 1 \"x\" (\"Battery RAM\"): "
         "id = \"x\": item 0 has it too, and a frontend matches items by "
         "id. See libretro.h, retro_save_item::id. Registration refused.");

   /* Left out. */
   items[0].storage = 7;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_STORAGE,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "storage = 7: not an enum "
         "retro_save_storage value. See libretro.h, retro_save_item::"
         "storage." LEFT);
   items[0] = clean_item("x");
   items[0].segments = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_SEGMENTS,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "segments = NULL: a "
         "FRONTEND_BUFFER item needs at least one segment. See libretro.h, "
         "retro_save_item::segments." LEFT);
   bad[0].data = NULL;
   bad[0].size = 16;
   items[0] = clean_item("x");
   items[0].segments     = bad;
   items[0].num_segments = 1;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_SEGMENTS,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "segments = segment 0 data "
         "NULL: a segment of 16 bytes needs its memory. See libretro.h, "
         "retro_save_item::segments." LEFT);
   zero_segs[0].data = NULL;
   zero_segs[0].size = 0;
   zero_segs[1].data = NULL;
   zero_segs[1].size = 0;
   items[0] = clean_item("x");
   items[0].segments     = zero_segs;
   items[0].num_segments = 2;
   iface_of(&iface, items, 1);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(logs_at('W') == 0 && logs_at('E') == 0);
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(save_items_frontend_owned(&cur()->items[0]));
   assert(cur()->items[0].item.num_segments == 2);
   assert(save_items_size(cur(), 0) == 0);
   items[0] = clean_item("x");
   items[0].storage  = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   items[0].segments = NULL;
   iface_of(&iface, items, 1);
   iface.blob_save = NULL;
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_BLOB_SAVE,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "blob_save = NULL: a "
         "FRONTEND_BLOB item needs blob_size, blob_save and blob_load. See "
         "libretro.h, struct retro_save_interface." LEFT);
   items[0] = clean_item("x");
   items[0].root = 6;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 6: not an enum "
         "retro_save_root value. See libretro.h, retro_save_item::root."
         LEFT);
   items[0] = clean_item("x");
   items[0].path = ".srm";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \".srm\": under "
         "ROOT_FRONTEND it is the extension without a dot (\"srm\"). See "
         "libretro.h, retro_save_item::path." LEFT);
   /* "Game.srm." would be the .srm on Windows. */
   items[0].path = "srm.";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"srm.\": under "
         "ROOT_FRONTEND it is an extension that does not end in '.', which "
         "Windows drops. See libretro.h, retro_save_item::path." LEFT);
   items[0].path = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = NULL: under "
         "ROOT_FRONTEND it is the extension. See libretro.h, "
         "retro_save_item::path." LEFT);
   items[0].path = "../x";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"../x\": under "
         "ROOT_FRONTEND it is an extension of letters, digits, '_', '-' "
         "and '.'. See libretro.h, retro_save_item::path." LEFT);
   /* Windows drops a part's last '.' or ' ', so "slot1 " would be
    * "slot1" there; the frontend's own folders may end in one. */
   items[0] = clean_item("x");
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "./slot1/../x.sav";
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   save_items_clear();
   p.savefile_dir = "/Games Inc./saves";
   p.save_root    = "/Games Inc./saves";
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(!strcmp(cur()->items[0].path, "/Games Inc./saves/x.sav"));
   p = plain_paths();
   items[0].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path = "/Games Inc./x.sav";
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   items[0].root = RETRO_SAVE_ROOT_SYSTEM_DIR;
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path = "slot1 /x.sav";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"slot1 /x.sav\": no part "
         "of it ends in '.' or ' ', which Windows drops. See libretro.h, "
         "retro_save_item::path." LEFT);
   items[0].root = RETRO_SAVE_ROOT_SYSTEM_DIR;
   items[0].path = "card.";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"card.\": no part of it "
         "ends in '.' or ' ', which Windows drops. See libretro.h, "
         "retro_save_item::path." LEFT);
   items[0].path = "dc/.../vmu.bin";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"dc/.../vmu.bin\": no "
         "part of it ends in '.' or ' ', which Windows drops. See "
         "libretro.h, retro_save_item::path." LEFT);
   items[0].root = RETRO_SAVE_ROOT_CONTENT_DIR;
   items[0].path = "Data .\\x.sav";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"Data .\\x.sav\": no "
         "part of it ends in '.' or ' ', which Windows drops. See "
         "libretro.h, retro_save_item::path." LEFT);
   items[0] = clean_item("x");
   items[0].legacy_paths = dropped_ext;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_PATHS,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "legacy_paths = \"sav.\": no "
         "part of it ends in '.' or ' ', which Windows drops. See "
         "libretro.h, retro_save_item::legacy_paths." LEFT);
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "x.sav";
   items[0].legacy_paths  = dropped_dir;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_PATHS,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "legacy_paths = \"old /x.sav\": "
         "no part of it ends in '.' or ' ', which Windows drops. See "
         "libretro.h, retro_save_item::legacy_paths." LEFT);
   items[0] = clean_item("x");
   items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = NULL: this root needs a "
         "path. See libretro.h, retro_save_item::path." LEFT);
   items[0] = clean_item("x");
   items[0].content_index = 1;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_CONTENT_INDEX,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "content_index = 1: no content "
         "is loaded at that index. See libretro.h, retro_save_item::"
         "content_index." LEFT);

   /* The game file: never a frontend-owned item's. */
   items[0] = clean_item("x");
   items[0].root = RETRO_SAVE_ROOT_CONTENT_FILE;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = ROOT_CONTENT_FILE: a "
         "frontend-owned item there would be written over the content "
         "file. See libretro.h, retro_save_item::root." LEFT);
   items[0].storage  = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   items[0].segments = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = ROOT_CONTENT_FILE: a "
         "frontend-owned item there would be written over the content "
         "file. See libretro.h, retro_save_item::root." LEFT);
   items[0] = clean_item("x");
   items[0].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path = "/roms/nes/Game.v1.2.nes";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"/roms/nes/Game.v1.2."
         "nes\": it is the content file, which a frontend never writes. "
         "See libretro.h, SET_SAVE_INTERFACE, \"In content\"." LEFT);
   /* Nearest valid: in content, described only. */
   items[0] = clean_item("x");
   items[0].storage       = RETRO_SAVE_STORAGE_IN_CONTENT;
   items[0].root          = RETRO_SAVE_ROOT_CONTENT_FILE;
   items[0].segments      = NULL;
   items[0].flags         = 0;
   items[0].base_hash     = NULL;
   items[0].write_timing  = RETRO_SAVE_WRITE_UNKNOWN;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(!strcmp(cur()->items[0].path, "/roms/nes/Game.v1.2.nes"));
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "x.srm";
   items[0].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 1: an IN_CONTENT item "
         "uses ROOT_CONTENT_FILE. See libretro.h, SET_SAVE_INTERFACE, "
         "\"In content\"." LEFT_CORE);
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 1: an IN_CONTENT item "
         "uses ROOT_CONTENT_FILE. See libretro.h, SET_SAVE_INTERFACE, "
         "\"In content\"." LEFT_CORE);
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "backups/x.srm";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 1: an IN_CONTENT item "
         "uses ROOT_CONTENT_FILE. See libretro.h, SET_SAVE_INTERFACE, "
         "\"In content\"." LEFT_CORE);
   items[0].root          = RETRO_SAVE_ROOT_FRONTEND;
   items[0].path          = "srm";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 0: an IN_CONTENT item "
         "uses ROOT_CONTENT_FILE. See libretro.h, SET_SAVE_INTERFACE, "
         "\"In content\"." LEFT_CORE);
   items[0].root          = 6;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 6: not an enum "
         "retro_save_root value. See libretro.h, retro_save_item::root."
         LEFT_CORE);
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "Game.v1.2.srm";
   items[1]               = clean_item("y");
   iface_of(&iface, items, 2);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 1);
   assert(save_items_state_get_ptr()->issues[0].item == 0);
   assert(save_items_state_get_ptr()->issues[0].field
         == RETRO_SAVE_FIELD_ROOT);
   assert(save_items_state_get_ptr()->issues[0].verdict
         == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(cur()->items[0].left_out && !cur()->items[0].path);
   assert(!cur()->items[1].left_out);
   assert(!strcmp(cur()->items[1].path, "/saves/Game.v1.2.srm"));
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].root          = RETRO_SAVE_ROOT_CONTENT_FILE;
   items[0].path          = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = ROOT_CONTENT_FILE: it is "
         "for RETRO_SAVE_STORAGE_IN_CONTENT only. See libretro.h, "
         "retro_save_item::root." LEFT_CORE);
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FOLDER;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = ROOT_CONTENT_FILE: it is "
         "for RETRO_SAVE_STORAGE_IN_CONTENT only. See libretro.h, "
         "retro_save_item::root." LEFT_CORE);

   /* Ignored. */
   items[0] = clean_item("x");
   items[0].label = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LABEL,
         RETRO_SAVE_VERDICT_IGNORED, "save item 0 \"x\": label = NULL: it "
         "is the name the user sees. See libretro.h, retro_save_item::"
         "label. Ignored.");
   items[0] = clean_item("x");
   items[0].scope = 9;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_SCOPE,
         RETRO_SAVE_VERDICT_IGNORED, WHO "scope = 9: not an enum "
         "retro_save_scope value; read as UNKNOWN. See libretro.h, "
         "retro_save_item::scope. Ignored.");
   assert(cur()->items[0].item.scope == RETRO_SAVE_SCOPE_UNKNOWN);
   /* Without FOREIGN, another game's save would be named as this
    * content's. */
   items[0] = clean_item("x");
   items[0].scope = RETRO_SAVE_SCOPE_OTHER_CONTENT;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_SCOPE,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "scope = 6: OTHER_CONTENT needs "
         "RETRO_SAVE_FEATURE_FOREIGN negotiated. See libretro.h, "
         "RETRO_SAVE_FEATURE_FOREIGN." LEFT);
   items[0] = clean_item("x");
   items[0].role = 9;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROLE,
         RETRO_SAVE_VERDICT_IGNORED, WHO "role = 9: not an enum "
         "retro_save_role value; read as UNKNOWN. See libretro.h, "
         "retro_save_item::role. Ignored.");
   assert(cur()->items[0].item.role == RETRO_SAVE_ROLE_UNKNOWN);
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(save_items_frontend_owned(&cur()->items[0]));
   items[0] = clean_item("x");
   items[0].state_relation = 9;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_STATE_RELATION,
         RETRO_SAVE_VERDICT_IGNORED, WHO "state_relation = 9: not an enum "
         "retro_save_state_relation value; read as UNKNOWN. See libretro.h, "
         "retro_save_item::state_relation. Ignored.");
   assert(cur()->items[0].item.state_relation == RETRO_SAVE_STATE_UNKNOWN);
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(save_items_frontend_owned(&cur()->items[0]));
   items[0] = clean_item("x");
   items[0].state_relation = RETRO_SAVE_STATE_LOAD_WRITES_FILE;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_STATE_RELATION,
         RETRO_SAVE_VERDICT_IGNORED, WHO "state_relation = LOAD_WRITES_FILE: "
         "only a core-written item writes its file when a state loads. "
         "See libretro.h, retro_save_item::state_relation. Ignored.");
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(save_items_frontend_owned(&cur()->items[0]));
   items[0] = clean_item("x");
   items[0].write_timing = 9;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_WRITE_TIMING,
         RETRO_SAVE_VERDICT_IGNORED, WHO "write_timing = 9: not an enum "
         "retro_save_write_timing value; read as UNKNOWN. See libretro.h, "
         "retro_save_item::write_timing. Ignored.");
   assert(cur()->items[0].item.write_timing == RETRO_SAVE_WRITE_UNKNOWN);
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(save_items_frontend_owned(&cur()->items[0]));
   items[0] = clean_item("x");
   items[0].write_timing = RETRO_SAVE_WRITE_THROUGH;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_WRITE_TIMING,
         RETRO_SAVE_VERDICT_IGNORED, WHO "write_timing = 1: a "
         "frontend-owned item's is FRONTEND. See libretro.h, "
         "retro_save_item::write_timing. Ignored.");
   items[0] = clean_item("x");
   items[0].storage      = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments     = NULL;
   items[0].flags       &= ~(uint64_t)RETRO_SAVE_FLAG_RAW_ONLY;
   items[0].write_timing = RETRO_SAVE_WRITE_FRONTEND;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_WRITE_TIMING,
         RETRO_SAVE_VERDICT_IGNORED, WHO "write_timing = FRONTEND: only a "
         "frontend-owned item's is FRONTEND. See libretro.h, "
         "retro_save_item::write_timing. Ignored.");
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(!save_items_frontend_owned(&cur()->items[0]));
   assert(cur()->items[0].item.storage == RETRO_SAVE_STORAGE_CORE_FILE);
   items[0] = clean_item("x");
   items[0].flags |= (uint64_t)1 << 40;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_FLAGS,
         RETRO_SAVE_VERDICT_IGNORED, WHO "flags = 0x0000010000000000: bits "
         "this frontend does not know are dropped. See libretro.h, "
         "retro_save_item::flags. Ignored.");
   assert(!(cur()->items[0].item.flags & ((uint64_t)1 << 40)));
   items[0] = clean_item("x");
   items[0].storage  = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   items[0].segments = NULL;
   items[0].path     = "sav";
   items[0].legacy_paths = legacy_srm;
   items[0].flags   |= RETRO_SAVE_FLAG_EXACT_SIZE;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_FLAGS,
         RETRO_SAVE_VERDICT_IGNORED, WHO "flags = EXACT_SIZE: it applies "
         "only to FRONTEND_BUFFER items. See libretro.h, "
         "RETRO_SAVE_FLAG_EXACT_SIZE. Ignored.");
   items[0] = clean_item("x");
   items[0].flags |= RETRO_SAVE_FLAG_CORE_ENCODES;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_FLAGS,
         RETRO_SAVE_VERDICT_IGNORED, WHO "flags = CORE_ENCODES: it applies "
         "only to FRONTEND_BLOB items. See libretro.h, "
         "RETRO_SAVE_FLAG_CORE_ENCODES. Ignored.");
   items[0] = clean_item("x");
   items[0].storage  = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments     = NULL;
   items[0].write_timing = RETRO_SAVE_WRITE_THROUGH;
   items[0].flags       |= RETRO_SAVE_FLAG_RAW_ONLY;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_FLAGS,
         RETRO_SAVE_VERDICT_IGNORED, WHO "flags = RAW_ONLY: it applies "
         "only to frontend-owned items. See libretro.h, "
         "RETRO_SAVE_FLAG_RAW_ONLY. Ignored.");
   items[0] = clean_item("x");
   items[0].base_hash = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_BASE_HASH,
         RETRO_SAVE_VERDICT_IGNORED, WHO "base_hash = NULL: a "
         "DIFF_OF_CONTENT item names the content it applies to. See "
         "libretro.h, retro_save_item::base_hash. Ignored.");

   /* Legacy memory: 0 is SAVE_RAM. */
   items[0] = clean_item("x");
   items[1] = clean_item("y");
   items[1].path = "sav";
   iface_of(&iface, items, 2);
   expect_finding(&iface, true, 1, RETRO_SAVE_FIELD_LEGACY_MEMORY,
         RETRO_SAVE_VERDICT_IGNORED, "save item 1 \"y\" (\"Battery RAM\"): "
         "legacy_memory = 0: item 0 \"x\" replaces it too, and one item "
         "replaces each memory; 0 is RETRO_MEMORY_SAVE_RAM. See libretro.h, "
         "retro_save_item::legacy_memory. Ignored.");
   items[0] = clean_item("x");
   items[0].storage   = RETRO_SAVE_STORAGE_NOT_PERSISTED;
   items[0].segments  = NULL;
   items[0].flags     = 0;
   items[0].base_hash = NULL;
   items[0].write_timing = RETRO_SAVE_WRITE_UNKNOWN;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_MEMORY,
         RETRO_SAVE_VERDICT_IGNORED, WHO "legacy_memory = 0: this item "
         "keeps no file, so that memory is no longer saved; 0 is "
         "RETRO_MEMORY_SAVE_RAM. See libretro.h, retro_save_item::"
         "legacy_memory. Ignored.");
   items[0] = clean_item("x");
   items[0].legacy_memory = 2;
   items[0].path          = "sav";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_MEMORY,
         RETRO_SAVE_VERDICT_IGNORED, WHO "legacy_memory = 2: not "
         "RETRO_MEMORY_SAVE_RAM, RETRO_MEMORY_RTC or a subsystem memory "
         "type. See libretro.h, retro_save_item::legacy_memory. Ignored.");

   /* At the .srm or .rtc name of a memory the core reports, an item
    * replaces that memory, unless another item does: the legacy writer
    * would write the file too. */
   items[0] = clean_item("x");
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_MEMORY,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "legacy_memory = "
         "RETRO_SAVE_NO_LEGACY_MEMORY: the file \"/saves/Game.v1.2.srm\" is "
         "where the frontend writes RETRO_MEMORY_SAVE_RAM, which the core "
         "reports and no item replaces, and a file has one writer. See "
         "libretro.h, SET_SAVE_INTERFACE, \"Ownership\"." LEFT);
   items[0].path = "rtc";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_MEMORY,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "legacy_memory = "
         "RETRO_SAVE_NO_LEGACY_MEMORY: the file \"/saves/Game.v1.2.rtc\" is "
         "where the frontend writes RETRO_MEMORY_RTC, which the core reports "
         "and no item replaces, and a file has one writer. See libretro.h, "
         "SET_SAVE_INTERFACE, \"Ownership\"." LEFT);
   /* Nearest valid: the core reports no RTC, so the frontend writes no
    * file there. */
   p.legacy_live[RETRO_MEMORY_RTC] = false;
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(!cur()->items[0].left_out && cur()->items[0].path);
   assert(logs_at('W') + logs_at('E') == 0);
   p.legacy_live[RETRO_MEMORY_RTC] = true;
   /* A blob at the raw .srm. */
   items[0] = clean_item("x");
   items[0].storage  = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   items[0].segments  = NULL;
   items[0].flags     = 0;
   items[0].base_hash = NULL;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_IGNORED, WHO "path = \"/saves/Game.v1.2.srm\": "
         "the frontend writes RETRO_MEMORY_SAVE_RAM raw there, and a core "
         "never moves an existing raw file to a blob. See libretro.h, "
         "SET_SAVE_INTERFACE, \"Cross-core compatibility\". Ignored.");
   /* An item replacing save RAM elsewhere lists the .srm. */
   items[0] = clean_item("x");
   items[0].path = "sav";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_LEGACY_PATHS,
         RETRO_SAVE_VERDICT_IGNORED, WHO "legacy_paths = NULL: "
         "\"/saves/Game.v1.2.srm\", where the frontend saved this memory "
         "before, is not among them, so a save there is not loaded; 0 is "
         "RETRO_MEMORY_SAVE_RAM. See libretro.h, SET_SAVE_INTERFACE, "
         "\"Cross-core compatibility\". Ignored.");
   /* Nearest valid: it does. */
   items[0].legacy_paths = legacy_srm;
   iface_of(&iface, items, 1);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(logs_at('W') + logs_at('E') == 0);

   /* A zero-filled item retires nothing: it is left out. */
   memset(&items[0], 0, sizeof(items[0]));
   items[0].id    = "x";
   items[0].label = "Battery RAM";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = NULL: under "
         "ROOT_FRONTEND it is the extension. See libretro.h, "
         "retro_save_item::path." LEFT_CORE);
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));

   /* No save directory: logged, not the core's finding. */
   items[0] = clean_item("x");
   items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path = "x.sav";
   iface_of(&iface, items, 1);
   p.savefile_dir = NULL;
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 1);
   assert(save_items_state_get_ptr()->issues[0].field
         == RETRO_SAVE_FIELD_LEGACY_MEMORY);
   assert(logged_once('W', "TestCore: save item 0 \"x\" has no file: its "
         "directory or content is not known. It is not saved."));
   assert(!cur()->items[0].left_out && !save_items_take_left_out());
   save_items_clear();
}

/* Every finding of a set, in item order; each line once per content
 * load; at most 32 lines a call; the list stays until the next call. */
static void test_findings(void)
{
   unsigned i, n;
   struct retro_save_interface iface;
   struct retro_save_item items[40];
   struct retro_save_frontend_interface fi;
   const struct retro_save_issue *list = NULL;
   struct save_items_paths p = plain_paths();
   static char ids[40][8];

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.get_issues);
   save_items_clear();
   items[0] = clean_item("x");
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(fi.get_issues(&list) == 0);

   items[0].storage = 7;
   items[1] = clean_item("y");
   items[1].path  = ".sav";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[2] = clean_item("z");
   items[2].path  = "zz";
   items[2].label = NULL;
   items[2].scope = 9;
   items[2].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 3);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert((n = fi.get_issues(&list)) == 4);
   assert(list[0].item == 0 && list[0].field == RETRO_SAVE_FIELD_STORAGE
         && list[0].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(list[1].item == 1 && list[1].field == RETRO_SAVE_FIELD_PATH
         && list[1].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(list[2].item == 2 && list[2].field == RETRO_SAVE_FIELD_LABEL
         && list[2].verdict == RETRO_SAVE_VERDICT_IGNORED);
   assert(list[3].item == 2 && list[3].field == RETRO_SAVE_FIELD_SCOPE
         && list[3].verdict == RETRO_SAVE_VERDICT_IGNORED);
   for (i = 0; i < n; i++)
      assert(logged_once(list[i].verdict == RETRO_SAVE_VERDICT_IGNORED
            ? 'W' : 'E', list[i].text));
   assert(logs_at('E') == 2 && logs_at('W') == 2);
   /* Told once per content load, by label, else id. */
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!save_items_take_left_out());

   /* Again: nothing new logged, the same list. */
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(fi.get_issues(&list) == 4);
   assert(logs_at('E') == 0 && logs_at('W') == 0);
   assert(!save_items_take_left_out());
   save_items_drop_previous();

   /* A secondary instance lists none. */
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.get_issues(&list) == 0 && !list);

   /* A bad item_size stops at one line. */
   save_items_clear();
   iface_of(&iface, items, 3);
   iface.item_size = 1;
   logs_clear();
   assert(!save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 1);
   assert(logs_at('E') == 1);

   /* 40 findings: 32 lines, then the count. */
   save_items_clear();
   for (i = 0; i < 40; i++)
   {
      snprintf(ids[i], sizeof(ids[i]), "i%u", i);
      items[i] = clean_item(ids[i]);
      items[i].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
      items[i].scope         = 9;
      items[i].path          = ids[i];
   }
   iface_of(&iface, items, 40);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 40);
   assert(logs_at('W') == 33 && logs_at('E') == 0);
   assert(logged_once('W', "TestCore: and 8 more save item findings."));
   save_items_clear();
   assert(save_items_state_get_ptr()->num_issues == 0);
}

/* A SET before GET_SAVE_FRONTEND_INTERFACE, or off the core's thread,
 * is logged once per content load. */
static void test_caller(void)
{
   struct retro_save_frontend_interface fi;
   save_items_clear();
   logs_clear();
   save_items_check_caller("TestCore", false);
   save_items_check_caller("TestCore", false);
   assert(logged_once('W', "TestCore: SET_SAVE_INTERFACE came before "
         "GET_SAVE_FRONTEND_INTERFACE, which a core calls first to learn "
         "what this frontend takes. See libretro.h, "
         "GET_SAVE_FRONTEND_INTERFACE."));
   save_items_check_caller("TestCore", true);
   save_items_check_caller("TestCore", true);
   assert(logged_once('W', "TestCore: SET_SAVE_INTERFACE came from a "
         "thread other than the core's. See libretro.h, SET_SAVE_INTERFACE, "
         "\"Threads\"."));
   assert(num_logs == 2);

   /* Nearest valid: GET first, on the core's thread. */
   save_items_clear();
   logs_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   save_items_check_caller("TestCore", false);
   assert(num_logs == 0);
   save_items_clear();
}

/* What registered is logged for new and changed items only. */
static void test_summary(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   items[0] = clean_item("x");
   items[1] = clean_item("y");
   items[1].path          = "rtc";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 2);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 2);
   assert(logged_once('L', "TestCore: save item 0 \"x\" (\"Battery RAM\"): "
         "buffer, 192 bytes in 2 segments, file \"/saves/Game.v1.2.srm\", "
         "replaces SAVE_RAM."));
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 0);
   items[1].path = "rtc2";
   iface_of(&iface, items, 2);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 1);
   assert(logged_once('L', "TestCore: save item 1 \"y\" (\"Battery RAM\"): "
         "buffer, 192 bytes in 2 segments, file "
         "\"/saves/Game.v1.2.rtc2\", replaces RTC."));
   items[1].num_segments = 1;
   iface_of(&iface, items, 2);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 1);
   assert(logged_once('L', "TestCore: save item 1 \"y\" (\"Battery RAM\"): "
         "buffer, 64 bytes in 1 segment, file "
         "\"/saves/Game.v1.2.rtc2\", replaces RTC."));

   /* Only an item that writes while unloading is read after it, said
    * once even when nothing else changed. */
   items[0].flags |= RETRO_SAVE_FLAG_UNLOAD_WRITES;
   iface_of(&iface, items, 2);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 1);
   assert(logged_once('L', "TestCore: items flagged UNLOAD_WRITES are read "
         "after retro_unload_game returns, so a core keeps them until "
         "retro_deinit. See libretro.h, SET_SAVE_INTERFACE, \"Ordering at "
         "unload\"."));
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('L') == 0);

   /* A core-written item's flag asks nothing of the frontend: no line,
    * and nothing ignored. */
   items[0]               = clean_item("c");
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments      = NULL;
   items[0].num_segments  = 0;
   items[0].flags         = RETRO_SAVE_FLAG_DIFF_OF_CONTENT
                          | RETRO_SAVE_FLAG_UNLOAD_WRITES;
   items[0].write_timing  = RETRO_SAVE_WRITE_UNKNOWN;
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "c.bin";
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(logs_at('L') == 1 && logs_at('W') + logs_at('E') == 0);
   assert(logged_once('L', "TestCore: save item 0 \"c\" (\"Battery RAM\"): "
         "core file, file \"/saves/c.bin\"."));
   save_items_clear();
}

/* The save directory's backups and records folders hold the frontend's
 * copies and records: an item there is left out. */
static void test_reserved_folders(void)
{
   static const char *const reserved[] = { "backups/x.sav",
      "Records/x.sav", "./backups/x.sav", "backups", "records//sub/x.sav",
      "system/x.sav", "Cloud-Sync/x.sav", "/saves/backups/x.sav",
      "/saves/./Records/y.sav", "/saves//system/z.sav" };
   static const char *const folder[]   = { "backups", "records",
      "backups", "backups", "records", "system", "cloud-sync", "backups",
      "records", "system" };
   static const char *const kept[]     = { "backupsx/x.sav",
      "cards/backups/x.sav", "records.sav", "/saves/backupsx/z.sav",
      "/other/backups/x.sav", "/saves/x.sav" };
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();
   unsigned k;

   for (k = 0; k < ARRAY_SIZE(reserved); k++)
   {
      char line[512];
      items[0] = clean_item("x");
      items[0].root          = reserved[k][0] == '/'
         ? RETRO_SAVE_ROOT_ABSOLUTE : RETRO_SAVE_ROOT_SAVE_DIR;
      items[0].path          = reserved[k];
      items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
      iface_of(&iface, items, 1);
      snprintf(line, sizeof(line), WHO "path = \"%s\": the save "
            "directory's \"%s\" folder is kept for the frontend's own "
            "files. See libretro.h, SET_SAVE_INTERFACE, \"Frontend-owned "
            "files\"." LEFT, reserved[k], folder[k]);
      expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT, line);
   }

   /* Only the save directory's own folders: elsewhere the names are
    * free, and so are other names there. */
   for (k = 0; k < ARRAY_SIZE(kept); k++)
   {
      items[0] = clean_item("x");
      items[0].root          = kept[k][0] == '/'
         ? RETRO_SAVE_ROOT_ABSOLUTE : RETRO_SAVE_ROOT_SAVE_DIR;
      items[0].path          = kept[k];
      items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
      iface_of(&iface, items, 1);
      save_items_clear();
      assert(save_items_register(&iface, &p));
      assert(save_items_state_get_ptr()->num_issues == 0);
      assert(!cur()->items[0].left_out);
   }
   items[0] = clean_item("x");
   items[0].root          = RETRO_SAVE_ROOT_SYSTEM_DIR;
   items[0].path          = "backups/x.sav";
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 0);
   assert(!cur()->items[0].left_out);
   save_items_clear();
}

/* A folder item that holds the save directory leaves out the folders
 * the frontend keeps there, as cloud sync's walk does. */
static void test_reserved_walk(void)
{
   static const char *const walk_all[] = { "*", NULL };
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   save_items_clear();
   items[0] = clean_item("all");
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[0].segments      = NULL;
   items[0].num_segments  = 0;
   items[0].flags         = 0;
   items[0].base_hash     = NULL;
   items[0].root          = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path          = "/saves";
   items[0].include       = walk_all;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].left_out);
   assert(save_items_path_is_live("/saves/Game.v1.2.srm"));
   assert(save_items_path_is_live("/saves/cards/a.sav"));
   assert(save_items_path_is_live("/saves/backupsx/a.sav"));
   assert(!save_items_path_is_live("/saves/backups/Game.v1.2.srm"));
   assert(!save_items_path_is_live("/saves/Records/x.json"));
   assert(!save_items_path_is_live("/saves/system/a.sav"));
   assert(!save_items_path_is_live("/saves/cloud-sync/a.sav"));
   /* Nor does a memory's file there stay with it. */
   assert(save_items_check_memory(0x101, "/saves/backups/a.sav")
         == SAVE_ITEMS_NONE);
   assert(save_items_check_memory(0x101, "/saves/a.sav") == 0);
   save_items_clear();
}

/* A legacy memory that first reports a size after the set: an item at
 * the file the frontend resolved for it keeps that file, and the memory
 * is retired, so the frontend's own saving never writes it too. */
static void test_memory_late(void)
{
   static const char *const sav[] = { "*.sav", NULL };
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   /* The core does not report save RAM at the call. */
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;

   /* No set: nothing keeps any file. */
   save_items_clear();
   assert(save_items_check_memory(RETRO_MEMORY_SAVE_RAM,
         "/saves/Game.v1.2.srm") == SAVE_ITEMS_NONE);

   /* A frontend-owned item at the .srm name, naming no memory. */
   items[0] = clean_item("x");
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1] = clean_item("y");
   items[1].path          = "eep";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(save_items_check_memory(RETRO_MEMORY_RTC,
         "/saves/Game.v1.2.rtc") == SAVE_ITEMS_NONE);
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));
   assert(save_items_check_memory(RETRO_MEMORY_SAVE_RAM, "")
         == SAVE_ITEMS_NONE);
   assert(save_items_check_memory(RETRO_MEMORY_SAVE_RAM,
         "/saves/./Game.v1.2.srm") == 0);
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(cur()->items[0].path && !cur()->items[0].left_out);
   /* Retired already: nothing more to do. */
   assert(save_items_check_memory(RETRO_MEMORY_SAVE_RAM,
         "/saves/Game.v1.2.srm") == SAVE_ITEMS_NONE);

   /* A subsystem memory, by the name its session resolved, inside a
    * core folder whose patterns take it. */
   save_items_clear();
   items[0] = clean_item("cards");
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[0].segments      = NULL;
   items[0].num_segments  = 0;
   items[0].flags         = 0;
   items[0].base_hash     = NULL;
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "cards";
   items[0].include       = sav;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(save_items_check_memory(0x101, "/saves/cards/Side B.mcd")
         == SAVE_ITEMS_NONE);
   assert(save_items_check_memory(0x101, "/saves/Side B.sav")
         == SAVE_ITEMS_NONE);
   assert(!save_items_legacy_retired(0x101));
   assert(save_items_check_memory(0x101, "/saves/cards/Side B.sav") == 0);
   assert(save_items_legacy_retired(0x101));

   /* A left-out item keeps nothing. */
   items[0].root = 6;
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_check_memory(0x102, "/saves/cards/Side A.sav")
         == SAVE_ITEMS_NONE);
   save_items_clear();
}

/* A kept item that turns bad is closed as one that left; what it
 * retired stays retired, and the rest keep their records. */
static void test_left_out_reregister(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   items[0] = clean_item("x");
   items[1] = clean_item("y");
   items[1].path          = "rtc";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   items[0].root = 6;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(!save_items_take_refusal());
   assert(cur()->items[0].left_out && cur()->items[0].prev == SAVE_ITEMS_NONE);
   assert(prev()->items[0].next == SAVE_ITEMS_NONE);
   assert(cur()->items[1].prev == 1 && prev()->items[1].next == 1);
   save_items_drop_previous();
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(save_items_legacy_retired(RETRO_MEMORY_RTC));
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!save_items_take_left_out());

   /* A new content load tells it again. */
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_take_left_out());
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   save_items_clear();
}

/* Past the room for told ids and logged lines, nothing is told or
 * logged again, and the told items run out. */
static void test_left_out_many(void)
{
   unsigned i, n = 0;
   struct retro_save_interface iface;
   static struct retro_save_item items[300];
   static char ids[300][8];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   for (i = 0; i < 300; i++)
   {
      snprintf(ids[i], sizeof(ids[i]), "i%u", i);
      items[i] = clean_item(ids[i]);
      items[i].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
      items[i].path          = ".sav";
   }
   iface_of(&iface, items, 300);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(save_items_state_get_ptr()->num_issues == 300);
   assert(logs_at('E') == 33);
   while (n < 1000 && save_items_take_left_out())
      n++;
   assert(n > 0 && n <= 300);
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(logs_at('W') + logs_at('E') == 0);
   assert(!save_items_take_left_out());
   save_items_clear();
}

/* Findings the review of the tiers turned up: who is told, the order
 * of the list, and what is left out or kept. */
static void test_left_out_cases(void)
{
   const struct retro_save_issue *list;
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   static const char *const earlier[] = { "sav2", NULL };
   static const char *const dotted[]  = { "./b.sav", NULL };
   static const char *const cards[]   = { "*.mcd", NULL };

   /* A core-written item the core goes on writing: no notice. */
   items[0] = clean_item("x");
   items[0].storage       = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[0].segments      = NULL;
   items[0].flags         = 0;
   items[0].base_hash     = NULL;
   items[0].write_timing  = RETRO_SAVE_WRITE_UNKNOWN;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[0].root          = 6;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_ROOT,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "root = 6: not an enum "
         "retro_save_root value. See libretro.h, retro_save_item::root."
         LEFT_CORE);
   assert(!save_items_take_left_out());

   /* A folder may be the save directory itself, naming its files. */
   items[0].root    = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path    = "";
   items[0].include = cards;
   iface_of(&iface, items, 1);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(st->num_issues == 0);
   assert(cur()->items[0].path
         && !strcmp(cur()->items[0].path, "/saves"));

   /* A file inside a folder its patterns leave out. */
   items[0].path    = "cards";
   items[1] = clean_item("y");
   items[1].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path          = "cards/y.sav";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, &p));
   assert(st->num_issues == 0 && !cur()->items[1].left_out);
   assert(logs_at('W') + logs_at('E') == 0);

   /* The list is in item order, though item 0's finding is made after
    * the paths resolve. */
   items[0] = clean_item("x");
   items[0].legacy_paths = earlier;
   items[1] = clean_item("y");
   items[1].path          = "sav2";
   items[1].label         = NULL;
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   list = st->issues;
   assert(st->num_issues == 2);
   assert(list[0].item == 0 && list[0].field == RETRO_SAVE_FIELD_LEGACY_PATHS);
   assert(list[1].item == 1 && list[1].field == RETRO_SAVE_FIELD_LABEL);

   /* An earlier name has one spelling too. */
   items[0] = clean_item("a");
   items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path          = "a.sav";
   items[0].legacy_paths  = dotted;
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1] = clean_item("b");
   items[1].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path          = "b.sav";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(st->num_issues == 1 && cur()->items[0].left_out);

   /* A NULL id is never printed. */
   items[0] = clean_item("x");
   items[0].id = NULL;
   items[1] = clean_item("y");
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   iface_of(&iface, items, 2);
   save_items_clear();
   assert(!save_items_register(&iface, &p));
   assert(st->num_issues == 2 && st->issues[1].item == 1);
   assert(strstr(st->issues[1].text, "the file of item 0 \"\", "));
   save_items_clear();
}

/* A CORE_FOLDER item at @path under @root. */
static struct retro_save_item folder_item(const char *id, unsigned root,
      const char *path)
{
   struct retro_save_item it = clean_item(id);
   it.storage       = RETRO_SAVE_STORAGE_CORE_FOLDER;
   it.segments      = NULL;
   it.flags         = 0;
   it.base_hash     = NULL;
   it.write_timing  = RETRO_SAVE_WRITE_UNKNOWN;
   it.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   it.root          = root;
   it.path          = path;
   return it;
}

/* A fresh content load of @n items with @p: registered, with
 * @findings findings and @lines warnings or errors logged. */
static void register_counted(const struct retro_save_item *items,
      unsigned n, const struct save_items_paths *p, unsigned findings,
      unsigned lines)
{
   struct retro_save_interface iface;
   iface_of(&iface, items, n);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, p));
   assert(save_items_state_get_ptr()->num_issues == findings);
   assert(logs_at('W') + logs_at('E') == lines);
}

#define WHO_Y "save item 1 \"y\" (\"Battery RAM\"): "
#define OWNERSHIP "See libretro.h, SET_SAVE_INTERFACE, \"Ownership\"."

/* A frontend-owned file inside a folder: kept only when the folder's
 * patterns leave it out. */
static void test_folder_patterns(void)
{
   static const char *const sav[]    = { "*.SAV", NULL };
   static const char *const temps[]  = { "*.SAV*", NULL };
   static const char *const sub[]    = { "sub/*.sav", NULL };
   static const char *const mcd[]    = { "*.mcd", NULL };
   static const char *const none[]   = { NULL };
   static const char *const listed[] = { "[xy].sa?", NULL };
   static const char *const tmp[]    = { "*.TMP", NULL };
   static const char *const autos[]  = { "*.auto.tmp", NULL };
   static const char *const escape[] = { "[\\]x]y.sav", NULL };
   static const char *const star[]   = { "\\*.sav", NULL };
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "cards");
   items[1] = clean_item("y");
   items[1].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path          = "cards/y.sav";
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;

   /* Matched, case aside: left out, told once. */
   items[0].include = sav;
   register_counted(items, 2, &p, 1, 1);
   assert(st->issues[0].item == 1);
   assert(st->issues[0].field == RETRO_SAVE_FIELD_PATH);
   assert(st->issues[0].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(!strcmp(st->issues[0].text, "TestCore: " WHO_Y
         "path = \"/saves/cards/y.sav\": inside the folder and patterns "
         "of item 0 \"x\", and a file has one writer. " OWNERSHIP LEFT));
   assert(logged_once('E', st->issues[0].text));
   assert(cur()->items[1].left_out && !cur()->items[1].path);
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!save_items_take_left_out());

   /* One of the listed characters, then any one. */
   items[0].include = listed;
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);

   /* A subfolder, '\\' read as '/'. */
   items[0].include = sub;
   items[1].path    = "cards\\sub\\y.sav";
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);
   items[1].path    = "cards/y.sav";
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[1].left_out);

   /* Not included, or excluded with its write temps: accepted, nothing
    * said. */
   items[0].include = mcd;
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[1].left_out && cur()->items[1].path);
   assert(!save_items_take_left_out());
   items[0].include = NULL;
   items[0].exclude = temps;
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[1].left_out && cur()->items[1].path);

   /* NULL or an empty include is everything. */
   items[0].exclude = NULL;
   register_counted(items, 2, &p, 1, 1);
   assert(!strcmp(st->issues[0].text, "TestCore: " WHO_Y
         "path = \"/saves/cards/y.sav\": inside the folder of item 0 "
         "\"x\", and a file has one writer. " OWNERSHIP LEFT));
   assert(cur()->items[1].left_out);
   items[0].include = none;
   items[0].exclude = mcd;
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);

   /* Its write temps are its files too. */
   items[0].include = tmp;
   items[0].exclude = NULL;
   register_counted(items, 2, &p, 1, 1);
   assert(st->issues[0].item == 1);
   assert(st->issues[0].field == RETRO_SAVE_FIELD_PATH);
   assert(st->issues[0].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(!strcmp(st->issues[0].text, "TestCore: " WHO_Y
         "path = \"/saves/cards/y.sav\": the frontend writes it through "
         "\"/saves/cards/y.sav.tmp\", inside the folder and patterns of "
         "item 0 \"x\", and a file has one writer. " OWNERSHIP LEFT));
   assert(logged_once('E', st->issues[0].text));
   assert(cur()->items[1].left_out && !cur()->items[1].path);
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!save_items_take_left_out());
   items[0].include = autos;
   register_counted(items, 2, &p, 1, 1);
   assert(strstr(st->issues[0].text,
         "through \"/saves/cards/y.sav.auto.tmp\""));
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));

   /* A backslash makes the next character literal, in a list too. */
   items[0].include = escape;
   items[1].path    = "cards/xy.sav";
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);
   items[1].path    = "cards/]y.sav";
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);
   items[0].include = star;
   items[1].path    = "cards/xy.sav";
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[1].left_out);
   save_items_clear();
}

/* Patterns of many '*' that fail late: the answer comes in time
 * proportional to pattern length times name length. */
static void test_folder_match_cost(void)
{
   static char path[1600];
   static char miss[128];
   static char hit[128];
   const char *miss_list[2];
   const char *hit_list[2];
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   time_t start                 = time(NULL);
   size_t n                     = strlcpy(path, "cards/", sizeof(path));
   unsigned k;

   memset(path + n, 'a', 1500);
   strlcpy(path + n + 1500, ".sav", sizeof(path) - n - 1500);
   miss[0] = hit[0] = '\0';
   for (k = 0; k < 40; k++)
   {
      strlcat(miss, "*a", sizeof(miss));
      strlcat(hit, "*a", sizeof(hit));
   }
   strlcat(miss, "*b", sizeof(miss));
   strlcat(hit, "*.sav", sizeof(hit));
   miss_list[0] = miss;
   hit_list[0]  = hit;
   miss_list[1] = hit_list[1] = NULL;

   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "cards");
   items[1] = clean_item("y");
   items[1].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path          = path;
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[0].include       = miss_list;
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[1].left_out && cur()->items[1].path);
   items[0].include       = hit_list;
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[1].left_out);
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   /* Seconds, so a loaded machine passes too. */
   assert(difftime(time(NULL), start) < 20);
   save_items_clear();
}

/* A folder at the root directory itself names its own files. */
static void test_folder_root(void)
{
   static const char *const sav[]  = { "*.sav", NULL };
   static const char *const all[]  = { "*.mcd", "**", NULL };
   static const char *const none[] = { NULL };
   const save_items_state_t *st = save_items_state_get_ptr();
   const struct retro_save_issue *list;
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   /* No include: left out, and no notice, as the core writes it. */
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "");
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_INCLUDE,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "include = NULL: a folder at the "
         "root directory itself names its own files, as that directory "
         "also holds files the core does not write. See libretro.h, "
         "retro_save_item::include." LEFT_CORE);
   assert(!save_items_take_left_out());
   save_items_clear();
   assert(save_items_register(&iface, &p));
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi.get_issues(&list) == 1 && list == st->issues);
   assert(list[0].item == 0 && list[0].field == RETRO_SAVE_FIELD_INCLUDE
         && list[0].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(fi.get_path(0, NULL, 0) == 0);

   /* An empty list, under the other roots, and "." for "". */
   items[0].include = none;
   items[0].root    = RETRO_SAVE_ROOT_CONTENT_DIR;
   items[0].path    = ".";
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_INCLUDE,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "include = { NULL }: a folder at "
         "the root directory itself names its own files, as that directory "
         "also holds files the core does not write. See libretro.h, "
         "retro_save_item::include." LEFT_CORE);
   items[0].root    = RETRO_SAVE_ROOT_SYSTEM_DIR;
   items[0].path    = "./";
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);

   /* Its own files: accepted. */
   items[0].include = sav;
   items[0].root    = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path    = "";
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out
         && !strcmp(cur()->items[0].path, "/saves"));

   /* Every file: accepted, and warned. */
   items[0].include = all;
   items[0].root    = RETRO_SAVE_ROOT_SYSTEM_DIR;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_INCLUDE,
         RETRO_SAVE_VERDICT_IGNORED, WHO "include = \"**\": it selects every "
         "file of the root directory itself, which also holds files the "
         "core does not write. See libretro.h, retro_save_item::include. "
         "Ignored.");
   register_counted(items, 1, &p, 1, 1);
   assert(!cur()->items[0].left_out
         && !strcmp(cur()->items[0].path, "/bios"));
   save_items_clear();
}

/* A folder that holds one of the frontend's savestates. */
static void test_folder_states(void)
{
   static const char *const slot[]  = { "*.state12", NULL };
   static const char *const autos[] = { "*.auto", NULL };
   static const char *const thumb[] = { "*.png", NULL };
   static const char *const state[] = { "*.state*", "*.replay*", NULL };
   static const char *const temp[]  = { "*.TMP", NULL };
   static const char *const slot_temp[] = { "*.state7.tmp", NULL };
   static const char *const auto_temp[] = { "*.auto.tmp", NULL };
   static const char *const entry[]     = { "*.entry", NULL };
   static const char *const replay[]    = { "*.replay", NULL };
   static const char *const replay9[]   = { "*.replay9", NULL };
   static const char *const disk[]      = { "*.ldci", NULL };
   static const char *const disk_temp[] = { "*.LDCI.tmp", NULL };
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   items[0] = folder_item("x", RETRO_SAVE_ROOT_ABSOLUTE, "/states");
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"/states\": the folder "
         "holds \"/states/Game.v1.2.state\", which the frontend writes "
         "for savestates, and a file has one writer; exclude it. " OWNERSHIP
         LEFT_CORE);
   assert(!save_items_take_left_out());

   items[0].include = slot;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.state12\""));
   items[0].include = autos;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.state.auto\""));
   items[0].include = thumb;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.state.png\""));

   /* The write temps of each. */
   items[0].include = temp;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.state.tmp\""));
   items[0].include = slot_temp;
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.state7.tmp\""));
   items[0].include = auto_temp;
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text,
         "\"/states/Game.v1.2.state.auto.tmp\""));

   /* Entry states and replays, beside the savestates. */
   items[0].include = entry;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"/states\": the folder "
         "holds \"/states/Game.v1.2.state0.entry\", which the frontend "
         "loads as an entry state, and a file has one writer; exclude it. "
         OWNERSHIP LEFT_CORE);
   items[0].include = replay;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"/states\": the folder "
         "holds \"/states/Game.v1.2.replay\", which the frontend writes "
         "for replays, and a file has one writer; exclude it. " OWNERSHIP
         LEFT_CORE);
   items[0].include = replay9;
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.replay9\""));

   /* The disk index and its temp, in the save directory. */
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[0].include = disk;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"\": the folder holds "
         "\"/saves/Game.v1.2.ldci\", which the frontend writes for the "
         "disk index, and a file has one writer; exclude it. " OWNERSHIP
         LEFT_CORE);
   assert(!save_items_take_left_out());
   items[0].include = disk_temp;
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "\"/saves/Game.v1.2.ldci.tmp\""));
   p.disk_index     = NULL;
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);

   /* Excluded, elsewhere, or no name. */
   items[0] = folder_item("x", RETRO_SAVE_ROOT_ABSOLUTE, "/states");
   items[0].exclude = state;
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);
   items[0].exclude = NULL;
   items[0].path    = "/states/other";
   register_counted(items, 1, &p, 0, 0);
   items[0].path    = "/states";
   p.savestate      = NULL;
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "\"/states/Game.v1.2.replay\""));
   p.replay         = NULL;
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);
   save_items_clear();
}

/* A folder that holds the frontend's live .srm or .rtc. */
static void test_folder_legacy_files(void)
{
   static const char *const srm[]     = { "*.srm", NULL };
   static const char *const rtc[]     = { "*.RTC", NULL };
   static const char *const old_srm[] = { "Game.v1.2.srm", NULL };
   static const char *const srm_tmp[] = { "*.srm.TMP", NULL };
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[0].include = srm;
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"\": the folder holds "
         "\"/saves/Game.v1.2.srm\", where the frontend writes "
         "RETRO_MEMORY_SAVE_RAM, which the core reports and no item "
         "replaces, and a file has one writer; exclude it, or name that "
         "memory in legacy_memory. " OWNERSHIP LEFT_CORE);
   assert(!save_items_take_left_out());

   items[0].include = rtc;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/saves/Game.v1.2.rtc\", where the "
         "frontend writes RETRO_MEMORY_RTC"));
   items[0].include = srm_tmp;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "holds \"/saves/Game.v1.2.srm.tmp\", "
         "where the frontend writes RETRO_MEMORY_SAVE_RAM"));

   /* Retired by an item: the frontend writes no .srm. */
   items[0].include = srm;
   items[1] = clean_item("y");
   items[1].root         = RETRO_SAVE_ROOT_SAVE_DIR;
   items[1].path         = "game.sav";
   items[1].legacy_paths = old_srm;
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[0].left_out && !cur()->items[1].left_out);
   assert(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));

   /* The core reports no save RAM. */
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);
   save_items_clear();
}

/* Save RAM or RTC the core reports only after the call: checked again,
 * once, with the finding the call would have made. */
static void test_legacy_reported_late(void)
{
   static const char *const srm[] = { "*.srm", NULL };
   static const char *const rtc[] = { "*.RTC", NULL };
   static const char *const rtc_tmp[] = { "*.rtc.tmp", NULL };
   static const bool ram[2]       = { true, false };
   static const bool clock[2]     = { false, true };
   static const bool none[2]      = { false, false };
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_frontend_interface fi;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   char text[1024];

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   memset(&fi, 0, sizeof(fi));
   fi.interface_version = 1;
   assert(save_items_get_frontend_interface(&fi,
            RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   /* At the .srm, after a finding of item 1's: listed after it. */
   items[0] = clean_item("x");
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1] = clean_item("y");
   items[1].path          = "y.sav";
   items[1].legacy_memory = 2;
   register_counted(items, 2, &p, 1, 1);
   assert(cur()->items[0].path && fi.get_path(0, NULL, 0));
   logs_clear();
   assert(save_items_check_reported(0, ram));
   snprintf(text, sizeof(text), "TestCore: " WHO "legacy_memory = "
         "RETRO_SAVE_NO_LEGACY_MEMORY: the file \"/saves/Game.v1.2.srm\" is "
         "where the frontend writes RETRO_MEMORY_SAVE_RAM, which the core "
         "reports and no item replaces, and a file has one writer. See "
         "libretro.h, SET_SAVE_INTERFACE, \"Ownership\"." LEFT);
   assert(st->num_issues == 2 && st->issues[1].item == 0);
   assert(st->issues[1].field == RETRO_SAVE_FIELD_LEGACY_MEMORY);
   assert(st->issues[1].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(!strcmp(st->issues[1].text, text) && st->issues[0].item == 1);
   assert(logged_once('E', text) && logs_at('W') + logs_at('E') == 1);
   assert(cur()->items[0].left_out && !fi.get_path(0, NULL, 0));
   assert(cur()->items[0].item.legacy_memory
         == RETRO_SAVE_NO_LEGACY_MEMORY);
   assert(!strcmp(save_items_take_left_out(), "Battery RAM"));
   assert(!save_items_take_left_out());
   /* Once. */
   assert(!save_items_check_reported(0, ram));
   assert(st->num_issues == 2 && logs_at('W') + logs_at('E') == 1);

   /* Not reported at the fill either: kept, and not checked again. */
   register_counted(items, 1, &p, 0, 0);
   assert(!save_items_check_reported(0, none));
   assert(!save_items_check_reported(0, ram));
   assert(st->num_issues == 0 && logs_at('W') + logs_at('E') == 0);
   assert(!cur()->items[0].left_out && fi.get_path(0, NULL, 0));

   /* A folder holding the .rtc: left out, with no notice. */
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[0].include = rtc;
   register_counted(items, 1, &p, 0, 0);
   assert(!save_items_check_reported(0, ram));
   register_counted(items, 1, &p, 0, 0);
   assert(save_items_check_reported(0, clock));
   snprintf(text, sizeof(text), "TestCore: " WHO "path = \"\": the folder "
         "holds \"/saves/Game.v1.2.rtc\", where the frontend writes "
         "RETRO_MEMORY_RTC, which the core reports and no item replaces, "
         "and a file has one writer; exclude it, or name that memory in "
         "legacy_memory. " OWNERSHIP LEFT_CORE);
   assert(st->num_issues == 1 && st->issues[0].field == RETRO_SAVE_FIELD_PATH);
   assert(!strcmp(st->issues[0].text, text));
   assert(logged_once('E', text) && logs_at('W') + logs_at('E') == 1);
   assert(!fi.get_path(0, NULL, 0) && !save_items_take_left_out());

   /* Only its write temp: named. */
   items[0].include = rtc_tmp;
   register_counted(items, 1, &p, 0, 0);
   assert(save_items_check_reported(0, clock));
   assert(st->num_issues == 1 && strstr(st->issues[0].text,
         "holds \"/saves/Game.v1.2.rtc.tmp\", where the frontend writes "
         "RETRO_MEMORY_RTC"));

   /* Retired by another item at the call: never checked. */
   items[0].include       = srm;
   items[1]               = clean_item("y");
   items[1].path          = "game.sav";
   items[1].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   items[1].legacy_paths  = legacy_srm;
   register_counted(items, 2, &p, 0, 0);
   assert(!cur()->items[0].legacy_unreported);
   assert(!save_items_check_reported(0, ram));
   assert(st->num_issues == 0 && logs_at('W') + logs_at('E') == 0);
   save_items_clear();
}

/* The first fill's findings take room kept at the call: the list
 * does not move, and only the count grows. */
static void test_issues_late_room(void)
{
   static const char *const rtc[] = { "*.rtc", NULL };
   static const bool ram[2]       = { true, false };
   static const bool both[2]      = { true, true };
   struct retro_save_frontend_interface fi;
   const struct retro_save_issue *before = NULL;
   const struct retro_save_issue *after  = NULL;
   struct retro_save_issue was;
   struct retro_save_item items[3];
   struct save_items_paths p = plain_paths();
   char text[1024];

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   memset(&fi, 0, sizeof(fi));
   fi.interface_version = 1;
   assert(save_items_get_frontend_interface(&fi,
            RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   items[0] = clean_item("x");
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1] = clean_item("y");
   items[1].path          = "y.sav";
   items[1].legacy_memory = 2;
   items[2] = folder_item("z", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[2].include       = rtc;
   register_counted(items, 3, &p, 1, 1);
   assert(fi.get_issues(&before) == 1 && before);
   was = before[0];
   strlcpy(text, before[0].text, sizeof(text));

   assert(save_items_check_reported(0, ram));
   assert(before[0].item == was.item && before[0].field == was.field);
   assert(before[0].verdict == was.verdict && before[0].text == was.text);
   assert(!strcmp(before[0].text, text));
   assert(fi.get_issues(&after) == 2 && after == before);
   assert(after[1].item == 0);
   assert(after[1].verdict == RETRO_SAVE_VERDICT_LEFT_OUT);
   assert(after[1].field == RETRO_SAVE_FIELD_LEGACY_MEMORY);

   assert(save_items_check_reported(2, both));
   assert(fi.get_issues(&after) == 3 && after == before);
   assert(after[2].item == 2 && after[2].field == RETRO_SAVE_FIELD_PATH);
   assert(!strcmp(before[0].text, text) && before[1].item == 0);
   assert(strstr(before[1].text, "\"/saves/Game.v1.2.srm\""));
   assert(logs_at('W') + logs_at('E') == 3);
   save_items_clear();
}

/* A buffer at @path under @root that replaces no memory. */
static const char *const folder_all[] = { "*", NULL };

static struct retro_save_item buffer_at(const char *id, unsigned root,
      const char *path)
{
   struct retro_save_item it = clean_item(id);
   it.root          = root;
   it.path          = path;
   it.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   return it;
}

/* A fresh content load of @n items with @p, registered. */
static void register_fresh(const struct retro_save_item *items, unsigned n,
      const struct save_items_paths *p)
{
   struct retro_save_interface iface;
   iface_of(&iface, items, n);
   save_items_clear();
   logs_clear();
   assert(save_items_register(&iface, p));
}

/* A file item at one of the frontend's own files of the content. */
static void test_file_states(void)
{
   const save_items_state_t *st = save_items_state_get_ptr();
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   items[0] = buffer_at("x", RETRO_SAVE_ROOT_ABSOLUTE,
         "/states/Game.v1.2.state");
   iface_of(&iface, items, 1);
   expect_finding(&iface, true, 0, RETRO_SAVE_FIELD_PATH,
         RETRO_SAVE_VERDICT_LEFT_OUT, WHO "path = \"/states/Game.v1.2.state\": "
         "\"/states/Game.v1.2.state\" is a file the frontend writes for "
         "savestates, and a file has one writer. " OWNERSHIP LEFT);

   /* Saves and states in one folder. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_FRONTEND, "state");
   p.savestate = "/saves/Game.v1.2.state";
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   assert(strstr(st->issues[0].text, "\"/saves/Game.v1.2.state\" is a file"));
   p = plain_paths();

   /* A core's own file, the auto state, a thumbnail, an entry state,
    * a replay, the disk index and a write temp. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_ABSOLUTE,
         "/states/Game.v1.2.state.auto");
   items[0].storage      = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments     = NULL;
   items[0].flags        = 0;
   items[0].base_hash    = NULL;
   items[0].write_timing = RETRO_SAVE_WRITE_UNKNOWN;
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   items[0].path = "/states/Game.v1.2.state3.png";
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);
   items[0].path = "/states/Game.v1.2.state0.entry";
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "loads as an entry state"));
   items[0].path = "/states/Game.v1.2.replay";
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "writes for replays"));
   items[0].root = RETRO_SAVE_ROOT_FRONTEND;
   items[0].path = "LDCI";
   register_counted(items, 1, &p, 1, 1);
   assert(strstr(st->issues[0].text, "writes for the disk index"));
   items[0].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path = "/states/Game.v1.2.state7.tmp";
   register_counted(items, 1, &p, 1, 1);
   assert(cur()->items[0].left_out);

   /* Another name, or none to collide with. */
   items[0].path = "/states/Game.v1.2.sav";
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);
   items[0].path = "/states/Game.v1.2.state";
   p.savestate   = NULL;
   register_counted(items, 1, &p, 0, 0);
   assert(!cur()->items[0].left_out);
   save_items_clear();
}

/* Another spelling of an item's file, as the frontend may give it. */
static void test_live_spellings(void)
{
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/saves/core");
   items[1] = buffer_at("b", RETRO_SAVE_ROOT_ABSOLUTE, "/saves/Game.v1.2.sav");
   register_fresh(items, 2, &p);
   assert(save_items_core_written_live("/saves/core/card.bin"));
   assert(save_items_core_written_live("/saves//core/./card.bin"));
   assert(save_items_core_written_file("/saves/x/../core/card.bin"));
   assert(save_items_path_is_live("/saves/Game.v1.2.sav"));
   assert(save_items_path_is_live("/saves/./Game.v1.2.sav"));
   assert(save_items_path_is_live("/saves//Game.v1.2.sav"));
   assert(!save_items_core_written_live("/saves//Game.v1.2.sav"));
   save_items_clear();
}

/* A finding of the last registration for item @i, with @verdict, whose
 * text has @part. */
static bool found(unsigned i, unsigned verdict, const char *part)
{
   unsigned k;
   const save_items_state_t *st = save_items_state_get_ptr();
   for (k = 0; k < st->num_issues; k++)
      if (     st->issues[k].item == i && st->issues[k].verdict == verdict
            && strstr(st->issues[k].text, part))
         return true;
   return false;
}

/* An item that resolved no file has no file to carry a tail or cut
 * bytes over, nor has one left out for a segment without memory. */
static void test_no_file_reregister(void)
{
   struct retro_save_segment bad[1];
   struct retro_save_segment half[1];
   struct retro_save_interface iface;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   p.savefile = NULL;
   p.content  = NULL;
   bad[0].data  = NULL;
   bad[0].size  = 64;
   half[0].data = wram;
   half[0].size = 32;
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_FRONTEND, "srm");
   items[0].segments     = bad;
   items[0].num_segments = 1;
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   items[0].segments = half;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].left_out && !cur()->items[0].path);
   assert(!cur()->items[0].tail && !cur()->items[0].tail_size);
   save_items_drop_previous();

   /* Kept without a file, then cut. */
   items[0].segments = segs;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out && !cur()->items[0].path);
   items[0].segments = half;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].tail && !cur()->items[0].tail_size);
   save_items_clear();
}

/* ".." is taken back with the component before it, so each rule meets
 * one spelling of a file. */
static void test_dot_dot(void)
{
   static const char *const old[] = { "old/../Old.sav", NULL };
   static const char *const paths[] = { "a/b/../../c.sav", "../x.sav",
      "x/..y/z.sav", "a/./../b/.././c.sav", "/../x.sav",
      "/saves/x/../../y.sav", "a/b/..", "../../../y.sav",
      "../../backups/x.sav", "./../backups/x.sav" };
   static const char *const want[]  = { "/saves/c.sav", "/x.sav",
      "/saves/x/..y/z.sav", "/saves/c.sav", "/x.sav",
      "/y.sav", "/saves/a", "/y.sav", "/backups/x.sav", "/backups/x.sav" };
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   unsigned k;

   for (k = 0; k < ARRAY_SIZE(paths); k++)
   {
      items[0] = buffer_at("x", paths[k][0] == '/'
            ? RETRO_SAVE_ROOT_ABSOLUTE : RETRO_SAVE_ROOT_SAVE_DIR, paths[k]);
      register_fresh(items, 1, &p);
      assert(!cur()->items[0].left_out);
      assert(!strcmp(cur()->items[0].path, want[k]));
   }
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x.sav");
   items[0].legacy_paths = old;
   register_fresh(items, 1, &p);
   assert(!strcmp(cur()->items[0].legacy[0], "/saves/Old.sav"));
   /* A drive stays, as the root does. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_ABSOLUTE, "C:/../x.sav");
   register_fresh(items, 1, &p);
   assert(!strcmp(cur()->items[0].path, "C:/x.sav"));

   /* Beside the live .srm. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x/../Game.v1.2.srm");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT,
         "the file \"/saves/Game.v1.2.srm\" is where the frontend writes "
         "RETRO_MEMORY_SAVE_RAM"));

   /* Two items, one file. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "a.sav");
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "x/../a.sav");
   register_fresh(items, 2, &p);
   assert(!cur()->items[0].left_out && cur()->items[1].left_out);
   assert(found(1, RETRO_SAVE_VERDICT_LEFT_OUT,
         "\"/saves/a.sav\": the file of item 0 \"x\""));

   /* A folder the frontend keeps, with the save directory known or
    * not. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR,
         "sub/../backups/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "\"sub/../backups/x.sav\": "
         "the save directory's \"backups\" folder is kept"));
   p.savefile_dir = NULL;
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   p.savefile_dir = "/saves";

#ifdef _WIN32
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x\\..\\a.sav");
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "a.sav");
   register_fresh(items, 2, &p);
   assert(!cur()->items[0].left_out && cur()->items[1].left_out);
#else
   /* Elsewhere '\\' is part of a name. */
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x\\..\\a.sav");
   register_fresh(items, 1, &p);
   assert(!strcmp(cur()->items[0].path, "/saves/x\\..\\a.sav"));
#endif
   save_items_clear();
}

/* Wherever its root, an item's file is not in a folder the frontend
 * keeps, nor in one the save directory keeps for it. */
static void test_reserved_any_root(void)
{
   static const unsigned roots[] = { RETRO_SAVE_ROOT_SAVE_DIR,
      RETRO_SAVE_ROOT_SYSTEM_DIR, RETRO_SAVE_ROOT_CONTENT_DIR };
   static const char *const sorted[] = { "/saves/backups/x.sav",
      "/saves/TestCore/nes/records/x.sav" };
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();
   unsigned k;

   for (k = 0; k < ARRAY_SIZE(roots); k++)
   {
      items[0] = buffer_at("x", roots[k], "/saves/Records/x.sav");
      register_fresh(items, 1, &p);
      assert(cur()->items[0].left_out);
      assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "\"/saves/Records/x.sav\""
            ": the save directory's \"records\" folder is kept"));
   }
   /* A system directory inside the save directory. */
   p.system_dir = "/saves";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "system/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);

   /* Sorted by core and by content: the frontend's folders stay in the
    * save root, and the core's save directory keeps its own names. */
   p = plain_paths();
   p.savefile     = "/saves/TestCore/nes/Game.v1.2.srm";
   p.savefile_dir = "/saves/TestCore/nes";
   for (k = 0; k < ARRAY_SIZE(sorted); k++)
   {
      items[0] = buffer_at("x", RETRO_SAVE_ROOT_ABSOLUTE, sorted[k]);
      register_fresh(items, 1, &p);
      assert(cur()->items[0].left_out);
   }
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "../../cloud-sync/x");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "the save directory's "
         "\"cloud-sync\" folder is kept"));
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "../backups/x.sav");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out
         && !strcmp(cur()->items[0].path, "/saves/TestCore/backups/x.sav"));

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   items[0] = folder_item("all", RETRO_SAVE_ROOT_ABSOLUTE, "/saves");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(!save_items_path_is_live("/saves/backups/a.sav"));
   assert(!save_items_path_is_live("/saves/System/a.sav"));
   assert(save_items_path_is_live("/saves/TestCore/backups/a.sav"));
   assert(save_items_check_memory(0x101, "/saves/records/a.sav")
         == SAVE_ITEMS_NONE);

   /* Saves beside the content: its directory is the root. */
   p = plain_paths();
   p.save_root = NULL;
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_CONTENT_DIR, "backups/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   save_items_clear();
}

/* A folder item holds none of the copies the frontend keeps beside
 * saves and states: those of the save directory, the content's
 * directory and the savestate root, and those beside a file under none
 * of those. */
static void test_reserved_holding(void)
{
   static const char *const sav[] = { "*.sav", NULL };
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;

   /* Saves in the content's directory, the save root still set */
   p.savefile     = "/roms/nes/Game.v1.2.srm";
   p.savefile_dir = "/roms/nes";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_CONTENT_DIR, "");
   items[0].include = sav;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(save_items_path_is_live("/roms/nes/Game.sav"));
   assert(!save_items_path_is_live("/roms/nes/backups/Game - 2026-11-16 "
         "12-00-00 - 0001-x - f - r.sav"));
   assert(!save_items_path_is_live("/roms/nes/Records/x.sav"));
   assert(save_items_check_memory(0x101, "/roms/nes/backups/a.sav")
         == SAVE_ITEMS_NONE);
   assert(save_items_check_memory(0x101, "/roms/nes/a.sav") == 0);

   /* Saves elsewhere: the content's directory keeps only "backups" */
   p = plain_paths();
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   items[0] = folder_item("f", RETRO_SAVE_ROOT_CONTENT_DIR, "");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/roms/nes/Backups/x.sav"));
   assert(save_items_path_is_live("/roms/nes/system/x.sav"));
   assert(save_items_path_is_live("/roms/nes/cards/backups/x.sav"));

   /* The sorted save directory */
   p.savefile     = "/saves/TestCore/Game.v1.2.srm";
   p.savefile_dir = "/saves/TestCore";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(save_items_path_is_live("/saves/TestCore/cards/a.sav"));
   assert(!save_items_path_is_live("/saves/TestCore/backups/a.sav"));
   assert(!save_items_path_is_live("/saves/TestCore/records/a.json"));

   /* The savestate root */
   p = plain_paths();
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   p.state_root                         = "/st/states";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/st");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/st/states/x.sav"));
   assert(!save_items_path_is_live("/st/states/backups/Game.state"));
   assert(save_items_path_is_live("/st/states/records/x.sav"));
   assert(save_items_path_is_live("/st/states/sub/backups/x.sav"));

   /* Beside a file under none of them; a folder of that name under
    * one is the core's */
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/other");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/other/x.sav"));
   assert(!save_items_path_is_live("/other/backups/x - 2026 - r.sav"));
   assert(!save_items_path_is_live("/other/sub/BACKUPS/x.sav"));
   assert(save_items_path_is_live("/other/backups/sub/x.sav"));
   assert(save_items_path_is_live("/other/backups2/x.sav"));
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/saves/cards");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/saves/cards/backups/x.sav"));
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/saves2");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/saves2/backups/x - 2026 - r.sav"));
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/bios/dc");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/bios/dc/backups/x.sav"));

   /* A root holds a file only in its own case, as there */
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/Saves/cards");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/Saves/cards/x.sav"));
   assert(!save_items_path_is_live("/Saves/cards/backups/x - 2026 - r.sav"));
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/BIOS/dc");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/BIOS/dc/x.bin"));
   assert(!save_items_path_is_live("/BIOS/dc/backups/x - 2026 - r.bin"));

   /* "/" holds every file; a root in the beside folder, none beside it */
   p.state_root = "/";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/other");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/other/backups/x - 2026 - r.sav"));
   p.state_root = "/st/states";
   p.content    = "/roms/backups/Game.nes";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/roms");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/roms/x.sav"));
   assert(!save_items_path_is_live("/roms/backups/x - 2026 - r.sav"));

   /* The save directory is no root of the frontend's: an archive
    * member in a folder of it, with saves in the content's directory,
    * or a save file given on the command line */
   p.content      = "/roms/pack.7z#sub/Game.sfc";
   p.savefile     = "/roms/Game.srm";
   p.savefile_dir = "/roms";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_SAVE_DIR, "cards");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/roms/cards/a.sav"));
   assert(!save_items_path_is_live("/roms/cards/backups/a - 2026 - r.sav"));
   p = plain_paths();
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   p.savefile     = "/tmp/foo/Game.srm";
   p.savefile_dir = "/tmp/foo";
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/tmp/foo/cards/backups/a - 2026 - r.sav"));

   /* Nor is the system directory without a save root */
   p.save_root = NULL;
   p.content   = NULL;
   items[0] = folder_item("f", RETRO_SAVE_ROOT_SYSTEM_DIR, "dc");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/bios/dc/backups/vmu - 2026 - r.bin"));
   p.state_root = "/st";
   p.system_dir = "/st/bios";
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/st/bios/dc/backups/vmu - r.bin"));
   p.system_dir = "/st";
   register_fresh(items, 1, &p);
   assert(save_items_path_is_live("/st/dc/backups/x.bin"));

   /* Roots of "/" */
   p = plain_paths();
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   p.state_root                         = "/";
   items[0] = folder_item("f", RETRO_SAVE_ROOT_ABSOLUTE, "/backups");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/backups/x - 2026 - r.sav"));
   assert(!save_items_path_is_live("/backups/other/x - 2026 - r.sav"));
   p.state_root = "/states";
   p.content    = "/Game.nes";
   register_fresh(items, 1, &p);
   assert(!save_items_path_is_live("/backups/x - 2026 - r.sav"));
   p.save_root  = "/";
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   save_items_clear();
}

/* A system directory in the save directory's "system" folder: its own
 * files are not kept from items there, as their copies go where the
 * system directory's do. Every other reserved place still is. */
static void test_reserved_system_dir(void)
{
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   p.system_dir = "/saves/system";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "x.bin");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "System/x.sav");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "../backups/x");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   items[0] = folder_item("f", RETRO_SAVE_ROOT_SYSTEM_DIR, "dc");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(save_items_path_is_live("/saves/system/dc/vmu.bin"));
   items[0] = folder_item("f", RETRO_SAVE_ROOT_SYSTEM_DIR, "");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);

   /* No save root: the content's directory is it */
   p = plain_paths();
   p.save_root  = NULL;
   p.system_dir = "/roms/nes/system";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "x.bin");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);

   /* Outside the system directory "system" stays kept */
   p = plain_paths();
   p.system_dir = "/saves/system/bios";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "system/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "x.bin");
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   p.system_dir = "/bios";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "system/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "the save directory's "
         "\"system\" folder is kept"));
   p.system_dir = "/saves/cloud-sync";
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "x.bin");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   p.system_dir = "/saves/backups/bios";
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   p.system_dir   = "/saves/system";
   p.savefile_dir = NULL;
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "system/x.sav");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   save_items_clear();
}

/* A frontend-owned item's write temps are no other item's file. */
static void test_write_temps(void)
{
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "a.sav");
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "A.sav.tmp");
   items[1].storage      = RETRO_SAVE_STORAGE_CORE_FILE;
   items[1].segments     = NULL;
   items[1].num_segments = 0;
   items[1].flags        = RETRO_SAVE_FLAG_DIFF_OF_CONTENT;
   items[1].write_timing = RETRO_SAVE_WRITE_UNKNOWN;
   register_fresh(items, 2, &p);
   assert(cur()->items[0].left_out && !cur()->items[1].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "\"/saves/a.sav\": the "
         "frontend writes it through \"/saves/a.sav.tmp\", the file of "
         "item 1 \"y\", and a file has one writer"));

   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "a.sav.auto.tmp");
   register_fresh(items, 2, &p);
   assert(cur()->items[0].left_out && !cur()->items[1].left_out);

   /* Not a temp of its own. */
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "a.sav.bak");
   register_fresh(items, 2, &p);
   assert(!cur()->items[0].left_out && !cur()->items[1].left_out);
   save_items_clear();
}

/* An item left out after another was counted on: what it retired is
 * given back, and each item that leaned on it is checked again. */
static void test_given_back(void)
{
   struct retro_save_item items[3];
   struct save_items_paths p = plain_paths();

   p.savestate = "/saves/cards/Game.v1.2.state";
   items[0] = folder_item("cards", RETRO_SAVE_ROOT_SAVE_DIR, "cards");
   items[0].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "Game.v1.2.srm");
   register_fresh(items, 2, &p);
   assert(cur()->items[0].left_out && cur()->items[1].left_out);
   assert(found(1, RETRO_SAVE_VERDICT_LEFT_OUT, "is where the frontend "
         "writes RETRO_MEMORY_SAVE_RAM"));
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));

   /* A chain: the .srm item leans on the .rtc one, which leans on the
    * folder. */
   items[0] = buffer_at("srm", RETRO_SAVE_ROOT_SAVE_DIR, "Game.v1.2.srm");
   items[1] = buffer_at("rtc", RETRO_SAVE_ROOT_SAVE_DIR, "Game.v1.2.rtc");
   items[1].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   items[2] = folder_item("cards", RETRO_SAVE_ROOT_SAVE_DIR, "cards");
   items[2].legacy_memory = RETRO_MEMORY_RTC;
   register_fresh(items, 3, &p);
   assert(cur()->items[0].left_out && cur()->items[1].left_out
         && cur()->items[2].left_out);
   assert(!save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM));
   assert(!save_items_legacy_retired(RETRO_MEMORY_RTC));

   /* Without the memory reported, the first fill checks it. */
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   register_fresh(items, 3, &p);
   assert(!cur()->items[0].left_out && cur()->items[1].left_out);
   assert(cur()->items[0].legacy_unreported == 1 << RETRO_MEMORY_SAVE_RAM);
   save_items_clear();
}

/* A cut earlier name is another file, as a cut name is. */
static void test_legacy_cut(void)
{
   static char name[PATH_MAX_LENGTH];
   static const char *legacy[] = { name, "old.sav", NULL };
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   memset(name, 'a', sizeof(name) - 4);
   name[sizeof(name) - 4] = '\0';
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x.sav");
   items[0].legacy_paths = legacy;
   register_fresh(items, 1, &p);
   assert(!strcmp(cur()->items[0].legacy[0], "/saves/old.sav"));
   assert(!cur()->items[0].legacy[1]);
   save_items_clear();
}

/* num_segments past the bound is garbage: never read. */
static void test_segment_bound(void)
{
   static struct retro_save_segment many[4097];
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   many[0].data = wram;
   many[0].size = sizeof(wram);
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x.sav");
   items[0].segments     = many;
   items[0].num_segments = 4096;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(cur()->items[0].item.num_segments == 4096);
   items[0].num_segments = 4097;
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "num_segments = 4097: more "
         "than 4096 segments is taken as garbage"));
   assert(!cur()->items[0].item.segments);
   save_items_clear();
}

/* A core built before a member was appended: its stride is version 1's
 * members, without the padding a later header may add after them. */
static void test_item_min_size(void)
{
   size_t v1 = offsetof(struct retro_save_item, num_segments)
      + sizeof(unsigned);
   static struct retro_save_item packed[2];
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   items[0] = clean_item("x");
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "y.sav");
   memcpy(packed, &items[0], v1);
   memcpy((unsigned char*)packed + v1, &items[1], v1);
   iface_of(&iface, items, 2);
   iface.items     = packed;
   iface.item_size = v1;
   save_items_clear();
   assert(save_items_register(&iface, &p));
   assert(!strcmp(cur()->items[1].item.id, "y"));
   assert(cur()->items[1].item.num_segments == 2);
   assert(!cur()->items[0].item.scope_option);
   assert(!cur()->items[1].item.scope_option);
   iface.item_size = v1 - 1;
   expect_refused(&iface);
   save_items_clear();
}

static void test_scope_older_core(void)
{
   struct retro_save_item items[2];
   struct retro_save_item packed[2];
   struct retro_save_interface iface;
   struct retro_save_frontend_interface fi;
   struct save_items_paths p = plain_paths();
   const struct retro_save_issue *issues;
   size_t partial = offsetof(struct retro_save_item, scope_option)
      + sizeof(items[0].scope_option) - 1;

   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   items[0] = clean_item("x");
   items[1] = buffer_at("y", RETRO_SAVE_ROOT_SAVE_DIR, "y.sav");
   items[0].scope_option = (const struct retro_save_scope_option*)(uintptr_t)1;
   items[1].scope_option = items[0].scope_option;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   assert(fi.get_issues(&issues) == 0);
   assert(!cur()->items[0].item.scope_option);
   assert(!cur()->items[1].item.scope_option);

   /* The option flag alone cannot make a partial pointer readable. */
   items[1].flags |= RETRO_SAVE_FLAG_SCOPE_OPTION;
   memcpy(packed, &items[0], partial);
   memcpy((unsigned char*)packed + partial, &items[1], partial);
   iface.items     = packed;
   iface.item_size = partial;
   assert(save_items_register(&iface, &p));
   assert(!strcmp(cur()->items[1].item.id, "y"));
   assert(!cur()->items[0].item.scope_option);
   assert(!cur()->items[1].item.scope_option && !cur()->items[1].left_out);
   assert(fi.get_issues(&issues) == 1);
   assert(issues[0].item == 1);
   assert(issues[0].field == RETRO_SAVE_FIELD_SCOPE_OPTION);
   assert(issues[0].verdict == RETRO_SAVE_VERDICT_IGNORED);
   save_items_clear();
}

static void test_scope_malformed(void)
{
   static const struct retro_save_scope_choice choices[] = {
      { NULL, "title", RETRO_SAVE_SCOPE_GAME },
      { "game", "serial", RETRO_SAVE_SCOPE_GAME },
      { "game", NULL, RETRO_SAVE_SCOPE_NONE },
      { "future", "future scheme", 99 },
      { "disabled", NULL, RETRO_SAVE_SCOPE_NONE }
   };
   static const struct retro_save_scope_option options[] = {
      { NULL, choices, 5 },
      { "", choices, 5 },
      { "card", NULL, 5 },
      { "card", choices, 0 },
      { "card", choices, RETRO_NUM_CORE_OPTION_VALUES_MAX + 1 },
      { "card", choices, 1 },
      { "card", choices, 5 }
   };
   unsigned i;
   const struct retro_save_scope_option *opt;
   const struct retro_save_issue *issues;
   struct retro_save_interface iface;
   struct retro_save_frontend_interface fi;
   struct retro_save_frontend_interface secondary;
   struct retro_save_item item = clean_item("x");
   struct save_items_paths p = plain_paths();

   save_items_clear();
   header_fill_frontend(&fi);
   header_fill_frontend(&secondary);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_get_frontend_interface(&secondary,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   item.flags |= RETRO_SAVE_FLAG_SCOPE_OPTION;
   iface_of(&iface, &item, 1);
   for (i = 0; i <= ARRAY_SIZE(options); i++)
   {
      item.scope_option = i ? &options[i - 1] : NULL;
      assert(save_items_register(&iface, &p));
      assert(!cur()->items[0].left_out);
      assert(fi.get_issues(&issues) == 1);
      assert(issues[0].item == 0);
      assert(issues[0].field == RETRO_SAVE_FIELD_SCOPE_OPTION);
      assert(issues[0].verdict == RETRO_SAVE_VERDICT_IGNORED);
      assert(strstr(issues[0].text, "scope_option ="));
      if (i < ARRAY_SIZE(options))
         assert(!cur()->items[0].item.scope_option);
      assert(save_items_check(&iface, p.core));
      assert(secondary.get_issues(&issues) == 0 && !issues);
   }

   opt = cur()->items[0].item.scope_option;
   assert(opt && opt->num_choices == 3);
   assert(!strcmp(opt->choices[0].value, "game"));
   assert(!strcmp(opt->choices[0].key_scheme, "serial"));
   assert(opt->choices[0].scope == RETRO_SAVE_SCOPE_GAME);
   assert(!strcmp(opt->choices[1].value, "future"));
   assert(!strcmp(opt->choices[1].key_scheme, "future scheme"));
   assert(opt->choices[1].scope == 99);
   assert(!strcmp(opt->choices[2].value, "disabled"));
   assert(opt->choices[2].scope == RETRO_SAVE_SCOPE_NONE);

   item.flags = 0;
   item.scope = RETRO_SAVE_SCOPE_NONE;
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].item.scope == RETRO_SAVE_SCOPE_UNKNOWN);
   assert(!cur()->items[0].item.scope_option);
   assert(fi.get_issues(&issues) == 2);
   assert(issues[0].field == RETRO_SAVE_FIELD_SCOPE);
   save_items_clear();
}

/* Other spellings of a root directory are checked as "" is. */
static void test_root_folder_spellings(void)
{
   static const char *const abs[] = { "/saves", "/Saves/", "/saves/x/.." };
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();
   unsigned k;

   for (k = 0; k < ARRAY_SIZE(abs); k++)
   {
      items[0] = folder_item("x", RETRO_SAVE_ROOT_ABSOLUTE, abs[k]);
      register_fresh(items, 1, &p);
      assert(cur()->items[0].left_out);
      assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "a folder at the root "
            "directory itself"));
   }
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "x/..");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_LEFT_OUT, "a folder at the root "
         "directory itself"));
   assert(save_items_state_get_ptr()->num_issues == 1);
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SYSTEM_DIR, "../saves");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   /* "" is checked once. */
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   p.legacy_live[RETRO_MEMORY_RTC]      = false;
   p.disk_index                         = NULL;
   items[0] = folder_item("x", RETRO_SAVE_ROOT_SAVE_DIR, "");
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(save_items_state_get_ptr()->num_issues == 1);

   /* The sorted save directory too, and every file there: warned. */
   p.savefile     = "/saves/TestCore/Game.v1.2.srm";
   p.savefile_dir = "/saves/TestCore";
   items[0] = folder_item("x", RETRO_SAVE_ROOT_ABSOLUTE, "/saves/TestCore");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   items[0].include = folder_all;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_IGNORED, "it selects every file of "
         "the root directory itself"));
   assert(save_items_state_get_ptr()->num_issues == 1);
   save_items_clear();
}

/* The .srm and .rtc names match as other files do, case aside. */
static void test_legacy_case(void)
{
   static const char *const upper[] = { "GAME.v1.2.srm", NULL };
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();

   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "Game.v1.2.SRM");
   register_fresh(items, 1, &p);
   assert(cur()->items[0].left_out);
   items[0] = clean_item("x");
   items[0].storage   = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   items[0].segments  = NULL;
   items[0].flags     = 0;
   items[0].base_hash = NULL;
   items[0].root      = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path      = "game.V1.2.srm";
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(found(0, RETRO_SAVE_VERDICT_IGNORED, "the frontend writes "
         "RETRO_MEMORY_SAVE_RAM raw there"));
   assert(save_items_state_get_ptr()->num_issues == 1);
   items[0] = buffer_at("x", RETRO_SAVE_ROOT_SAVE_DIR, "x.sav");
   items[0].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   items[0].legacy_paths  = upper;
   register_fresh(items, 1, &p);
   assert(!cur()->items[0].left_out);
   assert(save_items_state_get_ptr()->num_issues == 0);
   save_items_clear();
}

static unsigned req_calls;
static unsigned req_last_item;
static unsigned req_last_op;
static unsigned req_next_result;
static bool req_call_can_register;
static bool req_can_register_ret;

static unsigned res_calls;
static unsigned res_last_item;
static unsigned res_last_op;
static unsigned res_next_result;
static bool res_call_can_register;
static bool res_can_register_ret;

static unsigned done_calls;
static char done_last_id[64];
static unsigned done_last_op;
static unsigned done_last_result;
static void *done_last_user;
static unsigned done_saw_requests;
static bool done_do_chain;
static unsigned done_chain_item;
static unsigned done_chain_op;
static bool done_do_clear;
static bool done_do_drop_previous;
static bool req_do_clear;
static bool done_do_rereg_and_clear;

static unsigned RETRO_CALLCONV mock_request(unsigned item, unsigned op)
{
   req_calls++;
   req_last_item = item;
   req_last_op   = op;
   if (req_call_can_register)
   {
      req_call_can_register = false;
      req_can_register_ret  = save_items_can_register();
   }
   if (req_do_clear)
   {
      req_do_clear = false;
      save_items_clear();
   }
   return req_next_result;
}

static unsigned RETRO_CALLCONV mock_get_result(unsigned item, unsigned op)
{
   res_calls++;
   res_last_item = item;
   res_last_op   = op;
   if (res_call_can_register)
   {
      res_call_can_register = false;
      res_can_register_ret  = save_items_can_register();
   }
   return res_next_result;
}

static void reset_request_mocks(void)
{
   req_calls             = 0;
   req_last_item         = SAVE_ITEMS_NONE;
   req_last_op           = SAVE_ITEMS_NONE;
   req_next_result       = RETRO_SAVE_RESULT_DONE;
   req_call_can_register = false;
   req_can_register_ret  = true;
   res_calls             = 0;
   res_last_item         = SAVE_ITEMS_NONE;
   res_last_op           = SAVE_ITEMS_NONE;
   res_next_result       = RETRO_SAVE_RESULT_PENDING;
   res_call_can_register = false;
   res_can_register_ret  = true;
   done_calls            = 0;
   done_last_id[0]       = '\0';
   done_last_op          = SAVE_ITEMS_NONE;
   done_last_result      = SAVE_ITEMS_NONE;
   done_last_user        = NULL;
   done_saw_requests     = 999;
   done_do_chain         = false;
   done_chain_item       = 0;
   done_chain_op         = RETRO_SAVE_OP_FLUSH;
   done_do_clear         = false;
   done_do_drop_previous = false;
   req_do_clear          = false;
   done_do_rereg_and_clear = false;
}

static void req_done_cb(const char *id, unsigned op, unsigned result,
      void *user)
{
   done_calls++;
   strlcpy(done_last_id, id ? id : "", sizeof(done_last_id));
   done_last_op      = op;
   done_last_result  = result;
   done_last_user    = user;
   done_saw_requests = save_items_state_get_ptr()->requests;
   if (done_do_chain)
   {
      done_do_chain = false;
      assert(save_items_request(done_chain_item, done_chain_op,
            req_done_cb, user) == RETRO_SAVE_RESULT_PENDING);
   }
   if (done_do_drop_previous)
   {
      done_do_drop_previous = false;
      save_items_drop_previous();
   }
   if (done_do_rereg_and_clear)
   {
      struct retro_save_interface iface;
      struct retro_save_item item = clean_item("tmp_re");
      struct save_items_paths p   = plain_paths();
      done_do_rereg_and_clear = false;
      item.path               = "tmp_re.srm";
      item.legacy_memory      = RETRO_SAVE_NO_LEGACY_MEMORY;
      iface_of(&iface, &item, 1);
      save_items_register(&iface, &p);
      save_items_clear();
   }
   if (done_do_clear)
   {
      done_do_clear = false;
      save_items_clear();
   }
}

static void test_requests(void)
{
   static const unsigned sync_results[] = {
      RETRO_SAVE_RESULT_DONE,
      RETRO_SAVE_RESULT_FAILED,
      RETRO_SAVE_RESULT_REFUSED,
      RETRO_SAVE_RESULT_UNSUPPORTED
   };
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[3];
   struct save_items_paths p = plain_paths();
   const struct retro_save_issue *issues;
   const save_items_set_t *kept_set;
   int marker1 = 1;
   int marker2 = 2;
   unsigned k;

   save_items_clear();
   reset_request_mocks();

   /* Lookup & eligibility before negotiation. */
   items[0]              = clean_item("a");
   items[0].path         = "srm";
   items[1]              = clean_item("b");
   items[1].path         = "rtc";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   items[2]              = clean_item("bad");
   items[2].segments     = NULL;
   iface_of(&iface, items, 3);
   iface.request         = mock_request;
   iface.get_result      = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   assert(save_items_find_id("a") == 0);
   assert(save_items_find_id("b") == 1);
   assert(save_items_find_id("bad") == SAVE_ITEMS_NONE);
   assert(save_items_find_id("missing") == SAVE_ITEMS_NONE);
   assert(save_items_find_id(NULL) == SAVE_ITEMS_NONE);

   /* Without RETRO_SAVE_FEATURE_REQUESTS negotiated, requests are refused. */
   header_fill_frontend(&fi);
   fi.features = RETRO_SAVE_FEATURE_LEGACY_LOAD;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(!save_items_can_request(0));
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(req_calls == 0 && done_calls == 0);

   /* Negotiate REQUESTS and EVENTS on primary. */
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_can_request(0));
   assert(save_items_can_request(1));
   assert(!save_items_can_request(2));
   assert(!save_items_can_request(3));
   assert(!save_items_can_request(SAVE_ITEMS_NONE));
   assert(cur()->items[0].request_op == SAVE_ITEMS_NONE);
   assert(save_items_state_get_ptr()->requests == 0);

   /* Synchronous results return directly without calling done. */
   for (k = 0; k < ARRAY_SIZE(sync_results); k++)
   {
      req_next_result = sync_results[k];
      assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb,
            &marker1) == sync_results[k]);
      assert(req_calls == k + 1);
      assert(done_calls == 0);
      assert(save_items_state_get_ptr()->requests == 0);
      assert(cur()->items[0].request_op == SAVE_ITEMS_NONE);
      assert(save_items_can_request(0));
   }

   /* Pending request, duplicate refusal, polling, completion. */
   reset_request_mocks();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   assert(req_calls == 1 && req_last_item == 0
         && req_last_op == RETRO_SAVE_OP_FLUSH);
   assert(save_items_state_get_ptr()->requests == 1);
   assert(cur()->items[0].request_op == RETRO_SAVE_OP_FLUSH);
   assert(!save_items_can_request(0));
   assert(save_items_can_request(1));
   assert(save_items_request(0, RETRO_SAVE_OP_RELOAD, req_done_cb, &marker2)
         == RETRO_SAVE_RESULT_REFUSED);
   assert(req_calls == 1);

   /* Stays pending while get_result returns PENDING. */
   res_next_result = RETRO_SAVE_RESULT_PENDING;
   save_items_poll();
   assert(res_calls == 1 && res_last_item == 0
         && res_last_op == RETRO_SAVE_OP_FLUSH);
   assert(done_calls == 0 && save_items_state_get_ptr()->requests == 1);

   /* Completes once on DONE, resets request_op = SAVE_ITEMS_NONE. */
   res_next_result = RETRO_SAVE_RESULT_DONE;
   save_items_poll();
   assert(res_calls == 2 && done_calls == 1);
   assert(!strcmp(done_last_id, "a"));
   assert(done_last_op == RETRO_SAVE_OP_FLUSH);
   assert(done_last_result == RETRO_SAVE_RESULT_DONE);
   assert(done_last_user == &marker1);
   assert(done_saw_requests == 0);
   assert(save_items_state_get_ptr()->requests == 0);
   assert(cur()->items[0].request_op == SAVE_ITEMS_NONE);
   assert(save_items_can_request(0));

   /* O(1) early-out when requests == 0. */
   save_items_poll();
   assert(res_calls == 2);

   /* Completes once on FAILED for RELOAD. */
   reset_request_mocks();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(1, RETRO_SAVE_OP_RELOAD, req_done_cb, &marker2)
         == RETRO_SAVE_RESULT_PENDING);
   res_next_result = RETRO_SAVE_RESULT_FAILED;
   save_items_poll();
   assert(done_calls == 1 && !strcmp(done_last_id, "b"));
   assert(done_last_op == RETRO_SAVE_OP_RELOAD);
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(done_last_user == &marker2);
   assert(save_items_state_get_ptr()->requests == 0);

   /* Review Focus #1: SET inside request() and get_result() is refused. */
   reset_request_mocks();
   kept_set              = cur();
   req_next_result       = RETRO_SAVE_RESULT_PENDING;
   req_call_can_register = true;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   assert(!req_can_register_ret);
   assert(cur() == kept_set);
   assert(fi.get_issues(&issues) == 1);
   assert(issues[0].verdict == RETRO_SAVE_VERDICT_REFUSED);
   assert(strstr(issues[0].text, "request()"));

   res_next_result       = RETRO_SAVE_RESULT_DONE;
   res_call_can_register = true;
   save_items_poll();
   assert(!res_can_register_ret);
   assert(cur() == kept_set);
   assert(fi.get_issues(&issues) == 1);
   assert(issues[0].verdict == RETRO_SAVE_VERDICT_REFUSED);
   assert(strstr(issues[0].text, "get_result()"));
   assert(done_calls == 1 && save_items_state_get_ptr()->requests == 0);

   /* done() starting another request on the same item, and clearing state. */
   reset_request_mocks();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   done_do_chain   = true;
   done_chain_item = 0;
   done_chain_op   = RETRO_SAVE_OP_RELOAD;
   res_next_result = RETRO_SAVE_RESULT_DONE;
   save_items_poll();
   assert(done_calls == 1 && req_calls == 2);
   assert(save_items_state_get_ptr()->requests == 1);
   assert(cur()->items[0].request_op == RETRO_SAVE_OP_RELOAD);

   done_do_clear   = true;
   res_next_result = RETRO_SAVE_RESULT_DONE;
   save_items_poll();
   assert(done_calls == 2 && done_saw_requests == 0);
   assert(!cur() && save_items_state_get_ptr()->requests == 0);

   /* request() clearing current and returning PENDING returns FAILED. */
   reset_request_mocks();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   items[0]      = clean_item("a");
   items[0].path = "srm";
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_do_clear    = true;
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_FAILED);
   assert(req_calls == 1 && save_items_state_get_ptr()->requests == 0);

   save_items_clear();
}

static void test_requests_drop_and_clear(void)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[3];
   struct save_items_paths p = plain_paths();
   int marker1 = 1;
   int marker2 = 2;

   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   /* 1. Carry-over when item stays (even at a new index). */
   reset_request_mocks();
   items[0]      = clean_item("a");
   items[0].path = "srm";
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_state_get_ptr()->requests == 1);

   items[0]               = clean_item("x");
   items[0].path          = "eep";
   items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1]               = clean_item("a");
   items[1].path          = "srm";
   iface_of(&iface, items, 2);
   iface.request          = mock_request;
   iface.get_result       = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(done_calls == 0 && save_items_state_get_ptr()->requests == 1);
   assert(cur()->items[1].request_op == RETRO_SAVE_OP_FLUSH);
   assert(!save_items_can_request(1));

   res_next_result = RETRO_SAVE_RESULT_DONE;
   save_items_poll();
   assert(res_calls == 1 && res_last_item == 1 && done_calls == 1);
   assert(!strcmp(done_last_id, "a")
         && done_last_result == RETRO_SAVE_RESULT_DONE);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 2. Item leaves the set -> FAILED, requests decremented. */
   reset_request_mocks();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(1, RETRO_SAVE_OP_RELOAD, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(done_calls == 1 && !strcmp(done_last_id, "a"));
   assert(done_last_op == RETRO_SAVE_OP_RELOAD);
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(done_last_user == &marker1);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 3. Item becomes left_out -> FAILED, requests decremented. */
   reset_request_mocks();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker2)
         == RETRO_SAVE_RESULT_PENDING);
   items[0].segments = NULL;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(cur()->items[0].left_out);
   assert(done_calls == 1 && !strcmp(done_last_id, "x"));
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 4. Kept item's new registration has get_result == NULL -> FAILED. */
   reset_request_mocks();
   items[0]         = clean_item("a");
   items[0].path    = "srm";
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   iface.request    = NULL;
   iface.get_result = NULL;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(done_calls == 1 && !strcmp(done_last_id, "a"));
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 5. Refused SET -> FAILED (even if done() calls drop_previous()). */
   reset_request_mocks();
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   done_do_drop_previous = true;
   iface.items = NULL;
   assert(!save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(done_calls == 1 && !strcmp(done_last_id, "a"));
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 5b. Refused SET where done() re-registers and clears keeps previous NULL. */
   reset_request_mocks();
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   done_do_rereg_and_clear = true;
   iface.items = NULL;
   assert(!save_items_register(&iface, &p));
   assert(!save_items_state_get_ptr()->previous);
   assert(!save_items_state_get_ptr()->current);
   assert(save_items_state_get_ptr()->requests == 0);
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   /* 6. Port move (different id at same path) -> FAILED for old id. */
   reset_request_mocks();
   items[0]      = clean_item("a");
   items[0].path = "srm";
   iface_of(&iface, items, 1);
   iface.request    = mock_request;
   iface.get_result = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   items[0]      = clean_item("a_moved");
   items[0].path = "srm";
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(done_calls == 1 && !strcmp(done_last_id, "a"));
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(save_items_state_get_ptr()->requests == 0);

   /* 7. save_items_clear() fails all pending requests. */
   reset_request_mocks();
   items[0]               = clean_item("a");
   items[0].path          = "srm";
   items[1]               = clean_item("b");
   items[1].path          = "rtc";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   iface_of(&iface, items, 2);
   iface.request          = mock_request;
   iface.get_result       = mock_get_result;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   req_next_result = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_request(0, RETRO_SAVE_OP_FLUSH, req_done_cb, &marker1)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_request(1, RETRO_SAVE_OP_RELOAD, req_done_cb, &marker2)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_state_get_ptr()->requests == 2);
   save_items_clear();
   assert(done_calls == 2 && done_saw_requests == 0);
   assert(done_last_result == RETRO_SAVE_RESULT_FAILED);
   assert(save_items_state_get_ptr()->requests == 0);
}

static void test_notify_events(void)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_frontend_interface fi_sec;
   struct retro_save_frontend_interface fi_ro;
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();

   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   header_fill_frontend(&fi_sec);
   assert(save_items_get_frontend_interface(&fi_sec,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   header_fill_frontend(&fi_ro);
   assert(save_items_get_frontend_interface(&fi_ro,
         RETRO_SAVE_INSTANCE_READ_ONLY, RETRO_SAVE_COMPRESSION_OFF));
   assert(fi_sec.notify && fi_sec.notify != fi.notify);
   assert(fi_ro.notify && fi_ro.notify != fi.notify);

   items[0]          = clean_item("a");
   items[0].path     = "srm";
   items[1]          = clean_item("bad");
   items[1].segments = NULL;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   /* Secondary & read-only instances never mark primary items changed. */
   fi_sec.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 0);
   fi_ro.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 0);
   assert(!save_items_is_changed(0));

   /* ENTRIES_CHANGED does not set changed; left-out and out-of-range are ignored. */
   fi.notify(RETRO_SAVE_EVENT_ENTRIES_CHANGED, 0);
   fi.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 1);
   fi.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 99);
   assert(!save_items_is_changed(0) && !save_items_is_changed(1));

   /* Primary CONTENTS_CHANGED marks, carries over on matching re-register,
    * drops when path changes, and clears cleanly. */
   fi.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 0);
   assert(save_items_is_changed(0));
   save_items_clear_changed(0);
   assert(!save_items_is_changed(0));

   fi.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 0);
   assert(save_items_is_changed(0));
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(save_items_is_changed(0));

   items[0].path = "srm2";
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(!save_items_is_changed(0));

   save_items_clear();
   fi.notify(RETRO_SAVE_EVENT_CONTENTS_CHANGED, 0);
   assert(!save_items_is_changed(0));
}

struct mock_redirect_log
{
   unsigned item;
   char path[PATH_MAX_LENGTH];
};

static struct mock_redirect_log redir_calls_log[16];
static unsigned redir_calls;
static unsigned redir_next_result;
static bool redir_refuse_item[16];
static bool redir_fail_item[16];
static bool redir_call_can_register;
static bool redir_can_register_ret;

static char redir_warned_labels[16][128];
static unsigned redir_warned_calls;
static void *redir_warned_last_user;

static void reset_redirect_mocks(void)
{
   memset(redir_calls_log, 0, sizeof(redir_calls_log));
   redir_calls             = 0;
   redir_next_result       = RETRO_SAVE_RESULT_DONE;
   memset(redir_refuse_item, 0, sizeof(redir_refuse_item));
   memset(redir_fail_item, 0, sizeof(redir_fail_item));
   redir_call_can_register = false;
   redir_can_register_ret  = true;
   memset(redir_warned_labels, 0, sizeof(redir_warned_labels));
   redir_warned_calls      = 0;
   redir_warned_last_user  = NULL;
}

static unsigned RETRO_CALLCONV mock_redirect(unsigned item, const char *path)
{
   if (redir_calls < ARRAY_SIZE(redir_calls_log))
   {
      redir_calls_log[redir_calls].item = item;
      strlcpy(redir_calls_log[redir_calls].path, path ? path : "",
            sizeof(redir_calls_log[redir_calls].path));
   }
   redir_calls++;
   if (redir_call_can_register)
      redir_can_register_ret = save_items_can_register();
   if (item < ARRAY_SIZE(redir_refuse_item) && redir_refuse_item[item])
      return RETRO_SAVE_RESULT_REFUSED;
   if (item < ARRAY_SIZE(redir_fail_item) && redir_fail_item[item])
      return RETRO_SAVE_RESULT_FAILED;
   return redir_next_result;
}

static void redirect_warn_cb(const char *label, void *user)
{
   if (redir_warned_calls < ARRAY_SIZE(redir_warned_labels))
      strlcpy(redir_warned_labels[redir_warned_calls], label ? label : "",
            sizeof(redir_warned_labels[redir_warned_calls]));
   redir_warned_calls++;
   redir_warned_last_user = user;
}

static struct retro_save_item core_item(const char *id, const char *label,
      unsigned storage, unsigned root, const char *path)
{
   struct retro_save_item it = clean_item(id);
   it.label        = label;
   it.storage      = storage;
   it.root         = root;
   it.path         = path;
   it.segments     = NULL;
   it.num_segments = 0;
   return it;
}

static void test_redirect(void)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[10];
   struct save_items_paths p = plain_paths();
   const struct retro_save_issue *issues;
   const save_items_set_t *kept_set;
   int marker1 = 1;
   int marker2 = 2;

   /* 1. Only non-left_out CORE_FILE/CORE_FOLDER under SYSTEM_DIR, CONTENT_DIR,
    * and ABSOLUTE are redirected when @dir != NULL. */
   save_items_clear();
   reset_redirect_mocks();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   items[0] = core_item("sys_f", "Sys Card", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "card.bin");
   items[1] = core_item("cnt_d", "Content Dir", RETRO_SAVE_STORAGE_CORE_FOLDER,
         RETRO_SAVE_ROOT_CONTENT_DIR, "vmu");
   items[2] = core_item("abs_f", "Abs File", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_ABSOLUTE, "/opt/shared/ini.cfg");
   items[3] = core_item("sav_f", "Save Dir File", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SAVE_DIR, "in_save.bin");
   items[4] = clean_item("buf");
   items[4].path = "srm";
   items[5] = core_item("ext_f", NULL, RETRO_SAVE_STORAGE_EXTERNAL,
         RETRO_SAVE_ROOT_ABSOLUTE, "/ext/x.bin");
   items[6] = core_item("nop_f", NULL, RETRO_SAVE_STORAGE_NOT_PERSISTED,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "tmp.bin");
   items[7] = core_item("in_c", NULL, RETRO_SAVE_STORAGE_IN_CONTENT,
         RETRO_SAVE_ROOT_CONTENT_FILE, NULL);
   items[8] = core_item("bad_core", "Bad", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, NULL);
   iface_of(&iface, items, 9);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(cur()->items[8].left_out);

   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   assert(redir_calls == 3);
   assert(redir_calls_log[0].item == 0
         && !strcmp(redir_calls_log[0].path, "/saves/.netplay/card.bin"));
   assert(redir_calls_log[1].item == 1
         && !strcmp(redir_calls_log[1].path, "/saves/.netplay/vmu"));
   assert(redir_calls_log[2].item == 2
         && !strcmp(redir_calls_log[2].path, "/saves/.netplay/ini.cfg"));
   assert(!strcmp(cur()->items[0].redirect, "/saves/.netplay/card.bin"));
   assert(!strcmp(cur()->items[1].redirect, "/saves/.netplay/vmu"));
   assert(!strcmp(cur()->items[2].redirect, "/saves/.netplay/ini.cfg"));
   assert(!cur()->items[3].redirect && !cur()->items[4].redirect
         && !cur()->items[5].redirect && !cur()->items[6].redirect
         && !cur()->items[7].redirect && !cur()->items[8].redirect);
   assert(redir_warned_calls == 0);
   assert(!strcmp(save_items_state_get_ptr()->redirect_dir, "/saves/.netplay"));
   assert(!save_items_state_get_ptr()->redirect_saves_off);

   /* 2. Carry-over on re-registration with same id & same path: not re-asked;
    * newly added or moved items are redirected by save_items_redirect_new(). */
   reset_redirect_mocks();
   items[1].path = "vmu2";
   items[9] = core_item("late_f", "Late File", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "late.sav");
   iface_of(&iface, items, 10);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(!strcmp(cur()->items[0].redirect, "/saves/.netplay/card.bin"));
   assert(!cur()->items[1].redirect);
   assert(!strcmp(cur()->items[2].redirect, "/saves/.netplay/ini.cfg"));
   save_items_redirect_new(redirect_warn_cb, &marker2);
   assert(redir_calls == 2);
   assert(redir_calls_log[0].item == 1
         && !strcmp(redir_calls_log[0].path, "/saves/.netplay/vmu2"));
   assert(redir_calls_log[1].item == 9
         && !strcmp(redir_calls_log[1].path, "/saves/.netplay/late.sav"));
   assert(!strcmp(cur()->items[1].redirect, "/saves/.netplay/vmu2"));
   assert(!strcmp(cur()->items[9].redirect, "/saves/.netplay/late.sav"));
   assert(redir_warned_calls == 0);

   /* 3. Review Focus #1: SET inside redirect() is refused and records finding. */
   save_items_clear();
   reset_redirect_mocks();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   items[0] = core_item("sys_f", "Sys Card", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "card.bin");
   iface_of(&iface, items, 1);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   kept_set                = cur();
   redir_call_can_register = true;
   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   assert(!redir_can_register_ret);
   assert(cur() == kept_set);
   assert(fi.get_issues(&issues) == 1);
   assert(issues[0].verdict == RETRO_SAVE_VERDICT_REFUSED);
   assert(strstr(issues[0].text, "redirect()"));

   /* 4. REFUSED, FAILED, and NULL redirect callback invoke cb once with
    * label ? label : id, and do not re-warn on same id + path. */
   save_items_clear();
   reset_redirect_mocks();
   items[0] = core_item("id_refused", "Refused Card",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SYSTEM_DIR, "a.bin");
   items[1] = core_item("id_failed", NULL,
         RETRO_SAVE_STORAGE_CORE_FOLDER, RETRO_SAVE_ROOT_CONTENT_DIR, "bdir");
   iface_of(&iface, items, 2);
   iface.redirect     = mock_redirect;
   redir_refuse_item[0] = true;
   redir_fail_item[1]   = true;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   assert(redir_calls == 2);
   assert(!cur()->items[0].redirect && !cur()->items[1].redirect);
   assert(redir_warned_calls == 2);
   assert(!strcmp(redir_warned_labels[0], "Refused Card"));
   assert(!strcmp(redir_warned_labels[1], "id_failed"));
   assert(redir_warned_last_user == &marker1);

   /* Re-register same id + path: already warned once this session. */
   reset_redirect_mocks();
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_new(redirect_warn_cb, &marker1);
   assert(redir_calls == 0);
   assert(redir_warned_calls == 0);

   /* iface.redirect == NULL warns once for redirectable items only. */
   save_items_clear();
   reset_redirect_mocks();
   items[0] = core_item("sys_nil", "No Redirect",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SYSTEM_DIR, "a.bin");
   items[1] = core_item("sav_nil", "In Save Dir",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SAVE_DIR, "b.bin");
   iface_of(&iface, items, 2);
   iface.redirect = NULL;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker2);
   assert(redir_warned_calls == 1);
   assert(!strcmp(redir_warned_labels[0], "No Redirect"));
   assert(redir_warned_last_user == &marker2);

   /* 5. Part A11 (@dir == NULL, @saves_off == true): every non-left_out
    * CORE_FILE/CORE_FOLDER including SAVE_DIR warns once, redirect not called. */
   save_items_clear();
   reset_redirect_mocks();
   items[0] = core_item("sys_a11", "Sys A11",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SYSTEM_DIR, "a.bin");
   items[1] = core_item("sav_a11", "SaveDir A11",
         RETRO_SAVE_STORAGE_CORE_FOLDER, RETRO_SAVE_ROOT_SAVE_DIR, "dir");
   items[2] = core_item("bad_a11", "LeftOut A11",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SAVE_DIR, NULL);
   items[3] = clean_item("buf_a11");
   items[3].path = "srm";
   iface_of(&iface, items, 4);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(cur()->items[2].left_out);
   save_items_redirect_session(NULL, true, redirect_warn_cb, &marker1);
   assert(redir_calls == 0);
   assert(!save_items_state_get_ptr()->redirect_dir);
   assert(save_items_state_get_ptr()->redirect_saves_off);
   assert(redir_warned_calls == 2);
   assert(!strcmp(redir_warned_labels[0], "Sys A11"));
   assert(!strcmp(redir_warned_labels[1], "SaveDir A11"));

   /* Late registration under saves_off warns on new item, not old ones. */
   reset_redirect_mocks();
   items[4] = core_item("late_a11", NULL,
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SAVE_DIR, "c.bin");
   iface_of(&iface, items, 5);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_new(redirect_warn_cb, &marker2);
   assert(redir_calls == 0);
   assert(redir_warned_calls == 1);
   assert(!strcmp(redir_warned_labels[0], "late_a11"));

   /* 6. Read-only instance never calls redirect (libretro.h:4082-4083). */
   save_items_clear();
   reset_redirect_mocks();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_READ_ONLY, RETRO_SAVE_COMPRESSION_OFF));
   items[0] = core_item("ro_sys", "RO Sys",
         RETRO_SAVE_STORAGE_CORE_FILE, RETRO_SAVE_ROOT_SYSTEM_DIR, "card.bin");
   iface_of(&iface, items, 1);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   assert(redir_calls == 0);
   assert(!cur()->items[0].redirect);
   assert(redir_warned_calls == 0);

   /* 7. Clearing redirect state via session(NULL, false) and save_items_clear(). */
   save_items_clear();
   reset_redirect_mocks();
   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   assert(save_items_state_get_ptr()->redirect_dir != NULL);
   save_items_redirect_session(NULL, false, NULL, NULL);
   assert(!save_items_state_get_ptr()->redirect_dir);
   assert(!save_items_state_get_ptr()->redirect_saves_off);

   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker1);
   save_items_clear();
   assert(!save_items_state_get_ptr()->redirect_dir);
   assert(!save_items_state_get_ptr()->redirect_saves_off);

   save_items_redirect_session(NULL, true, redirect_warn_cb, &marker1);
   save_items_clear();
   assert(!save_items_state_get_ptr()->redirect_dir);
   assert(!save_items_state_get_ptr()->redirect_saves_off);
}

static void test_redirect_basename_collision(void)
{
   struct retro_save_interface iface;
   struct retro_save_item items[9];
   struct save_items_paths p = plain_paths();
   char long_src[NAME_MAX_LENGTH + 32];
   char long_src2[NAME_MAX_LENGTH + 32];
   int marker = 1;
   size_t n;

   save_items_clear();
   reset_redirect_mocks();

   /* Review Focus #4: distinct items sharing basename under @dir get
    * unique destinations (<dir>/card.bin, <dir>/card-2.bin, etc.). */
   items[0] = core_item("c1", "Card A", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "dirA/card.bin");
   items[1] = core_item("c2", "Card B", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "dirB/card.bin");
   items[2] = core_item("c3", "Card C", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_CONTENT_DIR, "dirC/CARD.BIN");
   items[3] = core_item("n1", "NVRAM A", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "dirA/nvram");
   items[4] = core_item("n2", "NVRAM B", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "dirB/nvram");
   items[5] = core_item("d1", "Trailing dot", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_ABSOLUTE, "/tmp/abs.");
   items[6] = core_item("d2", "Trailing space", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_ABSOLUTE, "/tmp/abs ");
   strcpy(long_src, "/tmp/");
   memset(long_src + 5, 'a', NAME_MAX_LENGTH + 8);
   strcpy(long_src + 5 + NAME_MAX_LENGTH + 8, ".bin");
   strcpy(long_src2, "/opt/");
   memcpy(long_src2 + 5, long_src + 5, NAME_MAX_LENGTH + 13);
   items[7] = core_item("l1", "Long 1", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_ABSOLUTE, long_src);
   items[8] = core_item("l2", "Long 2", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_ABSOLUTE, long_src2);
   iface_of(&iface, items, 9);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   save_items_redirect_session("/saves/.netplay", false,
         redirect_warn_cb, &marker);
   assert(redir_calls == 9);
   assert(!strcmp(cur()->items[0].redirect, "/saves/.netplay/card.bin"));
   assert(!strcmp(cur()->items[1].redirect, "/saves/.netplay/card-2.bin"));
   assert(!strcmp(cur()->items[2].redirect, "/saves/.netplay/CARD-3.BIN"));
   assert(!strcmp(cur()->items[3].redirect, "/saves/.netplay/nvram"));
   assert(!strcmp(cur()->items[4].redirect, "/saves/.netplay/nvram-2"));
   assert(cur()->items[5].redirect != NULL);
   assert(cur()->items[6].redirect != NULL);
   assert(strcmp(cur()->items[5].redirect, cur()->items[6].redirect) != 0);
   n = strlen("/saves/.netplay/");
   assert(cur()->items[5].redirect[strlen(cur()->items[5].redirect) - 1] != '.');
   assert(cur()->items[6].redirect[strlen(cur()->items[6].redirect) - 1] != ' ');
   assert(strlen(cur()->items[7].redirect + n) < NAME_MAX_LENGTH);
   assert(strlen(cur()->items[8].redirect + n) < NAME_MAX_LENGTH);
   assert(strcmp(cur()->items[7].redirect, cur()->items[8].redirect) != 0);
   assert(redir_warned_calls == 0);

   /* Late-registered colliding item avoids already-assigned redirects. */
   reset_redirect_mocks();
   items[8] = core_item("c4", "Card D", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "dirD/card.bin");
   iface_of(&iface, items, 9);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_new(redirect_warn_cb, &marker);
   assert(redir_calls == 1);
   assert(!strcmp(cur()->items[8].redirect, "/saves/.netplay/card-4.bin"));

   /* Windows backslash dir and backslash other->path collision check. */
   save_items_clear();
   reset_redirect_mocks();
   p.savefile_dir = "C:\\saves\\snes\\.netplay";
   items[0] = clean_item("win_buf");
   items[0].root = RETRO_SAVE_ROOT_ABSOLUTE;
   items[0].path = "C:\\saves\\snes\\.netplay\\card.bin";
   items[1] = core_item("win_sav", "Save Dir", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SAVE_DIR, "save.bin");
   items[2] = core_item("win_c1", "Sys Card", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "card.bin");
   items[3] = core_item("win_c2", "Sys Save", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_SYSTEM_DIR, "sub/SAVE.BIN");
   items[4] = core_item("win_ok", "Other", RETRO_SAVE_STORAGE_CORE_FILE,
         RETRO_SAVE_ROOT_CONTENT_DIR, "other.bin");
   iface_of(&iface, items, 5);
   iface.redirect = mock_redirect;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   save_items_redirect_session("C:\\saves\\snes\\.netplay", false,
         redirect_warn_cb, &marker);
   assert(redir_calls == 3);
   assert(!cur()->items[0].redirect && !cur()->items[1].redirect);
   assert(!strcmp(cur()->items[2].redirect,
            "C:\\saves\\snes\\.netplay\\card-2.bin"));
   assert(!strcmp(cur()->items[3].redirect,
            "C:\\saves\\snes\\.netplay\\SAVE-2.BIN"));
   assert(!strcmp(cur()->items[4].redirect,
            "C:\\saves\\snes\\.netplay\\other.bin"));

   /* Empty label falls back to item.id; tiny max_name (< 4) respects dst_len. */
   {
      char tight_dir[PATH_MAX_LENGTH];
      size_t prefix_len = PATH_MAX_LENGTH - 4;
      save_items_clear();
      reset_redirect_mocks();
      memset(tight_dir, 'x', prefix_len);
      tight_dir[0]          = '/';
      tight_dir[prefix_len] = '\0';
      items[0] = core_item("empty_lbl", "", RETRO_SAVE_STORAGE_CORE_FILE,
            RETRO_SAVE_ROOT_ABSOLUTE, "/tmp/. a");
      iface_of(&iface, items, 1);
      iface.redirect    = mock_redirect;
      redir_fail_item[0] = true;
      assert(save_items_register(&iface, &p));
      save_items_drop_previous();
      save_items_redirect_session(tight_dir, false, redirect_warn_cb, &marker);
      assert(redir_calls == 1);
      assert(strlen(redir_calls_log[0].path) == prefix_len + 3);
      assert(!strcmp(redir_calls_log[0].path + prefix_len, "/sa"));
      assert(redir_warned_calls == 1);
      assert(!strcmp(redir_warned_labels[0], "empty_lbl"));
   }

   save_items_clear();
}

static void test_compare(void)
{
   static const char *const valid_tags[] = {
      "nes:wram",
      "nes:wram+n163",
      "desmume:dsv",
      "psx:card",
      "mupen64plus:srm",
      "mame2003-plus:hi.v2"
   };
   static const char *const invalid_tags[] = {
      NULL,
      "",
      "nes",
      "nes:",
      ":wram",
      "nes:wram+",
      "nes:+wram",
      "nes:wram++n163",
      "nes:wram:x",
      "nes:w ram",
      "nes/x:wram",
      "nes:wram/../x"
   };
   static const char *const accepts[] = {
      "psx:card",
      "nes:wram",
      "bad tag",
      "nes",
      NULL
   };
   static const char *const accepts_plus[] = {
      "nes:wram+n163",
      NULL
   };
   static const char *const acc_valid[] = {
      "nes:wram",
      NULL
   };
   static const char *const acc_mixed[] = {
      "psx:card",
      "bad tag",
      NULL
   };
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   const struct retro_save_issue *issues = NULL;
   unsigned i, n;
   bool saw_fmt = false;
   bool saw_acc = false;

   for (i = 0; i < sizeof(valid_tags) / sizeof(valid_tags[0]); i++)
      assert(save_items_tag_valid(valid_tags[i]));
   for (i = 0; i < sizeof(invalid_tags) / sizeof(invalid_tags[0]); i++)
      assert(!save_items_tag_valid(invalid_tags[i]));

   /* Exact & versions. */
   assert(save_items_compare("nes:wram+n163", 0, "nes:wram+n163", 0, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("vj:mt", 2, "vj:mt", 0, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("vj:mt", 0, "vj:mt", 2, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("vj:mt", 2, "vj:mt", 2, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("vj:mt", 1, "vj:mt", 2, NULL)
         == SAVE_ITEMS_COMPARE_UNKNOWN);

   /* Strict +<memory> prefix matches (both directions; versions ignored). */
   assert(save_items_compare("nes:wram", 0, "nes:wram+n163", 0, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:wram+n163", 0, "nes:wram", 0, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:wram", 1, "nes:wram+n163", 2, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:wram+n163", 2, "nes:wram", 1, NULL)
         == SAVE_ITEMS_COMPARE_VERIFIED);

   /* accepts[] exact, prefix (both directions), without to, skipping malformed. */
   assert(save_items_compare("psx:card", 0, "pcsx:mcr", 0, accepts)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("psx:card", 0, NULL, 0, accepts)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:wram+n163", 0, "other:sav", 0, accepts)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:wram", 0, "other:sav", 0, accepts_plus)
         == SAVE_ITEMS_COMPARE_VERIFIED);
   assert(save_items_compare("nes:other", 0, "other:sav", 0, accepts)
         == SAVE_ITEMS_COMPARE_MISMATCH);

   /* Known mismatch. */
   assert(save_items_compare("desmume:dsv", 0, "melonds:sav", 0, accepts)
         == SAVE_ITEMS_COMPARE_MISMATCH);
   assert(save_items_compare("nes:wram+n163", 0, "nes:wram+mmc5", 0, NULL)
         == SAVE_ITEMS_COMPARE_MISMATCH);
   assert(save_items_compare("nes:wram", 0, "nes:wram2", 0, NULL)
         == SAVE_ITEMS_COMPARE_MISMATCH);

   /* Unknown (missing or malformed tags never mismatch). */
   assert(save_items_compare(NULL, 0, "nes:wram", 0, accepts)
         == SAVE_ITEMS_COMPARE_UNKNOWN);
   assert(save_items_compare("nes:wram", 0, NULL, 0, NULL)
         == SAVE_ITEMS_COMPARE_UNKNOWN);
   assert(save_items_compare("desmume:dsv", 0, NULL, 0, accepts)
         == SAVE_ITEMS_COMPARE_UNKNOWN);
   assert(save_items_compare("bad tag", 0, "bad tag", 0, accepts)
         == SAVE_ITEMS_COMPARE_UNKNOWN);
   assert(save_items_compare("nes:wram", 0, "not a tag", 0, NULL)
         == SAVE_ITEMS_COMPARE_UNKNOWN);

   /* Registration stripping + structured get_issues findings. */
   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   items[0]               = clean_item("a");
   items[0].format        = "nes:wram+n163";
   items[0].accepts       = acc_valid;
   items[1]               = clean_item("b");
   items[1].path          = "rtc";
   items[1].legacy_memory = RETRO_MEMORY_RTC;
   items[1].format        = "not a tag";
   items[1].accepts       = acc_mixed;
   iface_of(&iface, items, 2);

   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(!cur()->items[1].left_out);
   assert(cur()->items[0].item.format
         && !strcmp(cur()->items[0].item.format, "nes:wram+n163"));
   assert(cur()->items[0].item.accepts && cur()->items[0].item.accepts[0]
         && !strcmp(cur()->items[0].item.accepts[0], "nes:wram")
         && !cur()->items[0].item.accepts[1]);
   assert(!cur()->items[1].item.format);
   assert(cur()->items[1].item.accepts && cur()->items[1].item.accepts[0]
         && !strcmp(cur()->items[1].item.accepts[0], "psx:card")
         && !cur()->items[1].item.accepts[1]);

   n = fi.get_issues(&issues);
   assert(n == 2);
   for (i = 0; i < n; i++)
   {
      assert(issues[i].item == 1);
      assert(issues[i].verdict == RETRO_SAVE_VERDICT_IGNORED);
      if (issues[i].field == RETRO_SAVE_FIELD_FORMAT)
         saw_fmt = true;
      else if (issues[i].field == RETRO_SAVE_FIELD_ACCEPTS)
         saw_acc = true;
   }
   assert(saw_fmt && saw_acc);

   /* Give item 1 a valid format, then change it to a malformed tag and
    * verify save_items_find_format_changes() sees NULL (no extra finding). */
   items[1].format  = "nes:wram";
   items[1].accepts = NULL;
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(fi.get_issues(&issues) == 0);
   assert(cur()->items[1].item.format
         && !strcmp(cur()->items[1].item.format, "nes:wram"));

   items[1].format = "bad tag";
   iface_of(&iface, items, 2);
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(cur()->items[1].prev == 1);
   assert(!cur()->items[1].item.format);
   n = fi.get_issues(&issues);
   assert(n == 1);
   assert(issues[0].item == 1);
   assert(issues[0].field == RETRO_SAVE_FIELD_FORMAT);
   assert(issues[0].verdict == RETRO_SAVE_VERDICT_IGNORED);

   save_items_clear();
}

/* Mock container & callbacks for test_entries(). */
struct ent_wide_entry
{
   struct retro_save_entry e;
   uint64_t later;
};

static struct ent_wide_entry ent_box[2];
static const struct retro_save_entry *ent_list_ptr;
static unsigned ent_box_count;
static unsigned ent_list_calls;
static unsigned ent_list_answer;
static unsigned ent_icon_calls;
static bool ent_icon_ok;
static struct retro_save_icon ent_icon_val;
static uint32_t ent_icon_pixels[4];
static unsigned ent_remove_calls;
static unsigned ent_remove_answer;
static char ent_removed[16];
static unsigned ent_begin_calls;
static void *ent_begin_ret;
static unsigned ent_begin_why;
static bool ent_begin_custom;
static unsigned ent_end_calls;
static int ent_end_commit;
static unsigned ent_end_answer;
static unsigned ent_step_answer;
static unsigned ent_stall_steps;
static unsigned ent_export_count;
static char ent_export_names[8][32];
static const unsigned char *ent_export_data[8];
static size_t ent_export_size[8];
static size_t ent_export_chunk;
static unsigned ent_import_files;
static char ent_import_name[4][32];
static unsigned char *ent_import_got[4];
static size_t ent_import_cap[4];
static size_t ent_import_len[4];
static unsigned ent_import_answer;
static unsigned ent_import_marks;
static unsigned ent_import_end_pending;
static unsigned ent_import_early_done;
static unsigned ent_xop_file;
static size_t ent_xop_off;
static unsigned ent_xfer_calls;
static char ent_xfer_id[32];
static unsigned ent_xfer_kind;
static unsigned ent_xfer_result;
static unsigned ent_xfer_files;
static char ent_xfer_name[8][32];
static unsigned char *ent_xfer_data[8];
static size_t ent_xfer_size[8];
static struct retro_save_entry_interface ent_iface;
static struct retro_save_item ent_items[3];
static struct retro_save_frontend_interface ent_fi;
static struct retro_save_frontend_interface ent_fi_sec;
static struct retro_save_frontend_interface ent_fi_ro;
static int ent_reenter_kind;
static bool ent_reenter_saw;

static void ent_check_reenter(int kind)
{
   if (ent_reenter_kind == kind)
      ent_reenter_saw = save_items_can_register();
}

static unsigned RETRO_CALLCONV ent_list_cb(unsigned item,
      const struct retro_save_entry **entries, unsigned *count)
{
   (void)item;
   ent_list_calls++;
   ent_check_reenter(1);
   if (ent_list_answer != RETRO_SAVE_RESULT_DONE)
      return ent_list_answer;
   *entries = ent_list_ptr;
   *count   = ent_box_count;
   return RETRO_SAVE_RESULT_DONE;
}

static bool RETRO_CALLCONV ent_icon_cb(unsigned item, const char *handle,
      struct retro_save_icon *icon)
{
   (void)item;
   (void)handle;
   ent_icon_calls++;
   ent_check_reenter(2);
   *icon = ent_icon_val;
   return ent_icon_ok;
}

static unsigned RETRO_CALLCONV ent_remove_cb(unsigned item,
      const char *handle)
{
   (void)item;
   ent_remove_calls++;
   ent_check_reenter(3);
   strlcpy(ent_removed, handle, sizeof(ent_removed));
   return ent_remove_answer;
}

static void *RETRO_CALLCONV ent_export_begin_cb(unsigned item,
      const char *handle, const char *format, unsigned *result)
{
   (void)item;
   ent_begin_calls++;
   ent_check_reenter(4);
   if (ent_begin_custom)
   {
      *result = ent_begin_why;
      return ent_begin_ret;
   }
   if (!strcmp(handle, "h0"))
   {
      *result = RETRO_SAVE_RESULT_PROTECTED;
      return NULL;
   }
   if (!format || strcmp(format, "vms+vmi"))
   {
      *result = RETRO_SAVE_RESULT_UNSUPPORTED;
      return NULL;
   }
   ent_xop_file = 0;
   ent_xop_off  = 0;
   return &ent_xop_file;
}

static bool RETRO_CALLCONV ent_export_file_cb(void *op, unsigned file,
      char *name, size_t len)
{
   (void)op;
   ent_check_reenter(5);
   if (file >= ent_export_count)
      return false;
   if (file < 8)
      strlcpy(name, ent_export_names[file], len);
   else
      snprintf(name, len, "f%u.bin", file);
   ent_xop_file = file;
   ent_xop_off  = 0;
   return true;
}

static unsigned RETRO_CALLCONV ent_export_step_cb(void *op, void *buf,
      size_t max_bytes, size_t *written)
{
   size_t total = ent_xop_file < 8 ? ent_export_size[ent_xop_file] : 0;
   size_t n     = total - ent_xop_off;
   (void)op;
   ent_check_reenter(6);
   *written = 0;
   if (ent_stall_steps)
   {
      ent_stall_steps--;
      return RETRO_SAVE_RESULT_PENDING;
   }
   if (ent_step_answer != RETRO_SAVE_RESULT_DONE)
      return ent_step_answer;
   if (n > ent_export_chunk)
      n = ent_export_chunk;
   if (n > max_bytes)
      n = max_bytes;
   if (n && ent_xop_file < 8 && ent_export_data[ent_xop_file])
      memcpy(buf, ent_export_data[ent_xop_file] + ent_xop_off, n);
   ent_xop_off += n;
   *written     = n;
   return ent_xop_off < total
      ? RETRO_SAVE_RESULT_PENDING : RETRO_SAVE_RESULT_DONE;
}

static void *RETRO_CALLCONV ent_import_begin_cb(unsigned item,
      const char *format, const char *name_hint, unsigned *result)
{
   unsigned i;
   (void)item;
   (void)format;
   (void)name_hint;
   ent_begin_calls++;
   ent_check_reenter(7);
   if (ent_begin_custom)
   {
      *result = ent_begin_why;
      return ent_begin_ret;
   }
   ent_import_files = 0;
   for (i = 0; i < 4; i++)
      ent_import_len[i] = 0;
   return &ent_xop_file;
}

static unsigned RETRO_CALLCONV ent_import_file_cb(void *op, unsigned file,
      const char *name)
{
   (void)op;
   ent_check_reenter(8);
   if (file >= 4)
      return RETRO_SAVE_RESULT_BAD_FORMAT;
   strlcpy(ent_import_name[file], name, sizeof(ent_import_name[file]));
   ent_xop_file = file;
   ent_import_files++;
   return RETRO_SAVE_RESULT_DONE;
}

static unsigned RETRO_CALLCONV ent_import_step_cb(void *op, const void *buf,
      size_t len)
{
   (void)op;
   ent_check_reenter(9);
   if (!len)
   {
      ent_import_marks++;
      if (ent_import_end_pending)
      {
         ent_import_end_pending--;
         return RETRO_SAVE_RESULT_PENDING;
      }
      return RETRO_SAVE_RESULT_DONE;
   }
   if (ent_import_early_done)
   {
      ent_import_early_done--;
      return RETRO_SAVE_RESULT_DONE;
   }
   if (ent_import_len[ent_xop_file] + len > ent_import_cap[ent_xop_file])
      return RETRO_SAVE_RESULT_NO_SPACE;
   memcpy(ent_import_got[ent_xop_file] + ent_import_len[ent_xop_file],
         buf, len);
   ent_import_len[ent_xop_file] += len;
   return ent_import_answer;
}

static unsigned RETRO_CALLCONV ent_transfer_end_cb(void *op, bool commit)
{
   (void)op;
   ent_end_calls++;
   ent_check_reenter(10);
   ent_end_commit = commit;
   return ent_end_answer;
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
   for (i = 0; i < num_files && i < 8; i++)
   {
      free(ent_xfer_data[i]);
      ent_xfer_data[i] = NULL;
      ent_xfer_size[i] = files[i].size;
      strlcpy(ent_xfer_name[i], files[i].name, sizeof(ent_xfer_name[i]));
      if (files[i].size)
      {
         ent_xfer_data[i] = (unsigned char*)malloc(files[i].size);
         assert(ent_xfer_data[i]);
         memcpy(ent_xfer_data[i], files[i].data, files[i].size);
      }
   }
}

static void ent_run_steps(void)
{
   unsigned n = 0;
   while (save_items_transfer_step())
      assert(++n < 10000);
}

static void ent_box_fill(void)
{
   memset(ent_box, 0, sizeof(ent_box));
   ent_box[0].e.handle    = "h0";
   ent_box[0].e.title     = "Alpha";
   ent_box[0].e.kind      = RETRO_SAVE_ENTRY_KIND_SYSTEM;
   ent_box[0].later       = 0xdeadbeef;
   ent_box[1].e.handle    = "h1";
   ent_box[1].e.title     = "Beta";
   ent_box[1].e.game_id   = "serial:T-1234";
   ent_box[1].e.mtime     = -1;
   ent_box[1].e.kind      = RETRO_SAVE_ENTRY_KIND_MANUAL;
   ent_box[1].e.num_files = 2;
   ent_list_ptr           = &ent_box[0].e;
   ent_box_count          = 2;
}

static void ent_register(bool with_entries)
{
   struct retro_save_interface iface;
   struct save_items_paths p = plain_paths();
   iface_of(&iface, ent_items, 3);
   iface.entries = with_entries ? &ent_iface : NULL;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
}

static void ent_start(bool negotiate)
{
   save_items_clear();
   ent_box_fill();
   header_fill_frontend(&ent_fi_sec);
   assert(save_items_get_frontend_interface(&ent_fi_sec,
         RETRO_SAVE_INSTANCE_SECONDARY, RETRO_SAVE_COMPRESSION_OFF));
   header_fill_frontend(&ent_fi_ro);
   assert(save_items_get_frontend_interface(&ent_fi_ro,
         RETRO_SAVE_INSTANCE_READ_ONLY, RETRO_SAVE_COMPRESSION_OFF));
   /* Register primary last so save_items_st.read_only stays false. */
   header_fill_frontend(&ent_fi);
   if (!negotiate)
      ent_fi.features = RETRO_SAVE_FEATURE_REQUESTS | RETRO_SAVE_FEATURE_EVENTS;
   assert(save_items_get_frontend_interface(&ent_fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   ent_items[0]               = item_named("box");
   ent_items[0].storage       = RETRO_SAVE_STORAGE_CORE_FILE;
   ent_items[0].root          = RETRO_SAVE_ROOT_SAVE_DIR;
   ent_items[0].path          = "box.bin";
   ent_items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   ent_items[1]               = clean_item("srm");
   ent_items[2]               = clean_item("bad");
   ent_items[2].segments      = NULL;

   memset(&ent_iface, 0, sizeof(ent_iface));
   ent_iface.interface_version = 1;
   ent_iface.entry_size        = sizeof(struct ent_wide_entry);
   ent_iface.list              = ent_list_cb;
   ent_iface.get_icon          = ent_icon_cb;
   ent_iface.export_begin      = ent_export_begin_cb;
   ent_iface.export_file       = ent_export_file_cb;
   ent_iface.export_step       = ent_export_step_cb;
   ent_iface.import_begin      = ent_import_begin_cb;
   ent_iface.import_file       = ent_import_file_cb;
   ent_iface.import_step       = ent_import_step_cb;
   ent_iface.transfer_end      = ent_transfer_end_cb;
   ent_iface.remove            = ent_remove_cb;

   ent_list_answer        = RETRO_SAVE_RESULT_DONE;
   ent_icon_ok            = true;
   ent_icon_val.pixels    = ent_icon_pixels;
   ent_icon_val.width     = 2;
   ent_icon_val.height    = 2;
   ent_icon_val.frames    = 1;
   ent_icon_val.frame_ms  = 0;
   ent_remove_answer      = RETRO_SAVE_RESULT_DONE;
   ent_begin_custom       = false;
   ent_begin_ret          = NULL;
   ent_begin_why          = RETRO_SAVE_RESULT_REFUSED;
   ent_step_answer        = RETRO_SAVE_RESULT_DONE;
   ent_import_answer      = RETRO_SAVE_RESULT_PENDING;
   ent_end_answer         = RETRO_SAVE_RESULT_DONE;
   ent_stall_steps        = 0;
   ent_export_chunk       = SAVE_ITEMS_TRANSFER_CHUNK;
   ent_export_count       = 2;
   ent_import_marks       = 0;
   ent_import_end_pending = 0;
   ent_import_early_done  = 0;
   ent_list_calls         = 0;
   ent_icon_calls         = 0;
   ent_remove_calls       = 0;
   ent_begin_calls        = 0;
   ent_end_calls          = 0;
   ent_xfer_calls         = 0;
   ent_reenter_kind       = 0;
   ent_reenter_saw        = true;
   ent_register(true);
}

static void expect_entry_issue(struct retro_save_interface *iface,
      const struct retro_save_frontend_interface *fi,
      const struct save_items_paths *p)
{
   const struct retro_save_issue *issues = NULL;
   unsigned i, n;
   bool saw = false;
   assert(!save_items_register(iface, p));
   save_items_drop_previous();
   n = fi->get_issues(&issues);
   assert(n >= 1);
   for (i = 0; i < n; i++)
      if (     issues[i].item == RETRO_SAVE_ISSUE_NO_ITEM
            && issues[i].field == RETRO_SAVE_FIELD_ENTRIES
            && issues[i].verdict == RETRO_SAVE_VERDICT_REFUSED)
         saw = true;
   assert(saw);
}

static void test_entries(void)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_entry_interface full;
   struct retro_save_entry_interface e_if;
   struct retro_save_item items[1];
   struct save_items_paths p = plain_paths();
   const struct retro_save_entry *e = NULL;
   struct retro_save_icon icon;
   unsigned n = 0;
   unsigned k;
   unsigned char *packed;
   size_t v1;
   unsigned char *big_a;
   unsigned char *big_b;
   unsigned char *imp_buf0;
   unsigned char *imp_buf1;
   save_items_file_t imp_files[2];

   /* 1. Negotiation & save_items_can_entries(). */
   ent_start(false);
   assert(!save_items_can_entries());
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(ent_list_calls == 0);
   ent_start(true);
   assert(save_items_can_entries());
   ent_register(false);
   assert(!save_items_can_entries());

   /* 2. Validation findings in save_items_check_call() via fi.get_issues. */
   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   items[0] = item_named("srm");
   iface_of(&iface, items, 1);
   full          = *iface.entries;
   iface.entries = &e_if;

   e_if                   = full;
   e_if.interface_version = 0;
   expect_entry_issue(&iface, &fi, &p);

   e_if            = full;
   e_if.entry_size = SAVE_ITEMS_ENTRY_MIN_SIZE - 1;
   expect_entry_issue(&iface, &fi, &p);

   e_if            = full;
   e_if.entry_size = SAVE_ITEMS_ENTRY_MAX_SIZE + 1;
   expect_entry_issue(&iface, &fi, &p);

   e_if      = full;
   e_if.list = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if             = full;
   e_if.export_file = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if             = full;
   e_if.export_step = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if              = full;
   e_if.import_begin = NULL;
   e_if.transfer_end = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if             = full;
   e_if.import_file = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if             = full;
   e_if.import_step = NULL;
   expect_entry_issue(&iface, &fi, &p);

   e_if              = full;
   e_if.export_begin = NULL;
   e_if.transfer_end = NULL;
   expect_entry_issue(&iface, &fi, &p);

   /* Minimal interface with list alone succeeds. */
   memset(&e_if, 0, sizeof(e_if));
   e_if.interface_version = 1;
   e_if.entry_size        = SAVE_ITEMS_ENTRY_MIN_SIZE;
   e_if.list              = full.list;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();

   /* 3. Packed v1 entry_size (ASan OOB guard). */
   ent_start(true);
   v1     = SAVE_ITEMS_ENTRY_MIN_SIZE;
   packed = (unsigned char*)malloc(2 * v1);
   assert(packed);
   memset(packed, 0, 2 * v1);
   memcpy(packed, &ent_box[0].e, v1);
   memcpy(packed + v1, &ent_box[1].e, v1);
   ent_iface.entry_size = v1;
   ent_register(true);
   ent_list_ptr = (const struct retro_save_entry*)packed;
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(n == 2);
   assert(!strcmp(e[0].handle, "h0") && e[0].handle != ent_box[0].e.handle);
   assert(e[0].num_files == 1);
   assert(!strcmp(e[1].handle, "h1") && !strcmp(e[1].title, "Beta"));
   assert(!strcmp(e[1].game_id, "serial:T-1234") && !e[1].detail);
   assert(e[1].num_files == 2);
   free(packed);

   /* 4. Listing, caching, PENDING, missing handle, MAX_ENTRIES,
    *    ENTRIES_CHANGED, secondary/read-only notify, re-register carry, left_out. */
   ent_start(true);
   ent_list_answer = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_PENDING);
   assert(!e && !n && !cur()->items[0].entries_valid);
   ent_list_answer = RETRO_SAVE_RESULT_DONE;

   ent_box[1].e.handle = NULL;
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_FAILED);
   ent_box[1].e.handle = "h1";

   ent_box_count = SAVE_ITEMS_MAX_ENTRIES + 1;
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_FAILED);
   ent_box_count = 2;

   ent_list_calls = 0;
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(ent_list_calls == 1 && n == 2 && cur()->items[0].entries_valid);
   ent_box[1].e.title = "Gamma";
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(ent_list_calls == 1 && !strcmp(e[1].title, "Beta"));

   /* Secondary and read-only notify do not invalidate primary cache. */
   ent_fi_sec.notify(RETRO_SAVE_EVENT_ENTRIES_CHANGED, 0);
   ent_fi_ro.notify(RETRO_SAVE_EVENT_ENTRIES_CHANGED, 0);
   assert(cur()->items[0].entries_valid);
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(ent_list_calls == 1);

   /* Primary ENTRIES_CHANGED invalidates cache; left_out refused. */
   ent_fi.notify(RETRO_SAVE_EVENT_ENTRIES_CHANGED, 0);
   assert(!cur()->items[0].entries_valid);
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(ent_list_calls == 2 && !strcmp(e[1].title, "Gamma"));

   assert(cur()->items[2].left_out);
   assert(save_items_entries_list(2, &e, &n) == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(!save_items_entry_icon(2, 0, &icon));
   assert(save_items_entry_remove(2, 0) == RETRO_SAVE_RESULT_UNSUPPORTED);

   /* Re-registration with iface.entries carries; without drops. */
   ent_register(true);
   assert(cur()->items[0].entries_valid);
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   assert(ent_list_calls == 2 && n == 2 && !strcmp(e[1].title, "Gamma"));
   ent_register(false);
   assert(!cur()->items[0].entries && !cur()->items[0].entries_valid);
   assert(cur()->items[0].num_entries == 0);

   /* 5. Icons & removal. */
   ent_start(true);
   assert(!save_items_entry_icon(0, 1, &icon) && ent_icon_calls == 0); /* stale list */
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
   ent_icon_ok = false;
   assert(!save_items_entry_icon(0, 1, &icon) && !icon.pixels);
   ent_icon_ok = true;
   ent_icon_val.pixels = NULL;
   assert(!save_items_entry_icon(0, 1, &icon));
   ent_icon_val.pixels = ent_icon_pixels;
   ent_icon_val.width  = 0;
   assert(!save_items_entry_icon(0, 1, &icon));
   ent_icon_val.width  = 2;
   ent_icon_val.height = 0;
   assert(!save_items_entry_icon(0, 1, &icon));
   ent_icon_val.height = 2;
   ent_icon_val.frames = 0;
   assert(!save_items_entry_icon(0, 1, &icon));
   ent_icon_val.frames = 1;
   assert(save_items_entry_icon(0, 1, &icon) && icon.pixels == ent_icon_pixels);
   assert(ent_icon_calls == 6);

   assert(save_items_entry_remove(0, 0) == RETRO_SAVE_RESULT_REFUSED);
   assert(ent_remove_calls == 0);

   /* Read-only instance refuses remove without asking core. */
   assert(save_items_get_frontend_interface(&ent_fi_ro,
         RETRO_SAVE_INSTANCE_READ_ONLY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_entry_remove(0, 1) == RETRO_SAVE_RESULT_REFUSED);
   assert(ent_remove_calls == 0);
   assert(save_items_get_frontend_interface(&ent_fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   /* Normal removal calls core and invalidates entries_valid without ENTRIES_CHANGED. */
   assert(save_items_entry_remove(0, 1) == RETRO_SAVE_RESULT_DONE);
   assert(ent_remove_calls == 1 && !strcmp(ent_removed, "h1"));
   assert(!cur()->items[0].entries_valid);
   assert(save_items_entry_remove(0, 1) == RETRO_SAVE_RESULT_REFUSED);
   assert(!save_items_entry_icon(0, 1, &icon));
   assert(ent_remove_calls == 1 && ent_icon_calls == 6);

   /* 6. Export: refusals, multi-file >64 KiB + PENDING yield, transfer_end result,
    *    filename sanitization, step error. */
   ent_start(true);
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED); /* stale list */
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_REFUSED);
   assert(save_items_export(2, 0, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_UNSUPPORTED); /* left_out */
   assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);

   ent_xfer_calls = 0;
   assert(save_items_export(0, 1, "bad", ent_xfer_done)
         == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(save_items_export(0, 0, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PROTECTED);
   ent_begin_custom = true;
   ent_begin_ret    = NULL;
   ent_begin_why    = RETRO_SAVE_RESULT_REFUSED;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   ent_begin_why    = RETRO_SAVE_RESULT_DONE;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_FAILED);
   ent_begin_why    = RETRO_SAVE_RESULT_PENDING;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_FAILED);
   ent_begin_custom = false;

   /* Multi-file > 64 KiB export with a 0-byte PENDING stall. */
   big_a = (unsigned char*)malloc(70000);
   big_b = (unsigned char*)malloc(64);
   assert(big_a && big_b);
   for (k = 0; k < 70000; k++)
      big_a[k] = (unsigned char)(k * 37u + 1u);
   for (k = 0; k < 64; k++)
      big_b[k] = (unsigned char)(0xa0u + k);
   ent_export_count   = 2;
   ent_export_data[0] = big_a;
   ent_export_size[0] = 70000;
   ent_export_data[1] = big_b;
   ent_export_size[1] = 64;
   strlcpy(ent_export_names[0], "sub/dir/slot.gci", sizeof(ent_export_names[0]));
   strlcpy(ent_export_names[1], "bad:name*.gci", sizeof(ent_export_names[1]));
   ent_export_chunk   = 40000;
   ent_stall_steps    = 1;
   ent_end_answer     = RETRO_SAVE_RESULT_DONE;
   ent_xfer_calls     = 0;
   ent_end_calls      = 0;

   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED); /* busy */
   assert(ent_xfer_calls == 1);
   ent_xfer_calls = 0;

   /* Step 1 starts file 0, step 2 hits 0-byte stall and returns false to yield. */
   assert(save_items_transfer_step());
   assert(!save_items_transfer_step());
   ent_run_steps();
   assert(ent_xfer_calls == 1 && !strcmp(ent_xfer_id, "box"));
   assert(ent_xfer_kind == SAVE_ITEMS_EXPORT);
   assert(ent_xfer_result == RETRO_SAVE_RESULT_DONE && ent_xfer_files == 2);
   assert(ent_end_calls == 1 && ent_end_commit);
   assert(!strcmp(ent_xfer_name[0], "slot.gci"));
   assert(!strcmp(ent_xfer_name[1], "badname.gci"));
   assert(ent_xfer_size[0] == 70000 && !memcmp(ent_xfer_data[0], big_a, 70000));
   assert(ent_xfer_size[1] == 64 && !memcmp(ent_xfer_data[1], big_b, 64));

   /* Filename sanitization fallback cases and transfer_end(true) answer propagation. */
   ent_export_count   = 7;
   for (k = 0; k < 7; k++)
   {
      ent_export_data[k] = big_b;
      ent_export_size[k] = 4;
   }
   strlcpy(ent_export_names[0], "", sizeof(ent_export_names[0]));
   strlcpy(ent_export_names[1], ".", sizeof(ent_export_names[1]));
   strlcpy(ent_export_names[2], "..", sizeof(ent_export_names[2]));
   strlcpy(ent_export_names[3], "slot.", sizeof(ent_export_names[3]));
   strlcpy(ent_export_names[4], "slot ", sizeof(ent_export_names[4]));
   strlcpy(ent_export_names[5], "sub\\dir\\", sizeof(ent_export_names[5]));
   strlcpy(ent_export_names[6], "sub\\dir\\slot.gci", sizeof(ent_export_names[6]));
   ent_end_answer = RETRO_SAVE_RESULT_FAILED;
   ent_xfer_calls = 0;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_FAILED);
   assert(ent_xfer_files == 0 && ent_end_commit);

   ent_end_answer = RETRO_SAVE_RESULT_DONE;
   ent_xfer_calls = 0;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_result == RETRO_SAVE_RESULT_DONE && ent_xfer_files == 7);
   assert(!strcmp(ent_xfer_name[0], "0.bin"));
   assert(!strcmp(ent_xfer_name[1], "1.bin"));
   assert(!strcmp(ent_xfer_name[2], "2.bin"));
   assert(!strcmp(ent_xfer_name[3], "3.bin"));
   assert(!strcmp(ent_xfer_name[4], "4.bin"));
   assert(!strcmp(ent_xfer_name[5], "5.bin"));
   assert(!strcmp(ent_xfer_name[6], "slot.gci"));

   /* Export step error calls transfer_end(op, false) and reports error. */
   ent_export_count = 1;
   ent_step_answer  = RETRO_SAVE_RESULT_PROTECTED;
   ent_xfer_calls   = 0;
   ent_end_calls    = 0;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_PROTECTED);
   assert(ent_end_calls == 1 && !ent_end_commit);
   ent_step_answer = RETRO_SAVE_RESULT_DONE;

   /* SAVE_ITEMS_TRANSFER_MAX_FILES: 4096 files allowed, 4097th fails. */
   ent_export_count   = SAVE_ITEMS_TRANSFER_MAX_FILES;
   ent_export_data[0] = big_b;
   ent_export_size[0] = 1;
   strlcpy(ent_export_names[0], "f0.bin", sizeof(ent_export_names[0]));
   ent_xfer_calls     = 0;
   ent_end_calls      = 0;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_DONE);
   assert(ent_xfer_files == SAVE_ITEMS_TRANSFER_MAX_FILES);
   assert(ent_end_calls == 1 && ent_end_commit);

   ent_export_count   = SAVE_ITEMS_TRANSFER_MAX_FILES + 1;
   ent_xfer_calls     = 0;
   ent_end_calls      = 0;
   assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_FAILED);
   assert(ent_end_calls == 1 && !ent_end_commit);
   ent_export_count   = 2;

   /* 7. Import: input validation, read_only, in_archive, begin refusals,
    *    chunked + 0-byte + PENDING on len==0, early DONE -> BAD_FORMAT,
    *    NAME_EXISTS / DONE propagation. */
   ent_start(true);
   imp_buf0 = (unsigned char*)malloc(70000);
   imp_buf1 = (unsigned char*)malloc(70000);
   assert(imp_buf0 && imp_buf1);
   ent_import_got[0] = imp_buf0;
   ent_import_cap[0] = 70000;
   ent_import_got[1] = imp_buf1;
   ent_import_cap[1] = 70000;

   imp_files[0].name = (char*)"big.vms";
   imp_files[0].data = big_a;
   imp_files[0].size = 70000;
   imp_files[1].name = (char*)"empty.vmi";
   imp_files[1].data = NULL;
   imp_files[1].size = 0;

   /* read_only refuses import without asking core. */
   assert(save_items_get_frontend_interface(&ent_fi_ro,
         RETRO_SAVE_INSTANCE_READ_ONLY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   assert(ent_begin_calls == 0);
   assert(save_items_get_frontend_interface(&ent_fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));

   /* Bad file arguments refused without calling core. */
   assert(save_items_import(2, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(save_items_import(0, "vms+vmi", "Copy", NULL, 1, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 0, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   imp_files[1].name = (char*)"";
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   imp_files[1].name = (char*)"empty.vmi";
   imp_files[1].size = 4;
   imp_files[1].data = NULL;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   imp_files[1].size = 0;
   assert(ent_begin_calls == 0);

   /* import_begin refusal reasons. */
   ent_begin_custom = true;
   ent_begin_ret    = NULL;
   ent_begin_why    = RETRO_SAVE_RESULT_NO_SPACE;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_NO_SPACE);
   ent_begin_why    = RETRO_SAVE_RESULT_UNSUPPORTED;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_UNSUPPORTED);
   ent_begin_why    = RETRO_SAVE_RESULT_REFUSED;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   ent_begin_why    = RETRO_SAVE_RESULT_DONE;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_FAILED);
   ent_begin_custom = false;

   /* Chunked >64 KiB import + 0-byte file + PENDING on len==0 end-mark. */
   ent_import_end_pending = 2;
   ent_import_marks       = 0;
   ent_xfer_calls         = 0;
   ent_end_calls          = 0;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED); /* busy */
   ent_xfer_calls = 0;
   /* Pass 1 stops when len==0 end-mark returns PENDING. */
   ent_run_steps();
   assert(ent_xfer_calls == 0 && ent_import_end_pending == 1);
   /* Pass 2 gets PENDING once more and yields. */
   assert(!save_items_transfer_step());
   assert(ent_xfer_calls == 0 && ent_import_end_pending == 0);
   /* Pass 3 finishes file 0 + 0-byte file 1 and commits. */
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_kind == SAVE_ITEMS_IMPORT);
   assert(ent_xfer_result == RETRO_SAVE_RESULT_DONE);
   assert(ent_import_files == 2 && ent_import_len[0] == 70000);
   assert(!memcmp(ent_import_got[0], big_a, 70000) && ent_import_len[1] == 0);
   assert(ent_import_marks == 4 && ent_end_calls == 1 && ent_end_commit);

   /* Early DONE with bytes remaining -> BAD_FORMAT + transfer_end(op, false). */
   ent_import_early_done = 1;
   ent_xfer_calls        = 0;
   ent_end_calls         = 0;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_BAD_FORMAT);
   assert(ent_end_calls == 1 && !ent_end_commit);

   /* transfer_end(op, true) returning NAME_EXISTS propagates to done. */
   ent_end_answer = RETRO_SAVE_RESULT_NAME_EXISTS;
   ent_xfer_calls = 0;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 2, ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   ent_run_steps();
   assert(ent_xfer_result == RETRO_SAVE_RESULT_NAME_EXISTS && ent_end_commit);
   ent_end_answer = RETRO_SAVE_RESULT_DONE;

   /* IN_CONTENT inside an archive refuses import; save_items_in_archive() check. */
   ent_start(true);
   ent_items[0].storage = RETRO_SAVE_STORAGE_IN_CONTENT;
   ent_items[0].root    = RETRO_SAVE_ROOT_CONTENT_FILE;
   p                    = plain_paths();
   p.content            = "/roms/pack.zip#game.gb";
   iface_of(&iface, ent_items, 3);
   iface.entries = &ent_iface;
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(!save_items_in_archive(NULL));
   assert(save_items_in_archive(&cur()->items[0]));
   assert(!save_items_in_archive(&cur()->items[1]));
   ent_begin_calls = 0;
   ent_xfer_calls  = 0;
   assert(save_items_import(0, "gb", "Copy", imp_files, 1, ent_xfer_done)
         == RETRO_SAVE_RESULT_REFUSED);
   assert(ent_begin_calls == 0 && ent_xfer_calls == 1);
   p.content = "/roms/game.gb";
   assert(save_items_register(&iface, &p));
   save_items_drop_previous();
   assert(!save_items_in_archive(&cur()->items[0]));

   /* 8. Abort vs Clear. */
   ent_start(true);
   ent_xfer_calls = 0;
   ent_end_calls  = 0;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 1, ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   assert(save_items_transfer_step());
   save_items_transfer_abort();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_FAILED);
   assert(ent_end_calls == 1 && !ent_end_commit);
   assert(!save_items_state_get_ptr()->transfer);

   ent_xfer_calls = 0;
   ent_end_calls  = 0;
   assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 1, ent_xfer_done)
         == RETRO_SAVE_RESULT_PENDING);
   save_items_clear();
   assert(ent_xfer_calls == 1 && ent_xfer_result == RETRO_SAVE_RESULT_FAILED);
   assert(ent_end_calls == 0);
   assert(!save_items_state_get_ptr()->transfer);

   /* 9. Re-entrancy guard (save_items_st.callback) in all 10 callbacks. */
   for (k = 1; k <= 10; k++)
   {
      ent_start(true);
      ent_reenter_kind = (int)k;
      ent_reenter_saw  = true;
      if (k == 1)
         save_items_entries_list(0, &e, &n);
      else if (k >= 2 && k <= 6)
      {
         assert(save_items_entries_list(0, &e, &n) == RETRO_SAVE_RESULT_DONE);
         if (k == 2)
            save_items_entry_icon(0, 1, &icon);
         else if (k == 3)
            save_items_entry_remove(0, 1);
         else
         {
            ent_export_count   = 1;
            ent_export_data[0] = big_b;
            ent_export_size[0] = 4;
            strlcpy(ent_export_names[0], "a.bin", sizeof(ent_export_names[0]));
            assert(save_items_export(0, 1, "vms+vmi", ent_xfer_done)
                  == RETRO_SAVE_RESULT_PENDING);
            if (k != 4)
               ent_run_steps();
            else
               save_items_transfer_abort();
         }
      }
      else
      {
         assert(save_items_import(0, "vms+vmi", "Copy", imp_files, 1,
               ent_xfer_done) == RETRO_SAVE_RESULT_PENDING);
         if (k != 7)
            ent_run_steps();
         else
            save_items_transfer_abort();
      }
      assert(!ent_reenter_saw);
   }

   for (k = 0; k < 8; k++)
   {
      free(ent_xfer_data[k]);
      ent_xfer_data[k] = NULL;
   }
   free(big_a);
   free(big_b);
   free(imp_buf0);
   free(imp_buf1);
   save_items_clear();
}

/* A finding of @verdict on @field of item @item in the current list. */
static bool has_finding(unsigned item, unsigned field, unsigned verdict)
{
   unsigned k;
   const save_items_state_t *st = save_items_state_get_ptr();
   for (k = 0; k < st->num_issues; k++)
      if (     st->issues[k].item == item
            && st->issues[k].field == field
            && st->issues[k].verdict == verdict)
         return true;
   return false;
}

/* A line containing @part was logged since logs_clear(). */
static bool logged_part(const char *part)
{
   unsigned i;
   for (i = 0; i < num_logs; i++)
      if (strstr(logs[i], part))
         return true;
   return false;
}

static struct retro_save_item foreign_item(const char *id,
      const char *game_key)
{
   struct retro_save_item it = clean_item(id);
   it.scope         = RETRO_SAVE_SCOPE_OTHER_CONTENT;
   it.game_key      = game_key;
   it.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   it.port          = 1;
   return it;
}

/* @item registered alone: left out with a finding on @field. */
static void expect_foreign_left(const struct retro_save_item *item,
      unsigned field, const struct save_items_paths *p)
{
   struct retro_save_interface iface;
   iface_of(&iface, item, 1);
   assert(save_items_register(&iface, p));
   assert(cur()->items[0].left_out && !cur()->items[0].path);
   assert(!cur()->items[0].foreign_pending);
   assert(!cur()->items[0].foreign_canonical);
   assert(has_finding(0, field, RETRO_SAVE_VERDICT_LEFT_OUT));
   save_items_drop_previous();
}

/* Start an independent registration, with foreign items awaiting lookup. */
static void register_pending(const struct retro_save_item *items,
      unsigned n, const struct save_items_paths *p)
{
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   unsigned i;
   save_items_clear();
   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   iface_of(&iface, items, n);
   assert(save_items_register(&iface, p));
   for (i = 0; i < n; i++)
      if (items[i].scope == RETRO_SAVE_SCOPE_OTHER_CONTENT)
         assert(     !cur()->items[i].left_out
               && cur()->items[i].foreign_pending
               && !cur()->items[i].path);
   save_items_drop_previous();
}

static void test_foreign_host_legacy(void)
{
   static const char *const names[] = {
      "/saves/Game.v1.2.srm", "/saves/Game.v1.2.rtc"
   };
   struct retro_save_item item = foreign_item("tpak1", "path:/roms/Poke.gb");
   struct save_items_paths p   = plain_paths();
   unsigned i;

   for (i = 0; i < ARRAY_SIZE(names); i++)
   {
      register_pending(&item, 1, &p);
      assert(!save_items_bind_foreign(0, names[i], NULL, 0));
      assert(cur()->items[0].left_out && !cur()->items[0].path);
      assert(has_finding(0, RETRO_SAVE_FIELD_LEGACY_MEMORY,
            RETRO_SAVE_VERDICT_LEFT_OUT));
   }

   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = false;
   register_pending(&item, 1, &p);
   assert(save_items_bind_foreign(0, names[0], NULL, 0));
   p.legacy_live[RETRO_MEMORY_SAVE_RAM] = true;
   assert(save_items_check_reported(0, p.legacy_live));
   assert(cur()->items[0].left_out && !cur()->items[0].path);
}

static void test_foreign_source_protection(void)
{
   static const char *const archive[] = { "/roms/.netplay/Poke.zip", NULL };
   static const char *const extensions[] = { "zip", NULL };
   struct retro_save_item item =
         foreign_item("tpak1", "path:/roms/.netplay/./Poke.zip#Poke.gb");
   struct retro_save_interface iface;
   struct retro_save_frontend_interface fi;
   struct save_items_paths p = plain_paths();
   struct retro_save_item pair[2];

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   p.foreign_netplay = true;
   p.savefile_dir    = "/roms/.netplay";
   item.path         = "zip";
   expect_foreign_left(&item, RETRO_SAVE_FIELD_PATH, &p);
   item.path         = "srm";
   item.legacy_paths = extensions;
   iface_of(&iface, &item, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].foreign_pending && !cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path,
         "/roms/.netplay/Poke.srm"));
   assert(!cur()->items[0].legacy || !cur()->items[0].legacy[0]);

   p.foreign_netplay = false;
   p.savefile_root   = "/saves";
   register_pending(&item, 1, &p);
   assert(save_items_bind_foreign(0, "/roms/.netplay/Poke.srm", archive, 1));
   assert(!cur()->items[0].legacy || !cur()->items[0].legacy[0]);

   pair[0] = foreign_item("tpak1", "path:/roms/.netplay/Poke.gbc");
   pair[1] = foreign_item("tpak2", "path:/roms/.netplay/Poke.zip#Poke.gb");
   pair[0].legacy_paths = extensions;
   pair[1].path = "sav";
   pair[1].port = 2;
   p.foreign_netplay = true;
   iface_of(&iface, pair, 2);
   assert(save_items_register(&iface, &p));
   assert(cur()->items[0].path && cur()->items[1].path);
   assert(!cur()->items[0].legacy || !cur()->items[0].legacy[0]);
}

#ifdef _WIN32
static void test_foreign_windows_dropped_suffix(void)
{
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   items[0] = foreign_item("tpak1", "path:/roms/Poke.gb");
   items[1] = foreign_item("tpak2", "path:/roms/Poke.gb");
   items[1].port = 2;

   register_pending(items, 2, &p);
   assert(save_items_bind_foreign(0, "/saves/Gearboy/Poke.srm", NULL, 0));
   assert(!save_items_bind_foreign(1, "/saves/Gearboy/Poke.srm.", NULL, 0));
   assert(cur()->items[1].left_out && !cur()->items[1].path);
   assert(!strcmp(cur()->items[0].path, "/saves/Gearboy/Poke.srm"));
   assert(has_finding(1, RETRO_SAVE_FIELD_PATH, RETRO_SAVE_VERDICT_LEFT_OUT));

   register_pending(items, 1, &p);
   assert(!save_items_bind_foreign(0, "/saves/backups /Poke.srm", NULL, 0));
   assert(cur()->items[0].left_out && !cur()->items[0].path);
}
#else
static void test_foreign_posix_backslash(void)
{
   struct retro_save_item item = foreign_item("tpak1", "path:/roms/Poke\\mon.gb");
   struct save_items_paths p   = plain_paths();
   char stem[NAME_MAX_LENGTH];
   char dir[DIR_MAX_LENGTH];

   register_pending(&item, 1, &p);
   assert(!strcmp(cur()->items[0].foreign_canonical, "/roms/Poke_mon.srm"));
   assert(save_items_foreign_stem("path:/roms/pack\\name.zip#sub/Poke\\mon.gb",
         stem, sizeof(stem), dir, sizeof(dir)));
   assert(!strcmp(stem, "Poke_mon") && !strcmp(dir, "/roms"));
}
#endif

static void test_foreign(void)
{
   static const char *const reserved[] = {
      "/saves/backups/Pokemon Red (USA).srm",
      "/saves/records/Pokemon Red (USA).srm",
      "/saves/system/Pokemon Red (USA).srm",
      "/saves/cloud-sync/Pokemon Red (USA).srm"
   };
   static const char *const bad_keys[] = {
      "", "path:", ":foo", "nocolon"
   };
   static const char *const bad_stems[] = {
      "path:/roms/..", "path:/roms/foo. .gb", "path:/roms/.gb"
   };
   static const char *const legacy_sav[] = { "sav", NULL };
   static const char *const bound_sav[]  = {
      "/saves/Gearboy/Pokemon Red (USA).sav"
   };
   static const char *const poke_sav[] = { "/saves/Gearboy/Poke.sav" };
   const char *red = "path:/roms/Pokemon Red (USA).gb";
   struct retro_save_frontend_interface fi;
   struct retro_save_interface iface;
   struct retro_save_item items[2];
   struct save_items_paths p = plain_paths();
   struct save_items_paths fp;
   unsigned char tail_buf[200];
   char stem[NAME_MAX_LENGTH];
   char dir[PATH_MAX_LENGTH];
   unsigned k;

   /* Not negotiated: left out on its scope, as before. */
   header_fill_frontend(&fi);
   fi.features &= ~(uint64_t)RETRO_SAVE_FEATURE_FOREIGN;
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(!(save_items_state_get_ptr()->features
         & RETRO_SAVE_FEATURE_FOREIGN));
   items[0] = foreign_item("tpak1", red);
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_SCOPE, &p);

   header_fill_frontend(&fi);
   assert(save_items_get_frontend_interface(&fi,
         RETRO_SAVE_INSTANCE_PRIMARY, RETRO_SAVE_COMPRESSION_OFF));
   assert(save_items_state_get_ptr()->features & RETRO_SAVE_FEATURE_FOREIGN);

   /* Every OTHER_CONTENT item names its game. */
   items[0] = foreign_item("tpak1", NULL);
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_GAME_KEY, &p);
   for (k = 0; k < ARRAY_SIZE(bad_keys); k++)
   {
      items[0] = foreign_item("tpak1", bad_keys[k]);
      expect_foreign_left(&items[0], RETRO_SAVE_FIELD_GAME_KEY, &p);
   }
   items[0] = foreign_item("tpak1", red);
   items[0].storage  = RETRO_SAVE_STORAGE_IN_CONTENT;
   items[0].segments = NULL;
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_STORAGE, &p);
   items[0] = foreign_item("tpak1", red);
   items[0].storage  = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments = NULL;
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_STORAGE, &p);
   items[0] = foreign_item("tpak1", red);
   items[0].storage  = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[0].segments = NULL;
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_STORAGE, &p);
   items[0] = foreign_item("tpak1", "serial:SLUS-00594");
   expect_foreign_left(&items[0], RETRO_SAVE_FIELD_GAME_KEY, &p);
   for (k = 0; k < ARRAY_SIZE(bad_stems); k++)
   {
      items[0] = foreign_item("tpak1", bad_stems[k]);
      expect_foreign_left(&items[0], RETRO_SAVE_FIELD_GAME_KEY, &p);
   }

   /* Named by game_key, not content_index. */
   fp = p;
   fp.content = NULL;
   items[0] = foreign_item("tpak1", red);
   items[0].content_index = 5;
   register_pending(items, 1, &fp);
   assert(!has_finding(0, RETRO_SAVE_FIELD_CONTENT_INDEX,
         RETRO_SAVE_VERDICT_LEFT_OUT));

   /* Other roots resolve at the call. */
   items[0] = foreign_item("tpak1", "serial:DMG-APEE");
   items[0].storage  = RETRO_SAVE_STORAGE_CORE_FILE;
   items[0].segments = NULL;
   items[0].root     = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path     = "Gearboy/Poke.sav";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].left_out && !cur()->items[0].foreign_pending);
   assert(!strcmp(cur()->items[0].path, "/saves/Gearboy/Poke.sav"));
   assert(!cur()->items[0].foreign_canonical);
   save_items_drop_previous();

   /* An archive member is named beside the archive, never inside it. */
   assert(save_items_foreign_stem(
         "path:/roms/pack.zip#sub/Pokemon Red (USA).gb",
         stem, sizeof(stem), dir, sizeof(dir)));
   assert(!strcmp(stem, "Pokemon Red (USA)") && !strcmp(dir, "/roms"));
   assert(save_items_foreign_stem("path:/roms/PACK.7Z#x.gb", stem,
         sizeof(stem), dir, sizeof(dir)));
   assert(!strcmp(stem, "x") && !strcmp(dir, "/roms"));
   assert(save_items_foreign_stem("path:/roms/gb/Hack #2.gb", stem,
         sizeof(stem), dir, sizeof(dir)));
   assert(!strcmp(stem, "Hack #2") && !strcmp(dir, "/roms/gb"));
   assert(save_items_foreign_stem("path:/roms/Poke<mon>?.gb", stem,
         sizeof(stem), NULL, 0));
   assert(!strcmp(stem, "Poke_mon__"));
   assert(save_items_foreign_stem("path:/Tetris.gb", stem, sizeof(stem),
         dir, sizeof(dir)));
   assert(!strcmp(stem, "Tetris") && !strcmp(dir, "/"));
   assert(!save_items_foreign_stem("serial:x", stem, sizeof(stem), NULL, 0));
   assert(!save_items_foreign_stem("path:/roms/x.zip#", stem, sizeof(stem),
         NULL, 0));
   assert(!save_items_foreign_stem(red, stem, 4, NULL, 0));
   items[0] = foreign_item("tpak1",
         "path:/roms/pack.zip#sub/Pokemon Red (USA).gb");
   register_pending(items, 1, &p);
   assert(!strcmp(cur()->items[0].foreign_canonical,
         "/roms/Pokemon Red (USA).srm"));

   /* A relative ROM has no directory to save beside. */
   assert(save_items_foreign_stem("path:Pokemon Red.gb", stem, sizeof(stem),
         dir, sizeof(dir)));
   assert(!strcmp(stem, "Pokemon Red") && !*dir);
   items[0] = foreign_item("tpak1", "path:Pokemon Red.gb");
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &p));
   assert(!cur()->items[0].left_out && !cur()->items[0].path);
   assert(!cur()->items[0].foreign_canonical);
   assert(!cur()->items[0].foreign_pending);
   assert(!save_items_has_foreign_pending());
   save_items_drop_previous();

   /* A save root: waits for the lookup, unnamed and unowned. */
   fp = p;
   fp.savefile_root = "/saves";
   items[0] = foreign_item("tpak1", red);
   logs_clear();
   register_pending(items, 1, &fp);
   assert(!strcmp(cur()->items[0].foreign_canonical,
         "/saves/Pokemon Red (USA).srm"));
   assert(save_items_has_foreign_pending());
   assert(fi.get_path(0, NULL, 0) == 0);
   assert(!save_items_frontend_owned(&cur()->items[0]));
   assert(!logged_part("has no file"));

   /* A netplay client binds in its own folder at the call. */
   fp.foreign_netplay = true;
   fp.savefile_dir    = "/saves/.netplay";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &fp));
   assert(!cur()->items[0].foreign_pending && !cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path,
         "/saves/.netplay/Pokemon Red (USA).srm"));
   assert(!save_items_has_foreign_pending());
   save_items_drop_previous();

   /* Saves off: no file at all. */
   fp = p;
   fp.savefile_root     = "/saves";
   fp.foreign_saves_off = true;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &fp));
   assert(!cur()->items[0].left_out && !cur()->items[0].path);
   assert(!cur()->items[0].foreign_canonical);
   assert(!cur()->items[0].foreign_pending);
   save_items_drop_previous();

   /* No lookup: the canonical file, and earlier names beside it. */
   fp.foreign_saves_off = false;
   fp.foreign_no_lookup = true;
   items[0].legacy_paths = legacy_sav;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &fp));
   assert(!cur()->items[0].foreign_pending && !cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Pokemon Red (USA).srm"));
   assert(cur()->items[0].legacy && !strcmp(cur()->items[0].legacy[0],
         "/saves/Pokemon Red (USA).sav") && !cur()->items[0].legacy[1]);
   save_items_drop_previous();

   /* Bound where the lookup found it, with its earlier names there. */
   fp.foreign_no_lookup = false;
   register_pending(items, 1, &fp);
   assert(!save_items_bind_foreign(1, "/saves/x.srm", NULL, 0));
   assert(save_items_bind_foreign(0,
         "/saves/Gearboy/./Pokemon Red (USA).srm", bound_sav, 1));
   assert(!strcmp(cur()->items[0].path,
         "/saves/Gearboy/Pokemon Red (USA).srm"));
   assert(!strcmp(cur()->items[0].legacy[0], bound_sav[0]));
   assert(!cur()->items[0].foreign_pending);
   assert(save_items_frontend_owned(&cur()->items[0]));
   assert(!save_items_has_foreign_pending());
   assert(fi.get_path(0, NULL, 0) == strlen(cur()->items[0].path));
   /* Bound once only. */
   assert(!save_items_bind_foreign(0, "/saves/y.srm", NULL, 0));
   items[0].legacy_paths = NULL;

   /* Never in a folder the frontend keeps. */
   for (k = 0; k < ARRAY_SIZE(reserved); k++)
   {
      register_pending(items, 1, &fp);
      assert(!save_items_bind_foreign(0, reserved[k], NULL, 0));
      assert(cur()->items[0].left_out && !cur()->items[0].path);
      assert(!cur()->items[0].foreign_pending);
      assert(has_finding(0, RETRO_SAVE_FIELD_PATH,
            RETRO_SAVE_VERDICT_LEFT_OUT));
   }

   /* One writer per file: the second cart at one file is left out. */
   items[0] = foreign_item("tpak1", red);
   items[1] = foreign_item("tpak2", red);
   items[1].port = 2;
   register_pending(items, 2, &fp);
   assert(save_items_bind_foreign(0, "/saves/Gearboy/Poke.srm", NULL, 0));
   assert(!save_items_bind_foreign(1, "/saves/GEARBOY/Poke.srm", NULL, 0));
   assert(cur()->items[1].left_out && !cur()->items[1].path);
   assert(has_finding(1, RETRO_SAVE_FIELD_PATH, RETRO_SAVE_VERDICT_LEFT_OUT));
   assert(!cur()->items[0].left_out);
   assert(!strcmp(cur()->items[0].path, "/saves/Gearboy/Poke.srm"));
#ifdef _WIN32
   register_pending(items, 2, &fp);
   assert(save_items_bind_foreign(1, "/saves/Gearboy/Poke.srm", NULL, 0));
   assert(!save_items_bind_foreign(0, "/saves\\Gearboy\\Poke.srm", NULL, 0));
   assert(cur()->items[0].left_out && !cur()->items[1].left_out);
#endif

   /* Nor the content, nor another item's file; an earlier name at
    * another item's file is dropped. */
   register_pending(items, 1, &fp);
   assert(!save_items_bind_foreign(0, "/roms/nes/Game.v1.2.nes", NULL, 0));
   assert(cur()->items[0].left_out);
   register_pending(items, 1, &fp);
   assert(!save_items_bind_foreign(0, "/states/Game.v1.2.state.auto", NULL, 0));
   assert(cur()->items[0].left_out);
   items[0].storage = RETRO_SAVE_STORAGE_CORE_FOLDER;
   items[0].segments = NULL;
   items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
   items[0].path = "Gearboy";
   items[0].scope = RETRO_SAVE_SCOPE_CONTENT;
   register_pending(items, 2, &fp);
   assert(!save_items_bind_foreign(1, "/saves/Gearboy/Poke.srm", NULL, 0));
   assert(cur()->items[1].left_out && !cur()->items[0].left_out);
   items[0] = clean_item("wram");
   items[1] = foreign_item("tpak1", red);
   register_pending(items, 2, &fp);
   assert(!strcmp(cur()->items[0].path, "/saves/Game.v1.2.srm"));
   assert(!save_items_bind_foreign(1, "/saves/Game.v1.2.srm", NULL, 0));
   assert(cur()->items[1].left_out && !cur()->items[0].left_out);
   register_pending(items, 2, &fp);
   {
      static const char *const host_srm[] = { "/saves/Game.v1.2.srm" };
      assert(save_items_bind_foreign(1, "/saves/Gearboy/Poke.srm",
            host_srm, 1));
      assert(!cur()->items[1].left_out);
      assert(!cur()->items[1].legacy || !cur()->items[1].legacy[0]);
   }

   /* Ambiguous: unbound until the user picks; or given up on. */
   items[0] = foreign_item("tpak1", red);
   register_pending(items, 1, &fp);
   save_items_mark_foreign_ambiguous(0);
   assert(!cur()->items[0].foreign_pending);
   assert(cur()->items[0].foreign_ambiguous && !cur()->items[0].path);
   assert(!save_items_has_foreign_pending());
   assert(save_items_bind_foreign(0, "/saves/Gearboy/Poke.srm", NULL, 0));
   assert(!cur()->items[0].foreign_ambiguous);
   register_pending(items, 1, &fp);
   save_items_clear_foreign_pending(0);
   assert(!cur()->items[0].foreign_pending);
   assert(!cur()->items[0].foreign_ambiguous && !cur()->items[0].path);
   assert(!cur()->items[0].left_out);

   /* A cart moving port keeps its bound file and tail; another game
    * waits for the lookup again. */
   items[0] = foreign_item("tpak1", "path:/roms/Poke.gb");
   register_pending(items, 1, &fp);
   assert(save_items_bind_foreign(0, "/saves/Gearboy/Poke.srm", poke_sav, 1));
   memset(tail_buf, 0x5a, sizeof(tail_buf));
   save_items_keep_tail(0, tail_buf, sizeof(tail_buf));
   assert(cur()->items[0].tail_size == 8);
   items[0] = foreign_item("tpak2", "path:/roms/Poke.gb");
   items[0].port = 2;
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &fp));
   assert(!cur()->items[0].foreign_pending);
   assert(!strcmp(cur()->items[0].path, "/saves/Gearboy/Poke.srm"));
   assert(!strcmp(cur()->items[0].legacy[0], poke_sav[0]));
   assert(cur()->items[0].prev == 0 && prev()->items[0].next == 0);
   assert(cur()->items[0].tail_size == 8 && !prev()->items[0].tail);
   save_items_drop_previous();
   items[0].game_key = "path:/roms/Gold.gbc";
   iface_of(&iface, items, 1);
   assert(save_items_register(&iface, &fp));
   assert(cur()->items[0].foreign_pending && !cur()->items[0].path);
   assert(!strcmp(cur()->items[0].foreign_canonical, "/saves/Gold.srm"));
   save_items_drop_previous();

   save_items_clear();
   assert(!save_items_has_foreign_pending());
}

int main(void)
{
   segs[0].data = wram;
   segs[0].size = sizeof(wram);
   segs[1].data = iram;
   segs[1].size = sizeof(iram);

   test_header();
   test_negotiate();
   test_validation();
   test_deep_copy();
   test_matching();
   test_naming();
   test_legacy();
   test_legacy_load_feature();
   test_legacy_names();
   test_conflict();
   test_dropped();
   test_held_type();
   test_port_move();
   test_kept_move();
   test_rules();
   test_findings();
   test_caller();
   test_summary();
   test_left_out_reregister();
   test_left_out_many();
   test_left_out_cases();
   test_folder_patterns();
   test_folder_match_cost();
   test_folder_root();
   test_folder_states();
   test_file_states();
   test_live_spellings();
   test_reserved_folders();
   test_reserved_walk();
   test_memory_late();
   test_folder_legacy_files();
   test_legacy_reported_late();
   test_issues_late_room();
   test_no_file_reregister();
   test_dot_dot();
   test_reserved_any_root();
   test_reserved_holding();
   test_reserved_system_dir();
   test_write_temps();
   test_given_back();
   test_legacy_cut();
   test_segment_bound();
   test_item_min_size();
   test_scope_older_core();
   test_scope_malformed();
   test_root_folder_spellings();
   test_legacy_case();
   test_requests();
   test_requests_drop_and_clear();
   test_notify_events();
   test_redirect();
   test_redirect_basename_collision();
   test_compare();
   test_entries();
   test_foreign();
   test_foreign_source_protection();
#ifdef _WIN32
   test_foreign_windows_dropped_suffix();
#endif
   test_foreign_host_legacy();
#ifndef _WIN32
   test_foreign_posix_backslash();
#endif
   save_items_clear();
   printf("save_items_test: OK\n");
   return 0;
}
