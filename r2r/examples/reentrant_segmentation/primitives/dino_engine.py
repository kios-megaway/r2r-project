import base64
import json
import time
from pathlib import Path


IMG_SIZE = 518
_MEAN = (0.485, 0.456, 0.406)
_STD = (0.229, 0.224, 0.225)


class TorchEngine:
    backend = "torch"

    def __init__(self, root, device, threshold):
        root = Path(root)
        ckpt_path = root / "runs/endoseg/best.pth"
        import sys

        import torch
        import torch.nn.functional as F

        root = Path(root)
        if not (root / "src" / "models" / "segmentor.py").is_file():
            raise RuntimeError("cannot locate endoseg project root (src/models/segmentor.py)")
        if str(root) not in sys.path:
            sys.path.insert(0, str(root))
        from src.models.segmentor import load_from_checkpoint

        self.torch = torch
        self.F = F
        if device in ("cuda", "auto"):
            device = "cuda" if torch.cuda.is_available() else "cpu"
        t0 = time.monotonic()
        self.model, ck = load_from_checkpoint(str(ckpt_path), device=device)
        self.device = device
        self.threshold = threshold
        self.load_ms = int((time.monotonic() - t0) * 1000)
        self.mean = torch.tensor(_MEAN, device=device)[:, None, None]
        self.std = torch.tensor(_STD, device=device)[:, None, None]
        self.info = {"ckpt_epoch": int(ck.get("epoch", -1)),
                     "ckpt_dice": float(ck.get("dice", 0.0))}

    def infer(self, bgr):
        import numpy as np

        torch, F = self.torch, self.F
        rgb = bgr[:, :, ::-1].copy()
        x = torch.from_numpy(rgb).permute(2, 0, 1).float()
        x = F.interpolate(x.unsqueeze(0), size=[IMG_SIZE, IMG_SIZE],
                          mode="bilinear", align_corners=False).squeeze(0) / 255.0
        x = ((x.to(self.device) - self.mean) / self.std).unsqueeze(0)
        t0 = time.monotonic()
        with torch.no_grad():
            prob = self.model(x)
        if torch.cuda.is_available() and self.device == "cuda":
            torch.cuda.synchronize()
        infer_ms = (time.monotonic() - t0) * 1000.0
        p = prob.float().squeeze().cpu().numpy()
        fg = float((p > self.threshold).mean())
        return infer_ms, (p > self.threshold).astype("uint8")

    def close(self):
        self.model = None


class OVEngine:
    backend = "openvino"

    def __init__(self, xml_path, device, threshold):
        import openvino as ov

        core = ov.Core()
        want = device if device in ("GPU", "CPU", "NPU") else "GPU"
        t0 = time.monotonic()
        compiled = None
        used = None
        for dev in (want, "CPU"):
            try:
                compiled = core.compile_model(str(xml_path), dev,
                                              {"PERFORMANCE_HINT": "LATENCY"})
                used = dev
                break
            except Exception:
                if dev == "CPU":
                    raise
        self.compiled = compiled
        self.device = used
        self.out = compiled.output(0)
        self.threshold = threshold
        self.load_ms = int((time.monotonic() - t0) * 1000)
        self.info = {}

    def infer(self, bgr):
        import cv2
        import numpy as np

        rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
        resized = cv2.resize(rgb, (IMG_SIZE, IMG_SIZE), interpolation=cv2.INTER_LINEAR)
        x = resized.astype(np.float32) / 255.0
        x = np.ascontiguousarray(x.transpose(2, 0, 1)[None])
        t0 = time.monotonic()
        prob = np.asarray(self.compiled([x])[self.out], dtype=np.float32)
        infer_ms = (time.monotonic() - t0) * 1000.0
        fg = float((prob.reshape(IMG_SIZE, IMG_SIZE) > self.threshold).mean())
        return infer_ms, (prob.reshape(IMG_SIZE, IMG_SIZE) > self.threshold).astype("uint8")

    def close(self):
        self.compiled = None
