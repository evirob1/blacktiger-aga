/* Black Tiger AGA - run the Amiga game build (build/game/game.bin) on Musashi
 * with a minimal stand-in for the A1200: custom chip reads return idle values,
 * the blitter is always ready, and the vertical blank interrupt (level 3) comes
 * every 283,750 68k cycles (a PAL frame at 14.19 MHz, no wait states).
 *
 * It reports, per second of Amiga time, how many cycles the vblank handler
 * used and how far the arcade program got (its frame counter at $E003), and
 * can dump the arcade text layer as ASCII-ish codes.
 *
 * usage: BT_RT_HEADER=<hex offset> amiga_sim game.bin seconds [dump_text_at_second ...]
 *        (tools/harness/amiga_sim.sh finds the offset)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m68k.h"

#define MEMSIZE 0x01000000
/* where the program is loaded: BT_FASTMODE=1 puts it in "fast RAM" at
   $800000 (no chip wait states) and passes a chip RAM block at $100000 in
   A3, as the bootblock does with fast RAM */
static unsigned int BASE = 0x00010000;
#define CHIPBLOCK 0x00100000
#define EXEC    0x00008000
static unsigned long long FRAME = 283750;  /* PAL; NTSC timing (BEAMCON0 = 0): 262 lines */
#define FPS (FRAME == 283750 ? 50 : 60)

static unsigned char mem[MEMSIZE];
static unsigned int z80mem_off, vars_off;
static int irq_pending;
/* Paula: each channel's DMA - a block from AUDxLC / LEN (latched as it
   starts, when the channel's interrupt comes: level 4), played at its period
   (colour clocks: 4 68k cycles each); AUDxVOL as it is. DMA on: the block
   is latched a line later. DMA off: the channel stops at the end of the word
   it plays; on again before that, it goes on with its old block (counted as
   a late stop: BT_AUDDBG). BT_WAV=file records
   what they play at WAV_RATE (0+3 left, 1+2 right) */
static unsigned int aud_pending;          /* INTREQ bits 7-10 */
static unsigned int aud_lc[4], aud_len[4], aud_per[4], aud_vol[4], dmacon, intena;
static unsigned int aud_ptr[4], aud_n[4];  /* the block playing: start, bytes */
static unsigned long long aud_t0[4];      /* ... when it started (68k cycles) */
static int aud_run[4];
static unsigned long long aud_start[4], aud_stop[4];   /* (0: none) when DMA starts / stops it */
#define AUD_DELAY (227 * 4)
static unsigned int n_aud_late, n_aud_stale;   /* late stops; interrupts enabled with an old one pending */
static FILE *wav;
static unsigned int wav_frames;
#define WAV_RATE 28000
static unsigned long long wav_next;
/* CIA-B timer A (continuous; E clock: 20 68k cycles) and its interrupt (level 6) */
static unsigned int ciab_latch = 0xffff, ciab_cra, ciab_icr_mask, ciab_icr;
static unsigned long long ciab_next;
static int ciab_pending;
static unsigned int n_lev4, n_lev6;
static int started_frame = -1;            /* (the program's start: BT_TRAPFROM counts from there) */
static void set_ipl(void)
{
    m68k_set_irq(ciab_pending && (intena & 0x2000) ? 6 : (aud_pending & intena & 0x780) ? 4 : irq_pending ? 3 : 0);
}
static unsigned long long now;            /* 68k cycles */
static unsigned long long in_lev3, lev3_start;
static int in_irq;
static unsigned int lev3_addr;

/* chip RAM: BT_CHIPWAIT extra 68k cycles for every data access and every
   instruction fetch that misses the 68020's cache (64 longwords, direct
   mapped); BT_FASTRAM=hex address: from there on it's fast RAM (no wait) */
static unsigned long long xcyc;
static int chipwait;
static unsigned int fast_from = 0xffffffff;
static unsigned int ic_tag[64];
/* BT_CPUMUL=n: a CPU n times as fast (an accelerator; the rest keeps its speed) */
static unsigned int cpumul = 1;
static unsigned long long T(void) { return now + m68k_cycles_run() / cpumul + xcyc; }
static void waitd(unsigned int a) { if (a < fast_from || a >= 0xbf0000) xcyc += chipwait; }
static void fetch(unsigned int a)
{
    unsigned int l = (a >> 2) & 63, tag = a >> 8 | 0x80000000;
    if (ic_tag[l] != tag) { ic_tag[l] = tag; if (a < fast_from) xcyc += chipwait; }
}

static unsigned int rd8(unsigned int a) { return mem[a & (MEMSIZE - 1)]; }
static unsigned int rd16(unsigned int a) { return rd8(a) << 8 | rd8(a + 1); }
static unsigned int rd32(unsigned int a) { return rd16(a) << 16 | rd16(a + 2); }

/* the blitter takes 1 memory cycle per word per channel used (at least 2),
   BLIT_CYC 68k cycles each (a colour clock is 4; the rest for display DMA) */
static int BLIT_CYC = 6;                /* BT_BLIT_CYC overrides */
static unsigned long long blit_busy;

/* BT_RANDJOY=seed: a random joystick in port 2 (a new direction and fire
   button every few frames), to play on from a save state */
static unsigned int joy1dat, joyfire;
static unsigned int custom_read(unsigned int reg)
{
    switch (reg & 0x1fe) {
    case 0x002: return T() < blit_busy ? 0x4000 : 0;   /* DMACONR: BBUSY */
    case 0x004: return 0;                          /* VPOSR */
    case 0x006: return (unsigned int)(now / 64) & 0xffff;   /* VHPOSR moves */
    case 0x00c: return joy1dat;                    /* JOY1DAT (BT_RANDJOY) */
    case 0x016: return 0xffff;                     /* POTINP: buttons up */
    case 0x01c: return intena;                     /* INTENAR */
    case 0x01e: return (irq_pending ? 0x0020 : 0) | aud_pending | (ciab_pending ? 0x2000 : 0);   /* INTREQR */
    default: return 0;
    }
}

/* reads of the Z80 image's unfilled bank window: a bank-read site missing
   from data/bank_reads.txt (printed as STALE <68k offset>, once each) */
static unsigned int stale_seen[4096];
static int stale_n;
/* the Z80 image's background RAM window $C000-$CFFF is unused (translated
   code addresses the current bank in bgram): print each instruction (68k
   offset) that touches it anyway, once - a site missing from data/bg_stores.txt */
static unsigned int bg_seen[8192];
static int bg_n, bgsites = -1;
/* BT_WATCH=offset,len (hex, from the program): print each write there
   (68k PC, offset, value) */
static unsigned int watch_lo, watch_hi;
static int watch_init;
static void watch_check(unsigned int a, unsigned int v, int size)
{
    int init = watch_init;
    watch_init = 1;
    if (!init) {
        init = 1;
        if (getenv("BT_WATCH")) {
            unsigned int o = 0, n = 0;
            sscanf(getenv("BT_WATCH"), "%x,%x", &o, &n);
            watch_lo = BASE + o; watch_hi = watch_lo + n;
        }
    }
    if (a + size > watch_lo && a < watch_hi)
        printf("WATCH pc %x: %x <- %x (%d) at %.3f s\n", m68k_get_reg(NULL, M68K_REG_PPC) - BASE, a - BASE, v, size, T() / 14187580.0);
}

static void bg_check(unsigned int a)
{
    if (bgsites < 0) bgsites = 1;
    if (!bgsites || !z80mem_off) return;
    unsigned int w = BASE + z80mem_off + 0x4000;
    if (a < w || a >= w + 0x1000) return;
    unsigned int pc = m68k_get_reg(NULL, M68K_REG_PPC) - BASE;
    for (int i = 0; i < bg_n; i++) if (bg_seen[i] == pc) return;
    if (bg_n < 8192) bg_seen[bg_n++] = pc;
    printf("BGSTALE %x\n", pc);
}

static void stale_check(unsigned int a)
{
    bg_check(a);
    if (!z80mem_off) return;
    unsigned int w = BASE + z80mem_off;
    if (a < w || a >= w + 0x4000) return;
    unsigned int pc = m68k_get_reg(NULL, M68K_REG_PPC) - BASE;
    for (int i = 0; i < stale_n; i++) if (stale_seen[i] == pc) return;
    if (stale_n < 4096) stale_seen[stale_n++] = pc;
    printf("STALE %x\n", pc);
}

unsigned int m68k_read_memory_8(unsigned int a)
{
    a &= 0xffffff;
    waitd(a);
    stale_check(a);
    if (a >= 0xdff000 && a < 0xdff200) return (a & 1) ? custom_read(a) & 0xff : custom_read(a) >> 8;
    if (a == 0xbfdd00) {                          /* CIA-B ICR: read clears */
        unsigned int v = ciab_icr ? 0x80 | ciab_icr : 0;
        ciab_icr = 0;
        ciab_pending = 0;
        set_ipl();
        return v;
    }
    if (a >= 0xbfd000 && a < 0xbff000) return a == 0xbfe001 && joyfire ? 0x7f : 0xff;
    return rd8(a);
}
unsigned int m68k_read_memory_16(unsigned int a)
{
    a &= 0xffffff;
    waitd(a);
    stale_check(a);
    if (a >= 0xdff000 && a < 0xdff200) return custom_read(a);
    return rd16(a);
}
unsigned int m68k_read_memory_32(unsigned int a) { xcyc -= (a & 0xffffff) < fast_from ? chipwait : 0; return m68k_read_memory_16(a) << 16 | m68k_read_memory_16(a + 2); }
unsigned int m68k_read_immediate_16(unsigned int a) { fetch(a & 0xffffff); return rd16(a & 0xffffff); }
unsigned int m68k_read_immediate_32(unsigned int a) { fetch(a & 0xffffff); fetch((a + 2) & 0xffffff); return rd32(a & 0xffffff); }
unsigned int m68k_read_pcrelative_8(unsigned int a) { return m68k_read_memory_8(a); }
unsigned int m68k_read_pcrelative_16(unsigned int a) { return m68k_read_memory_16(a); }
unsigned int m68k_read_pcrelative_32(unsigned int a) { return m68k_read_memory_32(a); }
unsigned int m68k_read_disassembler_16(unsigned int a) { return rd16(a); }
unsigned int m68k_read_disassembler_32(unsigned int a) { return rd32(a); }

/* the blitter (area mode): channels A-D, shifts, first/last word masks, minterm */
static unsigned int blt[0x100];
static void blit(void)
{
    unsigned int con0 = blt[0x40 / 2], con1 = blt[0x42 / 2];
    unsigned int apt = blt[0x50 / 2] << 16 | blt[0x52 / 2];
    unsigned int bpt = blt[0x4c / 2] << 16 | blt[0x4e / 2];
    unsigned int cpt = blt[0x48 / 2] << 16 | blt[0x4a / 2];
    unsigned int dpt = blt[0x54 / 2] << 16 | blt[0x56 / 2];
    int amod = (short)blt[0x64 / 2], bmod = (short)blt[0x62 / 2];
    int cmod = (short)blt[0x60 / 2], dmod = (short)blt[0x66 / 2];
    unsigned int afwm = blt[0x44 / 2], alwm = blt[0x46 / 2];
    unsigned int adat = blt[0x74 / 2], bdat = blt[0x72 / 2], cdat = blt[0x70 / 2];
    int ash = con0 >> 12, bsh = con1 >> 12, mt = con0 & 0xff;
    unsigned int size = blt[0x58 / 2];
    int h = size >> 6 ? size >> 6 : 1024, w = size & 63 ? size & 63 : 64;
    unsigned int aold = 0, bold = 0;
    if (con1 & 1) { printf("line mode blit not emulated\n"); exit(1); }
    int nch = !!(con0 & 0x800) + !!(con0 & 0x400) + !!(con0 & 0x200) + !!(con0 & 0x100);
    blit_busy = T() + (unsigned long long)h * w * (nch < 2 ? 2 : nch) * BLIT_CYC;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            unsigned int a = adat, b = bdat, c = cdat, d = 0;
            if (con0 & 0x0800) { a = rd16(apt); apt += 2; }
            if (con0 & 0x0400) { b = rd16(bpt); bpt += 2; }
            if (con0 & 0x0200) { c = rd16(cpt); cpt += 2; }
            if (x == 0) a &= afwm;
            if (x == w - 1) a &= alwm;
            unsigned int as = ((aold << 16 | a) >> ash) & 0xffff;
            unsigned int bs = ((bold << 16 | b) >> bsh) & 0xffff;
            aold = a;
            bold = b;
            for (int n = 0; n < 8; n++)
                if (mt >> n & 1)
                    d |= (n & 4 ? as : ~as) & (n & 2 ? bs : ~bs) & (n & 1 ? c : ~c);
            if (con0 & 0x0100) {
                mem[dpt & 0xffffff] = d >> 8;
                mem[(dpt + 1) & 0xffffff] = d;
                dpt += 2;
            }
        }
        if (con0 & 0x0800) apt += amod;
        if (con0 & 0x0400) bpt += bmod;
        if (con0 & 0x0200) cpt += cmod;
        if (con0 & 0x0100) dpt += dmod;
    }
}

static void custom_write(unsigned int reg, unsigned int v)
{
    blt[(reg & 0x1fe) / 2] = v;
    if ((reg & 0x1fe) == 0x1dc && !(v & 0x20)) FRAME = 262ULL * 227 * 4;
    if ((reg & 0x1fe) == 0x058) blit();
    if ((reg & 0x1fe) >= 0x0a0 && (reg & 0x1fe) < 0x0e0) {
        int c = ((reg & 0x1fe) - 0x0a0) >> 4, r = (reg & 0x0f);
        if (r == 0) aud_lc[c] = (aud_lc[c] & 0xffff) | (v << 16);
        if (r == 2) aud_lc[c] = (aud_lc[c] & 0xffff0000u) | v;
        if (r == 4) aud_len[c] = v;
        if (r == 6 && aud_run[c]) {             /* (the block goes on from where it is) */
            unsigned long long t = T(), p0 = aud_per[c] ? aud_per[c] : 1, p1 = v ? v : 1;
            aud_t0[c] = t - (t - aud_t0[c]) * p1 / p0;
        }
        if (r == 6) aud_per[c] = v;
        if (r == 8) aud_vol[c] = v;
    }
    if ((reg & 0x1fe) == 0x096) {
        unsigned int old = dmacon;
        dmacon = v & 0x8000 ? dmacon | (v & 0x7fff) : dmacon & ~v;
        for (int c = 0; c < 4; c++) {
            int on = (dmacon & 0x200) && (dmacon & (1 << c));
            unsigned long long t = T();
            if (aud_run[c] && aud_stop[c] && t >= aud_stop[c]) aud_run[c] = 0, aud_stop[c] = 0;
            if (on && aud_run[c] && aud_stop[c]) { aud_stop[c] = 0; n_aud_late++; }
            else if (on && !aud_run[c] && !aud_start[c]) aud_start[c] = t + AUD_DELAY;
            if (!on) {
                aud_start[c] = 0;
                if (aud_run[c] && !aud_stop[c]) {
                    unsigned long long w = 8ULL * (aud_per[c] ? aud_per[c] : 1);
                    aud_stop[c] = aud_t0[c] + ((t > aud_t0[c] ? t - aud_t0[c] : 0) / w + 1) * w;
                }
            }
        }
        (void)old;
        set_ipl();
    }
    if ((reg & 0x1fe) == 0x09a) {
        if ((v & 0x8000) && (v & ~intena & aud_pending & 0x780)) n_aud_stale++;
        intena = v & 0x8000 ? intena | (v & 0x7fff) : intena & ~v;
        set_ipl();
    }
    if ((reg & 0x1fe) == 0x09c && !(v & 0x8000)) {
        aud_pending &= ~(v & 0x780);
        if (v & 0x2000) ciab_pending = ciab_icr != 0;
        set_ipl();
    }
    if ((reg & 0x1fe) == 0x09c && !(v & 0x8000) && (v & 0x20)) {  /* INTREQ clear VERTB */
        irq_pending = 0;
        set_ipl();
    }
    if ((reg & 0x1fe) == 0x180 && v == 0x0b00) {      /* z80_bad_jump's red screen */
        unsigned int d7 = m68k_get_reg(NULL, M68K_REG_D7);
        printf("red screen: computed jump to untranslated Z80 code: bank %02x address $%04x\n", (d7 >> 16) & 0xff, d7 & 0xffff);
        char dn[256];
        snprintf(dn, sizeof dn, "%s_red.bin", getenv("BT_DUMP") ? getenv("BT_DUMP") : "build/amiga_mem");
        FILE *df = fopen(dn, "wb");
        fwrite(mem, 1, BASE > 0x10000 ? MEMSIZE : 0x400000, df);
        fclose(df);
        exit(1);
    }
}

void m68k_write_memory_8(unsigned int a, unsigned int v)
{
    a &= 0xffffff;
    waitd(a);
    bg_check(a);
    if (watch_hi || !watch_init) watch_check(a, v, 1);
    if (a >= 0xdff000 && a < 0xdff200) return;
    if (a >= 0xbfd000 && a < 0xbfe000 && !(a & 0xff)) {    /* CIA-B (even addresses) */
        switch ((a >> 8) & 15) {
        case 4: ciab_latch = (ciab_latch & 0xff00) | v; break;
        case 5: ciab_latch = (ciab_latch & 0x00ff) | v << 8;
                if (!(ciab_cra & 1)) ciab_next = T() + (unsigned long long)ciab_latch * 20;
                break;
        case 13: ciab_icr_mask = v & 0x80 ? ciab_icr_mask | (v & 0x7f) : ciab_icr_mask & ~v; break;
        case 14: if ((v & 1) && !(ciab_cra & 1)) ciab_next = T() + (unsigned long long)(ciab_latch ? ciab_latch : 1) * 20;
                 if (v & 0x10) ciab_next = T() + (unsigned long long)(ciab_latch ? ciab_latch : 1) * 20;
                 ciab_cra = v & 0xef; break;
        }
        return;
    }
    if (a >= 0xbfd000 && a < 0xbff000) return;
    mem[a] = v;
}
void m68k_write_memory_16(unsigned int a, unsigned int v)
{
    a &= 0xffffff;
    waitd(a);
    bg_check(a);
    if (watch_hi || !watch_init) watch_check(a, v, 2);
    if (a >= 0xdff000 && a < 0xdff200) { custom_write(a, v); return; }
    mem[a] = v >> 8;
    mem[a + 1] = v;
}
void m68k_write_memory_32(unsigned int a, unsigned int v)
{
    xcyc -= (a & 0xffffff) < fast_from ? chipwait : 0;   /* one 32-bit access */
    m68k_write_memory_16(a, v >> 16);
    m68k_write_memory_16(a + 2, v & 0xffff);
}

/* BT_PROBES=a,b,c,...: hex offsets; reports the average cycles from each probe to the next */
static unsigned int probes[16];
static int nprobes, last_probe = -1;
static unsigned long long probe_t, probe_sum[16], probe_n[16];

static unsigned long long next_vbl = 283750;
static int vbl_due;

static unsigned int indisp_addr;          /* BT_INDISP: pv_indisp, the display context runs */
static unsigned long long disp_cycles, hook_last, disp_clock;   /* disp_clock: display time only */

/* scheduler idle loop (rt_header +24..+28) and BT_ROUTINE=start,end: time spent */
static unsigned int idle_lo, idle_hi, rt_start, rt_end;
static unsigned long long idle_cycles, rt_cycles, rt_t0, rt_calls, idle_last;
static int in_rt;

static int z80(unsigned int addr);
static int sim_frame;
/* BT_PCHIST=file: the time spent at each instruction of the program (the
   first 1 MB), written at the end as "offset cycles" lines */
static unsigned long long *pchist;
static unsigned int hist_pc, hist_base;
static unsigned long long hist_t;
/* BT_ADF=file: boot the disk's bootblock instead of loading game.bin, with
   the Exec calls it makes done here: AllocMem (fast RAM at $800000 with
   BT_FASTMODE, else none; chip RAM at the program's base, or the chip block
   with fast RAM; at most BT_CHIPMAX bytes), FreeMem, DoIO, CacheClearU */
#define BOOTAT 0x00f00000
#define IOREQ  0x00f01000
static unsigned char *adf;
static void adf_call(unsigned int pc)
{
    unsigned int d0 = m68k_get_reg(NULL, M68K_REG_D0), d1 = m68k_get_reg(NULL, M68K_REG_D1);
    unsigned int a1 = m68k_get_reg(NULL, M68K_REG_A1), r = 0;
    if (pc == EXEC - 198) {
        unsigned int max = getenv("BT_CHIPMAX") ? (unsigned int)strtoul(getenv("BT_CHIPMAX"), NULL, 0) : 0x1f0000;
        if (d1 & 4) r = getenv("BT_FASTMODE") ? 0x800000 : 0;
        else if (d1 & 2) r = d0 <= max ? (getenv("BT_FASTMODE") ? CHIPBLOCK : BASE) : 0;
        if (r) memset(mem + r, 0, d0);
        printf("boot: AllocMem(%u, $%x) = $%x\n", d0, d1, r);
        m68k_set_reg(M68K_REG_D0, r);
    } else if (pc == EXEC - 456) {
        unsigned int cmd = mem[a1 + 28] << 8 | mem[a1 + 29];
        unsigned int len = m68k_read_memory_32(a1 + 36), data = m68k_read_memory_32(a1 + 40);
        unsigned int off = m68k_read_memory_32(a1 + 44);
        if (cmd == 2) {
            memcpy(mem + data, adf + off, len);
            printf("boot: read %u bytes from %u to $%x\n", len, off, data);
        }
        mem[a1 + 31] = 0;
        m68k_set_reg(M68K_REG_D0, 0);
    }
}

/* the program's runtime header (from the listing: BT_RT_HEADER) */
static void read_header(void)
{
    unsigned int hdr = BASE + (unsigned int)strtoul(getenv("BT_RT_HEADER") ? getenv("BT_RT_HEADER") : "0", NULL, 16);
    z80mem_off = hdr - BASE + rd32(hdr + 8);
    vars_off = hdr - BASE + rd32(hdr + 16);
    idle_lo = hdr + rd32(hdr + 24);
    idle_hi = hdr + rd32(hdr + 28);
}

void harness_hook(unsigned int pc)
{
    /* BT_TRAPOUT=size: stop when the PC leaves the program (BASE .. +size),
       with the last 200 PCs (offsets) and registers */
    static unsigned int trap_size = (unsigned int)-1, ring[256], rn;
    if (trap_size == (unsigned int)-1) trap_size = getenv("BT_TRAPOUT") ? (unsigned int)strtoul(getenv("BT_TRAPOUT"), NULL, 16) : 0;
    if (trap_size && started_frame >= 0 && sim_frame > started_frame + (getenv("BT_TRAPFROM") ? atoi(getenv("BT_TRAPFROM")) : 300)) {
        if (pc - BASE >= trap_size) {
            printf("TRAPOUT pc %x (offset %x)\n", pc, pc - BASE);
            for (unsigned int i = rn > 200 ? rn - 200 : 0; i < rn; i++) printf("H %x\n", ring[i & 255]);
            for (int r = M68K_REG_D0; r <= M68K_REG_A7; r++) printf("R%d %x\n", r, m68k_get_reg(NULL, r));
            if (getenv("BT_DUMP")) {
                char dn[256];
                snprintf(dn, sizeof dn, "%s_trap.bin", getenv("BT_DUMP"));
                FILE *df = fopen(dn, "wb");
                fwrite(mem, 1, MEMSIZE, df);
                fclose(df);
            }
            exit(1);
        }
        ring[rn++ & 255] = pc - BASE;
    }
    if (adf && (pc == EXEC - 198 || pc == EXEC - 456)) adf_call(pc);
    if (adf && getenv("BT_BOOTTRACE") && pc >= BOOTAT && pc < BOOTAT + 0x128) printf("boot pc %x\n", pc - BOOTAT);
    if (pc == BASE && adf) read_header();
    if (pc == BASE && started_frame < 0) started_frame = sim_frame;
    if (pc >= 0xfffe00 && pc < 0xffff00) {        /* an exception (the vectors not set: see main) */
        unsigned int sp = m68k_get_reg(NULL, M68K_REG_SP);
        printf("EXCEPTION vector %u (frame: sr %04x pc %x, offset %x)\n", (pc - 0xfffe00) / 4, rd16(sp),
               rd32(sp + 2), rd32(sp + 2) - BASE);
        for (unsigned int i = rn > 60 ? rn - 60 : 0; i < rn; i++) printf("H %x\n", ring[i & 255]);
        for (int r = M68K_REG_D0; r <= M68K_REG_A7; r++) printf("R%d %x\n", r, m68k_get_reg(NULL, r));
        exit(1);
    }
    if (pc == BASE && adf && !getenv("BT_QUIET_BOOT"))
        printf("boot: the program starts, A2 = $%x, A3 = $%x\n", m68k_get_reg(NULL, M68K_REG_A2), m68k_get_reg(NULL, M68K_REG_A3));
    if (pchist) {
        unsigned long long t = T();
        unsigned int o = hist_pc - hist_base;
        if (o < 0x100000) pchist[o] += t - hist_t;
        hist_pc = pc; hist_t = t;
    }
    {
        unsigned long long t = T();
        if (idle_lo && pc >= idle_lo && pc < idle_hi && !(indisp_addr && mem[indisp_addr])) idle_cycles += t - idle_last;
        idle_last = t;
        if (rt_start && pc == rt_start && !in_rt) { in_rt = 1; rt_t0 = t; rt_calls++; }
        else if (in_rt && pc == rt_end) { in_rt = 0; rt_cycles += t - rt_t0; }
    }
    if (indisp_addr) {
        unsigned long long t = T();
        if (mem[indisp_addr]) { disp_cycles += t - hook_last; disp_clock += t - hook_last; }
        hook_last = t;
    }
    /* audio: a channel's block ends: the next from AUDxLC / LEN, its interrupt */
    {
        unsigned long long t = T();
        for (int c = 0; c < 4; c++) {
            if (aud_stop[c] && t >= aud_stop[c]) aud_run[c] = 0, aud_stop[c] = 0;
            if (aud_start[c] && t >= aud_start[c]) {   /* the first block, its interrupt */
                aud_run[c] = 1;
                aud_ptr[c] = aud_lc[c];
                aud_n[c] = (aud_len[c] ? aud_len[c] : 65536) * 2;
                aud_t0[c] = aud_start[c];
                aud_start[c] = 0;
                aud_pending |= 0x80 << c;
                set_ipl();
                if (intena & (0x80 << c)) m68k_end_timeslice();
            }
            if (!aud_run[c]) continue;
            unsigned long long per = aud_per[c] ? aud_per[c] : 1, end = aud_t0[c] + aud_n[c] * per * 4;
            if (t >= end) {
                aud_t0[c] = end;
                aud_ptr[c] = aud_lc[c];
                aud_n[c] = (aud_len[c] ? aud_len[c] : 65536) * 2;
                aud_pending |= 0x80 << c;
                set_ipl();
                if (intena & (0x80 << c)) m68k_end_timeslice();
            }
        }
        /* BT_WAV: what the channels play, sampled at WAV_RATE (BT_WAVSOLO=c:
           only channel c) */
        if (wav) {
            static int solo = -2;
            if (solo == -2) solo = getenv("BT_WAVSOLO") ? atoi(getenv("BT_WAVSOLO")) : -1;
            while (t >= wav_next) {
                int o[4];
                for (int c = 0; c < 4; c++) {
                    o[c] = 0;
                    if (!aud_run[c] || (solo >= 0 && solo != c)) continue;
                    unsigned long long per = aud_per[c] ? aud_per[c] : 1;
                    unsigned int i = (unsigned int)((wav_next > aud_t0[c] ? wav_next - aud_t0[c] : 0) / (per * 4));
                    if (i >= aud_n[c]) i = aud_n[c] - 1;
                    o[c] = (signed char)mem[(aud_ptr[c] + i) & 0xffffff] * (int)(aud_vol[c] > 64 ? 64 : aud_vol[c]);
                }
                short w[2] = { (short)((o[0] + o[3]) * 2), (short)((o[1] + o[2]) * 2) };
                fwrite(w, 2, 2, wav);
                wav_frames++;
                wav_next += 14187580ULL / WAV_RATE;
            }
        }
        /* CIA-B timer A */
        if ((ciab_cra & 1) && t >= ciab_next) {
            ciab_next += (unsigned long long)(ciab_latch ? ciab_latch : 1) * 20;
            if (ciab_cra & 8) ciab_cra &= ~1;           /* (one-shot) */
            ciab_icr |= 1;
            if (ciab_icr_mask & 1) { ciab_pending = 1; set_ipl(); if (intena & 0x2000) m68k_end_timeslice(); }
        }
    }
    /* the vertical blank arrives at its exact cycle, between any two instructions */
    if (!vbl_due && T() >= next_vbl) {
        vbl_due = 1;
        irq_pending = 1;
        set_ipl();
        m68k_end_timeslice();
    }
    for (int i = 0; i < nprobes; i++)
        if (pc == probes[i]) {
            unsigned long long t = indisp_addr ? disp_clock : T();   /* (display probes: its own time) */
            if (last_probe >= 0 && i == last_probe + 1) { probe_sum[last_probe] += t - probe_t; probe_n[last_probe]++; }
            last_probe = i;
            probe_t = t;
        }
    /* BT_POKEAT=offset:z80addr:value,...: when the program reaches offset (hex,
       from the listing), write value into the arcade's memory - once each
       (e.g. the level number at the start of a game); BT_POKEFROM=frame:
       not before that frame */
    if (getenv("BT_POKEAT") && sim_frame >= (getenv("BT_POKEFROM") ? atoi(getenv("BT_POKEFROM")) : 0)) {
        static unsigned int done;
        char *p = getenv("BT_POKEAT");
        for (int i = 0; *p && i < 32; i++) {
            unsigned int off = (unsigned int)strtoul(p, &p, 16);
            unsigned int za = (unsigned int)strtoul(p + 1, &p, 16);
            unsigned int v = (unsigned int)strtoul(p + 1, &p, 16);
            if (*p == ',') p++;
            if (pc == BASE + off && !(done >> i & 1)) {
                done |= 1u << i;
                mem[z80(za)] = v;
                printf("poke $%04x = $%02x\n", za, v);
            }
        }
    }
    /* BT_SPRFORCE=x0,dx,y,code,attr: sprite 127 of each frame drawn put there
       (x moving dx a frame; BT_SNAPPED, BT_SPRSNAP: offsets from the listing) */
    if (getenv("BT_SPRFORCE") && getenv("BT_SNAPPED") && pc == BASE + (unsigned int)strtoul(getenv("BT_SNAPPED"), NULL, 16)) {
        int x0, dx, y, code, attr;
        if (sscanf(getenv("BT_SPRFORCE"), "%i,%i,%i,%i,%i", &x0, &dx, &y, &code, &attr) == 5) {
            unsigned int e = BASE + (unsigned int)strtoul(getenv("BT_SPRSNAP"), NULL, 16) + 127 * 4;
            int x = x0 + dx * sim_frame;
            mem[e] = code; mem[e + 1] = attr | (x & 256 ? 0x10 : 0); mem[e + 2] = y; mem[e + 3] = x;
        }
    }
    /* BT_JUMP=frame,from,to: from that frame, the first time the PC reaches
       offset "from" (e.g. the scheduler's idle loop), go to offset "to"
       instead (a Z80 routine's translation) - to force game events */
    if (getenv("BT_JUMP")) {
        static int jdone;
        int jf; unsigned int jfrom, jto;
        if (!jdone && sscanf(getenv("BT_JUMP"), "%i,%x,%x", &jf, &jfrom, &jto) == 3 &&
            sim_frame >= jf && pc == BASE + jfrom) {
            jdone = 1;
            printf("jump at frame %d: %x -> %x\n", sim_frame, jfrom, jto);
            m68k_set_reg(M68K_REG_PC, BASE + jto);
            return;
        }
    }
    if (pc == rd32(0x70)) n_lev4++;
    if (pc == rd32(0x78)) n_lev6++;
    if (pc == lev3_addr && !in_irq) { in_irq = 1; lev3_start = T(); }
    if (in_irq && rd16(pc) == 0x4e73) {             /* rte */
        unsigned int sp = m68k_get_reg(NULL, M68K_REG_SP);
        (void)sp;
        in_lev3 += T() - lev3_start;
        in_irq = 0;
    }
}

static int z80(unsigned int addr) { return BASE + z80mem_off + 0x8000 + (short)(addr & 0xffff); }

/* every visible text cell: does the sprite data show what text RAM holds? */
static void check_text(void)
{
    unsigned int txspr = rd32(BASE + (unsigned int)strtoul(getenv("BT_CHIPA"), NULL, 16)) +
                         (unsigned int)strtoul(getenv("BT_CATXSPR"), NULL, 16);
    unsigned int chars = BASE + (unsigned int)strtoul(getenv("BT_CHARS"), NULL, 16);
    int bad = 0;
    for (int row = 2; row < 30; row++)
        for (int col = 0; col < 32; col++) {
            int cell = row * 32 + col;
            int attr = mem[z80(0xd400 + cell)];
            int code = mem[z80(0xd000 + cell)] | (attr & 0xe0) << 3;
            unsigned int spr = txspr + (col >> 3) * 2 * (16 + 224 * 16 + 16) + 16 + (row - 2) * 128 + (col & 7);
            unsigned int odd = spr + 16 + 224 * 16 + 16;   /* the cell is in one of the pair */
            for (int y = 0; y < 8; y++)
                if ((mem[spr + y * 16] | mem[odd + y * 16]) != mem[chars + code * 16 + y * 2] ||
                    (mem[spr + y * 16 + 8] | mem[odd + y * 16 + 8]) != mem[chars + code * 16 + y * 2 + 1]) {
                    if (bad < 10) printf("  text row %d col %d: char %03x not in the sprite data\n", row, col, code);
                    bad++;
                    break;
                }
        }
    printf("  text cells wrong in the sprites: %d\n", bad);
    if (getenv("BT_TXSHADOW")) {
        unsigned int sh = BASE + (unsigned int)strtoul(getenv("BT_TXSHADOW"), NULL, 16);
        int same = 0;
        for (int i = 64; i < 960; i++) same += mem[sh + i] == mem[z80(0xd000 + i)];
        printf("  renderer's copy of text RAM: %d of 896 codes match\n", same);
    }
}

static void dump_text(void)
{
    for (int row = 0; row < 32; row++) {
        printf("  %2d |", row);
        for (int col = 0; col < 32; col++) {
            int c = mem[z80(0xd000 + row * 32 + col)];
            putchar(c >= 0x20 && c < 0x7f ? c : (c == 0 ? ' ' : '.'));
        }
        printf("|\n");
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: amiga_sim game.bin seconds [dump_at...]\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    if (getenv("BT_FASTMODE")) { BASE = 0x800000; fast_from = 0x800000; }
    /* BT_RESUME=prefix: carry on from a WinUAE save state (tools/harness/uss.py
       writes prefix_chip.bin, prefix_fast.bin and prefix_cpu.txt; the program
       base comes from BT_BASE) instead of booting game.bin */
    const char *resume = getenv("BT_RESUME");
    if (resume) BASE = (unsigned int)strtoul(getenv("BT_BASE"), NULL, 16);
    else if (getenv("BT_ADF")) {
        FILE *af = fopen(getenv("BT_ADF"), "rb");
        if (!af) { perror(getenv("BT_ADF")); return 1; }
        adf = malloc(901120);
        if (fread(adf, 1, 901120, af) != 901120) { fprintf(stderr, "short ADF\n"); return 1; }
        fclose(af);
        memcpy(mem + BOOTAT, adf, 1024);
        static const int calls[] = {198, 210, 456, 636};
        for (int i = 0; i < 4; i++) { mem[EXEC - calls[i]] = 0x4e; mem[EXEC - calls[i] + 1] = 0x75; }
    }
    else fread(mem + BASE, 1, 0x400000, f);
    fclose(f);
    /* the sound data, where the bootblock puts it: with fast RAM the sound
       program (BT_SOUND=file,offset in one block (unused),offset in the fast
       block; its address in A2), else the effects' samples (BT_FX=file,offset;
       D6) */
    unsigned int snd_at = 0, fx_at = 0;
    if (!resume && !adf && !getenv("BT_NOSOUND")) {
        char name[512];
        unsigned int at_stock, at_fast;
        if (BASE > 0x10000 && getenv("BT_SOUND") &&
            sscanf(getenv("BT_SOUND"), "%511[^,],%x,%x", name, &at_stock, &at_fast) == 3) {
            FILE *sf = fopen(name, "rb");
            if (!sf) { perror(name); return 1; }
            snd_at = BASE + at_fast;
            fread(mem + snd_at, 1, 0x100000, sf);
            fclose(sf);
        }
        if (BASE <= 0x10000 && getenv("BT_FX") &&
            sscanf(getenv("BT_FX"), "%511[^,],%x", name, &at_stock) == 2) {
            FILE *sf = fopen(name, "rb");
            if (!sf) { perror(name); return 1; }
            fx_at = BASE + at_stock;
            fread(mem + fx_at, 1, 0x100000, sf);
            fclose(sf);
        }
    }
    int seconds = atoi(argv[2]);
    /* the platform code starts with lea super(pc),a5 / jsr -30(a6): fake Supervisor */
    mem[EXEC - 30] = 0x4e; mem[EXEC - 29] = 0xd5;   /* jmp (a5) */
    /* rt_header offset: from the assembler listing (tools/harness/amiga_sim.sh) */

    mem[0] = 0; mem[1] = 0x0f; mem[2] = 0; mem[3] = 0;          /* SSP */
    mem[4] = BASE >> 24; mem[5] = BASE >> 16; mem[6] = BASE >> 8; mem[7] = BASE;
    if (getenv("BT_PROBES")) {
        char *p = getenv("BT_PROBES");
        while (*p && nprobes < 16) {
            probes[nprobes++] = BASE + (unsigned int)strtoul(p, &p, 16);
            if (*p == ',') p++;
        }
    }
    if (getenv("BT_PCHIST")) { pchist = calloc(0x100000, sizeof *pchist); hist_base = BASE; }
    if (getenv("BT_BLIT_CYC")) BLIT_CYC = atoi(getenv("BT_BLIT_CYC"));
    if (getenv("BT_CHIPWAIT")) chipwait = atoi(getenv("BT_CHIPWAIT"));
    if (getenv("BT_ROUTINE")) {
        char *p = getenv("BT_ROUTINE");
        rt_start = BASE + (unsigned int)strtoul(p, &p, 16);
        if (*p == ',') rt_end = BASE + (unsigned int)strtoul(p + 1, NULL, 16);
    }
    if (getenv("BT_FASTRAM")) fast_from = (unsigned int)strtoul(getenv("BT_FASTRAM"), NULL, 16);
    if (getenv("BT_INDISP")) indisp_addr = BASE + (unsigned int)strtoul(getenv("BT_INDISP"), NULL, 16);
    if (getenv("BT_WAV")) {
        wav = fopen(getenv("BT_WAV"), "wb");
        static const unsigned char hdr[44] = {0};
        fwrite(hdr, 1, 44, wav);                    /* (filled in at the end) */
    }
    if (getenv("BT_CPUMUL")) cpumul = (unsigned int)atoi(getenv("BT_CPUMUL"));
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68020);
    m68k_pulse_reset();
    m68k_set_reg(M68K_REG_A6, EXEC);
    if (getenv("BT_ATTN")) {                     /* BT_ATTN=hex: ExecBase AttnFlags (e.g. 8f: a 68040) */
        unsigned int f = (unsigned int)strtoul(getenv("BT_ATTN"), NULL, 16);
        mem[EXEC + 0x128] = f >> 8;
        mem[EXEC + 0x129] = f;
    }
    m68k_set_reg(M68K_REG_A3, BASE > 0x10000 ? CHIPBLOCK : 0);
    m68k_set_reg(M68K_REG_SR, 0x2000);           /* (the real Supervisor() call gets here) */
    m68k_set_reg(M68K_REG_A2, snd_at);           /* (0: no room for sound) */
    if (getenv("BT_EXC"))                         /* BT_EXC: unset exception vectors caught */
        for (unsigned int v = 2; v < 64; v++) {
            unsigned int t = 0xfffe00 + v * 4;
            mem[v * 4] = t >> 24; mem[v * 4 + 1] = t >> 16; mem[v * 4 + 2] = t >> 8; mem[v * 4 + 3] = t;
        }
    m68k_set_reg(M68K_REG_D6, fx_at);
    m68k_set_reg(M68K_REG_D5, 0x100000);         /* (the effects' bytes read: all) */
    if (adf) {                                   /* (as Exec runs a bootblock) */
        m68k_set_reg(M68K_REG_A1, IOREQ);
        m68k_set_reg(M68K_REG_A3, 0);
        m68k_set_reg(M68K_REG_SP, BOOTAT);
        m68k_set_reg(M68K_REG_PC, BOOTAT + 12);
        m68k_set_reg(M68K_REG_SR, 0x2700);       /* (Exec's interrupts: not here) */
    }
    if (resume) {
        char fn[512];
        snprintf(fn, sizeof fn, "%s_chip.bin", resume);
        FILE *rf = fopen(fn, "rb");
        if (!rf || fread(mem, 1, 0x200000, rf) != 0x200000) { perror(fn); return 1; }
        fclose(rf);
        snprintf(fn, sizeof fn, "%s_fast.bin", resume);
        rf = fopen(fn, "rb");
        if (!rf) { perror(fn); return 1; }
        fread(mem + 0x200000, 1, 0x800000, rf);
        fclose(rf);
        snprintf(fn, sizeof fn, "%s_cpu.txt", resume);
        rf = fopen(fn, "r");
        if (!rf) { perror(fn); return 1; }
        static const int regs[] = { M68K_REG_D0, M68K_REG_D1, M68K_REG_D2, M68K_REG_D3, M68K_REG_D4,
            M68K_REG_D5, M68K_REG_D6, M68K_REG_D7, M68K_REG_A0, M68K_REG_A1, M68K_REG_A2, M68K_REG_A3,
            M68K_REG_A4, M68K_REG_A5, M68K_REG_A6, M68K_REG_PC, M68K_REG_SR, M68K_REG_USP,
            M68K_REG_ISP, M68K_REG_MSP, M68K_REG_VBR };   /* (the file's order) */
        for (unsigned int i = 0; i < sizeof regs / sizeof regs[0]; i++) {
            unsigned int v;
            if (fscanf(rf, "%x", &v) != 1) { fprintf(stderr, "%s: short\n", fn); return 1; }
            m68k_set_reg(regs[i], v);
        }
        fclose(rf);
        FRAME = 262ULL * 227 * 4;               /* the game's default, NTSC */
        next_vbl = FRAME;
    }
    read_header();

    unsigned long long next = FRAME;
    int frame = 0, dumpi = 3;
    unsigned int last_e003 = 0, z80_frames = 0;
    while (frame < seconds * FPS) {
        static unsigned long long rawc;
        rawc += m68k_execute(2000);
        now += rawc / cpumul;
        rawc %= cpumul;
        if (!lev3_addr) lev3_addr = rd32(0x6c);
        if (vbl_due) {
            vbl_due = 0;
            next_vbl += FRAME;
            frame++;
            sim_frame = frame;
            unsigned int e003 = mem[z80(0xe003)];
            z80_frames += (e003 - last_e003) & 0xff;
            last_e003 = e003;
            if (getenv("BT_JOYHOLD")) {      /* BT_JOYHOLD=from-to:hex: JOY1DAT held (0300 = left, 0003 = right) */
                int f0 = 0, f1 = 0; unsigned int v = 0;
                sscanf(getenv("BT_JOYHOLD"), "%d-%d:%x", &f0, &f1, &v);
                joy1dat = frame >= f0 && frame <= f1 ? v : 0;
            }
            if (getenv("BT_JOYSEQ") && *getenv("BT_JOYSEQ")) {  /* BT_JOYSEQ=frame:hex:fire,...: from each frame on */
                char *p = getenv("BT_JOYSEQ");
                while (*p) {
                    int f = (int)strtol(p, &p, 10);
                    unsigned int v = (unsigned int)strtoul(p + 1, &p, 16);
                    int fire = (int)strtol(p + 1, &p, 10);
                    if (*p == ',') p++;
                    if (frame >= f) { joy1dat = v; joyfire = fire; }
                }
            }
            if (getenv("BT_RANDJOY")) {
                static unsigned int seed, hold;
                if (!seed) seed = (unsigned int)atoi(getenv("BT_RANDJOY")) * 2654435761u | 1;
                if (!hold) {
                    seed = seed * 1103515245u + 12345;
                    unsigned int r = seed >> 16;
                    int h = r % 3, v = (r / 3) % 3;   /* left/none/right, up/none/down */
                    int right = h == 2, left = h == 0, down = v == 2, up = v == 0;
                    joy1dat = (right << 1 | (right ^ down)) | (left << 1 | (left ^ up)) << 8;
                    joyfire = (r >> 4 & 3) != 0;
                    hold = 4 + (r >> 8 & 31);
                }
                hold--;
            }
            /* BT_BGPOKE=frame:offset:code:attr,...: background RAM cells set at
               that frame (offset in the 16K, hex), their groups marked changed
               for good (BT_BGRAM, BT_GRPGEN: from the listing) - test scenery */
            if (getenv("BT_BGPOKE") && getenv("BT_BGRAM") && getenv("BT_GRPGEN")) {
                unsigned int bgram = BASE + (unsigned int)strtoul(getenv("BT_BGRAM"), NULL, 16);
                unsigned int grp = BASE + (unsigned int)strtoul(getenv("BT_GRPGEN"), NULL, 16);
                char *p = getenv("BT_BGPOKE");
                while (*p) {
                    int f = (int)strtol(p, &p, 10);
                    unsigned int off = (unsigned int)strtoul(p + 1, &p, 16);
                    unsigned int code = (unsigned int)strtoul(p + 1, &p, 16);
                    unsigned int attr = (unsigned int)strtoul(p + 1, &p, 16);
                    if (*p == ',') p++;
                    if (frame >= f) {
                        mem[bgram + off] = code;
                        mem[bgram + off + 1] = attr;
                        unsigned int g = grp + (off >> 5) * 4;
                        mem[g] = 0xff; mem[g + 1] = 0xff; mem[g + 2] = 0xff; mem[g + 3] = 0xf0;
                    }
                }
            }
            /* BT_KEYS="frame:key,frame:-key,...": Amiga raw key codes (hex) pressed/released */
            if (getenv("BT_KEYS") && getenv("BT_PVKEYS")) {
                unsigned int keys = BASE + (unsigned int)strtoul(getenv("BT_PVKEYS"), NULL, 16);
                char *p = getenv("BT_KEYS");
                while (*p) {
                    int f = (int)strtol(p, &p, 10);
                    if (*p == ':') p++;
                    int up = *p == '-';
                    if (up) p++;
                    int k = (int)strtol(p, &p, 16);
                    if (f == frame) mem[keys + k] = up ? 0 : 0xff;
                    if (*p == ',') p++;
                }
            }
            if (frame % FPS == 0) {
                static unsigned int last_drawn;
                unsigned int drawn = getenv("BT_DRAWN") ? rd16(BASE + (unsigned int)strtoul(getenv("BT_DRAWN"), NULL, 16)) : 0;
                if (getenv("BT_AUDDBG"))
                    printf("  audio: dmacon %04x intena %04x pending %04x run %d%d%d%d vol %u %u %u %u per %u %u %u %u lc %06x"
                           " | ciab cra %02x latch %u icr %02x mask %02x pending %d | lev4 %u lev6 %u\n",
                           dmacon, intena, aud_pending, aud_run[0], aud_run[1], aud_run[2], aud_run[3],
                           aud_vol[0], aud_vol[1], aud_vol[2], aud_vol[3], aud_per[0], aud_per[1], aud_per[2], aud_per[3],
                           aud_lc[0], ciab_cra, ciab_latch, ciab_icr, ciab_icr_mask, ciab_pending, n_lev4, n_lev6);
                printf("second %d: vblank handler %.0f%%, display %.0f%% of the CPU, arcade frames %u, frames drawn %u, PC %06x\n",
                       frame / FPS, 100.0 * in_lev3 / ((double)FPS * FRAME), 100.0 * disp_cycles / ((double)FPS * FRAME), z80_frames,
                       (drawn - last_drawn) & 0xffff, m68k_get_reg(NULL, M68K_REG_PC) - BASE);
                disp_cycles = 0;
                last_drawn = drawn;
                printf("  idle %.0f%%", 100.0 * idle_cycles / ((double)FPS * FRAME));
                if (rt_start) printf(", routine %.0f%% (%llu calls)", 100.0 * rt_cycles / ((double)FPS * FRAME), rt_calls);
                printf("\n");
                idle_cycles = rt_cycles = rt_calls = 0;
                if (getenv("BT_OVL")) {
                    static unsigned int last_ovl;
                    unsigned int o = rd16(BASE + (unsigned int)strtoul(getenv("BT_OVL"), NULL, 16));
                    if (o != last_ovl) printf("  colour slots borrowed: %u\n", (o - last_ovl) & 0xffff);
                    last_ovl = o;
                }
                in_lev3 = 0;
                z80_frames = 0;
                if (dumpi < argc && atoi(argv[dumpi]) == frame / FPS) {
                    dump_text();
                    check_text();
                    char dn[256];
                    snprintf(dn, sizeof dn, "%s_%d.bin", getenv("BT_DUMP") ? getenv("BT_DUMP") : "build/amiga_mem", frame / FPS);
                    FILE *df = fopen(dn, "wb");   /* for tools/harness/render_frame.py */
                    fwrite(mem, 1, BASE > 0x10000 ? MEMSIZE : 0x400000, df);
                    fclose(df);
                    dumpi++;
                }
            }
            /* BT_DUMPFRAMES=from-to/step: dumps at those frames (prefix_fN.bin) */
            if (getenv("BT_DUMPFRAMES")) {
                int f0 = 0, f1 = 0, st = 1;
                sscanf(getenv("BT_DUMPFRAMES"), "%d-%d/%d", &f0, &f1, &st);
                if (frame >= f0 && frame <= f1 && (frame - f0) % (st > 0 ? st : 1) == 0) {
                    char dn[256];
                    snprintf(dn, sizeof dn, "%s_f%d.bin", getenv("BT_DUMP") ? getenv("BT_DUMP") : "build/amiga_mem", frame);
                    FILE *df = fopen(dn, "wb");
                    fwrite(mem, 1, BASE > 0x10000 ? MEMSIZE : 0x400000, df);
                    fclose(df);
                }
            }
        }
    }
    if (getenv("BT_AUDDBG"))
        printf("audio: %u late stops (DMA on again too soon), %u interrupts enabled with an old one pending\n",
               n_aud_late, n_aud_stale);
    if (wav) {                                      /* the WAV header: 16-bit stereo */
        unsigned int rate = WAV_RATE, bytes = wav_frames * 4;
        unsigned char h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,
                               0,0,0,0,0,0,0,0,4,0,16,0,'d','a','t','a',0,0,0,0};
        unsigned int v[4] = {36 + bytes, rate, rate * 4, bytes};
        int at[4] = {4, 24, 28, 40};
        for (int k = 0; k < 4; k++) for (int b = 0; b < 4; b++) h[at[k] + b] = v[k] >> (8 * b);
        fseek(wav, 0, SEEK_SET);
        fwrite(h, 1, 44, wav);
        fclose(wav);
    }
    if (pchist) {
        FILE *hf = fopen(getenv("BT_PCHIST"), "w");
        for (unsigned int o = 0; o < 0x100000; o++)
            if (pchist[o]) fprintf(hf, "%x %llu\n", o, pchist[o]);
        fclose(hf);
    }
    for (int i = 0; i + 1 < nprobes; i++)
        if (probe_n[i]) printf("probe %d -> %d: %llu cycles on average\n", i, i + 1, probe_sum[i] / probe_n[i]);
    return 0;
}
