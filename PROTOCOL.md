# amimcp wire protocol

A deliberately small framed request/response protocol spoken over TCP between
`amimcp` (the MCP server, on the Mac) and `amiagent` (the daemon, on the Amiga).

Design constraints, in priority order:

1. **Implementable in plain C on a 68000** — no JSON parser, no TLS, no
   allocation games. Every field is a fixed-width big-endian integer or a raw
   byte run.
2. **Streamable** — payload length is known before the body, so the agent can
   write a file to disk as it arrives instead of buffering it in Chip/Fast RAM.
3. **Debuggable** — every text payload is plain text you can read in a hex dump.

Big-endian throughout, which is the m68k's natural order and network order, so
neither side byte-swaps.

## Framing

Every request and every response is one frame:

```
offset  size  field
0       4     magic  "AMI0"
4       1     code   command (request) or status (response)
5       1     flags  reserved, must be 0
6       2     rsvd   reserved, must be 0
8       4     length payload length in bytes (big-endian)
12      ...   payload
```

Header is 12 bytes. `length` is capped at 16 MiB by both sides; a larger value
is a protocol error and the connection is dropped **without a reply** — a
client still sending the body sees a broken pipe, which is exactly how a 42 MB
`PUT` failed on 2026-11-21. Files past the cap go up in pieces with `PUTRANGE`
and come down in pieces with `GETRANGE`.

**One request per connection.** The client connects, sends one request, reads
one response, closes. This keeps the agent a trivial single-threaded accept
loop with no multiplexing, no keepalive timers, and no partially-consumed
socket state to recover from. If a token is configured, the `AUTH` frame is the
exception: it precedes the real request on the same connection.

## Commands (request `code`)

| Code | Name   | Payload                              | Response payload |
|------|--------|--------------------------------------|------------------|
| 0x01 | `PING` | *(empty)*                            | Agent banner, text |
| 0x02 | `EXEC` | `deadline` (u16, seconds) + command line | `rc` (u32) + captured output |
| 0x03 | `GET`  | Path, text                           | Raw file bytes |
| 0x04 | `PUT`  | `pathlen` (u16) + path + file bytes  | *(empty)* |
| 0x05 | `LIST` | Path, text                           | TSV directory listing |
| 0x06 | `INFO` | *(empty)*                            | `key=value` lines |
| 0x07 | `SHOT` | *(empty)*, or a region — see below   | Screen capture (see below) |
| 0x08 | `INPUT`| Op byte + op fields (see below)      | *(empty)* |
| 0x09 | `BREAK`| *(empty)*                            | What was signalled, text |
| 0x0A | `SCREENS` | *(empty)*                         | Open screens, front to back |
| 0x0B | `POINTER` | *(empty)*                         | `x`, `y`, `screen_w`, `screen_h` (u16 each) |
| 0x0C | `HASH` | Same as `SHOT`                       | `checksum` (u32) |
| 0x0D | `UITREE` | *(empty)*                         | Intuition object tree, text |
| 0x0E | `UIACT` | `verb\twindow\tgadget[\ttext]`      | Short summary, or `ST_ERR` |
| 0x0F | `MENUS` | window selector (text, optional)    | Menu strip, text |
| 0x10 | `AUTH` | Shared token, text                   | *(empty)* |
| 0x11 | `HELLO`| Driver description, text             | *(empty)* |
| 0x12 | `AREXX`| ARexx program source, text          | `rc` (u32) + RESULT string |
| 0x13 | `REXXPORTS` | *(empty)*                       | Public port names, one per line |
| 0x14 | `GETRANGE` | `offset` (u32) + `length` (u32) + path | up to `length` file bytes |
| 0x15 | `DEVICES` | *(empty)*                          | The disks behind the mounted drives, text — see below |
| 0x16 | `RAWREAD` | `unit`, `flags`, `offset hi`, `offset lo`, `length` (u32 each) + device name | exactly `length` raw bytes |
| 0x17 | `ABANDON` | *(empty)*                          | Text. The running `EXEC` is left running and the slot is free; up to 8 at once |
| 0x18 | `REBOOT` | *(empty)*                           | Text, sent before `ColdReboot()` about 2 s later |
| 0x19 | `PUTRANGE` | `offset` (u32) + `pathlen` (u16) + path + file bytes | `pos`, `size`, `adler32` (u32 each) — see below |
| 0x1A | `AS` | Client name, text (preamble, like `AUTH`) | *(empty)* — see Leases |
| 0x1B | `CLAIM` | `prio` (u8) + `flags` (u8) + `ttl` (u16, s) + note | `key=value` lines |
| 0x1C | `RELEASE` | *(empty)* | `key=value` lines |
| 0x1D | `LEASES` | *(empty)* | `key=value` lines |

Text payloads are **not** NUL-terminated; the frame length delimits them.

`AREXX` runs the payload as an ARexx program (via `rexxsyslib` with
`RXFF_STRING`, so the payload *is* the program, not a script filename). The
reply is the ARexx primary return code as a `u32`, then the RESULT string
(empty when `rc` is non-zero) — the same shape as `EXEC`. It needs ARexx
running on the Amiga (the `REXX` port / RexxMast); otherwise the agent answers
`ST_ERR`. Because the program can `ADDRESS` any application's ARexx port, this
is how the fleet drives ARexx-aware apps (editors, DOpus, comms, players).

`REXXPORTS` returns the Amiga's public message-port names (one per line) — the
ports `AREXX` can `ADDRESS`, so a caller can discover what is scriptable right
now. `GETRANGE` is `GET` with an `offset`+`length` prefix, letting a client
stream a file past the 16 MiB frame limit in pieces (the download counterpart to
`PUTRANGE`). A range that runs past the end of the file is
clamped: the reply carries only the bytes that exist, so **a reply shorter than
`length` means end of file** (and an `offset` exactly at the end gets an empty
reply). Agents before 0.13.2 announced the full `length` and then sent less,
leaving the client waiting mid-frame; size the file from `LIST` first if you
must talk to one of those.

## `PUTRANGE` (0.16)

The upload counterpart to `GETRANGE`: `PUT` with a `u32 offset` in front,
streamed to disk the same way (never held in RAM), so a client can send a file
of any size as a run of requests that each stay far below the frame cap.

| `offset` | Opens the file | Writes at |
|---|---|---|
| `0` | `MODE_NEWFILE` — created or truncated, like `PUT` | the start |
| `0xFFFFFFFF` | `MODE_OLDFILE`, or `MODE_NEWFILE` when it does not exist | the end (append) |
| anything else | `MODE_OLDFILE`; must be ≤ the current size (no holes) | `offset`, overwriting |

The reply is three `u32`s: the position after the write, the file size, and
the **Adler-32** (zlib's) of the bytes the agent received. A client checks the
position against `offset + length` and the checksum against its own, so a piece
that arrived short or landed in the wrong place is an error, not a quietly
corrupt file. Because every piece after the first names its own offset, one
that stalled can simply be sent again.

An error before or during the write (the file cannot be opened, the offset lies
past the end, the disk is full) is answered **after the body has been read to
the end**, so the client gets the reason instead of a broken pipe.

A `PUTRANGE` with no data at offset 0 creates an empty file — the cheap probe
the Mac client uses: an agent older than 0.16.0 answers `unknown command`.

The client (`write_file`) sends anything up to 1 MiB as one `PUT`, as before,
and anything larger as 1 MiB `PUTRANGE` pieces. Against an older agent it
falls back to one `PUT` while the file fits a frame and refuses — writing
nothing — beyond that. 1 MiB rather than something closer to the cap because
single 4 MB requests sometimes stalled for minutes on the A2000's X-Surf-100,
and per-request overhead is a few milliseconds on plain TCP.

## `DEVICES` and `RAWREAD` (0.14)

Imaging a disk of a running Amiga over the network — Amiga Imager's "Add
System from Card" and "Save Card as Image" with an Amiga as the source.
Both are **read-only**: nothing in the agent writes to a device.

`DEVICES` answers tab-separated lines. One `P` line per mounted drive that has
a FileSysStartupMsg:

    P name device unit flags blockbytes surfaces blockspertrack lowcyl highcyl
      dostype(hex) bootpri bufmemtype(hex) mask(hex) maxtransfer(hex)

and one `U` line per distinct device + unit, with what `TD_GETGEOMETRY` says
(`0 0` when the device cannot answer, or cannot be opened at all — the
EMU68BOOT entries of an image that runs in UAE, for example):

    U device unit flags sectorsize totalsectors

`RAWREAD` reads `length` bytes at the 64-bit `offset` from `device` `unit`
(opened with `flags`). Offset and length are multiples of 512; length is at
most 1 MiB. Offsets below 4 GiB use `CMD_READ`, others `NSCMD_TD_READ64`,
falling back to `TD_READ64`. The whole range is read before the header goes
out, so a failed read is `ST_ERR` (`read error <io_Error> at <hi>:<lo>`),
never a short frame. The buffer follows the unit's mounted partitions the way
their filesystem's buffers do — `BufMemType`, the DMA `Mask` (its low bits
an alignment rule for the start) and the smallest `MaxTransfer` per I/O — so
a controller with 24-bit DMA gets memory it can reach. A client that gets
"out of memory" or a Mask error asks again for a smaller range.

Validated 2026-11-05 in FS-UAE (`uaehf.device`): every range byte-identical
to the hardfile on the host, including reads at and across 4 GiB (sparse
8 GiB second unit) and a 2 GiB partition end to end; bad offsets and lengths,
unknown devices and an empty floppy drive (`read error 29`) are refused.
Not yet run on real hardware (A4000 `scsi.device`, PiStorm `brcm-sdhc`).

## Leases (0.17)

For several clients sharing one Amiga — in practice several Claude sessions,
each running its own MCP server — the agent keeps a lease: one holder at a
time, a queue behind it, priorities, and pre-emption. Without any `CLAIM` the
agent behaves exactly as before.

**Naming.** `AS` is a per-connection preamble like `AUTH`: the client's name
(up to 31 printable bytes), sent after `AUTH` and before the request. The
agent answers `OK` and keeps the connection open. An agent before 0.17 answers
`unknown command` and closes; a client then reconnects and stops sending it.
The MCP server names itself from `AMIGA_CLIENT`, or `<cwd name>-<pid>`.

**Refusal.** While a lease is held, every command from any other client —
including one that sent no `AS` — is answered `ERR` with a text starting
`BUSY: `, saying who holds it, at which priority, for how many more seconds,
and the asker's place in the queue. `PING`, `INFO`, `HELLO`, `CLAIM`,
`RELEASE` and `LEASES` are always answered. Old clients just see the error text.

**CLAIM** `u8 prio, u8 flags, u16 ttl, note`. `ttl` 0 means 600 s. The reply
is `key=value` lines: `state=granted` (with `how=granted|renewed|preempted`,
`prio`, `ttl`) or `state=queued` (with `pos`, `prio`), then the `LEASES`
lines. Claiming again renews a held lease or refreshes a queue place.

- **Priority** 1–100. The Amiga caps it: `ENV:amiagent.prio` (else
  `ENVARC:`), one `pattern priority` per line, AmigaDOS patterns (`*` is read as `#?`), first match
  wins, read on every claim. An unconfigured name is capped at 50. `prio 0`
  asks for the cap.
- **Order.** The queue is served by priority, then by waiting time.
- **`CLAIM_PREEMPT` (0x01)** takes the lease from a holder of *lower*
  priority. The holder goes to the front of its priority in the queue, keeping
  the time it had left, and gets a notice (`preempted at 14:02:11 by
  raytracer-1 (prio 80 > 50): ...`) in the `BUSY` text of its next request.
  There is no way to push a message to an MCP client, so notification means
  "told the next time it asks".
- **`CLAIM_BREAK` (0x02)**, with `PREEMPT`: also send Ctrl-C to the running
  `EXEC`.

**Ending.** `RELEASE`, the `ttl` running out, or the holder sending nothing for
300 s **while someone waits** ends a lease. The best waiter then gets it. A
waiter that has not asked for anything in 180 s is dropped from the queue.

**LEASES** reply: `paused`, `holder`, `holder_prio`, `holder_left`,
`holder_idle`, `holder_note`, `queue`, then `q<pos>=name prio=.. waited=..
note=..`, then `you` and `your_prio_cap` if the connection sent `AS`.

**Pause.** In Exchange, *Disable* on the `amiagent` commodity pauses the
machine: every command except the always-answered ones gets `BUSY: this Amiga
is paused`. *Enable* resumes and *Remove* stops the agent. The local ARexx port
does the same: `PAUSE`, `RESUME`, `LEASES`, and `KICK` (end the current
lease by hand).

**For a GUI.** The status board semaphore (`status.h`, board version 4) carries
`paused`, `queue_len`, `lease_holder`, `lease_prio`, `lease_left`,
`lease_note` and `queue_text`, so a control panel reads state without a socket
and acts through the ARexx port.

Leases make clients take turns; they are not a security boundary. The token is.

## Start-up options (0.17)

Shell arguments or tool types, same names:

- `STARTDELAY=<s>` waits before doing anything, e.g. from `WBStartup` after a reset.
- `WAITNET=<s>` keeps trying `bsdsocket.library` for that long, instead of
  failing at once when the TCP/IP stack comes up after the agent starts.
- `CX_PRIORITY=<n>` is the commodity priority.

## Statuses (response `code`)

| Code | Meaning |
|------|---------|
| 0x00 | `OK` — payload is the result |
| 0x01 | `ERR` — payload is a human-readable error message |
| 0x02 | `AUTH_REQUIRED` — send `AUTH` first on this connection |

## Authentication

`amiagent` is an arbitrary-code-execution service. When started with a `TOKEN`,
it rejects every command with `AUTH_REQUIRED` until an `AUTH` frame carrying a
byte-identical token arrives on that connection. A wrong token closes the
connection immediately.

The token travels in cleartext and the payloads are unencrypted — classic
Amigas have no TLS without AmiSSL, and requiring AmiSSL just to reach the
machine you are trying to repair is the wrong trade. Treat this as a trusted-LAN
protocol: bind to the LAN interface, keep it off the open internet, and set a
token so a stray port scan cannot run `Format`.

## `EXEC`

The payload is a `u16` deadline in seconds followed by the command line. `0`
means the agent's default of 120.

```
offset  size  field                       (response)
0       4     rc      the command's AmigaDOS return code (u32)
4       ...   output  bytes the command wrote to stdout
```

**The command does not run on the accept loop's process.** A child process runs
it while the agent waits with the deadline. If the deadline passes, the agent
answers `ERR` saying the command is still running, goes back to accepting
connections, and leaves it running.

That structure is the whole point: up to 0.2.0 the command ran inline, so a
single program waiting for input nobody would give it parked the agent forever,
recoverable only by Ctrl-C at the physical machine. Now `PING`, `INFO`, `GET`,
`LIST`, `SHOT` and `INPUT` all keep working while a command is stuck. Only a
second `EXEC` is refused, with a message naming the command that is blocking it.

A finished-but-unreported job is reaped on the next `EXEC`, so a client that
gave up and reconnected does not leak the temp files.

Captured with `SystemTags(SYS_Input, …, SYS_Output, …)`, plus `SYS_Error` where
the OS has it — that tag arrived in `dos.library` v47 (AmigaOS 3.2), so on 3.2
and later stderr is captured too and appended after a `\n--- stderr ---\n`
marker. Below 3.2 you get stdout only; append your own redirect if a command
writes somewhere else.

**The handles are the caller's to close.** The `dos.library` autodoc is explicit:
*"[they] will not be closed by System, you must close them (if needed) after
System returns"* (unless `SYS_Asynch` is set, which we do not use). Assuming the
opposite is a quiet, confusing failure rather than a loud one — the output file
is never flushed, so every command reports success with empty output, and the
file stays locked, so the *next* command fails to create it. That was a real bug
in 0.1.0, found within a minute of first touching real hardware.

## `BREAK`

Sends `SIGBREAKF_CTRL_C` to the stuck command. Best effort, and honest about it:
the response says how many processes were signalled, and a program that ignores
Ctrl-C still needs attention at the machine.

Finding the right process takes a small trick. `System()` runs the command in
its own CLI process that the agent never gets a pointer to, so before starting a
job the agent snapshots which CLI numbers exist (`MaxCli()` / `FindCliProc()`).
On `BREAK` it takes the snapshot again and signals anything that appeared since,
plus the child process it did create.


## `LIST` response

One line per entry, `\n`-terminated, fields separated by tabs:

```
type <TAB> size <TAB> protection <TAB> date <TAB> name
```

`type` is `D` for a directory, `F` for a file, or `L` for a soft link
(`fib_DirEntryType == ST_SOFTLINK`; agents newer than 0.13.0). A soft link is reported as
`L` whatever it points at — `ExNext()` does not say, and resolving every link
while listing would cost a lock per entry — so a client that recurses into
directories must not descend into `L` entries. Reading an `L` entry with `GET`
follows the link, so a link to a file downloads the target; a link to a
directory fails there like any directory would. Its `size` is not meaningful.
Hard links are not marked: DOS presents them as the entry itself, so a hard
link to a directory (`ST_LINKDIR`) is `D` and one to a file (`ST_LINKFILE`) is
`F`. Agents up to 0.13.0 reported soft links as `D`. Clients should treat any
letter other than `D` as "not a directory". `protection` is the AmigaDOS
bit string (`hsparwed`). `date` is `DD-MMM-YY HH:MM:SS`. Names may contain
spaces — that is why `name` is last and why the separator is a tab, which
AmigaDOS filenames cannot contain.

## `SHOT` / `HASH` request

The payload is optional. Omitting it means "the whole frontmost screen", exactly
as before:

```
(empty)                     whole front screen
u16 x, y, w, h              that rectangle; w or h of 0 means "out to the edge"
u16 x, y, w, h, u8 screen   ... on screen `screen` (0 = frontmost)
```

A region is worth having because most captures are made to read one small thing.
Pulling a 1920×1080 truecolour frame across a ~1 MB/s link to read a 320×14
status line moves about a thousand times more data than the question needs — 7.4
seconds against effectively none, measured on an A4000/060. `HASH` takes the
same payload and returns only a `u32` checksum, so *"has this area changed
yet?"* costs no pixels at all.

Capturing by screen index matters when a crashed program leaves a blank screen
in front: the machine is fine underneath, and without it the agent is blind.

## `SCREENS` response

```
u8 count, then per screen:
  u8 index, u16 width, u16 height, u8 depth, u32 modeid, u8 titlelen, title
```

Index 0 is the frontmost. Lets a client derive its coordinate mapping from real
geometry instead of discovering it by trial.

## `POINTER` response

```
u16 x, u16 y, u16 screen_w, u16 screen_h
```

Where Intuition's pointer is — cheap enough to ask before every click. Note that
a program tracking raw mouse deltas keeps a cursor of its own that nothing else
can see; see *Absolute versus relative pointer motion* below.

## `UITREE` response (spike)

The semantic complement to `SHOT`: a text dump of the **frontmost screen's**
Intuition window and gadget tree, so a client can find "the button labelled OK"
instead of hunting pixels. One record per line, `X Y W H` in absolute screen
pixels — a click at `X + W/2, Y + H/2` of a `G` record lands on that gadget:

```
S 0 WxH depth=D "title"                     the frontmost screen
W idx X Y WxH state "title"                 a window (state: active | -)
G id X Y WxH kind state "label" ["value"]   a gadget
```

`kind` is `button` / `string` / `prop` / `custom` for application gadgets,
`sys:close|drag|depth|zoom|size|iconify` for Intuition's own, or `gadget` when
the low-level type carries no hint (most GadTools gadgets). `label` comes from
the gadget's `GadgetText`; `value` is the live contents of a string gadget.

**Scope and limits.** This sees standard Intuition/GadTools gadgets only.
Custom-drawn content — games, SDL, a Guru — is invisible (that is what `SHOT`
is for). MUI and other BOOPSI/custom-class GUIs report their windows and the
bounding boxes of their custom gadgets, but not the inner semantic tree, since
those classes render themselves rather than exposing standard gadgets. GadTools
`TEXT_KIND` displays give up their *label* but not their shown *value* (that
text lives in GadTools' private state, not a readable struct field). Walked
under `Forbid()` into a fixed 16 KB buffer; a very large tree is truncated with
a trailing `; truncated` line.

## `UIACT` request (spike)

Act on a gadget by identity rather than a guessed coordinate. Tab-separated
text payload:

```
verb \t window \t gadget [\t text]
```

- `verb` — `click`, `dclick`, `settext`, or `menushort`.
- `window` — a title substring or a window index; empty means any window.
- `gadget` — a `GadgetID` (numeric) or a case-insensitive substring of the
  gadget's **label or role** (so `close` finds the window's close gadget and
  `OK` finds an OK button).
- `text` — for `settext` only: the string to place (the gadget is focused,
  cleared with right-Amiga+X, and the text typed, then Return).

The agent resolves the match to its click centre using the same walk as
`UITREE` (under `Forbid()`), then drives the click through the normal input
path. Reply is a short text summary (`click at 50,45`) on success, or `ST_ERR`
("no matching gadget") when nothing matched. Same standard-GUI scope as
`UITREE`.

`menushort` is the exception: it needs no gadget — the `gadget` field carries a
single menu-item shortcut character, delivered as **right-Amiga + char** to the
active window (see `MENUS`). This is the reliable way to invoke a menu item; it
does not depend on menu-box geometry.

## `MENUS` request (spike)

The menu-bar analogue of `UITREE`: enumerate a window's menu strip. The payload
is an optional window selector (title substring or index); empty means the
**active** window. Line-based text reply:

```
W "window title"                          the window these menus belong to
M m enabled "menu name"                   a menu (enabled: on | off)
I m i s code flags "key" "item text"      an item (s is - for a top-level item)
```

`code` is the packed `FULLMENUNUM(menu,item,sub)` selector; `flags` is a
comma-list of `disabled` / `checked` / `uncheck` / `submenu` (or `-`); `key` is
the item's keyboard shortcut character if it has one. Invoke an item with
`UIACT` `menushort` and its `key`. Standard Intuition menus only (walked under
`Forbid()`); an app with no menu strip yields an empty reply.

## `SHOT` response

```
offset  size  field
0       1     fmt      1 = palette + chunky, 2 = packed RGB24
1       1     flags    fmt 1 only: 0x01 HAM, 0x02 EHB (0.17+); 0 before
2       2     width
4       2     height
6       2     ncolors  (0 when fmt = 2)
8       ...   palette  ncolors * 3 bytes, R,G,B  (absent when fmt = 2)
...     ...   pixels
```

`fmt 1` pixels are one byte per pixel, each an index into the palette, packed
at exactly `width` bytes per row (the agent repacks away the 16-pixel row
padding `ReadPixelArray8` requires). `fmt 2` pixels are three bytes per pixel,
`width * 3` per row, and are produced from `cybergraphics.library` on RTG or
truecolor screens.

The Amiga sends raw pixels and the Mac encodes the PNG. Doing it this way keeps
zlib off the 68000 entirely, and the raw form is small enough not to matter — a
full 640×256 8-bit screen is 160 KiB.

**HAM and EHB (0.17).** On a native HAM6/HAM8 screen the "indices" are half
control bits, and on Extra Half-Brite colours 32–63 are not in the colour map,
so the agent says which in the `flags` byte and the Mac decodes: HAM to RGB24,
EHB by appending the halved palette. A HAM pixel depends on every pixel to its
left, so a client asking for a region that does not start at column 0 grabs
from column 0 and crops. RTG modes never set either flag.

Capture targets the **frontmost** screen, so whatever you are looking at is
what you get, including a Guru.

`fmt 2` comes from `cybergraphics.library`, which both Picasso96 and CyberGraphX
provide. That library is not part of NDK 3.2, so `agent/vendor/cgx` carries its
`.fd` file and a `fd2pragma`-generated inline header — the library offsets are
the CyberGraphX SDK's own, not reverse-engineered guesses. A wrong offset would
not fail to compile; it would jump into the middle of some other function on
real hardware.

## `INPUT` payload

One op byte, then that op's fields:

| Op | Name     | Fields                              |
|----|----------|-------------------------------------|
| 1  | `MOVE`   | `x` (u16), `y` (u16)                |
| 2  | `BUTTON` | `button` (u8), `down` (u8)          |
| 3  | `KEY`    | `rawcode` (u8), `down` (u8), `qualifier` (u16) |
| 4  | `TEXT`   | latin-1 text                        |
| 5  | `CLICK`  | `x` (u16), `y` (u16), `button` (u8), `count` (u8) |
| 6  | `RMOVE`  | `dx` (**s16**), `dy` (**s16**)      |
| 7  | `HOME`   | *(no fields)*                       |
| 8  | `SCRIPT` | `count` (u8), then that many sub-events |

`SCRIPT` sub-events use the op numbers above plus `9 WAIT` (`ticks`, u16, 1/50 s
each): `MOVE`, `BUTTON`, `KEY`, `RMOVE`, `HOME`, `WAIT`.

The whole list runs inside one request, so the gaps between events are the
Amiga's own ticks rather than however long a TCP round trip happened to take.
That distinction is the entire point: a press and a release sent as two requests
arrive hundreds of milliseconds apart, which programs read as a **held button**,
not a click. Drags, double-clicks and Intuition menus — which are opened by
holding the right button, moving, and releasing — all need the timing to be
real.

`button` is 0 left, 1 right, 2 middle.

Events are posted to `input.device` with `IND_WRITEEVENT`, which puts them on
the same queue the real mouse and keyboard feed — every application sees them
as genuine input, with no cooperation required from the program being driven.

`MOVE` and the move inside `CLICK` use `IECLASS_POINTERPOS`, which takes
absolute screen coordinates. Button events use `IECLASS_RAWMOUSE` with a zero
relative delta, so they change button state and nothing else.

### Absolute versus relative pointer motion

**`MOVE` does not work for every program.** `IECLASS_POINTERPOS` warps the
Intuition pointer, and Intuition applications follow it — Workbench, SysInfo,
system requesters. Programs that read raw mouse *deltas* instead of asking
Intuition where the pointer is never see the warp and keep their own cursor
exactly where it was. SDL is the common case; ScummVM is the one that forced
these ops into existence. The failure is quiet and misleading: the click is
delivered, but at whatever position the program still believes the pointer
holds, so the same wrong thing is clicked no matter where `MOVE` aims.

`RMOVE` posts `IECLASS_RAWMOUSE` with `IEQUALIFIER_RELATIVEMOUSE` and a nonzero
delta, which those programs do track. The delta is emitted in steps of at most
32 pixels rather than one jump — `ie_X` would carry the whole distance, but
programs that accumulate motion per event follow a run of modest steps far more
predictably.

`HOME` drives the pointer hard into the top-left corner (24 oversized negative
steps). Overshooting is the point: both Intuition and SDL clamp at the edge, so
a deliberate excess of travel makes the resulting position certain. `HOME`
followed by `RMOVE dx,dy` is therefore absolute positioning built out of
relative motion — which is what the client exposes as `input_point(x, y)`.

Verified against ScummVM 2.0.1 on a 320×240 screen: deltas map **1:1** to that
program's own cursor coordinates, no scaling needed.

`dx`/`dy` are **signed**. Packing them unsigned sends 65216 where −320 was
meant, and the pointer travels the wrong way across the screen.

`CLICK` exists as its own op rather than three round trips because a click is
move-then-press-then-release, and splitting that across three connections would
let the pointer drift between them.

`TEXT` is translated per character by `keymap.library/MapANSI()` using whatever
keymap the Amiga is currently running. That is what makes umlauts and other
national characters come out right on a German layout without the Mac side
knowing anything about it. Characters the active keymap cannot produce are
skipped rather than typed wrongly.
