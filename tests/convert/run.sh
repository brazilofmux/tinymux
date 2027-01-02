#!/bin/sh
# Build the Omega converter in a temporary directory, and run its tests.
#
# It needs flex and bison 3, which nothing else here needs: without them this
# is skipped.  Where the compiler can, it is built with AddressSanitizer, and
# a report from it is a failure, too.

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)

# macOS has an old bison; the one from Homebrew is not in PATH.
for d in /opt/homebrew/opt/bison/bin /usr/local/opt/bison/bin; do
    [ -x "$d/bison" ] && PATH=$d:$PATH
done
export PATH

if ! command -v flex >/dev/null 2>&1; then
    echo "SKIP: test-convert needs flex"
    exit 0
fi
case $(bison --version 2>/dev/null | sed -n '1s/.* //p') in
    [3-9].*) ;;
    *)  echo "SKIP: test-convert needs bison 3"; exit 0 ;;
esac

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/convert" && ( cd "$root/mux/convert" \
    && cp -R *.cpp *.h *.ll *.ypp *.in configure testcases "$tmp/convert" ) || exit 1
cd "$tmp/convert" || exit 1
rm -f lex.*.cpp *.tab.cpp *.tab.hpp

./configure >"$tmp/log" 2>&1 || { cat "$tmp/log"; echo "FAIL: configure"; exit 1; }
cxx=$(sed -n 's/^CXX = //p' Makefile)
san=
echo 'int main() { return 0; }' >"$tmp/t.cpp"
if $cxx -fsanitize=address -o "$tmp/t" "$tmp/t.cpp" >/dev/null 2>&1 && "$tmp/t"; then
    san=" -fsanitize=address -fno-omit-frame-pointer"
fi
make -j4 CXX="$cxx$san" >"$tmp/log" 2>&1 \
    || { tail -30 "$tmp/log"; echo "FAIL: omega does not build"; exit 1; }

# See testcases/run-asan.sh for the last two.
ASAN_OPTIONS=log_path=$tmp/asan:detect_leaks=0:detect_container_overflow=0
export ASAN_OPTIONS
sh testcases/run.sh
rc=$?
for f in "$tmp"/asan.*; do
    [ -f "$f" ] || continue
    rc=1
    echo "FAIL: AddressSanitizer"
    sed -n 1,20p "$f"
done
exit $rc
