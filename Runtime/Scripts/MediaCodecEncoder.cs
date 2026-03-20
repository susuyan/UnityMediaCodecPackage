using System;
using System.Runtime.InteropServices;
using UnityEngine;

namespace UnityMediaCodec
{
    public struct Frame
    {
        public uint width;
        public uint height;
        public ulong timestamp;
        public uint datasize;
        public IntPtr data;
        public Pose pose;
        public int status;
    }

    public class MediaCodecEncoder : MonoBehaviour
    {
        [Header("编码设置")]
        [SerializeField] private int defaultWidth = 1920;
        [SerializeField] private int defaultHeight = 1080;
        [SerializeField] private int bitrate = 15000000;
        [SerializeField] private int fps = 30;
        [SerializeField] private int iFrameInterval = 1;

        #region Native Interface
        #if UNITY_ANDROID && !UNITY_EDITOR
            [DllImport("unitymediacodec")]
            private static extern int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval);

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
            private static extern long MC_GetTotalBytesWritten(int encoderId);
        #else
            private static int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) => -1;
            private static bool MC_SetOutputFile(int encoderId, string outputPath) => false;
            private static void MC_DestroyEncoder(int encoderId) { }
            private static bool MC_StartEncoder(int encoderId) => false;
            private static void MC_StopEncoder(int encoderId) { }
            private static bool MC_EncodeRGB24Buffer(int encoderId, IntPtr buffer, int size, long timestampNs) => false;
            private static bool MC_EncodeNV12Buffer(int encoderId, IntPtr buffer, int size, long timestampNs) => false;
            private static long MC_GetTotalBytesWritten(int encoderId) => 0;
        #endif
        #endregion

        public event Action OnEncoderReady;
        public event Action<string> OnError;

        private int _encoderId = -1;
        private bool _isEncoding = false;
        private string _outputFilePath = "";

        public bool IsEncoding => _isEncoding;
        public int EncoderId => _encoderId;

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

            _encoderId = MC_CreateEncoder(defaultWidth, defaultHeight, bitrate, fps, iFrameInterval);

            if (_encoderId < 0)
            {
                OnError?.Invoke("创建编码器失败");
                return;
            }

            Debug.Log($"[MediaCodecEncoder] 编码器创建成功: ID={_encoderId}, {defaultWidth}x{defaultHeight}@{fps}fps");
        }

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

        public long GetTotalBytesWritten()
        {
            if (_encoderId < 0) return 0;
            return MC_GetTotalBytesWritten(_encoderId);
        }

        public bool StartEncoding()
        {
            if (_isEncoding) return true;
            
            if (_encoderId >= 0)
            {
                if (!MC_StartEncoder(_encoderId))
                {
                    OnError?.Invoke("启动底层的编码器失败");
                    return false;
                }
            }

            _isEncoding = true;
            Debug.Log("[MediaCodecEncoder] 编码开始");
            OnEncoderReady?.Invoke();
            return true;
        }

        public void StopEncoding()
        {
            if (!_isEncoding) return;

            _isEncoding = false;
            if (_encoderId >= 0)
            {
                MC_StopEncoder(_encoderId);
            }
            Debug.Log("[MediaCodecEncoder] 停止编码");
        }

        public void EncodeFrame(Frame frame)
        {
            if (frame.data == IntPtr.Zero || frame.datasize == 0) return;

            if (_encoderId < 0)
            {
                int w = (int)frame.width;
                int h = (int)frame.height;
                _encoderId = MC_CreateEncoder(w, h, bitrate, fps, iFrameInterval);
                if (_encoderId < 0)
                {
                    OnError?.Invoke("创建编码器失败");
                    return;
                }
                defaultWidth = w;
                defaultHeight = h;
                
                if (_isEncoding)
                {
                    if (!MC_StartEncoder(_encoderId))
                    {
                        OnError?.Invoke("启动编码器失败");
                        MC_DestroyEncoder(_encoderId);
                        _encoderId = -1;
                        return;
                    }
                    OnEncoderReady?.Invoke();
                }
            }

            if (!_isEncoding) return;

            if (frame.width != defaultWidth || frame.height != defaultHeight)
            {
                return;
            }

            long timestampNs = (long)frame.timestamp;
            int rgbSize = (int)(defaultWidth * defaultHeight * 3);
            bool isNV12 = frame.datasize < rgbSize;

            if (isNV12)
            {
                MC_EncodeNV12Buffer(_encoderId, frame.data, (int)frame.datasize, timestampNs);
            }
            else
            {
                MC_EncodeRGB24Buffer(_encoderId, frame.data, (int)frame.datasize, timestampNs);
            }
        }

        public void Release()
        {
            StopEncoding();
            if (_encoderId >= 0)
            {
                MC_DestroyEncoder(_encoderId);
                _encoderId = -1;
            }
        }

        void OnDestroy()
        {
            Release();
        }
    }
}
