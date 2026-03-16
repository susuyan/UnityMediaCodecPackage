using System;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;

namespace UnityMediaCodec
{
    /// <summary>
    /// 帧数据结构 - 与 Unity 相机 Frame 对应
    /// </summary>
    public struct Frame
    {
        public uint width;          // 图像宽度
        public uint height;         // 图像高度
        public ulong timestamp;     // 曝光开始时间 (纳秒, BOOTTIME)
        public uint datasize;       // 数据大小 (注意: 小写以匹配 Unity 相机 Frame)
        public IntPtr data;         // 图像数据指针 (RGB24)
        public Pose pose;           // 头部姿态 (右手坐标系: X右, Y上, Z内)
        public int status;          // 传感器状态 (1:正常, 0:异常)
    }

    /// <summary>
    /// MediaCodec 视频编码器 - Unity 端接口
    /// 支持 RGBA 输入，native 端转换为 YUV420 后编码
    /// </summary>
    public class MediaCodecEncoder : MonoBehaviour
    {
        [Header("编码设置")]
        [SerializeField] private int defaultWidth = 1920;
        [SerializeField] private int defaultHeight = 1080;
        [SerializeField] private int bitrate = 8000000;  // 8Mbps
        [SerializeField] private int fps = 30;
        [SerializeField] private int iFrameInterval = 1; // 关键帧间隔(秒)

        [Header("性能选项")]
        [SerializeField] private bool useAsyncEncoding = true;
        [SerializeField] private int encodeQueueSize = 3;

        // 原生插件接口
        #region Native Interface

        #if UNITY_ANDROID && !UNITY_EDITOR
            [DllImport("unitymediacodec")]
            private static extern int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval);

            [DllImport("unitymediacodec")]
            private static extern int MC_CreateEncoderWithOutput(int width, int height, int bitrate, int fps, int iFrameInterval, string outputPath);

            [DllImport("unitymediacodec")]
            private static extern bool MC_SetOutputFile(int encoderId, string outputPath);

            [DllImport("unitymediacodec")]
            private static extern void MC_DestroyEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern bool MC_StartEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern void MC_StopEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern bool MC_EncodeRGB24Buffer(int encoderId, IntPtr buffer, int size, long timestampNs);

            [DllImport("unitymediacodec")]
            private static extern bool MC_EncodeNV12Buffer(int encoderId, IntPtr buffer, int size, long timestampNs);

            [DllImport("unitymediacodec")]
            private static extern bool MC_EncodeFisheyeRGB24Buffer(int encoderId, IntPtr buffer, int width, int height, long timestampNs, int eyeMode);

            [DllImport("unitymediacodec")]
            private static extern long MC_GetTotalBytesWritten(int encoderId);
        #else
            private static int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) => -1;
            private static int MC_CreateEncoderWithOutput(int width, int height, int bitrate, int fps, int iFrameInterval, string outputPath) => -1;
            private static bool MC_SetOutputFile(int encoderId, string outputPath) => false;
            private static void MC_DestroyEncoder(int encoderId) { }
            private static bool MC_StartEncoder(int encoderId) => false;
            private static void MC_StopEncoder(int encoderId) { }
            private static bool MC_EncodeRGB24Buffer(int encoderId, IntPtr buffer, int size, long timestampNs) => false;
            private static bool MC_EncodeNV12Buffer(int encoderId, IntPtr buffer, int size, long timestampNs) => false;
            private static bool MC_EncodeFisheyeRGB24Buffer(int encoderId, IntPtr buffer, int width, int height, long timestampNs, int eyeMode) => false;
            private static long MC_GetTotalBytesWritten(int encoderId) => 0;
        #endif

        #endregion

        // 事件
        public event Action OnEncoderReady;
        public event Action<string> OnError;

        private int _encoderId = -1;
        private bool _isEncoding = false;
        private string _outputFilePath = "";
        private System.Collections.Concurrent.ConcurrentQueue<FrameData> _pendingFrames;
        private System.Threading.Thread _encodeThread;
        private bool _shouldStop = false;
        private long _frameIndex = 0;

        /// <summary>
        /// 帧数据结构 - 包含数据和时间戳
        /// </summary>
        private struct FrameData
        {
            public byte[] data;
            public long timestampNs;
            public bool isNV12;
        }

        public bool IsEncoding => _isEncoding;
        public int EncoderId => _encoderId;

        /// <summary>
        /// 初始化编码器
        /// </summary>
        public void Initialize(int width, int height, int bitrate, int fps)
        {
            defaultWidth = width;
            defaultHeight = height;
            this.bitrate = bitrate;
            this.fps = fps;

            Initialize();
        }

        private void Initialize()
        {
            if (Application.platform != RuntimePlatform.Android)
            {
                Debug.LogWarning("[MediaCodecEncoder] 仅在 Android 平台可用");
                return;
            }

            // 创建编码器
            _encoderId = MC_CreateEncoder(defaultWidth, defaultHeight, bitrate, fps, iFrameInterval);

            if (_encoderId < 0)
            {
                OnError?.Invoke("创建编码器失败");
                return;
            }

            // 初始化队列
            _pendingFrames = new System.Collections.Concurrent.ConcurrentQueue<FrameData>();

            Debug.Log($"[MediaCodecEncoder] 编码器创建成功: ID={_encoderId}, {defaultWidth}x{defaultHeight}@{fps}fps");
            OnEncoderReady?.Invoke();
        }

        /// <summary>
        /// 设置输出文件路径
        /// </summary>
        /// <param name="path">文件路径，支持 .h264 或 .mp4</param>
        public bool SetOutputFile(string path)
        {
            if (_encoderId < 0) return false;

            _outputFilePath = path;

            bool result = MC_SetOutputFile(_encoderId, path);
            if (result)
            {
                Debug.Log($"[MediaCodecEncoder] 设置输出文件: {path}");
            }
            else
            {
                Debug.LogError($"[MediaCodecEncoder] 设置输出文件失败: {path}");
            }
            return result;
        }

        /// <summary>
        /// 获取已写入文件的字节数
        /// </summary>
        public long GetTotalBytesWritten()
        {
            if (_encoderId < 0) return 0;
            return MC_GetTotalBytesWritten(_encoderId);
        }

        /// <summary>
        /// 开始编码
        /// </summary>
        public bool StartEncoding()
        {
            if (_encoderId < 0)
            {
                OnError?.Invoke("编码器未初始化");
                return false;
            }

            if (_isEncoding)
                return true;

            if (MC_StartEncoder(_encoderId))
            {
                _isEncoding = true;
                _shouldStop = false;
                _frameIndex = 0;

                // 启动编码线程
                if (useAsyncEncoding)
                {
                    _encodeThread = new System.Threading.Thread(EncodeThreadLoop);
                    _encodeThread.Start();
                }

                Debug.Log("[MediaCodecEncoder] 开始编码");
                return true;
            }

            return false;
        }

        /// <summary>
        /// 停止编码
        /// </summary>
        public void StopEncoding()
        {
            if (!_isEncoding)
                return;

            _shouldStop = true;
            _isEncoding = false;

            // 等待编码线程结束
            if (_encodeThread != null && _encodeThread.IsAlive)
            {
                _encodeThread.Join(1000);
                _encodeThread = null;
            }

            // 清空队列
            while (_pendingFrames?.TryDequeue(out _) == true) { }

            MC_StopEncoder(_encoderId);

            Debug.Log("[MediaCodecEncoder] 停止编码");
        }

        /// <summary>
        /// 编码一帧 - 使用 Frame 结构体 (RGB24 格式)
        /// </summary>
        public void EncodeFrame(Frame frame)
        {
            if (!_isEncoding || frame.data == IntPtr.Zero || frame.datasize == 0)
                return;

            // 验证尺寸
            if (frame.width != defaultWidth || frame.height != defaultHeight)
            {
                Debug.LogWarning($"[MediaCodecEncoder] 帧尺寸不匹配: {frame.width}x{frame.height} vs {defaultWidth}x{defaultHeight}");
                return;
            }

            long timestampNs = (long)frame.timestamp;
            int nv12Size = defaultWidth * defaultHeight * 3 / 2;
            bool isNV12 = frame.datasize == nv12Size;

            if (useAsyncEncoding)
            {
                // 异步模式：复制数据并加入队列
                if (_pendingFrames.Count < encodeQueueSize)
                {
                    byte[] dataCopy = new byte[frame.datasize];
                    Marshal.Copy(frame.data, dataCopy, 0, (int)frame.datasize);
                    _pendingFrames.Enqueue(new FrameData
                    {
                        data = dataCopy,
                        timestampNs = timestampNs,
                        isNV12 = isNV12
                    });
                }
                else
                {
                    Debug.LogWarning("[MediaCodecEncoder] 编码队列已满，丢弃帧");
                }
            }
            else
            {
                // 同步模式：直接编码
                if (isNV12)
                {
                    MC_EncodeNV12Buffer(_encoderId, frame.data, (int)frame.datasize, timestampNs);
                }
                else
                {
                    MC_EncodeRGB24Buffer(_encoderId, frame.data, (int)frame.datasize, timestampNs);
                }
            }
        }

        /// <summary>
        /// 编码一帧鱼眼 RGB24 数据，支持单目/双目裁剪
        /// </summary>
        /// <param name="frameData">帧数据指针</param>
        /// <param name="width">原始宽度（双目总宽度）</param>
        /// <param name="height">原始高度</param>
        /// <param name="timestampNs">时间戳</param>
        /// <param name="eyeMode">0=左眼, 1=右眼, 2=双目</param>
        public void EncodeFisheyeRGB24(IntPtr frameData, int width, int height, long timestampNs, int eyeMode)
        {
            if (!_isEncoding || frameData == IntPtr.Zero)
                return;

            if (eyeMode < 0 || eyeMode > 2)
            {
                Debug.LogError($"[MediaCodecEncoder] 无效的眼模式: {eyeMode}, 应为 0=左眼, 1=右眼, 2=双目");
                return;
            }

            // 单目模式下，编码器应该使用一半宽度
            int encodeWidth = (eyeMode == 2) ? width : width / 2;
            int encodeHeight = height;

            // 验证编码器尺寸
            if (encodeWidth != defaultWidth || encodeHeight != defaultHeight)
            {
                Debug.LogWarning($"[MediaCodecEncoder] 编码尺寸不匹配: 需要 {encodeWidth}x{encodeHeight}, 但编码器是 {defaultWidth}x{defaultHeight}");
                return;
            }

            MC_EncodeFisheyeRGB24Buffer(_encoderId, frameData, width, height, timestampNs, eyeMode);
        }

        /// <summary>
        /// 编码线程循环
        /// </summary>
        private void EncodeThreadLoop()
        {
            while (!_shouldStop)
            {
                if (_pendingFrames.TryDequeue(out FrameData frameData))
                {
                    GCHandle handle = GCHandle.Alloc(frameData.data, GCHandleType.Pinned);
                    try
                    {
                        if (frameData.isNV12)
                        {
                            MC_EncodeNV12Buffer(_encoderId, handle.AddrOfPinnedObject(), frameData.data.Length, frameData.timestampNs);
                        }
                        else
                        {
                            MC_EncodeRGB24Buffer(_encoderId, handle.AddrOfPinnedObject(), frameData.data.Length, frameData.timestampNs);
                        }
                    }
                    finally
                    {
                        handle.Free();
                    }
                }
                else
                {
                    System.Threading.Thread.Sleep(1);
                }
            }
        }

        /// <summary>
        /// 释放资源
        /// </summary>
        public void Release()
        {
            StopEncoding();

            if (_encoderId >= 0)
            {
                MC_DestroyEncoder(_encoderId);
                _encoderId = -1;
            }

            _pendingFrames = null;
        }

        void OnDestroy()
        {
            Release();
        }
    }
}
