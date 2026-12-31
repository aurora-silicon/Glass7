// SPDX-License-Identifier: MIT
// Host transport test only. Use the same guest, MMIO and BSP mailbox as
// firmware, but an independent Metal render pipeline instead of RTKit.
#include "triangle.h"
int g7_agx_triangle(G7_TRIANGLE *t)
{
    @autoreleasepool {
        if (!gpu) prepare();
        static id<MTLRenderPipelineState> raster;
        static id<MTLTexture> target;
        static uint32_t seq;
        if (!t || t->sequence != seq + 1 || t->sequence > G7_TRI_MAX_DRAWS ||
            t->color >> 24 != 255) return -1;
        for (unsigned i = 0; i < 3; ++i)
            if (!G7_TRI_XY_OK(t->xy[i])) return -1;
        if (!raster) {
            NSError *error = nil;
            NSString *shader = [NSString stringWithContentsOfFile:@"triangle.metal"
                                          encoding:NSUTF8StringEncoding error:&error];
            require_ok(shader != nil);
            id<MTLLibrary> lib = [gpu newLibraryWithSource:shader options:nil error:&error];
            require_ok(lib != nil);
            MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = [lib newFunctionWithName:@"g7_vertex"];
            p.fragmentFunction = [lib newFunctionWithName:@"g7_color"];
            p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            raster = [gpu newRenderPipelineStateWithDescriptor:p error:&error];
            MTLTextureDescriptor *d = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:G7_TRI_EDGE height:G7_TRI_EDGE mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = MTLTextureUsageRenderTarget;
            target = [gpu newTextureWithDescriptor:d];
            require_ok(raster && target);
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        require_ok(enc != nil);
        [enc setRenderPipelineState:raster];
        [enc setVertexBytes:t->xy length:sizeof(t->xy) atIndex:0];
        [enc setFragmentBytes:&t->color length:sizeof(t->color) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require_ok(cmd.status == MTLCommandBufferStatusCompleted);
        static uint32_t pix[G7_TRI_EDGE * G7_TRI_EDGE];
        [target getBytes:pix bytesPerRow:G7_TRI_EDGE * 4
                fromRegion:MTLRegionMake2D(0,0,G7_TRI_EDGE,G7_TRI_EDGE) mipmapLevel:0];
        unsigned n = 0, hash = 2166136261u;
        memset(t->mask, 0, sizeof(t->mask));
        for (unsigned i = 0; i < G7_TRI_EDGE * G7_TRI_EDGE; ++i) {
            if (!pix[i]) continue;
            require_ok(pix[i] == t->color);
            t->mask[i / 32] |= 1u << (i % 32);
            n++;
        }
        for (unsigned i = 0; i < G7_TRI_WORDS; ++i)
            hash = (hash ^ t->mask[i]) * 16777619u;
        fprintf(stderr, "[G7METAL] seq=%u color=%08x pixels=%u mask=%08x\n", ++seq, t->color, n, hash);
        return 0;
    }
}
