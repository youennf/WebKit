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
#include "LibWebRTCVideoEncoderFactoryCocoa.h"

#if USE(LIBWEBRTC) && PLATFORM(COCOA)

#include "LibWebRTCMacros.h"
#include "LibWebRTCVideoEncoderAdapter.h"
#include <algorithm>
#include <wtf/ASCIICType.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/text/WTFString.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN

#include <webrtc/api/video_codecs/sdp_video_format.h>
#include <webrtc/api/video_codecs/video_encoder_factory.h>
#include <webrtc/webkit_sdk/WebKit/WebKitEncoder.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

static std::optional<LibWebRTCVideoEncoderAdapter::Description> videoEncoderDescription(const webrtc::SdpVideoFormat& format)
{
    auto parameter = [&](const char* key) -> std::string {
        auto iterator = format.parameters.find(key);
        return iterator == format.parameters.end() ? std::string { } : iterator->second;
    };

    auto name = String::fromUTF8(format.name);

    if (equalLettersIgnoringASCIICase(name, "h264"_s)) {
        // https://datatracker.ietf.org/doc/html/rfc6184#section-8.1: default to Constrained Baseline Level 3.1.
        auto profileLevelId = parameter("profile-level-id");
        if (profileLevelId.size() != 6 || !std::ranges::all_of(profileLevelId, [](char character) { return isASCIIHexDigit(character); }))
            profileLevelId = "42e01f";
        return LibWebRTCVideoEncoderAdapter::Description { makeString("avc1."_s, String::fromLatin1(profileLevelId.c_str())), webrtc::kVideoCodecH264 };
    }

    if (equalLettersIgnoringASCIICase(name, "h265"_s)) {
        // https://datatracker.ietf.org/doc/html/rfc7798#section-7.1: default to Main profile, level 3.1, main tier.
        bool isMain10 = parameter("profile-id") == "2";
        unsigned levelId = parseInteger<uint16_t>(String::fromLatin1(parameter("level-id").c_str())).value_or(93);
        bool isHighTier = parameter("tier-flag") == "1";
        return LibWebRTCVideoEncoderAdapter::Description { makeString("hvc1."_s, isMain10 ? "2.4."_s : "1.6."_s, isHighTier ? 'H' : 'L', levelId, ".B0"_s), webrtc::kVideoCodecH265 };
    }

    if (equalLettersIgnoringASCIICase(name, "vp8"_s))
        return LibWebRTCVideoEncoderAdapter::Description { "vp8"_s, webrtc::kVideoCodecVP8 };

    if (equalLettersIgnoringASCIICase(name, "vp9"_s)) {
        bool isProfile2 = parameter("profile-id") == "2";
        return LibWebRTCVideoEncoderAdapter::Description { isProfile2 ? "vp09.02.10.10"_s : "vp09.00.10.08"_s, webrtc::kVideoCodecVP9 };
    }

#if ENABLE(AV1)
    if (equalLettersIgnoringASCIICase(name, "av1"_s))
        return LibWebRTCVideoEncoderAdapter::Description { "av01.0.04M.08"_s, webrtc::kVideoCodecAV1 };
#endif

    return { };
}

static webrtc::WebKitVideoEncoder createVideoEncoder(const webrtc::SdpVideoFormat& format)
{
    auto description = videoEncoderDescription(format);
    if (!description)
        return nullptr;

    return makeUnique<LibWebRTCVideoEncoderAdapter>(WTF::move(*description)).release();
}

static LibWebRTCVideoEncoderAdapter& toAdapter(webrtc::WebKitVideoEncoder encoder)
{
    return *static_cast<LibWebRTCVideoEncoderAdapter*>(encoder);
}

static int32_t releaseVideoEncoder(webrtc::WebKitVideoEncoder encoder)
{
    std::unique_ptr<LibWebRTCVideoEncoderAdapter> adapter { &toAdapter(encoder) };
    return WEBRTC_VIDEO_CODEC_OK;
}

static int32_t initializeVideoEncoder(webrtc::WebKitVideoEncoder encoder, const webrtc::VideoCodec& codec)
{
    return toAdapter(encoder).initialize(codec);
}

static int32_t encodeVideoFrame(webrtc::WebKitVideoEncoder encoder, const webrtc::VideoFrame& frame, bool shouldEncodeAsKeyFrame)
{
    return toAdapter(encoder).encode(frame, shouldEncodeAsKeyFrame);
}

static int32_t registerEncodeCompleteCallback(webrtc::WebKitVideoEncoder encoder, void* callback)
{
    return toAdapter(encoder).registerEncodeCompleteCallback(callback);
}

static void setEncodeRates(webrtc::WebKitVideoEncoder encoder, const webrtc::VideoEncoder::RateControlParameters& parameters)
{
    toAdapter(encoder).setRates(parameters);
}

std::unique_ptr<webrtc::VideoEncoderFactory> createLibWebRTCVideoEncoderFactoryCocoa(const LibWebRTCVideoEncoderFactoryConfiguration& configuration)
{
    auto vp9Support = configuration.supportsVP9Profile2 ? webrtc::WebKitVP9::Profile0And2 : configuration.supportsVP9Profile0 ? webrtc::WebKitVP9::Profile0 : webrtc::WebKitVP9::Off;
    return webrtc::createWebKitEncoderFactory(configuration.supportsH265 ? webrtc::WebKitH265::On : webrtc::WebKitH265::Off, vp9Support, configuration.supportsAV1 ? webrtc::WebKitAv1::On : webrtc::WebKitAv1::Off, {
        .createCallback = createVideoEncoder,
        .releaseCallback = releaseVideoEncoder,
        .initializeCallback = initializeVideoEncoder,
        .encodeCallback = encodeVideoFrame,
        .registerEncodeCompleteCallback = registerEncodeCompleteCallback,
        .setRatesCallback = setEncodeRates
    });
}

} // namespace WebCore

#endif // USE(LIBWEBRTC) && PLATFORM(COCOA)
