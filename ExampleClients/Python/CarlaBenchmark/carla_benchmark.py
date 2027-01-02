# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Times CARLA's and Tempo's sensors on the same drive, with a fresh simulator for every run.

    python carla_benchmark.py time     --carla-server <stock CARLA> --tempo-server <CARLA with Tempo>
    python carla_benchmark.py snapshot --carla-server <stock CARLA> --tempo-server <CARLA with Tempo>

"time" runs the columns in turn, reversing their order every other round, and prints a table. Runs that are already done are
skipped, so it can be stopped and started again. "snapshot" saves images of the same moment from each column.
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import time

import psutil

import rig

FIXED_STEP = "-ini:Plugins:[/Script/TempoCore.TempoCoreSettings]:TimeMode=FixedStep"


def listening(port):
    with socket.socket() as s:
        s.settimeout(0.5)
        return s.connect_ex(("127.0.0.1", port)) == 0


class Server:
    """A simulator started for one run. Only this one is ever stopped."""

    def __init__(self, program, args, tempo, log):
        for port in (args.port, args.tempo_port):
            if listening(port):
                raise SystemExit(f"port {port} is in use. Close the simulator that is running, then try again.")
        command = [program, "-RenderOffScreen", "-nosound", "-unattended", f"-carla-rpc-port={args.port}"]
        if tempo:
            command += [f"-ServerPort={args.tempo_port}", FIXED_STEP]
        self.port = args.port
        self.log = open(log, "wb")
        self.process = subprocess.Popen(command, stdout=self.log, stderr=subprocess.STDOUT)

    def wait_ready(self, timeout=600.0):
        import carla
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() not in (None, 0):
                raise RuntimeError(f"the simulator exited with code {self.process.returncode}")
            if listening(self.port):
                try:
                    client = carla.Client("127.0.0.1", self.port)
                    client.set_timeout(10.0)
                    client.get_world().get_map()
                    return
                except RuntimeError:
                    pass
            time.sleep(1.0)
        raise RuntimeError(f"the simulator wasn't ready after {timeout:.0f} s")

    def stop(self):
        try:                                    # a packaged build's top executable only launches the simulator
            root = psutil.Process(self.process.pid)
            family = root.children(recursive=True) + [root]
        except psutil.NoSuchProcess:
            family = []
        for process in family:
            try:
                process.terminate()
            except psutil.NoSuchProcess:
                pass
        for process in psutil.wait_procs(family, timeout=20)[1]:
            process.kill()
        self.log.close()


def finished(path):
    """A valid run's results, or None."""
    try:
        with open(path) as f:
            run = json.load(f)
        return run if run["valid"] else None
    except (OSError, ValueError, KeyError):
        return None


def run_one(args, name, path, extra):
    column = rig.COLUMNS[name]
    tempo = column.server == "tempo"
    busy = psutil.cpu_percent(interval=3.0)     # with no simulator running, this is everything else
    if busy > 10.0:
        print(f"{name}: other programs are using {busy:.0f}% of the CPU, which can slow the run", flush=True)
    server = Server(args.tempo_server if tempo else args.carla_server, args, tempo, path.removesuffix(".json") + ".server.log")
    try:
        server.wait_ready()
        time.sleep(6.0)                         # the level finishes loading
        command = [sys.executable, os.path.join(rig.HERE, "client.py"), "--column", name, "--out", path, "--port", str(args.port),
                   "--tempo", f"127.0.0.1:{args.tempo_port}", "--face-size", str(args.face_size), "--map", args.map,
                   "--cpu-before", str(busy), *extra]
        if args.route:
            command += ["--route", args.route]
        subprocess.run(command, timeout=1200)
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        print(f"{name}: {e}", flush=True)
    finally:
        server.stop()
    return finished(path)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("what", choices=("time", "snapshot"))
    p.add_argument("--carla-server", required=True, help="a packaged stock CARLA's executable")
    p.add_argument("--tempo-server", required=True, help="the executable of a CARLA packaged with Tempo")
    p.add_argument("--columns", nargs="+", choices=rig.COLUMNS, default=list(rig.MAIN))
    p.add_argument("--rounds", type=int, default=5)
    p.add_argument("--seconds", type=float, default=31.5, help="of timing in each run")
    p.add_argument("--face-size", type=int, default=648, help="pixels along CARLA's cube faces, or 0 for CARLA's default")
    p.add_argument("--route", help="a drive from record_route.py")
    p.add_argument("--map", default="Town10HD_Opt", help="the map the route was recorded in, which the simulators have to start with")
    p.add_argument("--port", type=int, default=2000)
    p.add_argument("--tempo-port", type=int, default=10001)
    p.add_argument("--out", help="default: results or snapshots")
    args = p.parse_args()
    for path in (args.carla_server, args.tempo_server, args.route):
        if path and not os.path.isfile(path):
            p.error(f"there is no file {path}")
    out = args.out or ("results" if args.what == "time" else "snapshots")
    os.makedirs(out, exist_ok=True)

    if args.what == "snapshot":
        import images
        for name in args.columns:
            if not run_one(args, name, os.path.join(out, name + ".json"), ["--snapshot", os.path.join(out, name)]):
                return 1
        images.compare(out, args.columns)
        return 0

    failed = 0
    for n in range(args.rounds):
        for name in args.columns if n % 2 == 0 else args.columns[::-1]:
            path = os.path.join(out, f"{name}_{n}.json")
            if finished(path):
                continue
            run = run_one(args, name, path, ["--round", str(n), "--seconds", str(args.seconds)])
            failed += run is None
            print(f"round {n + 1} of {args.rounds}, {name}: " + (f"{run['ms_per_tick']:.1f} ms per tick" if run else "FAILED"), flush=True)
    import report
    report.report(out)
    if failed:
        print(f"{failed} runs failed. Run the same command again to repeat only those.")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
