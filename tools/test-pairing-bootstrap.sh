#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

flags=(-Wall -Wextra -Werror -pedantic)
if [ "${NOTE4_PAIRING_SANITIZE:-0}" = 1 ]; then
  flags+=(-g "-fsanitize=address,undefined" -fno-omit-frame-pointer)
fi

"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$repo_root/components/note4_companion/include" \
  "$repo_root/components/note4_companion/note4_pairing_bootstrap.cc" \
  "$repo_root/tools/pairing_bootstrap_test.cc" \
  -o "$tmp_dir/pairing_bootstrap_test"

"$tmp_dir/pairing_bootstrap_test"
echo "PASS: pairing bootstrap state-machine tests."
