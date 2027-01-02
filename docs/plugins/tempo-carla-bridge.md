# TempoCarlaBridge

TempoCarlaBridge adds Tempo's cameras and lidar to [CARLA](https://carla.org) as CARLA sensors. CARLA
clients spawn, attach and listen to them exactly as they do CARLA's own, and receive the same types
of data. The rest of Tempo comes with it, so the same running simulator also answers
[Tempo's API](#use-tempos-api-too), beside CARLA's.

!!! warning "Beta"

    Written against CARLA's `ue58-dev` branch. CARLA's plugin has no stable C++ API, so other
    versions may need changes.

| Sensor | Stands in for | Client receives |
|---|---|---|
| `sensor.camera.tempo_rgb` | `sensor.camera.rgb` | `carla.Image` |
| `sensor.camera.tempo_depth` | `sensor.camera.depth` | `carla.Image`, in CARLA's depth encoding |
| `sensor.camera.tempo_semantic_segmentation` | `sensor.camera.semantic_segmentation` | `carla.Image`, with CARLA's class in the red channel |
| `sensor.camera.tempo_rgb_fisheye` | `sensor.camera.rgb_fisheye` | `carla.Image` |
| `sensor.camera.tempo_depth_fisheye` | `sensor.camera.depth_fisheye` | `carla.Image`, in CARLA's depth encoding |
| `sensor.camera.tempo_semantic_segmentation_fisheye` | `sensor.camera.semantic_segmentation_fisheye` | `carla.Image`, with CARLA's class in the red channel |
| `sensor.lidar.tempo` | `sensor.lidar.ray_cast` | `carla.LidarMeasurement` |

Tempo's lidar measures what the renderer draws, so it sees rendered geometry, where CARLA's traces rays
against collision shapes.

## Install it

**1. Add Tempo.** Clone the whole repository into CARLA's Unreal project, and run its setup script,
which downloads gRPC:

```bash
cd Unreal/CarlaUnreal/Plugins
git clone https://github.com/tempo-sim/Tempo.git
Tempo/Setup.sh
```

[Installation](../getting-started/installation.md) has the details. `Setup.sh` warns that the project
has a world settings class of its own. That is expected, and [Time](#time) below says what it means.

**2. Enable TempoCarlaBridge**, by adding it to the `"Plugins"` array of `CarlaUnreal.uproject`. It is
off by default, because it cannot build without CARLA:

```json title="CarlaUnreal.uproject"
{
    "Name": "TempoCarlaBridge",
    "Enabled": true
}
```

It needs only TempoCore and TempoSensors. To build less, turn off the others there the same way, with
`"Enabled": false`. [TempoWorld](tempo-world.md) is worth keeping: it is what the example
[below](#use-tempos-api-too) uses.

**3. Export one CARLA variable.** Sending on a sensor's stream reads CARLA's frame counter, which CARLA
does not export from its module. This script changes that one line, in
`Plugins/Carla/Source/Carla/Game/CarlaEngine.h`, and `-restore` changes it back:

```bash
Tempo/Scripts/PatchCarla.sh
```

An editor build stops with a message naming the file if this has not been done.

**4. Build CARLA** as usual. Its CMake configure step has to have run first.

## Use it

Change the name of the sensor you spawn:

```python
blueprint = world.get_blueprint_library().find("sensor.camera.tempo_rgb")
blueprint.set_attribute("image_size_x", "1280")
blueprint.set_attribute("image_size_y", "720")
camera = world.spawn_actor(blueprint, transform, attach_to=vehicle)
camera.listen(lambda image: image.save_to_disk("out/%06d.png" % image.frame))
```

Or change nothing in the client, and have CARLA's names give Tempo's sensors, with
**Project Settings → Plugins → Tempo Carla Bridge → Replace Carla Sensors**, or for one run with
`-TempoCarlaReplaceSensors` on the simulator's command line. Clients that list blueprints then see each
of the seven names once, as before.

In synchronous mode a tick's data is captured and sent in that tick, with that tick's frame number, as
CARLA's is. In asynchronous mode it is sent when the GPU finishes it, some frames later, with the frame
number and transform it was captured at.

`Project Settings → Plugins → Tempo Carla Bridge` has the rest of the settings. They are in
[Settings](../reference/settings.md#tempo-carla-bridge).

### Color, depth and labels from one render

Give a color, a depth and a semantic segmentation camera, or their fisheyes, the same transform, image
size and lens, and they share one render, where CARLA renders the scene once for each. There is nothing to
turn on. Each sensor still sends its own images, to its own listeners, and any of them can be spawned or
destroyed at any time. The color camera, if there is one, is the one that renders. **Share Camera Renders** in the
settings turns this off.

### Labels

The first semantic segmentation camera has Tempo label the world with CARLA's classes and IDs, from the
tags CARLA gives every mesh, in place of any label table the project has set. This is for every Tempo
sensor, so a client of Tempo's own API reads them too, with two differences: 0 is where there is nothing,
which CARLA calls sky, and 30 is what CARLA has no class for. To keep the project's labels, turn off
**Use Carla Labels**.

## Use Tempo's API too

The simulator also runs Tempo's server, on port 10001 ([CARLA's port plus 8001](#several-servers-on-one-machine)). Install the client with `pip install tempo-sim`,
and use it beside CARLA's, from the same script if you like. This adds a second camera to a vehicle CARLA
spawned, and streams it straight from Tempo:

```python
import tempo_sim.tempo_sensors as ts
import tempo_sim.tempo_world as tw

for actor in tw.get_all_actors().actors:
    print(actor.name, actor.actor_type)

vehicle = "BP_Lincoln_C_0"  # one of the names above
tw.add_component(component_type="TempoCamera", actor=vehicle, name="FrontCamera")
for image in ts.stream_color_images(owner=vehicle, sensor="FrontCamera"):
    print(image.header.sequence_id, image.width_px, image.height_px)
```

From here, [TempoWorld](tempo-world.md) reads and writes any property of any actor, and
[TempoSensors](tempo-sensors.md) has the measurements CARLA's names don't reach: color, depth, labels and
boxes from one render, fisheye lenses, and H.264 video.

The [CARLA sensor benchmark](../guides/carla-benchmark.md) is a complete client that uses both APIs, and times the
same sensors through each.

### Several servers on one machine

Give each its own CARLA port, as CARLA needs anyway. Tempo's port follows it, 8001 above, so this server's
Tempo port is 11001:

```bash
./CarlaUnreal.sh -carla-rpc-port=3000
```

```python
import tempo_sim

tempo_sim.set_server(port=3000 + 8001)
```

`-ServerPort=` sets Tempo's port on its own instead, and a different **Server Port** in Tempo's project
settings moves them all by as much. In the editor, Tempo's port is always the one in those settings. So it is
when CARLA's port is too high to follow, above 57534 by default.

If something else has the port, a packaged, headless server
[exits](../guides/troubleshooting.md#when-a-failed-start-exits-the-sim), as CARLA does when its own is taken.
Pass `-AllowServerStartFailure` to have it run on without Tempo's API.

### Time

CARLA keeps the clock. Tempo's own [time control](../concepts/time.md), which is to say pause, step and
Fixed Step, needs Tempo's world settings class, and CARLA's maps have their own. Use CARLA's settings and
`world.tick()`.

!!! warning "In synchronous mode, Tempo's calls are answered only when CARLA ticks"

    CARLA holds the simulator between ticks, and Tempo's server with it. A blocking Tempo call from the
    script that calls `world.tick()` would wait for a tick that never comes. Make Tempo's calls from
    another thread or process, or before turning synchronous mode on.

## What differs from CARLA's sensors

**Cameras**

- They honor `image_size_x`, `image_size_y`, `fov` and `sensor_tick`, and, through the post-process
  settings they become, the exposure, tone and other look attributes.
- They ignore the `lens_*` distortion attributes and the options that change how CARLA renders, such as
  upscaling and show-only tags. Listening to G-buffers does nothing.
- Depth reaches CARLA's 1000 m, or TempoSensors' maximum camera depth setting if that is lower. Tempo's
  steps grow with distance, to about 2 mm at 1000 m, where CARLA's encoding has steps of 0.06 mm
  throughout.
- The images are not pixel-identical. Tempo has render settings of its own, and its labels and depth
  follow the color image's antialiasing jitter, so they differ from CARLA's by up to a pixel at edges.

**Fisheye cameras**

- Tempo renders those with `camera_model` set to `equidistant` and the lens given by `fov`, which CARLA
  takes as the angle down the image, or by `focal_length`. CARLA renders any other, with a warning in the
  log: another `camera_model`, or `fx`, `fov_mask`, `equirectangular` or `perspective` set, or a field of
  view over 240 degrees.
- Tempo draws up to 120 degrees in one view and more in two to a side, where CARLA draws five or six
  faces of a cube. `face_size` is ignored.

**Lidar**

- It honors every attribute of the point pattern, plus `atmosphere_attenuation_rate`, the three
  `dropoff_*` attributes, `noise_stddev` and `noise_seed`. The random sequence is not CARLA's, but it is
  the same for the same seed and frame.
- `points_per_second` is rounded to a whole number of points per channel per rotation.
- `range` can go up to TempoSensors' maximum lidar depth setting, 400 m by default.
- Each tick renders the lidar's whole field of view and sends the part it turned through, so a tick much
  shorter than a rotation costs as much as a long one.
- It renders only depth, as CARLA's intensity needs nothing else. Fog and other participating media have no
  effect on it, as they have none on CARLA's. With **Simulate Lidar Participating Media** on in the settings,
  it renders materials as well, and media weaken returns and add their own, as in
  [TempoSensors](tempo-sensors.md#participating-media).
- `ray_backend` is ignored.

**All of them**

- They do not publish on CARLA's native ROS 2 interface, and are not supported in CARLA's multi-GPU mode.
- Instance segmentation, semantic lidar and the other wide-angle cameras, such as `sensor.camera.rt_fisheye`,
  are CARLA's, unchanged.
