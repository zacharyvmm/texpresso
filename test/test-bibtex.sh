#!/bin/bash
# Test built-in BibTeX support end-to-end:
# 1. Standalone mode (no build step, no (rerun t), just test/bib.tex + test/refs.bib):
#    automatically runs BibTeX in memory, produces bib.bbl in VFS (no disk artifacts),
#    and resolves all citations on the final pass.
# 2. Stream mode (-stream): reads both .tex and .bib purely from VFS via (open ...).
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
TEX_FILE="$SCRIPT_DIR/bib.tex"
BIB_FILE="$SCRIPT_DIR/refs.bib"

if [ ! -f "$TEX_FILE" ] || [ ! -f "$BIB_FILE" ]; then
  echo "FAIL: test/bib.tex or test/refs.bib not found" >&2
  exit 1
fi

STDOUT_FILE=$(mktemp /tmp/texpresso-bib-stdout-XXXXXX)
STDERR_FILE=$(mktemp /tmp/texpresso-bib-stderr-XXXXXX)
FIFO=$(mktemp -u /tmp/texpresso-bib-fifo-XXXXXX)
mkfifo "$FIFO"

cleanup() {
  rm -f "$STDOUT_FILE" "$STDERR_FILE" "$FIFO"
  kill "$PID" 2>/dev/null || true
}
trap cleanup EXIT

check_results() {
  local mode="$1"
  local fail=0

  for msg in \
    '\[bibtex\] initial bibliography pass' \
    '\[bibtex\] generated bib\.bbl' \
    'BibTeX execution: Spotless execution\.'
  do
    if ! grep -qE "$msg" "$STDERR_FILE"; then
      echo "FAIL ($mode): missing stderr message matching: $msg"
      fail=1
    fi
  done

  # Extract output from the final pass (after the last "(truncate out 0)").
  local final_pass
  final_pass=$(awk '/^\(truncate out 0\)/ { buf = ""; next } { buf = buf $0 "\n" } END { printf "%s", buf }' "$STDOUT_FILE")

  if ! printf '%s' "$final_pass" | grep -q 'lookup-file read successful "bib.bbl"'; then
    echo "FAIL ($mode): final pass did not read bib.bbl"
    fail=1
  fi

  if printf '%s' "$final_pass" | grep -q 'Citation .* undefined'; then
    echo "FAIL ($mode): final pass still has undefined citations"
    fail=1
  fi

  if [ $fail -eq 1 ]; then
    echo "--- stderr ($mode) ---"
    cat "$STDERR_FILE"
    echo "--- final pass stdout ($mode) ---"
    printf '%s\n' "$final_pass"
    exit 1
  fi
}

# 1. Standalone mode: just the .tex and .bib on disk, no prior build step.
if ! SDL_VIDEODRIVER=dummy build/texpresso -test-initialize test/bib.tex \
  >"$STDOUT_FILE" 2>"$STDERR_FILE"; then
  echo "FAIL (standalone): texpresso exited with error"
  cat "$STDERR_FILE"
  exit 1
fi

check_results "standalone"

# Ensure no build artifacts were written to disk.
for ext in aux bbl blg log xdv synctex; do
  if [ -e "$SCRIPT_DIR/bib.$ext" ]; then
    echo "FAIL (standalone): unexpected disk artifact test/bib.$ext"
    exit 1
  fi
done

# 2. Stream mode: both .tex and .bib supplied via VFS (open ...) commands.
escape_sexp() {
  sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\t/\\t/g' "$1" | \
    awk '{ if (NR > 1) printf "\\n"; printf "%s", $0 }'
}

TEX_CONTENT=$(escape_sexp "$TEX_FILE")
BIB_CONTENT=$(escape_sexp "$BIB_FILE")

SDL_VIDEODRIVER=dummy build/texpresso -stream -test-initialize test/bib.tex \
  < "$FIFO" >"$STDOUT_FILE" 2>"$STDERR_FILE" &
PID=$!

exec 3>"$FIFO"
printf '(register "%s")\n' "$TEX_FILE" >&3
printf '(open "%s" "%s")\n' "$TEX_FILE" "$TEX_CONTENT" >&3
printf '(open "%s" "%s")\n' "$BIB_FILE" "$BIB_CONTENT" >&3
printf '(resume)\n' >&3
exec 3>&-

if ! wait "$PID"; then
  echo "FAIL (stream): texpresso exited with error"
  cat "$STDERR_FILE"
  exit 1
fi
PID=""

check_results "stream"

echo "PASS: bibtex test (standalone + stream)"
