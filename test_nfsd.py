#!/usr/bin/env python3
"""
Test client for nfsd.

Usage:  python3 test_nfsd.py            (builds nothing; run `make` first)

Starts ./nfsd on a scratch directory, runs each test_* function, and
reports PASS/FAIL. Each test gets a fresh server and directory.
"""
import os, shutil, socket, subprocess, sys, tempfile, time

PORT = 15000 + os.getpid() % 1000


class Conn:
    def __init__(self):
        self.s = socket.create_connection(("localhost", PORT))
        self.s.settimeout(2)

    def send(self, data):
        if isinstance(data, str):
            data = data.encode()
        self.s.sendall(data)

    def recv(self, n):
        """Read exactly n bytes."""
        out = b""
        while len(out) < n:
            chunk = self.s.recv(n - len(out))
            if not chunk:
                raise EOFError("server closed connection")
            out += chunk
        return out

    def reply(self):
        """Read one full reply message and return it as bytes."""
        t = self.recv(3)                       # e.g. b"OK|"
        if t == b"OK|":
            return t
        if t == b"ER|":
            return t + self.recv(3)            # "NN|"
        if t == b"TX|":
            lenstr = b""
            while not lenstr.endswith(b"|"):
                lenstr += self.recv(1)
            n = int(lenstr[:-1])
            return t + lenstr + self.recv(n + 1)
        raise AssertionError(f"bad reply start {t!r}")

    def ask(self, msg):
        self.send(msg)
        return self.reply()

    def close(self):
        self.s.close()


def expect(got, want):
    if isinstance(want, str):
        want = want.encode()
    assert got == want, f"expected {want!r}, got {got!r}"

# (LI / OP / parsing)

def test_list_empty(d):
    c = Conn()
    expect(c.ask("LI|"), "TX|0||")


def test_list_status(d):
    for name in ("foo", "bar"):
        open(os.path.join(d, name), "w").close()
    c = Conn()
    expect(c.ask("OP|R|1|foo|"), "OK|")
    r = c.ask("LI|").decode()
    body = r.split("|", 2)[2][:-1]
    assert sorted(body.splitlines()) == ["- bar", "r foo"], body


def test_open_missing(d):
    expect(Conn().ask("OP|R|1|nope|"), "ER|11|")


def test_open_conflicts(d):
    open(os.path.join(d, "f"), "w").close()
    a, b = Conn(), Conn()
    expect(a.ask("OP|R|1|f|"), "OK|")
    expect(b.ask("OP|R|1|f|"), "OK|")       # many readers OK
    expect(b.ask("OP|W|2|f|"), "ER|13|")    # readers block writer
    c = Conn()
    expect(c.ask("OP|W|1|new|"), "OK|")     # creates file
    expect(a.ask("OP|R|2|new|"), "ER|14|")  # writer blocks reader
    expect(a.ask("OP|W|3|new|"), "ER|14|")  # writer blocks writer


def test_duplicate_fd(d):
    open(os.path.join(d, "f"), "w").close()
    c = Conn()
    expect(c.ask("OP|R|7|f|"), "OK|")
    expect(c.ask("OP|R|007|f|"), "ER|01|")  # same descriptor, leading zeros


def test_pipelined_and_split(d):
    c = Conn()
    c.send("LI|LI|L")            # two whole messages + a fragment
    expect(c.reply(), "TX|0||")
    expect(c.reply(), "TX|0||")
    c.send("I|")
    expect(c.reply(), "TX|0||")


def test_malformed(d):
    expect(Conn().ask("XX|"), "ER|01|")


# (CL / RE / WR / cleanup)

def test_write_then_read(d):
    c = Conn()
    expect(c.ask("OP|W|1|f|"), "OK|")
    expect(c.ask("WR|1|6|hello!|"), "OK|")
    expect(c.ask("WR|1|3|a|b|"), "OK|")     # data may contain '|'
    expect(c.ask("CL|1|"), "OK|")
    expect(c.ask("OP|R|2|f|"), "OK|")
    expect(c.ask("RE|2|4|"), "TX|4|hell|")
    expect(c.ask("RE|2|100|"), "TX|5|o!a|b|")
    expect(c.ask("RE|2|10|"), "TX|0||")     # EOF


def test_close_errors(d):
    c = Conn()
    expect(c.ask("CL|5|"), "ER|12|")


def test_wrong_mode(d):
    open(os.path.join(d, "f"), "w").close()
    c = Conn()
    expect(c.ask("OP|R|1|f|"), "OK|")
    assert c.ask("WR|1|2|hi|").startswith(b"ER|")
    expect(c.ask("OP|W|2|g|"), "OK|")
    assert c.ask("RE|2|5|").startswith(b"ER|")


def test_disconnect_releases(d):
    a = Conn()
    expect(a.ask("OP|W|1|f|"), "OK|")
    a.close()
    time.sleep(0.2)
    expect(Conn().ask("OP|R|1|f|"), "OK|")

# TODO: add tests for large writes (bigger than the server's buffer),
# writes sent in several pieces, and many concurrent clients.


# ------------------------------------------------------------------ runner

def main():
    if not os.path.exists("./nfsd"):
        sys.exit("run `make` first")
    tests = [(n, f) for n, f in globals().items() if n.startswith("test_")]
    passed = 0
    for name, fn in tests:
        d = tempfile.mkdtemp()
        srv = subprocess.Popen(["./nfsd", str(PORT), d],
                               stdout=subprocess.DEVNULL)
        time.sleep(0.2)
        try:
            fn(d)
            print(f"PASS  {name}")
            passed += 1
        except Exception as e:
            print(f"FAIL  {name}: {e}")
        finally:
            srv.kill()
            srv.wait()
            shutil.rmtree(d)
    print(f"\n{passed}/{len(tests)} passed")


if __name__ == "__main__":
    main()