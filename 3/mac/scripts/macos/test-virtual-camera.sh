#!/bin/bash
# Requires an activated development camera extension and a signed normal build.
set -euo pipefail
vtrpon_script_dir="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
vtrpon_source_dir="$(CDPATH= cd -- "$vtrpon_script_dir/../.." && pwd)"
source "$vtrpon_script_dir/activate.sh"
vtrpon_build_dir="${VTRPON_MAC_BUILD_DIR:-$vtrpon_source_dir/build/macos-debug}"
vtrpon_check_dir="$vtrpon_source_dir/build/mac-virtual-camera-check"
vtrpon_identity="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["identity"])' "$vtrpon_source_dir/build/macos-camera-extension/signing.json")"
cmake -S "$vtrpon_source_dir" -B "$vtrpon_build_dir" -DVTRPON_MAC_CAMERA_TEST=ON
vtrpon_target="mac-virtual-camera-test"
vtrpon_case="1080p"
if [[ "${1:-}" == "--4k" ]]; then vtrpon_case="4k"; fi
if [[ "${1:-}" == "--retry" ]]; then
  vtrpon_target="mac-virtual-camera-retry-test"
  vtrpon_case="retry"
fi
cmake --build "$vtrpon_build_dir" --target "$vtrpon_target" --parallel "$CMAKE_BUILD_PARALLEL_LEVEL"
python3 "$vtrpon_script_dir/build-camera-probe.py" --ad-hoc --build-dir "$vtrpon_check_dir/capture"
vtrpon_receiver="$vtrpon_check_dir/capture/VTR-PON Camera Capture.app/Contents/MacOS/CameraCapture"
vtrpon_evidence="$vtrpon_check_dir/$vtrpon_case-acceptance"
# Keep the fault-injecting helper separate from both the signed app and the normal test.
if [[ "$vtrpon_case" == "retry" ]]; then vtrpon_check_dir="$vtrpon_check_dir/retry"; fi
mkdir -p "$vtrpon_check_dir/bin" "$vtrpon_check_dir/Helpers"
vtrpon_sender="$vtrpon_check_dir/Helpers/vtr-pon-camera-output.app"
cp "$vtrpon_build_dir/$vtrpon_target" "$vtrpon_check_dir/bin/"
ditto "$vtrpon_build_dir/vtr-pon.app/Contents/Helpers/vtr-pon-camera-output.app" "$vtrpon_sender"
if [[ "$vtrpon_case" == "retry" ]]; then
  cp "$vtrpon_build_dir/mac-virtual-camera-fault-sender" "$vtrpon_sender/Contents/MacOS/vtr-pon-camera-output"
  codesign --force --sign "$vtrpon_identity" --options runtime --timestamp=none "$vtrpon_sender"
  set -- "$vtrpon_build_dir"
fi
codesign --force --sign "$vtrpon_identity" --options 0 --timestamp=none "$vtrpon_check_dir/bin/$vtrpon_target"
exec "$vtrpon_check_dir/bin/$vtrpon_target" "$vtrpon_receiver" "$vtrpon_evidence" "$@"
