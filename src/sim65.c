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
#include "sim65.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <likely.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXRAM SIM65_MAX_RAM

// Memory status codes
#define ms_undef    1
#define ms_rom      2
#define ms_invalid  4
#define ms_callback 8

// Instruction lengths
static const uint8_t ilen[256] = {
    1, 2, 1, 1, 1, 2, 2, 1, 1, 2, 1, 1, 1, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1,
    3, 2, 1, 1, 2, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1,
    1, 2, 1, 1, 1, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1,
    1, 2, 1, 1, 1, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1,
    1, 2, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 2, 2, 2, 1, 1, 3, 1, 1, 1, 3, 1, 1,
    2, 2, 2, 1, 2, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 2, 2, 2, 1, 1, 3, 1, 1, 3, 3, 3, 1,
    2, 2, 1, 1, 2, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1,
    2, 2, 1, 1, 2, 2, 2, 1, 1, 2, 1, 1, 3, 3, 3, 1, 2, 2, 1, 1, 1, 2, 2, 1, 1, 3, 1, 1, 1, 3, 3, 1
};

struct sim65s
{
    enum sim65_debug debug;
    enum sim65_error error;
    enum sim65_error_lvl errlvl;
    FILE *trace_file;
    unsigned err_addr;
    uint64_t cycles;
    volatile uint64_t cycle_limit;
    unsigned do_prof;
    struct sim65_reg r;
    uint8_t p_valid;
    int in_call;
    uint16_t page_map[256];
    uint16_t page_logical[MAXRAM / 256];
    uint8_t mem[MAXRAM];
    uint8_t mems[MAXRAM];
    sim65_callback cb_read[MAXRAM];
    sim65_callback cb_write[MAXRAM];
    sim65_callback cb_exec[MAXRAM];
    struct
    {
        uint64_t cycles[MAXRAM]; // Total number of cycles executing this instruction
        uint64_t branch[MAXRAM]; // Times this branch was taken
        uint64_t extra[MAXRAM];  // Number of extra cycles for crossing pages
        uint64_t mflag[MAXRAM];  // Number of times this ins actually modifies flags
        uint64_t branch_skip;    // Number of branches skipped
        uint64_t branch_taken;   // Number of branches taken
        uint64_t branch_extra;   // Extra cycles per branch to other page
        uint64_t abs_x_extra;    // Extra cycles per ABS,X crossing page
        uint64_t abs_y_extra;    // Extra cycles per ABS,Y crossing page
        uint64_t ind_y_extra;    // Extra cycles per (),Y crossing page
        uint64_t instructions;   // Number of instructions
    } prof;
    unsigned wmem; // Used by the profiler to detect write to memory
    char *labels;
    uint8_t *bp_dump;      // Bit table of logical addresses that dump memory
    uint8_t *bp_dump_phys; // Bit table of physical addresses that dump memory
};

// Check if we should exit given this error, or simply log it
static int get_error_exit(sim65 s)
{
    int e = 0;
    switch (s->error)
    {
        case sim65_err_none:
            // Never exit and don't print the error
            return 0;
        case sim65_err_read_uninit:
        case sim65_err_read_undef:
        case sim65_err_write_rom:
            e = (s->errlvl >= sim65_errlvl_full);
            break;
        case sim65_err_exec_uninit:
        case sim65_err_write_undef:
            e = (s->errlvl >= sim65_errlvl_memory);
            break;
        case sim65_err_exec_undef:
        case sim65_err_break:
        case sim65_err_invalid_ins:
        case sim65_err_call_ret:
        case sim65_err_cycle_limit:
        case sim65_err_user:
            // Exit always
            return 1;
    }
    if (!e)
    {
        char abuf[16];
        sim65_format_addr(s, abuf, s->err_addr);
        sim65_dprintf(s, "%s at address %s", sim65_error_str(s, s->error), abuf);
        s->error = sim65_err_none;
        return 0;
    }
    else
        return s->error;
}

void set_error(sim65 s, int e, uint16_t addr);

static char *get_label(sim65 s, uint16_t addr)
{
    if (s->labels)
        return s->labels + addr * 32;
    else
        return 0;
}

static inline unsigned map_addr(const sim65 s, unsigned addr)
{
    addr &= 0xFFFF;
    return ((unsigned)s->page_map[addr >> 8] << 8) | (addr & 0xFF);
}

static inline unsigned prof_addr(const sim65 s, unsigned addr)
{
    unsigned p = map_addr(s, addr);
    return p < MAXRAM ? p : 0;
}

unsigned sim65_phys_addr(const sim65 s, uint16_t addr)
{
    return map_addr(s, addr);
}

int sim65_phys_to_logical(const sim65 s, unsigned paddr, uint16_t *addr)
{
    if (paddr >= MAXRAM)
        return -1;
    unsigned page = s->page_logical[paddr >> 8];
    if (page == 0xFFFF)
        return -1;
    if (addr)
        *addr = (page << 8) | (paddr & 0xFF);
    return 0;
}

void sim65_map_range(sim65 s, unsigned laddr, unsigned paddr, unsigned len)
{
    if ((laddr & 0xFF) || (paddr & 0xFF) || (len & 0xFF))
        return;
    uint16_t pc        = s->r.pc;
    unsigned old_phys  = map_addr(s, pc);
    unsigned old_phys1 = map_addr(s, (uint16_t)(pc + 1));
    uint8_t old_byte   = s->mem[old_phys];
    uint8_t old_byte1  = s->mem[old_phys1];
    while (len)
    {
        unsigned lpage = (laddr & 0xFFFF) >> 8;
        unsigned ppage = paddr >> 8;
        if (ppage >= MAXRAM / 256)
            return;
        s->page_map[lpage]     = ppage;
        s->page_logical[ppage] = lpage;
        laddr += 0x100;
        paddr += 0x100;
        len -= 0x100;
    }
    unsigned new_phys  = map_addr(s, pc);
    unsigned new_phys1 = map_addr(s, (uint16_t)(pc + 1));
    uint8_t new_byte   = s->mem[new_phys];
    uint8_t new_byte1  = s->mem[new_phys1];
    if ((new_phys != old_phys || new_phys1 != old_phys1) && (new_byte != old_byte || new_byte1 != old_byte1))
    {
        sim65_eprintf(s,
                      "warning: memory map changed under PC $%04X (%02X %02X -> %02X %02X)",
                      pc, old_byte, old_byte1, new_byte, new_byte1);
    }
}

char *sim65_format_addr(const sim65 s, char *buf, uint16_t addr)
{
    unsigned p = map_addr(s, addr);
    if (p < MAXRAM)
        sprintf(buf, "%02X:%04X", p >> 12, addr);
    else
        sprintf(buf, "%04X", addr);
    return buf;
}

char *sim65_format_phys(const sim65 s, char *buf, unsigned paddr)
{
    uint16_t laddr;
    if (paddr < MAXRAM && !sim65_phys_to_logical(s, paddr, &laddr))
        sprintf(buf, "%02X:%04X", paddr >> 12, laddr);
    else
        sprintf(buf, "%05X", paddr);
    return buf;
}

static void set_flags(sim65 s, uint8_t mask, uint8_t val)
{
    s->r.p = (s->r.p & ~mask) | val;
    s->p_valid &= ~mask;
}

static uint8_t get_flags(sim65 s, uint8_t mask)
{
    if (0 != (s->p_valid & mask))
    {
        char abuf[16];
        set_error(s, sim65_err_exec_uninit, s->r.pc);
        sim65_format_addr(s, abuf, s->r.pc);
        sim65_dprintf(s, "using uninitialized flags ($%02X) at PC=%s",
                      s->p_valid & mask, abuf);
    }
    return s->r.p & mask;
}

void sim65_set_flags(sim65 s, uint8_t flag, uint8_t val)
{
    set_flags(s, flag, val);
}

void sim65_set_cycle_limit(sim65 s, uint64_t limit)
{
    if (limit)
        s->cycle_limit = s->cycles + limit;
    else
        s->cycle_limit = 0;
}

sim65 sim65_new()
{
    sim65 s = (sim65)calloc(1, sizeof(struct sim65s));
    if (!s)
        return 0;
    s->errlvl     = sim65_errlvl_default;
    s->trace_file = stderr;
    s->r.s        = 0xFF;
    s->p_valid    = 0xFF;
    set_flags(s, 0xFF, 0x34);
    memset(s->mems, ms_undef | ms_invalid, MAXRAM * sizeof(s->mems[0]));
    for (unsigned i = 0; i < 256; i++)
        s->page_map[i] = i;
    for (unsigned i = 0; i < MAXRAM / 256; i++)
        s->page_logical[i] = 0xFFFF;
    for (unsigned i = 0; i < 256; i++)
        s->page_logical[i] = i;
    return s;
}

void sim65_free(sim65 s)
{
    free(s->labels);
    free(s->bp_dump);
    free(s->bp_dump_phys);
    free(s);
}

int sim65_add_dump_breakpoint(sim65 s, unsigned addr)
{
    if (addr > 0xFFFF)
        return -1;
    if (!s->bp_dump)
    {
        s->bp_dump = calloc(0x10000 / 8, 1);
        if (!s->bp_dump)
            return -1;
    }
    s->bp_dump[addr >> 3] |= 1 << (addr & 7);
    return 0;
}

int sim65_add_dump_breakpoint_phys(sim65 s, unsigned paddr)
{
    if (paddr >= MAXRAM)
        return -1;
    if (!s->bp_dump_phys)
    {
        s->bp_dump_phys = calloc(MAXRAM / 8, 1);
        if (!s->bp_dump_phys)
            return -1;
    }
    s->bp_dump_phys[paddr >> 3] |= 1 << (paddr & 7);
    return 0;
}

static void dump_memory(sim65 s, unsigned phys)
{
    char fname[64];
    unsigned num;
    FILE *f = 0;

    // Find the first unused file name, creating the file atomically so that
    // an existing file is never overwritten.
    for (num = 0;; num++)
    {
        snprintf(fname, sizeof(fname), "atarisim-%05X.%u.dump", phys, num);
        int fd = open(fname, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0)
        {
            f = fdopen(fd, "wb");
            if (!f)
            {
                int e = errno;
                close(fd);
                unlink(fname);
                errno = e;
            }
            break;
        }
        if (errno != EEXIST)
            break;
    }

    if (!f)
    {
        sim65_eprintf(s, "can't create dump file '%s': %s", fname, strerror(errno));
        return;
    }
    if (fwrite(s->mem, 1, MAXRAM, f) != MAXRAM)
        sim65_eprintf(s, "error writing dump file '%s': %s", fname, strerror(errno));
    else
        sim65_dprintf(s, "Memory dumped to '%s'", fname);
    fclose(f);
}

static void check_dump_breakpoint(sim65 s, unsigned addr)
{
    int hit = 0;
    if (unlikely(s->bp_dump && (s->bp_dump[addr >> 3] & (1 << (addr & 7)))))
    {
        // Remove the breakpoint, memory is dumped only the first time
        s->bp_dump[addr >> 3] &= ~(1 << (addr & 7));
        hit = 1;
    }
    unsigned phys = map_addr(s, addr);
    if (unlikely(s->bp_dump_phys && phys < MAXRAM && (s->bp_dump_phys[phys >> 3] & (1 << (phys & 7)))))
    {
        s->bp_dump_phys[phys >> 3] &= ~(1 << (phys & 7));
        hit = 1;
    }
    if (unlikely(hit))
        dump_memory(s, phys);
}

void sim65_add_phys_ram(sim65 s, unsigned addr, unsigned len)
{
    unsigned end = addr + len;
    if (addr >= MAXRAM)
        return;
    if (end >= MAXRAM)
        end = MAXRAM;
    for (; addr < end; addr++)
        s->mems[addr] &= ~ms_undef;
}

void sim65_add_phys_rom(sim65 s, unsigned addr, const unsigned char *data, unsigned len)
{
    unsigned end = addr + len;
    if (addr >= MAXRAM)
        return;
    if (end >= MAXRAM)
        end = MAXRAM;
    for (; addr < end; addr++, data++)
    {
        s->mems[addr] &= ~(ms_undef | ms_invalid);
        s->mems[addr] |= ms_rom;
        s->mem[addr] = *data;
    }
}

void sim65_add_ram(sim65 s, unsigned addr, unsigned len)
{
    for (unsigned i = 0; i < len; i++)
    {
        unsigned paddr = map_addr(s, addr + i);
        if (paddr < MAXRAM)
            s->mems[paddr] &= ~ms_undef;
    }
}

void sim65_add_zeroed_ram(sim65 s, unsigned addr, unsigned len)
{
    for (unsigned i = 0; i < len; i++)
    {
        unsigned paddr = map_addr(s, addr + i);
        if (paddr < MAXRAM)
        {
            s->mems[paddr] &= ~(ms_undef | ms_rom | ms_invalid);
            s->mem[paddr] = 0;
        }
    }
}

void sim65_add_data_ram(sim65 s, unsigned addr, const unsigned char *data, unsigned len)
{
    for (unsigned i = 0; i < len; i++)
    {
        unsigned paddr = map_addr(s, addr + i);
        if (paddr < MAXRAM)
        {
            s->mems[paddr] &= ~(ms_undef | ms_rom | ms_invalid);
            s->mem[paddr] = data[i];
        }
    }
}

void sim65_add_data_rom(sim65 s, unsigned addr, const unsigned char *data, unsigned len)
{
    for (unsigned i = 0; i < len; i++)
    {
        unsigned paddr = map_addr(s, addr + i);
        if (paddr < MAXRAM)
        {
            s->mems[paddr] &= ~(ms_undef | ms_invalid);
            s->mems[paddr] |= ms_rom;
            s->mem[paddr] = data[i];
        }
    }
}

void sim65_add_callback(sim65 s, unsigned addr, sim65_callback cb, enum sim65_cb_type type)
{
    unsigned paddr = map_addr(s, addr);
    if (paddr >= MAXRAM)
        return;
    s->mems[paddr] |= ms_callback;
    switch (type)
    {
        case sim65_cb_read:
            s->cb_read[paddr] = cb;
            break;
        case sim65_cb_write:
            s->cb_write[paddr] = cb;
            break;
        case sim65_cb_exec:
            s->cb_exec[paddr] = cb;
            // Allow reading from next location, as CPU always reads two bytes
            if (addr < 0xFFFF)
            {
                unsigned pnext = map_addr(s, addr + 1);
                if (pnext < MAXRAM)
                    s->mems[pnext] &= ~(ms_undef | ms_invalid);
            }
            break;
    }
}

void sim65_add_callback_range(sim65 s, unsigned addr, unsigned len, sim65_callback cb,
                              enum sim65_cb_type type)
{
    for (unsigned i = 0; i < len; i++)
        sim65_add_callback(s, (addr + i) & 0xFFFF, cb, type);
}

unsigned sim65_get_byte(sim65 s, unsigned addr)
{
    unsigned paddr = map_addr(s, addr);
    if (paddr >= MAXRAM)
        return 0x100;
    if (s->mems[paddr] & ms_invalid)
        return 0x100;
    return s->mem[paddr];
}

void set_error(sim65 s, int e, uint16_t addr)
{
    if (e < 0 && !s->error)
    {
        s->error    = (enum sim65_error)e;
        s->err_addr = addr;
    }
}

static uint8_t readPc_slow(sim65 s, uint16_t addr, unsigned paddr)
{
    if (s->mems[paddr] & ms_undef)
        set_error(s, sim65_err_exec_undef, addr);
    else
        set_error(s, sim65_err_exec_uninit, addr);
    return s->mem[paddr];
}

static inline uint8_t readPc(sim65 s)
{
    uint16_t addr  = s->r.pc;
    unsigned paddr = map_addr(s, addr);
    // Slow read if memory is undefined or invalid:
    return likely(!(s->mems[paddr] & (ms_undef | ms_invalid))) ? s->mem[paddr] : readPc_slow(s, addr, paddr);
}

static uint8_t readByte_slow(sim65 s, uint16_t addr, unsigned paddr)
{
    // Unusual memory
    if ((s->mems[paddr] & ms_callback) && s->cb_read[paddr])
    {
        int e = s->cb_read[paddr](s, &s->r, addr, sim65_cb_read);
        set_error(s, e, addr);
        s->wmem = 1;
        return e;
    }
    else
    {
        if (s->mems[paddr] & ms_undef)
        {
            s->wmem = 1;
            set_error(s, sim65_err_read_undef, addr);
        }
        else if (s->mems[paddr] & ms_invalid)
        {
            s->wmem = 1;
            set_error(s, sim65_err_read_uninit, addr);
            s->mems[paddr] &= ~ms_invalid; // Initializes the memory
        }
        return s->mem[paddr];
    }
}

static inline uint8_t readByte(sim65 s, uint16_t addr)
{
    unsigned paddr = map_addr(s, addr);
    // Slow read if memory is undefined, invalid or a callback location:
    return likely(!(s->mems[paddr] & (ms_undef | ms_invalid | ms_callback))) ? s->mem[paddr]
                                                                             : readByte_slow(s, addr, paddr);
}

static void writeByte_slow(sim65 s, uint16_t addr, unsigned paddr, uint8_t val)
{
    if (!s->mems[paddr])
    {
        if (val != s->mem[paddr])
        {
            s->wmem       = 1;
            s->mem[paddr] = val;
        }
        return;
    }
    s->wmem = 1;
    if (likely(!(s->mems[paddr] & ~ms_invalid)))
    {
        s->mem[paddr]  = val;
        s->mems[paddr] = 0;
    }
    else if ((s->mems[paddr] & ms_callback) && s->cb_write[paddr])
        set_error(s, s->cb_write[paddr](s, &s->r, addr, val), addr);
    else if (s->mems[paddr] & ms_undef)
        set_error(s, sim65_err_write_undef, addr);
    else if (s->mems[paddr] & ms_rom)
        set_error(s, sim65_err_write_rom, addr);
}

static inline void writeByte(sim65 s, uint16_t addr, uint8_t val)
{
    unsigned paddr = map_addr(s, addr);
    // Slow write if memory have any flag (rom, undefined, invalid or a callback location):
    if (likely(!(s->mems[paddr]) && !s->do_prof))
        s->mem[paddr] = val;
    else
        writeByte_slow(s, addr, paddr, val);
}

static inline uint16_t readWord(sim65 s, uint16_t addr)
{
    uint16_t d1 = readByte(s, addr);
    return d1 | (readByte(s, addr + 1) << 8);
}

static uint8_t readIndX(sim65 s, unsigned addr)
{
    s->cycles += 6;
    addr = readWord(s, (addr + s->r.x) & 0xFF);
    return readByte(s, addr);
}

static int readIndY(sim65 s, unsigned addr)
{
    s->cycles += 5;
    addr = readWord(s, addr & 0xFF);
    if (unlikely(((addr & 0xFF) + s->r.y) > 0xFF))
    {
        s->cycles++;
        if (s->do_prof)
        {
            s->prof.ind_y_extra++;
            s->prof.extra[prof_addr(s, s->r.pc - 2)]++;
        }
    }
    return readByte(s, 0xFFFF & (addr + s->r.y));
}

static void writeIndX(sim65 s, unsigned addr, unsigned val)
{
    s->cycles += 6;
    addr = readWord(s, (addr + s->r.x) & 0xFF);
    writeByte(s, addr, val);
}

static void writeIndY(sim65 s, unsigned addr, unsigned val)
{
    s->cycles += 6;
    addr = readWord(s, addr & 0xFF);
    writeByte(s, 0xFFFF & (addr + s->r.y), val);
}

#define FLAG_C SIM65_FLAG_C
#define FLAG_Z SIM65_FLAG_Z
#define FLAG_I SIM65_FLAG_I
#define FLAG_D SIM65_FLAG_D
#define FLAG_B SIM65_FLAG_B
#define FLAG_V SIM65_FLAG_V
#define FLAG_N SIM65_FLAG_N

#define SETZ(a) set_flags(s, FLAG_Z, (a) & 0xFF ? 0 : FLAG_Z)
#define SETC(a) set_flags(s, FLAG_C, (a) ? FLAG_C : 0)
#define SETV(a) set_flags(s, FLAG_V, (a) ? FLAG_V : 0)
#define SETD(a) set_flags(s, FLAG_D, (a) ? FLAG_D : 0)
#define SETN(a) set_flags(s, FLAG_N, (a) & 0x80 ? FLAG_N : 0)
#define SETI(a) set_flags(s, FLAG_I, (a) ? FLAG_I : 0)
#define GETC    get_flags(s, FLAG_C)
#define GETD    get_flags(s, FLAG_D)

// Implements ADC instruction, adding the accumulator with the given value.
static void do_adc(sim65 s, unsigned val)
{
    if (GETD)
    {
        // Decimal mode:
        // Z flag is computed as the binary version.
        unsigned tmp = s->r.a + val + (GETC ? 1 : 0);
        SETZ(tmp);
        // ADC value is computed in decimal
        tmp = (s->r.a & 0xF) + (val & 0xF) + (GETC ? 1 : 0);
        if (tmp >= 10)
            tmp = (tmp - 10) | 16;
        tmp += (s->r.a & 0xF0) + (val & 0xF0);
        SETN(tmp);
        SETV(!((s->r.a ^ val) & 0x80) && ((val ^ tmp) & 0x80));
        if (tmp > 0x9F)
            tmp += 0x60;
        SETC(tmp > 0xFF);
        s->r.a = tmp & 0xFF;
    }
    else
    {
        // Binary mode
        unsigned tmp = s->r.a + val + (GETC ? 1 : 0);
        SETV(((~(s->r.a ^ val)) & (s->r.a ^ tmp)) & 0x80);
        //  SETV(!((s->r.a ^ val) & 0x80) && ((val ^ tmp) & 0x80));
        SETC(tmp > 0xFF);
        SETN(tmp);
        SETZ(tmp);
        s->r.a = tmp & 0xFF;
    }
}

// Implements SBC instruction, subtract the accumulator to the given value.
static void do_sbc(sim65 s, unsigned val)
{
    if (GETD)
    {
        // Decimal mode:
        val = val ^ 0xFF;

        // Z and V flags computed as the binary version.
        unsigned tmp = s->r.a + val + (GETC ? 1 : 0);
        SETV((((s->r.a ^ val)) & (s->r.a ^ tmp)) & 0x80);
        SETZ(tmp);

        // ADC value is computed in decimal
        tmp = (s->r.a & 0xF) + (val & 0xF) + (GETC ? 1 : 0);
        if (tmp < 0x10)
            tmp = (tmp - 6) & 0x0F;

        tmp += (s->r.a & 0xF0) + (val & 0xF0);
        if (tmp < 0x100)
            tmp = (tmp - 0x60) & 0xFF;

        SETN(tmp);
        SETC(tmp > 0xFF);
        s->r.a = tmp & 0xFF;
    }
    else
    {
        // Binary mode
        unsigned tmp = s->r.a + 0xFF - val + (GETC ? 1 : 0);
        SETV((((s->r.a ^ val)) & (s->r.a ^ tmp)) & 0x80);
        SETC(tmp > 0xFF);
        SETN(tmp);
        SETZ(tmp);
        s->r.a = tmp & 0xFF;
    }
}

// Implements branch instructions
static void do_branch(sim65 s, int8_t off, uint8_t mask, int cond)
{
    s->cycles += 2;
    if (!get_flags(s, mask) == !cond)
    {
        s->cycles++;
        if (s->do_prof)
        {
            s->prof.branch[prof_addr(s, s->r.pc - 2)]++;
            s->prof.branch_taken++;
        }
        uint16_t val = (s->r.pc + off) & 0xFFFF;
        if ((val & 0xFF00) != (s->r.pc & 0xFF00))
        {
            s->cycles++;
            if (s->do_prof)
            {
                s->prof.extra[prof_addr(s, s->r.pc - 2)]++;
                s->prof.branch_extra++;
            }
        }
        s->r.pc = val;
    }
    else if (s->do_prof)
        s->prof.branch_skip++;
}

static void do_extra_absx(sim65 s, unsigned addr)
{
    if (((addr & 0xFF) + s->r.x) > 0xFF)
    {
        s->cycles++;
        if (s->do_prof)
        {
            s->prof.extra[prof_addr(s, s->r.pc - 3)]++;
            s->prof.abs_x_extra++;
        }
    }
}

static void do_extra_absy(sim65 s, unsigned addr)
{
    if (((addr & 0xFF) + s->r.y) > 0xFF)
    {
        s->cycles++;
        if (s->do_prof)
        {
            s->prof.extra[prof_addr(s, s->r.pc - 3)]++;
            s->prof.abs_y_extra++;
        }
    }
}

#define ZP_R1  val = readByte(s, data & 0xFF)
#define ZP_W1  writeByte(s, data & 0xFF, val)
#define ZPX_R1 val = readByte(s, (data + s->r.x) & 0xFF)
#define ZPX_W1 writeByte(s, (data + s->r.x) & 0xFF, val)
#define ZPY_R1 val = readByte(s, (data + s->r.y) & 0xFF)
#define ZPY_W1 writeByte(s, (data + s->r.y) & 0xFF, val)
#define ABS_R1 val = readByte(s, data)
#define ABS_W1 writeByte(s, data, val)
#define ABX_R1 val = readByte(s, data + s->r.x)
#define ABX_W1 writeByte(s, data + s->r.x, val)
#define ABY_R1 val = readByte(s, data + s->r.y)
#define ABY_W1 writeByte(s, data + s->r.y, val)
#define IND_X(op)            \
    val = readIndX(s, data); \
    op
#define IND_Y(op)            \
    val = readIndY(s, data); \
    op
#define INDW_X(op) \
    op;            \
    writeIndX(s, data, val)
#define INDW_Y(op) \
    op;            \
    writeIndY(s, data, val)

#define ORA        \
    s->r.a |= val; \
    SETZ(s->r.a);  \
    SETN(s->r.a)
#define AND        \
    s->r.a &= val; \
    SETZ(s->r.a);  \
    SETN(s->r.a)
#define EOR        \
    s->r.a ^= val; \
    SETZ(s->r.a);  \
    SETN(s->r.a)
#define ADC do_adc(s, val)
#define SBC do_sbc(s, val)
#define ASL                  \
    SETC(val & 0x80);        \
    val = (val << 1) & 0xFF; \
    SETZ(val);               \
    SETN(val)
#define ROL                            \
    val = (val << 1) | (GETC ? 1 : 0); \
    SETC(val & 256);                   \
    val &= 0xFF;                       \
    SETZ(val);                         \
    SETN(val)
#define LSR                  \
    SETC(val & 1);           \
    val = (val >> 1) & 0xFF; \
    SETZ(val);               \
    SETN(val)
#define ROR                  \
    val |= (GETC ? 256 : 0); \
    SETC(val & 1);           \
    val = (val >> 1) & 0xFF; \
    SETZ(val);               \
    SETN(val)

#define SET_ZN \
    SETN(val); \
    SETZ(val)
#define DEC                 \
    val = (val - 1) & 0xFF; \
    SET_ZN
#define INC                 \
    val = (val + 1) & 0xFF; \
    SET_ZN
#define CMP                       \
    val = (s->r.a + 0x100 - val); \
    SET_ZN;                       \
    SETC(val > 0xFF)
#define CPX                       \
    val = (s->r.x + 0x100 - val); \
    SET_ZN;                       \
    SETC(val > 0xFF)
#define CPY                       \
    val = (s->r.y + 0x100 - val); \
    SET_ZN;                       \
    SETC(val > 0xFF)

#define LDA \
    SET_ZN; \
    s->r.a = val
#define LDX \
    SET_ZN; \
    s->r.x = val
#define LDY \
    SET_ZN; \
    s->r.y = val
#define STA val = s->r.a
#define STX val = s->r.x
#define STY val = s->r.y
#define PUSH(val)                      \
    s->cycles += 3;                    \
    writeByte(s, 0x100 + s->r.s, val); \
    s->r.s = (s->r.s - 1) & 0xFF
#define POP                       \
    s->r.s = (s->r.s + 1) & 0xFF; \
    val    = readByte(s, 0x100 + s->r.s)

// Complete ops
#define ZP_R(op)    \
    s->cycles += 3; \
    ZP_R1;          \
    op
#define ZP_W(op)    \
    s->cycles += 3; \
    op;             \
    ZP_W1
#define ZP_RW(op)   \
    s->cycles += 5; \
    ZP_R1;          \
    op;             \
    ZP_W1

#define ABS_R(op)   \
    s->cycles += 4; \
    ABS_R1;         \
    op
#define ABS_W(op)   \
    s->cycles += 4; \
    op;             \
    ABS_W1
#define ABS_RW(op)  \
    s->cycles += 6; \
    ABS_R1;         \
    op;             \
    ABS_W1

#define ZPX_R(op)   \
    s->cycles += 4; \
    ZPX_R1;         \
    op
#define ZPX_W(op)   \
    s->cycles += 4; \
    op;             \
    ZPX_W1
#define ZPX_RW(op)  \
    s->cycles += 6; \
    ZPX_R1;         \
    op;             \
    ZPX_W1

#define ZPY_R(op)   \
    s->cycles += 4; \
    ZPY_R1;         \
    op
#define ZPY_W(op)   \
    s->cycles += 4; \
    op;             \
    ZPY_W1

#define ABX_R(op)           \
    s->cycles += 4;         \
    do_extra_absx(s, data); \
    ABX_R1;                 \
    op
#define ABX_W(op)   \
    s->cycles += 5; \
    op;             \
    ABX_W1
#define ABX_RW(op)  \
    s->cycles += 7; \
    ABX_R1;         \
    op;             \
    ABX_W1

#define ABY_R(op)           \
    s->cycles += 4;         \
    do_extra_absy(s, data); \
    ABY_R1;                 \
    op
#define ABY_W(op)   \
    s->cycles += 5; \
    op;             \
    ABY_W1

#define IMM(op)     \
    s->cycles += 2; \
    val = data;     \
    op
#define IMP_A(op)   \
    s->cycles += 2; \
    val = s->r.a;   \
    op;             \
    s->r.a = val;   \
    SET_ZN
#define IMP_Y(op)   \
    s->cycles += 2; \
    val = s->r.y;   \
    op;             \
    s->r.y = val;   \
    SET_ZN
#define IMP_X(op)   \
    s->cycles += 2; \
    val = s->r.x;   \
    op;             \
    s->r.x = val;   \
    SET_ZN
#define TXS()       \
    s->cycles += 2; \
    s->r.s = s->r.x;

#define BRA_0(a) do_branch(s, data, a, 0)
#define BRA_1(a) do_branch(s, data, a, 1)
#define JMP()       \
    s->cycles += 3; \
    s->r.pc = data
#define JMP16()     \
    s->cycles += 5; \
    s->r.pc = readWord(s, data)
#define JSR() do_jsr(s, data)
#define RTS() do_rts(s)
#define RTI() do_rti(s)

#define CL_F(f)     \
    s->cycles += 2; \
    set_flags(s, f, 0)
#define SE_F(f)     \
    s->cycles += 2; \
    set_flags(s, f, f)

#define POP_P       \
    s->cycles += 4; \
    POP;            \
    set_flags(s, 0xFF, val | 0x30)
#define POP_A       \
    s->cycles += 4; \
    POP;            \
    LDA

// Special case BIT instructions as sometimes are used to SKIP
void do_bit(sim65 s, uint16_t addr)
{
    unsigned paddr = map_addr(s, addr);
    if ((s->mems[paddr] & ms_invalid) && !(s->mems[paddr] & ms_callback))
        s->p_valid |= (FLAG_N | FLAG_V | FLAG_Z);
    else
    {
        uint8_t val = readByte(s, addr);
        SETN(val);
        SETV(val & 0x40);
        SETZ(s->r.a & val);
    }
}
#define BIT_ZP      \
    s->cycles += 3; \
    do_bit(s, data & 0xFF)
#define BIT_ABS     \
    s->cycles += 4; \
    do_bit(s, data)

static void do_jsr(sim65 s, unsigned data)
{
    s->r.pc = (s->r.pc - 1) & 0xFFFF;
    PUSH(s->r.pc >> 8);
    PUSH(s->r.pc);
    s->r.pc = data;
}

static void do_rts(sim65 s)
{
    unsigned val;
    POP;
    s->r.pc = val;
    POP;
    s->r.pc |= val << 8;
    s->r.pc = (s->r.pc + 1) & 0xFFFF;
    s->cycles += 6;
}

static void do_rti(sim65 s)
{
    unsigned val;
    POP_P; // NOTE: already adds 4 cycles
    POP;
    s->r.pc = val;
    POP;
    s->r.pc |= val << 8;
    s->r.pc = (s->r.pc) & 0xFFFF;
    s->cycles += 2;
}

static int next(sim65 s)
{
    unsigned ins, data, val;

    // Return from sim65_call(), independent of the current memory mapping
    if (unlikely(s->in_call && s->r.pc == 0xFFFF))
    {
        set_error(s, sim65_err_call_ret, s->r.pc);
        if (get_error_exit(s))
            return -1;
    }

    // Dump memory if this address is a breakpoint
    check_dump_breakpoint(s, s->r.pc);

    // See if out vector
    unsigned paddr = map_addr(s, s->r.pc);
    if (s->cb_exec[paddr])
    {
        set_error(s, s->cb_exec[paddr](s, &s->r, s->r.pc, sim65_cb_exec), s->r.pc);
        if (get_error_exit(s))
            return -1;
    }

    if (s->debug >= sim65_debug_trace)
        sim65_print_reg(s, s->trace_file);

    if (s->cycle_limit && s->cycles >= s->cycle_limit)
    {
        set_error(s, sim65_err_cycle_limit, s->r.pc);
        return -1;
    }

    // Read instruction and data - always prefetched in real 6502 CPU
    ins  = readPc(s);
    data = readByte(s, s->r.pc + 1);

    // And if instruction is 3 bytes, read high byte of data
    if (ilen[ins] > 2)
        data |= readByte(s, s->r.pc + 2) << 8;

    // Update PC
    s->r.pc += ilen[ins];

    switch (ins)
    {
        case 0x00: set_error(s, sim65_err_break, s->r.pc - 1); break;
        case 0x01: IND_X(ORA); break;               //
        case 0x05: ZP_R(ORA); break;                //
        case 0x06: ZP_RW(ASL); break;               //
        case 0x08: PUSH(get_flags(s, 0xFF)); break; // PHP
        case 0x09: IMM(ORA); break;                 //
        case 0x0A: IMP_A(ASL); break;               //
        case 0x0D: ABS_R(ORA); break;               //
        case 0x0E: ABS_RW(ASL); break;              //
        case 0x10: BRA_0(FLAG_N); break;            // BPL
        case 0x11: IND_Y(ORA); break;               //
        case 0x15: ZPX_R(ORA); break;               //
        case 0x16: ZPX_RW(ASL); break;              //
        case 0x18: CL_F(FLAG_C); break;             // CLC
        case 0x19: ABY_R(ORA); break;               //
        case 0x1d: ABX_R(ORA); break;               //
        case 0x1e: ABX_RW(ASL); break;              //
        case 0x20: JSR(); break;                    // JSR
        case 0x21: IND_X(AND); break;               //
        case 0x24: BIT_ZP; break;                   //
        case 0x25: ZP_R(AND); break;                //
        case 0x26: ZP_RW(ROL); break;               //
        case 0x28: POP_P; break;                    // PLP
        case 0x29: IMM(AND); break;                 //
        case 0x2a: IMP_A(ROL); break;               //
        case 0x2c: BIT_ABS; break;                  //
        case 0x2d: ABS_R(AND); break;               //
        case 0x2e: ABS_RW(ROL); break;              //
        case 0x30: BRA_1(FLAG_N); break;            //
        case 0x31: IND_Y(AND); break;               //
        case 0x35: ZPX_R(AND); break;               //
        case 0x36: ZPX_RW(ROL); break;              //
        case 0x38: SE_F(FLAG_C); break;             // SEC
        case 0x39: ABY_R(AND); break;               //
        case 0x3d: ABX_R(AND); break;               //
        case 0x3e: ABX_RW(ROL); break;              //
        case 0x40: RTI(); break;                    // RTI
        case 0x41: IND_X(EOR); break;               //
        case 0x45: ZP_R(EOR); break;                //
        case 0x46: ZP_RW(LSR); break;               //
        case 0x48: PUSH(s->r.a); break;             // PHA
        case 0x49: IMM(EOR); break;                 //
        case 0x4a: IMP_A(LSR); break;               //
        case 0x4c: JMP(); break;                    // JMP
        case 0x4d: ABS_R(EOR); break;               //
        case 0x4e: ABS_RW(LSR); break;              //
        case 0x50: BRA_0(FLAG_V); break;            //
        case 0x51: IND_Y(EOR); break;               //
        case 0x55: ZPX_R(EOR); break;               //
        case 0x56: ZPX_RW(LSR); break;              //
        case 0x58: CL_F(FLAG_I); break;             // CLI
        case 0x59: ABY_R(EOR); break;               //
        case 0x5d: ABX_R(EOR); break;               //
        case 0x5e: ABX_RW(LSR); break;              //
        case 0x60: RTS(); break;                    // RTS
        case 0x61: IND_X(ADC); break;               //
        case 0x65: ZP_R(ADC); break;                //
        case 0x66: ZP_RW(ROR); break;               //
        case 0x68: POP_A; break;                    // PLA
        case 0x69: IMM(ADC); break;                 //
        case 0x6a: IMP_A(ROR); break;               //
        case 0x6c: JMP16(); break;                  // JMP ()
        case 0x6d: ABS_R(ADC); break;               //
        case 0x6e: ABS_RW(ROR); break;              //
        case 0x70: BRA_1(FLAG_V); break;            //
        case 0x71: IND_Y(ADC); break;               //
        case 0x75: ZPX_R(ADC); break;               //
        case 0x76: ZPX_RW(ROR); break;              //
        case 0x78: SE_F(FLAG_I); break;             // SEI
        case 0x79: ABY_R(ADC); break;               //
        case 0x7d: ABX_R(ADC); break;               //
        case 0x7e: ABX_RW(ROR); break;              //
        case 0x81: INDW_X(STA); break;              //
        case 0x84: ZP_W(STY); break;                //
        case 0x85: ZP_W(STA); break;                //
        case 0x86: ZP_W(STX); break;                //
        case 0x88: IMP_Y(DEC); break;               // DEY
        case 0x8a: IMP_X(LDA); break;               // TXA
        case 0x8c: ABS_W(STY); break;               //
        case 0x8d: ABS_W(STA); break;               //
        case 0x8e: ABS_W(STX); break;               //
        case 0x90: BRA_0(FLAG_C); break;            // BCC
        case 0x91: INDW_Y(STA); break;              //
        case 0x94: ZPX_W(STY); break;               //
        case 0x95: ZPX_W(STA); break;               //
        case 0x96: ZPY_W(STX); break;               //
        case 0x98: IMP_Y(LDA); break;               // TYA
        case 0x99: ABY_W(STA); break;               //
        case 0x9a: TXS(); break;                    // TXS
        case 0x9d: ABX_W(STA); break;               //
        case 0xa0: IMM(LDY); break;                 //
        case 0xa1: IND_X(LDA); break;               //
        case 0xa2: IMM(LDX); break;                 //
        case 0xa4: ZP_R(LDY); break;                //
        case 0xa5: ZP_R(LDA); break;                //
        case 0xa6: ZP_R(LDX); break;                //
        case 0xa8: IMP_A(LDY); break;               // TAY
        case 0xa9: IMM(LDA); break;                 //
        case 0xaa: IMP_A(LDX); break;               // TAX
        case 0xac: ABS_R(LDY); break;               //
        case 0xad: ABS_R(LDA); break;               //
        case 0xae: ABS_R(LDX); break;               //
        case 0xb0: BRA_1(FLAG_C); break;            // BCS
        case 0xb1: IND_Y(LDA); break;               //
        case 0xb4: ZPX_R(LDY); break;               //
        case 0xb5: ZPX_R(LDA); break;               //
        case 0xb6: ZPY_R(LDX); break;               //
        case 0xb8: CL_F(FLAG_V); break;             // CLV
        case 0xb9: ABY_R(LDA); break;               //
        case 0xba: IMP_X(val = s->r.s); break;      // TSX
        case 0xbc: ABX_R(LDY); break;               //
        case 0xbd: ABX_R(LDA); break;               //
        case 0xbe: ABY_R(LDX); break;               //
        case 0xc0: IMM(CPY); break;                 //
        case 0xc1: IND_X(CMP); break;               //
        case 0xc4: ZP_R(CPY); break;                //
        case 0xc5: ZP_R(CMP); break;                //
        case 0xc6: ZP_RW(DEC); break;               //
        case 0xc8: IMP_Y(INC); break;               // INY
        case 0xc9: IMM(CMP); break;                 //
        case 0xca: IMP_X(DEC); break;               // DEX
        case 0xcc: ABS_R(CPY); break;               //
        case 0xcd: ABS_R(CMP); break;               //
        case 0xce: ABS_RW(DEC); break;              //
        case 0xd0: BRA_0(FLAG_Z); break;            // BNE
        case 0xd1: IND_Y(CMP); break;               //
        case 0xd5: ZPX_R(CMP); break;               //
        case 0xd6: ZPX_RW(DEC); break;              //
        case 0xd8: CL_F(FLAG_D); break;             // CLD
        case 0xd9: ABY_R(CMP); break;               //
        case 0xdd: ABX_R(CMP); break;               //
        case 0xde: ABX_RW(DEC); break;              //
        case 0xe0: IMM(CPX); break;                 //
        case 0xe1: IND_X(SBC); break;               //
        case 0xe4: ZP_R(CPX); break;                //
        case 0xe5: ZP_R(SBC); break;                //
        case 0xe6: ZP_RW(INC); break;               //
        case 0xe8: IMP_X(INC); break;               // INX
        case 0xe9: IMM(SBC); break;                 //
        case 0xea: s->cycles += 2; break;           // NOP
        case 0xec: ABS_R(CPX); break;               //
        case 0xed: ABS_R(SBC); break;               //
        case 0xee: ABS_RW(INC); break;              //
        case 0xf0: BRA_1(FLAG_Z); break;            // BEQ
        case 0xf1: IND_Y(SBC); break;               //
        case 0xf5: ZPX_R(SBC); break;               //
        case 0xf6: ZPX_RW(INC); break;              //
        case 0xf8: SE_F(FLAG_D); break;             // SED
        case 0xf9: ABY_R(SBC); break;               //
        case 0xfd: ABX_R(SBC); break;               //
        case 0xfe: ABX_RW(INC); break;              //
        default: set_error(s, sim65_err_invalid_ins, s->r.pc - 1);
    }
    return ins;
}

enum sim65_error sim65_run(sim65 s, struct sim65_reg *regs, unsigned addr)
{
    if (regs)
        memcpy(&s->r, regs, sizeof(*regs));

    s->error = sim65_err_none;
    s->r.pc  = addr;

    if (s->do_prof)
    {
        while (!get_error_exit(s))
        {
            // If profiling, store old info for each instruction
            uint64_t old_cycles = 0;
            struct sim65_reg old_regs;
            old_cycles      = s->cycles;
            old_regs        = s->r;
            s->wmem         = 0;
            unsigned pc_idx = prof_addr(s, old_regs.pc);

            // Execute instruction
            int ins = next(s);
            if (ins < 1)
                break;

            // Update profile information
            unsigned cyc = s->cycles - old_cycles;
            s->prof.instructions++;
            s->prof.cycles[pc_idx] += cyc;
            if (s->r.a == old_regs.a && s->r.x == old_regs.x && s->r.y == old_regs.y && s->r.p == old_regs.p && s->r.s == old_regs.s && s->r.pc == old_regs.pc + ilen[ins] && !s->wmem)
            {
                s->prof.mflag[pc_idx] += cyc;
            }
        }
    }
    else
        while (!get_error_exit(s))
            next(s);

    if (regs)
        memcpy(regs, &s->r, sizeof(*regs));

    return s->error;
}

// Calls the emulator at given code, ends on RTS
enum sim65_error sim65_call(sim65 s, struct sim65_reg *regs, unsigned addr)
{
    // Setup registers if given
    if (regs)
        memcpy(&s->r, regs, sizeof(*regs));

    // Save original PC
    unsigned old_pc = s->r.pc;
    int old_in_call = s->in_call;

    // Use 0xFFFF as return address
    s->r.pc    = 0xFFFF;
    s->in_call = 1;

    // Execute a JSR
    do_jsr(s, addr);

    // And continue the emulator
    enum sim65_error err = sim65_run(s, 0, addr);

    // If we got from a JSR return, simply return ok
    if (err == sim65_err_call_ret)
    {
        // Now, return to old address
        s->r.pc = old_pc;
        err = s->error = sim65_err_none;
    }
    s->in_call = old_in_call;

    return err;
}

void sim65_set_debug(sim65 s, enum sim65_debug level)
{
    s->debug = level;
}

void sim65_set_trace_file(sim65 s, FILE *f)
{
    if (f)
        s->trace_file = f;
    else
        s->trace_file = stderr;
}

void sim65_set_error_level(sim65 s, enum sim65_error_lvl level)
{
    s->errlvl = level;
}

// --------------------------------------------------------------------
// Trace printing functions
// --------------------------------------------------------------------
static const char *hex_digits = "0123456789ABCDEF";
static char *hex2(char *c, uint8_t x)
{
    c[0] = hex_digits[x >> 4];
    c[1] = hex_digits[x & 15];
    return c + 2;
}

static char *hex4(char *c, uint16_t x)
{
    c[0] = hex_digits[x >> 12];
    c[1] = hex_digits[(x >> 8) & 15];
    c[2] = hex_digits[(x >> 4) & 15];
    c[3] = hex_digits[x & 15];
    return c + 4;
}

static char *hex8(char *c, uint32_t x)
{
    c[0] = hex_digits[(x >> 28) & 15];
    c[1] = hex_digits[(x >> 24) & 15];
    c[2] = hex_digits[(x >> 20) & 15];
    c[3] = hex_digits[(x >> 16) & 15];
    c[4] = hex_digits[(x >> 12) & 15];
    c[5] = hex_digits[(x >> 8) & 15];
    c[6] = hex_digits[(x >> 4) & 15];
    c[7] = hex_digits[x & 15];
    return c + 8;
}

static void print_mem_phys(char *buf, sim65 s, unsigned addr)
{
    if (addr < MAXRAM && !(s->mems[addr] & ms_invalid))
    {
        if (!(s->mems[addr] & ms_rom))
        {
            buf[0] = '[';
            hex2(buf + 1, s->mem[addr]);
            buf[3] = ']';
            buf[4] = 0;
        }
        else
        {
            buf[0] = '{';
            hex2(buf + 1, s->mem[addr]);
            buf[3] = '}';
            buf[4] = 0;
        }
    }
    else if (addr < MAXRAM && (s->mems[addr] & ms_undef))
        memcpy(buf, "[UU]", 4);
    else
        memcpy(buf, "[NN]", 4);
}

static void print_mem(char *buf, sim65 s, unsigned laddr)
{
    print_mem_phys(buf, s, map_addr(s, laddr));
}

static void print_mem_count(char *buf, sim65 s, unsigned addr, unsigned len, int from_phys)
{
    unsigned i;
    for (i = 0; i < len; i++)
    {
        if (from_phys)
            print_mem_phys(buf + i * 4, s, addr + i);
        else
            print_mem(buf + i * 4, s, addr + i);
    }
}

static char *print_lbl_max(char *buf, char *lbl, int max)
{
    int ln = strlen(lbl);
    if (ln > max)
    {
        *buf++ = '?';
        memcpy(buf, lbl + ln - max + 1, max - 1);
        buf += max - 1;
    }
    else
    {
        memcpy(buf, lbl, ln);
        buf += ln;
    }
    return buf;
}

static char *print_abs_label(sim65 s, char *buf, uint16_t addr, char idx)
{
    char *l = get_label(s, addr);
    if (l && *l)
        buf = print_lbl_max(buf, l, 24);
    else
    {
        *buf++ = '$';
        buf    = hex4(buf, addr);
    }
    if (idx)
    {
        *buf++ = ',';
        *buf++ = idx;
    }
    return buf;
}

static char *print_zp_label(sim65 s, char *buf, uint16_t addr, char idx)
{
    char *l = get_label(s, addr);
    if (l && *l)
        buf = print_lbl_max(buf, l, 24);
    else
    {
        *buf++ = '$';
        buf    = hex2(buf, addr);
    }
    if (idx)
    {
        *buf++ = ',';
        *buf++ = idx;
    }
    return buf;
}

static char *print_ind_label(sim65 s, char *buf, uint16_t addr, char idx, int hint)
{
    char *l = get_label(s, addr);
    *buf++  = '(';
    if (l && *l)
        buf = print_lbl_max(buf, l, 14);
    else
    {
        *buf++ = '$';
        if (idx)
            buf = hex2(buf, addr);
        else
            buf = hex4(buf, addr);
    }
    if (idx == 'Y')
        *buf++ = ')';

    if (idx)
    {
        *buf++ = ',';
        *buf++ = idx;
    }

    if (idx != 'Y')
        *buf++ = ')';

    if (hint)
    {
        *buf++ = ' ';
        *buf++ = '[';
        *buf++ = '$';

        if (idx == 'X')
            buf = hex4(buf, readWord(s, 0xFF & (addr + s->r.x)));
        else if (idx == 'Y')
            buf = hex4(buf, readWord(s, addr) + s->r.y);
        else
            buf = hex4(buf, readWord(s, addr));
        *buf++ = ']';
    }

    return buf;
}

#define PSTR(str)                  \
    memcpy(buf, str, strlen(str)); \
    buf += strlen(str)
#define PHX2(val) buf = hex2(buf, val)
#define PHX4(val) buf = hex4(buf, val)
#define PNAM(name) \
    PSTR(name);    \
    buf++;
#define PLAB(val)  buf = print_abs_label(s, buf, val, 0)
#define PLABX(val) buf = print_abs_label(s, buf, val, 'X')
#define PLABY(val) buf = print_abs_label(s, buf, val, 'Y')
#define PLZP(val)  buf = print_zp_label(s, buf, val, 0)
#define PLZPX(val) buf = print_zp_label(s, buf, val, 'X')
#define PLZPY(val) buf = print_zp_label(s, buf, val, 'Y')
#define PLIDX(val) buf = print_ind_label(s, buf, val, 'X', hint)
#define PLIDY(val) buf = print_ind_label(s, buf, val, 'Y', hint)
#define PLIND(val) buf = print_ind_label(s, buf, val, 0, hint)
#define PXTRA(b, r, h) \
    if (h) buf[18] = ((((b) + (r)) ^ (b)) & 0xFF00) ? '*' : buf[18]

#define INSPRT_IMM(name) \
    PNAM(name);          \
    PSTR("#$");          \
    PHX2(data)
#define INSPRT_BRA(name)              \
    PNAM(name);                       \
    PXTRA(pc + 2, (int8_t)(data), 1); \
    PLAB(pc + 2 + (int8_t)data)
#define INSPRT_ABS(name) \
    PNAM(name);          \
    PLAB(data)
#define INSPRT_ABXW(name) \
    PNAM(name);           \
    PLABX(data)
#define INSPRT_ABYW(name) \
    PNAM(name);           \
    PLABY(data)
#define INSPRT_ABX(name)       \
    PNAM(name);                \
    PXTRA(data, s->r.x, hint); \
    PLABX(data)
#define INSPRT_ABY(name)       \
    PNAM(name);                \
    PXTRA(data, s->r.y, hint); \
    PLABY(data)
#define INSPRT_ZPG(name) \
    PNAM(name);          \
    PLZP(data)
#define INSPRT_ZPX(name) \
    PNAM(name);          \
    PLZPX(data)
#define INSPRT_ZPY(name) \
    PNAM(name);          \
    PLZPY(data)
#define INSPRT_IDX(name) \
    PNAM(name);          \
    PLIDX(data)
#define INSPRT_IDY(name)                    \
    PNAM(name);                             \
    PXTRA(readWord(s, data), s->r.y, hint); \
    PLIDY(data)
#define INSPRT_IDYW(name) \
    PNAM(name);           \
    PLIDY(data)
#define INSPRT_IND(name) \
    PNAM(name);          \
    PLIND(data)
#define INSPRT_IMP(name) PNAM(name)
#define INSPRT_ACC(name) \
    PNAM(name);          \
    PSTR("A")

static void print_curr_ins(const sim65 s, uint16_t pc, unsigned phys, char *buf, int hint, int from_phys)
{
    unsigned ins = 0, data = 0, c = 0;
    if (from_phys)
    {
        ins = phys < MAXRAM ? s->mem[phys] : 0;
        if (ilen[ins] == 2)
            data = phys + 1 < MAXRAM ? s->mem[phys + 1] : 0;
        else if (ilen[ins] == 3)
            data = (phys + 1 < MAXRAM ? s->mem[phys + 1] : 0) + (phys + 2 < MAXRAM ? s->mem[phys + 2] << 8 : 0);
    }
    else
    {
        ins = s->mem[map_addr(s, pc)];
        if (ilen[ins] == 2)
            data = s->mem[map_addr(s, 1 + pc)];
        else if (ilen[ins] == 3)
            data = s->mem[map_addr(s, 1 + pc)] + (s->mem[map_addr(s, 2 + pc)] << 8);
    }

    if (s->labels)
    {
        char *ebuf = buf + 19;
        char *l    = get_label(s, pc);
        buf        = print_lbl_max(buf, l, 16);
        if (*l)
            *buf++ = ':';
        while (buf < ebuf)
            *buf++ = ' ';
    }
    else
    {
        *buf++ = ':';
        *buf++ = ' ';
    }

    int ln = 21;
    if (s->labels)
        ln = 31;
    memset(buf, ' ', ln + 9);
    buf[ln] = ';';
    c       = ilen[ins];
    print_mem_count(buf + ln + 2, s, from_phys ? phys : pc, c, from_phys);
    buf[ln + 2 + c * 4] = 0;

    switch (ins)
    {
        case 0x00: INSPRT_IMP("BRK"); break;
        case 0x01: INSPRT_IDX("ORA"); break;
        case 0x02: INSPRT_IMP("kil"); break;
        case 0x03: INSPRT_IDYW("slo"); break;
        case 0x04: INSPRT_ZPG("dop"); break;
        case 0x05: INSPRT_ZPG("ORA"); break;
        case 0x06: INSPRT_ZPG("ASL"); break;
        case 0x07: INSPRT_ZPG("slo"); break;
        case 0x08: INSPRT_IMP("PHP"); break;
        case 0x09: INSPRT_IMM("ORA"); break;
        case 0x0A: INSPRT_ACC("ASL"); break;
        case 0x0B: INSPRT_IMM("aac"); break;
        case 0x0C: INSPRT_ABS("top"); break;
        case 0x0D: INSPRT_ABS("ORA"); break;
        case 0x0E: INSPRT_ABS("ASL"); break;
        case 0x0F: INSPRT_ABS("slo"); break;
        case 0x10: INSPRT_BRA("BPL"); break;
        case 0x11: INSPRT_IDY("ORA"); break;
        case 0x12: INSPRT_IMP("kil"); break;
        case 0x13: INSPRT_IDX("slo"); break;
        case 0x14: INSPRT_ZPX("dop"); break;
        case 0x15: INSPRT_ZPX("ORA"); break;
        case 0x16: INSPRT_ZPX("ASL"); break;
        case 0x17: INSPRT_ZPX("slo"); break;
        case 0x18: INSPRT_IMP("CLC"); break;
        case 0x19: INSPRT_ABY("ORA"); break;
        case 0x1A: INSPRT_IMP("nop"); break;
        case 0x1B: INSPRT_ABY("slo"); break;
        case 0x1C: INSPRT_ABX("top"); break;
        case 0x1D: INSPRT_ABX("ORA"); break;
        case 0x1E: INSPRT_ABXW("ASL"); break;
        case 0x1F: INSPRT_ABXW("slo"); break;
        case 0x20: INSPRT_ABS("JSR"); break;
        case 0x21: INSPRT_IDX("AND"); break;
        case 0x22: INSPRT_IMP("kil"); break;
        case 0x23: INSPRT_IDX("rla"); break;
        case 0x24: INSPRT_ZPG("BIT"); break;
        case 0x25: INSPRT_ZPG("AND"); break;
        case 0x26: INSPRT_ZPG("ROL"); break;
        case 0x27: INSPRT_ZPG("rla"); break;
        case 0x28: INSPRT_IMP("PLP"); break;
        case 0x29: INSPRT_IMM("AND"); break;
        case 0x2A: INSPRT_ACC("ROL"); break;
        case 0x2B: INSPRT_IMM("aac"); break;
        case 0x2C: INSPRT_ABS("BIT"); break;
        case 0x2D: INSPRT_ABS("AND"); break;
        case 0x2E: INSPRT_ABS("ROL"); break;
        case 0x2F: INSPRT_ABS("rla"); break;
        case 0x30: INSPRT_BRA("BMI"); break;
        case 0x31: INSPRT_IDY("AND"); break;
        case 0x32: INSPRT_IMP("kil"); break;
        case 0x33: INSPRT_IDYW("rla"); break;
        case 0x34: INSPRT_ZPX("dop"); break;
        case 0x35: INSPRT_ZPX("AND"); break;
        case 0x36: INSPRT_ZPX("ROL"); break;
        case 0x37: INSPRT_ZPX("rla"); break;
        case 0x38: INSPRT_IMP("SEC"); break;
        case 0x39: INSPRT_ABY("AND"); break;
        case 0x3A: INSPRT_IMP("nop"); break;
        case 0x3B: INSPRT_ABYW("rla"); break;
        case 0x3C: INSPRT_ABX("top"); break;
        case 0x3D: INSPRT_ABX("AND"); break;
        case 0x3E: INSPRT_ABXW("ROL"); break;
        case 0x3F: INSPRT_ABXW("rla"); break;
        case 0x40: INSPRT_IMP("RTI"); break;
        case 0x41: INSPRT_IDX("EOR"); break;
        case 0x42: INSPRT_IMP("kil"); break;
        case 0x43: INSPRT_IDX("sre"); break;
        case 0x44: INSPRT_ZPG("dop"); break;
        case 0x45: INSPRT_ZPG("EOR"); break;
        case 0x46: INSPRT_ZPG("LSR"); break;
        case 0x47: INSPRT_ZPG("sre"); break;
        case 0x48: INSPRT_IMP("PHA"); break;
        case 0x49: INSPRT_IMM("EOR"); break;
        case 0x4A: INSPRT_ACC("LSR"); break;
        case 0x4B: INSPRT_IMM("asr"); break;
        case 0x4C: INSPRT_ABS("JMP"); break;
        case 0x4D: INSPRT_ABS("EOR"); break;
        case 0x4E: INSPRT_ABS("LSR"); break;
        case 0x4F: INSPRT_ABS("sre"); break;
        case 0x50: INSPRT_BRA("BVC"); break;
        case 0x51: INSPRT_IDY("EOR"); break;
        case 0x52: INSPRT_IMP("kil"); break;
        case 0x53: INSPRT_IDYW("sre"); break;
        case 0x54: INSPRT_ZPX("dop"); break;
        case 0x55: INSPRT_ZPX("EOR"); break;
        case 0x56: INSPRT_ZPX("LSR"); break;
        case 0x57: INSPRT_ZPX("sre"); break;
        case 0x58: INSPRT_IMP("CLI"); break;
        case 0x59: INSPRT_ABY("EOR"); break;
        case 0x5A: INSPRT_IMP("nop"); break;
        case 0x5B: INSPRT_ABYW("sre"); break;
        case 0x5C: INSPRT_ABX("top"); break;
        case 0x5D: INSPRT_ABX("EOR"); break;
        case 0x5E: INSPRT_ABXW("LSR"); break;
        case 0x5F: INSPRT_ABXW("sre"); break;
        case 0x60: INSPRT_IMP("RTS"); break;
        case 0x61: INSPRT_IDX("ADC"); break;
        case 0x62: INSPRT_IMP("kil"); break;
        case 0x63: INSPRT_IDX("rra"); break;
        case 0x64: INSPRT_ZPG("dop"); break;
        case 0x65: INSPRT_ZPG("ADC"); break;
        case 0x66: INSPRT_ZPG("ROR"); break;
        case 0x67: INSPRT_ZPG("rra"); break;
        case 0x68: INSPRT_IMP("PLA"); break;
        case 0x69: INSPRT_IMM("ADC"); break;
        case 0x6A: INSPRT_ACC("ROR"); break;
        case 0x6B: INSPRT_IMM("arr"); break;
        case 0x6C: INSPRT_IND("JMP"); break;
        case 0x6D: INSPRT_ABS("ADC"); break;
        case 0x6E: INSPRT_ABS("ROR"); break;
        case 0x6F: INSPRT_ABS("rra"); break;
        case 0x70: INSPRT_BRA("BVS"); break;
        case 0x71: INSPRT_IDY("ADC"); break;
        case 0x72: INSPRT_IMP("kil"); break;
        case 0x73: INSPRT_IDYW("rra"); break;
        case 0x74: INSPRT_ZPX("dop"); break;
        case 0x75: INSPRT_ZPX("ADC"); break;
        case 0x76: INSPRT_ZPX("ROR"); break;
        case 0x77: INSPRT_ZPX("rra"); break;
        case 0x78: INSPRT_IMP("SEI"); break;
        case 0x79: INSPRT_ABY("ADC"); break;
        case 0x7A: INSPRT_IMP("nop"); break;
        case 0x7B: INSPRT_ABYW("rra"); break;
        case 0x7C: INSPRT_ABX("top"); break;
        case 0x7D: INSPRT_ABX("ADC"); break;
        case 0x7E: INSPRT_ABXW("ROR"); break;
        case 0x7F: INSPRT_ABXW("rra"); break;
        case 0x80: INSPRT_IMM("dop"); break;
        case 0x81: INSPRT_IDX("STA"); break;
        case 0x82: INSPRT_IMM("dop"); break;
        case 0x83: INSPRT_IDX("aax"); break;
        case 0x84: INSPRT_ZPG("STY"); break;
        case 0x85: INSPRT_ZPG("STA"); break;
        case 0x86: INSPRT_ZPG("STX"); break;
        case 0x87: INSPRT_ZPG("aax"); break;
        case 0x88: INSPRT_IMP("DEY"); break;
        case 0x89: INSPRT_IMM("dop"); break;
        case 0x8A: INSPRT_IMP("TXA"); break;
        case 0x8B: INSPRT_IMM("xaa"); break;
        case 0x8C: INSPRT_ABS("STY"); break;
        case 0x8D: INSPRT_ABS("STA"); break;
        case 0x8E: INSPRT_ABS("STX"); break;
        case 0x8F: INSPRT_ABS("aax"); break;
        case 0x90: INSPRT_BRA("BCC"); break;
        case 0x91: INSPRT_IDYW("STA"); break;
        case 0x92: INSPRT_IMP("kil"); break;
        case 0x93: INSPRT_IDYW("axa"); break;
        case 0x94: INSPRT_ZPX("STY"); break;
        case 0x95: INSPRT_ZPX("STA"); break;
        case 0x96: INSPRT_ZPY("STX"); break;
        case 0x97: INSPRT_ZPX("aax"); break;
        case 0x98: INSPRT_IMP("TYA"); break;
        case 0x99: INSPRT_ABYW("STA"); break;
        case 0x9A: INSPRT_IMP("TXS"); break;
        case 0x9B: INSPRT_ABYW("xas"); break;
        case 0x9C: INSPRT_ABXW("sya"); break;
        case 0x9D: INSPRT_ABXW("STA"); break;
        case 0x9E: INSPRT_ABYW("sxa"); break;
        case 0x9F: INSPRT_ABYW("axa"); break;
        case 0xA0: INSPRT_IMM("LDY"); break;
        case 0xA1: INSPRT_IDX("LDA"); break;
        case 0xA2: INSPRT_IMM("LDX"); break;
        case 0xA3: INSPRT_IDX("lax"); break;
        case 0xA4: INSPRT_ZPG("LDY"); break;
        case 0xA5: INSPRT_ZPG("LDA"); break;
        case 0xA6: INSPRT_ZPG("LDX"); break;
        case 0xA7: INSPRT_ZPG("lax"); break;
        case 0xA8: INSPRT_IMP("TAY"); break;
        case 0xA9: INSPRT_IMM("LDA"); break;
        case 0xAA: INSPRT_IMP("TAX"); break;
        case 0xAB: INSPRT_IMP("atx"); break;
        case 0xAC: INSPRT_ABS("LDY"); break;
        case 0xAD: INSPRT_ABS("LDA"); break;
        case 0xAE: INSPRT_ABS("LDX"); break;
        case 0xAF: INSPRT_ABS("lax"); break;
        case 0xB0: INSPRT_BRA("BCS"); break;
        case 0xB1: INSPRT_IDY("LDA"); break;
        case 0xB2: INSPRT_IMP("kil"); break;
        case 0xB3: INSPRT_IDY("lax"); break;
        case 0xB4: INSPRT_ZPX("LDY"); break;
        case 0xB5: INSPRT_ZPX("LDA"); break;
        case 0xB6: INSPRT_ZPY("LDX"); break;
        case 0xB7: INSPRT_ZPX("lax"); break;
        case 0xB8: INSPRT_IMP("CLV"); break;
        case 0xB9: INSPRT_ABY("LDA"); break;
        case 0xBA: INSPRT_IMP("TSX"); break;
        case 0xBB: INSPRT_ABY("lar"); break;
        case 0xBC: INSPRT_ABX("LDY"); break;
        case 0xBD: INSPRT_ABX("LDA"); break;
        case 0xBE: INSPRT_ABY("LDX"); break;
        case 0xBF: INSPRT_ABY("lax"); break;
        case 0xC0: INSPRT_IMM("CPY"); break;
        case 0xC1: INSPRT_IDX("CMP"); break;
        case 0xC2: INSPRT_IMM("dop"); break;
        case 0xC3: INSPRT_IDX("dcp"); break;
        case 0xC4: INSPRT_ZPG("CPY"); break;
        case 0xC5: INSPRT_ZPG("CMP"); break;
        case 0xC6: INSPRT_ZPG("DEC"); break;
        case 0xC7: INSPRT_ZPG("dcp"); break;
        case 0xC8: INSPRT_IMP("INY"); break;
        case 0xC9: INSPRT_IMM("CMP"); break;
        case 0xCA: INSPRT_IMP("DEX"); break;
        case 0xCB: INSPRT_IMM("axs"); break;
        case 0xCC: INSPRT_ABS("CPY"); break;
        case 0xCD: INSPRT_ABS("CMP"); break;
        case 0xCE: INSPRT_ABS("DEC"); break;
        case 0xCF: INSPRT_ABS("dcp"); break;
        case 0xD0: INSPRT_BRA("BNE"); break;
        case 0xD1: INSPRT_IDY("CMP"); break;
        case 0xD2: INSPRT_IMP("kil"); break;
        case 0xD3: INSPRT_IDYW("dcp"); break;
        case 0xD4: INSPRT_ZPX("dop"); break;
        case 0xD5: INSPRT_ZPX("CMP"); break;
        case 0xD6: INSPRT_ZPX("DEC"); break;
        case 0xD7: INSPRT_ZPX("dcp"); break;
        case 0xD8: INSPRT_IMP("CLD"); break;
        case 0xD9: INSPRT_ABY("CMP"); break;
        case 0xDA: INSPRT_IMP("nop"); break;
        case 0xDB: INSPRT_ABYW("dcp"); break;
        case 0xDC: INSPRT_ABX("top"); break;
        case 0xDD: INSPRT_ABX("CMP"); break;
        case 0xDE: INSPRT_ABXW("DEC"); break;
        case 0xDF: INSPRT_ABXW("dcp"); break;
        case 0xE0: INSPRT_IMM("CPX"); break;
        case 0xE1: INSPRT_IDX("SBC"); break;
        case 0xE2: INSPRT_IMM("dop"); break;
        case 0xE3: INSPRT_IDX("isc"); break;
        case 0xE4: INSPRT_ZPG("CPX"); break;
        case 0xE5: INSPRT_ZPG("SBC"); break;
        case 0xE6: INSPRT_ZPG("INC"); break;
        case 0xE7: INSPRT_ZPG("isc"); break;
        case 0xE8: INSPRT_IMP("INX"); break;
        case 0xE9: INSPRT_IMM("SBC"); break;
        case 0xEA: INSPRT_IMP("NOP"); break;
        case 0xEB: INSPRT_IMM("sbc"); break;
        case 0xEC: INSPRT_ABS("CPX"); break;
        case 0xED: INSPRT_ABS("SBC"); break;
        case 0xEE: INSPRT_ABS("INC"); break;
        case 0xEF: INSPRT_ABS("isc"); break;
        case 0xF0: INSPRT_BRA("BEQ"); break;
        case 0xF1: INSPRT_IDY("SBC"); break;
        case 0xF2: INSPRT_IMP("kil"); break;
        case 0xF3: INSPRT_IDYW("isc"); break;
        case 0xF4: INSPRT_ZPX("dop"); break;
        case 0xF5: INSPRT_ZPX("SBC"); break;
        case 0xF6: INSPRT_ZPX("INC"); break;
        case 0xF7: INSPRT_ZPX("isc"); break;
        case 0xF8: INSPRT_IMP("SED"); break;
        case 0xF9: INSPRT_ABY("SBC"); break;
        case 0xFA: INSPRT_IMP("nop"); break;
        case 0xFB: INSPRT_ABYW("isc"); break;
        case 0xFC: INSPRT_ABX("top"); break;
        case 0xFD: INSPRT_ABX("SBC"); break;
        case 0xFE: INSPRT_ABXW("INC"); break;
        case 0xFF: INSPRT_ABXW("isc"); break;
    }
}

void sim65_print_reg(const sim65 s, FILE *f)
{
    char buffer[256];
    char *buf = buffer;
    buf       = hex8(buf, s->cycles);
    PSTR(": A=");
    PHX2(s->r.a);
    PSTR(" X=");
    PHX2(s->r.x);
    PSTR(" Y=");
    PHX2(s->r.y);
    PSTR(" P=");
    PHX2(s->r.p);
    PSTR(" S=");
    PHX2(s->r.s);
    PSTR(" PC=");
    char abuf[16];
    sim65_format_addr(s, abuf, s->r.pc);
    buf    = strcpy(buf, abuf) + strlen(abuf);
    *buf++ = ' ';
    print_curr_ins(s, s->r.pc, map_addr(s, s->r.pc), buf, 1, 0);
    fputs(buffer, f);
    putc('\n', f);
}

char *sim65_disassemble(const sim65 s, char *buf, uint16_t addr)
{
    print_curr_ins(s, addr, map_addr(s, addr), buf, 0, 0);
    return buf;
}

char *sim65_disassemble_phys(const sim65 s, char *buf, unsigned paddr)
{
    uint16_t laddr;
    if (sim65_phys_to_logical(s, paddr, &laddr))
        laddr = paddr & 0xFFFF;
    print_curr_ins(s, laddr, paddr, buf, 0, 1);
    return buf;
}

int sim65_ins_is_branch(const sim65 s, uint16_t addr)
{
    unsigned ins = s->mem[map_addr(s, addr)];
    switch (ins)
    {
        case 0x10:
        case 0x30:
        case 0x50:
        case 0x70:
        case 0x90:
        case 0xB0:
        case 0xD0:
        case 0xF0:
            return 1;
        default:
            return 0;
    }
}

int sim65_ins_is_branch_phys(const sim65 s, unsigned paddr)
{
    if (paddr >= MAXRAM)
        return 0;
    unsigned ins = s->mem[paddr];
    switch (ins)
    {
        case 0x10:
        case 0x30:
        case 0x50:
        case 0x70:
        case 0x90:
        case 0xB0:
        case 0xD0:
        case 0xF0:
            return 1;
        default:
            return 0;
    }
}

int sim65_dprintf(sim65 s, const char *format, ...)
{
    char buf[1024];
    int size;
    va_list ap;

    if (s->debug >= sim65_debug_messages)
    {
        // Print original message to a string
        va_start(ap, format);
        vsnprintf(buf, 1024, format, ap);
        va_end(ap);
        // Print to stderr always
        if (s->debug < sim65_debug_trace || s->trace_file != stderr)
            size = fprintf(stderr, "sim65: %s\n", buf);
        // And print to trace file, if trace is active
        if (s->debug >= sim65_debug_trace)
            size = fprintf(s->trace_file, "%08" PRIX64 ": %s\n", s->cycles, buf);
    }
    else
        size = 0;
    return size;
}

int sim65_eprintf(sim65 s, const char *format, ...)
{
    char buf[1024];
    int size;
    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, 1024, format, ap);
    va_end(ap);
    if (s->debug < sim65_debug_trace || s->trace_file != stderr)
        size = fprintf(stderr, "sim65: ERROR, %s\n", buf);
    if (s->debug >= sim65_debug_trace)
        size = fprintf(s->trace_file, "%08" PRIX64 ": ERROR, %s\n", s->cycles, buf);
    return size;
}

uint16_t sim65_error_addr(sim65 s)
{
    return s->err_addr;
}

unsigned sim65_error_phys_addr(sim65 s)
{
    return map_addr(s, s->err_addr);
}

const char *sim65_error_str(sim65 s, enum sim65_error e)
{
    const char *err[1 - sim65_err_user] = {
        "no error",
        "instruction read from undefined memory",
        "instruction read from uninitialized memory",
        "read from undefined memory",
        "read from uninitialized memory",
        "write to undefined memory",
        "write to read-only memory",
        "BRK instruction executed",
        "invalid instruction executed",
        "return from emulator",
        "cycle limit reached",
        "user defined error"
    };

    if (e > sim65_err_none)
        e = sim65_err_none;
    else if (e < sim65_err_user)
        e = sim65_err_user;
    return err[-e];
}

void sim65_lbl_add(sim65 s, uint16_t addr, const char *lbl)
{
    // Ignore empty labels
    if (!lbl || !*lbl)
        return;
    // Allocate labels if not already done
    if (!s->labels)
        s->labels = (char *)calloc(0x10000, 32);
    char *l = get_label(s, addr);
    strncpy(l, lbl, 31);
    l[31] = 0;
}

int sim65_lbl_load(sim65 s, const char *lblname)
{
    int line = 0;
    FILE *f  = fopen(lblname, "r");
    if (!f)
        return -1;
    while (1)
    {
        char name[32], str[256];
        unsigned addr = 0, page = 0;
        int e = fscanf(f, "%255[^\n\r]\n", str);
        if (e == EOF)
            break;
        line++;
        // Try parsing a CC65 line:
        if (2 != sscanf(str, "al %6x .%31s", &addr, name))
        {
            // No, try parsing MADS line:
            if (3 != sscanf(str, "%02x %04x %31s", &page, &addr, name))
            {
                // Ignore line
                sim65_eprintf(s, "%s[%d]: invalid line on label file", lblname, line);
                continue;
            }
        }
        if (addr <= 0xFFFF && page == 0)
            sim65_lbl_add(s, addr, name);
    }
    fclose(f);
    return 0;
}

uint64_t sim65_get_cycles(const sim65 s)
{
    return s->cycles;
}

struct sim65_profile sim65_get_profile_info(const sim65 s)
{
    struct sim65_profile r = { .max = MAXRAM };
    r.cycle_count          = s->prof.cycles;
    r.branch_taken         = s->prof.branch;
    r.extra_cycles         = s->prof.extra;
    r.flag_change          = s->prof.mflag;
    r.total.branch_skip    = s->prof.branch_skip;
    r.total.branch_taken   = s->prof.branch_taken;
    r.total.branch_extra   = s->prof.branch_extra;
    r.total.instructions   = s->prof.instructions;
    r.total.cycles         = s->cycles;
    r.total.extra_abs_x    = s->prof.abs_x_extra;
    r.total.extra_abs_y    = s->prof.abs_y_extra;
    r.total.extra_ind_y    = s->prof.ind_y_extra;
    return r;
}

int sim65_save_profile_data(const sim65 s, const char *fname)
{
    FILE *f      = fopen(fname, "wb");
    int e        = 0;
    uint16_t ver = 0x400;
    if (!f)
    {
        sim65_eprintf(s, "can't save profile data", strerror(errno));
        return 1;
    }
    e = fprintf(f, "SIM65:PROF:4\n") < 0;
    e |= fwrite(&ver, sizeof(ver), 1, f) < 1;
    e |= fwrite(&s->prof.cycles[0], sizeof(s->prof.cycles[0]), MAXRAM, f) < MAXRAM;
    e |= fwrite(&s->prof.branch[0], sizeof(s->prof.branch[0]), MAXRAM, f) < MAXRAM;
    e |= fwrite(&s->prof.extra[0], sizeof(s->prof.extra[0]), MAXRAM, f) < MAXRAM;
    e |= fwrite(&s->prof.mflag[0], sizeof(s->prof.mflag[0]), MAXRAM, f) < MAXRAM;
    e |= fwrite(&s->prof.branch_skip, sizeof(s->prof.branch_skip), 1, f) < 1;
    e |= fwrite(&s->prof.branch_taken, sizeof(s->prof.branch_taken), 1, f) < 1;
    e |= fwrite(&s->prof.branch_extra, sizeof(s->prof.branch_extra), 1, f) < 1;
    e |= fwrite(&s->prof.abs_x_extra, sizeof(s->prof.abs_x_extra), 1, f) < 1;
    e |= fwrite(&s->prof.abs_y_extra, sizeof(s->prof.abs_y_extra), 1, f) < 1;
    e |= fwrite(&s->prof.ind_y_extra, sizeof(s->prof.ind_y_extra), 1, f) < 1;
    e |= fwrite(&s->prof.instructions, sizeof(s->prof.instructions), 1, f) < 1;
    e |= fclose(f) != 0;
    if (e)
    {
        sim65_eprintf(s, "can't save profile data", strerror(errno));
        return 1;
    }
    return 0;
}

int sim65_load_profile_data(sim65 s, const char *fname)
{
    int e        = 0;
    uint16_t ver = 0;
    FILE *f      = fopen(fname, "rb");
    if (!f)
    {
        if (errno == ENOENT)
        {
            sim65_dprintf(s, "missing profile data");
            return 0;
        }
        sim65_eprintf(s, "can't load profile data", strerror(errno));
        return 1;
    }
    char buf[32];
    if (!fgets(buf, 16, f) || strcmp(buf, "SIM65:PROF:4\n"))
    {
        fclose(f);
        sim65_eprintf(s, "not a profile data file");
        return 1;
    }
    if (fread(&ver, sizeof(ver), 1, f) < 1 || ver != 0x400)
    {
        fclose(f);
        sim65_eprintf(s, "invalid profile data file version %04x", ver);
        return 1;
    }
    e |= fread(&s->prof.cycles[0], sizeof(s->prof.cycles[0]), MAXRAM, f) < MAXRAM;
    e |= fread(&s->prof.branch[0], sizeof(s->prof.branch[0]), MAXRAM, f) < MAXRAM;
    e |= fread(&s->prof.extra[0], sizeof(s->prof.extra[0]), MAXRAM, f) < MAXRAM;
    e |= fread(&s->prof.mflag[0], sizeof(s->prof.mflag[0]), MAXRAM, f) < MAXRAM;
    e |= fread(&s->prof.branch_skip, sizeof(s->prof.branch_skip), 1, f) < 1;
    e |= fread(&s->prof.branch_taken, sizeof(s->prof.branch_taken), 1, f) < 1;
    e |= fread(&s->prof.branch_extra, sizeof(s->prof.branch_extra), 1, f) < 1;
    e |= fread(&s->prof.abs_x_extra, sizeof(s->prof.abs_x_extra), 1, f) < 1;
    e |= fread(&s->prof.abs_y_extra, sizeof(s->prof.abs_y_extra), 1, f) < 1;
    e |= fread(&s->prof.ind_y_extra, sizeof(s->prof.ind_y_extra), 1, f) < 1;
    e |= fread(&s->prof.instructions, sizeof(s->prof.instructions), 1, f) < 1;
    if (e)
        sim65_eprintf(s, "can't read profile data", strerror(errno));
    fclose(f);
    return e;
}

void sim65_set_profiling(const sim65 s, int set)
{
    s->do_prof = set;
}

const char *sim65_get_label(const sim65 s, uint16_t addr)
{
    return get_label(s, addr);
}

int sim65_get_label_addr(const sim65 s, const char *name, uint16_t *addr)
{
    if (!s->labels || !name || !*name)
        return -1;
    for (unsigned i = 0; i <= 0xFFFF; i++)
        if (s->labels[i * 32] && !strcmp(s->labels + i * 32, name))
        {
            if (addr)
                *addr = i;
            return 0;
        }
    return -1;
}
