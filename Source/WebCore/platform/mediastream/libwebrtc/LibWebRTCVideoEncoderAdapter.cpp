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
#include "LibWebRTCVideoEncoderAdapter.h"

#if USE(LIBWEBRTC) && PLATFORM(COCOA)

#include "H264Utilities.h"
#include "HEVCUtilities.h"
#include "LibWebRTCRefWrappers.h"
#include "LibWebRTCVideoFrameUtilities.h"
#include "Logging.h"
#include "VideoEncoder.h"
#include "VideoFrameCV.h"
#include "VideoFrameLibWebRTC.h"
#include <WebCore/CVUtilities.h>
#include <wtf/Deque.h>
#include <wtf/Lock.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/ThreadSafeWeakPtr.h>
#include <wtf/WorkQueue.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN

#include <webrtc/api/video/video_frame.h>
#include <webrtc/api/video_codecs/video_codec.h>
#include <webrtc/modules/video_coding/include/video_error_codes.h>
#include <webrtc/webkit_sdk/WebKit/WebKitEncoder.h>
#include <webrtc/webkit_sdk/WebKit/WebKitUtilities.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

static constexpr size_t maxPendingFramesWhileCreatingEncoder = 30;
static constexpr size_t maxPendingFrameMetadata = 60;

static RetainPtr<CVPixelBufferRef> createPixelBuffer(webrtc::VideoFrameBuffer& buffer, bool isFullRange)
{
    auto pixelFormat = VideoFrameLibWebRTC::pixelBufferFormat(buffer.type(), isFullRange);
    if (!pixelFormat)
        return nullptr;

    auto pool = createIOSurfaceCVPixelBufferPool(buffer.width(), buffer.height(), *pixelFormat);
    if (!pool)
        return nullptr;

    auto pixelBuffer = createCVPixelBufferFromPool(pool->get());
    if (!pixelBuffer || !VideoFrameLibWebRTC::copyToPixelBuffer(buffer, isFullRange, pixelBuffer->get()))
        return nullptr;

    return WTF::move(*pixelBuffer);
}

static RefPtr<VideoFrame> toVideoFrame(const webrtc::VideoFrame& frame)
{
    // The only supported provider is VideoFrame.
    if (auto* provider = webrtc::videoFrameBufferProvider(frame))
        return static_cast<VideoFrame*>(provider);

    MediaTime presentationTime { frame.timestamp_us(), 1000000 };
    auto rotation = videoRotationFromLibWebRTCVideoFrame(frame);
    if (auto pixelBuffer = adoptCF(webrtc::copyPixelBufferForFrame(frame)))
        return VideoFrameCV::create(presentationTime, false, rotation, WTF::move(pixelBuffer));

    auto colorSpace = colorSpaceFromLibWebRTCVideoFrame(frame);
    bool isFullRange = colorSpace && colorSpace->fullRange.value_or(false);
    return VideoFrameLibWebRTC::create(presentationTime, false, rotation, WTF::move(colorSpace), toRef(frame.video_frame_buffer()), [isFullRange](auto& buffer) {
        return createPixelBuffer(buffer, isFullRange);
    });
}

static webrtc::WebKitEncodedVideoRotation toWebKitEncodedVideoRotation(webrtc::VideoRotation rotation)
{
    switch (rotation) {
    case webrtc::kVideoRotation_0:
        return webrtc::WebKitEncodedVideoRotation::kVideoRotation_0;
    case webrtc::kVideoRotation_90:
        return webrtc::WebKitEncodedVideoRotation::kVideoRotation_90;
    case webrtc::kVideoRotation_180:
        return webrtc::WebKitEncodedVideoRotation::kVideoRotation_180;
    case webrtc::kVideoRotation_270:
        return webrtc::WebKitEncodedVideoRotation::kVideoRotation_270;
    }
    ASSERT_NOT_REACHED();
    return webrtc::WebKitEncodedVideoRotation::kVideoRotation_0;
}

struct LibWebRTCVideoEncoderFrameMetadata {
    uint32_t rtpTimestamp { 0 };
    int64_t captureTimeMs { 0 };
    int64_t ntpTimeMs { 0 };
    webrtc::VideoRotation rotation { webrtc::kVideoRotation_0 };
};

class LibWebRTCVideoEncoderAdapterBackend final : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<LibWebRTCVideoEncoderAdapterBackend> {
public:
    static Ref<LibWebRTCVideoEncoderAdapterBackend> create(LibWebRTCVideoEncoderAdapter::Description&& description) { return adoptRef(*new LibWebRTCVideoEncoderAdapterBackend(WTF::move(description))); }

    // Called on the libwebrtc encoding thread.
    void configure(VideoEncoder::Config&&);
    void encode(Ref<VideoFrame>&&, LibWebRTCVideoEncoderFrameMetadata&&, bool shouldGenerateKeyFrame);
    void setRates(uint64_t bitRate, double frameRate);
    void setEncodeCompleteCallback(void*);
    void close();

private:
    explicit LibWebRTCVideoEncoderAdapterBackend(LibWebRTCVideoEncoderAdapter::Description&&);

    struct PendingFrame {
        Ref<VideoFrame> frame;
        int64_t timestamp { 0 };
        bool shouldGenerateKeyFrame { false };
    };

    void configureOnQueue(VideoEncoder::Config&&);
    void encodeOnQueue(PendingFrame&&);
    void startEncoderCreation();
    void encoderCreated(VideoEncoder::CreateResult&&, uint64_t encoderGeneration);
    void encodeFrame(PendingFrame&&);
    void encodingFailed(uint64_t encoderGeneration);
    void closeEncoder();

    // Called on the encoder output thread.
    void encoderOutput(VideoEncoder::EncodedFrame&&, uint64_t encoderGeneration);
    LibWebRTCVideoEncoderFrameMetadata takeFrameMetadata(uint32_t rtpTimestamp);
    std::optional<int> parseQP(std::span<const uint8_t>);

    const Ref<WorkQueue> m_queue;
    const LibWebRTCVideoEncoderAdapter::Description m_description;

    enum class State : uint8_t {
        None,
        Creating,
        Ready,
    };

    RefPtr<VideoEncoder> m_encoder WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    State m_state WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { State::None };
    uint64_t m_encoderGeneration WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { 0 };
    std::optional<VideoEncoder::Config> m_config WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    Deque<PendingFrame> m_pendingFrames WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    bool m_shouldGenerateKeyFrame WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { true };

    // Outputs of other encoders, like closed ones, are ignored.
    std::atomic<uint64_t> m_outputEncoderGeneration { 0 };
    std::atomic<uint32_t> m_width { 0 };
    std::atomic<uint32_t> m_height { 0 };
    std::atomic<int> m_numberOfTemporalLayers { 1 };

    Lock m_frameMetadataLock;
    Deque<LibWebRTCVideoEncoderFrameMetadata> m_frameMetadata WTF_GUARDED_BY_LOCK(m_frameMetadataLock);

    // Used on the encoder output thread.
    H264BitstreamParser m_h264BitstreamParser;
    HEVCBitstreamParser m_hevcBitstreamParser;

    Lock m_callbackLock;
    void* m_callback WTF_GUARDED_BY_LOCK(m_callbackLock) { nullptr };
};

LibWebRTCVideoEncoderAdapterBackend::LibWebRTCVideoEncoderAdapterBackend(LibWebRTCVideoEncoderAdapter::Description&& description)
    : m_queue(WorkQueue::create("LibWebRTCVideoEncoderAdapter queue"_s, WorkQueue::QOS::UserInteractive))
    , m_description(WTF::move(description).isolatedCopy())
{
}

static int numberOfTemporalLayers(VideoEncoder::ScalabilityMode scalabilityMode)
{
    switch (scalabilityMode) {
    case VideoEncoder::ScalabilityMode::L1T1:
        return 1;
    case VideoEncoder::ScalabilityMode::L1T2:
        return 2;
    case VideoEncoder::ScalabilityMode::L1T3:
        return 3;
    }
    ASSERT_NOT_REACHED();
    return 1;
}

void LibWebRTCVideoEncoderAdapterBackend::configure(VideoEncoder::Config&& config)
{
    m_width = config.width;
    m_height = config.height;
    m_numberOfTemporalLayers = numberOfTemporalLayers(config.scalabilityMode);
    m_queue->dispatch([protectedThis = Ref { *this }, config = WTF::move(config)] mutable {
        protectedThis->configureOnQueue(WTF::move(config));
    });
}

void LibWebRTCVideoEncoderAdapterBackend::encode(Ref<VideoFrame>&& frame, LibWebRTCVideoEncoderFrameMetadata&& metadata, bool shouldGenerateKeyFrame)
{
    auto rtpTimestamp = metadata.rtpTimestamp;
    {
        Locker locker { m_frameMetadataLock };
        if (m_frameMetadata.size() >= maxPendingFrameMetadata)
            m_frameMetadata.removeFirst();
        m_frameMetadata.append(WTF::move(metadata));
    }

    m_queue->dispatch([protectedThis = Ref { *this }, frame = WTF::move(frame), rtpTimestamp, shouldGenerateKeyFrame] mutable {
        protectedThis->encodeOnQueue({ WTF::move(frame), rtpTimestamp, shouldGenerateKeyFrame });
    });
}

void LibWebRTCVideoEncoderAdapterBackend::setRates(uint64_t bitRate, double frameRate)
{
    m_queue->dispatch([protectedThis = Ref { *this }, bitRate, frameRate] {
        assertIsCurrent(protectedThis->m_queue.get());
        if (!protectedThis->m_config)
            return;

        protectedThis->m_config->bitRate = bitRate;
        protectedThis->m_config->frameRate = frameRate;
        if (RefPtr encoder = protectedThis->m_state == State::Ready ? protectedThis->m_encoder : nullptr)
            encoder->setRates(bitRate, frameRate);
    });
}

void LibWebRTCVideoEncoderAdapterBackend::setEncodeCompleteCallback(void* callback)
{
    Locker locker { m_callbackLock };
    m_callback = callback;
}

void LibWebRTCVideoEncoderAdapterBackend::close()
{
    setEncodeCompleteCallback(nullptr);

    m_queue->dispatch([protectedThis = Ref { *this }] {
        assertIsCurrent(protectedThis->m_queue.get());
        protectedThis->closeEncoder();
        protectedThis->m_config = { };
    });
}

void LibWebRTCVideoEncoderAdapterBackend::configureOnQueue(VideoEncoder::Config&& config)
{
    assertIsCurrent(m_queue.get());

    // WebCore::VideoEncoder cannot be reconfigured, a new encoder is created for the new configuration.
    closeEncoder();
    m_config = WTF::move(config);
    startEncoderCreation();
}

void LibWebRTCVideoEncoderAdapterBackend::encodeOnQueue(PendingFrame&& frame)
{
    assertIsCurrent(m_queue.get());

    if (!m_config)
        return;

    if (m_state == State::None)
        startEncoderCreation();

    if (m_state == State::Creating) {
        if (m_pendingFrames.size() >= maxPendingFramesWhileCreatingEncoder) {
            RELEASE_LOG_ERROR(WebRTC, "LibWebRTCVideoEncoderAdapter dropping pending frames while creating encoder");
            m_pendingFrames.clear();
            m_shouldGenerateKeyFrame = true;
        }
        m_pendingFrames.append(WTF::move(frame));
        return;
    }

    encodeFrame(WTF::move(frame));
}

void LibWebRTCVideoEncoderAdapterBackend::startEncoderCreation()
{
    assertIsCurrent(m_queue.get());
    ASSERT(m_config && !m_encoder);

    m_state = State::Creating;
    m_shouldGenerateKeyFrame = true;
    auto encoderGeneration = ++m_encoderGeneration;
    m_outputEncoderGeneration = encoderGeneration;

    VideoEncoder::create(m_description.codec, *m_config, [](auto&&) {
        // Annex B streams have no description.
    }, [weakThis = ThreadSafeWeakPtr { *this }, encoderGeneration](auto&& frame) {
        if (RefPtr protectedThis = weakThis.get())
            protectedThis->encoderOutput(WTF::move(frame), encoderGeneration);
    })->whenSettled(m_queue, [weakThis = ThreadSafeWeakPtr { *this }, encoderGeneration](auto&& result) mutable {
        if (RefPtr protectedThis = weakThis.get())
            protectedThis->encoderCreated(WTF::move(result), encoderGeneration);
    });
}

void LibWebRTCVideoEncoderAdapterBackend::encoderCreated(VideoEncoder::CreateResult&& result, uint64_t encoderGeneration)
{
    assertIsCurrent(m_queue.get());

    if (m_state != State::Creating || encoderGeneration != m_encoderGeneration) {
        if (result)
            (*result)->close();
        return;
    }

    if (!result) {
        RELEASE_LOG_ERROR(WebRTC, "LibWebRTCVideoEncoderAdapter failed creating encoder: %s", makeUTF8CString(result.error()));
        m_state = State::None;
        m_pendingFrames.clear();
        return;
    }

    m_state = State::Ready;
    m_encoder = WTF::move(*result);

    auto pendingFrames = std::exchange(m_pendingFrames, { });
    while (!pendingFrames.isEmpty())
        encodeFrame(pendingFrames.takeFirst());
}

void LibWebRTCVideoEncoderAdapterBackend::encodeFrame(PendingFrame&& frame)
{
    assertIsCurrent(m_queue.get());
    ASSERT(m_state == State::Ready);

    bool shouldGenerateKeyFrame = frame.shouldGenerateKeyFrame || std::exchange(m_shouldGenerateKeyFrame, false);
    protect(m_encoder)->encode({ WTF::move(frame.frame), frame.timestamp, { } }, shouldGenerateKeyFrame)->whenSettled(m_queue, [weakThis = ThreadSafeWeakPtr { *this }, encoderGeneration = m_encoderGeneration](auto&& result) {
        RefPtr protectedThis = weakThis.get();
        if (protectedThis && !result)
            protectedThis->encodingFailed(encoderGeneration);
    });
}

void LibWebRTCVideoEncoderAdapterBackend::encodingFailed(uint64_t encoderGeneration)
{
    assertIsCurrent(m_queue.get());

    if (m_state != State::Ready || encoderGeneration != m_encoderGeneration)
        return;

    RELEASE_LOG_ERROR(WebRTC, "LibWebRTCVideoEncoderAdapter encoding failed");

    // A new encoder will be created for the next frame.
    closeEncoder();
}

void LibWebRTCVideoEncoderAdapterBackend::closeEncoder()
{
    assertIsCurrent(m_queue.get());

    m_state = State::None;
    m_pendingFrames.clear();
    m_outputEncoderGeneration = 0;

    if (RefPtr encoder = std::exchange(m_encoder, nullptr))
        encoder->close();
}

LibWebRTCVideoEncoderFrameMetadata LibWebRTCVideoEncoderAdapterBackend::takeFrameMetadata(uint32_t rtpTimestamp)
{
    Locker locker { m_frameMetadataLock };
    // Frames are output in order, metadata of frames that were dropped are skipped.
    while (!m_frameMetadata.isEmpty()) {
        auto metadata = m_frameMetadata.takeFirst();
        if (metadata.rtpTimestamp == rtpTimestamp)
            return metadata;
    }
    return { rtpTimestamp };
}

std::optional<int> LibWebRTCVideoEncoderAdapterBackend::parseQP(std::span<const uint8_t> data)
{
    switch (m_description.codecType) {
    case webrtc::kVideoCodecH264:
        m_h264BitstreamParser.parseBitstream(data);
        return m_h264BitstreamParser.lastSliceQP();
    case webrtc::kVideoCodecH265:
        m_hevcBitstreamParser.parseBitstream(data);
        return m_hevcBitstreamParser.lastSliceQP();
    default:
        return { };
    }
}

void LibWebRTCVideoEncoderAdapterBackend::encoderOutput(VideoEncoder::EncodedFrame&& frame, uint64_t encoderGeneration)
{
    if (encoderGeneration != m_outputEncoderGeneration)
        return;

    auto rtpTimestamp = static_cast<uint32_t>(frame.timestamp);
    auto metadata = takeFrameMetadata(rtpTimestamp);

    webrtc::WebKitEncodedFrameInfo info {
        .width = m_width,
        .height = m_height,
        .timeStamp = rtpTimestamp,
        .duration = frame.duration,
        .ntpTimeMS = metadata.ntpTimeMs,
        .captureTimeMS = metadata.captureTimeMs,
        .frameType = frame.isKeyFrame ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta,
        .rotation = toWebKitEncodedVideoRotation(metadata.rotation),
        .contentType = webrtc::VideoContentType::UNSPECIFIED,
        .completeFrame = true,
        .qp = frame.qp ? *frame.qp : parseQP(frame.data.span()).value_or(-1),
        .temporalIndex = frame.temporalIndex ? static_cast<int>(*frame.temporalIndex) : -1,
        .numberOfTemporalLayers = m_numberOfTemporalLayers,
    };

    if (!m_callbackLock.tryLock())
        return;
    Locker locker { AdoptLock, m_callbackLock };
    if (m_callback)
        webrtc::encoderVideoTaskComplete(m_callback, m_description.codecType, frame.data.span().data(), frame.data.size(), info);
}

WTF_MAKE_TZONE_ALLOCATED_IMPL(LibWebRTCVideoEncoderAdapter);

LibWebRTCVideoEncoderAdapter::LibWebRTCVideoEncoderAdapter(Description&& description)
    : m_backend(LibWebRTCVideoEncoderAdapterBackend::create(WTF::move(description)))
{
}

LibWebRTCVideoEncoderAdapter::~LibWebRTCVideoEncoderAdapter()
{
    protect(m_backend)->close();
}

static std::optional<VideoEncoder::ScalabilityMode> scalabilityMode(const webrtc::VideoCodec& codec)
{
    auto numberOfTemporalLayers = [&]() -> std::optional<unsigned> {
        if (auto mode = codec.GetScalabilityMode()) {
            switch (*mode) {
            case webrtc::ScalabilityMode::kL1T1:
                return 1;
            case webrtc::ScalabilityMode::kL1T2:
                return 2;
            case webrtc::ScalabilityMode::kL1T3:
                return 3;
            default:
                return { };
            }
        }
        switch (codec.codecType) {
        case webrtc::kVideoCodecVP8:
            return codec.VP8().numberOfTemporalLayers;
        case webrtc::kVideoCodecVP9:
            if (codec.VP9().numberOfSpatialLayers > 1)
                return { };
            return codec.VP9().numberOfTemporalLayers;
        default:
            return 1;
        }
    }();

    if (!numberOfTemporalLayers)
        return { };

    switch (*numberOfTemporalLayers) {
    case 0:
    case 1:
        // Codec specific settings may leave the number of temporal layers at 0, which means one layer.
        return VideoEncoder::ScalabilityMode::L1T1;
    case 2:
        return VideoEncoder::ScalabilityMode::L1T2;
    case 3:
        return VideoEncoder::ScalabilityMode::L1T3;
    default:
        return { };
    }
}

int32_t LibWebRTCVideoEncoderAdapter::initialize(const webrtc::VideoCodec& codec)
{
    auto mode = scalabilityMode(codec);
    if (!mode) {
        RELEASE_LOG_ERROR(WebRTC, "LibWebRTCVideoEncoderAdapter unsupported scalability mode");
        return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    protect(m_backend)->configure({
        .width = codec.width,
        .height = codec.height,
        .useAnnexB = true,
        .bitRate = static_cast<uint64_t>(codec.startBitrate) * 1000,
        .frameRate = static_cast<double>(codec.maxFramerate),
        .isRealtime = true,
        .scalabilityMode = *mode
    });
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t LibWebRTCVideoEncoderAdapter::encode(const webrtc::VideoFrame& frame, bool shouldEncodeAsKeyFrame)
{
    RefPtr videoFrame = toVideoFrame(frame);
    if (!videoFrame)
        return WEBRTC_VIDEO_CODEC_ERROR;

    protect(m_backend)->encode(videoFrame.releaseNonNull(), {
        .rtpTimestamp = frame.rtp_timestamp(),
        .captureTimeMs = frame.timestamp_us() / 1000,
        .ntpTimeMs = frame.ntp_time_ms(),
        .rotation = frame.rotation()
    }, shouldEncodeAsKeyFrame);
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t LibWebRTCVideoEncoderAdapter::registerEncodeCompleteCallback(void* callback)
{
    protect(m_backend)->setEncodeCompleteCallback(callback);
    return WEBRTC_VIDEO_CODEC_OK;
}

void LibWebRTCVideoEncoderAdapter::setRates(const webrtc::VideoEncoder::RateControlParameters& parameters)
{
    protect(m_backend)->setRates(parameters.bitrate.get_sum_bps(), parameters.framerate_fps);
}

} // namespace WebCore

#endif // USE(LIBWEBRTC) && PLATFORM(COCOA)
