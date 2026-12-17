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

#if ENABLE(VIDEO)

#include <WebCore/VideoEncoder.h>
#include <wtf/Deque.h>
#include <wtf/WorkQueue.h>

namespace WebCore {

class SwitchingVideoEncoderOutput;

// A VideoEncoder that encodes with a primary encoder, typically a hardware encoder, and switches to a fallback encoder,
// typically a software encoder, if the primary encoder cannot be created or fails encoding its first frame.
// Until the primary encoder encodes its first frame, other frames are kept so that they can be encoded in order by the fallback encoder,
// starting with a key frame. Once the primary encoder encoded a frame, it is used for all frames and its failures are reported.
class SwitchingVideoEncoder final : public VideoEncoder {
public:
    using EncoderCreator = Function<Ref<CreatePromise>(const String&, const Config&, DescriptionCallback&&, OutputCallback&&)>;
    WEBCORE_EXPORT static Ref<CreatePromise> create(const String& codec, const Config&, EncoderCreator&& primaryCreator, EncoderCreator&& fallbackCreator, DescriptionCallback&&, OutputCallback&&);

    ~SwitchingVideoEncoder();

private:
    SwitchingVideoEncoder(const String& codec, const Config&, EncoderCreator&& fallbackCreator, Ref<SwitchingVideoEncoderOutput>&&);

    // VideoEncoder
    Ref<EncodePromise> encode(RawFrame&&, bool shouldGenerateKeyFrame) final;
    Ref<GenericPromise> setRates(uint64_t bitRate, double frameRate) final;
    Ref<GenericPromise> flush() final;
    void reset() final;
    void close() final;

    struct PendingEncode {
        RawFrame frame;
        bool shouldGenerateKeyFrame { false };
        EncodePromise::Producer producer;
    };

    using CreateEncoderCallback = Function<void(std::optional<String>&&)>;
    void initialize(EncoderCreator&&, CreatePromise::Producer&&);
    void createEncoder(EncoderCreator&&, CreateEncoderCallback&&);
    void encodeOnQueue(PendingEncode&&);
    void firstEncodeSettled(EncodePromise::Result&&, PendingEncode&&);
    void switchToFallbackEncoder(PendingEncode&&);
    void fallbackEncoderCreated(std::optional<String>&&);
    void flushOnQueue(GenericPromise::Producer&&);
    bool shouldDelayOperations() const;
    void processPendingOperations();
    void rejectPendingOperations(const String&);

    const Ref<WorkQueue> m_queue;
    const String m_codec;
    // Forwards the outputs of the current encoder. It is not referencing encoders so that encoder callbacks can keep it alive.
    const Ref<SwitchingVideoEncoderOutput> m_output;

    Config m_config WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    EncoderCreator m_fallbackCreator WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    RefPtr<VideoEncoder> m_encoder WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    uint64_t m_encoderGeneration WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { 0 };
    bool m_isSwitching WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { false };
    // Whether the first frame given to the primary encoder is being encoded.
    bool m_isEncodingFirstFrame WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { false };
    bool m_isClosed WTF_GUARDED_BY_CAPABILITY(m_queue.get()) { false };
    Deque<PendingEncode> m_pendingEncodes WTF_GUARDED_BY_CAPABILITY(m_queue.get());
    Vector<GenericPromise::Producer> m_pendingFlushes WTF_GUARDED_BY_CAPABILITY(m_queue.get());
};

} // namespace WebCore

#endif // ENABLE(VIDEO)
