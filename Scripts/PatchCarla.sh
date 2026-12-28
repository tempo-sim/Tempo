#!/usr/bin/env bash

set -e

# Exports CARLA's frame counter from its plugin, which TempoCarlaBridge needs in an editor build: CARLA's
# headers read it inline, so any module that sends on a CARLA sensor's stream must link it, and CARLA
# does not export it. Changes one line of the project's CarlaEngine.h; running it again changes
# nothing, and -restore puts CARLA's line back. In a project without CARLA's source it does nothing.
# See docs/plugins/tempo-carla-bridge.md.

SCRIPT_DIR=$( cd -- "$( dirname -- "${BASH_SOURCE[0]}" )" &> /dev/null && pwd )
PROJECT_ROOT=$("$SCRIPT_DIR"/FindProjectRoot.sh)

FROM="static uint64_t FrameCounter;"
TO="static CARLA_API uint64_t FrameCounter;"
if [ "$1" = "-restore" ]; then
  ORIGINAL="$FROM"; FROM="$TO"; TO="$ORIGINAL"
fi

HEADER="$PROJECT_ROOT/Plugins/Carla/Source/Carla/Game/CarlaEngine.h"
if [ ! -f "$HEADER" ]; then
  echo "No CARLA source at $HEADER; nothing to patch."
  exit 0
fi

# Indentation and line endings (LF or CRLF) are kept.
if grep -qE "^[[:space:]]*$TO[[:space:]]*$" "$HEADER"; then
  echo "Nothing to change in $HEADER"
elif grep -qE "^[[:space:]]*$FROM[[:space:]]*$" "$HEADER"; then
  FROM="$FROM" TO="$TO" perl -pi -e 's/^([ \t]*)\Q$ENV{FROM}\E(?=\s*$)/$1$ENV{TO}/' "$HEADER"
  echo "Changed \"$FROM\" to \"$TO\" in $HEADER"
else
  echo "Error: $HEADER does not have the line \"$FROM\". This version of CARLA is not one TempoCarlaBridge knows." >&2
  exit 1
fi
