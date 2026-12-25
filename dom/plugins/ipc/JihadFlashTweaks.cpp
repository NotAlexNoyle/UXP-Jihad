/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * Jihad Browser: a runtime tweak of the stock Adobe Flash Player 10.3 (libflashplayer.so 10.3.185.65, the TouchPad's,
 * md5 14c20ba9fc2183a93648c70488e0ec8e) in Jihad's own plugin process; the player's file is not changed (the owner,
 * 2026-12-19: "fix it in the flash player at runtime, without actually changing the stock flash player. sort of like a
 * mobilesubstrate tweak"). Design: Jihad docs/rounds/t706-2026-12-19/runtime-hook-design.md (T-706).
 *
 * The player's TextField.appendText is ActionScript in its built-in library:
 * this.replaceText(this.text.length, this.text.length, newText). Each "text.length" builds the whole field's text as a
 * new string (GetText walks every line's characters), so a movie that logs into a hidden, growing field (learn-to-fly-3
 * appends 100 lines per call) copies the field about 200 times a call: a fifth of the player's main thread there. Two
 * data edits, no instruction of the player touched:
 *   1. the native method table's replaceText (its row at image offset 0x860f34) points at JihadReplaceText below, which
 *      passes every call to the stock function (0xc2e80) unchanged, except the pair (-32768, -21846), for which it
 *      counts the field's script-visible length as GetText does (its characters, less the stored carriage returns: the
 *      stock quirk is kept, the owner's choice) and appends there;
 *   2. appendText's 22 bytes of bytecode (0x7978ff) ask replaceText for exactly that pair instead of reading text twice.
 * Every site is compared byte for byte first (the table row, the bytecode and its method header, replaceText's first
 * words, and all 296 bytes of GetText, whose offsets the counter relies on): any other player is left alone. Installed
 * once, after the library is loaded and before NP_Initialize; JIHAD_FLASH_TWEAKS=0 (or /tmp/jihad-flash-tweaks-off, a
 * round's A/B) leaves the player as it is.
 *
 * And a second one (T-748): its OVERLAY blend loop, scalar where five of its sister modes are NEON, is done by JihadFlashOverlay.h.
 * Three words: the two unused ones before the loop jump to our stub, the branch table's OVERLAY entry leads there. The bytes read
 * for it are compared by a sum, and the player's loop is run beside ours on a set of pixels first: any difference, and it stays.
 * /tmp/jihad-flash-overlay-off leaves this one out alone.
 */

#include <dlfcn.h>
#include <errno.h>
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "JihadFlashOverlay.h"

namespace {

typedef void (*ReplaceTextFn)(void*, int, int, void*);
ReplaceTextFn sStockReplaceText = nullptr;

const int kAppendBegin = -32768, kAppendEnd = -21846;

// GetText(edit, 0, length, sep)'s count of what a script reads as text.length: every stored character up to length,
// a stored carriage return (0x0d) not counted (GetText drops it). Lines at edit+0x220 (count edit+0x224); a line's
// characters are 6-byte records at line+4, their count at line+0x1c; the field's length at edit+0x3fc.
void JihadReplaceText(void* self, int begin, int end, void* str)
{
    if (begin == kAppendBegin && end == kAppendEnd) {
        char* owner = self ? *reinterpret_cast<char**>(static_cast<char*>(self) + 0x24) : nullptr;
        char* node = owner ? *reinterpret_cast<char**>(owner + 4) : nullptr;
        char* edit = node ? *reinterpret_cast<char**>(node + 0x18) : nullptr;
        if (edit) {
            const int length = *reinterpret_cast<int*>(edit + 0x3fc);
            const int lines = *reinterpret_cast<int*>(edit + 0x224);
            char** line = *reinterpret_cast<char***>(edit + 0x220);
            int seen = 0, n = 0;
            for (int i = 0; line && i < lines && seen < length; i++) {
                const uint16_t* c = *reinterpret_cast<const uint16_t**>(line[i] + 4);
                const int count = *reinterpret_cast<int*>(line[i] + 0x1c);
                for (int k = 0; c && k < count && seen < length; k++, seen++, c += 3) {
                    if (*c != 0x0d) {
                        n++;
                    }
                }
            }
            begin = end = n;
        }
    }
    sStockReplaceText(self, begin, end, str);
}

const uint8_t kGetText[296] = {
    0xf0, 0x4f, 0x2d, 0xe9, 0x02, 0x80, 0xa0, 0xe1, 0x02, 0x20, 0x61, 0xe0, 0x0c, 0xd0, 0x4d, 0xe2,
    0x00, 0x60, 0xa0, 0xe1, 0x01, 0x40, 0xa0, 0xe1, 0x01, 0x00, 0x82, 0xe2, 0x02, 0x10, 0xa0, 0xe3,
    0x00, 0x20, 0xa0, 0xe3, 0x03, 0xa0, 0xa0, 0xe1, 0x01, 0x30, 0xa0, 0xe3, 0x00, 0x90, 0xa0, 0xe3,
    0x3e, 0x2d, 0x10, 0xeb, 0x04, 0x10, 0xa0, 0xe1, 0x04, 0x20, 0x8d, 0xe2, 0x0d, 0x30, 0xa0, 0xe1,
    0x00, 0xb0, 0xa0, 0xe1, 0x06, 0x00, 0xa0, 0xe1, 0x4c, 0xf7, 0xff, 0xeb, 0x04, 0xc0, 0x9d, 0xe5,
    0x24, 0x52, 0x96, 0xe5, 0x0b, 0x70, 0xa0, 0xe1, 0x0c, 0x00, 0x55, 0xe1, 0x00, 0x30, 0xa0, 0xd3,
    0x01, 0x30, 0xa0, 0xc3, 0x08, 0x00, 0x54, 0xe1, 0x01, 0xe0, 0x8c, 0xe2, 0x00, 0x30, 0xa0, 0xa3,
    0x00, 0x00, 0x53, 0xe3, 0x21, 0x00, 0x00, 0x0a, 0x20, 0x32, 0x96, 0xe5, 0x00, 0x10, 0x9d, 0xe5,
    0x0c, 0x01, 0x93, 0xe7, 0x81, 0x20, 0x81, 0xe0, 0x1c, 0x30, 0x90, 0xe5, 0x82, 0x20, 0xa0, 0xe1,
    0x03, 0x00, 0x51, 0xe1, 0x00, 0x90, 0x8d, 0xa5, 0x04, 0xe0, 0x8d, 0xa5, 0x0e, 0xc0, 0xa0, 0xa1,
    0xec, 0xff, 0xff, 0xaa, 0x04, 0xe0, 0x90, 0xe5, 0x00, 0x00, 0x5a, 0xe2, 0x01, 0x00, 0xa0, 0x13,
    0xb2, 0x30, 0x9e, 0xe1, 0x0a, 0x00, 0x53, 0xe3, 0x00, 0x00, 0xa0, 0x13, 0x00, 0x00, 0x50, 0xe3,
    0x12, 0x00, 0x00, 0x0a, 0xd0, 0x10, 0xda, 0xe1, 0xb2, 0x10, 0xc7, 0xe0, 0x02, 0x10, 0x9d, 0xe8,
    0x24, 0x52, 0x96, 0xe5, 0x01, 0x40, 0x84, 0xe2, 0x0c, 0x00, 0x55, 0xe1, 0x00, 0x30, 0xa0, 0xd3,
    0x01, 0x30, 0xa0, 0xc3, 0x08, 0x00, 0x54, 0xe1, 0x01, 0x20, 0x81, 0xe2, 0x01, 0xe0, 0x8c, 0xe2,
    0x00, 0x20, 0x8d, 0xe5, 0x00, 0x30, 0xa0, 0xa3, 0x00, 0x00, 0x53, 0xe3, 0xdd, 0xff, 0xff, 0x1a,
    0xb0, 0x30, 0xc7, 0xe1, 0x0b, 0x00, 0xa0, 0xe1, 0x0c, 0xd0, 0x8d, 0xe2, 0xf0, 0x8f, 0xbd, 0xe8,
    0x0d, 0x00, 0x53, 0xe3, 0xb2, 0x30, 0xc7, 0x10, 0x04, 0xc0, 0x9d, 0x15, 0x24, 0x52, 0x96, 0x15,
    0x00, 0x10, 0x9d, 0x15, 0xea, 0xff, 0xff, 0xea,
};
const uint8_t kAppendBody[22] = {0xd0, 0x30, 0xd0, 0xd0, 0x66, 0x97, 0x1f, 0x66, 0x40, 0xd0, 0x66, 0x97, 0x1f, 0x66, 0x40,
                                 0xd1, 0x46, 0xec, 0x28, 0x03, 0x29, 0x47};
const uint8_t kAppendHead[7] = {0xb7, 0x1a, 0x04, 0x02, 0x07, 0x08, 0x16};
// this, pushshort -32768, pushshort -21846, newText, four nops: the call, pop and return after them stay (max_stack 4)
const uint8_t kAppendNew[14] = {0xd0, 0x25, 0x80, 0x80, 0x02, 0x25, 0xaa, 0xd5, 0x02, 0xd1, 0x02, 0x02, 0x02, 0x02};
const uint32_t kReplaceTextHead[4] = {0xe92d47f0, 0xe59f4154, 0xe590c008, 0xe1a06002};

const uintptr_t kTableRow = 0x860f34, kReplaceText = 0xc2e80, kThunk = 0x75410, kMethodId = 0xd4b;
const uintptr_t kGetTextAt = 0x1413d0, kAppendAt = 0x7978ff;

const uintptr_t kBlend = 0x36e600, kBlendHead = 0x80, kBlendEnd = 0x36e954, kBlendEndLen = 20, kOverlay = 0x36fc68, kOverlayLen = 0x1d8;
const uintptr_t kOverlayEntry = 0x36e66c;
const uint64_t kBlendSum = 0xb1dcc18bdc3199feULL;   // FNV-1a of the function's head with its branch table, its epilogue, and the loop with the two words before it

const char*
OverlayInstall(uintptr_t base)
{
    uint64_t sum = 0xcbf29ce484222325ULL;
    const struct { uintptr_t at, len; } parts[] = {{kBlend, kBlendHead}, {kBlendEnd, kBlendEndLen}, {kOverlay, kOverlayLen}};
    for (const auto& part : parts) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + part.at);
        for (uintptr_t i = 0; i < part.len; i++) {
            sum = (sum ^ p[i]) * 0x100000001b3ULL;
        }
    }
    if (sum != kBlendSum) {
        return "not this player's loop, left as it is";
    }
    // the player's loop beside ours: 512 pixels at each of 12 pairs of alphas, a source each and one for all
    typedef void (*BlendFn)(const uint16_t*, uint16_t*, int, int, int, void*);
    const BlendFn stock = reinterpret_cast<BlendFn>(base + kBlend);
    const uint8_t alphas[12][2] = {{255, 255}, {255, 0}, {0, 255}, {128, 255}, {127, 254}, {1, 1}, {200, 100}, {100, 200}, {64, 255}, {254, 128}, {0, 0}, {37, 253}};
    enum { kPixels = 512 };
    static uint16_t src[kPixels * 4], a[kPixels * 4], b[kPixels * 4];
    uint32_t r = 748;
    for (int k = 0; k < 24; k++) {
        for (int i = 0; i < kPixels * 4; i++) {
            r = r * 1103515245u + 12345u;
            src[i] = (i & 3) == 3 ? alphas[k / 2][0] : (r >> 8) & 255;
            a[i] = b[i] = (i & 3) == 3 ? alphas[k / 2][1] : (r >> 16) & 255;
        }
        const int n = kPixels - k;   // rows of every length to eight past a whole number of ours
        stock(src, a, n, 13, k & 1, nullptr);
        jihad_overlay::Row(src, b, n, k & 1);
        if (memcmp(a, b, sizeof a)) {
            return "ours differs from the player's, left as it is";
        }
    }
    const uintptr_t page = (base + kOverlayEntry) & ~uintptr_t(0xfff);
    const size_t len = base + kOverlay + 8 - page;
    if (mprotect(reinterpret_cast<void*>(page), len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return "mprotect failed, left as it is";
    }
    JihadOverlayBack = base + kBlendEnd;
    uint32_t* veneer = reinterpret_cast<uint32_t*>(base + kOverlay);
    veneer[0] = 0xe51ff004;   // ldr pc, [pc, #-4]
    veneer[1] = uint32_t(reinterpret_cast<uintptr_t>(&JihadOverlayStub));
    __builtin___clear_cache(reinterpret_cast<char*>(veneer), reinterpret_cast<char*>(veneer + 2));
    uint32_t* entry = reinterpret_cast<uint32_t*>(base + kOverlayEntry);
    *entry = 0xea00057d;      // b 0x36fc68
    __builtin___clear_cache(reinterpret_cast<char*>(entry), reinterpret_cast<char*>(entry + 1));
    if (mprotect(reinterpret_cast<void*>(page), len, PROT_READ | PROT_EXEC) != 0) {
        return "on; the pages' protection could not be put back";
    }
    return "on: the OVERLAY blend in NEON";
}

}  // namespace

void
JihadFlashTweaksInstall()
{
    static bool sDone = false;
    if (sDone) {
        return;
    }
    sDone = true;
    // off: JIHAD_FLASH_TWEAKS=0 in the daemon's environment, or (a round's A/B, read as each player starts) the file
    // /tmp/jihad-flash-tweaks-off
    const char* sw = getenv("JIHAD_FLASH_TWEAKS");
    if ((sw && !strcmp(sw, "0")) || access("/tmp/jihad-flash-tweaks-off", F_OK) == 0) {
        fprintf(stderr, "[jihad-npapi-child] flash tweaks: off (switched off)\n");
        return;
    }
    // the library named exactly libflashplayer.so (its file name, not a part of its path), with its loaded segments: every
    // site read below must lie inside one of them before it is read (the review's C-2, 2026-12-19: a profile's own player
    // of another build, smaller than this one, would have been read past its end)
    struct Found { uintptr_t base; int n; struct { uintptr_t from, to; uint32_t flags; } seg[8]; } found = {0, 0, {}};
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) -> int {
        const char* name = info->dlpi_name;
        const char* slash = name ? strrchr(name, '/') : nullptr;
        if (!name || strcmp(slash ? slash + 1 : name, "libflashplayer.so")) {
            return 0;
        }
        Found* f = static_cast<Found*>(data);
        f->base = info->dlpi_addr;
        for (int i = 0; i < info->dlpi_phnum && f->n < 8; i++) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD) {
                f->seg[f->n].from = ph.p_vaddr;
                f->seg[f->n].to = ph.p_vaddr + ph.p_memsz;
                f->seg[f->n].flags = ph.p_flags;
                f->n++;
            }
        }
        return 1;
    }, &found);
    const uintptr_t base = found.base;
    if (!base) {
        return;   // not the Flash player
    }
    // [off, off + len) inside one loaded segment whose flags hold `want`
    auto inside = [&found](uintptr_t off, size_t len, uint32_t want) -> bool {
        for (int i = 0; i < found.n; i++) {
            if (off >= found.seg[i].from && off + len <= found.seg[i].to && (found.seg[i].flags & want) == want) {
                return true;
            }
        }
        return false;
    };
    if (!inside(kTableRow, 16, PF_R | PF_W) || !inside(kReplaceText, sizeof kReplaceTextHead, PF_R | PF_X) ||
        !inside(kGetTextAt, sizeof kGetText, PF_R | PF_X) ||
        !inside(kAppendAt - sizeof kAppendHead, sizeof kAppendHead + sizeof kAppendBody, PF_R)) {
        fprintf(stderr, "[jihad-npapi-child] flash tweaks: not this player (its segments do not hold the sites), left as it is\n");
        return;
    }
    fprintf(stderr, "[jihad-npapi-child] flash overlay: %s\n",
            access("/tmp/jihad-flash-overlay-off", F_OK) == 0 ? "off (switched off)"
            : !inside(kBlend, kOverlay + kOverlayLen - kBlend, PF_R | PF_X) ? "not this player, left as it is" : OverlayInstall(base));
    uint32_t* row = reinterpret_cast<uint32_t*>(base + kTableRow);
    uint8_t* body = reinterpret_cast<uint8_t*>(base + kAppendAt);
    const char* why = nullptr;
    if (row[0] != base + kReplaceText || row[1] != 0 || row[2] != base + kThunk || row[3] != kMethodId) {
        why = "the native table's replaceText row";
    } else if (memcmp(reinterpret_cast<void*>(base + kReplaceText), kReplaceTextHead, sizeof kReplaceTextHead)) {
        why = "replaceText's first words";
    } else if (memcmp(reinterpret_cast<void*>(base + kGetTextAt), kGetText, sizeof kGetText)) {
        why = "GetText";
    } else if (memcmp(body, kAppendBody, sizeof kAppendBody) || memcmp(body - sizeof kAppendHead, kAppendHead, sizeof kAppendHead)) {
        why = "appendText's bytecode";
    }
    if (why) {
        fprintf(stderr, "[jihad-npapi-child] flash tweaks: not this player (%s differs), left as it is\n", why);
        return;
    }
    // the pointer first (harmless alone: the stock function under it), the bytecode second; undone if that fails
    sStockReplaceText = reinterpret_cast<ReplaceTextFn>(base + kReplaceText);
    row[0] = reinterpret_cast<uint32_t>(reinterpret_cast<uintptr_t>(&JihadReplaceText));
    const uintptr_t page = (base + kAppendAt + 2) & ~uintptr_t(0xfff);
    const size_t len = (base + kAppendAt + 2 + sizeof kAppendNew) - page;
    if (mprotect(reinterpret_cast<void*>(page), len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        row[0] = base + kReplaceText;
        fprintf(stderr, "[jihad-npapi-child] flash tweaks: mprotect failed, left as it is\n");
        return;
    }
    memcpy(body + 2, kAppendNew, sizeof kAppendNew);
    if (mprotect(reinterpret_cast<void*>(page), len, PROT_READ | PROT_EXEC) != 0) {
        // the edit stands (it is whole); only the page's protection is wider than the player had it
        fprintf(stderr, "[jihad-npapi-child] flash tweaks: the page's protection could not be put back (errno %d)\n", errno);
    }
    fprintf(stderr, "[jihad-npapi-child] flash tweaks: appendText counts the field instead of copying it twice\n");
}
