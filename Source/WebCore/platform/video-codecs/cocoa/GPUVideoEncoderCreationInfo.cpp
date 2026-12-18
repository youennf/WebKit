/*
 * Copyright (C) 2026 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "GPUVideoEncoder.h"

#include "HEVCUtilities.h"
#include <wtf/Borrow.h>
#include <wtf/StdLibExtras.h>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/text/StringView.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

// Ported from webrtc::H264Profile/H264Level (api/video_codecs/h264_profile_level_id.h).
enum class H264Profile {
    ConstrainedBaseline,
    Baseline,
    Main,
    ConstrainedHigh,
    High,
    PredictiveHigh444,
};

enum class H264Level : uint8_t {
    Level1_b = 0,
    Level1 = 10,
    Level1_1 = 11,
    Level1_2 = 12,
    Level1_3 = 13,
    Level2 = 20,
    Level2_1 = 21,
    Level2_2 = 22,
    Level3 = 30,
    Level3_1 = 31,
    Level3_2 = 32,
    Level4 = 40,
    Level4_1 = 41,
    Level4_2 = 42,
    Level5 = 50,
    Level5_1 = 51,
    Level5_2 = 52
};

struct H264ProfileLevelId {
    H264Profile profile;
    H264Level level;
};

namespace {

// Bit pattern matcher for profile_iop, e.g. "x1xx0000" where 'x' matches either 0 or 1.
// Ported from libwebrtc api/video_codecs/h264_profile_level_id.cc.
class BitPattern {
public:
    constexpr BitPattern(const char (&str)[9])
        : m_mask(~byteMaskString('x', str))
        , m_maskedValue(byteMaskString('1', str))
    {
    }

    NODELETE bool isMatch(uint8_t value) const { return m_maskedValue == (value & m_mask); }

private:
    NODELETE static constexpr uint8_t byteMaskString(char c, const char (&str)[9])
    {
        return (str[0] == c) << 7 | (str[1] == c) << 6 | (str[2] == c) << 5 | (str[3] == c) << 4
            | (str[4] == c) << 3 | (str[5] == c) << 2 | (str[6] == c) << 1 | (str[7] == c) << 0;
    }

    uint8_t m_mask;
    uint8_t m_maskedValue;
};

struct ProfilePattern {
    uint8_t profileIDC;
    BitPattern profileIOP;
    H264Profile profile;
};

// This is from https://tools.ietf.org/html/rfc6184#section-8.1.
constexpr ProfilePattern profilePatterns[] = {
    { 0x42, BitPattern("x1xx0000"), H264Profile::ConstrainedBaseline },
    { 0x4D, BitPattern("1xxx0000"), H264Profile::ConstrainedBaseline },
    { 0x58, BitPattern("11xx0000"), H264Profile::ConstrainedBaseline },
    { 0x42, BitPattern("x0xx0000"), H264Profile::Baseline },
    { 0x58, BitPattern("10xx0000"), H264Profile::Baseline },
    { 0x4D, BitPattern("0x0x0000"), H264Profile::Main },
    { 0x64, BitPattern("00000000"), H264Profile::High },
    { 0x64, BitPattern("00001100"), H264Profile::ConstrainedHigh },
    { 0xF4, BitPattern("00000000"), H264Profile::PredictiveHigh444 },
};

// For level_idc=11 and profile_idc=0x42, 0x4D, or 0x58, the constraint set3 flag specifies if level 1b or level 1.1 is used.
constexpr uint8_t constraintSet3Flag = 0x10;

}

// Ported from libwebrtc api/video_codecs/h264_profile_level_id.cc.
static std::optional<H264ProfileLevelId> parseH264ProfileLevelId(StringView str)
{
    auto profileLevelIdNumeric = parseInteger<uint32_t>(str, 16);
    if (!profileLevelIdNumeric || str.length() != 6 || !*profileLevelIdNumeric)
        return { };

    uint8_t levelIDC = *profileLevelIdNumeric & 0xFF;
    uint8_t profileIOP = (*profileLevelIdNumeric >> 8) & 0xFF;
    uint8_t profileIDC = (*profileLevelIdNumeric >> 16) & 0xFF;

    H264Level level;
    switch (static_cast<H264Level>(levelIDC)) {
    case H264Level::Level1_1:
        level = (profileIOP & constraintSet3Flag) ? H264Level::Level1_b : H264Level::Level1_1;
        break;
    case H264Level::Level1:
    case H264Level::Level1_2:
    case H264Level::Level1_3:
    case H264Level::Level2:
    case H264Level::Level2_1:
    case H264Level::Level2_2:
    case H264Level::Level3:
    case H264Level::Level3_1:
    case H264Level::Level3_2:
    case H264Level::Level4:
    case H264Level::Level4_1:
    case H264Level::Level4_2:
    case H264Level::Level5:
    case H264Level::Level5_1:
    case H264Level::Level5_2:
        level = static_cast<H264Level>(levelIDC);
        break;
    default:
        return { };
    }

    for (auto& pattern : profilePatterns) {
        if (profileIDC == pattern.profileIDC && pattern.profileIOP.isMatch(profileIOP))
            return H264ProfileLevelId { pattern.profile, level };
    }

    return { };
}

static GPUVideoEncoderProfileLevel profileLevelFromH264ProfileLevelId(const H264ProfileLevelId& profileLevelId)
{
    switch (profileLevelId.profile) {
    case H264Profile::ConstrainedBaseline:
    case H264Profile::Baseline:
        switch (profileLevelId.level) {
        case H264Level::Level3:
            return GPUVideoEncoderProfileLevel::H264Baseline3_0;
        case H264Level::Level3_1:
            return GPUVideoEncoderProfileLevel::H264Baseline3_1;
        case H264Level::Level3_2:
            return GPUVideoEncoderProfileLevel::H264Baseline3_2;
        case H264Level::Level4:
            return GPUVideoEncoderProfileLevel::H264Baseline4_0;
        case H264Level::Level4_1:
            return GPUVideoEncoderProfileLevel::H264Baseline4_1;
        case H264Level::Level4_2:
            return GPUVideoEncoderProfileLevel::H264Baseline4_2;
        case H264Level::Level5:
            return GPUVideoEncoderProfileLevel::H264Baseline5_0;
        case H264Level::Level5_1:
            return GPUVideoEncoderProfileLevel::H264Baseline5_1;
        case H264Level::Level5_2:
            return GPUVideoEncoderProfileLevel::H264Baseline5_2;
        default:
            return GPUVideoEncoderProfileLevel::H264BaselineAutoLevel;
        }
    case H264Profile::Main:
        switch (profileLevelId.level) {
        case H264Level::Level3:
            return GPUVideoEncoderProfileLevel::H264Main3_0;
        case H264Level::Level3_1:
            return GPUVideoEncoderProfileLevel::H264Main3_1;
        case H264Level::Level3_2:
            return GPUVideoEncoderProfileLevel::H264Main3_2;
        case H264Level::Level4:
            return GPUVideoEncoderProfileLevel::H264Main4_0;
        case H264Level::Level4_1:
            return GPUVideoEncoderProfileLevel::H264Main4_1;
        case H264Level::Level4_2:
            return GPUVideoEncoderProfileLevel::H264Main4_2;
        case H264Level::Level5:
            return GPUVideoEncoderProfileLevel::H264Main5_0;
        case H264Level::Level5_1:
            return GPUVideoEncoderProfileLevel::H264Main5_1;
        case H264Level::Level5_2:
            return GPUVideoEncoderProfileLevel::H264Main5_2;
        default:
            return GPUVideoEncoderProfileLevel::H264MainAutoLevel;
        }
    case H264Profile::ConstrainedHigh:
    case H264Profile::High:
        // FIXME: Consider setting a more precise profile, at least for webcodecs.
        return GPUVideoEncoderProfileLevel::H264HighAutoLevel;
    case H264Profile::PredictiveHigh444:
        return GPUVideoEncoderProfileLevel::H264HighAutoLevel;
    }

    return GPUVideoEncoderProfileLevel::H264BaselineAutoLevel;
}

static H264ProfileLevelId computeH264ProfileLevelId(const Vector<std::pair<String, String>>& parameters)
{
    // https://datatracker.ietf.org/doc/html/rfc6184#section-8.1: default to Constrained Baseline Level 3.1 when profile-level-id is absent.
    H264ProfileLevelId profileLevelId { H264Profile::ConstrainedBaseline, H264Level::Level3_1 };
    for (auto& parameter : parameters) {
        if (equalLettersIgnoringASCIICase(parameter.first, "profile-level-id"_s)) {
            if (auto parsed = parseH264ProfileLevelId(parameter.second))
                profileLevelId = *parsed;
            break;
        }
    }
    return profileLevelId;
}

// Table A-1 of the H.264 spec: MaxBR for a given level, in kbit/s (level 2 uses 4000 as libwebrtc's RTCVideoEncoderH264 did, the spec says 2000).
static uint32_t h264MaxBitrateKbps(H264Level level)
{
    switch (level) {
    case H264Level::Level1:
        return 64;
    case H264Level::Level1_b:
        return 128;
    case H264Level::Level1_1:
        return 192;
    case H264Level::Level1_2:
        return 384;
    case H264Level::Level1_3:
        return 768;
    case H264Level::Level2:
    case H264Level::Level2_1:
    case H264Level::Level2_2:
        return 4000;
    case H264Level::Level3:
        return 10000;
    case H264Level::Level3_1:
        return 14000;
    case H264Level::Level3_2:
    case H264Level::Level4:
        return 20000;
    case H264Level::Level4_1:
    case H264Level::Level4_2:
        return 50000;
    case H264Level::Level5:
        return 135000;
    case H264Level::Level5_1:
    case H264Level::Level5_2:
        return 240000;
    }
    ASSERT_NOT_REACHED();
    return 0;
}

static std::optional<HEVCParameters> hevcParametersFromFormatParameters(const Vector<std::pair<String, String>>& parameters)
{
    // https://datatracker.ietf.org/doc/html/rfc7798#section-7.1
    std::optional<HEVCParameters> hevcParameters;
    String interopConstraints;
    std::optional<uint8_t> levelIDC;
    std::optional<uint8_t> tierFlag;
    for (auto& [name, value] : borrow(parameters).get()) {
        if (equalLettersIgnoringASCIICase(name, "profile-id"_s)) {
            auto profileIDC = parseInteger<uint8_t>(value);
            if (!profileIDC)
                return { };
            hevcParameters = HEVCParameters { };
            hevcParameters->generalProfileIDC = *profileIDC;
        } else if (equalLettersIgnoringASCIICase(name, "interop-constraints"_s))
            interopConstraints = value;
        else if (equalLettersIgnoringASCIICase(name, "level-id"_s))
            levelIDC = parseInteger<uint8_t>(value);
        else if (equalLettersIgnoringASCIICase(name, "tier-flag"_s))
            tierFlag = parseInteger<uint8_t>(value);
    }
    if (!hevcParameters)
        return { };

    hevcParameters->generalLevelIDC = levelIDC.value_or(93);
    hevcParameters->generalTierFlag = tierFlag.value_or(0);

    auto& flags = hevcParameters->generalConstraintIndicatorFlags;
    if (interopConstraints.length() != 2 * flags.size())
        return hevcParameters;
    for (size_t i = 0; i < flags.size(); ++i) {
        auto flag = parseInteger<uint8_t>(StringView { interopConstraints }.substring(2 * i, 2), 16);
        if (!flag)
            return { };
        flags[i] = *flag;
    }
    return hevcParameters;
}

static std::optional<GPUVideoEncoderProfileLevel> hevcProfileLevel(const HEVCParameters& hevcParameters)
{
    switch (hevcParameters.generalProfileIDC) {
    case 1:
        return GPUVideoEncoderProfileLevel::HEVCMainAutoLevel;
    case 2:
        return GPUVideoEncoderProfileLevel::HEVCMain10AutoLevel;
    case 4:
        if (isHEVCMain42210Profile(hevcParameters))
            return GPUVideoEncoderProfileLevel::HEVCMain42210AutoLevel;
        return { };
    default:
        return { };
    }
}

static std::optional<GPUVideoEncoderProfileLevel> computeHEVCProfileLevel(const Vector<std::pair<String, String>>& parameters)
{
    auto hevcParameters = hevcParametersFromFormatParameters(parameters);
    if (!hevcParameters)
        return { };
    return hevcProfileLevel(*hevcParameters);
}

// Table A.8 of the H.265 spec: MaxBR for a given general_level_idc and tier, in units of 1000 bits/s (the Main and Main 10 CpbBrVclFactor).
// Main 4:2:2 10 uses the same values, below its own limit.
static uint32_t hevcMaxBitrateKbps(uint16_t generalLevelIDC, bool isHighTier)
{
    switch (generalLevelIDC) {
    case 30:
        return 128;
    case 60:
        return 1500;
    case 63:
        return 3000;
    case 90:
        return 6000;
    case 93:
        return 10000;
    case 120:
        return isHighTier ? 30000 : 12000;
    case 123:
        return isHighTier ? 50000 : 20000;
    case 150:
        return isHighTier ? 100000 : 25000;
    case 153:
        return isHighTier ? 160000 : 40000;
    case 156:
    case 180:
        return isHighTier ? 240000 : 60000;
    case 183:
        return isHighTier ? 480000 : 120000;
    case 186:
        return isHighTier ? 800000 : 240000;
    default:
        return 0;
    }
}

static uint32_t computeHEVCDefaultBitrateBps(const Vector<std::pair<String, String>>& parameters)
{
    auto hevcParameters = hevcParametersFromFormatParameters(parameters);
    if (!hevcParameters)
        return 0;
    return hevcMaxBitrateKbps(hevcParameters->generalLevelIDC, hevcParameters->generalTierFlag) * 1000;
}

bool GPUVideoEncoderCreationInfo::isSupportedCodecString(VideoCodecType codecType, StringView codecString)
{
    switch (codecType) {
    case VideoCodecType::H264: {
        auto parameters = parseAVCCodecParameters(codecString);
        // Limit to High Profile, level 5.2.
        return parameters && parameters->profileIDC <= 100 && parameters->levelIDC <= 52;
    }
    case VideoCodecType::H265: {
        // Limit to the profiles we can configure, support of the profile by the encoder is checked when creating the encoder.
        auto parameters = parseHEVCCodecParameters(codecString);
        return parameters && hevcProfileLevel(*parameters);
    }
    case VideoCodecType::VP9:
    case VideoCodecType::AV1:
        return true;
    }
    ASSERT_NOT_REACHED();
    return false;
}

void GPUVideoEncoderCreationInfo::applyFormatParameters(const Vector<std::pair<String, String>>& formatParameters)
{
    switch (codecType) {
    case VideoCodecType::H264: {
        auto profileLevelId = computeH264ProfileLevelId(formatParameters);
        profileLevel = profileLevelFromH264ProfileLevelId(profileLevelId);
        defaultBitrateBps = h264MaxBitrateKbps(profileLevelId.level) * 1000;
        return;
    }
    case VideoCodecType::H265:
        profileLevel = computeHEVCProfileLevel(formatParameters);
        defaultBitrateBps = computeHEVCDefaultBitrateBps(formatParameters);
        return;
    case VideoCodecType::VP9:
    case VideoCodecType::AV1:
        profileLevel = { };
        defaultBitrateBps = 0;
        return;
    }
    ASSERT_NOT_REACHED();
}

// The highest value of h264MaxBitrateKbps and hevcMaxBitrateKbps, in bits/s.
static constexpr uint32_t maximumDefaultBitrateBps = 800000 * 1000;
static constexpr int maximumGPUVideoEncoderSize = 16384;

NODELETE static VideoCodecType codecTypeForProfileLevel(GPUVideoEncoderProfileLevel profileLevel)
{
    switch (profileLevel) {
    case GPUVideoEncoderProfileLevel::H264Baseline3_0:
    case GPUVideoEncoderProfileLevel::H264Baseline3_1:
    case GPUVideoEncoderProfileLevel::H264Baseline3_2:
    case GPUVideoEncoderProfileLevel::H264Baseline4_0:
    case GPUVideoEncoderProfileLevel::H264Baseline4_1:
    case GPUVideoEncoderProfileLevel::H264Baseline4_2:
    case GPUVideoEncoderProfileLevel::H264Baseline5_0:
    case GPUVideoEncoderProfileLevel::H264Baseline5_1:
    case GPUVideoEncoderProfileLevel::H264Baseline5_2:
    case GPUVideoEncoderProfileLevel::H264BaselineAutoLevel:
    case GPUVideoEncoderProfileLevel::H264Main3_0:
    case GPUVideoEncoderProfileLevel::H264Main3_1:
    case GPUVideoEncoderProfileLevel::H264Main3_2:
    case GPUVideoEncoderProfileLevel::H264Main4_0:
    case GPUVideoEncoderProfileLevel::H264Main4_1:
    case GPUVideoEncoderProfileLevel::H264Main4_2:
    case GPUVideoEncoderProfileLevel::H264Main5_0:
    case GPUVideoEncoderProfileLevel::H264Main5_1:
    case GPUVideoEncoderProfileLevel::H264Main5_2:
    case GPUVideoEncoderProfileLevel::H264MainAutoLevel:
    case GPUVideoEncoderProfileLevel::H264HighAutoLevel:
        return VideoCodecType::H264;
    case GPUVideoEncoderProfileLevel::HEVCMainAutoLevel:
    case GPUVideoEncoderProfileLevel::HEVCMain10AutoLevel:
    case GPUVideoEncoderProfileLevel::HEVCMain42210AutoLevel:
        return VideoCodecType::H265;
    }
    ASSERT_NOT_REACHED();
    return VideoCodecType::H264;
}

bool GPUVideoEncoderCreationInfo::isValid() const
{
    if (size.width() < 0 || size.height() < 0 || size.width() > maximumGPUVideoEncoderSize || size.height() > maximumGPUVideoEncoderSize)
        return false;

    if (defaultBitrateBps > maximumDefaultBitrateBps)
        return false;

    if (profileLevel && codecTypeForProfileLevel(*profileLevel) != codecType)
        return false;

    switch (codecType) {
    case VideoCodecType::H264:
        // VideoToolbox only supports temporal scalability with two layers, in low latency mode.
        if (scalabilityMode == VideoEncoderScalabilityMode::L1T2)
            return isLowLatencyEnabled;
        return scalabilityMode == VideoEncoderScalabilityMode::L1T1;
    case VideoCodecType::H265:
    case VideoCodecType::VP9:
    case VideoCodecType::AV1:
        return scalabilityMode == VideoEncoderScalabilityMode::L1T1;
    }
    ASSERT_NOT_REACHED();
    return false;
}

}
