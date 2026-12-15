#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../../save_items.h"
#include "../../../save_items_scope.h"
#include "../../../msg_hash.h"

static const struct retro_variable vars[] = {
   { "vmus", "VMUs; all|a1|tie|none|missing|odd|game|invalid_key" },
   { NULL, NULL }
};
static const struct retro_save_scope_choice a1[] = {
   { "a1", NULL, RETRO_SAVE_SCOPE_SHARED },
   { "tie", NULL, RETRO_SAVE_SCOPE_SHARED },
   { "all", NULL, RETRO_SAVE_SCOPE_SHARED },
   { "game", "serial", RETRO_SAVE_SCOPE_GAME },
   { "none", NULL, RETRO_SAVE_SCOPE_NONE },
   { "odd", NULL, 999 },
   { "invalid_key", "other", RETRO_SAVE_SCOPE_GAME }
};
static const struct retro_save_scope_choice a2[] = {
   { "all", NULL, RETRO_SAVE_SCOPE_SHARED },
   { "game", "serial", RETRO_SAVE_SCOPE_GAME },
   { "a1", "serial", RETRO_SAVE_SCOPE_GAME },
   { "tie", "serial", RETRO_SAVE_SCOPE_GAME }
};
static const struct retro_save_scope_option map_a1 = {
   "vmus", a1, sizeof(a1) / sizeof(a1[0])
};
static const struct retro_save_scope_option map_a2 = {
   "vmus", a2, sizeof(a2) / sizeof(a2[0])
};
static core_option_manager_t *opts;
static save_items_state_t *state;
static save_item_t cards[3];
static save_items_set_t set;
static unsigned calls;
static unsigned outcome;
static const char *expected_value;
static bool clearing;

void RARCH_LOG(const char *fmt, ...) { (void)fmt; }
void RARCH_ERR(const char *fmt, ...) { (void)fmt; }
void RARCH_WARN(const char *fmt, ...) { (void)fmt; }
void RARCH_DBG(const char *fmt, ...) { (void)fmt; }
const char *msg_hash_to_str(enum msg_hash_enums msg) { (void)msg; return ""; }

static void scope_done(const char *id, const char *value, unsigned result)
{
   assert(save_items_scope_busy() == clearing);
   assert(!strcmp(id, "a1") && !strcmp(value, expected_value));
   calls++;
   outcome = result;
}

static void test_scope_targets(void)
{
   save_items_scope_target_t rows[9];
   unsigned others[2] = { 7, 7 };
   memset(rows, 0, sizeof(rows));
   assert(!save_items_scope_option(3));
   assert(!save_items_scope_option(SAVE_ITEMS_SCOPE_REMOVED));
   assert(!save_items_scope_targets(0, NULL, rows, 9));
   assert(!save_items_scope_targets(3, opts, rows, 9));
   assert(save_items_scope_targets(0, opts, NULL, 9) == 8);
   assert(save_items_scope_targets(0, opts, rows, 1) == 8);
   assert(!strcmp(rows[0].value, "all") && rows[0].current && !rows[1].value);
   assert(save_items_scope_targets(0, opts, rows, 9) == 8);
   assert(!strcmp(rows[1].value, "a1") && rows[1].others == 1);
   assert(rows[4].scope == SAVE_ITEMS_SCOPE_UNMAPPED);
   assert(rows[5].scope == SAVE_ITEMS_SCOPE_UNMAPPED);
   assert(rows[7].scope == SAVE_ITEMS_SCOPE_UNMAPPED && !rows[8].value);
   assert(save_items_scope_others(0, "a1", opts, others, 1) == 1);
   assert(others[0] == 1 && others[1] == 7);
   assert(!save_items_scope_others(0, "all", opts, NULL, 0));
   assert(!save_items_scope_others(0, "not-a-value", opts, NULL, 0));
   opts->opts[0].index = opts->opts[0].vals->size;
   assert(save_items_scope_targets(0, opts, rows, 9) == 8 && !rows[0].current);
}

static void test_scope_fewest(void)
{
   size_t idx;
   assert(core_option_manager_get_val_idx(opts, 0, "game", &idx));
   opts->opts[0].index = idx;
   assert(!strcmp(save_items_scope_pick(0, RETRO_SAVE_SCOPE_SHARED, NULL, opts), "a1"));
   assert(!save_items_scope_pick(0, RETRO_SAVE_SCOPE_SHARED, "unknown", opts));
   assert(!save_items_scope_pick(0, RETRO_SAVE_SCOPE_ACCESSORY, NULL, opts));
   assert(core_option_manager_get_val_idx(opts, 0, "tie", &idx));
   opts->opts[0].index = idx;
   assert(!strcmp(save_items_scope_pick(0, RETRO_SAVE_SCOPE_SHARED, NULL, opts), "tie"));
}

static void test_scope_switch(void)
{
   unsigned i;
   unsigned others = 88;
   unsigned count = 99;
   expected_value = "game";
   assert(save_items_scope_start(0, "missing-key", false, opts, NULL, 0,
         NULL, scope_done) == RETRO_SAVE_RESULT_UNSUPPORTED);
   assert(save_items_scope_start(0, "tie", false, opts, &others, 1,
         &count, scope_done) == RETRO_SAVE_RESULT_DONE);
   assert(others == 88 && !count && !calls);
   assert(save_items_scope_start(0, "game", true, opts, &others, 1,
         &count, scope_done) == RETRO_SAVE_RESULT_PENDING);
   assert(!count && others == 88);
   assert(!calls && save_items_scope_busy());
   save_items_scope_registered(opts, true);
   for (i = 0; i < SAVE_ITEMS_SCOPE_FRAMES - 1; i++)
      save_items_scope_ran();
   save_items_scope_finish(opts);
   assert(!calls && save_items_scope_busy());
   save_items_scope_ran();
   assert(!calls);
   save_items_scope_finish(opts);
   assert(calls == 1 && outcome == SAVE_ITEMS_SCOPE_REFUSED);
   assert(!strcmp(core_option_manager_get_val(opts, 0), "game"));

   expected_value = "all";
   assert(save_items_scope_start(0, "all", true, opts, NULL, 0,
         NULL, scope_done) == RETRO_SAVE_RESULT_PENDING);
   cards[0].item.scope = RETRO_SAVE_SCOPE_SHARED;
   save_items_scope_registered(opts, true);
   assert(calls == 1);
   save_items_scope_finish(opts);
   assert(calls == 2 && outcome == SAVE_ITEMS_SCOPE_NOT_COPIED);
}

static void test_scope_copy_carried(bool unload, bool filled, bool carried)
{
   save_items_set_t previous = set;
   save_item_t saved = cards[0];
   save_item_t outgoing;
   size_t game;
   unsigned before = calls;

   assert(core_option_manager_get_val_idx(opts, 0, "game", &game));
   core_option_manager_set_val(opts, 0, game, true);
   cards[0].item.scope = RETRO_SAVE_SCOPE_GAME;
   cards[0].foreign_canonical = NULL;
   cards[0].path = "game.bin";
   outgoing = cards[0];
   expected_value = "all";
   assert(save_items_scope_start(0, "all", true, opts, NULL, 0,
         NULL, scope_done) == RETRO_SAVE_RESULT_PENDING);
   previous.items = &outgoing;
   previous.num_items = 1;
   state->previous = &previous;
   state->registrations++;
   cards[0].path = "shared.bin";
   cards[0].item.scope = RETRO_SAVE_SCOPE_SHARED;
   save_items_scope_registered(opts, true);
   assert(save_items_scope_copy_requested("a1"));
   if (filled)
      save_items_scope_copy_result(SAVE_ITEMS_SCOPE_COPIED);
   outgoing = cards[0];
   state->registrations++;
   save_items_scope_registered(opts, true);
   if (carried)
      save_items_scope_copy_carried("a1");
   if (unload)
   {
      clearing = true;
      save_items_scope_clear();
      clearing = false;
   }
   else
      save_items_scope_finish(opts);
   assert(calls == before + 1 && outcome == (filled && carried
         ? SAVE_ITEMS_SCOPE_COPIED : SAVE_ITEMS_SCOPE_NOT_COPIED));
   save_items_scope_clear();
   assert(calls == before + 1);

   state->previous = NULL;
   cards[0] = saved;
}

static void test_scope_removed(void)
{
   const save_items_scope_removed_t *gone;
   expected_value = "none";
   assert(save_items_scope_start(0, "none", false, opts, NULL, 0,
         NULL, scope_done) == RETRO_SAVE_RESULT_PENDING);
   cards[0].left_out = true;
   save_items_scope_registered(opts, true);
   assert(!save_items_scope_removed(NULL));
   cards[0].left_out = false;
   save_items_scope_registered(opts, true);
   state->current = NULL;
   state->previous = &set;
   save_items_scope_registered(opts, true);
   assert(!save_items_scope_removed(NULL));
   save_items_scope_finish(opts);
   assert(calls == 3 && outcome == SAVE_ITEMS_SCOPE_SWITCHED);
   assert(save_items_scope_removed(&gone) == 1);
   assert(!strcmp(gone[0].id, "a1") && !strcmp(gone[0].label, "VMU A1"));
   expected_value = "game";
   assert(!strcmp(save_items_scope_pick(SAVE_ITEMS_SCOPE_REMOVED,
         RETRO_SAVE_SCOPE_GAME, "serial", opts), "game"));
   assert(save_items_scope_start(SAVE_ITEMS_SCOPE_REMOVED, "game", false,
         opts, NULL, 0, NULL, scope_done) == RETRO_SAVE_RESULT_PENDING);
   state->previous = NULL;
   state->current = &set;
   cards[0].item.scope = RETRO_SAVE_SCOPE_GAME;
   save_items_scope_registered(opts, true);
   assert(!save_items_scope_removed(NULL));
   save_items_scope_finish(opts);
   assert(calls == 4 && outcome == SAVE_ITEMS_SCOPE_SWITCHED);

   expected_value = "odd";
   assert(save_items_scope_start(0, "odd", false, opts, NULL, 0, NULL,
         scope_done) == RETRO_SAVE_RESULT_PENDING);
   state->previous = &set;
   state->current = NULL;
   save_items_scope_registered(opts, true);
   save_items_scope_finish(opts);
   assert(calls == 5 && outcome == SAVE_ITEMS_SCOPE_SWITCHED);
   assert(!save_items_scope_removed(NULL));
   state->previous = NULL;
}

static void test_scope_discard_removal(void)
{
   unsigned variant;
   unsigned before = calls;
   for (variant = 0; variant < 3; variant++)
   {
      size_t game;
      unsigned i;
      assert(core_option_manager_get_val_idx(opts, 0, "game", &game));
      core_option_manager_set_val(opts, 0, game, true);
      expected_value = "none";
      state->current = &set;
      assert(save_items_scope_start(0, "none", false, opts, NULL, 0, NULL,
            scope_done) == RETRO_SAVE_RESULT_PENDING);
      state->previous = &set;
      state->current = NULL;
      state->registrations++;
      save_items_scope_registered(opts, true);
      state->previous = NULL;
      switch (variant)
      {
         case 0:
            state->registrations++;
            save_items_scope_registered(opts, false);
            break;
         case 1:
            state->current = &set;
            state->registrations++;
            cards[0].left_out = true;
            save_items_scope_registered(opts, true);
            break;
         default:
            core_option_manager_set_val(opts, 0, game, true);
            break;
      }
      for (i = 0; i < SAVE_ITEMS_SCOPE_FRAMES; i++)
         save_items_scope_ran();
      save_items_scope_finish(opts);
      assert(calls == before + variant + 1);
      assert(outcome == (variant == 0 ? SAVE_ITEMS_SCOPE_REFUSED
                                     : SAVE_ITEMS_SCOPE_NOT_APPLIED));
      assert(!save_items_scope_removed(NULL));
      cards[0].left_out = false;
   }
}

static void test_scope_foreign_binding(void)
{
   size_t game;
   unsigned before = calls;
   assert(core_option_manager_get_val_idx(opts, 0, "game", &game));
   core_option_manager_set_val(opts, 0, game, true);
   state->current = &set;
   expected_value = "odd";
   assert(save_items_scope_start(0, "odd", false, opts, NULL, 0, NULL,
         scope_done) == RETRO_SAVE_RESULT_PENDING);
   cards[0].item.scope = RETRO_SAVE_SCOPE_OTHER_CONTENT;
   cards[0].foreign_canonical = "/saves/foreign.srm";
   cards[0].foreign_pending = true;
   cards[0].path = NULL;
   state->registrations++;
   save_items_scope_registered(opts, true);
   save_items_scope_finish(opts);
   assert(calls == before && save_items_scope_busy());
   /* Discovery binds the accepted row without another SET. */
   cards[0].foreign_pending = false;
   cards[0].path = "/saves/foreign.srm";
   save_items_scope_finish(opts);
   assert(calls == before + 1 && outcome == SAVE_ITEMS_SCOPE_SWITCHED);
}

int main(void)
{
   opts = core_option_manager_new_vars("scope-test.opt", NULL, vars);
   assert(opts);
   state                      = save_items_state_get_ptr();
   state->current             = &set;
   set.items                  = cards;
   set.num_items              = 3;
   cards[0].item.id           = "a1";
   cards[0].item.label        = "VMU A1";
   cards[0].item.scope        = RETRO_SAVE_SCOPE_GAME;
   cards[0].item.scope_option = &map_a1;
   cards[0].path              = "vmu-a1.bin";
   cards[1].item.id           = "a2";
   cards[1].item.scope_option = &map_a2;
   cards[2].item.id           = "left-out";
   cards[2].item.scope_option = &map_a2;
   cards[2].left_out          = true;
   test_scope_targets();
   test_scope_fewest();
   test_scope_switch();
   test_scope_removed();
   test_scope_discard_removal();
   test_scope_foreign_binding();
   test_scope_copy_carried(false, true, true);
   test_scope_copy_carried(true, false, true);
   test_scope_copy_carried(true, true, false);
   test_scope_copy_carried(true, true, true);
   save_items_scope_clear();
   state->current = NULL;
   core_option_manager_free(opts);
   puts("save_items_scope_test: PASS");
   return 0;
}
