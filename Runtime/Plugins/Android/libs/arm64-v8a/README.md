# Native Plugin Build Instructions

## 快速构建

```bash
cd NativePlugin
export ANDROID_NDK=/path/to/android-ndk  # 设置 NDK 路径
./build.sh
```

## 手动构建步骤

1. 安装 Android NDK (r21 或更高)
2. 设置环境变量:
   ```bash
   export ANDROID_NDK=/Users/username/Library/Android/sdk/ndk/25.2.9519653
   ```
3. 编译:
   ```bash
   cd NativePlugin/jni
   $ANDROID_NDK/ndk-build
   ```
4. 复制生成的 `.so` 文件到本目录

## 文件结构

```
NativePlugin/
├── jni/
│   ├── Android.mk          # 编译配置
│   ├── Application.mk      # ABI 配置
│   └── unity_mediacodec.cpp # 源码
├── build.sh                # 构建脚本
└── libs/
    └── arm64-v8a/
        └── libunitymediacodec.so
```

## 平台支持

- ARM64 (arm64-v8a) ✅
- ARMv7 (armeabi-v7a) ❌ 已移除
