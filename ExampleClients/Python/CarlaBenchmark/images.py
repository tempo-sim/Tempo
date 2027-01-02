# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Images and point clouds of one tick from each column, to check that the columns show the same thing."""
import os

import numpy as np
from PIL import Image

import rig


def decode_carla(output, data):
    raw = data.raw_data
    if output == rig.LIDAR:
        points = np.frombuffer(raw, np.float32).reshape(-1, 4)[:, :3].copy()
        points[:, 1] *= -1                      # to right-handed
        return points
    bgra = np.frombuffer(raw, np.uint8).reshape(data.height, data.width, 4)
    if output == rig.DEPTH:
        b, g, r = (bgra[..., i].astype(np.float64) for i in range(3))
        return ((r + g * 256 + b * 65536) / (256 ** 3 - 1) * 1000.0).astype(np.float32)
    return bgra[..., 2].copy() if output == rig.LABELS else bgra[..., 2::-1].copy()


def decode_tempo(output, messages):
    if output == rig.LIDAR:
        d, azimuth, elevation = (np.concatenate([np.frombuffer(getattr(m, field), np.float32) for m in messages])
                                 for field in ("distances_m", "azimuths_rad", "elevations_rad"))
        hit = d > 0
        d, azimuth, elevation = d[hit], azimuth[hit], elevation[hit]
        return np.stack([d * np.cos(elevation) * np.cos(azimuth), d * np.cos(elevation) * np.sin(azimuth), d * np.sin(elevation)], 1)
    m = messages[-1]
    if output == rig.DEPTH:
        return np.frombuffer(m.depths_m, np.float32).reshape(m.height_px, m.width_px)
    image = np.frombuffer(m.data, np.uint8).reshape(m.height_px, m.width_px, -1)
    if output == rig.LABELS:                    # where nothing is drawn, Tempo gives 0 and CARLA its sky's class
        return np.where(image[..., 0] == 0, rig.CARLA_CLASSES.index("Sky") + 1, image[..., 0]).astype(np.uint8)
    return image[..., ::-1] if m.encoding == 1 else image       # 1 is BGR


def save(folder, data, tempo):
    os.makedirs(folder, exist_ok=True)
    decoded = {o: (decode_tempo if tempo else decode_carla)(o, d) for o, d in data.items()}
    np.savez_compressed(os.path.join(folder, "data.npz"), **decoded)
    for output, image in decoded.items():
        if output == rig.LIDAR:
            with open(os.path.join(folder, "lidar.ply"), "wb") as f:
                f.write((f"ply\nformat binary_little_endian 1.0\nelement vertex {len(image)}\n"
                         "property float x\nproperty float y\nproperty float z\nend_header\n").encode())
                f.write(image.astype("<f4").tobytes())
        else:
            Image.fromarray(_shown(output, image)).save(os.path.join(folder, output + ".png"))


def _shown(output, image):
    if output == rig.DEPTH:                     # brighter is farther, on a log scale to 1000 m
        return (np.clip(np.log1p(image) / np.log(1001.0), 0, 1) * 255).astype(np.uint8)
    if output == rig.LABELS:
        colors = np.random.default_rng(1).integers(40, 256, (256, 3), np.uint8)
        colors[0] = 0
        return colors[image]
    return np.ascontiguousarray(image)


def compare(out, columns):
    """Prints how close each column is to the first, and saves them side by side."""
    data = {c: dict(np.load(os.path.join(out, c, "data.npz"))) for c in columns}
    first = data[columns[0]]
    sheet = [np.concatenate([np.asarray(Image.open(os.path.join(out, c, o + ".png")).convert("RGB")) for c in columns], 1)
             for o in (rig.COLOR, rig.DEPTH, rig.LABELS)]
    Image.fromarray(np.concatenate(sheet)).save(os.path.join(out, "side_by_side.png"))
    print(f"{'':16s}{'brightness':>12s}{'depth within 5%':>18s}{'same label':>12s}{'lidar points':>14s}")
    near = (first[rig.DEPTH] > 1) & (first[rig.DEPTH] < 100)
    for c, d in data.items():
        depth = (np.abs(d[rig.DEPTH][near] / first[rig.DEPTH][near] - 1) < 0.05).mean()
        labels = (d[rig.LABELS] == first[rig.LABELS]).mean()
        print(f"{c:16s}{d[rig.COLOR].mean():12.1f}{depth:18.1%}{labels:12.1%}{len(d[rig.LIDAR]):14d}")
    print(f"Depth and labels are against {columns[0]}. Images: {os.path.join(out, 'side_by_side.png')}")
