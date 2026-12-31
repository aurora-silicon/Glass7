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
        static id<MTLComputePipelineState> pack;
        static id<MTLBuffer> coverage;
        static uint32_t seq;
        if (!t || t->cmd.magic != G7_TRI_ID || !t->cmd.count || t->cmd.count > G7_TRI_BATCH ||
            t->cmd.sequence != seq + 1 || t->cmd.sequence > G7_TRI_MAX_FENCES ||
            t->cmd.color >> 24 != 255) return -1;
        for (unsigned i = 0; i < 3u * t->cmd.count; ++i)
            if (!G7_TRI_XY_OK(t->cmd.xy[i])) return -1;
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
            d.storageMode = MTLStorageModePrivate;
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            target = [gpu newTextureWithDescriptor:d];
            pack = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"g7_coverage"] error:&error];
            coverage = [gpu newBufferWithLength:sizeof(t->mask) * 2 options:MTLResourceStorageModeShared];
            require_ok(raster && target && pack && coverage);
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
        [enc setVertexBytes:t->cmd.xy length:3u * t->cmd.count * sizeof(uint32_t) atIndex:0];
        [enc setFragmentBytes:&t->cmd.color length:sizeof(t->cmd.color) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3u * t->cmd.count];
        [enc endEncoding];
        // Keep the render target private. Pack and validate it on the same
        // queue before the CPU sees the coverage words.
        id<MTLComputeCommandEncoder> comp = [cmd computeCommandEncoder];
        require_ok(comp != nil);
        [comp setComputePipelineState:pack];
        [comp setTexture:target atIndex:0];
        [comp setBuffer:coverage offset:0 atIndex:0];
        [comp setBytes:&t->cmd.color length:4 atIndex:1];
        [comp dispatchThreadgroups:MTLSizeMake(G7_TRI_WORDS / 32u, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [comp endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require_ok(cmd.status == MTLCommandBufferStatusCompleted);
        const uint32_t *words = coverage.contents;
        unsigned n = 0, hash = 2166136261u;
        for (unsigned i = 0; i < G7_TRI_WORDS; ++i) {
            require_ok(!words[G7_TRI_WORDS + i]);
            t->mask[i] = words[i];
            n += __builtin_popcount(words[i]);
            hash = (hash ^ words[i]) * 16777619u;
        }
        fprintf(stderr, "[G7METAL] seq=%u color=%08x pixels=%u mask=%08x\n", ++seq, t->cmd.color, n, hash);
        return 0;
    }
}
