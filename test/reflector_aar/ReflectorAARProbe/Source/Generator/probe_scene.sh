#!/bin/sh
#
# probe_scene.sh -- ReflectorAARProbe's fixed scene and its host reference
# (zz/probe.mk runs it; run from the repository root):
#
#   zz/tools/probe_scene.sh <out-dir>
#
# 1. host_wire loads the scene as Reflector loads it, prepares it and
#    writes the RZZT stream the card is given (the frame and the scene's
#    blob), rendering it twice on the way (the wire's round trip).
# 2. rzzhost replays that stream with the card kernel's own code (reader,
#    frame set-up, one row a step) and saves its picture: the reference.
#    It must equal host_wire's own render.
# 3. probegen turns both into probescene.c (the probe's data) and the
#    reference PPM, and checks the probe's toning against Reflector's.
#
# Out: <out>/Showcase.rzzt, Showcase.rzzp (RGBE), Showcase.ppm,
#      probescene.c, Digests.txt. Change the scene here (no pictures on
#      its surfaces: the probe sends the blob alone).

set -e

OUT=${1:?usage: zz/tools/probe_scene.sh <out-dir>}
SCENE=examples/Showcase.rsd
SIZE=640x512
QUALITY=good
NAME=Showcase
DESC="Showcase.rsd, 640 x 512, quality Good"
H=build/zz/host

rm -rf "$OUT/tmp"
mkdir -p "$OUT/tmp"
"$H/host_wire" $SIZE $QUALITY -rzzt "$OUT/tmp" $SCENE > "$OUT/tmp/host_wire.txt" || {
    cat "$OUT/tmp/host_wire.txt"; exit 1; }
grep -q ' 0 pictures' "$OUT/tmp/host_wire.txt" || {
    echo "probe_scene: $SCENE has pictures on its surfaces: the probe cannot send them"; exit 1; }
cp "$OUT/tmp/wire1.rzzt" "$OUT/$NAME.rzzt"
RZZHOST_SAVE="$OUT/$NAME.rzzp" "$H/rzzhost" "$OUT/$NAME.rzzt" "$OUT/tmp/wire1.rzzp" > "$OUT/tmp/rzzhost.txt" || {
    cat "$OUT/tmp/rzzhost.txt"; echo "probe_scene: rzzhost's replay differs from host_wire's render"; exit 1; }
rays=`sed -n 's/.*, \([0-9]*\) rays, sum .*/\1/p' "$OUT/tmp/rzzhost.txt"`
sum=`sed -n 's/.*, sum 0x\([0-9a-f]*\)$/\1/p' "$OUT/tmp/rzzhost.txt"`
test -n "$rays" && test -n "$sum" || { cat "$OUT/tmp/rzzhost.txt"; exit 1; }
"$H/probegen" "$OUT/$NAME.rzzt" "$OUT/$NAME.rzzp" "$rays" $NAME "$DESC" "$OUT" > "$OUT/tmp/probegen.txt" || {
    cat "$OUT/tmp/probegen.txt"; exit 1; }
grep -q "^rgbe-sum 0x$sum\$" "$OUT/tmp/probegen.txt" || {
    echo "probe_scene: probegen's sum is not rzzhost's ($sum)"; cat "$OUT/tmp/probegen.txt"; exit 1; }
ppmsum=`sed -n 's/^ppm-sum 0x\([0-9a-f]*\)$/\1/p' "$OUT/tmp/probegen.txt"`
core=`sed -n 's/.*core 0x\([0-9a-f]*\)$/\1/p' "$OUT/tmp/probegen.txt"`

{
    echo "ReflectorAARProbe's fixed scene and its host reference"
    echo
    echo "scene      $DESC (no pictures on surfaces)"
    echo "core id    0x$core (the reflectorzz.library build it belongs to)"
    echo "rays       $rays"
    echo "RGBE sum   0x$sum   (FNV-1a over the picture's RGBE bytes: the probe's \"sum\")"
    echo "PPM sum    0x$ppmsum   (FNV-1a over the PPM's pixel bytes, after its header)"
    echo
    echo "SHA-256"
    (cd "$OUT" && shasum -a 256 $NAME.ppm $NAME.rzzp $NAME.rzzt)
} > "$OUT/Digests.txt"
rm -rf "$OUT/tmp"
echo "probe scene: $DESC, $rays rays, sum 0x$sum, core 0x$core"
