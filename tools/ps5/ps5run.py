#!/usr/bin/env python3
"""Upload files to a jailbroken PS5 and run the native toolchain there, timed from the PC.

Why: the console has no terminal of its own. This drives two common homebrew services: an FTP server for files
(e.g. ftpsrv, port 2121) and the shsrv telnet shell (port 2323, needs elfldr running; shsrv is GPL and not part of
this repo: https://github.com/ps5-payload-dev/shsrv). shsrv has no `time`, so the time is measured from sending a
command to the next prompt. shsrv's program launcher crashed with 16+ arguments (01/12/2026), so `cc` passes the
arguments in a response file and runs `clang @file`.

How:
    ps5run.py HOST put LOCAL REMOTE [--replace]     upload one file (FTP refuses to overwrite: --replace uploads
                                                    REMOTE.new, removes REMOTE by name, then renames)
    ps5run.py HOST sh 'cmd 1' 'cmd 2' ...           run shell commands in one session
    ps5run.py HOST cc --cwd DIR [--clang PATH] -- ARGS...
                                                    write ARGS to DIR/ps5run.rsp and run clang @ps5run.rsp in DIR
Options --ftp-port (2121) and --shell-port (2323) go before the subcommand.
"""

import argparse
import ftplib
import io
import re
import shlex
import socket
import sys
import time
from pathlib import Path

IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240
PROMPT = re.compile(rb"\$ $")


class Shell:
    """One shsrv session: answers telnet option negotiation with refusals and waits for the `$ ` prompt."""

    def __init__(self, host: str, port: int) -> None:
        self.sock = socket.create_connection((host, port), 10)
        self.buf = b""
        self.read_prompt(30)

    def _recv(self, timeout: float) -> bytes:
        self.sock.settimeout(timeout)
        data = self.sock.recv(65536)
        if not data:
            raise EOFError("shell closed")
        out, i = bytearray(), 0
        while i < len(data):
            b = data[i]
            if b == IAC and i + 1 < len(data):
                cmd = data[i + 1]
                if cmd in (DO, DONT, WILL, WONT) and i + 2 < len(data):
                    self.sock.sendall(bytes([IAC, WONT if cmd in (DO, DONT) else DONT, data[i + 2]]))
                    i += 3
                    continue
                if cmd == SB:
                    end = data.find(bytes([IAC, SE]), i)
                    i = len(data) if end < 0 else end + 2
                    continue
                i += 2
                continue
            out.append(b)
            i += 1
        return bytes(out)

    def read_prompt(self, timeout: float) -> bytes:
        deadline = time.time() + timeout
        while not PROMPT.search(self.buf):
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError(self.buf.decode(errors="replace"))
            try:
                self.buf += self._recv(min(left, 5))
            except TimeoutError:
                continue
        out, self.buf = self.buf, b""
        return out

    def run(self, cmd: str, timeout: float = 1800) -> tuple[str, float]:
        start = time.time()
        self.sock.sendall(cmd.encode() + b"\r\n")
        out = self.read_prompt(timeout).decode(errors="replace")
        # Drop the echoed prompt at the end; keep the command's own output.
        return out.rsplit("\n", 1)[0] if "\n" in out else "", time.time() - start


def ftp_connect(host: str, port: int) -> ftplib.FTP:
    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=60)
    ftp.login()
    ftp.voidcmd("TYPE I")
    return ftp


def put(ftp: ftplib.FTP, data: bytes, remote: str, replace: bool) -> None:
    folder, name = remote.rsplit("/", 1)
    exists = name in [n.rsplit("/", 1)[-1] for n in ftp.nlst(folder or "/")]
    if exists and not replace:
        raise SystemExit(f"{remote} exists; pass --replace to swap it")
    target = remote + ".new" if exists else remote
    ftp.storbinary(f"STOR {target}", io.BytesIO(data), 1 << 20)
    if ftp.size(target) != len(data):
        raise SystemExit(f"{target}: size mismatch after upload")
    if exists:
        ftp.delete(remote)  # one named file, never a folder
        ftp.rename(target, remote)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("host")
    parser.add_argument("--ftp-port", type=int, default=2121)
    parser.add_argument("--shell-port", type=int, default=2323)
    sub = parser.add_subparsers(dest="cmd", required=True)
    p_put = sub.add_parser("put")
    p_put.add_argument("local", type=Path)
    p_put.add_argument("remote")
    p_put.add_argument("--replace", action="store_true")
    p_sh = sub.add_parser("sh")
    p_sh.add_argument("commands", nargs="+")
    p_cc = sub.add_parser("cc")
    p_cc.add_argument("--cwd", required=True)
    p_cc.add_argument("--clang", default="/data/clangprobe/bin/clang")
    p_cc.add_argument("--timeout", type=float, default=1800)
    p_cc.add_argument("args", nargs=argparse.REMAINDER)
    args = parser.parse_args()

    if args.cmd == "put":
        ftp = ftp_connect(args.host, args.ftp_port)
        put(ftp, args.local.read_bytes(), args.remote, args.replace)
        ftp.quit()
        print(f"{args.local} -> {args.remote}")
    elif args.cmd == "sh":
        sh = Shell(args.host, args.shell_port)
        for cmd in args.commands:
            out, secs = sh.run(cmd)
            print(f"### {cmd}  [{secs:.2f} s]\n{out}", flush=True)
    else:
        cc_args = args.args[1:] if args.args[:1] == ["--"] else args.args
        rsp = " ".join(shlex.quote(a) for a in cc_args) + "\n"
        ftp = ftp_connect(args.host, args.ftp_port)
        put(ftp, rsp.encode(), f"{args.cwd.rstrip('/')}/ps5run.rsp", replace=True)
        ftp.quit()
        sh = Shell(args.host, args.shell_port)
        sh.run(f"cd {args.cwd}")
        out, secs = sh.run(f"{args.clang} @ps5run.rsp", args.timeout)
        print(out, end="" if out.endswith("\n") or not out else "\n")
        print(f"[{secs:.2f} s]", file=sys.stderr)


if __name__ == "__main__":
    main()
