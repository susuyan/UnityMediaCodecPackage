LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE    := unitymediacodec
LOCAL_SRC_FILES := unity_mediacodec.cpp
LOCAL_LDLIBS    := -llog -landroid -lmediandk
LOCAL_CFLAGS    := -O3 -fPIC

include $(BUILD_SHARED_LIBRARY)
