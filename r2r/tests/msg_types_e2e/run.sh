#!/usr/bin/env bash
# Port data type E2E: Real daemon + Worker, 22
#   img_ok       sensor_msgs/Image source → Consumer received Image object COMPLETED
#   img_bad structured port error field dict → Producer PortTypeError            FAILED
#   legacy_str Old Original json.dumps Write std_msgs/String Port → Old format is unchanged COMPLETED
#   custom_ok Project Customise demo_msgs/Pulse                                COMPLETED
#   custom_range @r2r.range cross-border writing end intercept FAILED
#   mismatch     Image to String → execute_task to refuse
#   pubsub_ok Free topic Send Twist Object, type=Twist Received Object COMPLETED
#   blob_ok      rpc port Pose message object, get_blob_msg read back COMPLETED
#   blob_bad     rpc port error field dict → Producer stop FAILED
#   Shape_ok ActionChunk joint name = human robot.joints COMPLETED
#   shape_bad joint name plus one @r2r.shape robot.joints Intercept FAILED
#   pubsub_wrong mixes a Pose subscription strict discards the rest of the 4 entries with COMPLETED
# stream mode (node.yaml shm_capacity_mb:16):
#   s_shm Same node 1→1 goes SHM, 640x480 Image frame by frame sha256 COMPLETED
#   s_zenoh_fanout 1→2 to send out a forced fall Zenoh, both consumption ends COMPLETED
#   s_shm_huge 1080p Image (6.2MB) via 16MiB SHM ring COMPLETED
#   s_zenoh_huge  1080p Fans COMPLETED through Zenoh
#   s_json        encoding: json port, lined with JSON frame and seq continuous COMPLETED
#   s_read_msg old format String flow read_msg() solved by std_msgs/String          COMPLETED
#   s_shm_too_big 4K Image (24.9MB) > SHM ring write dropping StreamFrameTooLarge FAILED
# @r2r.blob (r2r_msgs/Tensor.data, threshold default 1MiB):
#   b_shm 20MB Tensor Same Node: frame < 4KB past 16MiB ring, data retraces by side
#   b_zenoh       8MB Tensor fan out of 1→2: Each of the two consumption ends pulls the COMPLETED
#   b_small       64KB Tensor below threshold Inline v1 frame COMPLETED
# Usage: bash tests/msg_types_e2e/run.sh (build build first)
set -u
R=$(cd "$(dirname "$0")/../.." && pwd); H=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d /tmp/r2r-msg-e2e-XXXXXX); mkdir -p "$W/proj/primitives/python" "$W/home"
cp -r "$H/config" "$H/msgs" "$W/proj/"; cp "$H"/primitives/python/*.py "$W/proj/primitives/python/"
for p in R2R_Test_TypedProducer R2R_Test_TypedConsumer R2R_Test_Publisher R2R_Test_Subscriber; do
  cp "$R/primitives/python/$p.py" "$W/proj/primitives/python/"; done
rm -f /tmp/r2r_te_*.json /tmp/r2r_types_e2e.sock
# libpython for Worker chain /usr/local; PYTHONHOME can be covered by R2R_E2E_PYTHONHOME
PH=${R2R_E2E_PYTHONHOME:-$(python3 -c 'import sys;print(sys.base_prefix)' 2>/dev/null)}
[ -d /usr/local/lib/python3.10/encodings ] && PH=${R2R_E2E_PYTHONHOME:-/usr/local}
( export R2R_STATE_FILE=$W/home/state.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home \
         LD_LIBRARY_PATH=$R/build/lib PYTHONHOME=$PH; unset PYTHONPATH
  timeout 300 "$R/build/bin/r2r_daemon" "$W/proj/config/node.yaml" > "$W/daemon.log" 2>&1 ) &
for i in $(seq 40); do [ -S /tmp/r2r_types_e2e.sock ] && break; sleep 0.5; done; sleep 2
CASES=${R2R_E2E_CASES:-"img_ok img_bad legacy_str custom_ok custom_range mismatch pubsub_ok pubsub_wrong blob_ok blob_bad shape_ok shape_bad s_shm s_zenoh_fanout s_shm_huge s_zenoh_huge s_json s_read_msg s_shm_too_big b_shm b_zenoh b_small"}
OUT=$(timeout 280 python3 "$H/drive.py" $CASES 2>&1); echo "$OUT"
pkill -x r2r_daemon; sleep 1; pkill -9 -x r2r_worker 2>/dev/null
python3 - "$OUT" "$CASES" <<'PY'
import json, sys
r = {l.split(" ", 1)[0]: json.loads(l.split(" ", 1)[1]) for l in sys.argv[1].splitlines() if l[:1].isalpha() and " {" in l}
exp = {"img_ok": "COMPLETED", "img_bad": "FAILED", "legacy_str": "COMPLETED", "custom_ok": "COMPLETED", "custom_range": "FAILED",
       "pubsub_ok": "COMPLETED", "pubsub_wrong": "COMPLETED", "blob_ok": "COMPLETED", "blob_bad": "FAILED",
       "shape_ok": "COMPLETED", "shape_bad": "FAILED"}
ran = set(sys.argv[2].split())
exp.update({"s_shm": "COMPLETED", "s_zenoh_fanout": "COMPLETED", "s_shm_huge": "COMPLETED", "s_zenoh_huge": "COMPLETED",
            "s_json": "COMPLETED", "s_read_msg": "COMPLETED", "s_shm_too_big": "FAILED", "b_shm": "COMPLETED", "b_zenoh": "COMPLETED", "b_small": "COMPLETED"})
bad = [k for k, v in exp.items() if k in ran and r.get(k, {}).get("status") != v]
if "mismatch" in ran and r.get("mismatch", {}).get("submit_ok") is not False: bad.append("mismatch")
def j(p):
    try: return json.load(open(p))
    except Exception: return {}
if ran & {"img_ok","img_bad","custom_range","legacy_str","pubsub_ok","pubsub_wrong","blob_ok","blob_bad","shape_ok","shape_bad"} == set(["img_ok","img_bad","custom_range","legacy_str","pubsub_ok","pubsub_wrong","blob_ok","blob_bad","shape_ok","shape_bad"]):
    c = j("/tmp/r2r_te_c_ok.json"); pb = j("/tmp/r2r_te_p_bad.json"); pr = j("/tmp/r2r_te_pulse_bad.json"); lg = j("/tmp/r2r_te_legacy.json")
    if c.get("kinds") != {"Image": 5}: bad.append("img_ok 消费端未收到 5 个 Image 对象: %s" % c)
    if "garbage" not in str(pb.get("error")): bad.append("img_bad 不是写入端拦截: %s" % pb)
    if [g["seq"] for g in pr.get("got", [])] != [0, 1]: bad.append("custom_range 拦截位置不对: %s" % pr)
    if lg.get("total_received", 0) < 5: bad.append("legacy_str 收到过少: %s" % lg.get("total_received"))
    po = [g["x"] for g in j("/tmp/r2r_te_twist_ok.json").get("got", [])]
    pw = [g["x"] for g in j("/tmp/r2r_te_twist_bad.json").get("got", [])]
    if po != [0.0, 1.0, 2.0, 3.0, 4.0]: bad.append("pubsub_ok 收到 %s" % po)
    if pw != [0.0, 1.0, 3.0, 4.0]: bad.append("pubsub_wrong 未丢弃 Pose: %s" % pw)
    bo = j("/tmp/r2r_te_pose_ok.json")
    if (bo.get("type"), bo.get("x"), bo.get("y"), bo.get("w"), bo.get("mime")) != ("geometry_msgs/msg/Pose", 1.5, -2.0, 1.0, "application/x-r2rm"):
        bad.append("blob_ok 内容不对: %s" % bo)
    if j("/tmp/r2r_te_pose_bad.json"): bad.append("blob_bad 消费端不应执行")
    if j("/tmp/r2r_te_chunk_ok.json").get("error", "x") is not None: bad.append("shape_ok 写入报错: %s" % j("/tmp/r2r_te_chunk_ok.json"))
    if "robot.joints" not in str(j("/tmp/r2r_te_chunk_bad.json").get("error")): bad.append("shape_bad 不是关节表拦截: %s" % j("/tmp/r2r_te_chunk_bad.json"))
# - stread mode -
def chk(case, cond, msg):
    if case in ran and not cond: bad.append(msg)
def img(case, p, cs, want_tr, n):
    if case not in ran: return
    P = j(p); sent = P.get("sent", [])
    if len(sent) != n or not all(P.get("write_ok", [])): bad.append("%s 生产端: %s" % (case, {k: P.get(k) for k in ("sent", "write_ok", "error")}))
    if P.get("transport") != want_tr: bad.append("%s 生产端传输=%s 期望 %s" % (case, P.get("transport"), want_tr))
    for c in cs:
        C = j(c); got = C.get("got", [])
        if [g["sha"] for g in got] != sent or any(g["cls"] != "Image" for g in got):
            bad.append("%s %s 收到 %s 帧/不一致（发 %d）" % (case, c.split("_")[-1], len(got), len(sent)))
        if C.get("transport") != want_tr: bad.append("%s %s 传输=%s" % (case, c, C.get("transport")))
img("s_shm", "/tmp/r2r_te_s_shm_p.json", ["/tmp/r2r_te_s_shm_c.json"], "shm", 5)
img("s_zenoh_fanout", "/tmp/r2r_te_s_fan_p.json", ["/tmp/r2r_te_s_fan_a.json", "/tmp/r2r_te_s_fan_b.json"], "zenoh", 5)
img("s_shm_huge", "/tmp/r2r_te_s_shmh_p.json", ["/tmp/r2r_te_s_shmh_c.json"], "shm", 3)
img("s_zenoh_huge", "/tmp/r2r_te_s_zh_p.json", ["/tmp/r2r_te_s_zh_a.json", "/tmp/r2r_te_s_zh_b.json"], "zenoh", 3)
bg = j("/tmp/r2r_te_s_big_p.json")
chk("s_shm_too_big", "StreamFrameTooLarge" in str(bg.get("error")) and "shm_capacity_mb" in str(bg.get("error")) and bg.get("transport") == "shm",
    "s_shm_too_big 不是写入端超限报错: %s" % bg)
# ---- @r2r.blob ----
def blob(case, p, cs, want_tr, n, oob):
    if case not in ran: return
    P = j(p); sent = P.get("sent", [])
    if len(sent) != n or not all(P.get("write_ok", [])) or P.get("transport") != want_tr:
        bad.append("%s 生产端: %s" % (case, {k: P.get(k) for k in ("sent", "write_ok", "error", "transport")}))
    for c in cs:
        C = j(c); got = C.get("got", [])
        if [g["sha"] for g in got] != sent: bad.append("%s %s 内容不一致: 收 %d 帧 发 %d" % (case, c, len(got), len(sent)))
        if oob and not all(g["refs"] == ["data"] and g["ver"] == 2 and g["wire"] < 4096 for g in got):
            bad.append("%s %s 未走旁路: %s" % (case, c, got[:1]))
        if not oob and not all(g["refs"] == [] and g["ver"] == 1 for g in got):
            bad.append("%s %s 小字段不应走旁路: %s" % (case, c, got[:1]))
        if C.get("transport") != want_tr: bad.append("%s %s 传输=%s" % (case, c, C.get("transport")))
blob("b_shm", "/tmp/r2r_te_b_shm_p.json", ["/tmp/r2r_te_b_shm_c.json"], "shm", 3, True)
blob("b_zenoh", "/tmp/r2r_te_b_zn_p.json", ["/tmp/r2r_te_b_zn_a.json", "/tmp/r2r_te_b_zn_b.json"], "zenoh", 3, True)
blob("b_small", "/tmp/r2r_te_b_sm_p.json", ["/tmp/r2r_te_b_sm_c.json"], "shm", 3, False)
sj = j("/tmp/r2r_te_s_json.json").get("got", [])
chk("s_json", [(g["enc"], g["x"], g["seq"]) for g in sj] == [(2, 0.0, 0), (2, 1.0, 1), (2, 2.0, 2)] and all(g["body"].startswith("{") for g in sj), "s_json 收到 %s" % sj)
ss = j("/tmp/r2r_te_s_str.json").get("got", [])
chk("s_read_msg", len(ss) >= 5 and all(g["type"] == "std_msgs/msg/String" and g["json_ok"] for g in ss), "s_read_msg 收到 %s" % ss[:3])
print("\n%s %s" % ("PASS" if not bad else "FAIL", bad))
sys.exit(1 if bad else 0)
PY
rc=$?; [ $rc -eq 0 ] && rm -rf "$W" || echo "保留现场: $W"; exit $rc
