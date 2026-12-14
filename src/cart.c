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
#include "cart.h"
#include "atari_mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Currently loaded cartridge state
static int cart_type;
static int cart_bank;

// Returns the bank selected by an access to $D500-$D5FF on a type 15
// (OSS one chip) cartridge, or -1 to disable the cartridge.
static int cart_oss_bank(unsigned addr)
{
    switch (addr & 0x09)
    {
        case 0x00:
            return 1;
        case 0x01:
            return 3;
        case 0x08:
            return -1;
        default: // 0x09
            return 2;
    }
}

static void cart_set_bank(sim65 s, int bank)
{
    switch (cart_type)
    {
        case 12:
            bank &= 0x03;
            break;
        case 13:
            bank &= 0x07;
            break;
        case 15:
            break;
        default:
            return;
    }
    if (bank == cart_bank)
        return;
    cart_bank = bank;
    atari_cart_apply_map(s);
}

static int cart_d5_read(sim65 s, struct sim65_reg *regs, unsigned addr, int data)
{
    (void)regs;
    (void)data;
    if (cart_type == 15)
        cart_set_bank(s, cart_oss_bank(addr));
    return 0xFF;
}

static int cart_d5_write(sim65 s, struct sim65_reg *regs, unsigned addr, int data)
{
    (void)regs;
    switch (cart_type)
    {
        case 12:
            cart_set_bank(s, data & 0x03);
            break;
        case 13:
            cart_set_bank(s, data & 0x07);
            break;
        case 15:
            cart_set_bank(s, cart_oss_bank(addr));
            break;
        default:
            break;
    }
    return 0;
}

void atari_cart_apply_map(sim65 s)
{
    switch (cart_type)
    {
        case 1:
            // Standard 8K cartridge at $A000-$BFFF
            sim65_map_range(s, 0xA000, ATARI_CART_BASE, 0x2000);
            break;
        case 2:
            // Standard 16K cartridge at $8000-$BFFF
            sim65_map_range(s, 0x8000, ATARI_CART_BASE, 0x4000);
            break;
        case 12:
            // XEGS 32K: 4 x 8K banks, bank 3 fixed at $A000-$BFFF
            sim65_map_range(s, 0x8000, ATARI_CART_BASE + cart_bank * 0x2000, 0x2000);
            sim65_map_range(s, 0xA000, ATARI_CART_BASE + 0x6000, 0x2000);
            break;
        case 13:
            // XEGS 64K: 8 x 8K banks, bank 7 fixed at $A000-$BFFF
            sim65_map_range(s, 0x8000, ATARI_CART_BASE + cart_bank * 0x2000, 0x2000);
            sim65_map_range(s, 0xA000, ATARI_CART_BASE + 0xE000, 0x2000);
            break;
        case 15:
            // OSS one chip: bank 0 fixed at $B000-$BFFF; selected bank at
            // $A000-$AFFF, or computer RAM when disabled.
            if (cart_bank < 0)
                sim65_map_range(s, 0xA000, 0x0A000, 0x2000);
            else
            {
                sim65_map_range(s, 0xA000, ATARI_CART_BASE + cart_bank * 0x1000, 0x1000);
                sim65_map_range(s, 0xB000, ATARI_CART_BASE, 0x1000);
            }
            break;
        default:
            break;
    }
}

unsigned atari_cart_mem_limit(void)
{
    switch (cart_type)
    {
        case 1:
        case 15:
            return 0xA000;
        case 2:
        case 12:
        case 13:
            return 0x8000;
        default:
            return 0;
    }
}

void atari_cart_init(sim65 s)
{
    if (!cart_type)
        return;
    sim65_add_callback_range(s, 0xD500, 0x100, cart_d5_read, sim65_cb_read);
    sim65_add_callback_range(s, 0xD500, 0x100, cart_d5_write, sim65_cb_write);
}

int atari_cart_load(sim65 s, const char *filename)
{
    FILE *f = fopen(filename, "rb");
    if (!f)
    {
        sim65_eprintf(s, "can't open cartridge file '%s'", filename);
        return 1;
    }
    unsigned char hdr[16];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || memcmp(hdr, "CART", 4))
    {
        sim65_eprintf(s, "not a CART cartridge file: '%s'", filename);
        fclose(f);
        return 1;
    }
    unsigned type = ((unsigned)hdr[4] << 24) | ((unsigned)hdr[5] << 16) | ((unsigned)hdr[6] << 8) | hdr[7];
    unsigned size;
    switch (type)
    {
        case 1:
            size = 0x2000; // 8K
            break;
        case 2:
            size = 0x4000; // 16K
            break;
        case 12:
            size = 0x8000; // 32K
            break;
        case 13:
            size = 0x10000; // 64K
            break;
        case 15:
            size = 0x4000; // 16K
            break;
        default:
            sim65_eprintf(s, "unsupported cartridge type %u in '%s'", type, filename);
            fclose(f);
            return 1;
    }
    unsigned char *data = malloc(size);
    if (!data)
    {
        sim65_eprintf(s, "out of memory loading cartridge '%s'", filename);
        fclose(f);
        return 1;
    }
    if (fread(data, 1, size, f) != size)
    {
        sim65_eprintf(s, "truncated cartridge file '%s'", filename);
        free(data);
        fclose(f);
        return 1;
    }
    fclose(f);
    uint32_t checksum = ((uint32_t)hdr[8] << 24) | ((uint32_t)hdr[9] << 16) | ((uint32_t)hdr[10] << 8) | hdr[11];
    uint32_t sum      = 0;
    for (unsigned i = 0; i < size; i++)
        sum += data[i];
    if (checksum != sum)
        sim65_eprintf(s, "cartridge checksum mismatch in '%s': %08X != %08X",
                      filename, checksum, sum);
    cart_type = (int)type;
    // Initial bank: 0 for XEGS and OSS one chip; bank 0 is also fixed at
    // $B000-$BFFF for type 15.
    cart_bank = 0;
    sim65_add_phys_rom(s, ATARI_CART_BASE, data, size);
    free(data);
    sim65_dprintf(s, "cartridge type %d loaded (%u bytes)", type, size);
    return 0;
}

enum sim65_error atari_cart_boot(sim65 s)
{
    if (!cart_type)
        return sim65_err_user;
    // OS cartridge presence signature: byte at $BFFC must be zero.
    if (peek(s, 0xBFFC) != 0)
    {
        sim65_dprintf(s, "cartridge has no OS signature");
        return sim65_err_none;
    }
    // The OS calls cartridge INIT during cold start with COLDST set, then
    // clears COLDST before starting the cartridge.
    poke(s, 0x0244, 1); // COLDST
    unsigned init = dpeek(s, 0xBFFE);
    if (init)
    {
        sim65_dprintf(s, "call cartridge INIT vector at $%04X", init);
        enum sim65_error e = sim65_call(s, 0, init);
        if (e)
            return e;
    }
    poke(s, 0x0244, 0); // COLDST
    // Boot cartridge if flags at $BFFD request it (bit 2).
    if (peek(s, 0xBFFD) & 0x04)
    {
        unsigned boot = dpeek(s, 0xBFFA);
        if (!boot)
        {
            sim65_eprintf(s, "cartridge has no boot vector");
            return sim65_err_user;
        }
        sim65_dprintf(s, "call cartridge boot vector at $%04X", boot);
        return sim65_call(s, 0, boot);
    }
    return sim65_err_none;
}
