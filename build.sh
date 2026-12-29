#!/bin/bash
# Builds Caracal into build/. Run from an MSYS2 UCRT64 shell.
#
#   ./build.sh                       Release build
#   ./build.sh --debug               Debug build
#   ./build.sh [--debug] --installer also package it, into build/cpack_artifacts/
set -e
export PATH="/c/Program Files/dotnet:/ucrt64/bin:$PATH"

CONFIG=Release
INSTALLER=0
for arg in "$@"; do
  case "$arg" in
    --debug) CONFIG=Debug ;;
    --installer) INSTALLER=1 ;;
    *) echo "usage: $0 [--debug] [--installer]" >&2; exit 64 ;;
  esac
done
cd "$(dirname "$0")"

source cmake/prep/build-version.sh

echo "Caracal $BUILD_VERSION ($CONFIG) on branch $BRANCH"

mkdir -p build && cd build

# BUILD_TESTS is upstream's test suite; test.sh builds the caracal_test_*
# targets instead. .NET must be on PATH: the settings window and installer are
# WPF projects.
cmake -G Ninja \
  -DCMAKE_BUILD_TYPE="$CONFIG" \
  -DBUILD_TESTS=OFF \
  ..

ninja
echo "Built: $(pwd)/Caracal.exe ($BUILD_VERSION, $CONFIG)"

[ "$INSTALLER" = "1" ] || exit 0

# After the full build: packaging stages tools like dxgi-info.exe that the
# installer target doesn't depend on, so it fails on its own in a clean folder.
ninja installer

ARTIFACT="cpack_artifacts/Caracal-${BUILD_VERSION}-installer.exe"
if [ ! -f "$ARTIFACT" ]; then
  echo "Installer missing at build/$ARTIFACT" >&2
  exit 1
fi
if [ "$CONFIG" = "Debug" ]; then
  mv -f "$ARTIFACT" "cpack_artifacts/Caracal-${BUILD_VERSION}-debug-installer.exe"
  ARTIFACT="cpack_artifacts/Caracal-${BUILD_VERSION}-debug-installer.exe"
fi

# Each installer is about 185 MB, so keep only the newest.
find cpack_artifacts -maxdepth 1 -name 'Caracal-*-installer.exe' \
  ! -name "$(basename "$ARTIFACT")" -exec rm -f -- {} +
echo "Installer: $(pwd)/$ARTIFACT"
