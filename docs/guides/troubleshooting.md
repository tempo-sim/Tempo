# Troubleshooting

## Build and setup

### Third-party deps are out of sync

If you set up with `Setup.sh -skip-hooks`, nothing re-syncs automatically when you change Tempo
commits. Run it yourself:

```bash
Plugins/Tempo/Scripts/SyncDeps.sh
```

### `Unable to create toolchain 'TempoVCToolChain'`

Your `*.Target.cs` files still select a toolchain Tempo no longer provides. Run `Setup.sh` — it
removes the selection an earlier `Setup.sh` added, and points out one added any other way. See
[Engine mods removal](../migration/engine-mods-removal.md).

### `warning CS0436: The type 'TempoModuleRules' ... conflicts with the imported type`

Your engine's UnrealBuildTool was modified by an earlier version of Tempo and still contains its
own `TempoModuleRules`. The build is fine — the compiler prefers Tempo's current class, as the
warning itself says — but restore the engine to the way Epic ships it when convenient. See
[Engine mods removal](../migration/engine-mods-removal.md).

### `The engine source file ... was not found`

Tempo generates part of `TempoAgentsEditor` from the engine's ZoneGraph plugin source, which every
standard Unreal installation includes (no optional component is involved). A trimmed or custom
engine distribution without `Engine/Plugins/Runtime/ZoneGraph/Source` cannot build Tempo.

### `CS0101: already contains a definition for 'MassTraffic'`

```text
MassTraffic.Build.cs(5,14): error CS0101: The namespace '<global namespace>' already
    contains a definition for 'MassTraffic'
...
Expecting to find a type to be declared in a target rules named 'CitySampleEditorTarget'.
```

Your project has two plugins of the same name — usually because Tempo was added to a CitySample
project, which ships its own `Traffic` and `RuleProcessor`. Unreal compiles all of a project's
plugin rules into one C# assembly before it arbitrates between same-named plugins, so this fails
before anything can pick a winner. The trailing "Expecting to find a type" line is a consequence,
not a separate problem: the rules assembly never compiled, so no targets were found.

`Setup.sh` handles this, so the usual fix is that it hasn't been run since Tempo was added. To do
just this step:

```bash
Plugins/Tempo/Scripts/DisableConflictingPlugins.sh
```

It renames the host project's descriptor to `*.uplugin.disabled-by-tempo` and leaves the rest of
those plugins on disk. `-restore` undoes it.

[:octicons-arrow-right-24: Traffic as a drop-in replacement](../plugins/traffic.md#drop-in-replacement-for-citysamples-traffic)

### A prebuild step fails on a path that no longer exists

```text
can't open file '.../Plugins/Tempo/TempoROS/Content/Python/gen_ros_idl.py': [Errno 2] No such file or directory
Custom build step .../PreBuild-1.sh terminated with exit code 2
```

A plugin that contributes prebuild steps has moved since your last build — usually
[TempoROS moving out of Tempo](../migration/ros-opt-in.md) — and UnrealBuildTool is running the
command lines it cached for the old location.

Rebuilding does not clear it. UBT runs a target's cached prebuild scripts *before* it validates the
makefile that holds them, so the stale script fails and aborts the build before the check that would
have noticed the move ever runs. Nothing rewrites those scripts while that makefile still loads.

`Build.sh` and `Package.sh` handle this for you, by deleting the makefile — and nothing else, so the
build stays incremental. If you build another way (an IDE, `RunUAT` directly), either run the script
yourself or delete the makefiles by hand:

```bash
Plugins/Tempo/Scripts/DiscardStaleBuildSteps.sh
# or, from the project root
rm Intermediate/Build/*/*/*/*/Makefile.bin
```

### `GenROSIDL` prebuild fails with a `TypeError` from `em.py`

```text
TypeError: '>' not supported between instances of 'str' and 'int'
```

A known, intermittent TempoROS issue — still being debugged. For whatever reason it seems more
likely to happen over SSH. Re-running the build usually gets past it.

## Connecting

### The client can't reach the server

Check the sim's log for:

```text
LogTempoCore: Display: Tempo gRPC server listening on 0.0.0.0:10001
```

If the server never came up, the log says why:

```text
LogTempoCore: Error: Could not start Tempo gRPC server: could not bind 0.0.0.0:10001. Another process is most likely already listening there. Pass -ServerPort=<port> to use another port.
```

Something else already holds the port — often another Tempo instance. Give one of them a different
port with `-ServerPort=10002`, and point the client at it.

On Linux and macOS you can sidestep ports entirely by giving each sim a Unix domain socket
(`-ServerSocket=sim-a.sock`) instead.

[:octicons-arrow-right-24: Connecting to a server](../clients/connecting.md)

### The sim refuses to start on a socket

```text
LogTempoCore: Error: Could not start Tempo gRPC server: another server is already listening on /run/user/1000/tempo/sim-a.sock
```

Another sim already owns that socket. Unlike a stale file left by a crash — which the next server
cleans up — a live listener is never displaced, so give this one a different name. Two other
refusals come from the path itself:

```text
LogTempoCore: Error: Could not start Tempo gRPC server: socket path is 137 bytes, but this platform allows at most 103: ...
```

A socket address cannot carry a path that long (the cap is 103 bytes on macOS, 107 on Linux). Use a
bare name, which lands in the short per-user directory, or pick a shorter path.

```text
LogTempoCore: Error: Could not start Tempo gRPC server: /tmp/sim-a.sock exists and is not a socket
```

Something other than a socket is in the way. The server will not delete it; move it or choose
another name.

### When a failed start exits the sim

A **packaged, headless** sim — one run with `-nullrhi` or `-RenderOffScreen`, as it is under test and
in CI — does not run on when it cannot claim its endpoint. It logs the error above, follows it with

```text
LogTempoCore: Error: Exiting: no client could reach this headless sim without a server. Pass -AllowServerStartFailure to run on without one.
```

and shuts down with exit status **78**. Such a sim has no window to put a warning in and usually
nobody watching it, so one that ran on without a server would surface only as every client failing to
connect, a long way from the actual problem. (The status is carried on Linux and Windows. Mac has no
engine implementation that carries it, so a Mac sim exits `0` and the log is what names the failure.)

Everywhere else — an editor session, or a game with a window — the sim keeps running on the logged
error, since the message is visible there and the endpoint can be corrected on the spot in **Project
Settings**. To make a packaged, headless sim behave that way too, set `bExitOnServerStartFailure` to
false or pass `-AllowServerStartFailure` for a single run.

[:octicons-arrow-right-24: Server settings](../reference/settings.md#server)

### "Tempo shared memory is unavailable"

The client is on the sim's machine but can't open its shared memory, usually because it is in a
container with its own `/dev/shm`, or runs as another user. Nothing is lost: payloads arrive over gRPC
instead. Share `/dev/shm`, or set `TEMPO_SHARED_MEMORY=0` in the client to silence the warning.

The sim's own warning, `Could not size a ... shared-memory segment (is /dev/shm full?)`, means the
memory ran out. Enlarge it (`--shm-size` in Docker) or stream less.

`could not map a larger shared-memory segment`, in the client's output or the sim's log, means the same
for a stream whose messages grew: the ones that no longer fit its first buffer go over gRPC.

[:octicons-arrow-right-24: Shared memory](../clients/connecting.md#shared-memory)

### An async stream dies when I call the API from another thread

The gRPC channel is bound to the event loop that created it. Calling the **synchronous**
`tempo_sim` API from a different thread rebuilds the channel and kills any async streams running
on it.

Marshal calls onto the loop that owns the channel — `asyncio.run_coroutine_threadsafe(...)` —
instead of calling the sync API from the other thread. `tempo_panel.py`'s `AsyncBridge` in the
example clients is a working pattern.

### Everything works in Jupyter except the sync calls

All notebook code runs in an `async` context, so you must always `await` Tempo calls there.

## World control

### `set_actor_transform` does nothing

Since v0.3.0 the transform RPCs are **partial updates**, and presence — not value — decides what
gets applied. `set_actor_transform(actor="X", transform=Geometry.Transform())` supplies nothing
and is therefore a no-op. It used to reset the actor to the origin.

Spell the reset out if you meant it, or use `set_actor_location` / `set_actor_rotation`, which are
not partial.

[:octicons-arrow-right-24: Migrating to v0.3.0](../migration/v0.3.0.md)

### My actor name works in the Editor but not in the packaged build

Packaged actors get unique names that are not the Editor labels. Query for actors and use the
names from the responses.

[:octicons-arrow-right-24: Naming](../concepts/naming.md#actors)

### A property set is silently in the wrong units

`set_property`, `get_property` and `call_function` are **not** unit-converted — they read and
write the raw `UPROPERTY`, so a distance is in centimeters and a rotator in degrees. The
deprecated typed setters differ: their rotators, quats and transforms *are* converted.

[:octicons-arrow-right-24: Units and coordinates](../concepts/conventions.md#the-exception-set_property)

## Sensors

### Lidar or depth values decode as garbage

Since API v0.2.0 the per-return and per-pixel arrays are `bytes`, not repeated numerics. Use
`np.frombuffer`, not `np.asarray`.

`labels` is the dangerous one: old varint-encoded `repeated uint32` and new fixed 4-byte
little-endian `bytes` share a wire type, so an old client decodes garbage from a new server with
no error raised.

[:octicons-arrow-right-24: Sensor payload migration](../migration/sensors-v0.2.0.md)

### Frames are being dropped with a warning

`Project Settings → Tempo → Sensors → Max Camera Render Buffer Size` (default 4) caps how far a
sensor can fall behind. Captures past that are skipped with a warning. Either lower the sensor's
`RateHz`, or enable `Pipelined Rendering` to let game / render / readback run in parallel.

### A property change on a streaming sensor doesn't take effect

Reconfigures are deferred until in-flight reads have drained, so they never tear mid-frame. The
change applies once the queue empties.

### The sim crashes during ray tracing with many scene captures

TempoSensors ships a workaround for an `FRayTracingScene` engine bug, on by default
(`bEnableRayTracingSceneReadbackBuffersOverrunWorkaround`). If you disabled it, re-enable it. See
the [settings reference](../reference/settings.md#tempo-sensors).

## Packaging and CI

### A cold CI package crashes

Pass `-skipiostore`. On a clean run iostore can't find engine content under `Saved/Temp`. Note
that iostore is enabled by `bUseIoStore` in `Config/DefaultGame.ini`, not by an `-iostore` flag.

### A packaged Mac sim can't bind its socket

```text
... Error in bind for address '/tmp/sim-a.sock': Operation not permitted
LogTempoCore: Error: Could not start Tempo gRPC server: could not bind unix:/tmp/sim-a.sock. Another process is most likely already listening there.
```

Despite the second line, nothing else is listening. `Operation not permitted` means the sim runs
under App Sandbox, which Unreal enables by default for a packaged Mac game and which does not let it
create a socket outside its container. Turn the sandbox off in the project's entitlements; see
[Packaging for macOS](packaging.md#packaging-for-macos).

### A packaged game with TempoROS won't start on Windows

This required a `PATH` entry in older versions; it no longer does. TempoROS stages the `rclcpp` DLLs
next to the packaged executable, which is where the Windows loader finds them without help — see
[Packaging](packaging.md#packaging-with-temporos).

If it still fails, check that you are on TempoROS `main`, the only branch Tempo `main` is tested
against.

## Still stuck?

Find us on [:fontawesome-brands-discord: Discord](https://discord.gg/bKa2hnGYnw), or open an
[issue](https://github.com/tempo-sim/Tempo/issues).
