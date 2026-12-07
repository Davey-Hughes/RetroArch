/*  RetroArch - A frontend for libretro.
 *  Copyright (C) 2010-2014 - Hans-Kristian Arntzen
 *  Copyright (C) 2011-2016 - Daniel De Matteis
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

#ifndef __RARCH_AUTOSAVE_H
#define __RARCH_AUTOSAVE_H

#include <stddef.h>

#include <retro_common_api.h>

RETRO_BEGIN_DECLS

/* Main-thread SRAM scopes may nest; the outermost unlock publishes
 * a requested snapshot after core execution and post-frame updates. */
void autosave_lock(void);
void autosave_unlock(void);

/* Service requests on the main thread even when no core frames run. */
void autosave_check(void);

/* @compression, an enum retro_save_compression */
bool autosave_init(unsigned compression, unsigned autosave_interval);

/* A change of the compression mode (enum retro_save_compression) or
 * the interval (0 ends autosave): autosave starts again with them once
 * no writer is busy. */
void autosave_restart(unsigned compression, unsigned autosave_interval);

/* Main thread: no writer of @path, item writer or copy job writes or
 * has an image to write; true without threads */
bool autosave_quiet(const char *path);

/* CMD_EVENT_AUTOSAVE_INIT's: restarts a running autosave, else starts
 * it; a start from off after the load's own writes each file at its
 * first check. True while it runs. */
bool autosave_apply(unsigned compression, unsigned autosave_interval);

void autosave_deinit(void);

/* autosave_deinit() before an autosave_init(): it starts unwritten each
 * slot whose worker's last write was not memory and, from off after the
 * load's own start, every slot. */
void autosave_deinit_carry(void);

RETRO_END_DECLS

#endif
