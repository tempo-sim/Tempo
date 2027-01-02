# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Tempo's gRPC API: setting up the native column's sensors, and reading their streams.

CARLA holds the game thread between ticks, so Tempo answers a call only while CARLA ticks. Calls are made in the
background while the caller ticks the world: see Session.pump in client.py."""
import math
import multiprocessing
import threading

import grpc

import tempo_sim.TempoCore.Empty_pb2 as Empty
import tempo_sim.TempoCore.Time_pb2 as Time
import tempo_sim.TempoSensors.Labels_pb2 as Labels
import tempo_sim.TempoSensors.Sensors_pb2 as Sensors
import tempo_sim.TempoWorld.WorldControl_pb2 as World

import rig

SENSORS, LABELS, WORLD, TIME = ("TempoSensors.SensorService", "TempoSensors.LabelService",
                                "TempoWorld.WorldControlService", "TempoCore.TimeService")
CAMERA, LIDAR = "BenchCamera", "BenchLidar"


class TempoClient:
    """Blocking calls. Make them through Session.pump."""

    def __init__(self, target, timeout=60.0):
        self.timeout = timeout
        self.channel = grpc.insecure_channel(target)

    def method(self, service, name, response_type):
        return self.channel.unary_unary(f"/{service}/{name}", request_serializer=lambda m: m.SerializeToString(),
                                        response_deserializer=response_type.FromString)

    def call(self, service, name, request=None, response_type=Empty.Empty):
        return self.method(service, name, response_type)(request or Empty.Empty(), timeout=self.timeout)

    def sim_time(self):
        return self.call(TIME, "GetSimTime", None, Time.GetSimTimeResponse).sim_time

    def actor_names(self):
        return [a.name for a in self.call(WORLD, "GetAllActors", None, World.GetAllActorsResponse).actors]

    def nearest_actor(self, names, at):
        """Which of these actors stands at a CARLA location. Tempo's y axis points the other way."""
        best = (math.inf, None)
        for name in names:
            try:
                t = self.call(WORLD, "GetActorTransform", World.GetActorTransformRequest(actor=name),
                              World.GetTransformResponse).transform.location
            except grpc.RpcError:
                continue                        # an actor without a transform
            best = min(best, (math.dist((t.x, -t.y, t.z), at), name))
        if best[0] > 2.0:
            raise RuntimeError(f"Tempo doesn't see CARLA's car: the nearest new actor is {best}")
        return best[1]

    def set(self, actor, component, values):
        """Sets {property: World.Value fields}, all at once, as each round trip can take a tick."""
        method = self.method(WORLD, "SetProperty", Empty.Empty)
        pending = {name: method.future(World.SetPropertyRequest(actor=actor, component=component, property=name,
                                                                value=World.Value(**value)), timeout=self.timeout)
                   for name, value in values.items()}
        failed = {name: f.exception().details() for name, f in pending.items() if f.exception() is not None}
        if failed:
            raise RuntimeError(f"couldn't set {failed}")

    def set_up(self, car, pipelined):
        """Adds the rig's camera and lidar to a car, labels the world, and sets how Tempo renders."""
        self.call(LABELS, "LoadLabelTable", Labels.LoadLabelTableRequest(json=rig.label_table()))
        self.call(SENSORS, "SetPipelinedRenderingEnabled", Sensors.SetPipelinedRenderingEnabledRequest(enabled=pipelined))
        rate = {"RateHz": dict(float_value=1.0 / rig.DT)}

        self._add(car, "TempoCamera", CAMERA, rig.CAMERA_AT)
        self.set(car, CAMERA, rate | {
            "SizeXY": dict(int_point_value=World.IntPoint(x=rig.WIDTH, y=rig.HEIGHT)),
            "FOVAngle": dict(float_value=rig.FOV_ACROSS),
            # With no coefficients, this is the equidistant lens.
            "LensParameters.LensModel": dict(enum_value="KannalaBrandt")})
        look = {}
        for name, value in rig.fisheye_look().items():
            look["PostProcessSettings.bOverride_" + name] = dict(bool_value=True)
            look.update(_values("PostProcessSettings." + name, value))
        self.set(car, CAMERA, look)
        self._turn_off_exposure_curves()

        self._add(car, "TempoLidar", LIDAR, rig.LIDAR_AT)
        self.set(car, LIDAR, rate | {
            "HorizontalFOV": dict(float_value=360.0), "VerticalFOV": dict(float_value=rig.LIDAR_FOV),
            "MaxDistance": dict(float_value=rig.LIDAR_RANGE * 100.0),       # centimeters
            "HorizontalBeams": dict(int_value=rig.AZIMUTHS), "VerticalBeams": dict(int_value=rig.CHANNELS),
            # CARLA's lidar doesn't simulate fog in the scene either.
            "bSimulateParticipatingMedia": dict(bool_value=False)})

    def _add(self, car, kind, name, at):
        request = World.AddComponentRequest(component_type=kind, actor=car, name=name)
        request.transform.location.x, request.transform.location.z = at["x"], at["z"]
        given = self.call(WORLD, "AddComponent", request, World.AddComponentResponse).name
        if given != name:
            raise RuntimeError(f"asked for a sensor called {name} and got {given}")

    def _turn_off_exposure_curves(self):
        """CARLA's fisheye has a fixed exposure, which the level's exposure curve doesn't change. Tempo's would take it."""
        flag = "Settings.bOverride_AutoExposureBiasCurve"
        for actor in self.actor_names():
            if not any(word in actor for word in ("PostProcess", "Weather", "Sky")):
                continue
            parts = self.call(WORLD, "GetAllComponents", World.GetAllComponentsRequest(actor=actor),
                              World.GetAllComponentsResponse).components
            for component in [""] + [c.name for c in parts if "PostProcess" in c.name]:
                try:
                    on = self.call(WORLD, "GetProperty", World.GetPropertyRequest(actor=actor, component=component, property=flag),
                                   World.Value).bool_value
                except grpc.RpcError:
                    continue                    # no post-process settings here
                if on:
                    self.set(actor, component, {flag: dict(bool_value=False)})


def _values(name, value):
    """{property: World.Value fields} for one of the profile's settings."""
    if isinstance(value, bool):
        return {name: dict(bool_value=value)}
    if isinstance(value, int):
        return {name: dict(int_value=value)}
    if isinstance(value, float):
        return {name: dict(float_value=value)}
    if isinstance(value, dict) and "r" in value:            # an FLinearColor
        return {f"{name}.{k.upper()}": dict(float_value=float(v)) for k, v in value.items()}
    if isinstance(value, dict):                             # an FVector4
        v = World.Value()
        for k, x in value.items():
            v.struct_value.fields.add(name=k.upper()).value.float_value = float(x)
        return {name: dict(struct_value=v.struct_value)}
    return {name: dict(asset_value=value) if value.startswith("/") else dict(enum_value=value)}


# -- Reading the streams ------------------------------------------------------------------------------

def open_stream(target, output, car):
    """Opens one of the rig's streams with Tempo's Python client, which uses shared memory where it can."""
    import tempo_sim
    import tempo_sim.tempo_sensors as sensors
    host, port = target.rsplit(":", 1)
    tempo_sim.set_server(host, int(port))
    if output == rig.LIDAR:                     # ranges alone: CARLA's has no labels, and intensity only from the range
        return sensors.stream_lidar_scans(owner=car, sensor=LIDAR, exclude_labels=True, exclude_reflectivities=True)
    stream = {rig.COLOR: sensors.stream_color_images, rig.DEPTH: sensors.stream_depth_images, rig.LABELS: sensors.stream_label_images}
    return stream[output](owner=car, sensor=CAMERA)


def measurements(stream):
    """(capture time, [message]) for each measurement. A lidar's scan can come in several messages."""
    parts = []
    for message in stream:
        if parts and parts[0].header.capture_time_s != message.header.capture_time_s:
            parts = []
        parts.append(message)
        if len(parts) == (getattr(message, "scan_count", 1) or 1):
            yield message.header.capture_time_s, parts
            parts = []


def _read(target, output, car, results):
    rig.use_fine_timer()
    try:
        for when, _ in measurements(open_stream(target, output, car)):
            results.put((output, when, None))
        results.put((output, None, "the stream ended"))
    except Exception as e:                      # reported, never swallowed
        results.put((output, None, repr(e)))


class PythonReaders:
    """Reads each stream with Tempo's Python client, in a process of its own so that they don't share one interpreter."""

    def __init__(self, target, car, arrived):
        context = multiprocessing.get_context("spawn")
        self._results, self._stopping = context.Queue(), False
        self._processes = [context.Process(target=_read, args=(target, o, car, self._results), daemon=True) for o in rig.OUTPUTS]
        for process in self._processes:
            process.start()

        def drain():
            for output, when, error in iter(self._results.get, None):
                if not (error and self._stopping):
                    arrived(output, when, error)

        self._thread = threading.Thread(target=drain, daemon=True)
        self._thread.start()

    def stop(self):
        self._stopping = True
        for process in self._processes:
            process.terminate()

    def join(self):
        for process in self._processes:
            process.join(10)
        self._results.put(None)
        self._thread.join(5)


class KeepingReaders:
    """Reads the streams in this process and hands over whole measurements, for looking at rather than timing."""

    def __init__(self, target, car, arrived, keep):
        self._stopping = False

        def read(output):
            try:
                for when, messages in measurements(open_stream(target, output, car)):
                    keep(output, when, messages)
                    arrived(output, when, None)
            except Exception as e:
                if not self._stopping:
                    arrived(output, None, repr(e))

        for output in rig.OUTPUTS:
            threading.Thread(target=read, args=(output,), daemon=True).start()

    def stop(self):
        self._stopping = True                   # the threads end with the process

    def join(self):
        pass
