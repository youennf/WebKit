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

#if ENABLE(VIDEO)

#include "Test.h"
#include "Utilities.h"
#include <WebCore/SwitchingVideoEncoder.h>
#include <WebCore/VideoFrame.h>
#include <wtf/Lock.h>
#include <wtf/RunLoop.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/WTFString.h>

namespace TestWebKitAPI {

using namespace WebCore;

class EventLog : public ThreadSafeRefCounted<EventLog> {
public:
    static Ref<EventLog> create() { return adoptRef(*new EventLog); }

    void append(String&& event)
    {
        Locker locker { m_lock };
        m_events.append(WTF::move(event).isolatedCopy());
    }

    std::string events() const
    {
        Locker locker { m_lock };
        return makeUTF8CString(makeStringByJoining(m_events.span(), ", "_s)).toStdString();
    }

private:
    mutable Lock m_lock;
    Vector<String> m_events WTF_GUARDED_BY_LOCK(m_lock);
};

class TestVideoFrame final : public VideoFrame {
public:
    static Ref<TestVideoFrame> create() { return adoptRef(*new TestVideoFrame); }

private:
    TestVideoFrame()
        : VideoFrame({ }, false, Rotation::None)
    {
    }

    IntSize presentationSize() const final { return { 640, 480 }; }
    uint32_t pixelFormat() const final { return 0; }
    Ref<VideoFrame> clone() final { return create(); }
};

// Logs what it does and outputs its name as encoded data. It fails encoding the frame at failingEncodeIndex, if set.
class TestVideoEncoder final : public VideoEncoder {
public:
    static Ref<TestVideoEncoder> create(ASCIILiteral name, std::optional<size_t> failingEncodeIndex, Ref<EventLog>&& log, OutputCallback&& outputCallback)
    {
        return adoptRef(*new TestVideoEncoder(name, failingEncodeIndex, WTF::move(log), WTF::move(outputCallback)));
    }

private:
    TestVideoEncoder(ASCIILiteral name, std::optional<size_t> failingEncodeIndex, Ref<EventLog>&& log, OutputCallback&& outputCallback)
        : m_name(name)
        , m_failingEncodeIndex(failingEncodeIndex)
        , m_log(WTF::move(log))
        , m_outputCallback(WTF::move(outputCallback))
    {
    }

    Ref<EncodePromise> encode(RawFrame&& frame, bool shouldGenerateKeyFrame) final
    {
        if (m_encodeCount++ == m_failingEncodeIndex) {
            m_log->append(makeString(m_name, " fails "_s, frame.timestamp));
            return EncodePromise::createAndReject("Encoding failed"_s);
        }

        m_log->append(makeString(m_name, " encodes "_s, frame.timestamp, shouldGenerateKeyFrame ? " as key frame"_s : ""_s));
        m_outputCallback({ .data = Vector<uint8_t> { byteCast<uint8_t>(m_name.span8()) }, .isKeyFrame = shouldGenerateKeyFrame, .timestamp = frame.timestamp });
        return EncodePromise::createAndResolve();
    }

    Ref<GenericPromise> setRates(uint64_t bitRate, double) final
    {
        m_log->append(makeString(m_name, " sets bitrate "_s, bitRate));
        return GenericPromise::createAndResolve();
    }

    Ref<GenericPromise> flush() final
    {
        m_log->append(makeString(m_name, " flushes"_s));
        return GenericPromise::createAndResolve();
    }

    void reset() final { m_log->append(makeString(m_name, " resets"_s)); }
    void close() final { m_log->append(makeString(m_name, " closes"_s)); }

    const ASCIILiteral m_name;
    const std::optional<size_t> m_failingEncodeIndex;
    const Ref<EventLog> m_log;
    const OutputCallback m_outputCallback;
    size_t m_encodeCount { 0 };
};

struct EncoderBehavior {
    bool shouldFailCreation { false };
    std::optional<size_t> failingEncodeIndex;
};

static SwitchingVideoEncoder::EncoderCreator encoderCreator(ASCIILiteral name, Ref<EventLog>& log, EncoderBehavior behavior = { })
{
    return [name, log = Ref { log }, behavior](const String&, const VideoEncoder::Config& config, VideoEncoder::DescriptionCallback&&, VideoEncoder::OutputCallback&& outputCallback) -> Ref<VideoEncoder::CreatePromise> {
        log->append(makeString(name, " is created with bitrate "_s, config.bitRate));
        if (behavior.shouldFailCreation)
            return VideoEncoder::CreatePromise::createAndReject("Creation failed"_s);
        return VideoEncoder::CreatePromise::createAndResolve(Ref<VideoEncoder> { TestVideoEncoder::create(name, behavior.failingEncodeIndex, log.copyRef(), WTF::move(outputCallback)) });
    };
}

static VideoEncoder::OutputCallback outputLogger(Ref<EventLog>& outputs)
{
    return [outputs = Ref { outputs }](VideoEncoder::EncodedFrame&& frame) {
        outputs->append(makeString(String { byteCast<Latin1Character>(frame.data.span()) }, ' ', frame.timestamp, frame.isKeyFrame ? " key"_s : ""_s));
    };
}

static VideoEncoder::RawFrame rawFrame(int64_t timestamp)
{
    return { TestVideoFrame::create(), timestamp, { } };
}

template<typename Promise>
static typename Promise::Result waitFor(Ref<Promise>&& promise)
{
    bool isDone = false;
    std::optional<typename Promise::Result> result;
    promise->whenSettled(RunLoop::mainSingleton(), [&](auto&& value) {
        result = WTF::move(value);
        isDone = true;
    });
    Util::run(&isDone);
    return WTF::move(*result);
}

static Ref<VideoEncoder> createSwitchingEncoder(Ref<EventLog>& log, Ref<EventLog>& outputs, EncoderBehavior primaryBehavior, EncoderBehavior fallbackBehavior = { })
{
    auto result = waitFor(SwitchingVideoEncoder::create("codec"_s, { .bitRate = 1000 }, encoderCreator("hardware"_s, log, primaryBehavior), encoderCreator("software"_s, log, fallbackBehavior), [](auto&&) { }, outputLogger(outputs)));
    EXPECT_TRUE(!!result);
    return WTF::move(*result);
}

TEST(SwitchingVideoEncoder, UsesPrimaryEncoder)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { });

    EXPECT_TRUE(!!waitFor(encoder->encode(rawFrame(1), true)));
    EXPECT_TRUE(!!waitFor(encoder->encode(rawFrame(2), false)));
    EXPECT_TRUE(!!waitFor(encoder->flush()));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, hardware encodes 1 as key frame, hardware encodes 2, hardware flushes");
    EXPECT_EQ(outputs->events(), "hardware 1 key, hardware 2");
    encoder->close();
}

TEST(SwitchingVideoEncoder, FallsBackWhenPrimaryEncoderCreationFails)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { .shouldFailCreation = true });

    EXPECT_TRUE(!!waitFor(encoder->encode(rawFrame(1), true)));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, software is created with bitrate 1000, software encodes 1 as key frame");
    EXPECT_EQ(outputs->events(), "software 1 key");
    encoder->close();
}

TEST(SwitchingVideoEncoder, FailsWhenAllEncoderCreationsFail)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    auto result = waitFor(SwitchingVideoEncoder::create("codec"_s, { }, encoderCreator("hardware"_s, log, { .shouldFailCreation = true }), encoderCreator("software"_s, log, { .shouldFailCreation = true }), [](auto&&) { }, outputLogger(outputs)));

    EXPECT_FALSE(!!result);
    EXPECT_EQ(log->events(), "hardware is created with bitrate 0, software is created with bitrate 0");
}

TEST(SwitchingVideoEncoder, SwitchesWhenPrimaryEncoderFailsEncodingItsFirstFrame)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { .failingEncodeIndex = 0 });

    EXPECT_TRUE(!!waitFor(encoder->setRates(2000, 30)));

    // Frames wait for the result of the first frame. The fallback encoder then encodes them in order, starting with a key frame, with the latest rates.
    auto firstFrame = encoder->encode(rawFrame(1), false);
    auto secondFrame = encoder->encode(rawFrame(2), false);
    auto thirdFrame = encoder->encode(rawFrame(3), false);
    auto flush = encoder->flush();
    EXPECT_TRUE(!!waitFor(WTF::move(firstFrame)));
    EXPECT_TRUE(!!waitFor(WTF::move(secondFrame)));
    EXPECT_TRUE(!!waitFor(WTF::move(thirdFrame)));
    EXPECT_TRUE(!!waitFor(WTF::move(flush)));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, hardware sets bitrate 2000, hardware fails 1, hardware closes, software is created with bitrate 2000, software encodes 1 as key frame, software encodes 2, software encodes 3, software flushes");
    EXPECT_EQ(outputs->events(), "software 1 key, software 2, software 3");
    encoder->close();
}

TEST(SwitchingVideoEncoder, DoesNotSwitchOncePrimaryEncoderEncodedAFrame)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { .failingEncodeIndex = 1 });

    EXPECT_TRUE(!!waitFor(encoder->encode(rawFrame(1), true)));
    EXPECT_FALSE(!!waitFor(encoder->encode(rawFrame(2), false)));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, hardware encodes 1 as key frame, hardware fails 2");
    EXPECT_EQ(outputs->events(), "hardware 1 key");
    encoder->close();
}

TEST(SwitchingVideoEncoder, FailsWhenFallbackEncoderFailsEncoding)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { .failingEncodeIndex = 0 }, { .failingEncodeIndex = 0 });

    EXPECT_FALSE(!!waitFor(encoder->encode(rawFrame(1), true)));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, hardware fails 1, hardware closes, software is created with bitrate 1000, software fails 1");
    EXPECT_EQ(outputs->events(), "");
    encoder->close();
}

TEST(SwitchingVideoEncoder, CloseRejectsPendingEncodes)
{
    auto log = EventLog::create();
    auto outputs = EventLog::create();
    Ref encoder = createSwitchingEncoder(log, outputs, { });

    encoder->close();
    EXPECT_FALSE(!!waitFor(encoder->encode(rawFrame(1), true)));

    EXPECT_EQ(log->events(), "hardware is created with bitrate 1000, hardware closes");
    EXPECT_EQ(outputs->events(), "");
}

} // namespace TestWebKitAPI

#endif // ENABLE(VIDEO)
