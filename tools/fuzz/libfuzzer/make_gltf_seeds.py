#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Writes the stored glTF corpus of gltf_libfuzzer (ADR-2497) into the directory given as argv[1].

robot.gltf is tests/fixtures/robot.gltf (skinned, animated, embedded buffers); robot.glb is the
same model as a binary .glb; triangle.gltf is the smallest textured model (one triangle, a PBR
material with KHR_texture_transform, a 2x2 PNG and a sampler, all embedded as data URIs), and
triangle.glb holds it in a GLB binary chunk. The outputs are deterministic. Run by
tools/fuzz/libfuzzer.sh --seeds.
"""
import base64
import json
import pathlib
import struct
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[3]


def png_2x2() -> bytes:
    raw = b"".join(b"\x00" + bytes(px) for px in ([255, 0, 0, 255, 0, 255, 0, 128], [0, 0, 255, 255, 255, 255, 255, 0]))

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0)) + \
        chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


def triangle() -> dict:
    pos = struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 1, 0)
    nrm = struct.pack("<9f", 0, 0, 1, 0, 0, 1, 0, 0, 1)
    uv = struct.pack("<6f", 0, 0, 1, 0, 0, 1)
    idx = struct.pack("<3H", 0, 1, 2) + b"\x00\x00"
    buf = pos + nrm + uv + idx
    uri = "data:application/octet-stream;base64," + base64.b64encode(buf).decode()
    img = "data:image/png;base64," + base64.b64encode(png_2x2()).decode()
    return {
        "asset": {"version": "2.0", "generator": "Gamut fuzz seed"},
        "extensionsUsed": ["KHR_texture_transform"],
        "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "Tri", "mesh": 0, "translation": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 2, 1]}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
        "materials": [{"name": "Red", "alphaMode": "BLEND", "doubleSided": True,
                       "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1], "metallicFactor": 0.5, "roughnessFactor": 0.5,
                                                "baseColorTexture": {"index": 0, "extensions": {"KHR_texture_transform": {
                                                    "offset": [0.5, 0], "rotation": 0.3, "scale": [2, 2]}}}}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 33071}],
        "images": [{"uri": img}],
        "buffers": [{"byteLength": len(buf), "uri": uri}],
        "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                        {"buffer": 0, "byteOffset": 72, "byteLength": 24}, {"buffer": 0, "byteOffset": 96, "byteLength": 6}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
                      {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
                      {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
                      {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"}],
    }


def to_glb(doc: dict) -> bytes:
    """Moves every data-URI buffer into one GLB binary chunk (images stay data URIs)."""
    doc = json.loads(json.dumps(doc))
    blob = b""
    starts = []
    for b in doc["buffers"]:
        data = base64.b64decode(b["uri"].split(",", 1)[1])
        starts.append(len(blob))
        blob += data + b"\x00" * (-len(data) % 4)
    for v in doc["bufferViews"]:
        v["byteOffset"] = v.get("byteOffset", 0) + starts[v["buffer"]]
        v["buffer"] = 0
    doc["buffers"] = [{"byteLength": len(blob)}]
    js = json.dumps(doc, separators=(",", ":")).encode()
    js += b" " * (-len(js) % 4)
    body = struct.pack("<II", len(js), 0x4E4F534A) + js + struct.pack("<II", len(blob), 0x004E4942) + blob
    return struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body


def main() -> int:
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    robot = json.loads((ROOT / "tests/fixtures/robot.gltf").read_text())
    tri = triangle()
    (out / "robot.gltf").write_bytes((ROOT / "tests/fixtures/robot.gltf").read_bytes())
    (out / "robot.glb").write_bytes(to_glb(robot))
    (out / "triangle.gltf").write_text(json.dumps(tri, separators=(",", ":")))
    (out / "triangle.glb").write_bytes(to_glb(tri))
    return 0


if __name__ == "__main__":
    sys.exit(main())
