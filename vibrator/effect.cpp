/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2022-2026 The LineageOS Project
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above
 *       copyright notice, this list of conditions and the following
 *       disclaimer in the documentation and/or other materials provided
 *       with the distribution.
 *     * Neither the name of The Linux Foundation nor the names of its
 *       contributors may be used to endorse or promote products derived
 *       from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
 * OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#define LOG_TAG "libqtivibratoreffect.marble"

#include <aidl/android/hardware/vibrator/CompositePrimitive.h>
#include <aidl/android/hardware/vibrator/Effect.h>
#include <android-base/logging.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "effect.h"

using aidl::android::hardware::vibrator::CompositePrimitive;
using aidl::android::hardware::vibrator::Effect;

namespace {

constexpr uint32_t kDefaultPlayRateHz = 24000;
constexpr uint32_t kDoubleClickGapMs = 50;
constexpr uint32_t kPrimitiveMask = (1u << 15);
constexpr float kSlowRiseGain = 3.0f;
constexpr float kLowTickGain = 0.55f;

void scaleFifoSamples(std::vector<int8_t>& fifoData, float gain) {
    for (int8_t& sample : fifoData) {
        const long scaled = std::lround(static_cast<float>(sample) * gain);
        sample = static_cast<int8_t>(std::clamp(scaled, -127L, 127L));
    }
}

constexpr int8_t kNoopData[10] = {0};
const effect_stream kNoopStream(static_cast<uint32_t>(CompositePrimitive::NOOP), sizeof(kNoopData),
                                kDefaultPlayRateHz, kNoopData);

std::mutex sEffectMutex;
std::unordered_map<uint32_t, effect_stream> sEffectStreams;
std::unordered_map<uint32_t, std::vector<int8_t>> sEffectFifoData;

std::unique_ptr<effect_stream> readEffectStreamFromFile(uint32_t uniqueEffectId) {
    std::filesystem::path filePath;
    uint32_t effectId = uniqueEffectId & ~kPrimitiveMask;

    if ((uniqueEffectId & kPrimitiveMask) != 0) {
        filePath = "/vendor/etc/vibrator/primitive_effect_" + std::to_string(effectId) + ".bin";
    } else {
        filePath = "/vendor/etc/vibrator/effect_" + std::to_string(effectId) + ".bin";
    }

    LOG(VERBOSE) << "Reading fifo data for effect " << effectId << " from " << filePath;

    std::ifstream data(filePath, std::ios::in | std::ios::binary);
    if (!data.is_open()) {
        LOG(VERBOSE) << "No waveform file " << filePath << " for effect " << effectId;
        return nullptr;
    }

    std::error_code ec;
    auto fileSize = std::filesystem::file_size(filePath, ec);
    if (ec || fileSize == 0 || fileSize > UINT32_MAX) {
        LOG(ERROR) << "Invalid file size for " << filePath;
        return nullptr;
    }

    std::vector<int8_t> fifoData(static_cast<size_t>(fileSize));
    if (!data.read(reinterpret_cast<char*>(fifoData.data()), fileSize)) {
        LOG(ERROR) << "Failed to read " << filePath;
        return nullptr;
    }

    if (uniqueEffectId == (kPrimitiveMask | static_cast<uint32_t>(CompositePrimitive::SLOW_RISE))) {
        scaleFifoSamples(fifoData, kSlowRiseGain);
    } else if (uniqueEffectId ==
               (kPrimitiveMask | static_cast<uint32_t>(CompositePrimitive::LOW_TICK))) {
        scaleFifoSamples(fifoData, kLowTickGain);
    }

    auto result = sEffectFifoData.emplace(uniqueEffectId, std::move(fifoData));

    return std::make_unique<effect_stream>(effectId, static_cast<uint32_t>(fileSize),
                                           kDefaultPlayRateHz, result.first->second.data());
}

std::unique_ptr<effect_stream> duplicateEffect(const effect_stream* effectStream,
                                               uint32_t newEffectId) {
    if (effectStream == nullptr || effectStream->length == 0 || effectStream->data == nullptr) {
        return nullptr;
    }

    const uint32_t gapLength = (effectStream->play_rate_hz * kDoubleClickGapMs) / 1000;
    const uint32_t newEffectLength = (effectStream->length * 2) + gapLength;
    std::vector<int8_t> fifoData(newEffectLength, 0);

    std::copy(effectStream->data, effectStream->data + effectStream->length, fifoData.begin());
    std::copy(effectStream->data, effectStream->data + effectStream->length,
              fifoData.begin() + effectStream->length + gapLength);

    auto result = sEffectFifoData.emplace(newEffectId, std::move(fifoData));

    return std::make_unique<effect_stream>(newEffectId, newEffectLength, effectStream->play_rate_hz,
                                           result.first->second.data());
}

const effect_stream* getEffectStreamLocked(uint32_t effectId) {
    if (effectId == (kPrimitiveMask | static_cast<uint32_t>(CompositePrimitive::NOOP))) {
        return &kNoopStream;
    }

    auto it = sEffectStreams.find(effectId);
    if (it != sEffectStreams.end()) {
        return &it->second;
    }

    std::unique_ptr<effect_stream> newEffectStream = readEffectStreamFromFile(effectId);
    if (newEffectStream) {
        auto result = sEffectStreams.emplace(effectId, *newEffectStream);
        return &result.first->second;
    }

    if (effectId == static_cast<uint32_t>(Effect::DOUBLE_CLICK)) {
        LOG(VERBOSE) << "Synthesizing DOUBLE_CLICK from CLICK waveform";
        newEffectStream =
                duplicateEffect(getEffectStreamLocked(static_cast<uint32_t>(Effect::CLICK)),
                                static_cast<uint32_t>(Effect::DOUBLE_CLICK));
        if (newEffectStream) {
            auto result = sEffectStreams.emplace(effectId, *newEffectStream);
            return &result.first->second;
        }
    }

    return nullptr;
}

}  // namespace

const struct effect_stream* get_effect_stream(uint32_t effectId) {
    std::lock_guard<std::mutex> lock(sEffectMutex);
    return getEffectStreamLocked(effectId);
}
