/*
 * Interface to the PIC32 Starter Kit Debugger (SKDE) built into the
 * Microchip PIC32 Ethernet Starter Kit (DM320004).
 *
 * The on-board PIC32MX440F512H enumerates as USB bulk 04d8:00e0 and exposes
 * the target M4K EJTAG TAP through two simple commands on EP1:
 *   0x28 <len=5> <ir>        5-bit JTAG IR scan
 *   0x29 <len=32> <dr32_le>  32-bit JTAG DR scan
 * plus MCLR control (0x2c/0x2d), reset (0xff) and EJTAG state (0x31).
 *
 * This adapter drives the EJTAG PrAcc loop over those commands, so all
 * GDB/flash logic in target-ejtag.c works unchanged.
 *
 * Protocol reference: docs/SKDE_PROTOCOL.md.
 *
 * Copyright (C) 2026 Jonatan R. Fischer
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   1. Redistributions of source code must retain the above copyright notice,
 *      this list of conditions and the following disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *   3. The name of the author may not be used to endorse or promote products
 *      derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libusb-1.0/libusb.h>

#include "adapter.h"
#include "ejtag.h"
#include "skde_mdi.h"

#define SKDE_VID            0x04d8
#define SKDE_PID_APP        0x00e0
#define EP_CMD_OUT          0x01
#define EP_CMD_IN           0x81
#define EP_DATA_OUT         0x02
#define EP_DATA_IN          0x82

/* SKDE command opcodes */
#define CMD_FW_VERSION      0x00
#define CMD_DMCODE_DOWNLOAD 0x10
#define CMD_IR_SEND         0x28
#define CMD_DR_SEND         0x29
#define CMD_MCLR_ON         0x2c
#define CMD_MCLR_OFF        0x2d
#define CMD_GET_EJTAG_STATE 0x31
#define CMD_BOOT_RESET      0xfe
#define CMD_RESET           0xff

/* EJTAG Control register bits (matching ejtag.h) */
#define SKDE_CTRL_BASE      (CONTROL_ROCC | CONTROL_PROBEN | CONTROL_PROBTRAP)
/* On PIC32MX M4K with PROBTRAP=1 the debug vector is ff200400. */
#define SKDE_PRACC_TEXT     0xff200400

typedef struct {
    adapter_t adapter;
    libusb_context *ctx;
    libusb_device_handle *dev;
    int state;                  /* last EJTAG state */
    int error;                  /* set on USB or protocol error */
    int stopped_once;           /* first stop happens during target_open */
} skde_adapter_t;

static int skde_xfer(skde_adapter_t *a, const unsigned char *cmd, int len,
                     unsigned char *reply, int reply_len)
{
    unsigned char buf[64];
    int actual = 0, rc;

    memset(buf, 0, sizeof(buf));
    if (len > 64) {
        a->error = 1;
        return -1;
    }
    memcpy(buf, cmd, len);
    rc = libusb_bulk_transfer(a->dev, EP_CMD_OUT, buf, 64, &actual, 2000);
    if (rc < 0 || actual != 64) {
        a->error = 1;
        return -1;
    }
    if (reply_len > 0) {
        memset(reply, 0, reply_len);
        rc = libusb_bulk_transfer(a->dev, EP_CMD_IN, reply, reply_len, &actual, 2000);
        if (rc < 0 || actual < reply_len) {
            a->error = 1;
            return -1;
        }
        if (reply[0] != cmd[0]) {
            fprintf(stderr, "skde: unexpected EP1 reply %02x (expected %02x)\n",
                    reply[0], cmd[0]);
            a->error = 1;
            return -1;
        }
    }
    return 0;
}

static int skde_dm_exec(skde_adapter_t *a, const uint32_t *words,
                        unsigned addr, unsigned arg1, int want_reply,
                        unsigned char *ret);

static int skde_simple(skde_adapter_t *a, unsigned char op, unsigned char len,
                       unsigned char *reply, int reply_len)
{
    unsigned char cmd[2] = { op, len };
    return skde_xfer(a, cmd, 2, reply, reply_len);
}

static unsigned char skde_ir(skde_adapter_t *a, unsigned char ir)
{
    unsigned char cmd[3] = { CMD_IR_SEND, 5, ir };
    unsigned char reply[3];
    if (skde_xfer(a, cmd, 3, reply, sizeof(reply)) < 0) {
        fprintf(stderr, "skde: IR %02x failed\n", ir);
        return 0;
    }
    return reply[2];
}

static unsigned skde_dr32(skde_adapter_t *a, unsigned value)
{
    unsigned char cmd[6] = {
        CMD_DR_SEND, 32,
        value & 0xff, (value >> 8) & 0xff,
        (value >> 16) & 0xff, (value >> 24) & 0xff,
    };
    unsigned char reply[6];
    if (skde_xfer(a, cmd, 6, reply, sizeof(reply)) < 0) {
        fprintf(stderr, "skde: DR %08x failed\n", value);
        return 0;
    }
    return reply[2] | (reply[3] << 8) | (reply[4] << 16) | (reply[5] << 24);
}

static int skde_get_state(skde_adapter_t *a)
{
    unsigned char reply[3];
    if (skde_simple(a, CMD_GET_EJTAG_STATE, 0, reply, sizeof(reply)) < 0)
        return -1;
    return a->state = reply[2];
}

static void skde_mclr(skde_adapter_t *a, int active)
{
    unsigned char reply[3];
    skde_simple(a, active ? CMD_MCLR_ON : CMD_MCLR_OFF, 2, reply, sizeof(reply));
}

static void skde_reset_pulse(skde_adapter_t *a)
{
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_simple(a, CMD_RESET, 0, 0, 0);
}

static int skde_wait_debug_entry(skde_adapter_t *a, int msec)
{
    int waited = 0, state;
    for (;;) {
        state = skde_get_state(a);
        if (state < 0)
            return 0;
        if (state == 3)
            return 1;
        if (waited >= msec)
            return 0;
        usleep(20000);
        waited += 20;
    }
}

static void skde_reset_cpu(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;

    a->error = 0;
    skde_mclr(a, 1);
    usleep(100000);
    skde_ir(a, TAP_SW_ETAP);
    skde_reset_pulse(a);
    skde_ir(a, ETAP_EJTAGBOOT);
    skde_ir(a, ETAP_CONTROL);
    skde_mclr(a, 0);
    usleep(50000);
    if (a->error)
        fprintf(stderr, "skde: reset failed due to a USB/protocol error\n");
    else if (! skde_wait_debug_entry(a, 3000))
        fprintf(stderr, "skde: timeout waiting for debug entry\n");
}

static void skde_use_4wire(skde_adapter_t *a)
{
    skde_simple(a, 0x20, 1, 0, 0);         /* mode_select(1) = 4-wire */
    skde_mclr(a, 1);
    skde_simple(a, 0x2b, 0, 0, 0);         /* mclr_drive */
    skde_simple(a, 0x25, 0, 0, 0);         /* jtag_drive */
    skde_simple(a, 0x21, 0, 0, 0);         /* twowire_float */
}

static unsigned skde_get_idcode(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned idcode;

    a->error = 0;
    skde_use_4wire(a);
    skde_ir(a, TAP_SW_ETAP);
    skde_reset_pulse(a);
    skde_ir(a, 32);                        /* ir_check_fpga: 32-bit IR scan */
    skde_ir(a, TAP_SW_MTAP);
    skde_ir(a, MTAP_IDCODE);
    idcode = skde_dr32(a, 0);
    if (a->error)
        fprintf(stderr, "skde: IDCODE read failed\n");
    skde_mclr(a, 0);                       /* leave target running */
    return idcode;
}

static unsigned skde_get_impcode(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    skde_ir(a, TAP_SW_ETAP);
    skde_ir(a, ETAP_IMPCODE);
    return skde_dr32(a, 0);
}

static int skde_cpu_stopped(adapter_t *adapter)
{
    return skde_get_state((skde_adapter_t *) adapter) == 3;
}

static void skde_stop_cpu(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    int state;

    a->error = 0;
    state = skde_get_state(a);
    if (state < 0) {
        fprintf(stderr, "skde: cannot query target state (USB error)\n");
        return;
    }
    if (state == 3) {
        a->stopped_once = 1;
        return;
    }
    if (! a->stopped_once) {
        /* Initial connection (target_open): no debugging state to preserve.
         * Go straight to the firmware's reset-to-debug-entry sequence;
         * an exec_stop + state-poll attempt before it can desynchronize
         * the SKDE EP1 reply queue and prevent debug entry. */
        skde_reset_cpu(adapter);
        a->stopped_once = 1;
        return;
    }
    /* During a GDB session try exec_stop first; the SKDE EP1 reply queue
     * desynchronizes after Exec_run, so reset is the fallback that reliably
     * re-enters debug mode and avoids leaving GDB waiting forever. */
    skde_simple(a, 0x32, 0, 0, 0);          /* exec_stop */
    if (! a->error && skde_wait_debug_entry(a, 1000))
        return;
    fprintf(stderr, "skde: stopping target via reset (exec_stop did not enter debug mode)\n");
    skde_reset_cpu(adapter);
}

/*
 * Drive the MIPS M4K PrAcc loop through the SKDE TAP commands.
 * Codelets and parameter locations follow ejtagproxy's target-ejtag.c.
 */
static int skde_exec(adapter_t *adapter, int stay_in_debug_mode,
                     int code_len, const unsigned *code,
                     int num_param_in, unsigned *param_in,
                     int num_param_out, unsigned *param_out)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned local_in[1024], local_out[1024], stack[64];
    int stack_offset = 0, access_count = 0, polls = 0, step;
    unsigned ctl, address, data, code_base = 0;

    if (num_param_in < 0 || num_param_in > 1024 ||
        num_param_out < 0 || num_param_out > 1024)
        return 0;
    memset(local_in, 0, sizeof(local_in));
    memcpy(local_in, param_in, num_param_in * sizeof(unsigned));
    memset(local_out, 0, sizeof(local_out));

    if (a->error)
        return 0;
    skde_ir(a, TAP_SW_ETAP);
    for (step = 0; step < 2000; step++) {
        skde_ir(a, ETAP_CONTROL);
        ctl = skde_dr32(a, SKDE_CTRL_BASE | CONTROL_PRACC);
        if (a->error)
            return 0;
        if (ctl & CONTROL_PRACC) {
            skde_ir(a, ETAP_ADDRESS);
            address = skde_dr32(a, 0);

            if (ctl & CONTROL_PRNW) {
                skde_ir(a, ETAP_DATA);
                data = skde_dr32(a, 0);
                if (address >= PRACC_PARAM_IN &&
                    address < PRACC_PARAM_IN + 0x1000) {
                    local_in[(address - PRACC_PARAM_IN) / 4] = data;
                } else if (address >= PRACC_PARAM_OUT &&
                           address < PRACC_PARAM_OUT + 0x1000) {
                    local_out[(address - PRACC_PARAM_OUT) / 4] = data;
                } else if (address == PRACC_STACK && stack_offset < 64) {
                    stack[stack_offset++] = data;
                } else {
                    fprintf(stderr, "skde: unexpected PrAcc write at %08x\n", address);
                    return 0;
                }
            } else {
                if (address == PRACC_TEXT || address == SKDE_PRACC_TEXT) {
                    if (!code_base)
                        code_base = address;
                    if (access_count > 0) {
                        memcpy(param_out, local_out, num_param_out * sizeof(unsigned));
                        return stack_offset == 0;
                    }
                }
                if (address >= PRACC_PARAM_IN &&
                    address < PRACC_PARAM_IN + 0x1000) {
                    data = local_in[(address - PRACC_PARAM_IN) / 4];
                } else if (address >= PRACC_PARAM_OUT &&
                           address < PRACC_PARAM_OUT + 0x1000) {
                    data = local_out[(address - PRACC_PARAM_OUT) / 4];
                } else if (address == PRACC_STACK) {
                    data = stack_offset > 0 ? stack[--stack_offset] : 0;
                } else if ((code_base || address == PRACC_TEXT ||
                            address == SKDE_PRACC_TEXT) &&
                           address >= (code_base ? code_base : address) &&
                           address < (code_base ? code_base : address) + code_len * 4) {
                    if (!code_base)
                        code_base = address;
                    data = code[(address - code_base) / 4];
                } else {
                    fprintf(stderr, "skde: unexpected PrAcc read at %08x\n", address);
                    return 0;
                }
                skde_ir(a, ETAP_DATA);
                skde_dr32(a, data);
            }
            skde_ir(a, ETAP_CONTROL);
            skde_dr32(a, SKDE_CTRL_BASE);   /* clear PRACC: let CPU run */
            access_count++;
            polls = 0;
        } else {
            polls++;
            if (! stay_in_debug_mode && polls > 3) {
                /* Leave debug entry via the SKDE firmware's Exec_run DM
                 * routine (restores registers and executes DERET), as
                 * skde_close()/skde_resume.c do. Feeding only MIPS_DRET
                 * into the PrAcc loop leaves SKDE in debug-entry state 3
                 * and makes target_is_stopped() report a bogus SIGTRAP at
                 * PC=0 right after GDB 'continue'. */
                unsigned char ret[64];
                uint32_t entry_exit_store[16], exec_run[64];
                int ok = 0;

                if (skde_dm_exec(a, DebugEntry, 0, 0, 1, ret) == 0) {
                    memcpy(entry_exit_store, ret, 64);
                    memcpy(exec_run, Exec_run, sizeof(exec_run));
                    memcpy(exec_run + 12, entry_exit_store + 6, 10 * 4);
                    ok = skde_dm_exec(a, exec_run, 0, 0, 0, 0) == 0;
                }
                return ok && ! a->error;
            }
        }
    }
    fprintf(stderr, "skde: exec step limit reached\n");
    memcpy(param_out, local_out, num_param_out * sizeof(unsigned));
    return 0;
}

/* Execute a 64-word M4K debug routine through the SKDE EP2 pipe. */
static int skde_dm_exec(skde_adapter_t *a, const uint32_t *words,
                        unsigned addr, unsigned arg1, int want_reply,
                        unsigned char *ret)
{
    unsigned char cmd[12] = { 0x10, 0, 0, 0 };
    unsigned char code[256];
    int actual = 0;

    memcpy(cmd + 4, &addr, 4);
    memcpy(cmd + 8, &arg1, 4);
    if (skde_xfer(a, cmd, 12, 0, 0) < 0)
        return -1;
    memcpy(code, words, sizeof(code));
    if (libusb_bulk_transfer(a->dev, EP_DATA_OUT, code, sizeof(code),
                             &actual, 5000) < 0 || actual != sizeof(code)) {
        a->error = 1;
        return -1;
    }
    if (want_reply) {
        if (libusb_bulk_transfer(a->dev, EP_DATA_IN, ret, 64,
                                 &actual, 5000) < 0 || actual < 64) {
            a->error = 1;
            return -1;
        }
    }
    return 0;
}

static void skde_close(adapter_t *adapter, int power_on)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    uint32_t entry_exit_store[16], exec_run[64];

    /* Resume the target out of EJTAG debug entry (Exec_run performs DERET),
       so the application keeps running after GDB disconnects. */
    if (skde_get_state(a) == 3) {
        if (skde_dm_exec(a, DebugEntry, 0, 0, 1, ret) == 0) {
            memcpy(entry_exit_store, ret, 64);
            memcpy(exec_run, Exec_run, sizeof(exec_run));
            memcpy(exec_run + 12, entry_exit_store + 6, 10 * 4);
            skde_dm_exec(a, exec_run, 0, 0, 0, 0);
        }
    }
    skde_mclr(a, 1);
    usleep(20000);
    skde_ir(a, TAP_SW_ETAP);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_ir(a, 0x0d);                      /* ETAP_NORMALBOOT */
    skde_mclr(a, 0);
    usleep(20000);
    (void) power_on;
    libusb_release_interface(a->dev, 0);
    libusb_close(a->dev);
    libusb_exit(a->ctx);
    free(a);
}

adapter_t *adapter_open_skde(void)
{
    skde_adapter_t *a;
    unsigned char reply[6];

    a = calloc(1, sizeof(*a));
    if (!a)
        return 0;
    if (libusb_init(&a->ctx) < 0) {
        free(a);
        return 0;
    }
    a->dev = libusb_open_device_with_vid_pid(a->ctx, SKDE_VID, SKDE_PID_APP);
    if (!a->dev) {
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    if (libusb_claim_interface(a->dev, 0) < 0) {
        libusb_close(a->dev);
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    if (skde_simple(a, CMD_FW_VERSION, 2, reply, 6) < 0) {
        libusb_release_interface(a->dev, 0);
        libusb_close(a->dev);
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    a->adapter.name = "PIC32 Starter Kit (SKDE)";
    a->adapter.close = skde_close;
    a->adapter.get_idcode = skde_get_idcode;
    a->adapter.get_impcode = skde_get_impcode;
    a->adapter.cpu_stopped = skde_cpu_stopped;
    a->adapter.reset_cpu = skde_reset_cpu;
    a->adapter.stop_cpu = skde_stop_cpu;
    a->adapter.exec = skde_exec;
    printf("adapter: %s Version %u.%u\n", a->adapter.name, reply[3], reply[2]);
    return &a->adapter;
}
