# SPDX-License-Identifier: Apache-2.0
"""Gamut compute worker (ADR-0508).

Runs one compute job: reads job.json and the input files from a job directory, runs the named
workload and writes the outputs plus result.json (output hashes, metrics) to an output
directory. The engine embeds this file into Kaggle kernels (KaggleProvider) and it also runs
locally:

    python3 gamut_worker.py <job_dir> <out_dir>

Only the Python standard library is required for the protocol and the probe workload; the AI
workloads import torch, numpy and Pillow (preinstalled on Kaggle GPU images) when they run.
Hashes are BLAKE2b-256 hex, identical to gamut::compute::blake2b_hex.
"""
import base64
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import threading
import time
import traceback

PROTOCOL = 1

# Pinned model weights: URL, BLAKE2b-256 of the file, licence. Real-ESRGAN (Xintao Wang et al.)
# code and released weights are BSD-3-Clause: https://github.com/xinntao/Real-ESRGAN
MODELS = {
    "realesrgan-x4plus": {
        "url": "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.1.0/RealESRGAN_x4plus.pth",
        "blake2b": "1430e83c23701a6d4bb485c95378724aaec8f9547fb80c68ca38ea519d726c34",  # upstream sha256 4fa0d389...82f1
        "arch": "rrdb", "scale": 4, "licence": "BSD-3-Clause",
    },
    "realesr-general-x4v3": {
        "url": "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesr-general-x4v3.pth",
        "blake2b": "562a03993fc729f230ec596a16d93fc53826508f6f85ffe9608f2412958ae278",  # upstream sha256 8dc7edb9...6292
        "arch": "srvgg", "scale": 4, "licence": "BSD-3-Clause",
    },
}


def blake2b_file(path):
    h = hashlib.blake2b(digest_size=32)
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sh(cmd, timeout=60, env=None):
    try:
        return subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=timeout, env=env).stdout.strip()
    except Exception as e:  # noqa: BLE001 - diagnostics only
        return "error: %s" % e


class Context:
    def __init__(self, job, inputs, outputs):
        self.job = job
        self.params = job.get("params", {}) or {}
        self.inputs = inputs
        self.outputs = outputs
        self.metrics = {}
        self.output_names = []

    def log(self, msg):
        print("[gamut] " + msg, flush=True)

    def input_path(self, name):
        return os.path.join(self.inputs, name)

    def write_output(self, name, data):
        path = os.path.join(self.outputs, name)
        with open(path, "wb") as f:
            f.write(data)
        self.output_names.append(name)
        return path

    def add_output(self, name):
        self.output_names.append(name)


# ---------------------------------------------------------------------------------------------
# probe: what this machine can actually do. CUDA working does not imply Vulkan works, so both
# are tested separately.

def workload_probe(ctx):
    r = {
        "python": sys.version.split()[0],
        "platform": platform.platform(),
        "glibc": "-".join(platform.libc_ver()),
        "cpus": os.cpu_count(),
        "memory": sh("free -m | sed -n 2p"),
        "disk": sh("df -h %s | tail -1" % ctx.outputs),
        "gcc": sh("gcc --version 2>/dev/null | head -1"),
        "cmake": sh("cmake --version 2>/dev/null | head -1"),
        "nvidia_smi": sh("nvidia-smi --query-gpu=index,name,memory.total,driver_version,compute_cap --format=csv,noheader 2>&1"),
        "vulkan_icds": sh("ls /usr/share/vulkan/icd.d /etc/vulkan/icd.d 2>&1"),
        "vulkan_libs": sh("ldconfig -p 2>/dev/null | grep -E 'libvulkan|libnvidia-gl|libGLX_nvidia|libEGL_nvidia' | head -8"),
        "vulkaninfo": sh("command -v vulkaninfo >/dev/null && vulkaninfo --summary 2>&1 | head -40 || echo 'vulkaninfo not installed'"),
        "internet": sh("curl -sI --max-time 10 https://github.com | head -1"),
        "packages": sh("pip list 2>/dev/null | grep -i -E '^(torch|torchvision|numpy|pillow|opencv-python|scikit-image|onnxruntime|lpips) '"),
    }
    gpus = []
    try:
        import torch  # noqa: PLC0415
        r["torch"] = torch.__version__
        r["torch_cuda"] = torch.version.cuda
        for i in range(torch.cuda.device_count()):
            dev = torch.device("cuda:%d" % i)
            a = torch.randn(4096, 4096, device=dev, dtype=torch.float16)
            torch.cuda.synchronize(dev)
            t = time.time()
            for _ in range(20):
                a @ a
            torch.cuda.synchronize(dev)
            dt = time.time() - t
            p = torch.cuda.get_device_properties(i)
            gpus.append({"index": i, "name": p.name, "vram_mb": int(p.total_memory // (1 << 20)),
                         "fp16_matmul_tflops": round(20 * 2 * 4096 ** 3 / dt / 1e12, 2)})
    except Exception as e:  # noqa: BLE001
        r["torch_error"] = str(e)
    r["gpus"] = gpus
    ctx.write_output("probe.json", json.dumps(r, indent=1).encode())
    ctx.metrics["gpus"] = gpus
    ctx.metrics["vulkan_driver_present"] = "nvidia" in r["vulkan_icds"].lower()


# ---------------------------------------------------------------------------------------------
# texture.upscale: Real-ESRGAN on every available GPU (independent images split across them;
# each T4 has its own 15 GB, so each worker thread owns a model copy on its device).

def _rrdb_net(torch, nn, F, scale=4, nf=64, nb=23, gc=32):
    class RDB(nn.Module):
        def __init__(self):
            super().__init__()
            self.conv1 = nn.Conv2d(nf, gc, 3, 1, 1)
            self.conv2 = nn.Conv2d(nf + gc, gc, 3, 1, 1)
            self.conv3 = nn.Conv2d(nf + 2 * gc, gc, 3, 1, 1)
            self.conv4 = nn.Conv2d(nf + 3 * gc, gc, 3, 1, 1)
            self.conv5 = nn.Conv2d(nf + 4 * gc, nf, 3, 1, 1)
            self.lrelu = nn.LeakyReLU(0.2, True)

        def forward(self, x):
            x1 = self.lrelu(self.conv1(x))
            x2 = self.lrelu(self.conv2(torch.cat((x, x1), 1)))
            x3 = self.lrelu(self.conv3(torch.cat((x, x1, x2), 1)))
            x4 = self.lrelu(self.conv4(torch.cat((x, x1, x2, x3), 1)))
            x5 = self.conv5(torch.cat((x, x1, x2, x3, x4), 1))
            return x5 * 0.2 + x

    class RRDB(nn.Module):
        def __init__(self):
            super().__init__()
            self.rdb1, self.rdb2, self.rdb3 = RDB(), RDB(), RDB()

        def forward(self, x):
            return self.rdb3(self.rdb2(self.rdb1(x))) * 0.2 + x

    class RRDBNet(nn.Module):
        def __init__(self):
            super().__init__()
            self.conv_first = nn.Conv2d(3, nf, 3, 1, 1)
            self.body = nn.Sequential(*[RRDB() for _ in range(nb)])
            self.conv_body = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_up1 = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_up2 = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_hr = nn.Conv2d(nf, nf, 3, 1, 1)
            self.conv_last = nn.Conv2d(nf, 3, 3, 1, 1)
            self.lrelu = nn.LeakyReLU(0.2, True)

        def forward(self, x):
            feat = self.conv_first(x)
            feat = feat + self.conv_body(self.body(feat))
            feat = self.lrelu(self.conv_up1(F.interpolate(feat, scale_factor=2, mode="nearest")))
            feat = self.lrelu(self.conv_up2(F.interpolate(feat, scale_factor=2, mode="nearest")))
            return self.conv_last(self.lrelu(self.conv_hr(feat)))

    return RRDBNet()


def _srvgg_net(torch, nn, F, scale=4, nf=64, nc=32):
    class SRVGG(nn.Module):
        def __init__(self):
            super().__init__()
            body = [nn.Conv2d(3, nf, 3, 1, 1), nn.PReLU(num_parameters=nf)]
            for _ in range(nc):
                body += [nn.Conv2d(nf, nf, 3, 1, 1), nn.PReLU(num_parameters=nf)]
            body += [nn.Conv2d(nf, 3 * scale * scale, 3, 1, 1)]
            self.body = nn.ModuleList(body)
            self.upsampler = nn.PixelShuffle(scale)

        def forward(self, x):
            out = x
            for m in self.body:
                out = m(out)
            return self.upsampler(out) + F.interpolate(x, scale_factor=scale, mode="nearest")

    return SRVGG()


def _fetch_model(name, ctx):
    spec = MODELS[name]
    cache = os.environ.get("GAMUT_MODEL_CACHE", "/tmp/gamut_models")
    os.makedirs(cache, exist_ok=True)
    path = os.path.join(cache, os.path.basename(spec["url"]))
    if not os.path.exists(path):
        ctx.log("downloading %s" % spec["url"])
        tmp = path + ".part"
        subprocess.run(["curl", "-sSLf", "--max-time", "600", "-o", tmp, spec["url"]], check=True)
        os.replace(tmp, path)
    digest = blake2b_file(path)
    if spec["blake2b"] and digest != spec["blake2b"]:
        raise RuntimeError("model %s hash mismatch (%s)" % (name, digest))
    ctx.metrics["model_hash"] = digest
    ctx.metrics["model_licence"] = spec["licence"]
    return path, spec


def _ssim_psnr(a, b, np):
    """Mean SSIM (8x8 windows, luminance) and PSNR between two float32 HxWx3 arrays in 0..1."""
    ya = a @ np.array([0.299, 0.587, 0.114], dtype=np.float32)
    yb = b @ np.array([0.299, 0.587, 0.114], dtype=np.float32)
    mse = float(np.mean((a - b) ** 2))
    psnr = 99.0 if mse <= 1e-12 else 10.0 * np.log10(1.0 / mse)
    h, w = ya.shape
    k = 8
    h2, w2 = h - h % k, w - w % k
    if h2 < k or w2 < k:
        return 1.0 if mse < 1e-6 else 0.0, psnr
    A = ya[:h2, :w2].reshape(h2 // k, k, w2 // k, k)
    B = yb[:h2, :w2].reshape(h2 // k, k, w2 // k, k)
    ma, mb = A.mean(axis=(1, 3)), B.mean(axis=(1, 3))
    va, vb = A.var(axis=(1, 3)), B.var(axis=(1, 3))
    cov = ((A - ma[:, None, :, None]) * (B - mb[:, None, :, None])).mean(axis=(1, 3))
    c1, c2 = 0.01 ** 2, 0.03 ** 2
    s = ((2 * ma * mb + c1) * (2 * cov + c2)) / ((ma ** 2 + mb ** 2 + c1) * (va + vb + c2))
    return float(s.mean()), float(psnr)


def workload_texture_upscale(ctx):
    import numpy as np  # noqa: PLC0415
    import torch  # noqa: PLC0415
    import torch.nn as nn  # noqa: PLC0415
    import torch.nn.functional as F  # noqa: PLC0415
    from PIL import Image  # noqa: PLC0415

    model_name = ctx.params.get("model", "realesrgan-x4plus")
    if model_name not in MODELS:
        raise ValueError("unknown model %s (have %s)" % (model_name, ", ".join(MODELS)))
    out_scale = int(ctx.params.get("scale", 4))
    if out_scale not in (2, 4):
        raise ValueError("scale must be 2 or 4")
    tile = int(ctx.params.get("tile", 512))
    min_ssim = float(ctx.params.get("min_consistency_ssim", 0.85))
    kind = ctx.params.get("kind", "color")  # color | normal | data
    if kind != "color":
        # AI super-resolution invents plausible colour detail; for normal, roughness and other
        # data maps that detail is wrong material information. Refuse instead of damaging them.
        raise ValueError("texture.upscale only runs AI models on colour textures (kind=%s); use the bicubic path" % kind)
    path, spec = _fetch_model(model_name, ctx)
    state = torch.load(path, map_location="cpu", weights_only=True)
    state = state.get("params_ema", state.get("params", state))
    builders = {"rrdb": _rrdb_net, "srvgg": _srvgg_net}

    devices = ["cuda:%d" % i for i in range(torch.cuda.device_count())] or ["cpu"]
    names = [i["name"] for i in ctx.job.get("inputs", [])]
    results, errors, lock = {}, [], threading.Lock()
    ctx.metrics["devices"] = devices

    def run_one(dev, name, net, half):
        img = Image.open(ctx.input_path(name))
        img.load()
        alpha = img.getchannel("A") if img.mode in ("RGBA", "LA") else None
        rgb = np.asarray(img.convert("RGB"), dtype=np.float32) / 255.0
        h, w, _ = rgb.shape
        x = torch.from_numpy(rgb).permute(2, 0, 1).unsqueeze(0).to(dev)
        if half:
            x = x.half()
        s = spec["scale"]
        out = torch.zeros((1, 3, h * s, w * s), device=dev, dtype=x.dtype)
        pad = 16
        t0 = time.time()
        with torch.no_grad():
            for y0 in range(0, h, tile):
                for x0 in range(0, w, tile):
                    y1, x1 = min(y0 + tile, h), min(x0 + tile, w)
                    py0, px0 = max(y0 - pad, 0), max(x0 - pad, 0)
                    py1, px1 = min(y1 + pad, h), min(x1 + pad, w)
                    o = net(x[:, :, py0:py1, px0:px1])
                    oy, ox = (y0 - py0) * s, (x0 - px0) * s
                    out[:, :, y0 * s:y1 * s, x0 * s:x1 * s] = o[:, :, oy:oy + (y1 - y0) * s, ox:ox + (x1 - x0) * s]
        if dev.startswith("cuda"):
            torch.cuda.synchronize(dev)
        seconds = time.time() - t0
        up = out.float().clamp(0, 1)[0].permute(1, 2, 0).cpu().numpy()
        result = Image.fromarray((up * 255.0 + 0.5).astype(np.uint8))
        if out_scale != s:
            result = result.resize((w * out_scale, h * out_scale), Image.LANCZOS)
        if alpha is not None:
            result.putalpha(alpha.resize(result.size, Image.BICUBIC))
        # Consistency: the upscale, box-filtered back to the source size, must match the source.
        back = np.asarray(result.convert("RGB").resize((w, h), Image.BOX), dtype=np.float32) / 255.0
        ssim, psnr = _ssim_psnr(rgb, back, np)
        base = os.path.splitext(name)[0]
        out_name = "%s_x%d.png" % (base, out_scale)
        accepted = ssim >= min_ssim
        rec = {"source": name, "output": out_name if accepted else None, "device": dev, "seconds": round(seconds, 3),
               "size": [w * out_scale, h * out_scale], "consistency_ssim": round(ssim, 4),
               "consistency_psnr": round(psnr, 2), "accepted": accepted}
        if accepted:
            result.save(os.path.join(ctx.outputs, out_name), optimize=False)
        return rec

    def worker(dev, items):
        try:
            net = builders[spec["arch"]](torch, nn, F, scale=spec["scale"])
            net.load_state_dict(state, strict=True)
            net.eval().to(dev)
            half = dev.startswith("cuda")
            if half:
                net.half()
            for name in items:
                rec = run_one(dev, name, net, half)
                with lock:
                    results[name] = rec
                ctx.log("%s on %s: %.2fs, consistency SSIM %.3f%s" % (name, dev, rec["seconds"], rec["consistency_ssim"],
                                                                     "" if rec["accepted"] else " REJECTED"))
            if dev.startswith("cuda"):
                with lock:
                    ctx.metrics.setdefault("peak_vram_mb", {})[dev] = int(torch.cuda.max_memory_allocated(dev) // (1 << 20))
        except Exception:  # noqa: BLE001
            with lock:
                errors.append("%s: %s" % (dev, traceback.format_exc()))

    # Largest images first, round-robin over devices, so both GPUs finish at about the same time.
    names.sort(key=lambda n: -os.path.getsize(ctx.input_path(n)))
    shards = {d: names[i::len(devices)] for i, d in enumerate(devices)}
    t0 = time.time()
    threads = [threading.Thread(target=worker, args=(d, items)) for d, items in shards.items() if items]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    ctx.metrics["wall_seconds"] = round(time.time() - t0, 3)
    if errors:
        raise RuntimeError("\n".join(errors))
    ctx.metrics["images"] = [results[n] for n in sorted(results)]
    ctx.metrics["rejected"] = sum(1 for r in results.values() if not r["accepted"])
    for r in results.values():
        if r["output"]:
            ctx.add_output(r["output"])


# ---------------------------------------------------------------------------------------------
# engine.test: build the engine at a pinned commit and run its GPU test suites on the NVIDIA
# Vulkan driver (docs/REMOTE_COMPUTE.md, "Vulkan rendering on Kaggle"). The container has the
# kernel module but no Vulkan ICD, so the matching user-space libraries are extracted from
# NVIDIA's installer; SDL gets an Xvfb display and GAMUT_HEADLESS_GPU=1 replaces presentation.

NV_LIBS = ("libGLX_nvidia", "libnvidia-glcore", "libnvidia-glvkspirv", "libnvidia-gpucomp", "libnvidia-tls",
           "libEGL_nvidia", "libnvidia-eglcore", "libnvidia-glsi")


def _run_logged(ctx, cmd, log, timeout, env=None, cwd=None):
    """Runs `cmd` (a shell string), appending output to `log`; returns (rc, seconds)."""
    t = time.time()
    with open(log, "ab") as f:
        f.write(("\n$ %s\n" % cmd).encode())
        f.flush()
        try:
            rc = subprocess.run(cmd, shell=True, stdout=f, stderr=subprocess.STDOUT, timeout=timeout,
                                env=env, cwd=cwd).returncode
        except subprocess.TimeoutExpired:
            f.write(b"\n[gamut] timed out\n")
            rc = 124
    dt = round(time.time() - t, 1)
    ctx.log("%s -> %d (%.0f s)" % (cmd[:100], rc, dt))
    return rc, dt


def _tail(path, n=200):
    try:
        with open(path, "rb") as f:
            return b"\n".join(f.read().splitlines()[-n:])
    except OSError:
        return b""


def _setup_nvidia_vulkan(ctx, log):
    """Installs the NVIDIA Vulkan ICD for the running kernel driver; returns the library dir or None.

    Mirrors the procedure that ran the renderer on a T4 (docs/REMOTE_COMPUTE.md): every driver
    library gets its .so.0 name, the ICD is registered system-wide under its versioned file name,
    the Mesa ICDs are removed so nothing falls back to lavapipe, and /usr/local/nvidia/lib64 (the
    container's kernel-matched libraries) is on the library path."""
    ver = sh("nvidia-smi --query-gpu=driver_version --format=csv,noheader | head -1")
    if not re.fullmatch(r"[0-9]+(\.[0-9]+)+", ver or ""):
        ctx.log("no NVIDIA driver version (%r)" % ver)
        return None
    root = "/tmp/nv"
    lib = os.path.join(root, "lib")
    os.makedirs(lib, exist_ok=True)
    run = os.path.join(root, "nv.run")
    url = "https://us.download.nvidia.com/tesla/%s/NVIDIA-Linux-x86_64-%s.run" % (ver, ver)
    if _run_logged(ctx, "curl -fsSL --retry 3 -o %s %s" % (run, url), log, 900)[0] != 0:
        return None
    if _run_logged(ctx, "cd %s && sh nv.run -x --target ex >/dev/null" % root, log, 600)[0] != 0:
        return None
    ex = os.path.join(root, "ex")
    suffix = ".so." + ver
    for name in os.listdir(ex):
        if name.startswith(NV_LIBS) and name.endswith(suffix):
            shutil.copy2(os.path.join(ex, name), os.path.join(lib, name))
            link = os.path.join(lib, name[: -len(ver)] + "0")
            if not os.path.exists(link):
                os.symlink(name, link)
    icd_dir = "/etc/vulkan/icd.d"
    os.makedirs(icd_dir, exist_ok=True)
    icd = os.path.join(icd_dir, "nvidia_icd.json")
    with open(icd, "w", encoding="utf-8") as f:
        json.dump({"file_format_version": "1.0.0",
                   "ICD": {"library_path": os.path.join(lib, "libGLX_nvidia" + suffix), "api_version": "1.4.0"}}, f)
    for d in ("/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d"):
        for name in os.listdir(d) if os.path.isdir(d) else []:
            if any(k in name for k in ("lvp", "mesa", "radeon", "intel", "nouveau", "virtio", "asahi", "freedreno", "panfrost", "broadcom", "powervr")):
                os.remove(os.path.join(d, name))  # NVIDIA only: never a software rasteriser
    # libGLX_nvidia needs libglvnd (libGLdispatch.so.0); an unresolved dependency shows up only as
    # "Could not get 'vkCreateInstance'" from the loader, so the log keeps ldd's view of it.
    _run_logged(ctx, "LD_LIBRARY_PATH=%s:/usr/local/nvidia/lib64 ldd %s" % (lib, os.path.join(lib, "libGLX_nvidia" + suffix)),
                log, 60)
    ctx.metrics["nvidia_driver"] = ver
    return lib


def workload_engine_test(ctx):
    repo = ctx.params.get("repo", "https://github.com/FenXtD/gamut.git")
    commit = ctx.params.get("commit", "")
    if not re.fullmatch(r"[0-9a-f]{7,40}", commit):
        raise ValueError("commit must be a git SHA (params.commit)")
    if not re.fullmatch(r"https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+(\.git)?", repo):
        raise ValueError("repo must be a public GitHub HTTPS URL")
    tests = ctx.params.get("tests", "gamut_gpu_tests|gamut_editor_tests")
    targets = ctx.params.get("targets", "gamut_gpu_tests gamut_editor_tests")
    if not re.fullmatch(r"[A-Za-z0-9_| .*-]+", tests) or not re.fullmatch(r"[A-Za-z0-9_ -]+", targets):
        raise ValueError("tests / targets contain unexpected characters")
    test_timeout = int(ctx.params.get("test_timeout", 1800))
    jobs = int(ctx.params.get("jobs", os.cpu_count() or 4))
    log = os.path.join(ctx.outputs, "engine_test.log")
    ctx.add_output("engine_test.log")
    src, build = "/tmp/gamut_src", "/tmp/gamut_build"
    m = ctx.metrics
    m["commit"] = commit
    m["gpus"] = sh("nvidia-smi --query-gpu=name,memory.total --format=csv,noheader 2>&1")

    apt = ("DEBIAN_FRONTEND=noninteractive apt-get -qq update && DEBIAN_FRONTEND=noninteractive apt-get -qq install -y "
           # The set CI's LINUX_DEPS installs (SDL refuses to configure without XTest, XFixes, ...).
           "ninja-build xvfb libvulkan1 vulkan-tools libx11-dev libxext-dev libxrandr-dev libxcursor-dev "
           "libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols "
           "libegl1-mesa-dev libdecor-0-dev libdrm-dev libgbm-dev libasound2-dev libpulse-dev "
           "libudev-dev libdbus-1-dev libglvnd0 libgl1 libegl1 libgles2 xauth >/dev/null")
    m["apt_seconds"] = _run_logged(ctx, apt, log, 1200)[1]
    _run_logged(ctx, "%s -m pip install -q 'cmake>=3.28'" % sys.executable, log, 600)
    # GitHub serves a shallow fetch only for a full SHA; an abbreviated one needs the history
    # (blobless, so it stays small) to be resolved.
    fetch = ("git fetch -q --depth 1 origin %s && git checkout -q FETCH_HEAD" % commit if len(commit) == 40 else
             "git fetch -q --filter=blob:none origin && git checkout -q %s" % commit)
    rc, m["clone_seconds"] = _run_logged(
        ctx, "rm -rf %s && git init -q %s && cd %s && git remote add origin %s && %s" % (src, src, src, repo, fetch),
        log, 900)
    if rc != 0:
        raise RuntimeError("could not fetch %s at %s (see engine_test.log)" % (repo, commit))
    nvlib = _setup_nvidia_vulkan(ctx, log)
    m["vulkan_icd"] = bool(nvlib)
    if not nvlib:
        raise RuntimeError("NVIDIA Vulkan driver setup failed (see engine_test.log); not running on a CPU fallback")
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = nvlib + ":/usr/local/nvidia/lib64:" + env.get("LD_LIBRARY_PATH", "")
    os.environ["LD_LIBRARY_PATH"] = env["LD_LIBRARY_PATH"]
    env["DISPLAY"] = ":99"
    env["GAMUT_HEADLESS_GPU"] = "1"
    # The CLI's GPU suites (reference scenes, render compare, device loss) skip unless told a GPU
    # is required; this workload exists to run them on one.
    env["GAMUT_REQUIRE_GPU"] = "1"
    # The reference scenes' goldens come from lavapipe; another device is scored with the
    # cross-device limits (tests/cli/reference_scenes.cmake) unless params.reference_tolerance
    # is "same_driver" (e.g. after re-blessing goldens on this GPU).
    if str(ctx.params.get("reference_tolerance", "cross_device")) != "same_driver":
        env["GAMUT_REFERENCE_TOLERANCE"] = "cross_device"
    # Review renders (tests/render/gpu_mimic_render_tests.cpp) take their size from the job:
    # params.render_size / params.texture_size set GAMUT_MIMIC_RENDER_SIZE / _TEXTURE_SIZE.
    for key, var in (("render_size", "GAMUT_MIMIC_RENDER_SIZE"), ("texture_size", "GAMUT_MIMIC_TEXTURE_SIZE")):
        if ctx.params.get(key):
            env[var] = str(max(64, min(4096, int(ctx.params[key]))))
    env["XDG_RUNTIME_DIR"] = "/tmp/xdg"
    os.makedirs("/tmp/xdg", mode=0o700, exist_ok=True)
    subprocess.Popen("Xvfb :99 -screen 0 1920x1080x24 -nolisten tcp", shell=True,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(2)
    _run_logged(ctx, "vulkaninfo --summary", log, 120, env=env)
    vk_env = dict(env, VK_LOADER_DEBUG="error,driver")
    _run_logged(ctx, "vulkaninfo --summary 2>&1 | head -60", log, 120, env=vk_env)
    # The check runs in the tests' environment (DISPLAY, XDG_RUNTIME_DIR): without it the NVIDIA ICD
    # fails "vk_icdGetInstanceProcAddr" even though the logged run above lists both T4s.
    vk = sh("vulkaninfo --summary 2>&1 | grep -E 'deviceName|driverVersion|apiVersion|ERROR' | head -8", timeout=60,
            env=env)
    m["vulkaninfo"] = vk
    if "Tesla" not in vk and "NVIDIA" not in vk:
        raise RuntimeError("Vulkan does not see the NVIDIA GPU: %s" % vk)

    # params.sdl_preview=1 builds against the pinned SDL preview, whose timestamp queries give
    # per-pass GPU times (ADR-0500); GAMUT_REQUIRE_GPU_TIMING then fails a run that cannot time.
    preview = str(ctx.params.get("sdl_preview", "")).lower() in ("1", "true", "on", "yes")
    if preview:
        env["GAMUT_REQUIRE_GPU_TIMING"] = "1"
    m["sdl_preview"] = preview
    rc, m["configure_seconds"] = _run_logged(
        ctx, "cmake -S %s -B %s -G Ninja -DCMAKE_BUILD_TYPE=Release -DGAMUT_BUILD_TESTS=ON "
             "-DGAMUT_BUILD_BENCHMARKS=OFF%s" % (src, build, " -DGAMUT_SDL_PREVIEW=ON" if preview else ""), log, 1800, env=env)
    if rc != 0:
        raise RuntimeError("configure failed (see engine_test.log)")
    rc, m["build_seconds"] = _run_logged(ctx, "cmake --build %s -j%d --target %s" % (build, jobs, targets), log,
                                         int(ctx.params.get("build_timeout", 5400)), env=env)
    if rc != 0:
        ctx.write_output("build_tail.log", _tail(log, 300))
        raise RuntimeError("build failed (see build_tail.log)")
    # The artifact suite (docs/RENDERING_ARTIFACTS.md) labels its results with the revision and the
    # device that produced them, so a results file can never be mistaken for another machine's.
    env["GAMUT_REVISION"] = commit
    env["GAMUT_GPU_DESCRIPTION"] = " ".join(
        (sh("nvidia-smi --query-gpu=name,driver_version --format=csv,noheader | head -1") or "unknown").split())
    if ctx.params.get("artifact_configs"):
        env["GAMUT_ARTIFACT_CONFIGS"] = re.sub(r"[^a-z]", "", str(ctx.params["artifact_configs"]))
    ctx.write_output("vulkaninfo.txt", sh("vulkaninfo --summary 2>&1 | head -80", timeout=60, env=env).encode())
    ctx.write_output("nvidia-smi.txt", sh("nvidia-smi 2>&1 | head -40").encode())
    junit = os.path.join(ctx.outputs, "ctest.xml")
    # params.verbose=1 keeps the output of passing tests too (ctest -V), so measurements a test
    # only prints (doctest MESSAGE, such as the per-tier groom frame cost) reach engine_test.log.
    verbose = str(ctx.params.get("verbose", "")).lower() in ("1", "true", "on", "yes")
    rc, m["test_seconds"] = _run_logged(
        ctx, "ctest --test-dir %s -R '%s' --timeout %d %s --output-junit %s"
             % (build, tests, test_timeout, "-V" if verbose else "--output-on-failure", junit), log, test_timeout * 4,
        env=env)
    if os.path.exists(junit):
        ctx.add_output("ctest.xml")
    m["ctest_rc"] = rc
    summary = sh("grep -E 'tests passed|tests failed|\\*\\*\\*Failed|Timeout|\\[doctest\\] (test cases|assertions)' %s "
                 "| tail -40" % log, timeout=30)
    m["summary"] = summary
    ctx.write_output("ctest_tail.log", _tail(log, 400))
    # Test images and the artifact suite's metrics (test_output/artifacts/artifacts.json and its
    # PNG strips), packed into one archive; capped so a job stays well inside Kaggle's output limits.
    art = os.path.join(build, "test_output")
    if os.path.isdir(art):
        tar = os.path.join(ctx.outputs, "test_output.tar.gz")
        _run_logged(ctx, "tar -czf %s -C %s ." % (tar, art), log, 300)
        if os.path.exists(tar) and os.path.getsize(tar) <= 200 * 1024 * 1024:
            ctx.add_output("test_output.tar.gz")
        elif os.path.exists(tar):
            os.remove(tar)
        js = os.path.join(art, "artifacts", "artifacts.json")
        if os.path.exists(js):
            shutil.copy2(js, os.path.join(ctx.outputs, "artifacts.json"))
            ctx.add_output("artifacts.json")
    ctx.write_output("summary.json", json.dumps(m, indent=2).encode())


WORKLOADS = {
    "probe": workload_probe,
    "texture.upscale": workload_texture_upscale,
    "engine.test": workload_engine_test,
}


# ---------------------------------------------------------------------------------------------

def run(job_dir, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(job_dir, "job.json"), encoding="utf-8") as f:
        job = json.load(f)
    inputs = os.path.join(job_dir, "inputs")
    result = {"protocol": PROTOCOL, "job": job.get("id"), "workload": job.get("workload"), "ok": False}
    t0 = time.time()
    try:
        if job.get("protocol") != PROTOCOL:
            raise ValueError("job protocol %s, worker protocol %s" % (job.get("protocol"), PROTOCOL))
        for item in job.get("inputs", []):
            name = item["name"]
            if "/" in name or "\\" in name or name in ("", ".", ".."):
                raise ValueError("bad input name %r" % name)
            got = blake2b_file(os.path.join(inputs, name))
            if got != item["hash"]:
                raise ValueError("input %s hash mismatch" % name)
        fn = WORKLOADS.get(job.get("workload"))
        if fn is None:
            raise ValueError("unknown workload %r (worker has %s)" % (job.get("workload"), ", ".join(sorted(WORKLOADS))))
        ctx = Context(job, inputs, out_dir)
        fn(ctx)
        result["outputs"] = [{"name": n, "hash": blake2b_file(os.path.join(out_dir, n)),
                              "size": os.path.getsize(os.path.join(out_dir, n))} for n in ctx.output_names]
        result["metrics"] = ctx.metrics
        result["ok"] = True
    except Exception as e:  # noqa: BLE001
        result["error"] = "%s: %s" % (type(e).__name__, e)
        result["traceback"] = traceback.format_exc()
        print(result["traceback"], file=sys.stderr, flush=True)
    result["seconds"] = round(time.time() - t0, 3)
    with open(os.path.join(out_dir, "result.json"), "w", encoding="utf-8") as f:
        json.dump(result, f, indent=1)
    print("[gamut] result: %s" % ("ok" if result["ok"] else result.get("error")), flush=True)
    return 0 if result["ok"] else 1


def run_embedded(job_b64, inputs_b64):
    """Entry point of generated Kaggle kernels: unpack the job, run it into /kaggle/working."""
    job_dir = "/tmp/gamut_job"
    os.makedirs(os.path.join(job_dir, "inputs"), exist_ok=True)
    with open(os.path.join(job_dir, "job.json"), "wb") as f:
        f.write(base64.b64decode(job_b64))
    for name, data in inputs_b64.items():
        with open(os.path.join(job_dir, "inputs", name), "wb") as f:
            f.write(base64.b64decode(data))
    out = os.environ.get("GAMUT_OUTPUT_DIR", "/kaggle/working")
    run(job_dir, out)  # result.json carries failures; the kernel itself succeeds so outputs are kept


if __name__ == "__main__" and "GAMUT_EMBEDDED" not in globals():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    sys.exit(run(sys.argv[1], sys.argv[2]))
