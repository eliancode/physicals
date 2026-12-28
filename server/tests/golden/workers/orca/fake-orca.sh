#!/bin/sh
# Fake OrcaSlicer CLI for the goldens. Pass 1 (--assemble) reads the model and settings and writes project.3mf,
# pass 2 (--slice) writes plate_1.gcode. A word in the model picks the behaviour.
# If a directory `record` exists next to this script, each pass writes there what it was given.
# If `preview-project.3mf` lies next to this script, the PREVIEW model uses it as the project.
here=$(dirname "$0"); rec="$here/record"
outdir=""; settings=""; filament=""; slice=""; last=""; prev=""
for a in "$@"; do
  case "$prev" in
    --outputdir) outdir="$a";;
    --load-settings) settings="$a";;
    --load-filaments) filament="$a";;
  esac
  [ "$a" = "--slice" ] && slice=1
  prev="$a"; last="$a"
done
n=1; [ -n "$slice" ] && n=2
if [ -d "$rec" ]; then
  printf '%s\n' "$@" > "$rec/pass$n.argv"
  pwd > "$rec/pass$n.cwd"
  printf '%s' "$APPIMAGE_EXTRACT_AND_RUN" > "$rec/pass$n.env"
  ls -1p "$outdir" | LC_ALL=C sort > "$rec/pass$n.ls"
fi
has() { grep -qw "$1" "$2"; }

if [ -z "$slice" ]; then
  if [ -d "$rec" ]; then cp "$outdir/machine.json" "$outdir/process.json" "$outdir/filament.json" "$rec/"; fi
  cp "$last" "$outdir/mode"
  if has FAIL "$last"; then echo "bad model" >&2; exit 3; fi
  if has SIGNAL "$last"; then kill -KILL $$; fi
  if has SILENT "$last"; then exit 1; fi
  if has STDOUTONLY "$last"; then echo "only on stdout"; exit 2; fi
  if has ERRORSTRING "$last"; then
    echo '{"error_string":"The part is outside the plate","warnings":[]}' > "$outdir/result.json"
    echo "noise" >&2; exit 1
  fi
  if has BADJSON "$last"; then echo 'not json' > "$outdir/result.json"; echo "boom" >&2; exit 1; fi
  if has EMPTYERROR "$last"; then
    echo '{"error_string":""}' > "$outdir/result.json"
    i=1; while [ $i -le 50 ]; do echo "err $i" >&2; echo "   " >&2; i=$((i+1)); done; exit 4
  fi
  if has HANG "$last"; then sleep 30 & [ -d "$rec" ] && echo $! > "$rec/sleep.pid"; wait; fi
  if has WARNFIRST "$last"; then
    echo '{"warnings":[{"text":"floating region seen in pass 1"}]}' > "$outdir/result.json"
  fi
  machine="${settings%%;*}"; process="${settings#*;}"
  first_fil="${filament%%;*}"
  if has PREVIEW "$last"; then
    cp "$here/preview-project.3mf" "$outdir/project.3mf"
  else
    { cat "$last"; echo; echo "; filaments=$filament"; cat "$outdir/$machine" "$outdir/$process" "$outdir/$first_fil"; } > "$outdir/project.3mf"
  fi
  if has LONG "$last"; then
    i=1; while [ $i -le 30 ]; do echo "out $i"; echo; echo "err $i" >&2; i=$((i+1)); done
  fi
  echo "assembled"
  exit 0
fi

mode="$outdir/mode"
if has FAILSLICE "$mode"; then echo "slicing went wrong" >&2; exit 5; fi
if has NOGCODE "$mode"; then echo "nothing to do"; exit 0; fi
if has STABILITY "$mode"; then
  echo '{"error_string":"","warnings":[{"text":"Some objects are floating"}]}' > "$outdir/result.json"
fi
if has CANTILEVER "$mode"; then
  echo '{"warnings":[{"text":"Long CANTILEVER detected"},{"text":"Plate is crowded"},{"other":1},{"text":"Floating regions"}]}' > "$outdir/result.json"
fi
if has WARN "$mode"; then
  echo '{"error_string":"ignored on success","warnings":[{"text":"Plate is crowded"},{"text":7},{"text":"Seam is visible"}]}' > "$outdir/result.json"
fi
if has PREVIEW "$mode"; then
  printf '; HEADER_BLOCK_START\n; HEADER_BLOCK_END\nG28\n' > "$outdir/plate_1.gcode"
else
  { echo "; fake orca gcode"; cat "$outdir/project.3mf"; } > "$outdir/plate_1.gcode"
fi
echo "sliced"
exit 0
