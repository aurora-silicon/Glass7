#!/usr/bin/env python3
"""End-to-end verification harness for Glass7 Audio Subsystem (ICH6 HDA + ALC269 + CoreAudio/Headless + J516c DSP + g7audio.exe).

Produces a verifiable, repeatable artifact at `<out-dir>/audio_e2e.json`
and captured RIFF/WAVE files under `<out-dir>/`.
"""

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CSM_REL = Path("Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm")
AUDIO_DIR = ROOT / "firmware/audio"
CONSOLE_DIR = ROOT / "tools/console"
TOOL_AUDIO_DIR = ROOT / "tools/audio"


def _brew_llvm_bin() -> Path | None:
    brew = shutil.which("brew")
    if not brew:
        return None
    res = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
    if res.returncode == 0 and res.stdout.strip():
        cand = Path(res.stdout.strip()) / "bin"
        if cand.is_dir():
            return cand
    return None


def resolve_llvm_readobj() -> str:
    env_val = os.environ.get("LLVM_READOBJ")
    if env_val:
        found = shutil.which(env_val)
        if found:
            return found
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin:
        cand = Path(env_bin) / "llvm-readobj"
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    found = shutil.which("llvm-readobj")
    if found:
        return found
    llvm_bin = _brew_llvm_bin()
    if llvm_bin is not None:
        cand = llvm_bin / "llvm-readobj"
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise RuntimeError("llvm-readobj not found (set LLVM_READOBJ / LLVM_BIN or install LLVM)")

HDA_HARNESS_C = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AuroraCsmAudioUsb.h"
#include "audio_host.h"

#define GUEST_RAM_SIZE (2u * 1024u * 1024u)
static uint8_t g_ram[GUEST_RAM_SIZE];

typedef struct {
    uint32_t irq_assert_edges;
    uint32_t irq_deassert_edges;
    int      irq_level;
    uint8_t  last_irq_num;
} BUS_CTX;

static CSM_BOOL bus_dma_read(void *ctx, CSM_U64 addr, CSM_U32 size, void *out) {
    (void)ctx;
    if (addr >= GUEST_RAM_SIZE || size > GUEST_RAM_SIZE - addr) {
        return CSM_FALSE;
    }
    memcpy(out, g_ram + addr, size);
    return CSM_TRUE;
}

static CSM_BOOL bus_dma_write(void *ctx, CSM_U64 addr, CSM_U32 size, const void *in) {
    (void)ctx;
    if (addr >= GUEST_RAM_SIZE || size > GUEST_RAM_SIZE - addr) {
        return CSM_FALSE;
    }
    memcpy(g_ram + addr, in, size);
    return CSM_TRUE;
}

static void bus_set_irq(void *ctx, CSM_U8 irq, CSM_BOOL level) {
    BUS_CTX *b = (BUS_CTX *)ctx;
    b->last_irq_num = irq;
    int lvl = level ? 1 : 0;
    if (lvl && !b->irq_level) b->irq_assert_edges++;
    if (!lvl && b->irq_level) b->irq_deassert_edges++;
    b->irq_level = lvl;
}

static void wr32_ram(uint32_t addr, uint32_t v) {
    g_ram[addr + 0] = (uint8_t)(v & 0xFFu);
    g_ram[addr + 1] = (uint8_t)((v >> 8) & 0xFFu);
    g_ram[addr + 2] = (uint8_t)((v >> 16) & 0xFFu);
    g_ram[addr + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64_ram(uint32_t addr, uint64_t v) {
    wr32_ram(addr, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32_ram(addr + 4u, (uint32_t)(v >> 32));
}

static uint32_t rd32_ram(uint32_t addr) {
    return (uint32_t)g_ram[addr + 0] |
           ((uint32_t)g_ram[addr + 1] << 8) |
           ((uint32_t)g_ram[addr + 2] << 16) |
           ((uint32_t)g_ram[addr + 3] << 24);
}

static uint32_t make_verb12(uint32_t cad, uint32_t nid, uint32_t cmd12, uint32_t param8) {
    return ((cad & 0xFu) << 28) | ((nid & 0x7Fu) << 20) | ((cmd12 & 0xFFFu) << 8) | (param8 & 0xFFu);
}

static uint32_t make_verb4(uint32_t cad, uint32_t nid, uint32_t cmd4, uint32_t param16) {
    return ((cad & 0xFu) << 28) | ((nid & 0x7Fu) << 20) | ((cmd4 & 0xFu) << 16) | (param16 & 0xFFFFu);
}

static int corb_send_verb(CSM_HDA_STATE *hda, const CSM_AU_BUS_OPS *bus,
                          uint32_t corb_gpa, uint32_t rirb_gpa,
                          uint32_t verb, uint32_t *resp_out) {
    uint32_t wp = CsmHdaMmioRead(hda, bus, 0x48u, 2u) & 0xFFu;
    uint32_t next_wp = (wp + 1u) & 0xFFu;
    uint32_t old_rirb_wp = CsmHdaMmioRead(hda, bus, 0x58u, 2u) & 0xFFu;
    wr32_ram(corb_gpa + next_wp * 4u, verb);
    CsmHdaMmioWrite(hda, bus, 0x48u, 2u, next_wp);
    uint32_t new_rirb_wp = CsmHdaMmioRead(hda, bus, 0x58u, 2u) & 0xFFu;
    if (new_rirb_wp == old_rirb_wp) return -1;
    uint32_t resp = rd32_ram(rirb_gpa + new_rirb_wp * 8u);
    if (resp_out) *resp_out = resp;
    return 0;
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); return 1; } \
} while (0)

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <wav16_out> <wav24_out>\n", argv[0]);
        return 2;
    }
    const char *wav16_path = argv[1];
    const char *wav24_path = argv[2];

    memset(g_ram, 0, sizeof(g_ram));
    BUS_CTX bctx;
    memset(&bctx, 0, sizeof(bctx));
    CSM_AU_BUS_OPS bus = { &bctx, bus_dma_read, bus_dma_write, bus_set_irq };

    struct g7_audio_host_config acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.mode = G7_AUDIO_MODE_HEADLESS;
    acfg.sample_rate_hz = 48000u;
    acfg.channels = 2u;
    acfg.max_capture_frames = 48000u;
    acfg.gain_q16 = 65536u;
    CHECK(g7_audio_host_init(&acfg) == 0, "g7_audio_host_init headless");

    CSM_AUDIO_HOST_OPS aops = { NULL, g7_audio_host_submit_pcm };

    CSM_HDA_STATE hda;
    CsmHdaInit(&hda, CSM_IRQ_HDA);
    CHECK(hda.Irq == 11u, "CSM_IRQ_HDA == 11");

    /* 1. Verify GCAP / VMIN / VMAJ and CRST reset handshake */
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x00u, 2u) == 0x4401u, "GCAP 4 ISS / 4 OSS / 64OK");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x02u, 1u) == 0x00u, "VMIN == 0");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x03u, 1u) == 0x01u, "VMAJ == 1");

    /* Assert CRST=0 with UNSOL=1 in same 32-bit write -> FM-HDA-02 */
    CsmHdaMmioWrite(&hda, &bus, 0x08u, 4u, 0x00000100u);
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x08u, 4u) == 0x00000000u, "GCTL stays 0 during CRST=0");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x0Eu, 2u) == 0x0000u, "STATESTS 0 in reset");

    /* Release CRST=1 -> Codec 0 discovered on SDI0 */
    CsmHdaMmioWrite(&hda, &bus, 0x08u, 4u, 0x00000001u);
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x08u, 4u) & 1u) == 1u, "GCTL CRST=1");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x0Eu, 2u) == 0x0001u, "STATESTS bit0 codec 0 present");
    /* Clear STATESTS W1C */
    CsmHdaMmioWrite(&hda, &bus, 0x0Eu, 2u, 0xFFFFu);
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x0Eu, 2u) == 0x0000u, "STATESTS W1C cleared");

    /* 2. CORB/RIRB setup with RINTCNT=64 (Windows hdaudbus.sys behavior, FM-HDA-03) */
    const uint32_t corb_gpa = 0x00010000u;
    const uint32_t rirb_gpa = 0x00011000u;
    const uint32_t dpl_gpa  = 0x00012000u;
    const uint32_t bdl_gpa  = 0x00013000u;
    const uint32_t pcm_gpa  = 0x00020000u;

    CsmHdaMmioWrite(&hda, &bus, 0x40u, 4u, corb_gpa);
    CsmHdaMmioWrite(&hda, &bus, 0x44u, 4u, 0u);
    CsmHdaMmioWrite(&hda, &bus, 0x4Eu, 1u, 0x02u);
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x4Eu, 1u) == 0x72u, "CORBSIZE 2/16/256 cap + 256 sel");
    CsmHdaMmioWrite(&hda, &bus, 0x4Au, 2u, 0x8000u);
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x4Au, 2u) & 0x8000u) != 0u, "CORBRPRST reads back 1");
    CsmHdaMmioWrite(&hda, &bus, 0x4Au, 2u, 0x0000u);
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x4Au, 2u) == 0x0000u, "CORBRP cleared to 0");
    CsmHdaMmioWrite(&hda, &bus, 0x48u, 2u, 0x0000u);
    CsmHdaMmioWrite(&hda, &bus, 0x4Cu, 1u, 0x02u); /* CORBRUN */

    CsmHdaMmioWrite(&hda, &bus, 0x50u, 4u, rirb_gpa);
    CsmHdaMmioWrite(&hda, &bus, 0x54u, 4u, 0u);
    CsmHdaMmioWrite(&hda, &bus, 0x5Eu, 1u, 0x02u);
    CsmHdaMmioWrite(&hda, &bus, 0x58u, 2u, 0x8000u); /* RIRBWPRST */
    CsmHdaMmioWrite(&hda, &bus, 0x5Au, 2u, 64u);     /* RINTCNT=64 (Win7 hdaudbus.sys) */
    CsmHdaMmioWrite(&hda, &bus, 0x5Cu, 1u, 0x03u);   /* RIRBDMAEN | RINTCTL */
    CsmHdaMmioWrite(&hda, &bus, 0x20u, 4u, 0xC00000FFu); /* INTCTL: GIS | CIS | all streams */

    /* Enumerate ALC269 widget tree over CORB/RIRB */
    uint32_t resp = 0;
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 0, 0xF00u, 0x00u), &resp) == 0, "verb vendor");
    CHECK(resp == 0x10EC0269u, "ALC269 Vendor/Device ID 0x10EC0269");
    /* Verify RINTCNT=64 still raised RIRB IRQ after CORB drained (FM-HDA-03) */
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x5Du, 1u) & 0x01u) != 0u, "RIRBSTS.RINTFL raised with RINTCNT=64");
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x24u, 4u) & 0xC0000000u) == 0xC0000000u, "INTSTS GIS|CIS set");
    CHECK(bctx.irq_level == 1, "IRQ 11 asserted for RIRB response");
    /* Masking RIRBCTL.RINTCTL clears CIS (FM-HDA-04) */
    CsmHdaMmioWrite(&hda, &bus, 0x5Cu, 1u, 0x02u);
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x24u, 4u) & 0x40000000u) == 0u, "CIS masked when RINTCTL=0");
    CHECK(bctx.irq_level == 0, "IRQ deasserted when RINTCTL=0");
    CsmHdaMmioWrite(&hda, &bus, 0x5Cu, 1u, 0x03u);
    CsmHdaMmioWrite(&hda, &bus, 0x5Du, 1u, 0x05u); /* W1C RIRBSTS */
    CHECK(bctx.irq_level == 0, "IRQ deasserted after RIRBSTS W1C");

    uint32_t root_sub = 0, afg_sub = 0, afg_type = 0, afg_pcm = 0;
    uint32_t dac_caps = 0, pin_caps = 0, pin_wcaps = 0, pin_conn = 0, pin_cfg = 0, pin_sense = 0;
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 0, 0xF00u, 0x04u), &root_sub) == 0 && root_sub == 0x00010001u, "Root subnodes");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 1, 0xF00u, 0x04u), &afg_sub) == 0 && afg_sub == 0x00020002u, "AFG subnodes");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 1, 0xF00u, 0x05u), &afg_type) == 0 && afg_type == 0x00000101u, "AFG type|unsol");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 1, 0xF00u, 0x0Au), &afg_pcm) == 0 && afg_pcm == 0x000E07E0u, "AFG PCM caps");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 2, 0xF00u, 0x09u), &dac_caps) == 0 && dac_caps == 0x0000041Du, "DAC widget caps");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0xF00u, 0x09u), &pin_wcaps) == 0 && pin_wcaps == 0x00400581u, "Pin widget caps");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0xF00u, 0x0Cu), &pin_caps) == 0 && pin_caps == 0x00000014u, "Pin caps OUT|PD");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0xF02u, 0x00u), &pin_conn) == 0 && pin_conn == 0x00000002u, "Pin conn->DAC 2");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0xF1Cu, 0x00u), &pin_cfg) == 0 && pin_cfg == 0x01014010u, "Pin ConfigDefault");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0xF09u, 0x00u), &pin_sense) == 0 && pin_sense == 0x80000000u, "Pin jack sense present");

    /* Immediate Command Interface check (ICW/IRR/ICS) */
    CsmHdaMmioWrite(&hda, &bus, 0x60u, 4u, make_verb12(0, 1, 0xF20u, 0x00u));
    CsmHdaMmioWrite(&hda, &bus, 0x68u, 2u, 0x0003u); /* W1C IRV | set ICB */
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x68u, 2u) & 0x0003u) == 0x0002u, "ICS IRV=1 ICB=0");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x64u, 4u) == 0x1AF41100u, "IRR Subsystem ID");
    /* Non-existent Codec 1 does not assert IRV */
    CsmHdaMmioWrite(&hda, &bus, 0x60u, 4u, make_verb12(1, 0, 0xF00u, 0x00u));
    CsmHdaMmioWrite(&hda, &bus, 0x68u, 2u, 0x0003u);
    CHECK((CsmHdaMmioRead(&hda, &bus, 0x68u, 2u) & 0x0002u) == 0u, "Absent codec 1 leaves IRV=0");

    /* Configure ALC269 DAC Node 2 + Pin Node 3 for playback (Stream Tag 1, 48 kHz 16-bit Stereo, 0 dB) */
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 1, 0x705u, 0x00u), NULL) == 0, "AFG D0");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 2, 0x705u, 0x00u), NULL) == 0, "DAC D0");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0x705u, 0x00u), NULL) == 0, "Pin D0");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 2, 0x706u, 0x10u), NULL) == 0, "DAC stream 1 ch 0");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb4(0, 2, 0x2u, 0x0011u), NULL) == 0, "DAC fmt 48k 16b 2ch");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb4(0, 2, 0x3u, 0xB040u), NULL) == 0, "DAC amp 0dB unmuted");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0x707u, 0x40u), NULL) == 0, "Pin OUT_EN");
    CsmHdaMmioWrite(&hda, &bus, 0x5Du, 1u, 0x05u);
    CHECK(bctx.irq_level == 0, "IRQ clear before stream start");

    /* 3. Stream 4 (Output Stream 0, MMIO 0x100): 440 Hz stereo 48 kHz 16-bit PCM for 500 ms (24,000 frames) */
    const uint32_t frames_16 = 24000u;
    const uint32_t bytes_16  = frames_16 * 4u; /* 96,000 bytes */
    for (uint32_t f = 0; f < frames_16; f++) {
        double t = (double)f / 48000.0;
        int16_t s = (int16_t)llround(16384.0 * sin(2.0 * M_PI * 440.0 * t));
        uint32_t off = pcm_gpa + f * 4u;
        g_ram[off + 0] = (uint8_t)(s & 0xFF);
        g_ram[off + 1] = (uint8_t)((s >> 8) & 0xFF);
        g_ram[off + 2] = (uint8_t)(s & 0xFF);
        g_ram[off + 3] = (uint8_t)((s >> 8) & 0xFF);
    }
    /* 4 BDL entries of 24,000 bytes each, IOC=1 on every entry */
    for (uint32_t e = 0; e < 4u; e++) {
        wr64_ram(bdl_gpa + e * 16u + 0u, (uint64_t)(pcm_gpa + e * 24000u));
        wr32_ram(bdl_gpa + e * 16u + 8u, 24000u);
        wr32_ram(bdl_gpa + e * 16u + 12u, 1u);
    }

    /* Enable DMA Position Buffer (DPLBASE bit 0 = 1) */
    CsmHdaMmioWrite(&hda, &bus, 0x74u, 4u, 0u);
    CsmHdaMmioWrite(&hda, &bus, 0x70u, 4u, dpl_gpa | 1u);

    const uint32_t sd4 = 0x100u; /* Stream index 4 = Output Stream 0 */
    /* Stream reset handshake */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 1u, 0x01u);
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x00u, 1u) & 0x01u) == 1u, "SD4 SRST=1");
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 1u, 0x00u);
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x00u, 1u) & 0x01u) == 0u, "SD4 SRST=0");
    CHECK(rd32_ram(dpl_gpa + 4u * 8u) == 0u, "DPLBASE[4] zeroed by SRST");

    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x08u, 4u, bytes_16);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x0Cu, 2u, 3u);      /* LVI = 3 (4 entries) */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x12u, 2u, 0x0011u); /* 48 kHz, 16-bit, stereo */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x18u, 4u, bdl_gpa);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x1Cu, 4u, 0u);

    /* Test SSYNC (HDA 1.0a offset 0x38 alias): pause stream 4 before RUN */
    CsmHdaMmioWrite(&hda, &bus, 0x38u, 4u, (1u << 4));
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x34u, 4u) == (1u << 4), "SSYNC 0x38/0x34 alias");
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 3u, (1u << 20) | 0x1Eu); /* STRM=1 | DEIE|FEIE|IOCE|RUN */
    CsmHdaTick(&hda, &bus, &aops, 10000000ULL); /* 10 ms while paused by SSYNC */
    CHECK(CsmHdaMmioRead(&hda, &bus, sd4 + 0x04u, 4u) == 0u, "LPIB stays 0 under SSYNC");
    CsmHdaMmioWrite(&hda, &bus, 0x38u, 4u, 0u); /* Release SSYNC */

    uint32_t wal0 = CsmHdaMmioRead(&hda, &bus, 0x30u, 4u);
    uint32_t prev_wal = wal0;
    uint32_t bcis_irqs = 0;
    uint32_t max_lpib_seen = 0;
    uint32_t dpl_matches = 0;

    /* Tick 500 ms using uneven 333,333 ns / 333,334 ns steps (1500 ticks = exactly 500,000,000 ns)
     * to torture-test zero-drift fractional pacing (FM-HDA-09)! */
    for (uint32_t step = 0; step < 1500u; step++) {
        uint64_t dt = (step % 3u == 2u) ? 333334ULL : 333333ULL;
        CsmHdaTick(&hda, &bus, &aops, dt);
        uint32_t wal = CsmHdaMmioRead(&hda, &bus, 0x2030u, 4u); /* Alias WALCLK */
        CHECK(wal > prev_wal, "WALCLK strictly monotonic");
        prev_wal = wal;

        uint32_t lpib = CsmHdaMmioRead(&hda, &bus, 0x2084u + 4u * 0x20u, 4u); /* Alias LPIB */
        uint32_t dpl_lpib = rd32_ram(dpl_gpa + 4u * 8u);
        if (lpib == dpl_lpib) dpl_matches++;
        if (lpib > max_lpib_seen) max_lpib_seen = lpib;

        uint8_t sdsts = (uint8_t)CsmHdaMmioRead(&hda, &bus, sd4 + 0x03u, 1u);
        if (sdsts & 0x04u) {
            CHECK(bctx.irq_level == 1, "IRQ asserted on BCIS");
            CHECK((CsmHdaMmioRead(&hda, &bus, 0x24u, 4u) & (1u << 4)) != 0u, "INTSTS bit 4 set on BCIS");
            bcis_irqs++;
            CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x04u); /* W1C BCIS */
            CHECK(bctx.irq_level == 0, "IRQ cleared after BCIS W1C");
        }
    }

    uint32_t wal_delta = prev_wal - wal0;
    CHECK(wal_delta == 12000000u, "WALCLK exact 24 MHz over 500 ms (12,000,000 ticks, zero drift)");
    CHECK(bcis_irqs == 4u, "Exactly 4 BCIS IOC IRQs fired across 4 BDL buffers");
    CHECK(dpl_matches == 1500u, "DPLBASE matched LPIB on all 1500 ticks");
    CHECK(max_lpib_seen >= 90000u, "LPIB traversed cyclic buffer");
    CHECK(CsmHdaMmioRead(&hda, &bus, sd4 + 0x04u, 4u) == 0u, "LPIB wrapped cleanly to 0 at 500 ms");

    struct g7_audio_host_stats st16;
    g7_audio_host_get_stats(&st16);
    CHECK(st16.frames_captured == 24000u, "Exact 24,000 frames captured (zero drift)");
    CHECK(st16.clipped_samples == 0u, "Zero clipping on 16-bit 440 Hz tone");
    CHECK(st16.peak_abs >= 16300 && st16.peak_abs <= 16400, "Peak amplitude ~16384");
    CHECK(g7_audio_host_write_wav(wav16_path) == 0, "Write 16-bit WAV");

    /* 4. 24-bit in 32-bit MSB-aligned Windows 7 default format (880 Hz, 100 ms = 4,800 frames, FM-HDA-07) */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 1u, 0x00u); /* Stop stream */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 1u, 0x01u); /* SRST */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 1u, 0x00u);
    g7_audio_host_reset_capture();

    const uint32_t frames_24 = 4800u;
    const uint32_t bytes_24  = frames_24 * 8u; /* 38,400 bytes */
    for (uint32_t f = 0; f < frames_24; f++) {
        double t = (double)f / 48000.0;
        int32_t s24 = (int32_t)llround(4194304.0 * sin(2.0 * M_PI * 880.0 * t)); /* 50% of 24-bit FS */
        uint32_t u32 = ((uint32_t)s24) << 8; /* MSB-aligned in 32-bit container */
        wr32_ram(pcm_gpa + f * 8u + 0u, u32);
        wr32_ram(pcm_gpa + f * 8u + 4u, u32);
    }
    wr64_ram(bdl_gpa + 0u, pcm_gpa);
    wr32_ram(bdl_gpa + 8u, bytes_24 / 2u);
    wr32_ram(bdl_gpa + 12u, 1u);
    wr64_ram(bdl_gpa + 16u, pcm_gpa + bytes_24 / 2u);
    wr32_ram(bdl_gpa + 24u, bytes_24 / 2u);
    wr32_ram(bdl_gpa + 28u, 1u);

    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x08u, 4u, bytes_24);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x0Cu, 2u, 1u);      /* LVI = 1 (2 entries) */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x12u, 2u, 0x0031u); /* 48 kHz, 24-bit, stereo */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 3u, (1u << 20) | 0x1Eu);

    uint32_t bcis_24 = 0;
    for (uint32_t ms = 0; ms < 100u; ms++) {
        CsmHdaTick(&hda, &bus, &aops, 1000000ULL);
        if (CsmHdaMmioRead(&hda, &bus, sd4 + 0x03u, 1u) & 0x04u) {
            bcis_24++;
            CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x04u);
        }
    }
    struct g7_audio_host_stats st24;
    g7_audio_host_get_stats(&st24);
    CHECK(st24.frames_captured == 4800u, "Exact 4,800 24-bit frames captured");
    CHECK(bcis_24 == 2u, "2 BCIS IRQs on 24-bit stream");
    CHECK(st24.clipped_samples == 0u, "Zero clipping on 24-bit stream");
    CHECK(st24.peak_abs >= 16300 && st24.peak_abs <= 16400, "24-bit MSB->16-bit scaling exact");
    CHECK(g7_audio_host_write_wav(wav24_path) == 0, "Write 24-bit->16-bit WAV");

    /* 5. DAC -6 dB gain attenuation test (step 58 = 0x3A) */
    g7_audio_host_reset_capture();
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb4(0, 2, 0x3u, 0xB03Au), NULL) == 0, "DAC -6dB");
    CsmHdaMmioWrite(&hda, &bus, 0x5Du, 1u, 0x05u);
    for (uint32_t ms = 0; ms < 50u; ms++) {
        CsmHdaTick(&hda, &bus, &aops, 1000000ULL);
        CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x04u);
    }
    struct g7_audio_host_stats st_att;
    g7_audio_host_get_stats(&st_att);
    CHECK(st_att.frames_captured == 2400u, "-6dB frames captured");
    CHECK(st_att.peak_abs >= 8000 && st_att.peak_abs <= 8400, "-6dB peak ~8211 (+/- 2.5%)");

    /* 6. NEGATIVE CONTROL NC-2: Muted DAC outputs pure digital silence */
    g7_audio_host_reset_capture();
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb4(0, 2, 0x3u, 0xB0C0u), NULL) == 0, "DAC mute");
    CsmHdaMmioWrite(&hda, &bus, 0x5Du, 1u, 0x05u);
    uint64_t frames_before_mute = hda.TotalPcmFramesOut;
    for (uint32_t ms = 0; ms < 50u; ms++) {
        CsmHdaTick(&hda, &bus, &aops, 1000000ULL);
        CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x04u);
    }
    struct g7_audio_host_stats st_mute;
    g7_audio_host_get_stats(&st_mute);
    CHECK(hda.TotalPcmFramesOut == frames_before_mute + 2400u, "DMA still advances while muted");
    CHECK(st_mute.frames_captured == 2400u && st_mute.peak_abs == 0, "Muted DAC outputs exact silence");

    /* Also verify Pin OUT_EN=0 outputs exact silence even with DAC unmuted */
    g7_audio_host_reset_capture();
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb4(0, 2, 0x3u, 0xB040u), NULL) == 0, "DAC unmute");
    CHECK(corb_send_verb(&hda, &bus, corb_gpa, rirb_gpa, make_verb12(0, 3, 0x707u, 0x00u), NULL) == 0, "Pin OUT_EN=0");
    CsmHdaMmioWrite(&hda, &bus, 0x5Du, 1u, 0x05u);
    for (uint32_t ms = 0; ms < 20u; ms++) {
        CsmHdaTick(&hda, &bus, &aops, 1000000ULL);
        CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x04u);
    }
    struct g7_audio_host_stats st_pin_off;
    g7_audio_host_get_stats(&st_pin_off);
    CHECK(st_pin_off.frames_captured == 960u && st_pin_off.peak_abs == 0, "Pin OUT_EN=0 outputs exact silence");

    /* 7. NEGATIVE CONTROL NC-1: CRST=0 clears state AND deasserts currently pending IRQ (FM-HDA-01)! */
    /* Force a pending BCIS IRQ before issuing CRST=0 */
    for (uint32_t ms = 0; ms < 60u && bctx.irq_level == 0; ms++) {
        CsmHdaTick(&hda, &bus, &aops, 1000000ULL);
    }
    CHECK(bctx.irq_level == 1, "IRQ asserted right before CRST=0");
    CsmHdaMmioWrite(&hda, &bus, 0x08u, 4u, 0x00000000u); /* CRST=0 */
    CHECK(bctx.irq_level == 0, "CRST=0 cleanly deasserted pending IRQ (FM-HDA-01)");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x08u, 4u) == 0u, "CRST=0 cleared GCTL");
    CHECK(CsmHdaMmioRead(&hda, &bus, 0x20u, 4u) == 0u, "CRST=0 cleared INTCTL");
    CHECK(CsmHdaMmioRead(&hda, &bus, sd4 + 0x00u, 4u) == 0u, "CRST=0 cleared SD4CTL/STS");
    CHECK(CsmHdaMmioRead(&hda, &bus, sd4 + 0x04u, 4u) == 0u, "CRST=0 cleared SD4LPIB");

    /* 8. NEGATIVE CONTROL NC-3: Invalid BDL (NULL BDL + zero-length entries) rejected with DESE */
    CsmHdaMmioWrite(&hda, &bus, 0x08u, 4u, 0x00000001u); /* Release reset */
    CsmHdaMmioWrite(&hda, &bus, 0x20u, 4u, 0xC00000FFu);
    g7_audio_host_reset_capture();
    /* 8a. NULL BDL address */
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x08u, 4u, 4096u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x0Cu, 2u, 1u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x12u, 2u, 0x0011u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x18u, 4u, 0u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x1Cu, 4u, 0u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 3u, (1u << 20) | 0x1Eu);
    CsmHdaTick(&hda, &bus, &aops, 5000000ULL);
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x03u, 1u) & 0x10u) != 0u, "NULL BDL sets DESE");
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x00u, 1u) & 0x02u) == 0u, "NULL BDL clears RUN");
    CHECK(bctx.irq_level == 1, "NULL BDL raises DEIE IRQ");
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x03u, 1u, 0x1Cu);
    CHECK(bctx.irq_level == 0, "DEIE IRQ cleared via W1C");

    /* 8b. All-zero BufLen BDL entries */
    memset(g_ram + bdl_gpa, 0, 64u);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x18u, 4u, bdl_gpa);
    CsmHdaMmioWrite(&hda, &bus, sd4 + 0x00u, 3u, (1u << 20) | 0x1Eu);
    CsmHdaTick(&hda, &bus, &aops, 5000000ULL);
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x03u, 1u) & 0x10u) != 0u, "Zero-len BDL sets DESE");
    CHECK((CsmHdaMmioRead(&hda, &bus, sd4 + 0x00u, 1u) & 0x02u) == 0u, "Zero-len BDL clears RUN");
    struct g7_audio_host_stats st_bad;
    g7_audio_host_get_stats(&st_bad);
    CHECK(st_bad.frames_captured == 0u, "Invalid BDL emitted 0 frames");

    printf("{\"walclk_delta\":%u,\"bcis_irqs_16bit\":%u,\"bcis_irqs_24bit\":%u,"
           "\"frames_16bit\":%llu,\"frames_24bit\":%llu,\"peak_16bit\":%d,"
           "\"peak_24bit\":%d,\"peak_minus6db\":%d,\"peak_muted\":%d,"
           "\"peak_pin_off\":%d,\"clips_16bit\":%llu,\"clips_24bit\":%llu,"
           "\"dpl_matches\":%u,\"irq_edges_assert\":%u,\"irq_edges_deassert\":%u,"
           "\"nc_crst_deassert_ok\":true,\"nc_mute_silence_ok\":true,"
           "\"nc_invalid_bdl_dese_ok\":true}\n",
           wal_delta, bcis_irqs, bcis_24,
           (unsigned long long)st16.frames_captured,
           (unsigned long long)st24.frames_captured,
           st16.peak_abs, st24.peak_abs, st_att.peak_abs,
           st_mute.peak_abs, st_pin_off.peak_abs,
           (unsigned long long)st16.clipped_samples,
           (unsigned long long)st24.clipped_samples,
           dpl_matches, bctx.irq_assert_edges, bctx.irq_deassert_edges);

    g7_audio_host_shutdown();
    return 0;
}
'''

PCI_IRQ_HARNESS_C = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AuroraCsmMachine.h"

static uint32_t pci_cfg_r32(CSM_MACHINE *m, uint8_t dev, uint8_t fn, uint8_t reg) {
    uint32_t addr = 0x80000000u | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (reg & 0xFCu);
    CsmIoWrite(m, 0x0CF8u, 4u, addr);
    return CsmIoRead(m, 0x0CFCu, 4u);
}

static void pci_cfg_w8(CSM_MACHINE *m, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t val) {
    uint32_t addr = 0x80000000u | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (reg & 0xFCu);
    CsmIoWrite(m, 0x0CF8u, 4u, addr);
    CsmIoWrite(m, (uint16_t)(0x0CFCu + (reg & 3u)), 1u, val);
}

static uint8_t pci_cfg_r8(CSM_MACHINE *m, uint8_t dev, uint8_t fn, uint8_t reg) {
    uint32_t addr = 0x80000000u | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (reg & 0xFCu);
    CsmIoWrite(m, 0x0CF8u, 4u, addr);
    return (uint8_t)CsmIoRead(m, (uint16_t)(0x0CFCu + (reg & 3u)), 1u);
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "PCI_IRQ FAIL: %s (line %d)\n", (msg), __LINE__); return 1; } \
} while (0)

int main(void) {
    CSM_MACHINE *m = (CSM_MACHINE *)calloc(1, sizeof(CSM_MACHINE));
    uint8_t *ram = (uint8_t *)calloc(1, 2u * 1024u * 1024u);
    CHECK(m && ram, "alloc machine");
    m->Ram = ram;
    m->RamSize = 2u * 1024u * 1024u;
    m->LowRamSize = m->RamSize;
    m->NumVcpus = 1u;
    m->Host.DisableAudio = 0u;
    m->Host.DisableNic = 1u;
    m->Host.DisableUsb = 1u;

    CsmDevicesInit(m);

    /* 1. Verify PCI 00:04.0 (ICH6 HDA) and 00:02.0 (WDDM VGA) config headers */
    uint32_t hda_id = pci_cfg_r32(m, 4, 0, 0x00u);
    CHECK(hda_id == 0x26688086u, "HDA PCI VEN:DEV 8086:2668");
    uint32_t hda_cls = pci_cfg_r32(m, 4, 0, 0x08u);
    CHECK((hda_cls >> 8) == 0x040300u, "HDA Class 04:03:00");
    CHECK(pci_cfg_r8(m, 4, 0, 0x3Cu) == 11u, "HDA Interrupt Line == 11");
    CHECK(pci_cfg_r8(m, 4, 0, 0x3Du) == 2u,  "HDA Interrupt Pin == INTB# (2)");
    CHECK(pci_cfg_r8(m, 4, 0, 0x40u) == 0x01u, "HDA ICH6 HDCTL == 0x01");
    CHECK(pci_cfg_r8(m, 2, 0, 0x3Cu) == 10u, "WDDM VGA Interrupt Line == 10");
    CHECK(pci_cfg_r8(m, 2, 0, 0x3Du) == 1u,  "WDDM VGA Interrupt Pin == INTA# (1)");

    /* 2. Assert WDDM fence IRQ on GSI 10 AND HDA RIRB IRQ on GSI 11 concurrently */
    uint32_t wddm_en = 1u;
    uint32_t wddm_fence = 42u;
    CHECK(CsmVgaWddmMmio(m, CSM_GPA_DISPI_BASE + 0x608u, NULL, (const CSM_U8 *)&wddm_en), "WDDM enable");
    CHECK(CsmVgaWddmMmio(m, CSM_GPA_DISPI_BASE + 0x60Cu, NULL, (const CSM_U8 *)&wddm_fence), "WDDM fence IRQ");
    CHECK(m->IrqSrcMask[10] == (1u << 6), "WDDM asserted Src 6 on GSI 10");
    CHECK(m->IrqSrcMask[11] == 0u, "GSI 11 idle before HDA");

    /* Trigger HDA RIRB IRQ via MMIO */
    CsmPhysWrite32(m, CSM_GPA_HDA_MMIO_BASE + 0x08u, 1u);
    CsmPhysWrite32(m, CSM_GPA_HDA_MMIO_BASE + 0x40u, 0x10000u);
    CsmPhysWrite32(m, CSM_GPA_HDA_MMIO_BASE + 0x50u, 0x11000u);
    CsmPhysWrite8(m,  CSM_GPA_HDA_MMIO_BASE + 0x4Cu, 0x02u);
    CsmPhysWrite8(m,  CSM_GPA_HDA_MMIO_BASE + 0x5Cu, 0x03u);
    CsmPhysWrite32(m, CSM_GPA_HDA_MMIO_BASE + 0x20u, 0xC00000FFu);
    CsmPhysWrite32(m, 0x10004u, 0x000F0000u); /* Codec 0 GET_PARAM vendor */
    CsmPhysWrite16(m, CSM_GPA_HDA_MMIO_BASE + 0x48u, 1u);

    CHECK(m->IrqSrcMask[11] == (1u << 4), "HDA asserted Src 4 on GSI 11");
    CHECK(m->IrqSrcMask[10] == (1u << 6), "WDDM Src 6 on GSI 10 unaffected");
    CHECK((pci_cfg_r8(m, 4, 0, 0x06u) & 0x08u) != 0u, "HDA PCI Status bit 3 Interrupt Status set");

    /* 3. Verify W1C write to PCI Status 0x06 cannot clobber RO Interrupt Status bit 3 */
    pci_cfg_w8(m, 4, 0, 0x06u, 0xFFu);
    CHECK((pci_cfg_r8(m, 4, 0, 0x06u) & 0x08u) != 0u, "HDA PCI Status bit 3 preserved after W1C");

    /* 4. Verify PCI Command bit 10 (INTx Disable) masks GSI 11 without clearing raw Status bit 3 */
    pci_cfg_w8(m, 4, 0, 0x05u, 0x04u);
    CHECK(m->IrqSrcMask[11] == 0u, "INTx Disable deasserted GSI 11");
    CHECK((pci_cfg_r8(m, 4, 0, 0x06u) & 0x08u) != 0u, "Raw Status bit 3 still set under INTx Disable");
    pci_cfg_w8(m, 4, 0, 0x05u, 0x00u);
    CHECK(m->IrqSrcMask[11] == (1u << 4), "Clearing INTx Disable re-asserted GSI 11");

    /* 5. Dynamic PCI 0x3C reassignment to IRQ 10 (shared with WDDM): prove zero starvation! */
    pci_cfg_w8(m, 4, 0, 0x3Cu, 10u);
    CHECK(m->IrqSrcMask[11] == 0u, "Old GSI 11 cleared after dynamic 0x3C migration");
    CHECK(m->IrqSrcMask[10] == ((1u << 6) | (1u << 4)), "Both WDDM (Src 6) & HDA (Src 4) share GSI 10 cleanly");
    /* Clear WDDM -> HDA remains asserted! */
    uint32_t wddm_clr = 1u;
    CHECK(CsmVgaWddmMmio(m, CSM_GPA_DISPI_BASE + 0x604u, NULL, (const CSM_U8 *)&wddm_clr), "WDDM W1C");
    CHECK(m->IrqSrcMask[10] == (1u << 4), "Clearing WDDM does NOT drop HDA on shared GSI 10");
    /* Clear HDA -> GSI 10 drops cleanly to 0! */
    CsmPhysWrite8(m, CSM_GPA_HDA_MMIO_BASE + 0x5Du, 0x05u);
    CHECK(m->IrqSrcMask[10] == 0u, "Clearing HDA drops shared GSI 10 cleanly to 0");
    CHECK((pci_cfg_r8(m, 4, 0, 0x06u) & 0x08u) == 0u, "HDA Status bit 3 cleared");

    printf("{\"hda_pci_id\":\"0x%08x\",\"hda_irq_default\":11,\"hda_pin_default\":\"INTB#\","
           "\"wddm_irq_default\":10,\"pci_intx_disable_ok\":true,"
           "\"pci_status_ro_ok\":true,\"shared_gsi10_isolation_ok\":true}\n", hda_id);
    free(ram);
    free(m);
    return 0;
}
'''

J516C_DSP_HARNESS_C = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "hv_audio_j516c.h"

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "J516C_DSP FAIL: %s (line %d)\n", (msg), __LINE__); return 1; } \
} while (0)

int main(void) {
    /* 1. Verify hard-pinned safety constants */
    CHECK(HV_CSM_AUDIO_ALLOW_HW_UNMUTE == 0u, "Phase 1 ALLOW_HW_UNMUTE == 0");
    CHECK(HV_CSM_AUDIO_AMP_GAIN_MAX == 15u, "AMP_GAIN_MAX == 15 (+18.5 dBV)");
    CHECK(HV_CSM_AUDIO_DVC_LOCKED == 0xC8u, "DVC_LOCKED == 0xC8 (~-100 dB)");
    CHECK(HV_CSM_AUDIO_DVC_FLOOR == 40u, "DVC_FLOOR == 40 (-20 dB)");

    /* 2. Phase 1 muted mode emits exact zero on full-scale input */
    struct hv_csm_audio_dsp_state dsp;
    hv_csm_audio_dsp_reset(&dsp, true);
    int32_t muted_peak = 0;
    for (int i = 0; i < 4096; i++) {
        s16 ol = 1, or_ = 1;
        hv_csm_audio_dsp_process_frame(&dsp, 32767, -32768, &ol, &or_);
        if (abs(ol) > muted_peak) muted_peak = abs(ol);
        if (abs(or_) > muted_peak) muted_peak = abs(or_);
    }
    CHECK(muted_peak == 0, "Phase 1 muted DSP outputs strictly 0");

    /* 3. DC-blocker test: sustained full-scale DC (+32767, -32768) converges to ~0 */
    hv_csm_audio_dsp_reset(&dsp, false);
    s16 last_l = 0, last_r = 0;
    for (int i = 0; i < 4800; i++) {
        hv_csm_audio_dsp_process_frame(&dsp, 32767, -32768, &last_l, &last_r);
    }
    CHECK(abs(last_l) <= 2 && abs(last_r) <= 2, "DC blocker rejects full-scale DC to <= 2 LSB");
    CHECK(dsp.peak_out_abs <= HV_CSM_AUDIO_PEAK_LIMIT_LSB, "Peak never exceeds HV_CSM_AUDIO_PEAK_LIMIT_LSB");

    /* 4. Full-scale 1 kHz sine passes attenuated (-24 dB) and peak-limited (<= 2048 LSB) */
    hv_csm_audio_dsp_reset(&dsp, false);
    int32_t sine_peak = 0;
    for (int i = 0; i < 4800; i++) {
        s16 x = (s16)llround(32767.0 * sin(2.0 * M_PI * 1000.0 * ((double)i / 48000.0)));
        s16 ol = 0, or_ = 0;
        hv_csm_audio_dsp_process_frame(&dsp, x, x, &ol, &or_);
        if (abs(ol) > sine_peak) sine_peak = abs(ol);
    }
    CHECK(sine_peak > 1500 && sine_peak <= HV_CSM_AUDIO_PEAK_LIMIT_LSB,
          "1 kHz full-scale sine attenuated to ~-24 dB (<= 2048 LSB)");

    printf("{\"allow_hw_unmute\":%u,\"amp_gain_max\":%u,\"dvc_locked\":%u,\"dvc_floor\":%u,"
           "\"muted_peak\":%d,\"dc_steady_l\":%d,\"dc_steady_r\":%d,\"sine_1khz_peak\":%d,"
           "\"peak_limit_lsb\":%d}\n",
           HV_CSM_AUDIO_ALLOW_HW_UNMUTE, HV_CSM_AUDIO_AMP_GAIN_MAX,
           HV_CSM_AUDIO_DVC_LOCKED, HV_CSM_AUDIO_DVC_FLOOR,
           muted_peak, (int)last_l, (int)last_r, sine_peak, HV_CSM_AUDIO_PEAK_LIMIT_LSB);
    return 0;
}
'''


def run(cmd, *, cwd=None):
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Command failed ({res.returncode}): {' '.join(map(str, cmd))}\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res.stdout


def analyze_wav(wav_path: Path, expected_hz: float, tol_hz: float):
    with wave.open(str(wav_path), "rb") as w:
        nch = w.getnchannels()
        sampwidth = w.getsampwidth()
        rate = w.getframerate()
        nframes = w.getnframes()
        raw = w.readframes(nframes)
    if sampwidth != 2 or nch != 2:
        raise RuntimeError(f"unexpected WAV format: ch={nch} width={sampwidth}")
    samples = struct.unpack(f"<{nframes * nch}h", raw)
    left = samples[0::2]
    right = samples[1::2]

    def channel_metrics(ch):
        n = len(ch)
        peak = max(abs(x) for x in ch)
        mean_dc = sum(ch) / n
        rms = math.sqrt(sum(x * x for x in ch) / n)
        # Zero-crossing frequency estimate (rising crossings)
        crossings = []
        for i in range(1, n):
            if ch[i - 1] <= 0 and ch[i] > 0:
                frac = -ch[i - 1] / (ch[i] - ch[i - 1])
                crossings.append((i - 1) + frac)
        if len(crossings) < 2:
            zc_hz = 0.0
        else:
            zc_hz = (len(crossings) - 1) * rate / (crossings[-1] - crossings[0])

        # High-resolution Goertzel / DFT scan around expected_hz (0.1 Hz step) + harmonic check
        def dft_mag(freq_hz):
            w_rad = 2.0 * math.pi * freq_hz / rate
            re = 0.0
            im = 0.0
            # Hann window reduces spectral leakage for non-integer cycles
            for i, x in enumerate(ch):
                win = 0.5 * (1.0 - math.cos(2.0 * math.pi * i / (n - 1)))
                v = x * win
                ang = w_rad * i
                re += v * math.cos(ang)
                im -= v * math.sin(ang)
            return math.hypot(re, im)

        best_f = expected_hz
        best_m = -1.0
        # Coarse 1 Hz sweep across [expected-20, expected+20] then fine 0.1 Hz sweep
        for df in range(-20, 21):
            f = expected_hz + df
            m = dft_mag(f)
            if m > best_m:
                best_m = m
                best_f = f
        coarse_f = best_f
        for k in range(-10, 11):
            f = coarse_f + k * 0.1
            m = dft_mag(f)
            if m > best_m:
                best_m = m
                best_f = f
        noise_ref = max(dft_mag(expected_hz * 2.0), dft_mag(expected_hz * 3.0), 1e-9)
        snr_db = 20.0 * math.log10(best_m / noise_ref) if best_m > 0 else 0.0
        return {
            "frames": n,
            "peak_abs": peak,
            "mean_dc": round(mean_dc, 4),
            "rms": round(rms, 2),
            "zc_hz": round(zc_hz, 4),
            "dft_peak_hz": round(best_f, 4),
            "harmonic_snr_db": round(snr_db, 2),
        }

    lm = channel_metrics(left)
    rm = channel_metrics(right)
    for label, m in (("left", lm), ("right", rm)):
        if abs(m["dft_peak_hz"] - expected_hz) > tol_hz:
            raise RuntimeError(f"{wav_path.name} {label} DFT {m['dft_peak_hz']} Hz != {expected_hz} +/- {tol_hz}")
        if abs(m["zc_hz"] - expected_hz) > tol_hz:
            raise RuntimeError(f"{wav_path.name} {label} ZC {m['zc_hz']} Hz != {expected_hz} +/- {tol_hz}")
        if m["peak_abs"] >= 32767:
            raise RuntimeError(f"{wav_path.name} {label} clipped (peak={m['peak_abs']})")
    return {"sample_rate": rate, "channels": nch, "frames": nframes, "left": lm, "right": rm}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", type=Path,
        default=Path(os.environ["MU_EXPORT"]) if os.environ.get("MU_EXPORT") else None,
        help="Exported Mu PC profile (or set MU_EXPORT)",
    )
    parser.add_argument(
        "--aura", type=Path,
        default=Path(os.environ.get("AURA_SRC", str(ROOT.parent / "aura"))),
        help="Aura hypervisor checkout for aura-j516c-audio.patch verification (or set AURA_SRC)",
    )
    parser.add_argument(
        "--out-dir", "--scratch", "--work-dir", dest="out_dir", type=Path,
        default=Path(os.environ["G7_SCRATCH_DIR"]) if os.environ.get("G7_SCRATCH_DIR") else None,
        help="Private scratch output directory (defaults to a fresh temp directory)",
    )
    args = parser.parse_args(argv)
    if args.source is None:
        parser.error("--source (or MU_EXPORT env var) is required")

    mu_export = args.source.resolve()
    aura_src = args.aura.resolve()
    out_root = (args.out_dir.resolve() if args.out_dir is not None
                else Path(tempfile.mkdtemp(prefix="glass7-audio-")))
    out_root.mkdir(parents=True, exist_ok=True)
    llvm_readobj = resolve_llvm_readobj()

    report = {"schema": 1, "status": "FAIL"}

    # 1. Compose fresh prepare.py overlay into <out-dir>/overlay and apply audio-hda.patch
    compose_dir = out_root / "compose_tmp"
    overlay_dir = out_root / "overlay"
    for p in (compose_dir, overlay_dir):
        if p.exists():
            shutil.rmtree(p)

    run([
        sys.executable, str(ROOT / "firmware/prepare.py"),
        "--source", str(mu_export),
        "--out", str(compose_dir),
        "--smp-jit", "--cpus", "16", "--wddm-irq",
    ])
    shutil.move(str(compose_dir / "overlay"), str(overlay_dir))
    shutil.rmtree(compose_dir)

    # Stage complete AuroraCsm header/source set into overlay so audio-hda.patch applies and compiles cleanly
    for item in (mu_export / CSM_REL).iterdir():
        if item.is_file() and not (overlay_dir / item.name).exists():
            shutil.copyfile(item, overlay_dir / item.name)

    run(["git", "apply", str(AUDIO_DIR / "audio-hda.patch")], cwd=overlay_dir)

    # Also verify audio-hda.patch applies cleanly without --wddm-irq
    nowddm_dir = out_root / "compose_nowddm_tmp"
    if nowddm_dir.exists():
        shutil.rmtree(nowddm_dir)
    run([
        sys.executable, str(ROOT / "firmware/prepare.py"),
        "--source", str(mu_export),
        "--out", str(nowddm_dir),
        "--smp-jit", "--cpus", "16",
    ])
    for name in ("AuroraCsmAudioUsb.h", "AuroraCsmAudioUsb.c"):
        shutil.copyfile(mu_export / CSM_REL / name, nowddm_dir / "overlay" / name)
    run(["git", "apply", "--check", str(AUDIO_DIR / "audio-hda.patch")], cwd=nowddm_dir / "overlay")
    shutil.rmtree(nowddm_dir)

    report["audio_hda_patch"] = {
        "applied_with_wddm_irq": True,
        "applied_without_wddm_irq": True,
        "overlay_path": str(overlay_dir),
    }

    # 2. Build & run HDA + audio_host.m (headless capture) E2E harness
    hda_src = out_root / "hda_e2e_harness.c"
    hda_bin = out_root / "hda_e2e_harness"
    wav16 = out_root / "captured_440hz_16bit.wav"
    wav24 = out_root / "captured_880hz_24bit.wav"
    hda_src.write_text(HDA_HARNESS_C, encoding="utf-8")

    run([
        "clang", "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
        "-c", str(CONSOLE_DIR / "audio_host.m"),
        "-o", str(out_root / "audio_host.o"),
    ])
    run([
        "clang", "-O2", "-DAURORA_CSM_HOST", "-Wall", "-Wextra", "-Werror",
        "-I", str(overlay_dir), "-I", str(CONSOLE_DIR),
        str(overlay_dir / "AuroraCsmAudioUsb.c"),
        str(hda_src),
        str(out_root / "audio_host.o"),
        "-framework", "AudioToolbox", "-framework", "Foundation", "-lm",
        "-o", str(hda_bin),
    ])
    hda_out = run([str(hda_bin), str(wav16), str(wav24)])
    hda_metrics = json.loads(hda_out.strip().splitlines()[-1])

    wav16_metrics = analyze_wav(wav16, expected_hz=440.0, tol_hz=1.0)
    wav24_metrics = analyze_wav(wav24, expected_hz=880.0, tol_hz=2.0)

    report["hda_e2e"] = {
        "metrics": hda_metrics,
        "wav_440hz_16bit": {"path": str(wav16), **wav16_metrics},
        "wav_880hz_24bit": {"path": str(wav24), **wav24_metrics},
    }

    # 3. Build & run full AuroraCsmDevices PCI + WDDM IRQ 10 vs HDA IRQ 11 isolation harness
    pci_src = out_root / "pci_irq_harness.c"
    pci_bin = out_root / "pci_irq_harness"
    pci_src.write_text(PCI_IRQ_HARNESS_C, encoding="utf-8")
    csm_units = [
        "AuroraCsmCore.c", "AuroraCsmMmu.c", "AuroraCsmHwMmu.c", "AuroraCsmCpu.c",
        "AuroraCsmSseFpu.c", "AuroraCsmJitA64.c", "AuroraCsmDevices.c",
        "AuroraCsmNetPxe.c", "AuroraCsmAudioUsb.c", "AuroraCsmStorage.c",
        "AuroraCsmAcpi.c", "AuroraCsmBios.c", "AuroraCsmUefi.c",
    ]
    run([
        "clang", "-O2", "-DAURORA_CSM_HOST",
        "-I", str(overlay_dir),
        *(str(overlay_dir / u) for u in csm_units),
        str(pci_src),
        "-lpthread", "-o", str(pci_bin),
    ])
    pci_out = run([str(pci_bin)])
    report["pci_irq_isolation"] = json.loads(pci_out.strip().splitlines()[-1])

    # 4. Verify aura-j516c-audio.patch standalone & stacked + run J516c DSP safety harness
    aura_scratch = out_root / "aura_scratch"
    if aura_scratch.exists():
        shutil.rmtree(aura_scratch)
    (aura_scratch / "src/hv/windows").mkdir(parents=True)
    shutil.copyfile(aura_src / "Makefile", aura_scratch / "Makefile")
    for fn in ("hv.h", "hv.c", "hv_exc_sysreg.c", "hv_csm_smc.c"):
        shutil.copyfile(aura_src / "src/hv/windows" / fn, aura_scratch / "src/hv/windows" / fn)
    run(["git", "init", "-q"], cwd=aura_scratch)
    run(["git", "apply", "--check", str(AUDIO_DIR / "aura-j516c-audio.patch")], cwd=aura_scratch)
    run(["git", "apply", str(ROOT / "firmware/aura-j516c-trackpad.patch")], cwd=aura_scratch)
    run(["git", "apply", str(AUDIO_DIR / "aura-j516c-audio.patch")], cwd=aura_scratch)

    dsp_src = out_root / "j516c_dsp_harness.c"
    dsp_bin = out_root / "j516c_dsp_harness"
    dsp_src.write_text(J516C_DSP_HARNESS_C, encoding="utf-8")
    run([
        "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-DHV_AUDIO_J516C_HOST_TEST",
        "-I", str(aura_scratch / "src/hv/windows"),
        str(aura_scratch / "src/hv/windows/hv_audio_j516c.c"),
        str(dsp_src), "-lm", "-o", str(dsp_bin),
    ])
    dsp_out = run([str(dsp_bin)])
    report["aura_j516c_audio"] = {
        "patch_standalone_ok": True,
        "patch_stacked_with_trackpad_ok": True,
        "dsp_safety": json.loads(dsp_out.strip().splitlines()[-1]),
    }

    # 5. Cross-compile tools/audio/g7audio.c -> <out-dir>/g7audio.exe & verify zero-CRT PE32+
    g7audio_exe = out_root / "g7audio.exe"
    run(["make", "-C", str(TOOL_AUDIO_DIR), f"OUT={g7audio_exe}"])
    raw_pe = g7audio_exe.read_bytes()
    if raw_pe[:2] != b"MZ":
        raise RuntimeError("g7audio.exe missing MZ signature")
    pe_off = struct.unpack_from("<I", raw_pe, 0x3C)[0]
    if raw_pe[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise RuntimeError("g7audio.exe missing PE signature")
    machine = struct.unpack_from("<H", raw_pe, pe_off + 4)[0]
    if machine != 0x8664:
        raise RuntimeError(f"g7audio.exe unexpected machine 0x{machine:04x}")

    imp_out = run([llvm_readobj, "--coff-imports", str(g7audio_exe)])
    dlls = sorted({
        line.split("Name:", 1)[1].strip()
        for line in imp_out.splitlines()
        if line.strip().startswith("Name:")
    })
    forbidden = [d for d in dlls if any(x in d.lower() for x in ("ucrt", "msvcrt", "vcruntime", "api-ms-win-crt"))]
    if forbidden:
        raise RuntimeError(f"g7audio.exe imported forbidden CRT DLLs: {forbidden}")

    report["g7audio_win64"] = {
        "path": str(g7audio_exe),
        "size_bytes": len(raw_pe),
        "machine": "AMD64 (0x8664)",
        "imports": dlls,
        "zero_crt": True,
    }

    report["status"] = "PASS"
    artifact = out_root / "audio_e2e.json"
    artifact.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"AUDIO E2E VERIFICATION PASS -> {artifact}")
    print(json.dumps({
        "status": report["status"],
        "wav16_left_hz": wav16_metrics["left"]["dft_peak_hz"],
        "wav16_right_hz": wav16_metrics["right"]["dft_peak_hz"],
        "wav24_left_hz": wav24_metrics["left"]["dft_peak_hz"],
        "bcis_irqs_16bit": hda_metrics["bcis_irqs_16bit"],
        "walclk_delta": hda_metrics["walclk_delta"],
        "pci_irq_default": report["pci_irq_isolation"]["hda_irq_default"],
        "g7audio_imports": dlls,
    }, indent=2))


if __name__ == "__main__":
    main()
