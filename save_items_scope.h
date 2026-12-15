/*  RetroArch - A frontend for libretro.
 *  Licensed under the GNU General Public License, version 3 or later.
 */

#ifndef SAVE_ITEMS_SCOPE_H__
#define SAVE_ITEMS_SCOPE_H__

#include "core_option_manager.h"

RETRO_BEGIN_DECLS

#define SAVE_ITEMS_SCOPE_UNMAPPED (~0u)
#define SAVE_ITEMS_SCOPE_REMOVED 0x80000000u
#define SAVE_ITEMS_SCOPE_FRAMES 60

typedef struct save_items_scope_target
{
   const char *value;
   const char *label;
   const char *key_scheme;
   unsigned scope;
   unsigned others;
   bool current;
} save_items_scope_target_t;

typedef struct save_items_scope_removed
{
   const char *id;
   const char *label;
   const struct retro_save_scope_option *option;
} save_items_scope_removed_t;

enum save_items_scope_outcome
{
   SAVE_ITEMS_SCOPE_SWITCHED = 0,
   SAVE_ITEMS_SCOPE_COPIED,
   SAVE_ITEMS_SCOPE_KEPT_EXISTING,
   SAVE_ITEMS_SCOPE_NOT_COPIED,
   SAVE_ITEMS_SCOPE_REFUSED,
   SAVE_ITEMS_SCOPE_NOT_APPLIED
};

/* Callback strings are valid only for the duration of the call. */
typedef void (*save_items_scope_done_t)(const char *id, const char *value,
      unsigned outcome);

/* Views survive only until the next state or option mutation. */
const struct retro_save_scope_option *save_items_scope_option(unsigned item);
bool save_items_scope_mapped(unsigned scope, const char *key_scheme);
unsigned save_items_scope_targets(unsigned item, core_option_manager_t *opts,
      save_items_scope_target_t *out, unsigned cap);
unsigned save_items_scope_others(unsigned item, const char *value,
      core_option_manager_t *opts, unsigned *others, unsigned cap);
const char *save_items_scope_pick(unsigned item, unsigned scope,
      const char *key_scheme, core_option_manager_t *opts);
unsigned save_items_scope_removed(const save_items_scope_removed_t **list);
bool save_items_scope_busy(void);

/* Main-thread lifecycle. Only runloop admits requests. */
unsigned save_items_scope_start(unsigned item, const char *value, bool copy,
      core_option_manager_t *opts, unsigned *others, unsigned cap,
      unsigned *num_others, save_items_scope_done_t done);
void save_items_scope_registered(core_option_manager_t *opts, bool accepted);
bool save_items_scope_copy_requested(const char *id);
bool save_items_scope_copy_selected(core_option_manager_t *opts);
void save_items_scope_copy_result(unsigned outcome);
void save_items_scope_copy_carried(const char *id);
void save_items_scope_ran(void);
void save_items_scope_finish(core_option_manager_t *opts);
void save_items_scope_clear(void);

RETRO_END_DECLS

#endif
