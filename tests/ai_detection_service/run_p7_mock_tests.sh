#!/bin/bash
# Runs the P7 host-coverage integration tests against the offline mock printer (mock_p7.py).
# Usage: tests/ai_detection_service/run_p7_mock_tests.sh <ai_detection_service_tests binary> [catch args...]
# No real printer is contacted: the mock listens on 127.0.0.1 only.
set -u
BIN=${1:?usage: run_p7_mock_tests.sh <test-binary> [catch args...]}
shift
PORT=${P7_MOCK_PORT:-7851}
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
SRC_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
WORK=$(mktemp -d "${TMPDIR:-/tmp}/ai_p7_mock_XXXXXX")
FLAGGED="$SRC_ROOT/tests/data/ai/parity_img_32.jpg"
CLEAR="$SRC_ROOT/tests/data/ai/parity_img_00.jpg"

python3 "$SCRIPT_DIR/mock_p7.py" --port "$PORT" --workdir "$WORK" --flagged "$FLAGGED" --clear "$CLEAR" \
    >"$WORK/mock.out" 2>&1 &
MOCK_PID=$!
trap 'kill "$MOCK_PID" 2>/dev/null' EXIT

for _ in $(seq 1 50); do
    if curl -fsS "http://127.0.0.1:$PORT/ctrl/log" >/dev/null 2>&1; then
        break
    fi
    sleep 0.1
done

A3DP_AI_P7_MOCK_URL="http://127.0.0.1:$PORT" "$BIN" "$@"
rc=$?

echo "--- mock request log ---"
cat "$WORK/requests.log" 2>/dev/null
echo "--- mock workdir: $WORK ---"
exit $rc
