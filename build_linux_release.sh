#!/bin/sh

# Builds release-linux-<arch>.zip, containing all of the executables in this
# project. The executables are statically linked, so they don't depend on the
# libraries (or the versions of them) installed on the machine they run on.
#
# This requires git, CMake, make, a C++23 compiler, and the static versions of
# the C, C++, and zlib libraries. On Debian and Ubuntu, this is sufficient:
#   apt-get install git cmake make g++ zlib1g-dev
#
# phosg is downloaded and built automatically, and nothing is installed outside
# of this directory. To use an existing phosg source directory instead, set
# PHOSG_DIR.

set -e

if [ -n "$PHOSG_DIR" ]; then
  PHOSG_DIR="$(cd "$PHOSG_DIR" && pwd)"
fi

cd "$(dirname "$0")"

ROOT_DIR="$(pwd)"
WORK_DIR="$ROOT_DIR/build-linux-release"
RELEASE_NAME="release-linux-$(uname -m)"
JOBS="${JOBS:-$(nproc)}"

rm -rf "$WORK_DIR" "$RELEASE_NAME" "$RELEASE_NAME.zip"
mkdir "$WORK_DIR"

if [ -z "$PHOSG_DIR" ]; then
  PHOSG_DIR="$WORK_DIR/phosg"
  git clone --depth 1 https://github.com/fuzziqersoftware/phosg.git "$PHOSG_DIR"
fi

cmake -S "$PHOSG_DIR" -B "$WORK_DIR/phosg-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$WORK_DIR/prefix"
cmake --build "$WORK_DIR/phosg-build" --parallel "$JOBS" --target install

# SDL is disabled because it loads the system's audio libraries at runtime,
# which doesn't work in a static executable. smssynth and modsynth can still
# generate WAV files without it.
cmake -S . -B "$WORK_DIR/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$WORK_DIR/prefix" \
    -DCMAKE_INSTALL_PREFIX="$WORK_DIR/prefix" \
    -DCMAKE_EXE_LINKER_FLAGS="-static -s" \
    -DDISABLE_SDL=1
# The linker warns about getpwuid_r here; this is harmless because it's only used
# by a phosg function that nothing in this project calls.
cmake --build "$WORK_DIR/build" --parallel "$JOBS"

(cd "$WORK_DIR/build" && ctest --output-on-failure)

mkdir "$RELEASE_NAME"
for FILE in "$WORK_DIR"/build/*; do
  if [ -f "$FILE" ] && [ -x "$FILE" ]; then
    case "$(basename "$FILE")" in
      expr_test|m68ktest|test_trap_info) ;;
      *) cp "$FILE" "$RELEASE_NAME/" ;;
    esac
  fi
done
cp README.md s-resource_dasm.png LICENSE "$RELEASE_NAME/"

# CMake can write zip files by itself, so there's no need to depend on zip
cmake -E tar cf "$RELEASE_NAME.zip" --format=zip "$RELEASE_NAME"

echo "Created $RELEASE_NAME.zip"
