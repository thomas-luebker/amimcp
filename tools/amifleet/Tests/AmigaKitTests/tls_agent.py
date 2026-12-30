#!/usr/bin/env python3
"""A tiny two-port agent for the AmigaKit tests: plain on PORT, TLS on PORT+1.

    tls_agent.py PORT MODE CERTDIR

MODE: plain (no TLS port), tls, drop (TLS, hangs up after the command),
hang (TLS, never answers), mute (TLS port accepts but never shakes hands).
Every frame received is printed as "<plain|tls> <code> <payload hex>".
"""
import os, socket, ssl, struct, subprocess, sys, threading, time

port, mode, certs = int(sys.argv[1]), sys.argv[2], sys.argv[3]
LIST = "D\t0\t----rwed\t2026-01-01\tBücher\nF\t3\t----rwed\t2026-01-01\tGrüße.txt\n"


def exact(s, n):
    out = b""
    while len(out) < n:
        d = s.recv(n - len(out))
        if not d:
            raise EOFError
        out += d
    return out


def serve(s, kind):
    try:
        if kind == "tls":
            if mode == "mute":
                time.sleep(60)
            s = ctx.wrap_socket(s, server_side=True)
        while True:
            head = exact(s, 12)
            body = exact(s, struct.unpack(">I", head[8:])[0])
            print(kind, head[4], body.hex(), flush=True)
            if head[4] != 0x10 and kind == "tls":
                if mode == "drop":
                    return s.close()
                if mode == "hang":
                    time.sleep(60)
            reply = {0x05: LIST.encode("latin-1"),
                     0x02: b"\0\0\0\0" + body[2:]}.get(head[4], b"")
            s.sendall(b"AMI0\0\0\0\0" + struct.pack(">I", len(reply)) + reply)
    except (EOFError, OSError):
        pass


def listen(p, kind):
    l = socket.socket()
    l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    l.bind(("127.0.0.1", p))
    l.listen(16)

    def loop():
        while True:
            c, _ = l.accept()
            threading.Thread(target=serve, args=(c, kind), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()


if mode != "plain":
    pem = os.path.join(certs, "a.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "30",
                    "-subj", "/CN=amiagent", "-keyout", pem + ".key", "-out", pem],
                   check=True, stderr=subprocess.DEVNULL)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(pem, pem + ".key")
    listen(port + 1, "tls")
listen(port, "plain")
print("ready", flush=True)
sys.stdin.read()        # live until the test closes our stdin
