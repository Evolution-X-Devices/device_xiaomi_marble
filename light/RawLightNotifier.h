/*
 * Copyright (C) 2024-2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>

#include "SensorNotifier.h"
#include "UdalsAlgo.h"

class RawLightNotifier : public SensorNotifier {
  public:
    explicit RawLightNotifier(sp<ISensorManager> manager);
    ~RawLightNotifier() override;

    void handleRawLightEvent(const float raw[4], int64_t eventTimestampNs);

  protected:
    void notify() override;

  private:
    class CwbCapture;

    struct EndedDbv {
        int64_t endNs;
        int dbv;
    };

    void setCurrentDbv(int dbv);
    int peakDbv(int64_t sampleNs);
    void pruneDbvHistoryLocked(int64_t nowNs);
    void updateDisplayState(int powerState, int dbv);
    void sendBrightness(int dbv);
    void sendReportedLux(float lux);

    std::unique_ptr<marble_udals::UdalsProcessor> mProcessor;
    std::unique_ptr<CwbCapture> mCwb;
    std::mutex mAlgoMutex;
    std::mutex mSscMutex;
    std::mutex mDbvMutex;
    std::deque<EndedDbv> mDbvHistory;
    std::atomic<bool> mPanelActive{false};
    std::atomic<int> mCurrentDbv{0};
    std::atomic<int64_t> mLastDbvIncreaseNs{0};
    std::atomic<int64_t> mLastEventTimeNs{0};
    bool mHasLastCwb = false;
    bool mLastCwbValid = false;
    bool mHasLastValidLux = false;
    float mLastValidLux = 0.0f;
    int mLastCwbDbv = -1;
    int64_t mLastCwbTimeNs = 0;
    int64_t mLastFallbackTimeNs = 0;
    float mLastCwbRaw[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int mSettleSamples = 0;
    bool mSensorEnabled = false;
    int mLastSentDbv = -1;
};
