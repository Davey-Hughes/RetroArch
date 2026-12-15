/*  RetroArch - A frontend for libretro.
 *  Licensed under the GNU General Public License, version 3 or later.
 */

#include <stdlib.h>
#include <string.h>

#include <compat/posix_string.h>
#include <string/stdstring.h>

#include "save_items.h"
#include "save_items_scope.h"

typedef struct save_items_scope_request
{
   char *id;
   char *value;
   char *key;
   char *old_path;
   char *old_scope_key;
   save_items_scope_done_t done;
   save_items_scope_removed_t removed;
   unsigned old_scope;
   unsigned scope;
   unsigned frames;
   unsigned registration;
   unsigned copy_registration;
   unsigned copy_result_registration;
   unsigned copy_outcome;
   bool copy;
   bool was_live;
   bool unchanged;
   bool observed;
   bool removed_item;
   bool refused;
   bool copy_confirmed;
} save_items_scope_request_t;

static save_items_scope_request_t scope_request;
static save_items_scope_removed_t *scope_removed_items;
static unsigned scope_removed_count;
static bool scope_setting_option;
static bool scope_clearing;

static bool save_scope_live(const save_item_t *it)
{
   return it && !it->left_out && !it->foreign_pending
      && !it->foreign_ambiguous && (!it->foreign_canonical || it->path);
}

static const save_item_t *save_scope_find(const save_items_set_t *set,
      const char *id)
{
   unsigned i;
   for (i = 0; set && i < set->num_items; i++)
      if (string_is_equal(set->items[i].item.id, id))
         return &set->items[i];
   return NULL;
}

static const save_item_t *save_scope_item(unsigned item)
{
   const save_items_set_t *set = save_items_state_get_ptr()->current;
   const save_item_t *it       = set && item < set->num_items
      ? &set->items[item] : NULL;
   return save_scope_live(it) ? it : NULL;
}

static const save_items_scope_removed_t *save_scope_removed_item(unsigned item)
{
   unsigned i = item & ~SAVE_ITEMS_SCOPE_REMOVED;
   return (item & SAVE_ITEMS_SCOPE_REMOVED) && i < scope_removed_count
      ? &scope_removed_items[i] : NULL;
}

unsigned save_items_scope_removed(const save_items_scope_removed_t **list)
{
   if (list)
      *list = scope_removed_count ? scope_removed_items : NULL;
   return scope_removed_count;
}

const struct retro_save_scope_option *save_items_scope_option(unsigned item)
{
   const save_item_t *it = save_scope_item(item);
   const save_items_scope_removed_t *removed = save_scope_removed_item(item);
   return it ? it->item.scope_option : removed ? removed->option : NULL;
}

bool save_items_scope_mapped(unsigned scope, const char *key_scheme)
{
   switch (scope)
   {
      case RETRO_SAVE_SCOPE_CONTENT:
      case RETRO_SAVE_SCOPE_GAME:
      case RETRO_SAVE_SCOPE_SHARED:
      case RETRO_SAVE_SCOPE_ACCESSORY:
      case RETRO_SAVE_SCOPE_CONSOLE:
      case RETRO_SAVE_SCOPE_NONE:
         return !key_scheme
            || string_is_equal(key_scheme, "serial")
            || string_is_equal(key_scheme, "title")
            || string_is_equal(key_scheme, "content")
            || string_is_equal(key_scheme, "region");
      default:
         return false;
   }
}

static const struct retro_save_scope_choice *save_scope_choice(
      const struct retro_save_scope_option *map, const char *value)
{
   unsigned i;
   for (i = 0; map && i < map->num_choices; i++)
      if (string_is_equal(map->choices[i].value, value))
         return save_items_scope_mapped(map->choices[i].scope,
               map->choices[i].key_scheme) ? &map->choices[i] : NULL;
   return NULL;
}

static const char *save_scope_current(core_option_manager_t *opts, size_t idx)
{
   const struct core_option *opt = &opts->opts[idx];
   return opt->index < opt->vals->size
      ? core_option_manager_get_val(opts, idx) : NULL;
}

static unsigned save_scope_count_others(unsigned item, const char *key,
      const char *now, const char *value, unsigned *others, unsigned cap)
{
   unsigned i, n               = 0;
   const save_items_set_t *set = save_items_state_get_ptr()->current;
   if (string_is_equal(now, value))
      return 0;
   for (i = 0; set && i < set->num_items; i++)
   {
      const struct retro_save_scope_choice *a, *b;
      const save_item_t *it = &set->items[i];
      const struct retro_save_scope_option *map = it->item.scope_option;
      if (     i == item || !map || !save_scope_live(it)
            || !string_is_equal(map->key, key))
         continue;
      a = save_scope_choice(map, now);
      b = save_scope_choice(map, value);
      if (a && b && a->scope == b->scope
            && string_is_equal(a->key_scheme, b->key_scheme))
         continue;
      if (others && n < cap)
         others[n] = i;
      n++;
   }
   return n;
}

unsigned save_items_scope_others(unsigned item, const char *value,
      core_option_manager_t *opts, unsigned *others, unsigned cap)
{
   size_t idx, val_idx;
   const struct retro_save_scope_option *map = save_items_scope_option(item);
   if (     !map || !opts || !core_option_manager_get_idx(opts, map->key, &idx)
         || !core_option_manager_get_val_idx(opts, idx, value, &val_idx))
      return 0;
   return save_scope_count_others(item, map->key,
         save_scope_current(opts, idx), value, others, cap);
}

unsigned save_items_scope_targets(unsigned item, core_option_manager_t *opts,
      save_items_scope_target_t *out, unsigned cap)
{
   size_t idx, v;
   const struct core_option *option;
   const char *now;
   const struct retro_save_scope_option *map = save_items_scope_option(item);
   if (!map || !opts || !core_option_manager_get_idx(opts, map->key, &idx))
      return 0;
   option = &opts->opts[idx];
   now    = save_scope_current(opts, idx);
   for (v = 0; out && v < option->vals->size && v < cap; v++)
   {
      const char *value = option->vals->elems[v].data;
      const struct retro_save_scope_choice *c = save_scope_choice(map, value);
      out[v].value      = value;
      out[v].label      = option->val_labels->elems[v].data;
      out[v].key_scheme = c ? c->key_scheme : NULL;
      out[v].scope      = c ? c->scope : SAVE_ITEMS_SCOPE_UNMAPPED;
      out[v].others     = save_scope_count_others(item, map->key, now, value,
            NULL, 0);
      out[v].current    = v == option->index;
   }
   return (unsigned)option->vals->size;
}

const char *save_items_scope_pick(unsigned item, unsigned scope,
      const char *key_scheme, core_option_manager_t *opts)
{
   size_t idx, v;
   const struct core_option *option;
   const char *now;
   const char *best      = NULL;
   unsigned best_others  = 0;
   const struct retro_save_scope_option *map = save_items_scope_option(item);
   if (     !map || !opts || !save_items_scope_mapped(scope, key_scheme)
         || !core_option_manager_get_idx(opts, map->key, &idx))
      return NULL;
   option = &opts->opts[idx];
   now    = save_scope_current(opts, idx);
   for (v = 0; v < option->vals->size; v++)
   {
      unsigned n;
      const char *value = option->vals->elems[v].data;
      const struct retro_save_scope_choice *c = save_scope_choice(map, value);
      if (!c || c->scope != scope || !string_is_equal(c->key_scheme, key_scheme))
         continue;
      n = save_scope_count_others(item, map->key, now, value, NULL, 0);
      if (!best || n < best_others || (n == best_others && v == option->index))
      {
         best        = value;
         best_others = n;
      }
   }
   return best;
}

static void save_scope_free_removed(save_items_scope_removed_t *row)
{
   free((char*)row->id);
   free((char*)row->label);
   save_items_scope_option_free(row->option);
}

static void save_scope_free_request(save_items_scope_request_t *req)
{
   save_scope_free_removed(&req->removed);
   free(req->id);
   free(req->key);
   free(req->value);
   free(req->old_path);
   free(req->old_scope_key);
}

static void save_scope_end(unsigned outcome)
{
   save_items_scope_request_t req = scope_request;
   memset(&scope_request, 0, sizeof(scope_request));
   save_items_state_get_ptr()->scope_switch_pending = false;
   if (req.done)
      req.done(req.id, req.value, outcome);
   save_scope_free_request(&req);
}

bool save_items_scope_busy(void)
{
   return scope_request.id || scope_setting_option || scope_clearing;
}

static bool save_scope_reserve_removed(save_items_scope_request_t *req,
      const save_item_t *it)
{
   bool ok = true;
   save_items_scope_removed_t *rows;
   const char *label = it->item.label ? it->item.label : it->item.id;
   req->removed.id = strdup(it->item.id);
   req->removed.label = strdup(label);
   req->removed.option = save_items_scope_option_dup(it->item.scope_option, &ok);
   if (!req->removed.id || !req->removed.label || !req->removed.option)
      return false;
   rows = (save_items_scope_removed_t*)realloc(scope_removed_items,
         (scope_removed_count + 1) * sizeof(*rows));
   if (!rows)
      return false;
   scope_removed_items = rows;
   return true;
}

unsigned save_items_scope_start(unsigned item, const char *value, bool copy,
      core_option_manager_t *opts, unsigned *others, unsigned cap,
      unsigned *num_others, save_items_scope_done_t done)
{
   size_t idx, val_idx;
   unsigned count;
   const struct retro_save_scope_choice *choice;
   save_items_scope_request_t req;
   save_items_state_t *state = save_items_state_get_ptr();
   const save_item_t *it = save_scope_item(item);
   const save_items_scope_removed_t *removed = save_scope_removed_item(item);
   const struct retro_save_scope_option *map = save_items_scope_option(item);

   if (num_others)
      *num_others = 0;
   if (save_items_scope_busy() || state->transfer || state->callback)
      return RETRO_SAVE_RESULT_REFUSED;
   if (     !map || !opts || !core_option_manager_get_idx(opts, map->key, &idx)
         || !core_option_manager_get_val_idx(opts, idx, value, &val_idx))
      return RETRO_SAVE_RESULT_UNSUPPORTED;
   if (val_idx == opts->opts[idx].index)
      return RETRO_SAVE_RESULT_DONE;

   memset(&req, 0, sizeof(req));
   choice        = save_scope_choice(map, value);
   req.scope     = choice ? choice->scope : SAVE_ITEMS_SCOPE_UNMAPPED;
   req.was_live  = it != NULL;
   req.old_scope = it ? it->item.scope : SAVE_ITEMS_SCOPE_UNMAPPED;
   req.id        = strdup(it ? it->item.id : removed->id);
   req.key       = strdup(map->key);
   req.value     = strdup(value);
   req.done      = done;
   req.copy      = copy;
   req.copy_outcome = SAVE_ITEMS_SCOPE_NOT_COPIED;
   if (     !req.id || !req.key || !req.value
         || (it && it->path && !(req.old_path = strdup(it->path)))
         || (it && it->item.scope_key
               && !(req.old_scope_key = strdup(it->item.scope_key)))
         || (it && req.scope == RETRO_SAVE_SCOPE_NONE
               && !save_scope_reserve_removed(&req, it)))
   {
      save_scope_free_request(&req);
      return RETRO_SAVE_RESULT_FAILED;
   }
   count = save_scope_count_others(item, req.key,
         save_scope_current(opts, idx), req.value, others, cap);
   if (num_others)
      *num_others = count;
   /* The option display callback can register a new set synchronously. */
   scope_request = req;
   state->scope_switch_pending = true;
   scope_setting_option = true;
   core_option_manager_set_val(opts, idx, val_idx, true);
   scope_setting_option = false;
   return RETRO_SAVE_RESULT_PENDING;
}

static bool save_scope_selected(core_option_manager_t *opts)
{
   size_t idx;
   return opts && core_option_manager_get_idx(opts, scope_request.key, &idx)
      && string_is_equal(save_scope_current(opts, idx), scope_request.value);
}

static bool save_scope_changed(const save_item_t *it)
{
   return !scope_request.was_live || it->item.scope != scope_request.old_scope
      || !string_is_equal(it->item.scope_key, scope_request.old_scope_key)
      || !string_is_equal(it->path, scope_request.old_path);
}

static bool save_scope_matches(const save_item_t *it)
{
   return save_scope_live(it) && save_scope_changed(it)
      && (scope_request.scope == SAVE_ITEMS_SCOPE_UNMAPPED
            || scope_request.scope == it->item.scope);
}

static bool save_scope_observed(const save_items_state_t *state)
{
   return scope_request.observed
      && scope_request.registration == state->registrations;
}

bool save_items_scope_copy_requested(const char *id)
{
   return   scope_request.copy_confirmed && !scope_request.refused
         && scope_request.copy_registration
            == save_items_state_get_ptr()->registrations
         && string_is_equal(scope_request.id, id);
}

bool save_items_scope_copy_selected(core_option_manager_t *opts)
{
   return save_items_scope_copy_requested(scope_request.id)
      && save_scope_selected(opts);
}

void save_items_scope_copy_result(unsigned outcome)
{
   if (save_items_scope_copy_requested(scope_request.id))
   {
      scope_request.copy_outcome = outcome;
      scope_request.copy_result_registration = save_items_state_get_ptr()->registrations;
   }
}

void save_items_scope_copy_carried(const char *id)
{
   unsigned registration = save_items_state_get_ptr()->registrations;
   if (     scope_request.copy_confirmed
         && scope_request.copy_outcome != SAVE_ITEMS_SCOPE_NOT_COPIED
         && scope_request.copy_result_registration + 1 == registration
         && string_is_equal(scope_request.id, id))
      scope_request.copy_result_registration = registration;
}

static void save_scope_forget_live(const save_items_set_t *set)
{
   unsigned i;
   for (i = scope_removed_count; i-- > 0; )
      if (save_scope_live(save_scope_find(set, scope_removed_items[i].id)))
      {
         save_scope_free_removed(&scope_removed_items[i]);
         scope_removed_count--;
         memmove(&scope_removed_items[i], &scope_removed_items[i + 1],
               (scope_removed_count - i) * sizeof(*scope_removed_items));
      }
}

void save_items_scope_registered(core_option_manager_t *opts, bool accepted)
{
   const save_item_t *it;
   const save_items_state_t *state = save_items_state_get_ptr();
   if (accepted)
      save_scope_forget_live(state->current);
   if (!scope_request.id || scope_request.refused)
      return;
   if (!accepted)
   {
      scope_request.refused = true;
      scope_request.observed = false;
      return;
   }
   scope_request.observed = save_scope_selected(opts);
   if (!scope_request.observed)
   {
      scope_request.removed_item = false;
      return;
   }
   scope_request.registration = state->registrations;
   it = save_scope_find(state->current, scope_request.id);
   if (     scope_request.copy && scope_request.was_live
         && !scope_request.copy_confirmed && save_scope_matches(it))
   {
      const save_item_t *old = save_scope_find(state->previous, scope_request.id);
      if (save_scope_live(old) && !save_scope_changed(old))
      {
         scope_request.copy_confirmed = true;
         scope_request.copy_registration = state->registrations;
      }
   }
   if (it)
      scope_request.removed_item = false;
   if (     !it && scope_request.was_live
         && (scope_request.scope == RETRO_SAVE_SCOPE_NONE
               || scope_request.scope == SAVE_ITEMS_SCOPE_UNMAPPED)
         && save_scope_live(save_scope_find(state->previous, scope_request.id)))
      scope_request.removed_item = true;
   scope_request.unchanged |= save_scope_live(it) && !save_scope_changed(it);
}

void save_items_scope_ran(void)
{
   if (scope_request.id && !scope_request.refused
         && scope_request.frames < SAVE_ITEMS_SCOPE_FRAMES)
      scope_request.frames++;
}

static unsigned save_scope_copy_outcome(const save_items_state_t *state)
{
   return scope_request.copy_confirmed
      && scope_request.copy_result_registration == state->registrations
      ? scope_request.copy_outcome : SAVE_ITEMS_SCOPE_NOT_COPIED;
}

void save_items_scope_finish(core_option_manager_t *opts)
{
   const save_items_state_t *state = save_items_state_get_ptr();
   const save_items_set_t *set = state->current;
   save_scope_forget_live(set);
   if (!scope_request.id || scope_setting_option)
      return;
   if (scope_request.refused)
   {
      save_scope_end(SAVE_ITEMS_SCOPE_REFUSED);
      return;
   }
   if (save_scope_observed(state) && save_scope_selected(opts))
   {
      const save_item_t *it = save_scope_find(set, scope_request.id);
      /* Discovery can bind this registration in place after SET. */
      if (scope_request.removed_item ? !it : save_scope_matches(it))
      {
         unsigned outcome = SAVE_ITEMS_SCOPE_SWITCHED;
         if (scope_request.removed_item && scope_request.removed.id)
         {
            scope_removed_items[scope_removed_count++] = scope_request.removed;
            memset(&scope_request.removed, 0, sizeof(scope_request.removed));
         }
         if (scope_request.copy && it)
            outcome = save_scope_copy_outcome(state);
         save_scope_end(outcome);
         return;
      }
      scope_request.unchanged |= save_scope_live(it) && !save_scope_changed(it);
   }
   if (scope_request.frames >= SAVE_ITEMS_SCOPE_FRAMES)
      save_scope_end(scope_request.copy_confirmed ? SAVE_ITEMS_SCOPE_NOT_COPIED
            : scope_request.unchanged
            ? SAVE_ITEMS_SCOPE_REFUSED : SAVE_ITEMS_SCOPE_NOT_APPLIED);
}

void save_items_scope_clear(void)
{
   scope_clearing = true;
   while (scope_removed_count)
      save_scope_free_removed(&scope_removed_items[--scope_removed_count]);
   free(scope_removed_items);
   scope_removed_items = NULL;
   if (scope_request.id)
   {
      const save_items_state_t *state = save_items_state_get_ptr();
      bool matching = scope_request.copy && !scope_request.refused
         && save_scope_observed(state)
         && save_scope_matches(save_scope_find(state->current, scope_request.id));
      save_scope_end(matching ? save_scope_copy_outcome(state)
            : scope_request.copy_confirmed ? SAVE_ITEMS_SCOPE_NOT_COPIED
            : SAVE_ITEMS_SCOPE_NOT_APPLIED);
   }
   scope_clearing = false;
}
