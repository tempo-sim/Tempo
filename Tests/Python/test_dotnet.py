# Copyright Tempo Simulation, LLC. All Rights Reserved

"""Which of an engine's .NET runtimes the code generator runs (gen_protos.find_dotnet), on faked Windows machines.

Needs no sim, no wheel and no engine. Run with Scripts/TestPythonAPI.sh codegen.
"""

import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "TempoCore", "Content", "Python"))

import gen_protos  # noqa: E402

pytestmark = pytest.mark.codegen


@pytest.fixture
def find_dotnet(monkeypatch, tmp_path):
    """Asks a Windows machine for its .NET, in an engine with the given folders. Returns the folder chosen."""
    def find(machine, *folders):
        for folder in folders:
            dotnet = tmp_path / "Binaries" / "ThirdParty" / "DotNet" / folder / "dotnet.exe"
            dotnet.parent.mkdir(parents=True)
            dotnet.touch()
        monkeypatch.setattr(gen_protos.platform, "system", lambda: "Windows")
        monkeypatch.setattr(gen_protos.platform, "machine", lambda: machine)
        generator = object.__new__(gen_protos.ProtoGenerator)
        generator.engine_dir = tmp_path
        return generator.find_dotnet().parent.name
    return find


@pytest.mark.parametrize("machine, expected", [("AMD64", "win-x64"), ("ARM64", "win-arm64")])
def test_an_engine_with_both_architectures_gives_the_machines_own(find_dotnet, machine, expected):
    assert find_dotnet(machine, "10.0/win-arm64", "10.0/win-x64") == expected


def test_an_arm_machine_takes_x64_from_an_engine_with_nothing_else(find_dotnet):
    assert find_dotnet("ARM64", "10.0/win-x64") == "win-x64"


def test_an_engine_that_does_not_name_the_architecture(find_dotnet):
    assert find_dotnet("AMD64", "6.0.302/windows") == "windows"
