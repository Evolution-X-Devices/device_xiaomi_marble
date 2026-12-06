/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "UdalsAlgo.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

namespace marble_udals {

namespace {

constexpr float kMaxLux = 90000.0f;
constexpr float kSaturationThreshold = 16774832.0f;
constexpr double kLuxDivisor = 51200.0;
constexpr float kMaxDbv = 4095.0f;
constexpr double kHbmDbvSpan = 2048.0;

// Minimal self-contained JSON value/parser so UdalsAlgo stays dependency-free
// and testable on host without Android-only libraries.
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    std::string str;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;

    const JsonValue* get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }
};

class JsonParser {
  public:
    explicit JsonParser(const std::string& input) : mIn(input) {}

    bool parse(JsonValue* out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return mPos == mIn.size();
    }

  private:
    void skipWs() {
        while (mPos < mIn.size() && std::isspace(static_cast<unsigned char>(mIn[mPos]))) {
            ++mPos;
        }
    }

    bool parseValue(JsonValue* out) {
        skipWs();
        if (mPos >= mIn.size()) return false;
        char c = mIn[mPos];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            out->type = JsonValue::Type::String;
            return parseString(&out->str);
        }
        if (c == 't' && mIn.compare(mPos, 4, "true") == 0) {
            mPos += 4;
            out->type = JsonValue::Type::Bool;
            return true;
        }
        if (c == 'f' && mIn.compare(mPos, 5, "false") == 0) {
            mPos += 5;
            out->type = JsonValue::Type::Bool;
            return true;
        }
        if (c == 'n' && mIn.compare(mPos, 4, "null") == 0) {
            mPos += 4;
            out->type = JsonValue::Type::Null;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(out);
        }
        return false;
    }

    bool parseString(std::string* out) {
        if (mPos >= mIn.size() || mIn[mPos] != '"') return false;
        ++mPos;
        out->clear();
        while (mPos < mIn.size()) {
            char c = mIn[mPos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (mPos >= mIn.size()) return false;
                char esc = mIn[mPos++];
                switch (esc) {
                    case '"':
                    case '\\':
                    case '/':
                        out->push_back(esc);
                        break;
                    case 'n':
                        out->push_back('\n');
                        break;
                    case 'r':
                        out->push_back('\r');
                        break;
                    case 't':
                        out->push_back('\t');
                        break;
                    default:
                        out->push_back(esc);
                        break;
                }
            } else {
                out->push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonValue* out) {
        size_t start = mPos;
        if (mIn[mPos] == '-') ++mPos;
        while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) ++mPos;
        if (mPos < mIn.size() && mIn[mPos] == '.') {
            ++mPos;
            while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) {
                ++mPos;
            }
        }
        if (mPos < mIn.size() && (mIn[mPos] == 'e' || mIn[mPos] == 'E')) {
            ++mPos;
            if (mPos < mIn.size() && (mIn[mPos] == '+' || mIn[mPos] == '-')) ++mPos;
            while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) {
                ++mPos;
            }
        }
        out->type = JsonValue::Type::Number;
        out->str = mIn.substr(start, mPos - start);
        return mPos > start;
    }

    bool parseArray(JsonValue* out) {
        if (mIn[mPos] != '[') return false;
        ++mPos;
        out->type = JsonValue::Type::Array;
        out->arr.clear();
        skipWs();
        if (mPos < mIn.size() && mIn[mPos] == ']') {
            ++mPos;
            return true;
        }
        while (mPos < mIn.size()) {
            JsonValue elem;
            if (!parseValue(&elem)) return false;
            out->arr.push_back(std::move(elem));
            skipWs();
            if (mPos >= mIn.size()) return false;
            if (mIn[mPos] == ']') {
                ++mPos;
                return true;
            }
            if (mIn[mPos] != ',') return false;
            ++mPos;
        }
        return false;
    }

    bool parseObject(JsonValue* out) {
        if (mIn[mPos] != '{') return false;
        ++mPos;
        out->type = JsonValue::Type::Object;
        out->obj.clear();
        skipWs();
        if (mPos < mIn.size() && mIn[mPos] == '}') {
            ++mPos;
            return true;
        }
        while (mPos < mIn.size()) {
            skipWs();
            std::string key;
            if (!parseString(&key)) return false;
            skipWs();
            if (mPos >= mIn.size() || mIn[mPos] != ':') return false;
            ++mPos;
            JsonValue val;
            if (!parseValue(&val)) return false;
            out->obj.emplace(std::move(key), std::move(val));
            skipWs();
            if (mPos >= mIn.size()) return false;
            if (mIn[mPos] == '}') {
                ++mPos;
                return true;
            }
            if (mIn[mPos] != ',') return false;
            ++mPos;
        }
        return false;
    }

    const std::string& mIn;
    size_t mPos = 0;
};

bool parseCsvDoubles(const std::string& s, std::vector<double>* out) {
    out->clear();
    std::stringstream ss(s);
    std::string token;
    while (std::getline(ss, token, ',')) {
        char* end = nullptr;
        double val = std::strtod(token.c_str(), &end);
        if (end == token.c_str()) return false;
        out->push_back(val);
    }
    return !out->empty();
}

bool parseCalibrationArray(const JsonValue* arrVal, std::vector<CalibrationPoint>* out) {
    if (!arrVal || arrVal->type != JsonValue::Type::Array || arrVal->arr.empty()) {
        return false;
    }
    out->clear();
    out->reserve(arrVal->arr.size());
    std::vector<double> vals;
    for (const auto& entry : arrVal->arr) {
        if (entry.type != JsonValue::Type::String) return false;
        if (!parseCsvDoubles(entry.str, &vals) || vals.size() < 5) return false;
        CalibrationPoint pt;
        pt.dbv = static_cast<float>(vals[0]);
        for (int i = 0; i < 4; ++i) {
            pt.ch[i] = static_cast<float>(vals[i + 1]);
        }
        out->push_back(pt);
    }
    std::sort(out->begin(), out->end(),
              [](const CalibrationPoint& a, const CalibrationPoint& b) { return a.dbv < b.dbv; });
    return !out->empty();
}

}  // namespace

RoiRect UdalsConfig::computeCwbRoi(int panelWidth, int panelHeight) const {
    int rMax = std::max({radii[0], radii[1], radii[2], 1});
    // Width multiple of 64 px (256B aligned for RGBA_8888), height multiple of 4 px.
    int width = ((2 * rMax + 4) + 63) & ~63;
    int height = ((2 * rMax + 4) + 3) & ~3;
    width = std::min(width, panelWidth);
    height = std::min(height, panelHeight);

    int left = (centerX - width / 2) & ~1;
    int top = (centerY - height / 2) & ~1;
    left = std::clamp(left, 0, std::max(0, panelWidth - width));
    top = std::clamp(top, 0, std::max(0, panelHeight - height));

    return RoiRect{left, top, left + width, top + height};
}

bool loadUdalsConfig(const std::string& path, UdalsConfig* out) {
    if (!out) return false;

    std::ifstream file(path);
    if (!file.is_open()) return false;
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string content = buffer.str();

    JsonValue root;
    JsonParser parser(content);
    if (!parser.parse(&root)) return false;

    const JsonValue* als = root.get("Als");
    if (!als) return false;

    UdalsConfig cfg;

    // 1. CWB center & radii
    if (const JsonValue* cwb = als->get("cwbInfo")) {
        std::vector<double> vals;
        if (const JsonValue* center = cwb->get("Center");
            center && center->type == JsonValue::Type::String &&
            parseCsvDoubles(center->str, &vals) && vals.size() >= 2) {
            cfg.centerX = static_cast<int>(std::lround(vals[0]));
            cfg.centerY = static_cast<int>(std::lround(vals[1]));
        }
        if (const JsonValue* radius = cwb->get("Radius");
            radius && radius->type == JsonValue::Type::String &&
            parseCsvDoubles(radius->str, &vals) && vals.size() >= 3) {
            cfg.radii[0] = static_cast<int>(std::lround(vals[0]));
            cfg.radii[1] = static_cast<int>(std::lround(vals[1]));
            cfg.radii[2] = static_cast<int>(std::lround(vals[2]));
            std::sort(cfg.radii, cfg.radii + 3);
        }
    }

    // 2. Calibration LUTs (sns_tcs3701)
    const JsonValue* cali = als->get("panel_Info_cali_ori");
    if (!cali) return false;
    if (!parseCalibrationArray(cali->get("data_w"), &cfg.lutW) ||
        !parseCalibrationArray(cali->get("data_r"), &cfg.lutR) ||
        !parseCalibrationArray(cali->get("data_g"), &cfg.lutG) ||
        !parseCalibrationArray(cali->get("data_b"), &cfg.lutB)) {
        return false;
    }

    // 3. Lux channel coefficients
    if (const JsonValue* coef = als->get("channel_coef")) {
        std::vector<double> vals;
        if (const JsonValue* coefData = coef->get("coef_data");
            coefData && coefData->type == JsonValue::Type::String &&
            parseCsvDoubles(coefData->str, &vals) && vals.size() >= 5) {
            for (int i = 0; i < 5; ++i) {
                cfg.channelCoef[i] = vals[i];
            }
        }
    }

    *out = std::move(cfg);
    return true;
}

UdalsConfig makeFallbackMarbleConfig() {
    UdalsConfig cfg;
    cfg.lutW = {
            {0.0f, {0.0f, 0.0f, 0.0f, 0.0f}},
            {2047.0f, {7605.258f, 3505.119f, 2955.100f, 1425.048f}},
    };
    cfg.lutR = {
            {0.0f, {0.0f, 0.0f, 0.0f, 0.0f}},
            {2047.0f, {2855.097f, 2720.092f, 250.008f, 125.004f}},
    };
    cfg.lutG = {
            {0.0f, {0.0f, 0.0f, 0.0f, 0.0f}},
            {2047.0f, {3895.132f, 770.026f, 2465.084f, 655.022f}},
    };
    cfg.lutB = {
            {0.0f, {0.0f, 0.0f, 0.0f, 0.0f}},
            {2047.0f, {1030.035f, 70.002f, 315.011f, 695.024f}},
    };
    return cfg;
}

UdalsProcessor::UdalsProcessor(const UdalsConfig& config, int panelWidth, int panelHeight)
    : mConfig(config), mRoi(config.computeCwbRoi(panelWidth, panelHeight)) {
    for (int i = 0; i < 256; ++i) {
        mGammaLut[i] = static_cast<float>(std::pow(static_cast<double>(i) / 255.0, 2.2));
    }

    const int r0 = mConfig.radii[0];
    const int r1 = mConfig.radii[1];
    const int r2 = mConfig.radii[2];
    const int r0Sq = r0 * r0;
    const int r1Sq = r1 * r1;
    const int r2Sq = r2 * r2;

    mSamples.reserve(static_cast<size_t>(3.2 * r2Sq));
    for (int dy = -r2; dy <= r2; ++dy) {
        int py = (mConfig.centerY + dy) - mRoi.top;
        if (py < 0 || py >= mRoi.height()) continue;
        for (int dx = -r2; dx <= r2; ++dx) {
            int dSq = dx * dx + dy * dy;
            if (dSq > r2Sq) continue;
            int px = (mConfig.centerX + dx) - mRoi.left;
            if (px < 0 || px >= mRoi.width()) continue;

            float weight = (dSq <= r0Sq) ? 3.0f : (dSq <= r1Sq) ? 2.0f : 1.0f;
            mSamples.push_back(
                    SamplePixel{static_cast<int16_t>(px), static_cast<int16_t>(py), weight});
            mTotalWeight += weight;
        }
    }
}

bool UdalsProcessor::sampleRgbaBuffer(const uint8_t* data, uint32_t width, uint32_t height,
                                      uint32_t stridePixels, float* outR, float* outG,
                                      float* outB) const {
    if (!data || !outR || !outG || !outB || mTotalWeight <= 0.0 ||
        width < static_cast<uint32_t>(mRoi.width()) ||
        height < static_cast<uint32_t>(mRoi.height()) || stridePixels < width) {
        return false;
    }

    double sumR = 0.0;
    double sumG = 0.0;
    double sumB = 0.0;
    const size_t strideBytes = static_cast<size_t>(stridePixels) * 4u;

    for (const auto& s : mSamples) {
        const uint8_t* px = data + static_cast<size_t>(s.y) * strideBytes +
                            static_cast<size_t>(s.x) * 4u;
        sumR += static_cast<double>(s.weight) * mGammaLut[px[0]];
        sumG += static_cast<double>(s.weight) * mGammaLut[px[1]];
        sumB += static_cast<double>(s.weight) * mGammaLut[px[2]];
    }

    *outR = static_cast<float>(std::clamp(sumR / mTotalWeight, 0.0, 1.0));
    *outG = static_cast<float>(std::clamp(sumG / mTotalWeight, 0.0, 1.0));
    *outB = static_cast<float>(std::clamp(sumB / mTotalWeight, 0.0, 1.0));
    return true;
}

void UdalsProcessor::interpolateLut(const std::vector<CalibrationPoint>& lut, float dbv,
                                    double outCh[4]) {
    if (lut.empty() || dbv <= 0.0f) {
        outCh[0] = outCh[1] = outCh[2] = outCh[3] = 0.0;
        return;
    }

    if (dbv <= lut.front().dbv) {
        if (lut.front().dbv <= 0.0f) {
            for (int c = 0; c < 4; ++c) outCh[c] = lut.front().ch[c];
        } else {
            double frac = static_cast<double>(dbv) / static_cast<double>(lut.front().dbv);
            for (int c = 0; c < 4; ++c) outCh[c] = lut.front().ch[c] * frac;
        }
        return;
    }

    if (dbv >= lut.back().dbv) {
        // Above normal max DBV (2047 = 500 nits), marble HBM scales linearly up to
        // 4095 = 1000 nits (display_id_4630946370515662722.xml).
        double clamped = static_cast<double>(std::min(dbv, kMaxDbv));
        double scale = 1.0 + std::max(0.0, clamped - static_cast<double>(lut.back().dbv)) /
                                     kHbmDbvSpan;
        for (int c = 0; c < 4; ++c) {
            outCh[c] = static_cast<double>(lut.back().ch[c]) * scale;
        }
        return;
    }

    auto upper = std::lower_bound(
            lut.begin(), lut.end(), dbv,
            [](const CalibrationPoint& pt, float target) { return pt.dbv < target; });
    auto lower = upper - 1;
    double span = static_cast<double>(upper->dbv - lower->dbv);
    double t = (span > 0.0) ? (static_cast<double>(dbv - lower->dbv) / span) : 0.0;
    for (int c = 0; c < 4; ++c) {
        outCh[c] = static_cast<double>(lower->ch[c]) +
                   t * (static_cast<double>(upper->ch[c]) - static_cast<double>(lower->ch[c]));
    }
}

void UdalsProcessor::estimateBleed(float dbv, float r, float g, float b, double outBleed[4]) const {
    if (dbv <= 0.0f || (r <= 0.0f && g <= 0.0f && b <= 0.0f)) {
        outBleed[0] = outBleed[1] = outBleed[2] = outBleed[3] = 0.0;
        return;
    }

    double lw[4], lr[4], lg[4], lb[4];
    interpolateLut(mConfig.lutW, dbv, lw);
    interpolateLut(mConfig.lutR, dbv, lr);
    interpolateLut(mConfig.lutG, dbv, lg);
    interpolateLut(mConfig.lutB, dbv, lb);

    // RGBW decomposition: exact on Black, White, R, G, B and all neutral grays.
    double cr = std::clamp(static_cast<double>(r), 0.0, 1.0);
    double cg = std::clamp(static_cast<double>(g), 0.0, 1.0);
    double cb = std::clamp(static_cast<double>(b), 0.0, 1.0);
    double w = std::min({cr, cg, cb});
    double rr = cr - w;
    double gg = cg - w;
    double bb = cb - w;

    for (int c = 0; c < 4; ++c) {
        outBleed[c] = w * lw[c] + rr * lr[c] + gg * lg[c] + bb * lb[c];
    }
}

float UdalsProcessor::computeLux(const float raw[4], const double bleed[4]) const {
    if (raw[0] > kSaturationThreshold || raw[1] > kSaturationThreshold ||
        raw[2] > kSaturationThreshold) {
        return kMaxLux;
    }

    double corr[4];
    for (int c = 0; c < 4; ++c) {
        corr[c] = std::max(0.0, static_cast<double>(raw[c]) - bleed[c]);
    }

    const double* coef = mConfig.channelCoef;
    double lux = coef[0] *
                 (coef[1] * corr[0] + coef[2] * corr[1] + coef[3] * corr[2] + coef[4] * corr[3]) /
                 kLuxDivisor;

    if (!std::isfinite(lux) || lux < 0.0) {
        return 0.0f;
    }
    if (lux > static_cast<double>(kMaxLux)) {
        return kMaxLux;
    }
    return static_cast<float>(std::round(lux * 10.0) / 10.0);
}

void UdalsProcessor::resetFilter() {
    mWindowCount = 0;
    mWindowIdx = 0;
    mLastReportedLux = -1.0f;
}

bool UdalsProcessor::filterAndCheckReport(float rawLux, float* outLux) {
    mWindow[mWindowIdx] = rawLux;
    mWindowIdx = (mWindowIdx + 1) % 3;
    if (mWindowCount < 3) {
        ++mWindowCount;
    }

    float filtered = rawLux;
    if (mWindowCount == 2) {
        filtered = static_cast<float>(std::round((mWindow[0] + mWindow[1]) * 5.0) / 10.0);
    } else if (mWindowCount == 3) {
        float a = mWindow[0];
        float b = mWindow[1];
        float c = mWindow[2];
        if (a > b) std::swap(a, b);
        if (b > c) std::swap(b, c);
        if (a > b) std::swap(a, b);
        filtered = b;
    }

    bool shouldReport = false;
    if (mLastReportedLux < 0.0f) {
        shouldReport = true;
    } else if (filtered == 0.0f && mLastReportedLux > 0.0f) {
        shouldReport = true;
    } else {
        float threshold = std::max(0.5f, mLastReportedLux * 0.05f);
        if (std::fabs(filtered - mLastReportedLux) >= threshold) {
            shouldReport = true;
        }
    }

    if (!shouldReport) {
        return false;
    }

    mLastReportedLux = filtered;
    if (outLux) {
        *outLux = filtered;
    }
    return true;
}

}  // namespace marble_udals
