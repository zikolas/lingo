/* LINGO.C - PCMCIA linear flash / SRAM memory card reader-writer for DOS.
 * Drives the card directly through an Intel 82365-class PCIC (no Card
 * Services needed). Reads any memory card raw; identifies flash chips via the
 * CIS, JEDEC autoselect and CFI; erases + programs Intel CUI flash (28F008SA
 * family, 12V Vpp handled) and AMD 29F-series flash (5V), and writes SRAM
 * cards directly. Polite in the CISDUMP tradition: borrowed memory windows are
 * saved/restored, a card found powered is left exactly as found, and the
 * default READ / INFO paths never write a single byte to the card.
 *
 * Usage:  LINGO                     full-screen interface (LINGOTUI.C)
 *         LINGO [command] [file] [options]
 *   INFO             show socket + CIS + card facts (default command)
 *        /PROBE      also identify the chip live (JEDEC/CFI/SRAM probe -
 *                    writes ID commands to the card, restores SRAM bytes)
 *   READ  file       dump card -> file (100%% read-only, no probe)
 *   WRITE file       erase + program + verify file -> card
 *   ERASE            erase blocks in range (needs /LEN or /ALL)
 *   VERIFY file      compare card against file
 * Options:
 *   /S n             socket 0 or 1 (default: first socket with a card)
 *   /OFF n           card byte offset (default 0)
 *   /LEN n           length in bytes (default: whole card / whole file)
 *   /SIZE n          card size override (blank-CIS cards)
 *   /BLK n           erase-block size override (combined, bytes)
 *   /TYPE t          force INTEL / AMD / SRAM
 *   /X1 /X2          force 1 or 2 interleaved chips (byte lanes)
 *   /VPP n           programming voltage: 0, 5 or 12 (default: per chip table)
 *   /NOERASE         program without erasing first (pre-erased card)
 *   /NOVERIFY        skip the post-write verify pass
 *   /ALL             with ERASE: the whole card
 *   /SEG n           host window segment (default D000; uses 32K: seg+seg+400)
 *   /Y               don't ask for confirmation
 *   numbers take hex (0x...) and K/M suffixes, e.g. /OFF 0x20000 /LEN 512K
 *
 * Build: BUILD.BAT   (Open Watcom 1.9, wcc -ms -ox, C89; LINGOTUI.C is
 *        included at the end of this file)
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <bios.h>
#include <io.h>

#define LINGO_VER "2.1"

/* ---- output ----------------------------------------------------------------
 * Every message goes through lprintf: to stdout on the command line, into
 * the log pane when the full-screen interface is running.  printf is
 * redefined to it here, below the library headers, so the engine reads
 * exactly as before and the log holds the same text the console would.    */
static int tui_on = 0;
static void tui_text(const char *s);                /* LINGOTUI.C           */
static void tui_progress(const char *what, unsigned long done,
                         unsigned long total, int kunits);
static int  tui_confirm(void);
static char outbuf[512];

static int lprintf(const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    if (tui_on) {
        n = _vbprintf(outbuf, sizeof(outbuf), fmt, ap);
        tui_text(outbuf);
    } else {
        n = vprintf(fmt, ap);
    }
    va_end(ap);
    return n;
}
#define printf lprintf

/* An 82365-class chip drives two sockets and answers at one of four index
 * ports. Socket s lives on the chip at 0x3E0 + (s & ~1), bank (s & 1) * 0x40 -
 * the same mapping the enablers and CISDUMP use, so /S numbers agree with
 * theirs. Never assume a controller is there: a bridge left in CardBus mode
 * does not answer at its index port, and the floating 0xFF reads back as a
 * present, powered, I/O-configured socket. Check the ID register first. */
#define PCIC_BASE 0x3E0

/* card types */
#define T_UNKNOWN 0
#define T_SRAM    1
#define T_INTEL   2   /* CUI command set: 28F008SA family, Sharp clones */
#define T_AMD     3   /* 29F-series unlock command set (incl. Fujitsu/ST) */
#define T_ROM     4   /* reads stable, ignores writes */
#define T_SERIES1 5   /* pre-CUI 28F010/28F020: detected, not programmable */

static unsigned pcic = PCIC_BASE;
static unsigned sockoff;

static void wr(unsigned char i, unsigned char v){ outp(pcic, i + sockoff); outp(pcic + 1, v); }
static unsigned char rd(unsigned char i){ outp(pcic, i + sockoff); return (unsigned char)inp(pcic + 1); }
static void sel_sock(unsigned s){ pcic = PCIC_BASE + (s & ~1); sockoff = (s & 1) * 0x40; }
static int pcic_present(void){ return (rd(0x00) & 0xC0) == 0x80; }
static void dly(unsigned n){ while (n--) inp(0x80); }              /* ~1us each */
static unsigned long ticks(void){ return *(volatile unsigned long __far *)MK_FP(0x40, 0x6C); }

/* ---- options ------------------------------------------------------------- */
static int o_sock = -1;
static unsigned o_seg = 0xD000;
static int o_seg_forced = 0;  /* /SEG given: all-zero page is the user's call */
static unsigned long o_off = 0, o_len = 0, o_size = 0, o_blk = 0;
static int o_type = 0, o_lanes = 0, o_vpp = -1;
static int o_vdiag = 0;       /* /VDIAG: report reg 0x02 on every Vpp change */
static int o_tile = 0;        /* /TILE: repeat the file to fill the card     */
static int o_yes = 0, o_noerase = 0, o_noverify = 0, o_probe = 0, o_all = 0;
static int o_w8 = 0;          /* /W8: force 8-bit window ops              */
static int o_w16 = 0;         /* /W16: force word-only card handling      */
static int o_ws = -1;         /* /WS n: force n window wait states (0-3)  */
static int cur_ws = 0;        /* wait states currently on the windows     */
static int lane_ok = -1;      /* odd byte via CE2# correct? -1 untested   */
static unsigned char lane_got, lane_want;   /* first mismatch, for INFO   */
static int o_nocrc = 0;       /* /NOCRC: skip CRC-32 on READ              */
static int o_nobuf = 0;       /* /NOBUF: no 0xE8 buffered writes          */
static int use16 = 0;         /* 16-bit data window verified working      */
static int byte_broken = 0;   /* word-only card: byte reads double the even
                                 byte, byte writes all land on the low lane
                                 (card ignores A0) - ALL ops must be words */

/* chip organization behind the socket */
#define ORG_X8   0            /* single byte-wide chip                    */
#define ORG_PAIR 1            /* two x8 chips interleaved on byte lanes   */
#define ORG_X16  2            /* word-organized chip (x16)                */
static int org = ORG_X8;

/* ---- card facts (probe results / overrides) ------------------------------ */
static int ctype = T_UNKNOWN;
static int nlanes = 1;                    /* interleaved byte lanes: 1 or 2  */
static unsigned char id_mfr = 0, id_dev = 0;
#define CARD_REACH 0x4000000UL       /* 82365 window: 14 page bits = 64 MB */
static const char *chip_name = "unknown";
static unsigned long chip_kb = 0;         /* per-chip size, KB (informative) */
static unsigned long blkkb = 0;           /* per-chip erase block, KB        */
static unsigned long blk_bytes = 0;       /* combined erase block, bytes     */
static unsigned long card_size = 0;       /* total card bytes; 0 = unknown   */
static int need_vpp12 = 0;
static unsigned amd_a1 = 0x555, amd_a2 = 0x2AA;
static unsigned long cfi_size = 0, cfi_blk = 0;
static unsigned cfi_bufsz = 0;            /* per-chip write buffer, bytes    */

/* ---- CIS facts ----------------------------------------------------------- */
static int cis_present = 0;
static int cis_dtype = -1, cis_wps = -1, cis_speed = -1;
static unsigned long cis_size = 0;
static int cis_jmfr = -1, cis_jinfo = -1;
static int cis_manf = -1, cis_prod = -1;
static int cis_funcid = -1;   /* CISTPL_FUNCID: 1 = memory card           */
static char cis_vers[128];    /* CISTPL_VERS_1 strings, '|' between them  */

/* ---- what the last run learned, kept for the TUI card panel ------------- */
static int cur_sock = -1;     /* socket the last run used                 */
static unsigned char sock_stat;   /* its status register 0x01             */
static int sock_open = 0;     /* open_socket found a card and mapped it   */
static int cis_read = 0;      /* read_cis ran                             */
static int win_known = 0;     /* detect_w16 ran                           */
static int probed = 0;        /* the chip was asked (probe_card ran)      */
static unsigned pairs_n = 0, pairs_got = 0;   /* pair_check results        */
static unsigned long pairs_map = 0;            /* bit n: pair n answered    */
static int s2p_csr = -1, s2p_wpr = -1;        /* Series 2+ registers seen  */

/* ---- polite two-window socket access ------------------------------------ */
/* Window 0 stays on card address 0 (common memory; flipped to attribute for
 * the CIS read) - AMD unlock cycles and probes go through it. Window 1 pages
 * across the whole card in 16KB steps for bulk data. Both are borrowed from
 * the controller's free (disabled) windows and restored on exit, and only a
 * card we powered up ourselves is powered back down.                         */
static unsigned char sv02, sv03, sv06, svwin[2][6];
static int winreg[2], winbit[2];
static unsigned winseg[2];
static int we_powered, was_io;
static unsigned long cur_pageB;

static void pick2(unsigned char wen, int *a, int *b)
{
    int n, got = 0, pick[2];
    pick[0] = 0; pick[1] = 1;
    for (n = 0; n < 5 && got < 2; n++) if (!(wen & (1 << n))) pick[got++] = n;
    for (n = 0; n < 5 && got < 2; n++) {
        if (got == 1 && pick[0] == n) continue;
        pick[got++] = n;                     /* none free: reuse (restored)  */
    }
    *a = pick[0]; *b = pick[1];
}

static void setwin(int w, unsigned long cardoff, int attr)
{
    unsigned page = (unsigned)(cardoff >> 12);
    unsigned woff = ((page - (winseg[w] >> 8)) & 0x3FFF) | (attr ? 0x4000 : 0);
    wr(winreg[w] + 4, woff & 0xFF);
    wr(winreg[w] + 5, (woff >> 8) & 0xFF);
}

static void initwin(int w)
{
    unsigned start = winseg[w] >> 8, stop = (winseg[w] >> 8) + 3;   /* 16KB */
    int b = winreg[w], i;
    for (i = 0; i < 6; i++) svwin[w][i] = rd(b + i);
    wr(b + 0, start & 0xFF); wr(b + 1, (start >> 8) & 0x3F);
    wr(b + 2, stop  & 0xFF);
    wr(b + 3, ((stop >> 8) & 0x3F) | (cur_ws << 6));
    setwin(w, 0L, 0);
}

/* stop-high bits 7:6 add wait states to the window's 16-bit cycles - slow
 * cards return STALE data on tight back-to-back reads without them */
static void apply_ws(int ws)
{
    int w;
    unsigned stop;
    cur_ws = ws;
    for (w = 0; w < 2; w++) {
        stop = (winseg[w] >> 8) + 3;
        wr(winreg[w] + 3, ((stop >> 8) & 0x3F) | (ws << 6));
    }
    dly(100);
}

static volatile unsigned char __far *wp8(int w, unsigned off)
{ return (volatile unsigned char __far *)MK_FP(winseg[w], off); }

/* byte access anywhere in common memory, paging window 1 as needed */
static volatile unsigned char __far *cmem(unsigned long addr)
{
    unsigned long page = addr & 0xFFFFC000L;
    if (page != cur_pageB) { setwin(1, page, 0); cur_pageB = page; }
    return wp8(1, (unsigned)(addr & 0x3FFFL));
}

/* word access (addr must be even) - only used once use16 is verified */
static volatile unsigned short __far *cmem16(unsigned long addr)
{
    unsigned long page = addr & 0xFFFFC000L;
    if (page != cur_pageB) { setwin(1, page, 0); cur_pageB = page; }
    return (volatile unsigned short __far *)
           MK_FP(winseg[1], (unsigned)(addr & 0x3FFEL));
}

/* flip window 1 between 8-bit and 16-bit data cycles */
static void win1_datasize(int wide)
{
    unsigned start = winseg[1] >> 8;
    wr(winreg[1] + 1, ((start >> 8) & 0x3F) | (wide ? 0x80 : 0x00));
    dly(100);
}

/* Work out how this socket+card combination can be accessed. Read-only.
 * Three outcomes:
 *   use16=1                 word cycles agree with byte cycles: use words
 *                           for speed, bytes stay valid
 *   use16=1, byte_broken=1  WORD-ONLY card (ignores A0): byte reads double
 *                           the even byte - words are the only truth
 *   use16=0                 16-bit window cycles don't work on this socket
 * The classic word-only signature: byte view has every odd byte mirroring
 * its even neighbour while the word view shows real distinct high bytes,
 * and the even bytes agree between the views. /W8 and /W16 override.       */
static void detect_w16(void)
{
    int i, same = 1, doubled = 1, wordable = 0;
    unsigned char b8[64];
    unsigned short w16[32];
    use16 = 0; byte_broken = 0; win_known = 1;
    if (o_w8) return;
    if (o_w16) { win1_datasize(1); use16 = 1; byte_broken = 1; return; }
    for (i = 0; i < 64; i++) b8[i] = *cmem((unsigned long)i);
    win1_datasize(1);
    for (i = 0; i < 32; i++) w16[i] = *cmem16((unsigned long)i * 2);
    /* Byte reads through the 16-bit window: the PCIC drives CE1# alone for
     * an even address and CE2# alone for an odd one - the way a 16-bit host
     * fetches a byte. That is a different path from 8-bit mode (CE1# with
     * A0), which is what the byte view above measured, and a card can honour
     * one and not the other. Only meaningful if the card turns out 16-bit. */
    for (i = 0, lane_ok = 1; i < 32; i++) {
        unsigned char lo = *wp8(1, i * 2), hi = *wp8(1, i * 2 + 1);
        if (lo != (unsigned char)(w16[i] & 0xFF)) {
            lane_ok = 0; lane_got = lo; lane_want = (unsigned char)(w16[i] & 0xFF); break;
        }
        if (hi != (unsigned char)(w16[i] >> 8)) {
            lane_ok = 0; lane_got = hi; lane_want = (unsigned char)(w16[i] >> 8); break;
        }
    }
    for (i = 0; i < 32; i++) {
        if ((unsigned char)(w16[i] & 0xFF) != b8[i * 2] ||
            (unsigned char)(w16[i] >> 8)   != b8[i * 2 + 1]) { same = 0; break; }
    }
    if (same) { use16 = 1; return; }
    for (i = 0; i < 32; i++) {
        if (b8[i * 2] != b8[i * 2 + 1]) { doubled = 0; break; }
        if ((unsigned char)(w16[i] & 0xFF) != b8[i * 2]) { doubled = 0; break; }
    }
    for (i = 0; i < 32; i++)
        if ((unsigned char)(w16[i] & 0xFF) != (unsigned char)(w16[i] >> 8))
            wordable = 1;
    if (doubled && wordable) {
        use16 = 1; byte_broken = 1;
        return;
    }
    win1_datasize(0);
}

/* ---- post-power settle ---------------------------------------------------
 * Attribute AND common memory lag socket power by a HOST-specific time (PC110
 * ~30ms, ThinkPad 235 ~110ms measured), and the PCIC READY bit is no gate: on
 * the 235 it asserts a full tick BEFORE the card reads true. See
 * ~/Projects/pcmcia-cis-ff-bug.md.
 *
 * This matters more here than in a CIS reader. Everything downstream of this
 * point reads the card to make a decision that is then acted on:
 *   - detect_w16() compares byte and word views to choose the write engine;
 *     an un-settled read misclassifies the card's organization.
 *   - save_probe_bytes() snapshots the bytes the live probe is about to
 *     clobber, and restore_probe_bytes() writes them BACK on an SRAM/ROM
 *     card. Snapshot an un-settled window and the restore writes garbage
 *     into the user's card.
 *
 * The gate a CIS reader uses - "byte 0 != FF" - is wrong for this tool: the
 * cards LINGO exists for legitimately read all-FF (erased flash, a blank
 * SRAM card, no CIS at all), so that clause would never pass and every such
 * card would eat the full timeout. Instead:
 *   - require STABILITY: the sampled bytes identical across two reads 20ms
 *     apart. This is the clause that catches the PC110's post-power-cycle
 *     garbage ramp, which is the mode that would corrupt a restore.
 *   - sample attribute AND common memory, so a card with any content
 *     anywhere gives a fast positive settle even when its CIS is blank.
 *   - if everything reads FF, that is indistinguishable from an un-settled
 *     window on this host family, so hold for a floor of SETTLE_FLOOR_MS
 *     (~3x the worst settle measured) and then accept it as genuinely blank.
 * A card with content exits in ~20-40ms; a blank one pays the floor; only a
 * card that never holds still pays the full cap.                            */
#define SETTLE_STEP_MS   20
#define SETTLE_FLOOR_MS  300
#define SETTLE_CAP_MS    5000
static unsigned settle_ms;              /* how long the gate actually took   */
static int      settle_allff;           /* accepted an all-FF (blank?) card  */
static int      settle_allzero;         /* window reads all-00 - see below   */
static int      win_mismatch;           /* the two windows show different    */
                                        /* bytes for the same card page      */
static int      settle_unstable;        /* never held still - reads unsafe   */

static void settle_snap(unsigned char *s)
{
    int k;
    setwin(0, 0L, 1); dly(2000);                     /* attribute space  */
    for (k = 0; k < 4; k++) s[k] = *wp8(0, k * 2);
    setwin(0, 0L, 0); dly(2000);                     /* back to common   */
    for (k = 0; k < 4; k++) s[4 + k] = *wp8(0, k);
}

static void settle_socket(void)
{
    unsigned char a[8], b[8];
    unsigned t, k;
    int allff;
    settle_ms = 0; settle_allff = 0; settle_unstable = 0; settle_allzero = 0;
    win_mismatch = 0;
    settle_snap(a);
    for (t = SETTLE_STEP_MS; t <= SETTLE_CAP_MS; t += SETTLE_STEP_MS) {
        dly(20000);                                  /* ~20ms */
        settle_snap(b);
        for (k = 0; k < 8 && a[k] == b[k]; k++) ;
        if (k == 8) {                                /* held still */
            for (allff = 1, k = 0; k < 8; k++) if (b[k] != 0xFF) { allff = 0; break; }
            if (!allff) break;                       /* real data: settled */
            if (t >= SETTLE_FLOOR_MS) { settle_allff = 1; break; }
        }
        for (k = 0; k < 8; k++) a[k] = b[k];
        settle_unstable = (t >= SETTLE_CAP_MS);
    }
    settle_ms = t;
    /* An erased card reads all-FF and a floating bus reads all-FF, but host
     * RAM reads all-00 - so an all-zero window on a card that is present and
     * READY usually means the window segment is not reaching the card at all,
     * typically because a memory manager has claimed it as UMB. The settle
     * test alone cannot catch this: it asks for "not FF, and stable", and
     * zeros satisfy both instantly. */
    for (settle_allzero = 1, k = 0; k < 8; k++)
        if (b[k] != 0x00) { settle_allzero = 0; break; }
    /* The same card page through both windows must read the same bytes.
     * A window a memory manager has taken as UMB shows RAM instead - an
     * MCB, zeros, leftovers - and the two then disagree. This catches the
     * case the all-zero test cannot: junk in one window, silence in the
     * other, and a dump that is neither.                                 */
    setwin(1, 0L, 0); dly(2000);
    for (k = 0; k < 16; k++)
        if (*wp8(0, k) != *wp8(1, k)) { win_mismatch = 1; break; }
    cur_pageB = 0xFFFFFFFFL;                         /* snap paged window 1 */
}

/* Wait for socket power-good (status bit 0x40). The 82365SL asserts it almost
 * at once, but a CardBus-era bridge ramps Vcc through a soft power switch over
 * hundreds of ms - reading a card before then is reading nothing.            */
static int wait_power_good(void)
{
    int t;
    for (t = 0; t < 50; t++) { dly(10000); if (rd(0x01) & 0x40) return 1; }
    return 0;
}

/* Every socket starts from nothing known about the card.  The command line
 * runs once per process, but the TUI runs many commands in one, and a READ
 * must not size itself from a chip a PROBE found on a card since pulled.   */
static void reset_facts(void)
{
    ctype = T_UNKNOWN; nlanes = 1; org = ORG_X8; id_mfr = id_dev = 0;
    chip_name = "unknown"; chip_kb = 0; blkkb = 0; blk_bytes = 0;
    card_size = 0; need_vpp12 = 0; amd_a1 = 0x555; amd_a2 = 0x2AA;
    cfi_size = 0; cfi_blk = 0; cfi_bufsz = 0;
    use16 = 0; byte_broken = 0; lane_ok = -1; cur_ws = 0;
    settle_ms = 0; settle_allff = 0; settle_allzero = 0;
    win_mismatch = 0; settle_unstable = 0;
    cis_present = 0; cis_dtype = -1; cis_wps = -1; cis_speed = -1;
    cis_size = 0; cis_jmfr = -1; cis_jinfo = -1; cis_manf = -1;
    cis_prod = -1; cis_funcid = -1; cis_vers[0] = 0;
    probed = 0; pairs_n = pairs_got = 0; pairs_map = 0; s2p_csr = s2p_wpr = -1;
    sock_open = 0; cis_read = 0; win_known = 0;
}

static int open_socket(void)
{
    int i, w0, w1;
    reset_facts();
    sock_stat = rd(0x01);
    if ((rd(0x01) & 0x0C) != 0x0C) return 0;         /* no card present     */
    sv02 = rd(0x02); sv03 = rd(0x03); sv06 = rd(0x06);
    was_io = (sv03 & 0x20) != 0;
    we_powered = 0;
    if (!(rd(0x01) & 0x40) && !was_io) {
        wr(0x02, 0x90);                              /* Vcc on, Vpp OFF     */
        if (!wait_power_good()) { wr(0x02, 0x00); return 0; }
        wr(0x03, 0x40); dly(30000);                  /* mem mode, run       */
        we_powered = 1;
    }
    pick2(sv06, &w0, &w1);
    winreg[0] = 0x10 + w0 * 8;  winreg[1] = 0x10 + w1 * 8;
    winbit[0] = 1 << w0;        winbit[1] = 1 << w1;
    winseg[0] = o_seg;          winseg[1] = o_seg + 0x400;
    for (i = 0; i < 2; i++) initwin(i);
    wr(0x06, sv06 | winbit[0] | winbit[1]);
    dly(20000);
    cur_pageB = 0xFFFFFFFFL;
    if (we_powered) settle_socket();
    sock_stat = rd(0x01);                            /* READY after power   */
    sock_open = 1;
    return 1;
}

/* ---- Vpp -----------------------------------------------------------------
 * PCIC reg 0x02 bits 3-2 = Vpp2, bits 1-0 = Vpp1: 00 off, 01 Vcc, 10 12V.
 * The programming supply is asserted ONLY around a program or erase, and only
 * at the voltage that chip wants. Reading, probing and the CIS all run with
 * Vpp off - a tool that has not yet identified the card has no business
 * putting a programming voltage on it. Equally, the 5V case is a real
 * register write now, not an assumption that whoever powered the socket left
 * Vpp at Vcc: on a socket already powered by Card Services it may well be off.
 */
static unsigned char vpp_sav; static int vpp_lvl = -1;   /* -1 = untouched */
static void vpp_set(int volts)
{
    unsigned char f = (volts == 12) ? 0x0A : (volts == 5) ? 0x05 : 0x00;
    if (vpp_lvl < 0) vpp_sav = rd(0x02);             /* first touch: host's */
    if (vpp_lvl == volts) return;
    wr(0x02, (unsigned char)((rd(0x02) & 0xF0) | f));
    vpp_lvl = volts;
    dly(volts ? 30000 : 10000);
    if (o_vdiag) printf("  [vpp] asked %2dV, reg 0x02 = %02X\n", volts, rd(0x02));
}
static void vpp_restore(void)
{
    if (vpp_lvl < 0) return;
    wr(0x02, vpp_sav);
    vpp_lvl = -1; dly(10000);
    if (o_vdiag) printf("  [vpp] restored, reg 0x02 = %02X\n", rd(0x02));
}
/* a status word with the Vpp-low bit set means the rail never arrived */
static void vpp_gripe(long r)
{
    if (r <= 0 || !(r & 0x0808)) return;
    printf("    Vpp did not reach the chip: asked for %dV, reg 0x02 = %02X.\n"
           "    A 12V-only part needs /VPP 12. A socket with no Vpp switch\n"
           "    cannot program at all. /VDIAG traces every Vpp change.\n",
           vpp_lvl, rd(0x02));
}
/* Voltage a program/erase on this card needs: nothing for SRAM. AMD 29F-series
 * parts are single-supply and generate their programming voltage internally -
 * an Am29F017 card was measured programming with Vpp at 0V - but 5V is asked
 * for anyway, since it costs nothing on a part that ignores it and covers the
 * older command-set-compatible parts that do want it. */
static int vpp_want(void)
{
    if (o_vpp >= 0) return o_vpp;                /* /VPP wins, 0 = none */
    if (ctype == T_SRAM) return 0;
    return need_vpp12 ? 12 : 5;
}

/* ---- Intel Series 2+ card registers ---------------------------------------
 * A Series 2+ card (28F016SA chips behind Intel's card ASICs) keeps Intel
 * registers at even attribute addresses from 4100h (datasheet 290491).
 * The Write Protection Register at 4104h powers up as 04h: BLKEN, bit 2,
 * enforces each chip's block lock bits, so a block a router or a cut-off
 * write left locked refuses erase with status B0.  Clearing BLKEN lets
 * every block be erased; the register is put back when LINGO finishes.  */
#define S2P_CSR 0x4100
#define S2P_WPR 0x4104
static int s2p_wpr_saved = -1;

static int s2p_card(void)
{
    if (cis_manf != 0x0089) return 0;
    if (cis_jmfr == 0x89 && cis_jinfo == 0xA0) return 1;
    return id_mfr == 0x89 && id_dev == 0xA0;
}

static unsigned char attr_rd(unsigned a)
{
    unsigned char v;
    setwin(0, (unsigned long)(a & 0xF000U), 1); dly(2000);
    v = *wp8(0, a & 0x0FFFU);
    setwin(0, 0L, 0); dly(2000);
    return v;
}

static void attr_wr(unsigned a, unsigned char v)
{
    setwin(0, (unsigned long)(a & 0xF000U), 1); dly(2000);
    *wp8(0, a & 0x0FFFU) = v; dly(2000);
    setwin(0, 0L, 0); dly(2000);
}

/* A 28F016SA powers up with every block's lock status reading "locked"
 * until Upload Status Bits (97h, D0h) copies in the real lock bits (Intel
 * 290491, table 11 note 2).  Do that on every chip pair, in this power
 * cycle, before anything is erased; report what each pair answers.     */
static void s2p_upload(void)
{
    unsigned long pair = (unsigned long)chip_kb * 1024UL * nlanes, a;
    unsigned n, k = 0;
    if (!use16 || org != ORG_PAIR || !pair || !card_size) return;
    printf("  Series 2+ lock upload:");
    for (a = 0; a < card_size && a < CARD_REACH; a += pair) {
        volatile unsigned short __far *p;
        unsigned short c = 0;
        p = cmem16(a); *p = 0x5050; dly(50);     /* clear status        */
        p = cmem16(a); *p = 0x9797; *p = 0xD0D0;
        for (n = 0; n < 60000U; n++) {
            *p = 0x7070; c = *p;
            if ((c & 0x8080) == 0x8080) break;
        }
        *p = 0xFFFF; dly(50);
        if (++k <= 10) printf(" %04X", c);       /* one 80-column line  */
        else if (k == 11) printf(" +");
    }
    printf("\n");
}

/* Which chip pairs exist?  A card can carry fewer chips than its CIS
 * claims (Cisco sold Series 2+ 16 MB cards with the 20 MB CIS), and a
 * read cannot tell blank chips from empty address space - both read FF.
 * On any Intel card built as byte-lane pairs (Series 2: 28F008SA, 2 MB a
 * pair; Series 2+: 28F016SA, 4 MB) Read ID answers 8989 from a pair that
 * is there and FFFF from nothing.  ID commands only: INFO runs this under
 * /PROBE.                                                                */
static void pair_check(void)
{
    unsigned long pair = (unsigned long)chip_kb * 1024UL * nlanes, a;
    unsigned n = 0, got = 0;
    if (ctype != T_INTEL || !use16 || org != ORG_PAIR || !pair || !card_size)
        return;
    printf("    pair IDs, %luK each:", pair >> 10);
    for (a = 0; a < card_size && a < CARD_REACH; a += pair) {
        volatile unsigned short __far *p;
        unsigned short w;
        p = cmem16(a); *p = 0x5050; *p = 0x9090; dly(50);
        w = *p;
        *p = 0xFFFF; dly(50);
        n++;
        if (w == 0x8989) { got++; if (n <= 32) pairs_map |= 1UL << (n - 1); }
        if (n <= 10) printf(" %04X", w);
        else if (n == 11) printf(" +");
    }
    printf("\n    %u of %u chip pairs answer = %luK of %luK\n",
           got, n, (pair >> 10) * got, card_size >> 10);
    pairs_n = n; pairs_got = got;
}

static void s2p_unlock(void)
{
    unsigned char w;
    if (!s2p_card()) return;
    w = attr_rd(S2P_WPR);
    if (w & 0xF8) return;                        /* not the register known */
    if (w & 0x07) {
        s2p_wpr_saved = w;
        attr_wr(S2P_WPR, 0x00);
        printf("  Series 2+: block locks overridden for this run"
               " (WPR %02X -> %02X)\n", w, attr_rd(S2P_WPR));
    }
    s2p_upload();
}

static void s2p_restore(void)
{
    if (s2p_wpr_saved < 0) return;
    attr_wr(S2P_WPR, (unsigned char)s2p_wpr_saved);
    s2p_wpr_saved = -1;
}

static void close_socket(void)
{
    int i, j;
    vpp_restore();                                   /* Vpp down first      */
    s2p_restore();                                   /* card registers back */
    for (i = 0; i < 2; i++) for (j = 0; j < 6; j++) wr(winreg[i] + j, svwin[i][j]);
    wr(0x06, sv06);
    if (we_powered) { wr(0x03, sv03); wr(0x02, sv02); }
}

static int wait_ready(void)
{
    unsigned n;
    for (n = 0; n < 60000U; n++) {
        if (rd(0x01) & 0x20) return 1;
        dly(50);
    }
    return 0;
}

/* ---- CIS ----------------------------------------------------------------- */
static unsigned char cisbuf[512];

static void read_cis(void)
{
    unsigned i;
    cis_read = 1;
    setwin(0, 0L, 1); dly(5000);                     /* attribute space     */
    for (i = 0; i < sizeof(cisbuf); i++) cisbuf[i] = *wp8(0, i * 2);
    setwin(0, 0L, 0); dly(5000);                     /* back to common      */
}

static void parse_device_tuple(unsigned char *b, int n)
{
    int p = 0;
    while (p < n) {
        int info = b[p++], code, units;
        if (info == 0xFF) break;
        if (cis_dtype < 0) {
            cis_dtype = (info >> 4) & 0x0F;
            cis_wps   = (info >> 3) & 1;
            cis_speed = info & 7;
        }
        if ((info & 7) == 7) {                       /* extended speed      */
            while (p < n && (b[p] & 0x80)) p++;
            p++;
        }
        if (p >= n) break;
        code  = b[p] & 7;
        units = ((b[p] >> 3) & 0x1F) + 1;
        p++;
        if (code < 7) cis_size += (512UL << (2 * code)) * units;
    }
}

/* A label and a long value inside 79 columns: break at a '|' or a space
 * where one falls in the second half of the line, indent what follows.   */
static void print_wrapped(const char *label, const char *s)
{
    int lw = (int)strlen(label), w = 79 - lw, n;
    printf("%s", label);
    for (;;) {
        n = (int)strlen(s);
        if (n <= w) { printf("%s\n", s); return; }
        n = w;
        while (n > w / 2 && s[n - 1] != '|' && s[n - 1] != ' ') n--;
        if (n <= w / 2) n = w;
        printf("%.*s\n%*s", n, s, lw, "");
        s += n;
    }
}

static void parse_cis(int show)
{
    static const char *dt[8] = { "NULL","ROM","OTPROM","EPROM",
                                 "EEPROM","FLASH","SRAM","DRAM" };
    static const char *sp[8] = { "none","250ns","200ns","150ns",
                                 "100ns","?","?","ext" };
    int off = 0, guard = 0;
    cis_present = 0; cis_dtype = -1; cis_wps = -1; cis_speed = -1;
    cis_size = 0; cis_jmfr = -1; cis_jinfo = -1; cis_manf = -1; cis_prod = -1;
    cis_funcid = -1; cis_vers[0] = 0;
    for (;;) {
        int code, link, i;
        unsigned char body[254];
        if (off + 2 > (int)sizeof(cisbuf)) break;    /* header must fit    */
        code = cisbuf[off];
        if (code == 0xFF) break;
        if (code == 0x00) { off++; if (++guard > 256) break; continue; }
        link = cisbuf[off + 1];
        if (link == 0xFF) break;
        if (off + 2 + link > (int)sizeof(cisbuf)) break; /* body cut short  */
        for (i = 0; i < link; i++) body[i] = cisbuf[off + 2 + i];
        cis_present = 1;
        switch (code) {
        case 0x01:                                   /* CISTPL_DEVICE       */
            parse_device_tuple(body, link);
            break;
        case 0x18:                                   /* CISTPL_JEDEC_C      */
            if (link >= 2) { cis_jmfr = body[0]; cis_jinfo = body[1]; }
            break;
        case 0x20:                                   /* CISTPL_MANFID       */
            if (link >= 4) {
                cis_manf = body[1] << 8 | body[0];
                cis_prod = body[3] << 8 | body[2];
            }
            break;
        case 0x21:                                   /* CISTPL_FUNCID       */
            if (link >= 1) cis_funcid = body[0];
            break;
        case 0x15:                                   /* CISTPL_VERS_1       */
            {
                int k = 0;
                for (i = 2; i < link && k < (int)sizeof(cis_vers) - 1; i++) {
                    unsigned char c = body[i];
                    if (c == 0xFF) break;
                    cis_vers[k++] = c ? ((c < 0x20 || c > 0x7E) ? '.' : c) : '|';
                }
                while (k && cis_vers[k - 1] == '|') k--;
                cis_vers[k] = 0;
            }
            break;
        default:
            break;
        }
        off += link + 2;
    }
    if (!show) return;
    if (!cis_present) {
        printf("    CIS: none/blank (fresh flash card? use /SIZE for full ops)\n");
        return;
    }
    if (cis_vers[0]) print_wrapped("    VERS_1: ", cis_vers);
    if (cis_manf >= 0) printf("    MANFID: %04X / %04X\n", cis_manf, cis_prod);
    if (cis_dtype >= 0)
        printf("    DEVICE: %s, speed %s, WPS=%d, size %luK\n",
               dt[cis_dtype & 7], sp[cis_speed & 7], cis_wps, cis_size >> 10);
    if (cis_jmfr >= 0)
        printf("    JEDEC: mfr 0x%02X info 0x%02X\n", cis_jmfr, cis_jinfo);
    if (s2p_card()) {
        unsigned char c = attr_rd(S2P_CSR), w = attr_rd(S2P_WPR);
        printf("    Series 2+: status %02X, write protect %02X (block locks %s)\n",
               c, w, (w & 0x04) ? "enforced" : "off");
        s2p_csr = c; s2p_wpr = w;
    }
}

/* ---- chip table ----------------------------------------------------------- */
struct devrec {
    unsigned char mfr, dev;
    const char *name;
    unsigned kb, blk;                                /* per chip, KB        */
    unsigned char kind;                              /* T_INTEL/T_AMD/...   */
    unsigned char vpp12;
};
static struct devrec devtab[] = {
    { 0x89, 0xA2, "Intel 28F008SA",    1024, 64, T_INTEL,   1 },
    { 0xB0, 0xA2, "Sharp LH28F008SA",  1024, 64, T_INTEL,   1 },
    { 0x89, 0xA0, "Intel 28F016SA",    2048, 64, T_INTEL,   1 },  /* 12V; SV takes 12V too */
    { 0x89, 0xA6, "Intel 28F008-S",    1024, 64, T_INTEL,   0 },
    { 0x89, 0x14, "Intel 28F016S5",    2048, 64, T_INTEL,   0 },
    { 0x89, 0xB4, "Intel 28F010",       128,  0, T_SERIES1, 1 },
    { 0x89, 0xBD, "Intel 28F020",       256,  0, T_SERIES1, 1 },
    { 0x01, 0xA4, "AMD Am29F040",       512, 64, T_AMD,     0 },
    { 0x04, 0xA4, "Fujitsu MBM29F040",  512, 64, T_AMD,     0 },
    { 0x01, 0xD5, "AMD Am29F080",      1024, 64, T_AMD,     0 },
    { 0x01, 0xAD, "AMD Am29F016",      2048, 64, T_AMD,     0 },
    { 0x01, 0x3D, "AMD Am29F017",      2048, 64, T_AMD,     0 },
    { 0x20, 0xE2, "ST M29F040",         512, 64, T_AMD,     0 },
    { 0, 0, NULL, 0, 0, 0, 0 }
};

static struct devrec *lookup_dev(unsigned char m, unsigned char d)
{
    int i;
    for (i = 0; devtab[i].name; i++)
        if (devtab[i].mfr == m && devtab[i].dev == d) return &devtab[i];
    return NULL;
}

/* ---- live probe ----------------------------------------------------------- */
/* every common-memory address a probe may WRITE is saved first and restored
 * afterwards unless the card turned out to be command-set flash (where the
 * writes were commands, not data)                                            */
static unsigned short savlist[] = {
    0, 1, 2, 3, 0x55, 0x56, 0xAA, 0xAB, 0x154, 0x155,
    0x2AA, 0x2AB, 0x554, 0x555, 0x556, 0xAAA, 0xAAB, 0xAAC,
    0x1554, 0x1555
};
#define NSAV (sizeof(savlist) / sizeof(savlist[0]))
static unsigned char savbytes[NSAV];

static void save_probe_bytes(void)
{
    unsigned i;
    for (i = 0; i < NSAV; i++) savbytes[i] = *wp8(0, savlist[i]);
}

static void restore_probe_bytes(void)
{
    unsigned i;
    for (i = 0; i < NSAV; i++) {
        volatile unsigned char __far *p = wp8(0, savlist[i]);
        if (*p != savbytes[i]) *p = savbytes[i];
    }
}

static int try_intel(int force)
{
    unsigned char m0, m1, d0, d1;
    *wp8(0, 0) = 0xFF; *wp8(0, 1) = 0xFF; dly(100);
    *wp8(0, 0) = 0x90; *wp8(0, 1) = 0x90; dly(100);
    m0 = *wp8(0, 0); m1 = *wp8(0, 1);
    d0 = *wp8(0, 2); d1 = *wp8(0, 3);
    *wp8(0, 0) = 0xFF; *wp8(0, 1) = 0xFF; dly(100);
    if (!force && m0 != 0x89 && m0 != 0xB0) return 0;
    if (m0 == m1 && d0 == d1) { nlanes = 2; id_mfr = m0; id_dev = d0; }
    else                      { nlanes = 1; id_mfr = m0; id_dev = m1; }
    if (o_lanes) nlanes = o_lanes;
    org = (nlanes == 2) ? ORG_PAIR : ORG_X8;
    return 1;
}

static int amd_mfr_ok(unsigned char m)
{
    return m == 0x01 || m == 0x04 || m == 0x20 || m == 0x1F ||
           m == 0xC2 || m == 0xBF || m == 0x98;
}

static int try_amd(int force)
{
    /* variants: x8 chips (555/2AA), x16 chips in byte mode (AAA/555),
     * each singly and as an interleaved pair                                */
    static unsigned va1[4]  = { 0x555, 0xAAA, 0x555, 0xAAA };
    static unsigned va2[4]  = { 0x2AA, 0x555, 0x2AA, 0x555 };
    static int      vln[4]  = { 1, 1, 2, 2 };
    static int      vdo[4]  = { 1, 2, 1, 2 };        /* dev-id byte offset  */
    int v, lane;
    for (v = 0; v < 4; v++) {
        int sh = (vln[v] == 2) ? 1 : 0, ok = 1;
        unsigned char m[2], d[2];
        if (o_lanes && vln[v] != o_lanes) continue;
        m[1] = 0; d[1] = 0;
        for (lane = 0; lane < vln[v]; lane++) {
            *wp8(0, lane) = 0xF0; dly(50);
            *wp8(0, (va1[v] << sh) | lane) = 0xAA;
            *wp8(0, (va2[v] << sh) | lane) = 0x55;
            *wp8(0, (va1[v] << sh) | lane) = 0x90; dly(50);
            m[lane] = *wp8(0, (0 << sh) | lane);
            d[lane] = *wp8(0, (unsigned)(vdo[v] << sh) | lane);
            *wp8(0, lane) = 0xF0; dly(50);
        }
        if (!force) {
            if (!amd_mfr_ok(m[0])) ok = 0;
            if (vln[v] == 2 && m[1] != m[0]) ok = 0;
        }
        if (ok) {
            amd_a1 = va1[v]; amd_a2 = va2[v];
            nlanes = vln[v]; id_mfr = m[0]; id_dev = d[0];
            org = (nlanes == 2) ? ORG_PAIR : ORG_X8;
            return 1;
        }
    }
    if (force) {                                     /* /TYPE AMD, no match */
        amd_a1 = 0x555; amd_a2 = 0x2AA;
        nlanes = o_lanes ? o_lanes : 1;
        return 1;
    }
    return 0;
}

static int try_sram(void)
{
    static unsigned tst[2] = { 0, 0x2AB };
    int i;
    for (i = 0; i < 2; i++) {
        volatile unsigned char __far *p = wp8(0, tst[i]);
        unsigned char b = *p, x = (unsigned char)~b;
        *p = x; dly(10);
        if (*p != x) return 0;
        *p = b; dly(10);
        if (*p != b) return 0;
    }
    return 1;
}

/* word-cycle probes: valid for x8 pairs AND x16 word-organized chips, and
 * the only correct probes on a word-only (A0-ignoring) card. The ID word
 * tells the organization apart: a pair mirrors the mfr on both lanes
 * (0x8989), an x16 chip returns 0x0089.                                    */
static int try_intel_w(int force)
{
    volatile unsigned short __far *p = cmem16(0L);
    unsigned short w0, w1;
    p[0] = 0xFFFF; p[1] = 0xFFFF; dly(100);
    p[0] = 0x9090; p[1] = 0x9090; dly(100);
    w0 = p[0]; w1 = p[1];
    p[0] = 0xFFFF; p[1] = 0xFFFF; dly(100);
    if (!force && (w0 & 0xFF) != 0x89 && (w0 & 0xFF) != 0xB0) return 0;
    id_mfr = (unsigned char)(w0 & 0xFF);
    if ((w0 >> 8) == (w0 & 0xFF)) {
        org = ORG_PAIR; nlanes = 2;                  /* mfr on both lanes    */
        id_dev = (unsigned char)(w1 & 0xFF);
    } else if ((w0 >> 8) == 0) {
        org = ORG_X16; nlanes = 1;                   /* x16: mfr word 0089   */
        id_dev = (unsigned char)(w1 & 0xFF);
    } else {
        org = ORG_X8; nlanes = 1;                    /* single x8: dev rides */
        id_dev = (unsigned char)(w0 >> 8);           /* the odd byte cycle   */
    }
    if (o_lanes == 2) { org = ORG_PAIR; nlanes = 2; }
    if (o_lanes == 1 && org == ORG_PAIR) { org = ORG_X8; nlanes = 1; }
    return 1;
}

/* AMD identification through 16-bit cycles: an x8 pair answers the unlock
 * with the manufacturer on both lanes (0101), a single x16 chip with it on
 * the low lane only (0001).  This is the only path that reaches the chips
 * on a card whose controller drops A0 on 8-bit cycles.                   */
static int try_amd_w(int force)
{
    unsigned short w0, w1;
    *cmem16(0L) = 0xF0F0; dly(50);
    *cmem16(0x555UL * 2) = 0xAAAA;
    *cmem16(0x2AAUL * 2) = 0x5555;
    *cmem16(0x555UL * 2) = 0x9090; dly(50);
    w0 = *cmem16(0L); w1 = *cmem16(2L);
    *cmem16(0L) = 0xF0F0; dly(50);
    if (!force && !amd_mfr_ok((unsigned char)(w0 & 0xFF))) return 0;
    id_mfr = (unsigned char)(w0 & 0xFF);
    if ((w0 >> 8) == (w0 & 0xFF)) {
        org = ORG_PAIR; nlanes = 2; id_dev = (unsigned char)(w1 & 0xFF);
    } else {
        org = ORG_X16; nlanes = 1; id_dev = (unsigned char)(w1 & 0xFF);
    }
    amd_a1 = 0x555; amd_a2 = 0x2AA;
    return 1;
}

static int try_cfi_w(void)
{
    unsigned short q, r, y;
    *cmem16(0x55UL * 2) = 0x9898; dly(50);
    q = *cmem16(0x10UL * 2); r = *cmem16(0x11UL * 2); y = *cmem16(0x12UL * 2);
    if ((q & 0xFF) == 'Q' && (r & 0xFF) == 'R' && (y & 0xFF) == 'Y') {
        unsigned char n27 = (unsigned char)(*cmem16(0x27UL * 2) & 0xFF);
        unsigned long zl = *cmem16(0x2FUL * 2) & 0xFF;
        unsigned long zh = *cmem16(0x30UL * 2) & 0xFF;
        unsigned char alg = (unsigned char)(*cmem16(0x13UL * 2) & 0xFF);
        unsigned char bl  = (unsigned char)(*cmem16(0x2AUL * 2) & 0xFF);
        cfi_size = (n27 && n27 < 27) ? (1UL << n27) : 0;
        cfi_blk  = ((zh << 8) | zl) * 256UL;
        cfi_bufsz = (bl && bl < 8) ? (1U << bl) : 0;
        if (cfi_bufsz > 32) cfi_bufsz = 32;
        *cmem16(0L) = 0xFFFF; dly(20);
        if (ctype != T_INTEL) { *cmem16(0L) = 0xF0F0; dly(20); }
        if (ctype == T_UNKNOWN) {
            if (alg == 1 || alg == 3) ctype = T_INTEL;
            else if (alg == 2)        ctype = T_AMD;
        }
        return 1;
    }
    *cmem16(0L) = 0xFFFF; dly(20);
    if (ctype != T_INTEL) { *cmem16(0L) = 0xF0F0; dly(20); }
    return 0;
}

static int try_cfi(void)
{
    static unsigned strides[3] = { 1, 2, 4 };
    int si;
    for (si = 0; si < 3; si++) {
        unsigned s = strides[si];
        *wp8(0, 0x55 * s) = 0x98; dly(50);
        if (*wp8(0, 0x10 * s) == 'Q' && *wp8(0, 0x11 * s) == 'R' &&
            *wp8(0, 0x12 * s) == 'Y') {
            unsigned char n27 = *wp8(0, 0x27 * s);
            unsigned long zl = *wp8(0, 0x2F * s), zh = *wp8(0, 0x30 * s);
            unsigned char alg = *wp8(0, 0x13 * s);
            unsigned char bl  = *wp8(0, 0x2A * s);
            cfi_size = (n27 && n27 < 27) ? (1UL << n27) : 0;
            cfi_blk  = ((zh << 8) | zl) * 256UL;
            cfi_bufsz = (bl && bl < 8) ? (1U << bl) : 0;
            if (cfi_bufsz > 32) cfi_bufsz = 32;
            *wp8(0, 0) = 0xFF; dly(20);
            if (ctype != T_INTEL) { *wp8(0, 0) = 0xF0; dly(20); }
            if (ctype == T_UNKNOWN) {
                if (alg == 1 || alg == 3) ctype = T_INTEL;
                else if (alg == 2)        ctype = T_AMD;
            }
            return 1;
        }
        *wp8(0, 0) = 0xFF; dly(20);
        if (ctype != T_INTEL) { *wp8(0, 0) = 0xF0; dly(20); }
    }
    return 0;
}

static void resolve_geom(void)
{
    struct devrec *t = lookup_dev(id_mfr, id_dev);
    if (t) {
        chip_name = t->name; chip_kb = t->kb; blkkb = t->blk;
        need_vpp12 = t->vpp12;
        if (t->kind == T_SERIES1) ctype = T_SERIES1;
        else if (ctype == T_UNKNOWN) ctype = t->kind;
    } else if (ctype == T_INTEL || ctype == T_AMD) {
        chip_name = "unknown chip"; blkkb = 64;      /* common default      */
    }
    if (cfi_size && !chip_kb) chip_kb = cfi_size >> 10;
    if (cfi_blk) blkkb = cfi_blk >> 10;
    blk_bytes = o_blk ? o_blk : blkkb * 1024UL * nlanes;
    if (o_size)              card_size = o_size;
    else if (cis_size)       card_size = cis_size;
    else if (chip_kb)        card_size = chip_kb * 1024UL * nlanes;
    if (o_vpp > 0) need_vpp12 = (o_vpp == 12);
}

static void probe_card(void)
{
    /* fresh state per socket */
    ctype = T_UNKNOWN; nlanes = 1; id_mfr = id_dev = 0;
    chip_name = "unknown"; chip_kb = 0; blkkb = 0;
    cfi_size = 0; cfi_blk = 0; cfi_bufsz = 0; need_vpp12 = 0;
    amd_a1 = 0x555; amd_a2 = 0x2AA;
    probed = 1;

    if (rd(0x01) & 0x10) {
        /* WP switch on: card ignores all writes, so a live (write-based)
         * probe can't work - fall back to what the CIS says */
        printf("    (WP switch on: the probe works by writing ID commands,\n"
               "     which a write-protected card ignores - using the CIS)\n");
        if      (cis_dtype == 6) ctype = T_SRAM;
        else if (cis_dtype == 5) ctype = T_UNKNOWN;  /* flash, chip unknown */
        else                     ctype = T_ROM;
        resolve_geom();
        return;
    }

    save_probe_bytes();
    if (o_type == T_SRAM) {
        ctype = T_SRAM;
    } else if (o_type == T_INTEL) {
        ctype = T_INTEL;
        if (use16) try_intel_w(1); else try_intel(1);
    } else if (o_type == T_AMD) {
        ctype = T_AMD;
        if (use16 && try_amd_w(0)) ; else if (!byte_broken) try_amd(1);
        else try_amd_w(1);
    } else {
        if (cis_dtype == 6 && !byte_broken && try_sram()) ctype = T_SRAM;
        if (ctype == T_UNKNOWN) {
            if (use16) { if (try_intel_w(0)) ctype = T_INTEL; }
            else       { if (try_intel(0))   ctype = T_INTEL; }
        }
        if (ctype == T_UNKNOWN && !byte_broken && try_amd(0)) ctype = T_AMD;
        if (ctype == T_UNKNOWN && use16 && try_amd_w(0)) ctype = T_AMD;
        if (ctype == T_UNKNOWN) {
            if (use16) { if (!try_cfi_w() && !byte_broken) try_cfi(); }
            else try_cfi();
        }
        if (ctype == T_UNKNOWN && !byte_broken && try_sram()) ctype = T_SRAM;
        if (ctype == T_UNKNOWN) {
            unsigned char a = *wp8(0, 0), b;
            dly(100); b = *wp8(0, 0);
            if (a == b) ctype = T_ROM;
        }
    }
    if ((ctype == T_INTEL || ctype == T_AMD) && !cfi_size) {
        if (use16 && org != ORG_X8) { if (!try_cfi_w() && !byte_broken) try_cfi(); }
        else try_cfi();
    }
    if ((ctype == T_SRAM || ctype == T_ROM || ctype == T_UNKNOWN) && !byte_broken)
        restore_probe_bytes();
    resolve_geom();
}

/* a card whose CIS declares a non-memory function (or a zero-size memory
 * device) maps its function hardware where we expect storage - probing or
 * writing it pokes unknown registers, so both are refused without /TYPE  */
static int io_card(void)
{
    if (cis_funcid > 1) return 1;                    /* serial, disk, ...    */
    if (cis_funcid < 0 && cis_dtype >= 0 && cis_size == 0) return 1;
    return 0;
}

static const char *funcid_name(int f)
{
    static const char *n[9] = { "multi-function","memory","serial/modem",
        "parallel","fixed disk","video","network","AIMS","SCSI" };
    return (f >= 0 && f <= 8) ? n[f] : "?";
}

static const char *type_name(int t)
{
    switch (t) {
    case T_SRAM:    return "SRAM";
    case T_INTEL:   return "Intel-CUI flash";
    case T_AMD:     return "AMD-style flash";
    case T_ROM:     return "ROM / write-ignoring";
    case T_SERIES1: return "Intel Series 1 flash (pre-CUI)";
    default:        return "unknown";
    }
}

static const char *orgname(void)
{
    if (org == ORG_PAIR) return "x8 pair";
    if (org == ORG_X16)  return "x16 word";
    return "x8";
}

static void show_probe(void)
{
    static const char ind[] = "           ";        /* under the PROBE text */
    int flash = (ctype == T_INTEL || ctype == T_AMD || ctype == T_SERIES1);
    int more = 0;
    printf("    PROBE: %s", type_name(ctype));
    if (flash)
        printf(", id %02X/%02X = %s %s", id_mfr, id_dev, chip_name, orgname());
    printf("\n");
    if (flash && blk_bytes) { printf("%sblock %luK", ind, blk_bytes >> 10); more = 1; }
    if (ctype == T_INTEL) {
        printf("%sVpp %s", more ? ", " : ind, need_vpp12 ? "12V" : "5V");
        more = 1;
    }
    if (cfi_size) {
        printf("%sCFI chip %luK blk %luK", more ? ", " : ind,
               cfi_size >> 10, cfi_blk >> 10);
        if (cfi_bufsz) printf(" buf %u", cfi_bufsz);
        more = 1;
    }
    if (more) printf("\n");
    if (card_size) printf("    SIZE: %luK%s\n", card_size >> 10,
                          (!o_size && !cis_size) ? " (from chip id - multi-bank cards may be larger)" : "");
    else printf("    SIZE: unknown - pass /SIZE or /LEN for full-card ops\n");
    if (ctype == T_SERIES1)
        printf("    NOTE: 28F010/020 need the old program/erase-verify algorithm - read-only for now\n");
}

/* ---- flash primitives ----------------------------------------------------- */

static long intel_prog(unsigned long addr, unsigned char val)
{
    volatile unsigned char __far *p = cmem(addr);
    unsigned n; unsigned char sr = 0;
    *p = 0x40; *p = val;
    for (n = 0; n < 60000U; n++) { sr = *p; if (sr & 0x80) break; }
    if (!(sr & 0x80)) return -1;                     /* timeout             */
    if (sr & 0x18) return (long)sr;                  /* prog fail / Vpp low */
    return 0;
}

static long intel_erase_blk(unsigned long baddr)
{
    int l;
    for (l = 0; l < nlanes; l++) {
        volatile unsigned char __far *p = cmem(baddr + l);
        unsigned long t0 = ticks(); unsigned char sr;
        *p = 0x50;                                   /* stale error bits    */
        *p = 0x20; *p = 0xD0;
        for (;;) {
            sr = *p;
            if (sr & 0x80) break;
            if (ticks() - t0 > 728UL) { *p = 0x50; *p = 0xFF; return -1; }  /* ~40s */
        }
        *p = 0x50; *p = 0xFF;
        if (sr & 0x28) return sr;                    /* erase fail / Vpp    */
    }
    return 0;
}

/* -- wide (16-bit window) Intel fast paths: one word cycle commands a whole
 *    x8 pair (program/erase overlapping) or a word-organized x16 chip ----- */

/* status masks: a pair answers on both byte lanes, an x16 chip on the low
 * byte only (high byte undefined on status reads) */
static unsigned srdy(void)  { return (org == ORG_X16) ? 0x0080U : 0x8080U; }
static unsigned seprog(void){ return (org == ORG_X16) ? 0x0038U : 0x3838U; }
static unsigned serase(void){ return (org == ORG_X16) ? 0x0028U : 0x2828U; }
/* write-buffer count: pair = per-chip BYTES-1 on each lane; x16 = WORDS-1 */
static unsigned short countw(unsigned words)
{
    unsigned c = words - 1;
    return (org == ORG_X16) ? (unsigned short)c
                            : (unsigned short)((c << 8) | c);
}

static long intel_progw(unsigned long addr, unsigned val16)
{
    volatile unsigned short __far *p = cmem16(addr);
    unsigned n, sr = 0, rdy = srdy();
    *p = 0x4040; *p = val16;
    for (n = 0; n < 60000U; n++) { sr = *p; if ((sr & rdy) == rdy) break; }
    if ((sr & rdy) != rdy) return -1;
    if (sr & seprog()) return (long)sr;              /* fail/Vpp             */
    return 0;
}

static long intel_erase_blkw(unsigned long baddr)
{
    volatile unsigned short __far *p = cmem16(baddr);
    unsigned long t0 = ticks();
    unsigned sr, rdy = srdy();
    *p = 0x5050;                                     /* stale error bits    */
    *p = 0x2020; *p = 0xD0D0;
    for (;;) {
        sr = *p;
        if ((sr & rdy) == rdy) break;
        if (ticks() - t0 > 728UL) { *p = 0x5050; *p = 0xFFFF; return -1; }
    }
    *p = 0x5050; *p = 0xFFFF;
    if (sr & serase()) return (long)sr;
    return 0;
}

/* program one byte through the word engine: partner byte rides along as
 * 0xFF (programming 0xFF clears no bits, so it is untouched) */
static long intel_progw_byte(unsigned long addr, unsigned char val)
{
    unsigned w = (addr & 1) ? (((unsigned)val << 8) | 0x00FF)
                            : (0xFF00 | val);
    return intel_progw(addr & ~1UL, w);
}

static int wide_ok(void)                             /* word engine usable?  */
{
    return use16 && (ctype == T_INTEL || ctype == T_AMD) &&
           (org == ORG_PAIR || org == ORG_X16) && (o_off & 1) == 0;
}

/* buffered word write ('write to buffer', 0xE8): cnt words (<=32) starting
 * at even 64-aligned addr, never crossing an erase block; both chips' write
 * buffers load in parallel and program as ONE internal operation each -
 * an order of magnitude faster than per-byte programming on 5V silicon.
 * Returns -3 if the chip never offers a buffer (caller falls back).       */
static long intel_bufw(unsigned long addr, unsigned short *src, unsigned cnt)
{
    volatile unsigned short __far *p = cmem16(addr);
    unsigned n, sr = 0, rdy = srdy();
    unsigned short cw = countw(cnt);
    for (n = 0; n < 60000U; n++) {
        *p = 0xE8E8; sr = *p;
        if ((sr & rdy) == rdy) break;
    }
    if ((sr & rdy) != rdy) { *p = 0x5050; *p = 0xFFFF; return -3; }
    *p = cw;
    for (n = 0; n < cnt; n++) p[n] = src[n];
    *p = 0xD0D0;
    for (n = 0; n < 60000U; n++) { sr = *p; if ((sr & rdy) == rdy) break; }
    if ((sr & rdy) != rdy) return -1;
    if (sr & seprog()) return (long)sr;              /* prog/erase/Vpp bits  */
    return 0;
}

static void amd_cmd(int lane, unsigned char c)
{
    int sh = (nlanes == 2) ? 1 : 0;
    *wp8(0, (amd_a1 << sh) | lane) = 0xAA;
    *wp8(0, (amd_a2 << sh) | lane) = 0x55;
    *wp8(0, (amd_a1 << sh) | lane) = c;
}

static long amd_prog(unsigned long addr, unsigned char val)
{
    volatile unsigned char __far *p;
    unsigned n; unsigned char r;
    int lane = (nlanes == 2) ? (int)(addr & 1) : 0;
    amd_cmd(lane, 0xA0);
    p = cmem(addr); *p = val;
    for (n = 0; n < 60000U; n++) {
        r = *p;
        if (r == val) return 0;
        if (((r ^ val) & 0x80) && (r & 0x20)) {      /* DQ5: over time      */
            r = *p;
            if (r == val) return 0;
            return -2;
        }
    }
    return -1;
}

static long amd_erase_blk(unsigned long baddr)
{
    int lane, sh = (nlanes == 2) ? 1 : 0;
    for (lane = 0; lane < nlanes; lane++) {
        volatile unsigned char __far *p;
        unsigned long t0;
        amd_cmd(lane, 0x80);
        *wp8(0, (amd_a1 << sh) | lane) = 0xAA;
        *wp8(0, (amd_a2 << sh) | lane) = 0x55;
        p = cmem(baddr + lane); *p = 0x30;
        t0 = ticks();
        for (;;) {
            unsigned char r = *p;
            if (r == 0xFF) break;
            if (r & 0x20) {                          /* DQ5: recheck once   */
                r = *p;
                if (r == 0xFF) break;
                *wp8(0, lane) = 0xF0;
                return -2;
            }
            if (ticks() - t0 > 728UL) { *wp8(0, lane) = 0xF0; return -1; }
        }
    }
    return 0;
}

/* ---- AMD word engine: both lanes get the same command, the poll reads the
 * real word.  On a card whose controller serves the even byte for every
 * 8-bit read, the byte engine's DQ7 poll on the odd lane watches the wrong
 * chip - a word poll cannot be fooled that way.                          */
static void amd_cmd_w(unsigned short c)
{
    unsigned short u = (org == ORG_X16) ? 0x00AA : 0xAAAA;
    unsigned short v = (org == ORG_X16) ? 0x0055 : 0x5555;
    *cmem16(0x555UL * 2) = u;
    *cmem16(0x2AAUL * 2) = v;
    *cmem16(0x555UL * 2) = c;
}

static long amd_progw(unsigned long addr, unsigned short val)
{
    volatile unsigned short __far *p;
    unsigned n; unsigned short r, dq5 = (org == ORG_X16) ? 0x0020 : 0x2020;
    amd_cmd_w((org == ORG_X16) ? 0x00A0 : 0xA0A0);
    p = cmem16(addr);                                /* AFTER the unlock: it
                                                      * repages the window  */
    *p = val;
    for (n = 0; n < 60000U; n++) {
        r = *p;
        if (r == val) return 0;
        {
            unsigned short mis = (unsigned short)((r ^ val) & 0x8080);
            if (r & dq5 & (mis >> 2)) {              /* that lane timed out */
                r = *p;
                if (r == val) return 0;
                *cmem16(addr) = 0xF0F0;
                return 0x10000L | r;
            }
        }
    }
    return -1;
}

static long amd_progw_byte(unsigned long addr, unsigned char val)
{
    unsigned short w = (addr & 1) ? (unsigned short)(((unsigned)val << 8) | 0x00FF)
                                  : (unsigned short)(0xFF00 | val);
    return amd_progw(addr & ~1UL, w);
}

static long amd_erase_blkw(unsigned long baddr)
{
    volatile unsigned short __far *p;
    unsigned long t0; unsigned short r, dq5 = (org == ORG_X16) ? 0x0020 : 0x2020;
    amd_cmd_w((org == ORG_X16) ? 0x0080 : 0x8080);
    *cmem16(0x555UL * 2) = (org == ORG_X16) ? 0x00AA : 0xAAAA;
    *cmem16(0x2AAUL * 2) = (org == ORG_X16) ? 0x0055 : 0x5555;
    p = cmem16(baddr);                               /* after the unlock    */
    *p = (org == ORG_X16) ? 0x0030 : 0x3030;         /* at the block        */
    t0 = ticks();
    for (;;) {
        unsigned short busy;
        r = *p;
        if (r == 0xFFFF) break;
        /* DQ5 means timeout only on a lane whose DQ7 is still low; the
         * other lane of a pair may already read FF                        */
        busy = (unsigned short)(~r & ((org == ORG_X16) ? 0x0080 : 0x8080));
        if ((r & dq5) && (r & dq5 & (busy >> 2))) {
            r = *p;
            if (r == 0xFFFF) break;
            *cmem16(baddr) = 0xF0F0;
            return 0x10000L | r;                     /* status word for the log */
        }
        if (ticks() - t0 > 728UL) { *cmem16(baddr) = 0xF0F0; return -1; }
    }
    return 0;
}

static void read_array_mode(void)
{
    if (ctype == T_INTEL || ctype == T_SERIES1) {
        *wp8(0, 0) = 0x50; *wp8(0, 1) = 0x50;        /* clear status        */
        *wp8(0, 0) = 0xFF; *wp8(0, 1) = 0xFF;
    } else if (ctype == T_AMD) {
        *wp8(0, 0) = 0xF0; *wp8(0, 1) = 0xF0;
    }
    dly(100);
}

/* a reset command only reaches the chip that owns the address it is written
 * to, so after programming a range on a multi-chip card, hit every erase
 * block in the range (both byte lanes) to be sure no chip is left in
 * status-read mode */
static void read_array_range(unsigned long start, unsigned long end)
{
    unsigned long step = blk_bytes ? blk_bytes : (0x10000UL * nlanes);
    unsigned long a = start - (start % step);
    for (;;) {
        if (use16) {
            if (ctype == T_INTEL) { *cmem16(a) = 0x5050; *cmem16(a) = 0xFFFF; }
            else if (ctype == T_AMD) *cmem16(a) = 0xF0F0;
        } else {
            int l;
            for (l = 0; l < nlanes; l++) {
                if (ctype == T_INTEL) { *cmem(a + l) = 0x50; *cmem(a + l) = 0xFF; }
                else if (ctype == T_AMD) *cmem(a + l) = 0xF0;
            }
        }
        if (a + step > end) break;
        a += step;
    }
    dly(100);
}

static long erase_block(unsigned long addr)
{
    if (ctype == T_INTEL) {
        if (wide_ok()) return intel_erase_blkw(addr);
        return intel_erase_blk(addr);
    }
    if (ctype == T_AMD) {
        if (wide_ok()) return amd_erase_blkw(addr);
        return amd_erase_blk(addr);
    }
    return 0;
}

static long prog_byte(unsigned long addr, unsigned char val)
{
    if (ctype == T_INTEL) return intel_prog(addr, val);
    if (ctype == T_AMD)   return amd_prog(addr, val);
    return -3;
}

/* ---- bulk helpers ---------------------------------------------------------- */
static unsigned char buf[16384];

static unsigned long crctab[256];
static void crc_init(void)
{
    unsigned long c; int n, k;
    for (n = 0; n < 256; n++) {
        c = (unsigned long)n;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320UL ^ (c >> 1) : (c >> 1);
        crctab[n] = c;
    }
}
static unsigned long crc_run;
static void crc_start(void){ crc_run = 0xFFFFFFFFUL; }
static void crc_feed(unsigned char *d, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++)
        crc_run = crctab[(unsigned char)(crc_run ^ d[i])] ^ (crc_run >> 8);
}
static unsigned long crc_done(void){ return crc_run ^ 0xFFFFFFFFUL; }

static void card_to_buf(unsigned long addr, unsigned char *dst, unsigned n)
{
    while (n) {
        unsigned off = (unsigned)(addr & 0x3FFFL);
        unsigned run = (unsigned)(0x4000 - off);
        if (run > n) run = n;
        cmem(addr);
        if (use16 && (off & 1) == 0) {
            /* word cycles: two card bytes per bus access, unrolled */
            volatile unsigned short __far *s =
                (volatile unsigned short __far *)MK_FP(winseg[1], off);
            unsigned short *d = (unsigned short *)dst;
            unsigned w = run >> 1;
            while (w >= 8) {
                d[0]=s[0]; d[1]=s[1]; d[2]=s[2]; d[3]=s[3];
                d[4]=s[4]; d[5]=s[5]; d[6]=s[6]; d[7]=s[7];
                d += 8; s += 8; w -= 8;
            }
            while (w--) *d++ = *s++;
            if (run & 1)                             /* odd tail: low byte   */
                dst[run - 1] = (unsigned char)(s[0] & 0xFF);
        } else {
            _fmemcpy(dst, MK_FP(winseg[1], off), run);
        }
        addr += run; dst += run; n -= run;
    }
}

/* slow cards return stale data on tight back-to-back window cycles: compare
 * well-paced reference reads against the tight bulk path, adding window
 * wait states until they agree (/WS n forces a level)                       */
static void tune_ws(void)
{
    unsigned char ref[64], t[64];
    int i, ws;
    if (!use16) return;
    if (o_ws >= 0) { apply_ws(o_ws & 3); }
    else {
        for (ws = cur_ws; ; ws++) {
            apply_ws(ws);
            for (i = 0; i < 32; i++) {           /* paced words = the truth */
                unsigned short v = *cmem16((unsigned long)i * 2);
                ref[i * 2]     = (unsigned char)(v & 0xFF);
                ref[i * 2 + 1] = (unsigned char)(v >> 8);
                dly(5);
            }
            card_to_buf(0L, t, 64);              /* the tight path          */
            if (memcmp(ref, t, 64) == 0) break;
            if (ws >= 3) {
                printf("  ! reads unstable even at 3 wait states - data suspect\n");
                break;
            }
        }
    }
    if (cur_ws) printf("  [window: +%d wait state(s) for this card]\n", cur_ws);
}

static void buf_to_card(unsigned long addr, unsigned char *src, unsigned n)
{
    while (n) {                                      /* SRAM only           */
        unsigned off = (unsigned)(addr & 0x3FFFL);
        unsigned run = (unsigned)(0x4000 - off);
        if (run > n) run = n;
        cmem(addr);
        if (use16 && (off & 1) == 0) {
            volatile unsigned short __far *d =
                (volatile unsigned short __far *)MK_FP(winseg[1], off);
            unsigned short *s = (unsigned short *)src;
            unsigned w = run >> 1;
            while (w--) *d++ = *s++;
            if (run & 1) {                           /* odd tail: RMW word   */
                unsigned short v = *d;
                *d = (unsigned short)((v & 0xFF00) | src[run - 1]);
            }
        } else {
            _fmemcpy(MK_FP(winseg[1], off), src, run);
        }
        addr += run; src += run; n -= run;
    }
}

/* throttled: only every 256K (or at the end) - console output costs time.
 * The TUI also gets every call for its progress bar.                      */
/* Esc stops a READ or a VERIFY between buffers: both only read the card,
 * so stopping costs nothing but the rest of the run.  On the command line
 * only an Esc is taken from the BIOS buffer, so type-ahead survives; the
 * full screen drops other keys, which mean nothing during a run.         */
static int can_stop = 0, stopped = 0;
static int esc_hit(void)
{
    unsigned k;
    if (!can_stop) return 0;
    while ((k = _bios_keybrd(_KEYBRD_READY)) != 0) {
        if ((k & 0xFF) == 0x1B) { _bios_keybrd(_KEYBRD_READ); stopped = 1; return 1; }
        if (!tui_on) return 0;
        _bios_keybrd(_KEYBRD_READ);
    }
    return 0;
}

static void progress(const char *what, unsigned long done, unsigned long total)
{
    if (tui_on) tui_progress(what, done, total, 1);
    if ((done & 0x3FFFFL) != 0 && done != total) return;
    printf("\r  %s %luK", what, done >> 10);
    if (total) printf(" / %luK", total >> 10);
    if (can_stop && !tui_on) printf(done == total ? "             " : "  (Esc stops)");
    fflush(stdout);
}

static void erase_tick(unsigned long i, unsigned long n)
{
    if (tui_on) tui_progress("erasing block", i, n, 0);
    printf("\r  erasing block %lu / %lu ", i, n);
    fflush(stdout);
}

static int confirm(void)
{
    int c;
    if (o_yes) return 1;
    if (tui_on) return tui_confirm();
    printf("  proceed? (Y/N) ");
    fflush(stdout);
    c = getch();
    printf("%c\n", c);
    return (c == 'y' || c == 'Y');
}

/* verify card range against open file; returns mismatch count (-1 file err) */
/* Read n bytes, wrapping back to the start of the file when tiling. A ROM
 * with only its low address lines wired answers address X with image[X mod
 * L], and an OmniBook FAT12-generation loader checks for exactly that. This
 * reproduces it for ANY card size: whole copies, then a partial tail if the
 * image does not divide the card - which is what the real ROM would give.
 * Both the write loop and verify_range read through here, so a tiled card
 * is verified against the same wrapped stream it was written from.        */
static unsigned long verify_done;             /* bytes actually compared */
static long verify_bad;                       /* mismatches among them   */
static unsigned tread(FILE *f, unsigned char *p, unsigned n)
{
    unsigned got = fread(p, 1, n, f);
    if (ferror(f)) return got;                   /* caller sees the short */
    while (got < n && o_tile) {                  /* image < buffer: loop */
        unsigned more;
        rewind(f);
        more = fread(p + got, 1, n - got, f);
        if (!more) break;                        /* empty file or error  */
        got += more;
    }
    return got;
}

static long verify_range(FILE *f, unsigned long off, unsigned long len,
                         unsigned long *first_bad)
{
    long bad = 0;
    unsigned half = sizeof(buf) / 2;
    unsigned char *cb = buf + half;                  /* card half            */
    unsigned long a = off, left = len, fb = 0xFFFFFFFFUL;
    while (left) {
        unsigned n = (left > (unsigned long)half) ? half : (unsigned)left;
        unsigned got = tread(f, buf, n), i;
        if (got == 0) break;
        card_to_buf(a, cb, got);
        if (memcmp(buf, cb, got) != 0) {
            for (i = 0; i < got; i++) {
                if (cb[i] != buf[i]) {
                    if (fb == 0xFFFFFFFFUL) fb = a + i;
                    bad++;
                }
            }
        }
        a += got; left -= got;
        progress("verified", a - off, len);
        if (got < n) break;
        if (left && esc_hit()) break;
    }
    printf("\n");
    *first_bad = fb;
    verify_done = a - off;
    verify_bad = bad;
    if (verify_done != len) return -1;           /* file ended or failed */
    return bad;
}

/* ---- socket status line ---------------------------------------------------- */
static void show_status(void)
{
    unsigned char s = rd(0x01);
    sock_stat = s;
    printf("  card present, %s, %s, WP switch %s",
           we_powered ? "powered by us" : (was_io ? "already enabled as I/O" : "already powered"),
           (s & 0x20) ? "READY" : "NOT READY",
           (s & 0x10) ? "ON" : "off");
    if ((s & 0x03) != 0x03)
        printf(", BVD1=%d BVD2=%d (battery low/dead if SRAM)",
               s & 1, (s >> 1) & 1);
    printf("\n");
    if (we_powered && settle_ms > SETTLE_STEP_MS)
        printf("  socket settled in %ums%s\n", settle_ms,
               settle_allff ? " (reads all-FF - blank card, or a very slow host)" : "");
    if (we_powered && win_mismatch)
        printf("  ! the two windows at %04X and %04X show DIFFERENT bytes for the\n"
               "    same card page - one of them is host RAM, not the card. A\n"
               "    memory manager has taken it as UMB. Exclude %04X-%04X (32K,\n"
               "    JEMM/EMM386 X=) or move LINGO with /SEG.\n",
               o_seg, o_seg + 0x400, o_seg, o_seg + 0x7FF);
    if (we_powered && settle_allzero)
        printf("  ! this window reads ALL ZEROES on a card that is present and\n"
               "    READY. That is not a blank card - a blank card reads FF. It\n"
               "    usually means segment %04X is not reaching the card, because\n"
               "    a memory manager has taken it as UMB. Exclude it (JEMM/EMM386\n"
               "    X=%04X-%04X, 32K) or move LINGO with /SEG.\n",
               o_seg, o_seg, o_seg + 0x7FF);
}

/* ---- operations ------------------------------------------------------------ */

static int op_info(void)
{
    if (!wait_ready()) { printf("  ! card never came READY\n"); return 1; }
    read_cis();
    parse_cis(0);                        /* classify before saying anything */
    if (io_card()) {
        if (cis_funcid >= 0)
            printf("  not a linear flash or SRAM card (CIS: %s function)\n",
                   funcid_name(cis_funcid));
        else
            printf("  not a linear flash or SRAM card (CIS declares no memory device)\n");
        return 0;
    }
    show_status();
    detect_w16();
    tune_ws();
    printf("    window: %s\n",
           byte_broken ? "16-bit (WORD-ONLY card - ignores A0 on byte cycles)"
                       : use16 ? "16-bit OK (fast ops)" : "8-bit");
    if (use16) {
        if (lane_ok)
            printf("    lanes:  byte via CE1#/CE2# OK (16-bit host byte access)\n");
        else
            printf("    lanes:  byte via CE1#/CE2# WRONG - got %02X, expected %02X\n"
                   "            (card ignores lane select)\n", lane_got, lane_want);
    }
    parse_cis(1);
    if (o_probe) {
        if (settle_unstable)
            printf("    PROBE: refused - card memory never held still over %d s,\n"
                   "           so the bytes a probe saves and restores cannot be\n"
                   "           trusted. Re-seat the card and retry.\n",
                   SETTLE_CAP_MS / 1000);
        else { probe_card(); show_probe(); pair_check(); }
    } else {
        printf("    (add /PROBE to ask the chip itself - it writes ID commands)\n");
    }
    return 0;
}

/* The 82365 window offset holds 14 page bits, so 64 MB is as far as any
 * mapping reaches: an address past that wraps silently to the bottom of
 * the card.  Offsets are tested before lengths and lengths by subtraction,
 * so nothing here can overflow.  len 0 checks the offset alone.          */
static int range_ok(unsigned long off, unsigned long len)
{
    unsigned long lim = (card_size && card_size < CARD_REACH) ? card_size : CARD_REACH;
    if (off >= lim) {
        if (card_size) printf("  ! offset 0x%lX is past the end of a %luK card\n", off, card_size >> 10);
        else printf("  ! offset 0x%lX is past the controller's 64 MB reach\n", off);
        return 0;
    }
    if (len > lim - off) {
        printf("  ! %lu bytes @ 0x%lX run past %s\n", len, off,
               card_size ? "the end of the card" : "the controller's 64 MB reach");
        return 0;
    }
    return 1;
}

/* an erase runs whole blocks, so the rounded-out extent must fit as well */
static int blocks_ok(unsigned long off, unsigned long len)
{
    unsigned long lim = (card_size && card_size < CARD_REACH) ? card_size : CARD_REACH;
    unsigned long end = ((off + len - 1) / blk_bytes + 1) * blk_bytes;
    if (end > lim) {
        printf("  ! the last %luK erase block would run past %s\n", blk_bytes >> 10,
               card_size ? "the end of the card" : "the controller's 64 MB reach");
        return 0;
    }
    return 1;
}

/* size a file, refusing one that cannot be positioned or measured */
static int file_len(FILE *f, unsigned long *out)
{
    long n;
    if (fseek(f, 0L, SEEK_END) != 0) return 0;
    n = ftell(f);
    if (n < 0) return 0;
    rewind(f);
    *out = (unsigned long)n;
    return 1;
}

/* an existing file, not a device such as NUL or CON */
static int file_there(const char *fn)
{
    FILE *f = fopen(fn, "rb");
    int r;
    if (!f) return 0;
    r = !isatty(fileno(f));
    fclose(f);
    return r;
}

static int op_read(const char *fn)
{
    FILE *f;
    unsigned long len, a, left;
    int uniform = 1; unsigned char uval = 0;     /* whole dump one byte? */
    read_cis(); parse_cis(0);
    resolve_geom();                                  /* CIS size / /SIZE    */
    if (!range_ok(o_off, 0)) return 1;               /* the offset first    */
    len = o_len ? o_len : (card_size ? card_size - o_off : 0);
    if (!len) {
        printf("  ! card size unknown - give /LEN or /SIZE\n");
        return 1;
    }
    if (card_size && len > card_size - o_off) {
        len = card_size - o_off;
        printf("  (clamped to card size: %lu bytes)\n", len);
    }
    if (!range_ok(o_off, len)) return 1;             /* the 64 MB reach     */
    /* A READ typed for a VERIFY, or one replayed by a remote link, would
     * replace a master image with whatever card is in the socket.  The
     * full screen asks in its own dialog before it gets here.           */
    if (!tui_on && !o_yes && file_there(fn)) {
        printf("  %s already exists - READ will replace it\n", fn);
        if (!confirm()) { printf("  left as it was\n"); return 1; }
    }
    f = fopen(fn, "wb");
    if (!f) { printf("  ! cannot create %s\n", fn); return 1; }
    printf("  READ %lu bytes @ 0x%lX -> %s\n", len, o_off, fn);
    crc_start();
    a = o_off; left = len;
    can_stop = 1;
    while (left) {
        unsigned n = (left > sizeof(buf)) ? sizeof(buf) : (unsigned)left;
        card_to_buf(a, buf, n);
        if (uniform) {                           /* free once it fails  */
            unsigned k = 0;
            if (a == o_off) uval = buf[0];
            while (k < n && buf[k] == uval) k++;
            if (k < n) uniform = 0;
        }
        if (!o_nocrc) crc_feed(buf, n);
        if (fwrite(buf, 1, n, f) != n) {
            printf("\n  ! write error on %s (disk full?)\n", fn);
            fclose(f); return 1;
        }
        a += n; left -= n;
        progress("read", a - o_off, len);
        if (left && esc_hit()) break;
    }
    can_stop = 0;
    fclose(f);
    if (stopped) {
        printf("\n  ! stopped by Esc after %luK of %luK\n"
               "    %s holds only that part of the card\n",
               (a - o_off) >> 10, len >> 10, fn);
        return 1;
    }
    if (o_nocrc) printf("\n  done\n");
    else printf("\n  done, CRC-32 %08lX\n", crc_done());
    /* A read that never reached the card still completes and still prints a
     * checksum, so say plainly when the whole dump is one repeated byte.    */
    if (uniform && len >= 16UL) {
        printf("  ! every byte of this dump is %02X - it carries no data.\n", uval);
        if (uval == 0x00)
            printf("    All-zero means the window is almost certainly not reaching\n"
                   "    the card: a memory manager holding %04X-%04X as UMB reads\n"
                   "    back as zeroes. Exclude that 32K or move LINGO with /SEG.\n",
                   o_seg, o_seg + 0x7FF);
        else if (uval == 0xFF)
            printf("    All-FF means an erased or absent card.\n");
        printf("    Do NOT keep this file as a master.\n");
    }
    return 0;
}

static int op_write(const char *fn)
{
    FILE *f;
    unsigned long flen, len, a, left, fb;
    long bad, r;
    int use_buf;

    read_cis(); parse_cis(0);
    if (io_card() && !o_type) {
        printf("  ! not a linear flash or SRAM card - refusing to write\n");
        return 1;
    }
    if (rd(0x01) & 0x10) {
        printf("  ! write-protect switch is ON - flip it and retry\n");
        return 1;
    }
    resolve_geom();                                  /* CIS size / /SIZE    */
    if (!range_ok(o_off, 0)) return 1;               /* before any ID cmds  */
    probe_card();
    use_buf = (cfi_bufsz >= 2 && (o_off & 63) == 0 && !o_nobuf);
    if (byte_broken && !wide_ok() && ctype != T_SRAM) {
        printf("  ! word-only card: needs a pair or x16 chip the word engine can drive\n");
        return 1;
    }
    if (ctype == T_UNKNOWN || ctype == T_ROM || ctype == T_SERIES1) {
        printf("  ! card is %s - cannot write (force with /TYPE if misdetected)\n",
               type_name(ctype));
        return 1;
    }
    f = fopen(fn, "rb");
    if (!f) { printf("  ! cannot open %s\n", fn); return 1; }
    if (!file_len(f, &flen)) { printf("  ! cannot size %s\n", fn); fclose(f); return 1; }
    len = (o_len && o_len < flen) ? o_len : flen;
    if (!len) { printf("  ! %s is empty\n", fn); fclose(f); return 1; }
    if (o_tile) {
        if (o_len) {
            printf("  ! /TILE repeats the whole file - /LEN cannot apply\n");
            fclose(f); return 1;
        }
        if (!card_size) {
            printf("  ! /TILE needs the card size - give /SIZE\n");
            fclose(f); return 1;
        }
        if (flen >= card_size) {
            printf("  ! %s already fills the card - nothing to repeat\n", fn);
            fclose(f); return 1;
        }
        o_off = 0;                                   /* a mirror starts at 0 */
        len = card_size;
    }
    if (!range_ok(o_off, len)) { fclose(f); return 1; }
    if (ctype != T_SRAM && !o_noerase && !blk_bytes) {
        printf("  ! erase-block size unknown - give /BLK (or /NOERASE)\n");
        fclose(f); return 1;
    }
    if (ctype != T_SRAM && !o_noerase && !blocks_ok(o_off, len)) { fclose(f); return 1; }

    printf("  PLAN: WRITE %s (%lu bytes) -> card @ 0x%lX\n",
           fn, o_tile ? flen : len, o_off);
    if (o_tile)
        printf("        TILED x%lu to fill %luK - mirrors a %luK ROM\n",
               (len + flen - 1) / flen, len >> 10, flen >> 10);
    printf("        %s", type_name(ctype));
    if (ctype != T_SRAM) {
        printf(", %s %s, Vpp %dV", chip_name, orgname(), vpp_want());
        if (use_buf && wide_ok() && ctype == T_INTEL) printf(", buffered x2");
        else if (wide_ok()) printf(", word cycles");
    }
    printf("\n");
    /* the destructive part gets its own line, short enough not to wrap at
     * 80 columns even with four-digit block numbers                       */
    if (ctype != T_SRAM && !o_noerase) {
        unsigned long b0 = o_off / blk_bytes,
                      b1 = (o_off + len - 1) / blk_bytes;
        printf("        ERASE blocks %lu-%lu of %luK first"
               " - data will be WIPED!\n", b0, b1, blk_bytes >> 10);
    }
    if (!confirm()) { fclose(f); return 1; }

    vpp_set(vpp_want());
    if (ctype != T_SRAM && !o_noerase) s2p_unlock();
    /* A 28F016SA keeps error bits from any command it did not accept -
     * the probe's CFI query is one - and refuses to report success until
     * they are cleared; read_array_range sends Clear Status per block.   */
    if (ctype == T_INTEL) read_array_range(o_off, o_off + len - 1);

    if (ctype != T_SRAM && !o_noerase) {
        unsigned long b0 = o_off / blk_bytes,
                      b1 = (o_off + len - 1) / blk_bytes, b;
        for (b = b0; b <= b1; b++) {
            erase_tick(b - b0 + 1, b1 - b0 + 1);
            r = erase_block(b * blk_bytes);
            if (r) {
                printf("\n  ! erase failed at block %lu (code %04lX%s)\n", b, r,
                       (ctype == T_INTEL && r > 0 && (r & 0x08)) ?
                       " - Vpp low" : "");
                vpp_gripe(r); vpp_restore(); fclose(f); return 1;
            }
        }
        printf("\n");
    }

    a = o_off; left = len;
    crc_start();
    while (left) {
        unsigned n = (left > sizeof(buf)) ? sizeof(buf) : (unsigned)left;
        unsigned got = tread(f, buf, n), i;
        if (got == 0) break;
        crc_feed(buf, got);
        if (ctype == T_SRAM) {
            buf_to_card(a, buf, got);
        } else if (wide_ok()) {
            /* word path: program both interleaved chips in parallel,
             * in buffered 32-word bursts when the chip offers a buffer */
            unsigned short *bw = (unsigned short *)buf;
            unsigned nw = got >> 1, k, span, allff;
            unsigned span_max = (org == ORG_X16) ? (cfi_bufsz >> 1) : cfi_bufsz;
            if (span_max < 1 || span_max > 32) span_max = 32;
            r = 0;
            i = 0;
            while (i < nw) {
                span = span_max;
                if (nw - i < span) span = nw - i;
                allff = 1;
                for (k = 0; k < span; k++)
                    if (bw[i + k] != 0xFFFF) { allff = 0; break; }
                if (!allff) {
                    if (use_buf && ctype == T_INTEL) {
                        r = intel_bufw(a + (unsigned long)i * 2, bw + i, span);
                        if (r == -3) { use_buf = 0; continue; }  /* fallback */
                    } else {
                        for (k = 0; k < span && !r; k++) {
                            if (bw[i + k] == 0xFFFF) continue;
                            r = (ctype == T_AMD)
                              ? amd_progw(a + (unsigned long)(i + k) * 2, bw[i + k])
                              : intel_progw(a + (unsigned long)(i + k) * 2, bw[i + k]);
                        }
                        if (r && k) i += k - 1;      /* point at the failure */
                    }
                    if (r) { i <<= 1; break; }
                }
                i += span;
            }
            if (!r && (got & 1)) {                   /* odd tail byte        */
                i = got - 1;
                if (buf[i] != 0xFF)
                    r = (ctype == T_AMD) ? amd_progw_byte(a + i, buf[i])
                                         : intel_progw_byte(a + i, buf[i]);
            }
            if (r) {
                printf("\n  ! program failed at 0x%lX (code %04lX%s)\n",
                       a + i, r,
                       (r > 0 && (r & 0x0808)) ?
                       " - Vpp low" : "");
                read_array_range(o_off, a + i);
                vpp_gripe(r); vpp_restore(); fclose(f); return 1;
            }
        } else {
            for (i = 0; i < got; i++) {
                if (buf[i] == 0xFF) continue;        /* erased state anyway */
                r = prog_byte(a + i, buf[i]);
                if (r) {
                    printf("\n  ! program failed at 0x%lX (code %04lX%s)\n",
                           a + i, r,
                           (ctype == T_INTEL && r > 0 && (r & 0x08)) ?
                           " - Vpp low" : "");
                    read_array_range(o_off, a + i);
                    vpp_gripe(r); vpp_restore(); fclose(f); return 1;
                }
            }
        }
        a += got; left -= got;
        progress("wrote", a - o_off, len);
        if (got < n) break;
    }
    printf("\n");
    if (a - o_off != len) {                      /* file ended or failed */
        printf("  ! could not read all of %s - %lu of %lu bytes written,"
               " the card is INCOMPLETE\n", fn, a - o_off, len);
        read_array_range(o_off, a > o_off ? a - 1 : o_off);
        vpp_restore(); fclose(f); return 1;
    }
    read_array_range(o_off, o_off + len - 1);
    vpp_restore();
    printf("  file CRC-32 %08lX\n", crc_done());

    if (!o_noverify) {
        rewind(f);
        bad = verify_range(f, o_off, len, &fb);
        if (bad < 0) {
            printf("  ! VERIFY INCOMPLETE: could not read %s back - %lu of %lu"
                   " bytes compared\n", fn, verify_done, len);
            fclose(f); return 1;
        }
        if (bad) {
            printf("  ! VERIFY FAILED: %ld mismatches, first at 0x%lX\n", bad, fb);
            fclose(f); return 1;
        }
        printf("  verify OK\n");
    }
    fclose(f);
    return 0;
}

static int op_erase(void)
{
    unsigned long len, b0, b1, b;
    long r;
    read_cis(); parse_cis(0);
    if (io_card() && !o_type) {
        printf("  ! not a linear flash or SRAM card - refusing to erase\n");
        return 1;
    }
    if (rd(0x01) & 0x10) {
        printf("  ! write-protect switch is ON - flip it and retry\n");
        return 1;
    }
    resolve_geom();                                  /* CIS size / /SIZE    */
    if (!range_ok(o_off, o_all ? 0 : o_len)) return 1; /* before any ID cmds */
    probe_card();
    if (ctype == T_UNKNOWN || ctype == T_ROM || ctype == T_SERIES1) {
        printf("  ! card is %s - cannot erase\n", type_name(ctype));
        return 1;
    }
    if (o_all) {
        if (!card_size) { printf("  ! card size unknown - /SIZE needed for /ALL\n"); return 1; }
        o_off = 0; len = card_size;
    } else {
        len = o_len;
        if (!len) { printf("  ! give /LEN (or /ALL for the whole card)\n"); return 1; }
    }
    if (!range_ok(o_off, len)) return 1;

    if (ctype == T_SRAM) {
        unsigned long a = o_off, left = len;
        printf("  PLAN: fill SRAM 0x%lX..0x%lX with 0xFF\n", o_off, o_off + len - 1);
        if (!confirm()) return 1;
        memset(buf, 0xFF, sizeof(buf));
        while (left) {
            unsigned n = (left > sizeof(buf)) ? sizeof(buf) : (unsigned)left;
            buf_to_card(a, buf, n);
            a += n; left -= n;
            progress("filled", a - o_off, len);
        }
        printf("\n  done\n");
        return 0;
    }

    if (!blk_bytes) { printf("  ! erase-block size unknown - give /BLK\n"); return 1; }
    if (!blocks_ok(o_off, len)) return 1;
    b0 = o_off / blk_bytes;
    b1 = (o_off + len - 1) / blk_bytes;
    printf("  PLAN: ERASE blocks %lu-%lu (%luK each) = 0x%lX..0x%lX\n",
           b0, b1, blk_bytes >> 10, b0 * blk_bytes, (b1 + 1) * blk_bytes - 1);
    printf("        %s x%d, Vpp %dV - data will be WIPED!\n",
           chip_name, nlanes, vpp_want());
    if (!confirm()) return 1;
    vpp_set(vpp_want());
    s2p_unlock();
    for (b = b0; b <= b1; b++) {
        erase_tick(b - b0 + 1, b1 - b0 + 1);
        r = erase_block(b * blk_bytes);
        if (r) {
            printf("\n  ! erase failed at block %lu (code %04lX%s)\n", b, r,
                   (ctype == T_INTEL && r > 0 && (r & 0x08)) ?
                   " - Vpp low" : "");
            vpp_gripe(r); vpp_restore(); return 1;
        }
    }
    printf("\n");
    read_array_mode();
    vpp_restore();
    printf("  done\n");
    return 0;
}

static int op_verify(const char *fn)
{
    FILE *f;
    unsigned long flen, len, fb;
    long bad;
    read_cis(); parse_cis(0);
    resolve_geom();
    f = fopen(fn, "rb");
    if (!f) { printf("  ! cannot open %s\n", fn); return 1; }
    if (!file_len(f, &flen)) { printf("  ! cannot size %s\n", fn); fclose(f); return 1; }
    len = (o_len && o_len < flen) ? o_len : flen;
    if (!len) { printf("  ! %s is empty - nothing to verify against\n", fn); fclose(f); return 1; }
    if (o_tile) {
        if (!card_size) {
            printf("  ! /TILE needs the card size - give /SIZE\n");
            fclose(f); return 1;
        }
        o_off = 0; len = card_size;
    }
    if (!range_ok(o_off, len)) { fclose(f); return 1; }
    printf("  VERIFY %s (%lu bytes) vs card @ 0x%lX%s\n",
           fn, o_tile ? flen : len, o_off, o_tile ? " - tiled" : "");
    can_stop = 1;
    bad = verify_range(f, o_off, len, &fb);
    can_stop = 0;
    fclose(f);
    if (stopped) {
        printf("  ! stopped by Esc after %luK of %luK\n", verify_done >> 10, len >> 10);
        if (verify_bad) printf("    %ld mismatches so far, first at 0x%lX\n", verify_bad, fb);
        else printf("    everything compared so far matched\n");
        return 1;
    }
    if (bad < 0) {
        printf("  ! could not read all of %s - %lu of %lu bytes compared,"
               " the rest is UNCHECKED\n", fn, verify_done, len);
        return 1;
    }
    if (bad) {
        printf("  ! %ld mismatches, first at 0x%lX\n", bad, fb);
        return 1;
    }
    printf("  match\n");
    return 0;
}

/* ---- CLI ------------------------------------------------------------------- */

static unsigned long parsenum(const char *s)
{
    char *e;
    unsigned long v = strtoul(s, &e, 0);
    if (*e == 'k' || *e == 'K') v <<= 10;
    else if (*e == 'm' || *e == 'M') v <<= 20;
    return v;
}

static void usage(void)
{
    printf("LINGO - PCMCIA linear flash / SRAM card reader-writer (82365 PCIC)\n");
    printf("Usage: LINGO [INFO|READ f|WRITE f|ERASE|VERIFY f] [options]\n");
    printf("       LINGO alone opens the full-screen interface\n");
    printf("  INFO [/PROBE]     card facts, from the CIS (default cmd)\n");
    printf("       /PROBE       also ask the chip itself - this WRITES ID\n");
    printf("                    commands to the card; INFO alone never writes\n");
    printf("  READ file         dump card to file (read-only, no probe; Esc stops)\n");
    printf("  WRITE file        erase + program + verify file onto card\n");
    printf("  ERASE             erase /LEN bytes at /OFF, or /ALL\n");
    printf("  VERIFY file       compare card to file (Esc stops)\n");
    printf("Options: /S n socket, /OFF n, /LEN n, /SIZE n, /BLK n (nums: 0x.., K, M)\n");
    printf("  /TYPE INTEL|AMD|SRAM, /X1 /X2 lanes, /VPP 0|5|12, /SEG n (def D000)\n");
    printf("  LANETEST do byte writes reach one lane or both? (Intel; ID cmds)\n"
           "           with /TYPE AMD: identify AMD chips through word cycles\n");
    printf("  /VDIAG trace Vpp changes; /S n socket 0-7 (chip 3E0+(n&~1), bank n&1)\n");
    printf("  /TILE  repeat the file to fill the card - mirrors a small ROM\n");
    printf("  /NOERASE /NOVERIFY /ALL /Y (no confirm)\n");
    printf("  /W8 (no 16-bit cycles) /W16 (force word-only) /WS n /NOBUF /NOCRC\n");
    printf("Supports: Intel 28F008SA-family cards (12V Vpp), AMD 29F-style (byte or\n          word cycles), SRAM.\n");
}

/* Nothing answered at any of the four index ports. On a machine whose
 * bridges are set to CardBus this is the normal state, not a fault. */
/* LANETEST: does a byte WRITE through the 16-bit window reach only the lane
 * it was aimed at? INFO checks the read side of lane steering; this is the
 * write side, which a host exercises with any byte write. On Intel flash
 * every write is a command, so a byte that lands on both chips of a pair
 * leaves the wrong chip in ID or status mode and the next fetch returns
 * garbage. Uses only read-ID (0x90) and read-array (0xFF), Vpp off: nothing
 * here can program or erase.                                              */
static void lane_verdict(unsigned short before, unsigned short after)
{
    if (after == before)
        printf("     -> reached NEITHER chip\n");
    else if ((after & 0xFF) == (before & 0xFF))
        printf("     -> only the HIGH lane changed\n");
    else if ((after >> 8) == (before >> 8))
        printf("     -> only the LOW lane changed\n");
    else
        printf("     -> the WHOLE WORD changed: no lane isolation on writes\n");
}
/* AMD identification through 16-bit cycles only: what a word-path host
 * sees behind a controller.  Two unlock geometries - an x8 pair on the
 * byte lanes (555/2AA as word addresses) and a single x16 chip (555/2AA
 * as word addresses too, but the reply is 0001/00xx) - the raw words tell
 * them apart.  Diagnostic: command bytes only, nothing programmed.       */
static void amd_word_id(void)
{
    unsigned short w0, w1, w2;
    w0 = *cmem16(0L);
    printf("  array word @0            : %04X\n", w0);
    *cmem16(0L) = 0xF0F0; dly(50);
    *cmem16(0x555UL * 2) = 0xAAAA;
    *cmem16(0x2AAUL * 2) = 0x5555;
    *cmem16(0x555UL * 2) = 0x9090; dly(50);
    w1 = *cmem16(0L); w2 = *cmem16(2L);
    printf("  AMD unlock as WORDS      : %04X %04X   (0101/ADAD = x8 pair, 0001/00xx = one x16)\n", w1, w2);
    *cmem16(0L) = 0xF0F0; dly(50);
    w2 = *cmem16(0L);
    printf("  after reset              : %04X%s\n", w2,
           w2 == w0 ? "" : "   ! did not return to array data");
}

/* 28F016SA extended status (Intel 290491, tables 11-14): after 71h the
 * Block and Global Status Registers sit at small chip addresses; on a card
 * pairing two x8 chips each chip address shows up as a word.  The four
 * candidate words are printed raw.  At power-up every BSR reads locked
 * until Upload Status Bits (97h, D0h) copies in the real lock bits.      */
static void xsr_line(const char *when)
{
    unsigned short a, b, c, d;
    *cmem16(0L) = 0x7171; dly(100);
    a = *cmem16(2L); b = *cmem16(4L); c = *cmem16(6L); d = *cmem16(8L);
    *cmem16(0L) = 0xFFFF; dly(100);
    printf("  %-9s after 71h: +2 %04X  +4 %04X  +6 %04X  +8 %04X\n",
           when, a, b, c, d);
}

static void xsr_report(void)
{
    unsigned n;
    unsigned short c = 0;
    if (s2p_card())
        printf("  Series 2+: write protect register %02X\n", attr_rd(S2P_WPR));
    xsr_line("power-up");
    *cmem16(0L) = 0x5050; dly(100);                  /* clear status        */
    xsr_line("cleared");
    *cmem16(0L) = 0x9797; *cmem16(0L) = 0xD0D0;      /* upload status bits  */
    for (n = 0; n < 60000U; n++) {
        *cmem16(0L) = 0x7070; c = *cmem16(0L);
        if ((c & 0x8080) == 0x8080) break;
    }
    *cmem16(0L) = 0xFFFF; dly(100);
    printf("  upload status bits: CSR %04X\n", c);
    xsr_line("uploaded");
}

static void op_lanetest(void)
{
    unsigned short w0, w1, w2;
    if (!use16) { printf("  8-bit window - nothing to test\n"); return; }
    probe_card();
    if (ctype == T_AMD || o_type == T_AMD) { amd_word_id(); return; }
    if (ctype != T_INTEL) {
        printf("  needs an Intel-CUI flash card (this is %s)\n", type_name(ctype));
        printf("  (/TYPE AMD runs the AMD word-mode identification instead)\n");
        return;
    }
    read_array_mode();
    w0 = *cmem16(0L);
    printf("  array word @0            : %04X\n", w0);

    *wp8(1, 1) = 0x90; dly(100);                     /* odd: CE2# alone      */
    w1 = *cmem16(0L);
    printf("  0x90 as a BYTE to addr 1 : %04X   (odd address = CE2# alone)\n", w1);
    lane_verdict(w0, w1);
    *wp8(1, 1) = 0xFF; *cmem16(0L) = 0xFFFF; dly(100);

    *wp8(1, 0) = 0x90; dly(100);                     /* even: CE1# alone     */
    w1 = *cmem16(0L);
    printf("  0x90 as a BYTE to addr 0 : %04X   (even address = CE1# alone)\n", w1);
    lane_verdict(w0, w1);
    *wp8(1, 0) = 0xFF; *cmem16(0L) = 0xFFFF; dly(100);

    *cmem16(0L) = 0x9090; dly(100);                  /* word: both, reference */
    w1 = *cmem16(0L);
    printf("  0x9090 as a WORD to addr 0: %04X   (both lanes, for reference)\n", w1);
    *cmem16(0L) = 0xFFFF; dly(100);

    w2 = *cmem16(0L);
    printf("  after reset              : %04X%s\n", w2,
           w2 == w0 ? "" : "   ! did not return to array data");
    if (id_mfr == 0x89 && id_dev == 0xA0 && org == ORG_PAIR) xsr_report();
}

static void no_pcic(void)
{
    printf("! no 82365-class PCIC found (scanned 3E0/3E2/3E4/3E6)\n"
           "  A bridge in CardBus mode does not answer here - its sibling\n"
           "  may still be in PCIC mode on a higher socket number.\n");
}

#define C_INFO 0
#define C_READ 1
#define C_WRITE 2
#define C_ERASE 3
#define C_VERIFY 4
#define C_LANETEST 5

/* Run one command with the options as they stand, on socket o_sock or the
 * first socket holding a card.  The command line calls this once; the TUI
 * calls it for every action it offers.                                    */
static int run_cmd(int cmd, const char *fn)
{
    int sock, found = 0, ret = 0, nfound = 0, usesock = 0;

    can_stop = 0; stopped = 0;
    if (o_size > CARD_REACH) {
        printf("/SIZE %luK is beyond the controller's 64 MB reach\n", o_size >> 10);
        return 1;
    }
    if (cmd == C_INFO) {
        for (sock = 0; sock < 8; sock++) {
            if (o_sock >= 0 && sock != o_sock) continue;
            sel_sock((unsigned)sock);
            if (!pcic_present()) {
                if (o_sock >= 0)
                    printf("=== Socket %d ===\n"
                           "  no 82365-class controller at 0x%03X\n", sock, pcic);
                continue;
            }
            nfound++;
            cur_sock = sock;
            printf("=== Socket %d (PCIC 0x%03X, bank 0x%02X, ID %02X) ===\n",
                   sock, pcic, sockoff, rd(0x00));
            if (!open_socket()) { printf("  (no card present)\n"); continue; }
            op_info();
            close_socket();
        }
        if (!nfound) no_pcic();
        return 0;
    }

    /* pick the socket for an operation */
    for (sock = 0; sock < 8 && !found; sock++) {
        if (o_sock >= 0 && sock != o_sock) continue;
        sel_sock((unsigned)sock);
        if (!pcic_present()) continue;
        nfound++;
        if (open_socket()) { found = 1; usesock = sock; }
    }
    if (!nfound) { no_pcic(); return 1; }
    if (!found) { printf("! no card found\n"); return 1; }
    cur_sock = usesock;
    printf("=== Socket %d (PCIC 0x%03X, bank 0x%02X) ===\n",
           usesock, pcic, sockoff);
    show_status();
    /* Never probe or write a card whose reads would not hold still: the live
     * probe saves the bytes it clobbers and writes them back, so an unstable
     * read turns that restore into corruption of the user's card.           */
    if (win_mismatch || (settle_allzero && !o_seg_forced)) {
        printf("  ! refusing: the window is not reaching the card (see above).\n");
        close_socket();
        return 1;
    }
    if (settle_unstable) {
        printf("  ! card memory never held still over %d s - reads are not\n"
               "    trustworthy, so probing and writing are refused. Re-seat\n"
               "    the card and retry (see pcmcia-cis-ff-bug.md).\n",
               SETTLE_CAP_MS / 1000);
        close_socket();
        return 1;
    }
    if (!wait_ready()) {
        printf("  ! card never came READY - aborting\n");
        close_socket();
        return 1;
    }
    /* Know the card before reading its common memory: on an I/O or ATA
     * card that space is device registers, where even a read can change
     * state (an ATA status read clears the drive's interrupt, a data read
     * takes bytes from its sector buffer).  /TYPE overrides a wrong CIS. */
    read_cis(); parse_cis(0);
    if (io_card() && !o_type) {
        if (cis_funcid >= 0)
            printf("  ! not a linear flash or SRAM card (CIS: %s function)\n",
                   funcid_name(cis_funcid));
        else
            printf("  ! not a linear flash or SRAM card (CIS: no memory device)\n");
        printf("    refusing; /TYPE INTEL, AMD or SRAM overrides a wrong CIS\n");
        close_socket();
        return 1;
    }
    detect_w16();
    tune_ws();
    if (byte_broken) {
        printf("  [word-only card: byte cycles ignore A0 - using 16-bit ops]\n");
        if (o_off & 1) {
            printf("  ! /OFF must be even on a word-only card\n");
            close_socket();
            return 1;
        }
    }

    switch (cmd) {
    case C_READ:   ret = op_read(fn);   break;
    case C_WRITE:  ret = op_write(fn);  break;
    case C_ERASE:  ret = op_erase();    break;
    case C_VERIFY: ret = op_verify(fn); break;
    case C_LANETEST: op_lanetest(); ret = 0; break;
    }
    close_socket();
    return ret;
}

#include "LINGOTUI.C"

int main(int argc, char **argv)
{
    int cmd = C_INFO, i;
    const char *fn = NULL;

    if (argc < 2) return tui_main();             /* bare LINGO: full screen */
    for (i = 1; i < argc; i++) {
        char *a = argv[i];
        if (a[0] == '/' || a[0] == '-') {
            a++;
            if      (!stricmp(a, "PROBE") || !stricmp(a, "P")) o_probe = 1;
            else if (!stricmp(a, "S"))    { if (i+1 < argc) o_sock = atoi(argv[++i]); }
            else if (!stricmp(a, "OFF"))  { if (i+1 < argc) o_off  = parsenum(argv[++i]); }
            else if (!stricmp(a, "LEN"))  { if (i+1 < argc) o_len  = parsenum(argv[++i]); }
            else if (!stricmp(a, "SIZE")) { if (i+1 < argc) o_size = parsenum(argv[++i]); }
            else if (!stricmp(a, "BLK"))  { if (i+1 < argc) o_blk  = parsenum(argv[++i]); }
            else if (!stricmp(a, "SEG"))  {
                unsigned long v = 0; char *e = "";
                if (i+1 < argc) v = strtoul(argv[++i], &e, 16);
                /* two 16 K windows on 4 K pages, in upper memory, no wrap  */
                if (*e || (v & 0xFF) || v < 0xA000UL || v > 0xF800UL) {
                    printf("/SEG takes a page-aligned upper-memory segment, A000-F800 (e.g. D000)\n");
                    return 1;
                }
                o_seg = (unsigned)v; o_seg_forced = 1;
            }
            else if (!stricmp(a, "VPP"))  {
                if (i+1 < argc) o_vpp = atoi(argv[++i]);
                if (o_vpp != 0 && o_vpp != 5 && o_vpp != 12) {
                    printf("/VPP takes 0, 5 or 12\n"); return 1;
                }
            }
            else if (!stricmp(a, "VDIAG")) o_vdiag = 1;
            else if (!stricmp(a, "TILE")) o_tile = 1;
            else if (!stricmp(a, "TYPE")) {
                if (i+1 < argc) {
                    char *t = argv[++i];
                    if      (!stricmp(t, "INTEL")) o_type = T_INTEL;
                    else if (!stricmp(t, "AMD"))   o_type = T_AMD;
                    else if (!stricmp(t, "SRAM"))  o_type = T_SRAM;
                    else { printf("unknown /TYPE %s\n", t); return 1; }
                }
            }
            else if (!stricmp(a, "X1")) o_lanes = 1;
            else if (!stricmp(a, "X2")) o_lanes = 2;
            else if (!stricmp(a, "W8")) o_w8 = 1;
            else if (!stricmp(a, "W16")) o_w16 = 1;
            else if (!stricmp(a, "WS")) { if (i+1 < argc) o_ws = atoi(argv[++i]) & 3; }
            else if (!stricmp(a, "NOCRC")) o_nocrc = 1;
            else if (!stricmp(a, "NOBUF")) o_nobuf = 1;
            else if (!stricmp(a, "NOERASE"))  o_noerase = 1;
            else if (!stricmp(a, "NOVERIFY")) o_noverify = 1;
            else if (!stricmp(a, "ALL")) o_all = 1;
            else if (!stricmp(a, "Y"))   o_yes = 1;
            else if (!stricmp(a, "?") || !stricmp(a, "H") || !stricmp(a, "HELP")) { usage(); return 0; }
            else { printf("unknown option: %s\n", argv[i]); usage(); return 1; }
        } else if (!stricmp(a, "INFO"))   cmd = C_INFO;
        else if (!stricmp(a, "READ"))   cmd = C_READ;
        else if (!stricmp(a, "WRITE"))  cmd = C_WRITE;
        else if (!stricmp(a, "ERASE"))  cmd = C_ERASE;
        else if (!stricmp(a, "VERIFY")) cmd = C_VERIFY;
        else if (!stricmp(a, "LANETEST")) cmd = C_LANETEST;
        else if (!fn) fn = a;
        else { printf("unexpected argument: %s\n", a); usage(); return 1; }
    }
    if ((cmd == C_READ || cmd == C_WRITE || cmd == C_VERIFY) && !fn) {
        printf("that command needs a filename\n"); usage(); return 1;
    }

    printf("LINGO " LINGO_VER " - linear flash / SRAM card reader-writer\n");
    crc_init();
    return run_cmd(cmd, fn);
}
