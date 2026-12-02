#!/usr/bin/env bash
#
# Render the Hot Rod C++17 client user guide to self-contained HTML.
#
# This is the single source of truth for "how the docs are built" — the CMake
# `docs` target and the GitHub Pages workflow (.github/workflows/docs.yml) both
# call this script, so "looks right locally" means "looks right on Pages".
#
# Usage:
#   scripts/build-docs.sh [--out DIR] [--serve [PORT]] [--watch]
#
#   (no flags)      Render once to documentation/_build/index.html
#   --out DIR       Output directory (default: documentation/_build)
#   --serve [PORT]  Render, then serve the output over HTTP (default port 8000)
#   --watch         Rebuild on every change under documentation/ (needs `entr`)
#
# Requires: asciidoctor (gem install asciidoctor). --serve needs python3.
set -euo pipefail

# Resolve repo root from this script's location, so it works from any CWD.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DOC_SRC="${ROOT}/documentation"
OUT="${DOC_SRC}/_build"
SERVE=0
PORT=8000
WATCH=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out)   OUT="$2"; shift 2 ;;
        --serve) SERVE=1; shift
                 if [[ $# -gt 0 && "$1" =~ ^[0-9]+$ ]]; then PORT="$1"; shift; fi ;;
        --watch) WATCH=1; shift ;;
        -h|--help)
                 grep '^#' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

if ! command -v asciidoctor >/dev/null 2>&1; then
    echo "error: asciidoctor not found. Install it with: gem install asciidoctor" >&2
    exit 1
fi

render() {
    mkdir -p "${OUT}"
    asciidoctor -o "${OUT}/index.html" "${DOC_SRC}/index.adoc"
    # Copy the TOC assets when present (added by the conventions-polish commit);
    # rendering still works without them (index.adoc falls back to a plain TOC).
    for asset in css js; do
        if [[ -d "${DOC_SRC}/${asset}" ]]; then
            rm -rf "${OUT:?}/${asset}"
            cp -r "${DOC_SRC}/${asset}" "${OUT}/"
        fi
    done
    echo "built: ${OUT}/index.html"
}

render

if [[ "${WATCH}" == "1" ]]; then
    if ! command -v entr >/dev/null 2>&1; then
        echo "error: --watch needs \`entr\` (e.g. dnf install entr)" >&2
        exit 1
    fi
    echo "watching ${DOC_SRC} — Ctrl-C to stop"
    # -d: exit (and the loop re-runs) when a watched dir changes too.
    while true; do
        find "${DOC_SRC}" -name '*.adoc' -o -name '*.css' -o -name '*.js' \
            | entr -d "${BASH_SOURCE[0]}" --out "${OUT}" || true
    done
fi

if [[ "${SERVE}" == "1" ]]; then
    echo "serving ${OUT} at http://localhost:${PORT}/  — Ctrl-C to stop"
    exec python3 -m http.server "${PORT}" --directory "${OUT}"
fi
