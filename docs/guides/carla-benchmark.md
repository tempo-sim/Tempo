# CARLA Sensor Benchmark

`ExampleClients/Python/CarlaBenchmark` times one set of sensors on one drive through
[CARLA](https://carla.org), in three ways:

| Column | Sensors | Interface |
|---|---|---|
| `carla` | CARLA's own, in a stock CARLA | CARLA's Python client |
| `bridge` | Tempo's, as CARLA sensors, through [TempoCarlaBridge](../plugins/tempo-carla-bridge.md) | CARLA's Python client, unchanged |
| `native` | Tempo's | Tempo's gRPC API, with pipelined rendering and shared memory |

It is also an example of driving CARLA and Tempo from one client: CARLA's client places the cars and
ticks the world, while Tempo's adds sensors to a car that CARLA spawned.

One car carries a tall fisheye camera (600x960, equidistant, 106 by 170 degrees) that gives color, depth
and semantic labels, and a 64-channel lidar (60 degrees, 1024 directions, 100 m). Every sensor captures
in every tick of 0.1 s.

!!! note "Tell us what is unfair"

    Tempo's developers wrote this. If a setting puts CARLA at a disadvantage, please
    [open an issue](https://github.com/tempo-sim/Tempo/issues).

## Our results

These are from January 2, 2027, and both projects have moved on since: CARLA's `ue58-dev` at `8bc8bde3b`,
Tempo's `main` at `7ffc5750`, Shipping builds, Windows 11, an RTX 4080 with 16 GB, and a Core i9-14900KF.
Each round is 31.5 s in a fresh simulator, and the times are per tick, from asking for it to having its data.

| Column | Median | Real time | Every round, ms |
|---|---|---|---|
| CARLA | 88.7 ms | 1.1x | 107.1, 86.7, 83.3, 83.9, 92.1, 88.7, 90.5 |
| Tempo, CARLA bridge | 33.2 ms | 3.0x | 33.6, 33.2, 33.2, 33.8, 33.3, 30.2, 30.8 |
| Tempo, native API | 22.5 ms | 4.4x | 19.8, 22.5, 22.5, 19.9, 22.7, 22.5, 22.6 |

The native rounds were read by a small C++ program, to rule out that Python held Tempo back. It didn't:
the Python client here took 19.8, 22.5 and 22.4 ms, so the program is not included.

Some variations, 3 rounds each:

| Column | Median | Every round, ms |
|---|---|---|
| `native-unpipelined`: without pipelined rendering | 27.8 ms | 27.6, 27.8, 27.8 |
| `native-waiting`: without it, and the client waits | 28.9 ms | 29.0, 28.9, 28.8 |
| `bridge-waiting`: the client waits | 31.0 ms | 30.9, 31.0, 31.1 |
| `carla-waiting`: the client waits | 90.4 ms | 102.8, 84.6, 90.4 |

- **Runs of one column differ.** Tempo runs at one of two speeds, set when the simulator starts: 20 or
  22.5 ms for the native API, and 30 or 33 for the bridge. We don't know why.
- **So do sessions.** Later that day, the same build and scripts took 40 to 48 ms for the bridge, in 9 rounds, and
  96 ms for CARLA and 20 for the native API, in one round each. We don't know why either, so time all the
  columns in one session, and compare only within it.
- **How the client works matters little.** Every client may ask for up to 4 more ticks before a tick's
  data has come. Pipelined rendering needs that, because it starts a tick while the GPU still draws the
  last one, and the others get it too. A client that waits for each tick's data comes out about the same.

### Why they differ

- **The camera.** CARLA renders this lens as 6 cube faces, separately for color, depth and labels: 18
  views. Tempo renders 2 views, and takes all three outputs from them. So the gap is largest for very wide
  cameras that give several outputs. **Don't expect it from one ordinary color camera.**
- **The lidar.** CARLA's traces rays against collision meshes on the CPU. Tempo's reads the distance to
  what is rendered from the GPU. They are different measurements, and differ on foliage and cars.

## What is kept equal

- **The scenes.** The cars replay a recorded drive tick by tick, without physics, so every run renders the
  same frames however fast it is. Each result says how far any car was from the recording.
- **The look.** Tempo's cameras take the post-processing and fixed exposure of CARLA's fisheye, and CARLA's
  label classes. `carla_benchmark.py snapshot` shows the columns side by side and prints how closely they agree. Tempo's
  own API gives the sky label 0, where CARLA and the bridge give CARLA's Sky class. The snapshot translates
  that, and the timing leaves it out.
- **The delivery.** A tick counts once all four of its outputs have reached the client. A run with a late,
  missing or repeated one is thrown out.
- **CARLA's settings.** Its cube faces are 648 pixels, where its default for this image is 960, because
  that made CARLA faster: 87 ms per tick in place of 132, in one run of each. `--face-size 0` restores the
  default. `fov_mask` is off, which is also the default.
- **CARLA's build.** The stock CARLA has no Tempo in it. Adding Tempo's plugins made CARLA's own sensors
  about 10% slower on our machine, in two runs, so one build for both would flatter Tempo.

## Run it

You need about 16 GB of GPU memory, and two packaged builds of CARLA from the same commit of `ue58-dev`.
We have run this only on Windows 11. Tempo's CI can't run it, so it may lag behind either project.

**1. Package stock CARLA**, following CARLA's own instructions. Keep the package, and its `carla` Python wheel.

**2. Package CARLA with Tempo.** Follow [TempoCarlaBridge's steps](../plugins/tempo-carla-bridge.md#install-it),
and leave TempoWorld enabled. Before packaging, put this in CARLA's project, as a Shipping build takes no
settings from the command line:

```ini title="Config/DefaultPlugins.ini"
[/Script/TempoCore.TempoCoreSettings]
TimeMode=FixedStep
```

**3. Install the clients**, in an environment of the Python version that CARLA's wheel is for. The last is
Tempo's client as your build generated it, as a release from PyPI may not match:

```bash
cd Unreal/CarlaUnreal/Plugins/Tempo
pip install -r ExampleClients/Python/CarlaBenchmark/requirements.txt
pip install <your CARLA wheel>
pip install TempoCore/Content/Python/API
```

**4. Look first.** This takes a few minutes, and saves `snapshots/side_by_side.png`. Both paths are to the
simulator's executable, such as `CarlaUnreal/Binaries/Win64/CarlaUnreal-Win64-Shipping.exe`:

```bash
cd ExampleClients/Python/CarlaBenchmark
python carla_benchmark.py snapshot --carla-server <stock CARLA> --tempo-server <CARLA with Tempo>
```

**5. Time it.** Each run takes about 75 s, and each round is three runs:

```bash
python carla_benchmark.py time --carla-server <stock CARLA> --tempo-server <CARLA with Tempo> --rounds 5
```

Close other programs first. You can stop it at any time, and run the same command to carry on. Add
`--columns native-unpipelined native-waiting bridge-waiting carla-waiting` to time the variations.

### If something goes wrong

- **"data is N ticks behind"** means Tempo isn't in Fixed Step. See step 2.
- **The report warns that something else was running.** Time again with nothing else going on. With a
  compiler running, CARLA took up to 30% longer and the bridge up to 50%.
- **The report warns about clocks.** GPUs slow down when they are not busy, which is unfair to the faster
  column. Fix the clocks while timing, with `nvidia-smi -lgc` and `-lmc` as an administrator, and undo it
  after with `-rgc` and `-rmc`.
- **Another map, or other traffic.** Record a drive with `record_route.py`, and pass it with `--route` and
  `--map`.
