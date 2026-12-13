#!/usr/bin/env bash
set -euo pipefail
root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
test_binary=$(mktemp)
trap 'rm -f "$test_binary"' EXIT
flags=(-Wall -Wextra -Werror -pedantic)
if [ "${NOTE4_COMPANION_SANITIZE:-0}" = 1 ]; then
  flags+=(-g "-fsanitize=address,undefined" -fno-omit-frame-pointer)
fi
"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$root_dir/components/note4_companion/include" \
  "$root_dir/components/note4_companion/note4_companion_protocol.cc" \
  "$root_dir/tools/hub_auth_test.cc" -o "$test_binary"
"$test_binary"
echo 'PASS: N4-HAB v1 hub auth and beacon tests.'
