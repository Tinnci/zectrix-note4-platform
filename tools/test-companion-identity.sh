#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

flags=(-Wall -Wextra -Werror -pedantic)
if [ "${NOTE4_COMPANION_SANITIZE:-0}" = 1 ]; then
  flags+=(-g "-fsanitize=address,undefined" -fno-omit-frame-pointer)
fi

"${CXX:-c++}" -std=c++17 "${flags[@]}" \
  -I"$repo_root/components/note4_companion/include" \
  "$repo_root/components/note4_companion/note4_companion_identity.cc" \
  "$repo_root/tools/companion_identity_test.cc" \
  -o "$tmp_dir/companion_identity_test"

"$tmp_dir/companion_identity_test"
echo "PASS: companion identity record codec tests."
