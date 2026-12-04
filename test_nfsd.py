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
 
def test_large_write(d):
    data = bytes(range(256)) * 4096 + b"|tail|"      # ~1 MiB, contains '|'
    c = Conn()
    c.s.settimeout(10)
    expect(c.ask("OP|W|1|big|"), "OK|")
    expect(c.ask(b"WR|1|%d|" % len(data) + data + b"|"), "OK|")
    expect(c.ask("CL|1|"), "OK|")
    with open(os.path.join(d, "big"), "rb") as f:
        assert f.read() == data, "file contents differ"
    expect(c.ask("OP|R|2|big|"), "OK|")
    got = c.ask("RE|2|%d|" % (len(data) + 100))
    expect(got, b"TX|%d|" % len(data) + data + b"|")
 
 
def test_write_in_pieces(d):
    c = Conn()
    expect(c.ask("OP|W|1|f|"), "OK|")
    msg = b"WR|1|10|0123456789|CL|1|"
    for i in range(len(msg)):               # one byte at a time
        c.send(msg[i:i + 1])
        time.sleep(0.005)
    expect(c.reply(), "OK|")
    expect(c.reply(), "OK|")
    with open(os.path.join(d, "f"), "rb") as f:
        assert f.read() == b"0123456789"
 
 
def test_write_bad_terminator(d):
    c = Conn()
    expect(c.ask("OP|W|1|f|"), "OK|")
    expect(c.ask("WR|1|2|hiX"), "ER|01|")
 
 
def test_pipelined_ops(d):
    c = Conn()
    c.send("OP|W|1|f|WR|1|3|abc|CL|1|OP|R|1|f|RE|1|3|RE|1|3|CL|1|")
    for want in ("OK|", "OK|", "OK|", "OK|", "TX|3|abc|", "TX|0||", "OK|"):
        expect(c.reply(), want)
 
 
def test_many_open_files(d):
    c = Conn()
    for i in range(1, 21):
        expect(c.ask(f"OP|W|{i}|f{i}|"), "OK|")
    for i in range(1, 21):
        expect(c.ask(f"WR|{i}|{len(str(i))}|{i}|"), "OK|")
    r = c.ask("LI|").decode()
    lines = r.split("|", 2)[2][:-1].splitlines()
    assert len(lines) == 20 and all(l.startswith("w ") for l in lines), lines
    for i in range(1, 21):
        expect(c.ask(f"CL|{i}|"), "OK|")
    for i in range(1, 21):
        with open(os.path.join(d, f"f{i}")) as f:
            assert f.read() == str(i)
 
 
def test_close_releases(d):
    a, b = Conn(), Conn()
    expect(a.ask("OP|W|1|f|"), "OK|")
    expect(b.ask("OP|R|1|f|"), "ER|14|")
    expect(a.ask("CL|1|"), "OK|")
    expect(a.ask("CL|1|"), "ER|12|")        # already closed
    expect(b.ask("OP|R|1|f|"), "OK|")
    r = a.ask("LI|").decode()
    assert r == "TX|4|r f\n|", r
 
 
def test_concurrent_clients(d):
    import threading
    N = 30
    errors = []
 
    def worker(i):
        try:
            c = Conn()
            c.s.settimeout(10)
            name = f"c{i}"
            body = (name * 1000).encode()
            expect(c.ask(f"OP|W|1|{name}|"), "OK|")
            for _ in range(5):
                expect(c.ask(b"WR|1|%d|" % len(body) + body + b"|"), "OK|")
            expect(c.ask("CL|1|"), "OK|")
            expect(c.ask(f"OP|R|2|{name}|"), "OK|")
            got = c.ask("RE|2|%d|" % (len(body) * 10))
            expect(got, b"TX|%d|" % (len(body) * 5) + body * 5 + b"|")
            expect(c.ask("CL|2|"), "OK|")
            c.close()
        except Exception as e:
            errors.append(f"client {i}: {e}")
 
    ts = [threading.Thread(target=worker, args=(i,)) for i in range(N)]
    for t in ts: t.start()
    for t in ts: t.join()
    assert not errors, errors
 
 
def test_concurrent_writers_one_wins(d):
    import threading
    N = 20
    results = []
    conns = [Conn() for _ in range(N)]
    barrier = threading.Barrier(N)
 
    def worker(c):
        barrier.wait()
        results.append(c.ask("OP|W|1|shared|"))
 
    ts = [threading.Thread(target=worker, args=(c,)) for c in conns]
    for t in ts: t.start()
    for t in ts: t.join()
    assert results.count(b"OK|") == 1, results
    assert results.count(b"ER|14|") == N - 1, results
 
 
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