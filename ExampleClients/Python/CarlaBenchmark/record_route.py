# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Records a drive to replay, against a CARLA server that is already running.

    python record_route.py my_route.json.gz --spawn-index 50 --seed 7

CARLA's traffic manager drives every car. Each car's pose is saved in every tick, from 3 s after setting off. Every light is
green, and the car with the sensors drives a little slower than the rest, so that it keeps moving and has traffic around it."""
import argparse
import gzip
import json
import random

import carla

import rig

SKIP = 30                           # ticks before recording starts


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out")
    p.add_argument("--ticks", type=int, default=2000)
    p.add_argument("--cars", type=int, default=20, help="besides the one with the sensors")
    p.add_argument("--spawn-index", type=int, default=50)
    p.add_argument("--seed", type=int, default=7)
    p.add_argument("--port", type=int, default=2000)
    a = p.parse_args()

    rig.use_fine_timer()
    client = carla.Client("127.0.0.1", a.port)
    client.set_timeout(120.0)
    world = client.get_world()
    original, settings = world.get_settings(), world.get_settings()
    settings.synchronous_mode, settings.fixed_delta_seconds = True, rig.DT
    settings.substepping, settings.max_substep_delta_time, settings.max_substeps = True, 0.01, 10
    world.apply_settings(settings)
    traffic, cars = client.get_trafficmanager(8000), []
    try:
        traffic.set_synchronous_mode(True)
        traffic.set_random_device_seed(a.seed)
        rng, library = random.Random(a.seed), world.get_blueprint_library()
        points = world.get_map().get_spawn_points()
        cars.append(world.spawn_actor(library.filter("vehicle.lincoln.mkz*")[0], points[a.spawn_index]))
        kinds = sorted((b for b in library.filter("vehicle.*") if int(b.get_attribute("number_of_wheels")) == 4), key=lambda b: b.id)
        others = [x for i, x in enumerate(points) if i != a.spawn_index]
        rng.shuffle(others)
        for point in others:
            if len(cars) > a.cars:
                break
            car = world.try_spawn_actor(rng.choice(kinds), point)
            if car:
                cars.append(car)
        for light in world.get_actors().filter("traffic.traffic_light*"):
            light.set_state(carla.TrafficLightState.Green)
        world.freeze_all_traffic_lights(True)
        for _ in range(20):
            world.tick()
        traffic.global_percentage_speed_difference(-5.0)
        traffic.vehicle_percentage_speed_difference(cars[0], 15.0)
        for car in cars:
            traffic.ignore_lights_percentage(car, 100)
            traffic.ignore_signs_percentage(car, 100)
            car.set_autopilot(True, traffic.get_port())
        poses = []
        for n in range(a.ticks + SKIP):
            world.tick()
            snapshot, now = world.get_snapshot(), []
            for car in cars:
                found = snapshot.find(car.id)
                if found is None:               # the traffic manager removes cars that are stuck
                    raise SystemExit(f"a car was removed at tick {n}: try another --seed or --spawn-index")
                t = found.get_transform()
                now.append([round(v, 5) for v in (t.location.x, t.location.y, t.location.z,
                                                  t.rotation.pitch, t.rotation.yaw, t.rotation.roll)])
            if n >= SKIP:
                poses.append(now)
        with gzip.open(a.out, "wt") as f:
            json.dump({"cars": [c.type_id for c in cars], "poses": poses}, f)
        print(f"{len(poses)} ticks of {len(cars)} cars saved to {a.out}")
    finally:
        for car in cars:
            if car.is_alive:
                car.destroy()
        traffic.set_synchronous_mode(False)
        world.apply_settings(original)


if __name__ == "__main__":
    main()
