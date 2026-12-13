#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work_dir=$(mktemp -d)
trap 'rm -rf "$work_dir"' EXIT

flags=(-std=c++17 -O2 -Wall -Wextra -Werror)
"${CXX:-c++}" "${flags[@]}" \
    -I"$repo_dir/tools/host_include" \
    -I"$repo_dir/components/ui/include" \
    -I"$repo_dir/components/note4_app/include" \
    -I"$repo_dir/components/note4_log/include" \
    -I"$repo_dir/components/note4_companion/include" \
    "$repo_dir/components/note4_log/note4_log.cc" \
    "$repo_dir/components/note4_app/note4_quick_inspector.cc" \
    "$repo_dir/tools/layout_test.cc" -o "$work_dir/layout_test"
"$work_dir/layout_test"
