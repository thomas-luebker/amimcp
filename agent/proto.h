/*
 * proto.h - amimcp wire protocol constants.
 *
 * Kept in sync by hand with server/amiga.py and PROTOCOL.md; there are eleven
 * numbers here and a code generator would cost more than it saves.
 */

#ifndef AMIMCP_PROTO_H
#define AMIMCP_PROTO_H

#define AMI_MAGIC0 'A'
#define AMI_MAGIC1 'M'
#define AMI_MAGIC2 'I'
#define AMI_MAGIC3 '0'

#define AMI_HDRLEN 12

/* Requests. */
#define CMD_PING 0x01
#define CMD_EXEC 0x02
#define CMD_GET  0x03
#define CMD_PUT  0x04
#define CMD_LIST 0x05
#define CMD_INFO 0x06
#define CMD_SHOT 0x07
#define CMD_INPUT 0x08
#define CMD_BREAK 0x09
#define CMD_SCREENS 0x0A
#define CMD_POINTER 0x0B
#define CMD_HASH 0x0C
#define CMD_UITREE 0x0D /* SPIKE: read-only Intuition object walker. Returns a
                         * text dump of the frontmost screen's window/gadget
                         * tree - the "accessibility tree" complement to
                         * CMD_SHOT. Empty request; reply is line-based text
                         * (see do_uitree in amiagent.c). Standard Intuition/
                         * GadTools GUIs only; custom screens are invisible
                         * (that is what CMD_SHOT is for). */
#define CMD_UIACT 0x0E  /* Act on a gadget by identity, not coordinates. Text
                         * payload, tab-separated: "verb\twindow\tgadget[\ttext]"
                         * where verb is click|dclick|settext, window is a title
                         * substring or index (empty = any), gadget is a
                         * GadgetID or label substring. The agent resolves the
                         * gadget to its click centre (same walk as CMD_UITREE)
                         * and drives the click through the input path. Reply is
                         * a short text summary, or ST_ERR if nothing matched.
                         * The verb "menushort" is special: no gadget - the
                         * gadget field carries a menu item's shortcut char,
                         * delivered as right-Amiga+char to the active window. */
#define CMD_MENUS 0x0F  /* Enumerate a window's menu strip (the menu-bar analogue
                         * of CMD_UITREE). Payload is an optional window selector
                         * (title substring or index; empty = active window).
                         * Reply is line-based text: W/M/I records with each
                         * item's packed FULLMENUNUM selector, flags, and its
                         * keyboard shortcut char (invoke via UIACT menushort). */
#define CMD_AUTH 0x10
#define CMD_HELLO 0x11  /* client announces what is driving it, as text. Purely
                         * informational and unverifiable - the agent stores it
                         * for the local status board (see status.h) and nothing
                         * gates on it. Reply is empty OK. */
#define CMD_AREXX 0x12  /* run an ARexx program string on the Amiga. Payload is
                         * the ARexx source (text), run via rexxsyslib with
                         * RXFF_STRING so the payload IS the program (not a
                         * script filename) - so `address 'DOPUS.1'; 'command'`
                         * drives any ARexx-aware app. Reply is s32 rc (big-
                         * endian) + the RESULT string (empty when rc != 0),
                         * mirroring EXEC's (rc, output). ST_ERR if ARexx (the
                         * REXX port / RexxMast) is not running. */
#define CMD_REXXPORTS 0x13 /* list the Amiga's public message ports, one name
                         * per line (text). Empty request. These are what
                         * CMD_AREXX can `address` - ARexx-aware apps (DOPUS.1,
                         * AMIGAAMP, ...) plus system ports; the caller picks. */
#define CMD_GETRANGE 0x14 /* like GET but a byte range: payload is u32 offset +
                         * u32 length (big-endian) + path (text). Reply is those
                         * `length` bytes. Lets a client stream a file larger
                         * than the 16 MiB frame limit in pieces. */

#define CMD_DEVICES 0x15  /* the disks behind the mounted drives. Empty request;
                         * reply is tab-separated text, one record per line:
                         *   P  dosname device unit flags blockbytes surfaces
                         *      blockspertrack lowcyl highcyl dostype bootpri
                         *      bufmemtype mask maxtransfer   (hex where a C
                         *      programmer would expect it, see do_devices)
                         *   U  device unit flags sectorsize totalsectors
                         * one P per mounted drive, one U per distinct
                         * device+unit (TD_GETGEOMETRY; 0 0 when the device
                         * cannot say). Read-only. */
#define CMD_RAWREAD 0x16  /* read raw blocks from an exec device, never write.
                         * Payload: u32 unit, u32 open flags, u32 offset high,
                         * u32 offset low, u32 length, then the device name
                         * (text). Offset and length are multiples of 512,
                         * length at most RAWREAD_MAX. Reply: exactly `length`
                         * bytes, or ST_ERR - the whole range is read before
                         * the header goes out, so a failed read is an error
                         * and never a short frame. 64-bit offsets go through
                         * NSCMD_TD_READ64, else TD_READ64. Buffers follow the
                         * BufMemType/Mask/MaxTransfer of the unit's mounted
                         * partitions, as its filesystem's do. */
#define RAWREAD_MAX (1024UL * 1024UL)
#define CMD_ABANDON 0x17  /* give up on a running EXEC: it keeps running and the
                         * slot is free again. Empty request; text reply. */
#define CMD_REBOOT 0x18   /* ColdReboot after replying. Empty request. */
#define CMD_PUTRANGE 0x19 /* the upload counterpart to GETRANGE: write a byte
                         * range of a file. Payload: u32 offset + u16 pathlen +
                         * path + data. Offset 0 creates or truncates the file
                         * (like PUT); PUTRANGE_APPEND appends at the end,
                         * creating the file if it is missing; any other offset
                         * must lie within the file (no holes) and overwrites
                         * from there. Streams to disk like PUT. Reply: u32
                         * position after the write, u32 file size, u32
                         * Adler-32 of the data received. The body is always
                         * drained before an error reply, so the client sees
                         * the reason rather than a broken pipe. Lets a client
                         * upload a file past the 16 MiB frame limit. */
#define PUTRANGE_APPEND 0xFFFFFFFFUL

/* Machine leases: several clients sharing one Amiga take turns instead of
 * negotiating among themselves. See PROTOCOL.md "Leases". */
#define CMD_AS      0x1A  /* connection preamble like AUTH: the client's name,
                         * text, at most LEASE_NAMELEN-1 printable bytes. Reply
                         * empty; the connection stays open for the request. */
#define CMD_CLAIM   0x1B  /* u8 prio, u8 flags, u16 ttl seconds + note text.
                         * Needs AS. Reply: key=value lines (state=granted or
                         * state=queued, pos, holder, ...). Calling it again
                         * renews a held lease or refreshes a queue place. */
#define CMD_RELEASE 0x1C  /* empty. Gives the lease back, or leaves the queue. */
#define CMD_LEASES  0x1D  /* empty. key=value lines: paused, holder, queue. */
#define CLAIM_PREEMPT 0x01  /* take the lease from a holder of LOWER priority;
                             * the holder goes back to the head of the queue
                             * and is told on its next request */
#define CLAIM_BREAK   0x02  /* with PREEMPT: also Ctrl-C the running EXEC */
#define LEASE_NAMELEN 32
#define LEASE_QUEUE   16
#define LEASE_PRIO_DEFAULT 50   /* also the ceiling for unconfigured names */
/* CMD_SHOT payload is optional, and omitting it means "the whole frontmost
 * screen" exactly as before:
 *
 *   (empty)                         whole front screen
 *   u16 x, y, w, h                  that rectangle only; w or h of 0 means
 *                                   "out to the screen edge"
 *   u16 x, y, w, h, u8 screen       ... on screen `screen` (0 = frontmost)
 *
 * A region is worth having because most captures are made to read one small
 * thing. Pulling a 1920x1080 truecolour frame across a ~1 MB/s link to read a
 * 320x14 status line moves about a thousand times more data than the question
 * needs, and that ratio is what makes driving a running program feel slow.
 *
 * CMD_HASH takes the same payload and returns only a u32 checksum, so "has
 * this area changed yet?" costs no pixels at all. */

/* CMD_SCREENS reply: u8 count, then per screen —
 *   u8 index, u16 width, u16 height, u8 depth, u32 modeid, u8 titlelen, title
 * Index 0 is the frontmost. Capturing by index matters when a crashed program
 * leaves a blank screen in front: the machine is fine underneath, and without
 * this the agent is blind to it. */

/* CMD_POINTER reply: u16 x, u16 y, u16 screen_w, u16 screen_h.
 * Answers "where is the pointer?" without moving a frame. Note this is
 * Intuition's pointer — a program tracking raw mouse deltas (SDL) keeps its
 * own cursor which no one but that program can see. */

/* CMD_INPUT payload: one op byte, then the op's own fields. Keeping several
 * events in one frame matters — a click is move+press+release, and splitting
 * that across three connections would let the pointer drift in between. */
#define IN_MOVE   1   /* u16 x, u16 y                          */
#define IN_BUTTON 2   /* u8 button, u8 down                    */
#define IN_KEY    3   /* u8 rawcode, u8 down, u16 qualifier    */
#define IN_TEXT   4   /* latin-1 text, mapped via the Amiga's own keymap */
#define IN_CLICK  5   /* u16 x, u16 y, u8 button, u8 count     */
#define IN_RMOVE  6   /* s16 dx, s16 dy - relative motion      */
#define IN_HOME   7   /* no fields - pin the pointer at the top-left corner */
#define IN_SCRIPT 8   /* u8 count, then that many sub-events (see below) */

/* IN_SCRIPT sub-events, one after another:
 *   1 MOVE    u16 x, u16 y
 *   2 BUTTON  u8 button, u8 down
 *   3 KEY     u8 rawcode, u8 down, u16 qualifier
 *   6 RMOVE   s16 dx, s16 dy
 *   7 HOME    (no fields)
 *   9 WAIT    u16 ticks (1/50 s each)
 *
 * The whole list runs inside one request, so the gaps between events are the
 * Amiga's own ticks rather than however long a TCP round trip happened to
 * take. That distinction is the entire point: a press and a release sent as
 * two requests arrive hundreds of milliseconds apart, which programs read as a
 * held button, not a click. Drags and click-then-click sequences need the
 * timing to be real. */
#define INS_WAIT  9

/* IN_MOVE warps the pointer with IECLASS_POINTERPOS, which is what Intuition
 * programs follow. SDL — and anything else that reads raw mouse deltas rather
 * than asking Intuition where the pointer is — ignores those warps completely
 * and keeps its own cursor, so a warp followed by a click lands wherever that
 * program last thought the pointer was. Driving ScummVM is the case that
 * forced IN_RMOVE and IN_HOME: home to a known corner, then move by a delta. */

#define IN_BTN_LEFT   0
#define IN_BTN_RIGHT  1
#define IN_BTN_MIDDLE 2

/* Responses. */
#define ST_OK   0x00
#define ST_ERR  0x01
#define ST_AUTH 0x02

/* Both sides refuse a frame larger than this. A PUT of a 16 MiB file is
 * already far beyond what a classic Amiga wants in one bite, and the cap is
 * what stops a bad length field from turning into a wild AllocVec. */
#define AMI_MAXFRAME (16UL * 1024UL * 1024UL)
/* A larger length is dropped in read_frame before any reply goes out, so a
 * client still sending the body sees EPIPE/ECONNRESET, not an error frame -
 * that is how a 42 MB PUT failed on 2026-11-21. Use PUTRANGE in pieces. */

/* Screenshot payload formats. */
#define SHOT_CHUNKY 1   /* palette + 1 byte/pixel */
#define SHOT_RGB24  2   /* 3 bytes/pixel, no palette */
/* Byte 1 of a SHOT_CHUNKY header: how to read the indices. Without these a
 * HAM screen decodes as noise, since a HAM "index" is half control bits. */
#define SHOTF_HAM 0x01  /* HAM6 (depth 6) or HAM8 (depth 8): decode on the Mac */
#define SHOTF_EHB 0x02  /* Extra Half-Brite: colours 32-63 are 0-31 halved */

#define AMIAGENT_VERSION "0.17.0"

#endif /* AMIMCP_PROTO_H */
