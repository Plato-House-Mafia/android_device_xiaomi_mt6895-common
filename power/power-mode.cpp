/*
 * Copyright (C) 2021 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <aidl/android/hardware/power/BnPower.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#include "../udfps/xiaomi_touch.h"

#define TOUCH_MAGIC 't'
#define TOUCH_IOC_SETMODE _IO(TOUCH_MAGIC, SET_CUR_VALUE)
#define TOUCH_DEV_PATH "/dev/xiaomi-touch"
#define TOUCH_ID 0

namespace aidl {
namespace google {
namespace hardware {
namespace power {
namespace impl {
namespace pixel {

using ::aidl::android::hardware::power::Mode;

bool isDeviceSpecificModeSupported(Mode type, bool* _aidl_return) {
    switch (type) {
        case Mode::DOUBLE_TAP_TO_WAKE:
            *_aidl_return = true;
            return true;
        default:
            return false;
    }
}

bool setDeviceSpecificMode(Mode type, bool enabled) {
    switch (type) {
        case Mode::DOUBLE_TAP_TO_WAKE: {
            ::android::base::unique_fd fd(open(TOUCH_DEV_PATH, O_RDWR | O_CLOEXEC));
            if (fd.get() < 0) {
                PLOG(ERROR) << "Cannot open " << TOUCH_DEV_PATH;
                return true;
            }
            int arg[MAX_BUF_SIZE] = {TOUCH_ID, Touch_Doubletap_Mode, enabled ? 1 : 0};
            int ret = ioctl(fd.get(), TOUCH_IOC_SETMODE, arg);
            if (ret < 0) {
                PLOG(ERROR) << "Cannot set double-tap mode";
            } else if (ret != 0 || arg[0] < 0) {
                LOG(ERROR) << "Double-tap mode failed: ioctl=" << ret << ", status=" << arg[0];
            }
            return true;
        }
        default:
            return false;
    }
}

}  // namespace pixel
}  // namespace impl
}  // namespace power
}  // namespace hardware
}  // namespace google
}  // namespace aidl
