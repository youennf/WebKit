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

// Forward declarations of the private CGVirtualDisplay API. The header lives at
// CoreGraphics.framework/PrivateHeaders/CGVirtualDisplay.h in the Internal SDK, but the module map
// doesn't export it so <CoreGraphics/CGVirtualDisplay.h> doesn't resolve under modular import. The
// symbols themselves are exported by CoreGraphics.framework at runtime, so declaring the interfaces
// we touch is enough.
typedef NS_ENUM(uint32_t, CGVirtualDisplayHiDPIMode) {
    CGVirtualDisplayHiDPIModeDisable = 0,
    CGVirtualDisplayHiDPIModeEnable  = 1,
    CGVirtualDisplayHiDPIModeAuto    = 2,
};

@interface CGVirtualDisplayDescriptor : NSObject
@property (readwrite, assign, nonatomic) uint32_t vendorID;
@property (readwrite, assign, nonatomic) uint32_t productID;
@property (readwrite, assign, nonatomic) uint32_t serialNumber;
@property (readwrite, strong, nullable, nonatomic) NSString *name;
@property (readwrite, assign, nonatomic) CGSize sizeInMillimeters;
@property (readwrite, assign, nonatomic) uint32_t maxPixelsWide;
@property (readwrite, assign, nonatomic) uint32_t maxPixelsHigh;
@end

@interface CGVirtualDisplayMode : NSObject
- (nonnull instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
@property (readwrite, strong, nullable, nonatomic) NSArray<CGVirtualDisplayMode *> *modes;
@property (readwrite, assign, nonatomic) CGVirtualDisplayHiDPIMode hiDPI;
@end

@interface CGVirtualDisplay : NSObject
- (nullable instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor * _Nonnull)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings * _Nonnull)settings;
@property (readonly, assign, nonatomic) CGDirectDisplayID displayID;
@end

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

// Creates a virtual display of the given size in points. The caller keeps the display alive for as long as it hosts a window.
static RetainPtr<CGVirtualDisplay> createVirtualDisplay(uint32_t pointsWide, uint32_t pointsHigh, uint32_t& displayID)
{
    displayID = 0;

    RetainPtr descriptor = adoptNS([[CGVirtualDisplayDescriptor alloc] init]);
    [descriptor setName:@"Safari Tab Capture Mirror"];
    [descriptor setVendorID:0x610 /* ASCII 'a' */];
    [descriptor setProductID:0x746361 /* ASCII 'tca' */];
    [descriptor setSerialNumber:0];
    // Give the display plenty of pixel headroom. CG installs its own standard mode sizes (800×600,
    // 1024×768, 1280×960, …) up to `maxPixelsWide/High`, and only installs a HiDPI (2x) variant for a
    // standard mode when both dimensions fit in half of max. If max is close to our content size,
    // the HiDPI variants top out well below our content and the only mode that fits is a 1x one.
    // 4000×3000 ensures HiDPI variants exist for all standard sizes up to 2000×1500 points, which
    // covers any plausible WKWebView.
    // The display is 1x at twice the requested size, which can be more than that on large screens.
    [descriptor setMaxPixelsWide:std::max<uint32_t>(4000, 2 * pointsWide)];
    [descriptor setMaxPixelsHigh:std::max<uint32_t>(3000, 2 * pointsHigh)];
    // Fake an unambiguously HiDPI physical panel so the OS picks the HiDPI (2x) variant of the mode
    // rather than the 1x variant. hiDPI = Enable installs both; the chooser is density-based and
    // only picks HiDPI when pixels/inch is high enough. ~290 ppi turns out to NOT be enough, so
    // shrink the fake physical size so density is beyond any plausible threshold: pointsWide/20 mm
    // gives ~1000 ppi at 2x.
    [descriptor setSizeInMillimeters:CGSizeMake(pointsWide / 20.0, pointsHigh / 20.0)];

    RetainPtr settings = adoptNS([[CGVirtualDisplaySettings alloc] init]);
    [settings setHiDPI:CGVirtualDisplayHiDPIModeEnable];
    RetainPtr mode = adoptNS([[CGVirtualDisplayMode alloc] initWithWidth:pointsWide height:pointsHigh refreshRate:60]);
    [settings setModes:@[mode.get()]];

    RetainPtr display = adoptNS([[CGVirtualDisplay alloc] initWithDescriptor:descriptor.get()]);
    if (!display) {
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow createVirtualDisplay - initWithDescriptor returned nil.");
        return nullptr;
    }
    if (![display applySettings:settings.get()]) {
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow createVirtualDisplay - applySettings failed.");
        return nullptr;
    }

    displayID = [display displayID];
    RELEASE_LOG(WebRTC, "TabCaptureWindow createVirtualDisplay - created %ux%u (points) display, displayID=%u.", pointsWide, pointsHigh, displayID);
    return display;
}

static NSScreen *screenForDisplayID(uint32_t displayID)
{
    for (NSScreen *screen in [NSScreen screens]) {
        NSNumber *idNumber = [[screen deviceDescription] objectForKey:@"NSScreenNumber"];
        if ([idNumber unsignedIntValue] == displayID)
            return screen;
    }
    return nil;
}

struct VirtualDisplayWaitContext {
    uint32_t displayID { 0 };
    std::atomic<bool> appeared { false };
};

static void virtualDisplayReconfigurationCallback(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void* userInfo)
{
    auto* context = static_cast<VirtualDisplayWaitContext*>(userInfo);
    if (static_cast<uint32_t>(display) == context->displayID && (flags & kCGDisplayAddFlag))
        context->appeared.store(true, std::memory_order_release);
}

// A virtual display may not appear in [NSScreen screens] on the run loop turn it is created. Spin the run loop so that
// the display reconfiguration callback can fire, and also keep polling [NSScreen screens]: the callback may fire before
// NSScreen updates, or be missed entirely.
static NSScreen *waitForVirtualDisplayScreen(uint32_t displayID, NSTimeInterval maxWait)
{
    if (NSScreen *screen = screenForDisplayID(displayID))
        return screen;

    VirtualDisplayWaitContext context;
    context.displayID = displayID;
    CGError error = CGDisplayRegisterReconfigurationCallback(virtualDisplayReconfigurationCallback, &context);
    if (error != kCGErrorSuccess)
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow waitForVirtualDisplayScreen - CGDisplayRegisterReconfigurationCallback failed (%d); falling back to polling only.", error);

    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:maxWait];
    NSScreen *screen = nil;
    while (!screen && [[NSDate date] compare:deadline] == NSOrderedAscending) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
        screen = screenForDisplayID(displayID);
    }
    if (error == kCGErrorSuccess)
        CGDisplayRemoveReconfigurationCallback(virtualDisplayReconfigurationCallback, &context);
    return screen;
}

// The window is far off screen, where it does not belong to any display, which makes its backing scale and
// ScreenCaptureKit's view of it unreliable. Put it on a virtual display instead when possible.
static RetainPtr<CGVirtualDisplay> createVirtualDisplayForWebView(WKWebView *webView, const WebCore::FloatBoxExtent& insets, NSPoint& windowOrigin)
{
    NSRect webViewFrame = [webView frame];
    NSSize contentSize = NSMakeSize(std::max<CGFloat>(1, (NSWidth(webViewFrame) ?: initialWidth) - insets.left() - insets.right()), std::max<CGFloat>(1, (NSHeight(webViewFrame) ?: initialHeight) - insets.top() - insets.bottom()));

    // Size the display for the largest the WKWebView can get on its screen, so that resizing the
    // capture window never needs to reconfigure the display, which can abort a live resize.
    NSSize displaySize = contentSize;
    if (NSScreen *webViewScreen = [[webView window] screen])
        displaySize = NSMakeSize(std::max(contentSize.width, NSWidth([webViewScreen frame])), std::max(contentSize.height, NSHeight([webViewScreen frame])));

    uint32_t displayID = 0;
    RetainPtr virtualDisplay = createVirtualDisplay(static_cast<uint32_t>(displaySize.width), static_cast<uint32_t>(displaySize.height), displayID);
    if (!virtualDisplay || !displayID)
        return nullptr;

    NSScreen *screen = waitForVirtualDisplayScreen(displayID, 1.0);
    if (!screen) {
        RELEASE_LOG_ERROR(WebRTC, "TabCaptureWindow createVirtualDisplayForWebView - virtual display %u created but its screen never appeared; falling back to off-screen placement.", displayID);
        return nullptr;
    }

    // CoreGraphics rejects CGDisplaySetDisplayMode on virtual displays, and keeps the 1x variant of the mode. The window
    // compensates by scaling the layer tree mirror, see m_mirrorScale.
    windowOrigin = [screen frame].origin;
    RELEASE_LOG(WebRTC, "TabCaptureWindow createVirtualDisplayForWebView - virtual display %u at (%g,%g).", displayID, windowOrigin.x, windowOrigin.y);
    return virtualDisplay;
}

static RetainPtr<NSWindow> createOffscreenWindow(NSPoint origin)
{
    NSRect offscreenFrame = NSMakeRect(origin.x, origin.y, initialWidth, initialHeight);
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
    NSPoint windowOrigin = NSMakePoint(offscreenCoordinate, offscreenCoordinate);
    RetainPtr<CGVirtualDisplay> virtualDisplay;
    // To compare both approaches, the WebKitTabCaptureUsesOffscreenWindow default keeps the window far off screen.
    if ([[NSUserDefaults standardUserDefaults] boolForKey:@"WebKitTabCaptureUsesOffscreenWindow"])
        RELEASE_LOG(WebRTC, "TabCaptureWindow::create - WebKitTabCaptureUsesOffscreenWindow is set; not using a virtual display.");
    else
        virtualDisplay = createVirtualDisplayForWebView(page.cocoaView().get(), page.obscuredContentInsets(), windowOrigin);

    RetainPtr window = createOffscreenWindow(windowOrigin);
    if (!window)
        return nullptr;

    return adoptRef(*new TabCaptureWindow(page, WTF::move(window), WTF::move(virtualDisplay)));
}

TabCaptureWindow::TabCaptureWindow(WebPageProxy& page, RetainPtr<NSWindow>&& window, RetainPtr<CGVirtualDisplay>&& virtualDisplay)
    : m_page(page)
    , m_window(WTF::move(window))
    , m_virtualDisplay(WTF::move(virtualDisplay))
    , m_mirrorScale(m_virtualDisplay ? 2 : 1)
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
    m_virtualDisplay = nullptr;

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
    // The cursor layer is also scaled by the mirror scale.
    [cursorLayer setContentsScale:[m_window backingScaleFactor] * m_mirrorScale];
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

    // Render the WKWebView content below the obscured content insets, scaled by the mirror scale.
    auto insets = page->obscuredContentInsets();
    RetainPtr contentViewLayer = [[m_window contentView] layer];
    auto sublayerTransform = CATransform3DTranslate(CATransform3DMakeScale(m_mirrorScale, m_mirrorScale, 1), -insets.left(), -insets.top(), 0);
    if (!CATransform3DEqualToTransform(sublayerTransform, [contentViewLayer sublayerTransform]))
        [contentViewLayer setSublayerTransform:sublayerTransform];

    // The virtual display is sized for the largest the WKWebView can get, so only the window changes.
    NSSize size = [webView frame].size;
    size.width = (size.width - insets.left() - insets.right()) * m_mirrorScale;
    size.height = (size.height - insets.top() - insets.bottom()) * m_mirrorScale;
    if (size.width > 0 && size.height > 0 && !NSEqualSizes(size, [[m_window contentView] frame].size))
        [m_window setContentSize:size];
}

} // namespace WebKit

#endif // HAVE(WINDOW_CAPTURE)
