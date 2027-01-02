# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Shared pytest fixtures for the Tempo Python API integration tests.

These tests run the generated `tempo_sim` client against a PACKAGED Tempo build (not the
editor). The `sim_server` session fixture launches the packaged binary headless, waits until
its gRPC server answers, and tears it down at the end of the session. Tests that need a
running sim depend on `sim_server`; the `contract` tests do not, so a contract-only run never
launches the binary.

Configuration comes from the environment (set by Scripts/TestPythonAPI.sh):
  TEMPO_PACKAGED_BINARY        Path to the packaged launcher (e.g. Packaged/Linux/<Project>.sh).
  TEMPO_SERVER_PORT            gRPC port the sim should listen on (default 10001).
  TEMPO_SERVER_SOCKET          A Unix domain socket for the sim to listen on instead of a port
                               (Linux/macOS). Set to run several sims on one machine without
                               assigning each a port. Takes precedence over TEMPO_SERVER_PORT.
  TEMPO_SIM_STARTUP_TIMEOUT_S  How long to wait for the server to come up (default 300).
  TEMPO_TEST_REQUEST_TIMEOUT_S Deadline on every unary RPC a test against the sim makes (default 900;
                               0 for none). The first call to miss it stops the session.
  TEMPO_SIM_RENDER             "1" to render off-screen (sensors group); else -nullrhi.
  TEMPO_TEST_REPORT_DIR        If set, the sim's full log is written here (sim.log) so CI uploads it.

A sim killed by a signal within EARLY_CRASH_WINDOW_S of launch, before its server answers, is
relaunched once (see _crashed_at_startup); the crashed attempt's log is kept beside sim.log.
"""

import importlib.util
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import pytest

# Groups that test this repository's own tooling rather than a shipped client -- the class
# generators, the runtime that serves the generated classes, and the schema tools -- need neither a
# packaged sim nor a shipped wheel.
#
# Every other module here imports the generated client (tempo_sim.tempo_core, the *_pb2 modules) at
# module scope. Those modules are generated, not tracked: in a clean checkout the tempo_sim package
# is importable -- its hand-written __init__ is in git -- but they are absent, so the sim-facing
# modules cannot even be collected and `pytest -m codegen` would fail before running anything.
# Ignoring them keeps the repo-side groups runnable on their own; a new sim-facing module is
# covered automatically, and a new repo-side one is added to the set below.
REPO_SIDE_MODULES = {"test_codegen.py", "test_typed_runtime.py", "test_schema_diff.py",
                     "test_filter_schema.py",
                     "test_cpp_codegen.py", "test_rust_codegen.py", "test_dotnet.py"}


def _generated_client_present():
    # The presence of one generated wrapper stands for all of them: tempo_sim itself importing
    # proves only that the tracked __init__ is there.
    try:
        return importlib.util.find_spec("tempo_sim.tempo_world") is not None
    except ImportError:
        return False


collect_ignore = []
if not _generated_client_present():
    collect_ignore = [path.name for path in sorted(Path(__file__).parent.glob("test_*.py"))
                      if path.name not in REPO_SIDE_MODULES]

SERVER_PORT = int(os.environ.get("TEMPO_SERVER_PORT", "10001"))
SERVER_SOCKET = os.environ.get("TEMPO_SERVER_SOCKET", "").strip()
PACKAGED_BINARY = os.environ.get("TEMPO_PACKAGED_BINARY", "")
STARTUP_TIMEOUT_S = float(os.environ.get("TEMPO_SIM_STARTUP_TIMEOUT_S", "300"))
# A crash this soon after launch is a startup crash, not one in anything a test does.
EARLY_CRASH_WINDOW_S = 30.0
# How long a sim has to end once it has accepted quit(). It takes a few seconds; the rest is for a loaded machine.
EXIT_TIMEOUT_S = 60.0


def _env_seconds(name, default):
    """A duration in seconds from the environment: unset or empty is the default, 0 is none."""
    raw = os.environ.get(name, "").strip()
    if not raw:
        return default
    try:
        seconds = float(raw)
    except ValueError:
        raise pytest.UsageError(f"{name}={raw!r} is not a number of seconds")
    if seconds < 0:
        raise pytest.UsageError(f"{name}={raw!r} is negative; use 0 for no deadline")
    return seconds or None


# A deadline on every unary RPC a test against the sim makes (Step, SetStepsPerGameFrame, a level load...),
# so a sim whose game thread is wedged fails the test that wedged it instead of hanging the run: a sensors
# run once sat for two and a half hours on a Step that a deadlocked sim never answered. Long enough for a
# cold machine compiling shaders through a level load or a first rendered step. Streams get no deadline from
# it (see tempo_sim.with_request_timeout); their reads are bounded where they are read. A sim that misses it
# is taken to be wedged, and the session stops there (see pytest_runtest_makereport).
REQUEST_TIMEOUT_S = _env_seconds("TEMPO_TEST_REQUEST_TIMEOUT_S", 900.0)

# The running sim, for pytest_runtest_makereport to stop.
_sim_proc = None


def _tail(path, n=200):
    try:
        with open(path, "r", errors="replace") as f:
            return "".join(f.readlines()[-n:])
    except OSError:
        return "(no log captured)"


# -llm keeps the engine's low-level memory tracker on, on macOS. Without it, a packaged UE 5.8 Mac
# sim switches LLM off early in startup and frees every thread's tag stack, and a tag scope already
# open then pops an empty one: the intermittent FLLMThreadState::PopTag check below. With LLM left on
# there is no switch-off to race. The relaunch stays as the backstop.
LLM_ARGS = ["-llm"] if sys.platform == "darwin" else []


def _crashed_at_startup(returncode, seconds_since_launch):
    """Whether the sim died from a signal right after launch, which is worth one relaunch.

    UE 5.8's packaged Mac build intermittently fails an LLM check (FLLMThreadState::PopTag, "stack
    was empty on pop") on the main thread about a second and a half after exec, before its logging
    starts: a race between LLM switching itself off and a tag scope already open. It is the engine's,
    and a relaunch starts cleanly; it leaves only an empty sim.log and an assertion in the macOS
    unified log. A negative return code is a signal; a launcher script (Linux) reports one as 128+N.
    A sim that exits on its own, or late, is not retried: that is a failure to report."""
    by_signal = returncode < 0 or 128 < returncode < 128 + 64
    return by_signal and seconds_since_launch < EARLY_CRASH_WINDOW_S


def _open_sim_log(report_dir):
    if report_dir:
        os.makedirs(report_dir, exist_ok=True)
        return open(os.path.join(report_dir, "sim.log"), "wb")
    return tempfile.NamedTemporaryFile(prefix="tempo-sim-", suffix=".log", delete=False)


def _announce(pytestconfig, message):
    """A line that reaches the terminal (and so the CI log) from a fixture, past pytest's capture.
    Prefixed as a GitHub Actions warning, so a job that recovered still says so on its summary."""
    reporter = pytestconfig.pluginmanager.get_plugin("terminalreporter")
    line = f"::warning title=Sim relaunched::{message}"
    if reporter is not None:
        reporter.write_line(line)
    else:
        print(line)


@pytest.fixture(scope="session")
def sim_server(pytestconfig):
    if not PACKAGED_BINARY:
        pytest.fail(
            "TEMPO_PACKAGED_BINARY is not set. Run these tests via Scripts/TestPythonAPI.sh, or "
            "point it at the packaged launcher (e.g. Packaged/Linux/<Project>.sh)."
        )
    if not os.path.exists(PACKAGED_BINARY):
        pytest.fail(f"Packaged binary not found at {PACKAGED_BINARY}")

    import tempo_sim
    import tempo_sim.tempo_core as tc

    # RHI mode: the core/world/movement groups don't render, so they run with -nullrhi (no GPU
    # needed). The sensors group sets TEMPO_SIM_RENDER=1 to render off-screen (and wants a GPU).
    render = os.environ.get("TEMPO_SIM_RENDER", "0") == "1"
    rhi_args = ["-RenderOffScreen"] if render else ["-nullrhi"]
    # One endpoint argument, matching the server's exclusive transports.
    endpoint_args = [f"-ServerSocket={SERVER_SOCKET}"] if SERVER_SOCKET else [f"-ServerPort={SERVER_PORT}"]
    args = [
        PACKAGED_BINARY,
        *rhi_args,
        "-unattended",
        "-nopause",
        "-nosound",
        "-nosplash",
        *endpoint_args,
        *LLM_ARGS,
        "-stdout",
        "-fullstdoutlogoutput",
        # Extra launch arguments, split on whitespace: for running a group under different engine
        # settings, such as an RHI's threading cvars.
        *os.environ.get("TEMPO_SIM_EXTRA_ARGS", "").split(),
    ]
    # Capture the sim's full stdout/stderr. Prefer the report dir (TEMPO_TEST_REPORT_DIR) so the log
    # is uploaded as a CI artifact for post-mortem; fall back to a temp file locally.
    report_dir = os.environ.get("TEMPO_TEST_REPORT_DIR")

    if SERVER_SOCKET:
        tempo_sim.set_socket(SERVER_SOCKET)
    else:
        tempo_sim.set_server(port=SERVER_PORT)

    global _sim_proc
    for attempt in (1, 2):
        log = _open_sim_log(report_dir)
        print(f"Sim log: {log.name}")
        launched = time.monotonic()
        proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        _sim_proc = proc

        deadline = launched + STARTUP_TIMEOUT_S
        last_err = None
        ready = False
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                break
            try:
                # A deadline on each probe, or a sim that accepts the connection and never answers would hold
                # this call past STARTUP_TIMEOUT_S, which is checked only between probes. Session setup runs
                # outside _sim_request_deadline.
                # A game-world service, not a game-instance one: those are active before the startup map has
                # loaded, and a test's first call to a world service would find it "not active".
                with tempo_sim.with_request_timeout(max(1.0, min(10.0, deadline - time.monotonic()))):
                    tc.get_sim_time()
                ready = True
                break
            except Exception as e:  # gRPC server not accepting connections yet, or not answering
                last_err = e
                time.sleep(1.0)
        if ready:
            break

        log.close()
        if proc.poll() is None:
            proc.terminate()
            pytest.fail(
                f"Sim gRPC server did not become ready within {STARTUP_TIMEOUT_S}s "
                f"(last error: {last_err}). Log tail:\n{_tail(log.name)}"
            )
        lived = time.monotonic() - launched
        if attempt == 1 and _crashed_at_startup(proc.returncode, lived):
            # Kept for the post-mortem, beside the relaunch's sim.log.
            kept = os.path.join(os.path.dirname(log.name), "sim-crashed-at-startup.log")
            os.replace(log.name, kept)
            _announce(pytestconfig, f"The sim died at startup (exit code {proc.returncode}, after "
                                    f"{lived:.1f}s), so it was launched again. Its log: {kept}")
            continue
        pytest.fail(
            f"Sim exited early (exit code {proc.returncode}). Log tail:\n{_tail(log.name)}"
        )

    yield proc

    # Graceful shutdown first, then escalate. Briefly: a wedged sim never answers.
    if proc.poll() is not None:
        return
    quit_accepted = False
    try:
        with tempo_sim.with_request_timeout(10.0):
            tc.quit()
        quit_accepted = True
    except Exception:
        pass
    try:
        proc.wait(timeout=EXIT_TIMEOUT_S if quit_accepted else 20)
        return
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    # A sim that took the quit and never ended is a failure, not something to clean up quietly: the server's
    # shutdown once hung on every exit, and nothing noticed because this killed it.
    if quit_accepted:
        pytest.fail(f"The sim accepted quit() but was still running {EXIT_TIMEOUT_S:.0f}s later. "
                    f"Log tail:\n{_tail(log.name)}")


@pytest.fixture
def fixed_step(sim_server):
    """Put the sim in deterministic fixed-step mode (10 steps/s), paused with sim time
    grid-aligned, so a test can advance time by an exact number of full steps. Returns
    the steps-per-second."""
    import tempo_sim.tempo_core as tc
    import tempo_sim.TempoCore.Time_pb2 as Time

    steps_per_second = 10
    tc.set_time_mode(time_mode=Time.TM_FIXED_STEP)
    tc.set_sim_steps_per_second(sim_steps_per_second=steps_per_second)
    tc.pause()
    # Entering fixed-step mode from an arbitrary wall-clock sim time leaves sim time
    # off the fixed-step grid. The first fixed-step frame only advances by the partial
    # amount needed to reach the next grid line (snap-to-grid), not a full 1/SPS step.
    # Whether that priming frame ticks before `pause()` takes effect is a race (it
    # usually does locally, but not under CI load), so do it explicitly here. After
    # this step sim time is grid-aligned and every subsequent step advances exactly
    # 1/SPS, making the per-step assertions deterministic.
    tc.step()
    return steps_per_second


@pytest.fixture(autouse=True)
def _sim_request_deadline(request):
    """Give a test against the sim REQUEST_TIMEOUT_S on each unary RPC, for its fixtures and body. Scoped to
    the test, never process-wide: the contract tests assert the client's own default, and may share the
    session (`pytest Tests/Python`)."""
    if "sim_server" not in request.fixturenames or REQUEST_TIMEOUT_S is None:
        yield
        return
    import tempo_sim

    with tempo_sim.with_request_timeout(REQUEST_TIMEOUT_S):
        yield


def _missed_deadline(exc):
    import grpc

    seen = set()
    while exc is not None and id(exc) not in seen:
        seen.add(id(exc))
        code = getattr(exc, "code", None)
        if isinstance(exc, grpc.RpcError) and callable(code) and code() == grpc.StatusCode.DEADLINE_EXCEEDED:
            return True
        exc = exc.__cause__ or exc.__context__
    return False


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    """A call that missed REQUEST_TIMEOUT_S means the sim is wedged, and every later test would wait out its
    own deadlines against it. Stop the sim, and the session after this test, as -x would."""
    outcome = yield
    report = outcome.get_result()
    if not report.failed or call.excinfo is None or not _missed_deadline(call.excinfo.value):
        return
    item.session.shouldstop = f"{item.nodeid} missed its {REQUEST_TIMEOUT_S:.0f}s request deadline; the sim is wedged"
    if _sim_proc is not None and _sim_proc.poll() is None:
        _sim_proc.kill()
