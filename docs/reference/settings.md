# Settings

Tempo's plugin settings live in **Project Settings → Plugins**, and are stored in your project's
`Config/DefaultPlugins.ini` under `[/Script/<Module>.<Class>]` section headers.

!!! note "Some settings are also RPCs"

    Time mode, sim steps per second, main-viewport rendering, and control mode can all be changed
    at runtime over the API. The Project Settings value is the startup default.

## Tempo Core

`[/Script/TempoCore.TempoCoreSettings]`

### Time

| Setting | Type | Default | What it does |
|---|---|---|---|
| `TimeMode` | enum | `WallClock` | `WallClock` or `FixedStep`. See [Time](../concepts/time.md). |
| `SimulatedStepsPerSecond` | `int32` | `10` | Evenly-spaced steps per simulated second executed in Fixed Step mode. Clamped ≥ 1. |
| `StepsPerGameFrame` | `int32` | `1` | Fixed Step steps per game frame: the world ticks once every this many steps. Ignored in Wall Clock mode, where every frame is one step. See [Game frames](../concepts/time.md#game-frames). Clamped ≥ 1. |
| `MaxWallClockTimeStep` | `double` | `0.0` | Largest time step allowed in Wall Clock mode; `0.0` means no limit. **Non-zero violates Wall Clock's strict guarantee** at the step that would have exceeded the maximum. |

### Server

| Setting | Type | Default | What it does |
|---|---|---|---|
| `ServerTransport` | enum | `Tcp` | Whether the server listens on a TCP port or a **Unix domain socket**. Only one at a time. A socket is reachable only from the same machine, and lets several sims share a machine without competing for ports. Linux and macOS only. |
| `ServerPort` | `int32` | `10001` | The port the Tempo gRPC server listens on, with the `Tcp` transport. 1024–65535. Overridable with `-ServerPort=` on the command line, which also selects `Tcp`. |
| `ServerSocketPath` | `FString` | *(empty)* | The socket the server listens on, with the `UnixSocket` transport. A bare name (`sim-a.sock`) goes in a short, user-private directory (`$XDG_RUNTIME_DIR/tempo` on Linux, `/tmp/tempo-<uid>` on macOS); anything else is a path. Empty means `tempo.sock` in that directory. Overridable with `-ServerSocket=` on the command line, which also selects `UnixSocket`. |
| `bExitOnServerStartFailure` | `bool` | `true` | Whether a **packaged, headless** sim that cannot claim its endpoint logs the error and exits (status 78 on Linux and Windows) instead of running on without a server. The editor and a windowed game only ever log the error, whatever this is set to. Overridable for one run with `-AllowServerStartFailure`. |
| `ServerCompressionLevel` | enum | `None` | Compression for server messages. **No compression is fastest when the client is on the same machine**; compression may reduce bandwidth across a network. |
| `MaxEventProcessingTimeMicroSeconds` | `int32` | `1000` | How long to spend processing gRPC events each tick. **Ignored in Fixed Step mode**, where all received events are processed every tick. 1–10000. |
| `MaxEventWaitTimeNanoSeconds` | `int32` | `1000` | How long to wait for an event to arrive on each check. 1–10000. |

### Shared memory

Console variables, not Project Settings: set them under `[SystemSettings]` in
`Config/DefaultEngine.ini`, in the console, or with the `set_console_variable` RPC. See
[Shared memory](../clients/connecting.md#shared-memory).

| Variable | Default | What it does |
|---|---|---|
| `Tempo.SharedMemory` | `1` | Whether to offer shared memory to clients on the same machine, for large `bytes` fields. Applies to streams opened after it changes. |
| `Tempo.SharedMemory.MinBytes` | `65536` | The smallest `bytes` field that goes through shared memory. Smaller ones go over gRPC. |
| `Tempo.SharedMemory.Slots` | `3` | Messages each stream's buffer holds, 1 to 64. More tolerates a burstier client and uses proportionally more memory. Applies to buffers made after it changes. |

### Packaging

| Setting | Type | Default | What it does |
|---|---|---|---|
| `bAssignLevelsToIndividualChunks` | `bool` | `false` | Assign each level its own chunk during packaging. **Requires** the project packaging settings `UsePakFile` and `GenerateChunks`. |

### Rendering and control

| Setting | Type | Default | What it does |
|---|---|---|---|
| `bRenderMainViewport` | `bool` | — | Whether to render the main viewport. Turning it off saves performance when only sensors matter. |
| `DefaultControlMode` | enum | `None` | The control mode to start in. |

### World settings

`ATempoWorldSettings` extends `AWorldSettings`, so these are per-level, under **World Settings**:

| Setting | Type | Default | What it does |
|---|---|---|---|
| `Manual Default Exposure Compensation` | `bool` | `false` | Whether to use a manually specified default exposure compensation. |
| `Default Exposure Compensation` | `float` | `0.0` | The manual value, −15 to 15. The **Set Default Exposure Compensation** button derives one from the level's directional light. |

## Tempo Sensors

`[/Script/TempoSensors.TempoSensorsSettings]`

### Labels

| Setting | Type | Default | What it does |
|---|---|---|---|
| `SemanticLabelTable` | `DataTable` | — | Maps Actor classes, Actor tags, Static Mesh assets, Skeletal Mesh assets and component tags to semantic labels. In `Instance` mode, every instance of an object appearing in this table is labeled. Can be replaced at runtime with `load_label_table`. |
| `LabelType` | enum | `Semantic` | `Semantic`, `Instance` or `Panoptic`. |
| `bGloballyUniqueInstanceLabels` | `bool` | `false` | Don't reclaim instance IDs of destroyed actors. (Instance and Panoptic modes only.) |
| `bInstantaneouslyUniqueInstanceLabels` | `bool` | `false` | Don't repeat instance IDs even after exhausting all 251. (Instance and Panoptic modes only.) |

[:octicons-arrow-right-24: Working with labels](../plugins/tempo-sensors.md#working-with-labels)

### Camera

| Setting | Type | Default | What it does |
|---|---|---|---|
| `ColorImageEncoding` | enum | `BGR8` | Encoding for color images — `RGB8` or `BGR8`. |
| `MaxCameraDepth` | `float` | `100000.0` (1 km) | Expected maximum depth for a camera depth image, in cm. |
| `SceneCaptureGamma` | `float` | `2.2` | Gamma for simulated scene captures. |
| `OverridableLabelRowName` | `FName` | none | A label row that a per-pixel subsurface-color value may override. |
| `OverridingLabelRowName` | `FName` | none | The label used wherever a non-zero subsurface color is found on an object labeled `OverridableLabelRowName`. |

### Lidar

| Setting | Type | Default | What it does |
|---|---|---|---|
| `MaxLidarDepth` | `float` | `40000.0` (400 m) | Expected maximum depth for a lidar return, in cm. |

### Advanced

| Setting | Type | Default | What it does |
|---|---|---|---|
| `bPipelinedRendering` | `bool` | `false` | In Fixed Step mode, let the game thread advance without waiting for sensor readback. Higher throughput, 1–2 frames of latency. Each measurement still carries the correct `CaptureTime` and `SequenceId`. Also settable at runtime with `set_pipelined_rendering_enabled`. |
| `MaxCamerasPerViewFamily` | `int32` | `0` | Render up to this many single-view cameras of one actor, or of actors attached to one (such as camera actors on one vehicle), as the views of one view family, so the scene and family setup are done once per family. `0`: every camera renders its own family. At most 16. Also settable at runtime with `set_max_cameras_per_view_family`. |
| `MaxTiledCamerasPerViewFamily` | `int32` | `0` | Render up to this many multi-tile cameras of one actor, or of actors attached to one, as one view family holding all their tiles. `0`: every camera renders its own family. At most 16. Larger families save more render time and need more GPU memory at once, since a family's scene textures are sized for all of its views together; more cameras than this form several smaller families. Also settable at runtime with `set_max_tiled_cameras_per_view_family`. |
| `MaxGroupedCameraSeparation` | `double` | `1000.0` | Cameras farther apart than this, in centimeters, are not rendered in one view family. Also settable at runtime with `set_max_grouped_camera_separation`, which takes meters. |
| `MaxRenderBufferSize` | `int32` | `4` | Max frames per camera to buffer before dropping, with a warning. |
| `bLimitGPUFramesInFlight` | `bool` | `true` | Cap how many render-thread frames the GPU may fall behind, as a viewport present would. An off-screen process has no present, and the Vulkan RHI recycles uniform-buffer memory a fixed number of render-thread frames after release with no GPU sync; a GPU further behind than that reads recycled memory (`VK_ERROR_DEVICE_LOST`, `READ_INVALID`, typically in the camera stitch). The lag is measured and summarized to the log every minute either way. |
| `MaxGPUFramesInFlight` | `int32` | `1` | The bound: frames of GPU work that may be outstanding when a render-thread frame ends. `1` is what a viewport present enforces; game thread, render thread and GPU still overlap by a frame each, so pipelined rendering keeps its parallelism, and it is free whenever every frame captures. It costs throughput only with cheap frames between captures. Must stay below `r.Vulkan.NumFramesToWaitForResourceDelete` (engine default `2`); the module warns whenever the two are out of step. Raising both is possible but the delay holds every freed GPU resource that many frames: its VRAM cost is the delay times the memory freed per frame, and a project that frees a lot per frame can exhaust VRAM and spill to host memory, which is far slower than the throttle's stall. |
| `bEnableRayTracingSceneReadbackBuffersOverrunWorkaround` | `bool` | `true` | Works around an `FRayTracingScene` buffer-overrun bug that otherwise asserts when many ray-tracing scene captures run in one frame. |
| `RayTracingSceneMaxReadbackBuffersOverride` | `uint32` | `128` | Size of the `FRayTracingScene` readback rings when the workaround is on. Must exceed (RT renders per frame) × (GPU frames in flight + margin). |
| `bEnableRayTracingSceneReadbackBuffersReleaseWorkaround` | `bool` | `true` | Stops `FRayTracingScene::EndFrame` deleting readback buffers with copies still in flight. Needed when a sensor renders *without* ray tracing while something else builds the RT scene for the same `FScene`. Costs some retained render memory. |
| Materials (`CameraPostProcessMaterial*`, `CameraStitch*`, `CameraProxyTonemapMaterial`, `LidarPostProcessMaterial*`) | `MaterialInterface` | from `TempoSensors/Content/Materials/` | The materials driving the capture pipeline. Defaults are used when unset; override only if you know the exact texture-parameter contract each one expects. |

## Tempo Agents

`[/Script/TempoAgents.TempoAgentsSettings]`

| Setting | Type | Default | What it does |
|---|---|---|---|
| `MaxThroughRoadAngleDegrees` | `float` | `15.0` | Maximum angle between roads entering an intersection before they are rejected as potential "through" roads. |

## Tempo Carla Bridge

`[/Script/TempoCarlaBridge.TempoCarlaBridgeSettings]`

| Setting | Type | Default | What it does |
|---|---|---|---|
| `bReplaceCarlaSensors` | `bool` | `false` | Whether CARLA's `sensor.camera.rgb`, `sensor.camera.depth`, `sensor.camera.semantic_segmentation`, any of those with `_fisheye`, and `sensor.lidar.ray_cast` spawn [Tempo's sensors](../plugins/tempo-carla-bridge.md). Read as a map loads. Also `-TempoCarlaReplaceSensors` on the command line. |
| `bUseCarlaPostProcess` | `bool` | `true` | Whether cameras take the CARLA sensor's exposure, tone and other post-process settings rather than Tempo's. |
| `bShareCameraRenders` | `bool` | `true` | Whether depth and semantic segmentation cameras take their images from the render of a camera with the same pose, image size and field of view. |
| `bUseCarlaLabels` | `bool` | `true` | Whether the first semantic segmentation camera gives every Tempo sensor CARLA's classes and IDs, in place of the project's label table. |
| `bUseCarlaIntensity` | `bool` | `true` | Whether lidar intensity is CARLA's, from distance alone, or Tempo's, which also depends on the angle of incidence. |
| `bSimulateLidarParticipatingMedia` | `bool` | `false` | Whether fog, dust and smoke affect the lidar. Off, and with CARLA's intensity, the lidar renders depth alone, which costs less. |
| `LidarBeamDivergence` | `float` | `0.35` | Width of a lidar beam in degrees, which sets the resolution the lidar renders at. |

## Tempo ROS

`[/Script/TempoROS.TempoROSSettings]`

| Setting | Type | Default | What it does |
|---|---|---|---|
| `FixedFrameName` | `FString` | `map` | The "fixed" coordinate frame all ROS TF transforms are relative to. |
| `bPublishClock` | `bool` | `true` | Publish world time on `/clock`. **Disable when another node is the ROS time authority** — only one publisher is allowed on `/clock`. |
| `ROSDomainID` | `int32` | `0` | Isolates ROS domains on one local network. 0–101. |
| `RMWImplementation` | enum | — | The middleware implementation. **On macOS only CycloneDDS is supported.** |
| `CycloneDDS_URI` | `FilePath` | — | Path to a CycloneDDS XML config. Required for [shared-memory transport](../plugins/tempo-ros.md). |

## Setting them from a client

Any of these can also be read and written at runtime through TempoWorld's property API, since they
are ordinary `UPROPERTY`s on a `UDeveloperSettings` object — with the usual caveat that raw
property values are **not** unit-converted.

[:octicons-arrow-right-24: Getting and setting properties](../plugins/tempo-world.md#getting-and-setting-properties)
