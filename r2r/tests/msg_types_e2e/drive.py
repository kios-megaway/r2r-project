import json, os, socket, stat, struct, sys, time
from pathlib import Path
SOCK = "/tmp/r2r_types_e2e.sock"
def call(cmd, params=None, timeout=10):
    s = socket.socket(socket.AF_UNIX); s.settimeout(timeout); s.connect(SOCK)
    params = dict(params or {})
    token = os.environ.get("R2R_LOCAL_TOKEN")
    if not token:
        base = Path(os.environ.get("XDG_CONFIG_HOME", str(Path.home() / ".config")))
        tag = SOCK.translate(str.maketrans("/@:.", "____"))
        path = os.environ.get("R2R_LOCAL_TOKEN_FILE", str(base / "r2r" / ("token_" + tag)))
        try:
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
            try:
                info = os.fstat(fd)
                if stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid() and not info.st_mode & 0o077:
                    token = os.read(fd, 4096).decode().strip()
            finally:
                os.close(fd)
        except OSError:
            pass
    if token:
        params["__token"] = token
    p = json.dumps({"command": cmd, "params": params}).encode()
    s.sendall(struct.pack("!I", len(p)) + p)
    def rx(n):
        b = b""
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c: raise EOFError
            b += c
        return b
    n = struct.unpack("!I", rx(4))[0]; r = json.loads(rx(n)); s.close(); return r
def run(task, wait=20):
    before = {x["session_id"] for x in call("list_sessions", {"limit": 200}).get("data", {}).get("sessions", [])}
    sub = call("execute_task", {"task_name": task})
    if not sub.get("success", sub.get("status")):
        return {"submit_ok": False, "submit_msg": str(sub.get("message", sub.get("error", "")))[:300], "status": None}
    t0 = time.time(); sess = None
    while time.time() - t0 < wait:
        ss = [x for x in call("list_sessions", {"limit": 200}).get("data", {}).get("sessions", [])
              if x.get("task_name") == task and x["session_id"] not in before]
        if ss and ss[0].get("status") not in ("RUNNING", "PENDING", "ACCEPTED", "BIDDING"):
            sess = ss[0]; break
        time.sleep(0.5)
    return {"submit_ok": sub.get("success", sub.get("status")), "submit_msg": str(sub.get("message", sub.get("error", "")))[:300],
            "status": sess and sess.get("status")}
out = {}
for t in sys.argv[1:]:
    out[t] = run(t); print(t, json.dumps(out[t], ensure_ascii=False), flush=True)
