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
#include "atari.h"
#include "cart.h"
#include "sim65.h"
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *prog_name;
static FILE *trace_file;

static void print_help(void)
{
    fprintf(stderr, "Usage: %s [options] <filename> [command line]\n"
                    "Options:\n"
                    " -h: Show this help\n"
                    " -d: Print debug messages to standard error\n"
                    " -b: Use binary for standard input and output, the default is to\n"
                    "     translate ATASCII to ASCII and vice-versa\n"
                    " -B <addr>: Dump the full physical memory to\n"
                    "            'atarisim-<addr>.<n>.dump' the first time execution\n"
                    "            reaches the given address.  <addr> can be a logical\n"
                    "            address, a label, a physical address or PP:LLLL\n"
                    "            shorthand.  Numeric addresses use C syntax: physical\n"
                    "            addresses need a '0x' prefix (for example 0x30000),\n"
                    "            a bare number is interpreted as decimal.  Can be used\n"
                    "            multiple times.\n"
                    " -D: Don´t emulate DOS device.\n"
                    " -o <opt>:  Set advanced emulation options.\n"
                    " -R <path>: Set a root path for emulated DOS device.\n"
                    " -I <file>: Loads a disk image for SIO emulation.\n"
                    "            If no executable is given, boots from this image.\n"
                    " -C <file>: Loads a CART cartridge image (types 1, 2, 12, 13, 15).\n"
                    "            If no executable/image is given, boots from the cartridge.\n"
                    " -e <lvl> : Sets the error level to 'none', 'mem' or 'full'\n"
                    " -t <file>: Store simulation trace into file\n"
                    " -l <file>: Loads label file, used in simulation trace. With multiple\n"
                    "            label files loaded, last one takes precedence.\n"
                    " -r <addr>: Loads rom at give address instead of XEX file\n"
                    " -p <file>: Store profile information into file\n"
                    " -P <file>: Read/write binary profile data to file, use to consolidate\n"
                    "            more than one profile run\n"
                    "\n"
                    "Advanced Options, given with '-o':\n"
                    " ntsc      : Emulate NTSC machine times (60Hz) (default)\n"
                    " pal       : Emulate PAL machine times (50Hz)\n"
                    " realtime  : Base time on real elapsed times (default)\n"
                    " cycletime : Base time on number of CPU cycles\n"
                    " fastmath  : Use Altirra fast math pack (default)\n"
                    " atarimath : Use original Atari math pack\n"
                    " editor    : Full E: editor emulation (logical lines, tab stops,\n"
                    "             ESC handling, screen RAM write-through) (default)\n"
                    " noeditor  : Simple E: stream mode; no editing, no screen emulation\n"
                    " xl        : Emulate XL/XE memory map with 16K ROM and banking (default)\n"
                    " 800       : Emulate Atari 800 memory map with 12K ROM at $D000\n"
                    " font      : Populate ROM $E000-$E3FF with Atari character font\n"
                    " cioload   : Load XEX with a 6502 CIO stub via C: instead of directly\n",
            prog_name);
}

static void print_error(const char *text)
{
    if (text)
        fprintf(stderr, "%s: %s\n", prog_name, text);
    fprintf(stderr, "%s: Try '-h' for help.\n", prog_name);
    exit(1);
}

static void exit_error(const char *text)
{
    fprintf(stderr, "%s: %s.\n", prog_name, text);
    exit(1);
}

struct bp_addr
{
    unsigned addr;
    int phys;
};

// Resolve a "-B" argument: logical address/label, 5-digit physical address,
// or PP:LLLL shorthand (physical top digits and logical address).
static struct bp_addr get_breakpoint_addr(const sim65 s, const char *arg)
{
    struct bp_addr bp = { 0, 0 };
    const char *colon = strchr(arg, ':');
    if (colon)
    {
        char *e1, *e2;
        unsigned long pp = strtoul(arg, &e1, 16);
        unsigned long la = strtoul(colon + 1, &e2, 16);
        if (e1 == colon && colon != arg && colon[1] && *e2 == 0 && pp < (SIM65_MAX_RAM >> 12) && la <= 0xFFFF)
        {
            bp.addr = (pp << 12) | (la & 0xFFF);
            bp.phys = 1;
            return bp;
        }
    }
    else
    {
        char *end;
        // Numeric addresses are parsed as C literals; physical addresses
        // need a 0x prefix, otherwise numbers are interpreted as decimal.
        unsigned long addr = strtoul(arg, &end, 0);
        if (*arg && !*end)
        {
            if (addr <= 0xFFFF)
            {
                bp.addr = addr;
                return bp;
            }
            if (addr < SIM65_MAX_RAM)
            {
                bp.addr = addr;
                bp.phys = 1;
                return bp;
            }
        }
        else
        {
            uint16_t laddr;
            if (!sim65_get_label_addr(s, arg, &laddr))
            {
                bp.addr = laddr;
                return bp;
            }
        }
    }
    print_error("invalid address or unknown label for '-B'");
    return bp;
}

static void store_prof(const char *fname, sim65 s)
{
    FILE *f = fopen(fname, "w");
    if (!f)
    {
        perror(fname);
        exit_error("can't open profile.");
    }
    struct sim65_profile pdata = sim65_get_profile_info(s);
    uint64_t max_count         = 1000;
    for (unsigned i = 0; i < pdata.max; i++)
        if (pdata.cycle_count[i] > max_count)
            max_count = pdata.cycle_count[i];
    int digits = 0;
    while (max_count)
    {
        digits++;
        max_count /= 10;
    }
    char buf[256];
    for (unsigned i = 0; i < pdata.max; i++)
        if (pdata.cycle_count[i])
        {
            char abuf[16];
            sim65_format_phys(s, abuf, i);
            fprintf(f, "%*" PRIu64 " %-7s %s", digits, pdata.cycle_count[i], abuf,
                    sim65_disassemble_phys(s, buf, i));
            if (pdata.branch_taken[i])
            {
                // Calculate number of cycles spent on taken branches:
                uint64_t cyc = pdata.branch_taken[i] * 3 + pdata.extra_cycles[i];
                if (pdata.cycle_count[i] == cyc)
                    fprintf(f, " (always taken");
                else
                    fprintf(f, " (%" PRIu64 " times taken", pdata.branch_taken[i]);
                fprintf(f, "%s", pdata.extra_cycles[i] ? ", crosses page)" : ")");
            }
            else if (sim65_ins_is_branch_phys(s, i))
                fprintf(f, " (never taken)");
            else if (pdata.extra_cycles[i])
                fprintf(f, " (%" PRIu64 " times crossed pages)", pdata.extra_cycles[i]);
            if (pdata.cycle_count[i] <= pdata.flag_change[i])
                fprintf(f, " (no useful work)");
            fputc('\n', f);
        }
    // Summary at end
    uint64_t ti = pdata.total.instructions;
    uint64_t tb = pdata.total.branch_skip + pdata.total.branch_taken;
    fprintf(f, "--------- Total Instructions:    %10" PRIu64 "\n"
               "--------- Total Branches:        %10" PRIu64 " (%.1f%% of instructions)\n"
               "--------- Total Branches Taken:  %10" PRIu64 " (%.1f%% of branches)\n"
               "--------- Branches cross-page:   %10" PRIu64 " (%.1f%% of taken branches)\n"
               "--------- Absolute X cross-page: %10" PRIu64 "\n"
               "--------- Absolute Y cross-page: %10" PRIu64 "\n"
               "--------- Indirect Y cross-page: %10" PRIu64 "\n",
            ti, tb, 100.0 * tb / ti,
            pdata.total.branch_taken, 100.0 * pdata.total.branch_taken / tb,
            pdata.total.branch_extra, 100.0 * pdata.total.branch_extra / pdata.total.branch_taken,
            pdata.total.extra_abs_x, pdata.total.extra_abs_y, pdata.total.extra_ind_y);

    fclose(f);
}

static void set_trace_file(const char *fname, sim65 s)
{
    trace_file = fopen(fname, "w");
    if (!trace_file)
    {
        perror(fname);
        exit_error("can't open trace file.");
    }
    sim65_set_trace_file(s, trace_file);
}

// Raw put/get character, used on "untranslated" mode
static int raw_get_char(void)
{
    return getchar();
}

static void raw_put_char(int c)
{
    putchar(c);
}

static sim65 handle_sigint_s;
static void handle_sigint(int sig)
{
    // Set's cycle limit
    sim65_set_cycle_limit(handle_sigint_s, 1);
}

int main(int argc, char **argv)
{
    int opt;
    prog_name            = argv[0];
    unsigned rom         = 0;
    const char *profname = 0, *profdata = 0, *load_img = 0;
    const char *cart_file = 0, *rootpath = 0;
    emu_options opts = { .get_char = 0, .put_char = 0, .flags = 0 };
    sim65 s          = sim65_new();

    if (!s)
        exit_error("internal error");

    // Collect breakpoint arguments, resolved after all label files are loaded.
    // The "-B" option takes an address or a label name.
    const char **bp_args = calloc(argc, sizeof(char *));
    if (!bp_args)
        exit_error("out of memory");
    int nbp = 0;

    while ((opt = getopt(argc, argv, "t:dbhr:l:e:p:P:I:DR:o:B:C:")) != -1)
    {
        switch (opt)
        {
            case 't': // trace
                sim65_set_debug(s, sim65_debug_trace);
                set_trace_file(optarg, s);
                break;
            case 'd': // debug
                sim65_set_debug(s, sim65_debug_messages);
                break;
            case 'D': // no dos
                opts.flags |= atari_opt_no_dos;
                break;
            case 'I': // load image
                load_img = optarg;
                break;
            case 'C': // load cartridge
                cart_file = optarg;
                break;
            case 'b': // binary/raw
                opts.get_char = raw_get_char;
                opts.put_char = raw_put_char;
                break;
            case 'B': // memory dump breakpoint
                bp_args[nbp++] = optarg;
                break;
            case 'o': // advanced options
                if (atari_add_option(&opts, optarg))
                    print_error("invalid advanced options");
                break;
            case 'e': // error level
                if (!strcmp(optarg, "n") || !strcmp(optarg, "none"))
                    sim65_set_error_level(s, sim65_errlvl_none);
                else if (!strcmp(optarg, "f") || !strcmp(optarg, "full"))
                    sim65_set_error_level(s, sim65_errlvl_full);
                else if (!strcmp(optarg, "m") || !strcmp(optarg, "mem"))
                    sim65_set_error_level(s, sim65_errlvl_memory);
                else
                    print_error("invalid error level");
                break;
            case 'h': // help
                print_help();
                return 0;
            case 'r': // rom address
                rom = strtol(optarg, 0, 0);
                break;
            case 'l': // label file
                sim65_lbl_load(s, optarg);
                break;
            case 'p': // profile
                profname = optarg;
                break;
            case 'P': // profile data
                profdata = optarg;
                break;
            case 'R': // root path
                rootpath = optarg;
                break;
            default:
                print_error(0);
        }
    }

    // Add the breakpoints, now that all label files are loaded
    for (int i = 0; i < nbp; i++)
    {
        struct bp_addr bp = get_breakpoint_addr(s, bp_args[i]);
        int e             = bp.phys ? sim65_add_dump_breakpoint_phys(s, bp.addr)
                                    : sim65_add_dump_breakpoint(s, bp.addr);
        if (e)
            exit_error("out of memory");
    }

    const char *fname = 0;
    if (optind + 1 < argc && (opts.flags & atari_opt_no_dos))
        print_error("only one filename allowed");
    else if (optind < argc)
        fname = argv[optind];
    else if (!load_img && !cart_file)
        print_error("missing filename");

    // Load cartridge image before initializing the Atari memory map
    if (cart_file && atari_cart_load(s, cart_file))
        exit_error("error loading cartridge file");

    // Initialize Atari emu
    atari_init(s, &opts);

    if (rootpath)
    {
        if (opts.flags & atari_opt_no_dos)
            print_error("root path is only valid for emulated DOS");
        atari_dos_set_root(s, rootpath);
    }

    // Add command line
    if (fname && optind + 1 < argc)
    {
        atari_dos_add_cmdline(s, fname);
        for (int i = optind + 1; i < argc; i++)
            atari_dos_add_cmdline(s, argv[i]);
    }

    // Load disk image
    if (load_img)
        if (atari_load_image(s, load_img))
            exit_error("can't load disk image");

    // Set profile info
    if (profname || profdata)
        sim65_set_profiling(s, 1);

    if (profdata)
    {
        if (sim65_load_profile_data(s, profdata))
            return 1;
    }

    // Adds a signal handler for CONTROL-C, so we exit from the
    // simulator cleanly
    handle_sigint_s = s;
    if (SIG_ERR == signal(SIGINT, handle_sigint))
        sim65_dprintf(s, "Error setting signal handler.");

    // Read and execute file
    enum sim65_error e;
    if (rom)
    {
        e = atari_rom_load(s, rom, fname);
        if (e == sim65_err_user)
            exit_error("error reading ROM file");
    }
    else if (fname)
    {
        // Load file without checking
        e = atari_xex_load(s, fname, 0);
        if (e == sim65_err_user)
            exit_error("error reading binary file");
    }
    else if (load_img)
    {
        e = atari_boot_image(s);
        if (e == sim65_err_user)
            exit_error("error booting from disk image");
    }
    else if (cart_file)
    {
        e = atari_cart_boot(s);
        if (e == sim65_err_user)
            exit_error("error booting from cartridge");
    }
    else
        e = sim65_err_user;
    // start
    if (e == sim65_err_cycle_limit)
    {
        char abuf[16];
        sim65_eprintf(s, "stopped at address %s.",
                      sim65_format_addr(s, abuf, sim65_error_addr(s)));
    }
    else if (e)
    {
        // Prints error message
        char abuf[16];
        sim65_eprintf(s, "%s at address %s.", sim65_error_str(s, e),
                      sim65_format_addr(s, abuf, sim65_error_addr(s)));
    }
    sim65_dprintf(s, "Total cycles: %ld", sim65_get_cycles(s));

    if (profdata)
        sim65_save_profile_data(s, profdata);
    if (profname)
        store_prof(profname, s);
    sim65_free(s);
    if (trace_file)
        fclose(trace_file);
    return 0;
}
