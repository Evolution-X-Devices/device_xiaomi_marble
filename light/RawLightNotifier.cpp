/*
 * Copyright (C) 2024-2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "RawLightNotifier"

#include "RawLightNotifier.h"

#include <aidl/vendor/qti/hardware/display/config/BnDisplayConfigCallback.h>
#include <aidl/vendor/qti/hardware/display/config/DisplayType.h>
#include <aidl/vendor/qti/hardware/display/config/IDisplayConfig.h>
#include <aidl/vendor/qti/hardware/display/config/Rect.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <android/binder_manager.h>
#include <fcntl.h>
#include <poll.h>
#include <vndk/hardware_buffer.h>

#include <array>
#include <chrono>
#include <condition_variable>

#include "SensorNotifierUtils.h"
#include "SscCalApi.h"

namespace {

constexpr const char* kPanelPowerStatePath =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/panel_power_state";
constexpr const char* kPanelDbvPath = "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/dbv";
constexpr const char* kLightConfigPath = "/vendor/etc/sensors/config/lightSensorConfig.json";
constexpr const char* kDisplayConfigService =
        "vendor.qti.hardware.display.config.IDisplayConfig/default";

// SDE_MODE_DPMS_ON
constexpr int kPanelPowerOn = 0;

// sensor: xiaomi.sensor.ambientlight.raw
constexpr uint32_t kSensorTypeAmbientlightRaw = 33171111;

// 5 Hz sensor request + 4 Hz (250 ms) software throttle: tcs3701 raw streams at
// 50 Hz regardless of samplingPeriod, so throttling prevents CWB saturation and
// async HIDL binder queue overflow while matching AutomaticBrightnessController.
constexpr int64_t kSamplePeriodUs = 200000;
constexpr int64_t kMinProcessIntervalNs = 250000000LL;

constexpr int kNumCwbSlots = 2;
constexpr auto kCwbTimeout = std::chrono::milliseconds(150);
constexpr auto kReconnectBackoff = std::chrono::seconds(2);

using aidl::android::hardware::common::NativeHandle;
using aidl::vendor::qti::hardware::display::config::Attributes;
using aidl::vendor::qti::hardware::display::config::BnDisplayConfigCallback;
using aidl::vendor::qti::hardware::display::config::CameraSmoothOp;
using aidl::vendor::qti::hardware::display::config::Concurrency;
using aidl::vendor::qti::hardware::display::config::DisplayType;
using aidl::vendor::qti::hardware::display::config::IDisplayConfig;
using aidl::vendor::qti::hardware::display::config::Rect;
using aidl::vendor::qti::hardware::display::config::TUIEventType;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::sensors::V1_0::Event;

class RawLightSensorCallback : public IEventQueueCallback {
  public:
    explicit RawLightSensorCallback(RawLightNotifier* owner) : mOwner(owner) {}

    Return<void> onEvent(const Event& e) override {
        const float raw[4] = {e.u.vec4.x, e.u.vec4.y, e.u.vec4.z, e.u.vec4.w};
        mOwner->handleRawLightEvent(raw);
        return Void();
    }

  private:
    RawLightNotifier* mOwner;
};

}  // namespace

class RawLightNotifier::CwbCapture {
  public:
    explicit CwbCapture(const marble_udals::UdalsProcessor& processor) : mProcessor(processor) {
        const auto& roi = processor.roi();
        mAidlRoi.left = roi.left;
        mAidlRoi.top = roi.top;
        mAidlRoi.right = roi.right;
        mAidlRoi.bottom = roi.bottom;
    }

    ~CwbCapture() {
        for (auto& slot : mSlots) {
            std::lock_guard<std::mutex> lock(slot.mutex);
            if (slot.callback) {
                slot.callback->detach();
                slot.callback.reset();
            }
            if (slot.ahb) {
                AHardwareBuffer_release(slot.ahb);
                slot.ahb = nullptr;
            }
        }
    }

    bool captureLinearRgb(float* outR, float* outG, float* outB) {
        auto svc = getService();
        if (!svc) {
            return false;
        }
        if (!ensureBuffersAllocated()) {
            return false;
        }

        // Acquire a free slot so we never submit an in-flight buffer handle_id
        // (HWCSession::CWB::PostBuffer rejects duplicate in-flight handle IDs).
        Slot* chosen = nullptr;
        for (auto& slot : mSlots) {
            std::lock_guard<std::mutex> lock(slot.mutex);
            if (!slot.inFlight && slot.ahb) {
                slot.inFlight = true;
                slot.completed = false;
                slot.error = -1;
                chosen = &slot;
                break;
            }
        }
        if (!chosen) {
            LOG(DEBUG) << "all CWB buffer slots in flight, skipping frame";
            return false;
        }

        const native_handle_t* rawHandle = AHardwareBuffer_getNativeHandle(chosen->ahb);
        if (!rawHandle) {
            releaseSlot(chosen);
            return false;
        }

        NativeHandle aidlHandle = android::dupToAidl(rawHandle);
        auto status = svc->setCWBOutputBuffer(chosen->callback,
                                              static_cast<int32_t>(DisplayType::PRIMARY), mAidlRoi,
                                              /*postProcessed=*/true, aidlHandle);
        if (!status.isOk()) {
            if (status.getStatus() == STATUS_DEAD_OBJECT ||
                status.getStatus() == STATUS_FAILED_TRANSACTION) {
                LOG(WARNING) << "IDisplayConfig binder died (" << status.getDescription()
                             << "), resetting connection";
                resetService();
            } else {
                LOG(DEBUG) << "setCWBOutputBuffer rejected: " << status.getDescription();
            }
            releaseSlot(chosen);
            return false;
        }

        int cwbError = -1;
        {
            std::unique_lock<std::mutex> lock(chosen->mutex);
            bool signaled = chosen->cv.wait_for(lock, kCwbTimeout,
                                                [chosen]() { return chosen->completed; });
            if (!signaled) {
                // Keep inFlight = true; callback will clear it on late completion.
                chosen->timedOut = true;
                LOG(DEBUG) << "CWB capture timed out";
                return false;
            }
            cwbError = chosen->error;
        }

        if (cwbError != 0) {
            // Expected during DRM L1 protected playback or virtual display cast.
            LOG(DEBUG) << "CWB capture returned status " << cwbError;
            releaseSlot(chosen);
            return false;
        }

        AHardwareBuffer_Desc desc{};
        AHardwareBuffer_describe(chosen->ahb, &desc);

        void* vaddr = nullptr;
        int lockRc = AHardwareBuffer_lock(chosen->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1,
                                          nullptr, &vaddr);
        bool ok = false;
        if (lockRc == 0 && vaddr != nullptr) {
            ok = mProcessor.sampleRgbaBuffer(static_cast<const uint8_t*>(vaddr), desc.width,
                                             desc.height, desc.stride, outR, outG, outB);
            AHardwareBuffer_unlock(chosen->ahb, nullptr);
        } else {
            LOG(WARNING) << "AHardwareBuffer_lock failed: " << lockRc;
        }

        releaseSlot(chosen);
        return ok;
    }

  private:
    struct Slot;

    class SlotCallback : public BnDisplayConfigCallback {
      public:
        explicit SlotCallback(Slot* slot) : mSlot(slot) {}

        void detach() {
            std::lock_guard<std::mutex> lock(mSlotMutex);
            mSlot = nullptr;
        }

        ndk::ScopedAStatus notifyCWBBufferDone(int32_t error,
                                               const NativeHandle& /*buffer*/) override {
            std::lock_guard<std::mutex> guard(mSlotMutex);
            if (!mSlot) return ndk::ScopedAStatus::ok();

            std::lock_guard<std::mutex> lock(mSlot->mutex);
            mSlot->error = error;
            mSlot->completed = true;
            if (mSlot->timedOut) {
                mSlot->timedOut = false;
                mSlot->inFlight = false;
            } else {
                mSlot->cv.notify_one();
            }
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus notifyQsyncChange(bool, int32_t, int32_t) override {
            return ndk::ScopedAStatus::ok();
        }
        ndk::ScopedAStatus notifyIdleStatus(bool) override { return ndk::ScopedAStatus::ok(); }
        ndk::ScopedAStatus notifyCameraSmoothInfo(CameraSmoothOp, int32_t) override {
            return ndk::ScopedAStatus::ok();
        }
        ndk::ScopedAStatus notifyResolutionChange(int32_t, const Attributes&) override {
            return ndk::ScopedAStatus::ok();
        }
        ndk::ScopedAStatus notifyFpsMitigation(int32_t, const Attributes&, Concurrency) override {
            return ndk::ScopedAStatus::ok();
        }
        ndk::ScopedAStatus notifyTUIEventDone(int32_t, DisplayType, TUIEventType) override {
            return ndk::ScopedAStatus::ok();
        }

      private:
        std::mutex mSlotMutex;
        Slot* mSlot;
    };

    struct Slot {
        std::mutex mutex;
        std::condition_variable cv;
        AHardwareBuffer* ahb = nullptr;
        std::shared_ptr<SlotCallback> callback;
        bool inFlight = false;
        bool completed = false;
        bool timedOut = false;
        int error = -1;
    };

    static void releaseSlot(Slot* slot) {
        std::lock_guard<std::mutex> lock(slot->mutex);
        slot->inFlight = false;
        slot->completed = false;
        slot->timedOut = false;
    }

    std::shared_ptr<IDisplayConfig> getService() {
        std::lock_guard<std::mutex> lock(mServiceMutex);
        if (mService) {
            return mService;
        }
        auto now = std::chrono::steady_clock::now();
        if (mLastConnectAttempt != std::chrono::steady_clock::time_point{} &&
            (now - mLastConnectAttempt) < kReconnectBackoff) {
            return nullptr;
        }
        mLastConnectAttempt = now;

        ndk::SpAIBinder binder(AServiceManager_checkService(kDisplayConfigService));
        if (binder.get() == nullptr) {
            LOG(WARNING) << "IDisplayConfig service not available yet";
            return nullptr;
        }
        mService = IDisplayConfig::fromBinder(binder);
        if (mService) {
            LOG(INFO) << "connected to IDisplayConfig for UDALS CWB";
        }
        return mService;
    }

    void resetService() {
        std::lock_guard<std::mutex> lock(mServiceMutex);
        mService.reset();
        mLastConnectAttempt = std::chrono::steady_clock::time_point{};
    }

    bool ensureBuffersAllocated() {
        std::lock_guard<std::mutex> lock(mAllocMutex);
        if (mBuffersAllocated) {
            return true;
        }

        const auto& roi = mProcessor.roi();
        AHardwareBuffer_Desc desc{};
        desc.width = static_cast<uint32_t>(roi.width());
        desc.height = static_cast<uint32_t>(roi.height());
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage =
                AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

        for (auto& slot : mSlots) {
            if (!slot.ahb) {
                int rc = AHardwareBuffer_allocate(&desc, &slot.ahb);
                if (rc != 0 || !slot.ahb) {
                    LOG(ERROR) << "AHardwareBuffer_allocate(" << desc.width << "x" << desc.height
                               << ") failed: " << rc;
                    return false;
                }
            }
            if (!slot.callback) {
                slot.callback = ndk::SharedRefBase::make<SlotCallback>(&slot);
            }
        }

        mBuffersAllocated = true;
        LOG(INFO) << "allocated " << kNumCwbSlots << " CWB ROI buffers (" << desc.width << "x"
                  << desc.height << " @ [" << roi.left << "," << roi.top << "," << roi.right << ","
                  << roi.bottom << "])";
        return true;
    }

    const marble_udals::UdalsProcessor& mProcessor;
    Rect mAidlRoi{};
    std::mutex mServiceMutex;
    std::shared_ptr<IDisplayConfig> mService;
    std::chrono::steady_clock::time_point mLastConnectAttempt{};
    std::mutex mAllocMutex;
    bool mBuffersAllocated = false;
    std::array<Slot, kNumCwbSlots> mSlots;
};

RawLightNotifier::RawLightNotifier(sp<ISensorManager> manager) : SensorNotifier(manager) {
    marble_udals::UdalsConfig cfg;
    if (marble_udals::loadUdalsConfig(kLightConfigPath, &cfg)) {
        LOG(INFO) << "loaded UDALS config from " << kLightConfigPath << " (center=" << cfg.centerX
                  << "," << cfg.centerY << " r=" << cfg.radii[0] << "," << cfg.radii[1] << ","
                  << cfg.radii[2] << " lutPts=" << cfg.lutW.size() << ")";
    } else {
        LOG(WARNING) << "failed to load " << kLightConfigPath << ", using fallback marble config";
        cfg = marble_udals::makeFallbackMarbleConfig();
    }

    mProcessor = std::make_unique<marble_udals::UdalsProcessor>(cfg);
    mCwb = std::make_unique<CwbCapture>(*mProcessor);

    initializeSensorQueue("xiaomi.sensor.ambientlight.raw", false,
                          new RawLightSensorCallback(this));
}

RawLightNotifier::~RawLightNotifier() {
    deactivate();
    sendBrightness(0);
}

void RawLightNotifier::sendBrightness(int dbv) {
    if (dbv < 0) dbv = 0;
    std::lock_guard<std::mutex> lock(mSscMutex);
    if (dbv == mLastSentDbv) {
        return;
    }

    _oem_msg msg{};
    msg.sensorType = kSensorTypeAmbientlightRaw;
    msg.notifyType = BRIGHTNESS;
    msg.unknown1 = 1.0f;
    msg.unknown2 = 5.0f;
    msg.notifyTypeFloat = static_cast<float>(BRIGHTNESS);
    msg.value = static_cast<float>(dbv);

    SscCalApiWrapper::getInstance().processMsg(&msg);
    mLastSentDbv = dbv;
}

void RawLightNotifier::sendReportedLux(float lux) {
    std::lock_guard<std::mutex> lock(mSscMutex);
    _oem_msg msg{};
    msg.sensorType = kSensorTypeAmbientlightRaw;
    msg.notifyType = REPORT_VALUE;
    msg.unknown1 = 2.0f;
    msg.unknown2 = 5.0f;
    msg.notifyTypeFloat = static_cast<float>(REPORT_VALUE);
    msg.value = lux;

    SscCalApiWrapper::getInstance().processMsg(&msg);
}

void RawLightNotifier::handleRawLightEvent(const float raw[4]) {
    if (!mPanelActive.load(std::memory_order_acquire)) {
        return;
    }
    int dbv = mCurrentDbv.load(std::memory_order_acquire);
    if (dbv <= 0) {
        return;
    }

    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
    int64_t lastNs = mLastProcessTimeNs.load(std::memory_order_relaxed);
    if (lastNs != 0 && (nowNs - lastNs) < kMinProcessIntervalNs) {
        return;
    }
    if (!mLastProcessTimeNs.compare_exchange_strong(lastNs, nowNs, std::memory_order_acq_rel)) {
        return;
    }

    float r = 0.0f, g = 0.0f, b = 0.0f;
    bool hasCwb = mCwb && mCwb->captureLinearRgb(&r, &g, &b);

    // Re-check panel state after CWB wait in case display turned off mid-capture.
    if (!mPanelActive.load(std::memory_order_acquire)) {
        return;
    }
    dbv = mCurrentDbv.load(std::memory_order_acquire);
    if (dbv <= 0) {
        return;
    }

    float reportLux = 0.0f;
    bool shouldReport = false;
    {
        std::lock_guard<std::mutex> lock(mAlgoMutex);
        double bleed[4] = {0.0, 0.0, 0.0, 0.0};
        if (hasCwb) {
            mProcessor->estimateBleed(static_cast<float>(dbv), r, g, b, bleed);
        }
        float lux = mProcessor->computeLux(raw, bleed);
        shouldReport = mProcessor->filterAndCheckReport(lux, &reportLux);
    }

    if (shouldReport) {
        sendReportedLux(reportLux);
    }
}

void RawLightNotifier::updateDisplayState(int powerState, int dbv) {
    const bool active = (powerState == kPanelPowerOn && dbv > 0);
    if (active) {
        mCurrentDbv.store(dbv, std::memory_order_release);
        mPanelActive.store(true, std::memory_order_release);
        sendBrightness(dbv);

        if (!mSensorEnabled) {
            mLastProcessTimeNs.store(0, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mAlgoMutex);
                mProcessor->resetFilter();
            }
            Result res = mQueue->enableSensor(mSensorHandle, kSamplePeriodUs, 0);
            if (res == Result::OK) {
                mSensorEnabled = true;
            } else {
                LOG(ERROR) << "failed to enable ambientlight.raw sensor";
            }
        }
    } else {
        // Screen OFF, AOD/DOZE, or zero DBV: stop raw sensor stream and tell SLPI
        // backlight=0 so it reverts to zero-wakeup island-mode hw_lux.
        mPanelActive.store(false, std::memory_order_release);
        mCurrentDbv.store(0, std::memory_order_release);

        if (mSensorEnabled) {
            Result res = mQueue->disableSensor(mSensorHandle);
            if (res != Result::OK) {
                LOG(ERROR) << "failed to disable ambientlight.raw sensor";
            }
            mSensorEnabled = false;
        }
        sendBrightness(0);
        {
            std::lock_guard<std::mutex> lock(mAlgoMutex);
            mProcessor->resetFilter();
        }
    }
}

void RawLightNotifier::notify() {
    if (mQueue == nullptr) {
        LOG(ERROR) << "failed to initialize ambientlight.raw sensor queue";
        mActive = false;
        return;
    }

    android::base::unique_fd powerFd(open(kPanelPowerStatePath, O_RDONLY));
    if (powerFd.get() == -1) {
        PLOG(ERROR) << "failed to open " << kPanelPowerStatePath;
        mActive = false;
        return;
    }

    android::base::unique_fd dbvFd(open(kPanelDbvPath, O_RDONLY));
    if (dbvFd.get() == -1) {
        PLOG(ERROR) << "failed to open " << kPanelDbvPath;
        mActive = false;
        return;
    }

    struct pollfd pollfds[2] = {
            {.fd = powerFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
            {.fd = dbvFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
    };

    int powerState = -1;
    int dbv = 0;
    if (!readInt(powerFd.get(), &powerState)) {
        powerState = -1;
    }
    if (!readInt(dbvFd.get(), &dbv)) {
        dbv = 0;
    }
    updateDisplayState(powerState, dbv);

    while (mActive) {
        int rc = poll(pollfds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            PLOG(ERROR) << "failed to poll display sysfs nodes";
            continue;
        }

        bool changed = false;
        if (pollfds[0].revents & (POLLERR | POLLPRI)) {
            int val = powerState;
            if (readInt(powerFd.get(), &val) && val != powerState) {
                powerState = val;
                changed = true;
            }
        }
        if (pollfds[1].revents & (POLLERR | POLLPRI)) {
            int val = dbv;
            if (readInt(dbvFd.get(), &val) && val != dbv) {
                dbv = val;
                changed = true;
            }
        }

        if (changed) {
            LOG(VERBOSE) << "display state changed: power=" << powerState << " dbv=" << dbv;
            updateDisplayState(powerState, dbv);
        }
    }
}
