#!/bin/sh
# Builds and runs the unit tests on this machine: they need only a C++11
# compiler, not the Haiku kits. CXX picks the compiler (default c++).
set -e
cd "$(dirname "$0")"
OUT=${TMPDIR:-/tmp}/rsoundeditor-tests.$$
trap 'rm -f "$OUT"' EXIT
${CXX:-c++} -std=c++11 -O1 -g -Wall -Wextra -Wno-multichar \
	-fsanitize=address,undefined -o "$OUT" silence_test.cpp
"$OUT"
