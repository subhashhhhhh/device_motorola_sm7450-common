/*
 * Copyright (C) 2017 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "BiometricsFingerprint.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <thread>

#define NOTIFY_FINGER_UP IMotFodEventType::FINGER_UP
#define NOTIFY_FINGER_DOWN IMotFodEventType::FINGER_DOWN

#define DRM_DEVICE_PATH "/dev/dri/card0"
#define DRM_IOCTL_MOT_PANEL_FEATURE 0xc008649fU

struct mot_panel_feature {
    uint32_t param_id;
    uint32_t value;
};

namespace android {
namespace hardware {
namespace biometrics {
namespace fingerprint {
namespace V2_3 {
namespace implementation {

using ::android::hardware::biometrics::fingerprint::V2_1::FingerprintAcquiredInfo;
using ::android::hardware::biometrics::fingerprint::V2_1::FingerprintError;

static std::atomic<uint64_t> sFingerDownSeq{0};

class GoodixDeathRecipient : public android::hardware::hidl_death_recipient {
  public:
    void serviceDied(uint64_t, const android::wp<android::hidl::base::V1_0::IBase> &) override {
        LOG(ERROR) << "goodix_hal died; restarting V2_3 wrapper so V2_3 re-claims default";
        _exit(1);
    }
};

static sp<GoodixDeathRecipient> sGoodixDeathRecipient = new GoodixDeathRecipient();

class FodClientCallback : public IBiometricsFingerprintClientCallback {
  public:
    FodClientCallback(const sp<BiometricsFingerprint> &parent,
                      const sp<IBiometricsFingerprintClientCallback> &cb)
        : mParent(parent), mCallback(cb) {}

    Return<void> onEnrollResult(uint64_t deviceId, uint32_t fingerId, uint32_t groupId,
                                uint32_t remaining) override {
        auto ret = mCallback->onEnrollResult(deviceId, fingerId, groupId, remaining);
        // Dispatch asynchronously to avoid re-entrant HIDL deadlock back into goodix_hal
        sp<BiometricsFingerprint> parent = mParent;
        std::thread([parent]() { parent->onFingerUp(); }).detach();
        return ret;
    }

    Return<void> onAcquired(uint64_t deviceId, FingerprintAcquiredInfo acquiredInfo,
                            int32_t vendorCode) override {
        return mCallback->onAcquired(deviceId, acquiredInfo, vendorCode);
    }

    Return<void> onAuthenticated(uint64_t deviceId, uint32_t fingerId, uint32_t groupId,
                                 const hidl_vec<uint8_t> &token) override {
        auto ret = mCallback->onAuthenticated(deviceId, fingerId, groupId, token);
        sp<BiometricsFingerprint> parent = mParent;
        std::thread([parent]() { parent->onFingerUp(); }).detach();
        return ret;
    }

    Return<void> onError(uint64_t deviceId, FingerprintError error,
                         int32_t vendorCode) override {
        auto ret = mCallback->onError(deviceId, error, vendorCode);
        sp<BiometricsFingerprint> parent = mParent;
        std::thread([parent]() { parent->onFingerUp(); }).detach();
        return ret;
    }

    Return<void> onRemoved(uint64_t deviceId, uint32_t fingerId, uint32_t groupId,
                           uint32_t remaining) override {
        return mCallback->onRemoved(deviceId, fingerId, groupId, remaining);
    }

    Return<void> onEnumerate(uint64_t deviceId, uint32_t fingerId, uint32_t groupId,
                             uint32_t remaining) override {
        return mCallback->onEnumerate(deviceId, fingerId, groupId, remaining);
    }

  private:
    sp<BiometricsFingerprint> mParent;
    sp<IBiometricsFingerprintClientCallback> mCallback;
};

void setFodHbm(bool status) {
    static int drm_fd = -1;
    if (drm_fd < 0) {
        drm_fd = open(DRM_DEVICE_PATH, O_RDWR);
        if (drm_fd < 0) {
            LOG(ERROR) << "Failed to open " << DRM_DEVICE_PATH << ": " << strerror(errno);
            return;
        }
    }

    // Matches Motorola displaypanel.default.so:
    // mode[4] HIGH_BRIGHT_FOD: param0=2, param1=2, param2=0
    // mode[0] NORMAL:          param0=0, param1=0, param2=0
    struct mot_panel_feature feat;
    feat = {0, status ? 2U : 0U};
    if (ioctl(drm_fd, DRM_IOCTL_MOT_PANEL_FEATURE, &feat) < 0) {
        LOG(WARNING) << "DRM ioctl param0 failed (" << strerror(errno) << "), reopening fd";
        close(drm_fd);
        drm_fd = open(DRM_DEVICE_PATH, O_RDWR);
        if (drm_fd < 0) {
            LOG(ERROR) << "Failed to reopen " << DRM_DEVICE_PATH << ": " << strerror(errno);
            return;
        }
        if (ioctl(drm_fd, DRM_IOCTL_MOT_PANEL_FEATURE, &feat) < 0) {
            LOG(ERROR) << "DRM ioctl param0 retry failed: " << strerror(errno);
        }
    }
    feat = {1, status ? 2U : 0U};
    if (ioctl(drm_fd, DRM_IOCTL_MOT_PANEL_FEATURE, &feat) < 0) {
        LOG(ERROR) << "DRM ioctl param1=" << feat.value << " failed: " << strerror(errno);
    }
    feat = {2, 0U};
    ioctl(drm_fd, DRM_IOCTL_MOT_PANEL_FEATURE, &feat);
}

sp<IBiometricsFingerprint_2_1> BiometricsFingerprint::getBiometrics21Service() {
    std::lock_guard<std::mutex> lock(mServiceMutex);
    if (biometrics_2_1_service == nullptr || !biometrics_2_1_service->ping().isOk()) {
        LOG(WARNING) << "Reconnecting IBiometricsFingerprint_2_1 service";
        biometrics_2_1_service = IBiometricsFingerprint_2_1::getService();
        if (biometrics_2_1_service != nullptr && mFodCallback != nullptr) {
            biometrics_2_1_service->setNotify(mFodCallback);
        }
    }
    return biometrics_2_1_service;
}

void BiometricsFingerprint::disableHighBrightFod() {
    std::lock_guard<std::mutex> lock(mSetHbmFodMutex);

    if (!hbmFodEnabled)
        return;

    if (mMotoFingerprint == nullptr || !mMotoFingerprint->ping().isOk()) {
        mMotoFingerprint = IMotoFingerPrint::getService();
    }
    if (mMotoFingerprint != nullptr) {
        auto ret = mMotoFingerprint->sendFodEvent(
            NOTIFY_FINGER_UP, {}, [](IMotFodEventResult, const hidl_vec<signed char> &) {});
        if (!ret.isOk()) {
            LOG(ERROR) << "sendFodEvent(FINGER_UP) failed: " << ret.description();
            mMotoFingerprint = IMotoFingerPrint::getService();
        }
    }
    setFodHbm(false);

    hbmFodEnabled = false;
}

void BiometricsFingerprint::enableHighBrightFod() {
    std::lock_guard<std::mutex> lock(mSetHbmFodMutex);

    if (mMotoFingerprint == nullptr || !mMotoFingerprint->ping().isOk()) {
        mMotoFingerprint = IMotoFingerPrint::getService();
    }
    if (!hbmFodEnabled) {
        setFodHbm(true);
        // Allow 1-2 frames for panel HBM/LHBM to settle before Goodix capture
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    if (mMotoFingerprint != nullptr) {
        auto ret = mMotoFingerprint->sendFodEvent(
            NOTIFY_FINGER_DOWN, {}, [](IMotFodEventResult, const hidl_vec<signed char> &) {});
        if (!ret.isOk()) {
            LOG(ERROR) << "sendFodEvent(FINGER_DOWN) failed: " << ret.description();
            mMotoFingerprint = IMotoFingerPrint::getService();
            if (mMotoFingerprint != nullptr) {
                mMotoFingerprint->sendFodEvent(
                    NOTIFY_FINGER_DOWN, {},
                    [](IMotFodEventResult, const hidl_vec<signed char> &) {});
            }
        }
    }

    hbmFodEnabled = true;
}

BiometricsFingerprint::BiometricsFingerprint() {
    biometrics_2_1_service = IBiometricsFingerprint_2_1::getService();
    if (biometrics_2_1_service != nullptr) {
        biometrics_2_1_service->linkToDeath(sGoodixDeathRecipient, 0);
    }
    mMotoFingerprint = IMotoFingerPrint::getService();

    hbmFodEnabled = false;
}

Return<uint64_t> BiometricsFingerprint::setNotify(
    const sp<IBiometricsFingerprintClientCallback> &clientCallback) {
    auto svc = getBiometrics21Service();
    if (svc == nullptr) return 0;
    {
        std::lock_guard<std::mutex> lock(mServiceMutex);
        if (clientCallback == nullptr) {
            mFodCallback = nullptr;
        } else {
            mFodCallback = new FodClientCallback(this, clientCallback);
        }
    }
    return svc->setNotify(mFodCallback);
}

Return<uint64_t> BiometricsFingerprint::preEnroll() {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->preEnroll() : Return<uint64_t>(0);
}

Return<RequestStatus> BiometricsFingerprint::enroll(const hidl_array<uint8_t, 69> &hat,
                                                    uint32_t gid, uint32_t timeoutSec) {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->enroll(hat, gid, timeoutSec)
                          : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
}

Return<RequestStatus> BiometricsFingerprint::postEnroll() {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->postEnroll()
                          : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
}

Return<uint64_t> BiometricsFingerprint::getAuthenticatorId() {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->getAuthenticatorId() : Return<uint64_t>(0);
}

Return<RequestStatus> BiometricsFingerprint::cancel() {
    auto svc = getBiometrics21Service();
    auto ret = svc != nullptr ? svc->cancel()
                              : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
    BiometricsFingerprint::onFingerUp();
    return ret;
}

Return<RequestStatus> BiometricsFingerprint::enumerate() {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->enumerate()
                          : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
}

Return<RequestStatus> BiometricsFingerprint::remove(uint32_t gid, uint32_t fid) {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->remove(gid, fid)
                          : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
}

Return<RequestStatus> BiometricsFingerprint::setActiveGroup(uint32_t gid,
                                                            const hidl_string &storePath) {
    auto svc = getBiometrics21Service();
    return svc != nullptr ? svc->setActiveGroup(gid, storePath)
                          : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
}

Return<RequestStatus> BiometricsFingerprint::authenticate(uint64_t operationId, uint32_t gid) {
    auto svc = getBiometrics21Service();
    auto ret = svc != nullptr ? svc->authenticate(operationId, gid)
                              : Return<RequestStatus>(RequestStatus::SYS_EAGAIN);
    BiometricsFingerprint::onFingerUp();
    return ret;
}

Return<bool> BiometricsFingerprint::isUdfps(uint32_t) {
    return true;
}

Return<void> BiometricsFingerprint::onFingerDown(uint32_t, uint32_t, float, float) {
    uint64_t seq = ++sFingerDownSeq;
    BiometricsFingerprint::enableHighBrightFod();

    // Safety timeout: ensure LHBM never stays stuck on if framework misses onFingerUp()
    sp<BiometricsFingerprint> self(this);
    std::thread([self, seq]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        if (sFingerDownSeq.load() == seq) {
            self->onFingerUp();
        }
    }).detach();

    return Void();
}

Return<void> BiometricsFingerprint::onFingerUp() {
    ++sFingerDownSeq;
    BiometricsFingerprint::disableHighBrightFod();

    return Void();
}

}  // namespace implementation
}  // namespace V2_3
}  // namespace fingerprint
}  // namespace biometrics
}  // namespace hardware
}  // namespace android
