# AGENTS.md — Tempo

Orientation for AI agents (and humans) working in this repository. Read this before making changes.

> Tempo is a collection of **Unreal Engine 5.7 / 5.8 / 5.9** plugins that turn Unreal into a
> programmable simulator for robotics and autonomy. It is not an application — it is a set
> of plugins that live in a host project's `Plugins/` directory (the reference host is
> [TempoSample](https://github.com/tempo-sim/TempoSample)). The current working directory
> is `.../<Project>/Plugins/Tempo`.

---

## 1. What Tempo is

Tempo exposes Unreal to external clients (Python / Rust / C++ / ROS 2) so they can drive a
simulation deterministically: control time, spawn and configure actors, command vehicles,
and stream synthetic sensor data. The design goal is to make Unreal's rendering and world
simulation accessible behind a clean, code-generated, language-agnostic API.

The two pillars to understand first:

1. **A gRPC server inside the engine.** `TempoCore` hosts one `FTempoServer` (default port
   `10001`; optionally a Unix domain socket instead, on Linux/macOS — see `TempoServerEndpoint.h`).
   Every plugin registers RPC services on it. Clients talk to the sim over gRPC.
2. **A code-generation pipeline.** `.proto` files are the source of truth. A pre-build step
   compiles them into C++ stubs *and* ergonomic Python / Rust client libraries. You almost
   never hand-write client code or wire serialization.

---

## 2. Plugin map

Each top-level `Tempo*` directory is an Unreal plugin (`<Name>/<Name>.uplugin`,
`<Name>/Source/<Module>/`). Source files: ~ values exclude vendored third-party.

| Plugin | Purpose | Depends on |
|---|---|---|
| **TempoCore** | gRPC server, time control (pause/play/step, wall-clock vs fixed-step), settings, subsystem base classes, the proto→client codegen, vendored gRPC. The foundation everything else builds on. | — |
| **TempoSensors** | Synthetic sensors: camera (RGB / depth / semantic+instance labels / 2D bounding boxes / H.264 video) and lidar (point clouds, per-beam calibration, reflectivity). Multi-tile wide-FOV / fisheye lens models, GPU readback, streaming. | TempoCore, AV/NV/AMF/WMF/VT codecs |
| **TempoWorld** | World manipulation by reflection: spawn/destroy actors & components, get/set *any* `UProperty`, query actor state (pose/velocity/bounds), overlaps, raycasts. | TempoCore |
| **TempoMovement** | Drive pawns/vehicles: normalized throttle/steer (open-loop), velocity/acceleration commands (closed-loop), kinematic bicycle/unicycle + Chaos vehicle models, AI move-to. | TempoCore |
| **TempoAgents** | Large-scale traffic/crowd agents on Unreal **Mass** (ECS) + **ZoneGraph**; StateTree behaviors; gRPC map-query service (lanes, zones, traffic-light state). | TempoCore, External/Traffic, External/ZoneGraph |
| **TempoGeographic** | Georeferencing (WGS84 ↔ Unreal cartesian), sim date/time, sun position. | TempoCore |
| **TempoPCG** | Custom Procedural Content Generation nodes (runtime grass LOD, debris scatter). | TempoCore |
| **TempoROS** | Native ROS 2 (rclcpp) embedded in Unreal — no external bridge process. Fetches a large ROS tree under `Source/ThirdParty/rclcpp`. Custom `.msg`/`.srv` codegen. **Not in this repo** — a separate repository ([tempo-sim/TempoROS](https://github.com/tempo-sim/TempoROS)) added to the host project's `Plugins/` beside Tempo. Ordinary plugin there: enabled by default. Only `main` is guaranteed against Tempo `main`. | — |
| **TempoROSBridge** | Maps Tempo gRPC services ↔ ROS topics/services. One submodule per domain (Core/Sensors/Movement/Geographic). *Opt-in: `EnabledByDefault: false`, so a project that ignores it never builds it — and its `TempoROS` reference is never resolved, which is why Tempo can ship it with TempoROS absent.* | TempoROS (supplied by the host project) + the bridged plugin |
| **TempoCarlaBridge** | Tempo's cameras and lidar as CARLA sensors, for unmodified CARLA clients: a low-friction way for a CARLA project to add Tempo. *Opt-in, as TempoROSBridge is, and for the same reason: its `Carla` reference is only in a CARLA project.* Nothing here or in CI builds it. | TempoSensors + Carla (supplied by the host project) |

`External/` holds **vendored / forked Epic plugins**: `Traffic` (MassTraffic sample),
`ZoneGraph`, `RuleProcessor` (PointCloud). Treat these as third-party — they have their own
conventions and the only existing automation tests in the repo (in `RuleProcessor`). Don't
restyle them to match Tempo.

---

## 3. The core architecture pattern (RPC services)

This is the single most important pattern. Every client-facing capability is an RPC service
implemented by a UE **subsystem** that registers handlers on the gRPC server.

**Flow:** `client stub → gRPC channel (:10001) → FTempoServer completion queue → handler delegate on a UObject subsystem → ResponseDelegate → client`

To add or understand a service:

1. **Proto** in `<Module>/Public/*.proto` or `Private/*.proto`. Conventions enforced by
   `gen_protos.py`: package defaults to the module name; **RPC names must be unique within a
   module** (the Python API is flattened per-module, no service prefix). Avoid Rust-keyword
   field names (`type`, `match`, `move`) — use qualified names like `actor_type`.
2. **Service provider**: a class implementing `ITempoServiceProvider`
   (`TempoCore/.../TempoServiceProvider.h`) — usually a subsystem deriving one of Tempo's
   base classes in `TempoSubsystems.h` (`UTempoGameWorldSubsystem`, etc., which guard against
   CDO/duplicate instantiation).
3. **Register** in `RegisterServices(FTempoServer&)` using `SimpleRequestHandler` (unary) or
   `StreamingRequestHandler`, binding the generated `AsyncService::RequestXxx` to a member
   function with signature
   `void Handler(const ReqType&, const TResponseDelegate<RespType>&) const`.
4. **Respond** by calling `ResponseContinuation.ExecuteIfBound(response, grpc::Status_OK)` —
   may be deferred (async).
5. The **codegen runs automatically** on the next build (PreBuildSteps in the `.uplugin`),
   producing C++/Python/Rust clients.

Reference implementations: `UTempoTimeServiceSubsystem`, `UTempoCoreServiceSubsystem`,
`UTempoWorldControlServiceSubsystem`, `UTempoSensorServiceSubsystem`.

**A handler can run between frames.** In FixedStep with `StepsPerGameFrame > 1`, the world ticks
once per game frame of that many steps, and a step that doesn't complete one runs between frames;
`ATempoWorldSettings` handles a client's RPCs between such steps. World time and delta seconds are
the latest step's, so a handler reads the right time with plain `GetWorld()->GetTimeSeconds()`.
Nothing else moves: actors don't tick, timers don't fire, Chaos doesn't step and `GFrameCounter`
stays put, until the game frame ticks over all of its steps. An RPC that changes the step grid,
loads a level or changes engine state declares `.GameFrameOnly()` at registration; while a game
frame is part-way through, its requests are held until the stepping client's Steps finish it (or,
if none comes within `Tempo.StepWaitTimeoutMs`, the game frame runs the rest of its steps), and
they're handled in its frame. Per-step work belongs on `ATempoWorldSettings::OnStep`.

**Large stream payloads go through shared memory** to a client on the same machine, by default.
`FTempoSharedMemoryStream` (`TempoSharedMemory.h`, which documents the layout) moves a streaming
response's top-level singular `bytes` fields of 64 KiB or more into a per-stream ring, and the generated
wrappers put them back; anything it can't move goes inline. Handlers and `.proto` files don't know about it.
Two statements of which fields are eligible must agree: `IsSingularBytes` in the server and
`shared_memory_fields` in `gen_common.py`, from which the generators tell each client its fields. The
segment layout is in the server, the three clients' `shared_memory` files and their tests: change those
together. User docs: `docs/clients/connecting.md#shared-memory`.

---

## 4. Codegen pipeline

`.proto` is the source of truth; generated code is committed (see
`TempoCore/Content/Python/API/tempo_sim/`, `TempoCore/Content/Rust/`).

- `TempoCore/Content/Python/gen_protos.py` — discovers all protos across plugins (respecting
  module deps), validates naming, runs `protoc` → C++ `.pb.{h,cc}` + Python `_pb2`/`_pb2_grpc`
  and the `_pb2.pyi` stubs (without which every message type is `Unknown` to a type checker), and
  re-exports protos for the C++/Rust generators.
- `TempoCore/Content/Python/gen_api.py` — introspects proto descriptors, uses Jinja2 to emit
  ergonomic per-module wrappers with sync + async variants (`tempo_sim.tempo_core`, etc.).
- Rust (`gen_rust_api.py`, opt-in `TEMPO_GEN_RUST_API=1`) and C++ (`gen_cpp_api.py`) generators.
- `TempoCore/Scripts/GenAPI.sh` builds/refreshes the `TempoEnv` venv and installs the Python pkg.
- A `.tempo_prebuild_cache.json` skips unnecessary regeneration. Its key does not include the target, so
  `gen_protos.py` always generates for the project's **editor** target's modules, whatever is being built:
  a game-target pass that ran uncached would otherwise prune the editor modules' clients as stale,
  and what a package ships would depend on cache state.

The Python API ships as **two distributions**: the canonical `tempo-sim` (this plugin's
`TempoCore/Content/Python/API`) and one named after the host project (`tempo-sample`, from the
project's own `Content/Python/API`), which carries that project's own services. Protos are
namespaced under their distribution, so clients import `tempo_sim.TempoSensors` and
`tempo_sample.<Module>`. `gen_naming.py` derives both names and classifies each module's owner.

### The reflected API (a second, separate pipeline)

`.proto` files are the source of truth for the *services*. Unreal's **reflection** is the source of
truth for a second, independent pipeline, the **reflected API**, that generates a typed class per
Unreal class (Python, Rust and C++), so a
scenario writes `truck.MaxSpeed = 1200.0` instead of
`set_property(actor=..., property="MaxSpeed", value=...)`. Its purpose is **drift detection**: when a
release regenerates it, a scenario using a property that was removed, retyped or made read-only
fails under Pyright instead of at runtime. See `TYPED_WORLD_API_PLAN.md`.

- **One classifier.** `TempoWorldReflection` decides what an `FProperty` or `UFunction` is — kind,
  accepted `Value` variants, writability, accessors, or unsupported-with-a-reason. Everything derives
  from it: the type string `GetProperties` reports, what `SetProperty` accepts, the typed getter, and
  the schema. Before it existed those had already drifted. **Do not add a fifth opinion.**
- **`TempoWorldSchemaWalk`** (runtime module) walks the classes; `TempoWorldEditor`'s
  `TempoWorldSchema` serializes `tempo_schema.json`; `DescribeClasses` serves the same walk over
  gRPC. One walk, so the generated stubs and a running sim cannot disagree.
- **Generation runs in the editor**, because metadata is editor-only (`WITH_METADATA` is
  `WITH_EDITORONLY_DATA`) and a cooked build cannot report a property's `BlueprintSetter` — 306 of
  them in TempoSample, each one a property the reflected API must write through its accessor rather than
  straight into memory.
- **…and is then filtered against the packaged build**, which is the authority on what ships — both
  halves of it. An editor has ~46% more classes than a packaged game (whole editor-only modules),
  and a stub for one of those type-checks and then fails at runtime. It also has **members a
  packaged class does not**: `AActor` declares seven `WITH_EDITORONLY_DATA` properties and eleven
  editor-only functions, and it is the root of two thousand classes. So the build reports its whole
  declared surface and `filter_schema.py` narrows to it, dropping what the build lacks and taking
  signatures, parameter names and flags from the build — a `CallFunction` argument is matched by
  name and a cooked build cases some differently. The invariant is that **the generated package
  declares nothing the build lacks**, which is what makes a build-sourced hash honest; a test
  asserts it. `Scripts/GenReflectedAPI.sh` runs the whole chain: walk → ask the build → filter →
  generate. `Package.sh` calls it (`TEMPO_SKIP_REFLECTED_API` / `TEMPO_REQUIRE_REFLECTED_API`).
- **Only the project generates it, never tempo-sim.** The classes go into the project's own client
  package and crate, as `tempo_sample.reflected` and `tempo_sample::reflected` (default-on
  `reflected` feature), beside the wrappers its protos generate, and into the C++ client as
  `tempo::reflected`; all generated and git-ignored. tempo-sim ships only the runtime. So the
  classes are exact for the build — its engine version down to the hotfix, its plugins, its
  Blueprints — and a project has none until it has packaged. (A published subset inside tempo-sim
  was built and reverted: it could describe only one engine version, the latest, for every
  project. `TYPED_WORLD_API_PLAN.md` §16 records it.)
- **The two halves of the project package are generated at different times** (wrappers at build
  time, types at package time, since the types need the packaged build), so `gen_project_package.py`
  owns everything in the package that is not generated code — manifest, `__init__`/`lib.rs`,
  `.gitignore` — derives it from what is on disk, and either side may be first; a project with no
  protos gets a package holding only types. The RPC generators count a package subdirectory as a
  proto module only if it holds `_pb2` files, which is what keeps `reflected` out of them.
- **`gen_py_classes.py`** emits three files per module: `.py` (class identity only), `.pyi` (the type
  surface, never imported) and `.meta.json` (what the runtime needs to build a request). Plus
  `py.typed`, without which a type checker ignores an installed package's stubs entirely.
- **`gen_rust_classes.py`** emits one file per module, off the same schema, behind
  `TEMPO_GEN_RUST_API` as the Rust RPC generator is. One file and not three because a generated Rust
  method already knows its property's type, its `Value` variant and its `BlueprintSetter` — the
  lookups the Python runtime does per access happen at generation time, so there is no metadata
  table to keep in step. Unreal's single inheritance is emitted as a chain of `Deref`, which is what
  makes an inherited member resolve and a derived handle coerce where a base one is wanted; names
  are snake_case there, which is the one deliberate divergence from Python's verbatim ones. See
  `TYPED_WORLD_API_PLAN.md` §15.
- **`tempo_sim.unreal`** is the hand-written runtime -- the handle base, Unreal's value types,
  `AssetRef`, the registry: everything in Unreal's own units -- and `tempo_sim.world` has the entry points
  (`get_actors`, `get_actor`, `spawn_actor`, `spawn_actor_deferred`, `batch`, `check_schema`) and
  is otherwise **the reflected API's mirror of `tempo_world`**, in SI as it is: the same functions, names and SI arguments,
  with handles where `tempo_world` takes names (`destroy_actor`, `add_component`,
  `set_actor_location`, `get_component_transform`, `stream_actor_state`, `raycast`, …). Keep it
  mirroring: a new actor- or component-addressed TempoWorld RPC gets a `world` twin in all three
  clients, and an `_async` twin in Python and Rust. Python's `world` writes each function once, as
  the async one, and derives the blocking one (`_blocking`); attribute access itself stays
  synchronous, so a coroutine writes in `async with world.batch()` and reads with
  `await world.get_async(lambda: ...)`, and a blocking call made inside a coroutine raises rather
  than deadlocking its own loop. The batch, capture and snapshot state is `contextvars`, not
  thread-local -- two tasks share a thread. Rust's async batch is `world::batch_async`, whose
  closure is synchronous because it only queues. A generated Rust crate registers its class table
  before `main` (`hierarchy.rs`, a static-initializer entry), so `check_schema` can come first.
  `tempo_sim::unreal` / `tempo_sim::world` are the Rust mirrors, hand-written in the same
  `Content/Rust/API/src` the generator otherwise owns (whitelisted in its `.gitignore`, as
  `context.rs` is). The reflected Rust API has two `unsafe` reinterpretations, both of a
  `#[repr(transparent)]` newtype: `unreal::upcast`, behind an `unsafe trait Class` whose "I am a
  newtype over `ObjectRef`" contract only the generator satisfies, and `AssetRef`'s `Deref` to its
  superclass's `AssetRef`, sound because the class is only a `PhantomData`. Generated Rust contains
  no `unsafe` block; its one `unsafe` is the `unsafe impl Class` each class carries, which states
  that newtype contract.
- **`gen_cpp_classes.py`** emits the reflected C++ API for the C++ client, behind
  `TEMPO_GEN_CPP_API`: a header per class (including its superclass, forward-declaring the rest), a
  header per module, enums, structs, assets and the hierarchy, with every definition out of line;
  `build_cpp_classes.py` compiles them into `libtempo_reflected` and installs it beside `libtempo`.
  The C++ surface mirrors Rust's (same `snake_case` names, `gen_classes_common.snake_case` with
  C++'s reserved words) but uses real inheritance. Every C++
  build here is capped by `gen_naming.build_jobs()` -- a bare `cmake --build --parallel` is `make -j`
  under the Makefile generator, which started three hundred compiles at once and ran a 64 GB
  machine out of memory. On Windows it counts the memory and commit free at that moment, since a
  neighbour's build can use up the commit limit, and `gen_naming.cmake_build` retries a failed build
  once with fewer jobs. Never bake the count into a compiler flag: it changes between runs.
  On Linux every one is clang with `-stdlib=libc++`
  (`gen_naming.cpp_compiler_args`, and each CMake project adds the flag), because the Linux
  `tempogrpc` is built against Unreal's libc++ and exports a `std::__1` API that a g++/libstdc++
  build cannot link. `Package.sh` ships `Packaged/API/Cpp` self-contained: headers, both
  archives, the vendored gRPC headers and the shared `tempogrpc` library (never the static archives),
  with `TempoConfig.cmake` for `find_package(Tempo)`. See `TYPED_WORLD_API_PLAN.md` §23.
- **Rerooting.** `filter_schema.py` points a class whose superclass the build lacks at its
  nearest kept ancestor, because both generators read a dangling superclass as "this class is a
  root", silently stripping every inherited member while the stubs still type-check.
- **The asset catalog comes from the packaged build alone.** `query_packaged_classes.py` asks the
  sim for every cooked asset and `filter_schema.py` writes them into the filtered schema's
  `assets`, less redirectors, Blueprints and World Partition's generated packages; both generators
  emit an `assets` module per mount point, with `AssetRef` typed by class. An editor's registry
  lists what the cook dropped, so a schema not narrowed against a build has no catalog at all.
- **A subsystem is addressed by its class.** The reflected API's requests carry `subsystem` as an alternative
  to `actor`/`component`, resolved in `GetObjectForName` by the kind of subsystem (world, game
  instance, engine, first local player); the clients' entry point is `world.get_subsystem`.
- **`diff_schema.py`** reports release-to-release drift and exits non-zero on anything breaking.
- **Drift is checked per entry, not per build.** Each class, struct and enum carries its own hash
  (`HashClass`/`HashStruct`/`HashEnum`; the header's whole-walk number is those folded together), and
  `check_schema` compares entry by entry over what the installed package has, so the report says
  *what* moved rather than only that something did. An entry the sim has and the package does not is
  deliberately not a finding: nothing written against the package can address it.
- **Both class registries hold a list.** Nothing stops a client installing more than one generated
  package, so neither `register_classes` may overwrite, and the metadata walk and Rust's `is_a`
  search every registration.

---

## 5. Build / run / package

All via `Scripts/` (`.sh` + `.bat` mirrors; run `.sh` under Git Bash on Windows). See also
the `reference_build_scripts` memory.

- **`Setup.sh`** (once): disables conflicting project plugins, downloads deps, installs git hooks
  that keep deps synced across checkouts. `-skip-hooks` only for active Tempo devs. If the host
  project has a TempoROS, it runs that plugin's own `Setup.sh` too (fetching `rclcpp`), and warns
  when the project enables TempoROSBridge without supplying TempoROS.
- **TempoROS is not vendored**, so nothing may assume a path for it. `Scripts/FindTempoROS.sh`
  (+ `.bat`) prints the plugin's directory or exits 1; `Setup.sh` and `SyncDeps.sh` go through it.
  `SyncDeps.sh` chains to TempoROS's own `SyncDeps.sh`, which is what lets CI sync everything with
  one call. **`Package.sh` needs no TempoROS knowledge at all**, and neither does any other way of
  packaging. TempoROS has no stage copy handler or other AutomationTool script module. A plugin's
  automation project is only built when UAT gets `-ScriptsForProject`/`-ScriptDir`, never for
  `-project=` alone, so one could never load unaided. Instead its `rclcpp.Build.cs` stages one name
  per versioned library (the install name/SONAME), so staging's dereferenced copies don't
  duplicate anything.
- **`Build.sh`** → UBT `<Project>Editor`. **`Run.sh`** → opens the editor. **`Package.sh`** →
  `RunUAT BuildCookRun` to `Packaged/`. **`Clean.sh`** wipes artifacts.
- **Engine path**: UE 5.7 lives at `/Users/Shared/Epic Games/UE_5.7` (path has a space —
  quote it). On Linux set `UNREAL_ENGINE_PATH`; Mac/Win auto-detect.

**No engine mods:** Tempo builds against Unreal exactly as Epic ships it, locally and in CI (which
uses Epic's image plus the thin, unpublished tool layer in `Dockerfile`). Don't add anything that
changes the engine installation. The old UnrealBuildTool toolchains (`TempoVCToolChain` etc.) are
gone, and a host `*.Target.cs` must not set `ToolChainName` to one
(`docs/migration/engine-mods-removal.md`). Automation projects (TempoROS's copy handler) reference
the engine's prebuilt assemblies under `Engine/Binaries/DotNET/AutomationTool`, never its C#
projects, which an installed engine cannot build. Engine *plugins* are not modified either:
TempoAgentsEditor instead compiles edited copies of three ZoneGraph source files, generated at
build time from the installed engine (`TempoAgentsEditor/EngineDerived/README.md`), and fails the
build on an engine version whose files it has no edits for. `TempoModuleRules` (`TempoCore/Source/TempoModuleRules`, a Build.cs in a folder of its own so UBT
compiles it into the project's rules assembly) auto-adds the `ProtobufGenerated` include paths and
is the base class for every Tempo `*.Build.cs`. gRPC/Protobuf/Abseil live in one shared library,
`tempogrpc`, shipped by TempoThirdParty beside the static archives; `TempoModuleRules` makes every
module link it, and no module may link the static archives beside it (a linker would take from the
archives even what the shared library exports, duplicating global state). Modules compile the
headers as DLL consumers (`PROTOBUF_USE_DLLS`, `ABSL_CONSUME_DLL`, set in `TempoCore.Build.cs`).
The DLL exports exactly the symbols in TempoThirdParty's `exports.def`, so a symbol a module
imports but the DLL lacks is fixed there, not here. Monolithic (packaged) targets instead link the
static archives into the executable, the one copy. A TempoThirdParty release without `tempogrpc`
is no longer supported.

**The engine's Python**: never build its path by hand. UE 5.9 put the version in it
(`Python3/3.13/<Platform>`). `TempoCore/Scripts/EnginePython.sh` (+ `.bat`) runs it for any engine, and
`FindEnginePython.sh` prints where it is. A plugin's pre-build step, which cannot branch on the engine
version, goes through the first, and on Windows must `call` it. UE 5.9's is Python 3.13 (3.11 before),
so a pin in `requirements.txt` needs wheels for both.

**Third-party deps**: `SyncDeps.sh` hash-verifies and downloads prebuilt gRPC (TempoCore) and
rclcpp (TempoROS, if the project has one) from GitHub releases (`ttp_manifest.json` per dep). Not
committed; fetched.

---

## 6. Conventions

- **Modules**: `<Plugin>` (Runtime) and `<Plugin>Editor` (Editor) under `Source/<Module>/`
  with `Public/` + `Private/`. Every `*.Build.cs` extends `TempoModuleRules`, sets
  `PCHUsage = UseExplicitOrSharedPCHs`. TempoCore is `bCanHotReload = false` (gRPC statics).
- **Copyright header**: `// Copyright Tempo Simulation, LLC. All Rights Reserved`.
- **Naming**: Unreal conventions — `U`/`A`/`F`/`I`/`E` prefixes, PascalCase. Service
  subsystems are `U<Domain>ServiceSubsystem`.
- **Units / frames at the API boundary**: internally Unreal is cm, degrees, left-handed.
  Proto APIs are **meters, radians, right-handed**. Conversions go through
  `TempoConversion.h` (`QuantityConverter<CM2M, L2R>`, etc.). The documented exception: the
  RPCs that carry a `Value` (`SetProperty`, `GetProperty(ies)`, `StreamProperty`, `CallFunction`,
  `RunBatch`) are always Unreal-native and convert nothing. The 38 typed `Set*Property` RPCs and
  `SetProperties`, deprecated in v0.4.0, keep their old mixed rule (rotators, quats and transforms
  converted, scalars and vectors raw) by converting at their entry point into the native path.
- **Transforms carry their scale**: `TempoCore.Transform.scale` is unset-means-(1,1,1) on input, and
  every transform the server reports sets it. The separate `scale` fields on
  `SetActorTransformRequest` / `SetComponentTransformRequest` / `GetTransformResponse` are
  deprecated.
- **Client wrappers must survive a new proto field.** Python wrappers take keyword arguments; Rust
  wrappers take the request message (build it with `..Default::default()`); C++ wrappers take a
  generated `<Name>Args` aggregate (designated initializers). Never generate one positional
  parameter per field: that made every appended field a breaking change. RPCs with
  `option deprecated = true` get a language-level deprecation in all three.
- **Actor identity over RPC**: use `UTempoCoreUtils::GetActorIdentifier`, *not*
  `GetActorNameOrLabel` (editor label race adds/drops `_C`). See `actor_identifier_rpc_naming`
  memory.
- **Class identity over RPC**: report the real `GetClass()->GetName()` (Blueprint `_C` and all --
  don't rename a class on the way out), and resolve every client-supplied class name through
  `GetSubClassWithName` (`TempoClassUtils.h`), which accepts `BP_Foo` or `BP_Foo_C` and prefers an
  exact match. Never match a class name by hand.
- **Endpoint**: the server listens on a TCP port *or* a Unix domain socket, never both
  (`ServerTransport`). `TempoServerEndpoint.h` owns resolution (a bare socket name resolves into a
  short per-user directory, mirrored by all three clients), the `sun_path` length limit, and the
  liveness probe that refuses to displace a running server — gRPC unlinks a socket file before
  binding, so a bind alone would not fail the way a taken port does.
- **Units in the reflected API**: the one place in Tempo that is **Unreal-native** — centimetres,
  degrees, left-handed. Raw `UPROPERTY` values carry no semantic tagging, so converting them is
  guesswork. That is why the property and function RPCs convert nothing, and
  why the runtime's value types are Unreal's own, named and shaped as Unreal's are (`FVector`,
  `FRotator` in pitch-yaw-roll order, `FTransform` with its quaternion and scale, `FColor` with
  alpha, `FLinearColor` in float) — never `Vector`, which is `TempoCore.Geometry_pb2.Vector`, metres
  and right-handed. A transform travels as `native_transform_value` and an `FLinearColor` as
  `linear_color_value`; `world` mirrors `tempo_world` and speaks SI, re-exporting its types.
  `tempo_sim.conversion` / `tempo_sim::conversion` convert between the two (`ue_to_si`,
  `si_to_ue`, overloaded on the type) with the server's own `TempoConversion.h` rules; a vector
  is taken to be a length, and a direction has its own handedness-only pair; an `FQuat` converts
  exactly to a `Quat`, and a transform's scale passes through. Don't re-derive the rule anywhere
  else in the clients. (There is no scalar-angle or angular-velocity conversion: the sign of an
  angle depends on its axis.)
- **Blueprint exposure is how a Tempo class declares its public scenario API.** The reflected API
  is walked with `bBlueprintAccessibleOnly`, so a property reaches it only when it is
  declared `BlueprintReadWrite` (writable) or `BlueprintReadOnly` (read-only); `VisibleAnywhere` or
  `EditAnywhere` alone leaves it absent (neither sets `CPF_BlueprintVisible`), and a function needs
  `BlueprintCallable`/`BlueprintPure`. Add the specifier when a property is meant to be configured
  or observed from a scenario; leave a `UPROPERTY(Transient)` that exists for the garbage collector
  alone. The string-keyed API still
  reaches everything either way -- the specifier buys the drift guarantee, not the access. Note the
  asymmetry this implies: `FTypeInfo::IsWritable()` means "writable *through the reflected API*", and
  `SetProperty` accepts more than that.
- **No catch-all a type checker can see.** `tempo_sim.unreal.Object` defines `__getattr__` and
  `__setattr__` — attribute access *is* the reflected API — but `unreal.pyi` omits them deliberately. A
  visible catch-all makes every attribute legal on every generated subclass and silently voids the
  drift detection. The escape hatch is the separate `DynamicObject`. A test asserts this
  (`Tempo.Python codegen`, "undeclared attribute").
- **Config**: `UTempoCoreSettings` (`UDeveloperSettings`), stored under `Config/` with
  command-line overrides. Plugin-owned config (incl. CoreRedirects) belongs in the **plugin's**
  Config, not the project's (`plugin_config_scope` memory).
- **Render-thread rule**: `OnRenderCompleted` runs on the render thread — never block on a GPU
  fence there (deadlocks). Synchronous waits belong on the game thread via
  `FlushRenderingCommands` (`sensor_readback_thread_model` memory; see `PROGRESS.md`).
  Nor may it wait for a garbage collection: a purge waits for the render thread with the collector's
  lock held. So never bind a UObject (`AddUObject`, `AddWeakLambda`) to a delegate broadcast off the
  game thread, and never `Pin()` a `TWeakObjectPtr` there: both take that lock. Use
  `FGCScopeTryGuard` and skip the work when it fails, as
  `UTempoSensorServiceSubsystem::PollReadbacks_RenderThread` does.

---

## 7. Testing

Two layers exist today: a **C++ unit-test harness** (Unreal Automation Framework) for pure,
engine-light logic, and a **Python API integration suite** that drives a packaged sim over
gRPC. Functional/rendering/agents/ROS layers are still not built.

### 7a. C++ unit tests (Unreal Automation Framework)

**How it's wired:**

- Tests are plain `.cpp` files under each module's `Private/Tests/`, guarded by
  `#if WITH_DEV_AUTOMATION_TESTS`, using `IMPLEMENT_SIMPLE_AUTOMATION_TEST` with flags
  `EditorContext | EngineFilter`. A test that needs nothing from the editor may add `ClientContext`,
  which lets a packaged Development game run it too
  (`-ExecCmds="Automation RunTests Tempo.Sensors.GPUFrameThrottle" -TestExit="Automation Test Queue Empty" -nullrhi`),
  handy on a machine with a package but no editor build. They live in the module they test (no
  separate test module), so they need no `*.Build.cs` change as long as the deps are already present.
- **Naming:** `Tempo.<Plugin>.<Area>.<Case>` (e.g. `Tempo.Core.Conversion.UnitFactors`,
  `Tempo.Sensors.LensModels.DoubleSphere`, `Tempo.Movement.Kinematics.BicycleForward`).
- **Run:** `Scripts/Test.sh` (all `Tempo.` tests) or `Scripts/Test.sh Tempo.Movement` (prefix
  filter). It runs the editor headless (`-nullrhi -unattended`), then parses the JSON report and
  fails on any failure / zero matches / crash. **It builds nothing — run `Scripts/Build.sh`
  first** (new/changed `.cpp` tests only register after a rebuild).
- **CI:** `build_and_package.yml` takes an `automation_test_filter` input; `tempo_build_and_package.yml`
  sets it to `Tempo.`, so all tests run on every CI build and a report is uploaded as an
  artifact. New tests under the `Tempo.` namespace are picked up automatically.

**Current coverage** (all pure-logic / lightweight, no RHI):

| Area | File | What |
|---|---|---|
| Unit/handedness conversion | `TempoCore/.../Tests/TempoConversionTest.cpp` | `QuantityConverter` factors, vector/rotator/quat handedness, round trips |
| Camera/lidar lens math | `TempoSensors/.../Tests/TempoLensModelsTest.cpp` | factory, Brown-Conrady/Rational/Kannala-Brandt/Equidistant/Double-Sphere distort↔undistort round trips, focal-length math, KB physical-branch domain + tile-aim determinism |
| CARLA depth and label encoding, lidar sweeps and effects | `TempoCarlaBridge/.../Tests/TempoCarlaConversionsTest.cpp` | only built in a CARLA project |
| Kinematic motion models | `TempoMovement/.../Tests/TempoKinematicsTest.cpp` | bicycle & unicycle forward (`SimulateMotion`) + inverse (`ComputeNormalizedSteeringForYawRate`) models, saturation, forward/inverse round trip, off-origin `RotationCenter` pivoting |

**Convention for testing UObject components** (see `TempoKinematicsTest.cpp`): a const method
that only reads the component's own properties (e.g. the inverse motion model) can be tested by
`NewObject`-ing the component into `GetTransientPackage()` and calling it directly. A method that
reads engine state — e.g. `SimulateMotion` calls `GetOwner()->GetActorRotation()` — needs an
owning actor: create a transient world (`UWorld::CreateWorld(EWorldType::Game, false)` + a world
context), `SpawnActor`, then `NewObject<Component>(Actor)` so `GetOwner()` resolves (the
`FKinematicTestFixture` RAII helper does this and tears it down). These still run under `-nullrhi`.

When adding a new pure-logic helper, add a unit test beside the existing ones; it runs in CI
automatically.

### 7b. Python API integration tests (against a packaged build)

End-to-end tests for the generated clients (**Python** and **Rust**), run against a **packaged**
sim (not the editor). They cover the client-facing API contract and behavior over gRPC. See
`Tests/Python/README.md` and `Tests/Rust/README.md`.

- **Python — `Tests/Python/`:** `conftest.py` (sim lifecycle fixtures), `pytest.ini` (markers),
  `test_*.py`. Groups = pytest markers: `contract` (wheel-only, no sim — package imports + API
  surface), `core` (time control), `world` (spawn/query/move/destroy + coordinate round trips, and
  the reflected API), `movement` (commandable pawns; skips if the map has none), `sensors` (camera
  frame — needs a GPU, **default-off**), `codegen` (the reflected API generators, their runtime, and the
  schema filter and diff — **no sim**: it runs the in-tree source against a fixture schema. It needs the
  generated proto modules, which a local build leaves in the tree and which the runner otherwise
  extracts from the packaged wheel (the only thing it takes from a package), and `pyright`, which
  `pip install pyright` brings with its own Node; the Rust and C++ halves of the same group need
  `cargo` and a C++ compiler and are skipped without them). Run:
  `Scripts/TestPythonAPI.sh [group]`.
- **The `codegen` group tests behavior, not text.** A golden-output test would notice that the
  emitted stubs changed; what matters is whether Pyright *rejects* what it must. So each case
  generates from `Tests/Python/fixtures/mini_schema.json` and asserts Pyright's verdict on a
  snippet — one per drift case. The fixture deliberately contains a class named `Object`, because a
  name collision there once rooted the whole hierarchy in `Unknown`, at which point a checker allows
  every attribute and the guarantee is gone with no visible symptom.
- **C++ — `Tests/Cpp/`:** a CMake project against the packaged client (`find_package(Tempo)`), one
  executable per group -- `contract` (no sim), `integration` (the RPC client), `shared_memory` (needs a
  rendering sim) and `typed` (the reflected API, on engine and Tempo classes every build has) -- with a header-only harness of its own.
  Run: `Scripts/TestCppAPI.sh <group>` (needs a package built with `TEMPO_GEN_CPP_API=1`). The
  `codegen` group's `test_cpp_codegen.py` checks the generator against the fixture with the host
  compiler, and skips where the C++ client or the vendored gRPC has not been built.
- **Rust — `Tests/Rust/`:** a `cargo` crate; `tests/*.rs` files are the groups (`cargo test --test
  <group>`): `contract` (compile/surface check and the crate's own unit tests, no sim), `integration`
  (live sim), `shared_memory` (needs a rendering sim) and `typed`
  (the reflected API against a live sim, in its own crate under `Tests/Rust/typed/` — it needs
  the project's own crate, named after the host project, which the runner vendors as
  `project`). The crate
  under test is the packaged `tempo-sim` crate, vendored in by the script. Run: `Scripts/TestRustAPI.sh
  [group]`.
- **Sim lifecycle:** Python's session-scoped `sim_server` fixture (and `TestRustAPI.sh` for Rust)
  launches the packaged binary headless, polls until the gRPC server answers, and tears it down.
  Python's fails the session if a sim that accepted `quit()` has not exited within a minute.
  A sim killed by a signal within 30 s of launch, before it answers, is relaunched once, with a
  `Sim relaunched` warning and the crashed attempt's log kept as `sim-crashed-at-startup.log`: UE
  5.8's packaged Mac build intermittently fails an LLM check (`FLLMThreadState::PopTag`) at
  startup, before its logging starts, so only macOS's unified log records it (Gather Test Reports
  copies Unreal's assertions from it). On macOS every packaged-sim launch (the three test
  harnesses and `query_packaged_classes.py`) passes `-llm`, so LLM is never switched off at startup,
  the transition that check races; the relaunch is the backstop.
  RHI is `-nullrhi` by default; `TEMPO_SIM_RENDER=1` renders off-screen (the `sensors` and
  `shared_memory` groups, which also want a GPU). The sim's full log is written to `TEMPO_TEST_REPORT_DIR/sim.log` (uploaded as a
  CI artifact) for post-mortem. `contract` groups never launch a sim. Python's `fixed_step` fixture
  gives deterministic stepping.
- **Runner scripts** (`Scripts/TestPythonAPI.sh` / `TestRustAPI.sh`, with `.bat` mirrors) locate the
  `Packaged` build, install the shipped client (`Packaged/API/Python/*.whl` — *all* wheels, so a
  project's own client installs too — / `Packaged/API/Rust/tempo-sim`), and run the group. Reports
  → `TEMPO_TEST_REPORT_DIR` (default `Saved/{Python,Rust}TestReport`). **Package first**
  (`Scripts/Package.sh`; Rust needs `TEMPO_GEN_RUST_API=1`).
- **CI (fan-out):** `tempo_build_and_package.yml` sets `upload_artifact: true` (package built &
  uploaded once), then `test_packaged_python_api`, `test_packaged_rust_api` and `test_packaged_cpp_api` matrix jobs (Unreal
  version × group) both call the **generic, reusable** `test_packaged.yml`. Each job downloads the
  same artifact and runs one group in parallel — build once, test many.
  `test_packaged_socket_transport` re-runs the Python `core` group with the sim on a Unix domain
  socket (`server_socket:` → `TEMPO_SERVER_SOCKET`), covering the transport without duplicating
  behavior tests.
- **`test_packaged.yml` is language-agnostic and reusable by downstream projects.** It takes a
  `test_command`, optional `python_version` / `setup_rust` / `render`, `submodules`, and an
  `environment` gate, and exports a fixed env contract (`TEMPO_PACKAGED_DIR`, `TEMPO_SERVER_PORT`,
  `TEMPO_SERVER_SOCKET`, `TEMPO_SIM_RENDER`, `TEMPO_TEST_REPORT_DIR`, …). The harness and all three
  clients read those endpoint variables, so one of them points a sim and its client at the same
  place. A project using Tempo as a submodule can call it
  to test its **own** custom API surface (its generated client ships in the same `Packaged/API`
  folders) by passing its own `test_command` and `submodules: recursive`.

**Still absent:** functional/agents/ROS tests, and the GPU-gated `sensors` and `shared_memory` groups
anywhere but the native jobs (`python-sensors`, `rust-shared-memory` and `cpp-shared-memory` in their
`test_commands`; the machines there have GPUs). Adding a new behavior test = a new marker (Python) or `tests/*.rs` (Rust); a brand-new
group also needs a matrix entry in `tempo_build_and_package.yml` (and, for Python, a line in
`pytest.ini`). Running `sensors` in a fan-out job means a GPU `runner` + `render: true` on that
matrix entry.

---

## 8. Gotchas

- Don't edit generated code (`*_pb2.py`, `*.pb.cc`, `Content/Rust/`, `ProtobufGenerated/`).
  Change the `.proto` and rebuild.
- Don't restyle `External/` — it's vendored Epic code.
- Quote the engine path (it contains a space).
- Changing a `.proto` is a client-facing API change: it regenerates Python/Rust/C++ clients
  and may need CoreRedirects (in the plugin's Config) for renamed assets/classes.
- **Run the `codegen` group through `Scripts/TestPythonAPI.sh codegen`, not `pytest` directly.**
  The runner reinstalls the in-tree `tempo_sim` into `.tempo_codegen_venv` on every invocation,
  which is what keeps the installed copy and the tree identical. Invoking `pytest` yourself skips
  that, and after a `.proto` change the stale installed `*_pb2` and the tree's differ — at which
  point `AddSerializedFile` raises `duplicate file name ... WorldControl.proto` and two dozen tests
  error in a way that looks nothing like the cause. (Identical bytes are tolerated, which is why it
  only appears after a proto change.)
- **The repo-side `codegen` group can silently test an installed wheel instead of the working
  tree.** `Tests/Python/conftest.py` imports `tempo_sim` at collection time to decide
  `collect_ignore`, so on a machine that has packaged the project the wheel's modules are already
  in `sys.modules` and no later `sys.path` insertion displaces them. In clean CI there is no wheel
  and the tree wins, which is why this hides. `test_typed_runtime.py`'s `classes` fixture sets the
  imported modules aside and asserts it loaded from the tree; anything new that exercises
  `tempo_sim` from the tree must do the same. A defect in the `BlueprintSetter` write path shipped
  behind this.
- **A `CallFunction` arg must be named**, and the name is matched against the function's own
  parameters, so writing a property through its `BlueprintSetter` means knowing what that setter
  calls its argument. `gen_classes_common.resolve_setters` joins the two halves the schema keeps
  apart; do not resolve it per consumer, or the stub and the runtime will disagree about which
  properties are writable.
- **A proto `map<>` field does not link.** Protobuf's map internals call Abseil logging symbols that
  the shared `tempogrpc` library does not export, so the module using one fails at link time with
  undefined `absl_tempo::...::log_internal` symbols. Use a `repeated` name/value message (as
  `StructValue.fields` does), or add the exports in TempoThirdParty's `exports.def`.
- **FastGeo-cooked geometry can't be labeled.** FastGeoStreaming (UE 5.6+, CitySample) turns static
  actors into non-component primitives at cook time. The labeler can't stencil them, and since they
  don't write custom depth, labels behind them show through. `TempoCore/Config/Engine.ini` sets
  `FastGeo.Enable=False`, and a plugin's `Engine.ini` is layered over the project's config, so it wins
  over the project's `DefaultEngine.ini`. On UE 5.8, a project that wants FastGeo back sets it in
  `Config/PluginOverrideEngine.ini`, which sits above plugin layers. 5.7 has no such layer.
  `FASTGEO_LABELING_NOTES.md` covers what supporting it would take.
- **A packaged UE 5.9 Mac game that renders asserts at startup if native shader libraries are on**
  (`bSharedMaterialNativeLibraries=True`, the default until UE 5.8). It is an engine bug with the light
  grid shader's specialization constants, which `TempoCore/Config/Mac/MacEngine.ini` turns off. `-nullrhi` hides
  it, so only the GPU test groups catch it.
- **Stock CitySample doesn't compile on Clang, can't be packaged, and its packaged game crashes
  entering a car.** Its
  targets build at `BuildSettingsVersion.V7` (UE 5.8), which makes unreachable code an error on
  Clang, and `GetWorldInfo` in `CitySampleBlueprintLibrary.cpp` has a loop that always returns.
  And `ACitySampleVehicleBase::PossessedBy` changes Mass tags with the synchronous API, which
  asserts in a UE 5.8 game build, where a Mass phase can still be in flight (never in the editor,
  which waits for it). And `CitySample.Target.cs` sets two Test-build LLM options
  unconditionally, which UnrealBuildTool refuses in an installed engine's shared build
  environment, failing the game target in every configuration before it compiles anything. And
  CitySampleMassCrowd's `MassCrowdAnimationProcessor.h` holds `FMassEntityQuery` members without
  including `MassEntityQuery.h`, which only the shared PCH of Editor/Development builds hides.
  `Setup.sh` runs `Scripts/PatchCitySample.sh`, which fixes all four by exact
  replacement of whole lines (idempotent, `-restore`; a fix whose lines Epic changed is skipped
  whole). It does nothing in a project without CitySample's source. A further CitySample source
  fix belongs there, as more entries.
- **Time control needs `ATempoWorldSettings` in the level.** Every time RPC fails without it. A host
  project's maps keep the engine's `AWorldSettings` unless `WorldSettingsClassName` names Tempo's.
  `ConfigureProject.sh` sets it when the project uses the default, and the editor or cook swaps the
  class in (`UWorld::RepairWorldSettings`, editor-only), so a *package* made after that has it. It
  stays a project-side script, not plugin config, because a project with its own world-settings class
  must keep it. It also points the Mac entitlements at the engine's `Unrestricted.entitlements` when
  the project uses the engine's App Sandbox ones (a sandboxed Shipping build has no network, so no
  gRPC); UnrealBuildTool reads those keys without plugin config, so they can't go in TempoCore's. Physics substepping is in `TempoCore/Config/Engine.ini` (same override rules as
  FastGeo above). Without substepping, a coarse Fixed Step frame is clamped to `MaxPhysicsDeltaTime`.
  Only settings Tempo can impose unconditionally belong in that file. Anything that depends on the
  project's own value goes in `ConfigureProject.sh`.
- **Anything a settings CDO holds at runtime must be rooted.** A cooked build puts native CDOs in
  the GC's disregard set: their references keep nothing alive, and GC verification fatals on one
  that points at an unrooted object. `UTempoSensorsSettings::SetRuntimeSemanticLabelTable` roots
  for this reason.
- `MIGRATION_v0.1.0.md` documents the previous → v0.1.0 module consolidation (e.g. TempoCamera+TempoLidar →
  TempoSensors); proto packages were renamed, so old external clients must regenerate.
- Half-pixel offset: the distortion-map UV loop in `TempoCamera.cpp` must use `U + 0.5`
  (pixel center) or TAA breaks (`distortion_map_half_pixel` memory).
- Moving a plugin that declares `PreBuildSteps` wedges every later build: UBT runs a target's cached
  `Intermediate/Build/.../PreBuild-N.{sh,bat}` *before* `IsValidForSourceFiles` — the check that
  notices a moved/deleted `.uplugin` — so the stale command lines fail first and the makefile is
  never invalidated. `Scripts/DiscardStaleBuildSteps.sh` (run by `Build.sh` and `Package.sh`) deletes
  just the offending `Makefile.bin`, keeping the build incremental. Same cause as a CI job that
  restored an `Intermediate/**` cache from before the move.

---

## 9. Where to look first

- New capability over the API → §3, copy an existing `*ServiceSubsystem`.
- Sensor work → `TempoSensors/Source/TempoSensors/{Public,Private}` (`TempoCamera`,
  `TempoTiledSceneCaptureComponent`, `TempoLensModels`, `TempoSensorInterface`). Sensors take requests and
  answer with measurements in plain C++ (`TempoMeasurements.h`); `TempoSensorsProtoMeasurements` turns the
  gRPC messages to and from those. A new measurement is a native type first, then its conversion.
- CARLA → `TempoCarlaBridge` and `docs/plugins/tempo-carla-bridge.md`. Sensors derive from the CARLA
  sensor they stand in for, since CARLA picks a message's type by C++ class from a list fixed at compile
  time, and override only what CARLA exports (`CARLA_API`); `Scripts/PatchCarla.sh` exports the one thing it
  doesn't.
- Build/deps → `Scripts/`, `*.Build.cs`.
- Client examples → `ExampleClients/`. `ExampleClients/Python/tempo_rerun` holds the shared Rerun
  plumbing (stream pump, loggers with recording taps, layout); `RerunPlayground` and `CitySampleAV`
  (the turnkey CitySample AV-sensor example, and the first example on the reflected API) build on it.
- Project history → `MIGRATION_v0.1.0.md`, `MIGRATION_v0.3.0.md`, and `docs/migration/`.
- Work in flight → the top-level `*_PLAN.md` docs (`TYPED_WORLD_API_PLAN.md`).
- Published documentation → `docs/` (start at `docs/index.md`); `docs/guides/documentation.md`
  explains how it is built.
