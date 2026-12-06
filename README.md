# LINGO — a PCMCIA linear flash / SRAM card reader-writer for DOS

A DOS tool that reads, writes, erases and identifies **linear memory
PC Cards** — Intel-style linear flash cards (28F008SA family and friends),
AMD 29F-series flash cards, and battery-backed SRAM cards — directly through
an Intel **82365-class PCIC**. One small `.EXE`, no Card Services,
no Socket Services, no FTL driver. Run on its own it opens a full-screen
interface; with arguments it is a command-line tool, for batch files and
remote sessions.

<img src="doc/lingo-tui.png" width="640" alt="LINGO's full-screen interface on an IBM PC110 after probing an Intel S2E20SW card: the card panel with four of five chip pairs answering, the log of the probe, and the F-key bar">

*An IBM PC110 after a Probe of a Cisco-labelled Intel S2E20SW card: four of
its five chip pairs answer, so it holds 16 MB where its CIS says 20 MB.*

"Linear" cards are the memory-mapped kind — their Card Information
Structure (CIS) declares a `DEVICE` of type `FLASH` or `SRAM` — not ATA
flash: the card is a flat window of chip memory, and writing flash
means real block erases and byte programming, which this tool does itself —
including switching the socket's **Vpp** to whatever the chip wants, 12 V
included for the older Intel parts.

## What it needs

- **An 82365-class PCIC.** LINGO scans all four index ports —
  `3E0/3E2/3E4/3E6` — and checks each chip's identification register before
  using it, so a machine whose first bridge is in CardBus mode is handled:
  its sibling is found on a higher socket number. Socket `n` is the chip at
  `3E0 + (n & ~1)`, bank `(n & 1)` — the same numbering the enablers and
  CISDUMP use. (PC110, TP235, ToPIC in ExCA mode, …) No Card Services
  backend yet.
- **32 K of free upper memory at `D000`-`D7FF`** — two 16 K host windows, at
  `SEG` and `SEG+0x400`. It needs the *full* 32 K; excluding only 16 K is not
  enough. `/SEG` moves it (page-aligned, `A000`-`F800`).
  ⚠️ **If a memory manager holds that range as UMB, the window never reaches
  the card**: reads come back as host RAM — zeroes, or whatever the UMB
  holds. LINGO maps both windows to the same card page when it opens the
  socket and refuses to run if they show different bytes, and it warns
  when a dump is one repeated byte. Exclude the range (`X=D000-D7FF` for
  JemmEx/EMM386), move it with `/SEG`, or run from a clean boot. On an
  irreplaceable card still check the CRC against a known master.
- **Two of the PCIC's five memory windows.** LINGO borrows two, preferring
  ones the controller has left disabled, and restores their registers exactly
  afterwards. If fewer than two are free it reuses ones already in use —
  still restored, but a resident driver holding a card mapped there will have
  it moved under its feet, so prefer a clean boot when Card Services or an
  enabler is loaded.

## Polite by default

In the CISDUMP tradition:

- **READ, INFO and Hex view never write a byte to the card.** A raw dump
  is completely passive; chip identification (which must write ID
  commands) only happens under `/PROBE` or before WRITE/ERASE, and any
  bytes a probe touches on an SRAM card are saved and restored.
- Memory windows are **borrowed** from the controller's free windows, saved,
  and restored exactly. A card found already powered stays powered; only a
  card LINGO powered up itself is powered back down.
- WRITE and ERASE show a full plan (chip, blocks to be erased, Vpp) and ask
  before touching anything (`/Y` skips the prompt for scripted use). READ
  asks before it replaces an existing file, so a READ typed for a VERIFY
  cannot overwrite a master image.
- Every command reads the CIS before it touches common memory, and
  refuses a card whose CIS says it is an I/O or ATA card: there, common
  memory is the device's registers, where even a read can change state.
  `/TYPE` overrides a CIS that is wrong. Hex view shows such a card's
  attribute memory only.
- Offsets and lengths are checked against the card, and against the 64 MB
  the controller can map, before anything is read, programmed or erased.

## Full-screen interface

`LINGO` with no arguments opens a full-screen interface. Any argument runs
the command line instead, unchanged, so batch files and remote sessions
get the same tool as before.

- The Card panel at the top gathers what the runs on the current card
  have found. Its first line has the card's name, size and kind, with the
  socket's state as badges: READY, write protect, the Vpp the chip needs,
  and BVD when the card's battery is low. Below come the rest of VERS_1,
  the chip with its blocks and JEDEC ID, the window's bus width and wait
  states, the CIS device tuple and the socket. After a Probe of a card
  built from chip pairs, the last line maps the pairs: a green square for
  each pair that answers, a red `x` for each that does not, and the size
  the answering pairs add up to. The panel clears when the card leaves
  the socket.
- The key bar runs the commands: F2 Info, F3 View (the hex view), F4
  Probe, F5 Read, F6 Write, F7 Verify and F8 Erase. F9 opens a menu with
  the lane test, Save log, Next socket and Options, F1 lists the keys and
  F10 quits. A click on a key works too, and each command also has a
  letter key.
- The Log shows what the command line prints. Every run starts with a
  rule that names it and gives the command line that does the same job,
  options included, so anything done here can be repeated in a batch
  file. A run's last line turns green when it succeeds and yellow when it
  fails or finds chip pairs missing. Up/Down, PgUp/PgDn and Home/End
  scroll the log.
- The row above the key bar shows the last result and the options in
  force. During a run it is a progress bar. Esc stops a Read or a Verify
  part-way; Write and Erase run to the end.
- Options holds offset, length, card size, chip type, Vpp, tiling, bus
  width, wait states and the rest. They apply to every run until changed.
- Write and Erase show their plan in a dialog and go ahead only on `Y` or
  a click on Yes. Keys typed before the plan appeared are dropped first,
  and any other key cancels.
- A card put in the socket is read at once (Info).
- A mouse works when a driver such as CuteMouse is loaded. Colour,
  MDA/Hercules mono and 43/50-line text modes are handled.

### Hex view

Hex view shows the card sixteen bytes a line, in hex and ASCII. It only
reads, the way READ does, and keeps the socket open until Esc.

- It starts on common memory. `A` switches to attribute memory, shown as
  its even addresses (where the CIS and Intel's card registers live), with
  the attribute address in the offset column.
- `O` opens a file instead, an image or an earlier dump, and `C` goes back
  to the card. With no card in the socket it starts on a file.
- `G` goes to an offset. A bare number is hex; `64K` and `2M` work too.
- `F` finds text, in either case, or hex bytes typed as `55 AA` or `55AA`;
  quotes force text. `N` finds the next match, the search wraps to the
  start, and Esc stops a long one.
- `00` and `FF` bytes are dimmed, so erased flash and empty space stand
  out from data.

## Usage

```
LINGO                                     the full-screen interface
LINGO [INFO|READ f|WRITE f|ERASE|VERIFY f] [options]

  INFO [/PROBE]     socket + CIS facts (default command)
  /PROBE            also ask the chip itself - WRITES ID commands to the
                    card; INFO on its own never writes. On Intel cards
                    built as chip pairs it also counts the pairs that
                    answer, which is the card's real size
  READ  file        dump card -> file (read-only; Esc stops)
  WRITE file        erase + program + verify file -> card
  ERASE             erase /LEN bytes at /OFF, or /ALL
  VERIFY file       compare card against file (Esc stops)
  LANETEST          do byte writes reach one lane or both? (Intel flash;
                    read-ID and read-array commands only, Vpp off)
                    with /TYPE AMD: identify AMD chips through word cycles

  /S n              socket 0-7 (default: first with a card)
  /OFF /LEN         range; numbers take 0x-hex and K/M suffixes
  /SIZE n           card size override (blank-CIS cards)
  /BLK n            combined erase-block size override
  /TYPE t           force INTEL / AMD / SRAM
  /X1 /X2           force chip interleave (byte lanes)
  /VPP 0|5|12       programming voltage override (0 = leave the rail alone)
  /W8               plain 8-bit window cycles only
  /W16              force word-only card handling (see "What it knows")
  /WS n             force n window wait states (0-3; default: auto-tuned)
  /NOBUF            no 0xE8 buffered writes
  /NOCRC            skip the CRC-32 on READ
  /VDIAG            trace every Vpp change (reports PCIC reg 0x02)
  /TILE             repeat the file to fill the card (WRITE and VERIFY)
  /SEG seg          window segment, page-aligned A000-F800 (default D000)
  /NOERASE /NOVERIFY /ALL /Y
```

Examples:

```
LINGO                            full screen; reads the card at once (passive)
LINGO INFO                       what's in the socket? (passive)
LINGO /PROBE                     ...and ask the chip - WRITES ID commands
LINGO READ CARD.IMG              dump the whole card (size from CIS)
LINGO READ CARD.IMG /LEN 2M      dump a blank-CIS card
LINGO WRITE IMAGE.BIN /Y         burn an image, verify, no questions
LINGO ERASE /ALL                 wipe the card
LINGO VERIFY IMAGE.BIN           is the card still the image?
```

`/TILE` writes the image over and over until the card is full, which is what
a card has to look like when it stands in for a small ROM: a ROM with only
its low address lines wired answers address *X* with `image[X mod L]`, and
the OmniBook 430's loader in the worked example below checks for exactly
that. LINGO reproduces it for any card size —
whole copies, then a partial tail if the image does not divide the card —
so it is not limited to power-of-two ratios, and it needs no intermediate
file. VERIFY takes `/TILE` too, reading the same wrapped stream, so a tiled
card is checked against the image it was built from. Needs `/SIZE` when the
card has no CIS to say how big it is.

READ/WRITE print a **CRC-32** of the data moved — handy for end-to-end
verification against the file on the other side of a serial link.

Esc stops a READ or a VERIFY between buffers. A stopped READ keeps the
partial file and says how much of the card it holds, a stopped VERIFY says
how far it got and whether that part matched, and both exit with
errorlevel 1. On the command line LINGO takes only an Esc from the
keyboard buffer, so other type-ahead is left for the next command.

## Worked example: cloning an OmniBook 425 system card

The HP OmniBook 300/425/430 will not POST without its system card in the
"D drive" slot — it executes firmware from the card during boot. So the card
is dumped in **another machine's** PCMCIA slot, not in the OmniBook.

These cards have **no conventional attribute memory**: their CIS lives in
*common* memory at offset 0, so `INFO` shows no CIS and cannot work out the
size. Read the header first and take the size from the `DEVICE` tuple —
byte 8, where `(byte >> 3) + 1` counts 512 K units on these cards:

Before dumping anything irreplaceable, check `D000-D7FF` is free — see
[What it needs](#what-it-needs). LINGO refuses to run when its window is
not reaching the card, and the masters' CRCs in the doc are the final check.

```
LINGO READ HEAD.BIN /LEN 512 /SIZE 16M     grab the header
```

```
13 03 43 49 53  01 03 52 BD FF  ...  "Hewlett-Packard Co." "1.1S ABD"
^^^^^^^^^^^^^^  LINKTARGET "CIS"        ^^ BD>>3 = 23, +1 = 24 x 512K = 12 MB
```

The trailing string is the ROM code, which is the language: `ABA` US English,
`ABB` British, `ABD` German. Observed sizes: `BD` = 12 MB (`1.1S ABD` German
and `1.1S ABB` British), `9D` = 20 x 512 K = 10 MB (`1.1S ABA` US English).
Then dump it, twice:

```
LINGO READ 425.IMG /SIZE 12M               dump (donor untouched, WP on)
LINGO VERIFY 425.IMG /SIZE 12M             second pass = trustworthy master
```

Do **not** add `/PROBE` to a donor: reading is passive, identification is
not, and you do not need the chip identity to dump a card.

To write the clone, the target needs Intel-family silicon and room for the
image. Word-only cards, ones that cannot be read a byte at a time (see
[What it knows](#what-it-knows)), are fine: LINGO writes them with word
cycles and the OmniBook only ever reads words. A card with a controller
chip also needs a one-resistor fix, because the OmniBook's D slot never
drives `RESET` and such a card sits in reset for ever; see "The reset wall"
in the doc.

```
LINGO /PROBE                               qualify the target (writes ID cmds)
LINGO WRITE 425.IMG                        erase + program + verify
```

A 16 MB card carrying a 12 MB image is fine; the spare space is ignored.

The 430's own English card is a different generation — a 512 K FAT12 volume
whose loader requires reads past the end to **wrap**, so a single copy on a
larger card fails to boot. That one needs `/TILE`:

```
LINGO WRITE 430.IMG /TILE /SIZE 2M         fill a 2 MB flash or SRAM card
```

To make a 425 card that runs any CompactFlash or PC Card ATA drive in
memory mode, patch the dumped image with
[omnibook-atamem](https://github.com/zikolas/omnibook-atamem) before writing
it; see "Patched 425 images" in the doc.

Full story, including which cards are eligible and why, in
[doc/OMNIBOOK.md](doc/OMNIBOOK.md) — "The bus, measured" has the D slot's
wiring, "The reset wall" the resistor, and "Finding more cards" decodes
Centennial, Smart Modular and Pretec part numbers so a listing can be
judged before buying.

## What it knows

- **Intel CUI flash** (28F008SA, Sharp LH28F008SA, 28F016SA, 28F016S5, …):
  block erase + program with status polling. Vpp is off except around a
  program or erase, and is then asserted at the voltage the chip actually
  wants — 12 V for the older parts, 5 V otherwise. Where the chip's CFI
  advertises a write buffer, programming uses fast buffered `0xE8` bursts.
  Every erase starts by clearing the chip's status, since a 28F016SA keeps
  error bits from any command it did not accept and then reports every
  later operation as failed.
- **Intel Series 2+ cards** (28F016SA behind Intel's card ASICs) power up
  with their block-lock enable set in an attribute-memory register. INFO
  shows that register; WRITE and ERASE clear it for the run and put it
  back afterwards, and upload every chip pair's lock status first, in the
  same power cycle. Without the upload, a chip whose write-protect pin the
  card holds low treats every block as locked and refuses to erase it.
- **Real card size**: a read cannot tell blank chips from empty address
  space, since both read `FF`, and some CIS entries overstate the size.
  `INFO /PROBE` asks each chip pair for its ID and reports how many
  answer. Give that size with `/SIZE` for whole-card operations.
- **Chip organization, detected live**: single x8 chips, two x8 chips
  interleaved on the byte lanes, and word-organized x16 parts each get the
  correct command addressing, status masks and erase-block geometry, driven
  through 16-bit window cycles when the socket supports them (both chips of
  a pair program in parallel).
- **Word-only cards**: some cards (e.g. Intel Value Series 200, and the
  Viking/Cisco 24 MB cards built on the same 28F016S5) ignore `A0` on
  8-bit-mode byte cycles — byte reads silently double every even byte and
  byte writes land on the wrong cell. LINGO detects this and switches
  everything to word cycles; any byte-oriented tool would trash such a
  card. A third kind exists — the Smart Modular `SM9FCSC` (AMD pair behind
  a controller) doubles on 8-bit reads but takes 8-bit writes correctly,
  so a byte-path erase *poll* watches the wrong chip and reports done on a
  block that never started. Word cycles are the only path that is right
  on every card, and both engines use them whenever the socket offers
  16-bit access. INFO also reports a `lanes:` line on 16-bit cards —
  whether an odd byte fetched the way a 16-bit host does it, `CE2#` alone,
  comes back right — and `LANETEST` measures the write side of the same
  thing. The two are independent: the VS200 passes the lane read test and
  has no lane isolation on writes.
- **Slow cards**: window wait states are auto-tuned against stale-read
  behavior on tight back-to-back cycles (`/WS` overrides).
- **AMD-style flash** (Am29F040/080/016/017, Fujitsu, ST, …): unlock-sequence
  command set, DQ7/DQ5 polling, both x8 and x16-in-byte-mode unlock address
  layouts, single or interleaved — and, on a 16-bit socket, the whole set
  driven as word cycles with both chips of a pair commanded and polled
  together, the same way the Intel pair engine works. These parts are
  single-supply — an Am29F017 card was measured programming and erasing
  with Vpp at 0 V — so a socket with no Vpp switch at all can still write
  them, where a 12 V-only Intel part cannot be written there.
- **SRAM** cards: plain writes, battery status (BVD) reported.
- **Identification**: CIS `DEVICE`/`JEDEC` tuples, JEDEC autoselect, CFI
  query, plus overrides for cards with a blank CIS. The same probes make a
  handy card-triage instrument — address-line faults and dead cards show
  distinctive fingerprints in seconds — but they work by writing commands
  to the card, so they stay opt-in behind `/PROBE` and never run during a
  plain INFO or READ.
- Intel **Series 1** (28F010/020, pre-CUI) cards are detected and readable
  but not programmable (they need the old erase-verify algorithm).

## Caveats

- **Vpp is asserted only around a program or erase**, at the voltage that
  chip needs, and dropped again afterwards. Reading, identifying and CIS
  parsing all run with the programming rail off. If a program or erase comes
  back `Vpp low`, the socket never supplied it — `/VDIAG` shows every
  change LINGO made to the socket's power register.
- A freshly erased flash card has a blank CIS (all `FF`); give `/SIZE` (or
  `/LEN`) until an image with a CIS is written back.
- Multi-bank cards identified only by chip ID (no CIS) report the size of
  the first bank — pass `/SIZE` for the real capacity.
- A file that ends before the planned length stops a WRITE or VERIFY with
  an error that says how far it got; an empty file is refused outright.

## Build

Open Watcom 1.9 or 2.0, 16-bit real mode, small model — `BUILD.BAT`, or:

```
wcc -ms -ox LINGO.C -fo=LINGO.obj
wlink system dos name LINGO.exe file LINGO.obj
```

`LINGO.C` includes `LINGOTUI.C`, the full-screen interface, so the build
compiles the one file; keep the two side by side.

## The name

**LIN**ear + **GO**, in the fleet's enabler tradition — and it speaks
every card's *lingo*: Intel CUI, AMD unlock sequences, word-only,
byte-only, slow, interleaved, FFS2, FAT12, and the OmniBook's own
mirror-check dialect. (Briefly named FLINGO, until it was pointed out
that's a dating app.)
