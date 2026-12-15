/* A core with two frontend-owned save items, for save_ordering_test.
 * It logs what it sees at each call the frontend makes, so the harness
 * can check the order: the fill before loaded(), loaded() before the
 * first retro_run(), and the final write after retro_unload_game().
 * A content file holding "check:<path>" makes retro_load_game() log
 * the first byte of <path>. save_core_late_register() makes a later
 * retro_run() register a third item, "card", mid-game. The srm item is
 * flagged UNLOAD_WRITES, except in mode "free", where retro_unload_game()
 * frees its buffer. In mode "frozen", a SET inside retro_unload_game()
 * drops that flag and flags eep, before the power-off write, and one
 * after it drops srm from the set, before a last write to srm.
 * "snapflag" flags srm there, unflagged before, with a can_snapshot()
 * for srm; "snapleave" drops srm from the set there, after that write,
 * with that can_snapshot(). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libretro.h>

#define WRAM_SIZE 32
#define IRAM_SIZE 16
#define EEP_SIZE  8
#define CARD_SIZE 16
#define TPAK_SIZE 16

static uint8_t wram[WRAM_SIZE];
/* free: the srm item's first segment, freed by retro_unload_game(). */
static uint8_t *freed;
static uint8_t iram[IRAM_SIZE];
static uint8_t eep[EEP_SIZE];
static uint8_t card[CARD_SIZE];
static uint8_t tpak[2][TPAK_SIZE];
static char tpak_key[4096];
static char tpak_stale_key[4096];
static struct retro_save_segment tpak_segs[2];
/* rtc: an RTC memory */
static uint8_t rtc[8];
static uint8_t state[16];
/* A replay checkpoint holds at least one 128-byte statestream block,
 * written to a buffer 1.5 times the state's size: a replay needs a
 * state this long. */
#define STATE_PAD 256
static int state_pad;
static uint32_t frame[16 * 16];
static char log_buf[32768];
static char card_path[512];
/* initname: the file retro_init() names, from SAVE_CORE_INIT_ITEM. */
static char init_path[512];
static struct retro_save_segment srm_segs[2];
static struct retro_save_segment eep_seg;
static struct retro_save_segment card_seg;
static struct retro_save_item items[5];
static retro_video_refresh_t video_cb;
static retro_environment_t   environ_cb;
/* retro_unserialize() calls, refused ones too */
static unsigned unserializes;
static int late_frames = -1;
static int late_run;
static int late_after_rollback;
static int late_rolled;
static int in_set;
static int ran;
static int unloading;
/* "mode:<word>" content: the layout lanes. */
static char mode[16];
static int rereg_legacy;
static int rereg_loaded;
static int conflicting;
/* What GET_SAVE_FRONTEND_INTERFACE gave. */
static struct retro_save_frontend_interface front;
/* typechange, typewait, typelost, typeretire, tpakmove, grow: the first
 * retro_run() registered again. */
static int moved;
/* grow: item 0 covers iram too. */
static int grown;
/* dropset: two items with one id; then the full set again. */
static int dup_id;
/* depart: the srm item has left the set. */
static int departed;
/* Refused: version 0. */
static int no_version;
static int again;
/* snapshot, cap: can_snapshot() says the game is still saving; its
 * calls for item 0. */
static int busy;
static unsigned asks;
/* snap_mode(): can_snapshot() says false for srm at the next call. */
static int snap_armed;
/* frozen, snapleave: the next SET leaves srm out. */
static int srm_left;
/* snapshot: can_snapshot() said true for item 1 since the load. */
static unsigned eep_ready;
static double fps = 60.0;
static const char *library_version = "1";
/* typeboot: item 0's type at the next load. */
static int boot_type;
static unsigned runs;
/* Loaded through the "pair" subsystem */
static int special;
static const char *const legacy_names[] = { "old", "older", NULL };

enum card_option_value { CARD_GAME, CARD_SHARED, CARD_NONE, CARD_ODD };
static enum card_option_value scope_seen, scope_applied;
static unsigned scope_behavior;
static unsigned scope_chain_step;
static bool scope_report_frame;
static uint8_t scope_blob;
static char scope_chain_path[32];
static const struct retro_variable scope_vars[] = {
   { "save_core_card", "Memory Card; game|shared|none|odd" },
   { NULL, NULL }
};
static const struct retro_save_scope_choice scope_choices[] = {
   { "game", NULL, RETRO_SAVE_SCOPE_CONTENT },
   { "shared", NULL, RETRO_SAVE_SCOPE_SHARED },
   { "none", NULL, RETRO_SAVE_SCOPE_NONE },
   { "odd", NULL, 999 }
};
static const struct retro_save_scope_option scope_option = {
   "save_core_card", scope_choices, sizeof(scope_choices) / sizeof(scope_choices[0])
};

/* CORE_FILE state-load testing ("cfile", "cfilenreq", "cfileov") */
#define CFILE_SIZE 16
static uint8_t cfile_mem[CFILE_SIZE];
static char cfile_path[512];
static int cfile_flush_polls;
static int cfile_flush_left;
static int cfile_reload_polls;
static int cfile_reload_left;
static int cfile_reload_fail;
static uint8_t cfile_overwrite_byte;
static unsigned cfile_flushes;
static unsigned cfile_reloads;

static void log_line(const char *line);

static int cfile_mode(void)
{
   return !strncmp(mode, "cfile", 5);
}

static void cfile_write_disk(const uint8_t *buf, size_t n)
{
   FILE *f;
   if (!cfile_path[0])
      return;
   if ((f = fopen(cfile_path, "wb")))
   {
      fwrite(buf, 1, n, f);
      fclose(f);
   }
}

static int cfile_read_disk(uint8_t *buf, size_t n)
{
   FILE *f;
   size_t got = 0;
   if (!cfile_path[0])
      return 0;
   if ((f = fopen(cfile_path, "rb")))
   {
      got = fread(buf, 1, n, f);
      fclose(f);
   }
   return got == n;
}

uint8_t *save_core_cfile_mem(void) { return cfile_mem; }
const char *save_core_cfile_path(void) { return cfile_path; }
unsigned save_core_cfile_flushes(void) { return cfile_flushes; }
unsigned save_core_cfile_reloads(void) { return cfile_reloads; }
unsigned save_core_cfile_runs(void) { return runs; }
unsigned save_core_runs(void) { return runs; }
void save_core_cfile_cfg(int flush_polls, int reload_polls,
      int reload_fail, unsigned ov_byte)
{
   cfile_flush_polls    = flush_polls;
   cfile_reload_polls   = reload_polls;
   cfile_reload_fail    = reload_fail;
   cfile_overwrite_byte = (uint8_t)ov_byte;
}

static unsigned RETRO_CALLCONV item_request(unsigned item, unsigned op)
{
   if (item != 1 || !cfile_mode())
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   if (op == RETRO_SAVE_OP_FLUSH)
   {
      cfile_flushes++;
      log_line("cflush");
      if (cfile_flush_polls > 0)
      {
         cfile_flush_left = cfile_flush_polls;
         return RETRO_SAVE_RESULT_PENDING;
      }
      cfile_write_disk(cfile_mem, sizeof(cfile_mem));
      log_line("cflush_done");
      return RETRO_SAVE_RESULT_DONE;
   }
   if (op == RETRO_SAVE_OP_RELOAD)
   {
      cfile_reloads++;
      log_line("creload");
      if (cfile_reload_polls > 0)
      {
         cfile_reload_left = cfile_reload_polls;
         return RETRO_SAVE_RESULT_PENDING;
      }
      if (cfile_reload_fail)
      {
         log_line("creload_fail");
         return RETRO_SAVE_RESULT_FAILED;
      }
      cfile_read_disk(cfile_mem, sizeof(cfile_mem));
      log_line("creload_done");
      return RETRO_SAVE_RESULT_DONE;
   }
   return RETRO_SAVE_RESULT_UNSUPPORTED;
}

static unsigned RETRO_CALLCONV item_get_result(unsigned item, unsigned op)
{
   if (item != 1 || !cfile_mode())
      return RETRO_SAVE_RESULT_FAILED;
   if (op == RETRO_SAVE_OP_FLUSH)
   {
      if (--cfile_flush_left > 0)
         return RETRO_SAVE_RESULT_PENDING;
      cfile_write_disk(cfile_mem, sizeof(cfile_mem));
      log_line("cflush_done");
      return RETRO_SAVE_RESULT_DONE;
   }
   if (op == RETRO_SAVE_OP_RELOAD)
   {
      if (--cfile_reload_left > 0)
         return RETRO_SAVE_RESULT_PENDING;
      if (cfile_reload_fail)
      {
         log_line("creload_fail");
         return RETRO_SAVE_RESULT_FAILED;
      }
      cfile_read_disk(cfile_mem, sizeof(cfile_mem));
      log_line("creload_done");
      return RETRO_SAVE_RESULT_DONE;
   }
   return RETRO_SAVE_RESULT_FAILED;
}

static unsigned RETRO_CALLCONV item_redirect(unsigned item, const char *path)
{
   if (item != 1 || !cfile_mode())
      return RETRO_SAVE_RESULT_FAILED;
   strncpy(cfile_path, path ? path : "", sizeof(cfile_path) - 1);
   cfile_path[sizeof(cfile_path) - 1] = '\0';
   return RETRO_SAVE_RESULT_DONE;
}

/* Entry container testing ("entries" mode) */
#define ENT_MAX_ENTRIES 4
#define ENT_MAX_FILES   4
#define ENT_FILE0_SIZE  70000
#define ENT_FILE1_SIZE  256

struct ent_file
{
   char name[64];
   uint8_t *data;
   size_t size;
};

struct ent_record
{
   char handle[32];
   char title[64];
   struct ent_file files[ENT_MAX_FILES];
   unsigned num_files;
};

struct ent_op
{
   int is_import;
   unsigned entry_idx;
   unsigned cur_file;
   size_t offset;
   int stalled;
   struct ent_record staged;
   size_t cur_cap;
};

static struct ent_record ent_records[ENT_MAX_ENTRIES];
static struct retro_save_entry ent_list_items[ENT_MAX_ENTRIES];
static unsigned ent_record_count;

static int entries_mode(void)
{
   return !strcmp(mode, "entries");
}

static int scope_mode(void)
{
   return !strcmp(mode, "scope");
}

static int entries_enabled(void)
{
   return entries_mode() || scope_mode();
}

static void ent_record_clear(struct ent_record *r)
{
   unsigned i;
   for (i = 0; i < ENT_MAX_FILES; i++)
   {
      free(r->files[i].data);
      r->files[i].data = NULL;
      r->files[i].size = 0;
   }
   memset(r, 0, sizeof(*r));
}

static void ent_reset(void)
{
   unsigned i;
   for (i = 0; i < ENT_MAX_ENTRIES; i++)
      ent_record_clear(&ent_records[i]);
   memset(ent_list_items, 0, sizeof(ent_list_items));
   ent_record_count = 0;
}

static int ent_seed(void)
{
   size_t i;
   struct ent_record *r = &ent_records[0];

   ent_reset();
   strcpy(r->handle, "e0");
   strcpy(r->title, "Entry 0");
   r->num_files = 2;

   strcpy(r->files[0].name, "alpha.bin");
   r->files[0].size = ENT_FILE0_SIZE;
   r->files[0].data = (uint8_t*)malloc(ENT_FILE0_SIZE);
   if (!r->files[0].data)
   {
      ent_reset();
      return 0;
   }
   for (i = 0; i < ENT_FILE0_SIZE; i++)
      r->files[0].data[i] = (uint8_t)((i * 37u + 1u) & 0xffu);

   strcpy(r->files[1].name, "beta.txt");
   r->files[1].size = ENT_FILE1_SIZE;
   r->files[1].data = (uint8_t*)malloc(ENT_FILE1_SIZE);
   if (!r->files[1].data)
   {
      ent_reset();
      return 0;
   }
   for (i = 0; i < ENT_FILE1_SIZE; i++)
      r->files[1].data[i] = (uint8_t)((0xa0u + i) & 0xffu);

   ent_record_count = 1;
   return 1;
}

static unsigned RETRO_CALLCONV ent_list(unsigned item,
      const struct retro_save_entry **out, unsigned *count)
{
   unsigned i;
   if (item != 0 || !entries_enabled())
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   memset(ent_list_items, 0, sizeof(ent_list_items));
   for (i = 0; i < ent_record_count; i++)
   {
      unsigned f;
      uint64_t total = 0;
      for (f = 0; f < ent_records[i].num_files; f++)
         total += (uint64_t)ent_records[i].files[f].size;
      ent_list_items[i].size      = total;
      ent_list_items[i].flags     = RETRO_SAVE_ENTRY_CURRENT_CONTENT;
      ent_list_items[i].mtime     = -1;
      ent_list_items[i].handle    = ent_records[i].handle;
      ent_list_items[i].title     = ent_records[i].title;
      ent_list_items[i].version   = "1";
      ent_list_items[i].kind      = RETRO_SAVE_ENTRY_KIND_MANUAL;
      ent_list_items[i].verdict   = RETRO_SAVE_ENTRY_VERDICT_LOADABLE;
      ent_list_items[i].num_files = ent_records[i].num_files;
   }
   *out   = ent_list_items;
   *count = ent_record_count;
   return RETRO_SAVE_RESULT_DONE;
}

static void *RETRO_CALLCONV ent_export_begin(unsigned item,
      const char *handle, const char *format, unsigned *result)
{
   unsigned i;
   struct ent_op *op;
   if (item != 0 || !entries_enabled() || !format || !*format)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_UNSUPPORTED;
      return NULL;
   }
   for (i = 0; i < ent_record_count; i++)
      if (handle && !strcmp(handle, ent_records[i].handle))
         break;
   if (i >= ent_record_count)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_FAILED;
      return NULL;
   }
   op = (struct ent_op*)calloc(1, sizeof(*op));
   if (!op)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_FAILED;
      return NULL;
   }
   op->is_import = 0;
   op->entry_idx = i;
   log_line("export_begin");
   return op;
}

static bool RETRO_CALLCONV ent_export_file(void *op_p, unsigned file,
      char *name, size_t name_len)
{
   struct ent_op *op = (struct ent_op*)op_p;
   const struct ent_record *r;
   if (!op || op->is_import || op->entry_idx >= ent_record_count)
      return false;
   r = &ent_records[op->entry_idx];
   if (file >= r->num_files)
      return false;
   if (name && name_len)
   {
      strncpy(name, r->files[file].name, name_len - 1);
      name[name_len - 1] = '\0';
   }
   op->cur_file = file;
   op->offset   = 0;
   return true;
}

static unsigned RETRO_CALLCONV ent_export_step(void *op_p, void *buf,
      size_t max_bytes, size_t *written)
{
   struct ent_op *op = (struct ent_op*)op_p;
   const struct ent_file *f;
   size_t left;
   size_t n;

   if (written)
      *written = 0;
   if (!op || op->is_import || op->entry_idx >= ent_record_count)
      return RETRO_SAVE_RESULT_FAILED;
   if (op->cur_file >= ent_records[op->entry_idx].num_files)
      return RETRO_SAVE_RESULT_FAILED;
   f = &ent_records[op->entry_idx].files[op->cur_file];
   if (op->offset > 0 && !op->stalled)
   {
      op->stalled = 1;
      return RETRO_SAVE_RESULT_PENDING;
   }
   left = f->size - op->offset;
   n    = left > max_bytes ? max_bytes : left;
   if (n && buf && f->data)
      memcpy(buf, f->data + op->offset, n);
   op->offset += n;
   if (written)
      *written = n;
   return op->offset < f->size
      ? RETRO_SAVE_RESULT_PENDING : RETRO_SAVE_RESULT_DONE;
}

static void *RETRO_CALLCONV ent_import_begin(unsigned item,
      const char *format, const char *name_hint, unsigned *result)
{
   struct ent_op *op;
   if (item != 0 || !entries_enabled() || !format || !*format)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_UNSUPPORTED;
      return NULL;
   }
   if (ent_record_count >= ENT_MAX_ENTRIES)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_NO_SPACE;
      return NULL;
   }
   op = (struct ent_op*)calloc(1, sizeof(*op));
   if (!op)
   {
      if (result)
         *result = RETRO_SAVE_RESULT_FAILED;
      return NULL;
   }
   op->is_import = 1;
   snprintf(op->staged.handle, sizeof(op->staged.handle),
         "e%u", ent_record_count);
   snprintf(op->staged.title, sizeof(op->staged.title), "%s",
         (name_hint && *name_hint) ? name_hint : "Imported");
   log_line("import_begin");
   return op;
}

static unsigned RETRO_CALLCONV ent_import_file(void *op_p, unsigned file,
      const char *name)
{
   struct ent_op *op = (struct ent_op*)op_p;
   struct ent_file *f;
   if (!op || !op->is_import)
      return RETRO_SAVE_RESULT_FAILED;
   if (file >= ENT_MAX_FILES)
      return RETRO_SAVE_RESULT_NO_SPACE;
   op->cur_file         = file;
   op->cur_cap          = 0;
   f                    = &op->staged.files[file];
   strncpy(f->name, name ? name : "", sizeof(f->name) - 1);
   f->name[sizeof(f->name) - 1] = '\0';
   f->size              = 0;
   op->staged.num_files = file + 1;
   return RETRO_SAVE_RESULT_DONE;
}

static unsigned RETRO_CALLCONV ent_import_step(void *op_p, const void *buf,
      size_t len)
{
   struct ent_op *op = (struct ent_op*)op_p;
   struct ent_file *f;
   if (!op || !op->is_import || op->cur_file >= ENT_MAX_FILES)
      return RETRO_SAVE_RESULT_FAILED;
   f = &op->staged.files[op->cur_file];
   if (!len)
      return RETRO_SAVE_RESULT_DONE;
   if (f->size + len > op->cur_cap)
   {
      size_t cap   = op->cur_cap ? op->cur_cap * 2 : 65536;
      uint8_t *mem;
      while (cap < f->size + len)
         cap *= 2;
      mem = (uint8_t*)realloc(f->data, cap);
      if (!mem)
         return RETRO_SAVE_RESULT_FAILED;
      f->data     = mem;
      op->cur_cap = cap;
   }
   memcpy(f->data + f->size, buf, len);
   f->size += len;
   return RETRO_SAVE_RESULT_PENDING;
}

static unsigned RETRO_CALLCONV ent_transfer_end(void *op_p, bool commit)
{
   struct ent_op *op = (struct ent_op*)op_p;
   char line[64];
   unsigned res = RETRO_SAVE_RESULT_DONE;

   snprintf(line, sizeof(line), "transfer_end %d", commit ? 1 : 0);
   log_line(line);
   if (op)
   {
      if (op->is_import)
      {
         if (commit && ent_record_count < ENT_MAX_ENTRIES)
         {
            ent_records[ent_record_count++] = op->staged;
            memset(&op->staged, 0, sizeof(op->staged));
            if (front.notify)
               front.notify(RETRO_SAVE_EVENT_ENTRIES_CHANGED, 0);
         }
         else
         {
            if (commit)
               res = RETRO_SAVE_RESULT_NO_SPACE;
            ent_record_clear(&op->staged);
         }
      }
      free(op);
   }
   return res;
}

static const struct retro_save_entry_interface entries_iface = {
   1,
   sizeof(struct retro_save_entry),
   ent_list,
   NULL,
   ent_export_begin,
   ent_export_file,
   ent_export_step,
   ent_import_begin,
   ent_import_file,
   ent_import_step,
   ent_transfer_end,
   NULL
};

static void register_items(unsigned n);

void save_core_foreign(const char *key, const char *stale_key)
{
   snprintf(tpak_key, sizeof(tpak_key), "%s", key);
   snprintf(tpak_stale_key, sizeof(tpak_stale_key), "%s", stale_key);
}

void save_core_foreign_swap(void)
{
   moved = 1;
   register_items(4);
}

void save_core_foreign_late(void)
{
   if (!strcmp(mode, "foreign_stale"))
   {
      register_items(4);
      moved = 1;
   }
   register_items(4);
}

static void save_core_tpak(unsigned slot, const char *id, unsigned port)
{
   struct retro_save_item *item = &items[3 + slot];
   tpak_segs[slot].data = tpak[slot];
   tpak_segs[slot].size = TPAK_SIZE;
   *item               = items[1];
   item->id            = id;
   item->label         = "Transfer Pak";
   item->scope         = RETRO_SAVE_SCOPE_OTHER_CONTENT;
   item->path          = "srm";
   item->segments      = &tpak_segs[slot];
   item->game_key      = !strcmp(mode, "foreign_stale") && !moved
      ? tpak_stale_key : tpak_key;
   item->port          = port;
   item->flags         = RETRO_SAVE_FLAG_UNLOAD_WRITES;
}

const char *save_core_log(void) { return log_buf; }
uint8_t *save_core_wram(void) { return freed ? freed : wram; }
uint8_t *save_core_card(void) { return card; }
unsigned save_core_unserializes(void) { return unserializes; }
/* dropset: register the full set on the next retro_run(). */
void save_core_register_again(void) { again = 1; }
void save_core_set_busy(int on) { busy = on; }
unsigned save_core_asks(void) { return asks; }
unsigned save_core_eep_ready(void) { return eep_ready; }
void save_core_snap_arm(void) { snap_armed = 1; }
/* The rate the next load reports. */
void save_core_set_fps(double rate) { fps = rate; }
/* The version the next retro_get_system_info() reports. */
void save_core_set_version(const char *v) { library_version = v; }
void save_core_set_boot_type(int other) { boot_type = other; }
void save_core_set_state_pad(int on) { state_pad = on; }

/* After @frames more retro_run() calls, register "card" at @path.
 * With @after_rollback (run-ahead), "run after" waits for the next
 * retro_unserialize(): the frames run before it in the same frame are
 * run-ahead's own, rolled back. */
void save_core_late_register(unsigned frames, const char *path,
      int after_rollback)
{
   strncpy(card_path, path, sizeof(card_path) - 1);
   late_after_rollback = after_rollback;
   late_rolled         = 0;
   late_frames         = (int)frames;
}

static void log_line(const char *line)
{
   size_t len = strlen(log_buf);
   if (len + strlen(line) + 2 > sizeof(log_buf))
   {
      fprintf(stderr, "FAIL save_core.c: the log is full at \"%s\"\n", line);
      fflush(NULL);
      abort();
   }
   strcpy(log_buf + len, line);
   strcat(log_buf, "\n");
}

static unsigned sum(const uint8_t *a, size_t n, const uint8_t *b, size_t m)
{
   unsigned s = 0;
   size_t i;
   for (i = 0; i < n; i++)
      s += a[i];
   for (i = 0; i < m; i++)
      s += b[i];
   return s;
}

static size_t RETRO_CALLCONV scope_blob_size(unsigned item)
{
   (void)item;
   return sizeof(scope_blob);
}

static bool RETRO_CALLCONV scope_blob_save(unsigned item, void *buf, size_t len)
{
   (void)item;
   if (len != sizeof(scope_blob))
      return false;
   memcpy(buf, &scope_blob, len);
   return true;
}

static bool RETRO_CALLCONV scope_blob_load(unsigned item, const void *buf, size_t len)
{
   struct retro_variable var;
   (void)item;
   if (len != sizeof(scope_blob))
      return false;
   memcpy(&scope_blob, buf, len);
   var.key = "save_core_card";
   var.value = "game";
   if (!environ_cb(RETRO_ENVIRONMENT_SET_VARIABLE, &var))
      return false;
   scope_seen = CARD_GAME;
   log_line("scope sibling changed option");
   return true;
}

static void RETRO_CALLCONV item_loaded(unsigned item)
{
   char line[64];
   if (in_set)
      log_line("loaded in set");
   snprintf(line, sizeof(line), "loaded %u %u", item, item == 0
         ? sum(wram, WRAM_SIZE, iram, IRAM_SIZE)
         : item == 1 ? sum(eep, EEP_SIZE, NULL, 0)
         : item == 2 ? sum(card, CARD_SIZE, NULL, 0)
         : sum(tpak[item - 3], TPAK_SIZE, NULL, 0));
   log_line(line);
   if (item == 2 && scope_mode() && scope_behavior == 5 && scope_chain_step < 5)
   {
      scope_chain_step++;
      register_items(3);
   }
   if (item == 2 && scope_mode() && (scope_behavior == 8 || scope_behavior == 10)
         && !scope_chain_step)
   {
      scope_chain_step = 1;
      register_items(3);
   }
   if (rereg_loaded)
   {
      rereg_loaded = 0;
      register_items(2);
   }
   /* grow: item 0 over its kept tail, from inside loaded(). */
   if (item == 1 && moved && !grown && !strcmp(mode, "grow"))
   {
      grown = 1;
      register_items(2);
   }
}

static int wants_legacy(void)
{
   return !strcmp(mode, "convert") || !strcmp(mode, "refuse")
      || !strcmp(mode, "refuseall") || !strcmp(mode, "reregister")
      || !strcmp(mode, "fork");
}

static int snap_mode(void)
{
   return !strcmp(mode, "snapflag") || !strcmp(mode, "snapleave");
}

/* Converts by filling wram with 0x33; "refuse" refuses the first
 * name, "refuseall" every one. */
static bool RETRO_CALLCONV item_legacy_load(unsigned item, unsigned index,
      const char *format, const void *buf, size_t len)
{
   char line[64];
   int take = strcmp(mode, "refuseall")
      && (strcmp(mode, "refuse") || index > 0);
   (void)item;
   (void)format;
   (void)buf;
   snprintf(line, sizeof(line), "legacy %u %u %s", index, (unsigned)len,
         take ? "taken" : "refused");
   log_line(line);
   if (!take)
      return false;
   memset(wram, 0x33, sizeof(wram));
   if (rereg_legacy)
   {
      rereg_legacy = 0;
      register_items(2);
   }
   return true;
}

static bool RETRO_CALLCONV item_can_snapshot(unsigned item)
{
   /* snap_mode(): a write on the core's thread, done by the call after;
    * after the unload, the power-off write still running on it */
   if (snap_mode() && !item)
   {
      bool ready = !unloading && !snap_armed;
      snap_armed = 0;
      log_line(ready ? "snap 1" : "snap 0");
      return ready;
   }
   if (!item)
      asks++;
   else if (item == 1 && !busy)
      eep_ready++;
   return !busy;
}

static void register_items(unsigned n)
{
   struct retro_save_interface iface;
   srm_segs[0].data = freed ? freed : wram;
   srm_segs[0].size = WRAM_SIZE;
   srm_segs[1].data = iram;
   srm_segs[1].size = IRAM_SIZE;
   eep_seg.data     = eep;
   eep_seg.size     = EEP_SIZE;
   card_seg.data    = card;
   card_seg.size    = CARD_SIZE;
   memset(items, 0, sizeof(items));
   items[0].id            = "srm";
   items[0].path          = "srm";
   items[0].storage       = RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
   items[0].root          = RETRO_SAVE_ROOT_FRONTEND;
   items[0].segments      = srm_segs;
   items[0].num_segments  = !strncmp(mode, "foreign", 7) ? 1 : 2;
   items[0].legacy_memory = RETRO_MEMORY_SAVE_RAM;
   items[0].flags         = freed ? 0 : RETRO_SAVE_FLAG_UNLOAD_WRITES;
   if (!strcmp(mode, "frozen"))
      items[0].flags       = unloading ? 0 : RETRO_SAVE_FLAG_UNLOAD_WRITES;
   if (!strcmp(mode, "snapflag"))
      items[0].flags       = unloading ? RETRO_SAVE_FLAG_UNLOAD_WRITES : 0;
   items[1]               = items[0];
   items[1].id            = "eep";
   items[1].path          = "eep";
   items[1].segments      = &eep_seg;
   items[1].num_segments  = 1;
   items[1].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   items[1].flags         = !strcmp(mode, "frozen") && unloading
      ? RETRO_SAVE_FLAG_UNLOAD_WRITES : 0;
   /* steep<g|s>: eep, per-game or shared, is kept in states; steepsf
    * and steepgf have can_snapshot, steepsr registers again in
    * retro_unserialize() */
   if (!strncmp(mode, "steep", 5))
   {
      items[1].scope          = mode[5] == 's'
         ? RETRO_SAVE_SCOPE_SHARED : RETRO_SAVE_SCOPE_GAME;
      items[1].state_relation = RETRO_SAVE_STATE_LOAD_OVERWRITES;
   }
   if (wants_legacy())
      items[0].legacy_paths = legacy_names;
   if (!strcmp(mode, "exact"))
      items[0].flags       |= RETRO_SAVE_FLAG_EXACT_SIZE;
   /* Two writers for one file: the newcomer is left out. */
   if (conflicting)
      items[1].path         = "srm";
   /* Refused: two items with one id. */
   if (dup_id)
      items[1].id           = "srm";
   /* Another id at item 0's file: another tag, or a cart moving port. */
   if (     !strcmp(mode, "typechange") || !strcmp(mode, "typewait")
         || !strncmp(mode, "typelost", 8) || !strcmp(mode, "typeretire")
         || !strcmp(mode, "roots") || !strcmp(mode, "initname")
         || !strcmp(mode, "typeboot") || !strcmp(mode, "typelate"))
   {
      items[0].format       = moved ? "save_core:b" : "save_core:a";
      items[0].id           = moved ? "srm2" : "srm";
   }
   if (!strcmp(mode, "initname"))
   {
      items[0].root          = RETRO_SAVE_ROOT_ABSOLUTE;
      items[0].path          = init_path;
      items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   }
   /* roots: the item beside the content. */
   if (!strcmp(mode, "roots"))
   {
      items[0].root          = RETRO_SAVE_ROOT_CONTENT_DIR;
      items[0].path          = "roots.sav";
      items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
   }
   if (!strcmp(mode, "tpakmove"))
   {
      items[0].format       = "gb:sram";
      items[0].id           = moved ? "tpak2" : "tpak1";
      items[0].port         = moved ? 2 : 1;
   }
   if (!strcmp(mode, "grow"))
   {
      items[0].num_segments = grown ? 2 : 1;
      items[1].path         = moved ? "eep2" : "eep";
   }
   /* dotitem: the eep's name has a dot; fixeditem: the core names it */
   if (!strcmp(mode, "dotitem"))
      items[1].path         = "pak1.mpk";
   /* fixeditem: the core names it */
   if (!strcmp(mode, "fixeditem"))
   {
      items[1].root         = RETRO_SAVE_ROOT_SAVE_DIR;
      items[1].path         = "memcards/shared.mcd";
   }
   if (cfile_mode())
   {
      items[1].id             = "cf";
      items[1].label          = "Core Card";
      items[1].storage        = RETRO_SAVE_STORAGE_CORE_FILE;
      items[1].root           = RETRO_SAVE_ROOT_FRONTEND;
      items[1].path           = "cf";
      items[1].segments       = NULL;
      items[1].num_segments   = 0;
      items[1].flags          = 0;
      items[1].scope          = RETRO_SAVE_SCOPE_SHARED;
      items[1].state_relation = !strcmp(mode, "cfileov")
         ? RETRO_SAVE_STATE_LOAD_OVERWRITES
         : RETRO_SAVE_STATE_LOAD_WRITES_FILE;
      items[1].write_timing   = RETRO_SAVE_WRITE_DEBOUNCED;
   }
   items[2]               = items[1];
   if (departed)
      items[0]            = items[1];
   items[2].id            = "card";
   items[2].path          = card_path;
   items[2].root          = RETRO_SAVE_ROOT_ABSOLUTE;
   items[2].segments      = &card_seg;
   if (scope_mode())
   {
      items[2].label        = "Memory Card";
      items[2].root         = scope_applied == CARD_SHARED
         ? RETRO_SAVE_ROOT_SAVE_DIR : RETRO_SAVE_ROOT_FRONTEND;
      items[2].path         = scope_applied == CARD_SHARED ? "scope-shared.card"
         : scope_applied == CARD_ODD ? "oddcard" : "card";
      if (scope_behavior == 5)
      {
         snprintf(scope_chain_path, sizeof(scope_chain_path),
               "scope-chain-%u.card", scope_chain_step);
         items[2].path = scope_chain_path;
      }
      if ((scope_behavior == 7 || scope_behavior == 10) && scope_applied == CARD_SHARED)
         items[2].path = "scope-foreign.card";
      if (scope_behavior == 9 && scope_applied == CARD_SHARED)
      {
         items[0].id = "scope-sibling";
         items[0].path = "scope-sibling.blob";
         items[0].storage = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
         items[0].root = RETRO_SAVE_ROOT_SAVE_DIR;
         items[0].segments = NULL;
         items[0].num_segments = 0;
         items[0].legacy_memory = RETRO_SAVE_NO_LEGACY_MEMORY;
         items[0].flags = 0;
         items[2].path = "scope-callback-shared.card";
      }
      items[2].scope        = scope_applied == CARD_SHARED
         ? RETRO_SAVE_SCOPE_SHARED : RETRO_SAVE_SCOPE_CONTENT;
      items[2].flags        = RETRO_SAVE_FLAG_SCOPE_OPTION;
      items[2].scope_option = &scope_option;
      n                    = scope_applied != CARD_NONE ? 3 : 2;
      if (scope_applied == CARD_SHARED && (scope_behavior == 7
               || (scope_behavior == 10 && scope_chain_step)))
         n = 4;
   }
   if (entries_mode())
   {
      items[0].id             = "box";
      items[0].label          = "Box";
      items[0].storage        = RETRO_SAVE_STORAGE_CORE_FILE;
      items[0].root           = RETRO_SAVE_ROOT_FRONTEND;
      items[0].path           = "box";
      items[0].segments       = NULL;
      items[0].num_segments   = 0;
      items[0].legacy_memory  = RETRO_SAVE_NO_LEGACY_MEMORY;
      items[0].flags          = 0;
      n                       = 1;
   }
   if (n >= 4)
   {
      save_core_tpak(0, moved ? "tpak2" : "tpak1", moved ? 2 : 1);
      if (n == 5)
         save_core_tpak(1, "tpak2", 2);
   }
   memset(&iface, 0, sizeof(iface));
   iface.interface_version = no_version ? 0 : 1;
   iface.num_items         = srm_left ? n - 1 : n;
   iface.item_size         = sizeof(items[0]);
   iface.items             = srm_left ? items + 1 : items;
   iface.loaded            = item_loaded;
   iface.can_snapshot      = strcmp(mode, "snapshot") && strcmp(mode, "cap")
      && strcmp(mode, "steepsf") && strcmp(mode, "steepgf") && !snap_mode()
      ? NULL : item_can_snapshot;
   iface.legacy_load       = wants_legacy() ? item_legacy_load : NULL;
   if (scope_mode())
   {
      iface.blob_load = scope_blob_load;
      iface.blob_save = scope_blob_save;
      iface.blob_size = scope_blob_size;
   }
   iface.request           = cfile_mode() && strcmp(mode, "cfilenreq")
      ? item_request : NULL;
   iface.get_result        = cfile_mode() && strcmp(mode, "cfilenreq")
      ? item_get_result : NULL;
   iface.redirect          = cfile_mode() ? item_redirect : NULL;
   iface.entries           = entries_enabled() ? &entries_iface : NULL;
   /* issues: an item with no file, left out; the core reads why. */
   if (!strcmp(mode, "issues"))
      items[1].path        = NULL;
   in_set                  = 1;
   if (!environ_cb(RETRO_ENVIRONMENT_SET_SAVE_INTERFACE, &iface))
      log_line("registration refused");
   in_set                  = 0;
   if (!strcmp(mode, "issues") && front.get_issues)
   {
      const struct retro_save_issue *issues = NULL;
      unsigned i, count = front.get_issues(&issues);
      for (i = 0; i < count; i++)
      {
         char line[64];
         snprintf(line, sizeof(line), "issue %u %u %u", issues[i].item,
               issues[i].field, issues[i].verdict);
         log_line(line);
      }
   }
}

static enum card_option_value read_card_option(void)
{
   struct retro_variable var;
   var.key   = "save_core_card";
   var.value = NULL;
   environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);
   if (!var.value)
      return CARD_GAME;
   if (!strcmp(var.value, "shared"))
      return CARD_SHARED;
   if (!strcmp(var.value, "none"))
      return CARD_NONE;
   return !strcmp(var.value, "odd") ? CARD_ODD : CARD_GAME;
}

static void apply_card_option(void)
{
   enum card_option_value value = read_card_option();
   if (value == scope_seen)
      return;
   scope_seen = value;
   if (scope_behavior == 2)
      return;
   if (scope_behavior != 1)
      scope_applied = value;
   no_version = scope_behavior == 3;
   if (scope_behavior >= 6 && scope_behavior <= 10)
      card[0] = 0x63;
   register_items(3);
   if (scope_behavior >= 6 && scope_behavior <= 10)
   {
      memset(card, 0, sizeof(card));
      scope_report_frame = true;
   }
   no_version = 0;
}

static bool RETRO_CALLCONV scope_display_update(void)
{
   if (scope_mode() && scope_behavior == 4)
      apply_card_option();
   return false;
}

void save_core_scope_behavior(unsigned behavior)
{
   scope_behavior = behavior;
   scope_chain_step = 0;
}

#define PAIR_SAV 0x101
static const struct retro_subsystem_memory_info pair_memory[] = {
   { "sav", PAIR_SAV } };
static const struct retro_subsystem_rom_info pair_roms[] = {
   { "B", "bin", true, false, true, pair_memory, 1 } };
static const struct retro_subsystem_info pair[] = {
   { "Pair", "pair", pair_roms, 1, 1 },
   { NULL, NULL, NULL, 0, 0 } };

void retro_set_environment(retro_environment_t cb)
{
   struct retro_core_options_update_display_callback display;
   bool no_game = false;
   environ_cb   = cb;
   display.callback = scope_display_update;
   cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
   cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)pair);
   cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void*)scope_vars);
   cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &display);
}
void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { (void)cb; }
void retro_set_input_poll(retro_input_poll_t cb) { (void)cb; }
void retro_set_input_state(retro_input_state_t cb) { (void)cb; }

void retro_init(void)
{
   const char *path = getenv("SAVE_CORE_INIT_ITEM");
   if (!path)
      return;
   strncpy(init_path, path, sizeof(init_path) - 1);
   strcpy(mode, "initname");
   moved = 0;
   log_line("init named");
   register_items(1);
}

/* The frontend's last write must have read the buffers already. */
void retro_deinit(void)
{
   ent_reset();
   memset(wram, 0xee, sizeof(wram));
   memset(iram, 0xee, sizeof(iram));
   memset(eep, 0xee, sizeof(eep));
   memset(card, 0xee, sizeof(card));
   log_line("deinit");
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

/* SAVE_CORE_IN_MEMORY set: the content comes in memory.
 * SAVE_CORE_ARCHIVE set: the core takes zip archives itself. */
void retro_get_system_info(struct retro_system_info *info)
{
   bool in_memory = getenv("SAVE_CORE_IN_MEMORY") != NULL;
   bool archive   = getenv("SAVE_CORE_ARCHIVE") != NULL;
   memset(info, 0, sizeof(*info));
   info->library_name     = "save_core";
   info->library_version  = library_version;
   if (in_memory)
      info->valid_extensions = archive ? "bin|ips|zip" : "bin|ips";
   else
      info->valid_extensions = archive ? "bin|zip" : "bin";
   info->need_fullpath    = !in_memory;
   info->block_extract    = archive;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   memset(info, 0, sizeof(*info));
   info->geometry.base_width   = 16;
   info->geometry.base_height  = 16;
   info->geometry.max_width    = 16;
   info->geometry.max_height   = 16;
   info->timing.fps            = fps;
   info->timing.sample_rate    = 48000.0;
}

void retro_set_controller_port_device(unsigned port, unsigned device) { (void)port; (void)device; }
void retro_reset(void) { }

/* "run after": the next retro_run() after a mid-game registration,
 * which loaded() must come before. */
void retro_run(void)
{
   if (!ran)
      log_line("run");
   if (scope_mode())
   {
      if (scope_report_frame)
      {
         char line[64];
         snprintf(line, sizeof(line), "scope frame %u",
               sum(card, CARD_SIZE, NULL, 0));
         log_line(line);
         scope_report_frame = false;
      }
      apply_card_option();
   }
   if (!ran && (!strcmp(mode, "foreign_late") || !strcmp(mode, "foreign_close")
            || !strcmp(mode, "foreign_stale")))
      save_core_foreign_late();
   if (!strncmp(mode, "foreign", 7) && runs == 1)
   {
      char line[64];
      snprintf(line, sizeof(line), "tpak_bytes %u",
            sum(tpak[0], TPAK_SIZE, NULL, 0));
      log_line(line);
   }
   if (!ran && !strcmp(mode, "foreign_swap"))
   {
      tpak[0][1] = 0x44;
      save_core_foreign_swap();
   }
   if (!ran && !strcmp(mode, "foreign_dupe") && front.get_path)
   {
      char path[512];
      if (front.get_path(3, path, sizeof(path))
            && !front.get_path(4, path, sizeof(path)))
         log_line("tpak2 no path");
   }
   if (!ran && !strcmp(mode, "conflict"))
   {
      conflicting = 1;
      register_items(2);
      register_items(2);
      conflicting = 0;
   }
   if (!ran && (!strcmp(mode, "typechange") || !strcmp(mode, "typewait")
            || !strncmp(mode, "typelost", 8) || !strcmp(mode, "typeretire")
            || !strcmp(mode, "tpakmove") || !strcmp(mode, "grow")))
   {
      /* tpakmove, typewait, typelost, typeretire: a change the move
       * must not read over. */
      if (     !strcmp(mode, "tpakmove") || !strcmp(mode, "typewait")
            || !strncmp(mode, "typelost", 8) || !strcmp(mode, "typeretire"))
         wram[1] = 0x44;
      moved = 1;
      register_items(2);
   }
   if (!ran && !strcmp(mode, "depart"))
   {
      wram[1]  = 0x44;
      departed = 1;
      register_items(1);
   }
   if (!ran && (!strcmp(mode, "dropset") || !strcmp(mode, "dropnow")))
   {
      wram[1] = 0x44;
      dup_id  = 1;
      register_items(2);
      dup_id  = 0;
      /* dropnow: the full set again at once. */
      if (!strcmp(mode, "dropnow"))
         register_items(2);
   }
   /* typeretire, once asked: a change, then a refused set ends the
    * marked item while its worker owes the copy. */
   if (again && !strcmp(mode, "typeretire"))
   {
      again       = 0;
      wram[2]     = 0x66;
      no_version  = 1;
      register_items(2);
      no_version  = 0;
      log_line("dropped");
   }
   /* typelate, once asked: the move, the image as it is */
   if (again && !strcmp(mode, "typelate"))
   {
      again = 0;
      moved = 1;
      register_items(2);
      log_line("moved");
   }
   if (again)
   {
      again = 0;
      log_line("register again");
      register_items(2);
   }
   if (     runs++ == 1
         && (!strcmp(mode, "grow") || !strcmp(mode, "tpakmove")))
      log_line("run again");
   ran = 1;
   if (late_frames > 0 && --late_frames == 0)
   {
      late_frames = -1;
      late_run    = 1;
      log_line("register card");
      register_items(3);
   }
   else if (late_run && (!late_after_rollback || late_rolled))
   {
      late_run = 0;
      log_line("run after");
   }
   state[0]++;
   video_cb(frame, 16, 16, 16 * sizeof(uint32_t));
}

static int steep(void) { return !strncmp(mode, "steep", 5); }

uint8_t *save_core_eep(void) { return eep; }

/* A state without the save items, for run-ahead; steep keeps eep. */
size_t retro_serialize_size(void)
{
   return state_pad ? STATE_PAD : sizeof(state) + (steep() ? EEP_SIZE : 0);
}

bool retro_serialize(void *data, size_t size)
{
   if (size < sizeof(state))
      return false;
   memset(data, 0, size);
   memcpy(data, state, sizeof(state));
   if (steep() && size >= sizeof(state) + EEP_SIZE)
      memcpy((uint8_t*)data + sizeof(state), eep, EEP_SIZE);
   return true;
}

bool retro_unserialize(const void *data, size_t size)
{
   unserializes++;
   if (size < sizeof(state))
      return false;
   memcpy(state, data, sizeof(state));
   if (steep() && size >= sizeof(state) + EEP_SIZE)
      memcpy(eep, (const uint8_t*)data + sizeof(state), EEP_SIZE);
   if (cfile_mode())
   {
      log_line("cunser");
      if (cfile_overwrite_byte)
      {
         memset(cfile_mem, cfile_overwrite_byte, sizeof(cfile_mem));
         if (strcmp(mode, "cfileov"))
            cfile_write_disk(cfile_mem, sizeof(cfile_mem));
      }
   }
   if (!strcmp(mode, "steepsr"))
      register_items(2);
   if (late_run)
      late_rolled = 1;
   return true;
}
void retro_cheat_reset(void) { }
void retro_cheat_set(unsigned i, bool e, const char *c) { (void)i; (void)e; (void)c; }

static void check_file(const char *content_path)
{
   char text[512];
   char line[64];
   size_t n;
   int byte;
   FILE *f = fopen(content_path, "rb");
   if (!f)
      return;
   n = fread(text, 1, sizeof(text) - 1, f);
   fclose(f);
   text[n] = '\0';
   if (!strncmp(text, "mode:", 5))
   {
      strncpy(mode, text + 5, sizeof(mode) - 1);
      rereg_legacy = rereg_loaded = !strcmp(mode, "reregister");
      return;
   }
   if (strncmp(text, "check:", 6))
      return;
   byte = -1;
   if ((f = fopen(text + 6, "rb")))
   {
      byte = fgetc(f);
      fclose(f);
   }
   snprintf(line, sizeof(line), "check %02x", byte & 0xff);
   log_line(line);
}

bool retro_load_game(const struct retro_game_info *game)
{
   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
   struct retro_save_frontend_interface fi;
   const char *base;
   char line[600];

   ran         = 0;
   special     = 0;
   unloading   = 0;
   runs        = 0;
   busy        = 0;
   eep_ready   = 0;
   moved       = 0;
   grown       = 0;
   departed    = 0;
   late_frames = -1;
   late_run    = 0;
   mode[0]     = '\0';
   memset(wram, 0, sizeof(wram));
   memset(iram, 0, sizeof(iram));
   memset(eep, 0, sizeof(eep));
   memset(card, 0, sizeof(card));
   memset(tpak, 0, sizeof(tpak));
   memset(rtc, 0, sizeof(rtc));
   memset(cfile_mem, 0, sizeof(cfile_mem));
   cfile_path[0]        = '\0';
   cfile_flush_polls    = 0;
   cfile_flush_left     = 0;
   cfile_reload_polls   = 0;
   cfile_reload_left    = 0;
   cfile_reload_fail    = 0;
   cfile_overwrite_byte = 0;
   cfile_flushes        = 0;
   cfile_reloads        = 0;
   ent_reset();
   base = game && game->path ? strrchr(game->path, '/') : NULL;
   snprintf(line, sizeof(line), "load %s", base ? base + 1 : "?");
   log_line(line);
   if (game && game->path)
      check_file(game->path);
   if (scope_mode())
   {
      scope_applied = scope_seen = read_card_option();
      scope_behavior = 0;
      scope_report_frame = false;
   }
   /* fresh: save RAM holds this before the load */
   if (!strcmp(mode, "fresh"))
   {
      memset(wram, 0x5a, sizeof(wram));
      memset(iram, 0x5a, sizeof(iram));
   }
   if (     !strcmp(mode, "free")
         && !(freed = (uint8_t*)calloc(1, WRAM_SIZE)))
      return false;

   memset(&fi, 0, sizeof(fi));
   fi.interface_version = 1;
   fi.storage_kinds     =
      RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
      | RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE);
   if (scope_mode())
      fi.storage_kinds |= RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_FRONTEND_BLOB);
   fi.item_flags        = RETRO_SAVE_FLAG_EXACT_SIZE
      | RETRO_SAVE_FLAG_UNLOAD_WRITES;
   fi.features          = RETRO_SAVE_FEATURE_LEGACY_LOAD
      | RETRO_SAVE_FEATURE_REQUESTS;
   if (!strncmp(mode, "foreign", 7) || scope_mode())
      fi.features |= RETRO_SAVE_FEATURE_FOREIGN;
   if (scope_mode())
      fi.item_flags |= RETRO_SAVE_FLAG_SCOPE_OPTION;
   if (entries_enabled())
   {
      fi.features |= RETRO_SAVE_FEATURE_EVENTS | RETRO_SAVE_FEATURE_ENTRIES;
      if (!ent_seed())
         return false;
   }
   memset(&front, 0, sizeof(front));
   /* nosram: no save RAM reported either */
   if (!strcmp(mode, "oldcore") || !strcmp(mode, "nosram"))
      log_line("old core");
   /* noget: a SET with no GET before it. */
   else if (!strcmp(mode, "noget"))
      register_items(2);
   else if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_FRONTEND_INTERFACE, &fi)
         || fi.instance != RETRO_SAVE_INSTANCE_PRIMARY)
      log_line("no save interface");
   else
   {
      front = fi;
      /* initname: another type than retro_init() named. */
      if (!strcmp(mode, "initname"))
         moved = 1;
      if (!strcmp(mode, "typeboot"))
         moved = boot_type;
      if (!strcmp(mode, "foreign_dupe"))
         register_items(5);
      else if (!strcmp(mode, "foreign_swap"))
         register_items(4);
      else if (strcmp(mode, "foreign_late") && strcmp(mode, "foreign_stale"))
         register_items(2);
      if (cfile_mode() && front.get_path)
      {
         front.get_path(1, cfile_path, sizeof(cfile_path));
         cfile_read_disk(cfile_mem, sizeof(cfile_mem));
      }
      /* roots: the type changes before the content's folders are set. */
      if (!strcmp(mode, "roots"))
      {
         moved = 1;
         register_items(2);
      }
   }
   return environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
}

/* "pair": its one rom as a game, its memory save RAM's */
bool retro_load_game_special(unsigned t, const struct retro_game_info *g, size_t n)
{
   if (t != pair[0].id || n != 1 || !retro_load_game(g))
      return false;
   special = 1;
   return true;
}

/* An emulated power-off that writes the save, and a change to the eep
 * item, whose image is taken before. */
void retro_unload_game(void)
{
   unloading = 1;
   if (!strcmp(mode, "snapflag") || !strcmp(mode, "frozen"))
      register_items(2);
   wram[0] = 0x5a;
   if (!strcmp(mode, "foreign_late"))
      tpak[0][0] = 0x33;
   if (!strcmp(mode, "snapleave") || !strcmp(mode, "frozen"))
   {
      srm_left = 1;
      register_items(2);
      srm_left = 0;
   }
   if (!strcmp(mode, "frozen"))
      wram[1] = 0x6b;
   eep[0]  = 0xa5;
   if (freed)
   {
      memset(freed, 0xdd, WRAM_SIZE);
      memset(iram, 0xdd, sizeof(iram));
      free(freed);
      freed = NULL;
   }
   log_line("unload");
}

unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

/* Save RAM keeps answering for the frontend's other users. */
void *retro_get_memory_data(unsigned id)
{
   if (id == PAIR_SAV)
      return special ? wram : NULL;
   if (id == RETRO_MEMORY_RTC)
      return strcmp(mode, "rtc") ? NULL : rtc;
   return id == RETRO_MEMORY_SAVE_RAM && strcmp(mode, "nosram") ? wram : NULL;
}
size_t retro_get_memory_size(unsigned id)
{
   if (id == PAIR_SAV)
      return special ? WRAM_SIZE : 0;
   if (id == RETRO_MEMORY_RTC)
      return strcmp(mode, "rtc") ? 0 : sizeof(rtc);
   return id == RETRO_MEMORY_SAVE_RAM && strcmp(mode, "nosram")
      ? WRAM_SIZE : 0;
}
