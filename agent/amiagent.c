/*
 * amiagent - the Amiga half of amimcp.
 *
 * A small TCP daemon that lets a remote MCP server run AmigaDOS commands,
 * move files, list directories, read system state, and grab the screen on
 * this machine's behalf. Speaks the framed protocol in ../PROTOCOL.md.
 *
 * Targets AmigaOS 2.04 and up on a bare 68000. That constraint drives most of
 * the shape of this file: no dynamic string library, no recursion, payloads
 * streamed through a fixed 8 KiB buffer rather than held in RAM, and one
 * connection served at a time.
 *
 * SECURITY: this runs arbitrary commands for anyone who can reach the port.
 * Start it with a TOKEN and keep it on a LAN you trust. See PROTOCOL.md.
 */

#ifndef __amigaos__
#error "amiagent targets AmigaOS - build with m68k-amigaos-gcc (see Makefile)"
#endif

/* The NDK's sys/socket.h uses ssize_t, but newlib gates its typedef behind a
 * feature macro that isn't active here. Define it (with newlib's own guard, so
 * this stays conflict-free) BEFORE proto/bsdsocket.h pulls socket.h in. This
 * is the same dance amipkg's http.c does. */
#include <sys/types.h>
#ifndef _SSIZE_T_DECLARED
typedef long ssize_t;
#define _SSIZE_T_DECLARED
#endif

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <dos/datetime.h>
#include <dos/dosextens.h>
#include <exec/io.h>
#include <exec/errors.h>
#include <devices/trackdisk.h>
#include <devices/newstyle.h>
#include <dos/filehandler.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <intuition/intuition.h>
#include <intuition/intuitionbase.h>
#include <graphics/gfxbase.h>
#include <graphics/displayinfo.h>
#include <cybergraphx/cybergraphics.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/keymap.h>
#include <proto/icon.h>
#include <proto/commodities.h>
#include <libraries/commodities.h>
#include <inline/cybergraphics.h>
#include <proto/bsdsocket.h>
#include <rexx/storage.h>
#include <rexx/rxslib.h>
#include <proto/rexxsyslib.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/errno.h>
#include <sys/time.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"
#include "status.h"

/* AmigaDOS version cookie. `Version amiagent` and Workbench's Information
 * window both scan the binary for this string; without it Information shows
 * "Version: ?" — which is what an icon-started agent looked like until now.
 * `used` keeps -Os from discarding a string nothing references. */
static const char __attribute__((used)) verstag[] =
    "$VER: amiagent " AMIAGENT_VERSION " (16.12.2026)";

#ifdef AMIAGENT_SSL
#include <proto/amisslmaster.h>
#include <proto/amissl.h>
#include <libraries/amisslmaster.h>
#include <libraries/amissl.h>
#include <amissl/amissl.h>
#include <amissl/tags.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/obj_mac.h>
#endif

struct Library *SocketBase = NULL;

#ifdef AMIAGENT_SSL
/* TLS via AmiSSL. The agent serves one connection at a time, so a single
 * `g_ssl` selects the transport for send_all/recv_all: non-NULL = this
 * connection is encrypted, NULL = plain. */
struct Library *AmiSSLMasterBase = NULL, *AmiSSLBase = NULL, *AmiSSLExtBase = NULL;
static SSL_CTX *g_ssl_ctx = NULL;    /* server context with the cert, or NULL */
static SSL     *g_ssl     = NULL;    /* the TLS connection being served, or NULL */
static int      g_ssl_errno;         /* AmiSSL's errno sink */
#endif
/* Opened on demand: only truecolor screens need it, and plenty of Amigas do
 * not have it at all. */
struct Library *CyberGfxBase = NULL;

/* bebbo's startup auto-opens intuition.library and graphics.library when the
 * linker pulls in a reference to them, so IntuitionBase/GfxBase are already
 * live here. If your toolchain does NOT auto-open them the link will fail with
 * an undefined IntuitionBase (or the screenshot path will find it NULL) —
 * build with -DAMIAGENT_OWN_LIBBASES to open and close them by hand instead. */
#ifdef AMIAGENT_OWN_LIBBASES
struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase *GfxBase = NULL;
#endif

/* AFB_FPGA is bit 10 of AttnFlags. Present in the NDK that ships with the
 * Apollo toolchain, but not in every older one — define it if it is missing so
 * the 68080 probe below compiles anywhere. */
#ifndef AFF_FPGA
#define AFF_FPGA (1L << 10)
#endif

#define IOBUF 8192

/* Stack for the process a command runs in. Workbench icons routinely ask for
 * 100 KB and more; 16 KB was enough for AmigaDOS commands and nothing else,
 * and quietly wrecked anything larger. Memory is not the constraint here — the
 * target machine has hundreds of megabytes — so be generous. */
#define AMIAGENT_CMD_STACK 262144

static UBYTE g_io[IOBUF];
static char g_token[128];
static int g_have_token = 0;
static int g_quiet = 1;   /* silent unless VERBOSE: see say() */
static int g_stop  = 0;   /* set by the ARexx QUIT command; ends the main loop */

/* Non-NULL when Workbench started us from an icon rather than a Shell running
 * us. Everything that differs between the two hangs off this: where the
 * settings come from (tool types, not ReadArgs), and where output can go — a
 * Workbench start has no console at all, so g_wbcon is either a window opened
 * because VERBOSE asked for one, or nothing. */
static struct WBStartup *g_wbs = NULL;
static BPTR g_wbcon = 0;

extern struct WBStartup *_WBenchMsg;   /* the startup code sets it; NULL from a Shell */

/* Progress output is OFF by default, and that is a safety decision rather than
 * a taste one. An AmigaShell pauses its output the moment someone clicks in
 * the window to mark text; a process writing to it then blocks inside printf
 * until a key is pressed. For a daemon that means the whole agent stops
 * accepting connections because of a window nobody is looking at — which is
 * exactly the wedge this daemon is supposed to not have. VERBOSE opts back in
 * for interactive debugging. */
/* A sortable local timestamp, "YY-MM-DD HH:MM:SS", for the verbose log. */
static void ts_now(char *out, int outsize)
{
    struct DateTime dt;
    char sdate[LEN_DATSTRING], stime[LEN_DATSTRING];
    DateStamp(&dt.dat_Stamp);
    dt.dat_Format  = FORMAT_INT;          /* YY-MM-DD, sortable */
    dt.dat_Flags   = 0;
    dt.dat_StrDay  = NULL;
    dt.dat_StrDate = sdate;
    dt.dat_StrTime = stime;
    if (DateToStr(&dt)) snprintf(out, outsize, "%s %s", sdate, stime);
    else if (outsize) out[0] = '\0';
}

/* The one place anything reaches a screen. From a Shell that is stdout; from
 * Workbench it is the VERBOSE window if there is one, and nowhere if there is
 * not — a WB-started process has no console, and writing to one that is not
 * there is not a thing to find out at the first status line. */
static void emit(const char *text)
{
    if (g_wbs) {
        if (g_wbcon) { FPuts(g_wbcon, (STRPTR)text); Flush(g_wbcon); }
        return;
    }
    fputs(text, stdout);
    fflush(stdout);
}

/* Startup lines: printed whatever QUIET says, because a daemon that starts
 * silently looks like a daemon that failed to start. */
static void note(const char *fmt, ...)
{
    va_list ap;
    char buf[512];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emit(buf);
}

/* A fatal startup error — no trailing newline. Started from an icon there is
 * nowhere to print it and the process is about to exit, so it becomes a
 * requester instead: otherwise double-clicking amiagent before Roadshow is up
 * would visibly do nothing at all. */
static void fail(const char *fmt, ...)
{
    va_list ap;
    char buf[256];
    const char *arg = buf;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (g_wbs) {
        struct EasyStruct es;
        es.es_StructSize   = sizeof es;
        es.es_Flags        = 0;
        es.es_Title        = (UBYTE *)"amiagent";
        es.es_TextFormat   = (UBYTE *)"%s";
        es.es_GadgetFormat = (UBYTE *)"OK";
        if (g_wbcon) { emit(buf); emit("\n"); }
        EasyRequestArgs(NULL, &es, NULL, (APTR)&arg);
        return;
    }
    emit(buf);
    emit("\n");
}

static void say(const char *fmt, ...)
{
    va_list ap;
    char ts[40], buf[640];
    if (g_quiet) return;
    /* Timestamp every verbose line — asked for by a user auto-driving tests, so
     * the log shows what happened and when. */
    ts_now(ts, sizeof ts);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    note("[%s] %s", ts, buf);
}

/* ------------------------------------------------------------------ *
 * Status board
 *
 * A named public semaphore wrapping one struct (see status.h), so a local
 * program - amimon is the one that exists - can show what the agent is doing
 * without opening a socket. The board is static memory in this binary, which
 * is why board_close() must drain readers before main() returns: a reader
 * still holding the semaphore when the seglist unloads would be reading freed
 * RAM, and on AmigaOS that does not fail politely.
 * ------------------------------------------------------------------ */

static struct agent_board g_board;
static char g_board_name[] = AGENT_BOARD_NAME;

static void board_open(UWORD port)
{
    memset(&g_board, 0, sizeof g_board);
    g_board.sem.ss_Link.ln_Name = g_board_name;
    g_board.sem.ss_Link.ln_Pri = 0;
    g_board.board_version = AGENT_BOARD_VERSION;
    g_board.state = AGS_IDLE;
    g_board.tcp_port = port;
    g_board.have_token = (UWORD)g_have_token;
    strcpy(g_board.agent_version, AMIAGENT_VERSION);
    strcpy(g_board.activity, "waiting for a connection");
    DateStamp(&g_board.started);
    AddSemaphore(&g_board.sem);   /* initializes AND publishes; OS 2.04+ only */
}

static void board_close(void)
{
    /* Unlist first so no new reader can find it, then obtain exclusively,
     * which queues behind every reader already inside. When it returns, the
     * board is ours alone and the memory may go away. */
    Forbid();
    RemSemaphore(&g_board.sem);
    Permit();
    ObtainSemaphore(&g_board.sem);
    ReleaseSemaphore(&g_board.sem);
}

/* ------------------------------------------------------------------ *
 * Socket helpers
 * ------------------------------------------------------------------ */

/* Wait until `sock` is readable. Returns 1 ready, 0 timed out, -1 on Ctrl-C or
 * error. Going through WaitSelect rather than a blocking recv() is what keeps
 * Ctrl-C able to stop the daemon while it is parked waiting for a client. */
static int sock_readable(int sock, long secs)
{
    fd_set rd;
    struct timeval tv;
    ULONG sigs = SIGBREAKF_CTRL_C;
    LONG n;

    FD_ZERO(&rd);
    FD_SET(sock, &rd);
    tv.tv_sec = secs;
    tv.tv_usec = 0;

    n = WaitSelect(sock + 1, &rd, NULL, NULL, secs < 0 ? NULL : &tv, &sigs);
    if (sigs & SIGBREAKF_CTRL_C) return -1;
    if (n < 0) return -1;
    if (n == 0) return 0;
    return FD_ISSET(sock, &rd) ? 1 : 0;
}

/* Wait until `sock` can take more data: 1 ready, 0 timed out, -1 on Ctrl-C
 * or error. */
static int sock_writable(int sock, long secs)
{
    fd_set wr;
    struct timeval tv;
    ULONG sigs = SIGBREAKF_CTRL_C;
    LONG n;

    FD_ZERO(&wr);
    FD_SET(sock, &wr);
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    n = WaitSelect(sock + 1, NULL, &wr, NULL, &tv, &sigs);
    if (sigs & SIGBREAKF_CTRL_C) return -1;
    if (n <= 0) return n < 0 ? -1 : 0;
    return FD_ISSET(sock, &wr) ? 1 : 0;
}

/* Read exactly len bytes. Returns 1 on success, 0 on EOF/error/break. */
static int recv_all(int sock, UBYTE *buf, ULONG len)
{
#ifdef AMIAGENT_SSL
    if (g_ssl) {
        /* SSL_read returns decrypted bytes; a TLS record may hold several
         * requests' worth, so the library buffers what select() can't see —
         * hence no WaitSelect here. */
        while (len) {
            int got = SSL_read(g_ssl, buf, (int)(len > 0x7000 ? 0x7000 : len));
            if (got <= 0) return 0;
            buf += got;
            len -= (ULONG)got;
        }
        return 1;
    }
#endif
    while (len) {
        long got;
        int r = sock_readable(sock, 120);
        if (r <= 0) return 0;
        got = recv(sock, (char *)buf, (int)(len > 0x7000 ? 0x7000 : len), 0);
        if (got < 0 && Errno() == EWOULDBLOCK) continue;
        if (got <= 0) return 0;
        buf += got;
        len -= (ULONG)got;
    }
    return 1;
}

static int send_all(int sock, const UBYTE *buf, ULONG len)
{
#ifdef AMIAGENT_SSL
    if (g_ssl) {
        while (len) {
            int put = SSL_write(g_ssl, buf, (int)(len > 0x7000 ? 0x7000 : len));
            if (put <= 0) return 0;
            buf += put;
            len -= (ULONG)put;
        }
        return 1;
    }
#endif
    while (len) {
        long put;
        /* Never block for good on a client that stopped reading: a lost FIN
         * or a stalled link would otherwise park this single-threaded agent
         * in send() and every later connection with it (seen on the A4000
         * an hour into a RAWREAD run, 2026-11-05). */
        if (sock_writable(sock, 60) <= 0) return 0;
        put = send(sock, (char *)buf, (int)(len > 0x7000 ? 0x7000 : len), 0);
        if (put < 0 && Errno() == EWOULDBLOCK) continue;
        if (put <= 0) return 0;
        buf += put;
        len -= (ULONG)put;
    }
    return 1;
}

static void put_be32(UBYTE *p, ULONG v)
{
    p[0] = (UBYTE)(v >> 24); p[1] = (UBYTE)(v >> 16);
    p[2] = (UBYTE)(v >> 8);  p[3] = (UBYTE)v;
}

static ULONG get_be32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) |
           ((ULONG)p[2] << 8) | (ULONG)p[3];
}

static void put_be16(UBYTE *p, UWORD v)
{
    p[0] = (UBYTE)(v >> 8); p[1] = (UBYTE)v;
}

/* Send a response header. The body follows in as many send_all() calls as the
 * handler likes, which is what lets GET stream a file it never fully holds. */
static int send_hdr(int sock, UBYTE status, ULONG len)
{
    UBYTE h[AMI_HDRLEN];
    h[0] = AMI_MAGIC0; h[1] = AMI_MAGIC1; h[2] = AMI_MAGIC2; h[3] = AMI_MAGIC3;
    h[4] = status;
    h[5] = 0; h[6] = 0; h[7] = 0;
    put_be32(h + 8, len);
    return send_all(sock, h, AMI_HDRLEN);
}

static int send_resp(int sock, UBYTE status, const void *payload, ULONG len)
{
    if (!send_hdr(sock, status, len)) return 0;
    if (len && !send_all(sock, (const UBYTE *)payload, len)) return 0;
    return 1;
}

static int send_err(int sock, const char *msg)
{
    g_board.failures++;   /* bare ULONG bump: only this process writes it */
    return send_resp(sock, ST_ERR, msg, (ULONG)strlen(msg));
}

/* ------------------------------------------------------------------ *
 * Growable byte buffer (directory listings, sysinfo)
 * ------------------------------------------------------------------ */

struct buf {
    UBYTE *p;
    ULONG len;
    ULONG cap;
};

static void buf_init(struct buf *b) { b->p = NULL; b->len = b->cap = 0; }
static void buf_free(struct buf *b) { if (b->p) FreeVec(b->p); buf_init(b); }

static int buf_add(struct buf *b, const void *data, ULONG n)
{
    if (b->len + n > b->cap) {
        ULONG ncap = b->cap ? b->cap * 2 : 4096;
        UBYTE *np;
        while (ncap < b->len + n) ncap *= 2;
        np = (UBYTE *)AllocVec(ncap, MEMF_ANY);
        if (!np) return 0;
        if (b->len) CopyMem(b->p, np, b->len);
        if (b->p) FreeVec(b->p);
        b->p = np;
        b->cap = ncap;
    }
    CopyMem((APTR)data, b->p + b->len, n);
    b->len += n;
    return 1;
}

static int buf_str(struct buf *b, const char *s)
{
    return buf_add(b, s, (ULONG)strlen(s));
}

/* ------------------------------------------------------------------ *
 * Command handlers
 * ------------------------------------------------------------------ */

/* Copy a length-delimited (not NUL-terminated) payload into a C string. */
static char *dup_cstr(const UBYTE *p, ULONG len)
{
    char *s = (char *)AllocVec(len + 1, MEMF_ANY);
    if (!s) return NULL;
    if (len) CopyMem((APTR)p, s, len);
    s[len] = '\0';
    return s;
}

static int do_ping(int sock)
{
    char msg[160];
    sprintf(msg, "amiagent %s  AmigaOS dos.library %ld\n",
            AMIAGENT_VERSION, (long)((struct Library *)DOSBase)->lib_Version);
    return send_resp(sock, ST_OK, msg, (ULONG)strlen(msg));
}

/* Run an AmigaDOS command, capturing stdout to a temp file, then stream the
 * file back after the 4-byte return code.
 *
 * The handles we pass are OURS to close. The dos.library autodoc is explicit:
 * "[they] will not be closed by System, you must close them (if needed) after
 * System returns". Getting that backwards leaves the output file open, so it
 * reads back empty AND stays locked, wedging every later command.
 *
 * stderr is captured too where the OS supports it: SYS_Error arrived in
 * dos.library v47 (AmigaOS 3.2). Older systems silently get stdout only. */

/* Size of an open file, or 0. Seek-to-end returns the OLD position, so the
 * second Seek is what actually reports the length. */
static ULONG file_size(BPTR fh)
{
    LONG end;
    if (!fh) return 0;
    if (Seek(fh, 0, OFFSET_END) < 0) return 0;
    end = Seek(fh, 0, OFFSET_BEGINNING);
    return end > 0 ? (ULONG)end : 0;
}

/* Read through a big temporary buffer when one can be spared. Fewer, larger
 * Read() calls mean fewer packet round-trips to the filesystem.
 *
 * It also sidesteps a storage bug seen on Emu68/PiStorm (FFS on SD): reading a
 * file in 8 KB chunks returned WRONG data — six reads of one file gave three
 * different results and never the right one — while 32 KB+ reads were correct
 * every time. An Amiga-side `copy` of the same bytes corrupted identically, so
 * the fault is under DOS, not here. This does not fix that machine; it only
 * keeps us off the path that breaks on it. */
#define PUMPBUF 65536

static int pump(int sock, BPTR fh, ULONG len)
{
    APTR big  = AllocMem(PUMPBUF, MEMF_ANY);
    UBYTE *buf = big ? (UBYTE *)big : g_io;   /* 2 MB machines keep the old path */
    ULONG cap  = big ? PUMPBUF : IOBUF;
    int ok = 1;

    while (len) {
        LONG n = Read(fh, buf, (LONG)(len > cap ? cap : len));
        if (n <= 0) { ok = 0; break; }
        if (!send_all(sock, buf, (ULONG)n)) { ok = 0; break; }
        len -= (ULONG)n;
    }
    if (big) FreeMem(big, PUMPBUF);
    return ok;
}

static const char ERRMARK[] = "\n--- stderr ---\n";

/* ------------------------------------------------------------------ *
 * Command execution
 *
 * The command does NOT run on the accept loop's process. Up to 0.2.0 it did,
 * and a single command that waited for input — any interactive program, a
 * requester nobody answers — parked the whole agent forever. The only recovery
 * was Ctrl-C at the physical machine, which rather defeats a remote agent.
 *
 * So a child process runs the command while this one waits with a deadline.
 * On timeout we answer the client, go back to accepting connections, and leave
 * the command running. PING, INFO, GET, SHOT and INPUT keep working; only a
 * second EXEC is refused, and BREAK can try to stop the stuck one.
 * ------------------------------------------------------------------ */

struct job {
    volatile LONG busy;      /* a command has been started and not yet reaped */
    volatile LONG done;      /* the child has finished; rc is valid */
    LONG rc;
    char cmd[512];
    char outname[64], errname[64];
    int have_err;
    struct Task *parent;
    BYTE sigbit;
    struct Process *proc;
    ULONG clis[8];           /* CLI numbers that existed before we started */
    ULONG started;           /* Delay ticks elapsed, for the "still running" message */
};

/* The current job. A pointer so ABANDON can hand the slot to a fresh struct
 * while the stuck child keeps writing to the old one. */
static struct job g_first_job;
static struct job *g_jobp = &g_first_job;
#define g_job (*g_jobp)

/* Commands given up on with ABANDON that have not finished yet. */
#define MAX_ABANDONED 8
static struct job *g_abandoned[MAX_ABANDONED];
static ULONG g_job_seq = 0;      /* keeps temp names unique across jobs */

/* Record which CLI processes exist right now. System() runs the command in a
 * new CLI, so anything that appears after this snapshot is very likely ours —
 * which is how BREAK finds something to signal. */
static void cli_snapshot(ULONG *bits)
{
    ULONG n, max;
    memset(bits, 0, sizeof g_job.clis);
    Forbid();
    max = MaxCli();
    if (max > 255) max = 255;
    for (n = 1; n <= max; n++)
        if (FindCliProc(n)) bits[n >> 5] |= 1UL << (n & 31);
    Permit();
}

/* The child. Deliberately free of stdio — printf from a second process while
 * the parent may also be writing is not worth the risk. */
static void job_entry(void)
{
    struct job *j;
    struct Task *parent;
    ULONG donemask;
    BPTR in, out, err = 0;

    /* Our own job, which may stop being g_job while we run. The parent stores
     * it once CreateNewProc has returned, so wait for that. */
    while (!(j = (struct job *)FindTask(NULL)->tc_UserData)) Delay(1);

    j->rc = -1;
    out = Open((STRPTR)j->outname, MODE_NEWFILE);
    in = Open((STRPTR)"NIL:", MODE_OLDFILE);
    if (j->have_err) err = Open((STRPTR)j->errname, MODE_NEWFILE);

    if (in && out)
        /* NP_StackSize is passed straight through to the process SystemTags
         * creates for the command. It matters far more than it looks: a
         * command inherits this stack, and a GUI program given too little
         * does not fail politely on a 68k — it walks off the end of the stack
         * and takes the machine down.
         *
         * ScummVM launched from here crash-rebooted an A4000 repeatedly while
         * the same binary started fine from Workbench, because an icon
         * specifies its own stack and this did not. `ScummVM --version`
         * always worked, which is exactly the tell: it exits before the call
         * depth grows. */
        j->rc = SystemTags((STRPTR)j->cmd,
                           SYS_Input, (ULONG)in,
                           SYS_Output, (ULONG)out,
                           err ? SYS_Error : TAG_IGNORE, (ULONG)err,
                           NP_StackSize, AMIAGENT_CMD_STACK,
                           TAG_DONE);

    /* Ours to close — see the dos.library autodoc note in PROTOCOL.md. */
    if (in) Close(in);
    if (out) Close(out);
    if (err) Close(err);

    /* Copy first: once done is set an abandoned job's struct may be freed. */
    parent = j->parent;
    donemask = 1UL << j->sigbit;
    j->done = 1;
    Signal(parent, donemask);
}

/* Finish with a completed job: temp files gone, slot free for the next one. */
static void job_reap(void)
{
    DeleteFile((STRPTR)g_job.outname);
    if (g_job.have_err) DeleteFile((STRPTR)g_job.errname);
    g_job.busy = 0;
    g_job.done = 0;
    g_job.proc = NULL;
}

/* Clear up abandoned commands that have finished since. */
static void abandoned_reap(void)
{
    int i;
    for (i = 0; i < MAX_ABANDONED; i++) {
        struct job *j = g_abandoned[i];
        if (!j || !j->done) continue;
        DeleteFile((STRPTR)j->outname);
        if (j->have_err) DeleteFile((STRPTR)j->errname);
        if (j != &g_first_job) FreeVec(j);
        g_abandoned[i] = NULL;
    }
}

/* Before the program's code goes away: a child still running in it would crash
 * the machine. A command that never ends holds the exit here, harmlessly, with
 * the sockets already closed so a new agent can start. */
static void jobs_wait_all(void)
{
    int i, live;
    do {
        live = (g_job.busy && !g_job.done);
        for (i = 0; i < MAX_ABANDONED; i++)
            if (g_abandoned[i] && !g_abandoned[i]->done) live = 1;
        if (live) Delay(50);
    } while (live);
    Delay(25);                  /* let a finishing child return from our code */
    abandoned_reap();
    if (g_job.busy) job_reap();
}

/* Send rc + captured output for a finished job. */
static int job_reply(int sock)
{
    BPTR fo, fe = 0;
    ULONG outlen, errlen = 0, marklen = 0;
    UBYTE rcbuf[4];
    int ok = 0;

    if (g_job.rc == -1) {
        job_reap();
        return send_err(sock, "could not launch command (not found, or no memory)");
    }

    fo = Open((STRPTR)g_job.outname, MODE_OLDFILE);
    outlen = file_size(fo);
    if (g_job.have_err) {
        fe = Open((STRPTR)g_job.errname, MODE_OLDFILE);
        errlen = file_size(fe);
        if (errlen) marklen = sizeof ERRMARK - 1;
    }

    put_be32(rcbuf, (ULONG)g_job.rc);
    if (send_hdr(sock, ST_OK, 4 + outlen + marklen + errlen) &&
        send_all(sock, rcbuf, 4)) {
        ok = 1;
        if (outlen && !pump(sock, fo, outlen)) ok = 0;
        if (ok && errlen) {
            if (!send_all(sock, (const UBYTE *)ERRMARK, marklen)) ok = 0;
            else if (!pump(sock, fe, errlen)) ok = 0;
        }
    }

    if (fo) Close(fo);
    if (fe) Close(fe);
    job_reap();
    return ok;
}

static int do_exec(int sock, const UBYTE *payload, ULONG len)
{
    UWORD timeout;
    ULONG waited = 0, limit;
    char msg[640];

    if (len < 2) return send_err(sock, "EXEC needs a timeout prefix");
    timeout = (UWORD)((payload[0] << 8) | payload[1]);
    payload += 2;
    len -= 2;
    if (!timeout) timeout = 120;

    /* An earlier command that outlived its deadline may have finished since. */
    if (g_job.busy && g_job.done) job_reap();
    abandoned_reap();

    if (g_job.busy) {
        sprintf(msg,
                "a command is still running after %lus and this agent runs one "
                "at a time: \"%s\". Send BREAK to try to stop it, ABANDON to "
                "leave it running and carry on, or wait.",
                (unsigned long)(g_job.started / 50), g_job.cmd);
        return send_err(sock, msg);
    }

    if (len >= sizeof g_job.cmd) return send_err(sock, "command line too long");
    if (g_job.sigbit == 0 && (g_job.sigbit = AllocSignal(-1)) == -1)
        return send_err(sock, "no signal available");

    CopyMem((APTR)payload, g_job.cmd, len);
    g_job.cmd[len] = '\0';
    g_job.have_err = (((struct Library *)DOSBase)->lib_Version >= 47);
    /* Numbered, because an abandoned command still has its files open. */
    g_job_seq++;
    sprintf(g_job.outname, "T:amiagent-%08lx-%lu.out",
            (unsigned long)FindTask(NULL), (unsigned long)g_job_seq);
    sprintf(g_job.errname, "T:amiagent-%08lx-%lu.err",
            (unsigned long)FindTask(NULL), (unsigned long)g_job_seq);
    g_job.parent = FindTask(NULL);
    g_job.rc = -1;
    g_job.done = 0;
    g_job.started = 0;

    say("exec: %s\n", g_job.cmd);

    ObtainSemaphore(&g_board.sem);
    g_board.cmds++;
    strncpy(g_board.lastcmd, g_job.cmd, sizeof g_board.lastcmd - 1);
    g_board.lastcmd[sizeof g_board.lastcmd - 1] = '\0';
    ReleaseSemaphore(&g_board.sem);

    cli_snapshot(g_job.clis);

    SetSignal(0, 1UL << g_job.sigbit);   /* clear any stale completion signal */
    g_job.busy = 1;
    g_job.proc = CreateNewProcTags(NP_Entry, (ULONG)job_entry,
                                   NP_Name, (ULONG)"amiagent-command",
                                   NP_StackSize, AMIAGENT_CMD_STACK,
                                   TAG_DONE);
    if (!g_job.proc) {
        g_job.busy = 0;
        return send_err(sock, "could not create a process for the command");
    }
    g_job.proc->pr_Task.tc_UserData = g_jobp;   /* job_entry waits for this */

    /* Poll rather than Wait() so Ctrl-C on the agent still works and the
     * deadline is honoured. 1/10s costs nothing next to running a command. */
    limit = (ULONG)timeout * 50UL;
    while (!g_job.done) {
        if (SetSignal(0, 0) & SIGBREAKF_CTRL_C) break;
        if (waited >= limit) break;
        Delay(5);
        waited += 5;
        g_job.started = waited;
    }

    if (g_job.done) return job_reply(sock);

    sprintf(msg,
            "still running after %us. The agent is NOT stuck - it is back to "
            "accepting connections, and other commands still work. Send BREAK "
            "to try to stop it, or run EXEC again later to pick up the result.",
            (unsigned)timeout);
    return send_err(sock, msg);
}

/* Give up on a stuck command: it stays running, unkillable as it may be, and
 * the slot is free for the next EXEC. BREAK cannot help with a command blocked
 * inside a handler; without this only a reboot could. */
static int do_abandon(int sock)
{
    struct job *fresh;
    char msg[640];
    int i;

    abandoned_reap();
    if (!g_job.busy) return send_err(sock, "no command is running");
    if (g_job.done) {
        job_reap();
        return send_resp(sock, ST_OK, "it had already finished", 23);
    }
    for (i = 0; i < MAX_ABANDONED && g_abandoned[i]; i++) ;
    if (i == MAX_ABANDONED)
        return send_err(sock, "too many abandoned commands are still running; "
                              "reboot the Amiga");
    fresh = AllocVec(sizeof *fresh, MEMF_PUBLIC | MEMF_CLEAR);
    if (!fresh) return send_err(sock, "no memory");
    fresh->sigbit = g_job.sigbit;

    sprintf(msg, "abandoned \"%s\". It is still running; EXEC works again.",
            g_job.cmd);
    g_abandoned[i] = g_jobp;
    g_jobp = fresh;
    return send_resp(sock, ST_OK, msg, strlen(msg));
}

/* A clean software restart. A frozen machine cannot run this, so that case
 * needs a reset from outside. */
static int do_reboot(int sock)
{
    send_resp(sock, ST_OK, "rebooting", 9);
    Delay(100);                 /* the reply goes out, and disk buffers settle */
    ColdReboot();
    return 1;
}

/* Best effort: signal the child, and any CLI that appeared after it started —
 * that second part is what actually reaches the command, because System() runs
 * it in its own CLI process that we never get a pointer to. */
/* Ctrl-C the running EXEC and anything it started. Returns how many
 * processes were signalled. Shared by BREAK and a preempting CLAIM. */
static ULONG break_job(void)
{
    ULONG now[8];
    ULONG n, max, hit = 0;

    Forbid();
    if (g_job.proc) { Signal(&g_job.proc->pr_Task, SIGBREAKF_CTRL_C); hit++; }
    Permit();

    cli_snapshot(now);
    Forbid();
    max = MaxCli();
    if (max > 255) max = 255;
    for (n = 1; n <= max; n++) {
        int was = (g_job.clis[n >> 5] >> (n & 31)) & 1;
        struct Process *p = FindCliProc(n);
        if (!was && p) { Signal(&p->pr_Task, SIGBREAKF_CTRL_C); hit++; }
    }
    Permit();

    say("break: signalled %ld process(es)\n", (long)hit);
    return hit;
}

static int do_break(int sock)
{
    ULONG hit;
    char msg[160];

    if (!g_job.busy) return send_err(sock, "no command is running");
    if (g_job.done) { job_reap(); return send_resp(sock, ST_OK, NULL, 0); }

    hit = break_job();
    sprintf(msg, "sent Ctrl-C to %lu process(es); the command may take a "
                 "moment to notice, and not every program obeys it.",
            (unsigned long)hit);
    return send_resp(sock, ST_OK, msg, (ULONG)strlen(msg));
}

/* ------------------------------------------------------------------ *
 * ARexx — run an ARexx program string via rexxsyslib and return its RESULT.
 * The payload is the program source (RXFF_STRING), so a one-liner like
 *   address 'DOPUS.1'; command
 * drives any ARexx-aware application. Needs ARexx running (RexxMast, the
 * "REXX" port). Reply: s32 rc + RESULT string, like EXEC's (rc, output).
 * ------------------------------------------------------------------ */

struct RxsLib *RexxSysBase;   /* opened per call; the agent runs one at a time */

/* The local ARexx host (defined below) must stay serviceable while do_arexx
 * waits, or a client-sent program that does `address AMIAGENT` deadlocks the
 * agent: we would sit in WaitPort(reply) while RexxMast sits waiting for the
 * AMIAGENT port to answer. */
static struct MsgPort *g_rexxhost;
static void rexxhost_drain(void);

static int do_arexx(int sock, const UBYTE *payload, ULONG len)
{
    char *cmd;
    struct MsgPort *reply, *rexxport;
    struct RexxMsg *rm;
    LONG rc;
    char *result = NULL;
    UBYTE rcbuf[4];
    ULONG rlen;

    cmd = dup_cstr(payload, len);
    if (!cmd) return send_err(sock, "out of memory");

    RexxSysBase = (struct RxsLib *)OpenLibrary("rexxsyslib.library", 0);
    if (!RexxSysBase) { FreeVec(cmd); return send_err(sock, "rexxsyslib.library not available"); }

    reply = CreateMsgPort();
    if (!reply) {
        CloseLibrary((struct Library *)RexxSysBase); FreeVec(cmd);
        return send_err(sock, "could not create a reply port");
    }

    rm = CreateRexxMsg(reply, NULL, "AMIAGENT");
    if (!rm) {
        DeleteMsgPort(reply); CloseLibrary((struct Library *)RexxSysBase); FreeVec(cmd);
        return send_err(sock, "could not create the ARexx message");
    }
    rm->rm_Args[0] = CreateArgstring(cmd, (LONG)strlen(cmd));
    rm->rm_Action = RXCOMM | RXFF_STRING | RXFF_RESULT;   /* the string IS the program */

    /* Hand it to RexxMast's port, atomically so the port can't vanish under us. */
    Forbid();
    rexxport = FindPort("REXX");
    if (rexxport) PutMsg(rexxport, (struct Message *)rm);
    Permit();

    if (!rexxport) {
        DeleteArgstring((STRPTR)rm->rm_Args[0]);
        DeleteRexxMsg(rm);
        DeleteMsgPort(reply);
        CloseLibrary((struct Library *)RexxSysBase);
        FreeVec(cmd);
        return send_err(sock, "ARexx is not running (no REXX port - start RexxMast)");
    }

    /* Wait for the reply, but keep serving our own ARexx port meanwhile -
     * the program we just launched may legitimately `address AMIAGENT`. */
    {
        ULONG rsig = 1UL << reply->mp_SigBit;
        ULONG hsig = g_rexxhost ? (1UL << g_rexxhost->mp_SigBit) : 0;
        for (;;) {
            ULONG got = Wait(rsig | hsig);
            if (hsig && (got & hsig)) rexxhost_drain();
            if (got & rsig) break;
        }
    }
    while (GetMsg(reply)) { /* exactly one - our own message comes back */ }

    rc = rm->rm_Result1;
    if (rc == 0 && rm->rm_Result2) result = (char *)rm->rm_Result2;   /* an argstring */

    rcbuf[0] = (UBYTE)(rc >> 24); rcbuf[1] = (UBYTE)(rc >> 16);
    rcbuf[2] = (UBYTE)(rc >> 8);  rcbuf[3] = (UBYTE)rc;
    rlen = result ? (ULONG)strlen(result) : 0;
    if (send_hdr(sock, ST_OK, 4 + rlen)) {
        send_all(sock, rcbuf, 4);
        if (rlen) send_all(sock, (const UBYTE *)result, rlen);
    }

    if (rc == 0 && rm->rm_Result2) DeleteArgstring((STRPTR)rm->rm_Result2);
    DeleteArgstring((STRPTR)rm->rm_Args[0]);
    DeleteRexxMsg(rm);
    DeleteMsgPort(reply);
    CloseLibrary((struct Library *)RexxSysBase);
    FreeVec(cmd);
    return 1;
}

static int do_get(int sock, const UBYTE *payload, ULONG len)
{
    char *path = dup_cstr(payload, len);
    BPTR fh;
    ULONG size = 0;
    int ok = 1;

    if (!path) return send_err(sock, "out of memory");

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        char msg[300];
        sprintf(msg, "cannot open \"%s\" for reading (DOS error %ld)",
                path, (long)IoErr());
        FreeVec(path);
        return send_err(sock, msg);
    }
    FreeVec(path);

    size = file_size(fh);
    if (size > AMI_MAXFRAME) {
        Close(fh);
        return send_err(sock, "file is larger than the 16 MiB frame limit");
    }

    if (!send_hdr(sock, ST_OK, size)) { Close(fh); return 0; }
    ok = pump(sock, fh, size);
    Close(fh);
    return ok;
}

/* GETRANGE: u32 offset + u32 length + path -> those `length` bytes. Lets a
 * client stream a file past the 16 MiB frame limit in pieces (each piece a
 * separate request), the download counterpart to sendFile's chunked upload. */
static int do_getrange(int sock, const UBYTE *payload, ULONG len)
{
    ULONG offset, length;
    char *path;
    BPTR fh;
    int ok;

    if (len < 8) return send_err(sock, "GETRANGE needs an 8-byte offset+length prefix");
    offset = get_be32(payload);
    length = get_be32(payload + 4);
    if (length > AMI_MAXFRAME) return send_err(sock, "range exceeds the 16 MiB frame limit");

    path = dup_cstr(payload + 8, len - 8);
    if (!path) return send_err(sock, "out of memory");
    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        char msg[300];
        sprintf(msg, "cannot open \"%s\" for reading (DOS error %ld)", path, (long)IoErr());
        FreeVec(path); return send_err(sock, msg);
    }
    FreeVec(path);

    if (Seek(fh, (LONG)offset, OFFSET_BEGINNING) < 0) {
        Close(fh); return send_err(sock, "seek past end of file");
    }
    /* The header promises `length` bytes, so it must not promise more than
     * the file holds: a range running past EOF used to announce the full
     * request, send what there was and leave the client waiting mid-frame
     * for the rest. Clamp it — a short frame then means end of file, which
     * is what a chunked reader expects. Seek() returns the previous
     * position, so going to the end and back yields the size. */
    {
        LONG size;
        Seek(fh, 0, OFFSET_END);
        size = Seek(fh, (LONG)offset, OFFSET_BEGINNING);
        if (size < 0) { Close(fh); return send_err(sock, "cannot size that file"); }
        if (offset >= (ULONG)size) length = 0;
        else if (length > (ULONG)size - offset) length = (ULONG)size - offset;
    }
    say("getrange: %lu bytes at %lu\n", (unsigned long)length, (unsigned long)offset);
    if (!send_hdr(sock, ST_OK, length)) { Close(fh); return 0; }
    ok = pump(sock, fh, length);
    Close(fh);
    return ok;
}

/* ------------------------------------------------------------------ *
 * DEVICES / RAWREAD: the disks themselves, read-only
 *
 * Amiga Imager images a disk of a running Amiga over the network: DEVICES
 * says which exec device and unit sit behind each mounted drive, RAWREAD
 * reads block ranges from one. Nothing here ever writes to a device.
 * ------------------------------------------------------------------ */

#define MAX_DRIVES 48

struct drive_rec {
    char  dosname[32];
    char  device[64];
    ULONG unit, flags;
    ULONG blockbytes, surfaces, bpt, lowcyl, highcyl, dostype, bufmem, mask, maxtx;
    LONG  bootpri;
};

/* A FileSysStartupMsg pointer is only one when it points at real memory: a
 * handler such as CON: or RAM: keeps a small integer in dol_Startup. */
static struct FileSysStartupMsg *startup_of(struct DosList *dl)
{
    ULONG raw = (ULONG)dl->dol_misc.dol_handler.dol_Startup;
    struct FileSysStartupMsg *fssm;
    if (raw < 0x100) return NULL;
    fssm = (struct FileSysStartupMsg *)BADDR(raw);
    if (!TypeOfMem(fssm)) return NULL;
    if (!fssm->fssm_Device || !TypeOfMem(BADDR(fssm->fssm_Device))) return NULL;
    if (!fssm->fssm_Environ || !TypeOfMem(BADDR(fssm->fssm_Environ))) return NULL;
    return fssm;
}

static void bstr_copy(char *dst, ULONG cap, BSTR b)
{
    const UBYTE *p = (const UBYTE *)BADDR(b);
    ULONG n = p[0];
    if (n > cap - 1) n = cap - 1;
    CopyMem((APTR)(p + 1), dst, n);
    dst[n] = '\0';
    /* Some mountlists count the terminating NUL in the length. */
    while (n && dst[n - 1] == '\0') n--;
    dst[n] = '\0';
}

/* Every mounted drive with a FileSysStartupMsg. Collected under the DosList
 * lock and handed back, so no device is opened while the list is locked. */
static int collect_drives(struct drive_rec *out, int max)
{
    struct DosList *dl;
    int n = 0;
    dl = LockDosList(LDF_DEVICES | LDF_READ);
    while ((dl = NextDosEntry(dl, LDF_DEVICES)) && n < max) {
        struct FileSysStartupMsg *fssm = startup_of(dl);
        struct DosEnvec *de;
        struct drive_rec *r = &out[n];
        ULONG size;
        if (!fssm) continue;
        de = (struct DosEnvec *)BADDR(fssm->fssm_Environ);
        size = de->de_TableSize;
        memset(r, 0, sizeof *r);
        bstr_copy(r->dosname, sizeof r->dosname, dl->dol_Name);
        bstr_copy(r->device, sizeof r->device, fssm->fssm_Device);
        r->unit = fssm->fssm_Unit;
        r->flags = fssm->fssm_Flags;
        r->blockbytes = de->de_SizeBlock * 4;
        r->surfaces = de->de_Surfaces;
        r->bpt = de->de_BlocksPerTrack;
        r->lowcyl = de->de_LowCyl;
        r->highcyl = de->de_HighCyl;
        r->bufmem = size >= DE_BUFMEMTYPE ? de->de_BufMemType : MEMF_PUBLIC;
        r->maxtx = size >= DE_MAXTRANSFER ? de->de_MaxTransfer : 0;
        r->mask = size >= DE_MASK ? de->de_Mask : 0xFFFFFFFFUL;
        r->bootpri = size >= DE_BOOTPRI ? de->de_BootPri : 0;
        r->dostype = size >= DE_DOSTYPE ? de->de_DosType : 0;
        n++;
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);
    return n;
}

struct rawdev {
    struct MsgPort *port;
    struct IOStdReq *io;
    int open;
};

static int rawdev_open(struct rawdev *d, const char *device, ULONG unit, ULONG flags)
{
    memset(d, 0, sizeof *d);
    if (!(d->port = CreateMsgPort())) return 0;
    if (!(d->io = (struct IOStdReq *)CreateIORequest(d->port, sizeof(struct IOStdReq)))) return 0;
    if (OpenDevice((STRPTR)device, unit, (struct IORequest *)d->io, flags) != 0) return 0;
    d->open = 1;
    return 1;
}

static void rawdev_close(struct rawdev *d)
{
    if (d->open) CloseDevice((struct IORequest *)d->io);
    if (d->io) DeleteIORequest((struct IORequest *)d->io);
    if (d->port) DeleteMsgPort(d->port);
    memset(d, 0, sizeof *d);
}

static int do_devices(int sock)
{
    static struct drive_rec drives[MAX_DRIVES];
    struct buf b;
    char line[320];
    int n, i, j, ok = 1;

    buf_init(&b);
    n = collect_drives(drives, MAX_DRIVES);
    for (i = 0; i < n; i++) {
        struct drive_rec *r = &drives[i];
        sprintf(line, "P\t%s\t%s\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%08lx\t%ld\t%lx\t%08lx\t%lx\n",
                r->dosname, r->device, (unsigned long)r->unit, (unsigned long)r->flags,
                (unsigned long)r->blockbytes, (unsigned long)r->surfaces, (unsigned long)r->bpt,
                (unsigned long)r->lowcyl, (unsigned long)r->highcyl, (unsigned long)r->dostype,
                (long)r->bootpri, (unsigned long)r->bufmem, (unsigned long)r->mask,
                (unsigned long)r->maxtx);
        ok &= buf_str(&b, line);
    }
    /* One geometry per distinct device+unit. */
    for (i = 0; i < n; i++) {
        struct rawdev d;
        struct DriveGeometry g;
        int seen = 0;
        for (j = 0; j < i; j++)
            if (drives[j].unit == drives[i].unit && !strcmp(drives[j].device, drives[i].device)) seen = 1;
        if (seen) continue;
        memset(&g, 0, sizeof g);
        if (rawdev_open(&d, drives[i].device, drives[i].unit, drives[i].flags)) {
            d.io->io_Command = TD_GETGEOMETRY;
            d.io->io_Data = &g;
            d.io->io_Length = sizeof g;
            if (DoIO((struct IORequest *)d.io) != 0) memset(&g, 0, sizeof g);
        }
        rawdev_close(&d);
        sprintf(line, "U\t%s\t%lu\t%lu\t%lu\t%lu\n", drives[i].device,
                (unsigned long)drives[i].unit, (unsigned long)drives[i].flags,
                (unsigned long)g.dg_SectorSize, (unsigned long)g.dg_TotalSectors);
        ok &= buf_str(&b, line);
    }
    if (!ok) { buf_free(&b); return send_err(sock, "out of memory"); }
    ok = send_resp(sock, ST_OK, b.p, b.len);
    buf_free(&b);
    return ok;
}

/* The unit's buffer rules, from its mounted partitions: the strictest
 * MaxTransfer, the memory type and the DMA mask its filesystems use. A unit
 * with no mounted partition gets public memory and 64 KiB transfers. */
static void unit_rules(const char *device, ULONG unit, ULONG *memtype, ULONG *mask, ULONG *maxtx)
{
    static struct drive_rec drives[MAX_DRIVES];
    int n = collect_drives(drives, MAX_DRIVES), i, found = 0;
    *memtype = MEMF_PUBLIC; *mask = 0xFFFFFFFFUL; *maxtx = 0x10000;
    for (i = 0; i < n; i++) {
        if (drives[i].unit != unit || strcmp(drives[i].device, device)) continue;
        if (!found) { *memtype = drives[i].bufmem; *maxtx = 0xFFFFFFFFUL; found = 1; }
        *mask &= drives[i].mask;
        if (drives[i].maxtx && drives[i].maxtx < *maxtx) *maxtx = drives[i].maxtx;
    }
    if (found && *maxtx == 0xFFFFFFFFUL) *maxtx = 0x10000;
    *maxtx &= ~511UL;
    if (*maxtx < 512) *maxtx = 512;
}

static int do_rawread(int sock, const UBYTE *p, ULONG len)
{
    ULONG unit, flags, offhi, offlo, length, memtype, mask, maxtx, done = 0;
    char device[64];
    ULONG namelen;
    UBYTE *buf;
    struct rawdev d;
    UWORD cmd64 = NSCMD_TD_READ64;
    char msg[160];

    if (len < 21) return send_err(sock, "RAWREAD needs unit, flags, offset, length and a device name");
    unit = get_be32(p); flags = get_be32(p + 4);
    offhi = get_be32(p + 8); offlo = get_be32(p + 12); length = get_be32(p + 16);
    namelen = len - 20;
    if (namelen > sizeof device - 1) return send_err(sock, "device name too long");
    CopyMem((APTR)(p + 20), device, namelen);
    device[namelen] = '\0';
    if (length == 0 || length > RAWREAD_MAX || (length & 511) || (offlo & 511))
        return send_err(sock, "offset and length must be multiples of 512, length at most 1 MiB");

    unit_rules(device, unit, &memtype, &mask, &maxtx);
    buf = (UBYTE *)AllocVec(length, memtype);
    if (!buf) return send_err(sock, "out of memory for this range; ask for a smaller one");
    /* The mask's low bits are an alignment rule for the start; the high
     * bits are the address range the controller's DMA reaches. */
    if (((ULONG)buf & ~mask) || (((ULONG)buf + length - 1) & ~(mask | 3UL))) {
        FreeVec(buf);
        return send_err(sock, "no memory this controller can reach (its Mask); ask for a smaller range");
    }
    if (!rawdev_open(&d, device, unit, flags)) {
        rawdev_close(&d); FreeVec(buf);
        sprintf(msg, "cannot open %s unit %lu", device, (unsigned long)unit);
        return send_err(sock, msg);
    }
    say("rawread: %s %lu, %lu bytes at %lu:%lu\n", device, (unsigned long)unit,
        (unsigned long)length, (unsigned long)offhi, (unsigned long)offlo);
    while (done < length) {
        ULONG chunk = length - done, lo = offlo + done, hi = offhi + (lo < offlo ? 1 : 0);
        BYTE err;
        if (chunk > maxtx) chunk = maxtx;
        d.io->io_Data = buf + done;
        d.io->io_Length = chunk;
        d.io->io_Offset = lo;
        if (hi == 0 && lo + chunk - 1 >= lo) {
            d.io->io_Command = CMD_READ;
            d.io->io_Actual = 0;
            err = DoIO((struct IORequest *)d.io);
        } else {
            /* Past 4 GB: the high half travels in io_Actual. */
            d.io->io_Command = cmd64;
            d.io->io_Actual = hi;
            err = DoIO((struct IORequest *)d.io);
            if (err == IOERR_NOCMD && cmd64 == NSCMD_TD_READ64) {
                cmd64 = TD_READ64;
                d.io->io_Command = cmd64;
                d.io->io_Data = buf + done; d.io->io_Length = chunk;
                d.io->io_Offset = lo; d.io->io_Actual = hi;
                err = DoIO((struct IORequest *)d.io);
            }
        }
        if (err != 0 || d.io->io_Actual != chunk) {
            rawdev_close(&d); FreeVec(buf);
            sprintf(msg, "read error %ld at %lu:%lu", (long)err, (unsigned long)hi, (unsigned long)lo);
            return send_err(sock, msg);
        }
        done += chunk;
    }
    rawdev_close(&d);
    {
        int ok = send_resp(sock, ST_OK, buf, length);
        FreeVec(buf);
        return ok;
    }
}

/* REXXPORTS: the Amiga's public message ports, one name per line. These are the
 * ports CMD_AREXX can `address` - ARexx-aware applications and system ports. */
static char g_ports[8192];
static int do_rexxports(int sock)
{
    struct ExecBase *sb = SysBase;
    struct Node *n;
    ULONG at = 0;

    /* Copy names under Forbid (no allocation or I/O while the list is frozen),
     * then send after Permit. */
    Forbid();
    for (n = sb->PortList.lh_Head; n->ln_Succ; n = n->ln_Succ) {
        if (n->ln_Name && n->ln_Name[0]) {
            ULONG l = (ULONG)strlen(n->ln_Name);
            if (at + l + 1 >= sizeof g_ports) break;
            memcpy(g_ports + at, n->ln_Name, l); at += l;
            g_ports[at++] = '\n';
        }
    }
    Permit();
    say("rexxports: %ld bytes\n", (long)at);
    return send_resp(sock, ST_OK, g_ports, at);
}

/* PUT streams straight to disk: the frame body is consumed IOBUF bytes at a
 * time, so pushing a 4 MB binary at a 2 MB A500 works. */
static int do_put(int sock, const UBYTE *head, ULONG headlen, ULONG total)
{
    UWORD pathlen;
    char *path;
    BPTR fh;
    ULONG remaining;
    int ok = 1;

    if (headlen < 2) return send_err(sock, "PUT payload too short");
    pathlen = (UWORD)((head[0] << 8) | head[1]);
    if ((ULONG)pathlen + 2 > headlen) return send_err(sock, "PUT path exceeds prefetched header");

    path = dup_cstr(head + 2, pathlen);
    if (!path) return send_err(sock, "out of memory");

    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) {
        char msg[300];
        sprintf(msg, "cannot open \"%s\" for writing (DOS error %ld)",
                path, (long)IoErr());
        FreeVec(path);
        return send_err(sock, msg);
    }
    say("put: %s\n", path);
    FreeVec(path);

    /* Whatever of the body we already have buffered goes out first... */
    if (headlen > (ULONG)pathlen + 2) {
        ULONG have = headlen - (pathlen + 2);
        if (Write(fh, (APTR)(head + 2 + pathlen), (LONG)have) != (LONG)have) ok = 0;
    }
    /* ...then the rest streams from the socket. */
    remaining = total - headlen;
    while (ok && remaining) {
        ULONG want = remaining > IOBUF ? IOBUF : remaining;
        if (!recv_all(sock, g_io, want)) { ok = 0; break; }
        if (Write(fh, g_io, (LONG)want) != (LONG)want) { ok = 0; break; }
        remaining -= want;
    }
    Close(fh);

    if (!ok) return send_err(sock, "write failed (disk full or connection lost)");
    return send_resp(sock, ST_OK, NULL, 0);
}

/* Adler-32, as zlib computes it, so the client can check with zlib.adler32.
 * Two adds per byte; the modulo runs once per 5552 bytes (the most that
 * cannot overflow 32 bits), so it costs next to nothing even on a 68000. */
static void adler_update(ULONG *a, ULONG *b, const UBYTE *p, ULONG n)
{
    ULONG s1 = *a, s2 = *b;
    while (n) {
        ULONG k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521UL;
        s2 %= 65521UL;
    }
    *a = s1; *b = s2;
}

/* Swallow what is left of a request body so an error reply can be read: the
 * client is still in sendall(), and closing on it turns our explanation into
 * a broken pipe on its side. */
static void drain(int sock, ULONG remaining)
{
    while (remaining) {
        ULONG want = remaining > IOBUF ? IOBUF : remaining;
        if (!recv_all(sock, g_io, want)) return;
        remaining -= want;
    }
}

/* PUTRANGE: u32 offset + u16 pathlen + path + data. The upload counterpart to
 * GETRANGE, for files past the 16 MiB frame limit: the client sends the file
 * as a run of requests, each well under the limit. Offset 0 starts the file
 * anew (MODE_NEWFILE, like PUT), PUTRANGE_APPEND appends (creating the file
 * if needed), any other offset must lie inside the file. Streams to disk
 * exactly like PUT. Reply: u32 position after the write, u32 file size,
 * u32 Adler-32 of the bytes received - enough for the client to know the
 * piece landed where it meant and that nothing was lost on the way. */
static int do_putrange(int sock, const UBYTE *head, ULONG headlen, ULONG total)
{
    ULONG offset, remaining, have, pos, size;
    ULONG s1 = 1, s2 = 0;
    UWORD pathlen;
    char *path;
    BPTR fh;
    int ok = 1;
    UBYTE reply[12];
    char msg[300];

    if (headlen < 6) { drain(sock, total - headlen); return send_err(sock, "PUTRANGE payload too short"); }
    offset = get_be32(head);
    pathlen = (UWORD)((head[4] << 8) | head[5]);
    if ((ULONG)pathlen + 6 > headlen) {
        drain(sock, total - headlen);
        return send_err(sock, "PUTRANGE path exceeds prefetched header");
    }
    path = dup_cstr(head + 6, pathlen);
    if (!path) { drain(sock, total - headlen); return send_err(sock, "out of memory"); }

    if (offset == 0) {
        fh = Open((STRPTR)path, MODE_NEWFILE);
    } else {
        fh = Open((STRPTR)path, MODE_OLDFILE);
        if (!fh && offset == PUTRANGE_APPEND && IoErr() == ERROR_OBJECT_NOT_FOUND)
            fh = Open((STRPTR)path, MODE_NEWFILE);
    }
    if (!fh) {
        sprintf(msg, "cannot open \"%s\" for writing (DOS error %ld)", path, (long)IoErr());
        FreeVec(path);
        drain(sock, total - headlen);
        return send_err(sock, msg);
    }

    /* Seek() answers the previous position, so end-then-back sizes the file. */
    Seek(fh, 0, OFFSET_END);
    size = (ULONG)Seek(fh, 0, OFFSET_CURRENT);
    if (offset == PUTRANGE_APPEND) {
        pos = size;
    } else if (offset > size) {
        sprintf(msg, "offset %lu is past the end of \"%s\" (%lu bytes)",
                (unsigned long)offset, path, (unsigned long)size);
        Close(fh); FreeVec(path);
        drain(sock, total - headlen);
        return send_err(sock, msg);
    } else {
        pos = offset;
        Seek(fh, (LONG)pos, OFFSET_BEGINNING);
    }
    say("putrange: %s at %lu\n", path, (unsigned long)pos);
    FreeVec(path);

    /* Same streaming as PUT. A failed Write stops writing but keeps reading,
     * so the client is not left mid-sendall when the error comes back. */
    have = headlen - (pathlen + 6);
    if (have) {
        adler_update(&s1, &s2, head + 6 + pathlen, have);
        if (Write(fh, (APTR)(head + 6 + pathlen), (LONG)have) != (LONG)have) ok = 0;
        else pos += have;
    }
    remaining = total - headlen;
    while (remaining) {
        ULONG want = remaining > IOBUF ? IOBUF : remaining;
        if (!recv_all(sock, g_io, want)) { Close(fh); return 0; }
        remaining -= want;
        if (!ok) continue;
        adler_update(&s1, &s2, g_io, want);
        if (Write(fh, g_io, (LONG)want) != (LONG)want) ok = 0;
        else pos += want;
    }
    Seek(fh, 0, OFFSET_END);
    size = (ULONG)Seek(fh, 0, OFFSET_CURRENT);
    Close(fh);

    if (!ok) {
        sprintf(msg, "write failed at byte %lu (DOS error %ld, disk full?)",
                (unsigned long)pos, (long)IoErr());
        return send_err(sock, msg);
    }
    put_be32(reply, pos);
    put_be32(reply + 4, size);
    put_be32(reply + 8, (s2 << 16) | s1);
    return send_resp(sock, ST_OK, reply, 12);
}

static void fmt_protection(ULONG prot, char *out)
{
    /* h s p a are set-means-yes; r w e d are set-means-DENIED.
     * Bit 7 is what List renders as 'h'; NDK 3.2 spells the constant
     * FIBF_HOLD (older headers called the same bit FIBF_HIDDEN). */
    out[0] = (prot & FIBF_HOLD)    ? 'h' : '-';
    out[1] = (prot & FIBF_SCRIPT)  ? 's' : '-';
    out[2] = (prot & FIBF_PURE)    ? 'p' : '-';
    out[3] = (prot & FIBF_ARCHIVE) ? 'a' : '-';
    out[4] = (prot & FIBF_READ)    ? '-' : 'r';
    out[5] = (prot & FIBF_WRITE)   ? '-' : 'w';
    out[6] = (prot & FIBF_EXECUTE) ? '-' : 'e';
    out[7] = (prot & FIBF_DELETE)  ? '-' : 'd';
    out[8] = '\0';
}

/* LIST type letter for an ExNext() entry. fib_DirEntryType is > 0 for
 * directories, < 0 for files - but ST_SOFTLINK (3) is positive too, whatever
 * the link points at, so `> 0 ? 'D'` reported every soft link as a directory
 * (RAM:Disk.info, a link to ENVARC:Sys/def_RAM.info, came back as D). A client
 * that recurses into D entries would descend into links. Soft links get their
 * own letter, L. Hard links are the entry itself as far as DOS is concerned:
 * ST_LINKDIR (4) stays D and ST_LINKFILE (-4) stays F. */
static char list_type(LONG t)
{
    if (t == ST_SOFTLINK) return 'L';
    return t > 0 ? 'D' : 'F';
}

static int do_list(int sock, const UBYTE *payload, ULONG len)
{
    char *path = dup_cstr(payload, len);
    BPTR lock;
    struct FileInfoBlock *fib;
    struct buf b;
    int ok;

    if (!path) return send_err(sock, "out of memory");

    lock = Lock((STRPTR)path, ACCESS_READ);
    if (!lock) {
        char msg[300];
        sprintf(msg, "cannot lock \"%s\" (DOS error %ld)", path, (long)IoErr());
        FreeVec(path);
        return send_err(sock, msg);
    }
    FreeVec(path);

    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (!fib) { UnLock(lock); return send_err(sock, "out of memory"); }

    if (!Examine(lock, fib)) {
        FreeDosObject(DOS_FIB, fib);
        UnLock(lock);
        return send_err(sock, "Examine() failed");
    }
    if (fib->fib_DirEntryType <= 0) {
        FreeDosObject(DOS_FIB, fib);
        UnLock(lock);
        return send_err(sock, "path is a file, not a directory");
    }

    buf_init(&b);
    ok = 1;
    while (ExNext(lock, fib)) {
        char line[512], prot[9], sday[LEN_DATSTRING], sdate[LEN_DATSTRING], stime[LEN_DATSTRING];
        struct DateTime dt;

        fmt_protection((ULONG)fib->fib_Protection, prot);

        dt.dat_Stamp = fib->fib_Date;
        dt.dat_Format = FORMAT_DOS;
        dt.dat_Flags = 0;
        dt.dat_StrDay = (STRPTR)sday;
        dt.dat_StrDate = (STRPTR)sdate;
        dt.dat_StrTime = (STRPTR)stime;
        if (!DateToStr(&dt)) { sdate[0] = '\0'; stime[0] = '\0'; }

        sprintf(line, "%c\t%ld\t%s\t%s %s\t%s\n",
                list_type(fib->fib_DirEntryType),
                (long)fib->fib_Size, prot, sdate, stime, fib->fib_FileName);
        if (!buf_str(&b, line)) { ok = 0; break; }
    }

    FreeDosObject(DOS_FIB, fib);
    UnLock(lock);

    if (!ok) { buf_free(&b); return send_err(sock, "out of memory building listing"); }
    ok = send_resp(sock, ST_OK, b.p, b.len);
    buf_free(&b);
    return ok;
}

static int do_info(int sock)
{
    struct buf b;
    char line[256];
    struct ExecBase *sb = SysBase;
    int ok = 1;
    BPTR lock;
    struct DosList *dl;

    buf_init(&b);

    sprintf(line, "agent=amiagent %s\n", AMIAGENT_VERSION); ok &= buf_str(&b, line);
    sprintf(line, "kickstart=%ld.%ld\n", (long)sb->LibNode.lib_Version,
            (long)sb->LibNode.lib_Revision); ok &= buf_str(&b, line);
    sprintf(line, "dos.library=%ld\n",
            (long)((struct Library *)DOSBase)->lib_Version); ok &= buf_str(&b, line);

    {
        ULONG af = sb->AttnFlags;
        const char *cpu = "68000";
        /* The Apollo AC68080 has no AttnFlags bit of its own — exec ran out at
         * AFB_68060 — so it reports itself as an FPGA core that is 68040
         * compatible. Test that pair before the rest of the chain: on any
         * machine without an FPGA CPU bit 10 is clear and the result below is
         * exactly what it always was. */
        if ((af & AFF_FPGA) && (af & AFF_68040)) cpu = "68080";
        else if (af & AFF_68060) cpu = "68060";
        else if (af & AFF_68040) cpu = "68040";
        else if (af & AFF_68030) cpu = "68030";
        else if (af & AFF_68020) cpu = "68020";
        else if (af & AFF_68010) cpu = "68010";
        sprintf(line, "cpu=%s\n", cpu); ok &= buf_str(&b, line);
        sprintf(line, "fpu=%s\n", (af & (AFF_68882 | AFF_68881)) ? "yes" : "no");
        ok &= buf_str(&b, line);
    }

    sprintf(line, "chipram_free=%lu\n", (unsigned long)AvailMem(MEMF_CHIP));
    ok &= buf_str(&b, line);
    sprintf(line, "fastram_free=%lu\n", (unsigned long)AvailMem(MEMF_FAST));
    ok &= buf_str(&b, line);
    sprintf(line, "largest_free=%lu\n", (unsigned long)AvailMem(MEMF_ANY | MEMF_LARGEST));
    ok &= buf_str(&b, line);

    /* Mounted volumes, straight off the DOS list. */
    ok &= buf_str(&b, "volumes=");
    dl = LockDosList(LDF_VOLUMES | LDF_READ);
    if (dl) {
        int first = 1;
        while ((dl = NextDosEntry(dl, LDF_VOLUMES | LDF_READ))) {
            UBYTE *bn = (UBYTE *)BADDR(dl->dol_Name);
            if (bn && bn[0]) {
                char name[64];
                int n = bn[0] < 60 ? bn[0] : 60;
                CopyMem(bn + 1, name, n);
                name[n] = '\0';
                if (!first) ok &= buf_str(&b, ",");
                ok &= buf_str(&b, name);
                first = 0;
            }
        }
        UnLockDosList(LDF_VOLUMES | LDF_READ);
    }
    ok &= buf_str(&b, "\n");

    /* Current directory, so a caller knows where relative paths land. */
    lock = Lock((STRPTR)"", ACCESS_READ);
    if (lock) {
        char cwd[256];
        if (NameFromLock(lock, (STRPTR)cwd, sizeof cwd)) {
            sprintf(line, "cwd=%s\n", cwd);
            ok &= buf_str(&b, line);
        }
        UnLock(lock);
    }

#ifndef AMIAGENT_OWN_LIBBASES
    if (GfxBase) {
        sprintf(line, "graphics.library=%ld\n",
                (long)((struct Library *)GfxBase)->lib_Version);
        ok &= buf_str(&b, line);
    }
#endif

    if (!ok) { buf_free(&b); return send_err(sock, "out of memory building sysinfo"); }
    ok = send_resp(sock, ST_OK, b.p, b.len);
    buf_free(&b);
    return ok;
}

/* ------------------------------------------------------------------ *
 * Screenshot
 * ------------------------------------------------------------------ */

/* Truecolor/RTG capture through cybergraphics.library, which Picasso96 and
 * CyberGraphX both provide. The library isn't in NDK 3.2, so the inline header
 * under vendor/cgx is generated by fd2pragma from the CyberGraphX SDK's own
 * .fd file — the offsets are the SDK's, not guesses.
 *
 * RECTFMT_RGB gives packed 24-bit RGB, which is already the wire format, so
 * there is nothing to repack. */
static int screen_still_open(struct Screen *scr);   /* defined below */

/* Reading a screen has to hold off the task switcher (see screen_still_open),
 * and while it does the whole machine stands still, the TCP stack included. A
 * client watching a screen has it read twice a second. So it is read a few rows at a time, with
 * everybody else let in between. A picture that changes meanwhile can come out
 * part old, part new; the next look puts that right. */
#define SLICE_PIXELS 4096UL     /* chunky: converted from bitplanes, slow */
#define SLICE_BYTES 32768UL     /* truecolour: copied */

/* How many of the `left` rows make one slice: at least one. */
static UWORD slice_rows(ULONG limit, ULONG per_row, UWORD left)
{
    ULONG n = per_row ? limit / per_row : 1;
    if (n < 1) n = 1;
    return n < left ? (UWORD)n : left;
}

/* Between slices a screen can close and another open at the same address. */
static int same_screen(struct Screen *scr, struct BitMap *bm, WORD width, WORD height)
{
    return screen_still_open(scr) && scr->RastPort.BitMap == bm &&
           scr->Width == width && scr->Height == height;
}

/* Packed RGB24 of a rectangle into `pix`. 1 = done, 0 = ReadPixelArray failed,
 * -1 = the screen closed. */
static int read_truecolor(struct Screen *scr, UBYTE *pix,
                          UWORD x, UWORD y, UWORD w, UWORD h)
{
    struct BitMap *bm = scr->RastPort.BitMap;
    WORD sw = scr->Width, sh = scr->Height;
    ULONG rowbytes = (ULONG)w * 3UL;
    UWORD row, n;
    int ok = 1;

    for (row = 0; row < h && ok == 1; row += n) {
        n = slice_rows(SLICE_BYTES, rowbytes, (UWORD)(h - row));
        Forbid();
        if (!same_screen(scr, bm, sw, sh)) ok = -1;
        else ok = ReadPixelArray(pix + (ULONG)row * rowbytes, 0, 0, (UWORD)rowbytes,
                                 &scr->RastPort, x, (UWORD)(y + row), w, n,
                                 RECTFMT_RGB) != 0;
        Permit();
    }
    return ok;
}

static int shot_truecolor(int sock, struct Screen *scr,
                          UWORD sx, UWORD sy, UWORD w, UWORD h)
{
    ULONG rowbytes = (ULONG)w * 3UL;
    ULONG pixbytes = rowbytes * (ULONG)h;
    UBYTE *pix, hdr[8];
    int ok = 0;

    if (!CyberGfxBase)
        CyberGfxBase = OpenLibrary((STRPTR)"cybergraphics.library", 40);
    if (!CyberGfxBase)
        return send_err(sock,
            "this is a truecolor screen and cybergraphics.library v40+ is not "
            "available, so it cannot be captured");

    if (8 + pixbytes > AMI_MAXFRAME)
        return send_err(sock, "screen is too large for the 16 MiB frame limit");

    pix = (UBYTE *)AllocVec(pixbytes, MEMF_ANY);
    if (!pix) return send_err(sock, "not enough memory for the screen buffer");

    /* The slow part, pushing it down the socket, happens after the read. */
    ok = read_truecolor(scr, pix, sx, sy, w, h);
    if (ok < 0) {
        FreeVec(pix);
        return send_err(sock, "that screen closed while it was being captured");
    }
    if (!ok) {
        FreeVec(pix);
        return send_err(sock, "cybergraphics ReadPixelArray() failed");
    }
    ok = 0;

    hdr[0] = SHOT_RGB24;
    hdr[1] = 0;
    put_be16(hdr + 2, w);
    put_be16(hdr + 4, h);
    put_be16(hdr + 6, 0);   /* no palette */

    say("shot: %ldx%ld truecolor\n", (long)w, (long)h);
    if (send_hdr(sock, ST_OK, 8 + pixbytes) &&
        send_all(sock, hdr, 8) &&
        send_all(sock, pix, pixbytes))
        ok = 1;

    FreeVec(pix);
    return ok;
}

/* Screens are numbered front to back, so 0 is whatever is on top right now.
 * Anything further back is still capturable, which matters when a program dies
 * and leaves an empty screen in front of a perfectly healthy Workbench. */
static struct Screen *nth_screen(UBYTE index)
{
    struct Screen *s;
    UBYTE i = 0;

    Forbid();
    for (s = IntuitionBase->FirstScreen; s; s = s->NextScreen, i++)
        if (i == index) break;
    Permit();
    return s;
}

/* Is this screen still open? Call with the task switcher held off.
 *
 * A screen pointer taken under Forbid() and dereferenced after Permit() is a
 * use-after-free waiting for its moment, and the moment is precisely when a
 * program is starting up or dying — which is when something is most likely to
 * be capturing the screen to find out what went wrong. Reading a freed Screen
 * on AmigaOS does not fail politely; it takes the machine down. This agent
 * crash-rebooted an A4000 doing exactly that while ScummVM opened its screen. */
static int screen_still_open(struct Screen *scr)
{
    struct Screen *s;
    for (s = IntuitionBase->FirstScreen; s; s = s->NextScreen)
        if (s == scr) return 1;
    return 0;
}

static int gfx_ready(int sock)
{
#ifdef AMIAGENT_OWN_LIBBASES
    if (!IntuitionBase)
        IntuitionBase = (struct IntuitionBase *)OpenLibrary((STRPTR)"intuition.library", 37);
    if (!GfxBase)
        GfxBase = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 39);
#endif
    if (!IntuitionBase || !GfxBase)
        return send_err(sock, "intuition.library/graphics.library unavailable");
    if (((struct Library *)GfxBase)->lib_Version < 39)
        return send_err(sock, "screenshots need graphics.library v39+ (OS 3.0)");
    return -1;   /* -1 means "fine"; 0 means an error was already sent */
}

/* Pull the optional region/screen selector off a CMD_SHOT or CMD_HASH payload
 * and clamp it to the screen. An absent or zero width/height means "out to the
 * edge", so an empty payload still reads as the whole screen. */
static struct Screen *parse_region(int sock, const UBYTE *p, ULONG len,
                                   UWORD *x, UWORD *y, UWORD *w, UWORD *h)
{
    struct Screen *scr;
    UBYTE index = 0;

    if (len >= 9) index = p[8];
    scr = nth_screen(index);
    if (!scr) { send_err(sock, "no such screen"); return NULL; }

    *x = 0; *y = 0; *w = scr->Width; *h = scr->Height;
    if (len >= 8) {
        *x = (UWORD)((p[0] << 8) | p[1]);
        *y = (UWORD)((p[2] << 8) | p[3]);
        *w = (UWORD)((p[4] << 8) | p[5]);
        *h = (UWORD)((p[6] << 8) | p[7]);
    }
    if (*x >= scr->Width || *y >= scr->Height) {
        send_err(sock, "region starts outside the screen");
        return NULL;
    }
    if (!*w || *x + *w > scr->Width)  *w = (UWORD)(scr->Width  - *x);
    if (!*h || *y + *h > scr->Height) *h = (UWORD)(scr->Height - *y);
    return scr;
}

/* Chunky (planar, depth <= 8) capture of one rectangle. Caller FreeVec()s
 * *pix_out. Returns 0 having already sent an error, or 1 on success. */
static int grab_chunky(int sock, struct Screen *scr,
                       UWORD x, UWORD y, UWORD w, UWORD h,
                       UBYTE **pix_out, UBYTE *pal, UWORD *ncolors_out)
{
    struct RastPort *rp = &scr->RastPort, temprp;
    struct BitMap *tempbm;
    UWORD depth = (UWORD)GetBitMapAttr(rp->BitMap, BMA_DEPTH);
    UWORD ncolors, i;
    ULONG stride, rgb[3];
    UBYTE *pix;

    /* ReadPixelArray8 wants rows padded out to a multiple of 16 pixels. */
    stride = ((ULONG)w + 15UL) & ~15UL;
    pix = (UBYTE *)AllocVec(stride * (ULONG)h, MEMF_ANY | MEMF_CLEAR);
    if (!pix) return send_err(sock, "not enough memory for the screen buffer");

    /* BMF_CLEAR is not optional: ReadPixelArray8 fills only as many planes
     * of the temp bitmap as the screen has, and on a screen shallower than 8
     * whatever sat in the rest came back as the high bits of every pixel. */
    tempbm = AllocBitMap(stride, 1, 8, BMF_CLEAR, NULL);
    if (!tempbm) { FreeVec(pix); return send_err(sock, "not enough memory for the temp bitmap"); }

    temprp = *rp;
    temprp.Layer = NULL;
    temprp.BitMap = tempbm;

    /* Both buffers exist by now, so nothing here needs to allocate — which
     * means the read can run under Forbid() and the screen cannot vanish
     * underneath it. Re-check it is still open before every slice: it may have
     * closed since it was looked up, or since the slice before. */
    {
        struct BitMap *bm = rp->BitMap;
        WORD sw = scr->Width, sh = scr->Height;
        UWORD row, n;
        LONG r = 0;
        int open = 1;

        for (row = 0; row < h && open && r != -1; row += n) {
            n = slice_rows(SLICE_PIXELS, stride, (UWORD)(h - row));
            Forbid();
            open = same_screen(scr, bm, sw, sh);
            if (open)
                r = ReadPixelArray8(rp, x, (UWORD)(y + row), (UWORD)(x + w - 1),
                                    (UWORD)(y + row + n - 1),
                                    pix + (ULONG)row * stride, &temprp);
            Permit();
        }
        if (!open || r == -1) {
            FreeBitMap(tempbm);
            FreeVec(pix);
            return send_err(sock, open ? "ReadPixelArray8() failed"
                                       : "that screen closed while it was being captured");
        }
    }
    FreeBitMap(tempbm);

    /* Repack from the padded stride down to exactly `w` bytes per row. The
     * destination offset is always <= the source offset, so a forward copy is
     * safe even though the regions overlap. */
    if (stride != (ULONG)w) {
        UWORD row;
        for (row = 1; row < h; row++)
            memmove(pix + (ULONG)row * w, pix + (ULONG)row * stride, w);
    }

    ncolors = (UWORD)(1U << depth);
    if (ncolors > 256) ncolors = 256;
    for (i = 0; i < ncolors; i++) {
        GetRGB32(scr->ViewPort.ColorMap, i, 1, rgb);
        pal[i * 3 + 0] = (UBYTE)(rgb[0] >> 24);
        pal[i * 3 + 1] = (UBYTE)(rgb[1] >> 24);
        pal[i * 3 + 2] = (UBYTE)(rgb[2] >> 24);
    }

    *pix_out = pix;
    *ncolors_out = ncolors;
    return 1;
}

/* HAM and EHB screens store something other than palette indices. Only a
 * native chipset mode can be either: an RTG mode ID is a different numbering
 * whose bits merely happen to overlap HAM_KEY, so those are left alone. */
static UBYTE shot_mode_flags(struct Screen *scr, UWORD depth)
{
    ULONG mid = GetVPModeID(&scr->ViewPort);
    if (mid == (ULONG)INVALID_ID || (mid >> 16) > 0x000AUL) return 0;
    if ((mid & HAM_KEY) && (depth == 6 || depth == 8)) return SHOTF_HAM;
    if ((mid & EXTRAHALFBRITE_KEY) && depth == 6) return SHOTF_EHB;
    return 0;
}

/* Grab a screen, or a rectangle of one. Planar screens (depth <= 8) come back
 * as palette + chunky via ReadPixelArray8; RTG/truecolor goes through
 * cybergraphics. PNG encoding happens on the Mac — zlib has no business on a
 * 68000. */
static int do_shot(int sock, const UBYTE *body, ULONG len)
{
    struct Screen *scr;
    UWORD x, y, w, h, depth, ncolors = 0;
    ULONG pixbytes, palbytes, total;
    UBYTE *pix = NULL, hdr[8];
    UBYTE pal[256 * 3];
    int ok = 0;

    if (!gfx_ready(sock)) return 0;
    scr = parse_region(sock, body, len, &x, &y, &w, &h);
    if (!scr) return 0;

    depth = (UWORD)GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH);
    if (depth > 8)
        return shot_truecolor(sock, scr, x, y, w, h);

    if (!grab_chunky(sock, scr, x, y, w, h, &pix, pal, &ncolors)) return 0;

    pixbytes = (ULONG)w * (ULONG)h;
    palbytes = (ULONG)ncolors * 3UL;

    hdr[0] = SHOT_CHUNKY;
    hdr[1] = shot_mode_flags(scr, depth);
    put_be16(hdr + 2, w);
    put_be16(hdr + 4, h);
    put_be16(hdr + 6, ncolors);

    total = 8 + palbytes + pixbytes;
    say("shot: %ldx%ld at %ld,%ld depth %ld\n",
        (long)w, (long)h, (long)x, (long)y, (long)depth);

    if (send_hdr(sock, ST_OK, total) &&
        send_all(sock, hdr, 8) &&
        send_all(sock, pal, palbytes) &&
        send_all(sock, pix, pixbytes))
        ok = 1;

    FreeVec(pix);
    return ok;
}

/* A checksum over a region, so a caller can poll "has this changed yet?"
 * without paying for the pixels. Watching for a cutscene to end, or for a
 * status line to update, is otherwise a stream of full frames pulled across
 * the wire to compare a few hundred bytes. */
static int do_hash(int sock, const UBYTE *body, ULONG len)
{
    struct Screen *scr;
    UWORD x, y, w, h, depth, ncolors = 0;
    UBYTE *pix = NULL, pal[256 * 3], out[4];
    ULONG i, n, sum = 2166136261UL;   /* FNV-1a */

    if (!gfx_ready(sock)) return 0;
    scr = parse_region(sock, body, len, &x, &y, &w, &h);
    if (!scr) return 0;

    depth = (UWORD)GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH);
    if (depth > 8) {
        ULONG rowbytes = (ULONG)w * 3UL;
        if (!CyberGfxBase)
            CyberGfxBase = OpenLibrary((STRPTR)"cybergraphics.library", 40);
        if (!CyberGfxBase)
            return send_err(sock, "truecolor screen needs cybergraphics.library v40+");
        n = rowbytes * (ULONG)h;
        pix = (UBYTE *)AllocVec(n, MEMF_ANY);
        if (!pix) return send_err(sock, "not enough memory for the region buffer");
        i = (ULONG)read_truecolor(scr, pix, x, y, w, h);
        if (i != 1) {
            FreeVec(pix);
            return send_err(sock, i ? "that screen closed while it was being read"
                                    : "cybergraphics ReadPixelArray() failed");
        }
    } else {
        if (!grab_chunky(sock, scr, x, y, w, h, &pix, pal, &ncolors)) return 0;
        n = (ULONG)w * (ULONG)h;
    }

    for (i = 0; i < n; i++) {
        sum ^= pix[i];
        sum *= 16777619UL;
    }
    FreeVec(pix);

    put_be32(out, sum);
    say("hash: %ldx%ld at %ld,%ld\n", (long)w, (long)h, (long)x, (long)y);
    return send_hdr(sock, ST_OK, 4) && send_all(sock, out, 4);
}

/* Every open screen, front to back. Dimensions and mode let the client work
 * out its own coordinate mapping instead of discovering it by trial. */
/* Static, not on the stack. An AmigaOS process gets a few KB of stack and this
 * reply buffer is 800-odd bytes; making it local silently overflowed and hung
 * the agent inside the handler, so it never returned to its accept loop. The
 * daemon handles one connection at a time in this process, so a single shared
 * buffer is safe. */
#define MAX_SCREENS 16
static UBYTE g_screenbuf[1 + MAX_SCREENS * (1 + 2 + 2 + 1 + 4 + 1 + 40)];

static int do_screens(int sock)
{
    struct Screen *s;
    UBYTE *buf = g_screenbuf;
    ULONG at = 1;
    UBYTE count = 0;

    if (!gfx_ready(sock)) return 0;

    Forbid();
    for (s = IntuitionBase->FirstScreen; s && count < MAX_SCREENS; s = s->NextScreen) {
        const char *title = (const char *)s->Title;
        UBYTE tlen = 0;
        if (title) while (tlen < 40 && title[tlen]) tlen++;

        buf[at++] = count;
        put_be16(buf + at, (UWORD)s->Width);  at += 2;
        put_be16(buf + at, (UWORD)s->Height); at += 2;
        buf[at++] = (UBYTE)GetBitMapAttr(s->RastPort.BitMap, BMA_DEPTH);
        put_be32(buf + at, GetVPModeID(&s->ViewPort)); at += 4;
        buf[at++] = tlen;
        if (tlen) { memcpy(buf + at, title, tlen); at += tlen; }
        count++;
    }
    Permit();

    buf[0] = count;
    say("screens: %ld\n", (long)count);
    return send_hdr(sock, ST_OK, at) && send_all(sock, buf, at);
}

/* Where is the pointer? Cheap enough to ask before every click.
 *
 * This is Intuition's pointer. A program that tracks raw mouse deltas keeps a
 * cursor of its own that nothing else can see, so agreement here is necessary
 * but not sufficient when driving one of those. */
static int do_pointer(int sock)
{
    struct Screen *scr;
    UBYTE out[8];

    if (!gfx_ready(sock)) return 0;
    scr = nth_screen(0);
    if (!scr) return send_err(sock, "no screen open");

    Forbid();
    put_be16(out + 0, (UWORD)scr->MouseX);
    put_be16(out + 2, (UWORD)scr->MouseY);
    put_be16(out + 4, (UWORD)scr->Width);
    put_be16(out + 6, (UWORD)scr->Height);
    Permit();

    return send_hdr(sock, ST_OK, 8) && send_all(sock, out, 8);
}

/* ------------------------------------------------------------------ *
 * Intuition object walker (SPIKE)
 * ------------------------------------------------------------------ *
 * A read-only, semantic snapshot of the frontmost screen: its windows and
 * their gadgets, with roles, labels and click-ready absolute bounds. This is
 * the "accessibility tree" complement to CMD_SHOT - the client can reason
 * about the GUI (find the button labelled "OK") instead of hunting pixels.
 * Standard Intuition/GadTools gadgets only; custom screens and bitmap content
 * are invisible here, which is exactly what CMD_SHOT remains for.
 *
 * Walked entirely under Forbid() so the window/gadget lists cannot mutate
 * mid-traversal, into a fixed static buffer (no allocation while forbidden).
 *
 * Line format, one record per line, X/Y/W/H in absolute screen pixels:
 *   S 0 WxH depth=D "title"
 *   W idx X Y WxH state "title"
 *   G id X Y WxH kind state "label" ["value"]
 * A click at X+W/2, Y+H/2 of a G record lands on that gadget.
 */
#define UITREE_MAX 16000
static char g_uitree[UITREE_MAX + 16];

/* Clip src into a fixed field, defanging quotes and control characters so the
 * one-line text format stays parseable (and a hostile window title cannot
 * inject newlines into the reply). */
static void ui_san(char *dst, size_t dstsz, const char *src)
{
    size_t i = 0;
    if (!src) { dst[0] = '\0'; return; }
    for (; src[i] && i < dstsz - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 32 || c > 126 || c == '"') ? ' ' : (char)c;
    }
    dst[i] = '\0';
}

static const char *ui_kind(UWORD gt)
{
    if (gt & GTYP_SYSGADGET) {
        switch (gt & GTYP_SYSTYPEMASK) {
        case GTYP_SIZING:    return "sys:size";
        case GTYP_WDRAGGING: return "sys:drag";
        case GTYP_WDEPTH:    return "sys:depth";
        case GTYP_WZOOM:     return "sys:zoom";
        case GTYP_CLOSE:     return "sys:close";
        case GTYP_ICONIFY:   return "sys:iconify";
        default:             return "sys";
        }
    }
    switch (gt & GTYP_GTYPEMASK) {
    case GTYP_BOOLGADGET:   return "button";
    case GTYP_STRGADGET:    return "string";
    case GTYP_PROPGADGET:   return "prop";
    case GTYP_CUSTOMGADGET: return "custom";
    default:                return "gadget";
    }
}

static ULONG ui_put(ULONG at, const char *s, int *trunc)
{
    ULONG n = (ULONG)strlen(s);
    if (at + n >= UITREE_MAX) { *trunc = 1; return at; }
    memcpy(g_uitree + at, s, n);
    return at + n;
}

/* Nonempty and all decimal digits? Tells a numeric selector (window index /
 * GadgetID) from a text one (title / label substring). */
static int ui_is_num(const char *s)
{
    if (!s || !*s) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

static int ui_num(const char *s)
{
    int v = 0;
    for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (*s - '0');
    return v;
}

/* Case-insensitive substring test (needle within haystack). Empty needle
 * matches anything; a NULL haystack matches nothing. */
static int ui_ci_contains(const char *hay, const char *needle)
{
    size_t nl, k;
    if (!needle || !needle[0]) return 1;
    if (!hay) return 0;
    nl = strlen(needle);
    for (; *hay; hay++) {
        for (k = 0; k < nl; k++) {
            int a = hay[k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (!hay[k] || a != b) break;
        }
        if (k == nl) return 1;
    }
    return 0;
}

/* A gadget's text label (GadTools/plain Intuition), into dst. Empty if the
 * gadget labels with an image or has no text. */
static void ui_label(struct Gadget *g, char *dst, size_t dstsz)
{
    int labk = g->Flags & GFLG_LABELMASK;
    dst[0] = '\0';
    if (labk == GFLG_LABELITEXT && g->GadgetText && g->GadgetText->IText)
        ui_san(dst, dstsz, (const char *)g->GadgetText->IText);
    else if (labk == 0x1000 /* GFLG_LABELSTRING */ && g->GadgetText)
        ui_san(dst, dstsz, (const char *)g->GadgetText);
}

static int do_uitree(int sock)
{
    struct Screen *scr;
    struct Window *w;
    struct Gadget *g;
    ULONG at = 0;
    int wi = 0, trunc = 0;
    char field[64], val[80], line[300];

    if (!gfx_ready(sock)) return 0;

    Forbid();
    scr = IntuitionBase->FirstScreen;                    /* frontmost screen */
    if (scr) {
        ui_san(field, sizeof field, (const char *)scr->Title);
        sprintf(line, "S 0 %dx%d depth=%d \"%s\"\n",
                (int)scr->Width, (int)scr->Height,
                (int)GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH), field);
        at = ui_put(at, line, &trunc);

        for (w = scr->FirstWindow; w && !trunc; w = w->NextWindow, wi++) {
            ui_san(field, sizeof field, (const char *)w->Title);
            sprintf(line, "W %d %d %d %dx%d %s \"%s\"\n", wi,
                    (int)w->LeftEdge, (int)w->TopEdge,
                    (int)w->Width, (int)w->Height,
                    (w->Flags & WFLG_WINDOWACTIVE) ? "active" : "-", field);
            at = ui_put(at, line, &trunc);

            for (g = w->FirstGadget; g && !trunc; g = g->NextGadget) {
                int gx = g->LeftEdge, gy = g->TopEdge;
                int gw = g->Width,    gh = g->Height;
                const char *state;

                /* Resolve the relative-edge flags to an absolute screen box,
                 * so X+W/2,Y+H/2 is directly clickable. */
                if (g->Flags & GFLG_RELRIGHT)  gx += w->Width;
                if (g->Flags & GFLG_RELBOTTOM) gy += w->Height;
                if (g->Flags & GFLG_RELWIDTH)  gw += w->Width;
                if (g->Flags & GFLG_RELHEIGHT) gh += w->Height;
                gx += w->LeftEdge; gy += w->TopEdge;

                ui_label(g, field, sizeof field);

                val[0] = '\0';
                if ((g->GadgetType & GTYP_GTYPEMASK) == GTYP_STRGADGET && g->SpecialInfo) {
                    struct StringInfo *si = (struct StringInfo *)g->SpecialInfo;
                    if (si->Buffer) {
                        char tmp[48];
                        ui_san(tmp, sizeof tmp, (const char *)si->Buffer);
                        sprintf(val, " \"%s\"", tmp);
                    }
                }

                state = (g->Flags & GFLG_DISABLED) ? "disabled"
                      : (g->Flags & GFLG_SELECTED) ? "selected" : "-";

                sprintf(line, "G %d %d %d %dx%d %s %s \"%s\"%s\n",
                        (int)g->GadgetID, gx, gy, gw, gh,
                        ui_kind(g->GadgetType), state, field, val);
                at = ui_put(at, line, &trunc);
            }
        }
    }
    Permit();

    if (trunc) at = ui_put(at, "; truncated\n", &trunc);
    say("uitree: %ld bytes%s\n", (long)at, trunc ? " (truncated)" : "");
    return send_resp(sock, ST_OK, (UBYTE *)g_uitree, at);
}

/* ------------------------------------------------------------------ *
 * Input injection
 * ------------------------------------------------------------------ */

/* Posting events through input.device puts them at the top of the same queue
 * the real mouse and keyboard feed, so every application sees them as genuine
 * input — no per-program cooperation needed.
 *
 * Text goes through keymap.library's MapANSI() rather than a table of our own,
 * which is what makes typing correct on a German (or any other) keymap: the
 * Amiga decides which raw codes and qualifiers produce the character. */

static struct MsgPort *g_inport = NULL;
static struct IOStdReq *g_inreq = NULL;

static int input_open(void)
{
    if (g_inreq) return 1;
    g_inport = CreateMsgPort();
    if (!g_inport) return 0;
    g_inreq = (struct IOStdReq *)CreateIORequest(g_inport, sizeof(struct IOStdReq));
    if (!g_inreq) { DeleteMsgPort(g_inport); g_inport = NULL; return 0; }
    if (OpenDevice((STRPTR)"input.device", 0, (struct IORequest *)g_inreq, 0)) {
        DeleteIORequest((struct IORequest *)g_inreq);
        DeleteMsgPort(g_inport);
        g_inreq = NULL; g_inport = NULL;
        return 0;
    }
    return 1;
}

static void input_close(void)
{
    if (!g_inreq) return;
    CloseDevice((struct IORequest *)g_inreq);
    DeleteIORequest((struct IORequest *)g_inreq);
    DeleteMsgPort(g_inport);
    g_inreq = NULL; g_inport = NULL;
}

static void ie_init(struct InputEvent *ie)
{
    memset(ie, 0, sizeof *ie);
    ie->ie_NextEvent = NULL;
    ie->ie_SubClass = 0;
}

static void input_post(struct InputEvent *ie)
{
    g_inreq->io_Command = IND_WRITEEVENT;
    g_inreq->io_Flags = 0;
    g_inreq->io_Length = sizeof(struct InputEvent);
    g_inreq->io_Data = (APTR)ie;
    DoIO((struct IORequest *)g_inreq);
}

/* IECLASS_POINTERPOS is not in screen pixels but in the monitor's mouse
 * ticks, so a warp has to be scaled by the frontmost screen's resolution over
 * the monitor's MouseTicks, per axis. Measured on OS 3.2 (reported by mightym,
 * PR #7): native monitors report MouseTicks 22,22 (hires interlaced), so
 * unscaled a warp to y=170 on a 640x256 hires screen (Resolution 22,44)
 * landed at 85, a lores screen (44,44) halved both axes and a SuperHires one
 * (11,44) doubled X. A Picasso96 screen reports 11,11 for both and lands 1:1.
 * Taking the ratio from the display database covers all of those, and any
 * driver after them, without special cases. Measured after: all five land on
 * the pixel asked for (SuperHires to the nearest even X, the pointer's own
 * granularity there). */
static void input_move(WORD x, WORD y)
{
    struct InputEvent ie;
    struct Screen *scr;
    ULONG id = (ULONG)INVALID_ID;
    struct DisplayInfo di;
    struct MonitorInfo mi;

    /* Coordinates are relative to the screen, the warp to the display: a
     * screen dragged down by 60 lines put every click 60 lines high. Its
     * LeftEdge/TopEdge are in its own pixels, so add them before scaling. */
    Forbid();
    scr = IntuitionBase->FirstScreen;   /* the frontmost screen */
    if (scr) {
        id = GetVPModeID(&scr->ViewPort);
        x = (WORD)(x + scr->LeftEdge);
        y = (WORD)(y + scr->TopEdge);
    }
    Permit();

    if (id != (ULONG)INVALID_ID
        && GetDisplayInfoData(NULL, (UBYTE *)&di, sizeof di, DTAG_DISP, id) > 0
        && GetDisplayInfoData(NULL, (UBYTE *)&mi, sizeof mi, DTAG_MNTR, id) > 0
        && mi.MouseTicks.x > 0 && mi.MouseTicks.y > 0) {
        x = (WORD)((LONG)x * di.Resolution.x / mi.MouseTicks.x);
        y = (WORD)((LONG)y * di.Resolution.y / mi.MouseTicks.y);
    }

    ie_init(&ie);
    ie.ie_Class = IECLASS_POINTERPOS;   /* monitor mouse ticks, scaled above */
    ie.ie_X = x;
    ie.ie_Y = y;
    input_post(&ie);
}

/* Relative motion, for programs that never ask Intuition where the pointer is.
 * SDL is the common case: it tracks its own cursor from RAWMOUSE deltas and
 * ignores IECLASS_POINTERPOS warps entirely, so input_move() above moves the
 * Intuition pointer while the program's cursor stays exactly where it was.
 *
 * The delta is emitted in small steps rather than one jump. ie_X is a WORD and
 * would carry the whole distance, but a program that accumulates motion per
 * event — or any pointer acceleration in the path — follows a run of modest
 * steps far more predictably than a single large one. */
#define RMOVE_STEP 32

static void input_rmove_once(WORD dx, WORD dy)
{
    struct InputEvent ie;
    ie_init(&ie);
    ie.ie_Class = IECLASS_RAWMOUSE;
    ie.ie_Code = IECODE_NOBUTTON;
    ie.ie_Qualifier = IEQUALIFIER_RELATIVEMOUSE;
    ie.ie_X = dx;
    ie.ie_Y = dy;
    input_post(&ie);
}

static void input_rmove(WORD dx, WORD dy)
{
    while (dx || dy) {
        WORD sx = dx, sy = dy;
        if (sx >  RMOVE_STEP) sx =  RMOVE_STEP;
        if (sx < -RMOVE_STEP) sx = -RMOVE_STEP;
        if (sy >  RMOVE_STEP) sy =  RMOVE_STEP;
        if (sy < -RMOVE_STEP) sy = -RMOVE_STEP;
        input_rmove_once(sx, sy);
        dx = (WORD)(dx - sx);
        dy = (WORD)(dy - sy);
        Delay(1);
    }
}

/* Drive the pointer hard into the top-left corner, giving the caller a known
 * origin to measure a relative move from. Overshooting is the point: both
 * Intuition and SDL clamp at the edge, so a deliberate excess of travel is
 * what makes the resulting position certain rather than approximate. */
static void input_home(void)
{
    int i;
    for (i = 0; i < 24; i++) {
        input_rmove_once(-(RMOVE_STEP * 4), -(RMOVE_STEP * 4));
        Delay(1);
    }
}

static UWORD button_code(UBYTE button)
{
    if (button == IN_BTN_RIGHT) return IECODE_RBUTTON;
    if (button == IN_BTN_MIDDLE) return IECODE_MBUTTON;
    return IECODE_LBUTTON;
}

static void input_button(UBYTE button, int down)
{
    struct InputEvent ie;
    ie_init(&ie);
    ie.ie_Class = IECLASS_RAWMOUSE;
    ie.ie_Code = button_code(button) | (down ? 0 : IECODE_UP_PREFIX);
    /* Relative-mouse with a zero delta: a button change and nothing else. */
    ie.ie_Qualifier = IEQUALIFIER_RELATIVEMOUSE;
    ie.ie_X = 0;
    ie.ie_Y = 0;
    input_post(&ie);
}

/* A full click gesture at an absolute screen position: warp, settle, then
 * press/release `count` times. Shared by the IN_CLICK op and CMD_UIACT so the
 * timing lives in one place. Caller must have called input_open() first. */
static void input_click(WORD x, WORD y, UBYTE button, UBYTE count)
{
    UBYTE n;
    if (!count) count = 1;
    input_move(x, y);
    Delay(2);   /* let Intuition settle on the new pointer position */
    for (n = 0; n < count; n++) {
        input_button(button, 1);
        Delay(2);
        input_button(button, 0);
        if (n + 1 < count) Delay(2);
    }
}

static void input_key(UBYTE raw, int down, UWORD qual)
{
    struct InputEvent ie;
    ie_init(&ie);
    ie.ie_Class = IECLASS_RAWKEY;
    ie.ie_Code = raw | (down ? 0 : IECODE_UP_PREFIX);
    ie.ie_Qualifier = qual;
    input_post(&ie);
}

/* One character, via the active keymap. MapANSI hands back up to three
 * code/qualifier pairs; the last is the key itself and any earlier ones are
 * dead-key prefixes that belong in the ie_Prev*Down fields. */
static void input_char(UBYTE ch)
{
    UBYTE rbuf[6];
    LONG actual;
    UBYTE *r = rbuf;
    struct InputEvent ie;

    actual = MapANSI((STRPTR)&ch, 1, (STRPTR)rbuf, 3, NULL);
    if (actual < 1) return;   /* not typeable on this keymap */

    ie_init(&ie);
    ie.ie_Class = IECLASS_RAWKEY;
    if (actual >= 3) { ie.ie_Prev2DownCode = r[0]; ie.ie_Prev2DownQual = r[1]; r += 2; }
    if (actual >= 2) { ie.ie_Prev1DownCode = r[0]; ie.ie_Prev1DownQual = r[1]; r += 2; }

    ie.ie_Code = r[0];
    ie.ie_Qualifier = r[1];
    input_post(&ie);

    ie.ie_Code = r[0] | IECODE_UP_PREFIX;
    input_post(&ie);
}

/* Invoke a menu item by its keyboard shortcut: right-Amiga + the item's
 * Command char. The keymap gives us the raw code for the character; adding
 * IEQUALIFIER_RCOMMAND makes Intuition treat it as the menu shortcut for the
 * active window. Reliable regardless of where the menu box would lay out. */
static void input_menushort(UBYTE ch)
{
    UBYTE rbuf[6];
    LONG actual;
    struct InputEvent ie;

    actual = MapANSI((STRPTR)&ch, 1, (STRPTR)rbuf, 3, NULL);
    if (actual < 1) return;

    ie_init(&ie);
    ie.ie_Class = IECLASS_RAWKEY;
    ie.ie_Code = rbuf[0];
    ie.ie_Qualifier = (UWORD)(rbuf[1] | IEQUALIFIER_RCOMMAND);
    input_post(&ie);
    ie.ie_Code = rbuf[0] | IECODE_UP_PREFIX;
    input_post(&ie);
}

static int do_input(int sock, const UBYTE *p, ULONG len)
{
    UBYTE op;

    if (!len) return send_err(sock, "empty input request");
    if (!input_open()) return send_err(sock, "cannot open input.device");

    op = p[0];
    p++; len--;

    switch (op) {
    case IN_MOVE:
        if (len < 4) return send_err(sock, "MOVE needs x,y");
        input_move((WORD)((p[0] << 8) | p[1]), (WORD)((p[2] << 8) | p[3]));
        break;

    case IN_BUTTON:
        if (len < 2) return send_err(sock, "BUTTON needs button,down");
        input_button(p[0], p[1]);
        break;

    case IN_KEY:
        if (len < 4) return send_err(sock, "KEY needs rawcode,down,qualifier");
        input_key(p[0], p[1], (UWORD)((p[2] << 8) | p[3]));
        break;

    case IN_TEXT: {
        ULONG i;
        for (i = 0; i < len; i++) {
            input_char(p[i]);
            /* A tick between characters: the input queue is shallow, and
             * applications that poll rather than buffer drop anything faster. */
            Delay(1);
        }
        break;
    }

    case IN_RMOVE:
        if (len < 4) return send_err(sock, "RMOVE needs dx,dy");
        input_rmove((WORD)((p[0] << 8) | p[1]), (WORD)((p[2] << 8) | p[3]));
        break;

    case IN_HOME:
        input_home();
        break;

    /* A whole sequence in one request, so the gaps between events are the
     * Amiga's own ticks rather than however long each round trip took. Sending
     * a press and a release as two requests puts hundreds of milliseconds
     * between them, which programs read as a held button rather than a click —
     * that is a real bug, not a theoretical one. */
    case IN_SCRIPT: {
        UBYTE n, i;
        ULONG at = 1;
        if (!len) return send_err(sock, "SCRIPT needs a count");
        n = p[0];
        for (i = 0; i < n; i++) {
            UBYTE op2;
            if (at >= len) return send_err(sock, "SCRIPT ended early");
            op2 = p[at++];
            switch (op2) {
            case IN_MOVE:
                if (at + 4 > len) return send_err(sock, "SCRIPT MOVE needs x,y");
                input_move((WORD)((p[at] << 8) | p[at+1]),
                           (WORD)((p[at+2] << 8) | p[at+3]));
                at += 4;
                break;
            case IN_BUTTON:
                if (at + 2 > len) return send_err(sock, "SCRIPT BUTTON needs button,down");
                input_button(p[at], p[at+1]);
                at += 2;
                break;
            case IN_KEY:
                if (at + 4 > len) return send_err(sock, "SCRIPT KEY needs rawcode,down,qualifier");
                input_key(p[at], p[at+1], (UWORD)((p[at+2] << 8) | p[at+3]));
                at += 4;
                break;
            case IN_RMOVE:
                if (at + 4 > len) return send_err(sock, "SCRIPT RMOVE needs dx,dy");
                input_rmove((WORD)((p[at] << 8) | p[at+1]),
                            (WORD)((p[at+2] << 8) | p[at+3]));
                at += 4;
                break;
            case IN_HOME:
                input_home();
                break;
            case INS_WAIT:
                if (at + 2 > len) return send_err(sock, "SCRIPT WAIT needs ticks");
                Delay((ULONG)((p[at] << 8) | p[at+1]));
                at += 2;
                break;
            default:
                return send_err(sock, "unknown SCRIPT sub-op");
            }
        }
        break;
    }

    case IN_CLICK: {
        if (len < 6) return send_err(sock, "CLICK needs x,y,button,count");
        input_click((WORD)((p[0] << 8) | p[1]), (WORD)((p[2] << 8) | p[3]),
                    p[4], p[5]);
        break;
    }

    default:
        return send_err(sock, "unknown input op");
    }

    say("input: op %ld\n", (long)op);
    return send_resp(sock, ST_OK, NULL, 0);
}

/* ------------------------------------------------------------------ *
 * Act by object (CMD_UIACT) - the semantic complement to raw INPUT
 * ------------------------------------------------------------------ *
 * Resolve a window+gadget selector to a click centre the way do_uitree
 * reports it, then drive the click through the same input path - so a client
 * clicks "the OK button" rather than a pixel it guessed. Resolution runs under
 * its own Forbid(); the click happens after Permit() (posting input events
 * must not be done while forbidden). */
static int ui_find(const char *win, const char *gsel, WORD *cx, WORD *cy)
{
    struct Screen *scr;
    struct Window *w;
    struct Gadget *g;
    int wi = 0, found = 0;
    int want_wnum = ui_is_num(win) ? ui_num(win) : -1;
    int gnum = ui_is_num(gsel) ? ui_num(gsel) : -1;

    Forbid();
    scr = IntuitionBase->FirstScreen;                    /* frontmost screen */
    for (w = scr ? scr->FirstWindow : NULL; w && !found; w = w->NextWindow, wi++) {
        if (want_wnum >= 0) { if (wi != want_wnum) continue; }
        else if (win && win[0] && !ui_ci_contains((const char *)w->Title, win)) continue;

        for (g = w->FirstGadget; g && !found; g = g->NextGadget) {
            char label[64];
            int match;
            if (gnum >= 0) {
                match = ((int)g->GadgetID == gnum);
            } else if (gsel && gsel[0]) {
                /* Match the visible label OR the role name, so "OK" finds a
                 * button and "close" finds the window's close gadget. */
                ui_label(g, label, sizeof label);
                match = ui_ci_contains(label, gsel)
                     || ui_ci_contains(ui_kind(g->GadgetType), gsel);
            } else {
                match = 0;
            }
            if (!match) continue;
            {
                int gx = g->LeftEdge, gy = g->TopEdge, gw = g->Width, gh = g->Height;
                if (g->Flags & GFLG_RELRIGHT)  gx += w->Width;
                if (g->Flags & GFLG_RELBOTTOM) gy += w->Height;
                if (g->Flags & GFLG_RELWIDTH)  gw += w->Width;
                if (g->Flags & GFLG_RELHEIGHT) gh += w->Height;
                *cx = (WORD)(w->LeftEdge + gx + gw / 2);
                *cy = (WORD)(w->TopEdge + gy + gh / 2);
                found = 1;
            }
        }
    }
    Permit();
    return found;
}

static int do_uiact(int sock, const UBYTE *body, ULONG len)
{
    char req[256], msg[80];
    char *verb, *win, *gsel, *text = NULL;
    WORD cx, cy;
    ULONG n = len < sizeof req - 1 ? len : sizeof req - 1;

    memcpy(req, body, n); req[n] = '\0';

    /* tab-separated: verb \t window \t gadget [\t text] */
    verb = req;
    win = strchr(req, '\t');
    if (!win) return send_err(sock, "UIACT: verb\\twindow\\tgadget");
    *win++ = '\0';
    gsel = strchr(win, '\t');
    if (!gsel) return send_err(sock, "UIACT: missing gadget");
    *gsel++ = '\0';
    text = strchr(gsel, '\t');
    if (text) *text++ = '\0';

    if (!input_open()) return send_err(sock, "cannot open input.device");

    /* menushort needs no gadget: the "gadget" field carries the item's
     * shortcut char, delivered as right-Amiga+char to the active window. */
    if (strcmp(verb, "menushort") == 0) {
        if (!gsel[0]) return send_err(sock, "menushort: no shortcut char");
        input_menushort((UBYTE)gsel[0]);
        sprintf(msg, "menushort '%c'", gsel[0]);
        say("uiact: %s\n", msg);
        return send_resp(sock, ST_OK, (UBYTE *)msg, (ULONG)strlen(msg));
    }

    if (!ui_find(win, gsel, &cx, &cy))
        return send_err(sock, "no matching gadget");

    if (strcmp(verb, "click") == 0) {
        input_click(cx, cy, IN_BTN_LEFT, 1);
    } else if (strcmp(verb, "dclick") == 0) {
        input_click(cx, cy, IN_BTN_LEFT, 2);
    } else if (strcmp(verb, "settext") == 0) {
        const char *t;
        input_click(cx, cy, IN_BTN_LEFT, 1);         /* focus the string gadget */
        Delay(3);
        input_key(0x32, 1, IEQUALIFIER_RCOMMAND);    /* right-Amiga+X: clear line */
        input_key(0x32, 0, IEQUALIFIER_RCOMMAND);
        for (t = text ? text : ""; *t; t++) input_char((UBYTE)*t);
        input_key(0x44, 1, 0);                       /* Return: confirm */
        input_key(0x44, 0, 0);
    } else {
        return send_err(sock, "UIACT verb must be click|dclick|settext|menushort");
    }

    sprintf(msg, "%s at %d,%d", verb, (int)cx, (int)cy);
    say("uiact: %s\n", msg);
    return send_resp(sock, ST_OK, (UBYTE *)msg, (ULONG)strlen(msg));
}

/* ------------------------------------------------------------------ *
 * Menu walker (CMD_MENUS)
 * ------------------------------------------------------------------ *
 * The menu-bar analogue of do_uitree: enumerate a window's menu strip so a
 * client sees File/Edit/... and their items - with the keyboard shortcut and
 * a packed FULLMENUNUM selector - and can invoke an item by shortcut
 * (CMD_UIACT verb "menushort"). Payload is an optional window selector (title
 * substring or index); empty means the active window. Reuses g_uitree as the
 * reply buffer (one command per connection). Text format:
 *   W "window title"
 *   M m enabled "menu name"
 *   I m i s code flags "key" "item text"   (s = "-" for a top-level item)
 */
static struct Window *menu_window(const char *sel)
{
    struct Screen *scr;
    struct Window *w;
    int wi = 0, wnum;
    if (!sel || !sel[0]) return IntuitionBase->ActiveWindow;
    wnum = ui_is_num(sel) ? ui_num(sel) : -1;
    scr = IntuitionBase->FirstScreen;
    for (w = scr ? scr->FirstWindow : NULL; w; w = w->NextWindow, wi++) {
        if (wnum >= 0) { if (wi == wnum) return w; }
        else if (ui_ci_contains((const char *)w->Title, sel)) return w;
    }
    return NULL;
}

static void menu_label(struct MenuItem *it, char *dst, size_t sz)
{
    dst[0] = '\0';
    if ((it->Flags & ITEMTEXT) && it->ItemFill) {
        struct IntuiText *t = (struct IntuiText *)it->ItemFill;
        if (t->IText) ui_san(dst, sz, (const char *)t->IText);
    }
}

/* One I-record for a menu item or subitem. sub<0 = top-level item. */
static ULONG menu_emit(ULONG at, int m, int i, int sub, struct MenuItem *it,
                       int *trunc)
{
    char label[64], key[2], flags[40], line[200];
    UWORD code = (UWORD)FULLMENUNUM(m, i, (sub < 0 ? NOSUB : sub));
    int fl = 0;

    menu_label(it, label, sizeof label);
    key[0] = (it->Flags & COMMSEQ) ? (char)it->Command : '\0';
    key[1] = '\0';

    flags[0] = '\0';
    if (!(it->Flags & ITEMENABLED)) { strcat(flags, "disabled"); fl = 1; }
    if (it->Flags & CHECKIT) { if (fl) strcat(flags, ","); strcat(flags,
                              (it->Flags & CHECKED) ? "checked" : "uncheck"); fl = 1; }
    if (it->SubItem) { if (fl) strcat(flags, ","); strcat(flags, "submenu"); fl = 1; }
    if (!fl) strcpy(flags, "-");

    if (sub < 0)
        sprintf(line, "I %d %d - %u %s \"%s\" \"%s\"\n",
                m, i, code, flags, key, label);
    else
        sprintf(line, "I %d %d %d %u %s \"%s\" \"%s\"\n",
                m, i, sub, code, flags, key, label);
    return ui_put(at, line, trunc);
}

static int do_menus(int sock, const UBYTE *body, ULONG len)
{
    char sel[128], field[64], line[200];
    struct Window *w;
    struct Menu *m;
    ULONG at = 0, n = len < sizeof sel - 1 ? len : sizeof sel - 1;
    int trunc = 0, mi;

    if (!gfx_ready(sock)) return 0;
    memcpy(sel, body, n); sel[n] = '\0';

    Forbid();
    w = menu_window(sel);
    if (w && w->MenuStrip) {
        ui_san(field, sizeof field, (const char *)w->Title);
        sprintf(line, "W \"%s\"\n", field);
        at = ui_put(at, line, &trunc);

        for (m = w->MenuStrip, mi = 0; m && !trunc; m = m->NextMenu, mi++) {
            struct MenuItem *it;
            int ii;
            ui_san(field, sizeof field, (const char *)m->MenuName);
            sprintf(line, "M %d %s \"%s\"\n", mi,
                    (m->Flags & MENUENABLED) ? "on" : "off", field);
            at = ui_put(at, line, &trunc);

            for (it = m->FirstItem, ii = 0; it && !trunc; it = it->NextItem, ii++) {
                struct MenuItem *sub;
                int si;
                at = menu_emit(at, mi, ii, -1, it, &trunc);
                for (sub = it->SubItem, si = 0; sub && !trunc;
                     sub = sub->NextItem, si++)
                    at = menu_emit(at, mi, ii, si, sub, &trunc);
            }
        }
    }
    Permit();

    if (trunc) at = ui_put(at, "; truncated\n", &trunc);
    say("menus: %ld bytes%s\n", (long)at, (w && w->MenuStrip) ? "" : " (no menu strip)");
    return send_resp(sock, ST_OK, (UBYTE *)g_uitree, at);
}

/* ------------------------------------------------------------------ *
 * Local ARexx host port ("AMIAGENT")
 * ------------------------------------------------------------------ *
 * The inverse of CMD_AREXX: instead of the network driving ARexx, a local
 * ARexx script drives the agent's input machinery -
 *
 *   address AMIAGENT
 *   'ACTIVATEWINDOW "CHAT --*"'
 *   'ENTERTEXT "hello<enter>"'
 *
 * so an application can replace its window-activation and raw-input helper
 * binaries with two ARexx lines, gated on FindPort('AMIAGENT'). rc is 0 on
 * success, 5 when a window was not found, 10 on a bad command - RESULT (on
 * rc 0) carries the matched window title or requested text.
 *
 * The port is served from the main loop between requests; commands and the
 * wire protocol never run concurrently, so the input.device state is shared
 * safely with CMD_INPUT. */

static int ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* Key names match the MCP server's tables (server/amiga.py), so ARexx users
 * and amiga_key users read the same documentation. */
static const struct { const char *n; UWORD mask; UBYTE code; } REXX_QUALS[] = {
    { "shift",    0x0001, 0x60 }, { "lshift",   0x0001, 0x60 },
    { "rshift",   0x0002, 0x61 }, { "capslock", 0x0004, 0x62 },
    { "ctrl",     0x0008, 0x63 }, { "control",  0x0008, 0x63 },
    { "alt",      0x0010, 0x64 }, { "lalt",     0x0010, 0x64 },
    { "ralt",     0x0020, 0x65 }, { "amiga",    0x0040, 0x66 },
    { "lamiga",   0x0040, 0x66 }, { "ramiga",   0x0080, 0x67 },
    { "lcommand", 0x0040, 0x66 }, { "rcommand", 0x0080, 0x67 },
};

static const struct { const char *n; UBYTE code; } REXX_KEYS[] = {
    { "backspace", 0x41 }, { "tab",    0x42 }, { "enter",  0x43 },
    { "return",    0x44 }, { "esc",    0x45 }, { "escape", 0x45 },
    { "delete",    0x46 }, { "del",    0x46 }, { "space",  0x40 },
    { "help",      0x5F }, { "up",     0x4C }, { "down",   0x4D },
    { "right",     0x4E }, { "left",   0x4F },
    { "f1", 0x50 }, { "f2", 0x51 }, { "f3", 0x52 }, { "f4", 0x53 },
    { "f5", 0x54 }, { "f6", 0x55 }, { "f7", 0x56 }, { "f8", 0x57 },
    { "f9", 0x58 }, { "f10", 0x59 },
};

static void press_raw(UBYTE code, UWORD qual)
{
    input_key(code, 1, qual);
    Delay(1);
    input_key(code, 0, qual);
}

/* One printable character with qualifiers held. Unlike input_char, dead-key
 * prefixes are skipped: <ctrl c> means "ctrl plus the c key", and a dead-key
 * dance under a held qualifier would confuse the keymap anyway. */
static int press_char(UBYTE ch, UWORD extra)
{
    UBYTE rbuf[6];
    LONG actual;
    const UBYTE *r;

    actual = MapANSI((STRPTR)&ch, 1, (STRPTR)rbuf, 3, NULL);
    if (actual < 1) return 0;
    r = rbuf + (actual - 1) * 2;
    press_raw(r[0], (UWORD)(r[1] | extra));
    return 1;
}

/* A commodities-style key description: zero or more qualifier words, then a
 * key word - "enter", "ctrl c", "shift f1". A lone qualifier word ("ctrl")
 * presses that qualifier key by itself. Words split on space or '+'. */
static int key_token(const char *tok)
{
    char buf[64], *words[6];
    int nw = 0, i, w;
    UWORD qual = 0;

    strncpy(buf, tok, sizeof buf - 1);
    buf[sizeof buf - 1] = '\0';

    for (i = 0; buf[i] && nw < 6; ) {
        while (buf[i] == ' ' || buf[i] == '+') i++;
        if (!buf[i]) break;
        words[nw++] = buf + i;
        while (buf[i] && buf[i] != ' ' && buf[i] != '+') i++;
        if (buf[i]) buf[i++] = '\0';
    }
    if (!nw) return 0;

    /* Every word but the last must be a qualifier. */
    for (w = 0; w < nw - 1; w++) {
        int hit = 0;
        for (i = 0; i < (int)(sizeof REXX_QUALS / sizeof REXX_QUALS[0]); i++)
            if (ci_eq(words[w], REXX_QUALS[i].n)) { qual |= REXX_QUALS[i].mask; hit = 1; break; }
        if (!hit) return 0;
    }

    for (i = 0; i < (int)(sizeof REXX_KEYS / sizeof REXX_KEYS[0]); i++)
        if (ci_eq(words[nw - 1], REXX_KEYS[i].n)) {
            press_raw(REXX_KEYS[i].code, qual);
            return 1;
        }
    for (i = 0; i < (int)(sizeof REXX_QUALS / sizeof REXX_QUALS[0]); i++)
        if (ci_eq(words[nw - 1], REXX_QUALS[i].n)) {
            press_raw(REXX_QUALS[i].code, (UWORD)(qual | REXX_QUALS[i].mask));
            return 1;
        }
    if (strlen(words[nw - 1]) == 1)
        return qual ? press_char((UBYTE)words[nw - 1][0], qual)
                    : (input_char((UBYTE)words[nw - 1][0]), 1);
    return 0;
}

/* Type text, expanding <token> key descriptions inline ("blah<enter>"),
 * "<<" for a literal '<'. An unrecognised token is typed as-is, so stray
 * angle brackets in ordinary text cannot swallow characters. */
static void enter_text(const char *s)
{
    while (*s) {
        if (s[0] == '<' && s[1] == '<') { input_char('<'); Delay(1); s += 2; continue; }
        if (*s == '<') {
            const char *e = strchr(s + 1, '>');
            if (e && e - s - 1 > 0 && e - s - 1 < 48) {
                char tok[48];
                memcpy(tok, s + 1, (size_t)(e - s - 1));
                tok[e - s - 1] = '\0';
                if (key_token(tok)) { Delay(1); s = e + 1; continue; }
            }
        }
        input_char((UBYTE)*s++);
        Delay(1);
    }
}

/* Case-insensitive title match: AmigaDOS wildcards, with '*' accepted as an
 * alias for #? and a plain string matching as a substring (the same contract
 * ui_find uses for window selectors). */
static int title_match(const char *title, const char *pat)
{
    char pbuf[128], ptok[300];
    LONG r;
    size_t i, j = 0;

    for (i = 0; pat[i] && j < sizeof pbuf - 3; i++) {
        if (pat[i] == '*') { pbuf[j++] = '#'; pbuf[j++] = '?'; }
        else pbuf[j++] = pat[i];
    }
    pbuf[j] = '\0';

    r = ParsePatternNoCase((STRPTR)pbuf, (STRPTR)ptok, sizeof ptok);
    if (r < 0) return 0;
    if (r == 0) return ui_ci_contains(title, pat);
    return MatchPatternNoCase((STRPTR)ptok, (STRPTR)title) ? 1 : 0;
}

/* Find a window by title pattern on any screen and activate it, bringing its
 * screen forward first when needed. The window pointer is resolved under
 * Forbid() and used just after Permit() - the same small race every by-title
 * operation in this file accepts. */
static int win_activate(const char *pat, char *out, size_t outsz)
{
    struct Screen *scr, *fscr = NULL;
    struct Window *w, *fw = NULL;

    Forbid();
    for (scr = IntuitionBase->FirstScreen; scr && !fw; scr = scr->NextScreen)
        for (w = scr->FirstWindow; w; w = w->NextWindow) {
            if (!w->Title) continue;
            if (title_match((const char *)w->Title, pat)) { fw = w; fscr = scr; break; }
        }
    if (fw && out && outsz) {
        strncpy(out, (const char *)fw->Title, outsz - 1);
        out[outsz - 1] = '\0';
    }
    Permit();

    if (!fw) return 0;
    if (fscr != IntuitionBase->FirstScreen) ScreenToFront(fscr);
    ActivateWindow(fw);
    return 1;
}

/* ------------------------------------------------------------------ *
 * Task priority by name. ChangeTaskPri only reaches CLI processes; the tasks
 * people actually need to re-prioritise - a Workbench-started player spinning
 * at 100% CPU and starving its own decoder - have no CLI number at all. So:
 * find the task by case-insensitive substring across the running task and
 * Exec's ready/waiting lists, and SetTaskPri() it. Match, read, and set all
 * happen under one Forbid() so the task cannot exit in between. */

/* An exact (case-insensitive) name match beats a substring one: "imp3" must
 * pick the player task "imp3", not "IMP3 - Debugger". */
static void task_scan(const char *pat, struct Node *n,
                      struct Task **exact, struct Task **sub)
{
    if (!n->ln_Name) return;
    if (ci_eq(n->ln_Name, pat)) {
        if (!*exact) *exact = (struct Task *)n;
    } else if (ui_ci_contains(n->ln_Name, pat)) {
        if (!*sub) *sub = (struct Task *)n;
    }
}

static int task_setpri(const char *pat, LONG pri, char *out, size_t outsz)
{
    struct Task *hit, *exact = NULL, *sub = NULL;
    struct Node *n;
    char name[64];
    LONG old = 0;

    Forbid();
    task_scan(pat, &FindTask(NULL)->tc_Node, &exact, &sub);
    for (n = SysBase->TaskReady.lh_Head; n->ln_Succ; n = n->ln_Succ)
        task_scan(pat, n, &exact, &sub);
    for (n = SysBase->TaskWait.lh_Head; n->ln_Succ; n = n->ln_Succ)
        task_scan(pat, n, &exact, &sub);
    hit = exact ? exact : sub;
    if (hit) {
        strncpy(name, hit->tc_Node.ln_Name ? hit->tc_Node.ln_Name : "(unnamed)",
                sizeof name - 1);
        name[sizeof name - 1] = '\0';
        old = SetTaskPri(hit, (BYTE)pri);
    }
    Permit();

    if (!hit) return 0;
    if (out && outsz >= sizeof name + 32)
        sprintf(out, "%s pri %ld -> %ld", name, (long)old, (long)pri);
    return 1;
}

static ULONG tasklist_put(char *out, size_t outsz, ULONG at, struct Node *n)
{
    char line[56];
    size_t len;

    strncpy(line, n->ln_Name ? n->ln_Name : "(unnamed)", 40);
    line[40] = '\0';
    sprintf(line + strlen(line), " (%ld)", (long)n->ln_Pri);
    len = strlen(line);
    if (at + len + 3 >= outsz) return at;
    if (at) { out[at++] = ','; out[at++] = ' '; }
    memcpy(out + at, line, len);
    at += len;
    out[at] = '\0';
    return at;
}

static void task_list(const char *pat, char *out, size_t outsz)
{
    struct Node *n;
    ULONG at = 0;

    out[0] = '\0';
    Forbid();
    n = &FindTask(NULL)->tc_Node;
    if (!pat[0] || (n->ln_Name && ui_ci_contains(n->ln_Name, pat)))
        at = tasklist_put(out, outsz, at, n);
    for (n = SysBase->TaskReady.lh_Head; n->ln_Succ; n = n->ln_Succ)
        if (!pat[0] || (n->ln_Name && ui_ci_contains(n->ln_Name, pat)))
            at = tasklist_put(out, outsz, at, n);
    for (n = SysBase->TaskWait.lh_Head; n->ln_Succ; n = n->ln_Succ)
        if (!pat[0] || (n->ln_Name && ui_ci_contains(n->ln_Name, pat)))
            at = tasklist_put(out, outsz, at, n);
    Permit();
}

/* Dispatch one port command. rc: 0 ok, 5 not found, 10 bad command/unusable. */
/* ------------------------------------------------------------------ *
 * Leases — taking turns on a shared machine
 *
 * Several clients (typically several Claude sessions, each with its own MCP
 * server) used to negotiate among themselves who may use an Amiga and for how
 * long. The agent is the one place every one of them passes through, so the
 * arbitration lives here:
 *
 *   - a client names itself per connection (CMD_AS);
 *   - CLAIM takes the machine, or a place in the queue, for a number of
 *     seconds at a priority; claiming again renews or refreshes;
 *   - while someone holds the lease, every other client's commands are refused
 *     with "BUSY: ..." saying who holds it, for how long, and its queue place;
 *   - when the lease ends (RELEASE, TTL, or idle while others wait) the best
 *     waiter gets it: highest priority first, then longest waiting;
 *   - a claim with CLAIM_PREEMPT takes the lease from a holder of LOWER
 *     priority. The holder goes back to the head of its priority in the queue
 *     and reads why on its next request — there is no way to push a message
 *     to an MCP client, so "notify" means "tell it the next time it asks".
 *
 * Priorities are configured on the Amiga, in ENV:amiagent.prio (falling back
 * to ENVARC:), one "pattern priority" per line, AmigaDOS patterns, first
 * match wins. A configured name gets that priority (or less, if it asks for
 * less); an unconfigured one is capped at LEASE_PRIO_DEFAULT. The file is read
 * on every claim, so pushing a new one takes effect at once.
 *
 * Without any CLAIM the agent behaves exactly as before: no holder, nothing
 * refused. Leases are cooperative between well-behaved clients, not a
 * security boundary — the token is that.
 * ------------------------------------------------------------------ */

struct lease_ent {
    char  name[LEASE_NAMELEN];
    char  note[48];
    UWORD prio;        /* effective priority */
    ULONG ttl;         /* seconds asked for */
    ULONG since;       /* holder: granted at; waiter: queued at (0 = preempted) */
    ULONG seen;        /* last time this name asked for anything */
};

static struct lease_ent g_holder;           /* name[0] == 0: nobody holds it */
static ULONG g_holder_until;
static struct lease_ent g_queue[LEASE_QUEUE];
static int   g_nqueue;
static int   g_paused;                      /* Exchange "Disable" or ARexx PAUSE */
static ULONG g_lease_idle  = 300;           /* holder silent this long + waiters -> lapse */
static ULONG g_queue_stale = 180;           /* waiter silent this long -> dropped */

#define LEASE_NOTICES 4
static struct { char name[LEASE_NAMELEN]; char text[200]; } g_notice[LEASE_NOTICES];
static int g_notice_next;

static ULONG now_secs(void)
{
    struct DateStamp ds;
    DateStamp(&ds);
    return (ULONG)ds.ds_Days * 86400UL + (ULONG)ds.ds_Minute * 60UL +
           (ULONG)ds.ds_Tick / TICKS_PER_SECOND;
}

/* Seconds since t, never "negative": the clock is wall time, and a machine
 * that sets it by NTP at boot (the A2000) can step it backwards. */
static ULONG age(ULONG now, ULONG t)
{
    return now > t ? now - t : 0;
}

static void hhmmss(ULONG t, char *out)
{
    t %= 86400UL;
    sprintf(out, "%02lu:%02lu:%02lu", (unsigned long)(t / 3600),
            (unsigned long)(t / 60 % 60), (unsigned long)(t % 60));
}

/* Copy a wire string into a fixed field, printable ASCII only. */
static void clean_copy(char *dst, ULONG dstsz, const UBYTE *src, ULONG n)
{
    ULONG i;
    if (n > dstsz - 1) n = dstsz - 1;
    for (i = 0; i < n; i++) {
        UBYTE c = src[i];
        dst[i] = (c < 32 || c > 126) ? '_' : (char)c;
    }
    dst[n] = '\0';
}

static void notice_set(const char *name, const char *text)
{
    int i;
    for (i = 0; i < LEASE_NOTICES; i++)
        if (ci_eq(g_notice[i].name, name)) break;
    if (i == LEASE_NOTICES) { i = g_notice_next; g_notice_next = (g_notice_next + 1) % LEASE_NOTICES; }
    strncpy(g_notice[i].name, name, LEASE_NAMELEN - 1);
    g_notice[i].name[LEASE_NAMELEN - 1] = '\0';
    strncpy(g_notice[i].text, text, sizeof g_notice[i].text - 1);
    g_notice[i].text[sizeof g_notice[i].text - 1] = '\0';
}

/* Hand over (and forget) the notice for `name`, if any. */
static int notice_take(const char *name, char *out, ULONG outsz)
{
    int i;
    if (!name[0]) return 0;
    for (i = 0; i < LEASE_NOTICES; i++) {
        if (g_notice[i].name[0] && ci_eq(g_notice[i].name, name)) {
            strncpy(out, g_notice[i].text, outsz - 1);
            out[outsz - 1] = '\0';
            g_notice[i].name[0] = '\0';
            return 1;
        }
    }
    return 0;
}

/* Configured priority for `name`, or -1. "pattern prio" per line, # comments. */
static int prio_config(const char *name)
{
    static const char *const files[] = { "ENV:amiagent.prio", "ENVARC:amiagent.prio" };
    char line[128], tok[64];
    UBYTE pat[132];
    int f, found = -1;

    for (f = 0; f < 2; f++) {
        BPTR fh = Open((STRPTR)files[f], MODE_OLDFILE);
        if (!fh) continue;
        while (found < 0 && FGets(fh, (STRPTR)line, sizeof line)) {
            char *p = line, *q;
            int n;
            while (*p == ' ' || *p == '\t') p++;
            if (!*p || *p == '#' || *p == ';' || *p == '\n') continue;
            q = p;
            while (*q && *q != ' ' && *q != '\t' && *q != '\n') q++;
            n = (int)(q - p);
            if (n <= 0 || 2 * n >= (int)sizeof tok) continue;
            /* "*" is only an AmigaDOS wildcard when the WildStar flag is set,
             * which it usually is not; "raytracer*" is what anyone writes, so
             * read it as "raytracer#?". */
            {
                int k, o = 0;
                for (k = 0; k < n; k++) {
                    if (p[k] == '*') { tok[o++] = '#'; tok[o++] = '?'; }
                    else tok[o++] = p[k];
                }
                tok[o] = '\0';
            }
            while (*q == ' ' || *q == '\t') q++;
            if (*q < '0' || *q > '9') continue;
            if (ParsePatternNoCase((STRPTR)tok, pat, sizeof pat) < 0) continue;
            if (MatchPatternNoCase(pat, (STRPTR)name)) {
                found = atoi(q);
                if (found > 100) found = 100;
            }
        }
        Close(fh);
        /* The first file that exists is the configuration, matching or not:
         * ENV: is the live copy, and a stale ENVARC: must not override it. */
        break;
    }
    return found;
}

static UWORD prio_effective(const char *name, UWORD asked)
{
    int cfg = prio_config(name);
    int cap = cfg >= 0 ? cfg : LEASE_PRIO_DEFAULT;
    if (asked == 0 || asked > cap) return (UWORD)cap;
    return asked;
}

static int queue_find(const char *name)
{
    int i;
    for (i = 0; i < g_nqueue; i++)
        if (ci_eq(g_queue[i].name, name)) return i;
    return -1;
}

static void queue_remove(int i)
{
    if (i < 0 || i >= g_nqueue) return;
    memmove(&g_queue[i], &g_queue[i + 1], (g_nqueue - i - 1) * sizeof g_queue[0]);
    g_nqueue--;
}

/* Does waiter a go before waiter b? Higher priority, then longer waiting. */
static int queue_before(const struct lease_ent *a, const struct lease_ent *b)
{
    if (a->prio != b->prio) return a->prio > b->prio;
    return a->since < b->since;
}

/* 1-based place of queue entry i. */
static int queue_pos(int i)
{
    int j, pos = 1;
    for (j = 0; j < g_nqueue; j++)
        if (j != i && queue_before(&g_queue[j], &g_queue[i])) pos++;
    return pos;
}

static void lease_board(ULONG now)
{
    int i;
    char *q;
    ObtainSemaphore(&g_board.sem);
    g_board.paused = (UWORD)g_paused;
    g_board.queue_len = (UWORD)g_nqueue;
    strcpy(g_board.lease_holder, g_holder.name);
    g_board.lease_prio = g_holder.name[0] ? g_holder.prio : 0;
    g_board.lease_left = (g_holder.name[0] && g_holder_until > now) ? g_holder_until - now : 0;
    strcpy(g_board.lease_note, g_holder.note);
    q = g_board.queue_text;
    q[0] = '\0';
    for (i = 0; i < g_nqueue; i++) {
        char one[48];
        sprintf(one, "%s%s(%u)", i ? " " : "", g_queue[i].name, (unsigned)g_queue[i].prio);
        if (strlen(q) + strlen(one) >= sizeof g_board.queue_text) break;
        strcat(q, one);
    }
    ReleaseSemaphore(&g_board.sem);
}

/* Give the lease to the best live waiter, or to nobody. */
static void lease_promote(ULONG now)
{
    int i, best = -1;

    for (i = 0; i < g_nqueue; ) {
        if (age(now, g_queue[i].seen) > g_queue_stale) {
            say("lease: dropping stale waiter %s\n", g_queue[i].name);
            queue_remove(i);
            continue;
        }
        if (best < 0 || queue_before(&g_queue[i], &g_queue[best])) best = i;
        i++;
    }
    memset(&g_holder, 0, sizeof g_holder);
    g_holder_until = 0;
    if (best >= 0) {
        char t[12], msg[120];
        g_holder = g_queue[best];
        queue_remove(best);
        g_holder.since = now;
        g_holder.seen = now;     /* grace: it has g_lease_idle to show up */
        g_holder_until = now + g_holder.ttl;
        hhmmss(now, t);
        sprintf(msg, "lease granted from the queue at %s, for %lus", t,
                (unsigned long)g_holder.ttl);
        notice_set(g_holder.name, msg);
        say("lease: %s now holds the machine\n", g_holder.name);
    }
}

/* Expire and lapse. Called from the main loop's tick and before every
 * request, so nothing depends on a client coming back. */
static void lease_tick(void)
{
    ULONG now = now_secs();
    if (g_holder.name[0]) {
        char msg[160], t[12];
        hhmmss(now, t);
        if (now >= g_holder_until) {
            sprintf(msg, "your lease ran out at %s (ttl %lus); claim again to queue",
                    t, (unsigned long)g_holder.ttl);
            notice_set(g_holder.name, msg);
            lease_promote(now);
        } else if (g_nqueue && age(now, g_holder.seen) > g_lease_idle) {
            sprintf(msg, "your lease lapsed at %s: idle for %lus while others waited",
                    t, (unsigned long)(age(now, g_holder.seen)));
            notice_set(g_holder.name, msg);
            lease_promote(now);
        }
    } else if (g_nqueue) {
        lease_promote(now);
    }
    lease_board(now);
}

static void lease_seen(const char *who)
{
    ULONG now = now_secs();
    int i;
    if (!who[0]) return;
    if (g_holder.name[0] && ci_eq(g_holder.name, who)) g_holder.seen = now;
    else if ((i = queue_find(who)) >= 0) g_queue[i].seen = now;
}

/* Format the "where things stand" lines shared by CLAIM, RELEASE, LEASES. */
static ULONG lease_status(char *out, ULONG outsz, const char *who)
{
    ULONG now = now_secs(), n;
    int i;
    char *p = out;

    n = sprintf(p, "paused=%d\n", g_paused); p += n;
    if (g_holder.name[0]) {
        n = sprintf(p, "holder=%s\nholder_prio=%u\nholder_left=%lu\nholder_idle=%lu\nholder_note=%s\n",
                    g_holder.name, (unsigned)g_holder.prio,
                    (unsigned long)(g_holder_until > now ? g_holder_until - now : 0),
                    (unsigned long)(age(now, g_holder.seen)), g_holder.note);
        p += n;
    } else {
        n = sprintf(p, "holder=\n"); p += n;
    }
    n = sprintf(p, "queue=%d\n", g_nqueue); p += n;
    for (i = 0; i < g_nqueue && (ULONG)(p - out) + 160 < outsz; i++) {
        n = sprintf(p, "q%d=%s prio=%u waited=%lu note=%s\n", queue_pos(i),
                    g_queue[i].name, (unsigned)g_queue[i].prio,
                    (unsigned long)(g_queue[i].since ? age(now, g_queue[i].since) : 0),
                    g_queue[i].note);
        p += n;
    }
    if (who && who[0]) {
        n = sprintf(p, "you=%s\nyour_prio_cap=%u\n", who, (unsigned)prio_effective(who, 0));
        p += n;
    }
    return (ULONG)(p - out);
}

static int do_claim(int sock, const char *who, const UBYTE *body, ULONG len)
{
    char out[2048], note[48], t[12], msg[200];
    UBYTE asked, flags;
    ULONG ttl, now, n;
    UWORD prio;
    int i, state_granted = 0, pos = 0;
    const char *how = "";

    if (!who[0]) return send_err(sock, "CLAIM needs a client name: send AS first");
    if (len < 4) return send_err(sock, "CLAIM needs u8 prio, u8 flags, u16 ttl");
    asked = body[0];
    flags = body[1];
    ttl = ((ULONG)body[2] << 8) | body[3];
    if (ttl == 0) ttl = 600;
    clean_copy(note, sizeof note, body + 4, len - 4);
    prio = prio_effective(who, asked);

    lease_tick();
    now = now_secs();

    if (!g_holder.name[0]) {
        if ((i = queue_find(who)) >= 0) queue_remove(i);
        how = "granted";
    } else if (ci_eq(g_holder.name, who)) {
        how = "renewed";
    } else if ((flags & CLAIM_PREEMPT) && prio > g_holder.prio) {
        ULONG hit = 0;
        if (g_nqueue >= LEASE_QUEUE) queue_remove(g_nqueue - 1);
        /* The old holder keeps the time it had left and jumps its priority
         * class in the queue (since = 0). */
        g_queue[g_nqueue] = g_holder;
        g_queue[g_nqueue].ttl = g_holder_until > now ? g_holder_until - now : 60;
        if (g_queue[g_nqueue].ttl < 60) g_queue[g_nqueue].ttl = 60;
        g_queue[g_nqueue].since = 0;
        g_queue[g_nqueue].seen = now;
        g_nqueue++;
        if ((flags & CLAIM_BREAK) && g_job.busy && !g_job.done) hit = break_job();
        hhmmss(now, t);
        sprintf(msg, "preempted at %s by %s (prio %u > %u)%s%s%s; you are back in the "
                     "queue and get the machine again when it is free",
                t, who, (unsigned)prio, (unsigned)g_holder.prio,
                note[0] ? ": " : "", note,
                hit ? "; your running command was sent Ctrl-C" : "");
        notice_set(g_holder.name, msg);
        say("lease: %s preempted %s\n", who, g_holder.name);
        if ((i = queue_find(who)) >= 0) queue_remove(i);
        memset(&g_holder, 0, sizeof g_holder);
        how = "preempted";
    }

    if (*how) {
        if (!ci_eq(how, "renewed")) {
            strncpy(g_holder.name, who, LEASE_NAMELEN - 1);
            g_holder.since = now;
        }
        g_holder.prio = prio;
        g_holder.ttl = ttl;
        g_holder.seen = now;
        strcpy(g_holder.note, note);
        g_holder_until = now + ttl;
        state_granted = 1;
    } else {
        if ((i = queue_find(who)) < 0) {
            if (g_nqueue >= LEASE_QUEUE) return send_err(sock, "BUSY: the queue is full");
            i = g_nqueue++;
            memset(&g_queue[i], 0, sizeof g_queue[i]);
            strncpy(g_queue[i].name, who, LEASE_NAMELEN - 1);
            g_queue[i].since = now;
        }
        g_queue[i].prio = prio;
        g_queue[i].ttl = ttl;
        g_queue[i].seen = now;
        strcpy(g_queue[i].note, note);
        pos = queue_pos(i);
    }
    lease_board(now);

    if (state_granted)
        n = sprintf(out, "state=granted\nhow=%s\nprio=%u\nttl=%lu\n", how,
                    (unsigned)prio, (unsigned long)ttl);
    else
        n = sprintf(out, "state=queued\npos=%d\nprio=%u\n", pos, (unsigned)prio);
    if (notice_take(who, msg, sizeof msg) && !ci_eq(how, "granted"))
        n += sprintf(out + n, "notice=%s\n", msg);
    n += lease_status(out + n, sizeof out - n, who);
    return send_resp(sock, ST_OK, out, n);
}

static int do_release(int sock, const char *who)
{
    char out[2048];
    ULONG n;
    int i;
    const char *what;

    if (!who[0]) return send_err(sock, "RELEASE needs a client name: send AS first");
    lease_tick();
    if (g_holder.name[0] && ci_eq(g_holder.name, who)) {
        lease_promote(now_secs());
        what = "released";
    } else if ((i = queue_find(who)) >= 0) {
        queue_remove(i);
        what = "left the queue";
    } else {
        what = "nothing held";
    }
    lease_board(now_secs());
    n = sprintf(out, "result=%s\n", what);
    n += lease_status(out + n, sizeof out - n, who);
    return send_resp(sock, ST_OK, out, n);
}

static int do_leases(int sock, const char *who)
{
    char out[2048];
    ULONG n;
    lease_tick();
    n = lease_status(out, sizeof out, who);
    return send_resp(sock, ST_OK, out, n);
}

/* May `who` run a command right now? If not, the refusal has gone out. */
static int lease_gate(int sock, const char *who)
{
    char msg[512], notice[200];
    ULONG now;
    int i, n = 0;

    lease_tick();
    lease_seen(who);
    now = now_secs();

    if (g_paused) {
        send_err(sock, "BUSY: this Amiga is paused at the machine "
                       "(Exchange: amiagent Disabled, or ARexx PAUSE)");
        return 0;
    }
    if (!g_holder.name[0] || (who[0] && ci_eq(g_holder.name, who))) return 1;

    if (notice_take(who, notice, sizeof notice))
        n = sprintf(msg, "BUSY: %s. ", notice);
    else
        n = sprintf(msg, "BUSY: ");
    n += sprintf(msg + n, "%s holds this Amiga (prio %u, %lus left%s%s)",
                 g_holder.name, (unsigned)g_holder.prio,
                 (unsigned long)(g_holder_until > now ? g_holder_until - now : 0),
                 g_holder.note[0] ? ": " : "", g_holder.note);
    if (!who[0])
        sprintf(msg + n, ". This client sent no name (AS); set one to queue.");
    else if ((i = queue_find(who)) >= 0)
        sprintf(msg + n, ". You are #%d in the queue; claim again to keep your place.",
                queue_pos(i));
    else
        sprintf(msg + n, ". You are not queued: CLAIM to queue.");
    send_err(sock, msg);
    return 0;
}

static void lease_pause(int on)
{
    g_paused = on;
    say("lease: %s\n", on ? "paused" : "resumed");
    lease_board(now_secs());
}

/* ------------------------------------------------------------------ *
 * Commodity
 *
 * amiagent shows up in Exchange like any other commodity. Disable pauses it
 * (every command is refused with BUSY until Enable), Remove stops it. There is
 * no window, so Show/Hide are not offered. Being a commodity also gives a
 * Workbench start the standard CX_PRIORITY tool type. A second instance (a
 * spare on another port) finds the name taken and simply runs without one.
 * ------------------------------------------------------------------ */

struct Library *CxBase = NULL;
static struct MsgPort *g_cxport = NULL;
static CxObj *g_broker = NULL;

static int cx_open(int pri)
{
    struct NewBroker nb;

    CxBase = OpenLibrary((STRPTR)"commodities.library", 37);
    if (!CxBase) return 0;
    g_cxport = CreateMsgPort();
    if (!g_cxport) { CloseLibrary(CxBase); CxBase = NULL; return 0; }

    memset(&nb, 0, sizeof nb);
    nb.nb_Version = NB_VERSION;
    nb.nb_Name    = (STRPTR)"amiagent";
    nb.nb_Title   = (STRPTR)"amiagent " AMIAGENT_VERSION;
    nb.nb_Descr   = (STRPTR)"Remote control; Disable = pause";
    nb.nb_Unique  = NBU_UNIQUE | NBU_NOTIFY;
    nb.nb_Flags   = 0;
    nb.nb_Pri     = (BYTE)pri;
    nb.nb_Port    = g_cxport;

    g_broker = CxBroker(&nb, NULL);
    if (!g_broker) {
        DeleteMsgPort(g_cxport); g_cxport = NULL;
        CloseLibrary(CxBase); CxBase = NULL;
        return 0;
    }
    ActivateCxObj(g_broker, 1);
    return 1;
}

/* Keep Exchange's Active/Inactive in step with a pause made elsewhere. */
static void cx_sync(void)
{
    if (g_broker) ActivateCxObj(g_broker, g_paused ? 0 : 1);
}

static void cx_drain(void)
{
    CxMsg *m;
    if (!g_cxport) return;
    while ((m = (CxMsg *)GetMsg(g_cxport))) {
        ULONG type = CxMsgType(m), id = CxMsgID(m);
        ReplyMsg((struct Message *)m);
        if (type != CXM_COMMAND) continue;
        switch (id) {
        case CXCMD_DISABLE: lease_pause(1); cx_sync(); break;
        case CXCMD_ENABLE:  lease_pause(0); cx_sync(); break;
        case CXCMD_KILL:    g_stop = 1; break;
        default: break;     /* UNIQUE: someone started a second copy - ignore */
        }
    }
}

static void cx_close(void)
{
    struct Message *m;
    if (g_broker) { DeleteCxObjAll(g_broker); g_broker = NULL; }
    if (g_cxport) {
        while ((m = GetMsg(g_cxport))) ReplyMsg(m);
        DeleteMsgPort(g_cxport); g_cxport = NULL;
    }
    if (CxBase) { CloseLibrary(CxBase); CxBase = NULL; }
}

static LONG rexxhost_do(const char *line, char *res, size_t ressz)
{
    char buf[512], *verb, *arg;
    int i = 0;

    res[0] = '\0';
    strncpy(buf, line, sizeof buf - 1);
    buf[sizeof buf - 1] = '\0';

    while (buf[i] == ' ') i++;
    verb = buf + i;
    while (buf[i] && buf[i] != ' ') i++;
    if (buf[i]) buf[i++] = '\0';
    while (buf[i] == ' ') i++;
    arg = buf + i;

    /* Strip one level of surrounding quotes: ARexx hands the command through
     * verbatim, so 'ACTIVATEWINDOW "CHAT --*"' arrives quotes and all. */
    if ((arg[0] == '"' || arg[0] == '\'') && strlen(arg) >= 2 &&
        arg[strlen(arg) - 1] == arg[0]) {
        arg[strlen(arg) - 1] = '\0';
        arg++;
    }

    if (ci_eq(verb, "ACTIVATEWINDOW")) {
        if (!arg[0]) return 10;
        return win_activate(arg, res, ressz) ? 0 : 5;
    }
    if (ci_eq(verb, "ENTERTEXT") || ci_eq(verb, "TYPE")) {
        if (!input_open()) return 10;
        enter_text(arg);
        return 0;
    }
    if (ci_eq(verb, "KEY")) {
        if (!arg[0] || !input_open()) return 10;
        return key_token(arg) ? 0 : 10;
    }
    if (ci_eq(verb, "TASKPRI")) {
        /* TASKPRI <name> <pri> - the name may be quoted, pri is the last
         * word. rc=0 + RESULT "name pri old -> new", rc=5 no such task. */
        char *sp = strrchr(arg, ' ');
        const char *num;
        LONG pri;
        if (!sp) return 10;
        num = sp + 1;
        if (*num == '+' || *num == '-') num++;
        if (*num < '0' || *num > '9') return 10;
        pri = atol(sp + 1);
        if (pri < -128) pri = -128;
        if (pri > 127) pri = 127;
        *sp = '\0';
        while (sp > arg && sp[-1] == ' ') *--sp = '\0';
        if ((arg[0] == '"' || arg[0] == '\'') && strlen(arg) >= 2 &&
            arg[strlen(arg) - 1] == arg[0]) {
            arg[strlen(arg) - 1] = '\0';
            arg++;
        }
        if (!arg[0]) return 10;
        return task_setpri(arg, pri, res, ressz) ? 0 : 5;
    }
    if (ci_eq(verb, "TASKLIST")) {
        task_list(arg, res, ressz);
        return 0;
    }
    if (ci_eq(verb, "QUIT")) {
        /* The only way to stop an agent started from an icon: a Workbench
         * process has no CLI number, so Status/Break cannot reach it and
         * there is no console to press Ctrl-C in. */
        g_stop = 1;
        strncpy(res, "amiagent stopping", ressz - 1);
        res[ressz - 1] = '\0';
        return 0;
    }
    if (ci_eq(verb, "PAUSE") || ci_eq(verb, "RESUME")) {
        lease_pause(ci_eq(verb, "PAUSE"));
        cx_sync();
        strncpy(res, g_paused ? "paused" : "running", ressz - 1);
        res[ressz - 1] = '\0';
        return 0;
    }
    if (ci_eq(verb, "LEASES")) {
        char tmp[2048];
        ULONG n;
        lease_tick();
        n = lease_status(tmp, sizeof tmp, NULL);
        if (n >= ressz) n = ressz - 1;
        memcpy(res, tmp, n);
        res[n] = '\0';
        return 0;
    }
    if (ci_eq(verb, "KICK")) {
        /* Take the lease away from its holder, by hand at the machine. */
        char msg[80];
        if (!g_holder.name[0]) return 5;
        sprintf(msg, "your lease was ended at the Amiga (KICK)");
        notice_set(g_holder.name, msg);
        strncpy(res, g_holder.name, ressz - 1);
        res[ressz - 1] = '\0';
        lease_promote(now_secs());
        lease_board(now_secs());
        return 0;
    }
    if (ci_eq(verb, "VERSION")) {
        strncpy(res, "amiagent " AMIAGENT_VERSION, ressz - 1);
        res[ressz - 1] = '\0';
        return 0;
    }
    if (ci_eq(verb, "HELP")) {
        strncpy(res, "ACTIVATEWINDOW pat | ENTERTEXT text (<enter>,<ctrl c>,...) | "
                     "KEY name | TASKPRI name pri | TASKLIST [pat] | PAUSE | RESUME | "
                     "LEASES | KICK | QUIT | VERSION | HELP",
                ressz - 1);
        res[ressz - 1] = '\0';
        return 0;
    }
    return 10;
}

static void rexxhost_drain(void)
{
    struct RexxMsg *rm;

    if (!g_rexxhost) return;
    while ((rm = (struct RexxMsg *)GetMsg(g_rexxhost))) {
        char res[1024];  /* TASKLIST and LEASES need room; the rest stays small */
        const char *cmd = (const char *)rm->rm_Args[0];
        LONG rc = cmd ? rexxhost_do(cmd, res, sizeof res) : 10;

        rm->rm_Result1 = rc;
        rm->rm_Result2 = 0;
        if (rc == 0 && (rm->rm_Action & RXFF_RESULT) && res[0])
            rm->rm_Result2 = (LONG)CreateArgstring((STRPTR)res, (LONG)strlen(res));
        ReplyMsg((struct Message *)rm);
        say("arexx-port: \"%s\" rc=%ld\n", cmd ? cmd : "(null)", (long)rc);
    }
}

/* rexxsyslib stays open for the port's lifetime (CreateArgstring on replies);
 * do_arexx's own open/close nests harmlessly on the same base. */
static int rexxhost_open(void)
{
    struct MsgPort *p;

    RexxSysBase = (struct RxsLib *)OpenLibrary("rexxsyslib.library", 0);
    if (!RexxSysBase) return 0;

    Forbid();
    if (FindPort((STRPTR)"AMIAGENT")) {   /* another agent instance owns it */
        Permit();
        CloseLibrary((struct Library *)RexxSysBase);
        RexxSysBase = NULL;
        return 0;
    }
    p = CreateMsgPort();
    if (p) {
        p->mp_Node.ln_Name = (char *)"AMIAGENT";
        p->mp_Node.ln_Pri = 0;
        AddPort(p);
    }
    Permit();

    if (!p) {
        CloseLibrary((struct Library *)RexxSysBase);
        RexxSysBase = NULL;
        return 0;
    }
    g_rexxhost = p;
    return 1;
}

static void rexxhost_close(void)
{
    struct RexxMsg *rm;

    if (!g_rexxhost) return;
    RemPort(g_rexxhost);
    while ((rm = (struct RexxMsg *)GetMsg(g_rexxhost))) {
        rm->rm_Result1 = 20;   /* the host is going away */
        rm->rm_Result2 = 0;
        ReplyMsg((struct Message *)rm);
    }
    DeleteMsgPort(g_rexxhost);
    g_rexxhost = NULL;
    if (RexxSysBase) {
        CloseLibrary((struct Library *)RexxSysBase);
        RexxSysBase = NULL;
    }
}

/* ------------------------------------------------------------------ *
 * Status board, request half
 * ------------------------------------------------------------------ */

static const char *cmd_name(UBYTE code)
{
    switch (code) {
    case CMD_PING:    return "PING";
    case CMD_EXEC:    return "EXEC";
    case CMD_GET:     return "GET";
    case CMD_PUT:     return "PUT";
    case CMD_LIST:    return "LIST";
    case CMD_INFO:    return "INFO";
    case CMD_SHOT:    return "SHOT";
    case CMD_INPUT:   return "INPUT";
    case CMD_BREAK:   return "BREAK";
    case CMD_SCREENS: return "SCREENS";
    case CMD_POINTER: return "POINTER";
    case CMD_HASH:    return "HASH";
    case CMD_UITREE:  return "UITREE";
    case CMD_UIACT:   return "UIACT";
    case CMD_MENUS:   return "MENUS";
    case CMD_AREXX:   return "AREXX";
    case CMD_REXXPORTS: return "REXXPORTS";
    case CMD_GETRANGE:  return "GETRANGE";
    case CMD_DEVICES:   return "DEVICES";
    case CMD_RAWREAD:   return "RAWREAD";
    case CMD_ABANDON:   return "ABANDON";
    case CMD_REBOOT:    return "REBOOT";
    case CMD_PUTRANGE:  return "PUTRANGE";
    case CMD_CLAIM:     return "CLAIM";
    case CMD_RELEASE:   return "RELEASE";
    case CMD_LEASES:    return "LEASES";
    default:          return "?";
    }
}

/* Mark a request as in progress: "EXEC: dir sys:" while it runs, and the same
 * text stays up afterwards as "the last thing that happened". Payload text is
 * clipped and de-fanged - it came off the wire, and a control character would
 * otherwise end up rendered into somebody's window. */
static void board_begin(UBYTE code, const UBYTE *body, ULONG got,
                        const char *client)
{
    const UBYTE *txt = NULL;
    ULONG n = 0, i;
    char snip[64];

    switch (code) {
    case CMD_EXEC:                       /* skip the u16 deadline prefix */
        if (got > 2) { txt = body + 2; n = got - 2; }
        break;
    case CMD_GET:
    case CMD_LIST:
    case CMD_AREXX:
        txt = body; n = got;
        break;
    case CMD_PUT:                        /* u16 pathlen + path + data */
        if (got >= 2) {
            ULONG pl = ((ULONG)body[0] << 8) | body[1];
            if (pl + 2 <= got) { txt = body + 2; n = pl; }
        }
        break;
    case CMD_PUTRANGE:                   /* u32 offset + u16 pathlen + path + data */
        if (got >= 6) {
            ULONG pl = ((ULONG)body[4] << 8) | body[5];
            if (pl + 6 <= got) { txt = body + 6; n = pl; }
        }
        break;
    }
    if (n > sizeof snip - 1) n = sizeof snip - 1;
    for (i = 0; i < n; i++) {
        UBYTE c = txt[i];
        snip[i] = (c < 32 || c > 126) ? '.' : (char)c;
    }
    snip[n] = '\0';

    ObtainSemaphore(&g_board.sem);
    g_board.state = AGS_BUSY;
    if (n) sprintf(g_board.activity, "%s: %s", cmd_name(code), snip);
    else   strcpy(g_board.activity, cmd_name(code));
    if (client) {
        strncpy(g_board.client, client, sizeof g_board.client - 1);
        g_board.client[sizeof g_board.client - 1] = '\0';
    }
    ReleaseSemaphore(&g_board.sem);
}

static void board_done(void)
{
    ObtainSemaphore(&g_board.sem);
    g_board.requests++;
    if (g_job.busy && !g_job.done) {
        g_board.state = AGS_CMDRUN;
        sprintf(g_board.activity, "running: %.80s", g_job.cmd);
    } else {
        g_board.state = AGS_IDLE;
    }
    ReleaseSemaphore(&g_board.sem);
}

/* Called from the accept loop's timeout tick: an EXEC that outlived its
 * deadline finishes long after any request was around to notice, and without
 * this the board would say "running" until the next client happened by. */
static void board_poll_job(void)
{
    if (g_board.state != AGS_CMDRUN) return;
    if (g_job.busy && !g_job.done) return;
    ObtainSemaphore(&g_board.sem);
    g_board.state = AGS_IDLE;
    sprintf(g_board.activity, "finished: %.80s", g_job.cmd);
    ReleaseSemaphore(&g_board.sem);
}

/* ------------------------------------------------------------------ *
 * Connection loop
 * ------------------------------------------------------------------ */

/* Read one frame header plus up to `prefetch` bytes of its body. PUT needs the
 * prefetch so it can see the path before deciding where to stream the rest. */
static int read_frame(int sock, UBYTE *code, ULONG *len, UBYTE *body, ULONG prefetch, ULONG *got)
{
    UBYTE h[AMI_HDRLEN];

    if (!recv_all(sock, h, AMI_HDRLEN)) return 0;
    if (h[0] != AMI_MAGIC0 || h[1] != AMI_MAGIC1 ||
        h[2] != AMI_MAGIC2 || h[3] != AMI_MAGIC3) return 0;

    *code = h[4];
    *len = get_be32(h + 8);
    if (*len > AMI_MAXFRAME) return 0;

    *got = *len < prefetch ? *len : prefetch;
    if (*got && !recv_all(sock, body, *got)) return 0;
    return 1;
}

static void serve(int sock, const char *client)
{
    UBYTE *body = NULL;
    UBYTE code;
    ULONG len, got;
    int authed = !g_have_token;
    char who[LEASE_NAMELEN];

    who[0] = '\0';
    body = (UBYTE *)AllocVec(IOBUF, MEMF_ANY);
    if (!body) { send_err(sock, "out of memory"); return; }

    for (;;) {
        if (!read_frame(sock, &code, &len, body, IOBUF, &got)) break;

        if (code == CMD_AUTH) {
            /* An agent with no token accepts the frame and moves on, rather
             * than refusing it. A client configured with a token should not
             * fail against an open agent — that reads as "wrong password"
             * when the truth is "no password is set". */
            if (!g_have_token ||
                (got == (ULONG)strlen(g_token) && memcmp(body, g_token, got) == 0)) {
                authed = 1;
                send_resp(sock, ST_OK, NULL, 0);
                continue;
            }
            say("auth: rejected\n");
            send_err(sock, "bad token");
            break;
        }

        if (!authed) {
            send_resp(sock, ST_AUTH, NULL, 0);
            break;
        }

        /* Every command except PUT and PUTRANGE fits its payload in the
         * prefetch. */
        if (code != CMD_PUT && code != CMD_PUTRANGE && len > got) {
            send_err(sock, "payload larger than the 8 KiB command limit");
            break;
        }

        /* The client's name for leases: a preamble like AUTH, so every
         * command can be checked against the holder without changing the
         * shape of any existing request. */
        if (code == CMD_AS) {
            if (got != len || got == 0) { send_err(sock, "AS needs a name"); break; }
            clean_copy(who, sizeof who, body, got);
            send_resp(sock, ST_OK, NULL, 0);
            continue;
        }

        /* Lease and pause bookkeeping. PING, INFO and the lease commands are
         * always answered, so a waiting client can see what it waits for. */
        if (code == CMD_CLAIM)   { lease_seen(who); do_claim(sock, who, body, got); break; }
        if (code == CMD_RELEASE) { do_release(sock, who); break; }
        if (code == CMD_LEASES)  { lease_seen(who); do_leases(sock, who); break; }
        if (code != CMD_PING && code != CMD_INFO && code != CMD_HELLO &&
            !lease_gate(sock, who))
            break;

        /* An informational client label for the status board. Handled before
         * board_begin so it does not overwrite the activity line with itself -
         * it is metadata about the connection, not a request to display. */
        if (code == CMD_HELLO) {
            ULONG n = got < sizeof g_board.driver - 1 ? got : sizeof g_board.driver - 1;
            ULONG i;
            ObtainSemaphore(&g_board.sem);
            for (i = 0; i < n; i++) {
                UBYTE c = body[i];
                g_board.driver[i] = (c < 32 || c > 126) ? '.' : (char)c;
            }
            g_board.driver[n] = '\0';
            ReleaseSemaphore(&g_board.sem);
            send_resp(sock, ST_OK, NULL, 0);
            break;
        }

        board_begin(code, body, got, client);

        switch (code) {
        case CMD_PING: do_ping(sock); break;
        case CMD_EXEC: do_exec(sock, body, len); break;
        case CMD_GET:  do_get(sock, body, len); break;
        case CMD_PUT:  do_put(sock, body, got, len); break;
        case CMD_PUTRANGE: do_putrange(sock, body, got, len); break;
        case CMD_LIST: do_list(sock, body, len); break;
        case CMD_INFO: do_info(sock); break;
        case CMD_SHOT: do_shot(sock, body, len); break;
        case CMD_HASH: do_hash(sock, body, len); break;
        case CMD_SCREENS: do_screens(sock); break;
        case CMD_POINTER: do_pointer(sock); break;
        case CMD_UITREE: do_uitree(sock); break;
        case CMD_UIACT: do_uiact(sock, body, len); break;
        case CMD_MENUS: do_menus(sock, body, len); break;
        case CMD_AREXX: do_arexx(sock, body, len); break;
        case CMD_REXXPORTS: do_rexxports(sock); break;
        case CMD_GETRANGE: do_getrange(sock, body, len); break;
        case CMD_DEVICES: do_devices(sock); break;
        case CMD_RAWREAD: do_rawread(sock, body, len); break;
        case CMD_INPUT: do_input(sock, body, len); break;
        case CMD_BREAK: do_break(sock); break;
        case CMD_ABANDON: do_abandon(sock); break;
        case CMD_REBOOT: do_reboot(sock); break;
        default:       send_err(sock, "unknown command"); break;
        }

        board_done();

        /* One command per connection, so the client always knows exactly what
         * state the socket is in. AUTH is the one exception, handled above. */
        break;
    }

    FreeVec(body);
}

#ifdef AMIAGENT_SSL
/* ------------------------------------------------------------------ *
 * TLS (AmiSSL). Opt-in second listener; the wire protocol above is spoken
 * unchanged inside the TLS tunnel because send_all/recv_all switch on g_ssl.
 * ------------------------------------------------------------------ */

/* Bring up AmiSSL and a server context holding the cert+key in `pem`. Returns 1
 * when TLS is ready; on any failure it leaves everything closed and the agent
 * simply runs plain-only (exactly the "only if AmiSSL is working" contract). */
static int file_exists(const char *path)
{
    BPTR l = Lock((STRPTR)path, ACCESS_READ);
    if (l) { UnLock(l); return 1; }
    return 0;
}

/* Classic Amigas have no /dev/random. Gather what entropy there is - the clock
 * (1/50 s ticks, re-read across a little work), task and allocation addresses,
 * free memory - and stir it into OpenSSL's RNG. Not military-grade, but enough
 * to make a per-machine self-signed key unpredictable to a LAN peer; the
 * trust-on-first-use pin the client keeps is what actually binds identity. */
static void seed_rng(void)
{
    struct { struct DateStamp ds; APTR task; ULONG chip, fast; APTR a[8]; } e;
    int i;
    e.task = FindTask(NULL);
    e.chip = AvailMem(MEMF_CHIP);
    e.fast = AvailMem(MEMF_FAST);
    for (i = 0; i < 8; i++) {
        DateStamp(&e.ds);
        e.a[i] = AllocMem(64, MEMF_ANY);
        RAND_seed(&e, sizeof e);
    }
    for (i = 0; i < 8; i++) if (e.a[i]) FreeMem(e.a[i], 64);
}

/* Generate a self-signed EC (P-256) cert+key into `pem` if it isn't there yet,
 * so every agent gets its own identity on first run - no cert to ship or copy.
 * Returns 1 if a usable cert exists afterwards. */
static int ssl_ensure_cert(const char *pem)
{
    EVP_PKEY_CTX *pctx = NULL;
    EVP_PKEY *pkey = NULL;
    X509 *x = NULL;
    X509_NAME *name;
    BIO *out = NULL;
    struct DateStamp ds;
    int ok = 0;

    if (file_exists(pem)) return 1;

    seed_rng();

    if (!(pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL))) goto done;
    if (EVP_PKEY_keygen_init(pctx) <= 0) goto done;
    if (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) <= 0) goto done;
    if (EVP_PKEY_keygen(pctx, &pkey) <= 0) goto done;

    if (!(x = X509_new())) goto done;
    X509_set_version(x, 2);
    DateStamp(&ds);
    ASN1_INTEGER_set(X509_get_serialNumber(x), (long)(ds.ds_Days * 86400 + ds.ds_Tick + 1));
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), (long)3650 * 24 * 3600);
    X509_set_pubkey(x, pkey);
    name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"amiagent", -1, -1, 0);
    X509_set_issuer_name(x, name);           /* self-signed: issuer == subject */
    if (!X509_sign(x, pkey, EVP_sha256())) goto done;

    if (!(out = BIO_new_file(pem, "w"))) goto done;
    if (!PEM_write_bio_PrivateKey(out, pkey, NULL, NULL, 0, NULL, NULL)) goto done;
    if (!PEM_write_bio_X509(out, x)) goto done;
    ok = 1;

done:
    if (out) BIO_free(out);
    if (x) X509_free(x);
    if (pkey) EVP_PKEY_free(pkey);
    if (pctx) EVP_PKEY_CTX_free(pctx);
    return ok;
}

static int ssl_init(const char *pem)
{
    /* AmiSSL's init touches the `AmiSSL:` assign. If it is missing, main()
     * has already set pr_WindowPtr to -1, so that access fails at once rather
     * than putting up "insert volume AmiSSL", and we fall back to plain. */

    if (!(AmiSSLMasterBase = OpenLibrary("amisslmaster.library", AMISSLMASTER_MIN_VERSION)))
        return 0;
    /* OpenAmiSSLTags is the current one-call init: it opens the core AND the
     * extended library (X509/EVP/PEM live there), wires our socket base, and
     * returns 0 on success. UsesOpenSSLStructs = TRUE because we touch X509/EVP
     * structs directly to self-sign a cert. */
    if (OpenAmiSSLTags(AMISSL_CURRENT_VERSION,
                       AmiSSL_UsesOpenSSLStructs, TRUE,
                       AmiSSL_GetAmiSSLBase,    (ULONG)&AmiSSLBase,
                       AmiSSL_GetAmiSSLExtBase, (ULONG)&AmiSSLExtBase,
                       AmiSSL_SocketBase,       (ULONG)SocketBase,
                       AmiSSL_ErrNoPtr,         (ULONG)&g_ssl_errno,
                       TAG_DONE) != 0 || !AmiSSLBase)
        return 0;
    if (!(g_ssl_ctx = SSL_CTX_new(TLS_server_method())))
        return 0;
    if (!ssl_ensure_cert(pem))            /* self-sign one on first run */
        return 0;
    if (SSL_CTX_use_certificate_file(g_ssl_ctx, pem, SSL_FILETYPE_PEM) <= 0)
        return 0;
    if (SSL_CTX_use_PrivateKey_file(g_ssl_ctx, pem, SSL_FILETYPE_PEM) <= 0)
        return 0;
    return 1;
}

static void ssl_cleanup(void)
{
    if (g_ssl_ctx) { SSL_CTX_free(g_ssl_ctx); g_ssl_ctx = NULL; }
    /* With OpenAmiSSLTags, CloseAmiSSL() alone tears it down (no CleanupAmiSSL). */
    if (AmiSSLBase) { CloseAmiSSL(); AmiSSLBase = NULL; AmiSSLExtBase = NULL; }
    if (AmiSSLMasterBase) { CloseLibrary(AmiSSLMasterBase); AmiSSLMasterBase = NULL; }
}

/* Serve one accepted TLS connection: wrap the socket, complete the handshake,
 * then run the normal request path with g_ssl set so every byte is encrypted. */
static void serve_tls(int sock, const char *client)
{
    SSL *ssl = SSL_new(g_ssl_ctx);
    if (!ssl) return;
    SSL_set_fd(ssl, sock);
    if (SSL_accept(ssl) <= 0) { SSL_free(ssl); return; }
    g_ssl = ssl;
    serve(sock, client);
    g_ssl = NULL;
    SSL_shutdown(ssl);
    SSL_free(ssl);
}
#endif /* AMIAGENT_SSL */

/* ------------------------------------------------------------------ *
 * Entry point
 * ------------------------------------------------------------------ */

static const char *TEMPLATE = "PORT/N,TLSPORT/N,TOKEN/K,QUIET/S,VERBOSE/S,"
                              "STARTDELAY/N/K,WAITNET/N/K,CX_PRIORITY/N/K";

struct args {
    LONG *port;
    LONG *tlsport;
    STRPTR token;
    LONG quiet;      /* accepted and ignored: quiet is now the default */
    LONG verbose;
    LONG *startdelay;
    LONG *waitnet;
    LONG *cxpri;
};

/* Start-up timing, from the same Shell arguments or tool types as the rest.
 * STARTDELAY sleeps before anything else - for a WBStartup or User-Startup
 * start that should let the machine settle after a reset. WAITNET keeps
 * retrying bsdsocket.library for that many seconds instead of giving up at
 * once, for stacks that come up after the agent is launched. */
static int g_startdelay = 0, g_waitnet = 0, g_cxpri = 0;

/* A tool type without a value ("VERBOSE") is on; one that says NO, OFF, FALSE
 * or 0 is off. MatchToolValue does the case-insensitive, |-separated compare
 * the Workbench convention expects. */
static int tt_flag(STRPTR v)
{
    if (!v || !v[0]) return 1;
    return !MatchToolValue(v, (STRPTR)"NO|OFF|FALSE|0");
}

/* Read the settings out of the icon that was double-clicked.
 *
 * This is the only channel a Workbench user has: there is no command line to
 * put TOKEN= on, so without this the agent started from an icon is the
 * unprotected agent, which is precisely the one nobody should be running.
 * Requested by djbase, who starts it from an icon on a machine with no Shell
 * open. Tool types and Shell arguments never meet — one start is one or the
 * other. */
static void wb_tooltypes(struct WBStartup *wbs, int *port, int *tlsport)
{
    struct DiskObject *dob;
    struct WBArg *wa = wbs->sm_ArgList;
    BPTR old;
    CONST_STRPTR *tt;
    STRPTR v;

    if (!IconBase || !wa || wbs->sm_NumArgs < 1) return;

    /* wa[0] is the tool itself — its own icon, whatever the binary was
     * renamed to, in whatever drawer it sits. */
    old = CurrentDir(wa[0].wa_Lock);
    dob = GetDiskObject((STRPTR)wa[0].wa_Name);
    CurrentDir(old);
    if (!dob) return;

    tt = (CONST_STRPTR *)dob->do_ToolTypes;
    if (tt) {
        if ((v = FindToolType(tt, (STRPTR)"TOKEN")) != NULL && v[0]) {
            strncpy(g_token, (const char *)v, sizeof g_token - 1);
            g_token[sizeof g_token - 1] = '\0';
            g_have_token = 1;
        }
        if ((v = FindToolType(tt, (STRPTR)"PORT")) != NULL && v[0]) {
            int n = atoi((const char *)v);
            if (n > 0 && n < 65536) *port = n;
        }
        if (tlsport && (v = FindToolType(tt, (STRPTR)"TLSPORT")) != NULL && v[0]) {
            int n = atoi((const char *)v);
            if (n > 0 && n < 65536) *tlsport = n;
        }
        /* QUIET is the default, so it only has to undo a VERBOSE above it. */
        if ((v = FindToolType(tt, (STRPTR)"STARTDELAY")) != NULL && v[0]) g_startdelay = atoi((const char *)v);
        if ((v = FindToolType(tt, (STRPTR)"WAITNET")) != NULL && v[0]) g_waitnet = atoi((const char *)v);
        if ((v = FindToolType(tt, (STRPTR)"CX_PRIORITY")) != NULL && v[0]) g_cxpri = atoi((const char *)v);
        if ((v = FindToolType(tt, (STRPTR)"VERBOSE")) != NULL && tt_flag(v)) g_quiet = 0;
        if ((v = FindToolType(tt, (STRPTR)"QUIET")) != NULL && tt_flag(v)) g_quiet = 1;
    }
    FreeDiskObject(dob);
}

/* Sleep in one-second steps so Ctrl-C still stops a delayed start.
 * Returns 0 if it was interrupted. */
static int sleep_breakable(int secs)
{
    while (secs-- > 0) {
        if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) return 0;
        Delay(TICKS_PER_SECOND);
    }
    return 1;
}

int main(void)
{
    struct RDArgs *rda;
    struct args a;
    int listener = -1, port = 7846;
    struct sockaddr_in sa;
    int one = 1;
    int rc = RETURN_OK;
    int tlsport = 0;
#ifdef AMIAGENT_SSL
    int tls_listener = -1;
#else
    (void)tlsport;
#endif
    struct Process *self = (struct Process *)FindTask(NULL);
    APTR oldwinptr = self->pr_WindowPtr;

    /* A daemon must never pop a DOS requester: every LIST, GET, PUT and SHOT
     * hands a client-supplied path to Lock()/Open() on this process, and one
     * naming a volume that is not mounted would put up "insert volume" and
     * park the accept loop — and with it the ARexx QUIT — until somebody
     * clicks Cancel at the machine. -1 makes that access fail at once. It
     * has to be here rather than in ssl_init(), which a plain build never
     * runs. The command process inherits it, so a shell command that names a
     * missing volume fails instead of waiting too. Restored on the way out:
     * started from a Shell, this is that Shell's own process. */
    self->pr_WindowPtr = (APTR)-1;

    g_wbs = _WBenchMsg;
    if (g_wbs) {
        wb_tooltypes(g_wbs, &port, &tlsport);
        /* Only now is it known whether anything wants a window. No WAIT and
         * no CLOSE, both deliberately: the window closing with the agent is
         * what says the agent is gone, a dead one left behind claims the
         * opposite, and a close gadget on a console nothing ever reads from
         * only flags EOF — it looks broken rather than doing anything.
         * Nothing is lost by dropping them: the failures worth reading are
         * requesters. */
        if (!g_quiet)
            g_wbcon = Open((STRPTR)"CON:0/40/640/180/amiagent", MODE_NEWFILE);
        if (!g_have_token) {
            /* From a Shell the same situation prints a warning and carries on,
             * because someone typed the command and is reading the reply. From
             * an icon nobody reads anything, so the one case that matters —
             * an unconfigured agent left wide open on the network — has to
             * stop and say so. */
            struct EasyStruct es;
            es.es_StructSize   = sizeof es;
            es.es_Flags        = 0;
            es.es_Title        = (UBYTE *)"amiagent";
            es.es_TextFormat   = (UBYTE *)
                "No TOKEN tool type is set in this icon.\n\n"
                "amiagent runs whatever commands it is sent. Without a token,\n"
                "anything on this network can run any command on this Amiga.\n\n"
                "Add a TOKEN=<secret> tool type to the icon (Workbench:\n"
                "Icons/Information) and start it again.";
            es.es_GadgetFormat = (UBYTE *)"Start anyway|Quit";
            if (!EasyRequestArgs(NULL, &es, NULL, NULL)) { rc = RETURN_WARN; goto out; }
        }
    } else {
        memset(&a, 0, sizeof a);
        rda = ReadArgs((STRPTR)TEMPLATE, (LONG *)&a, NULL);
        if (!rda) {
            PrintFault(IoErr(), (STRPTR)"amiagent");
            self->pr_WindowPtr = oldwinptr;
            return RETURN_FAIL;
        }
        if (a.port) port = (int)*a.port;
        if (a.tlsport) tlsport = (int)*a.tlsport;
        if (a.verbose) g_quiet = 0;
        if (a.startdelay) g_startdelay = (int)*a.startdelay;
        if (a.waitnet) g_waitnet = (int)*a.waitnet;
        if (a.cxpri) g_cxpri = (int)*a.cxpri;
        if (a.token) {
            strncpy(g_token, (const char *)a.token, sizeof g_token - 1);
            g_token[sizeof g_token - 1] = '\0';
            g_have_token = 1;
        }
        FreeArgs(rda);
    }
#ifdef AMIAGENT_SSL
    if (tlsport <= 0) tlsport = port + 1;   /* default: plain port + 1 */
#endif

    if (g_startdelay > 0) {
        note("amiagent %s: waiting %d s before starting (STARTDELAY)\n",
             AMIAGENT_VERSION, g_startdelay);
        if (!sleep_breakable(g_startdelay)) { rc = RETURN_WARN; goto out; }
    }

    SocketBase = OpenLibrary((STRPTR)"bsdsocket.library", 4);
    if (!SocketBase && g_waitnet > 0) {
        int waited = 0;
        note("amiagent %s: no TCP/IP stack yet, waiting up to %d s (WAITNET)\n",
             AMIAGENT_VERSION, g_waitnet);
        while (!SocketBase && waited < g_waitnet) {
            if (!sleep_breakable(1)) { rc = RETURN_WARN; goto out; }
            waited++;
            SocketBase = OpenLibrary((STRPTR)"bsdsocket.library", 4);
        }
    }
    if (!SocketBase) {
        fail(g_waitnet > 0
             ? "amiagent: no bsdsocket.library after waiting - is the TCP/IP stack starting?"
             : "amiagent: no bsdsocket.library - start your TCP/IP stack first, or give WAITNET=<seconds>.");
        rc = RETURN_FAIL; goto out;
    }

    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) { fail("amiagent: socket() failed"); rc = RETURN_FAIL; goto out; }

    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof one);

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = INADDR_ANY;

    if (bind(listener, (struct sockaddr *)&sa, sizeof sa) < 0) {
        fail("amiagent: cannot bind port %d (already in use?)", port);
        rc = RETURN_FAIL; goto out;
    }
    if (listen(listener, 2) < 0) {
        fail("amiagent: listen() failed");
        rc = RETURN_FAIL; goto out;
    }

    if (!g_have_token)
        note("amiagent %s: listening on port %d - NO TOKEN SET, anyone on this\n"
             "  network can run commands here. Restart with %s.\n",
             AMIAGENT_VERSION, port,
             g_wbs ? "a TOKEN=<secret> tool type in the icon" : "TOKEN=<secret>");
    else
        note("amiagent %s: listening on port %d (token required)\n",
             AMIAGENT_VERSION, port);
    /* The banner always prints: it is one line, written before any client can
     * connect, and without it a quiet-by-default daemon looks like it failed
     * to start. Per-request chatter is what VERBOSE controls. */

    board_open((UWORD)port);

    if (cx_open(g_cxpri))
        note("amiagent %s: commodity in Exchange (Disable pauses it)\n", AMIAGENT_VERSION);
    lease_board(now_secs());

    if (rexxhost_open())
        note("amiagent %s: local ARexx port \"AMIAGENT\" ready\n", AMIAGENT_VERSION);
    else
        note("amiagent: no local ARexx port (rexxsyslib.library missing or "
             "another agent owns AMIAGENT)\n");

    /* Only now is it known what will actually stop this instance, and telling
     * someone to use an ARexx port that failed to open is worse than saying
     * nothing. A Workbench start with neither a console nor the port has no
     * stop at all - which only happens when a second agent already owns
     * AMIAGENT, and that one is the one to talk to. */
    if (!g_wbs || g_wbcon)
        note("Press Ctrl-C%s to stop%s.%s\n",
             g_wbcon ? " in this window" : "",
             g_rexxhost ? ", or 'address AMIAGENT QUIT' from ARexx" : "",
             g_quiet ? "  (VERBOSE for per-command output)" : "");
    else if (g_rexxhost)
        note("Stop it with 'address AMIAGENT QUIT' from ARexx.\n");

#ifdef AMIAGENT_SSL
    /* Bring up TLS only if AmiSSL is working AND a cert is present next to the
     * binary — otherwise stay plain-only, which is exactly the intended
     * behaviour on machines without AmiSSL. */
    if (ssl_init("PROGDIR:amiagent.pem")) {
        struct sockaddr_in ta;
        tls_listener = socket(AF_INET, SOCK_STREAM, 0);
        if (tls_listener >= 0) {
            setsockopt(tls_listener, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof one);
            memset(&ta, 0, sizeof ta);
            ta.sin_family = AF_INET;
            ta.sin_port = htons((unsigned short)tlsport);
            ta.sin_addr.s_addr = INADDR_ANY;
            if (bind(tls_listener, (struct sockaddr *)&ta, sizeof ta) < 0 ||
                listen(tls_listener, 2) < 0) {
                CloseSocket(tls_listener); tls_listener = -1;
            }
        }
        if (tls_listener >= 0)
            note("amiagent %s: TLS on port %d (AmiSSL)\n", AMIAGENT_VERSION, tlsport);
        else { note("amiagent: TLS port %d unavailable; plain only\n", tlsport); ssl_cleanup(); }
    } else {
        note("amiagent: TLS off (no AmiSSL or no PROGDIR:amiagent.pem); plain only\n");
        ssl_cleanup();
    }
#endif

    for (;;) {
        struct sockaddr_in ca;
        socklen_t calen;
        int cs, maxfd = listener;
        fd_set rd;
        struct timeval tv;
        ULONG portsig = g_rexxhost ? (1UL << g_rexxhost->mp_SigBit) : 0;
        ULONG cxsig = g_cxport ? (1UL << g_cxport->mp_SigBit) : 0;
        ULONG sigs = SIGBREAKF_CTRL_C | portsig | cxsig;
        long n;

        FD_ZERO(&rd);
        FD_SET(listener, &rd);
#ifdef AMIAGENT_SSL
        if (tls_listener >= 0) {
            FD_SET(tls_listener, &rd);
            if (tls_listener > maxfd) maxfd = tls_listener;
        }
#endif
        /* A finite wait rather than forever: the tick is what lets the status
         * board notice a background command finishing while no client is
         * around. Two seconds of granularity costs nothing. */
        tv.tv_sec = 2; tv.tv_usec = 0;
        n = WaitSelect(maxfd + 1, &rd, NULL, NULL, &tv, &sigs);

        if (sigs & SIGBREAKF_CTRL_C) { say("\namiagent: stopping.\n"); break; }
        if (portsig && (sigs & portsig)) rexxhost_drain();
        if (cxsig && (sigs & cxsig)) cx_drain();
        if (g_stop) { note("amiagent: stopping (ARexx QUIT or Exchange Remove).\n"); break; }
        if (n <= 0) { board_poll_job(); lease_tick(); continue; }

        if (FD_ISSET(listener, &rd)) {
            calen = sizeof ca;
            cs = accept(listener, (struct sockaddr *)&ca, &calen);
            if (cs >= 0) {
                /* Plaintext only; AmiSSL needs a blocking socket. */
                LONG nb = 1;
                IoctlSocket(cs, FIONBIO, (char *)&nb);
                serve(cs, (const char *)Inet_NtoA(ca.sin_addr.s_addr));
                CloseSocket(cs);
            }
        }
#ifdef AMIAGENT_SSL
        if (tls_listener >= 0 && FD_ISSET(tls_listener, &rd)) {
            calen = sizeof ca;
            cs = accept(tls_listener, (struct sockaddr *)&ca, &calen);
            if (cs >= 0) {
                serve_tls(cs, (const char *)Inet_NtoA(ca.sin_addr.s_addr));
                CloseSocket(cs);
            }
        }
#endif
    }

    board_close();

out:
    cx_close();
    rexxhost_close();
    input_close();
    if (CyberGfxBase) CloseLibrary(CyberGfxBase);
    if (listener >= 0) CloseSocket(listener);
#ifdef AMIAGENT_SSL
    if (tls_listener >= 0) CloseSocket(tls_listener);
    ssl_cleanup();                       /* no-op if TLS never came up */
#endif
    if (SocketBase) CloseLibrary(SocketBase);
    if (g_wbcon) { Close(g_wbcon); g_wbcon = 0; }
#ifdef AMIAGENT_OWN_LIBBASES
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
#endif
    self->pr_WindowPtr = oldwinptr;
    jobs_wait_all();
    return rc;
}
