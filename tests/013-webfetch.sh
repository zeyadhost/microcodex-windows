#!/bin/sh

fixture_ext=
if [ "${OS:-}" = "Windows_NT" ] || [ -f "$ROOT_DIR/build/microcodex.exe" ]; then
    fixture_ext=.exe
fi
(cd "$ROOT_DIR" && make "build/webfetch-fixture$fixture_ext") >/dev/null || exit 1

expect_process "T6.1: web_fetch extraction preserves content structure and removes boilerplate" 0 \
    "$ROOT_DIR/build/webfetch-fixture$fixture_ext" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
