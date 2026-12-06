#!/bin/bash
# End-to-end tests for automatic BibTeX support.
# Optional extra flags (e.g. -texlive or -tectonic) are forwarded to texpresso.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
TEXPRESSO="$REPO_DIR/build/texpresso"
EXTRA_FLAGS=("$@")
WORK_DIR=$(mktemp -d "${TMPDIR:-/tmp}/texpresso-bibtest-XXXXXX")
WORK_DIR=$(cd "$WORK_DIR" && pwd -P)
PID=""
trap 'kill "$PID" 2>/dev/null || true; rm -rf "$WORK_DIR"' EXIT

escape_sexp() {
  sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\t/\\t/g' "$1" | \
    awk '{ if (NR > 1) printf "\\n"; printf "%s", $0 }'
}

final_pass() {
  awk '/^\(truncate out 0\)/ { buf = ""; next } { buf = buf $0 "\n" } END { printf "%s", buf }' "$1"
}

check_resolved() {
  local mode="$1" out="$2" err="$3" bbl="${4:-bib.bbl}"
  local fp
  fp=$(final_pass "$out")
  grep -qE "\\[bibtex\\] generated ${bbl}" "$err" || { echo "FAIL ($mode): no $bbl generated"; cat "$err"; exit 1; }
  printf '%s' "$fp" | grep -q "lookup-file read successful \"$bbl\"" || { echo "FAIL ($mode): final pass missed $bbl"; exit 1; }
  if printf '%s' "$fp" | grep -q 'Citation .* undefined'; then
    echo "FAIL ($mode): undefined citations on final pass"
    exit 1
  fi
}

# 1. Standalone mode: no build step, no disk artifacts.
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" -test-initialize "$SCRIPT_DIR/bib.tex" \
  >"$WORK_DIR/1.out" 2>"$WORK_DIR/1.err"
check_resolved "standalone" "$WORK_DIR/1.out" "$WORK_DIR/1.err"
for ext in aux bbl blg log xdv synctex; do
  [ ! -e "$SCRIPT_DIR/bib.$ext" ] || { echo "FAIL: unexpected disk artifact test/bib.$ext"; exit 1; }
done

# 2. Stream mode in an empty temp dir (proves VFS-only operation).
EMPTY="$WORK_DIR/empty"
mkdir -p "$EMPTY"
mkfifo "$WORK_DIR/fifo2"
TEX_CONTENT=$(escape_sexp "$SCRIPT_DIR/bib.tex")
BIB_CONTENT=$(escape_sexp "$SCRIPT_DIR/refs.bib")

SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" -stream -test-initialize "$EMPTY/bib.tex" \
  < "$WORK_DIR/fifo2" >"$WORK_DIR/2.out" 2>"$WORK_DIR/2.err" &
PID=$!
exec 3>"$WORK_DIR/fifo2"
printf '(register "%s/bib.tex")\n' "$EMPTY" >&3
printf '(open "%s/bib.tex" "%s")\n' "$EMPTY" "$TEX_CONTENT" >&3
printf '(open "%s/refs.bib" "%s")\n' "$EMPTY" "$BIB_CONTENT" >&3
printf '(resume)\n' >&3
exec 3>&-
wait "$PID"; PID=""
check_resolved "stream" "$WORK_DIR/2.out" "$WORK_DIR/2.err"

# 3. Parent-relative, duplicate, and alias-colliding database names.
mkdir -p "$WORK_DIR/shared" "$WORK_DIR/doc"
cp "$SCRIPT_DIR/refs.bib" "$WORK_DIR/shared/refs.bib"
cat > "$WORK_DIR/doc/_txp_dep_0.bib" <<'EOF'
@misc{localzero, author={Z}, title={Local Zero}, year={2021}}
EOF
cat > "$WORK_DIR/doc/rel.tex" <<'EOF'
\documentclass[12pt]{article}
\begin{document}
Cite~\cite{knuth1984} and~\cite{localzero}.
\bibliographystyle{plain}
\bibliography{../shared/refs,_txp_dep_0,../shared/refs}
\end{document}
EOF
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" -test-initialize "$WORK_DIR/doc/rel.tex" \
  >"$WORK_DIR/3.out" 2>"$WORK_DIR/3.err"
check_resolved "parent-rel-dup-collision" "$WORK_DIR/3.out" "$WORK_DIR/3.err" "rel.bbl"

# 4. Removing last \cite clears stale .bbl; immediate re-add regenerates it.
mkdir -p "$WORK_DIR/live"
cp "$SCRIPT_DIR/refs.bib" "$WORK_DIR/live/refs.bib"
cat > "$WORK_DIR/live/clear.tex" <<'EOF'
\documentclass[12pt]{article}
\begin{document}
Cite~\cite{knuth1984}.
\bibliographystyle{plain}
\bibliography{refs}
\end{document}
EOF
mkfifo "$WORK_DIR/fifo4"
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" "$WORK_DIR/live/clear.tex" \
  < "$WORK_DIR/fifo4" >"$WORK_DIR/4.out" 2>"$WORK_DIR/4.err" &
PID=$!
exec 3>"$WORK_DIR/fifo4"
for _ in $(seq 1 40); do
  grep -q '\[bibtex\] generated clear\.bbl' "$WORK_DIR/4.err" 2>/dev/null && break
  sleep 0.1
done
sleep 0.3
printf '(open "%s/live/clear.tex" "\\\\documentclass[12pt]{article}\\n\\\\begin{document}\\nNo cite.\\n\\\\bibliographystyle{plain}\\n\\\\bibliography{refs}\\n\\\\end{document}\\n")\n' "$WORK_DIR" >&3
for _ in $(seq 1 40); do
  grep -q '\[bibtex\] cleared stale clear\.bbl' "$WORK_DIR/4.err" 2>/dev/null && break
  sleep 0.1
done
printf '(open "%s/live/clear.tex" "\\\\documentclass[12pt]{article}\\n\\\\begin{document}\\nCite~\\\\cite{knuth1984}.\\n\\\\bibliographystyle{plain}\\n\\\\bibliography{refs}\\n\\\\end{document}\\n")\n' "$WORK_DIR" >&3
for _ in $(seq 1 60); do
  [ "$(grep -c '\[bibtex\] generated clear\.bbl' "$WORK_DIR/4.err" 2>/dev/null || echo 0)" -ge 2 ] && break
  sleep 0.1
done
exec 3>&-
kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; PID=""
grep -q '\[bibtex\] cleared stale clear\.bbl' "$WORK_DIR/4.err" || { echo "FAIL (clear-stale-bbl): stale bbl not cleared"; cat "$WORK_DIR/4.err"; exit 1; }
[ "$(grep -c '\[bibtex\] generated clear\.bbl' "$WORK_DIR/4.err" || echo 0)" -ge 2 ] || { echo "FAIL (readd-cite): bbl not regenerated after re-adding cite"; cat "$WORK_DIR/4.err"; exit 1; }

# 5. Direct \input{refs.bib} disk edit + (rescan) still triggers normal TeX rollback.
mkdir -p "$WORK_DIR/rawin"
printf 'RAW_BEFORE\n' > "$WORK_DIR/rawin/refs.bib"
cat > "$WORK_DIR/rawin/raw.tex" <<'EOF'
\documentclass[12pt]{article}
\begin{document}
\input{refs.bib}
\end{document}
EOF
mkfifo "$WORK_DIR/fifo5"
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" "$WORK_DIR/rawin/raw.tex" \
  < "$WORK_DIR/fifo5" >"$WORK_DIR/5.out" 2>"$WORK_DIR/5.err" &
PID=$!
exec 3>"$WORK_DIR/fifo5"
sleep 0.8
printf 'RAW_AFTER\n' > "$WORK_DIR/rawin/refs.bib"
printf '(rescan)\n' >&3
for _ in $(seq 1 30); do
  grep -q '\[scan\] file refs\.bib has changed' "$WORK_DIR/5.err" 2>/dev/null && break
  sleep 0.1
done
exec 3>&-
kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; PID=""
grep -q '\[scan\] file refs\.bib has changed' "$WORK_DIR/5.err" || { echo "FAIL (raw-input-bib): rescan did not trigger normal scan_entry"; cat "$WORK_DIR/5.err"; exit 1; }

# 6. Alternating .bbl loop stops at rerun cap (5) instead of looping forever.
mkdir -p "$WORK_DIR/loop"
cat > "$WORK_DIR/loop/refs.bib" <<'EOF'
@misc{a, author={A}, title={{{\gdef\seenA{1}}}Alpha}, year={2020}}
@misc{b, author={B}, title={Beta}, year={2021}}
EOF
cat > "$WORK_DIR/loop/alt.tex" <<'EOF'
\documentclass[12pt]{article}
\begin{document}
\def\seenA{0}
\bibliographystyle{plain}
\bibliography{refs}
\ifnum\seenA=1 \cite{b}\else\cite{a}\fi
\end{document}
EOF
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" -test-initialize "$WORK_DIR/loop/alt.tex" \
  >"$WORK_DIR/6.out" 2>"$WORK_DIR/6.err"
grep -q '\[bibtex\] reached rerun limit' "$WORK_DIR/6.err" || { echo "FAIL (rerun-cap): alternating bbl did not stop at limit"; cat "$WORK_DIR/6.err"; exit 1; }

# 7. \includeonly picks up citations from an excluded chapter's existing .aux.
mkdir -p "$WORK_DIR/inconly"
cp "$SCRIPT_DIR/refs.bib" "$WORK_DIR/inconly/refs.bib"
printf 'Chapter 1 cites \\cite{knuth1984}.\n' > "$WORK_DIR/inconly/ch1.tex"
printf '\\relax \n\\citation{knuth1984}\n' > "$WORK_DIR/inconly/ch1.aux"
printf 'Chapter 2.\n' > "$WORK_DIR/inconly/ch2.tex"
cat > "$WORK_DIR/inconly/inc.tex" <<'EOF'
\documentclass[12pt]{article}
\includeonly{ch2}
\begin{document}
\bibliographystyle{plain}
\include{ch1}
\bibliography{refs}
\include{ch2}
\end{document}
EOF
SDL_VIDEODRIVER=dummy "$TEXPRESSO" "${EXTRA_FLAGS[@]}" -test-initialize "$WORK_DIR/inconly/inc.tex" \
  >"$WORK_DIR/7.out" 2>"$WORK_DIR/7.err"
check_resolved "includeonly" "$WORK_DIR/7.out" "$WORK_DIR/7.err" "inc.bbl"

echo "PASS: bibtex test (all 7 scenarios)"
