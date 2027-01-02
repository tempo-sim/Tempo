# Copyright Tempo Simulation, LLC. All Rights Reserved

"""One run of one column, against a simulator that carla_benchmark.py has started. Writes a JSON file, or images with --snapshot.

Every car is put where the recorded drive has it, tick by tick and without physics, so that every run renders the same scenes."""
import argparse
import json
import math
import statistics
import subprocess
import threading
import time
import traceback
from collections import Counter

import carla

import rig

WARM_UP_TICKS, LEAD_IN_TICKS = 100, 40
TIMEOUT = 20.0                      # seconds to wait for a tick's data


class Arrivals:
    """When each tick's data arrived, by output. Ticks are numbered as their own side numbers them."""

    def __init__(self):
        self.changed = threading.Condition()
        self.at = {o: {} for o in rig.OUTPUTS}
        self.order = {o: [] for o in rig.OUTPUTS}
        self.errors = []

    def add(self, output, tick, error=None):
        now = time.perf_counter()
        with self.changed:
            if error:
                self.errors.append(f"{output}: {error}")
            else:
                self.at[output].setdefault(tick, now)
                self.order[output].append(tick)
            self.changed.notify_all()

    def check(self):
        if self.errors:
            raise RuntimeError("a sensor failed: " + "; ".join(self.errors))

    def newest(self):
        """The newest tick that every output has reached, or None."""
        with self.changed:
            return min(max(o) for o in self.order.values()) if all(self.order.values()) else None

    def wait(self, tick):
        """Waits until every output has reached a tick."""
        def late():
            return [o for o, ticks in self.order.items() if not ticks or max(ticks[-8:]) < tick]
        with self.changed:
            self.changed.wait_for(lambda: self.errors or not late(), TIMEOUT)
            self.check()
            if late():
                raise RuntimeError(f"no data from {late()} for tick {tick} within {TIMEOUT:.0f} s")


class GpuSampler:
    """GPU 0's load and lowest clocks, from nvidia-smi where there is one."""

    def __init__(self):
        self.rows, self.process = [], None
        try:
            self.process = subprocess.Popen(
                ["nvidia-smi", "--id=0", "--query-gpu=utilization.gpu,clocks.gr,clocks.mem", "--format=csv,noheader,nounits", "-lms", "500"],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        except OSError:
            return
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.process.stdout:
            try:
                self.rows.append([float(v) for v in line.split(",")])
            except ValueError:
                pass

    def stop(self):
        if self.process:
            self.process.terminate()
        rows = self.rows[1:]                    # the first is from before the run
        return {"gpu_percent": statistics.mean(r[0] for r in rows) if rows else None,
                "lowest_gpu_clocks_mhz": [min(r[i] for r in rows) for i in (1, 2)] if rows else None}


class Session:
    """A synchronous CARLA world with the route's cars in it."""

    def __init__(self, args, column):
        rig.use_fine_timer()
        self.args, self.column = args, column
        self.client = carla.Client("127.0.0.1", args.port)
        self.client.set_timeout(120.0)
        self.world = self.client.get_world()
        self.route = rig.load_route(args.route)
        self.cars, self.sensors, self.readers, self.tempo = [], [], None, None
        self.arrivals, self.kept = Arrivals(), {}
        self.offset, self.driving, self.route_tick = 0.0, False, 0

    def __enter__(self):
        self.original, settings = self.world.get_settings(), self.world.get_settings()
        settings.synchronous_mode, settings.fixed_delta_seconds = True, rig.DT
        settings.substepping, settings.max_substep_delta_time, settings.max_substeps = True, 0.01, 10
        self.world.apply_settings(settings)
        self.world.set_weather(carla.WeatherParameters.ClearNoon)
        return self

    def __exit__(self, *_):
        try:
            if self.readers:
                self.readers.stop()
                for _ in range(3):              # Tempo sees that the streams are closed while it ticks
                    self.world.tick()
                self.readers.join()
            for sensor in self.sensors:
                sensor.stop()
                sensor.destroy()
            for car in self.cars:
                car.destroy()
        finally:
            self.world.apply_settings(self.original)        # left synchronous, the simulator waits forever

    def place_cars(self):
        poses = self.route["poses"][min(self.route_tick, len(self.route["poses"]) - 1)]
        self.client.apply_batch_sync([carla.command.ApplyTransform(car.id, carla.Transform(carla.Location(*p[:3]), carla.Rotation(*p[3:])))
                                      for car, p in zip(self.cars, poses)], False)

    def tick(self):
        """Ticks the world, along the route once driving. Returns the tick's number, as its data is numbered."""
        if self.driving:
            self.place_cars()
            self.route_tick += 1
        frame = self.world.tick()
        self.snapshot = self.world.get_snapshot()
        if self.tempo:
            return round((self.snapshot.timestamp.elapsed_seconds + self.offset) / rig.DT)
        return frame

    def off_route(self, snapshot, route_tick):
        """How far any car was from where the route has it in a tick, in meters."""
        places = [snapshot.find(car.id).get_transform().location for car in self.cars]
        return max(math.dist((at.x, at.y, at.z), p[:3]) for at, p in zip(places, self.route["poses"][route_tick]))

    def pump(self, function, *args):
        """Calls Tempo while ticking CARLA, which is the only time Tempo answers."""
        box = {}

        def work():
            try:
                box["result"] = function(*args)
            except BaseException as e:
                box["error"] = e

        thread = threading.Thread(target=work, daemon=True)
        thread.start()
        while thread.is_alive():
            self.tick()
            thread.join(0.05)
        if "error" in box:
            raise box["error"]
        return box["result"]

    def spawn_cars(self):
        before = set()
        if self.column.sensors == "native":
            from tempo_link import TempoClient  # the other columns don't need tempo_sim
            self.tempo = TempoClient(self.args.tempo)
            try:
                before = set(self.pump(self.tempo.actor_names))
            except Exception as e:
                raise RuntimeError(f"no answer from Tempo at {self.args.tempo}. Was this CARLA built with Tempo? ({e})") from e
        library = self.world.get_blueprint_library()
        for i, (kind, p) in enumerate(zip(self.route["cars"], self.route["poses"][0])):
            # A little above the road, so that nothing is in the way. place_cars puts it down.
            at = carla.Transform(carla.Location(p[0], p[1], p[2] + 0.5), carla.Rotation(yaw=p[4]))
            car = self.world.try_spawn_actor(library.find(kind), at)
            if car is None:
                raise RuntimeError(f"no room for car {i}, a {kind}. Was the route recorded in this map?")
            car.set_simulate_physics(False)
            self.cars.append(car)
            if i == 0 and self.tempo:
                self.tick()
                # Each car comes with an AI controller above it, which must not get the sensors.
                new = [n for n in self.pump(self.tempo.actor_names) if n not in before and "Controller" not in n]
                place = car.get_location()
                self.car_in_tempo = self.pump(self.tempo.nearest_actor, new, (place.x, place.y, place.z))
        for light in self.world.get_actors().filter("traffic.traffic_light*"):
            light.set_state(carla.TrafficLightState.Green)
        self.world.freeze_all_traffic_lights(True)
        self.place_cars()

    def keep(self, output, tick, data):
        """Keeps the last few ticks' data, for a snapshot."""
        self.kept[output, tick] = data
        self.kept.pop((output, tick - 12), None)

    def add_sensors(self):
        if self.column.sensors == "native":
            self.pump(self.tempo.set_up, self.car_in_tempo, self.column.pipelined)
            self.offset = self.clock_offset()
            self.start_readers()
            return
        for output, (blueprint_id, at, attributes) in rig.carla_sensors(self.column, self.args.face_size).items():
            blueprint = self.world.get_blueprint_library().find(blueprint_id)
            for name, value in attributes.items():
                if not blueprint.has_attribute(name):
                    raise RuntimeError(f"{blueprint_id} has no attribute {name}: another version of CARLA?")
                blueprint.set_attribute(name, str(value))
            sensor = self.world.spawn_actor(blueprint, carla.Transform(carla.Location(**at)), attach_to=self.cars[0])
            self.sensors.append(sensor)

            def listen(data, output=output):
                if self.args.snapshot:
                    self.keep(output, data.frame, data)
                self.arrivals.add(output, data.frame)
            sensor.listen(listen)

    def start_readers(self):
        import tempo_link

        def number(when):
            return round(when / rig.DT)

        def arrived(output, when, error):
            self.arrivals.add(output, None if error else number(when), error)

        if self.args.snapshot:
            self.readers = tempo_link.KeepingReaders(self.args.tempo, self.car_in_tempo, arrived,
                                                     lambda output, when, data: self.keep(output, number(when), data))
        else:
            self.readers = tempo_link.PythonReaders(self.args.tempo, self.car_in_tempo, arrived)

    def clock_offset(self):
        """Tempo stamps data with the world's time, and CARLA's snapshots have the episode's. Their difference."""
        offsets = []
        for _ in range(5):
            when = self.pump(self.tempo.sim_time)
            offsets.append(round((when - self.snapshot.timestamp.elapsed_seconds) / rig.DT, 1))
        common, votes = Counter(offsets).most_common(1)[0]
        if votes < 4:
            raise RuntimeError(f"couldn't line up Tempo's clock with CARLA's: {offsets} ticks apart")
        return common * rig.DT

    def warm_up(self):
        """Ticks until everything arrives, and then some: shaders compile and the level streams in here."""
        deadline = time.monotonic() + 600.0
        while self.arrivals.newest() is None:
            self.tick()
            time.sleep(0.02)
            self.arrivals.check()
            if time.monotonic() > deadline:
                raise RuntimeError(f"nothing arrived from {[o for o, t in self.arrivals.order.items() if not t]}")
        for _ in range(WARM_UP_TICKS):
            self.tick()

    def lag(self):
        """How many ticks behind the data is when the GPU has plenty of time: 0, or 1 where a side sends a tick's data as
        the next tick starts. A waiting client waits for what can have come."""
        worst = 0
        for _ in range(5):
            tick = self.tick()
            time.sleep(0.3)
            worst = max(worst, tick - self.arrivals.newest())
        if worst > (rig.AHEAD_TICKS if self.column.pipelined else 1):
            raise RuntimeError(f"data is {worst} ticks behind. If this is Tempo, its TimeMode has to be FixedStep: see docs/guides/carla-benchmark.md")
        return worst

    def prepare(self):
        """Everything up to the first timed tick. Returns how far behind a tick its data is, and is allowed to be."""
        self.spawn_cars()
        self.add_sensors()
        self.warm_up()
        lag = self.lag()
        slack = rig.AHEAD_TICKS if self.column.ahead else lag
        self.driving = True
        for _ in range(LEAD_IN_TICKS):
            self.arrivals.wait(self.tick() - slack)
        return lag, slack


def time_it(session, seconds):
    lag, slack = session.prepare()
    arrivals, gpu, asked, driven = session.arrivals, GpuSampler(), {}, []
    start = time.perf_counter()
    while time.perf_counter() - start < seconds:
        now = time.perf_counter()
        tick = session.tick()
        asked[tick] = now - start
        driven.append((session.snapshot, session.route_tick - 1))
        arrivals.wait(tick - slack)
    result = gpu.stop()
    for _ in range(slack):                      # the last ticks' data is still on its way
        arrivals.wait(session.tick() - slack)
    missing = {o: n for o in rig.OUTPUTS if (n := sum(t not in arrivals.at[o] for t in asked))}
    if missing:
        raise RuntimeError(f"ticks without data: {missing}")
    if any(ticks != sorted(set(ticks)) for ticks in arrivals.order.values()):
        raise RuntimeError("data came twice, or out of order")
    if session.route_tick > len(session.route["poses"]):
        raise RuntimeError("the run was longer than the route: use fewer --seconds")
    by_output = {o: [round(arrivals.at[o][t] - start, 5) for t in asked] for o in rig.OUTPUTS}
    arrived = [max(times) for times in zip(*by_output.values())]
    result.update(
        ticks=len(asked), ms_per_tick=max(arrived) / len(asked) * 1e3, ticks_behind=lag,
        farthest_from_route_m=round(max(session.off_route(*d) for d in driven), 5),
        asked_s=[round(v, 5) for v in asked.values()], arrived_s=arrived, arrived_by_output_s=by_output)
    return result


def snapshot(session, ticks):
    """Saves every output of one tick of the drive."""
    import images
    _, slack = session.prepare()
    for _ in range(ticks):
        tick = session.tick()
        session.arrivals.wait(tick - slack)
    for _ in range(slack):
        session.arrivals.wait(session.tick() - slack)
    images.save(session.args.snapshot, {o: session.kept[o, tick] for o in rig.OUTPUTS}, session.column.sensors == "native")
    return {}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--column", choices=rig.COLUMNS, required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--round", type=int, default=0)
    p.add_argument("--seconds", type=float, default=31.5)
    p.add_argument("--port", type=int, default=2000)
    p.add_argument("--tempo", default="127.0.0.1:10001")
    p.add_argument("--map", default="Town10HD_Opt")
    p.add_argument("--route")
    p.add_argument("--face-size", type=int, default=0)
    p.add_argument("--cpu-before", type=float, help="percent of the CPU in use before the simulator started, to note in the results")
    p.add_argument("--snapshot", help="save images here instead of timing")
    args = p.parse_args()
    column = rig.COLUMNS[args.column]
    result = {"column": args.column, "round": args.round, "valid": False, "cpu_percent_before": args.cpu_before}
    try:
        with Session(args, column) as session:
            result.update(map=session.world.get_map().name.split("/")[-1], carla_version=session.client.get_server_version())
            if result["map"] != args.map:
                raise RuntimeError(f"the simulator is running {result['map']}, and the route is for {args.map}")
            if column.sensors == "carla":
                result["face_size"] = args.face_size or "default"
            result.update(snapshot(session, 100) if args.snapshot else time_it(session, args.seconds))
        result["valid"] = True
    except Exception as e:
        result["error"] = f"{type(e).__name__}: {e}"
        traceback.print_exc()
    with open(args.out, "w") as f:
        json.dump(result, f)
    return 0 if result["valid"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
