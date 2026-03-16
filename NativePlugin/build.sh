#!/bin/bash

# 构建脚本 - 自动检测 Unity NDK 或手动设置 ANDROID_NDK 环境变量
# export ANDROID_NDK=/path/to/android-ndk

# 自动检测 Unity NDK
find_unity_ndk() {
    UNITY_HUB="/Applications/Unity/Hub/Editor"
    if [ -d "$UNITY_HUB" ]; then
        # 找最新的 Unity 版本
        LATEST_UNITY=$(ls -1 "$UNITY_HUB" 2>/dev/null | grep -E "^[0-9]+\.[0-9]+" | sort -V | tail -1)
        if [ -n "$LATEST_UNITY" ]; then
            UNITY_NDK="$UNITY_HUB/$LATEST_UNITY/PlaybackEngines/AndroidPlayer/NDK"
            if [ -f "$UNITY_NDK/ndk-build" ]; then
                echo "$UNITY_NDK"
                return
            fi
        fi
    fi
}

if [ -z "$ANDROID_NDK" ]; then
    AUTO_NDK=$(find_unity_ndk)
    if [ -n "$AUTO_NDK" ]; then
        ANDROID_NDK="$AUTO_NDK"
        echo "✓ 自动检测到 Unity NDK: $ANDROID_NDK"
    else
        echo "❌ 错误: 未检测到 Unity NDK，请设置 ANDROID_NDK 环境变量"
        echo "例如: export ANDROID_NDK=/Users/username/Library/Android/sdk/ndk/25.2.9519653"
        exit 1
    fi
else
    echo "✓ 使用指定的 NDK: $ANDROID_NDK"
fi

# 获取脚本所在目录的绝对路径
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 使用临时目录构建（避免路径空格问题）
TMP_DIR="/tmp/ndk_build_$(date +%s)"
mkdir -p "$TMP_DIR"

# 复制源码到临时目录
cp -r "$SCRIPT_DIR/jni" "$TMP_DIR/"

echo "→ 在临时目录构建..."

# 编译
cd "$TMP_DIR/jni"
$ANDROID_NDK/ndk-build
BUILD_RESULT=$?

# 复制到 Package 目录
if [ $BUILD_RESULT -eq 0 ] && [ -f "$TMP_DIR/libs/arm64-v8a/libunitymediacodec.so" ]; then
    mkdir -p "$SCRIPT_DIR/../Runtime/Plugins/Android/libs/arm64-v8a"
    cp "$TMP_DIR/libs/arm64-v8a/libunitymediacodec.so" "$SCRIPT_DIR/../Runtime/Plugins/Android/libs/arm64-v8a/"
    echo "✅ 编译成功！已复制到 Runtime/Plugins/Android/libs/arm64-v8a/"
else
    echo "❌ 编译失败！"
fi

# 清理
rm -rf "$TMP_DIR"

exit $BUILD_RESULT
