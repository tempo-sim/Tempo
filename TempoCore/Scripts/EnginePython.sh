#!/usr/bin/env bash
# Copyright Tempo Simulation, LLC. All Rights Reserved

# Runs the Python that ships with Unreal: EnginePython.sh <EngineDir> <arguments for Python>
# Plugins' pre-build steps go through this because the interpreter's path depends on the engine version.

SCRIPT_DIR=$( cd -- "$( dirname -- "${BASH_SOURCE[0]}" )" &> /dev/null && pwd )
PYTHON_EXE=$("$SCRIPT_DIR/FindEnginePython.sh" "$1") || exit 1
shift
exec "$PYTHON_EXE" "$@"
