# Copyright Tempo Simulation, LLC. All Rights Reserved

"""How many compilers a C++ client build runs (gen_naming.build_jobs, cmake_build), on faked machines.

Needs no sim, no wheel and no compiler. Run with Scripts/TestPythonAPI.sh codegen.
"""

import ctypes
import os
import subprocess
import sys
import types

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "TempoCore", "Content", "Python"))

import gen_naming  # noqa: E402

pytestmark = pytest.mark.codegen

GB = 1024 ** 3


@pytest.fixture(autouse=True)
def sixteen_cores(monkeypatch):
    monkeypatch.delenv("TEMPO_CPP_BUILD_JOBS", raising=False)
    monkeypatch.setattr(gen_naming.os, "cpu_count", lambda: 16)


@pytest.fixture
def windows(monkeypatch):
    """A Windows machine whose free memory the test sets, through GlobalMemoryStatusEx itself."""
    machine = types.SimpleNamespace(physical=29.5, commit=31.4, readable=True)

    def global_memory_status_ex(reference):
        status = reference._obj
        assert status.dwLength == ctypes.sizeof(status)
        status.ullTotalPhys, status.ullTotalPageFile = int(29.5 * GB), int(31.4 * GB)
        status.ullAvailPhys, status.ullAvailPageFile = int(machine.physical * GB), int(machine.commit * GB)
        return machine.readable

    kernel32 = types.SimpleNamespace(GlobalMemoryStatusEx=global_memory_status_ex)
    monkeypatch.setattr(ctypes, "windll", types.SimpleNamespace(kernel32=kernel32), raising=False)
    monkeypatch.setattr(gen_naming.platform, "system", lambda: "Windows")
    return machine


@pytest.mark.parametrize("physical, commit, jobs", [
    (29.5, 31.4, 14),  # idle
    (20, 9, 4),        # commit runs out first
    (7, 25, 3),        # physical memory runs out first
    (20, 0.5, 1),      # never fewer than one
    (20, 0, 1),
    (200, 200, 16),    # never more than one per core
])
def test_windows_counts_what_is_free(windows, physical, commit, jobs):
    windows.physical, windows.commit = physical, commit
    assert gen_naming.build_jobs() == jobs


def test_windows_without_figures_uses_the_cores(windows):
    windows.readable = False
    assert gen_naming.build_jobs() == 16


def test_elsewhere_counts_physical_memory(monkeypatch):
    monkeypatch.setattr(gen_naming.platform, "system", lambda: "Linux")
    pages = {"SC_PHYS_PAGES": 8 * GB // 4096, "SC_PAGE_SIZE": 4096}
    monkeypatch.setattr(gen_naming.os, "sysconf", pages.__getitem__, raising=False)
    assert gen_naming.build_jobs() == 4


@pytest.mark.parametrize("override, jobs", [("6", 6), ("40", 40), ("0", 1), ("many", 1), ("", 1)])
def test_the_override_wins_when_it_is_a_count(windows, monkeypatch, override, jobs):
    windows.commit = 1
    monkeypatch.setenv("TEMPO_CPP_BUILD_JOBS", override)
    assert gen_naming.build_jobs() == jobs


@pytest.fixture
def builds(monkeypatch, tmp_path):
    """Runs cmake_build with cmake faked: each build's exit code comes from `codes`."""
    def build(generator, codes, before_retry=lambda: None):
        (tmp_path / "CMakeCache.txt").write_text("A:STRING=b\nCMAKE_GENERATOR:INTERNAL={}\n".format(generator))
        commands, remaining = [], list(codes)

        def run(command, **kwargs):
            commands.append(command)
            before_retry()
            return subprocess.CompletedProcess(command, remaining.pop(0))

        monkeypatch.setattr(gen_naming.subprocess, "run", run)
        try:
            gen_naming.cmake_build(tmp_path)
            return commands, True
        except subprocess.CalledProcessError:
            return commands, False
    return build


def parallel(command):
    return int(command[command.index("--parallel") + 1])


def test_visual_studio_gets_the_count_for_cl_too(windows, builds):
    windows.commit = 9
    commands, succeeded = builds("Visual Studio 17 2022", [0])
    assert succeeded and len(commands) == 1
    assert parallel(commands[0]) == 4
    assert commands[0][-2:] == ["--", "/p:CL_MPCount=4"]


def test_ninja_gets_no_msbuild_property(windows, builds):
    commands, succeeded = builds("Ninja", [0])
    assert succeeded and "--" not in commands[0]


def test_a_failed_windows_build_is_retried_once_with_half_the_jobs(windows, builds):
    commands, succeeded = builds("Visual Studio 17 2022", [1, 0])
    assert succeeded and [parallel(command) for command in commands] == [14, 7]
    assert commands[1][-1] == "/p:CL_MPCount=7"
    commands, succeeded = builds("Visual Studio 17 2022", [1, 1])
    assert not succeeded and len(commands) == 2


def test_the_retry_heeds_memory_taken_meanwhile(windows, builds):
    def neighbour_grows():
        windows.commit = 5
    commands, _ = builds("Visual Studio 17 2022", [1, 0], neighbour_grows)
    assert [parallel(command) for command in commands] == [14, 2]


def test_no_retry_where_it_could_not_help(windows, builds, monkeypatch):
    windows.commit = 1
    commands, succeeded = builds("Visual Studio 17 2022", [1])
    assert not succeeded and len(commands) == 1
    monkeypatch.setattr(gen_naming.platform, "system", lambda: "Linux")
    commands, succeeded = builds("Unix Makefiles", [1])
    assert not succeeded and len(commands) == 1
