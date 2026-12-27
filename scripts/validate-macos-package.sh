#!/usr/bin/env bash
# Check the layout, metadata, dependencies and signatures of a built macOS app without starting it.
set -euo pipefail

if [[ $# -ne 1 || ! -d "$1" ]]; then
  echo "Usage: $0 /path/to/App.app" >&2
  exit 2
fi

app="$(cd "$1" && pwd -P)"
name="$(basename "$app" .app)"
contents="$app/Contents"
plist="$contents/Info.plist"

function fail() {
  echo "Error: $1" >&2
  exit 1
}

function plist_value() {
  /usr/libexec/PlistBuddy -c "Print :$1" "$plist"
}

function expect_value() {
  local actual
  actual="$(plist_value "$1")"
  [[ "$actual" == "$2" ]] || fail "$1 is '$actual' instead of '$2'"
}

function version_at_most() {
  [[ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -1)" == "$2" || "$1" == "$2".0 ]]
}

case "$name" in
  "Lumen Fusion") bundle_id="org.ovlerfork.LumenFusion" ;;
  "Lumen Fusion Next") bundle_id="org.ovlerfork.LumenFusion.next" ;;
  *) fail "unknown app name '$name'" ;;
esac

plutil -lint "$plist"
expect_value CFBundleIdentifier "$bundle_id"
expect_value CFBundleExecutable "$name"
expect_value CFBundleName "$name"
expect_value CFBundlePackageType APPL
expect_value CFBundleIconFile sunshine.icns
expect_value LSUIElement true
minimum="$(plist_value LSMinimumSystemVersion)"

for binary in "$name" vd_helper get_display_origin; do
  [[ -x "$contents/MacOS/$binary" ]] || fail "missing executable $binary"
done
for resource in sunshine.icns assets/apps.json assets/web/index.html; do
  [[ -s "$contents/Resources/$resource" ]] || fail "missing resource $resource"
done
[[ -s "$contents/PlugIns/platforms/libqcocoa.dylib" ]] || fail "missing Qt platform plugin"

codesign --verify --deep --strict "$app"

count=0
while IFS= read -r -d '' binary; do
  file -b "$binary" | grep -q 'Mach-O' || continue
  count=$((count + 1))
  codesign --verify --strict "$binary"
  target="$(vtool -show-build "$binary" | awk '/minos/ { print $2; exit }')"
  version_at_most "$target" "$minimum" || fail "$binary needs macOS $target, but the app declares $minimum"
  own_name="$(otool -D "$binary" | tail -n +2)"
  while IFS= read -r dependency; do
    [[ "$dependency" != "$own_name" ]] || continue
    case "$dependency" in
      /System/Library/* | /usr/lib/* | @executable_path/* | @loader_path/* | @rpath/*) ;;
      *) fail "$binary depends on $dependency, which is not in the bundle" ;;
    esac
  done < <(otool -L "$binary" | sed -nE 's/^[[:space:]]+(.*) \(compatibility version.*$/\1/p')
done < <(find "$contents" -type f -print0)

echo "$name ($bundle_id): checked $count binaries for macOS $minimum"
codesign --display --verbose=2 "$app" 2>&1 | grep -E '^(Authority|Signature|TeamIdentifier)='
