#!/bin/bash
# Build the onn receiver with TV remote support: android-miracast 1.0.16 (Apache-2.0) plus tv-remote.patch,
# and stats-bar-off.patch, which hides the fps and battery pill until it is turned on in settings.
# Needs git, JDK 17 or newer, and the Android SDK (platform 35). Uses the same signing key as the TV icon,
# so run shortcut/build.sh first. Updates only install over a copy signed with the same key.
set -euo pipefail
HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd); ROOT=$(dirname "$HERE")
COMMIT=65017b1
GRADLE=8.9
export KEYSTORE_PATH=$ROOT/shortcut/build/key.jks STORE_PASSWORD=lapcast KEY_ALIAS=lapcast KEY_PASSWORD=lapcast
[ -f "$KEYSTORE_PATH" ] || { echo "run shortcut/build.sh first; it makes the signing key" >&2; exit 1; }
W=$HERE/build; mkdir -p "$W/android" "$ROOT/vendor"; cd "$W"
if [ ! -d gradle-$GRADLE ]; then
  Z=gradle-$GRADLE-bin.zip; U=https://services.gradle.org/distributions/$Z
  curl -fL --progress-bar -o $Z "$U"; echo "$(curl -fsSL "$U.sha256")  $Z" | sha256sum -c - ; unzip -q $Z
fi
rm -rf src; git clone -q https://github.com/PanicTitan/android-miracast src; cd src
git checkout -q $COMMIT; git apply "$HERE/tv-remote.patch" "$HERE/stats-bar-off.patch"
echo "sdk.dir=${ANDROID_HOME:-$HOME/Android/Sdk}" > local.properties
GRADLE_USER_HOME=$W/gradle-home ANDROID_USER_HOME=$W/android ../gradle-$GRADLE/bin/gradle --no-daemon -q :app:testDebugUnitTest :app:assembleRelease
cp app/build/outputs/apk/release/app-release.apk "$ROOT/vendor/miracast-1.0.16-lapcast1.apk"
echo "$ROOT/vendor/miracast-1.0.16-lapcast1.apk"
