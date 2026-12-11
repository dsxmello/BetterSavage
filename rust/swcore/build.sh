#!/bin/sh
# Builds rust/swcore and writes libswcore.a beside this script: the crate's object alone, without the compiler-rt
# copy rustc bundles (its members refer to glibc-only symbols the PS4 link doesn't have). Then checks the object
# refers to nothing but the C library calls below and runtime/swcore_sys.c's. (Makefile RUST=1, ps4/build.sh SW_RUST=1)
set -e
cd "$(dirname "$0")"
cargo build --release --quiet
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
(cd "$t" && ar x "$OLDPWD/target/release/libswcore.a")
o=$(ls "$t"/swcore-*.o)
rm -f libswcore.a
ar rcs libswcore.a "$o"
bad=$(nm -u "$o" | awk '{print $2}' | grep -v -x -E 'swsys_[a-z_]+|malloc|calloc|realloc|free|abort|memcpy|memmove|memset|memcmp|bcmp|strlen|_Unwind_Resume' || true)
if [ -n "$bad" ]; then
    echo "swcore: unexpected undefined symbols: $bad" >&2
    exit 1
fi
