#!/bin/bash
# End-to-end test for automatic BibTeX support:
# 1. Standalone (test/bib.tex + test/refs.bib): resolves citations with no disk artifacts.
# 2. Stream mode in an empty directory: reads .tex and .bib purely from VFS.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
TEXPRESSO="$REPO_DIR/build/texpresso"
WORK_DIR=$(mktemp -d "${TMPDIR:-/tmp}/texpresso-bibtest-XXXXXX")
PID=""
trap 'kill "$PID" 2>/dev/null || true; rm -rf "$WORK_DIR"' EXIT

escape_sexp() {
  sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\t/\\t/g' "$1" | \
    awk '{ if (NR > 1) printf "\\n"; printf "%s", $0 }'
}

check_resolved() {
  local mode="$1" out="$2" err="$3"
  local fp
  fp=$(awk '/^\(truncate out 0\)/ { buf = ""; next } { buf = buf $0 "\n" } END { printf "%s", buf }' "$out")
  grep -qE '\[bibtex\] generated bib\.bbl' "$err" || { echo "FAIL ($mode): no bib.bbl generated"; cat "$err"; exit 1; }
  printf '%s' "$fp" | grep -q 'lookup-file read successful "bib.bbl"' || { echo "FAIL ($mode): final pass missed bib.bbl"; exit 1; }
  if printf '%s' "$fp" | grep -q 'Citation .* undefined'; then
    echo "FAIL ($mode): undefined citations on final pass"
    exit 1
  fi
}

# 1. Standalone mode: no build step, no disk artifacts.
SDL_VIDEODRIVER=dummy "$TEXPRESSO" -test-initialize "$SCRIPT_DIR/bib.tex" \
  >"$WORK_DIR/1.out" 2>"$WORK_DIR/1.err"
check_resolved "standalone" "$WORK_DIR/1.out" "$WORK_DIR/1.err"
for ext in aux bbl blg log xdv synctex; do
  [ ! -e "$SCRIPT_DIR/bib.$ext" ] || { echo "FAIL: unexpected disk artifact test/bib.$ext"; exit 1; }
done

# 2. Stream mode in an empty temp dir (proves VFS-only operation).
EMPTY="$WORK_DIR/empty"
mkdir -p "$EMPTY"
mkfifo "$WORK_DIR/fifo"
TEX_CONTENT=$(escape_sexp "$SCRIPT_DIR/bib.tex")
BIB_CONTENT=$(escape_sexp "$SCRIPT_DIR/refs.bib")

SDL_VIDEODRIVER=dummy "$TEXPRESSO" -stream -test-initialize "$EMPTY/bib.tex" \
  < "$WORK_DIR/fifo" >"$WORK_DIR/2.out" 2>"$WORK_DIR/2.err" &
PID=$!
exec 3>"$WORK_DIR/fifo"
printf '(register "%s/bib.tex")\n' "$EMPTY" >&3
printf '(open "%s/bib.tex" "%s")\n' "$EMPTY" "$TEX_CONTENT" >&3
printf '(open "%s/refs.bib" "%s")\n' "$EMPTY" "$BIB_CONTENT" >&3
printf '(resume)\n' >&3
exec 3>&-
wait "$PID"; PID=""
check_resolved "stream" "$WORK_DIR/2.out" "$WORK_DIR/2.err"

echo "PASS: bibtex test (standalone + stream)"
