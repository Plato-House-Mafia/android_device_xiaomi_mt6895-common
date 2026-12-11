/*
 * Copyright (C) 2022 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.xiaomi_mt6895"

#include <aidl/android/hardware/biometrics/fingerprint/AcquiredInfo.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <optional>
#include <thread>

#include "UdfpsHandler.h"
#include "xiaomi_touch.h"

#define COMMAND_NIT 10
#define PARAM_NIT_FOD 1
#define PARAM_NIT_NONE 0

#define COMMAND_FOD_PRESS_STATUS 1
#define PARAM_FOD_PRESSED 1
#define PARAM_FOD_RELEASED 0

#define FOD_STATUS_OFF 0
#define FOD_STATUS_ON 1

#define TOUCH_DEV_PATH "/dev/xiaomi-touch"
#define TOUCH_ID 0
#define TOUCH_MAGIC 'T'
#define TOUCH_IOC_SET_CUR_VALUE _IO(TOUCH_MAGIC, SET_CUR_VALUE)
#define TOUCH_IOC_GET_CUR_VALUE _IO(TOUCH_MAGIC, GET_CUR_VALUE)

#define DISP_PARAM_PATH "/sys/devices/virtual/mi_display/disp_feature/disp-DSI-0/disp_param"
#define DISP_PARAM_LOCAL_HBM_MODE "9"
#define DISP_PARAM_LOCAL_HBM_OFF "0"
#define DISP_PARAM_LOCAL_HBM_ON "1"

#define FOD_PRESS_STATUS_PATH "/sys/class/touch/touch_dev/fod_press_status"

using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

namespace {

static int64_t monotonicMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // anonymous namespace

class XiaomiMt6895UdfpsHandler : public UdfpsHandler {
  public:
    ~XiaomiMt6895UdfpsHandler() override { stopPressMonitor(); }

    void init(fingerprint_device_t* device) override {
        stopPressMonitor();
        mDevice = device;
        touch_fd_.reset(open(TOUCH_DEV_PATH, O_RDWR | O_CLOEXEC));
        stop_fd_.reset(eventfd(0, EFD_CLOEXEC));
        if (stop_fd_.get() < 0) {
            PLOG(ERROR) << "Cannot create fingerprint monitor stop event";
            return;
        }
        monitor_ = std::thread(&XiaomiMt6895UdfpsHandler::monitorPressStatus, this);
    }

    void onFingerDown(uint32_t /*x*/, uint32_t /*y*/, float /*minor*/, float /*major*/) override {
        if (monotonicMillis() < ignorePressUntilMs_.load()) return;
        LOG(INFO) << __func__;
        setFodStatus(FOD_STATUS_ON);
        setFingerDown(true);
    }

    void onFingerUp() override {
        // A lift can arrive after the HAL has armed the sensor for another attempt.
        LOG(INFO) << __func__;
        setFingerDown(false);
    }

    void onAcquired(int32_t result, int32_t vendorCode) override {
        LOG(INFO) << __func__ << " result: " << result << " vendorCode: " << vendorCode;
        if (static_cast<AcquiredInfo>(result) == AcquiredInfo::GOOD) {
            setFingerDown(false);
            setFodStatus(FOD_STATUS_OFF);
        } else if (vendorCode == 21 || vendorCode == 23) {
            /*
             * vendorCode = 21 waiting for fingerprint authentication
             * vendorCode = 23 waiting for fingerprint enroll
             */
            setFodStatus(FOD_STATUS_ON);
        }
    }

    void cancel() override {
        LOG(INFO) << __func__;
        setFingerDown(false);
        setFodStatus(FOD_STATUS_OFF);
    }

    void onAuthenticationSucceeded() override {
        ignorePressUntilMs_.store(monotonicMillis() + 500);
        onFingerUp();
        setFodStatus(FOD_STATUS_OFF);
    }

  private:
    fingerprint_device_t* mDevice;
    android::base::unique_fd touch_fd_;
    android::base::unique_fd stop_fd_;
    std::thread monitor_;
    std::atomic<int64_t> ignorePressUntilMs_{0};

    void stopPressMonitor() {
        if (monitor_.joinable()) {
            TEMP_FAILURE_RETRY(eventfd_write(stop_fd_.get(), 1));
            monitor_.join();
        }
    }

    void monitorPressStatus() {
        android::base::unique_fd fd(open(FOD_PRESS_STATUS_PATH, O_RDONLY | O_CLOEXEC));
        if (fd.get() < 0) {
            PLOG(ERROR) << "Cannot open " << FOD_PRESS_STATUS_PATH;
            return;
        }

        struct pollfd events[] = {{fd.get(), POLLPRI, 0}, {stop_fd_.get(), POLLIN, 0}};
        std::optional<bool> previous;
        while (true) {
            char value[3];
            ssize_t count = TEMP_FAILURE_RETRY(pread(fd.get(), value, sizeof(value), 0));
            if (count < 0) {
                PLOG(ERROR) << "Cannot read " << FOD_PRESS_STATUS_PATH;
                return;
            }
            if ((count == 1 || (count == 2 && value[1] == '\n')) &&
                (value[0] == '0' || value[0] == '1')) {
                const bool pressed = value[0] == '1';
                // The initial sysfs sample establishes the baseline.
                if (previous.has_value() && *previous != pressed) {
                    mDevice->extCmd(mDevice, COMMAND_FOD_PRESS_STATUS,
                                    pressed ? PARAM_FOD_PRESSED : PARAM_FOD_RELEASED);
                }
                previous = pressed;
            } else {
                LOG(ERROR) << "Invalid fingerprint press status";
            }

            if (TEMP_FAILURE_RETRY(poll(events, 2, -1)) < 0) {
                PLOG(ERROR) << "Cannot poll fingerprint press status";
                return;
            }
            if (events[1].revents || !(events[0].revents & POLLPRI)) return;
        }
    }

    void setFodStatus(int value) {
        int buf[MAX_BUF_SIZE] = {TOUCH_ID, Touch_Fod_Enable, value};
        ioctl(touch_fd_.get(), TOUCH_IOC_SET_CUR_VALUE, &buf);
    }

    void setFingerDown(bool pressed) {
        // Stop capture before removing illumination on finger-up.
        if (!pressed) {
            mDevice->extCmd(mDevice, COMMAND_NIT, PARAM_NIT_NONE);
        }
        std::ofstream display(DISP_PARAM_PATH);
        display << DISP_PARAM_LOCAL_HBM_MODE << " "
                << (pressed ? DISP_PARAM_LOCAL_HBM_ON : DISP_PARAM_LOCAL_HBM_OFF);
        display.flush();
        if (!display) {
            LOG(ERROR) << "Failed to request fingerprint illumination";
            return;
        }
        // COMMAND_NIT tells Goodix that illumination is ready for capture.
        if (pressed) {
            mDevice->extCmd(mDevice, COMMAND_NIT, PARAM_NIT_FOD);
        }
    }
};

static UdfpsHandler* create() {
    return new XiaomiMt6895UdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
