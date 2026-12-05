#!/usr/bin/env python3
"""A host-side stand-in for amiagent, speaking the same wire protocol.

Two jobs:

  * lets the test suite exercise the whole stack — framing, auth, streaming,
    PNG encoding, MCP plumbing — with no Amiga and no cross-compiler;
  * lets you develop and debug amimcp on the Mac, then point it at real
    hardware by changing one environment variable.

It is a test double, not an emulator: EXEC runs a handful of AmigaDOS-shaped
commands against a sandbox directory rather than actually running AmigaDOS.

    python3 tests/fake_agent.py --root /tmp/fakeamiga --port 7846
"""

from __future__ import annotations

import argparse
import os
import socketserver
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "server"))

from amiga import (  # noqa: E402
    CMD_AS, CMD_CLAIM, CMD_LEASES, CMD_RELEASE, CLAIM_PREEMPT, SHOTF_HAM,
    CMD_ABANDON, CMD_AUTH, CMD_BREAK, CMD_EXEC, CMD_GET, CMD_GETRANGE, CMD_INFO, CMD_INPUT,
    CMD_LIST, CMD_PUTRANGE, CMD_REBOOT, CMD_HASH, CMD_PING, CMD_POINTER, CMD_PUT, CMD_SCREENS, CMD_SHOT, HDRLEN,
    IN_BUTTON, IN_CLICK, IN_HOME, IN_KEY, IN_MOVE, IN_RMOVE, IN_SCRIPT,
    INS_WAIT, IN_TEXT, MAGIC, PUTRANGE_APPEND, SHOT_CHUNKY, SHOT_RGB24, ST_AUTH, ST_ERR, ST_OK,
)

# Every input event the fake agent is asked to inject, so tests can assert on
# what would have reached input.device.
INPUT_LOG: list[tuple] = []
TRUECOLOR = False
# Set the unused high bits of every chunky pixel, as an agent before 0.13.2
# did on a planar screen shallower than 8 (uncleared temp bitmap planes).
SHOT_NOISE = False
# Answer PUTRANGE with "unknown command", as every agent before 0.16.0 does.
NO_PUTRANGE = False

# Answer AS with "unknown command" and hang up, as every agent before 0.17.0.
NO_AS = False
# Serve a HAM6 screen (see fake_ham_shot).
HAM = False
# Every AS name seen, in order.
AS_LOG: list[str] = []


class Leases:
    """A small model of the agent's lease table (agent/amiagent.c), enough to
    exercise the client. Priority cap for unconfigured names is 50; PRIOS
    stands in for ENV:amiagent.prio."""

    PRIOS: dict[str, int] = {}

    def __init__(self):
        self.reset()

    def reset(self):
        self.holder = None       # dict(name, prio, until, note)
        self.queue = []          # dicts, arrival order
        self.notice = {}
        self.paused = False

    def cap(self, name, asked):
        c = self.PRIOS.get(name, 50)
        return c if asked == 0 or asked > c else asked

    def pos(self, ent):
        return 1 + sum(1 for q in self.queue if q is not ent and
                       (q["prio"], -q["since"]) > (ent["prio"], -ent["since"]))

    def promote(self):
        self.holder = None
        if self.queue:
            best = max(self.queue, key=lambda q: (q["prio"], -q["since"]))
            self.queue.remove(best)
            self.holder = dict(best, until=time.time() + best["ttl"])

    def status(self, who):
        out = [f"paused={int(self.paused)}"]
        if self.holder:
            h = self.holder
            out += [f"holder={h['name']}", f"holder_prio={h['prio']}",
                    f"holder_left={max(0, int(h['until'] - time.time()))}",
                    "holder_idle=0", f"holder_note={h['note']}"]
        else:
            out.append("holder=")
        out.append(f"queue={len(self.queue)}")
        for q in self.queue:
            out.append(f"q{self.pos(q)}={q['name']} prio={q['prio']} waited=0 note={q['note']}")
        if who:
            out += [f"you={who}", f"your_prio_cap={self.cap(who, 0)}"]
        return out

    def claim(self, who, body):
        if not who:
            raise ValueError("CLAIM needs a client name: send AS first")
        asked, flags, ttl = struct.unpack(">BBH", body[:4])
        note = body[4:].decode("latin-1")
        prio = self.cap(who, asked)
        ttl = ttl or 600
        h = self.holder
        how = None
        if h is None:
            how = "granted"
        elif h["name"] == who:
            how = "renewed"
        elif flags & CLAIM_PREEMPT and prio > h["prio"]:
            self.queue.append(dict(h, since=-1))
            self.notice[h["name"]] = f"preempted by {who} (prio {prio} > {h['prio']})"
            how = "preempted"
        if how:
            self.queue = [q for q in self.queue if q["name"] != who]
            self.holder = dict(name=who, prio=prio, ttl=ttl, note=note,
                               until=time.time() + ttl, since=time.time())
            out = ["state=granted", f"how={how}", f"prio={prio}", f"ttl={ttl}"]
        else:
            ent = next((q for q in self.queue if q["name"] == who), None)
            if ent is None:
                ent = dict(name=who, since=time.time())
                self.queue.append(ent)
            ent.update(prio=prio, ttl=ttl, note=note)
            out = ["state=queued", f"pos={self.pos(ent)}", f"prio={prio}"]
        return "\n".join(out + self.status(who)) + "\n"

    def release(self, who):
        if self.holder and self.holder["name"] == who:
            self.promote()
            r = "released"
        elif any(q["name"] == who for q in self.queue):
            self.queue = [q for q in self.queue if q["name"] != who]
            r = "left the queue"
        else:
            r = "nothing held"
        return "\n".join([f"result={r}"] + self.status(who)) + "\n"

    def gate(self, who):
        if self.paused:
            raise PermissionError("BUSY: this Amiga is paused at the machine")
        h = self.holder
        if h is None or h["name"] == who:
            return
        n = self.notice.pop(who, None)
        msg = f"BUSY: {n + '. ' if n else ''}{h['name']} holds this Amiga (prio {h['prio']})"
        ent = next((q for q in self.queue if q["name"] == who), None)
        msg += f". You are #{self.pos(ent)} in the queue." if ent else ". You are not queued: CLAIM to queue."
        raise PermissionError(msg)


LEASES = Leases()

ROOT = "/tmp/fakeamiga"
TOKEN = ""


def frame(code: int, payload: bytes) -> bytes:
    return MAGIC + bytes([code, 0, 0, 0]) + struct.pack(">I", len(payload)) + payload


def to_host(path: str) -> str:
    """Map an AmigaDOS path onto the sandbox directory.

    'SYS:S/Startup-Sequence' and 'S:Startup-Sequence' both land under ROOT.
    Enough fidelity to exercise the client; not a real AmigaDOS namespace.
    """
    p = path.replace("\\", "/")
    if ":" in p:
        vol, rest = p.split(":", 1)
        vol = vol.upper()
        if vol in ("SYS", "RAM", "WORK", ""):
            p = rest
        else:
            p = os.path.join(vol.lower(), rest)
    p = p.strip("/")
    full = os.path.realpath(os.path.join(ROOT, p))
    if not full.startswith(os.path.realpath(ROOT)):
        raise ValueError("path escapes the sandbox")
    return full


def fake_shell(command: str) -> tuple[int, str]:
    parts = command.split()
    if not parts:
        return 0, ""
    verb = parts[0].lower()
    try:
        if verb in ("list", "dir"):
            target = parts[1] if len(parts) > 1 else "SYS:"
            names = sorted(os.listdir(to_host(target)))
            return 0, "\n".join(names) + "\n"
        if verb == "type":
            with open(to_host(parts[1]), "rb") as fh:
                return 0, fh.read().decode("latin-1")
        if verb == "makedir":
            os.makedirs(to_host(parts[1]), exist_ok=True)
            return 0, ""
        if verb == "delete":
            os.remove(to_host(parts[1]))
            return 0, f"{parts[1]}  deleted\n"
        if verb == "version":
            return 0, "Kickstart 40.68, Workbench 40.42\n"
        if verb == "avail":
            return 0, ("Type  Available    In-Use   Maximum   Largest\n"
                       "chip    1015232    033856   1049088    999424\n"
                       "fast    7340032    048576   7388608   7000000\n")
        if verb == "echo":
            return 0, command[5:].strip().strip('"') + "\n"
        if verb == "failme":
            return 10, "fake_agent: deliberate failure\n"
    except Exception as e:  # noqa: BLE001
        return 20, f"fake_agent: {e}\n"
    return 205, f"{parts[0]}: unknown command (fake_agent implements a subset)\n"


def fake_ham_shot(region=None) -> bytes:
    """A 16x2 HAM6 screen. Row 0: base colour 1, then modify red/green/blue,
    then base 0 again. Row 1: all modify-blue ramps."""
    sw, sh = 16, 2
    pal = [(0, 0, 0), (0x11, 0x22, 0x33)] + [(0, 0, 0)] * 62
    full = bytearray(sw * sh)
    row0 = [0x01, 0x2F, 0x3A, 0x15, 0x00] + [0x1F] * 11
    row1 = [0x10 | (x & 0xF) for x in range(sw)]
    full[:sw] = bytes(row0)
    full[sw:] = bytes(row1)
    ox = oy = 0
    w, h = sw, sh
    if region:
        ox, oy, rw, rh, _ = region
        w, h = (rw or sw - ox), (rh or sh - oy)
    pixels = b"".join(bytes(full[(oy + y) * sw + ox:(oy + y) * sw + ox + w]) for y in range(h))
    palette = b"".join(bytes(c) for c in pal)
    return struct.pack(">BBHHH", SHOT_CHUNKY, SHOTF_HAM, w, h, 64) + palette + pixels


def fake_screenshot(region=None) -> bytes:
    """A 320x200 16-colour test pattern, in the SHOT_CHUNKY payload layout."""
    sw, sh, ncolors = 320, 200, 16
    ox = oy = 0
    w, h = sw, sh
    if region:
        ox, oy, rw, rh, _scr = region
        w, h = (rw or sw - ox), (rh or sh - oy)
    palette = bytearray()
    for i in range(ncolors):
        palette += bytes(((i * 17) & 0xFF, (i * 11) & 0xFF, (i * 23) & 0xFF))
    pixels = bytearray(w * h)
    for y in range(h):
        for x in range(w):
            # keyed off absolute screen position, so a region really is a crop
            pixels[y * w + x] = (((x + ox) // 20) + ((y + oy) // 25)) % ncolors
            if SHOT_NOISE:
                pixels[y * w + x] |= 0xA0 if x % 3 else 0xF0
    hdr = struct.pack(">BBHHH", SHOT_CHUNKY, 0, w, h, ncolors)
    return hdr + bytes(palette) + bytes(pixels)


def fake_screens() -> bytes:
    """Two screens, front to back — enough to exercise indexing."""
    out = bytearray([2])
    for i, (w, h, d, mode, title) in enumerate(
            [(640, 256, 4, 0x8000, "Game"), (1920, 1080, 24, 0x50001, "Workbench")]):
        out += struct.pack(">BHHBIB", i, w, h, d, mode, len(title))
        out += title.encode("latin-1")
    return bytes(out)


def fake_hash(region=None) -> int:
    """FNV-1a over the same pixels a shot would return, so a changed region
    genuinely changes the hash."""
    body = fake_truecolor_shot(region) if TRUECOLOR else fake_screenshot(region)
    px = body[8:]
    h = 2166136261
    for b in px:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def fake_truecolor_shot(region=None) -> bytes:
    """A 64x32 RGB24 payload, in the SHOT_RGB24 layout."""
    w, h = 64, 32
    if region:
        rx, ry, rw, rh, _scr = region
        w, h = (rw or 64 - rx), (rh or 32 - ry)
    px = bytearray()
    for y in range(h):
        for x in range(w):
            px += bytes((x * 4 & 0xFF, y * 8 & 0xFF, (x + y) & 0xFF))
    return struct.pack(">BBHHH", SHOT_RGB24, 0, w, h, 0) + bytes(px)


def fake_input(body: bytes) -> None:
    op = body[0]
    p = body[1:]
    if op == IN_MOVE:
        INPUT_LOG.append(("move", *struct.unpack(">HH", p[:4])))
    elif op == IN_BUTTON:
        INPUT_LOG.append(("button", p[0], p[1]))
    elif op == IN_KEY:
        INPUT_LOG.append(("key", p[0], p[1], struct.unpack(">H", p[2:4])[0]))
    elif op == IN_TEXT:
        INPUT_LOG.append(("text", p.decode("latin-1")))
    elif op == IN_CLICK:
        x, y, button, count = struct.unpack(">HHBB", p[:6])
        INPUT_LOG.append(("click", x, y, button, count))
    elif op == IN_RMOVE:
        INPUT_LOG.append(("rmove", *struct.unpack(">hh", p[:4])))
    elif op == IN_HOME:
        INPUT_LOG.append(("home",))
    elif op == IN_SCRIPT:
        n, at = p[0], 1
        INPUT_LOG.append(("script", n))
        for _ in range(n):
            sub = p[at]; at += 1
            if sub == IN_MOVE:
                INPUT_LOG.append(("move", *struct.unpack(">HH", p[at:at+4]))); at += 4
            elif sub == IN_RMOVE:
                INPUT_LOG.append(("rmove", *struct.unpack(">hh", p[at:at+4]))); at += 4
            elif sub == IN_BUTTON:
                INPUT_LOG.append(("button", p[at], p[at+1])); at += 2
            elif sub == IN_KEY:
                INPUT_LOG.append(("key", p[at], p[at+1],
                                  struct.unpack(">H", p[at+2:at+4])[0])); at += 4
            elif sub == IN_HOME:
                INPUT_LOG.append(("home",))
            elif sub == INS_WAIT:
                INPUT_LOG.append(("wait", struct.unpack(">H", p[at:at+2])[0])); at += 2
            else:
                raise ValueError(f"unknown script sub-op {sub}")
    else:
        raise ValueError(f"unknown input op {op}")


def fake_info() -> bytes:
    return (
        "agent=fake_agent 0.1.0\n"
        "kickstart=40.68\n"
        "dos.library=40\n"
        "cpu=68030\n"
        "fpu=yes\n"
        "chipram_free=1015232\n"
        "fastram_free=7340032\n"
        "largest_free=7000000\n"
        "volumes=SYS,Work,RAM\n"
        "cwd=SYS:\n"
    ).encode("latin-1")


class Job:
    """Mirrors the real agent's one-command-at-a-time model.

    The agent runs commands in a child process and stops waiting at the
    deadline; a stuck command blocks later EXECs until BREAK. Modelling that
    here is what lets the timeout, busy and break paths be tested without an
    Amiga attached.
    """

    lock = threading.Lock()
    active = None          # the command line, while one is outstanding
    finished = False
    rc = 0
    out = ""
    stop = None            # set by BREAK to release a sleeping command


JOB = Job()


def _run_job(cmd: str, seconds: float) -> None:
    mine = JOB.stop
    broke = mine.wait(seconds)
    with JOB.lock:
        if JOB.stop is not mine:       # abandoned: the slot belongs to someone else
            return
        JOB.finished = True
        JOB.rc = 20 if broke else 0
        JOB.out = "*** Break\n" if broke else f"slept {seconds:g}s\n"


def fake_exec(body: bytes) -> bytes:
    """EXEC payload is a u16 deadline followed by the command line."""
    (deadline,) = struct.unpack(">H", body[:2])
    cmd = body[2:].decode("latin-1")
    deadline = deadline or 120

    with JOB.lock:
        if JOB.active and JOB.finished:
            JOB.active = None          # reap
        busy = JOB.active

    if busy:
        raise Busy(f'a command is still running: "{busy}". Send BREAK to try to stop it.')

    if cmd.lower().startswith("sleep "):
        secs = float(cmd.split()[1])
        with JOB.lock:
            JOB.active, JOB.finished, JOB.stop = cmd, False, threading.Event()
        threading.Thread(target=_run_job, args=(cmd, secs), daemon=True).start()
        JOB.stop.wait(0)  # let the thread start
        for _ in range(int(deadline * 100)):
            with JOB.lock:
                if JOB.finished:
                    JOB.active = None
                    return struct.pack(">I", JOB.rc & 0xFFFFFFFF) + JOB.out.encode("latin-1")
            time.sleep(0.01)
        raise StillRunning(f"still running after {deadline}s. The agent is NOT stuck.")

    rc, out = fake_shell(cmd)
    return struct.pack(">I", rc & 0xFFFFFFFF) + out.encode("latin-1")


def fake_break() -> bytes:
    with JOB.lock:
        if not JOB.active:
            raise Busy("no command is running")
        ev = JOB.stop
    if ev:
        ev.set()
    return b"sent Ctrl-C to 1 process(es)"


def fake_abandon() -> bytes:
    with JOB.lock:
        if not JOB.active:
            raise Busy("no command is running")
        cmd, JOB.active, JOB.finished, JOB.stop = JOB.active, None, False, threading.Event()
    return f'abandoned "{cmd}". It is still running; EXEC works again.'.encode("latin-1")


class Busy(Exception):
    pass


class StillRunning(Exception):
    pass


class Handler(socketserver.BaseRequestHandler):
    def recv_exact(self, n: int) -> bytes:
        chunks, got = [], 0
        while got < n:
            b = self.request.recv(min(65536, n - got))
            if not b:
                raise ConnectionError("closed")
            chunks.append(b)
            got += len(b)
        return b"".join(chunks)

    def reply(self, status: int, payload: bytes = b"") -> None:
        self.request.sendall(frame(status, payload))

    def handle(self) -> None:
        authed = not TOKEN
        self.who = ""
        try:
            while True:
                hdr = self.recv_exact(HDRLEN)
                if hdr[:4] != MAGIC:
                    return
                code = hdr[4]
                (length,) = struct.unpack(">I", hdr[8:12])
                body = self.recv_exact(length) if length else b""

                if code == CMD_AUTH:
                    if TOKEN and body.decode("latin-1") == TOKEN:
                        authed = True
                        self.reply(ST_OK)
                        continue
                    self.reply(ST_ERR, b"bad token")
                    return
                if not authed:
                    self.reply(ST_AUTH)
                    return
                if code == CMD_AS:
                    if NO_AS:
                        self.reply(ST_ERR, b"unknown command")
                        return
                    self.who = body.decode("latin-1")
                    AS_LOG.append(self.who)
                    self.reply(ST_OK)
                    continue

                self.dispatch(code, body)
                return  # one command per connection, like the real agent
        except (ConnectionError, OSError):
            pass

    def dispatch(self, code: int, body: bytes) -> None:
        try:
            if code == CMD_CLAIM:
                return self.reply(ST_OK, LEASES.claim(self.who, body).encode("latin-1"))
            if code == CMD_RELEASE:
                return self.reply(ST_OK, LEASES.release(self.who).encode("latin-1"))
            if code == CMD_LEASES:
                return self.reply(ST_OK, "\n".join(LEASES.status(self.who)).encode("latin-1"))
            if code not in (CMD_PING, CMD_INFO):
                LEASES.gate(self.who)
            if code == CMD_PING:
                self.reply(ST_OK, b"fake_agent 0.1.0  AmigaOS dos.library 40\n")
            elif code == CMD_INFO:
                self.reply(ST_OK, fake_info())
            elif code == CMD_SHOT:
                region = struct.unpack(">HHHHB", body[:9]) if len(body) >= 9 else None
                self.reply(ST_OK, fake_ham_shot(region) if HAM
                           else fake_truecolor_shot(region) if TRUECOLOR
                           else fake_screenshot(region))
            elif code == CMD_SCREENS:
                self.reply(ST_OK, fake_screens())
            elif code == CMD_POINTER:
                self.reply(ST_OK, struct.pack(">HHHH", 100, 50, 640, 256))
            elif code == CMD_HASH:
                region = struct.unpack(">HHHHB", body[:9]) if len(body) >= 9 else None
                self.reply(ST_OK, struct.pack(">I", fake_hash(region)))
            elif code == CMD_INPUT:
                fake_input(body)
                self.reply(ST_OK)
            elif code == CMD_EXEC:
                self.reply(ST_OK, fake_exec(body))
            elif code == CMD_BREAK:
                self.reply(ST_OK, fake_break())
            elif code == CMD_ABANDON:
                self.reply(ST_OK, fake_abandon())
            elif code == CMD_REBOOT:
                self.reply(ST_OK, b"rebooting")
            elif code == CMD_GET:
                with open(to_host(body.decode("latin-1")), "rb") as fh:
                    self.reply(ST_OK, fh.read())
            elif code == CMD_GETRANGE:
                # A range running past EOF is clamped, so a short frame means
                # end of file — the header never promises bytes that aren't there.
                offset, length = struct.unpack(">II", body[:8])
                with open(to_host(body[8:].decode("latin-1")), "rb") as fh:
                    fh.seek(offset)
                    self.reply(ST_OK, fh.read(length))
            elif code == CMD_PUT:
                (plen,) = struct.unpack(">H", body[:2])
                path = body[2 : 2 + plen].decode("latin-1")
                host = to_host(path)
                os.makedirs(os.path.dirname(host), exist_ok=True)
                with open(host, "wb") as fh:
                    fh.write(body[2 + plen :])
                self.reply(ST_OK)
            elif code == CMD_PUTRANGE and not NO_PUTRANGE:
                import zlib
                offset, plen = struct.unpack(">IH", body[:6])
                host = to_host(body[6 : 6 + plen].decode("latin-1"))
                data = body[6 + plen :]
                if offset == 0 or (offset == PUTRANGE_APPEND and not os.path.exists(host)):
                    os.makedirs(os.path.dirname(host), exist_ok=True)
                    open(host, "wb").close()
                size = os.path.getsize(host)
                pos = size if offset == PUTRANGE_APPEND else offset
                if pos > size:
                    raise ValueError(f"offset {offset} is past the end ({size} bytes)")
                with open(host, "r+b") as fh:
                    fh.seek(pos)
                    fh.write(data)
                pos += len(data)
                self.reply(ST_OK, struct.pack(">III", pos, os.path.getsize(host),
                                              zlib.adler32(data) & 0xFFFFFFFF))
            elif code == CMD_LIST:
                self.reply(ST_OK, self.listing(body.decode("latin-1")))
            else:
                self.reply(ST_ERR, b"unknown command")
        except (Busy, StillRunning) as e:
            self.reply(ST_ERR, str(e).encode("latin-1"))
        except FileNotFoundError as e:
            self.reply(ST_ERR, f"cannot open \"{e.filename}\" (DOS error 205)".encode("latin-1"))
        except Exception as e:  # noqa: BLE001
            self.reply(ST_ERR, str(e).encode("latin-1"))

    def listing(self, path: str) -> bytes:
        host = to_host(path)
        if not os.path.isdir(host):
            raise NotADirectoryError("path is a file, not a directory")
        out = []
        for name in sorted(os.listdir(host)):
            full = os.path.join(host, name)
            # Like the real agent: a symlink is L whatever it points at.
            is_link = os.path.islink(full)
            is_dir = not is_link and os.path.isdir(full)
            size = 0 if is_dir or is_link else os.path.getsize(full)
            kind = "L" if is_link else "D" if is_dir else "F"
            out.append(f"{kind}\t{size}\t----rwed\t01-Jan-99 00:00:00\t{name}")
        return ("\n".join(out) + "\n").encode("latin-1") if out else b""


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def seed(root: str) -> None:
    os.makedirs(os.path.join(root, "S"), exist_ok=True)
    os.makedirs(os.path.join(root, "C"), exist_ok=True)
    with open(os.path.join(root, "S", "Startup-Sequence"), "w") as fh:
        fh.write("C:SetPatch QUIET\nC:Version >NIL:\nC:AddBuffers DF0: 15\nLoadWB\nEndCLI >NIL:\n")
    with open(os.path.join(root, "C", "Shell"), "wb") as fh:
        fh.write(b"\x00\x00\x03\xf3\x00\x00\x00\x00fake hunk binary\x00")


def build(host: str = "127.0.0.1", port: int = 7846, root: str = ROOT,
          token: str = "") -> Server:
    """Create a fake agent bound to host:port, not yet serving."""
    global ROOT, TOKEN
    ROOT, TOKEN = root, token
    os.makedirs(root, exist_ok=True)
    seed(root)
    return Server((host, port), Handler)


def serve(host: str = "127.0.0.1", port: int = 7846, root: str = ROOT,
          token: str = "") -> tuple[Server, threading.Thread]:
    """Start a fake agent in a background thread. Returns (server, thread)."""
    srv = build(host, port, root, token)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, t


def main() -> int:
    ap = argparse.ArgumentParser(description="Fake amiagent for testing amimcp.")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=7846)
    ap.add_argument("--root", default=ROOT)
    ap.add_argument("--token", default="")
    a = ap.parse_args()

    srv = build(a.host, a.port, a.root, a.token)
    print(f"fake_agent listening on {a.host}:{a.port}, sandbox {a.root}")
    print("Point amimcp at it:")
    print(f"  AMIGA_HOST={a.host} AMIGA_PORT={a.port} python3 server/amimcp.py --probe")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nstopping")
    return 0


if __name__ == "__main__":
    sys.exit(main())
