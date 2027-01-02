# TempoSensors

TempoSensors simulates synthetic robotics sensors — RGB cameras (with depth, semantic labels,
instance labels and 2D bounding boxes) and rotating lidars — by repurposing Unreal's renderer.

Sensors are `USceneComponent` types you drop on any actor. Clients stream data over Tempo's gRPC
API at whatever rate you configure. C++ in the simulator can [take it directly](#from-c), and CARLA
clients can through [TempoCarlaBridge](tempo-carla-bridge.md).

| Component | What it does |
| --- | --- |
| `TempoSensorServiceSubsystem` | gRPC service that routes client requests to active sensors. |
| `UTempoSceneCaptureComponent2D` / `UTempoTiledSceneCaptureComponent` | Shared infrastructure: multi-view rendering, lens-distortion models, plugin settings. |
| `UTempoCamera` | Camera component. Color / label / depth / 2D bounding boxes / H.264 video. |
| `UTempoActorLabeler` | World subsystem. Tags meshes via the custom-depth stencil from a Label Table data table. |
| `UTempoLidar` | Lidar component. Spherical scan rendered via 1–3 perspective tiles. |

## Notable features

- **Multiple measurement types per camera in one render.** Color, semantic / instance label,
  depth, and 2D bounding boxes all come out of a single capture per camera per frame; depth is
  bit-packed into the alpha channel of an HDR atlas via the `M_TempoCamera_Distort_WithDepth`
  material and unpacked on the GPU. Depth disables itself automatically when no client is
  requesting it, saving about half the readback bandwidth. While no client is requesting color or
  video, the capture renders without lighting (`Tempo.Camera.SkipUnrequestedColor`).
- **Tiled rendering for wide-FOV / fisheye cameras.** Pinhole, Brown-Conrady, and rational-radial
  models render in a single perspective pass. Kannala-Brandt and Double Sphere fisheye models
  split into 1, 2, or 4 perspective tiles when the FOV crosses 120° (per axis), with tile
  rotations and off-axis frustums chosen to evenly distribute pixel density across the field. Up
  to 240° FOV. All tiles render in **one** `FSceneViewFamily`, so they share scene setup, GPU
  scene update, Lumen wire-up, and ray tracing — versus one `FSceneRenderer` per tile, which
  costs 2–4× more.
- **Tiled rendering for wide-FOV lidars.** A single perspective render covers up to 120°
  horizontal FOV. Up to 240° splits left/right; up to 360° splits left/center/right. Per-beam
  intrinsic calibration (`FLidarBeamCalibration`) supports vendor-style channel files (per-channel
  elevation + azimuth offset).
- **Dust, smoke and fog in the lidar, from what the camera renders.** With
  `bSimulateParticipatingMedia` on, whatever attenuates the camera's view attenuates the beam too,
  with no per-effect setup: the exponential height fog, the volumetric fog grid (and so every
  Volume-domain material primitive injected into it), local fog volumes, and rasterized
  translucency (Niagara sprites and ribbons, mesh particles, translucent meshes) evaluated with
  their own materials. Surface returns come back weaker through the medium or not at all, the
  medium produces echoes of its own, and a configurable return mode picks the strongest / first /
  last echo or reports two per beam. [See below](#participating-media).
- **Tile seam handling.** Multi-tile cameras feather across seams (`FeatherPixels`, default 16)
  using a precomputed resolve map, hiding per-tile TAA / auto-exposure history discontinuities.
  Depth and label channels — neither safely averageable — switch ownership at the centerline
  rather than blending. A shared exposure bias (a P-controller fed by the proxy capture's
  auto-exposure) keeps tile brightness consistent.
- **Single-tile fast path.** When exactly one tile is active and `UpsamplingFactor=1`, the camera
  renders straight to the final render target — no stitch, no aux-unpack, no proxy-tonemap pass, no
  merge — saving one `FSceneRenderer` and the Canvas blits per frame. With depth on, the
  `M_TempoCamera_Distort_WithDepth_Direct` material packs color, label and depth into that target
  after tonemapping (`Tempo.Camera.FastPathWithDepth`).
- **Runtime reconfiguration.** Lens model, FOV, resolution, beam counts, beam calibration and
  feather can all change at runtime (via Blueprint, the Editor, `set_*_property` over the API, or
  the [reflected API](../clients/reflected-api.md), where `lidar.HorizontalBeams = 1024` is checked
  against the build before it runs). A reconfigure is applied at a safe point — when no readback is
  in flight — so it never tears mid-frame.
- **Pixel-perfect distortion.** Pinhole gets `Nearest` filtering by default (1:1 sampling, no
  blur); every other lens model gets `Bicubic`, which keeps nearly all detail where the
  distortion samples between texels (`Bilinear` blurs noticeably there). Override via
  `bAutoTextureFilterType` / `TextureFilterType`. Depth on equidistant lens models is reported as
  Euclidean distance from the camera origin, not depth along the camera axis, avoiding seam
  discontinuities.
- **Labels down to the individual component.** The Label Table matches on Actor class, Actor tag,
  Static Mesh asset, Skeletal Mesh asset, or component tag, most specific winning — so a lane-line
  decal can be `LaneLine` on top of a road actor labeled `Road`. On top of that, visually
  imperceptible per-pixel overrides via subsurface color. The whole table can be replaced at
  runtime from JSON, without restarting the sim.
- **Hardware-encoded H.264 video**, alongside raw color. [See below](#stream-h264-video).

## Getting started

### Add a sensor to an actor

`UTempoCamera` and `UTempoLidar` are spawnable scene components. Add either to any actor in the
Editor, or spawn one at runtime via the Tempo API (see the `flow_add_sensor` flow in
`ExampleClients/Python/SensorPlayground.py`).

A pre-built `BP_SensorRig` blueprint ships in `TempoSensors/Content/SensorRig/` if you just want
to drop one in — this is what [Hello World](../getting-started/hello-world.md) spawns.

`Project Settings → Plugins → Tempo Sensors` is where you point the plugin at your project's Label
Table and tune the rest. See the [settings reference](../reference/settings.md#tempo-sensors).

### Stream data to a client

Python clients live under `ExampleClients/Python`:

- **`SensorPlayground.py`** — interactive REPL: list available sensors, randomize post-process
  settings, start/stop streams, record streams to temporary directories.
- **`LidarPreview.py`** — a minimal example that streams a single lidar at a target rate and
  visualizes returns colorized by distance / intensity / label.
- **`RerunPlayground`** — streams *every* available sensor plus ground-truth world state into the
  [rerun](https://rerun.io) viewer, with a web control panel for editing properties live.

[:octicons-arrow-right-24: Example clients](../clients/examples.md)

The streaming and decoding helpers (`tempo_sim.TempoImageUtils`, `tempo_sim.TempoLidarUtils`)
cover the common cases: start a stream, decode color / depth / label / lidar frames, save to disk.

Every measurement is its own streaming RPC, and `get_available_sensors()` tells you what exists:

| RPC | Yields |
|---|---|
| `get_available_sensors` | Every active sensor, with its owner, name, rate, and measurement types. |
| `stream_color_images` | Color frames. |
| `stream_depth_images` | Depth frames (float32 metres per pixel). |
| `stream_label_images` | Semantic or instance label frames. |
| `stream_bounding_boxes` | Axis-aligned 2D boxes per instance. |
| `stream_lidar_scans` | `LidarScanSegment`s. |
| `stream_video` | H.264 `VideoFrame`s. |

A client on the sim's machine receives large payloads through
[shared memory](../clients/connecting.md#shared-memory), automatically.

### Configure a camera

The properties most worth knowing about — all `EditAnywhere` / `BlueprintReadWrite`, all
hot-reconfigurable:

`LensParameters` (`FTempoLensParameters`)

:   `LensModel` (Pinhole / Brown-Conrady / Rational / Kannala-Brandt / Double Sphere) plus the
    K-coefficients / Xi / Alpha consumed by that model. The Editor hides parameters the selected
    model does not use.

`FOVAngle`

:   Horizontal FOV, inherited from `USceneCaptureComponent2D`. Ceilings vary by model: 170°
    pinhole / Brown-Conrady / rational, 240° Kannala-Brandt, 280° Double Sphere. Out-of-range
    values produce both a log error and an on-screen warning.

`SizeXY`

:   Output image size — the equidistant output for fisheye lenses, the perspective render directly
    for pinhole / Brown-Conrady / rational.

`FeatherPixels`

:   Seam-blend width for multi-tile lenses (default 16, ignored when there is only one tile).

`bEnableScreenPercentage` / `ScreenPercentage`

:   Per-tile rasterization fraction (TSR / TAAU upscale to view rect when `<100`). Trades shading
    detail for GPU.

`UpsamplingFactor` (1.0–4.0)

:   Scales the perspective render's view rect by this factor; the stitch then filters each output
    pixel's footprint down to `SizeXY`. Useful when distortion concentrates pixels in a small angular region
    (wide fisheye) and 1:1 sampling looks pixelated. Atlas memory grows by K².

    The factor each tile needs for one render pixel per output pixel is logged by
    `Log LogTempoSensors Verbose`.

`bOptimizeTileFrustums` (default on)

:   Shapes the frustum of each tile of a multi-tile fisheye camera to what the tile shows, so the most
    sparsely sampled part of the image is as sharp at a smaller `UpsamplingFactor` (which it does not
    change for you). Two tiles are turned and rolled; four are also skewed. Disable it if lighting,
    shadows or ambient occlusion look wrong in a four-tile camera, or change across its seams: some
    engine effects assume a frustum with upright sides. Distance field AO can shade a few objects
    wrongly, SSAO comes out slightly dark, and screen space GI and indirect capsule shadows are
    untested. Also disable it to compare with images captured before this setting existed.

`RateHz`

:   Capture rate.

`bRewarpMotionVectors` (default on)

:   Keeps TSR and Lumen from ghosting moving objects when the camera captures less often than the
    simulation ticks (say a 10 Hz camera in a 100 Hz fixed-step sim). The engine advances object
    motion vectors once per tick, so a capture every N ticks sees moving objects displaced by one
    tick while the camera's own motion already spans all N; the camera rescales the object part of
    its motion vectors by N before the temporal passes run. Decided per capture from the time
    elapsed since the tile last rendered, so a camera that captures every tick pays nothing; a
    capture that does need it costs a copy of the tile's velocity rect and one compute pass over
    it. Requires `r.VelocityOutputPass` 0 (the default) or 1.

### Stream H.264 video { #stream-h264-video }

Cameras expose a `Video` measurement alongside `ColorImage`. Subscribe via `VideoRequest` and
consume the resulting `VideoFrame` stream (Annex-B NAL units; `key_frame=true` marks IDRs, which
carry SPS+PPS so a fresh decoder can sync on the next keyframe).

| Field | Meaning |
|---|---|
| `codec` | H.264 today (one entry in the enum, room to grow). |
| `bitrate_kbps` | `0` for the default (~8000 at 1080p). |
| `keyframe_interval` | Frames between IDRs; `0` for the default (30). Lower values reduce join latency at the cost of bitrate. |
| `profile` | `H264_BASELINE` / `H264_MAIN` / `H264_HIGH`. |

Video is color-only — depth and labels need lossless — and opt-in per request, so clients that
want raw pixels keep the existing `ColorImage` path. Encoding goes through Unreal's experimental
`AVCodecs` plugin (NVENC on Win64/Linux, VideoToolbox on Mac, AMF/WMF on Win64), one encoder per
camera, with `RepeatSPSPPS` so SPS/PPS prepend every IDR.

The encoder is created lazily on first request and reopens automatically when resolution or any
per-request parameter changes. If it cannot open or initialise, the streams pending when it tried
end with a status naming why: `UNIMPLEMENTED` for a codec other than H.264, `FAILED_PRECONDITION`
when the machine has no hardware encoder, and `UNAVAILABLE` when the encoder did not initialise
with the request's settings. A stream that arrived after that attempt gets an attempt of its own,
and the next request tries again. Multiple subscribers to the same camera share one encoder — every
subscriber receives the same encoded bytes — so adding clients is cheap, but they all share the
same bitrate / keyframe interval / profile (last writer wins on reconfigure).

Python clients use `tempo_sim.TempoImageUtils.stream_video_images(...)` (PyAV decoder); Rust
clients see the wiring in `ExampleClients/Rust/SensorPlayground` (ffmpeg-next decoder, which needs
FFmpeg 8 dev headers locally). C++ client decode is not yet provided.

### Configure a lidar

- `HorizontalFOV` / `VerticalFOV` (degrees), `HorizontalBeams` / `VerticalBeams` (counts).
- `BeamCalibration` (optional): an array of `FLidarBeamCalibration` (per-channel `ElevationDeg` +
  `AzimuthOffsetDeg`). When non-empty it replaces the uniform `VerticalBeams` × `VerticalFOV`
  grid; vertical FOV is derived from the elevations plus one beam-spacing of padding.
- `MinDistance` / `MaxDistance` (cm), `IntensitySaturationDistance` (cm), `MaxAngleOfIncidence`
  (deg) — beyond which a return is dropped.
- `RangeNoiseStdDev` (cm, default 0 = off): the standard deviation of a Gaussian error added to every
  reported range, along the beam, so azimuth and elevation are unchanged. It applies to every echo
  (surface and [participating-media](#participating-media)) before the return mode picks among them.
  `RangeNoiseStdDevFraction` adds a term that grows with range (0.001 adds 1 cm at 10 m). A noisy
  range stays within `[MinDistance, MaxDistance]`. The noise is reproducible for a given
  `RangeNoiseSeed` and `sequence_id`; give two identically configured lidars different seeds.

The output `LidarScanSegment` (one per active tile / segment per scan; `scan_count` tells you how
many to expect per frame) carries per-return `distances`, `intensities`, `labels`, `azimuths` and
`elevations`. Azimuths and elevations are negated from Unreal's internal left-handed Z-down
convention so client-side point-cloud math renders right-handed Z-up directly.

### Skip materials for a lidar whose clients read only ranges { #range-only-lidar }

A client that reads neither labels nor reflectivities can say so by setting `exclude_labels` and
`exclude_reflectivities` in its `LidarScanRequest`, and the lidar then stops rendering after the depth
pass.

This needs all of the following. Otherwise the lidar renders as usual:

- `bSimulateParticipatingMedia` is **off**. It is on by default.
- Every client of the lidar sets both flags, and none sets `include_color`. The lidar switches after
  30 captured frames of that, and back with the first request that wants more.
- The project has a full depth pass, which Nanite, DBuffer decals or virtual textures each turn on.
  `r.VelocityOutputPass` can be 0 (the default) or 1.

Without materials, `reflectivities` and `labels` are 0, and `intensities` follow the angle of the surface
but not its normal map. Ranges come from the same surfaces, but beams that graze an edge can differ.

!!! warning "Water and hair strands are not seen"
    Unreal leaves two things out of a capture that stops after the depth pass: surfaces with the Single
    Layer Water shading model, which the Water plugin's water bodies use, and grooms rendered as strands.
    Beams pass through them and return what is behind, such as the riverbed. Where a client needs returns
    from them, leave out `exclude_reflectivities`, or set `Tempo.Lidar.DepthOnly 0` to keep every lidar
    rendering materials.

It uses an experimental engine setting, `r.SceneCapture.DepthPrepassOptimization`, turned on only while the
lidar's own captures render. A project's own scene depth captures are not affected.

### Participating media: dust, smoke and fog { #participating-media }

The lidar is a scene-depth sensor, and none of the things a camera renders as dust, smoke or fog
write depth. The participating media settings on `UTempoLidar` close that gap without any
per-effect setup: if it attenuates the camera's view, it attenuates the beam.

**How it works.** The color of a pixel is a line integral over everything translucent along its
ray, so it cannot be inverted into "the depth of the dust". Instead, for every rendered pixel the
lidar rebuilds the transmittance profile along the ray from the same data the camera's fog pass
renders from, evaluated at many ranges instead of at the one range of the opaque surface: the
exponential height fog (a closed-form integral), the volumetric fog froxel grid (whose alpha is the
eye-to-froxel transmittance the engine has already integrated, including every primitive with a
Volume-domain material and, when so configured, local fog volumes) and local fog volumes composed
analytically. Rasterized translucency, the way most dust and smoke effects are actually built
(Niagara sprites and ribbons, mesh particles, translucent meshes, fog cards), has no volumetric
representation anywhere, so the lidar rasterizes those same primitives a second time with a
plugin-owned material shader that evaluates each fragment's opacity with its real material (soft
particle depth fade and all) and adds its optical depth to the profile, together with an albedo
estimate from the material's color (the luminance of its base color, or of its emissive color for
the unlit materials most sprites use), so dark smoke returns less than white dust. A sprite is read as the
ball it stands for: a camera-facing billboard with a radial falloff is the projection of a fuzzy
sphere around the particle, so its optical depth is spread along the ray's chord through a sphere
of the particle's radius (half the smaller sprite size, the same sphere the engine's spherical
particle opacity uses), densest at the center, rather than dropped at the range of the quad, which
would make every puff a flat disc facing the sensor. Meshes and ribbons keep the range they
rasterize at.
The profile is discretized into log-spaced range bins and resolved with a simple sensor model:

- the surface return is attenuated by the two-way transmittance to the surface, and dropped when
  it falls below `MinDetectableIntensity`;
- the medium's backscatter is integrated bin by bin from `MinDistance` out, each bin's return
  integrated through its own depth (so a dense cloud returns from its front face rather than
  vanishing), weighted by the bin's albedo, the two-way transmittance to the bin and the sensor's
  own range falloff, into one medium echo whose intensity is the total, whose range is drawn from
  that distribution and whose reflectivity is its return-weighted albedo. Medium inside
  `MinDistance` attenuates the beam but returns nothing, as a surface there would not be reported.
  The two-way transmittance and the 1/range falloff are why real lidars see fog returns cluster
  close to the sensor; nothing is tuned to produce that.

Everything runs on the GPU inside the lidar's own render (two small compute passes and one
opacity-only rasterization of the translucent primitives per tile) and comes back with the scan;
the CPU side only chooses which echo to report.

**Settings** (all on the lidar component; the last two are advanced):

| Setting | Default | Meaning |
| --- | --- | --- |
| `bSimulateParticipatingMedia` | on | Master switch. Off, no extra pass runs and the output is unchanged. On, the lidar's render also renders fog (its color is discarded) so the profile has something to read. |
| `bMediaIncludesTranslucency` | on | Also rasterize translucent primitives into the profile with their own materials. Additive materials (fire, sparks, glows) add light and block nothing, so they are skipped; modulate materials block what they darken. Off, only fog contributes. |
| `MediaExtinctionScale` | 1.0 | Visual opacity → lidar optical depth. 1 means what the camera sees is what the beam sees, which holds for fog and dust (particles large compared to the wavelength). Fine smoke scatters less in the near infrared: use less than 1. |
| `MediaBackscatter` | 0.1 | How much of what a white medium takes out of the beam comes back to the sensor, as a fraction of a perpendicular surface's return. Each medium's echo is this times its albedo estimate: a sprite's material color as a luminance, the fog component's albedo for fog. That albedo is also the `reflectivities` byte a medium echo reports. |
| `MinDetectableIntensity` | 0.01 | Echoes weaker than this are not reported, whether from a surface seen through the medium or from the medium itself. Only applied when media are simulated. |
| `ReturnMode` | Strongest | Which echo a beam reports when it detects more than one: `Strongest`, `First` (nearest), `Last` (farthest) or `Dual` (two per beam). Without media every mode reports the same returns. |
| `bStochasticMediaReturns` | on | Draw each beam's medium echo range at random from its return distribution (reproducible per `sequence_id`), so returns spread through the medium as a real sensor's do. Off, each beam reports the median range, a clean shell. |
| `MediaRangeBins` | 64 | Range bins per beam, log-spaced out to `MaxDistance`. More bins place medium echoes more precisely at 12 bytes per bin per rendered pixel. |

**Output.** `LidarScanSegment.return_mode` reports the mode. In `Dual` mode the strongest echo of
each beam is in the top-level arrays and the other, if any, is in `second_distances_m`,
`second_intensities`, `second_labels` and `second_reflectivities`, with the same layouts and
encodings as their top-level counterparts (distance 0 = no second echo). The second return carries
no colors: both echoes of a beam come from the same pixel, so its color would repeat the first's.
Medium echoes carry the medium's label, their albedo estimate as reflectivity (the fog's authored
albedo, a sprite's material color) and, in color mode, the pixel's rendered color, which is mostly
the medium's where the medium is dense.

**Labels.** A medium echo is labeled by whatever contributed most to the range bin it was drawn
from, so exhaust drifting through fog reads as exhaust where it is dense and fog where it is not.
Rasterized translucency carries its primitive's label, the custom depth stencil value the
[labeler](#working-with-labels) assigns from the label table: a Niagara component is labeled like
any other component, by its `ComponentTags`, the system it plays (`NiagaraSystemTypes`, the way to
tell exhaust from dust), the meshes it renders, or its owning actor. No custom
depth rendering is involved; the pass reads the value off the primitive. Fog is labeled through
its actors, which render no custom depth: the exponential height fog and the volumetric fog grid
(which only exists with a height fog component) carry the label of the height fog actor whose fog
the renderer composes, the first registered, so a row with `ExponentialHeightFog` in its
`ActorTypes` labels them, and each local fog volume carries its own
actor's label, so a steam volume can read differently from the ambient fog. Local fog volumes
injected into the volumetric fog grid rather than composed analytically are part of the grid and
carry the height fog's label.

**What is and is not covered.** Height fog, local fog volumes, anything injected into the
volumetric fog grid (Volume-domain materials on meshes or Niagara mesh particles) and rasterized
translucency (any translucent, alpha-composite or modulate surface material, on any vertex factory)
are covered by the passes described above. Opaque and masked particles already write scene depth
and need nothing. Heterogeneous volumes (sparse volume textures) and the sky atmosphere's aerial
perspective are not covered.

!!! note "Translucent materials compile two more shaders"

    The translucency pass needs its own vertex and pixel shader for every translucent surface
    material and vertex factory combination. They are compiled with the material's shader map like
    any other pass, so the first load after updating to a version with this pass recompiles
    translucent materials once (opaque and masked materials are untouched). No material needs
    editing.

!!! note "Volumetric fog history at sensor rates"

    The engine blends each render's volumetric fog grid with the previous render's by a fixed
    per-render weight (`r.VolumetricFog.HistoryWeight`, 0.9 by default), assuming a render every
    scene tick. A sensor rendering every N ticks would otherwise take N times longer, in scene
    time, to converge, and moving dust would trail its emitter by up to seconds. Both the lidar
    and the camera rescale the weight to its Nth power around their own render, so the grid
    converges per tick of scene time at any sensor rate, as the motion vector rewarp does for
    velocities. Scalability settings still own the variable; it is restored after each render.

!!! note "Volumetric fog beyond its distance"

    The froxel grid only extends to the fog component's `VolumetricFogDistance` (60 m by default).
    Beyond it the camera falls back to the analytic height fog, and so does the lidar, so a
    Volume-domain dust cloud past that distance is invisible to both. Raise the distance on the
    fog component if you need it further out.

!!! warning "Per-return payloads are `bytes`, not repeated floats"

    Since API v0.2.0 the per-return and per-pixel arrays are opaque `bytes` blobs, so a client can
    reinterpret them in place (`np.frombuffer`) instead of materializing every element. If you are
    upgrading from v0.1.1, read [the migration guide](../migration/sensors-v0.2.0.md) — one field
    (`labels`) breaks silently.

### Take measurements in C++ { #from-c }

Code in the simulator can ask a sensor for measurements itself, with no client or gRPC message
involved. `TempoMeasurements.h` has the requests and what they are answered with.

```cpp
FDepthImageRequest Request;
Request.Respond = [](const FTempoDepthImage& Image, const FTempoMeasurementStatus& Status)
{
    // Usually on a worker thread. The image is only valid until this returns.
    if (Status.IsOk())
    {
        const float CenterDepthMeters = Image.GetDepths()[Image.Height / 2 * Image.Width + Image.Width / 2];
    }
};
Camera->RequestMeasurement(MoveTemp(Request));
```

A request is answered once, by the next capture. A sensor captures at its `RateHz` while anything is
requested of it. To decide when instead, derive from the sensor, override `ShouldManageOwnTimer` to return
false, and call `TriggerCapture`, which captures at the end of the current frame.
`UTempoSensorServiceSubsystem::FlushMeasurements`, called from `OnCapturesSubmitted`, then waits for the
GPU and answers within the same frame. [TempoCarlaBridge](tempo-carla-bridge.md) is a complete example.

### Working with labels

`UTempoActorLabeler`, a world subsystem, writes labels into the custom-depth stencil at
`BeginPlay` and whenever a primitive component registers. It reads the mapping from the
`SemanticLabelTable` you configure in Project Settings — a `DataTable` of `FSemanticLabel` rows,
each with a stencil value plus the things that should receive that label. TempoSample's
`Content/Labels/TempoSampleLabelTable` is a worked example of such a table. Without a table,
only the labels set over the API (below) apply.

Each row matches on six columns, and the most specific match wins:

| Column | Matches | Beats |
|---|---|---|
| `ActorTypes` | Every Actor of a class, and its subclasses | — |
| `ActorTags` | Actors carrying that tag | `ActorTypes` |
| `StaticMeshTypes` | Components rendering that static mesh — ISMC / foliage and Niagara mesh renderers included | `ActorTags`, `ActorTypes` |
| `SkeletalMeshTypes` | Skinned components rendering that skeletal mesh | `ActorTags`, `ActorTypes` |
| `NiagaraSystemTypes` | Niagara components playing that system, sprite and ribbon emitters included | the mesh columns, `ActorTags`, `ActorTypes` |
| `ComponentTags` | Components carrying that tag | everything above |

So you can label a base-mesh actor one way and selected meshes on it another — lane decals as
`LaneLine` on top of road actors labeled `Road`, for instance — and label an effect by what it is
rather than by who plays it: a row with `NS_Exhaust` in its `NiagaraSystemTypes` makes every
vehicle's exhaust `Exhaust`, which is what the lidar's medium echoes from it then carry. The two tag columns are the escape
hatches for what no class or asset can pick out: one instance of a class labeled differently from
the rest, or geometry built at runtime. An Actor carrying tags for two different labels resolves
to whichever its `Tags` array lists first.

Static and skeletal meshes get separate columns because the two asset types share no base class
narrower than `UStreamableRenderAsset`, which textures also derive from. They resolve through one
path-keyed lookup, so a mesh asset carries at most one label either way.

!!! warning "Label IDs run 0–251, not 0–255"

    The camera packs the label and a 22-bit depth code into its fp32 alpha channel. The engine
    clamps that alpha to `[0, 1]`, and a GPU flushes subnormals to zero, which leaves exactly
    252 × 2²² usable bit patterns, so the top four IDs go. See `TempoSensorsConstants.h`. An
    out-of-range ID is clamped to 251, so its pixels take the wrong label; the labeler logs an
    error for one at startup.

`Project Settings → Tempo → Sensors → Label Type` (or `set_label_type`) chooses what the label
image carries:

| Label type | Each labeled pixel holds |
|---|---|
| `Semantic` (default) | Its class's `Label`. |
| `Instance` | An instance ID, 1–251: one per labeled actor, and one more per component that resolves a label of its own. |
| `Panoptic` | An instance ID for a countable object (a *thing*), or its class's `Label` for everything else (*stuff*). |

In `Instance` and `Panoptic` modes two flags control how instance IDs are reused:

- **Globally Unique Instance Labels** — don't reclaim IDs of destroyed actors. Changing the label
  type, table or an override re-labels live objects, which keep their IDs where they still need one.
- **Instantaneously Unique Instance Labels** — don't repeat IDs even after exhausting all 251.

Bounding-box requests use the label image to compute an axis-aligned 2D box per ID, attaching the
corresponding semantic ID via the labeler's instance→semantic map.

##### Panoptic mode

`Instance` mode gives an ID to every labeled actor and component, which goes wrong in a large
scene in three ways. `Panoptic` mode addresses each:

- **Stuff uses up the IDs.** Where every road and building mesh is labeled separately, 251 IDs run
  out and unrelated objects start sharing them. Set a row's `bPanopticInstanced` to `false`
  (default `true`) for a class with no countable objects, such as road, building or sky. Every
  object the row labels then takes the row's own `Label` as its instance ID, so the class costs
  one ID however many objects it covers. (A stuff row with `Label` 0 costs none: its objects stay
  unlabeled in the image.) Rows that share a `Label` must agree on the flag.
- **One object is split into several.** A label table can list a vehicle's meshes under the same
  row as the vehicle actor, so that the vehicle is still labeled when something else draws those
  meshes. In `Instance` mode each of those mesh components then gets an ID of its own, and one
  car becomes several "cars", each with its own box. In `Panoptic` mode a component whose class
  is the same as its actor's takes the actor's ID. If the actor has a different class or none,
  components of one class that are attached one under another share an ID: wheels attached to a
  body are one car, while same-class components that merely belong to one actor (the cars of a
  parking-lot actor, each attached to its root) stay separate objects. A component of a
  *different* class than its actor (a row of its own for wheels, say) still gets its own ID.
- **Many objects are drawn as one.** An instanced static mesh component draws many copies of a
  mesh — Mass traffic and crowds draw every far-off car or person of a model with one — and they
  all carry the component's one label, so the copies can't be told apart. In `Instance` mode the
  component gets one instance ID, and one bounding box spanning every copy. In `Panoptic` mode it
  takes its class's `Label` instead, like COCO's *crowd*: "some cars, no particular one".

So in the `Panoptic` label image, a pixel holding a row's `Label` means "this class, no particular
object". Every row's `Label` is reserved for that, and never allocated to an object, which leaves
251 less the number of rows for things. A class ID maps to itself in the instance→semantic map,
and bounding-box responses leave it out, since its pixels describe no single object.

`bPanopticInstanced` is ignored in the other two modes.

#### Inspecting and editing labels from a client

Everything above is also reachable over the API, which is what you want when generating datasets
across many scenes rather than hand-editing a `DataTable`. Reading what's in effect:

| RPC | What it does |
|---|---|
| `get_semantic_classes` | List the semantic classes in the label table, and what each one matches. |
| `get_all_actor_labels` | Every actor's current label. |
| `get_labeled_actor_types` | The actor classes the table assigns labels to. |
| `get_all_static_mesh_types` | Every static mesh rendered in the world, with instance counts and current label. |
| `get_all_skeletal_mesh_types` | The same for skeletal meshes. |
| `get_instance_to_semantic_id_map` | Map instance IDs back to semantic IDs, for decoding instance label images. |
| `get_label_table_as_json` | The whole table, in exactly the format `load_label_table` reads. |

Per-entry overrides, each taking `-1` to revert to whatever the table says:

| RPC | What it does |
|---|---|
| `set_actor_type_semantic_id` | Assign a semantic ID to an actor class. |
| `set_actor_tag_semantic_id` | Assign a semantic ID to an Actor tag — beats the actor's class. |
| `set_static_mesh_type_semantic_id` | Assign a semantic ID to a static mesh — beats both of the above. |
| `set_skeletal_mesh_type_semantic_id` | The same for a skeletal mesh. |

These sit in a layer *above* the table and survive a `load_label_table`, so clear one with `-1` if
you want a newly loaded table to decide.

The two mesh RPCs are each strict about their asset type: a skeletal mesh path handed to
`set_static_mesh_type_semantic_id` is rejected rather than silently accepted, so an override always
shows up in the `get_all_*_mesh_types` call that can read it back.

Whole-table and mode changes, each of which re-labels the world in place:

| RPC | What it does |
|---|---|
| `load_label_table` | Replace the entire table from a JSON string (`json`) or a file (`json_file`) — Unreal's DataTable JSON format, an array of rows keyed by `"Name"`. Supersedes the configured `SemanticLabelTable` until the world is torn down. Send it with neither field set to go back to the configured table. A table that fails to import *or* to validate is rejected whole, leaving the active one in place. |
| `set_label_type` | Switch between `LT_SEMANTIC`, `LT_INSTANCE` and `LT_PANOPTIC`. |
| `set_instance_label_uniqueness` | Set the two instance-ID reuse flags. Governs future allocations only — already-labeled objects keep their IDs. |
| `set_label_row_overrides` | Set the `OverridableLabelRowName` / `OverridingLabelRowName` pair driving the subsurface-color per-pixel override, or clear both to disable it. Live sensors pick it up without a capture restart. |

!!! tip "Fetch, edit, load"

    `get_label_table_as_json` emits rows — and the entries within each row — in sorted order, so
    two fetches of the same table are byte-identical and a diff shows only what you changed. Round
    trip it: fetch, edit, `load_label_table`.

    `load_label_table` checks the table before installing it and rejects the whole request with the
    list of problems, so a typo'd asset path, a label ID outside 0–251, a missing or non-zero
    `NoLabel` row, or an actor type / mesh / tag two rows both claim comes back as an error rather
    than as quietly wrong images.

    Note that `set_label_row_overrides` names its rows by name, and those names are held separately
    from the table. Loading a table without those rows disables the per-pixel override and logs a
    warning — re-send `set_label_row_overrides` after a load that renames them.

## Timing: pipelined or synchronous

In `FixedStep` time mode the default is to block the game thread until each frame's sensor data is
ready, so gRPC clients receive data with the simulation frame it was captured in.

Setting `Project Settings → Tempo → Sensors → Pipelined Rendering = true` lets the game thread
continue while game / render / readback run in parallel — higher throughput at the cost of 1–2
frames of latency. Each measurement carries the correct `capture_time_s` and `sequence_id`
regardless, so a client always knows which simulation frame it is looking at.

A camera stream never receives a frame older than it asked for. Its first image is captured after
the stream opened, so it reflects whatever the client did before opening it, such as moving the
camera. Each later image is newer than the one before it. Streams of different types opened
together before a step (color, depth, labels and bounding boxes, say) are answered by that step's
capture, as long as their requests reach the sim before it.

`set_pipelined_rendering_enabled` flips the same switch at runtime. The barrier reads it fresh
every frame, so the change lands on the next one — no sensor teardown, no reconfigure. Useful for
running a scene fast and then dropping into lockstep for the frames you actually want to capture.

Pipelined or not, the GPU is held to at most `Max GPU Frames In Flight` (default 1) render-thread
frames behind. A windowed process gets exactly that bound from the viewport present; one rendering
with `-RenderOffScreen` has no present, and nothing else in the engine waits for the GPU. That matters
because the Vulkan RHI recycles uniform-buffer memory and descriptor pools a fixed number of
render-thread frames after release (`r.Vulkan.NumFramesToWaitForResourceDelete`, 2 by default)
without a GPU sync point, so a GPU further behind than that reads memory that has been handed to
someone else — `VK_ERROR_DEVICE_LOST` with a `READ_INVALID` fault in the camera's stitch draws. On a
saturated GPU with a sim stepping faster than its cameras capture, the lag reaches thirty-plus frames
and the device is lost within minutes. The throttle writes a GPU fence each render-thread frame and,
before a frame ends, waits on the one from `Max GPU Frames In Flight` frames earlier. It lives for the
whole process, not per world, since GPU lag does not reset at a level change.

A bound of 1 does not undo pipelined rendering: the game thread, the render thread and the GPU still
overlap by a frame each. It only forbids a deeper GPU backlog, which is free whenever every frame
captures and costs throughput only when cheap frames sit between two captures (a 100 Hz sim with 5 Hz
cameras has nineteen, and the GPU idles through them: 62% utilization, 38% fewer images per second).
A project in that regime may raise the bound above its cheap-frame count, but must then raise the
console variable above the bound, and that variable holds every freed GPU resource for the delay. Its
VRAM cost is the delay times the memory the project frees per frame, and a project that frees a lot
per frame (rebuilt geometry, say) can exhaust VRAM and spill to host memory, which costs far more
than the throttle's stall ever would. The module warns whenever the two settings are inconsistent. Every minute the
throttle logs how far behind the GPU ran (separately from any backlog on the RHI thread, which is not
GPU lag) and how often it waited, so a run's log says whether the bound was ever needed.

## Performance notes

- Camera `bDepthEnabled` is toggled automatically by request demand. If no client is asking for
  depth, the camera transparently drops to the smaller (4-byte) pixel format.
- The sensor tick path defers reconfigures until reads have drained, so changing `LensParameters`,
  `SizeXY` and friends mid-stream is safe — but does not take effect until the in-flight queue
  empties.
- `Max Camera Render Buffer Size` (default 4) caps how far a sensor can fall behind. Captures past
  this are skipped with a warning.
- The plugin patches an `FRayTracingScene` engine bug
  (`bEnableRayTracingSceneReadbackBuffersOverrunWorkaround`, on by default) that otherwise crashes
  when many ray-tracing-using scene captures run in one frame.
- Lidar participating media add, per tile, the engine's fog passes (already paid in color mode;
  new in no-color mode, where fog is otherwise disabled), a compute pass that evaluates the fog at
  `MediaRangeBins` ranges per pixel, an opacity-only rasterization of the visible translucent
  primitives (bounded by the same overdraw the camera pays for them, with a far cheaper pixel
  shader), a resolve pass, an 8-byte-per-pixel second readback and a transient 3D texture of
  `MediaRangeBins` × 12 bytes per rendered pixel. Off, none of it exists.

## Architecture, briefly

Every Tempo sensor inherits `UTempoSceneCaptureComponent2D`, which extends
`USceneCaptureComponent2D` with dynamic pixel-buffer formats, time-mode-aware blocking, a ring of
staging textures for GPU→CPU readback, and a distortion-map texture utility.

Sensors that need multiple perspective views per capture — today `UTempoCamera` and
`UTempoLidar` — further inherit `UTempoTiledSceneCaptureComponent`, which owns the shared atlas
render target, the texture-read queue, the capture timer, and the per-tile reconfigure/retention
plumbing.

Multi-tile rendering goes through `TempoMultiViewCapture::RenderTiles`, a small wrapper that
mirrors engine-private `SceneCaptureRendering` logic to assemble one `FSceneViewFamily` with N
views — each with its own view rect, view state, post-process settings and projection matrix —
then renders it through one `FSceneRenderer`. This is the single biggest performance win in the
plugin versus the more obvious "one `USceneCaptureComponent2D` per tile" design.

The full sensor frame for a camera is approximately:

1. **Tile multi-view render** → atlas RT (HDR, label+depth bit-packed in alpha; or LDR
   direct-to-final-RT in the single-tile fast path).
2. **Aux unpack pass** → label+depth bytes RT.
3. **Color stitch + feather pass** → equidistant HDR RT.
4. **Proxy capture** → the camera's main capture, with a post-process material that swaps the HDR
   stitched output in for scene color before bloom / auto-exposure / tonemap. This runs your
   post-process settings on the stitched image.
5. **Merge pass** → packs (LDR color, label, optional depth) into the final RT.
6. **Staging copy + GPU fence** → readback target.

For lidar it is simpler: one multi-view render straight into a packed atlas, one staging copy.
With participating media on, a view extension gathered into that render alone adds, per tile
and before post-processing, a compute pass that builds the fog profile
(`TempoLidarParticipatingMedia.usf`), a mesh pass over the view's translucent batches with the
plugin's own material shaders (`TempoLidarMediaTranslucency.usf`) and a resolve pass, and writes
an 8-byte-per-pixel results texture that is copied to its own staging texture behind the atlas
copy, under the same fence.

!!! warning "Pinned engine version"

    `TempoMultiViewCapture` reproduces logic from engine-private `SceneCaptureRendering.cpp` and
    is pinned to UE 5.7 / 5.8 / 5.9 behind a `#error` guard. When upgrading the engine, re-diff
    against `SetupViewFamilyForSceneCapture`, `SetupSceneViewExtensionsForSceneCapture`,
    `CreateSceneRendererForSceneCapture`, and `UpdateSceneCaptureContent_RenderThread`.

## API reference

[:octicons-arrow-right-24: `TempoSensors` RPCs](../reference/api/tempo-sensors.md)
