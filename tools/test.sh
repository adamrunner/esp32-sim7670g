#!/usr/bin/env bash
#
# test.sh - run the complete host test suite (see tests/README.md).
#
# Usage: tools/test.sh [unittest args...]   e.g. tools/test.sh -v
#
# Picks a Python 3 (Homebrew first) and, if the selected Apple developer
# directory has no working compiler, falls back to the Command Line Tools.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

if [[ -x /opt/homebrew/bin/python3 ]]; then
    PYTHON=/opt/homebrew/bin/python3
else
    PYTHON="$(command -v python3 || true)"
fi
[[ -n "$PYTHON" ]] || { echo "test.sh: python3 not found" >&2; exit 1; }

if [[ "$(uname)" == Darwin && -z "${DEVELOPER_DIR:-}" ]] \
        && ! echo 'int main(void){return 0;}' \
             | cc -x c - -o /dev/null >/dev/null 2>&1 \
        && [[ -d /Library/Developer/CommandLineTools ]]; then
    export DEVELOPER_DIR=/Library/Developer/CommandLineTools
fi

export PYTHONDONTWRITEBYTECODE=1
exec "$PYTHON" -m unittest discover -s tests "$@"
