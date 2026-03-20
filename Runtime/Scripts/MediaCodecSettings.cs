namespace UnityMediaCodec
{
    /// <summary>
    /// MediaCodec 编码器设置
    /// </summary>
    public class MediaCodecSettings
    {
        public int Width { get; set; } = 1920;
        public int Height { get; set; } = 1080;
        public int Bitrate { get; set; } = 15000000;
        public int Fps { get; set; } = 30;
        public int IFrameInterval { get; set; } = 1;
        public bool UseAsyncGPUReadback { get; set; } = true;
        public bool UseSurfaceMode { get; set; } = true;
    }
}
