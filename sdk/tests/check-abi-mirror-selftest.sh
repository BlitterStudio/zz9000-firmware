#!/bin/sh
# Self-test for scripts/check-abi-mirror.sh: a clean mirror passes, a planted
# opcode, flag, or other wire value mismatch exits 1, and a missing header
# exits 2. Uses tiny fixture headers so it needs neither repo checked out.
#
# Usage: check-abi-mirror-selftest.sh [path/to/check-abi-mirror.sh]
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
CHECK=${1:-"$HERE/../scripts/check-abi-mirror.sh"}
if [ ! -r "$CHECK" ]; then
  echo "selftest: cannot find checker at $CHECK" >&2
  exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

cat > "$WORK/abi.h" <<'EOF'
enum ZZ9KService {
  ZZ9K_SERVICE_CORE = 0x0000,
  ZZ9K_SERVICE_IMAGE = 0x0400,
  ZZ9K_SERVICE_VENDOR = 0x8000
};
enum ZZ9KOpcode {
  ZZ9K_OP_NOP = ZZ9K_SERVICE_CORE + 0x00,
  ZZ9K_OP_PING = ZZ9K_SERVICE_CORE + 0x02,
  ZZ9K_OP_DECODE_JPEG = ZZ9K_SERVICE_IMAGE + 0x01
};
enum ZZ9KServiceFlags {
  ZZ9K_SERVICE_FLAG_FIRMWARE = 1U << 0,
  ZZ9K_SERVICE_FLAG_IMAGE_JPEG = 1U << 16,
  ZZ9K_SERVICE_FLAG_IMAGE_PNG = 1U << 17
};
enum ZZ9KCapability {
  ZZ9K_CAP_MAILBOX = 1U << 0,
  ZZ9K_CAP_DOORBELL = 1U << 12,
  ZZ9K_CAP_GFX_OPS = 1U << 17
};
EOF

# Clean firmware mirror (all common names match). Firmware implements only a
# subset of the SDK flags (no IMAGE_PNG) and caps (no GFX_OPS) — subset is
# allowed, not a drift.
cat > "$WORK/fw_ok.h" <<'EOF'
#define SDK_SERVICE_CORE   0x0000U
#define SDK_SERVICE_IMAGE  0x0400U
#define SDK_OP_NOP         0x0000U
#define SDK_OP_PING        0x0002U
#define SDK_OP_DECODE_JPEG 0x0401U
#define SDK_SERVICE_FLAG_FIRMWARE   (1U << 0)
#define SDK_SERVICE_FLAG_IMAGE_JPEG (1U << 16)
#define SDK_CAP_MAILBOX  (1U << 0)
#define SDK_CAP_DOORBELL (1U << 12)
EOF

# Drifted firmware mirror (DECODE_JPEG opcode wrong; flags all match).
cat > "$WORK/fw_drift.h" <<'EOF'
#define SDK_SERVICE_CORE   0x0000U
#define SDK_SERVICE_IMAGE  0x0400U
#define SDK_OP_NOP         0x0000U
#define SDK_OP_PING        0x0002U
#define SDK_OP_DECODE_JPEG 0x0499U
#define SDK_SERVICE_FLAG_FIRMWARE   (1U << 0)
#define SDK_SERVICE_FLAG_IMAGE_JPEG (1U << 16)
EOF

# Flag-drifted firmware mirror (ops match; IMAGE_JPEG flag at wrong bit).
cat > "$WORK/fw_flagdrift.h" <<'EOF'
#define SDK_SERVICE_CORE   0x0000U
#define SDK_SERVICE_IMAGE  0x0400U
#define SDK_OP_NOP         0x0000U
#define SDK_OP_PING        0x0002U
#define SDK_OP_DECODE_JPEG 0x0401U
#define SDK_SERVICE_FLAG_FIRMWARE   (1U << 0)
#define SDK_SERVICE_FLAG_IMAGE_JPEG (1U << 18)
EOF

# Cap-drifted firmware mirror (ops + flags match; DOORBELL cap at wrong bit).
cat > "$WORK/fw_capdrift.h" <<'EOF'
#define SDK_SERVICE_CORE   0x0000U
#define SDK_SERVICE_IMAGE  0x0400U
#define SDK_OP_NOP         0x0000U
#define SDK_OP_PING        0x0002U
#define SDK_OP_DECODE_JPEG 0x0401U
#define SDK_SERVICE_FLAG_FIRMWARE   (1U << 0)
#define SDK_SERVICE_FLAG_IMAGE_JPEG (1U << 16)
#define SDK_CAP_MAILBOX  (1U << 0)
#define SDK_CAP_DOORBELL (1U << 13)
EOF

fail=0

# Case 1: clean mirror -> exit 0.
if sh "$CHECK" "$WORK/abi.h" "$WORK/fw_ok.h" >"$WORK/out1" 2>&1; then
  echo "selftest: case 1 (clean) PASS"
else
  echo "selftest: case 1 (clean) FAIL — expected exit 0, got $?"; cat "$WORK/out1"; fail=1
fi

# Case 2: planted drift -> exit 1 and the mismatch is reported.
if sh "$CHECK" "$WORK/abi.h" "$WORK/fw_drift.h" >"$WORK/out2" 2>&1; then
  echo "selftest: case 2 (drift) FAIL — expected non-zero exit, got 0"; cat "$WORK/out2"; fail=1
else
  rc=$?
  if [ "$rc" -eq 1 ] && grep -q "MISMATCH  op DECODE_JPEG" "$WORK/out2"; then
    echo "selftest: case 2 (drift) PASS"
  else
    echo "selftest: case 2 (drift) FAIL — exit $rc, expected 1 + DECODE_JPEG mismatch"; cat "$WORK/out2"; fail=1
  fi
fi

# Case 3: missing header -> exit 2.
if sh "$CHECK" "$WORK/abi.h" "$WORK/does-not-exist.h" >"$WORK/out3" 2>&1; then
  echo "selftest: case 3 (missing) FAIL — expected exit 2, got 0"; fail=1
else
  rc=$?
  if [ "$rc" -eq 2 ]; then
    echo "selftest: case 3 (missing) PASS"
  else
    echo "selftest: case 3 (missing) FAIL — exit $rc, expected 2"; cat "$WORK/out3"; fail=1
  fi
fi

# Case 4: planted service-flag drift -> exit 1 and the flag mismatch is reported.
if sh "$CHECK" "$WORK/abi.h" "$WORK/fw_flagdrift.h" >"$WORK/out4" 2>&1; then
  echo "selftest: case 4 (flag drift) FAIL — expected non-zero exit, got 0"; cat "$WORK/out4"; fail=1
else
  rc=$?
  if [ "$rc" -eq 1 ] && grep -q "MISMATCH  flag IMAGE_JPEG" "$WORK/out4"; then
    echo "selftest: case 4 (flag drift) PASS"
  else
    echo "selftest: case 4 (flag drift) FAIL — exit $rc, expected 1 + IMAGE_JPEG flag mismatch"; cat "$WORK/out4"; fail=1
  fi
fi

# Case 5: planted capability-bit drift -> exit 1 and the cap mismatch is reported.
if sh "$CHECK" "$WORK/abi.h" "$WORK/fw_capdrift.h" >"$WORK/out5" 2>&1; then
  echo "selftest: case 5 (cap drift) FAIL — expected non-zero exit, got 0"; cat "$WORK/out5"; fail=1
else
  rc=$?
  if [ "$rc" -eq 1 ] && grep -q "MISMATCH  cap DOORBELL" "$WORK/out5"; then
    echo "selftest: case 5 (cap drift) PASS"
  else
    echo "selftest: case 5 (cap drift) FAIL — exit $rc, expected 1 + DOORBELL cap mismatch"; cat "$WORK/out5"; fail=1
  fi
fi

# Each copy differs from the clean subpicture mirror by one value.
cat > "$WORK/subpicture_abi.h" <<'EOF'
#define ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE 17U
enum {
  ZZ9K_MEDIA_SUBPICTURE_CMD_CONFIG = 1U,
  ZZ9K_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES = 1024,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 = 1U << 9,
  ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP = 1U << 18
};
#define ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES 0xFFFFFFFFFFFFFFFFULL
EOF
cat > "$WORK/subpicture_ok.h" <<'EOF'
#define SDK_VIDEO_OPCODE_COUNT_SUBPICTURE 17U
#define SDK_MEDIA_SUBPICTURE_CMD_CONFIG 1U
#define SDK_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES 1024U
#define SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 (1U << 9)
#define SDK_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP (1U << 18)
#define SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES 0xffffffffffffffffULL
EOF
if sh "$CHECK" "$WORK/subpicture_abi.h" "$WORK/subpicture_ok.h" >"$WORK/subpicture_out" 2>&1; then
  echo "selftest: subpicture clean mirror PASS"
else
  echo "selftest: subpicture clean mirror FAIL (exit $?)"; cat "$WORK/subpicture_out"; fail=1
fi

while IFS='|' read -r name value; do
  awk -v name="SDK_$name" -v value="$value" \
    '$2 == name { $0 = "#define " name " " value } { print }' \
    "$WORK/subpicture_ok.h" >"$WORK/subpicture_drift.h"
  rc=0
  sh "$CHECK" "$WORK/subpicture_abi.h" "$WORK/subpicture_drift.h" >"$WORK/subpicture_out" 2>&1 || rc=$?
  if [ "$rc" -eq 1 ] && grep -q "MISMATCH.*SDK_$name=" "$WORK/subpicture_out"; then
    echo "selftest: $name drift PASS"
  else
    echo "selftest: $name drift FAIL (exit $rc, expected 1 and a mismatch)"; cat "$WORK/subpicture_out"; fail=1
  fi
done <<'EOF'
VIDEO_OPCODE_COUNT_SUBPICTURE|16U
MEDIA_SUBPICTURE_CMD_CONFIG|2U
MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES|1025U
MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8|(1U << 10)
MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP|(1U << 19)
MEDIA_SUBPICTURE_PTS_ALL_ONES|0xfffffffffffffffeULL
EOF

if [ "$fail" -eq 0 ]; then
  echo "check-abi-mirror-selftest: passed"
else
  echo "check-abi-mirror-selftest: FAILED"
fi
exit "$fail"
