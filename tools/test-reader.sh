#!/usr/bin/env bash
set -euo pipefail
root_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work_dir="$(mktemp -d)"
trap 'rm -rf "$work_dir"' EXIT
reader_dir="$root_dir/components/note4_reader"
flags=(-Wall -Wextra -Werror)
if [ "${NOTE4_READER_SANITIZE:-0}" = 1 ]; then
    flags+=(-g "-fsanitize=address,undefined" -fno-omit-frame-pointer)
fi
"${CC:-cc}" -std=c99 "${flags[@]}" -I"$reader_dir/third_party/miniz" \
    -c "$reader_dir/third_party/miniz/miniz_tinfl.c" -o "$work_dir/inflate.o"
"${CC:-cc}" -DNOTE4_READER_FONT_PATH="\"$reader_dir/font/reader_font.bin\"" \
    -c "$reader_dir/note4_reader_font_data.S" -o "$work_dir/font.o"
common=(
    -I"$reader_dir/include" -I"$reader_dir/private" -I"$reader_dir/third_party/miniz"
    -I"$root_dir/components/note4_app/include" -I"$root_dir/components/note4_text/include"
    -I"$root_dir/components/note4_log/include" \
    -I"$root_dir/tools/host_include"
    -I"$root_dir/components/note4_storage/include"
    "$reader_dir/note4_reader.cc" "$reader_dir/note4_reader_zip.cc"
    "$reader_dir/note4_reader_text.cc" "$reader_dir/note4_reader_font.cc"
    "$reader_dir/note4_font_pack.cc"
    "$reader_dir/note4_reader_bookmarks.cc"
    "$reader_dir/note4_reader_platform.cc"
    "$root_dir/components/note4_app/note4_scene_manager.cc"
    "$root_dir/components/note4_app/note4_reader_controller.cc"
    "$root_dir/components/note4_storage/note4_book_storage.cc"
    "$root_dir/tools/reader_test.cc" "$root_dir/tools/reader_platform_test.cc"
    "$work_dir/inflate.o" "$work_dir/font.o"
)
fixture_base="$work_dir/fixtures"
uv run --no-project "$root_dir/tools/generate-reader-fixtures.py" "$fixture_base"
for connectivity in 1 0; do
    # Each mode mutates its library; reuse generation, not mutable fixture state.
    fixture_dir="$work_dir/fixtures-$connectivity"
    cp -R "$fixture_base" "$fixture_dir"
    optional=()
    if [ "$connectivity" = 1 ]; then
        optional+=(-I"$root_dir/components/note4_time/include" -I"$root_dir/components/note4_connectivity/include"
            -I"$root_dir/components/note4_companion/include"
            "$root_dir/components/note4_companion/note4_sync_engine.cc"
            "$root_dir/components/note4_companion/note4_companion_protocol.cc")
    fi
    "${CXX:-c++}" -std=c++17 "${flags[@]}" -DCONFIG_NOTE4_ENABLE_CONNECTIVITY="$connectivity" \
        "${common[@]}" "${optional[@]}" -o "$work_dir/reader_test"
    "$work_dir/reader_test" "$fixture_dir"
    printf 'PASS: reader and bookmarks connectivity=%s.\n' "$connectivity"
done
