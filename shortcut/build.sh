#!/bin/bash
# Build the LapCast shortcut app for the onn. Needs a JDK and the Android SDK.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
SDK=${ANDROID_HOME:-$HOME/Android/Sdk}
BT=$SDK/build-tools/35.0.0; JAR=$SDK/platforms/android-35/android.jar
rm -rf build/work; mkdir -p build/work/{classes,dex}
"$BT/aapt2" compile --dir res -o build/work/res.zip
"$BT/aapt2" link -I "$JAR" --manifest AndroidManifest.xml -o build/work/base.apk build/work/res.zip
javac -nowarn --release 8 -cp "$JAR" -d build/work/classes $(find src -name '*.java') 2>&1 | grep -v 'warning' || true
"$BT/d8" --release --min-api 23 --lib "$JAR" --output build/work/dex $(find build/work/classes -name '*.class')
(cd build/work/dex && zip -q ../base.apk classes.dex)
"$BT/zipalign" -f 4 build/work/base.apk build/work/aligned.apk
# Signing key: made once, kept in build/ (ignored by git). Updates need the same key.
[ -f build/key.jks ] || keytool -genkeypair -keystore build/key.jks -storepass lapcast -keypass lapcast \
  -alias lapcast -keyalg RSA -keysize 2048 -validity 10000 -dname CN=LapCast 2>/dev/null
"$BT/apksigner" sign --ks build/key.jks --ks-pass pass:lapcast --out build/lapcast-shortcut.apk build/work/aligned.apk
rm -rf build/work build/lapcast-shortcut.apk.idsig
echo "$PWD/build/lapcast-shortcut.apk"
