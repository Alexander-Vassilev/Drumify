#!/bin/bash
# Build, sign, package and notarize Drumify for macOS.
#
# Set these before running (or export them in your shell):
#   APP_CERT        "Developer ID Application: YOUR NAME (TEAMID)"
#   INSTALLER_CERT  "Developer ID Installer: YOUR NAME (TEAMID)"
#   NOTARY_PROFILE  name you gave to `xcrun notarytool store-credentials`
#
# With none of them set, it still produces an unsigned .pkg you can test
# locally (double-click will need Privacy & Security -> Open Anyway).
#
#   ./Packaging/build-release.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

APP_CERT="${APP_CERT:-}"
INSTALLER_CERT="${INSTALLER_CERT:-}"
NOTARY_PROFILE="${NOTARY_PROFILE:-}"

VERSION="$(sed -n 's/.*[^A-Za-z]version="\([0-9][^"]*\)".*/\1/p' Drumify.jucer | head -1)"
VERSION="${VERSION:-1.0}"
IDENT_BASE="com.Lightspark.Drumify"

BUILD="Builds/MacOSX/build/Release"
STAGE="Packaging/stage"
OUT="Packaging/out"

say() { printf '\n==> %s\n' "$*"; }

# Two xcodebuild runs over one build directory fail each other with no useful
# message, so refuse to start if another copy is already going.
LOCK="Packaging/.build.lock"
if ! mkdir "$LOCK" 2>/dev/null; then
    echo "build-release.sh is already running (pid $(cat "$LOCK/pid" 2>/dev/null || echo '?'))." >&2
    echo "If that is wrong, remove $LOCK and try again." >&2
    exit 1
fi
echo $$ > "$LOCK/pid"
trap 'rm -rf "$LOCK"' EXIT

# ---------------------------------------------------------------- 1. build
say "Building Release (universal)"
BUILD_LOG="Packaging/build.log"
if ! xcodebuild -project Builds/MacOSX/Drumify.xcodeproj \
                -target "Drumify - All" -configuration Release \
                build > "$BUILD_LOG" 2>&1; then
    say "Build failed. Errors:"
    grep -E "error:|warning: .*will be ignored|BUILD FAILED" "$BUILD_LOG" | tail -25 \
        || tail -25 "$BUILD_LOG"
    echo
    echo "Full log: $ROOT/$BUILD_LOG"
    exit 1
fi

for b in "$BUILD/Drumify.vst3" "$BUILD/Drumify.component" "$BUILD/Drumify.app"; do
    [ -d "$b" ] || { echo "missing build product: $b" >&2; exit 1; }
done

say "Architectures"
for b in "$BUILD/Drumify.vst3/Contents/MacOS/Drumify" \
         "$BUILD/Drumify.component/Contents/MacOS/Drumify" \
         "$BUILD/Drumify.app/Contents/MacOS/Drumify"; do
    printf '    %-12s %s\n' "$(lipo -archs "$b")" "${b#$BUILD/}"
done

# ----------------------------------------------------------------- 2. sign
sign_bundle() {
    local bundle="$1" ents="$2"
    # nested code first, outermost last
    while IFS= read -r -d '' nested; do
        codesign --force --timestamp --options runtime \
                 --sign "$APP_CERT" "$nested"
    done < <(find "$bundle" -depth \( -name '*.dylib' -o -name '*.so' \
                 -o -name '*.framework' -o -name '*.bundle' \) -print0)

    if [ -f "$ents" ]; then
        codesign --force --timestamp --options runtime \
                 --entitlements "$ents" --sign "$APP_CERT" "$bundle"
    else
        codesign --force --timestamp --options runtime \
                 --sign "$APP_CERT" "$bundle"
    fi
}

if [ -n "$APP_CERT" ]; then
    say "Signing bundles as: $APP_CERT"
    sign_bundle "$BUILD/Drumify.vst3"      "Builds/MacOSX/VST3.entitlements"
    sign_bundle "$BUILD/Drumify.component" "Builds/MacOSX/AU.entitlements"
    sign_bundle "$BUILD/Drumify.app"       "Builds/MacOSX/Standalone_Plugin.entitlements"

    for b in "$BUILD/Drumify.vst3" "$BUILD/Drumify.component" "$BUILD/Drumify.app"; do
        codesign --verify --deep --strict --verbose=1 "$b"
    done
else
    say "APP_CERT not set - bundles stay ad-hoc signed (not distributable)"
fi

# -------------------------------------------------------------- 3. package
say "Staging"
rm -rf "$STAGE" "$OUT"
mkdir -p "$STAGE/vst3" "$STAGE/au" "$STAGE/app" "$OUT"
ditto "$BUILD/Drumify.vst3"      "$STAGE/vst3/Drumify.vst3"
ditto "$BUILD/Drumify.component" "$STAGE/au/Drumify.component"
ditto "$BUILD/Drumify.app"       "$STAGE/app/Drumify.app"

# pkgbuild marks every bundle "relocatable", which lets the installer hijack
# any stale copy Launch Services happens to know about and write there instead
# of install-location. Analyse, force it off, then build.
build_component_pkg() {
    local root="$1" dest="$2" ident="$3" out="$4"
    local plist="$OUT/$(basename "$out" .pkg)-component.plist"

    pkgbuild --analyze --root "$root" "$plist" >/dev/null

    local n=0
    while plutil -extract "$n" xml1 -o /dev/null "$plist" >/dev/null 2>&1; do
        plutil -replace "$n".BundleIsRelocatable -bool false "$plist"
        n=$((n + 1))
    done

    pkgbuild --root "$root" --component-plist "$plist" \
             --install-location "$dest" --identifier "$ident" \
             --version "$VERSION" "$out" >/dev/null
}

say "Building component packages"
build_component_pkg "$STAGE/vst3" "/Library/Audio/Plug-Ins/VST3"        "$IDENT_BASE.vst3" "$OUT/vst3.pkg"
build_component_pkg "$STAGE/au"   "/Library/Audio/Plug-Ins/Components"  "$IDENT_BASE.au"   "$OUT/au.pkg"
build_component_pkg "$STAGE/app"  "/Applications"                       "$IDENT_BASE.app"  "$OUT/app.pkg"

say "Building installer"
DIST="$OUT/distribution.xml"
cat > "$DIST" <<XML
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>Drumify $VERSION</title>
    <organization>com.Lightspark</organization>
    <welcome file="welcome.html" mime-type="text/html"/>
    <options customize="always" require-scripts="false" hostArchitectures="x86_64,arm64"/>
    <domains enable_localSystem="true" enable_anywhere="false" enable_currentUserHome="false"/>
    <choices-outline>
        <line choice="vst3"/>
        <line choice="au"/>
        <line choice="app"/>
    </choices-outline>
    <choice id="vst3" title="VST3 Plug-in"
            description="Installs to /Library/Audio/Plug-Ins/VST3">
        <pkg-ref id="$IDENT_BASE.vst3"/>
    </choice>
    <choice id="au" title="Audio Unit"
            description="Installs to /Library/Audio/Plug-Ins/Components. Needed for Logic and GarageBand.">
        <pkg-ref id="$IDENT_BASE.au"/>
    </choice>
    <choice id="app" title="Standalone App"
            description="Installs Drumify.app to /Applications.">
        <pkg-ref id="$IDENT_BASE.app"/>
    </choice>
    <pkg-ref id="$IDENT_BASE.vst3" version="$VERSION">vst3.pkg</pkg-ref>
    <pkg-ref id="$IDENT_BASE.au" version="$VERSION">au.pkg</pkg-ref>
    <pkg-ref id="$IDENT_BASE.app" version="$VERSION">app.pkg</pkg-ref>
</installer-gui-script>
XML

PKG="$OUT/Drumify-$VERSION.pkg"
if [ -n "$INSTALLER_CERT" ]; then
    productbuild --distribution "$DIST" --package-path "$OUT" \
                 --resources Packaging/resources --sign "$INSTALLER_CERT" "$PKG" >/dev/null
else
    productbuild --distribution "$DIST" --package-path "$OUT" \
                 --resources Packaging/resources "$PKG" >/dev/null
    say "INSTALLER_CERT not set - installer is unsigned"
fi

# ------------------------------------------------------------- 4. notarize
if [ -n "$NOTARY_PROFILE" ] && [ -n "$INSTALLER_CERT" ]; then
    say "Notarizing (this waits on Apple, usually a few minutes)"
    xcrun notarytool submit "$PKG" --keychain-profile "$NOTARY_PROFILE" --wait
    say "Stapling"
    xcrun stapler staple "$PKG"
    say "Gatekeeper verdict"
    spctl -a -vvv -t install "$PKG" || true
else
    say "Skipping notarization (needs NOTARY_PROFILE and INSTALLER_CERT)"
fi

say "Done: $PKG"
ls -lh "$PKG"
