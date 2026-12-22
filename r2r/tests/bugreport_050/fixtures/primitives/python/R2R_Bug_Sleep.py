"""Sleep in sec seconds; emit_signal("done") before emit=true is finished. The result is /tmp/r2r_bug/< node >_<step>.json"""
import json, os, time
import r2r
from r2r import R2RPrimitiveBase

def mark(step, **kw):
    os.makedirs("/tmp/r2r_bug", exist_ok=True)
    node = os.environ.get("R2R_NODE_UUID", "unknown").split("@")[0]
    with open(f"/tmp/r2r_bug/{node}_{step}.json", "w") as f:
        json.dump(dict(kw, node=node, step=step, t=time.time()), f)

@r2r.primitive(
    name="R2R.Bug.Sleep",
    cost=0.1,
    spec={
        "summary": "睡 sec 秒，可选发 done 信号",
        "args": [{"name": "sec", "type": "number", "default": 1.0},
                 {"name": "emit", "type": "bool", "default": False},
                 {"name": "tag", "type": "string", "default": "sleep"}],
        "inputs": [], "outputs": [], "waits": [],
        "emits": [{"name": "done", "summary": "结束前发出"}],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_Sleep(R2RPrimitiveBase):
    def execute(self):
        tag = self.params.get("tag", "sleep")
        sec = float(self.params.get("sec", 1.0))
        self.logger.info(f"[{tag}] start sec={sec}")
        mark(tag, state="running")
        t0 = time.time()
        while time.time() - t0 < sec:
            if r2r.is_cancelled():
                mark(tag, state="cancelled", after_s=round(time.time() - t0, 3))
                self.logger.info(f"[{tag}] cancelled after {time.time() - t0:.3f}s")
                return self.create_result(False, "cancelled")
            time.sleep(0.02)
        if self.params.get("emit"):
            self.logger.info(f"[{tag}] emit_signal('done')")
            self.emit_signal("done", {"tag": tag})
        mark(tag, state="done", after_s=round(time.time() - t0, 3))
        self.logger.info(f"[{tag}] done after {time.time() - t0:.3f}s")
        return self.create_result(True, f"{tag} done")

UserPrimitive = R2R_Bug_Sleep
