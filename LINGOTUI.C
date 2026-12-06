/* LINGOTUI.C - LINGO's full-screen interface.  LINGO.C includes this file
 * (it is not compiled on its own), so it shares the engine's statics: it
 * sets the o_* options, calls run_cmd() and reads back what the run
 * learned.  80-column text mode, direct video, mouse through INT 33h when
 * a driver is loaded.  Bare LINGO starts here; any argument runs the
 * command line instead, unchanged.                                       */
#include <ctype.h>
#include <direct.h>
#include <signal.h>
#include <bios.h>
#include <malloc.h>

/* ---- keys and events ------------------------------------------------------ */
#define K_ENTER   13
#define K_ESC     27
#define K_TAB     9
#define K_BS      8
#define K_STAB    0x10F
#define K_ALTX    0x12D
#define K_F1      0x13B
#define K_F10     0x144
#define K_HOME    0x147
#define K_UP      0x148
#define K_PGUP    0x149
#define K_LEFT    0x14B
#define K_RIGHT   0x14D
#define K_END     0x14F
#define K_DOWN    0x150
#define K_PGDN    0x151
#define EV_CLICK  0x1000
#define EV_RCLICK 0x1001
#define EV_CARD   0x1002

/* ---- colours: blue and cyan, with a mono table for MDA/Hercules ---------- */
enum { A_NORM, A_BORDER, A_LABEL, A_VALUE, A_BAR, A_SEL, A_HOT, A_WARN,
       A_HEAD, A_CMD, A_DLG, A_DLGB, A_DLGW, A_BTN, A_BTNF, A_IN, A_INF,
       A_PROG, A_DIR, A_OK, A_RED, A_BADGE, A_BGOOD, A_BBAD, A_HINT, A_HINTK,
       A_HINTW, A_NATT };
static const unsigned char att_col[A_NATT] = {
    0x17, 0x1B, 0x13, 0x1F, 0x30, 0x30, 0x1E, 0x1E,
    0x1B, 0x1F, 0x30, 0x3F, 0x34, 0x17, 0x1F, 0x17, 0x1F,
    0x31, 0x1F, 0x1A, 0x1C, 0x30, 0x20, 0x4F, 0x07, 0x0F,
    0x0E };
static const unsigned char att_mono[A_NATT] = {
    0x07, 0x07, 0x07, 0x0F, 0x70, 0x70, 0x0F, 0x0F,
    0x0F, 0x0F, 0x70, 0x70, 0x70, 0x07, 0x0F, 0x07, 0x0F,
    0x70, 0x0F, 0x0F, 0x0F, 0x70, 0x70, 0x70, 0x07, 0x0F,
    0x0F };

/* ---- screen ---------------------------------------------------------------- */
static unsigned short __far *vram;
static int rows = 25, mono = 0, mode_set = 0;
static unsigned char vmode0;
static unsigned short __far *savescr;   /* 50 x 80 cells, from _fmalloc   */
static unsigned cur_pos0, cur_shape0;

/* layout: title row 0; the card box, rows 1-9; the log box; the status
 * row and the key bar at the end                                         */
#define CARD_BOT 9                      /* card box's bottom border       */
#define LOG_TOP  10                     /* log box's top border           */
#define LOG_W    78
static int log_h;                       /* log inner rows                 */

static int mouse_ok = 0, mhide = 0, m_prev = 0, ev_r, ev_c;

static void mouse(int fn)
{
    union REGS x;
    x.x.ax = fn;
    int86(0x33, &x, &x);
}
/* every screen write sits between vb() and ve(): the driver's text cursor
 * restores the cell under it when it moves, so it must be off while the
 * cell changes */
static void vb(void) { if (mouse_ok && mhide++ == 0) mouse(2); }
static void ve(void) { if (mouse_ok && --mhide == 0) mouse(1); }

static unsigned char at(int a) { return mono ? att_mono[a] : att_col[a]; }

static void vput(int r, int c, int ch, int a)
{
    if (r < 0 || r >= rows || c < 0 || c > 79) return;
    vram[r * 80 + c] = (unsigned short)((at(a) << 8) | (unsigned char)ch);
}
static void vfill(int r, int c, int n, int ch, int a)
{
    while (n-- > 0) vput(r, c++, ch, a);
}
static int vstr(int r, int c, const char *s, int a, int w)
{
    int n = 0;
    while (s[n] && n < w) { vput(r, c + n, (unsigned char)s[n], a); n++; }
    return n;
}
/* write s into w cells, padded; a string too long ends in a '>' marker */
static void vtext(int r, int c, int w, const char *s, int a)
{
    int n = (int)strlen(s);
    if (n > w && w > 1) { vstr(r, c, s, a, w - 1); vput(r, c + w - 1, 0xAF, a); return; }
    n = vstr(r, c, s, a, w);
    vfill(r, c + n, w - n, ' ', a);
}
static void vftext(int r, int c, int w, const char __far *s, int a)
{
    int n = 0;
    while (s[n] && n < w) { vput(r, c + n, (unsigned char)s[n], a); n++; }
    vfill(r, c + n, w - n, ' ', a);
}
/* "~X~" marks the hotkey letter */
static void vhot(int r, int c, int w, const char *s, int a, int ah)
{
    int n = 0, hot = 0;
    for (; *s && n < w; s++) {
        if (*s == '~') { hot = !hot; continue; }
        vput(r, c + n++, (unsigned char)*s, hot ? ah : a);
    }
    vfill(r, c + n, w - n, ' ', a);
}
static void vbox(int r1, int c1, int r2, int c2, int a, int dbl)
{
    int r;
    vput(r1, c1, dbl ? 0xC9 : 0xDA, a); vput(r1, c2, dbl ? 0xBB : 0xBF, a);
    vput(r2, c1, dbl ? 0xC8 : 0xC0, a); vput(r2, c2, dbl ? 0xBC : 0xD9, a);
    vfill(r1, c1 + 1, c2 - c1 - 1, dbl ? 0xCD : 0xC4, a);
    vfill(r2, c1 + 1, c2 - c1 - 1, dbl ? 0xCD : 0xC4, a);
    for (r = r1 + 1; r < r2; r++) {
        vput(r, c1, dbl ? 0xBA : 0xB3, a); vput(r, c2, dbl ? 0xBA : 0xB3, a);
    }
}
static void vtitle(int r, int c1, int c2, const char *t, int a)
{
    int n = (int)strlen(t);
    vstr(r, c1 + (c2 - c1 + 1 - n) / 2, t, a, n);
}
static void shade(int r, int c)
{
    if (r < 0 || r >= rows || c < 0 || c > 79) return;
    vram[r * 80 + c] = (vram[r * 80 + c] & 0x00FF) | (mono ? 0x0700 : 0x0800);
}
static void vshadow(int r1, int c1, int r2, int c2)
{
    int r, c;
    for (r = r1 + 1; r <= r2 + 1; r++) { shade(r, c2 + 1); shade(r, c2 + 2); }
    for (c = c1 + 2; c <= c2; c++) shade(r2 + 1, c);
}

static void cur_show(int r, int c)
{
    union REGS x;
    x.h.ah = 2; x.h.bh = 0; x.h.dh = (unsigned char)r; x.h.dl = (unsigned char)c;
    int86(0x10, &x, &x);
    x.h.ah = 1; x.x.cx = mono ? 0x0B0C : 0x0607;
    int86(0x10, &x, &x);
}
static void cur_hide(void)
{
    union REGS x;
    x.h.ah = 1; x.x.cx = 0x2000;
    int86(0x10, &x, &x);
}

static void video_init(void)
{
    union REGS x;
    unsigned char brows;
    x.h.ah = 0x0F; int86(0x10, &x, &x);
    vmode0 = x.h.al & 0x7F;
    if (vmode0 == 7 || *(unsigned short __far *)MK_FP(0x40, 0x63) == 0x3B4 ||
        (*(unsigned short __far *)MK_FP(0x40, 0x10) & 0x30) == 0x30) {
        mono = 1;                       /* MDA/Hercules: mode 7, CRTC 3B4,   */
        vmode0 = 7;                     /* or the equipment word says mono   */
    } else if ((vmode0 != 2 && vmode0 != 3) || x.h.ah != 80) {
        x.x.ax = 0x0003; int86(0x10, &x, &x);    /* 80x25 colour text   */
        mode_set = 1;
    }
    vram = (unsigned short __far *)MK_FP(mono ? 0xB000 : 0xB800,
                         *(unsigned short __far *)MK_FP(0x40, 0x4E));
    brows = *(unsigned char __far *)MK_FP(0x40, 0x84);   /* EGA+: rows-1 */
    rows = (brows >= 24 && brows <= 49) ? brows + 1 : 25;
    if (mode_set) rows = 25;
    log_h = rows - 4 - LOG_TOP;
    _fmemcpy(savescr, vram, rows * 160);
    x.h.ah = 3; x.h.bh = 0; int86(0x10, &x, &x);
    cur_pos0 = x.x.dx; cur_shape0 = x.x.cx;
    cur_hide();
}

static void video_done(void)
{
    union REGS x;
    if (mode_set) {
        x.h.ah = 0; x.h.al = vmode0; int86(0x10, &x, &x);
        return;
    }
    _fmemcpy(vram, savescr, rows * 160);
    x.h.ah = 1; x.x.cx = cur_shape0; int86(0x10, &x, &x);
    x.h.ah = 2; x.h.bh = 0; x.x.dx = cur_pos0; int86(0x10, &x, &x);
}

static void mouse_init(void)
{
    void (__interrupt __far *v)() = _dos_getvect(0x33);
    union REGS x;
    if (!v || *(unsigned char __far *)v == 0xCF) return;   /* no driver */
    x.x.ax = 0; int86(0x33, &x, &x);
    if (x.x.ax != 0xFFFF) return;
    mouse_ok = 1;
    x.x.ax = 7; x.x.cx = 0; x.x.dx = 639; int86(0x33, &x, &x);
    x.x.ax = 8; x.x.cx = 0; x.x.dx = rows * 8 - 1; int86(0x33, &x, &x);
}

/* ---- keyboard: BIOS only, so Ctrl-C is just a key ------------------------ */
static int key_waiting(void)
{
    return *(volatile unsigned short __far *)MK_FP(0x40, 0x1A) !=
           *(volatile unsigned short __far *)MK_FP(0x40, 0x1C);
}
static int key_read(void)
{
    unsigned k = _bios_keybrd(_KEYBRD_READ), lo = k & 0xFF;
    if (lo == 0 || lo == 0xE0) return k ? (int)(0x100 | (k >> 8)) : 0;
    return (int)lo;
}
static void key_flush(void) { while (key_waiting()) key_read(); }

/* ---- what the TUI knows -------------------------------------------------- */
static int t_sock = -1;                 /* socket in use, -1 = no controller */
static int t_card = 0;                  /* a card sits in it                 */
static int busy = 0, declined = 0;
static char busy_txt[40];
static char last_txt[64];
static int last_bad = 0;

/* card facts merged over the runs on this card; cleared when it leaves  */
static struct {
    int valid, cis, win, chip;
    unsigned char stat;
    int present, dtype, speed, manf, prod, jmfr, jinfo, funcid;
    unsigned long csize;
    char vers[128];
    int use16, bb, lane, ws;
    int ctype, org, nl, vpp12;
    unsigned char mfr, dev;
    const char *name;
    unsigned long blk, size, chipkb;
    unsigned pn, pg;
    int csr, wpr;
    unsigned long pmap;
} sn;

static void snap_clear(void)
{
    memset(&sn, 0, sizeof(sn));
    sn.csr = sn.wpr = -1;
}

static void snap_take(void)
{
    if (cur_sock != t_sock || !sock_open) return;
    sn.valid = 1; sn.stat = sock_stat;
    if (cis_read) {
        sn.cis = 1; sn.present = cis_present; sn.dtype = cis_dtype;
        sn.speed = cis_speed; sn.manf = cis_manf; sn.prod = cis_prod;
        sn.jmfr = cis_jmfr; sn.jinfo = cis_jinfo; sn.funcid = cis_funcid;
        sn.csize = cis_size; strcpy(sn.vers, cis_vers);
    }
    if (s2p_csr >= 0) { sn.csr = s2p_csr; sn.wpr = s2p_wpr; }
    if (win_known) {
        sn.win = 1; sn.use16 = use16; sn.bb = byte_broken;
        sn.lane = lane_ok; sn.ws = cur_ws;
    }
    if (probed) {
        sn.chip = 1; sn.ctype = ctype; sn.org = org; sn.nl = nlanes;
        sn.mfr = id_mfr; sn.dev = id_dev; sn.name = chip_name;
        sn.blk = blk_bytes; sn.size = card_size; sn.chipkb = chip_kb;
        sn.vpp12 = need_vpp12;
    }
    if (pairs_n) { sn.pn = pairs_n; sn.pg = pairs_got; sn.pmap = pairs_map; }
}

/* status register of our socket, read with interrupts off: a Card Services
 * poller that runs between the index write and the data read gets the
 * other's register                                                       */
static int card_now(void)
{
    unsigned char v;
    if (t_sock < 0) return 0;
    sel_sock((unsigned)t_sock);
    _disable();
    outp(pcic, 0x01 + sockoff); v = (unsigned char)inp(pcic + 1);
    _enable();
    return (v & 0x0C) == 0x0C;
}

static void pick_socket(void)
{
    int s, first = -1;
    for (s = 0; s < 8; s++) {
        sel_sock((unsigned)s);
        if (!pcic_present()) continue;
        if (first < 0) first = s;
        if ((rd(0x01) & 0x0C) == 0x0C) { t_sock = s; return; }
    }
    t_sock = first;
}

/* ---- options ---------------------------------------------------------------- */
static struct {
    unsigned long off, len, size, blk, seg;
    int type, lanes, vpp, tile, erase, verify, bus, ws, buf, crc, vdiag;
} op;
static int e_mode = 0;                  /* erase: 0 whole card, 1 range     */
static unsigned long e_off = 0, e_len = 0;

static void opts_default(void)
{
    memset(&op, 0, sizeof(op));
    op.vpp = -1; op.ws = -1; op.erase = 1; op.verify = 1;
    op.buf = 1; op.crc = 1; op.seg = 0xD000UL;
}

static void apply_opts(void)
{
    o_sock = t_sock; o_off = op.off; o_len = op.len;
    o_size = op.size; o_blk = op.blk;
    o_type = op.type; o_lanes = op.lanes; o_vpp = op.vpp; o_tile = op.tile;
    o_noerase = !op.erase; o_noverify = !op.verify;
    o_w8 = (op.bus == 1); o_w16 = (op.bus == 2); o_ws = op.ws;
    o_nobuf = !op.buf; o_nocrc = !op.crc; o_vdiag = op.vdiag;
    o_seg = (unsigned)op.seg; o_seg_forced = (op.seg != 0xD000UL);
    o_yes = 0; o_all = 0; o_probe = 0;
}

static void fmt_num(unsigned long v, char *s)
{
    if (v && !(v & 0xFFFFFUL)) sprintf(s, "%luM", v >> 20);
    else if (v && !(v & 0x3FFUL)) sprintf(s, "%luK", v >> 10);
    else if (v < 10) sprintf(s, "%lu", v);
    else sprintf(s, "0x%lX", v);
}

/* the options that differ from the defaults, as command-line switches */
static void opt_args(char *s)
{
    char n[16];
    static const char *const tn[4] = { "", "SRAM", "INTEL", "AMD" };
    s[0] = 0;
    if (op.off)  { fmt_num(op.off, n);  sprintf(s + strlen(s), " /OFF %s", n); }
    if (op.len)  { fmt_num(op.len, n);  sprintf(s + strlen(s), " /LEN %s", n); }
    if (op.size) { fmt_num(op.size, n); sprintf(s + strlen(s), " /SIZE %s", n); }
    if (op.blk)  { fmt_num(op.blk, n);  sprintf(s + strlen(s), " /BLK %s", n); }
    if (op.type) sprintf(s + strlen(s), " /TYPE %s", tn[op.type & 3]);
    if (op.lanes) sprintf(s + strlen(s), " /X%d", op.lanes);
    if (op.vpp >= 0) sprintf(s + strlen(s), " /VPP %d", op.vpp);
    if (op.tile) strcat(s, " /TILE");
    if (!op.erase) strcat(s, " /NOERASE");
    if (!op.verify) strcat(s, " /NOVERIFY");
    if (op.bus == 1) strcat(s, " /W8");
    if (op.bus == 2) strcat(s, " /W16");
    if (op.ws >= 0) sprintf(s + strlen(s), " /WS %d", op.ws);
    if (!op.buf) strcat(s, " /NOBUF");
    if (!op.crc) strcat(s, " /NOCRC");
    if (op.seg != 0xD000UL) sprintf(s + strlen(s), " /SEG %04lX", op.seg);
    if (op.vdiag) strcat(s, " /VDIAG");
}

/* ---- log ----------------------------------------------------------------------
 * Holds what the command line would print.  '\r' starts the line over, as
 * the progress counters expect; blank lines are dropped; long lines wrap. */
#define LOGN 200
static char __far *logtxt;              /* LOGN lines of 80, from _fmalloc */
static unsigned char __far *logatt;
static int log_head = 0, log_count = 0, log_view = 0;
static char curl[LOG_W + 1];
static int curn = 0, cura = A_NORM;

#define LOGL(i) (logtxt + ((log_head + (i)) % LOGN) * 80)

/* a log line: a run's command line becomes a rule with the run's name;
 * a "LABEL:" that starts a line is picked out                             */
static void log_line(int r, const char __far *s, int a)
{
    char t[LOG_W + 1], nm[12], *p;
    int n, c;
    _fstrncpy(t, s, LOG_W); t[LOG_W] = 0;
    if (a == A_CMD && t[0] == '>' && t[1] == ' ') {
        p = t + 2;
        vfill(r, 1, LOG_W, 0xC4, A_LABEL);
        if (strncmp(p, "LINGO ", 6)) {           /* "> hex view ..." */
            vput(r, 2, ' ', A_HOT); vput(r, 3 + vstr(r, 3, p, A_HOT, 72), ' ', A_HOT);
            return;
        }
        n = (int)strcspn(p + 6, " "); if (n > 10) n = 10;
        memcpy(nm, p + 6, n); nm[n] = 0;
        if (strstr(p, " /PROBE")) strcpy(nm, "PROBE");
        strlwr(nm + 1);
        vput(r, 2, ' ', A_HOT); c = 3 + vstr(r, 3, nm, A_HOT, 10); vput(r, c, ' ', A_HOT);
        n = 75 - (int)strlen(p);
        if (n < c + 2) n = c + 2;
        vput(r, n, ' ', A_BORDER);
        c = n + 1 + vstr(r, n + 1, p, A_BORDER, 77 - n);
        vput(r, c, ' ', A_BORDER);
        vput(r, 78, 0xC4, A_LABEL);
        return;
    }
    if (a == A_NORM && (p = strchr(t, ':')) != NULL && p - t < 28 &&
        (p[1] == ' ' || !p[1])) {
        n = (int)(p - t) + 1;
        vstr(r, 1, t, A_BORDER, n);
        vtext(r, 1 + n, LOG_W - n, t + n, a);
        return;
    }
    vtext(r, 1, LOG_W, t, a);
}

static void draw_log(void)
{
    int total = log_count + (curn ? 1 : 0), first, i, maxv;
    maxv = total > log_h ? total - log_h : 0;
    if (log_view > maxv) log_view = maxv;
    if (log_view < 0) log_view = 0;
    first = total - log_h - log_view;
    if (first < 0) first = 0;
    vb();
    for (i = 0; i < log_h; i++) {
        int li = first + i, r = LOG_TOP + 1 + i;
        if (li < log_count)
            log_line(r, LOGL(li), logatt[(log_head + li) % LOGN]);
        else if (li == log_count && curn) {
            curl[curn] = 0;
            log_line(r, curl, cura);
        } else
            vfill(r, 1, LOG_W, ' ', A_NORM);
    }
    vput(LOG_TOP, 76, first > 0 ? 0x1E : 0xC4, A_BORDER);      /* more above */
    vput(rows - 3, 76, log_view > 0 ? 0x1F : 0xC4, A_BORDER);  /* more below */
    ve();
}

static void log_push(void)
{
    int slot;
    if (log_count < LOGN) slot = (log_head + log_count++) % LOGN;
    else { slot = log_head; log_head = (log_head + 1) % LOGN; }
    _fmemcpy(logtxt + slot * 80, curl, curn);
    logtxt[slot * 80 + curn] = 0;
    logatt[slot] = (unsigned char)cura;
    if (log_view) log_view++;               /* a reader scrolled back stays put */
    curn = 0;
}

static void tui_text(const char *s)
{
    const char *p = s;
    int warn;
    while (*p == '\r' || *p == '\n') p++;
    warn = (p[0] == '!') || (p[0] == ' ' && p[1] == ' ' && p[2] == '!');
    for (; *s; s++) {
        if (*s == '\n') { if (curn) log_push(); continue; }
        if (*s == '\r') { curn = 0; continue; }
        if (curn == 0) {
            cura = warn ? A_WARN
                 : (s[0] == '=' && s[1] == '=') ? A_HEAD
                 : (s[0] == '>' && s[1] == ' ') ? A_CMD
                 : !strncmp(s, "  PLAN:", 7) ? A_VALUE : A_NORM;
        }
        if (curn >= LOG_W) log_push();
        curl[curn++] = (*s == '\t') ? ' ' : *s;
    }
    draw_log();
}

/* ---- panels ----------------------------------------------------------------- */
#define ACT_INFO 0
#define ACT_PROBE 1
#define ACT_HEX 2
#define ACT_READ 3
#define ACT_WRITE 4
#define ACT_VERIFY 5
#define ACT_ERASE 6
#define ACT_TOOLS 7
#define ACT_SOCKET 8
#define ACT_OPTIONS 9
#define ACT_QUIT 10
static const char act_key[] = "IPHRWVETSOQ";
/* the key bar: F1-F10, a click on a key works too; F1 is Help */
static const char *const fk_lab[10] = { "Help", "Info", "View", "Probe", "Read",
    "Write", "Verify", "Erase", "Menu", "Quit" };
static const signed char fk_act[10] = { -1, ACT_INFO, ACT_HEX, ACT_PROBE,
    ACT_READ, ACT_WRITE, ACT_VERIFY, ACT_ERASE, ACT_TOOLS, ACT_QUIT };

static void draw_title(void)
{
    char t[40];
    vb();
    vfill(0, 0, 80, ' ', A_BAR);
    vstr(0, 1, "LINGO " LINGO_VER "  linear flash / SRAM card reader-writer", A_BAR, 60);
    if (t_sock < 0) strcpy(t, "no controller");
    else sprintf(t, "socket %d", t_sock);
    vstr(0, 79 - (int)strlen(t), t, A_BAR, 20);
    ve();
}

static void draw_frame(void)
{
    vb();
    vbox(1, 0, CARD_BOT, 79, A_BORDER, 1);
    vstr(1, 2, " Card ", A_HOT, 6);
    vput(4, 0, 0xC7, A_BORDER); vfill(4, 1, 78, 0xC4, A_BORDER);
    vput(4, 79, 0xB6, A_BORDER);
    vbox(LOG_TOP, 0, rows - 3, 79, A_BORDER, 0);
    vstr(LOG_TOP, 2, " Log ", A_HOT, 5);
    ve();
}

static void ksz(unsigned long kb, char *t)          /* 20480 -> "20 MB" */
{
    if (kb >= 1024 && !(kb & 1023)) sprintf(t, "%lu MB ", kb >> 10);
    else sprintf(t, "%luK ", kb);
}

/* VERS_1 split at '|': the first two fields name the card, the rest go
 * on the line below; spaces at the ends of a field are dropped           */
static void vers_split(char *nm, char *rest)
{
    const char *s = sn.vers;
    char *d = nm, *b = nm;
    int f = 0;
    *rest = 0;
    for (;; s++) {
        if (*s && *s != '|') {
            if (*s != ' ' || (d > b && d[-1] != ' ')) *d++ = *s;
            continue;
        }
        while (d > b && d[-1] == ' ') d--;
        if (!*s) break;
        if (++f == 2) { *d = 0; d = b = rest; }
        else if (d > b) { *d++ = ' '; if (f > 2) *d++ = ' '; }
    }
    *d = 0;
}

static int badge(int c, const char *s, int a)       /* right to left */
{
    int n = (int)strlen(s);
    vstr(2, c - n, s, a, n);
    return c - n - 1;
}

static void card_kv(int r, int c, const char *l, const char *v, int a)
{
    vstr(r, c, l, A_BORDER, 7);
    vtext(r, c + 8, c < 40 ? 29 : 28, v, a);
}

static void draw_card(void)
{
    static const char *const dt[8] = { "NULL", "ROM", "OTPROM", "EPROM",
                                       "EEPROM", "FLASH", "SRAM", "DRAM" };
    static const char *const sp[8] = { "", ", 250ns", ", 200ns", ", 150ns",
                                       ", 100ns", "", "", ", ext speed" };
    char t[200], u[130], k[40];
    unsigned long kb = 0;
    int a, c, i, n, r;
    vb();
    for (r = 2; r < CARD_BOT; r++) if (r != 4) vfill(r, 1, 78, ' ', A_NORM);
    if (t_sock < 0 || !t_card || !sn.valid) {
        if (t_sock < 0) strcpy(t, "no 82365-class controller found");
        else sprintf(t, t_card ? "a card is in socket %d" :
                     "socket %d is empty - insert a card", t_sock);
        vstr(2, 3, t, t_sock < 0 ? A_WARN : A_LABEL, 70);
        ve();
        return;
    }
    /* the socket's state as badges, then the name, size and kind */
    c = 78;
    if (sn.chip && sn.ctype == T_INTEL)
        c = badge(c, sn.vpp12 ? " Vpp 12V " : " Vpp 5V ", A_BADGE);
    if ((sn.stat & 0x03) != 0x03) c = badge(c, " BVD low ", A_BBAD);
    c = badge(c, (sn.stat & 0x10) ? " WP ON " : " WP off ",
              (sn.stat & 0x10) ? A_BBAD : A_BADGE);
    c = badge(c, (sn.stat & 0x20) ? " READY " : " NOT READY ",
              (sn.stat & 0x20) ? A_BGOOD : A_BBAD);
    if (sn.pn) kb = sn.chipkb * (unsigned long)sn.nl * sn.pg;
    else if (sn.chip && sn.size) kb = sn.size >> 10;
    else if (sn.cis && sn.csize) kb = sn.csize >> 10;
    k[0] = 0;
    if (kb) ksz(kb, k);
    strcat(k, sn.funcid > 1 ? funcid_name(sn.funcid)
            : sn.chip ? (sn.ctype == T_SRAM ? "SRAM" : sn.ctype == T_UNKNOWN ? "memory" : "flash")
            : sn.dtype == 5 ? "flash" : sn.dtype > 0 ? dt[sn.dtype & 7] : "memory");
    if (sn.funcid > 1) strcat(k, " card");
    vers_split(t, u);
    if (!t[0]) strcpy(t, sn.cis ? "no VERS_1 name" : "card");
    n = (int)strlen(t); i = c - 6 - (int)strlen(k);
    if (n > i) n = i;
    vtext(2, 3, n, t, A_VALUE);
    vstr(2, 5 + n, k, A_HOT, c - 5 - n);
    vtext(3, 3, 76, u, A_LABEL);
    /* chip, blocks, IDs */
    a = A_VALUE;
    if (!sn.chip) { strcpy(t, "not asked - F4 Probe asks"); a = A_LABEL; }
    else if (sn.ctype == T_INTEL || sn.ctype == T_AMD || sn.ctype == T_SERIES1) {
        sprintf(t, "%s, %s", sn.name,
                sn.org == ORG_PAIR ? "x8 pairs" : sn.org == ORG_X16 ? "x16" : "x8");
        if (sn.ctype == T_SERIES1) { strcat(t, ", read-only"); a = A_WARN; }
    } else if (sn.ctype == T_UNKNOWN) { strcpy(t, "no ID answer"); a = A_WARN; }
    else strcpy(t, type_name(sn.ctype));
    card_kv(5, 3, "Chip", t, a);
    t[0] = 0;
    if (sn.chip && sn.blk) sprintf(t, ", %luK", sn.blk >> 10);
    if (sn.chip && sn.ctype == T_INTEL) strcat(t, sn.vpp12 ? ", Vpp 12V" : ", Vpp 5V");
    if (sn.csr >= 0) strcat(t, (sn.wpr & 0x04) ? ", locks on" : ", locks off");
    card_kv(6, 3, "Blocks", t[0] ? t + 2 : "-", A_VALUE);
    t[0] = 0;
    if (sn.cis && sn.jmfr >= 0) sprintf(t, "%02X/%02X  ", sn.jmfr, sn.jinfo);
    if (sn.cis && sn.manf >= 0) sprintf(t + strlen(t), "MANFID %04X/%04X", sn.manf, sn.prod);
    card_kv(7, 3, "JEDEC", t[0] ? t : "-", A_VALUE);
    /* window, CIS, socket */
    a = A_VALUE;
    if (!sn.win) strcpy(t, "-");
    else {
        sprintf(t, "%04X, %s", o_seg, sn.bb ? "word-only" : sn.use16 ? "16-bit" : "8-bit");
        if (sn.use16 && !sn.bb && sn.lane == 0) { strcat(t, ", lanes WRONG"); a = A_WARN; }
        else sprintf(t + strlen(t), ", %d wait", sn.ws);
    }
    card_kv(5, 42, "Window", t, a);
    a = A_VALUE;
    if (!sn.cis) strcpy(t, "-");
    else if (!sn.present) { strcpy(t, "blank - Options: Card size"); a = A_WARN; }
    else if (sn.funcid > 1) { sprintf(t, "%s function", funcid_name(sn.funcid)); a = A_WARN; }
    else if (sn.dtype >= 0)
        sprintf(t, "%s%s, %luK", dt[sn.dtype & 7], sp[sn.speed & 7], sn.csize >> 10);
    else strcpy(t, "present");
    card_kv(6, 42, "CIS", t, a);
    sprintf(t, "%d, PCIC %03X, bank %02X", t_sock, PCIC_BASE + (t_sock & ~1),
            (t_sock & 1) * 0x40);
    card_kv(7, 42, "Socket", t, A_VALUE);
    /* the chip pairs that answer Probe, or the size */
    if (sn.pn) {
        vstr(8, 3, "Pairs", A_BORDER, 5);
        c = 11;
        for (i = 0; i < (int)sn.pn && c < 43; i++) {
            int on = i < 32 && ((sn.pmap >> i) & 1);
            vput(8, c, on ? 0xFE : 'x', on ? A_OK : A_RED);
            c += sn.pn > 12 ? 1 : 2;
        }
        sprintf(t, "%u of %u answer, %luK each = %luK", sn.pg, sn.pn,
                sn.chipkb * sn.nl, kb);
        if (sn.pg != sn.pn && sn.csize) sprintf(t + strlen(t), ", CIS %luK", sn.csize >> 10);
        vtext(8, c + 1, 77 - c, t, sn.pg != sn.pn ? A_WARN : A_VALUE);
    } else {
        if (sn.chip && sn.size) sprintf(t, "%luK", sn.size >> 10);
        else if (sn.cis && sn.csize) sprintf(t, "%luK (the CIS)", sn.csize >> 10);
        else if (op.size) { fmt_num(op.size, u); sprintf(t, "%s (Options)", u); }
        else strcpy(t, "unknown - set Card size in Options");
        vstr(8, 3, "Size", A_BORDER, 4);
        vtext(8, 11, 66, t, A_VALUE);
    }
    ve();
}

/* for the forms and the file picker: a line on the bottom row */
static void status_text(const char *s)
{
    vb();
    vfill(rows - 1, 0, 80, ' ', A_BAR);
    vstr(rows - 1, 1, s, A_BAR, 68);
    vstr(rows - 1, 71, "F1 Help", A_BAR, 8);
    ve();
}

/* the status row - the last result and the options in force, or what is
 * running - and the key bar                                              */
static void draw_status(void)
{
    char t[200];
    int i, n;
    vb();
    vfill(rows - 2, 0, 80, ' ', busy ? A_BAR : A_HINT);
    if (busy) vstr(rows - 2, 1, busy_txt, A_BAR, 78);
    else {
        opt_args(t);
        n = t[0] ? (int)strlen(t) + 7 : 0;
        if (n > 40) n = 40;
        vstr(rows - 2, 1, "Last", A_HINT, 4);
        vstr(rows - 2, 6, last_txt[0] ? last_txt : "-", last_bad ? A_HINTW : A_HINTK,
             72 - n);
        if (n) {
            vstr(rows - 2, 79 - n, "options", A_HINT, 7);
            vstr(rows - 2, 86 - n, t, A_HINTK, n - 7);
        }
    }
    for (i = 0; i < 10; i++) {
        n = sprintf(t, "F%d", i + 1);
        vstr(rows - 1, i * 8, t, A_HINT, n);
        vtext(rows - 1, i * 8 + n, 8 - n, fk_lab[i], A_BAR);
    }
    ve();
}

static void draw_main(void)
{
    vb();
    draw_title(); draw_frame(); draw_card(); draw_log(); draw_status();
    ve();
}

/* ---- progress bar on the status row ------------------------------------- */
static int prog_pct = -1;
static const char *prog_what;

static void tui_progress(const char *what, unsigned long done,
                         unsigned long total, int kunits)
{
    char t[60];
    int pct, fill, i, s = (total > 0xFFFFFFUL) ? 8 : 0;
    if (!total || !(total >> s)) return;
    pct = (int)(((done >> s) * 100UL) / (total >> s));
    if (pct > 100) pct = 100;
    if (pct == prog_pct && what == prog_what) return;
    prog_pct = pct; prog_what = what;
    if (kunits) sprintf(t, " %s %luK / %luK", what, done >> 10, total >> 10);
    else sprintf(t, " %s %lu / %lu", what, done, total);
    if (can_stop) strcat(t, " - Esc stops");
    vb();
    vtext(rows - 2, 0, 39, t, A_BAR);
    fill = pct * 32 / 100;
    for (i = 0; i < 32; i++) vput(rows - 2, 39 + i, i < fill ? 0xDB : 0xB0, A_PROG);
    sprintf(t, " %3d%%", pct);
    vtext(rows - 2, 71, 9, t, A_BAR);
    ve();
}

/* ---- events -------------------------------------------------------------------- */
#ifdef TUITEST
/* Test build only (wcc -dTUITEST): keys come from TUIKEYS.TXT, one token
 * each - a single character, a key name, SNAP (screen to SCRnn.BIN),
 * CLICK r c, PLAN (a sample confirm), FAKECARD, PROG.                   */
static FILE *tk_f;
static int tk_snap = 0;
static void tk_dump(void)
{
    char n[16];
    FILE *f;
    unsigned i;
    sprintf(n, "SCR%02d.BIN", tk_snap++);
    f = fopen(n, "wb");
    if (!f) return;
    for (i = 0; i < (unsigned)rows * 80; i++) {
        fputc(vram[i] & 0xFF, f); fputc(vram[i] >> 8, f);
    }
    fclose(f);
}
static void tk_fakecard(void)
{
    t_sock = 0; t_card = 1; snap_clear();
    sn.valid = 1; sn.stat = 0x6F; sn.cis = 1; sn.present = 1; sn.dtype = 5;
    sn.speed = 3; sn.manf = 0x0089; sn.prod = 0x8422; sn.jmfr = 0x89;
    sn.jinfo = 0xA0; sn.funcid = 1; sn.csize = 20971520UL;
    strcpy(sn.vers, "Intel|Series 2+ Flash Memory Card|S2E20SW|Rev 1.0");
    sn.win = 1; sn.use16 = 1; sn.lane = 1; sn.ws = 0;
    sn.chip = 1; sn.ctype = T_INTEL; sn.org = ORG_PAIR; sn.nl = 2;
    sn.mfr = 0x89; sn.dev = 0xA0; sn.name = "Intel 28F016SA";
    sn.blk = 131072UL; sn.size = 20971520UL; sn.chipkb = 2048; sn.vpp12 = 1;
    sn.pn = 5; sn.pg = 4; sn.pmap = 0x0B; sn.csr = 0x80; sn.wpr = 0x04;
    strcpy(last_txt, "INFO: done");
}
static int tk_next(void)
{
    static const struct { const char *n; int k; } kn[] = {
        { "UP", K_UP }, { "DOWN", K_DOWN }, { "LEFT", K_LEFT },
        { "RIGHT", K_RIGHT }, { "ENTER", K_ENTER }, { "ESC", K_ESC },
        { "TAB", K_TAB }, { "STAB", K_STAB }, { "BS", K_BS },
        { "PGUP", K_PGUP }, { "PGDN", K_PGDN }, { "HOME", K_HOME },
        { "END", K_END }, { "SP", ' ' },
        { "RCLICK", EV_RCLICK } };
    char w[32];
    int i;
    for (;;) {
        if (fscanf(tk_f, "%31s", w) != 1) {
            tui_on = 0; video_done(); exit(2);   /* script ran out */
        }
        if (strlen(w) == 1) return (unsigned char)w[0];
        if (w[0] == 'F' && isdigit((unsigned char)w[1])) return K_F1 + atoi(w + 1) - 1;
        for (i = 0; i < (int)(sizeof(kn) / sizeof(kn[0])); i++)
            if (!strcmp(w, kn[i].n)) return kn[i].k;
        if (!strcmp(w, "SNAP")) { tk_dump(); continue; }
        if (!strcmp(w, "FONT")) {                /* the 8x16 ROM font */
            union REGPACK g;
            FILE *f = fopen("FONT.BIN", "wb");
            memset(&g, 0, sizeof(g));
            g.w.ax = 0x1130; g.h.bh = 6;
            intr(0x10, &g);
            if (f) {
                unsigned char __far *q = (unsigned char __far *)MK_FP(g.w.es, g.w.bp);
                for (i = 0; i < 4096; i++) fputc(q[i], f);
                fclose(f);
            }
            continue;
        }
        if (!strcmp(w, "CLICK")) {
            fscanf(tk_f, "%d %d", &ev_r, &ev_c);
            return EV_CLICK;
        }
        if (!strcmp(w, "FAKECARD")) { tk_fakecard(); draw_main(); continue; }
        if (!strcmp(w, "PROG")) {
            busy = 1; prog_pct = -1;
            tui_progress("read", 6291456UL, 16777216UL, 1);
            tk_dump();
            busy = 0; draw_status();
            continue;
        }
        if (!strcmp(w, "PLAN")) {
            tui_text("> LINGO WRITE C:\\LINGO\\425P7.IMG /S 0\n");
            tui_text("  PLAN: WRITE C:\\LINGO\\425P7.IMG (4194304 bytes) -> card @ 0x0\n");
            tui_text("        Intel-CUI flash, Intel 28F016SA x8 pair, Vpp 12V, buffered x2\n");
            tui_text("        ERASE blocks 0-31 of 128K first - data will be WIPED!\n");
            tui_confirm();
            continue;
        }
    }
}
#endif

static int get_event(int poll)
{
    unsigned long t0 = ticks();
    union REGS x;
#ifdef TUITEST
    if (tk_f) return tk_next();
#endif
    for (;;) {
        if (key_waiting()) {
            int k = key_read();
            if (k) return k;
            continue;
        }
        if (mouse_ok) {
            x.x.ax = 3; int86(0x33, &x, &x);
            if ((x.x.bx & 1) && !(m_prev & 1)) {
                m_prev = x.x.bx; ev_r = x.x.dx >> 3; ev_c = x.x.cx >> 3;
                return EV_CLICK;
            }
            if ((x.x.bx & 2) && !(m_prev & 2)) { m_prev = x.x.bx; return EV_RCLICK; }
            m_prev = x.x.bx;
        }
        int86(0x28, &x, &x);         /* DOS idle: lets TSRs (COMRADE) run file ops */
        if (poll && ticks() - t0 >= 9) {         /* twice a second */
            t0 = ticks();
            if (card_now() != t_card) return EV_CARD;
        }
    }
}

/* ---- dialogs -------------------------------------------------------------------- */
static int dr1, dc1, dr2, dc2;
static int btn_n, btn_r, btn_c[4], btn_w[4];

static void dlg_frame(int h, int w, const char *title)
{
    int r;
    if (w > 78) w = 78;
    if (h > rows - 1) h = rows - 1;
    dr1 = (rows - h) / 2; dc1 = (80 - w) / 2;
    dr2 = dr1 + h - 1;    dc2 = dc1 + w - 1;
    vb();
    for (r = dr1; r <= dr2; r++) vfill(r, dc1, w, ' ', A_DLG);
    vbox(dr1, dc1, dr2, dc2, A_DLGB, 1);
    vtitle(dr1, dc1, dc2, title, A_DLGB);
    vshadow(dr1, dc1, dr2, dc2);
    ve();
}

static void dlg_buttons(int r, const char *const *lab, int n, int focus)
{
    int i, tot = 0, c, l;
    for (i = 0; i < n; i++) tot += (int)strlen(lab[i]) + 4 + (i ? 3 : 0);
    c = dc1 + (dc2 - dc1 + 1 - tot) / 2;
    btn_n = n; btn_r = r;
    vb();
    for (i = 0; i < n; i++) {
        int a = (i == focus) ? A_BTNF : A_BTN;
        l = (int)strlen(lab[i]);
        btn_c[i] = c; btn_w[i] = l + 4;
        vput(r, c, (i == focus) ? 0x10 : '[', a);
        vput(r, c + 1, ' ', a);
        vstr(r, c + 2, lab[i], a, l);
        vput(r, c + 2 + l, ' ', a);
        vput(r, c + 3 + l, (i == focus) ? 0x11 : ']', a);
        c += l + 7;
    }
    ve();
}

static int btn_hit(void)
{
    int i;
    if (ev_r != btn_r) return -1;
    for (i = 0; i < btn_n; i++)
        if (ev_c >= btn_c[i] && ev_c < btn_c[i] + btn_w[i]) return i;
    return -1;
}

/* Lines and buttons; returns the button chosen, -1 for Esc.  strict is the
 * confirm rule: Y says yes, navigation moves, every other key says no -
 * the same "next key decides" the command line's Y/N prompt has.        */
static int dialog(const char *title, const char *const *ln, int nl,
                  const unsigned char *la, const char *const *btn, int nb,
                  int focus, int strict)
{
    int i, w = (int)strlen(title) + 8, k, b;
    for (i = 0; i < nl; i++) if ((int)strlen(ln[i]) + 6 > w) w = (int)strlen(ln[i]) + 6;
    if (w < 34) w = 34;
    dlg_frame(nl + 4, w, title);
    vb();
    for (i = 0; i < nl; i++)
        vtext(dr1 + 1 + i, dc1 + 3, dc2 - dc1 - 4, ln[i], la ? la[i] : A_DLG);
    ve();
    for (;;) {
        dlg_buttons(dr2 - 1, btn, nb, focus);
        k = get_event(0);
        if (k == EV_CLICK) { if ((b = btn_hit()) >= 0) return b; continue; }
        if (k == EV_RCLICK) return -1;
        if (k == K_TAB || k == K_RIGHT) { focus = (focus + 1) % nb; continue; }
        if (k == K_STAB || k == K_LEFT) { focus = (focus + nb - 1) % nb; continue; }
        if (k == K_ENTER) return focus;
        if (nb == 2 && (k == 'y' || k == 'Y')) return 0;
        if (nb == 2 && (k == 'n' || k == 'N')) return 1;
        if (k == K_ESC) return -1;
        if (strict) return 1;
    }
}

static int askyn(const char *title, const char *l1, const char *l2)
{
    static const char *const yn[2] = { "Yes", "No" };
    const char *ln[2];
    int n = 0, r;
    ln[n++] = l1;
    if (l2) ln[n++] = l2;
    r = dialog(title, ln, n, NULL, yn, 2, 1, 0);
    draw_main();
    return r == 0;
}

static void msgbox(const char *title, const char *l1, const char *l2)
{
    static const char *const ok[1] = { "OK" };
    const char *ln[2];
    int n = 0;
    ln[n++] = l1;
    if (l2) ln[n++] = l2;
    dialog(title, ln, n, NULL, ok, 1, 0, 0);
    draw_main();
}

/* The engine's confirm(): show its PLAN - the last "  PLAN:" line and what
 * follows - and let Y, or a click on Yes, go ahead.  Type-ahead is dropped
 * first, so nothing typed before the plan was on screen can answer it.   */
static int tui_confirm(void)
{
    static const char *const yn[2] = { "Yes", "No" };
    static char tl[8][80];
    const char *ln[9];
    unsigned char la[9];
    int i, n = 0, start = -1, yes;
    for (i = log_count - 1; i >= 0 && i >= log_count - 8; i--)
        if (!_fstrncmp(LOGL(i), "  PLAN:", 7)) { start = i; break; }
    if (start < 0) start = log_count ? log_count - 1 : 0;
    for (i = start; i < log_count && n < 7; i++) {
        _fstrcpy(tl[n], LOGL(i));
        ln[n] = (tl[n][0] == ' ' && tl[n][1] == ' ') ? tl[n] + 2 : tl[n];
        la[n] = strstr(tl[n], "WIPED") ? A_DLGW : A_DLG;
        n++;
    }
    ln[n] = ""; la[n++] = A_DLG;
    ln[n] = "Y goes ahead.  Any other key cancels."; la[n++] = A_DLG;
    key_flush();
    yes = (dialog(" Confirm ", ln, n, la, yn, 2, 1, 1) == 0);
    draw_main();
    prog_pct = -1;                               /* redraw the bar next tick */
    tui_text(yes ? "  proceed? (Y/N) Y\n" : "  proceed? (Y/N) N\n");
    if (!yes) declined = 1;
    return yes;
}

/* one-line editor; returns 1 Enter, 0 Esc, 2 Tab/Down, 3 Shift-Tab/Up,
 * 4 a click (accepted; ev_r/ev_c say where)                              */
static int edit_line(int r, int c, int w, char *s, int max, int first)
{
    int n, k, off;
    if (first) { s[0] = (char)first; s[1] = 0; }
    n = (int)strlen(s);
    for (;;) {
        off = (n >= w) ? n - w + 1 : 0;
        vb(); vtext(r, c, w, s + off, A_INF); ve();
        cur_show(r, c + n - off);
        k = get_event(0);
        if (k == K_ENTER) { cur_hide(); return 1; }
        if (k == K_ESC || k == EV_RCLICK) { cur_hide(); return 0; }
        if (k == K_TAB || k == K_DOWN) { cur_hide(); return 2; }
        if (k == K_STAB || k == K_UP) { cur_hide(); return 3; }
        if (k == EV_CLICK) { cur_hide(); return 4; }
        if (k == K_BS) { if (n) s[--n] = 0; continue; }
        if (k >= 32 && k < 127 && n < max) { s[n++] = (char)k; s[n] = 0; }
    }
}

/* ---- forms: the Options and Erase dialogs ---------------------------------- */
#define F_ENUM 0
#define F_NUM  1
#define F_SEG  2
struct fld {
    const char *label;
    int kind;
    int *ival;                          /* enum: the option itself           */
    const int *vals;                    /*       its allowed values          */
    const char *const *names;
    int n;
    unsigned long *lval;                /* number                            */
    const char *zero;                   /*       how 0 reads                 */
    const char *hint;
};

static void fld_text(struct fld *f, char *t)
{
    int i;
    if (f->kind == F_ENUM) {
        for (i = 0; i < f->n; i++) if (f->vals[i] == *f->ival) break;
        strcpy(t, i < f->n ? f->names[i] : "?");
    } else if (f->kind == F_SEG) sprintf(t, "%04lX", *f->lval);
    else if (!*f->lval) strcpy(t, f->zero);
    else fmt_num(*f->lval, t);
}

static void fld_cycle(struct fld *f, int d)
{
    int i;
    for (i = 0; i < f->n; i++) if (f->vals[i] == *f->ival) break;
    if (i >= f->n) i = 0;
    *f->ival = f->vals[(i + d + f->n) % f->n];
}

/* edit a number in place; 1 = changed, 0 = left alone */
static int fld_edit(struct fld *f, int r, int c, int w, int first)
{
    char s[24];
    unsigned long v;
    char *e;
    if (first) s[0] = 0;
    else if (f->kind == F_SEG) sprintf(s, "%04lX", *f->lval);
    else if (*f->lval) fmt_num(*f->lval, s);
    else s[0] = 0;
    if (edit_line(r, c, w, s, 20, first) == 0) return 0;
    if (f->kind == F_SEG) {
        v = strtoul(s, &e, 16);
        if (*e || (v & 0xFF) || v < 0xA000UL || v > 0xF800UL) {
            msgbox(" Window segment ", "A page-aligned upper-memory segment,",
                   "A000 to F800 (D000 is the default).");
            return 0;
        }
    } else v = s[0] ? parsenum(s) : 0;
    *f->lval = v;
    return 1;
}

/* returns the button pressed, -1 for Esc; fields change in place */
static int form(const char *title, struct fld *f, int nf,
                const char *const *btn, int nb)
{
    int lw = 0, vw = 22, w, i, foc = 0, k, b, r, vc, n = nf + nb;
    char t[40];
    for (i = 0; i < nf; i++) if ((int)strlen(f[i].label) > lw) lw = (int)strlen(f[i].label);
    w = lw + vw + 10;
    dlg_frame(nf + 4, w, title);
    vc = dc1 + 4 + lw + 2;
    for (;;) {
        vb();
        for (i = 0; i < nf; i++) {
            r = dr1 + 1 + i;
            vput(r, dc1 + 2, i == foc ? 0x10 : ' ', A_DLG);
            vtext(r, dc1 + 4, lw, f[i].label, A_DLG);
            fld_text(&f[i], t);
            if (f[i].kind == F_ENUM) {
                vtext(r, vc, vw, t, i == foc ? A_INF : A_DLG);
                vput(r, vc + vw - 2, 0x11, i == foc ? A_INF : A_DLG);
                vput(r, vc + vw - 1, 0x10, i == foc ? A_INF : A_DLG);
            } else vtext(r, vc, vw, t, i == foc ? A_INF : A_DLG);
        }
        ve();
        dlg_buttons(dr2 - 1, btn, nb, foc >= nf ? foc - nf : -1);
        status_text(foc < nf ? f[foc].hint
                    : "Tab moves, Enter chooses, Esc cancels");
        k = get_event(0);
        if (k == EV_CLICK) {
            if ((b = btn_hit()) >= 0) return b;
            i = ev_r - dr1 - 1;
            if (i >= 0 && i < nf && ev_c >= dc1 + 2 && ev_c <= dc2 - 2) {
                foc = i;
                if (f[i].kind == F_ENUM) fld_cycle(&f[i], ev_c == vc + vw - 2 ? -1 : 1);
                else fld_edit(&f[i], dr1 + 1 + i, vc, vw, 0);
            }
            continue;
        }
        if (k == EV_RCLICK || k == K_ESC) return -1;
        if (k == K_F10) return 0;
        if (k == K_UP || k == K_STAB) { foc = (foc + n - 1) % n; continue; }
        if (k == K_DOWN || k == K_TAB) { foc = (foc + 1) % n; continue; }
        if (foc >= nf) {                         /* on a button            */
            if (k == K_LEFT) foc = (foc - nf + nb - 1) % nb + nf;
            else if (k == K_RIGHT) foc = (foc - nf + 1) % nb + nf;
            else if (k == K_ENTER) return foc - nf;
            continue;
        }
        if (f[foc].kind == F_ENUM) {
            if (k == K_LEFT) fld_cycle(&f[foc], -1);
            else if (k == K_RIGHT || k == ' ' || k == K_ENTER) fld_cycle(&f[foc], 1);
        } else {
            if (k == K_ENTER) fld_edit(&f[foc], dr1 + 1 + foc, vc, vw, 0);
            else if (k > 32 && k < 127) fld_edit(&f[foc], dr1 + 1 + foc, vc, vw, k);
        }
    }
}

static const int v_type[4] = { 0, T_INTEL, T_AMD, T_SRAM };
static const char *const n_type[4] = { "auto", "Intel", "AMD", "SRAM" };
static const int v_lanes[3] = { 0, 1, 2 };
static const char *const n_lanes[3] = { "auto", "x1 - one chip", "x2 - a pair" };
static const int v_vpp[4] = { -1, 0, 5, 12 };
static const char *const n_vpp[4] = { "auto", "off", "5V", "12V" };
static const int v_off_on[2] = { 0, 1 };
static const char *const n_off_on[2] = { "off", "on" };
static const int v_on_off[2] = { 1, 0 };
static const char *const n_on_off[2] = { "on", "off" };
static const int v_bus[3] = { 0, 1, 2 };
static const char *const n_bus[3] = { "auto", "8-bit only", "word only" };
static const int v_ws[5] = { -1, 0, 1, 2, 3 };
static const char *const n_ws[5] = { "auto", "0", "1", "2", "3" };

static struct fld f_opt[] = {
 { "Offset", F_NUM, NULL, NULL, NULL, 0, &op.off, "0",
   "Card byte offset where Read, Write and Verify start" },
 { "Length", F_NUM, NULL, NULL, NULL, 0, &op.len, "all",
   "How many bytes; all = the whole card or the whole file" },
 { "Card size", F_NUM, NULL, NULL, NULL, 0, &op.size, "auto",
   "Override the size - a blank CIS, or a CIS that is wrong" },
 { "Erase block", F_NUM, NULL, NULL, NULL, 0, &op.blk, "auto",
   "Override the erase-block size (all chips of a block together)" },
 { "Chip type", F_ENUM, &op.type, v_type, n_type, 4, NULL, NULL,
   "Force the command set when the probe gets it wrong" },
 { "Byte lanes", F_ENUM, &op.lanes, v_lanes, n_lanes, 3, NULL, NULL,
   "Force one chip, or two interleaved on the byte lanes" },
 { "Vpp", F_ENUM, &op.vpp, v_vpp, n_vpp, 4, NULL, NULL,
   "Programming voltage; auto follows the chip table" },
 { "Tile file to fill", F_ENUM, &op.tile, v_off_on, n_off_on, 2, NULL, NULL,
   "Repeat a small image across the card, as a small ROM mirrors" },
 { "Erase before write", F_ENUM, &op.erase, v_on_off, n_on_off, 2, NULL, NULL,
   "Off only for a card that is already erased" },
 { "Verify after write", F_ENUM, &op.verify, v_on_off, n_on_off, 2, NULL, NULL,
   "Read the card back and compare it after writing" },
 { "Bus cycles", F_ENUM, &op.bus, v_bus, n_bus, 3, NULL, NULL,
   "8-bit only = /W8, word only = /W16; auto tests the card" },
 { "Wait states", F_ENUM, &op.ws, v_ws, n_ws, 5, NULL, NULL,
   "Window wait states; auto adds them until reads hold still" },
 { "Buffered writes", F_ENUM, &op.buf, v_on_off, n_on_off, 2, NULL, NULL,
   "Use the chip's write buffer when it has one" },
 { "CRC-32 on read", F_ENUM, &op.crc, v_on_off, n_on_off, 2, NULL, NULL,
   "Checksum the dump while reading it" },
 { "Window segment", F_SEG, NULL, NULL, NULL, 0, &op.seg, NULL,
   "Host memory for the two 16K windows, A000-F800" },
 { "Vpp trace", F_ENUM, &op.vdiag, v_off_on, n_off_on, 2, NULL, NULL,
   "Log register 0x02 on every Vpp change" },
};
#define NOPT (sizeof(f_opt) / sizeof(f_opt[0]))

static void options_dialog(void)
{
    static const char *const b[3] = { "OK", "Defaults", "Cancel" };
    unsigned char save[sizeof(op)];
    int r;
    memcpy(save, &op, sizeof(op));
    for (;;) {
        r = form(" Options ", f_opt, NOPT, b, 3);
        if (r != 1) break;
        opts_default();
        draw_main();
    }
    if (r != 0) memcpy(&op, save, sizeof(op));
    draw_main();
}

/* ---- files ------------------------------------------------------------------------ */
#define MAXENT 200
struct ent { char name[13]; char dir; unsigned long size; };
static struct ent __far *ents;          /* MAXENT, from _fmalloc          */
static int nent;
static char t_dir[96];                  /* picker directory, ends in '\'    */
static char fn_read[96] = "", fn_write[96] = "";

static void dir_slash(char *d)
{
    int n = (int)strlen(d);
    if (n && d[n - 1] != '\\') { d[n] = '\\'; d[n + 1] = 0; }
}

/* "C:\A\..\B\.\C" -> "C:\B\C"; p starts "X:\" */
static void normpath(char *p)
{
    char out[96], comp[16];
    int n = 3, k, trail = p[strlen(p) - 1] == '\\';
    char *s = p + 3;
    memcpy(out, p, 3);
    while (*s) {
        k = 0;
        while (*s && *s != '\\') { if (k < 15) comp[k++] = *s; s++; }
        comp[k] = 0;
        if (*s == '\\') s++;
        if (!k || !strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) {
            if (n > 3) { n--; while (n > 3 && out[n - 1] != '\\') n--; }
            continue;
        }
        if (n + k + 1 >= (int)sizeof(out) - 1) break;
        memcpy(out + n, comp, k); n += k; out[n++] = '\\';
    }
    if (!trail && n > 3) n--;
    out[n] = 0;
    strcpy(p, out);
}

static void full_path(const char *nm, char *out)
{
    if (nm[0] && nm[1] == ':') {
        out[0] = nm[0]; out[1] = ':'; out[2] = '\\';
        strcpy(out + 3, nm[2] == '\\' ? nm + 3 : nm + 2);
    } else if (nm[0] == '\\') {
        out[0] = t_dir[0]; out[1] = ':'; strcpy(out + 2, nm);
    } else {
        strcpy(out, t_dir); strcat(out, nm);
    }
    strupr(out);
    normpath(out);
}

static int is_dir(const char *p)
{
    struct find_t ft;
    if (strlen(p) <= 3) return 1;                    /* a root            */
    return !_dos_findfirst(p, _A_SUBDIR | _A_HIDDEN | _A_SYSTEM, &ft)
           && (ft.attrib & _A_SUBDIR);
}

static int is_file(const char *p)
{
    struct find_t ft;
    return !_dos_findfirst(p, _A_HIDDEN | _A_SYSTEM, &ft) && !(ft.attrib & _A_SUBDIR);
}

static int ent_before(int a, int b)
{
    if (ents[a].dir != ents[b].dir) return ents[a].dir > ents[b].dir;
    return _fstrcmp(ents[a].name, ents[b].name) < 0;
}

static void load_dir(void)
{
    struct find_t ft;
    struct ent tmp;
    char pat[110];
    int i, j;
    unsigned rc;
    nent = 0;
    if (strlen(t_dir) > 3) {
        _fstrcpy(ents[0].name, ".."); ents[0].dir = 2; ents[0].size = 0;
        nent = 1;
    }
    strcpy(pat, t_dir); strcat(pat, "*.*");
    rc = _dos_findfirst(pat, _A_SUBDIR, &ft);
    while (!rc && nent < MAXENT) {
        if (ft.name[0] != '.') {
            _fstrcpy(ents[nent].name, ft.name);
            ents[nent].dir = (ft.attrib & _A_SUBDIR) ? 1 : 0;
            ents[nent].size = ft.size;
            nent++;
        }
        rc = _dos_findnext(&ft);
    }
    for (i = 1; i < nent; i++)                       /* insertion sort    */
        for (j = i; j > 0 && ent_before(j, j - 1); j--) {
            tmp = ents[j]; ents[j] = ents[j - 1]; ents[j - 1] = tmp;
        }
}

static void dir_up(void)
{
    int n = (int)strlen(t_dir);
    if (n <= 3) return;
    n--;                                             /* past the last '\' */
    while (n > 3 && t_dir[n - 1] != '\\') n--;
    t_dir[n] = 0;
}

/* Choose a file.  save: Read's "to which file" - the name may be new.
 * Returns 1 with the full path in out.                                  */
static int pick_file(const char *title, int save, char *out, const char *def)
{
    static const char *const b[2] = { "OK", "Cancel" };
    char nm[80], full[110], sz[16];
    int h, lh, lr, sel = 0, top = 0, foc = save ? 1 : 0, k, i, r, a;
    strcpy(nm, def);
    load_dir();
    for (i = 0; i < nent; i++)
        if (!_fstricmp(ents[i].name, def)) { sel = i; break; }
    h = rows - 2; if (h > 22) h = 22;
    lh = h - 7;
    for (;;) {
        if (sel >= nent) sel = nent ? nent - 1 : 0;
        if (sel < 0) sel = 0;
        if (sel < top) top = sel;
        if (sel >= top + lh) top = sel - lh + 1;
        dlg_frame(h, 62, title);
        lr = dr1 + 3;
        vb();
        vtext(dr1 + 1, dc1 + 2, 58, t_dir, A_DLG);
        vbox(dr1 + 2, dc1 + 2, dr1 + 3 + lh, dc2 - 2, A_DLG, 0);
        for (i = 0; i < lh; i++) {
            int e = top + i;
            r = lr + i;
            if (e >= nent) { vfill(r, dc1 + 3, 56, ' ', A_IN); continue; }
            a = (e == sel) ? (foc == 0 ? A_SEL : A_INF) : ents[e].dir ? A_DIR : A_IN;
            vfill(r, dc1 + 3, 56, ' ', a);
            vftext(r, dc1 + 4, 12, ents[e].name, a);
            if (ents[e].dir) vstr(r, dc1 + 44, "<DIR>", a, 5);
            else { sprintf(sz, "%10lu", ents[e].size); vstr(r, dc1 + 44, sz, a, 10); }
        }
        if (top > 0) vput(dr1 + 2, dc2 - 4, 0x1E, A_DLG);
        if (top + lh < nent) vput(dr1 + 3 + lh, dc2 - 4, 0x1F, A_DLG);
        vstr(dr2 - 2, dc1 + 2, "File:", A_DLG, 5);
        vtext(dr2 - 2, dc1 + 8, 52, nm, A_IN);
        ve();
        dlg_buttons(dr2 - 1, b, 2, foc >= 2 ? foc - 2 : -1);
        status_text("Enter opens, Tab moves, Backspace goes up, Esc cancels");
        if (foc == 1) {
            k = edit_line(dr2 - 2, dc1 + 8, 52, nm, 64, 0);
            if (k == 0) { draw_main(); return 0; }
            if (k == 2) { foc = 2; continue; }
            if (k == 3) { foc = 0; continue; }
            if (k == 4) k = EV_CLICK;
            else k = K_ENTER;
        } else k = get_event(0);

        if (k == EV_RCLICK || k == K_ESC) { draw_main(); return 0; }
        if (k == EV_CLICK) {
            if ((i = btn_hit()) >= 0) { if (i == 1) { draw_main(); return 0; } foc = 2; k = K_ENTER; }
            else if (ev_r >= lr && ev_r < lr + lh && ev_c > dc1 + 2 && ev_c < dc2 - 2) {
                i = top + ev_r - lr;
                if (i >= nent) continue;
                if (i == sel && foc == 0) k = K_ENTER;
                else { sel = i; foc = 0; if (!ents[i].dir) _fstrcpy(nm, ents[i].name); continue; }
            } else if (ev_r == dr1 + 2) { sel -= lh; if (sel < 0) sel = 0; continue; }
            else if (ev_r == dr1 + 3 + lh) { sel += lh; continue; }
            else if (ev_r == dr2 - 2) { foc = 1; continue; }
            else continue;
        }
        if (k == K_TAB) { foc = (foc + 1) % 4; continue; }
        if (k == K_STAB) { foc = (foc + 3) % 4; continue; }
        if (foc == 3 && k == K_ENTER) { draw_main(); return 0; }
        if (foc >= 2 && (k == K_LEFT || k == K_RIGHT)) { foc = (foc == 2) ? 3 : 2; continue; }
        if (k == K_ENTER && (foc == 1 || foc == 2) && nm[0]) {
            full_path(nm, full);
            if (is_dir(full)) {
                strcpy(t_dir, full); dir_slash(t_dir);
                load_dir(); sel = top = 0; nm[0] = 0; foc = 0;
                continue;
            }
            if (!save && !is_file(full)) {
                msgbox(" No such file ", full, NULL);
                continue;
            }
            strcpy(out, full);
            i = (int)(strrchr(full, '\\') - full) + 1;
            memcpy(t_dir, full, i); t_dir[i] = 0;
            draw_main();
            return 1;
        }
        if (foc != 0 && k != K_ENTER) continue;
        /* the list */
        if (k == K_UP && sel > 0) sel--;
        else if (k == K_DOWN && sel + 1 < nent) sel++;
        else if (k == K_PGUP) { sel -= lh - 1; if (sel < 0) sel = 0; }
        else if (k == K_PGDN) sel += lh - 1;
        else if (k == K_HOME) sel = 0;
        else if (k == K_END) sel = nent - 1;
        else if (k == K_BS) { dir_up(); load_dir(); sel = top = 0; }
        else if (k == K_ENTER && sel < nent) {
            if (ents[sel].dir == 2) { dir_up(); load_dir(); sel = top = 0; }
            else if (ents[sel].dir) {
                _fstrcpy(nm, ents[sel].name);
                strcat(t_dir, nm); strcat(t_dir, "\\");
                nm[0] = 0; load_dir(); sel = top = 0;
            } else {
                strcpy(out, t_dir); _fstrcpy(out + strlen(out), ents[sel].name);
                draw_main();
                return 1;
            }
        } else if (nent && k > 32 && k < 127) {      /* jump by first letter */
            for (i = 1; i <= nent; i++) {
                int e = (sel + i) % nent;
                if (toupper(ents[e].name[0]) == toupper(k)) { sel = e; break; }
            }
        }
        if (sel < nent && !ents[sel].dir) _fstrcpy(nm, ents[sel].name);
    }
}

/* ---- actions ------------------------------------------------------------------- */
#define TF_PROBE 1
#define TF_ALL   2
#define TF_RANGE 4

static int tui_run(int cmd, const char *fn, int fl)
{
    static const char *const cn[6] = { "INFO", "READ", "WRITE", "ERASE",
                                       "VERIFY", "LANETEST" };
    char args[200], line[400];
    unsigned long so = op.off, sl = op.len;
    const char *base;
    int r;
    if (cmd == C_ERASE) {                        /* the erase form's range */
        op.off = (fl & TF_RANGE) ? e_off : 0;
        op.len = (fl & TF_RANGE) ? e_len : 0;
    }
    apply_opts();
    opt_args(args);
    op.off = so; op.len = sl;
    if (fl & TF_PROBE) o_probe = 1;
    if (fl & TF_ALL) o_all = 1;
    sprintf(line, "> LINGO %s%s%s%s", cn[cmd], fn ? " " : "", fn ? fn : "",
            (fl & TF_PROBE) ? " /PROBE" : (fl & TF_ALL) ? " /ALL" : "");
    if (t_sock >= 0) sprintf(line + strlen(line), " /S %d", t_sock);
    strcat(line, args);
    strcat(line, "\n");
    log_view = 0;
    tui_text(line);
    busy = 1; prog_pct = -1; prog_what = NULL; declined = 0;
    sprintf(busy_txt, "working: %s ...", cn[cmd]);
    draw_status();
    r = run_cmd(cmd, fn);
    busy = 0;
    snap_take();
    t_card = card_now();
    if (!t_card) snap_clear();
    base = fn ? strrchr(fn, '\\') : NULL;
    base = base ? base + 1 : fn;
    sprintf(last_txt, "%s%s%s: %s", (fl & TF_PROBE) ? "PROBE" : cn[cmd],
            base ? " " : "", base ? base : "",
            declined ? "cancelled" : stopped ? "stopped by Esc" :
            r ? "FAILED - see the log" : "done");
    last_bad = r && !declined && !stopped;
    if (log_count && !declined && !stopped) {
        unsigned char __far *la = logatt + (log_head + log_count - 1) % LOGN;
        if (*la == A_NORM)
            *la = (unsigned char)(r || pairs_got != pairs_n ? A_WARN : A_OK);
    }
    key_flush();                     /* keys pressed during the run act on nothing */
    draw_main();
    return r;
}

static void do_read(void)
{
    char fn[110];
    if (!pick_file(" Read the card into which file? ", 1, fn,
                   fn_read[0] ? fn_read : "CARD.IMG")) return;
    if (is_file(fn) && !askyn(" Read ", fn, "exists - replace it?")) return;
    strcpy(fn_read, strrchr(fn, '\\') + 1);
    tui_run(C_READ, fn, 0);
}

static void do_file(int cmd)
{
    char fn[110];
    if (!pick_file(cmd == C_WRITE ? " Write which file to the card? "
                                   : " Verify the card against which file? ",
                   0, fn, fn_write)) return;
    strcpy(fn_write, strrchr(fn, '\\') + 1);
    tui_run(cmd, fn, 0);
}

static const int v_emode[2] = { 0, 1 };
static const char *const n_emode[2] = { "whole card", "range below" };
static struct fld f_erase[] = {
 { "Erase", F_ENUM, &e_mode, v_emode, n_emode, 2, NULL, NULL,
   "The whole card, or the offset and length below" },
 { "Offset", F_NUM, NULL, NULL, NULL, 0, &e_off, "0",
   "Card byte offset; the erase covers whole blocks" },
 { "Length", F_NUM, NULL, NULL, NULL, 0, &e_len, "-",
   "Bytes from the offset; the erase rounds out to whole blocks" },
};

static void do_erase(void)
{
    static const char *const b[2] = { "Erase", "Cancel" };
    int r = form(" Erase ", f_erase, 3, b, 2);
    draw_main();
    if (r != 0) return;
    if (e_mode && !e_len) { msgbox(" Erase ", "Give a length for the range.", NULL); return; }
    tui_run(C_ERASE, NULL, e_mode ? TF_RANGE : TF_ALL);
}

static void save_log(void)
{
    char fn[110], ln[160];
    FILE *f;
    int i;
    if (!pick_file(" Save the log as ", 1, fn, "LINGO.LOG")) return;
    if (is_file(fn) && !askyn(" Save log ", fn, "exists - replace it?")) return;
    f = fopen(fn, "w");
    if (!f) { msgbox(" Save log ", "Cannot create", fn); return; }
    for (i = 0; i < log_count; i++) {
        _fstrcpy(ln, LOGL(i));
        fputs(ln, f); fputs("\n", f);
    }
    i = ferror(f);
    fclose(f);
    sprintf(ln, i ? "  ! could not write all of %s\n" : "  log saved to %s\n", fn);
    tui_text(ln);
}

/* a short list of choices; returns the index or -1 */
static int popup(const char *title, const char *const *it, int n)
{
    int i, w = 0, sel = 0, k;
    for (i = 0; i < n; i++) if ((int)strlen(it[i]) > w) w = (int)strlen(it[i]);
    dlg_frame(n + 2, w + 6, title);
    for (;;) {
        vb();
        for (i = 0; i < n; i++) {
            int a = (i == sel) ? A_INF : A_DLG;
            vfill(dr1 + 1 + i, dc1 + 1, dc2 - dc1 - 1, ' ', a);
            if (i == sel) vput(dr1 + 1 + i, dc1 + 1, 0x10, a);
            vhot(dr1 + 1 + i, dc1 + 3, w, it[i], a, (i == sel) ? A_HOT : A_DLGW);
        }
        ve();
        k = get_event(0);
        if (k == EV_RCLICK || k == K_ESC) return -1;
        if (k == EV_CLICK) {
            i = ev_r - dr1 - 1;
            if (i >= 0 && i < n && ev_c > dc1 && ev_c < dc2) return i;
            continue;
        }
        if (k == K_UP) sel = (sel + n - 1) % n;
        else if (k == K_DOWN || k == K_TAB) sel = (sel + 1) % n;
        else if (k == K_ENTER) return sel;
        else if (k < 0x100) {
            for (i = 0; i < n; i++) {
                const char *h = strchr(it[i], '~');
                if (h && toupper(h[1]) == toupper(k)) return i;
            }
        }
    }
}

static void do_socket(void);
static void options_dialog(void);
static void do_tools(void)
{
    static const char *const it[4] = {
        "~L~ane test     do byte writes reach one chip or both?",
        "~S~ave log      write the log to a file",
        "~N~ext socket   move to the next PCMCIA socket",
        "~O~ptions       offset, length, chip type, Vpp and more" };
    int r = popup(" Menu ", it, 4);
    draw_main();
    if (r == 0) tui_run(C_LANETEST, NULL, 0);
    else if (r == 1) save_log();
    else if (r == 2) do_socket();
    else if (r == 3) options_dialog();
}

static void do_socket(void)
{
    int k, s, from = t_sock < 0 ? -1 : t_sock;
    char t[60];
    for (k = 1; k <= 8; k++) {
        s = (from + k) & 7;
        sel_sock((unsigned)s);
        if (pcic_present()) break;
    }
    if (k > 8) { tui_text("! no 82365-class PCIC found (scanned 3E0/3E2/3E4/3E6)\n"); return; }
    if (s == t_sock) { tui_text("  this is the only socket\n"); return; }
    t_sock = s;
    snap_clear(); last_txt[0] = 0; last_bad = 0;
    t_card = card_now();
    draw_main();
    if (t_card) tui_run(C_INFO, NULL, 0);
    else { sprintf(t, "  socket %d is empty - insert a card\n", t_sock); tui_text(t); }
}

static void do_help(void)
{
    static const char *const ln[] = {
        "F2 Info     socket and CIS facts - writes nothing",
        "F3 View     the card or a file in hex - read-only",
        "F4 Probe    Info, then ask the chip its ID",
        "F5 Read     copy the card into a file - read-only",
        "F6 Write    erase, program and verify a file",
        "F7 Verify   compare the card with a file - read-only",
        "F8 Erase    the whole card or a range of it",
        "F9 Menu     lane test, save the log, socket, options",
        "F10 Quit    Esc asks first; LINGO /? lists the command line",
        "Letters work too: I H P R W V E, T menu, S socket, O options.",
        "",
        "Up/Down, PgUp/PgDn and Home/End scroll the log.  Click a key,",
        "the socket number, a field or a button; the right button",
        "cancels.  In a dialog Tab moves, Left/Right change a choice,",
        "Enter edits a number (0x.., K and M work), F10 = OK.",
        "",
        "A card put in is read at once.  Write and Erase show their",
        "plan and wait for Y.  Esc stops a Read or a Verify.",
        "Hex view: G goes to an offset, F finds text or hex bytes,",
        "N the next match, A attribute memory, O a file." };
    static const char *const ok[1] = { "OK" };
    dialog(" LINGO " LINGO_VER " ", ln, sizeof(ln) / sizeof(ln[0]), NULL, ok, 1, 0, 0);
    draw_main();
}

/* ---- hex viewer ------------------------------------------------------------
 * Read-only.  The card's common memory, its attribute memory (the even
 * addresses, where the CIS lives) or a file, sixteen bytes a line.  The
 * socket stays open while the viewer is up and is closed when it goes.   */
#define HV_CARD 0
#define HV_ATTR 1
#define HV_FILE 2
#define HV_NONE 0xFFFFFFFFUL
static int hv_src = -1, hv_sock = 0, hv_bad = 0, hv_io = 0;
static FILE *hv_f;
static unsigned long hv_size, hv_pos, hv_hl = HV_NONE;
static unsigned hv_hn;
static unsigned char hv_pat[32];
static int hv_pn = 0, hv_txt = 0;
static char hv_fn[110], hv_msg[80];
static const char hv_hex[] = "0123456789ABCDEF";

static void hv_drop(void)
{
    if (hv_f) { fclose(hv_f); hv_f = NULL; }
    if (hv_sock) { close_socket(); hv_sock = 0; }
    hv_src = -1;
}

/* the card in t_sock, opened as run_cmd opens it but without its refusals:
 * looking cannot hurt a card, so a doubtful window is reported instead   */
static int hv_card(int src)
{
    char t[40];
    if (!hv_sock) {
        if (t_sock < 0 || !card_now()) { strcpy(hv_msg, "no card in the socket"); return 0; }
        apply_opts();
        sel_sock((unsigned)t_sock);
        if (!open_socket()) { strcpy(hv_msg, "the card did not power up"); return 0; }
        if (hv_f) { fclose(hv_f); hv_f = NULL; }
        hv_sock = 1; cur_sock = t_sock;
        sprintf(t, "> hex view, socket %d\n", t_sock);
        tui_text(t);
        show_status();
        if (!wait_ready()) printf("  ! card never came READY - reads may be wrong\n");
        read_cis(); parse_cis(0); resolve_geom();
        /* an I/O or ATA card's common memory is its registers, where a
         * read can change state: show its attribute memory only        */
        hv_io = io_card() && !o_type;
        if (!hv_io) { detect_w16(); tune_ws(); }
        snap_take();
        hv_bad = win_mismatch || settle_allzero || settle_unstable;
    }
    if (src == HV_CARD && hv_io) {
        strcpy(hv_msg, "not a memory card - attribute memory only");
        src = HV_ATTR;
    }
    hv_src = src;
    hv_size = (src == HV_ATTR) ? 0x8000UL
            : (card_size && card_size < CARD_REACH) ? card_size : CARD_REACH;
    hv_pos = 0; hv_hl = HV_NONE;
    return 1;
}

static int hv_file(void)
{
    char fn[110], t[130];
    FILE *f;
    unsigned long n;
    if (!pick_file(" View which file? ", 0, fn, fn_write)) return 0;
    f = fopen(fn, "rb");
    if (!f || !file_len(f, &n)) {
        if (f) fclose(f);
        strcpy(hv_msg, "cannot open that file");
        return 0;
    }
    hv_drop();
    hv_f = f; strcpy(hv_fn, fn);
    hv_src = HV_FILE; hv_size = n; hv_pos = 0; hv_hl = HV_NONE;
    sprintf(t, "> hex view %s\n", fn);
    tui_text(t);
    return 1;
}

/* n bytes from view offset v; returns how many there are */
static unsigned hv_fill(unsigned long v, unsigned char *dst, unsigned n)
{
    unsigned i;
    unsigned long a, pg = HV_NONE;
    if (v >= hv_size) return 0;
    if ((unsigned long)n > hv_size - v) n = (unsigned)(hv_size - v);
    if (hv_src == HV_FILE) {
        if (fseek(hv_f, (long)v, SEEK_SET)) return 0;
        return (unsigned)fread(dst, 1, n, hv_f);
    }
    if (hv_src == HV_CARD) { card_to_buf(v, dst, n); return n; }
    for (i = 0; i < n; i++) {                    /* attribute: even bytes */
        a = (v + i) << 1;
        if ((a & ~0x3FFFUL) != pg) { pg = a & ~0x3FFFUL; setwin(0, pg, 1); dly(5000); }
        dst[i] = *wp8(0, (unsigned)(a & 0x3FFFUL));
    }
    setwin(0, 0L, 0); dly(5000);
    return n;
}

static unsigned long hv_maxtop(void)
{
    unsigned long ln = (hv_size + 15) >> 4, nl = (unsigned long)(rows - 4);
    return ln > nl ? (ln - nl) << 4 : 0;
}

static void hv_draw(void)
{
    int nl = rows - 4, i, j, r, c, a, pr, hl;
    unsigned got;
    unsigned long v, mul = (hv_src == HV_ATTR) ? 2 : 1;
    unsigned char b;
    char t[140];
    got = hv_fill(hv_pos, buf, (unsigned)nl * 16);
    vb();
    vfill(0, 0, 80, ' ', A_BAR);
    vstr(0, 1, "LINGO " LINGO_VER "  hex view - read-only", A_BAR, 50);
    if (hv_src == HV_FILE) strcpy(t, "file");
    else sprintf(t, "socket %d", t_sock);
    vstr(0, 79 - (int)strlen(t), t, A_BAR, 20);
    vfill(1, 1, 78, 0xC4, A_BORDER);
    vput(1, 0, 0xDA, A_BORDER); vput(1, 79, 0xBF, A_BORDER);
    for (r = 2; r < rows - 2; r++) { vput(r, 0, 0xB3, A_BORDER); vput(r, 79, 0xB3, A_BORDER); }
    vfill(rows - 2, 1, 78, 0xC4, A_BORDER);
    vput(rows - 2, 0, 0xC0, A_BORDER); vput(rows - 2, 79, 0xD9, A_BORDER);
    if (hv_src == HV_FILE) sprintf(t, " %s, %lu bytes ", hv_fn, hv_size);
    else if (hv_src == HV_ATTR) strcpy(t, " Attribute memory, even addresses ");
    else if (hv_size < CARD_REACH) sprintf(t, " Common memory, %luK ", hv_size >> 10);
    else strcpy(t, " Common memory, size unknown ");
    i = vstr(1, 2, t, A_BORDER, 72);
    if (hv_bad && hv_src != HV_FILE)
        vstr(1, 2 + i, " ! reads suspect - see the log ", A_WARN, 72 - i);
    vput(1, 76, hv_pos ? 0x1E : 0xC4, A_BORDER);
    vput(rows - 2, 76, hv_pos < hv_maxtop() ? 0x1F : 0xC4, A_BORDER);
    sprintf(t, " %08lX of %08lX ", hv_pos * mul, hv_size * mul);
    vstr(rows - 2, 2, t, A_BORDER, 30);
    for (i = 0; i < nl; i++) {
        r = 2 + i; v = hv_pos + (unsigned long)i * 16;
        vfill(r, 1, 78, ' ', A_NORM);
        if ((unsigned)i * 16 >= got) continue;
        sprintf(t, "%08lX", v * mul);
        vstr(r, 2, t, A_LABEL, 8);
        for (j = 0; j < 16 && (unsigned)(i * 16 + j) < got; j++) {
            b = buf[i * 16 + j];
            pr = (b >= 0x20 && b < 0x7F);
            hl = hv_hl != HV_NONE && v + j >= hv_hl && v + j < hv_hl + hv_hn;
            c = 11 + j * 3 + (j >= 8);
            a = hl ? A_SEL : (b == 0 || b == 0xFF) ? A_NORM : A_VALUE;
            vput(r, c, hv_hex[b >> 4], a); vput(r, c + 1, hv_hex[b & 15], a);
            if (hl && j < 15 && v + j + 1 < hv_hl + hv_hn)
                vfill(r, c + 2, j == 7 ? 2 : 1, ' ', A_SEL);
            vput(r, 62 + j, pr ? b : '.', hl ? A_SEL : pr ? A_HOT : A_NORM);
        }
    }
    vfill(rows - 1, 0, 80, ' ', A_BAR);
    vstr(rows - 1, 1, hv_msg[0] ? hv_msg :
         hv_src == HV_FILE ? "G go to  F find  N next  C the card  O another file  Esc back" :
         hv_src == HV_ATTR && hv_io ? "G go to  F find  N next  O open a file  Esc back" :
         hv_src == HV_ATTR ? "G go to  F find  N next  A common memory  O open a file  Esc back" :
                             "G go to  F find  N next  A attribute memory  O open a file  Esc back",
         A_BAR, 78);
    ve();
}

static int hv_ask(const char *q, char *s, int max)
{
    int n = (int)strlen(q);
    s[0] = 0;
    vb(); vfill(rows - 1, 0, 80, ' ', A_BAR); vstr(rows - 1, 1, q, A_BAR, 60); ve();
    return edit_line(rows - 1, n + 2, 76 - n, s, max, 0) == 1 && s[0];
}

/* a hex viewer takes hex: a bare number is hex, 64K and 2M are sizes */
static int hv_num(const char *s, unsigned long *v)
{
    char *e;
    int n = (int)strlen(s);
    if (toupper(s[n - 1]) == 'K' || toupper(s[n - 1]) == 'M') { *v = parsenum(s); return 1; }
    *v = strtoul(s, &e, 16);
    return *e == 0;
}

/* hex bytes ("55 AA", "55AA") or text; quotes force text */
static int hv_setpat(const char *s)
{
    int n = 0, odd = 0, ok = 1, d, v = 0;
    const char *p = s;
    if (*p != '"' && *p != '\'') {
        for (; *p; p++) {
            if (*p == ' ') { if (odd) { ok = 0; break; } continue; }
            if (!isxdigit((unsigned char)*p) || n >= 32) { ok = 0; break; }
            d = isdigit((unsigned char)*p) ? *p - '0' : toupper(*p) - 'A' + 10;
            if (odd) hv_pat[n++] = (unsigned char)((v << 4) | d); else v = d;
            odd = !odd;
        }
        if (ok && !odd && n) { hv_pn = n; hv_txt = 0; return 1; }
        p = s;
    } else p = s + 1;
    n = 0;
    while (*p && n < 32) hv_pat[n++] = (unsigned char)*p++;
    if (n && (s[0] == '"' || s[0] == '\'') && hv_pat[n - 1] == (unsigned char)s[0]) n--;
    if (!n) return 0;
    hv_pn = n; hv_txt = 1;
    return 1;
}

static void hv_show(unsigned long v, unsigned n)
{
    unsigned long mt = hv_maxtop();
    hv_hl = v; hv_hn = n;
    v &= ~0xFUL;
    hv_pos = v >= 32 ? v - 32 : 0;               /* two lines above it */
    if (hv_pos > mt) hv_pos = mt;
}

/* text matches either case; 16K at a time, Esc stops.  Returns where,
 * HV_NONE when nothing starts in [from, lim), or lim + 1 when stopped.   */
static unsigned long hv_scan(unsigned long from, unsigned long lim)
{
    unsigned long base = from & ~0xFUL;
    unsigned got, i, k;
    unsigned char x, y, f0;
    f0 = hv_txt ? (unsigned char)toupper(hv_pat[0]) : hv_pat[0];
    prog_pct = -1;
    while (base < hv_size && base < lim) {
        got = hv_fill(base, buf, sizeof(buf));
        for (i = 0; i + hv_pn <= got && base + i < lim; i++) {
            x = buf[i];
            if (hv_txt) x = (unsigned char)toupper(x);
            if (x != f0 || base + i < from) continue;
            for (k = 1; k < (unsigned)hv_pn; k++) {
                x = buf[i + k]; y = hv_pat[k];
                if (hv_txt) { x = (unsigned char)toupper(x); y = (unsigned char)toupper(y); }
                if (x != y) break;
            }
            if (k == (unsigned)hv_pn) return base + i;
        }
        if (got <= 32 || base + got >= hv_size) break;
        base += got - 32;                        /* overlap: a match may straddle */
        tui_progress("find", base, hv_size, 1);
        if (esc_hit()) return lim + 1;
    }
    return HV_NONE;
}

static void hv_find(unsigned long from)
{
    unsigned long r, mul = (hv_src == HV_ATTR) ? 2 : 1;
    int wrap = 0;
    if (!hv_pn) { strcpy(hv_msg, "F says what to find"); return; }
    can_stop = 1;
    r = hv_scan(from, hv_size);
    if (r == HV_NONE && from) { wrap = 1; r = hv_scan(0, from); }
    can_stop = 0;
    if (r == HV_NONE) { strcpy(hv_msg, "not found"); return; }
    if (r > hv_size || (wrap && r > from)) { strcpy(hv_msg, "find stopped"); return; }
    hv_show(r, hv_pn);
    sprintf(hv_msg, "found at %08lX%s - N finds the next", r * mul,
            wrap ? ", from the start" : "");
}

static void hex_view(void)
{
    int k, nl = rows - 4;
    unsigned long v, mt;
    char s[40];
    hv_msg[0] = 0; hv_bad = 0;
    if (t_card) {
        if (!hv_card(HV_CARD)) { msgbox(" Hex view ", hv_msg, NULL); return; }
    } else if (!hv_file()) {
        if (hv_msg[0]) msgbox(" Hex view ", hv_msg, NULL);
        return;
    }
    for (;;) {
        mt = hv_maxtop();
        if (hv_pos > mt) hv_pos = mt;
        hv_draw();
        hv_msg[0] = 0;
        k = get_event(hv_src != HV_FILE);
        if (k == EV_CARD || k == K_ESC || k == EV_RCLICK || k == K_F10) break;
        if (k == EV_CLICK) {
            if (ev_r == 1 && ev_c >= 74) k = K_PGUP;
            else if (ev_r == rows - 2 && ev_c >= 74) k = K_PGDN;
            else continue;
        }
        if (k < 0x100) k = toupper(k);
        switch (k) {
        case K_UP:   if (hv_pos >= 16) hv_pos -= 16; break;
        case K_DOWN: hv_pos += 16; break;
        case K_PGUP: v = (unsigned long)(nl - 1) * 16; hv_pos = hv_pos > v ? hv_pos - v : 0; break;
        case K_PGDN: hv_pos += (unsigned long)(nl - 1) * 16; break;
        case K_HOME: hv_pos = 0; break;
        case K_END:  hv_pos = mt; break;
        case 'G':
            if (!hv_ask("Go to offset (hex, or 64K, 2M):", s, 20)) break;
            if (!hv_num(s, &v)) { strcpy(hv_msg, "not a hex number"); break; }
            if (hv_src == HV_ATTR) v >>= 1;
            if (v >= hv_size) { strcpy(hv_msg, "that is past the end"); break; }
            hv_show(v, 1);
            break;
        case 'F':
            if (!hv_ask("Find text, or hex bytes like 55 AA:", s, 32)) break;
            if (hv_setpat(s)) hv_find(hv_pos);
            break;
        case 'N': hv_find(hv_hl != HV_NONE ? hv_hl + 1 : hv_pos); break;
        case 'A': if (hv_src != HV_FILE) hv_card(hv_src == HV_CARD ? HV_ATTR : HV_CARD); break;
        case 'C': if (hv_src == HV_FILE) hv_card(HV_CARD); break;
        case 'O': hv_file(); break;
        }
    }
    hv_drop();
    draw_main();
}

/* 1 = quit */
static int do_action(int i)
{
    switch (i) {
    case ACT_INFO:    tui_run(C_INFO, NULL, 0); break;
    case ACT_PROBE:   tui_run(C_INFO, NULL, TF_PROBE); break;
    case ACT_HEX:     hex_view(); break;
    case ACT_READ:    do_read(); break;
    case ACT_WRITE:   do_file(C_WRITE); break;
    case ACT_VERIFY:  do_file(C_VERIFY); break;
    case ACT_ERASE:   do_erase(); break;
    case ACT_TOOLS:   do_tools(); break;
    case ACT_SOCKET:  do_socket(); break;
    case ACT_OPTIONS: options_dialog(); break;
    case ACT_QUIT:    return 1;
    }
    return 0;
}

static void on_card_change(void)
{
    unsigned long t0 = ticks();
    char t[48];
    while (ticks() - t0 < 9) ;                   /* let it seat: half a second */
    t_card = card_now();
    snap_clear(); last_txt[0] = 0; last_bad = 0;
    sprintf(t, "  card %s socket %d\n", t_card ? "put in" : "taken out of", t_sock);
    tui_text(t);
    draw_card();
    if (t_card) tui_run(C_INFO, NULL, 0);
}

static int __far hard_fail(unsigned deverr, unsigned errcode, unsigned __far *devhdr)
{
    (void)deverr; (void)errcode; (void)devhdr;
    return _HARDERR_FAIL;                        /* no Abort/Retry over the screen */
}

static int tui_main(void)
{
    int k, i, quit = 0;
    char t[60];
    savescr = (unsigned short __far *)_fmalloc(50 * 160);
    logtxt = (char __far *)_fmalloc(LOGN * 80);
    logatt = (unsigned char __far *)_fmalloc(LOGN);
    ents = (struct ent __far *)_fmalloc(MAXENT * sizeof(struct ent));
    if (!savescr || !logtxt || !logatt || !ents) {
        printf("not enough memory for the full screen - LINGO /? lists\n"
               "the command-line form\n");
        return 1;
    }
    signal(SIGINT, SIG_IGN);
    _harderr(hard_fail);
    crc_init();
    opts_default();
    if (!getcwd(t_dir, sizeof(t_dir) - 2)) strcpy(t_dir, "C:\\");
    dir_slash(t_dir);
    video_init();
    mouse_init();
    tui_on = 1;
#ifdef TUITEST
    tk_f = fopen("TUIKEYS.TXT", "r");
#endif
    pick_socket();
    t_card = card_now();
    snap_clear();
    draw_main();
    if (mouse_ok) mouse(1);
    tui_text("LINGO " LINGO_VER " - linear flash / SRAM card reader-writer\n");
    if (t_sock < 0) tui_text("! no 82365-class PCIC found (scanned 3E0/3E2/3E4/3E6)\n");
    else if (t_card) tui_run(C_INFO, NULL, 0);
    else { sprintf(t, "  socket %d is empty - insert a card\n", t_sock); tui_text(t); }

    while (!quit) {
        k = get_event(1);
        if (k == EV_CARD) { on_card_change(); continue; }
        if (k == EV_CLICK) {
            if (ev_r == rows - 1) k = K_F1 + ev_c / 8;
            else if (ev_r == 0 && ev_c >= 68) k = 'S';
            else if (ev_r == LOG_TOP && ev_c >= 74) k = K_PGUP;
            else if (ev_r == rows - 3 && ev_c >= 74) k = K_PGDN;
            else continue;
        }
        if (k > K_F1 && k <= K_F10) { quit = do_action(fk_act[k - K_F1]); continue; }
        switch (k) {
        case K_UP:   log_view++; draw_log(); break;
        case K_DOWN: log_view--; draw_log(); break;
        case K_PGUP: log_view += log_h - 1; draw_log(); break;
        case K_PGDN: log_view -= log_h - 1; draw_log(); break;
        case K_HOME: log_view = LOGN; draw_log(); break;
        case K_END:  log_view = 0; draw_log(); break;
        case K_F1:   do_help(); break;
        case K_ALTX: quit = 1; break;
        case K_ESC:  quit = askyn(" Quit ", "Leave LINGO?", NULL); break;
        default:
            if (k < 0x100)
                for (i = 0; i < 11; i++)
                    if (act_key[i] == toupper(k)) { quit = do_action(i); break; }
        }
    }
    if (mouse_ok) mouse(2);
    tui_on = 0;
    video_done();
    return 0;
}
