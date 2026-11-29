#!/usr/bin/env bash
# Run from Git Bash: run_xsim.sh [s1|s2|s3|s4] [latency]
# Builds the EF scene generator from this checkout and replays ef-<scene> on
# the zz9k_rasterix wrapper in XSim.  run_scenes.sh runs the whole scene matrix.
set -euo pipefail

scene=${1:-s1}
latency=${2:-2}
case "$scene" in s1|s2|s3|s4) ;; *) echo "unknown scene: $scene" >&2; exit 2 ;; esac
command_scene=ef-$scene
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$script_dir/../.." && pwd)
out="$script_dir/out/$command_scene-latency$latency"
mkdir -p "$out"
if command -v cygpath >/dev/null 2>&1; then
  script_win=$(cygpath -aw "$script_dir")
  root_win=$(cygpath -aw "$root")
  out_win=$(cygpath -aw "$out")
else
  script_win=$script_dir
  root_win=$root
  out_win=$out
fi
export MSYS_NO_PATHCONV=1
docker run --rm --entrypoint /bin/bash -v "$root_win:/repo:ro" -v "$out_win:/out" gcc:13 -lc '
  set -euo pipefail
  src=/repo/ZZ9000_proto.sdk/ZZ9000OS/src
  gcc -std=c99 -O2 -Wall -Wextra -Werror -I$src \
      /repo/test/rix_xsim/rix_xsim_gen.c $src/rix_cmd.c $src/rix_setup.c \
      $src/rix_texture.c $src/rix_drv.c -lm -o /out/rix_xsim_gen
  /out/rix_xsim_gen /out
'
cmd.exe /c "call $script_win\\run_xsim.bat $root_win $out_win $command_scene $latency"
