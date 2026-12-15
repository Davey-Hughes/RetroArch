/* The E2E harness's core: save RAM of SAVE_E2E_SRAM bytes (default
 * 8192), loaded and written by the frontend.
 *
 * SAVE_E2E_TOUCH_FRAME=n: at frame n, fills save RAM with the bytes
 *    run.py expects (seed SAVE_E2E_SEED) and creates SAVE_E2E_MARK.
 * SAVE_E2E_TOUCH_ONCE=1: a touch whose mark is there already is
 *    skipped, so a reload in the same run touches nothing.
 * SAVE_E2E_TOUCH_EVERY=1: every frame fills save RAM from seed
 *    SAVE_E2E_SEED plus the frame number.
 * SAVE_E2E_FRAME_MS: sleeps that long each frame, so frames take time
 *    with the null drivers.
 * SAVE_E2E_LATE=n: reports no save RAM before frame n.
 * SAVE_E2E_RTC=n: an RTC of n bytes (seed SAVE_E2E_SEED + 1), reported
 *    with save RAM.
 * SAVE_E2E_IGNORE_LOAD=1: a state load reports success, changes nothing.
 * SAVE_E2E_FIRST_RUN=<file>: the first retro_run() writes save RAM there.
 * SAVE_E2E_IN_MEMORY=1: the content comes in memory (need_fullpath off).
 * SAVE_E2E_CALLS=<file>: appends a line to it for each retro_load_game
 *    ("load"), retro_unload_game ("unload"), retro_reset ("reset") and
 *    retro_unserialize ("unserialize").
 * SAVE_E2E_BLOB=n: registers a single frontend-owned BLOB item
 *    ("game.blob" in SAVE_DIR, claiming RETRO_MEMORY_SAVE_RAM) of n bytes;
 *    touches fill it instead of save RAM when SAVE_E2E_SRAM=0.
 * SAVE_E2E_BLOB_FAIL=1: blob_save() returns false.
 * SAVE_E2E_CART, SAVE_E2E_CART_2: game keys of foreign cartridge saves
 *    (16-byte buffers, or a blob with SAVE_E2E_BLOB).
 * SAVE_E2E_CART_EXTENSION, SAVE_E2E_CART_LEGACY: primary and legacy extensions.
 * SAVE_E2E_CART_HOST_SLOT=1: the subsystem declares host SRAM.
 * SAVE_E2E_CART_MOVE=1: re-register cart 1 on a new port and attach cart 2.
 * SAVE_E2E_CART_RESET, SAVE_E2E_CART_REREG, SAVE_E2E_CART_TOUCH:
 *    require reset, re-register from blob_load(), or edit after fill. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro.h>
#include <retro_timers.h>

static retro_environment_t env_cb;
static retro_video_refresh_t video_cb;
static retro_input_poll_t poll_cb;
static unsigned char *sram, *rtc, *blob;
static size_t sram_size, rtc_size, blob_len;
static long frame, touch_frame = -1, late_frame, ignore_load, touch_every;
static long blob_fail;
static struct retro_save_item blob_item;
#define CART_SIZE 16
static unsigned char carts[2][CART_SIZE];
static struct retro_save_segment cart_segs[2];
static struct retro_save_item cart_items[2];
static struct retro_save_interface cart_interface;
static bool cart_filled;
static bool cart_moved;
static const struct retro_subsystem_memory_info cart_memory[] = {
   { "srm", RETRO_MEMORY_SAVE_RAM }
};
static struct retro_subsystem_rom_info cart_rom[] = {
   { "Host", "bin", true, false, true, NULL, 0 }
};
static const struct retro_subsystem_info cart_subsystems[] = {
   { "Cartridge Host", "cart_host", cart_rom, 1, 1 },
   { NULL, NULL, NULL, 0, 0 }
};
static unsigned frame_ms, seed;
static unsigned fb[16 * 16];
/* SAVE_E2E_TOUCHES: "frame:seed,..."; each makes <mark>-<seed> */
#define MAX_TOUCHES 8
static long touches[MAX_TOUCHES][2];
static unsigned touch_num;

static long env_long(const char *name, long fallback)
{
   const char *v = getenv(name);
   return v && *v ? atol(v) : fallback;
}

static void calls_add(const char *what)
{
   const char *path = getenv("SAVE_E2E_CALLS");
   FILE *f;
   if (path && *path && (f = fopen(path, "ab")))
   {
      fprintf(f, "%s\n", what);
      fclose(f);
   }
}

/* SAVE_E2E_TOUCH_ONCE and a touch's mark is there: it touched already */
static bool marked(const char *path)
{
   FILE *f;
   if (!env_long("SAVE_E2E_TOUCH_ONCE", 0) || !(f = fopen(path, "rb")))
      return false;
   fclose(f);
   return true;
}

/* The same generator as run.py's pattern(). */
static void fill(unsigned char *p, size_t len, unsigned s)
{
   size_t i;
   for (i = 0; i < len; i++)
   {
      s    = s * 1103515245u + 12345u;
      p[i] = (unsigned char)(s >> 16);
   }
}

RETRO_API void retro_set_environment(retro_environment_t cb)
{
   bool no_game = false;
   const char *cart = getenv("SAVE_E2E_CART");
   env_cb       = cb;
   cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
   if (cart && *cart)
   {
      bool slot = env_long("SAVE_E2E_CART_HOST_SLOT", 0) != 0;
      cart_rom[0].memory = slot ? cart_memory : NULL;
      cart_rom[0].num_memory = slot ? 1 : 0;
      cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)cart_subsystems);
   }
}
RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { (void)cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { (void)cb; }
RETRO_API void retro_init(void) { }
RETRO_API void retro_deinit(void) { }
RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }

RETRO_API void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name     = "save_e2e";
   info->library_version  = "1";
   info->valid_extensions = "bin";
   info->need_fullpath    = !env_long("SAVE_E2E_IN_MEMORY", 0);
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info)
{
   memset(info, 0, sizeof(*info));
   info->timing.fps            = 60.0;
   info->timing.sample_rate    = 48000.0;
   info->geometry.base_width   = 16;
   info->geometry.base_height  = 16;
   info->geometry.max_width    = 16;
   info->geometry.max_height   = 16;
   info->geometry.aspect_ratio = 1.0f;
}

RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device)
{
   (void)port;
   (void)device;
}
RETRO_API void retro_reset(void) { calls_add("reset"); }

static size_t RETRO_CALLCONV e2e_blob_size(unsigned item)
{
   (void)item;
   return blob_len;
}

static bool RETRO_CALLCONV e2e_blob_save(unsigned item,
      void *buf, size_t len)
{
   (void)item;
   if (blob_fail || !blob || len < blob_len)
      return false;
   memcpy(buf, blob, blob_len);
   return true;
}

static bool RETRO_CALLCONV e2e_blob_load(unsigned item,
      const void *buf, size_t len)
{
   unsigned char *next;
   (void)item;
   if (len == 0 || (cart_interface.num_items && blob_fail))
      return false;
   next = (unsigned char*)malloc(len);
   if (!next)
      return false;
   memcpy(next, buf, len);
   free(blob);
   blob     = next;
   blob_len = len;
   if (cart_interface.num_items && env_long("SAVE_E2E_CART_REREG", 0))
   {
      calls_add("blob_rereg");
      return env_cb(RETRO_ENVIRONMENT_SET_SAVE_INTERFACE, &cart_interface);
   }
   return true;
}

static void RETRO_CALLCONV cart_loaded(unsigned item)
{
   bool is_blob = cart_items[item].storage == RETRO_SAVE_STORAGE_FRONTEND_BLOB;
   const unsigned char *data = is_blob ? blob : carts[item];
   size_t i, len             = is_blob ? blob_len : CART_SIZE;
   unsigned sum              = 0;
   char line[64];
   for (i = 0; i < len; i++)
      sum += data[i];
   snprintf(line, sizeof(line), "cart %u %u", item, sum);
   calls_add(line);
   cart_filled = true;
}

static bool cart_register(const char *key)
{
   static const char *legacy[2];
   const char *extension = getenv("SAVE_E2E_CART_EXTENSION");
   struct retro_save_frontend_interface front;
   unsigned i;
   memset(&front, 0, sizeof(front));
   front.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   front.storage_kinds     =
        RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_FRONTEND_BUFFER)
      | RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_FRONTEND_BLOB);
   front.features          = RETRO_SAVE_FEATURE_FOREIGN;
   front.item_flags        = RETRO_SAVE_FLAG_RELOAD_NEEDS_RESET;
   if (!env_cb(RETRO_ENVIRONMENT_GET_SAVE_FRONTEND_INTERFACE, &front)
         || !(front.features & RETRO_SAVE_FEATURE_FOREIGN))
      return false;
   if (!cart_moved)
      memset(carts, 0, sizeof(carts));
   memset(cart_items, 0, sizeof(cart_items));
   memset(&cart_interface, 0, sizeof(cart_interface));
   cart_items[0].game_key = key;
   cart_items[1].game_key = getenv("SAVE_E2E_CART_2");
   cart_interface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
   cart_interface.item_size         = sizeof(cart_items[0]);
   cart_interface.items             = cart_items;
   cart_interface.loaded            = cart_loaded;
   if (blob)
   {
      cart_interface.blob_size = e2e_blob_size;
      cart_interface.blob_save = e2e_blob_save;
      cart_interface.blob_load = e2e_blob_load;
   }
   for (i = 0; i < 2 && cart_items[i].game_key && *cart_items[i].game_key; i++)
   {
      bool is_blob = blob && (!cart_moved || i == 0);
      struct retro_save_item *item = &cart_items[i];
      cart_segs[i].data     = carts[i];
      cart_segs[i].size     = CART_SIZE;
      item->id             = i == 0 ? (cart_moved ? "cart3" : "cart1") : "cart2";
      item->label          = i == 0 ? "Cartridge 1" : "Cartridge 2";
      item->storage        = is_blob ? RETRO_SAVE_STORAGE_FRONTEND_BLOB
         : RETRO_SAVE_STORAGE_FRONTEND_BUFFER;
      item->root           = RETRO_SAVE_ROOT_FRONTEND;
      item->path           = extension && *extension ? extension : "srm";
      item->scope          = RETRO_SAVE_SCOPE_OTHER_CONTENT;
      item->port           = i == 0 && cart_moved ? 3 : i + 1;
      item->legacy_memory  = RETRO_SAVE_NO_LEGACY_MEMORY;
      item->segments       = is_blob ? NULL : &cart_segs[i];
      item->num_segments   = is_blob ? 0 : 1;
      legacy[0] = getenv("SAVE_E2E_CART_LEGACY");
      if (legacy[0] && *legacy[0])
         item->legacy_paths = legacy;
      if (env_long("SAVE_E2E_CART_RESET", 0))
         item->flags = RETRO_SAVE_FLAG_RELOAD_NEEDS_RESET;
      if (i == 0 && env_long("SAVE_E2E_CART_UNLOAD", 0))
         item->flags |= RETRO_SAVE_FLAG_UNLOAD_WRITES;
      cart_interface.num_items++;
   }
   return env_cb(RETRO_ENVIRONMENT_SET_SAVE_INTERFACE, &cart_interface);
}

static void fill_target(unsigned s)
{
   if (blob && blob_len)
      fill(blob, blob_len, s);
   if (sram && sram_size)
      fill(sram, sram_size, s);
}

static void touch_list(void)
{
   unsigned i;
   for (i = 0; i < touch_num; i++)
   {
      if (frame == touches[i][0])
      {
         char path[1024];
         const char *mark = getenv("SAVE_E2E_MARK");
         FILE *f;
         if (!mark || !*mark)
         {
            fill_target((unsigned)touches[i][1]);
            continue;
         }
         snprintf(path, sizeof(path), "%s-%ld", mark, touches[i][1]);
         if (marked(path))
            continue;
         fill_target((unsigned)touches[i][1]);
         if ((f = fopen(path, "wb")))
            fclose(f);
      }
   }
}

static void first_run(void)
{
   const char *path = getenv("SAVE_E2E_FIRST_RUN");
   FILE *f;
   if (path && *path && (f = fopen(path, "wb")))
   {
      fwrite(sram, 1, sram_size, f);
      fclose(f);
   }
}

RETRO_API void retro_run(void)
{
   if (cart_filled && env_long("SAVE_E2E_CART_TOUCH", 0))
   {
      if (blob)
         blob[0] = 0x44;
      else
         carts[0][0] = 0x44;
   }
   if (cart_interface.num_items == 1 && !cart_moved
         && env_long("SAVE_E2E_CART_MOVE", 0))
   {
      cart_moved = true;
      if (cart_register(getenv("SAVE_E2E_CART")))
         calls_add("cart move");
   }
   if (!frame)
      first_run();
   touch_list();
   if (frame == touch_frame)
   {
      const char *mark = getenv("SAVE_E2E_MARK");
      FILE *f;
      if (!mark || !*mark || !marked(mark))
      {
         fill_target(seed);
         if (mark && *mark && (f = fopen(mark, "wb")))
            fclose(f);
      }
   }
   if (touch_every)
      fill_target(seed + (unsigned)frame);
   frame++;
   poll_cb();
   video_cb(fb, 16, 16, 16 * sizeof(*fb));
   if (frame_ms)
      retro_sleep(frame_ms);
}

/* A state is save RAM alone, so a load rolls it back. */
RETRO_API size_t retro_serialize_size(void) { return sram_size; }
RETRO_API bool retro_serialize(void *data, size_t len)
{
   if (!sram || len < sram_size)
      return false;
   memcpy(data, sram, sram_size);
   return true;
}
RETRO_API bool retro_unserialize(const void *data, size_t len)
{
   calls_add("unserialize");
   if (!sram || len < sram_size)
      return false;
   if (!ignore_load)
      memcpy(sram, data, sram_size);
   return true;
}
RETRO_API void retro_cheat_reset(void) { }
RETRO_API void retro_cheat_set(unsigned i, bool on, const char *code)
{
   (void)i;
   (void)on;
   (void)code;
}

RETRO_API bool retro_load_game(const struct retro_game_info *game)
{
   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
   const char *cart = getenv("SAVE_E2E_CART");
   if (cart && !*cart)
      cart = NULL;
   (void)game;
   calls_add("load");
   if (!env_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
      return false;
   sram_size   = (size_t)env_long("SAVE_E2E_SRAM", 8192);
   touch_frame = env_long("SAVE_E2E_TOUCH_FRAME", -1);
   frame_ms    = (unsigned)env_long("SAVE_E2E_FRAME_MS", 0);
   seed        = (unsigned)env_long("SAVE_E2E_SEED", 1);
   late_frame  = env_long("SAVE_E2E_LATE", 0);
   ignore_load = env_long("SAVE_E2E_IGNORE_LOAD", 0);
   touch_every = env_long("SAVE_E2E_TOUCH_EVERY", 0);
   rtc_size    = (size_t)env_long("SAVE_E2E_RTC", 0);
   blob_len    = (size_t)env_long("SAVE_E2E_BLOB", 0);
   blob_fail   = env_long("SAVE_E2E_BLOB_FAIL", 0);
   cart_filled = false;
   cart_moved  = false;
   cart_interface.num_items = 0;
   if (rtc_size)
   {
      if (!(rtc = (unsigned char*)malloc(rtc_size)))
         goto fail;
      fill(rtc, rtc_size, seed + 1);
   }
   if (blob_len)
   {
      struct retro_save_interface iface;
      if (!(blob = (unsigned char*)calloc(1, blob_len)))
         goto fail;
      memset(&blob_item, 0, sizeof(blob_item));
      blob_item.id            = "blob";
      blob_item.label         = "Blob";
      blob_item.storage       = RETRO_SAVE_STORAGE_FRONTEND_BLOB;
      blob_item.root          = RETRO_SAVE_ROOT_SAVE_DIR;
      blob_item.path          = "game.blob";
      blob_item.legacy_memory = RETRO_MEMORY_SAVE_RAM;
      memset(&iface, 0, sizeof(iface));
      iface.interface_version = RETRO_SAVE_INTERFACE_VERSION;
      iface.num_items         = 1;
      iface.item_size         = sizeof(blob_item);
      iface.items             = &blob_item;
      iface.blob_size         = e2e_blob_size;
      iface.blob_save         = e2e_blob_save;
      iface.blob_load         = e2e_blob_load;
      if (!cart && !env_cb(RETRO_ENVIRONMENT_SET_SAVE_INTERFACE, &iface))
         goto fail;
   }
   if (cart && !cart_register(cart))
      goto fail;
   {
      const char *t = getenv("SAVE_E2E_TOUCHES");
      char *end;
      while (t && *t && touch_num < MAX_TOUCHES)
      {
         touches[touch_num][0] = strtol(t, &end, 10);
         if (*end != ':')
            break;
         touches[touch_num][1] = strtol(end + 1, &end, 10);
         touch_num++;
         if (*end != ',')
            break;
         t = end + 1;
      }
   }
   if (sram_size)
   {
      if (!(sram = (unsigned char*)calloc(1, sram_size)))
         goto fail;
      return true;
   }
   sram = NULL;
   return true;

fail:
   free(blob);
   free(rtc);
   blob     = NULL;
   blob_len = 0;
   rtc      = NULL;
   rtc_size = 0;
   return false;
}

RETRO_API bool retro_load_game_special(unsigned type,
      const struct retro_game_info *info, size_t num)
{
   const char *cart = getenv("SAVE_E2E_CART");
   if (type != cart_subsystems[0].id || num != 1 || !cart || !*cart)
      return false;
   calls_add("subsystem");
   return retro_load_game(info);
}

RETRO_API void retro_unload_game(void)
{
   calls_add("unload");
   if (cart_moved && (cart_items[0].flags & RETRO_SAVE_FLAG_UNLOAD_WRITES))
      carts[0][1] = 0x88;
   free(sram);
   free(rtc);
   free(blob);
   sram     = NULL;
   rtc      = NULL;
   blob     = NULL;
   blob_len = 0;
   cart_interface.num_items = 0;
   cart_filled = false;
}

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

RETRO_API void *retro_get_memory_data(unsigned id)
{
   if (frame < late_frame)
      return NULL;
   return id == RETRO_MEMORY_SAVE_RAM ? sram
      : id == RETRO_MEMORY_RTC ? rtc : NULL;
}

RETRO_API size_t retro_get_memory_size(unsigned id)
{
   if (frame < late_frame)
      return 0;
   return id == RETRO_MEMORY_SAVE_RAM ? sram_size
      : id == RETRO_MEMORY_RTC ? rtc_size : 0;
}
