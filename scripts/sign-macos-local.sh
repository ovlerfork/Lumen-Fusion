#!/usr/bin/env bash
# Sign a built app with a local certificate, so that macOS keeps its privacy permissions across updates.
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 || ! -d "$1" ]]; then
  echo "Usage: $0 /path/to/App.app [certificate name]" >&2
  exit 2
fi

app="$(cd "$1" && pwd -P)"
name="${2:-Lumen Fusion Local Signing}"
entitlements="$(cd "$(dirname "$0")/.." && pwd -P)/src_assets/macos/entitlements.plist"
[[ -f "$entitlements" ]] || { echo "Error: missing $entitlements" >&2; exit 1; }

# A self-signed certificate isn't trusted, so it has to be selected by its hash.
identity="$(security find-identity -p codesigning | awk -v name="\"$name\"" 'index($0, name) { print $2; exit }')"
[[ -n "$identity" ]] || { echo "Error: no signing certificate named '$name'" >&2; exit 1; }

function sign() {
  codesign --force --sign "$identity" "$@"
}

# Nested code first, the app last.
while IFS= read -r -d '' item; do
  sign "$item"
done < <(find "$app/Contents/Frameworks" "$app/Contents/PlugIns" -type f -name '*.dylib' -print0 2>/dev/null)
for item in "$app"/Contents/Frameworks/*.framework; do
  [[ -d "$item" ]] && sign "$item"
done
main="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$app/Contents/Info.plist")"
for item in "$app"/Contents/MacOS/*; do
  [[ "$(basename "$item")" == "$main" ]] || sign "$item"
done
sign --entitlements "$entitlements" "$app"

codesign --verify --deep --strict "$app"
codesign --display --requirements - "$app" 2>&1 | grep designated
