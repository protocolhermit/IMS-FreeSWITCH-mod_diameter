#!/bin/bash
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
python3.11 -m venv "$DIR/venv"
"$DIR/venv/bin/pip" install --quiet python-diameter==0.9.0
echo "peer venv ready"
