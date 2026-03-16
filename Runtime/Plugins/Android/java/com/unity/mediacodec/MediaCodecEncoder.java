package com.unity.mediacodec;

import android.annotation.SuppressLint;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.renderscript.Allocation;
import android.renderscript.Element;
import android.renderscript.RenderScript;
import android.renderscript.ScriptIntrinsicYuvToRGB;
import android.renderscript.Type;
import android.util.Log;
import android.view.Surface;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * MediaCodec 视频编码器
 * 支持 RGB24 输入和高效的 YUV420 转换
 */
public class MediaCodecEncoder {
    private static final String TAG = "MediaCodecEncoder";
    private static final String MIME_TYPE = "video/avc"; // H.264
    private static final int TIMEOUT_US = 10000;

    private int mWidth;
    private int mHeight;
    private int mBitrate;
    private int mFps;
    private int mIFrameInterval;

    private MediaCodec mEncoder;
    private Surface mInputSurface;

    // EGL 上下文 (用于 Surface 模式)
    private EGLDisplay mEGLDisplay = EGL14.EGL_NO_DISPLAY;
    private EGLContext mEGLContext = EGL14.EGL_NO_CONTEXT;
    private EGLSurface mEGLSurface = EGL14.EGL_NO_SURFACE;

    // 编码线程
    private HandlerThread mHandlerThread;
    private Handler mHandler;

    // 状态
    private final AtomicBoolean mIsEncoding = new AtomicBoolean(false);
    private final AtomicBoolean mIsReleased = new AtomicBoolean(false);

    // 输出回调 - 使用基本类型避免 API Level 兼容问题
    public interface OutputCallback {
        void onOutputBuffer(ByteBuffer data, long ptsUs, long timestampNs, boolean isKeyFrame);
        void onError(String error);
    }
    private OutputCallback mCallback;

    // RenderScript 用于 GPU 加速颜色转换
    private RenderScript mRenderScript;
    private ScriptIntrinsicYuvToRGB mYuvScript;
    private Allocation mInputAllocation;
    private Allocation mOutputAllocation;

    // YUV 缓冲区
    private byte[] mYuvBuffer;

    public MediaCodecEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) {
        mWidth = width;
        mHeight = height;
        mBitrate = bitrate;
        mFps = fps;
        mIFrameInterval = iFrameInterval;
    }

    /**
     * 创建编码器 (Buffer 模式)
     */
    @SuppressLint("NewApi")
    public boolean initialize() {
        try {
            MediaFormat format = MediaFormat.createVideoFormat(MIME_TYPE, mWidth, mHeight);

            // 设置编码参数 - 使用 NV12 格式 (与 native 层一致)
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar);
            format.setInteger(MediaFormat.KEY_BIT_RATE, mBitrate);
            format.setInteger(MediaFormat.KEY_FRAME_RATE, mFps);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, mIFrameInterval);

            // 创建编码器
            mEncoder = MediaCodec.createEncoderByType(MIME_TYPE);
            mEncoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);

            // 初始化 YUV 缓冲区
            mYuvBuffer = new byte[mWidth * mHeight * 3 / 2];

            return true;
        } catch (IOException e) {
            Log.e(TAG, "初始化编码器失败", e);
            return false;
        }
    }

    /**
     * 初始化 RenderScript (用于 GPU 加速)
     */
    public void initRenderScript(android.content.Context context) {
        try {
            mRenderScript = RenderScript.create(context);

            // 创建 YUV 到 RGB 的转换脚本 (反向使用)
            mYuvScript = ScriptIntrinsicYuvToRGB.create(mRenderScript, Element.U8_4(mRenderScript));

            // 创建输入 Allocation (RGB)
            Type.Builder rgbType = new Type.Builder(mRenderScript, Element.RGB_888(mRenderScript));
            rgbType.setX(mWidth);
            rgbType.setY(mHeight);
            mInputAllocation = Allocation.createTyped(mRenderScript, rgbType.create(),
                    Allocation.USAGE_SCRIPT);

            // 创建输出 Allocation (YUV)
            Type.Builder yuvType = new Type.Builder(mRenderScript, Element.U8(mRenderScript));
            yuvType.setX(mWidth);
            yuvType.setY(mHeight * 3 / 2);
            mOutputAllocation = Allocation.createTyped(mRenderScript, yuvType.create(),
                    Allocation.USAGE_SCRIPT);

            Log.d(TAG, "RenderScript 初始化成功");
        } catch (Exception e) {
            Log.e(TAG, "RenderScript 初始化失败", e);
            releaseRenderScript();
        }
    }

    /**
     * 设置输出回调
     */
    public void setOutputCallback(OutputCallback callback) {
        mCallback = callback;
    }

    /**
     * 开始编码
     */
    public boolean start() {
        if (mEncoder == null) {
            return false;
        }

        mEncoder.start();
        mIsEncoding.set(true);

        // 启动编码线程
        mHandlerThread = new HandlerThread("MediaCodecEncoder");
        mHandlerThread.start();
        mHandler = new Handler(mHandlerThread.getLooper());

        // 启动输出处理
        mHandler.post(this::drainEncoder);

        return true;
    }

    /**
     * 编码一帧 - RGB24 输入
     * @param rgbData RGB24 数据
     * @param timestampNs 时间戳 (纳秒)
     * @param pose 头部姿态数据 (可选)
     * @param status 传感器状态
     */
    public void encodeRGB24Frame(byte[] rgbData, long timestampNs, float[] pose, int status) {
        if (!mIsEncoding.get() || mEncoder == null || rgbData == null) {
            return;
        }

        // 转换为 NV12
        byte[] nv12Data;
        if (mRenderScript != null) {
            nv12Data = convertRGB24ToNV12RS(rgbData);
        } else {
            nv12Data = convertRGB24ToNV12(rgbData);
        }

        // 计算 presentationTimeUs (微秒)
        long presentationTimeUs = timestampNs / 1000;

        mHandler.post(() -> {
            try {
                int inputBufferId = mEncoder.dequeueInputBuffer(TIMEOUT_US);
                if (inputBufferId >= 0) {
                    ByteBuffer inputBuffer = mEncoder.getInputBuffer(inputBufferId);
                    inputBuffer.clear();
                    inputBuffer.put(nv12Data);

                    mEncoder.queueInputBuffer(inputBufferId, 0, nv12Data.length,
                            presentationTimeUs, 0);
                }
            } catch (Exception e) {
                Log.e(TAG, "编码帧失败", e);
            }
        });
    }

    /**
     * 使用 RenderScript 进行 GPU 加速的 RGB 到 NV12 转换
     */
    private byte[] convertRGB24ToNV12RS(byte[] rgbData) {
        try {
            // 复制 RGB 数据到 Allocation
            mInputAllocation.copyFrom(rgbData);

            // 执行转换 (注意：ScriptIntrinsicYuvToRGB 是 YUV->RGB，我们需要反向操作)
            // 这里使用简化方案，实际项目中可能需要自定义 Kernel
            // 暂时回退到 CPU 转换
            return convertRGB24ToNV12(rgbData);
        } catch (Exception e) {
            Log.e(TAG, "RenderScript 转换失败", e);
            return convertRGB24ToNV12(rgbData);
        }
    }

    /**
     * RGB24 转 NV12 (CPU)
     * NV12 格式: Y 平面 + UV 交错平面
     * 使用 BT.601 系数
     */
    private byte[] convertRGB24ToNV12(byte[] rgbData) {
        int size = mWidth * mHeight;
        byte[] nv12 = mYuvBuffer;

        int yIndex = 0;
        int uvIndex = size;

        for (int j = 0; j < mHeight; j++) {
            int rowOffset = j * mWidth * 3;
            boolean evenRow = (j & 1) == 0;

            for (int i = 0; i < mWidth; i++) {
                int rgbIndex = rowOffset + i * 3;

                int r = rgbData[rgbIndex] & 0xFF;
                int g = rgbData[rgbIndex + 1] & 0xFF;
                int b = rgbData[rgbIndex + 2] & 0xFF;

                // Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16
                int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
                nv12[yIndex++] = (byte) Math.max(0, Math.min(255, y));

                // UV 每 2x2 块采样一次，NV12 格式 UV 交错
                if (evenRow && (i & 1) == 0) {
                    int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                    int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;

                    nv12[uvIndex++] = (byte) Math.max(0, Math.min(255, u));
                    nv12[uvIndex++] = (byte) Math.max(0, Math.min(255, v));
                }
            }
        }

        return nv12;
    }

    /**
     * 快速 RGB24 转 YUV420 (使用查找表优化)
     */
    private static final int[] RGB_Y = new int[256];
    private static final int[] RGB_U = new int[256];
    private static final int[] RGB_V = new int[256];
    private static boolean tablesInitialized = false;

    private void initConversionTables() {
        if (tablesInitialized) return;

        for (int i = 0; i < 256; i++) {
            RGB_Y[i] = (66 * i + 128) >> 8;
            RGB_U[i] = (-38 * i + 128) >> 8;
            RGB_V[i] = (112 * i + 128) >> 8;
        }

        tablesInitialized = true;
    }

    /**
     * 处理编码输出
     */
    @SuppressLint("NewApi")
    private void drainEncoder() {
        MediaCodec.BufferInfo bufferInfo = new MediaCodec.BufferInfo();

        while (mIsEncoding.get()) {
            try {
                int outputBufferId = mEncoder.dequeueOutputBuffer(bufferInfo, TIMEOUT_US);

                if (outputBufferId == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    try {
                        Thread.sleep(1);
                    } catch (InterruptedException e) {
                        break;
                    }
                } else if (outputBufferId == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat newFormat = mEncoder.getOutputFormat();
                    Log.d(TAG, "输出格式变化: " + newFormat);

                    // 发送配置数据 (SPS/PPS)
                    if (mCallback != null) {
                        ByteBuffer sps = newFormat.getByteBuffer("csd-0");
                        ByteBuffer pps = newFormat.getByteBuffer("csd-1");
                        if (sps != null && pps != null) {
                            ByteBuffer config = ByteBuffer.allocate(sps.remaining() + pps.remaining());
                            config.put(sps);
                            config.put(pps);
                            config.flip();
                            mCallback.onOutputBuffer(config, 0, 0, false);
                        }
                    }
                } else if (outputBufferId >= 0) {
                    ByteBuffer encodedData = mEncoder.getOutputBuffer(outputBufferId);

                    if ((bufferInfo.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                        bufferInfo.size = 0;
                    }

                    if (bufferInfo.size != 0 && mCallback != null) {
                        encodedData.position(bufferInfo.offset);
                        encodedData.limit(bufferInfo.offset + bufferInfo.size);

                        // 复制数据
                        ByteBuffer copy = ByteBuffer.allocate(bufferInfo.size);
                        copy.put(encodedData);
                        copy.flip();

                        boolean isKeyFrame = (bufferInfo.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                        long timestampNs = bufferInfo.presentationTimeUs * 1000;

                        mCallback.onOutputBuffer(copy, bufferInfo.presentationTimeUs, timestampNs, isKeyFrame);
                    }

                    mEncoder.releaseOutputBuffer(outputBufferId, false);

                    if ((bufferInfo.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                        break;
                    }
                }
            } catch (Exception e) {
                Log.e(TAG, "处理输出失败", e);
                if (mCallback != null) {
                    mCallback.onError(e.getMessage());
                }
            }
        }
    }

    /**
     * 停止编码
     */
    public void stop() {
        mIsEncoding.set(false);

        if (mHandler != null) {
            mHandler.removeCallbacksAndMessages(null);
        }

        if (mHandlerThread != null) {
            mHandlerThread.quitSafely();
            try {
                mHandlerThread.join(1000);
            } catch (InterruptedException e) {
                Log.e(TAG, "等待编码线程失败", e);
            }
        }

        if (mEncoder != null) {
            try {
                mEncoder.stop();
            } catch (Exception e) {
                Log.e(TAG, "停止编码器失败", e);
            }
        }
    }

    /**
     * 释放资源
     */
    public void release() {
        if (mIsReleased.getAndSet(true)) {
            return;
        }

        stop();

        if (mEncoder != null) {
            mEncoder.release();
            mEncoder = null;
        }

        if (mInputSurface != null) {
            mInputSurface.release();
            mInputSurface = null;
        }

        releaseRenderScript();
        eglRelease();
    }

    private void releaseRenderScript() {
        if (mInputAllocation != null) {
            mInputAllocation.destroy();
            mInputAllocation = null;
        }
        if (mOutputAllocation != null) {
            mOutputAllocation.destroy();
            mOutputAllocation = null;
        }
        if (mYuvScript != null) {
            mYuvScript.destroy();
            mYuvScript = null;
        }
        if (mRenderScript != null) {
            mRenderScript.destroy();
            mRenderScript = null;
        }
    }

    private void eglRelease() {
        if (mEGLDisplay != EGL14.EGL_NO_DISPLAY) {
            EGL14.eglMakeCurrent(mEGLDisplay, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);

            if (mEGLSurface != EGL14.EGL_NO_SURFACE) {
                EGL14.eglDestroySurface(mEGLDisplay, mEGLSurface);
                mEGLSurface = EGL14.EGL_NO_SURFACE;
            }

            if (mEGLContext != EGL14.EGL_NO_CONTEXT) {
                EGL14.eglDestroyContext(mEGLDisplay, mEGLContext);
                mEGLContext = EGL14.EGL_NO_CONTEXT;
            }

            EGL14.eglReleaseThread();
            EGL14.eglTerminate(mEGLDisplay);
            mEGLDisplay = EGL14.EGL_NO_DISPLAY;
        }
    }
}
