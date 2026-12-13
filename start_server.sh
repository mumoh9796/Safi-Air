#!/usr/bin/env sh
# One-click Safi-Air server for Linux / macOS: venv -> install -> .env -> run.
set -e
cd "$(dirname "$0")/server"
[ -d .venv ] || python3 -m venv .venv
. .venv/bin/activate
python -m pip install --quiet --disable-pip-version-check -r requirements.txt
if [ ! -f .env ]; then cp .env.example .env; echo "Created server/.env - put the API key from your teammate in it."; fi
exec python app.py
