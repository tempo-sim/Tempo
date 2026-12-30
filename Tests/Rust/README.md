# Tempo Rust API tests

The Rust analog of `Tests/Python/` — end-to-end tests for the generated `tempo-sim` **Rust** client
(tonic/prost), run against a **packaged** Tempo build. They run as a parallel fan-out dimension
alongside the Python tests in CI.

## Groups

`cargo` test binaries (one file per `tests/*.rs`) play the role the pytest markers play on the
Python side. `Scripts/TestRustAPI.sh <group>` runs `cargo test --test <group>`.

| Group (`--test`) | Needs running sim? | Covers |
|---|---|---|
| `contract` | no | the generated crate compiles and exposes the expected modules, functions, and proto types — a renamed/dropped symbol breaks the build. The script also runs the crate's own unit tests (`cargo test --lib`) |
| `integration` | yes | level name + spawn/query/destroy + coordinate round trip against a live sim |
| `shared_memory` | yes, rendering | a camera's images through shared memory match the ones sent inline, byte for byte. Needs a GPU and `TEMPO_SIM_RENDER=1`; skipped without it when every group runs |
| `typed` | yes | the reflected API: inherited members through `Deref`, a `BlueprintSetter` write, batching, components, discovery by type, `is_a`, `check_schema`, and the `_async` twins |

## The `typed` group is its own crate

`typed/` has its own `Cargo.toml`, because it needs a second path dependency — the project's own
crate, which carries this build's generated classes as its `reflected` module — whose package is
named after the host project (`tempo-sample`). A dependency has to be named at compile time, so
`Scripts/TestRustAPI.sh` vendors it as `project`, rewriting the one `name =` line, and the tests
refer to `project::reflected`. They address only engine classes and Tempo's own, so the file is not
specific to TempoSample.

## How the crate dependency resolves

The crate under test (`tempo-sim`) is the one shipped in a packaged build at
`Packaged/API/Rust/tempo-sim/` (requires the package to be built with `TEMPO_GEN_RUST_API=1`).
`Scripts/TestRustAPI.sh` copies it into `vendor/tempo-sim/` (git-ignored) so the path dependency in
`Cargo.toml` resolves, then runs `cargo test`.

## Running locally

Package with Rust generation on, then:

```bash
TEMPO_GEN_RUST_API=1 Scripts/Package.sh
Scripts/TestRustAPI.sh contract       # compile/surface check
Scripts/TestRustAPI.sh integration    # against a live sim (the script launches/tears it down)
```

`TestRustAPI.sh` launches the packaged sim headless for sim-requiring groups, waits for its gRPC
endpoint, runs those groups single-threaded (`--test-threads=1`: they share the client's global
connection context and drive the one sim; `contract` has no such constraint), and writes the cargo
log to `Saved/RustTestReport/` (override with `TEMPO_TEST_REPORT_DIR`).

`TEMPO_SERVER_PORT` picks the port. `TEMPO_SERVER_SOCKET=run-a.sock` runs the sim on a Unix domain
socket instead (Linux/macOS), so several test runs can share a machine without each claiming a
port; it takes precedence over the port.

`TEMPO_SIM_RENDER=1` makes the sim render off-screen, and `TEMPO_SIM_EXTRA_ARGS` adds arguments of your own.
