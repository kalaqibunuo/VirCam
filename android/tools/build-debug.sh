#!/usr/bin/env bash
# Dependency-free debug build: aapt2 + javac + d8 + apksigner from the Android SDK.
# No Gradle/AGP or network needed (the app only uses Android framework classes).
#
#   tools/build-debug.sh      -> app/build/manual/vircam-debug.apk
#
# Requires: JDK 17+ (javac on PATH or a valid JAVA_HOME), Android SDK build-tools + platform.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
APP_DIR="$PROJECT_DIR/app"
BUILD_DIR="$APP_DIR/build/manual"

SDK_DIR="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$LOCALAPPDATA/Android/Sdk}}"
BUILD_TOOLS_VERSION="$(ls "$SDK_DIR/build-tools" | sort -V | tail -1)"
PLATFORM_VERSION="$(ls "$SDK_DIR/platforms" | sort -V | tail -1)"
BUILD_TOOLS="$SDK_DIR/build-tools/$BUILD_TOOLS_VERSION"
PLATFORM_JAR="$SDK_DIR/platforms/$PLATFORM_VERSION/android.jar"
KEYSTORE="$HOME/.android/debug.keystore"

# A quoted JAVA_HOME (e.g. set via `setx JAVA_HOME "..."`) breaks the .bat launchers.
JAVA_HOME="${JAVA_HOME//\"/}"
export JAVA_HOME
# Prefer the JDK named by JAVA_HOME over whatever javac is first on PATH.
if [ -n "$JAVA_HOME" ] && [ -x "$(cygpath -u "$JAVA_HOME")/bin/javac.exe" ]; then
    export PATH="$(cygpath -u "$JAVA_HOME")/bin:$PATH"
fi

MIN_SDK=26
TARGET_SDK="${PLATFORM_VERSION#android-}"
# AGP 8 forbids `package` in the source manifest (it derives it from `namespace`), but aapt2 needs it.
APPLICATION_ID="com.vircam.android"

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR/gen" "$BUILD_DIR/classes" "$BUILD_DIR/dex"
sed "s/<manifest /<manifest package=\"$APPLICATION_ID\" /" \
    "$APP_DIR/src/main/AndroidManifest.xml" > "$BUILD_DIR/AndroidManifest.xml"

echo "[1/5] resources ($BUILD_TOOLS_VERSION, $PLATFORM_VERSION)"
"$BUILD_TOOLS/aapt2.exe" compile --dir "$APP_DIR/src/main/res" -o "$BUILD_DIR/res.zip"
"$BUILD_TOOLS/aapt2.exe" link -o "$BUILD_DIR/unaligned.apk" -I "$PLATFORM_JAR" \
    --manifest "$BUILD_DIR/AndroidManifest.xml" --java "$BUILD_DIR/gen" \
    --min-sdk-version "$MIN_SDK" --target-sdk-version "$TARGET_SDK" \
    --version-code 1 --version-name 0.1.0 \
    "$BUILD_DIR/res.zip"

echo "[2/5] javac"
mapfile -t SOURCES < <(find "$APP_DIR/src/main/java" "$BUILD_DIR/gen" -name '*.java')
javac -encoding UTF-8 -source 17 -target 17 -Xlint:-options -nowarn \
    -classpath "$PLATFORM_JAR" -d "$BUILD_DIR/classes" "${SOURCES[@]}"

echo "[3/5] d8"
mapfile -t CLASSES < <(find "$BUILD_DIR/classes" -name '*.class' | while read -r file; do cygpath -w "$file"; done)
"$BUILD_TOOLS/d8.bat" --release --min-api "$MIN_SDK" --lib "$(cygpath -w "$PLATFORM_JAR")" \
    --output "$(cygpath -w "$BUILD_DIR/dex")" "${CLASSES[@]}"

echo "[4/5] package + align"
(cd "$BUILD_DIR/dex" && jar uf "$(cygpath -w "$BUILD_DIR/unaligned.apk")" classes.dex)
"$BUILD_TOOLS/zipalign.exe" -f 4 "$(cygpath -w "$BUILD_DIR/unaligned.apk")" "$(cygpath -w "$BUILD_DIR/aligned.apk")"

echo "[5/5] sign (debug key)"
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkeypair -keystore "$KEYSTORE" -storepass android -keypass android \
        -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Android Debug,O=Android,C=US" >/dev/null
fi
"$BUILD_TOOLS/apksigner.bat" sign --ks "$(cygpath -w "$KEYSTORE")" --ks-pass pass:android \
    --key-pass pass:android --out "$(cygpath -w "$BUILD_DIR/vircam-debug.apk")" \
    "$(cygpath -w "$BUILD_DIR/aligned.apk")"
"$BUILD_TOOLS/apksigner.bat" verify "$BUILD_DIR/vircam-debug.apk"

echo "APK: $BUILD_DIR/vircam-debug.apk"
