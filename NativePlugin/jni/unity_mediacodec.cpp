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
#include <thread>
#include <condition_variable>

#define LOG_TAG "UnityMediaCodec"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

#define LOG_FRAME(...) __android_log_print(ANDROID_LOG_INFO, "FrameConvert", __VA_ARGS__)

struct FrameData {
    std::vector<uint8_t> data;
    int size;
    long timestampNs;
    bool isNV12;
    int srcStride;
    int channels;
    int srcYStride;
    int srcUVStride;
};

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

    // 编码器实际的 stride 和 slice height（硬件对齐后的值）
    int stride;       
    int sliceHeight;  

    // 文件输出
    std::string outputPath;
    int fd;
    int64_t totalBytesWritten;

    // Async encoding
    std::thread* encodeThread;
    std::vector<FrameData> ringBuffer;
    int readIdx;
    int writeIdx;
    int queueCount;
    int maxQueueSize;
    std::mutex queueMutex;
    std::condition_variable queueCond;
    bool isThreadRunning;
};

static std::map<int, EncoderContext*> g_encoders;
static std::mutex g_mutex;
static int g_nextEncoderId = 1;

static inline uint8_t ClampToByte(int value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

static void RGBToNV12Aligned(const uint8_t* src, uint8_t* nv12, int width, int height,
                              int srcStride, int srcChannels,
                              int dstYStride, int dstSliceHeight) {
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + dstYStride * dstSliceHeight;

    for (int j = 0; j < height; j++) {
        int rowOffset = j * srcStride;
        int yRowOffset = j * dstYStride;
        int uvRowOffset = (j >> 1) * dstYStride;

        for (int i = 0; i < width; i++) {
            int srcIndex = rowOffset + i * srcChannels;

            int r = src[srcIndex] & 0xFF;
            int g = src[srcIndex + 1] & 0xFF;
            int b = src[srcIndex + 2] & 0xFF;

            int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yPlane[yRowOffset + i] = ClampToByte(y);

            if ((j & 1) == 0 && (i & 1) == 0) {
                int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                uvPlane[uvRowOffset + i] = ClampToByte(u);
                uvPlane[uvRowOffset + i + 1] = ClampToByte(v);
            }
        }
    }
}

static void ProcessOutputEOS(EncoderContext* ctx) {
    bool sawEOS = false;
    int retries = 50; 
    while (!sawEOS && retries > 0) {
        AMediaCodecBufferInfo info;
        ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(ctx->codec, &info, 10000);
        if (outIdx >= 0) {
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
                sawEOS = true;
                LOGD("Received EOS from encoder output");
            }
            if (info.size > 0 && ctx->muxerStarted) {
                uint8_t* outBuf = AMediaCodec_getOutputBuffer(ctx->codec, outIdx, nullptr);
                AMediaMuxer_writeSampleData(ctx->muxer, ctx->trackIndex, outBuf + info.offset, &info);
                ctx->totalBytesWritten += info.size;
            }
            AMediaCodec_releaseOutputBuffer(ctx->codec, outIdx, false);
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            LOGD("Output format changed in EOS phase");
        } else {
            retries--;
        }
    }
}

static void ProcessOutput(EncoderContext* ctx, int encoderId) {
    AMediaCodecBufferInfo info;
    ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(ctx->codec, &info, 0);
    while (outIdx >= 0) {
        size_t outSize;
        uint8_t* outBuf = AMediaCodec_getOutputBuffer(ctx->codec, outIdx, &outSize);

        if (outBuf && info.size > 0) {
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

static void EncoderThreadFunc(EncoderContext* ctx) {
    LOGD("Encoder thread started for %d", ctx->encoderId);
    while (true) {
        std::unique_lock<std::mutex> lock(ctx->queueMutex);
        ctx->queueCond.wait(lock, [ctx] { return ctx->queueCount > 0 || !ctx->isThreadRunning; });
        
        if (!ctx->isThreadRunning && ctx->queueCount == 0) {
            break; 
        }
        
        int currentReadIdx = ctx->readIdx;
        lock.unlock(); 
        
        FrameData& fd = ctx->ringBuffer[currentReadIdx];
        
        ssize_t bufIdx = -1;
        int retries = 5;
        while (bufIdx < 0 && retries > 0 && ctx->isRunning) {
            bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
            if (bufIdx < 0) {
                ProcessOutput(ctx, ctx->encoderId);
                retries--;
            }
        }
        
        if (bufIdx >= 0) {
            size_t bufSize;
            uint8_t* buf = AMediaCodec_getInputBuffer(ctx->codec, bufIdx, &bufSize);
            
            int yuvSize = ctx->stride * ctx->sliceHeight * 3 / 2;
            if (yuvSize <= bufSize) {
                memset(buf, 0, yuvSize);
                
                if (fd.isNV12) {
                    const uint8_t* srcY = fd.data.data();
                    uint8_t* dstY = buf;
                    for (int row = 0; row < ctx->height; row++) {
                        memcpy(dstY, srcY, ctx->width);
                        srcY += fd.srcYStride;
                        dstY += ctx->stride;
                    }
                    const uint8_t* srcUV = fd.data.data() + fd.srcYStride * ctx->height;
                    uint8_t* dstUV = buf + ctx->stride * ctx->sliceHeight;
                    for (int row = 0; row < ctx->height / 2; row++) {
                        memcpy(dstUV, srcUV, ctx->width);
                        srcUV += fd.srcUVStride;
                        dstUV += ctx->stride;
                    }
                } else {
                    RGBToNV12Aligned(fd.data.data(), buf, ctx->width, ctx->height,
                                     fd.srcStride, fd.channels,
                                     ctx->stride, ctx->sliceHeight);
                }
                
                AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, yuvSize, fd.timestampNs / 1000, 0);
            } else {
                LOGE("Encoder buffer too small in thread: need %d", yuvSize);
            }
        } else {
             LOGW("Timeout dequeuing input buffer in thread, dropping frame!");
        }
        
        ProcessOutput(ctx, ctx->encoderId);
        
        lock.lock();
        ctx->readIdx = (ctx->readIdx + 1) % ctx->maxQueueSize;
        ctx->queueCount--;
        ctx->queueCond.notify_all(); 
    }
    
    // Flush EOS
    if (ctx->isRunning) {
        ssize_t bufIdx = -1;
        int retries = 20;
        while (bufIdx < 0 && retries > 0) {
            bufIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 10000);
            retries--;
        }
        if (bufIdx >= 0) {
            AMediaCodec_queueInputBuffer(ctx->codec, bufIdx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            ProcessOutputEOS(ctx);
        } else {
            LOGE("Failed to send EOS to codec, timeout waiting for input buffer");
        }
    }
    LOGD("Encoder thread exited for %d", ctx->encoderId);
}

extern "C" {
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
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);  // NV12
        AMediaFormat_setInt32(format, "profile", 8);    // AVCProfileHigh
        AMediaFormat_setInt32(format, "level", 2048);   // AVCLevel40

        media_status_t status = AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(format);

        if (status != AMEDIA_OK) {
            LOGD("High Profile not supported (status=%d), falling back to default profile", status);
            AMediaCodec_delete(codec);

            codec = AMediaCodec_createEncoderByType("video/avc");
            if (!codec) {
                LOGE("Failed to create encoder on fallback");
                return -1;
            }

            format = AMediaFormat_new();
            AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, iFrameInterval);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);

            status = AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
            AMediaFormat_delete(format);

            if (status != AMEDIA_OK) {
                LOGE("Failed to configure encoder even with default profile: %d", status);
                AMediaCodec_delete(codec);
                return -1;
            }
            LOGD("Encoder configured with default profile");
        } else {
            LOGD("Encoder configured with High Profile");
        }

        EncoderContext* ctx = new EncoderContext();
        ctx->codec = codec;
        ctx->muxer = nullptr;
        ctx->width = width;
        ctx->height = height;
        ctx->stride = width;        
        ctx->sliceHeight = height;  
        ctx->bitrate = bitrate;
        ctx->fps = fps;
        ctx->iFrameInterval = iFrameInterval;
        ctx->isRunning = false;
        ctx->encoderId = g_nextEncoderId++;
        ctx->trackIndex = -1;
        ctx->muxerStarted = false;
        ctx->fd = -1;
        ctx->totalBytesWritten = 0;

        ctx->encodeThread = nullptr;

        g_encoders[ctx->encoderId] = ctx;
        LOGD("Created encoder %d: %dx%d@%dfps", ctx->encoderId, width, height, fps);
        return ctx->encoderId;
    }

    bool MC_SetOutputFile(int encoderId, const char* outputPath) {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end()) return false;

        EncoderContext* ctx = it->second;

        if (ctx->muxer) {
            if (ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                ctx->muxerStarted = false;
            }
            AMediaMuxer_delete(ctx->muxer);
            ctx->muxer = nullptr;
        }

        if (ctx->fd >= 0) {
            close(ctx->fd);
            ctx->fd = -1;
        }

        ctx->trackIndex = -1;
        ctx->totalBytesWritten = 0;
        ctx->outputPath.clear();

        if (outputPath && strlen(outputPath) > 0) {
            ctx->outputPath = outputPath;

            ctx->fd = open(outputPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (ctx->fd < 0) {
                LOGE("Failed to open output file: %s", outputPath);
                return false;
            }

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
            {
                std::lock_guard<std::mutex> qlock(ctx->queueMutex);
                ctx->isThreadRunning = false;
                ctx->queueCond.notify_all();
            }
            if (ctx->encodeThread && ctx->encodeThread->joinable()) {
                ctx->encodeThread->join();
                delete ctx->encodeThread;
                ctx->encodeThread = nullptr;
            }
            AMediaCodec_stop(ctx->codec);
        }

        if (ctx->muxer) {
            if (ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                LOGD("Stopped muxer for encoder %d, total bytes: %lld",
                     encoderId, (long long)ctx->totalBytesWritten);
            }
            AMediaMuxer_delete(ctx->muxer);
        }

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
        if (ctx->isRunning) return true;

        media_status_t status = AMediaCodec_start(ctx->codec);
        if (status == AMEDIA_OK) {
            ctx->isRunning = true;

            AMediaFormat* inputFormat = AMediaCodec_getInputFormat(ctx->codec);
            if (inputFormat) {
                int32_t stride = 0, sliceHeight = 0;
                if (AMediaFormat_getInt32(inputFormat, "stride", &stride) && stride > 0) {
                    ctx->stride = stride;
                }
                if (AMediaFormat_getInt32(inputFormat, "slice-height", &sliceHeight) && sliceHeight > 0) {
                    ctx->sliceHeight = sliceHeight;
                }
                LOGD("Encoder %d actual stride=%d (width=%d), sliceHeight=%d (height=%d)",
                     encoderId, ctx->stride, ctx->width, ctx->sliceHeight, ctx->height);
                AMediaFormat_delete(inputFormat);
            }

            ctx->maxQueueSize = 5;
            ctx->ringBuffer.resize(ctx->maxQueueSize);
            ctx->readIdx = 0;
            ctx->writeIdx = 0;
            ctx->queueCount = 0;
            ctx->isThreadRunning = true;
            ctx->encodeThread = new std::thread(EncoderThreadFunc, ctx);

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
            {
                std::lock_guard<std::mutex> qlock(ctx->queueMutex);
                ctx->isThreadRunning = false;
                ctx->queueCond.notify_all();
            }
            if (ctx->encodeThread && ctx->encodeThread->joinable()) {
                ctx->encodeThread->join();
                delete ctx->encodeThread;
                ctx->encodeThread = nullptr;
            }
            
            AMediaCodec_stop(ctx->codec);
            ctx->isRunning = false;

            if (ctx->muxer && ctx->muxerStarted) {
                AMediaMuxer_stop(ctx->muxer);
                ctx->muxerStarted = false;
                LOGD("Stopped muxer for encoder %d", encoderId);
            }

            LOGD("Stopped encoder %d", encoderId);
        }
    }



    bool MC_EncodeRGB24Buffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        if (!buffer || size <= 0) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        int expectedRGBSize = ctx->width * ctx->height * 3;
        int expectedRGBASize = ctx->width * ctx->height * 4;

        if (size < expectedRGBSize) {
            LOGE("Input frame too small: size=%d", size);
            return false;
        }

        int channels = 3;
        int srcStride = ctx->width * 3;

        if (size >= expectedRGBASize) {
            channels = 4;
            srcStride = ctx->width * 4;
            if ((size % ctx->height) == 0) {
                int inferredStride = size / ctx->height;
                if (inferredStride >= ctx->width * 4) {
                    srcStride = inferredStride;
                }
            }
        } else if ((size % ctx->height) == 0) {
            int inferredStride = size / ctx->height;
            if (inferredStride >= ctx->width * 3) {
                srcStride = inferredStride;
            }
        }

        {
            std::unique_lock<std::mutex> qlock(ctx->queueMutex);
            if (ctx->queueCount >= ctx->maxQueueSize) {
                LOGW("Queue full, dropping RGB frame");
                return false;
            }
            
            auto& fd = ctx->ringBuffer[ctx->writeIdx];
            if (fd.data.size() < size) fd.data.resize(size);
            memcpy(fd.data.data(), buffer, size);
            
            fd.size = size;
            fd.timestampNs = timestampNs;
            fd.isNV12 = false;
            fd.srcStride = srcStride;
            fd.channels = channels;
            
            ctx->writeIdx = (ctx->writeIdx + 1) % ctx->maxQueueSize;
            ctx->queueCount++;
            ctx->queueCond.notify_all();
        }

        return true;
    }

    bool MC_EncodeNV12Buffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        if (!buffer || size <= 0) return false;

        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return false;

        EncoderContext* ctx = it->second;

        int expectedNV12Size = ctx->width * ctx->height * 3 / 2;

        int srcYStride = ctx->width;
        int srcUVStride = ctx->width;

        if (size > expectedNV12Size) {
            int totalRows = ctx->height + ctx->height / 2;
            if ((size % totalRows) == 0) {
                srcYStride = size / totalRows;
                srcUVStride = srcYStride;
            }
        } else if (size < expectedNV12Size) {
            LOGE("NV12 buffer too small: size=%d", size);
            return false;
        }

        {
            std::unique_lock<std::mutex> qlock(ctx->queueMutex);
            if (ctx->queueCount >= ctx->maxQueueSize) {
                LOGW("Queue full, dropping NV12 frame");
                return false;
            }
            
            auto& fd = ctx->ringBuffer[ctx->writeIdx];
            if (fd.data.size() < size) fd.data.resize(size);
            memcpy(fd.data.data(), buffer, size);
            
            fd.size = size;
            fd.timestampNs = timestampNs;
            fd.isNV12 = true;
            fd.srcYStride = srcYStride;
            fd.srcUVStride = srcUVStride;
            
            ctx->writeIdx = (ctx->writeIdx + 1) % ctx->maxQueueSize;
            ctx->queueCount++;
            ctx->queueCond.notify_all();
        }

        return true;
    }

    bool MC_EncodeBuffer(int encoderId, uint8_t* buffer, int size, long timestampNs) {
        return MC_EncodeRGB24Buffer(encoderId, buffer, size, timestampNs);
    }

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
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_encoders.find(encoderId);
        if (it == g_encoders.end() || !it->second->isRunning) return 0;
        
        std::lock_guard<std::mutex> qlock(it->second->queueMutex);
        return it->second->queueCount;
    }
}
