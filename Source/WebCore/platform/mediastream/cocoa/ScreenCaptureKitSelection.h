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

#if HAVE(SCREEN_CAPTURE_KIT)

#include <WebCore/CaptureDevice.h>
#include <WebCore/IntSize.h>
#include <wtf/Function.h>
#include <wtf/Noncopyable.h>
#include <wtf/RetainPtr.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/text/WTFString.h>

OBJC_CLASS SCContentFilter;

namespace WebCore {

class ScreenCaptureKitSelection final {
    WTF_MAKE_TZONE_ALLOCATED(ScreenCaptureKitSelection);
    WTF_MAKE_NONCOPYABLE(ScreenCaptureKitSelection);
    WTF_MAKE_NONMOVABLE(ScreenCaptureKitSelection);
public:
    // The event handler is called with Muted and Unmuted when the capture source stops and starts producing data, for instance on mute and unmute.
    // It is called with Unregistered at most once, either explicitly through unregister() or when the selection is destroyed. A selection starts unmuted.
    enum class Event : uint8_t { Muted, Unmuted, Unregistered };
    using EventHandler = Function<void(Event)>;

    static std::unique_ptr<ScreenCaptureKitSelection> create(RetainPtr<SCContentFilter>&& filter, String&& deviceID, CaptureDevice::DeviceType deviceType, EventHandler&& eventHandler)
    {
        return std::unique_ptr<ScreenCaptureKitSelection>(new ScreenCaptureKitSelection(WTF::move(filter), WTF::move(deviceID), deviceType, WTF::move(eventHandler)));
    }

    ~ScreenCaptureKitSelection() { unregister(); }

    void setMuted(bool isMuted)
    {
        if (!m_eventHandler || m_isMuted == isMuted)
            return;

        m_isMuted = isMuted;
        m_eventHandler(isMuted ? Event::Muted : Event::Unmuted);
    }

    void unregister()
    {
        if (auto eventHandler = std::exchange(m_eventHandler, nullptr))
            eventHandler(Event::Unregistered);
    }

    SCContentFilter* contentFilter() const { return m_filter.get(); }
    const String& deviceID() const { return m_deviceID; }
    CaptureDevice::DeviceType deviceType() const { return m_deviceType; }
    // Size in pixels given when requesting the capture, for content filters that do not know it, like the one of a window that was just created.
    std::optional<IntSize> requestedContentSize() const { return m_requestedContentSize; }

    void setFilter(RetainPtr<SCContentFilter>&& filter) { m_filter = WTF::move(filter); }
    void setRequestedContentSize(std::optional<IntSize> size) { m_requestedContentSize = size; }

private:
    ScreenCaptureKitSelection(RetainPtr<SCContentFilter>&& filter, String&& deviceID, CaptureDevice::DeviceType deviceType, EventHandler&& eventHandler)
        : m_filter(WTF::move(filter))
        , m_deviceID(WTF::move(deviceID))
        , m_deviceType(deviceType)
        , m_eventHandler(WTF::move(eventHandler))
    {
    }

    RetainPtr<SCContentFilter> m_filter;
    const String m_deviceID;
    const CaptureDevice::DeviceType m_deviceType { CaptureDevice::DeviceType::Unknown };
    std::optional<IntSize> m_requestedContentSize;
    EventHandler m_eventHandler;
    bool m_isMuted { false };
};

} // namespace WebCore

#endif // HAVE(SCREEN_CAPTURE_KIT)
