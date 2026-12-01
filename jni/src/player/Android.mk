LOCAL_PATH := $(call my-dir)

LOCAL_PATH_SRC_PLAYER := $(LOCAL_PATH)
include $(LOCAL_PATH_SRC_PLAYER)/ffmpeg/Android.mk
ifeq ($(PLAYER_BUNDLED_FFMPEG),)
include $(LOCAL_PATH_SRC_PLAYER)/yuv/Android.mk
endif
LOCAL_PATH := $(LOCAL_PATH_SRC_PLAYER)

include $(CLEAR_VARS)
LOCAL_MODULE := player
LOCAL_SRC_FILES := native.c player.c util.c
LOCAL_CFLAGS += -std=c99 -Wall -Wextra -Wpedantic
LOCAL_LDFLAGS += -Wl,--build-id=none
LOCAL_LDLIBS += -landroid -lOpenSLES -llog -ldl
ifeq ($(notdir $(realpath $(dir $(NDK_OUT)))),ndebug)
LOCAL_CFLAGS += -DDEBUG_VERBOSE
endif
# No -Werror here: the player code is verified with GCC -Wall -Wextra -Wpedantic -Werror,
# NDK clang has its own set of warnings and must not break a release build because of them.
ifneq ($(PLAYER_BUNDLED_FFMPEG),)
# Bundled build has no libyuv, frames are converted with libswscale
LOCAL_CFLAGS += -DPLAYER_NO_LIBYUV
LOCAL_SHARED_LIBRARIES := avcodec avformat avutil swresample swscale
else
LOCAL_SHARED_LIBRARIES := avcodec avformat avutil swresample swscale yuv
endif
include $(BUILD_SHARED_LIBRARY)
