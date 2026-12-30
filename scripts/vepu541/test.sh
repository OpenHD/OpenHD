#!/bin/sh
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -f "$work/test"; rmdir "$work"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -O2 test.c -o "$work/test"
"$work/test"
