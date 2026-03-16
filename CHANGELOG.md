# Changelog

All notable changes to this package will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.0] - 2024-01-15

### Added
- 初始版本发布
- 支持 Android MediaCodec 硬件编码
- 支持 H.264 编码格式
- 支持 RGB24 输入
- 支持异步编码
- 提供基础版和增强版编码器
- 完整的示例代码

### Features
- MediaCodecEncoder: 基础编码器，支持 Frame 结构体输入
- MediaCodecEncoderEnhanced: 增强版，支持 Camera/RenderTexture 输入
- MediaCodecManager: 单例管理器，处理 Android 回调
- 完整的 Java 和 Native 插件源码
