#!/usr/bin/env bash
set -euo pipefail
root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
test_binary=$(mktemp)
trap 'rm -f "$test_binary"' EXIT
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -pedantic \
  -I"$root_dir/components/note4_log/include" \
  -I"$root_dir/tools/host_include" \
  -I"$root_dir/components/note4_connectivity/include" \
  -I"$root_dir/components/note4_power/include" \
  -I"$root_dir/components/note4_storage/include" \
  "$root_dir/components/note4_connectivity/note4_sntp_sync.cc" \
  "$root_dir/tools/sntp_recovery_test.cc" -o "$test_binary"
"$test_binary"
echo 'PASS: SNTP recovery policy tests.'
