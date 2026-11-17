/* save.c's side of the save items over real files: each item's file
 * read at load and written whole at a save of the files, through Part
 * A's writer (content_save_image()). save.c is included; the core's
 * memory, the logger and notices are stubbed. */

#include <stdio.h>
#include <stdarg.h>
#include <lists/dir_list.h>

#include "../../../save.c"

#define DIR_S "s"
#define BIG   8192

static int failures;

#define CHECK(cond, msg) \
   do { \
      if (!(cond)) \
      { \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
         failures++; \
      } \
   } while (0)

/* Save RAM, as the core reports it; RTC has none. */
static unsigned char legacy_ram[16];
static bool no_ram;

bool core_get_memory(retro_ctx_memory_info_t *info)
{
   bool ram   = info->id == RETRO_MEMORY_SAVE_RAM && !no_ram;
   info->data = ram ? legacy_ram : NULL;
   info->size = ram ? sizeof(legacy_ram) : 0;
   return true;
}

#define MAX_LOG 128
static char log_lines[MAX_LOG][320];
static unsigned log_num;

static void log_line(char level, const char *fmt, va_list ap)
{
   if (log_num < MAX_LOG)
   {
      log_lines[log_num][0] = level;
      vsnprintf(log_lines[log_num] + 1, sizeof(log_lines[0]) - 1, fmt, ap);
      log_num++;
   }
}

void RARCH_LOG(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   log_line('I', fmt, ap);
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

/* Lines logged at @level that hold @text. */
static unsigned logged(char level, const char *text)
{
   unsigned i, n = 0;
   CHECK(log_num < MAX_LOG, "the log filled up");
   for (i = 0; i < log_num; i++)
      if (log_lines[i][0] == level && strstr(log_lines[i] + 1, text))
         n++;
   return n;
}

/* Each message is "msg<n> %s|%s", so a notice tells which it was. */
const char *msg_hash_to_str(enum msg_hash_enums msg)
{
   static char ring[8][32];
   static unsigned next;
   char *s = ring[next++ & 7];
   snprintf(s, sizeof(ring[0]), "msg%d %%s|%%s", (int)msg);
   return s;
}

#define MAX_NOTICES 32
static int notice_ids[MAX_NOTICES];
static unsigned notice_num;

void runloop_msg_queue_push(const char *msg, size_t len,
      unsigned prio, unsigned duration, bool flush, char *title,
      enum message_queue_icon icon, enum message_queue_category category)
{
   (void)len;
   (void)prio;
   (void)duration;
   (void)flush;
   (void)title;
   (void)icon;
   (void)category;
   if (notice_num < MAX_NOTICES)
      notice_ids[notice_num++] = atoi(msg + 3);
}

static runloop_state_t runloop_st;

runloop_state_t *runloop_state_get_ptr(void)
{
   return &runloop_st;
}

static video_driver_state_t video_st;

video_driver_state_t *video_state_get_ptr(void)
{
   return &video_st;
}

bool content_finish_tmp(const char *path, bool ok, bool sync)
{
   return (sync
         ? filestream_finish_atomic_synced(path, ok)
         : filestream_finish_atomic(path, ok)) == 0;
}

/* As task_save.c's: a link's target */
size_t content_write_target(char *s, size_t len, const char *path)
{
   size_t _len = strlcpy(s, path, len);
   if (_len >= len)
      return 0;
   /* A resolved name cut to fit names another file: the path as given */
   if (     path_resolve_realpath(s, len, true)
         && (_len = strlen(s)) + 1 >= len)
      _len = strlcpy(s, path, len);
   return _len;
}

static bool exists(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return false;
   fclose(f);
   return true;
}

static void put(const char *path, const void *data, size_t len)
{
   FILE *f = fopen(path, "wb");
   if (f)
   {
      fwrite(data, 1, len, f);
      fclose(f);
   }
}

/* The file's raw bytes are exactly data. */
static bool holds(const char *path, const void *data, size_t len)
{
   static unsigned char buf[BIG];
   size_t got;
   FILE *f = fopen(path, "rb");
   if (!f)
      return false;
   got = fread(buf, 1, sizeof(buf), f);
   fclose(f);
   return got == len && !memcmp(buf, data, len);
}

/* The file reads back (raw or rzip) as data. */
static bool reads_as(const char *path, const void *data, size_t len)
{
   void *buf   = NULL;
   int64_t got = 0;
   bool ok;
   if (!rzipstream_read_file(path, &buf, &got))
      return false;
   ok = got == (int64_t)len && !memcmp(buf, data, len);
   free(buf);
   return ok;
}

static bool is_rzip(const char *path)
{
   unsigned char buf[8];
   size_t got;
   FILE *f = fopen(path, "rb");
   if (!f)
      return false;
   got = fread(buf, 1, sizeof(buf), f);
   fclose(f);
   return got == sizeof(buf) && !memcmp(buf, "#RZIPv", 6);
}

static void clear_dir(const char *dir)
{
   size_t i;
   struct string_list *list = dir_list_new(dir, NULL, false, true,
         false, false);
   for (i = 0; list && i < list->size; i++)
      filestream_delete(list->elems[i].data);
   if (list)
      string_list_free(list);
}

/* The run folder "s", absolute: items name their files by absolute
 * paths. */
static char dir_s[PATH_MAX_LENGTH];
static char srm_path[PATH_MAX_LENGTH];

/* wram then iram, as the item's file holds them */
static unsigned char wram[8];
static unsigned char iram[4];
static struct retro_save_segment segs[2];
static unsigned loaded_calls;

static void RETRO_CALLCONV item_loaded(unsigned item)
{
   (void)item;
   loaded_calls++;
}

static const unsigned char *image(void)
{
   static unsigned char buf[sizeof(wram) + sizeof(iram)];
   memcpy(buf, wram, sizeof(wram));
   memcpy(buf + sizeof(wram), iram, sizeof(iram));
   return buf;
}

static struct retro_save_item buffer_item(const char *id, const char *path)
{
   struct retro_save_item it;
   memset(&it, 0, sizeof(it));
   it.id            = id;
   it.path          = path;
   it.storage       = RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
   it.root          = RETRO_SAVE_ROOT_ABSOLUTE;
   it.segments      = segs;
   it.num_segments  = 2;
   it.legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   return it;
}

/* As runloop.c's SET_SAVE_INTERFACE case does it. */
static void register_items(const struct retro_save_item *items,
      unsigned n)
{
   struct retro_save_interface iface;
   struct retro_save_frontend_interface fi;
   struct save_items_paths paths;
   const char *left_out;
   memset(&iface, 0, sizeof(iface));
   memset(&paths, 0, sizeof(paths));
   iface.interface_version = 1;
   iface.num_items         = n;
   iface.item_size         = sizeof(struct retro_save_item);
   iface.items             = items;
   iface.loaded            = item_loaded;
   memset(&fi, 0, sizeof(fi));
   fi.interface_version    = 1;
   CHECK(save_items_get_frontend_interface(&fi,
            RETRO_SAVE_INSTANCE_PRIMARY), "the frontend interface");
   CHECK(save_items_can_register(), "cannot register");
   CHECK(save_items_register(&iface, &paths), "registration refused");
   while ((left_out = save_items_take_left_out()))
      ;
   event_save_items_registered();
   save_items_drop_previous();
}

/* A content load with an empty save file list: lanes that need the
 * .srm and .rtc add them. */
static void relaunch(void)
{
   save_items_clear();
   path_deinit_savefile();
   save_backups_set_roots(NULL, NULL, NULL, NULL, "cfg", NULL, "as_core");
   memset(wram, 0, sizeof(wram));
   memset(iram, 0, sizeof(iram));
   memset(legacy_ram, 0, sizeof(legacy_ram));
   no_ram         = false;
   notice_num     = 0;
   log_num        = 0;
   loaded_calls   = 0;
   segs[0].data   = wram;
   segs[0].size   = sizeof(wram);
   segs[1].data   = iram;
   segs[1].size   = sizeof(iram);
   path_init_savefile_new();
}

/* As relaunch(), with no file left from an earlier lane */
static void start(void)
{
   clear_dir(DIR_S "/backups");
   clear_dir(DIR_S);
   clear_dir("cfg/recovery");
   relaunch();
}

static bool save_files(void)
{
   return event_save_files(true, false, true, true, NULL);
}

/* Written only when the bytes differ from the file; with no file,
 * only once they differ from what the item held at load. */
static void test_write_on_difference(void)
{
   struct retro_save_item items[1];
   start();
   items[0] = buffer_item("srm", srm_path);
   register_items(items, 1);
   CHECK(!event_load_save_files(false), "on_difference: loaded");

   CHECK(save_files(), "on_difference: untouched save failed");
   CHECK(!exists(srm_path), "on_difference: untouched buffer written");

   wram[0] = 1;
   iram[3] = 2;
   CHECK(save_files(), "on_difference: save failed");
   CHECK(holds(srm_path, image(), 12), "on_difference: not written");
   CHECK(logged('I', "unchanged, skipping write") == 0,
         "on_difference: skipped a change");

   CHECK(save_files(), "on_difference: second save failed");
   CHECK(logged('I', "unchanged, skipping write") == 1,
         "on_difference: an unchanged item written again");

   /* An erase back to the bytes it started with still reaches disk. */
   wram[0] = 0;
   iram[3] = 0;
   CHECK(save_files(), "on_difference: erase save failed");
   CHECK(holds(srm_path, image(), 12), "on_difference: erase not written");
   CHECK(notice_num == 0, "on_difference: a notice");
}

/* No file appears for a buffer the game never touched, even at the
 * close; one changed byte writes it. */
static void test_untouched_buffer_no_file(void)
{
   struct retro_save_item items[1];
   start();
   memset(wram, 0xff, sizeof(wram));
   items[0] = buffer_item("srm", srm_path);
   register_items(items, 1);
   CHECK(!event_load_save_files(false), "untouched: loaded");
   CHECK(save_files(), "untouched: save failed");
   CHECK(!exists(srm_path), "untouched: a file for an untouched buffer");
   iram[0] = 7;
   CHECK(save_files(), "untouched: save failed after a change");
   CHECK(holds(srm_path, image(), 12), "untouched: change not written");
}

/* Raw unless the core lets the frontend transform it; rzip reads a raw
 * file either way. */
static void test_raw_by_default(void)
{
   static const unsigned char zeros[12] = {0};
   struct retro_save_item items[1];
   start();
   items[0] = buffer_item("srm", srm_path);
   register_items(items, 1);
   event_load_save_files(false);
   wram[1] = 9;
   CHECK(event_save_files(true, true, true, true, NULL),
         "raw: save failed");
   CHECK(holds(srm_path, image(), 12), "raw: compressed without leave");

   start();
   items[0]       = buffer_item("srm", srm_path);
   items[0].flags = RETRO_SAVE_FLAG_FRONTEND_MAY_TRANSFORM;
   put(srm_path, zeros, sizeof(zeros));
   register_items(items, 1);
   CHECK(event_load_save_files(false), "raw: the raw file not read");
   wram[1] = 9;
   CHECK(event_save_files(true, true, true, true, NULL),
         "raw: transform save failed");
   CHECK(is_rzip(srm_path) && reads_as(srm_path, image(), 12),
         "raw: not compressed with leave");
   relaunch();
   items[0]       = buffer_item("srm", srm_path);
   items[0].flags = RETRO_SAVE_FLAG_FRONTEND_MAY_TRANSFORM;
   register_items(items, 1);
   CHECK(event_load_save_files(false) && wram[1] == 9,
         "raw: the compressed file not read back");
}

/* An item at the .srm that names save RAM as its legacy memory: the
 * frontend's own .srm handling neither reads, writes nor autosaves
 * it. */
static void test_legacy_retired(void)
{
   static const unsigned char on_disk[12] = {1, 2, 3, 4, 5, 6, 7, 8,
      9, 10, 11, 12};
   struct retro_save_item items[1];
   start();
   path_init_savefile_rtc(srm_path);
   put(srm_path, on_disk, sizeof(on_disk));
   items[0]               = buffer_item("srm", srm_path);
   items[0].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   register_items(items, 1);
   CHECK(save_items_legacy_retired(RETRO_MEMORY_SAVE_RAM),
         "legacy_retired: save RAM not retired");

   CHECK(event_load_save_files(false), "legacy_retired: not loaded");
   CHECK(!memcmp(image(), on_disk, 12), "legacy_retired: item not filled");
   CHECK(legacy_ram[0] == 0, "legacy_retired: save RAM read the file");

   wram[0]       = 0x42;
   legacy_ram[0] = 0x99;
   save_files();
   CHECK(holds(srm_path, image(), 12),
         "legacy_retired: the file is not the item's image");

#ifdef HAVE_THREADS
   CHECK(autosave_init(false, 1), "legacy_retired: autosave_init");
   CHECK(!autosave_state.list[0], "legacy_retired: a save RAM worker");
   autosave_deinit();
#endif
}

int main(void)
{
   char cwd[PATH_MAX_LENGTH];
   strlcpy(cwd, ".", sizeof(cwd));
   path_resolve_realpath(cwd, sizeof(cwd), false);
   fill_pathname_join(dir_s, cwd, DIR_S, sizeof(dir_s));
   if (!path_mkdir(dir_s))
   {
      puts("FAIL save_items_io_test: no run folder");
      return 1;
   }
   fill_pathname_join(srm_path, dir_s, "game.srm", sizeof(srm_path));

   test_write_on_difference();
   test_untouched_buffer_no_file();
   test_raw_by_default();
   test_legacy_retired();

   save_items_clear();
   path_deinit_savefile();
   clear_dir(DIR_S "/backups");
   clear_dir(DIR_S);
   if (failures)
   {
      printf("save items io: %d failure(s)\n", failures);
      return 1;
   }
   puts("save items io tests passed");
   return 0;
}
