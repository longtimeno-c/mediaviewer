#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""LAION's sensitive-content heads -> the pack's head file (#833).

    sensitive-export.py --weights FILE --tower ID --out sensitive.bin [--expect "g0 ... g16"]
    sensitive-export.py --laion DIR --check            (development: against TensorFlow / torch)

FILE is one of LAION-AI/CLIP-based-NSFW-Detector's files (MIT, (c) 2022
Christoph Schuhmann) at commit d6bb8fe31fd4aecbfed7dfb62df4fe5858bfc014, as
ai-models.json pins them: clip_autokeras_nsfw_b32.zip (ViT-B/32),
clip_autokeras_binary_nsfw.zip (ViT-L/14) or h14_nsfw.pth (OpenCLIP ViT-H/14
laion2B). Each is a small MLP from a CLIP image vector to the probability that
the picture is sensitive.

The head file (src/addons/ai/sensitive.h reads it):

  "MVSHEAD1"  u32 json bytes  json  zero padding to 4  float32 LE weights

json = {"tower", "dim", "layers": [...], "source", "licence"}; layers in order,
offsets in floats into the weights:

  {"op": "norm",  "n": d, "mean": o, "inv_std": o}         x = (x - mean) * inv_std
  {"op": "dense", "in": i, "out": n, "w": o, "b": o,
   "relu": bool}                                            x = x @ W + b, W row-major [in][out]
  {"op": "sigmoid"}                                         the Keras heads end here
  {"op": "clamp"}                                           x = clip(x, 0, 1): H/14's output is the
                                                            score itself (clip-retrieval's
                                                            H14_NSFW_Detector.predict), no sigmoid

`forward` below is the reference the C++ is tested against. --expect checks
`forward` on 17 fixed unit vectors (`golden_inputs`) against ai-models.json's
`export.golden`, as the other export tools do.

Nothing of anyone else's code runs: the Keras checkpoint (a TensorFlow tensor
bundle) and Autokeras's layer list are read by hand below, straight from the
zip; the .pth through torch.load(weights_only=True). The Keras heads need only
numpy; H/14 needs torch (requirements-export.txt). --check needs tensorflow
too, which pins numpy < 2: a venv of its own.
"""
import argparse
import io
import json
import re
import struct
import sys
import zipfile
from pathlib import Path

import numpy as np

H14 = "openclip-vit-h14-laion2b"
DIMS = {"clip-vit-b32": 512, "clip-vit-l14": 768, H14: 1024}
FILES = {"clip-vit-b32": "clip_autokeras_nsfw_b32.zip", "clip-vit-l14": "clip_autokeras_binary_nsfw.zip",
         H14: "h14_nsfw.pth"}
SOURCE = "https://github.com/LAION-AI/CLIP-based-NSFW-Detector/blob/d6bb8fe31fd4aecbfed7dfb62df4fe5858bfc014/"
MAGIC = b"MVSHEAD1"
KERAS_EPS = 1e-7  # Keras Normalization divides by max(sqrt(variance), epsilon)
GOLDEN_TOL = 1e-4


# ---- a TensorFlow tensor bundle, by hand ----------------------------------------------

def _varint(b: bytes, i: int):
    v = s = 0
    while True:
        c = b[i]
        i += 1
        v |= (c & 0x7F) << s
        s += 7
        if c < 0x80:
            return v, i


def _block_entries(block: bytes):
    """A LevelDB table block (TensorFlow's table format, uncompressed): (key, value) pairs."""
    restarts = struct.unpack_from("<I", block, len(block) - 4)[0]
    end = len(block) - 4 * (restarts + 1)
    i, key = 0, b""
    while i < end:
        shared, i = _varint(block, i)
        unshared, i = _varint(block, i)
        vlen, i = _varint(block, i)
        key = key[:shared] + block[i:i + unshared]
        i += unshared
        yield key, block[i:i + vlen]
        i += vlen


def _table(index: bytes):
    """Every (key, value) of a table file: footer -> index block -> data blocks."""
    footer = index[-48:]
    if struct.unpack_from("<Q", footer, 40)[0] != 0xdb4775248b80fb57:
        raise ValueError("not a TensorFlow table")
    _, j = _varint(footer, 0)
    _, j = _varint(footer, j)  # metaindex handle
    off, j = _varint(footer, j)
    size, _ = _varint(footer, j)

    def block(o, n):
        if index[o + n] != 0:
            raise ValueError("compressed table block")
        return index[o:o + n]

    for _, handle in _block_entries(block(off, size)):
        o, k = _varint(handle, 0)
        n, _ = _varint(handle, k)
        yield from _block_entries(block(o, n))


def _proto(b: bytes) -> dict:
    """field number -> [values] of a protobuf message (varint and length-delimited fields)."""
    out, i = {}, 0
    while i < len(b):
        tag, i = _varint(b, i)
        f, wt = tag >> 3, tag & 7
        if wt == 0:
            v, i = _varint(b, i)
        elif wt == 2:
            n, i = _varint(b, i)
            v, i = b[i:i + n], i + n
        elif wt == 5:
            v, i = b[i:i + 4], i + 4
        elif wt == 1:
            v, i = b[i:i + 8], i + 8
        else:
            raise ValueError("protobuf wire type")
        out.setdefault(f, []).append(v)
    return out


DTYPES = {1: "<f4", 2: "<f8", 9: "<i8", 3: "<i4"}


def read_bundle(index: bytes, data: bytes) -> dict:
    """name -> array, for the float tensors of a single-shard bundle (BundleEntryProto)."""
    out = {}
    for key, value in _table(index):
        if not key:
            continue  # the BundleHeaderProto
        e = _proto(value)
        dtype = e.get(1, [0])[0]
        if dtype not in DTYPES or e.get(3, [0])[0] != 0:
            continue
        shape = [_proto(d).get(1, [0])[0] for d in _proto(e[2][0]).get(2, [])] if 2 in e else []
        o, n = e.get(4, [0])[0], e.get(5, [0])[0]
        out[key.decode()] = np.frombuffer(data[o:o + n], dtype=DTYPES[dtype]).reshape(shape)
    return out


# ---- the heads -----------------------------------------------------------------------------

def categorical_columns(keras_metadata: bytes) -> list:
    """Columns Autokeras typed "int" (its multi_category_encoding: 3 of B/32's,
    5 of L/14's). Each is formatted as text and looked up in a vocabulary of
    values it saw in training; anything else is index 0. That is an Autokeras
    artefact (a few of 512 / 768 dimensions read as categories), so here each is
    index 0 always: normalised, and folded into the first dense layer's bias.
    On LAION's test set that changes AUC by under 1e-4 (sensitive-eval.py); the
    originals agree exactly on vectors whose such columns no vocabulary holds
    (--check)."""
    meta = keras_metadata.decode("latin-1")
    i = meta.index('"encoding"')
    items = re.findall(r'"(\w+)"', meta[i:meta.index("]", i)])[1:]
    return [k for k, e in enumerate(items) if e != "none"]


def keras_layers(zip_path: Path):
    """[("norm", mean, var, columns) | ("dense", W, b)] from an Autokeras SavedModel zip."""
    with zipfile.ZipFile(zip_path) as z:
        names = z.namelist()
        get = lambda suffix: z.read(next(n for n in names if n.endswith(suffix)))  # noqa: E731
        t = read_bundle(get("variables/variables.index"), get("variables/variables.data-00000-of-00001"))
        cols = categorical_columns(get("keras_metadata.pb"))
    out, i = [], 1  # layer_with_weights-0 is the (empty) categorical encoder
    v = "/.ATTRIBUTES/VARIABLE_VALUE"
    while True:
        k = f"layer_with_weights-{i}/"
        if k + "mean" + v in t:
            out.append(("norm", t[k + "mean" + v], t[k + "variance" + v], cols))
        elif k + "kernel" + v in t:
            out.append(("dense", t[k + "kernel" + v], t[k + "bias" + v]))
        else:
            return out
        i += 1


def torch_layers(pth: Path):
    import torch
    sd = torch.load(str(pth), map_location="cpu", weights_only=True)
    idx = sorted({int(k.split(".")[1]) for k in sd if k.startswith("layers.")})
    # nn.Linear weight is [out][in]; ours is [in][out]
    return [("dense", sd[f"layers.{i}.weight"].numpy().T.copy(), sd[f"layers.{i}.bias"].numpy()) for i in idx]


def build(tower: str, weights: Path):
    """(json spec, flat float32 weights)."""
    raw = torch_layers(weights) if tower == H14 else keras_layers(weights)
    dense_n = sum(1 for r in raw if r[0] == "dense")
    flat, layers, seen, size = [], [], 0, 0

    def put(a):
        nonlocal size
        a = np.ascontiguousarray(a, dtype=np.float32).ravel()
        flat.append(a)
        size += a.size
        return size - a.size

    fold = None
    for r in raw:
        if r[0] == "norm":
            mean, var = r[1].astype(np.float64), r[2].astype(np.float64)
            inv = 1.0 / np.maximum(np.sqrt(var), KERAS_EPS)
            fold = (r[3], (0.0 - mean[r[3]]) * inv[r[3]])  # lookup index 0, normalised
            inv[r[3]] = 0.0
            layers.append({"op": "norm", "n": int(mean.size), "mean": put(mean), "inv_std": put(inv)})
        else:
            seen += 1
            w, b = r[1], r[2].astype(np.float64)
            if fold is not None:
                b = b + fold[1] @ w[fold[0]].astype(np.float64)
                fold = None
            # H/14: no activation between its last two Linear layers (h14_nsfw_model.py)
            relu = seen < dense_n and not (tower == H14 and seen == dense_n - 1)
            layers.append({"op": "dense", "in": int(w.shape[0]), "out": int(w.shape[1]), "relu": relu,
                           "w": put(w), "b": put(b)})
    layers.append({"op": "clamp" if tower == H14 else "sigmoid"})
    if layers[0].get("in", layers[0].get("n")) != DIMS[tower]:
        raise ValueError(f"{weights.name} is not a {tower} head")
    spec = {"tower": tower, "dim": DIMS[tower], "layers": layers, "source": SOURCE + FILES[tower], "licence": "MIT"}
    return spec, np.concatenate(flat)


def forward(spec: dict, w: np.ndarray, x: np.ndarray) -> np.ndarray:
    """The reference: what the app computes for vectors x [n][dim] -> [n] probabilities."""
    x = x.astype(np.float32)
    for l in spec["layers"]:
        if l["op"] == "norm":
            n = l["n"]
            x = (x - w[l["mean"]:l["mean"] + n]) * w[l["inv_std"]:l["inv_std"] + n]
        elif l["op"] == "dense":
            i, o = l["in"], l["out"]
            x = x @ w[l["w"]:l["w"] + i * o].reshape(i, o) + w[l["b"]:l["b"] + o]
            if l["relu"]:
                x = np.maximum(x, 0)
        elif l["op"] == "sigmoid":
            x = 1.0 / (1.0 + np.exp(-x))
        elif l["op"] == "clamp":
            x = np.clip(x, 0.0, 1.0)
    return x[:, 0]


def write(path: Path, spec: dict, w: np.ndarray) -> None:
    j = json.dumps(spec, separators=(",", ":")).encode()
    pad = (-(len(MAGIC) + 4 + len(j))) % 4
    path.write_bytes(MAGIC + struct.pack("<I", len(j)) + j + b"\0" * pad + w.astype("<f4").tobytes())


def read(path: Path):
    b = path.read_bytes()
    if b[:8] != MAGIC:
        raise ValueError("not a head file")
    n = struct.unpack_from("<I", b, 8)[0]
    spec = json.loads(b[12:12 + n])
    o = 12 + n + (-(12 + n)) % 4
    return spec, np.frombuffer(b[o:], dtype="<f4")


def unit(n: int, d: int, seed: int) -> np.ndarray:
    v = np.random.default_rng(seed).standard_normal((n, d)).astype(np.float32)
    return v / np.linalg.norm(v, axis=1, keepdims=True)


def golden_inputs(dim: int) -> np.ndarray:
    """17 fixed unit vectors, v_i[j] = sin(1 + 7 i + 0.37 j), normalised (float64,
    then float32). tests/test_ai_sensitive.cpp makes the same ones, so golden
    numbers travel between this tool, ai-models.json and the C++."""
    i = np.arange(17, dtype=np.float64)[:, None]
    j = np.arange(dim, dtype=np.float64)[None, :]
    v = np.sin(1.0 + 7.0 * i + 0.37 * j)
    return (v / np.linalg.norm(v, axis=1, keepdims=True)).astype(np.float32)


# ---- --check: the originals ---------------------------------------------------------------

def original(tower: str, laion: Path, x: np.ndarray) -> np.ndarray:
    if tower == H14:
        import torch
        import torch.nn as nn
        # h14_nsfw_model.py's H14_NSFW_Detector, as published (dropout off in eval)
        m = nn.Sequential(nn.Linear(1024, 1024), nn.ReLU(), nn.Dropout(0.2), nn.Linear(1024, 2048), nn.ReLU(),
                          nn.Dropout(0.2), nn.Linear(2048, 1024), nn.ReLU(), nn.Dropout(0.2), nn.Linear(1024, 256),
                          nn.ReLU(), nn.Dropout(0.2), nn.Linear(256, 128), nn.ReLU(), nn.Dropout(0.2),
                          nn.Linear(128, 16), nn.Linear(16, 1))
        sd = torch.load(str(laion / FILES[tower]), map_location="cpu", weights_only=True)
        m.load_state_dict({k.removeprefix("layers."): v for k, v in sd.items()})
        m.eval()
        with torch.no_grad():
            # clip-retrieval's predict(): the raw output is the score
            return np.clip(m(torch.from_numpy(x.astype(np.float32))).numpy()[:, 0], 0.0, 1.0)
    import tensorflow as tf
    folder = laion / FILES[tower][:-4]
    if not folder.is_dir():
        zipfile.ZipFile(laion / FILES[tower]).extractall(laion)
    f = tf.saved_model.load(str(folder)).signatures["serving_default"]
    return f(input_1=tf.constant(x.astype(np.float64)))["classification_head_1"].numpy()[:, 0]


def check(laion: Path) -> int:
    bad = 0
    for tower in DIMS:
        spec, w = build(tower, laion / FILES[tower])
        xs = [unit(256, DIMS[tower], 833)]
        test = laion / "nsfw_testset"
        if DIMS[tower] == 768 and test.is_dir():
            xs += [np.load(p, allow_pickle=False) for p in sorted(test.glob("*/img_emb/img_emb_0.npy"))]
        x = np.concatenate([a.astype(np.float32) for a in xs])
        if tower != H14:
            with zipfile.ZipFile(laion / FILES[tower]) as z:
                meta = z.read(next(n for n in z.namelist() if n.endswith("keras_metadata.pb")))
            x[:, categorical_columns(meta)] = 12345.678  # no vocabulary holds it: index 0
        diff = float(np.max(np.abs(forward(spec, w, x) - original(tower, laion, x))))
        ok = diff < GOLDEN_TOL
        bad += not ok
        golden = " ".join(f"{v:.6f}" for v in forward(spec, w, golden_inputs(DIMS[tower])))
        print(f"{tower}: {w.size} floats, max |diff| {diff:.2e} over {len(x)} vectors{'' if ok else '  FAIL'}\n"
              f"  golden {golden}")
    return 1 if bad else 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--weights", type=Path)
    ap.add_argument("--tower", choices=sorted(DIMS))
    ap.add_argument("--out", type=Path)
    ap.add_argument("--expect")
    ap.add_argument("--laion", type=Path)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args(argv)
    if args.check:
        return check(args.laion)
    if not (args.weights and args.tower and args.out):
        ap.error("--weights, --tower and --out")
    spec, w = build(args.tower, args.weights)
    if args.expect:
        want = np.array([float(v) for v in args.expect.split()])
        got = forward(spec, w, golden_inputs(spec["dim"]))
        if want.shape != got.shape or np.max(np.abs(want - got)) > GOLDEN_TOL:
            print(f"{args.tower}: golden mismatch\n  want {want}\n  got  {got}", file=sys.stderr)
            return 1
    write(args.out, spec, w)
    spec2, w2 = read(args.out)
    assert spec2 == spec and np.array_equal(w2, w.astype(np.float32))
    print(f"{args.tower}: {args.out} ({args.out.stat().st_size / 1e6:.2f} MB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
