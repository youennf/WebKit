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
#include "SwitchingVideoEncoder.h"

#if ENABLE(VIDEO)

#include "Logging.h"

namespace WebCore {

class SwitchingVideoEncoderOutput : public ThreadSafeRefCounted<SwitchingVideoEncoderOutput> {
public:
    static Ref<SwitchingVideoEncoderOutput> create(VideoEncoder::DescriptionCallback&& descriptionCallback, VideoEncoder::OutputCallback&& outputCallback) { return adoptRef(*new SwitchingVideoEncoderOutput(WTF::move(descriptionCallback), WTF::move(outputCallback))); }

    void setEncoderGeneration(uint64_t encoderGeneration) { m_encoderGeneration = encoderGeneration; }

    // Called on encoder output threads.
    void description(VideoEncoder::ActiveConfiguration&& configuration, uint64_t encoderGeneration)
    {
        if (encoderGeneration == m_encoderGeneration)
            m_descriptionCallback(WTF::move(configuration));
    }

    void output(VideoEncoder::EncodedFrame&& frame, uint64_t encoderGeneration)
    {
        if (encoderGeneration == m_encoderGeneration)
            m_outputCallback(WTF::move(frame));
    }

private:
    SwitchingVideoEncoderOutput(VideoEncoder::DescriptionCallback&& descriptionCallback, VideoEncoder::OutputCallback&& outputCallback)
        : m_descriptionCallback(WTF::move(descriptionCallback))
        , m_outputCallback(WTF::move(outputCallback))
    {
    }

    const VideoEncoder::DescriptionCallback m_descriptionCallback;
    const VideoEncoder::OutputCallback m_outputCallback;
    std::atomic<uint64_t> m_encoderGeneration { 0 };
};

Ref<VideoEncoder::CreatePromise> SwitchingVideoEncoder::create(const String& codec, const Config& config, EncoderCreator&& primaryCreator, EncoderCreator&& fallbackCreator, DescriptionCallback&& descriptionCallback, OutputCallback&& outputCallback)
{
    Ref encoder = adoptRef(*new SwitchingVideoEncoder(codec, config, WTF::move(fallbackCreator), SwitchingVideoEncoderOutput::create(WTF::move(descriptionCallback), WTF::move(outputCallback))));

    CreatePromise::Producer producer;
    Ref promise = producer.promise();
    encoder->initialize(WTF::move(primaryCreator), WTF::move(producer));
    return promise;
}

SwitchingVideoEncoder::SwitchingVideoEncoder(const String& codec, const Config& config, EncoderCreator&& fallbackCreator, Ref<SwitchingVideoEncoderOutput>&& output)
    : m_queue(WorkQueue::create("SwitchingVideoEncoder queue"_s, WorkQueue::QOS::UserInteractive))
    , m_codec(codec.isolatedCopy())
    , m_output(WTF::move(output))
    , m_config(config)
    , m_fallbackCreator(WTF::move(fallbackCreator))
{
}

SwitchingVideoEncoder::~SwitchingVideoEncoder() = default;

void SwitchingVideoEncoder::initialize(EncoderCreator&& primaryCreator, CreatePromise::Producer&& producer)
{
    m_queue->dispatch([protectedThis = Ref { *this }, primaryCreator = WTF::move(primaryCreator), producer = WTF::move(producer)] mutable {
        protectedThis->createEncoder(WTF::move(primaryCreator), [protectedThis, producer = WTF::move(producer)](auto&& error) mutable {
            if (error) {
                producer.reject(WTF::move(*error));
                return;
            }
            producer.resolve(Ref<VideoEncoder> { protectedThis.get() });
        });
    });
}

void SwitchingVideoEncoder::createEncoder(EncoderCreator&& creator, CreateEncoderCallback&& callback)
{
    assertIsCurrent(m_queue.get());

    auto encoderGeneration = ++m_encoderGeneration;
    m_output->setEncoderGeneration(encoderGeneration);

    creator(m_codec, m_config, [output = m_output, encoderGeneration](auto&& configuration) {
        output->description(WTF::move(configuration), encoderGeneration);
    }, [output = m_output, encoderGeneration](auto&& frame) {
        output->output(WTF::move(frame), encoderGeneration);
    })->whenSettled(m_queue, [protectedThis = Ref { *this }, callback = WTF::move(callback)](auto&& result) mutable {
        assertIsCurrent(protectedThis->m_queue.get());

        if (protectedThis->m_isClosed) {
            if (result)
                (*result)->close();
            callback("Encoder is closed"_s);
            return;
        }

        if (result) {
            protectedThis->m_encoder = WTF::move(*result);
            callback({ });
            return;
        }

        if (!protectedThis->m_fallbackCreator) {
            callback(WTF::move(result.error()));
            return;
        }

        RELEASE_LOG(Media, "SwitchingVideoEncoder failed creating the primary encoder, using the fallback encoder");
        protectedThis->createEncoder(std::exchange(protectedThis->m_fallbackCreator, { }), WTF::move(callback));
    });
}

Ref<VideoEncoder::EncodePromise> SwitchingVideoEncoder::encode(RawFrame&& frame, bool shouldGenerateKeyFrame)
{
    EncodePromise::Producer producer;
    Ref promise = producer.promise();
    m_queue->dispatch([protectedThis = Ref { *this }, frame = WTF::move(frame), shouldGenerateKeyFrame, producer = WTF::move(producer)] mutable {
        protectedThis->encodeOnQueue({ WTF::move(frame), shouldGenerateKeyFrame, WTF::move(producer) });
    });
    return promise;
}

bool SwitchingVideoEncoder::shouldDelayOperations() const
{
    assertIsCurrent(m_queue.get());
    return m_isSwitching || m_isEncodingFirstFrame;
}

void SwitchingVideoEncoder::encodeOnQueue(PendingEncode&& pendingEncode)
{
    assertIsCurrent(m_queue.get());

    if (shouldDelayOperations()) {
        m_pendingEncodes.append(WTF::move(pendingEncode));
        return;
    }

    RefPtr encoder = m_encoder;
    if (!encoder) {
        pendingEncode.producer.reject("Encoder is closed"_s);
        return;
    }

    // Once the primary encoder encoded a frame, there is no fallback.
    if (!m_fallbackCreator) {
        encoder->encode(WTF::move(pendingEncode.frame), pendingEncode.shouldGenerateKeyFrame)->chainTo(WTF::move(pendingEncode.producer));
        return;
    }

    // We keep the frame so that it can be encoded again by the fallback encoder.
    m_isEncodingFirstFrame = true;
    encoder->encode(RawFrame { pendingEncode.frame }, pendingEncode.shouldGenerateKeyFrame)->whenSettled(m_queue, [protectedThis = Ref { *this }, pendingEncode = WTF::move(pendingEncode)](auto&& result) mutable {
        protectedThis->firstEncodeSettled(WTF::move(result), WTF::move(pendingEncode));
    });
}

void SwitchingVideoEncoder::firstEncodeSettled(EncodePromise::Result&& result, PendingEncode&& pendingEncode)
{
    assertIsCurrent(m_queue.get());

    m_isEncodingFirstFrame = false;

    if (m_isClosed) {
        pendingEncode.producer.reject("Encoder is closed"_s);
        return;
    }

    if (result) {
        m_fallbackCreator = { };
        pendingEncode.producer.resolve();
        processPendingOperations();
        return;
    }

    RELEASE_LOG(Media, "SwitchingVideoEncoder primary encoder failed encoding, switching to the fallback encoder");
    switchToFallbackEncoder(WTF::move(pendingEncode));
}

void SwitchingVideoEncoder::switchToFallbackEncoder(PendingEncode&& failedEncode)
{
    assertIsCurrent(m_queue.get());
    ASSERT(!m_isSwitching);

    m_isSwitching = true;

    // The fallback encoder starts with a key frame.
    failedEncode.shouldGenerateKeyFrame = true;
    m_pendingEncodes.prepend(WTF::move(failedEncode));

    if (RefPtr encoder = std::exchange(m_encoder, nullptr))
        encoder->close();

    createEncoder(std::exchange(m_fallbackCreator, { }), [protectedThis = Ref { *this }](auto&& error) mutable {
        protectedThis->fallbackEncoderCreated(WTF::move(error));
    });
}

void SwitchingVideoEncoder::fallbackEncoderCreated(std::optional<String>&& error)
{
    assertIsCurrent(m_queue.get());

    m_isSwitching = false;

    if (error) {
        RELEASE_LOG_ERROR(Media, "SwitchingVideoEncoder failed creating the fallback encoder");
        rejectPendingOperations(*error);
        return;
    }

    processPendingOperations();
}

void SwitchingVideoEncoder::processPendingOperations()
{
    assertIsCurrent(m_queue.get());
    ASSERT(!shouldDelayOperations());

    auto pendingEncodes = std::exchange(m_pendingEncodes, { });
    while (!pendingEncodes.isEmpty()) {
        encodeOnQueue(pendingEncodes.takeFirst());
        // The first frame of the primary encoder is being encoded, other frames wait for its result.
        if (shouldDelayOperations()) {
            while (!pendingEncodes.isEmpty())
                m_pendingEncodes.append(pendingEncodes.takeFirst());
            return;
        }
    }

    for (auto& producer : std::exchange(m_pendingFlushes, { }))
        flushOnQueue(WTF::move(producer));
}

Ref<GenericPromise> SwitchingVideoEncoder::setRates(uint64_t bitRate, double frameRate)
{
    GenericPromise::Producer producer;
    Ref promise = producer.promise();
    m_queue->dispatch([protectedThis = Ref { *this }, bitRate, frameRate, producer = WTF::move(producer)] mutable {
        assertIsCurrent(protectedThis->m_queue.get());

        // The fallback encoder is created with the current rates.
        protectedThis->m_config.bitRate = bitRate;
        protectedThis->m_config.frameRate = frameRate;

        RefPtr encoder = protectedThis->m_encoder;
        if (!encoder) {
            producer.resolve();
            return;
        }
        encoder->setRates(bitRate, frameRate)->chainTo(WTF::move(producer));
    });
    return promise;
}

Ref<GenericPromise> SwitchingVideoEncoder::flush()
{
    GenericPromise::Producer producer;
    Ref promise = producer.promise();
    m_queue->dispatch([protectedThis = Ref { *this }, producer = WTF::move(producer)] mutable {
        protectedThis->flushOnQueue(WTF::move(producer));
    });
    return promise;
}

void SwitchingVideoEncoder::flushOnQueue(GenericPromise::Producer&& producer)
{
    assertIsCurrent(m_queue.get());

    // We flush once pending frames are given to the encoder.
    if (shouldDelayOperations()) {
        m_pendingFlushes.append(WTF::move(producer));
        return;
    }

    RefPtr encoder = m_encoder;
    if (!encoder) {
        producer.resolve();
        return;
    }
    encoder->flush()->chainTo(WTF::move(producer));
}

void SwitchingVideoEncoder::reset()
{
    m_queue->dispatch([protectedThis = Ref { *this }] {
        assertIsCurrent(protectedThis->m_queue.get());
        auto pendingEncodes = std::exchange(protectedThis->m_pendingEncodes, { });
        while (!pendingEncodes.isEmpty())
            pendingEncodes.takeFirst().producer.reject("Encoder is reset"_s);
        if (RefPtr encoder = protectedThis->m_encoder)
            encoder->reset();
    });
}

void SwitchingVideoEncoder::close()
{
    m_queue->dispatch([protectedThis = Ref { *this }] {
        assertIsCurrent(protectedThis->m_queue.get());
        protectedThis->m_isClosed = true;
        protectedThis->m_fallbackCreator = { };
        protectedThis->m_output->setEncoderGeneration(0);
        protectedThis->rejectPendingOperations("Encoder is closed"_s);
        if (RefPtr encoder = std::exchange(protectedThis->m_encoder, nullptr))
            encoder->close();
    });
}

void SwitchingVideoEncoder::rejectPendingOperations(const String& error)
{
    assertIsCurrent(m_queue.get());

    auto pendingEncodes = std::exchange(m_pendingEncodes, { });
    while (!pendingEncodes.isEmpty())
        pendingEncodes.takeFirst().producer.reject(error);

    for (auto& producer : std::exchange(m_pendingFlushes, { }))
        producer.resolve();
}

} // namespace WebCore

#endif // ENABLE(VIDEO)
