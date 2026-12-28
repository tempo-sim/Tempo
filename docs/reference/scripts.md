# Scripts

Everything in `Plugins/Tempo/Scripts/`. Each `*.sh` has a `*.bat` counterpart for Windows; on
Windows you can run either the `.bat` versions or the `.sh` versions from
[Git Bash](https://gitforwindows.org/).

TempoSample-derived projects wrap the common ones at the project level, so `Scripts/Build.sh` from
your project root works.

!!! note "Scripts are BSD-portable"

    These run on macOS as well as Linux, so they avoid GNU-only behavior — no `\s` in `sed`
    (`[[:space:]]` instead), no `timeout`, quoted arrays.

## Everyday

`Setup.sh`

:   **Run once, at the start.** From the Tempo root or from `Scripts/`. Disables project plugins
    that Tempo replaces, downloads third-party dependencies, and installs git hooks that keep them
    in sync as you change Tempo commits.

    `-skip-hooks` suppresses the hooks. **Only for developers modifying Tempo itself** — see
    [Installation](../getting-started/installation.md#one-time-setup).

    `-force` re-runs steps that would otherwise be skipped.

    If your project has a [TempoROS](../plugins/tempo-ros.md) plugin, it runs that plugin's own
    `Setup.sh` too, wherever TempoROS sits under `Plugins`. A project without TempoROS never
    downloads `rclcpp`; one that enables `TempoROSBridge` without it gets a warning naming the fix.

`Build.sh`

:   Builds the project, including the code generation prebuild that produces the protobuf code and
    the client packages.

`Run.sh`

:   Opens the project in Unreal Editor.

`Clean.sh`

:   Removes previous build artifacts.

`Package.sh`

:   Packages the project into a standalone binary under `Packaged/`, and stages the generated
    client packages under `Packaged/API/`.

    [:octicons-arrow-right-24: Packaging](../guides/packaging.md)

`GenReflectedAPI.sh`

:   Generates the project's [reflected API](../clients/reflected-api.md) from its Unreal reflection,
    narrowed to what the packaged build has, into the project's own client package and crate.
    `Package.sh` runs it; run it yourself to refresh the classes against an existing package after
    changing a `UPROPERTY` or a Blueprint.

`DiscardStaleBuildSteps.sh`

:   Deletes any UnrealBuildTool makefile whose cached prebuild steps run a program that no longer
    exists — what a moved plugin leaves behind. Object files beside it are kept, so the next build
    is still incremental. `Build.sh` and `Package.sh` run it first; you only need it directly if you
    build some other way.

    [:octicons-arrow-right-24: Troubleshooting](../guides/troubleshooting.md#a-prebuild-step-fails-on-a-path-that-no-longer-exists)

## Testing

`Test.sh [filter]`

:   Runs Tempo's Unreal automation tests headlessly. Exits non-zero if any test fails, if **no
    matching tests ran**, or if the editor crashed. Builds nothing — run `Build.sh` first. Reports
    land in `Saved/TempoTestReport/`.

    ```bash
    Scripts/Test.sh                 # all "Tempo." tests
    Scripts/Test.sh Tempo.Sensors   # a subset, by name prefix
    ```

`TestPythonAPI.sh [group]`

:   Runs the Python client API tests against a **packaged** build. Installs every wheel in
    `Packaged/API/Python` into a venv, then runs pytest for the requested group. Run `Package.sh`
    first.

    ```bash
    Scripts/TestPythonAPI.sh          # all groups except the GPU-only 'sensors'
    Scripts/TestPythonAPI.sh core     # contract | core | world | movement | sensors
    ```

`TestRustAPI.sh <group>`

:   The Rust analog. Requires packaging with `TEMPO_GEN_RUST_API=1`. Groups are `contract` and
    `integration`.

    [:octicons-arrow-right-24: Testing](../guides/testing.md)

## Dependencies

`SyncDeps.sh`

:   Checks the hash of third-party libraries and downloads the correct version when a mismatch is
    found. After `Setup.sh` this runs automatically via git hooks; you only run it by hand if you
    set up with `-skip-hooks`.

`FindTempoROS.sh`

:   Prints the directory of this project's [TempoROS](../plugins/tempo-ros.md) plugin, or exits `1`
    if it has none. TempoROS is a separate repository added to the project's `Plugins` folder, so
    Tempo has no fixed path for it; `Setup.sh` and `SyncDeps.sh` locate it through this.
    `Package.sh` does not need it — AutomationTool finds TempoROS's stage copy handler by itself.

`DisableConflictingPlugins.sh`

:   Disables any plugin in your project that shares a name with one Tempo ships, by renaming its
    `*.uplugin` to `*.uplugin.disabled-by-tempo`. Unreal builds all of a project's plugin rules
    into one C# assembly before it arbitrates between same-named plugins, so two copies are a build
    error rather than a contest. Called by `Setup.sh`; pass `-restore` to undo it.

    [:octicons-arrow-right-24: Traffic as a drop-in replacement](../plugins/traffic.md#drop-in-replacement-for-citysamples-traffic)

`PatchCitySample.sh`

:   In a CitySample project, fixes four bugs in CitySample's source on UE 5.8: the line that fails
    to compile on Clang at `BuildSettingsVersion.V7`, the game target's Test-only LLM settings
    that stop an installed engine from packaging it at all, a missing `#include` that fails a
    Shipping build, and the Mass calls that crash a
    packaged game when the player gets into a car. Any other project has none of that source, and it does nothing
    there. Called by `Setup.sh`; pass `-restore` to undo it.

    [:octicons-arrow-right-24: The CitySample source fixes](../guides/citysample.md#what-changed-in-your-project)

`PatchCarla.sh`

:   In a CARLA project, exports CARLA's frame counter from its plugin, a one-line change that
    [TempoCarlaBridge](../plugins/tempo-carla-bridge.md) needs in an editor build. Run it yourself;
    `Setup.sh` does not. Pass `-restore` to undo it.

## Discovery helpers

These print a path and exit. They're used by the other scripts, and are useful in your own
automation.

| Script | Prints |
|---|---|
| `FindUnreal.sh` | The Unreal Engine installation path, by parsing the `.uproject` and Epic's engine registry — the same way the Epic Games Launcher does. Works on all three platforms. |
| `FindProjectRoot.sh` | The project root (the directory containing the `.uproject`). |
| `FindPackagedBinary.sh <packaged_dir>` | The packaged executable for the **host** platform, so test scripts run the right binary on Linux, macOS and Windows. |
| `_FindBash.bat` | (Windows) Locates a Bash to run the `.sh` scripts with. |

## Packaging helpers

| Script | What it does |
|---|---|
| `ExtractReleasePaks.sh` | Extracts the unique level names from a chunk manifest, for release packaging. |
| `RenamePakChunks.sh` | Renames pak chunks to their level names. |

Both are relevant when `Assign Levels To Individual Chunks` is enabled — see the
[settings reference](settings.md#packaging).

`ExtractPatch.sh <package_dir>` / `ApplyPatch.sh <package_dir> <patch>`

:   Extract the patch a patch build (`Package.sh -generatepatch ...`) produced, and apply it to an
    earlier package.

## Migration

`migrate_settings_sections.py`

:   Rewrites `[/Script/<Module>.<Class>]` section headers in your config files when a settings
    class moves between modules. `CoreRedirects` do not fix config sections, because Unreal looks
    those up by literal path.

    [:octicons-arrow-right-24: Migrating to v0.1.0](../migration/v0.1.0.md)

## TempoROS

These live in the [TempoROS](../plugins/tempo-ros.md) plugin, which is a separate repository you add
to your project's `Plugins` folder. The paths below are relative to wherever you put it.

`TempoROS/Setup.sh`

:   Installs TempoROS's `rclcpp` dependencies and adds git hooks to keep them in sync. Tempo's
    `Setup.sh` and `SyncDeps.sh` both call it for you once TempoROS is in the project, so you only
    run it by hand for a standalone TempoROS. `-force` re-downloads dependencies.

`TempoROS/Scripts/ROSEnv.sh`

:   Activates TempoROS's bundled minimal ROS environment, for CLI debugging with `ros2 topic list`
    and friends.

