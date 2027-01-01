// SPDX-License-Identifier: MIT
// Offscreen Metal adapter for the Glass7 CSM host lab. No pixels leave memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "g7_present.h"

enum { WIDTH = 3456, HEIGHT = 2234, STRIDE = 3472, CANARY = 0x631515C };
static id<MTLDevice> gpu;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> pipeline;
static id<MTLBuffer> source, panel;
static uint32_t old_w, old_h, frames, partial, skipped, verified;
static uint64_t pixels, gpu_ns;

static void require_ok(BOOL result)
{
    if (!result) {
        fprintf(stderr, "[G7GPU] failed frame=%u\n", frames);
        exit(70);
    }
}

static void prepare(void)
{
    NSError *error = nil;
    gpu = MTLCreateSystemDefaultDevice();
    queue = [gpu newCommandQueue];
    NSString *shader = [NSString stringWithContentsOfFile:@"g7_present.metal"
                             encoding:NSUTF8StringEncoding error:&error];
    require_ok(queue && shader);
    id<MTLLibrary> lib = [gpu newLibraryWithSource:shader options:nil error:&error];
    if (!lib)
        fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    require_ok(lib != nil);
    pipeline = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"g7_present"]
                                                   error:&error];
    panel = [gpu newBufferWithLength:STRIDE * HEIGHT * 4 options:MTLResourceStorageModeShared];
    require_ok(panel && pipeline && pipeline.maxTotalThreadsPerThreadgroup >= 64);
}

// Check the complete output, including old pixels retained across partial draws,
// letterbox, padded stride, and guard pixels beyond the last workgroup.
static void verify(struct g7_present p)
{
    const uint32_t *in = source.contents, *out = panel.contents;
    for (uint32_t y = 0; y < HEIGHT; y++) {
        for (uint32_t x = 0; x < STRIDE; x++) {
            uint32_t want = CANARY;
            if (y - p.dst_y < p.dst_height && x - p.dst_x < p.dst_width) {
                uint32_t sx = (uint64_t)(x - p.dst_x) * p.src_width / p.dst_width;
                uint32_t sy = (uint64_t)(y - p.dst_y) * p.src_height / p.dst_height;
                uint32_t rgb = in[sy * p.src_pitch + sx];
                want = 3u << 30;
                for (unsigned k = 0; k < 3; k++)
                    want |= ((rgb >> (8 * k)) & 255u) << (2 + 10 * k);
            }
            require_ok(out[y * STRIDE + x] == want);
        }
    }
    verified++;
}

void g7_metal_frame(const uint32_t *src, uint32_t w, uint32_t h, uint32_t pitch)
{
    @autoreleasepool {
        if (!gpu)
            prepare();
        require_ok(src && w && h && pitch >= w && pitch <= 16384 && w <= WIDTH && h <= HEIGHT);
        BOOL reset = w != old_w || h != old_h;
        if (reset) {
            source = [gpu newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
            require_ok(source != nil);
            uint32_t *dst = panel.contents;
            for (unsigned i = 0; i < STRIDE * HEIGHT; ++i)
                dst[i] = CANARY;
            old_w = w;
            old_h = h;
        }
        uint32_t first = h, end = 0;
        uint32_t *snapshot = source.contents;
        for (unsigned row = 0; row < h; row++) {
            if (!reset && !memcmp(src + row * pitch, snapshot + row * w, w * 4))
                continue;
            if (row < first)
                first = row;
            end = row + 1;
            memcpy(snapshot + row * w, src + row * pitch, w * 4);
        }
        if (!end) {
            skipped++;
            return;
        }
        struct g7_present p;
        require_ok(g7_present_region(&p, w, h, w, source.length, WIDTH, HEIGHT, STRIDE,
                                     panel.length, first, end));
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        require_ok(enc != nil);
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:source offset:0 atIndex:0];
        [enc setBuffer:panel offset:0 atIndex:1];
        [enc setBytes:&p length:sizeof(p) atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake((p.dst_width + 7) / 8, (p.row_count + 7) / 8, 1)
             threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require_ok(cmd.status == MTLCommandBufferStatusCompleted);
        gpu_ns += (uint64_t)((cmd.GPUEndTime - cmd.GPUStartTime) * 1e9);
        pixels += (uint64_t)p.dst_width * p.row_count;
        frames++;
        if (p.row_count < p.dst_height)
            partial++;
        // Match the four corner markers and background from G7GFX's full
        // screen GDI probe. The software cursor can obscure the center.
        BOOL markers = w >= 64 && h >= 64 &&
            (snapshot[w + 1] & 0xffffff) == 0xff0000 &&
            (snapshot[2 * w - 2] & 0xffffff) == 0x00ff00 &&
            (snapshot[(h - 2) * w + 1] & 0xffffff) == 0x0000ff &&
            (snapshot[(h - 1) * w - 2] & 0xffffff) == 0xffff00 &&
            (snapshot[8 * w + 8] & 0xffffff) == 0x101820;
        if (markers || reset || partial == 1 || frames % 120 == 0)
            verify(p);
        if (markers)
            fprintf(stderr, "[G7GPU] verified GDI pattern %ux%u\n", w, h);
    }
}

#ifdef G7_HOST_ACCEL2D
void g7_metal_2d_report(void);
#endif

void g7_metal_report(void)
{
    if (source) {
        struct g7_present p;
        require_ok(g7_present_region(&p, old_w, old_h, old_w, source.length,
                                     WIDTH, HEIGHT, STRIDE, panel.length, 0, old_h));
        verify(p);
        fprintf(stderr, "[G7GPU] frames=%u partial=%u skipped=%u verified=%u pixels=%llu gpu_ns=%llu\n",
                frames, partial, skipped, verified, pixels, gpu_ns);
    }
#ifdef G7_HOST_ACCEL2D
    g7_metal_2d_report();
#endif
}

#ifdef G7_HOST_TRIANGLES
#include "triangle.inc"
#endif

#ifdef G7_HOST_ACCEL2D
#include "accel2d.inc"
#endif

#ifdef G7_HOST_RENDER3D
#include "render3d_metal.h"

void *g7_metal_get_device(void)
{
    if (!gpu)
        prepare();
    return (__bridge void *)gpu;
}

void *g7_metal_get_queue(void)
{
    if (!gpu)
        prepare();
    return (__bridge void *)queue;
}

#ifdef G7_HOST_ACCEL2D
int g7_metal_render3d_sync_2d(uint32_t surf_id, uint32_t dir)
{
    if (dir == G7_3D_SYNC2D_TO_CPU)
        return g7_metal_2d_sync_shared_surface(surf_id, 1u);
    if (dir == G7_3D_SYNC2D_FROM_CPU)
        return g7_metal_2d_sync_shared_surface(surf_id, 0u);
    return -1;
}
#endif
#endif
