# Sourced from the project root by build.sh and test.sh.
if [ -e .git ]; then
  BRANCH=$(git rev-parse --abbrev-ref HEAD) || return 1
  COUNT=$(git rev-list --count HEAD) || return 1
  COUNT=$((3446 + COUNT))
elif [ -f CARACAL_BUILD ]; then
  BRANCH=caracal
  COUNT=$(cat CARACAL_BUILD)
else
  BRANCH=caracal
  COUNT=0
fi
[[ "$COUNT" =~ ^[0-9]+$ ]] || { echo "Invalid Caracal build number." >&2; return 1; }
VERSION=$(cat CARACAL_VERSION) || return 1
export BRANCH BUILD_VERSION="$VERSION.$COUNT"
