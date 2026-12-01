LOCAL_PATH := $(call my-dir)

# PLAYER_BUNDLED_FFMPEG points to libraries built by scripts/build-ffmpeg.sh, they are packaged into APK
# and the player is compiled against their own headers (FFmpeg 8).
# Otherwise stub libraries are built only for linking and real ones are loaded from "webm" extension,
# the player is compiled against FFmpeg 4.3 headers from the include directory.

include $(CLEAR_VARS)
LOCAL_MODULE := avcodec
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
LOCAL_SRC_FILES := $(PLAYER_BUNDLED_FFMPEG)/$(TARGET_ARCH_ABI)/libavcodec.so
LOCAL_EXPORT_C_INCLUDES := $(PLAYER_BUNDLED_FFMPEG)/include/$(TARGET_ARCH_ABI)
include $(PREBUILT_SHARED_LIBRARY)
else
LOCAL_SRC_FILES := symbols/$(TARGET_ARCH_ABI)/libavcodec.c
LOCAL_EXPORT_C_INCLUDES := $(LOCAL_PATH)/include/$(TARGET_ARCH_ABI)
include $(BUILD_SHARED_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE := avformat
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
LOCAL_SRC_FILES := $(PLAYER_BUNDLED_FFMPEG)/$(TARGET_ARCH_ABI)/libavformat.so
LOCAL_EXPORT_C_INCLUDES := $(PLAYER_BUNDLED_FFMPEG)/include/$(TARGET_ARCH_ABI)
include $(PREBUILT_SHARED_LIBRARY)
else
LOCAL_SRC_FILES := symbols/$(TARGET_ARCH_ABI)/libavformat.c
LOCAL_EXPORT_C_INCLUDES := $(LOCAL_PATH)/include/$(TARGET_ARCH_ABI)
include $(BUILD_SHARED_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE := avutil
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
LOCAL_SRC_FILES := $(PLAYER_BUNDLED_FFMPEG)/$(TARGET_ARCH_ABI)/libavutil.so
LOCAL_EXPORT_C_INCLUDES := $(PLAYER_BUNDLED_FFMPEG)/include/$(TARGET_ARCH_ABI)
include $(PREBUILT_SHARED_LIBRARY)
else
LOCAL_SRC_FILES := symbols/$(TARGET_ARCH_ABI)/libavutil.c
LOCAL_EXPORT_C_INCLUDES := $(LOCAL_PATH)/include/$(TARGET_ARCH_ABI)
include $(BUILD_SHARED_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE := swresample
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
LOCAL_SRC_FILES := $(PLAYER_BUNDLED_FFMPEG)/$(TARGET_ARCH_ABI)/libswresample.so
LOCAL_EXPORT_C_INCLUDES := $(PLAYER_BUNDLED_FFMPEG)/include/$(TARGET_ARCH_ABI)
include $(PREBUILT_SHARED_LIBRARY)
else
LOCAL_SRC_FILES := symbols/$(TARGET_ARCH_ABI)/libswresample.c
LOCAL_EXPORT_C_INCLUDES := $(LOCAL_PATH)/include/$(TARGET_ARCH_ABI)
include $(BUILD_SHARED_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE := swscale
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
LOCAL_SRC_FILES := $(PLAYER_BUNDLED_FFMPEG)/$(TARGET_ARCH_ABI)/libswscale.so
LOCAL_EXPORT_C_INCLUDES := $(PLAYER_BUNDLED_FFMPEG)/include/$(TARGET_ARCH_ABI)
include $(PREBUILT_SHARED_LIBRARY)
else
LOCAL_SRC_FILES := symbols/$(TARGET_ARCH_ABI)/libswscale.c
LOCAL_EXPORT_C_INCLUDES := $(LOCAL_PATH)/include/$(TARGET_ARCH_ABI)
include $(BUILD_SHARED_LIBRARY)
endif
