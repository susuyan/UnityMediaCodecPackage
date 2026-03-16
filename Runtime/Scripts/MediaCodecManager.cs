using System;
using UnityEngine;

namespace UnityMediaCodec
{
    /// <summary>
    /// MediaCodec 管理器 - 保持单例实例供 native 插件调用（如需要）
    /// </summary>
    public class MediaCodecManager : MonoBehaviour
    {
        public static MediaCodecManager Instance { get; private set; }

        void Awake()
        {
            if (Instance != null)
            {
                Destroy(gameObject);
                return;
            }

            Instance = this;
            DontDestroyOnLoad(gameObject);
            gameObject.name = "MediaCodecManager";
        }
    }
}
