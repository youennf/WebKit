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

#pragma once

#if USE(LIBWEBRTC) && PLATFORM(COCOA)

#include <WebCore/LibWebRTCMacros.h>
#include <wtf/Ref.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/text/WTFString.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <webrtc/api/video/video_codec_type.h>
#include <webrtc/api/video_codecs/video_encoder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace webrtc {
class VideoCodec;
class VideoFrame;
}

namespace WebCore {

class LibWebRTCVideoEncoderAdapterBackend;

// Encodes libwebrtc video frames with a WebCore::VideoEncoder.
// It is driven by libwebrtc through webrtc::WebKitVideoEncoderCallbacks, on the libwebrtc encoding thread.
class LibWebRTCVideoEncoderAdapter {
    WTF_MAKE_TZONE_ALLOCATED(LibWebRTCVideoEncoderAdapter);
public:
    struct Description {
        String codec;
        webrtc::VideoCodecType codecType { webrtc::kVideoCodecGeneric };

        Description isolatedCopy() &&
        {
            return {
                .codec = WTF::move(codec).isolatedCopy(),
                .codecType = codecType
            };
        }
    };

    explicit LibWebRTCVideoEncoderAdapter(Description&&);
    ~LibWebRTCVideoEncoderAdapter();

    int32_t initialize(const webrtc::VideoCodec&);
    int32_t encode(const webrtc::VideoFrame&, bool shouldEncodeAsKeyFrame);
    int32_t registerEncodeCompleteCallback(void*);
    void setRates(const webrtc::VideoEncoder::RateControlParameters&);

private:
    const Ref<LibWebRTCVideoEncoderAdapterBackend> m_backend;
};

} // namespace WebCore

#endif // USE(LIBWEBRTC) && PLATFORM(COCOA)
