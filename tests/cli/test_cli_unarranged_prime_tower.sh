#!/usr/bin/env bash
# A two-filament plate sliced as loaded (--arrange 0) gets its prime tower moved onto the bed, the way the
# GUI moves a tower that does not fit where it was placed, instead of failing validation with "Prime tower
# is partially outside the printable area" (-64). Models read without plates were assigned to no plate,
# so the tower estimate saw empty plates and kept the default position, y = 220, off a 180 mm bed.
#
# usage: test_cli_unarranged_prime_tower.sh <orca-slicer binary> <python3> <resources/profiles/BBL>
set -u

BIN="${1:-}"
PY="${2:-python3}"
PROFILES="${3:-}"
# 77 is the test's SKIP_RETURN_CODE.
[ -x "$BIN" ] || { echo "SKIP: orca-slicer binary not found: $BIN"; exit 77; }
[ -d "$PROFILES" ] || { echo "FAIL: profiles directory not found: $PROFILES"; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/orca-cli-unarranged-prime-tower.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

fail() { echo "FAIL: $*"; exit 1; }

# box <file> <x0> <y0> <x> <y> <z>: an ASCII STL box with its min corner at x0, y0, so the test needs no fixture.
box() {
    "$PY" - "$@" <<'EOF'
import sys

out = sys.argv[1]
x0, y0, sx, sy, sz = (float(a) for a in sys.argv[2:7])
v = [(x0 + x, y0 + y, z) for z in (0, sz) for y in (0, sy) for x in (0, sx)]
with open(out, "w") as f:
    f.write("solid box\n")
    for a, b, c, d in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
        for tri in ((v[a], v[b], v[c]), (v[a], v[c], v[d])):
            f.write("facet normal 0 0 0\nouter loop\n")
            for p in tri:
                f.write("vertex %g %g %g\n" % p)
            f.write("endloop\nendfacet\n")
    f.write("endsolid box\n")
EOF
}

# Two cubes in the front half of the A1 mini's 180 x 180 mm bed, where --arrange 0 keeps them.
box "$WORK/left.stl" 40 40 20 20 10
box "$WORK/right.stl" 100 40 20 20 10

OUT="$WORK/out"
mkdir -p "$OUT"
FILAMENT="$PROFILES/filament/Bambu PLA Basic @BBL A1M.json"
timeout 300 "$BIN" --datadir "$OUT/datadir" \
    --load-settings "$PROFILES/machine/Bambu Lab A1 mini 0.4 nozzle.json;$PROFILES/process/0.20mm Standard @BBL A1M.json" \
    --load-filaments "$FILAMENT;$FILAMENT" --load-filament-ids 1,2 \
    --arrange 0 --slice 0 --outputdir "$OUT" "$WORK/left.stl" "$WORK/right.stl" \
    > "$OUT/stdout" 2> "$OUT/stderr"
rc=$?
# The CLI's negative codes arrive in the shell as 256 + code, e.g. -64 as 192.
[ "$rc" = 0 ] || fail "expected 0, got $rc ($((rc > 127 ? rc - 256 : rc))); $(tail -n 5 "$OUT/stdout")"
[ -s "$OUT/plate_1.gcode" ] || fail "no g-code written"

# The tower is printed, and every move of it lies on the bed.
"$PY" - "$OUT/plate_1.gcode" <<'EOF' || exit 1
import re, sys

role, x, y, moves, outside = "", None, None, 0, []
for line in open(sys.argv[1], encoding="utf-8", errors="replace"):
    m = re.match(r";\s*(?:FEATURE: |TYPE:)(.*)", line)
    if m:
        role = m.group(1).strip()
        continue
    if not re.match(r"G[0-3]\b", line):
        continue
    for axis, value in re.findall(r"([XY])(-?\d+(?:\.\d*)?)", line.split(";")[0]):
        if axis == "X":
            x = float(value)
        else:
            y = float(value)
    if role == "Prime tower" and x is not None and y is not None:
        moves += 1
        if not (0. <= x <= 180. and 0. <= y <= 180.):
            outside.append((x, y))
if moves == 0:
    sys.exit("FAIL: no prime tower in the g-code")
if outside:
    sys.exit("FAIL: %d prime tower moves off the 180 mm bed, first at %s" % (len(outside), outside[0]))
EOF

echo "PASS: an unarranged plate's prime tower is moved onto the bed instead of failing validation"
