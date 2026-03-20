using System;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;

namespace UnityMediaCodec
{
    /// <summary>
    /// MediaCodecEncoder 增强版本 - 支持更多功能
    /// </summary>
    public class MediaCodecEncoderEnhanced : MonoBehaviour
    {
        [Header("编码设置")]
        [SerializeField] private int width = 1920;
        [SerializeField] private int height = 1080;
        [SerializeField] private int bitrate = 15000000;
        [SerializeField] private int fps = 30;
        [SerializeField] private int iFrameInterval = 1;

        [Header("渲染源")]
        [SerializeField] private Camera targetCamera;
        [SerializeField] private RenderTexture sourceTexture;

        [Header("性能选项")]
        [SerializeField] private bool useAsyncGPUReadback = true;
        [SerializeField] private bool useSurfaceMode = true;
        [SerializeField] private bool captureUI = false;

        // 事件
        public event Action<byte[], long, bool> OnEncodedFrame;
        public event Action OnEncoderReady;
        public event Action<string> OnError;

        private int _encoderId = -1;
        private RenderTexture _renderTexture;
        private Texture2D _readbackTexture;
        private bool _isEncoding = false;
        private long _frameIndex = 0;
        private Material _blitMaterial;

        // 原生接口
        #region Native Interface

        #if UNITY_ANDROID && !UNITY_EDITOR
            [DllImport("unitymediacodec")]
            private static extern int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval);

            [DllImport("unitymediacodec")]
            private static extern void MC_DestroyEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern bool MC_StartEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern void MC_StopEncoder(int encoderId);

            [DllImport("unitymediacodec")]
            private static extern bool MC_EncodeBuffer(int encoderId, IntPtr pixelBuffer, int size, long timestampNs);

            [DllImport("unitymediacodec")]
            private static extern void MC_SetOutputCallback(IntPtr callback);

            [DllImport("unitymediacodec")]
            private static extern bool MC_ConfigureSurface(int encoderId, IntPtr surface);
        #else
            private static int MC_CreateEncoder(int width, int height, int bitrate, int fps, int iFrameInterval) => -1;
            private static void MC_DestroyEncoder(int encoderId) { }
            private static bool MC_StartEncoder(int encoderId) => false;
            private static void MC_StopEncoder(int encoderId) { }
            private static bool MC_EncodeBuffer(int encoderId, IntPtr pixelBuffer, int size, long timestampNs) => false;
            private static void MC_SetOutputCallback(IntPtr callback) { }
            private static bool MC_ConfigureSurface(int encoderId, IntPtr surface) => false;
        #endif

        #endregion

        public bool IsEncoding => _isEncoding;
        public int EncoderId => _encoderId;

        /// <summary>
        /// 配置编码器
        /// </summary>
        public void Configure(MediaCodecSettings settings)
        {
            width = settings.Width;
            height = settings.Height;
            bitrate = settings.Bitrate;
            fps = settings.Fps;
            iFrameInterval = settings.IFrameInterval;
            useAsyncGPUReadback = settings.UseAsyncGPUReadback;
            useSurfaceMode = settings.UseSurfaceMode;
        }

        /// <summary>
        /// 设置渲染源
        /// </summary>
        public void SetSource(RenderTexture texture)
        {
            sourceTexture = texture;
        }

        /// <summary>
        /// 初始化
        /// </summary>
        public void Initialize(int w, int h, int br, int f)
        {
            width = w;
            height = h;
            bitrate = br;
            fps = f;

            if (Application.platform != RuntimePlatform.Android)
            {
                Debug.LogWarning("[MediaCodecEncoder] 仅在 Android 平台可用");
                return;
            }

            _encoderId = MC_CreateEncoder(width, height, bitrate, fps, iFrameInterval);
            if (_encoderId < 0)
            {
                OnError?.Invoke("创建编码器失败");
                return;
            }

            SetupRenderTexture();
            OnEncoderReady?.Invoke();
        }

        private void SetupRenderTexture()
        {
            _renderTexture = new RenderTexture(width, height, 24, RenderTextureFormat.ARGB32);
            _renderTexture.antiAliasing = 1;
            _renderTexture.autoGenerateMips = false;
            _renderTexture.Create();

            if (!useSurfaceMode)
            {
                _readbackTexture = new Texture2D(width, height, TextureFormat.RGBA32, false);
            }

            // 创建用于颜色空间转换的材质
            Shader shader = Shader.Find("Hidden/BlitCopy");
            if (shader != null)
            {
                _blitMaterial = new Material(shader);
            }
        }

        /// <summary>
        /// 开始编码
        /// </summary>
        public bool StartEncoding()
        {
            if (_encoderId < 0) return false;

            if (MC_StartEncoder(_encoderId))
            {
                _isEncoding = true;
                _frameIndex = 0;
                return true;
            }
            return false;
        }

        /// <summary>
        /// 停止编码
        /// </summary>
        public void StopEncoding()
        {
            _isEncoding = false;
            MC_StopEncoder(_encoderId);
        }

        /// <summary>
        /// 编码一帧
        /// </summary>
        public void EncodeFrame()
        {
            if (!_isEncoding) return;

            // 捕获画面
            CaptureFrame();

            // 编码
            if (useAsyncGPUReadback)
            {
                EncodeAsync();
            }
            else
            {
                EncodeSync();
            }
        }

        private void CaptureFrame()
        {
            RenderTexture previousRT = RenderTexture.active;

            if (targetCamera != null)
            {
                targetCamera.targetTexture = _renderTexture;
                targetCamera.Render();
                targetCamera.targetTexture = null;
            }
            else if (sourceTexture != null)
            {
                Graphics.Blit(sourceTexture, _renderTexture, _blitMaterial);
            }
            else
            {
                // 捕获屏幕
                ScreenCapture.CaptureScreenshotIntoRenderTexture(_renderTexture);
            }

            RenderTexture.active = previousRT;
        }

        private void EncodeAsync()
        {
            AsyncGPUReadback.Request(_renderTexture, 0, TextureFormat.RGBA32, request =>
            {
                if (request.hasError)
                {
                    Debug.LogError("[MediaCodecEncoder] GPU 读回失败");
                    return;
                }

                var data = request.GetData<Color32>();
                byte[] byteArray = new byte[data.Length * 4];

                // 安全复制
                for (int i = 0; i < data.Length; i++)
                {
                    Color32 c = data[i];
                    byteArray[i * 4] = c.r;
                    byteArray[i * 4 + 1] = c.g;
                    byteArray[i * 4 + 2] = c.b;
                    byteArray[i * 4 + 3] = c.a;
                }

                SendToEncoder(byteArray);
            });
        }

        private void EncodeSync()
        {
            RenderTexture.active = _renderTexture;
            _readbackTexture.ReadPixels(new Rect(0, 0, width, height), 0, 0);
            _readbackTexture.Apply();
            RenderTexture.active = null;

            byte[] pixels = _readbackTexture.GetRawTextureData();
            SendToEncoder(pixels);
        }

        private void SendToEncoder(byte[] data)
        {
            long pts = (_frameIndex * 1000000L) / fps;

            GCHandle handle = GCHandle.Alloc(data, GCHandleType.Pinned);
            try
            {
                IntPtr ptr = handle.AddrOfPinnedObject();
                MC_EncodeBuffer(_encoderId, ptr, data.Length, pts);
                _frameIndex++;
            }
            finally
            {
                handle.Free();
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

            if (_renderTexture != null)
            {
                _renderTexture.Release();
                Destroy(_renderTexture);
                _renderTexture = null;
            }

            if (_readbackTexture != null)
            {
                Destroy(_readbackTexture);
                _readbackTexture = null;
            }

            if (_blitMaterial != null)
            {
                Destroy(_blitMaterial);
                _blitMaterial = null;
            }
        }

        void OnDestroy()
        {
            Release();
        }
    }
}
