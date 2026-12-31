#!/usr/bin/env bash
# Copyright Tempo Simulation, LLC. All Rights Reserved

# Prints the path of the Python interpreter that ships with Unreal: FindEnginePython.sh <EngineDir>
#
# Until UE 5.9 it was at Binaries/ThirdParty/Python3/<Platform>. UE 5.9 put the version in the path and
# ships a script that says which one to use.

ENGINE_DIR="${1//\\//}"

if [[ "$OSTYPE" = "msys"* || "$OSTYPE" = "cygwin"* ]]; then
  ENGINE_DIR=$(cygpath -a "$ENGINE_DIR")
  PLATFORM="Win64"
  PYTHON_EXE="$ENGINE_DIR/Binaries/ThirdParty/Python3/Win64/python.exe"
elif [[ "$OSTYPE" = "darwin"* ]]; then
  PLATFORM="Mac"
  PYTHON_EXE="$ENGINE_DIR/Binaries/ThirdParty/Python3/Mac/bin/python3"
elif [[ "$OSTYPE" = "linux-gnu"* ]]; then
  PLATFORM="Linux"
  PYTHON_EXE="$ENGINE_DIR/Binaries/ThirdParty/Python3/Linux/bin/python3"
else
  echo "FindEnginePython.sh: unsupported platform (OSTYPE=$OSTYPE)" >&2
  exit 1
fi

PYTHON_VERSIONS="$ENGINE_DIR/Source/ThirdParty/Python3/python_versions.sh"
if [ -f "$PYTHON_VERSIONS" ]; then
  # Sets PYTHON_EXE.
  source "$PYTHON_VERSIONS"
  python_versions "$PLATFORM" || exit 1
fi

if [ ! -f "$PYTHON_EXE" ]; then
  echo "FindEnginePython.sh: Unreal's Python was not found at $PYTHON_EXE" >&2
  exit 1
fi
echo "$PYTHON_EXE"
