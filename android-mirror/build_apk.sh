#!/bin/bash
# 构建 AE5Mirror.apk（纯 Android SDK 命令行，不依赖 Gradle）。
# 依赖：JDK（javac / jar / keytool）、Android SDK build-tools 与 platform 包。
# 可用环境变量覆盖路径与签名参数：
#   ANDROID_SDK  ANDROID_JAR  BT29(aapt/dx)  BT34(zipalign/apksigner)
#   KEYSTORE  KS_PASS  KEY_ALIAS  KEY_PASS  ANDROID_HOME(同 ANDROID_SDK)
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ANDROID_SDK="${ANDROID_SDK:-${ANDROID_HOME:-/usr/lib/android-sdk}}"
BT29="${BT29:-$ANDROID_SDK/build-tools/29.0.3}"
BT34="${BT34:-$ANDROID_SDK/build-tools/34.0.0}"
AJAR="${ANDROID_JAR:-$ANDROID_SDK/platforms/android-34/android.jar}"
AAPT="$BT29/aapt"
DX="$BT29/dx"
ZIPALIGN="$BT34/zipalign"
APKSIGNER="$BT34/apksigner"
KEYSTORE="${KEYSTORE:-$HERE/keystore/ae5mirror.keystore}"
KS_PASS="${KS_PASS:-ae5mirror}"
KEY_ALIAS="${KEY_ALIAS:-ae5mirror}"
KEY_PASS="${KEY_PASS:-$KS_PASS}"

for f in "$AAPT" "$DX" "$ZIPALIGN" "$APKSIGNER" "$AJAR"; do
    [ -e "$f" ] || { echo "缺少构建工具: $f（可用环境变量 BT29 / BT34 / ANDROID_JAR 指定）"; exit 1; }
done

rm -rf build && mkdir -p build/classes build/dex
"$AAPT" package -f -M AndroidManifest.xml -S res -I "$AJAR" -F build/base.apk
javac -source 8 -target 8 -bootclasspath "$AJAR" -d build/classes src/local/zynpg/android/*.java
jar cf build/classes.jar -C build/classes .
"$DX" --dex --min-sdk-version=26 --output=build/dex/classes.dex build/classes.jar
(cd build/dex && zip -q -u ../base.apk classes.dex)
"$ZIPALIGN" -f 4 build/base.apk build/aligned.apk

if [ ! -f "$KEYSTORE" ]; then
    echo "未找到 keystore: $KEYSTORE"
    echo "请生成自己的签名密钥，例如："
    echo "  keytool -genkeypair -keystore \"$KEYSTORE\" -alias $KEY_ALIAS \\"
    echo "    -storepass $KS_PASS -keypass $KEY_PASS -keyalg RSA -keysize 2048 -validity 10000 \\"
    echo "    -dname \"CN=AE5 Mirror, OU=AE5, O=AE5, L=NA, ST=NA, C=CN\""
    exit 2
fi
"$APKSIGNER" sign --ks "$KEYSTORE" --ks-pass "pass:$KS_PASS" --key-pass "pass:$KEY_PASS" \
    --v1-signing-enabled true --v2-signing-enabled true --v3-signing-enabled true \
    --out build/AE5Mirror.apk build/aligned.apk
echo ====VERIFY
"$APKSIGNER" verify --verbose --min-sdk-version 21 --print-certs build/AE5Mirror.apk | head -22
"$ZIPALIGN" -c -v 4 build/AE5Mirror.apk | tail -8
ls -l build/AE5Mirror.apk