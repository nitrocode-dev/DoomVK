// MetalFX spatial upscaling for the DoomVK shim (C API used by doomvk.c).
// Approach adapted from RisenSamurai's Detroit-Become-Human-Performance-boost-MetalFX (MIT):
// the game renders into stand-in images, MTLFXSpatialScaler upscales each frame for the real swapchain.
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#import <AppKit/AppKit.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    id<MTLCommandQueue> queue;  // our own queue: ordering with MoltenVK's work goes through a shared event
    id<MTLFXSpatialScaler> scaler;
    id<MTLTexture> src[8], dst;
    uint32_t n;
} Mfx;

void *mfx_create(void *device, void *const *src, uint32_t n, void *dst, uint32_t in_w, uint32_t in_h,
                 uint32_t out_w, uint32_t out_h) {
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)device;
        id<MTLTexture> d = (__bridge id<MTLTexture>)dst;
        if (!dev || !d || n == 0 || n > 8) return NULL;
        if (![MTLFXSpatialScalerDescriptor supportsDevice:dev]) { fprintf(stderr, "doomvk: metalfx off: device unsupported\n"); return NULL; }
        MTLFXSpatialScalerDescriptor *desc = [MTLFXSpatialScalerDescriptor new];
        desc.inputWidth = in_w, desc.inputHeight = in_h, desc.outputWidth = out_w, desc.outputHeight = out_h;
        desc.colorTextureFormat = ((__bridge id<MTLTexture>)src[0]).pixelFormat;
        desc.outputTextureFormat = d.pixelFormat;
        desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        id<MTLFXSpatialScaler> sc = [desc newSpatialScalerWithDevice:dev];
        if (!sc) {  // sRGB formats may be refused: use plain BGRA8 views (the images are MUTABLE_FORMAT)
            desc.colorTextureFormat = desc.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
            sc = [desc newSpatialScalerWithDevice:dev];
        }
        if (!sc) { fprintf(stderr, "doomvk: metalfx off: no scaler for %ux%u -> %ux%u\n", in_w, in_h, out_w, out_h); return NULL; }
        Mfx *m = (Mfx *)calloc(1, sizeof *m);
        m->queue = [dev newCommandQueue];
        m->scaler = sc;
        m->dst = d.pixelFormat == sc.outputTextureFormat ? d : [d newTextureViewWithPixelFormat:sc.outputTextureFormat];
        if ((m->dst.usage & sc.outputTextureUsage) != sc.outputTextureUsage)
            fprintf(stderr, "doomvk: metalfx: output usage 0x%lx lacks 0x%lx\n", (unsigned long)m->dst.usage, (unsigned long)sc.outputTextureUsage);
        for (uint32_t i = 0; i < n; i++) {
            id<MTLTexture> t = (__bridge id<MTLTexture>)src[i];
            m->src[i] = t.pixelFormat == sc.colorTextureFormat ? t : [t newTextureViewWithPixelFormat:sc.colorTextureFormat];
        }
        m->n = n;
        return m;
    }
}

// GPU-side: wait for `event` >= wait (the game's frame is done), upscale slot -> dst, set event = signal.
int mfx_encode(void *ctx, uint32_t slot, void *event, uint64_t wait, uint64_t signal) {
    Mfx *m = (Mfx *)ctx;
    if (!m || slot >= m->n) return 0;
    @autoreleasepool {
        id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)event;
        id<MTLCommandBuffer> cb = [m->queue commandBuffer];
        [cb encodeWaitForEvent:ev value:wait];
        m->scaler.colorTexture = m->src[slot];
        m->scaler.outputTexture = m->dst;
        m->scaler.inputContentWidth = m->scaler.inputWidth;
        m->scaler.inputContentHeight = m->scaler.inputHeight;
        [m->scaler encodeToCommandBuffer:cb];
        [cb encodeSignalEvent:ev value:signal];
        [cb commit];
    }
    return 1;
}

void mfx_destroy(void *ctx) {
    Mfx *m = (Mfx *)ctx;
    if (!m) return;
    m->queue = nil, m->scaler = nil, m->dst = nil;
    for (uint32_t i = 0; i < 8; i++) m->src[i] = nil;
    free(m);
}

// Physical pixels per point on the game's screen: drawing more than this is wasted (CrossOver's High Resolution Mode
// already renders at it).
double mfx_screen_scale(void *layer_or_view) {
    id obj = (__bridge id)layer_or_view;
    NSScreen *s = [obj isKindOfClass:[NSView class]] ? ((NSView *)obj).window.screen : nil;
    return (s ?: NSScreen.mainScreen).backingScaleFactor;
}

// Sets the CAMetalLayer's contentsScale (the surface is a layer or a view holding one); returns the old one, 0 if none.
double mfx_layer_scale(void *layer_or_view, double scale) {
    id obj = (__bridge id)layer_or_view;
    CAMetalLayer *l = nil;
    if ([obj isKindOfClass:[CAMetalLayer class]]) l = obj;
    else if ([obj isKindOfClass:[NSView class]] && [((NSView *)obj).layer isKindOfClass:[CAMetalLayer class]]) l = (CAMetalLayer *)((NSView *)obj).layer;
    if (!l) return 0;
    double old = l.contentsScale;
    if (scale > 0 && scale != old) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        l.contentsScale = scale;
        [CATransaction commit];
    }
    return old;
}

// FPS counter (DOOMVK_HUD=1): a small click-through label in the screen's top-right corner. It's an NSPanel in the
// game's own process, shown only while the game is the active app. Built on the main thread, where
// Wine runs Cocoa.
static NSPanel *hud_panel;
static NSTextField *hud_label;
void hud_show_fps(double fps) {
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!hud_panel) {
      NSRect sf = NSScreen.mainScreen.visibleFrame;
      hud_panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(NSMaxX(sf) - 104, NSMaxY(sf) - 32, 96, 24)
                                             styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
      hud_panel.level = NSStatusWindowLevel;
      hud_panel.ignoresMouseEvents = YES;
      hud_panel.opaque = NO;
      hud_panel.backgroundColor = [NSColor colorWithWhite:0 alpha:0.55];
      hud_panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
      hud_label = [NSTextField labelWithString:@""];
      hud_label.frame = NSMakeRect(0, 2, 96, 20);
      hud_label.alignment = NSTextAlignmentCenter;
      hud_label.textColor = NSColor.greenColor;
      hud_label.font = [NSFont monospacedDigitSystemFontOfSize:15 weight:NSFontWeightSemibold];
      [hud_panel.contentView addSubview:hud_label];
    }
    // Shown only while the game is the active app (hidesOnDeactivate alone misses a game that never came to front).
    if (NSApp.isActive) [hud_panel orderFrontRegardless];
    else [hud_panel orderOut:nil];
    hud_label.stringValue = [NSString stringWithFormat:@"%.0f FPS", fps];
  });
}
