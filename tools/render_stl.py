#!/usr/bin/env python3
"""Render STL files to PNG images with a transparent background.

Rendering runs offscreen through EGL, so it needs no display. Tested with mesa
libEGL and the swrast driver.

Dependencies: numpy, trimesh, pyrender, pillow.

    python3 -m venv /tmp/enclosure-render
    /tmp/enclosure-render/bin/pip install -r tools/enclosure-render-requirements.txt

Usage:

    /tmp/enclosure-render/bin/python tools/render_stl.py \\
        hardware/ToothBridge/enclosure/*.STL \\
        --outdir hardware/ToothBridge/enclosure/renders

Each STL becomes <stem>.png. The view is fixed: the camera looks at the -Y side
of the model, which is the textured outside face of the enclosure panels. The
longest model axis stays horizontal in the image.
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

os.environ.setdefault("PYOPENGL_PLATFORM", "egl")

import numpy as np
import pyrender
import trimesh
from PIL import Image, ImageFilter

# Camera offset from the model centre, in model space. -Y points at the outside
# face, +Z lifts the camera above the part, -X adds the three-quarter turn.
CAMERA_DIR = np.array([-0.52, -0.72, 0.46])
UP = np.array([1.0, 0.0, 0.0])
FOV_Y = np.deg2rad(28.0)
SUPERSAMPLE = 2
BASE_COLOR = (0.72, 0.73, 0.75)
ASPECT = 0.75  # height / width


class FlatMesh:
    """Triangle soup with per-face normals, so the part reads as hard edges."""

    def __init__(self, path: Path) -> None:
        mesh = trimesh.load(path, force="mesh")
        centre = (mesh.bounds[0] + mesh.bounds[1]) / 2.0
        self.positions = (mesh.triangles - centre).reshape(-1, 3).astype(np.float32)
        self.normals = np.repeat(mesh.face_normals, 3, axis=0).astype(np.float32)
        self.half_extent = (mesh.bounds[1] - centre).astype(np.float64)


def look_at(eye: np.ndarray, target: np.ndarray, up: np.ndarray) -> np.ndarray:
    forward = target - eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, up)
    right /= np.linalg.norm(right)
    true_up = np.cross(right, forward)
    pose = np.eye(4)
    pose[:3, 0] = right
    pose[:3, 1] = true_up
    pose[:3, 2] = -forward
    pose[:3, 3] = eye
    return pose


def light_pose(direction: np.ndarray) -> np.ndarray:
    """Pose for a DirectionalLight, which shines along -Z of its own frame."""
    z = -direction / np.linalg.norm(direction)
    helper = np.array([0.0, 0.0, 1.0])
    if abs(float(np.dot(z, helper))) > 0.95:
        helper = np.array([0.0, 1.0, 0.0])
    x = np.cross(helper, z)
    x /= np.linalg.norm(x)
    y = np.cross(z, x)
    pose = np.eye(4)
    pose[:3, 0] = x
    pose[:3, 1] = y
    pose[:3, 2] = z
    return pose


def camera_forward() -> np.ndarray:
    """Unit vector from the camera towards the model."""
    return -CAMERA_DIR / np.linalg.norm(CAMERA_DIR)


def fit_distance(half_extent: np.ndarray, width: int, height: int) -> float:
    """Smallest eye distance that keeps the model inside the frame."""
    forward = camera_forward()
    right = np.cross(forward, UP)
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)

    tan_y = np.tan(FOV_Y / 2.0)
    tan_x = tan_y * width / height

    distance = 0.0
    for sx in (-1, 1):
        for sy in (-1, 1):
            for sz in (-1, 1):
                corner = half_extent * np.array([sx, sy, sz])
                x = float(np.dot(corner, right))
                y = float(np.dot(corner, up))
                z = float(np.dot(corner, -forward))
                distance = max(
                    distance,
                    z + abs(x) / tan_x,
                    z + abs(y) / tan_y,
                )
    return distance * 1.10


def build_scene(mesh: FlatMesh, distance: float) -> pyrender.Scene:
    scene = pyrender.Scene(bg_color=[0, 0, 0, 0], ambient_light=[0.16, 0.16, 0.18])
    material = pyrender.MetallicRoughnessMaterial(
        baseColorFactor=(*BASE_COLOR, 1.0),
        metallicFactor=0.0,
        roughnessFactor=0.62,
    )
    primitive = pyrender.Primitive(
        positions=mesh.positions,
        normals=mesh.normals,
        material=material,
        mode=pyrender.constants.GLTF.TRIANGLES,
    )
    scene.add(pyrender.Mesh([primitive]))

    eye = -camera_forward() * distance
    scene.add(pyrender.PerspectiveCamera(yfov=FOV_Y), pose=look_at(eye, np.zeros(3), UP))

    key = np.array([0.35, 0.75, -0.55])
    fill = np.array([-0.65, -0.45, -0.30])
    rim = np.array([0.55, -0.55, 0.65])
    for direction, intensity in ((key, 2.0), (fill, 0.6), (rim, 0.5)):
        light = pyrender.DirectionalLight(color=np.ones(3), intensity=intensity)
        scene.add(light, pose=light_pose(direction))
    return scene


def add_drop_shadow(image: Image.Image) -> Image.Image:
    alpha = image.getchannel("A")
    radius = max(2, image.width // 220)
    blur = alpha.filter(ImageFilter.GaussianBlur(radius))
    shadow = Image.new("RGBA", image.size, (0, 0, 0, 0))
    shadow.putalpha(blur.point(lambda v: int(v * 0.28)))
    out = Image.new("RGBA", image.size, (0, 0, 0, 0))
    out.alpha_composite(shadow, (0, max(1, image.height // 90)))
    out.alpha_composite(image)
    return out


def render(path: Path, out_png: Path, width: int) -> None:
    height = int(width * ASPECT)
    mesh = FlatMesh(path)
    distance = fit_distance(mesh.half_extent, width, height)

    renderer = pyrender.OffscreenRenderer(width * SUPERSAMPLE, height * SUPERSAMPLE)
    try:
        color, _ = renderer.render(build_scene(mesh, distance), flags=pyrender.RenderFlags.RGBA)
    finally:
        renderer.delete()

    image = Image.fromarray(color, mode="RGBA").resize((width, height), Image.LANCZOS)
    add_drop_shadow(image).save(out_png, optimize=True)
    print(f"{out_png}  {out_png.stat().st_size / 1024:.0f} KiB")


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("stl", nargs="+", type=Path, help="STL files to render")
    parser.add_argument("--outdir", type=Path, required=True, help="directory for the PNG files")
    parser.add_argument("--width", type=int, default=1600, help="output width in pixels")
    args = parser.parse_args()

    args.outdir.mkdir(parents=True, exist_ok=True)
    for path in args.stl:
        render(path, args.outdir / f"{path.stem}.png", args.width)
    return 0


if __name__ == "__main__":
    sys.exit(main())
