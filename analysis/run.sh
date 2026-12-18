#!/bin/bash
# Wrapper: runs an analysis script with uv from any directory.  analysis/run.sh timeline.py DIR...
here=$(cd "$(dirname "$0")" && pwd)
script=$1; shift
exec uv run --quiet --project "$here" python "$here/$script" "$@"
