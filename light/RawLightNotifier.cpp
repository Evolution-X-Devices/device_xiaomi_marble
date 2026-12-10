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
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <vndk/hardware_buffer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>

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

// tcs3701 raw streams at 50 Hz regardless of samplingPeriod. Request 300 ms
// SLPI FIFO batching (falling back to 0 if rejected) and drop stale buffered
// samples (>60 ms old) lock-free so CWB always pairs with the freshest raw ALS
// sample at <=3.3 Hz (matching stock notifier cadence without 250/300 ms beat).
// Only issue CWB captures when DBV or raw counts actually changed (2 Hz steady,
// 3.3 Hz large jumps, 0 Hz static screen or bright sunlight where OLED bleed
// is negligible).
constexpr int32_t kSamplePeriodUs = 300000;
constexpr int64_t kBatchLatencyUs = 300000;
constexpr int64_t kMaxEventAgeNs = 60000000LL;
constexpr int64_t kMaxStaleSkipAgeNs = 500000000LL;
constexpr int64_t kFastEventIntervalNs = 220000000LL;
constexpr int64_t kNormalCwbIntervalNs = 500000000LL;
constexpr int64_t kFailedCwbRetryNs = 2000000000LL;
constexpr float kSaturationThreshold = 16774832.0f;
constexpr float kCwbSkipMinLux = 50.0f;
constexpr float kCwbSkipMaxRelSpread = 0.04f;
constexpr float kRawChangeMinCounts = 15.0f;
constexpr float kRawChangeRel = 0.03f;
constexpr float kBigChangeMinCounts = 100.0f;
constexpr float kBigChangeRel = 0.20f;
// A raw ALS sample still integrates panel light emitted shortly before it was
// delivered; hold the previous peak DBV briefly when dimming to avoid bounce,
// and defer brightening-only CWB captures briefly until DBV settles.
constexpr int64_t kDimHoldNs = 150000000LL;
constexpr int64_t kRampSettleNs = 150000000LL;
constexpr int64_t kMaxRampDeferNs = 450000000LL;

constexpr int kNumCwbSlots = 2;
constexpr auto kCwbTimeout = std::chrono::milliseconds(150);
constexpr auto kStaleSlotTimeout = std::chrono::seconds(5);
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

int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

int64_t boottimeNowNs() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

class RawLightSensorCallback : public IEventQueueCallback {
  public:
    explicit RawLightSensorCallback(RawLightNotifier* owner) : mOwner(owner) {}

    Return<void> onEvent(const Event& e) override {
        const float raw[4] = {e.u.vec4.x, e.u.vec4.y, e.u.vec4.z, e.u.vec4.w};
        mOwner->handleRawLightEvent(raw, e.timestamp);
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
            std::shared_ptr<SlotCallback> cb;
            {
                std::lock_guard<std::mutex> lock(slot.mutex);
                cb = std::move(slot.callback);
            }
            if (cb) {
                cb->detach();
            }
            std::lock_guard<std::mutex> lock(slot.mutex);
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
        if (!AIBinder_isAlive(svc->asBinder().get())) {
            LOG(WARNING) << "IDisplayConfig binder died, resetting connection";
            resetService();
            return false;
        }
        if (!ensureBuffersAllocated()) {
            return false;
        }

        reclaimTimedOutSlots(/*forceAll=*/false);

        // Acquire a free slot so we never submit an in-flight buffer handle_id
        // (HWCSession::CWB::PostBuffer rejects duplicate in-flight handle IDs).
        Slot* chosen = nullptr;
        for (auto& slot : mSlots) {
            std::lock_guard<std::mutex> lock(slot.mutex);
            if (!slot.inFlight && slot.ahb) {
                slot.inFlight = true;
                slot.completed = false;
                slot.timedOut = false;
                slot.timedOutAt = std::chrono::steady_clock::time_point{};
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
                // Keep inFlight = true; callback will clear it on late completion,
                // or reclaimTimedOutSlots() will recover it if composer died.
                chosen->timedOut = true;
                chosen->timedOutAt = std::chrono::steady_clock::now();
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
        std::chrono::steady_clock::time_point timedOutAt{};
        int error = -1;
    };

    static void releaseSlot(Slot* slot) {
        std::lock_guard<std::mutex> lock(slot->mutex);
        slot->inFlight = false;
        slot->completed = false;
        slot->timedOut = false;
        slot->timedOutAt = std::chrono::steady_clock::time_point{};
    }

    void reclaimTimedOutSlots(bool forceAll) {
        const auto now = std::chrono::steady_clock::now();
        for (auto& slot : mSlots) {
            std::shared_ptr<SlotCallback> oldCb;
            {
                std::lock_guard<std::mutex> lock(slot.mutex);
                if (!slot.inFlight || !slot.timedOut) {
                    continue;
                }
                if (!forceAll && slot.timedOutAt != std::chrono::steady_clock::time_point{} &&
                    (now - slot.timedOutAt) < kStaleSlotTimeout) {
                    continue;
                }
                oldCb = slot.callback;
            }

            // Detach outside slot.mutex to preserve SlotCallback::mSlotMutex -> slot.mutex order.
            if (oldCb) {
                oldCb->detach();
            }

            // Allocate a fresh buffer so we never race on an AHardwareBuffer that
            // composer/DPU DMA may still complete into late.
            AHardwareBuffer* freshAhb = allocateSlotBuffer();
            AHardwareBuffer* staleAhb = nullptr;
            bool needRealloc = false;

            {
                std::lock_guard<std::mutex> lock(slot.mutex);
                if (slot.inFlight && slot.timedOut) {
                    staleAhb = slot.ahb;
                    slot.ahb = freshAhb;
                    freshAhb = nullptr;
                    slot.callback = ndk::SharedRefBase::make<SlotCallback>(&slot);
                    slot.inFlight = false;
                    slot.completed = false;
                    slot.timedOut = false;
                    slot.timedOutAt = std::chrono::steady_clock::time_point{};
                    slot.error = -1;
                    needRealloc = (slot.ahb == nullptr);
                }
            }

            if (needRealloc) {
                std::lock_guard<std::mutex> allocLock(mAllocMutex);
                mBuffersAllocated = false;
            }
            if (staleAhb) {
                AHardwareBuffer_release(staleAhb);
            }
            if (freshAhb) {
                AHardwareBuffer_release(freshAhb);
            }
        }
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
        {
            std::lock_guard<std::mutex> lock(mServiceMutex);
            mService.reset();
            mLastConnectAttempt = std::chrono::steady_clock::time_point{};
        }
        reclaimTimedOutSlots(/*forceAll=*/true);
    }

    AHardwareBuffer* allocateSlotBuffer() const {
        const auto& roi = mProcessor.roi();
        AHardwareBuffer_Desc desc{};
        desc.width = static_cast<uint32_t>(roi.width());
        desc.height = static_cast<uint32_t>(roi.height());
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage =
                AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

        AHardwareBuffer* ahb = nullptr;
        int rc = AHardwareBuffer_allocate(&desc, &ahb);
        if (rc != 0 || !ahb) {
            LOG(ERROR) << "AHardwareBuffer_allocate(" << desc.width << "x" << desc.height
                       << ") failed: " << rc;
            return nullptr;
        }
        return ahb;
    }

    bool ensureBuffersAllocated() {
        std::lock_guard<std::mutex> lock(mAllocMutex);
        if (mBuffersAllocated) {
            return true;
        }

        const auto& roi = mProcessor.roi();
        for (auto& slot : mSlots) {
            std::lock_guard<std::mutex> slotLock(slot.mutex);
            if (!slot.ahb) {
                slot.ahb = allocateSlotBuffer();
                if (!slot.ahb) {
                    return false;
                }
            }
            if (!slot.callback) {
                slot.callback = ndk::SharedRefBase::make<SlotCallback>(&slot);
            }
        }

        mBuffersAllocated = true;
        LOG(INFO) << "allocated " << kNumCwbSlots << " CWB ROI buffers (" << roi.width() << "x"
                  << roi.height() << " @ [" << roi.left << "," << roi.top << "," << roi.right
                  << "," << roi.bottom << "])";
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
    mPanelActive.store(false, std::memory_order_release);
    deactivate();
    sendBrightness(0);
}

void RawLightNotifier::pruneDbvHistoryLocked(int64_t nowNs) {
    while (!mDbvHistory.empty() && (nowNs - mDbvHistory.front().endNs) > kDimHoldNs) {
        mDbvHistory.pop_front();
    }
}

void RawLightNotifier::setCurrentDbv(int dbv) {
    if (dbv < 0) dbv = 0;
    std::lock_guard<std::mutex> lock(mDbvMutex);
    const int prev = mCurrentDbv.exchange(dbv, std::memory_order_acq_rel);
    if (dbv == 0) {
        mDbvHistory.clear();
        mLastDbvIncreaseNs.store(0, std::memory_order_release);
        return;
    }
    const int64_t nowNs = steadyNowNs();
    pruneDbvHistoryLocked(nowNs);
    if (prev > dbv) {
        mDbvHistory.push_back({nowNs, prev});
    } else if (dbv > prev) {
        if (prev > 0) {
            mLastDbvIncreaseNs.store(nowNs, std::memory_order_release);
        }
        while (!mDbvHistory.empty() && mDbvHistory.back().dbv <= dbv) {
            mDbvHistory.pop_back();
        }
    }
}

int RawLightNotifier::peakDbv(int64_t sampleNs) {
    std::lock_guard<std::mutex> lock(mDbvMutex);
    pruneDbvHistoryLocked(sampleNs);
    int peak = mCurrentDbv.load(std::memory_order_acquire);
    for (const auto& entry : mDbvHistory) {
        if ((sampleNs - entry.endNs) <= kDimHoldNs && entry.dbv > peak) {
            peak = entry.dbv;
        }
    }
    return peak;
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

    if (SscCalApiWrapper::getInstance().processMsg(&msg) >= 0) {
        mLastSentDbv = dbv;
    }
}

void RawLightNotifier::sendReportedLux(float lux) {
    std::lock_guard<std::mutex> lock(mSscMutex);
    if (!mPanelActive.load(std::memory_order_acquire)) {
        return;
    }
    _oem_msg msg{};
    msg.sensorType = kSensorTypeAmbientlightRaw;
    msg.notifyType = REPORT_VALUE;
    msg.unknown1 = 2.0f;
    msg.unknown2 = 5.0f;
    msg.notifyTypeFloat = static_cast<float>(REPORT_VALUE);
    msg.value = lux;

    SscCalApiWrapper::getInstance().processMsg(&msg);
}

void RawLightNotifier::handleRawLightEvent(const float raw[4], int64_t eventTimestampNs) {
    if (!mPanelActive.load(std::memory_order_acquire)) {
        return;
    }

    if (eventTimestampNs > 0) {
        const int64_t bootNowNs = boottimeNowNs();
        if (bootNowNs > 0) {
            const int64_t ageNs = bootNowNs - eventTimestampNs;
            if (ageNs > kMaxEventAgeNs && ageNs < kMaxStaleSkipAgeNs) {
                return;
            }
        }
    }

    const int64_t nowNs = steadyNowNs();
    int64_t lastNs = mLastEventTimeNs.load(std::memory_order_relaxed);
    if (lastNs != 0 && (nowNs - lastNs) < kFastEventIntervalNs) {
        return;
    }

    int dbv = peakDbv(nowNs);
    if (dbv <= 0) {
        return;
    }

    if (!mLastEventTimeNs.compare_exchange_strong(lastNs, nowNs, std::memory_order_acq_rel)) {
        return;
    }

    bool needCwb = false;
    bool isSettleCapture = false;
    bool needFallbackOnly = false;
    bool skipCwbDirect = false;
    float reportLux = 0.0f;
    bool shouldReport = false;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    bool hasCwb = false;

    {
        std::lock_guard<std::mutex> lock(mAlgoMutex);
        if (!mPanelActive.load(std::memory_order_acquire)) {
            return;
        }
        const bool dbvChanged = (!mHasLastCwb || dbv != mLastCwbDbv);
        bool rawChanged = !mHasLastCwb;
        bool bigChange = !mHasLastCwb;
        if (mHasLastCwb) {
            for (int c = 0; c < 4; ++c) {
                const float diff = std::fabs(raw[c] - mLastCwbRaw[c]);
                const float changeThresh =
                        std::max(kRawChangeMinCounts, kRawChangeRel * std::fabs(mLastCwbRaw[c]));
                if (diff > changeThresh) {
                    rawChanged = true;
                }
                const float bigThresh =
                        std::max(kBigChangeMinCounts, kBigChangeRel * std::fabs(mLastCwbRaw[c]));
                if (diff > bigThresh) {
                    bigChange = true;
                }
            }
        }

        const int64_t sinceCwbNs = (mLastCwbTimeNs != 0) ? (nowNs - mLastCwbTimeNs) : INT64_MAX;
        const int64_t sinceFallbackNs =
                (mLastFallbackTimeNs != 0) ? (nowNs - mLastFallbackTimeNs) : INT64_MAX;
        const bool cwbBackoffActive = (mHasLastCwb && !mLastCwbValid);
        const int64_t lastIncNs = mLastDbvIncreaseNs.load(std::memory_order_acquire);
        const bool dbvRecentlyIncreased =
                (lastIncNs != 0 && (nowNs - lastIncNs) < kRampSettleNs);
        if (cwbBackoffActive) {
            // While CWB is unavailable (DRM L1 / screen cast), rate-limit CWB retries
            // to 0.5 Hz and throttle fallback updates to 2 Hz.
            if (sinceCwbNs >= kFailedCwbRetryNs) {
                needCwb = true;
            } else if ((dbvChanged || rawChanged) && sinceFallbackNs >= kNormalCwbIntervalNs) {
                needFallbackOnly = true;
            }
        } else if (!mHasLastCwb) {
            needCwb = true;
        } else if (dbvChanged) {
            // Avoid phase-mismatched bleed over-subtraction mid brightening ramp;
            // wait briefly for DBV to settle, capped at kMaxRampDeferNs.
            if (!dbvRecentlyIncreased || bigChange || sinceCwbNs >= kMaxRampDeferNs) {
                needCwb = true;
            }
        } else if (rawChanged && (bigChange || sinceCwbNs >= kNormalCwbIntervalNs)) {
            needCwb = true;
        } else if (!rawChanged && mSettleSamples > 0) {
            // Confirm with one fresh CWB capture to settle the 3-sample median filter
            // without replaying a potentially phase-mismatched cached RGB sample.
            needCwb = true;
            isSettleCapture = true;
        }

        if (needCwb || needFallbackOnly) {
            // In bright sunlight or sensor saturation, worst-case OLED bleed is
            // negligible (<=2% error, below the 5% report deadband); bypass CWB to
            // avoid composer locking and forced SF Refresh() repaints. Low-light
            // Even Dimmer (<50 lux) and channels below whiteBleed always keep CWB.
            const bool allZeroRaw =
                    (raw[0] == 0.0f && raw[1] == 0.0f && raw[2] == 0.0f && raw[3] == 0.0f);
            const bool saturatedRaw =
                    (raw[0] > kSaturationThreshold || raw[1] > kSaturationThreshold ||
                     raw[2] > kSaturationThreshold);
            float directLux = 0.0f;
            if (allZeroRaw) {
                skipCwbDirect = true;
                directLux = 0.0f;
            } else if (saturatedRaw) {
                skipCwbDirect = true;
                const double zeroBleed[4] = {0.0, 0.0, 0.0, 0.0};
                directLux = mProcessor->computeLux(raw, zeroBleed);
            } else {
                double whiteBleed[4] = {0.0, 0.0, 0.0, 0.0};
                const double zeroBleed[4] = {0.0, 0.0, 0.0, 0.0};
                mProcessor->estimateBleed(static_cast<float>(dbv), 1.0f, 1.0f, 1.0f, whiteBleed);
                bool rawAboveBleed = true;
                for (int c = 0; c < 4; ++c) {
                    if (static_cast<double>(raw[c]) < whiteBleed[c]) {
                        rawAboveBleed = false;
                        break;
                    }
                }
                if (rawAboveBleed) {
                    const float minLux = mProcessor->computeLux(raw, whiteBleed);
                    const float maxLux = std::max(minLux, mProcessor->computeLux(raw, zeroBleed));
                    if (minLux >= kCwbSkipMinLux &&
                        (maxLux - minLux) <= kCwbSkipMaxRelSpread * maxLux) {
                        skipCwbDirect = true;
                        directLux = static_cast<float>(
                                std::round(0.5 * (minLux + maxLux) * 10.0) / 10.0);
                    }
                }
            }

            if (skipCwbDirect) {
                needCwb = false;
                needFallbackOnly = false;
                mHasLastCwb = true;
                mLastCwbValid = true;
                mLastCwbDbv = dbv;
                mLastCwbTimeNs = nowNs;
                for (int c = 0; c < 4; ++c) {
                    mLastCwbRaw[c] = raw[c];
                }
                mSettleSamples = 0;
                mLastValidLux = directLux;
                mHasLastValidLux = true;
                shouldReport = mProcessor->filterAndCheckReport(directLux, &reportLux);
            }
        }
    }

    if (skipCwbDirect) {
        if (shouldReport) {
            sendReportedLux(reportLux);
        }
        return;
    }

    if (!needCwb && !needFallbackOnly) {
        return;
    }

    if (needCwb) {
        hasCwb = mCwb && mCwb->captureLinearRgb(&r, &g, &b);

        // Re-check panel state after CWB wait in case display turned off mid-capture.
        if (!mPanelActive.load(std::memory_order_acquire) ||
            mCurrentDbv.load(std::memory_order_acquire) <= 0) {
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mAlgoMutex);
        if (!mPanelActive.load(std::memory_order_acquire)) {
            return;
        }
        if (needCwb) {
            mHasLastCwb = true;
            mLastCwbValid = hasCwb;
            mLastCwbDbv = dbv;
            mLastCwbTimeNs = nowNs;
            for (int c = 0; c < 4; ++c) {
                mLastCwbRaw[c] = raw[c];
            }
            if (hasCwb) {
                mSettleSamples = isSettleCapture ? 0 : 1;
            } else {
                mSettleSamples = 0;
                mLastFallbackTimeNs = nowNs;
            }
        } else if (needFallbackOnly) {
            mLastCwbDbv = dbv;
            mLastFallbackTimeNs = nowNs;
            for (int c = 0; c < 4; ++c) {
                mLastCwbRaw[c] = raw[c];
            }
        }

        float lux = 0.0f;
        if (hasCwb) {
            double bleed[4] = {0.0, 0.0, 0.0, 0.0};
            mProcessor->estimateBleed(static_cast<float>(dbv), r, g, b, bleed);
            lux = mProcessor->computeLux(raw, bleed);
            mLastValidLux = lux;
            mHasLastValidLux = true;
        } else {
            // CWB unavailable (e.g. DRM L1 / cast): true ambient lux lies in
            // [computeLux(raw, whiteBleed), computeLux(raw, 0)]. Clamping the
            // last valid lux into that interval avoids both dark-room spikes
            // from bright UI and lit-room collapses from letterboxed black bars.
            double whiteBleed[4] = {0.0, 0.0, 0.0, 0.0};
            const double zeroBleed[4] = {0.0, 0.0, 0.0, 0.0};
            mProcessor->estimateBleed(static_cast<float>(dbv), 1.0f, 1.0f, 1.0f, whiteBleed);
            const float minLux = mProcessor->computeLux(raw, whiteBleed);
            if (mHasLastValidLux) {
                const float maxLux = std::max(minLux, mProcessor->computeLux(raw, zeroBleed));
                lux = std::clamp(mLastValidLux, minLux, maxLux);
                mLastValidLux = lux;
            } else {
                lux = minLux;
            }
        }
        shouldReport = mProcessor->filterAndCheckReport(lux, &reportLux);
    }

    if (shouldReport) {
        sendReportedLux(reportLux);
    }
}

void RawLightNotifier::updateDisplayState(int powerState, int dbv) {
    const bool active = (powerState == kPanelPowerOn && dbv > 0);
    if (active) {
        setCurrentDbv(dbv);
        mPanelActive.store(true, std::memory_order_release);
        sendBrightness(dbv);

        if (!mSensorEnabled) {
            mLastEventTimeNs.store(0, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mAlgoMutex);
                mHasLastCwb = false;
                mLastCwbValid = false;
                mHasLastValidLux = false;
                mLastValidLux = 0.0f;
                mLastCwbDbv = -1;
                mLastCwbTimeNs = 0;
                mLastFallbackTimeNs = 0;
                mSettleSamples = 0;
                mProcessor->resetFilter();
            }
            Result res = mQueue->enableSensor(mSensorHandle, kSamplePeriodUs, kBatchLatencyUs);
            if (res != Result::OK) {
                res = mQueue->enableSensor(mSensorHandle, kSamplePeriodUs, 0);
            }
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
        setCurrentDbv(0);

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
            mHasLastCwb = false;
            mLastCwbValid = false;
            mHasLastValidLux = false;
            mLastValidLux = 0.0f;
            mLastCwbDbv = -1;
            mLastCwbTimeNs = 0;
            mLastFallbackTimeNs = 0;
            mSettleSamples = 0;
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

    const int wakeFd = stopFd();
    struct pollfd pollfds[3] = {
            {.fd = powerFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
            {.fd = dbvFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
            {.fd = wakeFd, .events = POLLIN, .revents = 0},
    };
    const nfds_t nfds = (wakeFd >= 0) ? 3 : 2;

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
        int rc = poll(pollfds, nfds, wakeFd >= 0 ? -1 : 500);
        if (rc < 0) {
            if (errno == EINTR) continue;
            PLOG(ERROR) << "failed to poll display sysfs nodes";
            continue;
        }
        if (wakeFd >= 0 && (pollfds[2].revents & POLLIN)) {
            break;
        }
        if (rc == 0) {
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
