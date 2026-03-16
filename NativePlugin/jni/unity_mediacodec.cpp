#include <jni.h>
#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <cstring>
#include <vector>
#include <map>
#include <mutex>
#include <cmath>
#include <string>
#include <fcntl.h>
#include <unistd.h>

#define LOG_TAG "UnityMediaCodec"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// 调试标签 - 用于追踪帧转换
#define LOG_FRAME(...) __android_log_print(ANDROID_LOG_INFO, "FrameConvert", __VA_ARGS__)

// 编码器结构
struct EncoderContext {
    AMediaCodec* codec;
    AMediaMuxer* muxer;
    int width;
    int height;
    int bitrate;
    int fps;
    int iFrameInterval;
    bool isRunning;
    int encoderId;
    int trackIndex;
    bool muxerStarted;

    // 文件输出
    std::string outputPath;
    int fd;
    int64_t totalBytesWritten;
};

static std::map<int, EncoderContext*> g_encoders;
static std::mutex g_mutex;
static int g_nextEncoderId = 1;

static inline uint8_t ClampToByte(int value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

// RGB 到 NV12 转换 - 与成功实现完全一致
// NV12: Y 平面 (width * height) + UV 交错平面 (width * height / 2)
// UV 平面每行有 width 个字节（UV 交错，每 2x2 块产生 2 个字节）
static void RGBToNV12(const uint8_t* src, uint8_t* nv12, int width, int height, int srcStride, int srcChannels) {
    int frameSize = width * height;
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + frameSize;

    for (int j = 0; j < height; j++) {
        int rowOffset = j * srcStride;
        int yRowOffset = j * width;
        int uvRowOffset = (j >> 1) * width;  // UV 行偏移，每两行共享一行 UV

        for (int i = 0; i < width; i++) {
            int srcIndex = rowOffset + i * srcChannels;

            int r = src[srcIndex] & 0xFF;
            int g = src[srcIndex + 1] & 0xFF;
            int b = src[srcIndex + 2] & 0xFF;

            // Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16
            int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yPlane[yRowOffset + i] = ClampToByte(y);

            // UV 每 2x2 块采样一次
            if ((j & 1) == 0 && (i & 1) == 0) {
                int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                // UV 交错存储: U0 V0 U1 V1 ...
                uvPlane[uvRowOffset + i] = ClampToByte(u);      // U
                uvPlane[uvRowOffset + i + 1] = ClampToByte(v);  // V
            }
        }
    }
}

// RGB24 到 NV12 转换 - 修正版：使用 NV12 格式 (U 在前, V 在后)
// NV12 格式: Y 平面 + UV 交错平面 (YYYY...UVUVUV...)
// COLOR_FormatYUV420SemiPlanar = 21 要求 NV12 格式
static void RGB24ToNV12(const uint8_t* rgb, uint8_t* nv12, int width, int height) {
    RGBToNV12(rgb, nv12, width, height, width * 3, 3);
}

static void RGB24ToNV12WithStride(const uint8_t* rgb, uint8_t* nv12, int width, int height, int stride) {
    RGBToNV12(rgb, nv12, width, height, stride, 3);
}

// RGBA 到 NV12 转换 - 修正版：使用 NV12 格式 (U 在前, V 在后)
static void RGBAToNV12(const uint8_t* rgba, uint8_t* nv12, int width, int height) {
    RGBToNV12(rgba, nv12, width, height, width * 4, 4);
}

static void RGBAToNV12WithStride(const uint8_t* rgba, uint8_t* nv12, int width, int height, int stride) {
    RGBToNV12(rgba, nv12, width, height, stride, 4);
}

#ifdef __ARM_NEON__
#include <arm_neon.h>

// NEON SIMD 优化版本 - RGBA 转 NV12
// NV12 格式: Y 平面 + UV 交错平面 (YYYY...UVUVUV...)
static void RGBAToNV12_NEON(const uint8_t* rgba, uint8_t* nv12, int width, int height) {
    int frameSize = width * height;
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + frameSize;

    // NEON 常量 - BT.601 系数
    // Y = 0.299R + 0.587G + 0.114B
    // U = -0.169R - 0.331G + 0.5B + 128
    // V = 0.5R - 0.419G - 0.081B + 128
    const int16x4_t y_coef_r = vdup_n_s16(38);   // 0.299 * 128
    const int16x4_t y_coef_g = vdup_n_s16(75);   // 0.587 * 128
    const int16x4_t y_coef_b = vdup_n_s16(15);   // 0.114 * 128

    const int16x4_t u_coef_r = vdup_n_s16(-21);  // -0.169 * 128
    const int16x4_t u_coef_g = vdup_n_s16(-43);  // -0.331 * 128
    const int16x4_t u_coef_b = vdup_n_s16(64);   // 0.5 * 128

    const int16x4_t v_coef_r = vdup_n_s16(64);   // 0.5 * 128
    const int16x4_t v_coef_g = vdup_n_s16(-54);  // -0.419 * 128
    const int16x4_t v_coef_b = vdup_n_s16(-10);  // -0.081 * 128

    const int16x4_t offset_16 = vdup_n_s16(16);  // Y 偏移
    const int16x4_t offset_128 = vdup_n_s16(128); // UV 偏移

    for (int j = 0; j < height; j += 2) {
        const uint8_t* rgbaRow0 = rgba + j * width * 4;
        const uint8_t* rgbaRow1 = rgba + (j + 1) * width * 4;
        uint8_t* yRow0 = yPlane + j * width;
        uint8_t* yRow1 = yPlane + (j + 1) * width;
        uint8_t* uvRow = uvPlane + (j >> 1) * width;

        for (int i = 0; i < width; i += 8) {
            // 加载 8 个 RGBA 像素 (Row 0)
            uint8x8x4_t rgba0 = vld4_u8(rgbaRow0 + i * 4);
            uint8x8_t r0 = rgba0.val[0];
            uint8x8_t g0 = rgba0.val[1];
            uint8x8_t b0 = rgba0.val[2];

            // 加载 8 个 RGBA 像素 (Row 1)
            uint8x8x4_t rgba1 = vld4_u8(rgbaRow1 + i * 4);
            uint8x8_t r1 = rgba1.val[0];
            uint8x8_t g1 = rgba1.val[1];
            uint8x8_t b1 = rgba1.val[2];

            // 扩展为 16-bit 用于计算
            int16x8_t r0_lo = vreinterpretq_s16_u16(vmovl_u8(r0));
            int16x8_t g0_lo = vreinterpretq_s16_u16(vmovl_u8(g0));
            int16x8_t b0_lo = vreinterpretq_s16_u16(vmovl_u8(b0));

            // 计算 Y (Row 0) - 低 4 个像素
            int16x4_t r0_l = vget_low_s16(r0_lo);
            int16x4_t g0_l = vget_low_s16(g0_lo);
            int16x4_t b0_l = vget_low_s16(b0_lo);

            int32x4_t y0_l = vmlal_s16(vmlal_s16(vmull_s16(r0_l, y_coef_r), g0_l, y_coef_g), b0_l, y_coef_b);
            y0_l = vaddq_s32(y0_l, vdupq_n_s32(64)); // 四舍五入
            y0_l = vshrq_n_s32(y0_l, 7);
            y0_l = vaddq_s32(y0_l, vmovl_s16(offset_16)); // +16
            int16x4_t y0_l_s16 = vqmovn_s32(y0_l);

            // 计算 Y (Row 0) - 高 4 个像素
            int16x4_t r0_h = vget_high_s16(r0_lo);
            int16x4_t g0_h = vget_high_s16(g0_lo);
            int16x4_t b0_h = vget_high_s16(b0_lo);

            int32x4_t y0_h = vmlal_s16(vmlal_s16(vmull_s16(r0_h, y_coef_r), g0_h, y_coef_g), b0_h, y_coef_b);
            y0_h = vaddq_s32(y0_h, vdupq_n_s32(64));
            y0_h = vshrq_n_s32(y0_h, 7);
            y0_h = vaddq_s32(y0_h, vmovl_s16(offset_16));
            int16x4_t y0_h_s16 = vqmovn_s32(y0_h);

            // 合并并存储 Y (Row 0)
            int16x8_t y0 = vcombine_s16(y0_l_s16, y0_h_s16);
            vst1_u8(yRow0 + i, vqmovun_s16(y0));

            // Row 1 Y 计算
            int16x8_t r1_lo = vreinterpretq_s16_u16(vmovl_u8(r1));
            int16x8_t g1_lo = vreinterpretq_s16_u16(vmovl_u8(g1));
            int16x8_t b1_lo = vreinterpretq_s16_u16(vmovl_u8(b1));

            int16x4_t r1_l = vget_low_s16(r1_lo);
            int16x4_t g1_l = vget_low_s16(g1_lo);
            int16x4_t b1_l = vget_low_s16(b1_lo);

            int32x4_t y1_l = vmlal_s16(vmlal_s16(vmull_s16(r1_l, y_coef_r), g1_l, y_coef_g), b1_l, y_coef_b);
            y1_l = vaddq_s32(y1_l, vdupq_n_s32(64));
            y1_l = vshrq_n_s32(y1_l, 7);
            y1_l = vaddq_s32(y1_l, vmovl_s16(offset_16));
            int16x4_t y1_l_s16 = vqmovn_s32(y1_l);

            int16x4_t r1_h = vget_high_s16(r1_lo);
            int16x4_t g1_h = vget_high_s16(g1_lo);
            int16x4_t b1_h = vget_high_s16(b1_lo);

            int32x4_t y1_h = vmlal_s16(vmlal_s16(vmull_s16(r1_h, y_coef_r), g1_h, y_coef_g), b1_h, y_coef_b);
            y1_h = vaddq_s32(y1_h, vdupq_n_s32(64));
            y1_h = vshrq_n_s32(y1_h, 7);
            y1_h = vaddq_s32(y1_h, vmovl_s16(offset_16));
            int16x4_t y1_h_s16 = vqmovn_s32(y1_h);

            int16x8_t y1 = vcombine_s16(y1_l_s16, y1_h_s16);
            vst1_u8(yRow1 + i, vqmovun_s16(y1));

            // 计算 UV (NV12 格式 - UV 交错)
            // 取 Row 0 的偶数像素计算 UV
            int16x4_t r_avg = r0_l;
            int16x4_t g_avg = g0_l;
            int16x4_t b_avg = b0_l;

            // U = -0.169R - 0.331G + 0.5B + 128
            int32x4_t u_val = vmlal_s16(vmlal_s16(vmull_s16(r_avg, u_coef_r), g_avg, u_coef_g), b_avg, u_coef_b);
            u_val = vaddq_s32(u_val, vdupq_n_s32(64));
            u_val = vshrq_n_s32(u_val, 7);
            u_val = vaddq_s32(u_val, vmovl_s16(offset_128));
            int16x4_t u_s16 = vqmovn_s32(u_val);

            // V = 0.5R - 0.419G - 0.081B + 128
            int32x4_t v_val = vmlal_s16(vmlal_s16(vmull_s16(r_avg, v_coef_r), g_avg, v_coef_g), b_avg, v_coef_b);
            v_val = vaddq_s32(v_val, vdupq_n_s32(64));
            v_val = vshrq_n_s32(v_val, 7);
            v_val = vaddq_s32(v_val, vmovl_s16(offset_128));
            int16x4_t v_s16 = vqmovn_s32(v_val);

            // NV12 格式: UV 交错存储 (U0 V0 U1 V1 U2 V2 U3 V3)
            uint8x8_t u_u8 = vqmovun_s16(vcombine_s16(u_s16, vdup_n_s16(0)));
            uint8x8_t v_u8 = vqmovun_s16(vcombine_s16(v_s16, vdup_n_s16(0)));

            // 交错 UV
            uint8x8x2_t uv_interleaved = vzip_u8(vget_low_u8(u_u8), vget_low_u8(v_u8));
            vst1_u8(uvRow + i, uv_interleaved.val[0]);
        }
    }
}
#endif

// 自动选择最优实现
static void RGBAToNV12_Optimized(const uint8_t* rgba, uint8_t* nv12, int width, int height) {
#ifdef __ARM_NEON__
    // 检查对齐和尺寸
    if (width >= 8 && (width & 7) == 0) {
        RGBAToNV12_NEON(rgba, nv12, width, height);
        return;
    }
#endif
    // 回退到整数优化版本
    RGBAToNV12(rgba, nv12, width, height);
}

// 处理输出并写入 MP4
static void ProcessOutput(EncoderContext* ctx, int encoderId) {
    AMediaCodecBufferInfo info;
    ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(ctx->codec, &info, 0);
    while (outIdx >= 0) {
        size_t outSize;
        uint8_t* outBuf = AMediaCodec_getOutputBuffer(ctx->codec, outIdx, &outSize);

        if (outBuf && info.size > 0) {
            // 如果是配置数据，添加到 muxer 轨道
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                if (ctx->muxer && ctx->trackIndex < 0) {
                    AMediaFormat* format = AMediaCodec_getOutputFormat(ctx->codec);
                    ctx->trackIndex = AMediaMuxer_addTrack(ctx->muxer, format);
                    AMediaFormat_delete(format);

                    if (ctx->trackIndex >= 0) {
                        media_status_t status = AMediaMuxer_start(ctx->muxer);
                        if (status == AMEDIA_OK) {
                            ctx->muxerStarted = true;
                            LOGD("Muxer started, track index: %d", ctx->trackIndex);
                        } else {
                            LOGE("Failed to start muxer: %d", status);
                        }
                    }
                }
            } else if (ctx->muxerStarted) {
                // 写入样本数据
                AMediaCodecBufferInfo bufferInfo;
                bufferInfo.offset = 0;
                bufferInfo.size = info.size;
                bufferInfo.presentationTimeUs = info.presentationTimeUs;
                bufferInfo.flags = info.flags;

                media_status_t status = AMediaMuxer_writeSampleData(
                    ctx->muxer,
                    ctx->trackIndex,
                    outBuf + info.offset,
                    &bufferInfo
                );
                if (status == AMEDIA_OK) {
                    ctx->totalBytesWritten += info.size;
                } else {
                    LOGE("Failed to write sample data: %d", status);
                }
            }
        }

        AMediaCodec_releaseOutputBuffer(ctx->codec, outIdx, false);
        outIdx = AMediaCodec_dequeueOutputBuffer(ctx->codec, &info, 0);
    }
}

// C# 调用的导出函数
extern "C" {
    // 创建编码器
    int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) {
        std::lock_guard<std::mutex> lock(g_mutex);

        if ((width & 1) != 0 || (height & 1) != 0 || width <= 0 || height <= 0) {
            LOGE("Invalid size for YUV420 encoder: %dx%d", width, height);
            return -1;
        }

        AMediaCodec* codec = AMediaCodec_createEncoderByType("video/avc");
        if (!codec) {
            LOGE("Failed to create encoder");
            return -1;
        }

        AMediaFormat* format = AMediaFormat_new();
        AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, iFrameInterval);
        // COLOR_FormatYUV420SemiPlanar = 21 (NV12 格式)
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);

        media_status_t status = AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(format);

        if (status != AMEDIA_OK) {
            LOGE("Failed to configure encoder: %d", status);
            AMediaCodec_delete(codec);
            return -1;
        }

        EncoderContext* ctx = new EncoderContext();
        ctx->codec = codec;
        ctx->muxer = nullptr;
        ctx->width = width;
        ctx->height = height;
        ctx->bitrate = bitrate;
        ctx->fps = fps;
        ctx->iFrameInterval = iFrameInterval;
        ctx->isRunning = false;
        ctx->encoderId = g_nextEncoderId++;
        ctx->trackIndex = -1;
        ctx->muxerStarted = false;
        ctx->fd = -1;
        ctx->totalBytesWritten = 0;

        g_encoders[ctx->encoderId] = ctx;
        LOGD("Created encoder %d: %dx%d@%dfps", ctx->encoderId, width, height, fps);
        return ctx->encoderId;
    }

    // 设置输出文件路径（MP4 格式）
    bool MC_SetOutputFile(int encoderId, const char* outputPath) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return false;

        EncoderContext* ctx = it->second;

        // 关闭旧的 muxer
        if (ctx->muxer) {
            if (ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                ctx->muxerStarted = false;
            }
            AMediaMuxer_delete(ctx->muxer);
            ctx->muxer = nullptr;
        }

        // 关闭旧的文件描述符
        if (ctx->fd >= 0) {
            close(ctx->fd);
            ctx->fd = -1;
        }

        ctx->trackIndex = -1;
        ctx->totalBytesWritten = 0;
        ctx->outputPath.clear();

        // 打开新文件
        if (outputPath && strlen(outputPath) > 0) {
            ctx->outputPath = outputPath;

            // 使用 open() 获取文件描述符
            ctx->fd = open(outputPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (ctx->fd < 0) {
                LOGE("Failed to open output file: %s", outputPath);
                return false;
            }

            // 创建 muxer
            ctx->muxer = AMediaMuxer_new(ctx->fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
            if (!ctx->muxer) {
                LOGE("Failed to create muxer for: %s", outputPath);
                close(ctx->fd);
                ctx->fd = -1;
                return false;
            }

            LOGD("Set output file for encoder %d: %s", encoderId, outputPath);
            return true;
        }

        return true;
    }

    void MC_DestroyEncoder(int encoderId) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return;

        EncoderContext* ctx = it->second;
        if (ctx->isRunning) {
            AMediaCodec_stop(ctx->codec);
        }

        // 停止并释放 muxer
        if (ctx->muxer) {
            if (ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                LOGD("Stopped muxer for encoder %d, total bytes: %lld",
                     encoderId, (long long)ctx->totalBytesWritten);
            }
            AMediaMuxer_delete(ctx->muxer);
        }

        // 关闭文件描述符
        if (ctx->fd >= 0) {
            close(ctx->fd);
        }

        AMediaCodec_delete(ctx->codec);
        delete ctx;
        g_encoders.erase(it);
        LOGD("Destroyed encoder %d", encoderId);
    }

    bool MC_StartEncoder(int encoderId) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return false;

        EncoderContext* ctx = it->second;
        media_status_t status = AMediaCodec_start(ctx->codec);
        if (status == AMEDIA_OK) {
            ctx->isRunning = true;
            LOGD("Started encoder %d", encoderId);
            return true;
        }
        LOGE("Failed to start encoder %d: %d", encoderId, status);
        return false;
    }

    void MC_StopEncoder(int encoderId) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return;

        EncoderContext* ctx = it->second;
        if (ctx->isRunning) {
            // 发送结束信号
            ssize_t bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
            if (bufIdx >= 0) {
                AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            }

            // 处理剩余的输出
            ProcessOutput(ctx, encoderId);

            AMediaCodec_stop(ctx->codec);
            ctx->isRunning = false;

            // 停止 muxer
            if (ctx->muxer && ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                ctx->muxerStarted = false;
                LOGD("Stopped muxer for encoder %d", encoderId);
            }

            LOGD("Stopped encoder %d", encoderId);
        }
    }

    bool MC_EncodeBuffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        if (!buffer || size <= 0) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        ssize_t bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
        if (bufIdx < 0) return false;

        size_t bufSize;
        uint8_t* buf = AMediaCodec_getInputBuffer(ctx->codec, bufIdx, &bufSize);

        // 转换 RGBA 到 NV12
        int expectedRGBASize = ctx->width * ctx->height * 4;
        if (size < expectedRGBASize) return false;
        int yuvSize = ctx->width * ctx->height * 3 / 2;
        if ((size_t)yuvSize > bufSize) return false;
        RGBAToNV12_Optimized(buffer, buf, ctx->width, ctx->height);
        media_status_t queueStatus = AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, yuvSize, timestampNs / 1000, 0);
        if (queueStatus != AMEDIA_OK) return false;

        // 处理输出并写入 MP4
        ProcessOutput(ctx, encoderId);

        return true;
    }

    // 编码一帧 RGB24 数据（相机格式）
    // 注意：此函数只处理 RGB24/RGBA 输入，不处理 NV12
    // 如果输入是 NV12，请使用 MC_EncodeNV12Buffer
    bool MC_EncodeRGB24Buffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        if (!buffer || size <= 0) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        // 调试日志：记录输入帧信息
        LOG_FRAME("RGB24 input: encoder=%d, size=%d, expected=%dx%dx3=%d, ts=%ld",
                  encoderId, size, ctx->width, ctx->height, ctx->width * ctx->height * 3, timestampNs);

        // 打印前9个字节（3个像素的RGB值）用于调试
        LOG_FRAME("RGB24 first 9 bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                  buffer[0], buffer[1], buffer[2], buffer[3], buffer[4], buffer[5],
                  buffer[6], buffer[7], buffer[8]);

        ssize_t bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
        if (bufIdx < 0) {
            LOG_FRAME("Failed to dequeue input buffer: %zd", bufIdx);
            return false;
        }

        size_t bufSize;
        uint8_t* buf = AMediaCodec_getInputBuffer(ctx->codec, bufIdx, &bufSize);

        int yuvSize = ctx->width * ctx->height * 3 / 2;
        int expectedRGBSize = ctx->width * ctx->height * 3;
        int expectedRGBASize = ctx->width * ctx->height * 4;

        // 检查输入大小是否足够
        if (size < expectedRGBSize) {
            LOGE("Input frame too small: size=%d, expected RGB=%d or RGBA=%d", size, expectedRGBSize, expectedRGBASize);
            return false;
        }

        LOG_FRAME("NV12 output: yuvSize=%d, bufSize=%zu", yuvSize, bufSize);

        if ((size_t)yuvSize > bufSize) {
            LOGE("Buffer too small: yuvSize=%d, bufSize=%zu", yuvSize, bufSize);
            return false;
        }

        // 检测输入格式：RGB24 或 RGBA
        int channels = 3;
        int srcStride = ctx->width * 3;

        // 如果大小匹配 RGBA，检查 stride
        if (size >= expectedRGBASize && (size % ctx->height) == 0) {
            int inferredStride = size / ctx->height;
            if (inferredStride >= ctx->width * 4 && (inferredStride % 4) == 0) {
                channels = 4;
                srcStride = inferredStride;
                LOG_FRAME("Detected RGBA format, stride=%d", srcStride);
            } else if (inferredStride >= ctx->width * 3) {
                srcStride = inferredStride;
                LOG_FRAME("Detected RGB24 with padding, stride=%d", srcStride);
            }
        } else if ((size % ctx->height) == 0) {
            int inferredStride = size / ctx->height;
            if (inferredStride >= ctx->width * 3) {
                srcStride = inferredStride;
                LOG_FRAME("Detected RGB24 with padding, stride=%d", srcStride);
            }
        }

        // 清零缓冲区
        memset(buf, 0, yuvSize);

        // 执行颜色转换
        if (channels == 4) {
            RGBAToNV12WithStride(buffer, buf, ctx->width, ctx->height, srcStride);
        } else if (srcStride != ctx->width * 3) {
            RGB24ToNV12WithStride(buffer, buf, ctx->width, ctx->height, srcStride);
        } else {
            RGB24ToNV12(buffer, buf, ctx->width, ctx->height);
        }

        // 打印转换后的 Y 和 UV 值用于调试
        int yPlaneSize = ctx->width * ctx->height;
        LOG_FRAME("NV12 Y plane (first 16 bytes at row 0): %02x %02x %02x %02x %02x %02x %02x %02x",
                  buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
        LOG_FRAME("NV12 UV plane (first 16 bytes at row 0, offset %d):", yPlaneSize);
        LOG_FRAME("  UV[0-7]: %02x %02x %02x %02x %02x %02x %02x %02x",
                  buf[yPlaneSize], buf[yPlaneSize+1], buf[yPlaneSize+2], buf[yPlaneSize+3],
                  buf[yPlaneSize+4], buf[yPlaneSize+5], buf[yPlaneSize+6], buf[yPlaneSize+7]);

        // 验证 UV 平面是否被写入
        int uvNonZeroCount = 0;
        for (int i = yPlaneSize; i < yuvSize && i < yPlaneSize + 100; i++) {
            if (buf[i] != 0) uvNonZeroCount++;
        }
        LOG_FRAME("UV plane non-zero count (first 100 bytes): %d", uvNonZeroCount);

        media_status_t status = AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, yuvSize, timestampNs / 1000, 0);
        LOG_FRAME("Queued input buffer: status=%d", status);
        if (status != AMEDIA_OK) {
            return false;
        }

        // 处理输出并写入 MP4
        ProcessOutput(ctx, encoderId);

        return true;
    }

    // 编码一帧 NV12 数据（PICO 等相机直接输出格式）
    // PICO 4 Ultra SetCameraFrameBufferfor4U 返回的就是 NV12 格式，无需转换
    bool MC_EncodeNV12Buffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        if (!buffer || size <= 0) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        ssize_t bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
        if (bufIdx < 0) return false;

        size_t bufSize;
        uint8_t* buf = AMediaCodec_getInputBuffer(ctx->codec, bufIdx, &bufSize);

        // 直接复制 NV12 数据，无需转换
        int yuvSize = ctx->width * ctx->height * 3 / 2;
        if ((size_t)yuvSize <= bufSize && size >= yuvSize) {
            memcpy(buf, buffer, yuvSize);
            AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, yuvSize, timestampNs / 1000, 0);
        }

        // 处理输出并写入 MP4
        ProcessOutput(ctx, encoderId);

        return true;
    }

    // 编码一帧鱼眼 RGB24 数据，支持单目/双目裁剪
    // eyeMode: 0=左眼, 1=右眼, 2=双目(保留原样)
    // 假设鱼眼帧是左右排列（双目并排）
    bool MC_EncodeFisheyeRGB24Buffer(int encoderId, uint8_t* buffer, int width, int height,
                                      long timestampNs, int eyeMode) {
        if (!buffer || width <= 0 || height <= 0) return false;
        if (eyeMode < 0 || eyeMode > 2) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        // 双目模式：直接调用普通 RGB24 编码
        if (eyeMode == 2) {
            return MC_EncodeRGB24Buffer(encoderId, buffer, width * height * 3, timestampNs);
        }

        // 单目模式：计算单目尺寸
        int eyeWidth = width / 2;
        int eyeHeight = height;
        int offsetX = (eyeMode == 0) ? 0 : eyeWidth; // 0=左眼(左半部分), 1=右眼(右半部分)

        LOG_FRAME("Fisheye crop: mode=%d, input=%dx%d, output=%dx%d, offsetX=%d",
                  eyeMode, width, height, eyeWidth, eyeHeight, offsetX);

        ssize_t bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
        if (bufIdx < 0) {
            LOG_FRAME("Failed to dequeue input buffer: %zd", bufIdx);
            return false;
        }

        size_t bufSize;
        uint8_t* buf = AMediaCodec_getInputBuffer(ctx->codec, bufIdx, &bufSize);

        int yuvSize = eyeWidth * eyeHeight * 3 / 2;
        if ((size_t)yuvSize > bufSize) {
            LOGE("Buffer too small: yuvSize=%d, bufSize=%zu", yuvSize, bufSize);
            return false;
        }

        // 清零缓冲区
        memset(buf, 0, yuvSize);

        // 裁剪并转换 RGB24 -> NV12
        int frameSize = eyeWidth * eyeHeight;
        uint8_t* yPlane = buf;
        uint8_t* uvPlane = buf + frameSize;

        for (int j = 0; j < eyeHeight; j++) {
            int srcRowOffset = j * width * 3;
            int dstYRowOffset = j * eyeWidth;
            int dstUVRowOffset = (j >> 1) * eyeWidth;

            for (int i = 0; i < eyeWidth; i++) {
                // 从源图像的偏移位置读取
                int srcIndex = srcRowOffset + (offsetX + i) * 3;

                int r = buffer[srcIndex] & 0xFF;
                int g = buffer[srcIndex + 1] & 0xFF;
                int b = buffer[srcIndex + 2] & 0xFF;

                // Y
                int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
                yPlane[dstYRowOffset + i] = ClampToByte(y);

                // UV 每 2x2 块采样一次
                if ((j & 1) == 0 && (i & 1) == 0) {
                    int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                    int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                    uvPlane[dstUVRowOffset + i] = ClampToByte(u);
                    uvPlane[dstUVRowOffset + i + 1] = ClampToByte(v);
                }
            }
        }

        LOG_FRAME("Fisheye cropped and converted to NV12");

        media_status_t status = AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, yuvSize, timestampNs / 1000, 0);
        if (status != AMEDIA_OK) {
            return false;
        }

        ProcessOutput(ctx, encoderId);
        return true;
    }

    // 获取已写入的字节数
    int64_t MC_GetTotalBytesWritten(int encoderId) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return 0;
        return it->second->totalBytesWritten;
    }

    void MC_SetOutputCallback(void* callback) {
        (void)callback;
    }

    int MC_GetQueuedFrameCount(int encoderId) {
        return 0;
    }
}
