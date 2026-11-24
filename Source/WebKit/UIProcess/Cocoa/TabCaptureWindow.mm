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

#import "config.h"
#import "TabCaptureWindow.h"

#if HAVE(WINDOW_CAPTURE)

#import "Logging.h"
#import "RemoteLayerTreeDrawingAreaProxy.h"
#import "WKWebViewInternal.h"
#import "WebPageProxy.h"
#import <wtf/TZoneMallocInlines.h>

@interface WKTabCaptureFlippedView : NSView
@end

@implementation WKTabCaptureFlippedView
- (BOOL)isFlipped
{
    return YES;
}
@end

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(TabCaptureWindow);

constexpr CGFloat initialWidth = 640;
constexpr CGFloat initialHeight = 480;
constexpr CGFloat offscreenCoordinate = -100000;

static RetainPtr<NSWindow> createOffscreenWindow()
{
    NSRect offscreenFrame = NSMakeRect(offscreenCoordinate, offscreenCoordinate, initialWidth, initialHeight);
    RetainPtr window = adoptNS([[NSWindow alloc] initWithContentRect:offscreenFrame styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO]);
    [window setReleasedWhenClosed:NO];
    [window setBackgroundColor:[NSColor whiteColor]];
    [window setCollectionBehavior:NSWindowCollectionBehaviorTransient];

    RetainPtr contentView = adoptNS([[WKTabCaptureFlippedView alloc] init]);
    [contentView setWantsLayer:YES];
    [window setContentView:contentView];
    [window orderFrontRegardless];

    if ([window windowNumber] <= 0) {
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow createOffscreenWindow - no windowNumber for window %p.", window.get());
        [window close];
        return nullptr;
    }

    return window;
}

RefPtr<TabCaptureWindow> TabCaptureWindow::create(WebPageProxy& page)
{
    RetainPtr window = createOffscreenWindow();
    if (!window)
        return nullptr;

    return adoptRef(*new TabCaptureWindow(page, WTF::move(window)));
}

TabCaptureWindow::TabCaptureWindow(WebPageProxy& page, RetainPtr<NSWindow>&& window)
    : m_page(page)
    , m_window(WTF::move(window))
    , m_mirrorRequest(NativePromiseRequest::create())
{
    attachLayer(page);
    updateSize();
    installCursorOverlay();
}

TabCaptureWindow::~TabCaptureWindow()
{
    invalidate();
}

void TabCaptureWindow::setPage(WebPageProxy& page)
{
    if (m_page == &page)
        return;

    detachFromPage();

    m_page = page;
    attachLayer(page);
    updateSize();
    updateCursor();
}

void TabCaptureWindow::detachFromPage()
{
    // Disconnect the attach and invalidation callbacks first, as disabling the mirror resolves its invalidation promise.
    bool isMirrorRequestPending = m_mirrorRequest->hasCallback();
    if (isMirrorRequestPending)
        m_mirrorRequest->disconnect();

    RetainPtr layer = std::exchange(m_layer, nullptr);
    [layer removeFromSuperlayer];

    RefPtr page = m_page;
    if (!page)
        return;

    RefPtr drawingArea = dynamicDowncast<RemoteLayerTreeDrawingAreaProxy>(page->drawingArea());
    if (drawingArea && ((isMirrorRequestPending && !layer) || drawingArea->isMirrorLayer(layer.get())))
        drawingArea->disableMirrorLayerTree();
}

uint32_t TabCaptureWindow::windowID() const
{
    return static_cast<uint32_t>([m_window windowNumber]);
}

WebCore::IntSize TabCaptureWindow::pixelSize() const
{
    NSSize size = [m_window frame].size;
    CGFloat scale = [m_window backingScaleFactor];
    return { static_cast<int>(std::round(size.width * scale)), static_cast<int>(std::round(size.height * scale)) };
}

void TabCaptureWindow::attachLayer(WebPageProxy& page)
{
    // The mirror of the previous drawing area, if any, has no content anymore.
    [std::exchange(m_layer, nullptr) removeFromSuperlayer];

    RefPtr drawingArea = dynamicDowncast<RemoteLayerTreeDrawingAreaProxy>(page.drawingArea());
    if (!drawingArea) {
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow::attachLayer - drawing area is not a RemoteLayerTreeDrawingAreaProxy; mirror unavailable.");
        didFailToAttachLayer();
        return;
    }

    drawingArea->enableMirrorLayerTree()->whenSettled(RunLoop::mainSingleton(), [weakThis = WeakPtr { *this }](auto&& result) {
        RefPtr protectedThis = weakThis;
        if (!protectedThis)
            return;

        protectedThis->m_mirrorRequest->complete();
        if (!result) {
            RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow::attachLayer - could not mirror the layer tree; aborting.");
            protectedThis->didFailToAttachLayer();
            return;
        }

        // Set the layer first so that invalidate() disables the mirror even if we fail to use it.
        protectedThis->m_layer = result->layer;
        RetainPtr contentViewLayer = [[protectedThis->m_window contentView] layer];
        if (!contentViewLayer) {
            RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow::attachLayer - no content view layer; aborting.");
            protectedThis->didFailToAttachLayer();
            return;
        }

        [contentViewLayer insertSublayer:result->layer.get() atIndex:0];
        protectedThis->updateSize();
        // The capture may already be running if the window moved to another page.
        if (protectedThis->m_readyPromiseProducer.isNothing())
            protectedThis->m_readyPromiseProducer.resolve();

        // The mirror goes away with its drawing area, for instance when a navigation swaps processes.
        // The page then has a new drawing area, which needs its own mirror.
        // detachFromPage() disconnects m_mirrorRequest before disabling the mirror, so this only runs when the mirror goes away on its own.
        result->invalidationPromise->whenSettled(RunLoop::mainSingleton(), [weakThis] {
            RefPtr protectedThis = weakThis;
            if (!protectedThis)
                return;

            protectedThis->m_mirrorRequest->complete();
            if (protectedThis->isInvalidated())
                return;

            RefPtr page = protectedThis->m_page;
            if (!page) {
                protectedThis->invalidate();
                return;
            }

            RELEASE_LOG(WebRTC, "TabCaptureWindow::attachLayer - mirror went away; attaching a new one.");
            protectedThis->attachLayer(*page);
        })->track(protectedThis->m_mirrorRequest);
    })->track(m_mirrorRequest);
}

void TabCaptureWindow::didFailToAttachLayer()
{
    // If the capture is already running, for instance after moving to another page, this stops it.
    invalidate();
    if (m_readyPromiseProducer.isNothing())
        m_readyPromiseProducer.reject();
}

void TabCaptureWindow::invalidate()
{
    if (m_isInvalidated)
        return;

    m_isInvalidated = true;
    removeCursorOverlay();
    detachFromPage();
    [std::exchange(m_window, nullptr) close];

    if (RefPtr page = m_page)
        page->tabCaptureWindowStateDidChange();
}

void TabCaptureWindow::setMuted(bool isMuted)
{
    if (m_isMuted == isMuted)
        return;

    RELEASE_LOG(WebRTC, "TabCaptureWindow::setMuted %d", isMuted);
    m_isMuted = isMuted;
    if (RefPtr page = m_page)
        page->tabCaptureWindowStateDidChange();

    // No frame is captured while muted, so do not track the cursor.
    if (isMuted)
        removeCursorOverlay();
    else if (!m_isInvalidated)
        installCursorOverlay();
}

void TabCaptureWindow::installCursorOverlay()
{
    // The captured window does not contain the mouse cursor, so draw it in a layer on top of the layer tree mirror.
    // This layer is also under the obscured content insets sublayer transform of the content view, so updateCursor()
    // positions it in WKWebView coordinates.
    RetainPtr cursorLayer = adoptNS([[CALayer alloc] init]);
    [cursorLayer setAnchorPoint:CGPointMake(0, 0)];
    [cursorLayer setContentsScale:[m_window backingScaleFactor]];
    [cursorLayer setZPosition:1000];
    [cursorLayer setHidden:YES];
    [[[m_window contentView] layer] addSublayer:cursorLayer.get()];
    m_cursorLayer = WTF::move(cursorLayer);

    // Local monitor for events in the browser windows, global monitor for events in other applications, so that
    // the cursor is still mirrored when the browser is not the active application. Neither consumes events.
    WeakPtr weakThis { *this };
    auto cursorEventBlock = ^(NSEvent *) {
        if (RefPtr protectedThis = weakThis)
            protectedThis->updateCursor();
    };
    m_cursorLocalMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged | NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp | NSEventMaskRightMouseDown | NSEventMaskRightMouseUp) handler:^NSEvent *(NSEvent *event) {
        cursorEventBlock(event);
        return event;
    }];
    m_cursorGlobalMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged) handler:cursorEventBlock];

    // Browser windows only deliver mouse moved events to the local monitor if they accept them.
    if (RefPtr page = m_page) {
        if (RetainPtr webViewWindow = [page->cocoaView() window]; webViewWindow && ![webViewWindow acceptsMouseMovedEvents])
            [webViewWindow setAcceptsMouseMovedEvents:YES];
    }

    // The cursor can change without mouse moves, for instance from JavaScript.
    m_cursorRefreshTimer = [NSTimer timerWithTimeInterval:0.1 repeats:YES block:^(NSTimer *) {
        if (RefPtr protectedThis = weakThis)
            protectedThis->updateCursor();
    }];
    [[NSRunLoop mainRunLoop] addTimer:m_cursorRefreshTimer.get() forMode:NSRunLoopCommonModes];

    updateCursor();
}

void TabCaptureWindow::removeCursorOverlay()
{
    if (RetainPtr monitor = std::exchange(m_cursorLocalMonitor, nullptr))
        [NSEvent removeMonitor:monitor.get()];
    if (RetainPtr monitor = std::exchange(m_cursorGlobalMonitor, nullptr))
        [NSEvent removeMonitor:monitor.get()];
    [std::exchange(m_cursorRefreshTimer, nullptr) invalidate];
    [std::exchange(m_cursorLayer, nullptr) removeFromSuperlayer];
}

void TabCaptureWindow::updateCursor()
{
    RefPtr page = m_page;
    if (!m_cursorLayer || !page)
        return;

    RetainPtr webView = page->cocoaView();
    RetainPtr webViewWindow = [webView window];
    if (!webViewWindow) {
        [m_cursorLayer setHidden:YES];
        return;
    }

    // Map the mouse location to WKWebView coordinates with a top-left origin.
    NSPoint mouseInWindow = [webViewWindow convertPointFromScreen:[NSEvent mouseLocation]];
    NSRect webViewInWindow = [webView convertRect:[webView bounds] toView:nil];
    CGFloat localX = mouseInWindow.x - NSMinX(webViewInWindow);
    CGFloat localYFromTop = NSHeight(webViewInWindow) - (mouseInWindow.y - NSMinY(webViewInWindow));

    // Hide the cursor when the mouse is outside of the WKWebView or over its obscured content insets.
    auto insets = page->obscuredContentInsets();
    bool isInsideContent = localX >= insets.left() && localX <= NSWidth(webViewInWindow) - insets.right()
        && localYFromTop >= insets.top() && localYFromTop <= NSHeight(webViewInWindow) - insets.bottom();
    if (!isInsideContent) {
        [m_cursorLayer setHidden:YES];
        return;
    }

    // PageClientImplMac::setCursor sets the cursor of the hit-tested element, so the current cursor reflects
    // link, I-beam, resize and custom cursors.
    RetainPtr cursor = [NSCursor currentCursor];
    RetainPtr image = [cursor image];
    NSSize imageSize = image ? [image size] : NSZeroSize;
    if (imageSize.width <= 0 || imageSize.height <= 0) {
        [m_cursorLayer setHidden:YES];
        return;
    }

    CGImageRef cgImage = [image CGImageForProposedRect:nullptr context:nil hints:nil];
    if (!cgImage) {
        [m_cursorLayer setHidden:YES];
        return;
    }

    NSPoint hotSpot = [cursor hotSpot];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [m_cursorLayer setContents:(__bridge id)cgImage];
    [m_cursorLayer setBounds:CGRectMake(0, 0, imageSize.width, imageSize.height)];
    // The content view sublayer transform shifts the cursor layer by the obscured content insets, like the mirror.
    [m_cursorLayer setPosition:CGPointMake(localX - hotSpot.x, localYFromTop - hotSpot.y)];
    [m_cursorLayer setHidden:NO];
    [CATransaction commit];
}

void TabCaptureWindow::updateSize()
{
    RefPtr page = m_page;
    if (!page)
        return;

    RetainPtr webView = page->cocoaView();
    if (!webView)
        return;

    auto insets = page->obscuredContentInsets();
    RetainPtr contentViewLayer = [[m_window contentView] layer];
    auto sublayerTransform = CATransform3DMakeTranslation(-insets.left(), -insets.top(), 0);
    if (!CATransform3DEqualToTransform(sublayerTransform, [contentViewLayer sublayerTransform]))
        [contentViewLayer setSublayerTransform:sublayerTransform];

    NSSize size = [webView frame].size;
    size.width -= insets.left() + insets.right();
    size.height -= insets.top() + insets.bottom();
    if (size.width > 0 && size.height > 0 && !NSEqualSizes(size, [[m_window contentView] frame].size))
        [m_window setContentSize:size];
}

} // namespace WebKit

#endif // HAVE(WINDOW_CAPTURE)
