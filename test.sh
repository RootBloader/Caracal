#!/bin/bash
# Builds and runs Caracal's tests. Run ./build.sh first, from the same
# MSYS2 UCRT64 shell. build.sh doesn't build or run them.
export PATH="/c/Program Files/dotnet:/ucrt64/bin:$PATH"
cd "$(dirname "$0")"
[ -f build/build.ninja ] || { echo "Run ./build.sh first." >&2; exit 1; }

# Ninja can run CMake again, which takes the version from here.
source cmake/prep/build-version.sh || exit 1
ninja -C build caracal_tests || exit 1

FAILED=()
for t in build/caracal_test_*.exe; do
  "$t" || FAILED+=("$(basename "$t")")
done
dotnet run --project caracal-installer-tests || FAILED+=("caracal-installer-tests")

if [ ${#FAILED[@]} -gt 0 ]; then
  echo "Failed: ${FAILED[*]}" >&2
  exit 1
fi
echo "All tests passed."
