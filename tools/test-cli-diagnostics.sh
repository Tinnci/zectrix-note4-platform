#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

flags=(-Wall -Wextra -Werror -pthread)
if [ "${NOTE4_CLI_SANITIZE:-0}" = 1 ]; then
  flags+=(-g "-fsanitize=address,undefined" -fno-omit-frame-pointer)
fi

"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$repo_root/components/note4_board/include" \
  -I"$repo_root/components/note4_time/include" \
  -I"$repo_root/components/note4_log/include" \
  -I"$repo_root/components/note4_cli/include" \
  -I"$repo_root/components/note4_system/include" \
  -I"$repo_root/components/note4_display/include" \
  -I"$repo_root/components/note4_epd/include" \
  -I"$repo_root/components/note4_epd/private_include" \
  "$repo_root/components/note4_display/note4_display_model.cc" \
  "$repo_root/components/note4_display/note4_display_physics.cc" \
  "$repo_root/components/note4_epd/note4_epd_calibration.cc" \
  "$repo_root/components/note4_cli/note4_cli_core.cc" \
  "$repo_root/components/note4_cli/note4_cli_session.cc" \
  "$repo_root/components/note4_cli/note4_cli_control.cc" \
  "$repo_root/components/note4_time/note4_time_sync.cc" \
  "$repo_root/components/note4_cli/note4_cli_diagnostics.cc" \
  "$repo_root/components/note4_log/note4_log.cc" \
  "$repo_root/components/note4_cli/note4_cli_log.cc" \
  "$repo_root/tools/cli_diagnostics_test.cc" \
  -o "$tmp_dir/cli_diagnostics_test"

"$tmp_dir/cli_diagnostics_test"
uv run --no-project "$repo_root/tools/display_telemetry_test.py"

"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$repo_root/components/note4_log/include" \
  -I"$repo_root/tools/host_include" \
  -I"$repo_root/components/note4_log/include" \
  -I"$repo_root/components/note4_cli/include" \
  "$repo_root/components/note4_log/note4_log.cc" \
  "$repo_root/components/note4_cli/note4_cli_log.cc" \
  "$repo_root/components/note4_log/note4_log_esp.cc" \
  "$repo_root/components/note4_cli/note4_cli_log_esp.cc" \
  "$repo_root/tools/cli_log_esp_test.cc" \
  -o "$tmp_dir/cli_log_esp_test"

"$tmp_dir/cli_log_esp_test"

"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$repo_root/components/note4_log/include" \
  -I"$repo_root/components/note4_cli/include" \
  -I"$repo_root/tools/cli_usb_host_include" \
  -I"$repo_root/tools/epd_host_include" \
  "$repo_root/components/note4_cli/note4_cli_core.cc" \
  "$repo_root/components/note4_cli/note4_cli_session.cc" \
  "$repo_root/components/note4_cli/note4_cli_usb.cc" \
  "$repo_root/tools/cli_usb_test.cc" \
  -o "$tmp_dir/cli_usb_test"

"$tmp_dir/cli_usb_test"
echo 'PASS: CLI diagnostics, owner dispatch, cancellation, log and USB task lifecycle tests.'
