# Unity MediaCodec Android Package

Unity 的 Android MediaCodec 硬件编码器插件，支持高效的视频录制，直接输出 MP4 格式。

## 特性

- **硬件加速**: 使用 Android MediaCodec 硬件编码器 (H.264)
- **直接 MP4 输出**: 使用 MediaMuxer 直接生成 MP4 文件，无需 FFmpeg
- **双格式支持**: 支持 Unity RGBA 渲染纹理和相机 RGB24 数据
- **异步编码**: 后台线程编码，不阻塞主线程
- **ARM64 优化**: NEON SIMD 加速颜色空间转换

## 安装

### 通过 Package Manager (推荐)

1. 打开 Unity Package Manager (Window → Package Manager)
2. 点击 + 按钮 → Add package from git URL
3. 输入: `https://github.com/yourusername/UnityMediaCodec.git#upm`

### 手动安装

1. 下载本 Package
2. 将 `Runtime` 文件夹复制到你的项目 `Assets/Plugins/` 目录下
3. 确保 `.so` 文件在 `Assets/Plugins/Android/libs/arm64-v8a/` 中

## 系统要求

- Unity 2020.3 LTS 或更高版本
- Android API Level 24+ (Android 7.0)
- 目标平台: ARM64-v8a

## 快速开始

### 1. 使用 Frame 结构体录制 (推荐)

```csharp
using UnityMediaCodec;

public class FrameRecorder : MonoBehaviour
{
    public MediaCodecEncoder encoder;

    void Start()
    {
        // 初始化编码器
        encoder.Initialize(1920, 1080, 8000000, 30);
        encoder.SetOutputFile(GetOutputPath());
        encoder.StartEncoding();
    }

    // 从相机或其他来源获取 Frame 数据
    void OnFrameReceived(Frame frame)
    {
        // Frame 包含完整的元数据:
        // - width/height: 图像尺寸
        // - timestamp: 曝光开始时间 (纳秒)
        // - data: RGB24 数据指针
        // - dataSize: 数据大小
        // - pose: 头部姿态
        // - status: 传感器状态

        encoder.EncodeFrame(frame);
    }

    string GetOutputPath()
    {
        return Path.Combine(Application.persistentDataPath,
            $"video_{DateTime.Now:yyyyMMdd_HHmmss}.mp4");
    }

    void OnDestroy()
    {
        encoder?.StopEncoding();
        encoder?.Release();
    }
}
```

### 2. 相机录制 (RGB24)

```csharp
using UnityMediaCodec;

public class CameraRecorder : MonoBehaviour
{
    public MediaCodecEncoder encoder;
    private WebCamTexture webcam;

    IEnumerator Start()
    {
        // 请求相机权限
        yield return Application.RequestUserAuthorization(UserAuthorization.WebCam);

        // 打开相机
        webcam = new WebCamTexture(1920, 1080, 30);
        webcam.Play();

        // 等待相机启动
        yield return new WaitUntil(() => webcam.width > 16);

        // 初始化编码器
        encoder.Initialize(webcam.width, webcam.height, 8000000, 30);
        encoder.SetOutputFile(GetOutputPath());
        encoder.StartEncoding();

        // 开始捕获帧
        StartCoroutine(CaptureFrames());
    }

    IEnumerator CaptureFrames()
    {
        while (encoder.IsEncoding)
        {
            // 获取相机帧 (Color32 数组)
            Color32[] pixels = webcam.GetPixels32();
            byte[] rgb24 = ConvertToRGB24(pixels);

            long timestampNs = DateTimeOffset.UtcNow.Ticks * 100;
            encoder.EncodeRGB24(rgb24, timestampNs);

            yield return null;
        }
    }

    byte[] ConvertToRGB24(Color32[] pixels)
    {
        byte[] rgb24 = new byte[pixels.Length * 3];
        for (int i = 0; i < pixels.Length; i++)
        {
            rgb24[i * 3] = pixels[i].r;
            rgb24[i * 3 + 1] = pixels[i].g;
            rgb24[i * 3 + 2] = pixels[i].b;
        }
        return rgb24;
    }

    string GetOutputPath()
    {
        return Path.Combine(Application.persistentDataPath,
            $"video_{DateTime.Now:yyyyMMdd_HHmmss}.mp4");
    }

    void OnDestroy()
    {
        encoder?.StopEncoding();
        encoder?.Release();
        webcam?.Stop();
    }
}
```

### 2. Unity 渲染录制 (RGBA)

```csharp
using UnityMediaCodec;

public class ScreenRecorder : MonoBehaviour
{
    public MediaCodecEncoder encoder;
    public RenderTexture sourceTexture;

    void Start()
    {
        encoder.Initialize(sourceTexture.width, sourceTexture.height, 8000000, 30);
        encoder.SetOutputFile(GetOutputPath());
        encoder.StartEncoding();

        StartCoroutine(CaptureFrames());
    }

    IEnumerator CaptureFrames()
    {
        var tempTexture = new Texture2D(sourceTexture.width, sourceTexture.height, TextureFormat.RGBA32, false);

        while (encoder.IsEncoding)
        {
            // 读取 RenderTexture
            RenderTexture.active = sourceTexture;
            tempTexture.ReadPixels(new Rect(0, 0, sourceTexture.width, sourceTexture.height), 0, 0);
            tempTexture.Apply();
            RenderTexture.active = null;

            // 获取 RGBA 数据
            byte[] rgba = tempTexture.GetRawTextureData();

            long timestampNs = DateTimeOffset.UtcNow.Ticks * 100;
            encoder.EncodeRGBA(rgba, sourceTexture.width, sourceTexture.height, timestampNs);

            yield return new WaitForSeconds(1f / 30f); // 30fps
        }
    }
}
```

### 3. 使用增强版编码器 (GPU 异步读回)

```csharp
using UnityMediaCodec;

public class AsyncRecorder : MonoBehaviour
{
    void Start()
    {
        var encoder = gameObject.AddComponent<MediaCodecEncoderEnhanced>();

        var settings = new MediaCodecSettings
        {
            Width = 1920,
            Height = 1080,
            Bitrate = 8000000,
            Fps = 30,
            IFrameInterval = 1,
            UseAsyncGPUReadback = true  // 使用异步 GPU 读回
        };

        encoder.SetOutputFile(GetOutputPath());
        encoder.Configure(settings);
        encoder.StartEncoding();
    }
}
```

## API 参考

### MediaCodecEncoder

| 方法 | 说明 |
|------|------|
| `Initialize(width, height, bitrate, fps)` | 初始化编码器 |
| `SetOutputFile(path)` | 设置输出 MP4 文件路径 |
| `StartEncoding()` | 开始编码 |
| `StopEncoding()` | 停止编码 |
| `EncodeFrame(Frame frame)` | 编码 Frame 结构体 (含元数据) |
| `EncodeRGBA(byte[] data, int w, int h, long timestampNs)` | 编码 RGBA 数据 |
| `EncodeRGB24(byte[] data, long timestampNs)` | 编码 RGB24 数据 |
| `Release()` | 释放资源 |

### Frame 结构体

```csharp
public struct Frame
{
    public uint width;          // 图像宽度
    public uint height;         // 图像高度
    public ulong timestamp;     // 曝光开始时间 (纳秒, BOOTTIME)
    public uint datasize;       // 数据大小 (小写，匹配 Unity 相机 Frame)
    public IntPtr data;         // 图像数据指针 (RGB24)
    public Pose pose;           // 头部姿态 (右手坐标系: X右, Y上, Z内)
    public int status;          // 传感器状态 (1:正常, 0:异常)
}
```

### 属性

| 属性 | 说明 |
|------|------|
| `IsEncoding` | 是否正在编码 |
| `EncoderId` | 编码器 ID |

### 事件

| 事件 | 说明 |
|------|------|
| `OnEncoderReady` | 编码器就绪回调 |
| `OnError` | 错误回调 (string) |

### Inspector 参数

```
编码设置:
- Default Width/Height: 视频分辨率 (默认 1920x1080)
- Bitrate: 码率 (默认 8Mbps)
- FPS: 帧率 (默认 30)
- IFrame Interval: 关键帧间隔，单位秒 (默认 1)

性能选项:
- Use Async Encoding: 异步编码 (推荐开启)
- Encode Queue Size: 编码队列大小 (默认 3)
```

## 项目结构

```
UnityMediaCodecPackage/
├── Runtime/
│   ├── Scripts/
│   │   ├── MediaCodecEncoder.cs           # 基础编码器
│   │   ├── MediaCodecEncoder.Enhanced.cs  # 增强版编码器 (GPU 异步读回)
│   │   ├── MediaCodecManager.cs           # 管理器（单例）
│   │   └── MediaCodecSettings.cs          # 编码设置
│   └── Plugins/
│       └── Android/
│           ├── libs/
│           │   └── arm64-v8a/
│           │       └── libunitymediacodec.so   # 原生库
│           └── java/
│               └── com/unity/mediacodec/
│                   └── MediaCodecPlugin.java   # Java 插件
├── NativePlugin/
│   └── jni/
│       ├── unity_mediacodec.cpp           # Native 实现
│       ├── Android.mk                     # NDK 构建配置
│       └── Application.mk
└── package.json
```

## 构建 Native 插件

### 环境要求

- Android NDK r21 或更高版本
- Android SDK API 34+

### 构建步骤

```bash
# 设置 NDK 路径
export NDK=/Users/susuyan/Library/Android/sdk/ndk/28.2.13676358

# 进入 jni 目录
cd NativePlugin/jni

# 构建
$NDK/ndk-build

# 输出位置
# ../libs/arm64-v8a/libunitymediacodec.so
```

### 复制到 Runtime

```bash
cp libs/arm64-v8a/libunitymediacodec.so \
   ../../Runtime/Plugins/Android/libs/arm64-v8a/
```

## 技术细节

### 颜色空间转换

- **RGB24**: 3 字节/像素 (R, G, B)
- **RGBA**: 4 字节/像素 (R, G, B, A)
- **YUV420**: 1.5 字节/像素 (Y 平面 + U/V 平面)

转换使用 Q16 定点数运算，避免浮点计算，支持 ARM NEON SIMD 加速。

### 编码流程

```
RGB24/RGBA 数据 → YUV420 转换 → MediaCodec 编码 → H.264 NALU → MediaMuxer → MP4 文件
```

### 性能优化

1. **异步编码**: 使用 `ConcurrentQueue` 和后台线程
2. **零拷贝**: 直接使用 `GCHandle` 锁定托管内存
3. **NEON 加速**: ARM64 设备使用 SIMD 指令加速颜色转换
4. **硬件编码**: 使用 Android 硬件编码器，低功耗高效率

## 平台支持

| 平台 | 支持状态 |
|------|----------|
| Android (ARM64) | ✅ 完整支持 |
| Android (ARMv7) | ❌ 不支持 |
| iOS | ❌ 不支持 |
| Windows | ❌ 不支持 |
| macOS | ❌ 不支持 |

## 注意事项

1. **权限**: Android 需要 `WRITE_EXTERNAL_STORAGE` 权限保存文件
2. **分辨率**: 建议使用硬件支持的分辨率（16 的倍数）
3. **线程安全**: 编码操作在后台线程执行，回调在主线程
4. **内存管理**: 及时调用 `Release()` 避免内存泄漏
5. **时间戳**: 使用纳秒时间戳确保音视频同步

## 许可证

MIT License
