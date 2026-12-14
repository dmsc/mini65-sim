/*
 * Mini65 - Small 6502 simulator with Atari 8bit bios.
 * Copyright (C) 2017-2019 Daniel Serpell
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>
 */
#pragma once

#include "sim65.h"

// Physical memory area reserved for cartridge ROM images (64K)
#define ATARI_CART_BASE 0x30000

// Load a CART format cartridge image (types 1, 2, 12, 13 and 15).
// Returns 0 on success.
int atari_cart_load(sim65 s, const char *filename);

// Install cartridge callbacks, after the Atari memory map is initialized.
void atari_cart_init(sim65 s);

// Overlay the cartridge mappings on top of the current Atari memory map.
void atari_cart_apply_map(sim65 s);

// Returns the first logical page occupied by the cartridge, or 0 if none.
unsigned atari_cart_mem_limit(void);

// Call the cartridge INIT and boot vectors.
enum sim65_error atari_cart_boot(sim65 s);
