LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)
LOCAL_MODULE := LooseLoader
LOCAL_SRC_FILES := LooseLoader.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH) $(LOCAL_PATH)/mod
LOCAL_LDLIBS := -llog
include $(BUILD_SHARED_LIBRARY)
