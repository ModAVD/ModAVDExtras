#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
set -euo pipefail
test "${GITHUB_ACTIONS:-}" = true && test "${RUNNER_OS:-}" = Linux
test -c /dev/kvm
# A rule, not setfacl: the runner resets the device when an emulator exits, and
# the next one then could not open it.
echo 'KERNEL=="kvm", MODE="0666"' | sudo tee /etc/udev/rules.d/99-extras-kvm.rules
sudo udevadm control --reload-rules
sudo udevadm trigger --name-match=kvm --settle
test -r /dev/kvm && test -w /dev/kvm
# Recent hosted runner images omit libpulse, required even for the headless emulator binary.
sudo apt-get update -qq
sudo apt-get install -y --no-install-recommends libpulse0
export PATH="$ANDROID_HOME/platform-tools:$ANDROID_HOME/emulator:$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
image='system-images;android-35;google_apis;x86_64'
out="$RUNNER_TEMP/extras-e2e"
mkdir -p "$out" "$out/classes" "$out/dex" "$RUNNER_TEMP/extras-signing"
if [[ "${SDK_LATEST:-false}" == true ]]; then
    sdkmanager --install platform-tools emulator 'platforms;android-35' 'build-tools;35.0.0' "$image"
else
    sdkmanager --install platform-tools 'platforms;android-35' 'build-tools;35.0.0'
    host_sdk="$ANDROID_HOME"
    python3 -I tests/emulator/sdk.py "$host_sdk" "$RUNNER_TEMP/extras-sdk"
    export ANDROID_HOME="$RUNNER_TEMP/extras-sdk" ANDROID_SDK_ROOT="$RUNNER_TEMP/extras-sdk"
    export PATH="$ANDROID_HOME/emulator:$ANDROID_HOME/platform-tools:$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
    printf 'ANDROID_HOME=%s\nANDROID_SDK_ROOT=%s\n' "$ANDROID_HOME" "$ANDROID_SDK_ROOT" >> "$GITHUB_ENV"
    printf '%s\n%s\n' "$ANDROID_HOME/emulator" "$ANDROID_HOME/platform-tools" >> "$GITHUB_PATH"
fi
emulator -accel-check
emulator -version 2>&1 | tee "$out/emulator-version.txt"
if [[ "${SDK_LATEST:-false}" != true ]]; then
    expected_build=$(python3 -I -c 'import json; print(json.load(open("tests/emulator/sdk-lock.json"))["emulator"]["build_id"])')
    if ! grep -Fq "(build_id $expected_build)" "$out/emulator-version.txt"; then
        echo "EMULATOR VERSION CHANGED: expected build_id $expected_build" >&2
        exit 1
    fi
fi
sdkmanager --sdk_root="$ANDROID_HOME" --list_installed >"$out/sdk-versions.txt"
# Create both physical sizes without modifying a running device's backing store.
export ANDROID_AVD_HOME="$RUNNER_TEMP/extras-avds"
mkdir -p "$ANDROID_AVD_HOME"
for spec in small:480:800 large:640:960; do
    IFS=: read -r name width height <<< "$spec"
    printf 'no\n' | avdmanager create avd --name "extras-$name" --package "$image"
    python3 - "$ANDROID_AVD_HOME/extras-$name.avd/config.ini" "$width" "$height" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
values = dict(line.split("=", 1) for line in p.read_text().splitlines() if "=" in line)
values.update({"hw.lcd.width": sys.argv[2], "hw.lcd.height": sys.argv[3],
               "hw.lcd.density": "160", "hw.keyboard": "yes", "hw.screen": "multi-touch",
               "skin.name": sys.argv[2] + "x" + sys.argv[3], "skin.path": "_no_skin",
               "showDeviceFrame": "no"})
p.write_text("".join(f"{key}={value}\n" for key, value in values.items()))
PY
done
tools="$ANDROID_HOME/build-tools/35.0.0"
jar="$ANDROID_HOME/platforms/android-35/android.jar"
javac --release 8 -classpath "$jar" -d "$out/classes" tests/emulator/Probe.java tests/emulator/KeyboardProbe.java
mapfile -t classes < <(find "$out/classes" -name '*.class')
"$tools/d8" --lib "$jar" --min-api 23 --output "$out/dex" "${classes[@]}"
"$tools/aapt2" link -I "$jar" --manifest tests/emulator/AndroidManifest.xml -o "$out/base.apk"
(cd "$out/dex" && zip "$out/base.apk" classes.dex)
"$tools/zipalign" -f 4 "$out/base.apk" "$out/aligned.apk"
keytool -genkeypair -keystore "$RUNNER_TEMP/extras-signing/test.jks" -storepass android -keypass android \
    -alias test -dname CN=ExtrasCI -keyalg RSA -validity 1
"$tools/apksigner" sign --ks "$RUNNER_TEMP/extras-signing/test.jks" --ks-pass pass:android --key-pass pass:android \
    --out "$out/probe.apk" "$out/aligned.apk"
"$tools/apksigner" verify "$out/probe.apk"
