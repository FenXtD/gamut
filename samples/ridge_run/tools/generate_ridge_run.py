#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Builds the Ridge Run sample from a fresh Gamut 3D template project.

    gamut new /tmp/ridge_template --template 3d
    gamut check /tmp/ridge_template
    python3 samples/ridge_run/tools/generate_ridge_run.py /tmp/ridge_template samples/ridge_run [path/to/gamut]

Copies the template's art (the Mannequin M starter character and its locomotion controller, the
grass and rock textures, the sky, the impact sound, the HUD script and strings) with their .meta
files so asset UUIDs stay stable. Reuses the template's camera, sun, environment, player, HUD and
brazier fire, makes the highland terrain with `gamut terrain` from tools/terrain_ops.json, and
writes the beacons, scenes/main.vscene, scenes/autoplay.vscene and gamut.project. The
hand-written scripts in assets/scripts (other than the template's hud.luau) are left alone.
UUIDs are derived from names (uuid5), so regenerating gives identical files.
"""
import copy
import json
import shutil
import subprocess
import sys
import uuid
from pathlib import Path

NS = uuid.UUID("6a0d3f9e-51b7-4c4e-8f43-2b9d7e0c5a21")
TERRAIN_PATH = "terrain/highlands.vterrain"
TERRAIN_SIZE = (160, 40, 160)
# The beacons' (x, z); tools/terrain_ops.json raises a hill under each one, and
# assets/scripts/ridge.luau lists them in the same order.
BEACONS = [(30, -22), (-36, -40), (-52, 24), (12, 52), (56, 34)]
# CC0 starter textures the 3D template writes (engine/project/src/starter_materials.cpp).
GRASS_COLOR = "89bf7840-f653-4a02-8a4b-5d25f024f8ad"
GRASS_NORMAL = "85c17507-08f7-4d5c-95db-8b077e147c6f"
ROCK_COLOR = "f8c194c6-3aa4-465d-a97a-63cb67181eed"
ROCK_NORMAL = "86df8765-b674-45ea-9073-8ee93a3cd2df"
COPY = ["models/characters", "anim", "audio", "localization", "textures/sky",
        "textures/starter/grass_color.jpg", "textures/starter/grass_normal.jpg",
        "textures/starter/rock_color.jpg", "textures/starter/rock_normal.jpg", "scripts/hud.luau"]


def uid(name):
    return str(uuid.uuid5(NS, name))


def transform(pos=(0, 0, 0), scale=(1, 1, 1), rot=(0, 0, 0, 1)):
    return {"position": list(pos), "rotation": list(rot), "scale": list(scale)}


def copy_asset(src, dst, rel):
    s, d = src / "assets" / rel, dst / "assets" / rel
    d.parent.mkdir(parents=True, exist_ok=True)
    if s.is_dir():
        shutil.copytree(s, d, dirs_exist_ok=True)
    else:
        shutil.copy2(s, d)
        shutil.copy2(s.with_name(s.name + ".meta"), d.with_name(d.name + ".meta"))


def descendants(entities, root_uuid):
    keep, frontier = [], {root_uuid}
    while frontier:
        nxt = set()
        for e in entities:
            if e.get("parent") in frontier:
                keep.append(e)
                nxt.add(e["uuid"])
        frontier = nxt
    return keep


def ui_text(template, name, parent, text, anchor, pivot, pos, size, font, visible=True, bold=True):
    e = copy.deepcopy(template)
    e["uuid"], e["name"], e["parent"] = uid(name), name, parent
    c = e["components"]
    c["UiRect"].update({"anchor_min": anchor, "anchor_max": anchor, "pivot": pivot, "position": pos, "size": size,
                        "visible": visible})
    c["UiText"].update({"text": text, "font_size": font, "bold": bold})
    return e


MM_CLIPS = "Idle,Idle_Shift,Walk,Walk_Start,Walk_Stop,Run,Run_Start,Run_Stop,Sprint"


def net_identity(player_template=False, replicate_transform=False):
    # Beacons and the rules entity replicate network variables only: every machine places
    # beacons on the terrain itself, so their transforms need not travel.
    return {"player_template": player_template, "replicate_transform": replicate_transform,
            "relevancy_radius": 0, "priority": 1}


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    gamut = sys.argv[3] if len(sys.argv) > 3 else "gamut"
    dst.mkdir(parents=True, exist_ok=True)
    project = json.loads((src / "gamut.project").read_text())
    project["name"] = "Ridge Run"
    project.pop("template", None)
    project["script_api"] = "1.8"  # hiker.luau reads entity:motion_matching() (ADR-1360)
    (dst / "gamut.project").write_text(json.dumps(project, indent=2) + "\n")
    for rel in COPY:
        copy_asset(src, dst, rel)
    scene = json.loads((src / "scenes/main.vscene").read_text())
    ents = scene["entities"]
    by_name = {e["name"]: e for e in ents if not e.get("parent")}

    # The terrain asset, from the recipe next to this script, with a stable id.
    ops = Path(__file__).with_name("terrain_ops.json")
    subprocess.run([gamut, "terrain", str(dst), "--out", "assets/" + TERRAIN_PATH, "--resolution", "129",
                    "--size", ",".join(str(v) for v in TERRAIN_SIZE), "--seed", "11", "--frequency", "2.5",
                    "--base", "0.08", "--amplitude", "0.22", "--ops", str(ops)], check=True)
    terrain_id = uid("terrain")
    (dst / "assets" / (TERRAIN_PATH + ".meta")).write_text(json.dumps(
        {"gamut_meta": 1, "uuid": terrain_id, "importer": "", "settings": {}}, indent=2) + "\n")

    out = []
    for keep in ["Main Camera", "Sun", "Environment"]:
        out.append(copy.deepcopy(by_name[keep]))
    cam = out[0]
    cam["components"]["Script"] = {"script": "scripts/hill_camera.luau", "enabled": True, "properties": {}}
    cam["components"]["Transform"]["position"] = [0, 14, 16]
    sun = out[1]["components"]["Light"]
    sun["intensity"] = 4.5
    env = out[2]["components"]["Environment"]
    env.update({"fog": "exponential_squared", "fog_density": 0.006, "shadow_distance": 60})

    out.append({"uuid": uid("Highlands"), "name": "Highlands", "components": {
        "Terrain": {"data": terrain_id, "size": list(TERRAIN_SIZE),
                    "layer0_texture": GRASS_COLOR, "layer0_normal": GRASS_NORMAL, "layer0_tint": [0.85, 0.95, 0.8, 1],
                    "layer0_tiling": 48, "layer0_hex": True,
                    "layer1_texture": ROCK_COLOR, "layer1_normal": ROCK_NORMAL, "layer1_tint": [1, 1, 1, 1],
                    "layer1_tiling": 32, "layer1_projection": True},
        "Transform": transform()}})
    out.append({"uuid": uid("Tree Foliage"), "name": "Tree Foliage", "parent": uid("Highlands"), "components": {
        "Foliage": {"layer": 0, "min_weight": 0.5, "density": 0.012, "min_scale": 0.7, "max_scale": 1.15, "max_slope": 28,
                    "offset": -0.1, "draw_distance": 300, "fade_distance": 40, "impostor_distance": 60,
                    "max_instances": 4000, "min_distance": 0.5, "seed": 5},
        "Tree": {"kind": "branched", "single_mesh": True},
        "Transform": transform()}})

    fire = by_name["Fire"]
    for i, (x, z) in enumerate(BEACONS, 1):
        b = f"Beacon {i}"
        out.append({"uuid": uid(b), "name": b, "components": {
            "MeshRenderer": {"primitive": "cylinder", "base_color": [0.2, 0.18, 0.16, 1], "metallic": 1, "roughness": 0.5,
                             "cast_shadows": True, "visible": True},
            "NetworkIdentity": net_identity(),
            "Transform": transform((x, 0, z), (0.9, 1.2, 0.9))}})
        flame = copy.deepcopy(fire)
        flame.update({"uuid": uid(b + " Flame"), "name": "Flame", "parent": uid(b)})
        flame["components"]["ParticleEmitter"]["emitting"] = False
        flame["components"]["Transform"] = transform((0, 0.7, 0), (1.1, 0.9, 1.1))
        out.append(flame)
        out.append({"uuid": uid(b + " Glow"), "name": "Glow", "parent": uid(b), "components": {
            "Light": {"type": "point", "color": [1, 0.62, 0.3, 1], "intensity": 0, "range": 14, "shadows": False},
            "Transform": transform((0, 1.6, 0))}})

    player = copy.deepcopy(by_name["Player"])
    player["components"]["Script"] = {"script": "scripts/hiker.luau", "enabled": True, "properties": {}}
    # Just above the flattened valley floor (0.235 of the 40 m height range); the hiker script
    # drops onto terrain.height at start. A player template, so a server spawns one per client.
    player["components"]["Transform"]["position"] = [0, 9.6, 0]
    player["components"]["NetworkIdentity"] = net_identity(player_template=True, replicate_transform=True)
    out.append(player)
    body = copy.deepcopy(descendants(ents, player["uuid"]))
    for e in body:
        if e["name"] == "Robot":
            # Motion matching picks the locomotion frames on the ground (ADR-1360); the hiker
            # script hands the body back to its animation controller for jumps and falls.
            e["components"]["MotionMatching"] = {
                "enabled": True, "clips": MM_CLIPS, "follow_movement": True, "face_movement": True,
                "search_interval": 0.1, "transition": 0.25, "trajectory_halflife": 0.2,
                "pose_weight": 1.0, "trajectory_weight": 1.5, "switch_cost": 0.05, "speed_warp": True}
    out.extend(body)

    out.append({"uuid": uid("Ridge"), "name": "Ridge", "components": {
        "Script": {"script": "scripts/ridge.luau", "enabled": True, "properties": {}},
        "NetworkIdentity": net_identity(), "Transform": transform()}})

    hud = copy.deepcopy(by_name["HUD"])
    hud["components"]["Script"]["properties"] = {}
    out.append(hud)
    hud_children = copy.deepcopy(descendants(ents, hud["uuid"]))
    for e in hud_children:
        if e["name"] == "Controls Text":
            e["components"]["UiText"]["text"] = ("WASD, arrows or left stick   walk\nShift or left stick   sprint\n"
                                                 "Space or A button   jump\nWalk up to a beacon to light it\n"
                                                 "F5 / F9 or LB / RB   quick save / load\nH or View button   show / hide this panel")
    out.extend(hud_children)
    toast = next(e for e in hud_children if e["name"] == "Save Status")
    out.append(ui_text(toast, "Status Text", hud["uuid"], "Beacons 0 / 5", [0, 0], [0, 0], [24, 24], [520, 52], 24))
    out.append(ui_text(toast, "Banner", hud["uuid"], "Ridge Run", [0.5, 1], [0.5, 1], [0, -110], [620, 80], 34))

    for e in out:
        e["components"].pop("PrefabInstance", None)
    main_scene = {"format": scene["format"], "version": scene["version"], "name": "Ridge Run", "entities": out}
    (dst / "scenes").mkdir(parents=True, exist_ok=True)
    (dst / "scenes/main.vscene").write_text(json.dumps(main_scene, indent=2) + "\n")
    auto = copy.deepcopy(main_scene)
    auto["name"] = "Ridge Run (autoplay)"
    for e in auto["entities"]:
        if e["name"] == "Player":
            e["components"]["Script"]["properties"] = {"autopilot": True}
    (dst / "scenes/autoplay.vscene").write_text(json.dumps(auto, indent=2) + "\n")



if __name__ == "__main__":
    main()
