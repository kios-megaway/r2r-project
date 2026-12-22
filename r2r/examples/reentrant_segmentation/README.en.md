# Reentrant segmentation with dynamically discovered replicas

Start with the model-free mock path, then replace the independent compute stage with DINO inference. The owner retains each original image, distributes frames to compute instances, joins returned masks by frame identity, and produces ordered output. Each instance loads its own resources. Business code keeps `setup()`, `serve()` and Stream APIs; task authors only enable scheduling and bind public ports.

Place this directory at `examples/reentrant_segmentation` inside an R2R 0.8.0 SDK containing partial-stage replicas and public WebSocket management clients. Run `./setup.sh` to create the SDK environment first. Run every command from the SDK root:

```bash
./venv/bin/python -m pip install 'websockets>=12'
./venv/bin/python examples/reentrant_segmentation/configure.py --out projects/segmentation-run1
./bin/r2r_daemon projects/segmentation-run1/node.json
```

In a second terminal, also from the SDK root:

```bash
./venv/bin/python examples/reentrant_segmentation/client.py --url ws://127.0.0.1:19340
./bin/r2r_cli --url ws://127.0.0.1:19340 scheduler status
```

The client prints the session identity and final report. Expect 60 ordered entries in `projects/segmentation-run1/output/results.jsonl`. Use a fresh output directory for each run. **Optional:** resume observation with `client.py --session <session_id>` without starting another task.

Create your own primitive using `./bin/r2r_cli --locale en new primitive` and choose `replica-stage`. The template includes resource lifecycle hooks, a declared compute method, an ordered completion iterator and a service handler. Replace identity computation with frame-independent inference and set realistic resource budgets before deployment. The current partial-stage template generates Python; native C++ supports whole-primitive replicas as described in `docs/developer/native-replicas.en.md`.

`completion.sources['frames']` is the retained named input and `completion.results['mask']` is the matching output. Multiple declared inputs join through the correlation key; developers must define meaningful business alignment. Read-only model resources can be reused, while algorithms depending on previous frames need an explicit state design. The owner calls the compute initialization hook in its `setup()`; remote stage instances run the declared stage setup and teardown hooks without opening owner outputs.

**Optional: smooth video delivery.** Add `'output_pacing': 'adaptive'` to `scheduling.stream` in `R2R_Example_Segmentation.py` and deploy the updated primitive on all participating nodes. Keep `partitioned` and `ordered` and leave the Task unchanged. Local inference can now overlap mask rendering for an earlier frame in `serve()`. When replacing the model, check that a separate compute thread can use the loaded resources. Alongside FPS, measure P95, P99 and maximum gaps between consecutive downstream reads.

The example `FrameSource` uses `progress` to bound prefetch for exhaustive frame checks. For live video, advance the source independently by its original PTS, set `input_policy="latest"` on `@r2r.replica_stage`, and terminate `serve()` and `ResultSink` by terminal frame identity. Source IDs can skip while admission sequences remain consecutive. Display results at their actual arrival times as described in [Live video](../../docs/developer/scheduling-runtime.en.md#live-video-keep-the-capture-clock-and-discard-stale-inputs).

For multiple devices, run `configure.py --replica --node-id <unique-id> --ip <local-ip> --peer tcp://<owner-ip>:17464 --out <new-directory>`, then start that node's daemon. Only the owner registers the frame source and sink. The Chinese deployment guide contains complete NX/AGX/Intel commands. Authentication is disabled in these isolated development configs; configure credentials for shared networks.

**Optional real inference:** provide Torch/CUDA and the original model project on ARM, or OpenVINO and the exported IR on Intel, mounted at a common path such as `/opt/endoseg`. Set realistic RAM/VRAM declarations on every node, then configure the owner with `--backend auto --model-root /opt/endoseg --video /opt/data/input.mp4`. Model weights, dependencies and video are supplied separately. The auto backend selects a local checkpoint when present, otherwise OpenVINO IR. Cross-backend accuracy requires separate validation.

The historical 2400-frame matrix achieved 0.981, 3.150 and 10.578 FPS as NX, AGX and Intel joined. Three-node output reached 94.2% of concurrent measured stage capacity. This is a capacity estimate rather than a strict physical upper bound. The old 2.65 FPS test was fed at 3 FPS, so dividing the new and old values is not a controlled speedup comparison. The delivery ZIP includes reports, raw frame records, CSVs, selected overlays and the exact tested primitive snapshots; its teaching version has separate validation evidence.
