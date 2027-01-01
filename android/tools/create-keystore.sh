#!/usr/bin/env bash
# Creates the local Android release keystore used by build-release.sh.
# The keystore is written to android/keystore/vircam-release.jks (ignored by git).
#
#   tools/create-keystore.sh <store-password> [key-alias]
#
# Keep the keystore and its password safe: Android only accepts updates signed with the same key.
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <store-password> [key-alias]" >&2
    exit 1
fi

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KEYSTORE="${VIRCAM_KEYSTORE:-$PROJECT_DIR/keystore/vircam-release.jks}"
ALIAS="${2:-vircam}"
STORE_PASS="$1"

if [ -f "$KEYSTORE" ]; then
    echo "keystore already exists: $KEYSTORE" >&2
    exit 1
fi

JAVA_HOME="${JAVA_HOME//\"/}"
export JAVA_HOME
if [ -n "$JAVA_HOME" ] && [ -x "$(cygpath -u "$JAVA_HOME")/bin/keytool.exe" ]; then
    KEYTOOL="$(cygpath -u "$JAVA_HOME")/bin/keytool.exe"
else
    KEYTOOL="keytool"
fi

mkdir -p "$(dirname "$KEYSTORE")"
"$KEYTOOL" -genkeypair \
    -keystore "$(cygpath -w "$KEYSTORE")" \
    -storepass "$STORE_PASS" \
    -keypass "$STORE_PASS" \
    -alias "$ALIAS" \
    -keyalg RSA \
    -keysize 4096 \
    -validity 10000 \
    -dname "CN=VirCam, OU=VirCam, O=VirCam, C=CN"

echo "Keystore: $KEYSTORE"
echo "Alias:    $ALIAS"
echo "Back it up together with its password; updates must be signed with this key."
