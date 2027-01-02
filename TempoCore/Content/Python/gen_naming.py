# Copyright Tempo Simulation, LLC. All Rights Reserved
#
# Stdlib-only naming / module-classification helpers shared across the API
# generators. Kept free of any protobuf dependency on purpose: gen_protos.py
# runs under the engine's bundled Python (which has no protobuf installed),
# whereas gen_common.py and the wrapper generators run inside the Tempo venv.
# gen_common re-exports everything here, so venv-side code can keep importing
# these names from gen_common.

import os
import platform
import re
import subprocess
import sys
from pathlib import Path


# Import name of the publishable Tempo plugin distribution (PyPI dist name
# `tempo-sim`, import name `tempo_sim`). This is the namespace under which the
# plugin-owned generated protos and wrappers are nested, and the Rust-symmetric
# infra crate name. See AGENTS.md section 4.
INFRA_PACKAGE = "tempo_sim"


# Where a word boundary falls in a PascalCase identifier. A capital that directly follows a digit
# continues the current word - the "D" of "Vector2D", the "D" of "Scale3D" - unless a lowercase
# letter follows it, which makes it the start of the next word instead ("Property" in
# "SetInt64Property").
_WORD_BOUNDARY = r'(?<!^)(?:(?<![0-9])(?=[A-Z])|(?<=[0-9])(?=[A-Z][a-z]))'


def pascal_to_snake(string):
    """PascalCase -> snake_case for the identifiers Tempo's generated clients expose.

    `SetActorScale3D` -> `set_actor_scale3d`, `SetVector2DProperty` -> `set_vector2d_property`,
    and `SetInt64Property` -> `set_int64_property`.

    Not interchangeable with `prost_to_snake`: any name that has to line up with what prost and
    tonic emitted must use that one instead.
    """
    return re.sub(_WORD_BOUNDARY, '_', string).lower()


def prost_to_snake(string):
    """PascalCase -> snake_case exactly as prost-build does it.

    prost splits before every capital with no regard for digits, so it emits
    `set_actor_scale3_d` and `set_vector2_d_property`. Generated Rust has to name the tonic client
    methods, service client modules, and message modules that prost actually produced, so those
    sites - and only those - convert with this. Everything Tempo names for itself uses
    `pascal_to_snake`.
    """
    return re.sub(r'(?<!^)(?=[A-Z])', '_', string).lower()


def project_package_name(project_root: Path) -> str:
    """Derive a kebab-case distribution name from the project directory name.

    Mirror of gen_rust_api's `project_crate_name`: splits on the same word
    boundary `pascal_to_snake` uses and lowercases all, so `TempoSample` ->
    `tempo-sample`, `MyGame2` -> `my-game2`, `MyGame2D` -> `my-game2d`. This is
    the PyPI/dist name; the import (package) name is the same with `-` replaced
    by `_` (see `package_import_name`).
    """
    name = Path(project_root).name
    return re.sub(_WORD_BOUNDARY, '-', name).lower()


def package_import_name(dist_name: str) -> str:
    """Convert a kebab-case distribution name to its Python import name.

    `tempo-sample` -> `tempo_sample`. Matches how setuptools/pip normalize a
    dist name to its importable package, and what protoc must emit as the
    namespace prefix in the nested pb2 paths.
    """
    return dist_name.replace("-", "_")


def namespace_for_owner(owner: str, project_import_name: str) -> str:
    """Return the Python namespace package for a module owner.

    `owner` is "tempo" or "project" (as produced by `classify_modules`). Tempo
    modules nest under the published `tempo_sim` package; project modules nest
    under the project's own import name (e.g. `tempo_sample`). This drives both
    the proto staging/import-rewrite in gen_protos.py and the wrapper emitter in
    gen_api.py.
    """
    return INFRA_PACKAGE if owner == "tempo" else project_import_name


def classify_modules(plugin_root: Path, module_names):
    """Return {module: "tempo" | "project"} based on where the module lives.

    A module is "tempo" if a directory `<plugin_root>/*/Source/<module>` exists
    — that's the Unreal layout for plugin modules. Editor sub-modules (e.g.
    `TempoCore/Source/TempoCoreEditor`) and ROS bridge sub-modules all live
    one level deep under the plugin's top-level dir, not directly under it,
    so the simpler "is there a `<plugin_root>/<module>/` dir" check misses them.
    Anything not found under `plugin_root` is treated as "project".
    """
    plugin_root = Path(plugin_root)
    tempo_modules = set()
    for plugin_subdir in plugin_root.iterdir():
        source_dir = plugin_subdir / "Source"
        if not source_dir.is_dir():
            continue
        for d in source_dir.iterdir():
            if d.is_dir():
                tempo_modules.add(d.name)
    return {name: ("tempo" if name in tempo_modules else "project") for name in module_names}


def host_platform_name() -> str:
    """The C++ client's folder name under lib/ for the current build host."""
    system = platform.system()
    if system == "Darwin":
        return "Mac"
    if system == "Windows":
        return "Win64"
    if system == "Linux":
        return "Linux"
    raise RuntimeError(f"Unsupported host platform for C++ API build: {system}")


def client_archives(lib_dir):
    """The archives gen_cpp_api.py builds into lib_dir, without the reflected API's beside them.

    build_cpp_classes.py puts that one there at package time, after this prebuild step has recorded
    its outputs. Counted among them, it made every package invalidate the next build's cache wherever
    the archiver writes timestamps (MSVC, Mac), and regenerating the client rewrites the headers that
    all of the reflected API's sources include, so those were recompiled every time too.
    """
    lib_dir = Path(lib_dir)
    return [path for pattern in ("*.a", "*.lib") for path in sorted(lib_dir.glob(pattern))
            if "tempo_reflected" not in path.name]


def cpp_compiler_args():
    """CMake arguments choosing the compiler every C++ client build here uses.

    On Linux the shared tempogrpc library is built the way Unreal builds a module, by clang against
    libc++, and its API passes `std::string` and the rest of the standard library, whose libstdc++
    layout is a different ABI. So everything linked with it is compiled against libc++ too, which
    g++ cannot do: clang, given `-stdlib=libc++` by the CMake projects themselves. A CXX in the
    environment is left to choose. Named on the command line rather than left to the environment,
    which CMake reads only for a new build directory: one configured with g++ before would keep it.
    """
    if platform.system() == "Linux":
        return ["-DCMAKE_CXX_COMPILER=" + (os.environ.get("CXX") or "clang++")]
    return []


def build_jobs(gigabytes_per_job=2):
    """How many compilers a C++ build may run at once: one per core, as memory allows.

    Never `cmake --build --parallel` with no number: for the Makefile generator that is `make -j`,
    which starts every compile at once. The reflected API is three hundred translation units, each
    parsing protobuf and gRPC, and starting them all exhausted a 64 GB machine. TEMPO_CPP_BUILD_JOBS
    overrides the estimate.

    On Windows it is the memory free now that counts, so the answer changes from one call to the next:
    don't put it in anything a build directory keeps, such as a compiler flag (see cmake_build).
    """
    override = os.environ.get("TEMPO_CPP_BUILD_JOBS", "")
    if override.isdigit() and int(override) > 0:
        return int(override)
    jobs = os.cpu_count() or 1
    memory = _usable_memory()
    if memory is not None:
        jobs = min(jobs, max(1, memory // (gigabytes_per_job * 1024 ** 3)))
    return int(jobs)


def cmake_build(build_dir):
    """Build a configured CMake directory (Release) with build_jobs() compilers.

    On Windows a failed build is tried once more with at most half as many. build_jobs() sees only the
    memory free when it is asked, and another build on the machine can take that a moment later, which
    fails every compile at once (C3859, "the paging file is too small"). What did compile is kept, and a
    real compile error just fails again.
    """
    jobs = build_jobs()
    result = subprocess.run(_cmake_build_command(build_dir, jobs))
    if result.returncode != 0 and platform.system() == "Windows" and jobs > 1:
        jobs = max(1, min(jobs // 2, build_jobs()))
        print(f"The C++ build failed; trying once more with {jobs} job(s), in case it ran out of memory",
              file=sys.stderr, flush=True)
        result = subprocess.run(_cmake_build_command(build_dir, jobs))
    result.check_returncode()


def _cmake_build_command(build_dir, jobs):
    command = ["cmake", "--build", str(build_dir), "--config", "Release", "--parallel", str(jobs)]
    # Under the Visual Studio generator --parallel only runs projects side by side; how many files of one
    # project compile at once is cl's /MP, which takes its count from this property. Passed here and not
    # as /MP<n> in the CMake projects, where a different count would be a different command line for every
    # file, and a retry would have to configure again.
    with open(os.path.join(str(build_dir), "CMakeCache.txt"), encoding="utf-8", errors="replace") as cache:
        if re.search(r"^CMAKE_GENERATOR:INTERNAL=Visual Studio", cache.read(), re.MULTILINE):
            command += ["--", f"/p:CL_MPCount={jobs}"]
    return command


def _usable_memory():
    """The memory in bytes a build may plan on, or None when it can't be read.

    On Windows, what is free now: the less of available physical memory and available commit. Windows
    refuses an allocation past its commit limit (physical memory plus the paging file) rather than
    overcommitting, so a build beside another one fails outright where elsewhere it would slow down.
    Elsewhere, the machine's physical memory.
    """
    if platform.system() == "Windows":
        import ctypes

        class MemoryStatusEx(ctypes.Structure):
            _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                        ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                        ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                        ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                        ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]

        status = MemoryStatusEx()
        status.dwLength = ctypes.sizeof(MemoryStatusEx)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            # Despite its name, ullAvailPageFile is the commit still available, not paging file space.
            return min(status.ullAvailPhys, status.ullAvailPageFile)
        return None
    try:
        return os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    except (AttributeError, OSError, ValueError):
        return None

