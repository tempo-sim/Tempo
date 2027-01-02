# Copyright Tempo Simulation, LLC. All Rights Reserved

"""What is measured: the sensors, their settings on each side, and the columns that are compared."""
import ctypes
import gzip
import json
import math
import os
import sys
from dataclasses import dataclass

HERE = os.path.dirname(os.path.abspath(__file__))
DT = 0.1                            # seconds of simulation per tick; every sensor captures every tick
COLOR, DEPTH, LABELS, LIDAR = OUTPUTS = ("color", "depth", "labels", "lidar")

# A tall equidistant fisheye: 106.25 degrees across and 170 down.
WIDTH, HEIGHT = 600, 960
FOV_ACROSS = 106.25
# CARLA documents a fisheye's `fov` as horizontal, but applies it to the image's height. An equidistant lens's
# angle is proportional to pixels, so this is the same lens.
FOV_DOWN = FOV_ACROSS * HEIGHT / WIDTH
CAMERA_AT = {"x": 0.8, "z": 1.8}    # meters from the car's origin, forward and up

CHANNELS, AZIMUTHS, LIDAR_FOV, LIDAR_RANGE = 64, 1024, 60.0, 100.0
LIDAR_AT = {"x": 0.0, "z": 2.4}

AHEAD_TICKS = 4                     # how far a client may run ahead of its data, unless it waits for each tick's


@dataclass(frozen=True)
class Column:
    title: str
    server: str                     # "carla" or "tempo": which of the two simulators it runs in
    sensors: str                    # "carla", "bridge" (Tempo's, as CARLA sensors) or "native" (Tempo's gRPC API)
    ahead: bool = True              # the client asks for ticks before the last ones' data has come
    pipelined: bool = False         # Tempo's pipelined rendering, which only its own API offers


COLUMNS = {
    "carla": Column("CARLA", "carla", "carla"),
    "bridge": Column("Tempo, CARLA bridge", "tempo", "bridge"),
    "native": Column("Tempo, native API", "tempo", "native", pipelined=True),
    # The same again, to see what each part of it does.
    "native-unpipelined": Column("Tempo, native API, not pipelined", "tempo", "native"),
    "carla-waiting": Column("CARLA, client waits", "carla", "carla", ahead=False),
    "bridge-waiting": Column("Tempo, CARLA bridge, client waits", "tempo", "bridge", ahead=False),
    "native-waiting": Column("Tempo, native API, not pipelined, client waits", "tempo", "native", ahead=False),
}
MAIN = ("carla", "bridge", "native")


def carla_sensors(column, face_size):
    """{output: (blueprint, mount, {attribute: value})} for a CARLA client."""
    tempo = column.sensors == "bridge"
    camera = {"image_size_x": WIDTH, "image_size_y": HEIGHT, "fov": FOV_DOWN, "camera_model": "equidistant", "fov_mask": False}
    if face_size and not tempo:
        camera["face_size"] = face_size         # pixels along each of the cube faces CARLA renders
    lidar = {
        "channels": CHANNELS, "range": LIDAR_RANGE, "points_per_second": round(CHANNELS * AZIMUTHS / DT),
        "rotation_frequency": 1.0 / DT, "horizontal_fov": 360.0, "upper_fov": LIDAR_FOV / 2, "lower_fov": -LIDAR_FOV / 2,
        "dropoff_general_rate": 0.0, "dropoff_zero_intensity": 0.0, "noise_stddev": 0.0, "ray_backend": "embree"}
    kinds = {COLOR: "rgb", DEPTH: "depth", LABELS: "semantic_segmentation"}
    prefix = "sensor.camera.tempo_" if tempo else "sensor.camera."
    out = {o: (f"{prefix}{kind}_fisheye", CAMERA_AT, camera) for o, kind in kinds.items()}
    out[LIDAR] = ("sensor.lidar.tempo" if tempo else "sensor.lidar.ray_cast", LIDAR_AT, lidar)
    return out


def fisheye_look():
    """{property: value}: the look of CARLA's color fisheye, for Tempo's native camera. TempoCarlaBridge does the same.

    It is CARLA's AutomotiveHDR profile with its manual exposure given as an auto exposure range of that one brightness,
    because Tempo's stitched cameras have no manual exposure."""
    with open(os.path.join(HERE, "data", "AutomotiveHDR.json")) as f:
        settings = json.load(f)["settings"]
    out = {}
    for flag, on in settings.items():
        name = flag.removeprefix("bOverride_")
        key = name[:1].lower() + name[1:]       # as Unreal writes JSON
        # CARLA's project renders without ray tracing, so those settings do nothing.
        if not on or name == flag or key not in settings or name.startswith("RayTracing"):
            continue
        value = settings[key]
        if name == "LumenMaxReflectionBounces":
            value = int(value)
        elif isinstance(value, (int, float)) and not isinstance(value, bool):
            value = float(value)
        out[name] = value
    ev100 = math.log2(out["DepthOfFieldFstop"] ** 2 * out["CameraShutterSpeed"] * 100.0 / out["CameraISO"])
    out.update(AutoExposureMethod="AEM_Histogram", AutoExposureMinBrightness=ev100, AutoExposureMaxBrightness=ev100,
               AutoExposureBias=0.0, VignetteIntensity=0.0, DepthOfFieldVignetteSize=0.0)
    del out["AutoExposureBiasCurve"]
    return out


# CARLA's classes (ObjectLabel.h), in the order of their IDs from 1. Its tagger writes them on components as tags.
CARLA_CLASSES = (
    "Roads", "Sidewalks", "Buildings", "Walls", "Fences", "Poles", "TrafficLight", "TrafficSigns", "Vegetation", "Terrain",
    "Sky", "Pedestrians", "Rider", "Car", "Truck", "Bus", "Train", "Motorcycle", "Bicycle", "Static", "Dynamic", "Other",
    "Water", "RoadLines", "Ground", "Bridge", "RailTrack", "GuardRail", "Rock")


def label_table():
    """Tempo's label table with CARLA's classes and IDs, as TempoCarlaBridge makes it."""
    table = [{"Name": "NoLabel", "Label": 0}]
    table += [{"Name": name, "Label": i, "ComponentTags": [name]} for i, name in enumerate(CARLA_CLASSES, 1)]
    table += [{"Name": "Unclassified", "Label": len(CARLA_CLASSES) + 1, "ActorTypes": ["/Script/Engine.Actor"]}]
    return json.dumps(table)


def load_route(path=None):
    """{"cars": [blueprint id], "poses": [tick][car] = [x, y, z, pitch, yaw, roll]}. The first car carries the sensors."""
    with gzip.open(path or os.path.join(HERE, "data", "route.json.gz"), "rt") as f:
        return json.load(f)


def use_fine_timer():
    """Windows rounds short sleeps up to 15.6 ms unless a process asks otherwise. CARLA's client polls for the end of a
    tick with short sleeps, so without this every tick would take at least 16 ms, in every column."""
    if sys.platform == "win32":
        ctypes.WinDLL("winmm").timeBeginPeriod(1)
