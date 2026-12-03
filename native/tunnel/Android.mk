TOP_PATH := $(call my-dir)

ifeq ($(filter $(modules-get-list),yaml),)
    include $(TOP_PATH)/third-part/yaml/Android.mk
endif
ifeq ($(filter $(modules-get-list),lwip),)
    include $(TOP_PATH)/third-part/lwip/Android.mk
endif
ifeq ($(filter $(modules-get-list),hev-task-system),)
    include $(TOP_PATH)/third-part/hev-task-system/Android.mk
endif

LOCAL_PATH = $(TOP_PATH)
SRCDIR := $(LOCAL_PATH)/src

CUSTOM_SRCS := \
	src/eth-bridge.c \
	src/eth-speedtest.c \
	src/r8152-usb.c \
	src/hev-jni.c \
	src/hev-socks5-session.c

COMMON_C_INCLUDES := \
	$(LOCAL_PATH)/src \
	$(LOCAL_PATH)/src/misc \
	$(LOCAL_PATH)/src/core/include \
	$(LOCAL_PATH)/third-part/yaml/include \
	$(LOCAL_PATH)/third-part/lwip/src/include \
	$(LOCAL_PATH)/third-part/lwip/src/ports/include \
	$(LOCAL_PATH)/third-part/hev-task-system/include

include $(CLEAR_VARS)
include $(LOCAL_PATH)/build.mk
LOCAL_MODULE    := ethbridge_custom
LOCAL_SRC_FILES := $(CUSTOM_SRCS)
LOCAL_C_INCLUDES := $(COMMON_C_INCLUDES)
LOCAL_CFLAGS += -Wall -Wextra -Werror -DFD_SET_DEFINED -DSOCKLEN_T_DEFINED -DENABLE_LIBRARY -DANDROID
LOCAL_CFLAGS += $(VERSION_CFLAGS)
include $(BUILD_STATIC_LIBRARY)

include $(CLEAR_VARS)
include $(LOCAL_PATH)/build.mk
LOCAL_MODULE    := ethbridge
LOCAL_SRC_FILES := $(filter-out $(CUSTOM_SRCS),$(patsubst $(SRCDIR)/%,src/%,$(SRCFILES)))
LOCAL_C_INCLUDES := $(COMMON_C_INCLUDES)
LOCAL_CFLAGS += -DFD_SET_DEFINED -DSOCKLEN_T_DEFINED -DENABLE_LIBRARY -DANDROID
LOCAL_CFLAGS += $(VERSION_CFLAGS)
LOCAL_WHOLE_STATIC_LIBRARIES := ethbridge_custom
LOCAL_STATIC_LIBRARIES := yaml lwip hev-task-system
LOCAL_LDLIBS += -landroid -llog
LOCAL_LDFLAGS += -Wl,-z,max-page-size=16384
LOCAL_LDFLAGS += -Wl,-z,common-page-size=16384
include $(BUILD_SHARED_LIBRARY)
