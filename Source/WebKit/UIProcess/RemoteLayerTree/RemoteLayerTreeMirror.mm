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
#import "RemoteLayerTreeMirror.h"

#import "LayerProperties.h"
#import "RemoteLayerTreeCommitBundle.h"
#import "RemoteLayerTreeDrawingAreaProxy.h"
#import "RemoteLayerTreeTransaction.h"
#import <QuartzCore/QuartzCore.h>
#import <pal/spi/cocoa/QuartzCoreSPI.h>
#import <wtf/Borrow.h>
#import <wtf/MainThread.h>
#import <wtf/TZoneMallocInlines.h>

@interface WKMirrorContainerLayer : CALayer
- (void)setDidEnterLayerTreeHandler:(Function<void()>&&)handler;
@end

@implementation WKMirrorContainerLayer {
    Function<void()> _didEnterLayerTreeHandler;
}

- (void)setDidEnterLayerTreeHandler:(Function<void()>&&)handler
{
    _didEnterLayerTreeHandler = WTF::move(handler);
}

- (id<CAAction>)actionForKey:(NSString *)key
{
    // Sent when the layer joins a layer tree that is in a context, directly or through an ancestor.
    if (_didEnterLayerTreeHandler && isMainThread() && [key isEqualToString:kCAOnOrderIn])
        _didEnterLayerTreeHandler();

    // No implicit animations, like WebActionDisablingCALayerDelegate.
    return nil;
}

@end

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RemoteLayerTreeMirror);
WTF_MAKE_TZONE_ALLOCATED_IMPL(RemoteLayerTreeMirrorLayers);

void RemoteLayerTreeMirrorLayers::setLayers(Vector<Layers>&& layers)
{
    ASSERT(isMainRunLoop());
    Locker locker { m_lock };
    m_layers = WTF::move(layers);
}

void RemoteLayerTreeMirrorLayers::copyGeometryFromPrimaryLayers() const
{
    Locker locker { m_lock };
    for (auto& layers : m_layers) {
        RetainPtr primaryLayer = layers.primaryLayer;
        RetainPtr mirrorLayer = layers.mirrorLayer;

        auto position = [primaryLayer position];
        if (!CGPointEqualToPoint(position, [mirrorLayer position]))
            [mirrorLayer setPosition:position];

        auto bounds = [primaryLayer bounds];
        if (!CGRectEqualToRect(bounds, [mirrorLayer bounds]))
            [mirrorLayer setBounds:bounds];

        auto transform = [primaryLayer transform];
        if (!CATransform3DEqualToTransform(transform, [mirrorLayer transform]))
            [mirrorLayer setTransform:transform];
    }
}

RemoteLayerTreeMirror::RemoteLayerTreeMirror(RemoteLayerTreeDrawingAreaProxy& drawingArea)
    : m_host(drawingArea, RemoteLayerTreeHost::Role::Mirror)
    , m_mirrorRootLayer(adoptNS([[WKMirrorContainerLayer alloc] init]))
    , m_threadSafeLayers(RemoteLayerTreeMirrorLayers::create())
{
    [m_mirrorRootLayer setName:@"Layer tree mirror container"];
    [m_mirrorRootLayer setAnchorPoint:CGPointZero];
    [m_mirrorRootLayer setMasksToBounds:YES];
    [m_mirrorRootLayer setDidEnterLayerTreeHandler:[weakDrawingArea = WeakPtr { drawingArea }] {
        if (RefPtr drawingArea = weakDrawingArea.get())
            drawingArea->mirrorDidEnterLayerTree();
    }];
}

RemoteLayerTreeMirror::~RemoteLayerTreeMirror()
{
    // Clients can keep the layer alive.
    [m_mirrorRootLayer setDidEnterLayerTreeHandler:nullptr];
    m_threadSafeLayers->setLayers({ });
}

CALayer *RemoteLayerTreeMirror::layer() const
{
    return m_mirrorRootLayer;
}

void RemoteLayerTreeMirror::willRequestFullState(WebCore::ProcessIdentifier processIdentifier)
{
    m_processesAwaitingFullState.add(processIdentifier);
}

void RemoteLayerTreeMirror::didReceiveFullState(const IPC::Connection& connection, WebCore::ProcessIdentifier processIdentifier, const RemoteLayerTreeFullState& fullState, bool hasMainFrame, const RemoteLayerTreeHost& primaryHost)
{
    ASSERT(m_processesAwaitingFullState.contains(processIdentifier));
    if (!m_processesAwaitingFullState.remove(processIdentifier))
        return;

    for (auto& transaction : borrow(fullState)) {
        std::optional<MainFrameData> mainFrameData;
        if (hasMainFrame && !transaction->remoteContextHostedIdentifier())
            mainFrameData = MainFrameData { };
        m_host.updateLayerTree(connection, transaction, mainFrameData);
    }

    for (auto& transaction : borrow(fullState)) {
        for (auto layerID : transaction->changedLayerProperties().keys()) {
            copyContentsFromPrimaryLayer(layerID, primaryHost);
            // The full state does not contain the CA animations added before it, but the primary layers have them.
            copyAnimationsFromPrimaryLayer(layerID, primaryHost);
        }
    }

    updateThreadSafeLayers(primaryHost);
    copyGeometryFromPrimaryTree();

    if (hasMainFrame) {
        ASSERT(m_host.rootLayer());
        if (RetainPtr rootLayer = m_host.rootLayer())
            [m_mirrorRootLayer setSublayers:@[ rootLayer.get() ]];
    }

    updateLayerFrom(primaryHost);
}

void RemoteLayerTreeMirror::didCommitTransactionToPrimaryTree(const IPC::Connection& connection, const RemoteLayerTreeTransaction& transaction, const std::optional<MainFrameData>& mainFrameData, const TransactionID& transactionID, const RemoteLayerTreeHost& primaryHost)
{
    bool isWaitingForFullState = m_processesAwaitingFullState.contains(transactionID.processIdentifier());
    if (isWaitingForFullState)
        return;

    m_host.updateLayerTree(connection, transaction, mainFrameData);
    ASSERT(!m_host.rootLayer() || [m_host.rootLayer() superlayer] == m_mirrorRootLayer);

    if (!transaction.createdLayers().isEmpty() || !transaction.destroyedLayers().isEmpty())
        updateThreadSafeLayers(primaryHost);

    for (auto& [layerID, properties] : transaction.changedLayerProperties()) {
        copyContentsFromPrimaryLayer(layerID, primaryHost);
        if (properties->changedProperties.contains(LayerChange::AnimationsChanged))
            copyPresentationModifiersFromPrimaryLayer(layerID, primaryHost);
    }

    updateLayerFrom(primaryHost);
}

void RemoteLayerTreeMirror::didSetLayerContentsInPrimaryTree(WebCore::PlatformLayerIdentifier layerID, const RemoteLayerTreeHost& primaryHost)
{
    copyContentsFromPrimaryLayer(layerID, primaryHost);
}

void RemoteLayerTreeMirror::copyContentsFromPrimaryLayer(WebCore::PlatformLayerIdentifier layerID, const RemoteLayerTreeHost& primaryHost)
{
    RefPtr primaryNode = primaryHost.nodeForID(layerID);
    RefPtr mirrorNode = m_host.nodeForID(layerID);
    if (primaryNode && mirrorNode)
        mirrorNode->copyContentsFrom(*primaryNode);
}

void RemoteLayerTreeMirror::copyAnimationsFromPrimaryLayer(WebCore::PlatformLayerIdentifier layerID, const RemoteLayerTreeHost& primaryHost)
{
    RetainPtr primaryLayer = primaryHost.layerForID(layerID);
    RetainPtr mirrorLayer = m_host.layerForID(layerID);
    if (!primaryLayer || !mirrorLayer)
        return;

    [mirrorLayer removeAllAnimations];
    // FIXME: Remove the suppression once https://github.com/llvm/llvm-project/pull/230818 is deployed (rdar://189710680).
    for (SUPPRESS_UNRETAINED_LOCAL NSString *key in [primaryLayer animationKeys]) {
        // The copy keeps the begin time that CA set on the primary animation, so both layers stay in sync.
        RetainPtr animation = adoptNS([[primaryLayer animationForKey:key] copy]);
        [animation setDelegate:nil];
        [mirrorLayer addAnimation:animation.get() forKey:key];
    }

    copyPresentationModifiersFromPrimaryLayer(layerID, primaryHost);
}

void RemoteLayerTreeMirror::copyPresentationModifiersFromPrimaryLayer(WebCore::PlatformLayerIdentifier layerID, const RemoteLayerTreeHost& primaryHost)
{
    RetainPtr primaryLayer = primaryHost.layerForID(layerID);
    RetainPtr mirrorLayer = m_host.layerForID(layerID);
    if (!primaryLayer || !mirrorLayer)
        return;

    RetainPtr presentationModifiers = [primaryLayer presentationModifiers];
    if ([presentationModifiers count] || [[mirrorLayer presentationModifiers] count])
        [mirrorLayer setPresentationModifiers:presentationModifiers];
}

void RemoteLayerTreeMirror::copyAnimationsFromPrimaryTree(const RemoteLayerTreeHost& primaryHost)
{
    for (auto layerID : m_host.nodes().keys())
        copyAnimationsFromPrimaryLayer(layerID, primaryHost);
}

void RemoteLayerTreeMirror::copyGeometryFromPrimaryTree()
{
    m_threadSafeLayers->copyGeometryFromPrimaryLayers();
}

void RemoteLayerTreeMirror::updateThreadSafeLayers(const RemoteLayerTreeHost& primaryHost)
{
    Vector<RemoteLayerTreeMirrorLayers::Layers> layers;
    layers.reserveInitialCapacity(m_host.nodes().size());
    for (auto& [layerID, mirrorNode] : m_host.nodes()) {
        if (RetainPtr primaryLayer = primaryHost.layerForID(layerID))
            layers.append({ WTF::move(primaryLayer), mirrorNode->layer() });
    }
    m_threadSafeLayers->setLayers(WTF::move(layers));
}

void RemoteLayerTreeMirror::updateLayerFrom(const RemoteLayerTreeHost& primaryHost)
{
    // Use the coordinate space of the primary root layer, so that the mirror root keeps the same geometry.
    RetainPtr primaryRootSuperlayer = [primaryHost.rootLayer() superlayer];
    if (!primaryRootSuperlayer)
        return;

    auto bounds = [primaryRootSuperlayer bounds];
    if (!CGRectEqualToRect(bounds, [m_mirrorRootLayer bounds]))
        [m_mirrorRootLayer setBounds:bounds];

    // The primary root superlayer may inherit its flipping from an ancestor, like the web view layer on macOS. We flip it relative to its superlayer.
    bool isGeometryFlipped = [primaryRootSuperlayer contentsAreFlipped] != [[m_mirrorRootLayer superlayer] contentsAreFlipped];
    if (isGeometryFlipped != [m_mirrorRootLayer isGeometryFlipped])
        [m_mirrorRootLayer setGeometryFlipped:isGeometryFlipped];

    auto sublayerTransform = [primaryRootSuperlayer sublayerTransform];
    if (!CATransform3DEqualToTransform(sublayerTransform, [m_mirrorRootLayer sublayerTransform]))
        [m_mirrorRootLayer setSublayerTransform:sublayerTransform];
}

void RemoteLayerTreeMirror::processDidTerminate(WebCore::ProcessIdentifier processIdentifier, const RemoteLayerTreeHost& primaryHost)
{
    m_processesAwaitingFullState.remove(processIdentifier);
    m_host.remotePageProcessDidTerminate(processIdentifier);
    updateThreadSafeLayers(primaryHost);
}

void RemoteLayerTreeMirror::processDidLeavePage(WebCore::ProcessIdentifier processIdentifier)
{
    m_processesAwaitingFullState.remove(processIdentifier);
}

} // namespace WebKit
