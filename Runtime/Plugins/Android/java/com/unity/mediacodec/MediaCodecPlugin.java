package com.unity.mediacodec;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import com.unity3d.player.UnityPlayer;

import java.nio.ByteBuffer;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Unity MediaCodec 插件主类
 * 管理多个编码器实例，提供 Unity 调用接口
 * 支持 RGB24 输入和 Frame 结构体
 */
public class MediaCodecPlugin {
    private static final String TAG = "MediaCodecPlugin";
    private static final AtomicInteger sEncoderIdGenerator = new AtomicInteger(0);
    private static final Map<Integer, MediaCodecEncoder> sEncoders = new HashMap<>();
    private static final Map<Integer, FrameMetadata> sFrameMetadata = new HashMap<>();
    private static final Handler sMainHandler = new Handler(Looper.getMainLooper());

    // 帧元数据
    static class FrameMetadata {
        long timestampNs;
        float[] pose;
        int status;

        FrameMetadata(long timestampNs, float[] pose, int status) {
            this.timestampNs = timestampNs;
            this.pose = pose;
            this.status = status;
        }
    }

    /**
     * 创建编码器
     */
    public static int createEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) {
        try {
            MediaCodecEncoder encoder = new MediaCodecEncoder(width, height, bitrate, fps, iFrameInterval);

            if (!encoder.initialize()) {
                Log.e(TAG, "初始化编码器失败");
                return -1;
            }

            int encoderId = sEncoderIdGenerator.incrementAndGet();
            sEncoders.put(encoderId, encoder);

            Log.d(TAG, "创建编码器成功: " + encoderId);
            return encoderId;
        } catch (Exception e) {
            Log.e(TAG, "创建编码器异常", e);
            return -1;
        }
    }

    /**
     * 销毁编码器
     */
    public static void destroyEncoder(int encoderId) {
        MediaCodecEncoder encoder = sEncoders.remove(encoderId);
        if (encoder != null) {
            encoder.release();
            Log.d(TAG, "销毁编码器: " + encoderId);
        }
        sFrameMetadata.remove(encoderId);
    }

    /**
     * 开始编码
     */
    public static boolean startEncoder(int encoderId) {
        MediaCodecEncoder encoder = sEncoders.get(encoderId);
        if (encoder == null) {
            Log.e(TAG, "编码器不存在: " + encoderId);
            return false;
        }

        encoder.setOutputCallback(new MediaCodecEncoder.OutputCallback() {
            @Override
            public void onOutputBuffer(ByteBuffer data, long ptsUs, long timestampNs, boolean isKeyFrame) {
                // 发送数据到 Unity
                sendEncodedDataToUnity(encoderId, data, ptsUs, timestampNs, isKeyFrame);
            }

            @Override
            public void onError(String error) {
                sendErrorToUnity(encoderId, error);
            }
        });

        return encoder.start();
    }

    /**
     * 停止编码
     */
    public static void stopEncoder(int encoderId) {
        MediaCodecEncoder encoder = sEncoders.get(encoderId);
        if (encoder != null) {
            encoder.stop();
        }
    }

    /**
     * 编码一帧 - RGB24 输入
     * @param encoderId 编码器ID
     * @param rgbData RGB24 数据
     * @param timestampNs 时间戳 (纳秒)
     * @param pose 头部姿态 [x, y, z, rx, ry, rz, rw]
     * @param status 传感器状态
     */
    public static boolean encodeFrame(int encoderId, byte[] rgbData, long timestampNs, float[] pose, int status) {
        MediaCodecEncoder encoder = sEncoders.get(encoderId);
        if (encoder == null) {
            Log.e(TAG, "编码器不存在: " + encoderId);
            return false;
        }

        // 保存帧元数据
        sFrameMetadata.put(encoderId, new FrameMetadata(timestampNs, pose, status));

        // 编码帧
        encoder.encodeRGB24Frame(rgbData, timestampNs, pose, status);
        return true;
    }

    /**
     * 获取队列中的帧数
     */
    public static int getQueuedFrameCount(int encoderId) {
        // 这里可以实现队列统计
        return 0;
    }

    /**
     * 发送编码数据到 Unity
     */
    private static void sendEncodedDataToUnity(int encoderId, ByteBuffer data,
                                                long ptsUs, long timestampNs, boolean isKeyFrame) {
        // 转换为 Base64
        byte[] bytes = new byte[data.remaining()];
        data.get(bytes);

        String base64 = android.util.Base64.encodeToString(bytes, android.util.Base64.NO_WRAP);

        // 获取对应的帧元数据
        FrameMetadata metadata = sFrameMetadata.get(encoderId);
        long originalTimestampNs = (metadata != null) ? metadata.timestampNs : timestampNs;

        // 构建消息: encoderId|pts|timestampNs|isKeyFrame|base64Data
        String message = String.format("%d|%d|%d|%b|%s",
                encoderId, ptsUs, originalTimestampNs, isKeyFrame, base64);

        // 调用 Unity
        UnityPlayer.UnitySendMessage("MediaCodecManager", "OnEncodedDataFromNative", message);
    }

    /**
     * 发送错误到 Unity
     */
    private static void sendErrorToUnity(int encoderId, String error) {
        String message = encoderId + "|" + error;
        UnityPlayer.UnitySendMessage("MediaCodecManager", "OnEncoderError", message);
    }

    /**
     * Native 回调 - 编码数据输出
     */
    public static native void nativeOnEncodedData(int encoderId, byte[] data, long pts,
                                                   long timestampNs, boolean isKeyFrame);
}
