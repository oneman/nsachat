"""Direct TCP mode (host --tcp): chat, admission proof, restart/reconnect, and saved servers.

usage: tcp_direct.py BIN    (loopback only; needs no relay, map, certificate or DNS)
"""
import base64, os, pathlib, select, socket, subprocess, sys, tempfile, time

os.umask(0o077)
if len(sys.argv) != 2:
    raise SystemExit("usage: tcp_direct.py BIN")
binary = str(pathlib.Path(sys.argv[1]).resolve())
procs, bufs = [], {}

def start(*args):
    p = subprocess.Popen([binary, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    procs.append(p)
    bufs[p] = b""
    return p

def expect(p, needle, seconds=20):
    end = time.monotonic() + seconds
    while needle not in bufs[p]:
        left = end - time.monotonic()
        if left <= 0 or not select.select([p.stdout], [], [], left)[0]:
            raise AssertionError(f"timeout waiting for {needle!r}; got {bufs[p]!r}")
        chunk = os.read(p.stdout.fileno(), 8192)
        if not chunk:
            raise AssertionError(f"exited while waiting for {needle!r}; got {bufs[p]!r}")
        bufs[p] += chunk

def say(p, line):
    p.stdin.write(line + b"\n")
    p.stdin.flush()

def stop(p):
    p.terminate()
    assert p.wait(timeout=10) == 0, p.returncode

def invite_of(p):
    expect(p, b"tc4.")
    expect(p, b"\n" if bufs[p].endswith(b"\n") else bufs[p][-1:] + b"\n")
    return next(ln for ln in bufs[p].splitlines() if ln.startswith(b"tc4."))

def fields(invite):
    return bytearray(base64.urlsafe_b64decode(invite[4:]))

def write(path, data):
    path.write_bytes(data)
    return str(path)

with socket.socket() as s:
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
addr = f"127.0.0.1:{port}"

with tempfile.TemporaryDirectory(prefix="tc4-tcp.") as td:
    d = pathlib.Path(td)
    try:
        host_args = ("host", "--persistent", "--state-file", str(d / "host" / "state"), "--tcp", addr)
        host = start(*host_args)
        invite = invite_of(host)
        raw = fields(invite)
        assert len(invite) == 148 and raw[1] == 0x82 and int.from_bytes(raw[2:4], "big") == port, raw[:4]
        assert bytes(raw[12:44]).rstrip(b"\0") == b"127.0.0.1", raw[12:44]
        assert b"that address only" in bufs[host], bufs[host]

        # 1. Two invited clients chat over E2EE with no relay options at all.
        key = base64.urlsafe_b64encode(os.urandom(32)).rstrip(b"=")
        tok = write(d / "invite", invite + b"#" + key)
        alice, bob = (start("join", "--no-save", "--nick", n, "--invite-file", tok) for n in ("alice", "bob"))
        expect(alice, b"is bob [SERVER MEMBER]")
        expect(bob, b"is alice [SERVER MEMBER]")
        assert b"verified via direct TCP" in bufs[alice] and b"DERP" not in bufs[alice], bufs[alice]
        time.sleep(0.5)
        say(alice, b"HELLO_OVER_TCP")
        expect(bob, b"alice: HELLO_OVER_TCP")

        # 2. A stranger who found the port, or an invite with the wrong admission secret, is refused,
        #    and an invite with the wrong certificate pin makes the client refuse the host.
        for offset in (76, 44):
            forged = bytearray(raw)
            forged[offset] ^= 1
            bad = write(d / "forged", b"tc4." + base64.urlsafe_b64encode(forged))
            r = subprocess.run([binary, "join", "--no-save", "--nick", "eve", "--invite-file", bad],
                               input=b"", capture_output=True, timeout=30)
            assert r.returncode != 0 and b"verified via" not in r.stderr, (offset, r)

        # 3. Idle connections cannot fill every slot: an invited client still gets in and chats.
        idle = [socket.create_connection(("127.0.0.1", port)) for _ in range(40)]
        carol = start("join", "--no-save", "--nick", "carol", "--invite-file", tok)
        expect(carol, b"is alice [SERVER MEMBER]")
        for s in idle:
            s.close()
        stop(carol)

        # 4. Restarting the host keeps the same invite, and clients reconnect by themselves.
        stop(host)
        seen = bufs[bob].count(b"is alice [SERVER MEMBER]")
        host = start(*host_args)
        assert invite_of(host) == invite, "invite changed across restart"
        end = time.monotonic() + 30
        while bufs[bob].count(b"is alice [SERVER MEMBER]") <= seen:
            assert time.monotonic() < end, bufs[bob]
            if select.select([bob.stdout], [], [], 1)[0]:
                bufs[bob] += os.read(bob.stdout.fileno(), 8192)
        time.sleep(0.5)
        say(alice, b"HELLO_AGAIN")
        expect(bob, b"alice: HELLO_AGAIN")

        # 5. Repeated failed admissions from one address are cut off before TLS.
        forged = bytearray(raw)
        forged[76] ^= 1
        bad = write(d / "forged", b"tc4." + base64.urlsafe_b64encode(forged))
        join_bad = [binary, "join", "--no-save", "--nick", "eve", "--invite-file", bad]
        for _ in range(5):
            r = subprocess.run(join_bad, input=b"", capture_output=True, timeout=30)
            assert r.returncode != 0 and b"no verified connection" not in r.stderr, r
        r = subprocess.run(join_bad, input=b"", capture_output=True, timeout=30)
        assert r.returncode != 0 and b"no verified connection" in r.stderr, r
        say(bob, b"STILL_CONNECTED")
        expect(alice, b"bob: STILL_CONNECTED")

        # 6. Bad arguments and a state file for another address fail closed with no invite.
        for args in (("--tcp", "nope"), ("--tcp", "::1:4040"), ("--tcp", "a_b:4040"), ("--tcp", "127.0.0.1:0"),
                     ("--tcp", addr, "--relay-only"), ("--tcp", addr, "--region", "301"),
                     ("--tcp", addr),  # port already in use
                     ("--state-file", host_args[3], "--tcp", f"127.0.0.2:{port}")):
            extra = () if "--state-file" in args else ("--no-save",)
            r = subprocess.run([binary, "host", *args, *extra], input=b"", capture_output=True, timeout=10)
            assert r.returncode != 0 and not r.stdout, (args, r)
        for p in (alice, bob, host):
            stop(p)
        print("direct TCP passed: chat, forged invites refused, idle flood, restart + reconnect, rate limit, argument checks")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
