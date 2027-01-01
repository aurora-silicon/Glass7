// SPDX-License-Identifier: MIT
// Host transport test only. Use the same guest, MMIO and BSP mailbox as
// firmware, but an independent Metal render pipeline instead of RTKit.
//
// Failure modes:
// - Unsupported program ID, nonzero upper byte in SM2 diffuse/add, or nonzero
//   diffuse/add on program==0 must fail closed (-1) before GPU work or seq++.
// - Missing SM2 Metal entry points or pipeline compilation errors must abort
//   during initialization rather than falling back to the legacy pipeline.
// - Passing t->cmd.color into the SM2 render pass would mask shader bugs; only
//   diffuse (VS) and add (FS) feed SM2, and g7_coverage validates t->cmd.color.
// - Emitting [G7SM2] on program==0, on failed validation/coverage, or with the
//   pre-increment seq would forge or misalign SM2 receipts.
#include "triangle.h"
_Static_assert(G7_TRI_SM2 == 1u, "pinned SM2 program id mismatch");
int g7_agx_triangle(G7_TRIANGLE *t)
{
    @autoreleasepool {
        static id<MTLRenderPipelineState> raster;
        static id<MTLRenderPipelineState> raster_sm2;
        static id<MTLTexture> target;
        static id<MTLComputePipelineState> pack;
        static id<MTLBuffer> coverage;
        static uint32_t seq;
        if (!t || t->cmd.magic != G7_TRI_ID || !t->cmd.count || t->cmd.count > G7_TRI_BATCH ||
            t->cmd.sequence != seq + 1 || t->cmd.sequence > G7_TRI_MAX_FENCES ||
            t->cmd.color >> 24 != 255 ||
            !G7_TRI_PROGRAM_OK(&t->cmd)) return -1;
        for (unsigned i = 0; i < 3u * t->cmd.count; ++i)
            if (!G7_TRI_XY_OK(t->cmd.xy[i])) return -1;
        if (!gpu) prepare();
        if (!raster) {
            NSError *error = nil;
            NSString *shader = [NSString stringWithContentsOfFile:@"triangle.metal"
                                          encoding:NSUTF8StringEncoding error:&error];
            require_ok(shader != nil);
            id<MTLLibrary> lib = [gpu newLibraryWithSource:shader options:nil error:&error];
            if (!lib && error)
                fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
            require_ok(lib != nil);
            id<MTLFunction> vs = [lib newFunctionWithName:@"g7_vertex"];
            id<MTLFunction> fs = [lib newFunctionWithName:@"g7_color"];
            id<MTLFunction> sm2_vs = [lib newFunctionWithName:@"g7_sm2_vertex"];
            id<MTLFunction> sm2_fs = [lib newFunctionWithName:@"g7_sm2_color"];
            id<MTLFunction> cov = [lib newFunctionWithName:@"g7_coverage"];
            require_ok(vs && fs && sm2_vs && sm2_fs && cov);
            MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = vs;
            p.fragmentFunction = fs;
            p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            raster = [gpu newRenderPipelineStateWithDescriptor:p error:&error];
            MTLRenderPipelineDescriptor *p_sm2 = [MTLRenderPipelineDescriptor new];
            p_sm2.vertexFunction = sm2_vs;
            p_sm2.fragmentFunction = sm2_fs;
            p_sm2.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            raster_sm2 = [gpu newRenderPipelineStateWithDescriptor:p_sm2 error:&error];
            MTLTextureDescriptor *d = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:G7_TRI_EDGE height:G7_TRI_EDGE mipmapped:NO];
            d.storageMode = MTLStorageModePrivate;
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            target = [gpu newTextureWithDescriptor:d];
            pack = [gpu newComputePipelineStateWithFunction:cov error:&error];
            coverage = [gpu newBufferWithLength:sizeof(t->mask) * 2 options:MTLResourceStorageModeShared];
            require_ok(raster && raster_sm2 && target && pack && coverage);
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        require_ok(enc != nil);
        if (t->cmd.program) {
            [enc setRenderPipelineState:raster_sm2];
            uint32_t scale[2] = {G7_TRI_SCALE_X(t->cmd.program), G7_TRI_SCALE_Y(t->cmd.program)};
            [enc setVertexBytes:scale length:sizeof(scale) atIndex:2];
            [enc setVertexBytes:t->cmd.xy length:3u * t->cmd.count * sizeof(uint32_t) atIndex:0];
            [enc setVertexBytes:&t->cmd.diffuse length:sizeof(t->cmd.diffuse) atIndex:1];
            [enc setFragmentBytes:&t->cmd.add length:sizeof(t->cmd.add) atIndex:0];
        } else {
            require_ok(t->cmd.program == 0u);
            [enc setRenderPipelineState:raster];
            [enc setVertexBytes:t->cmd.xy length:3u * t->cmd.count * sizeof(uint32_t) atIndex:0];
            [enc setFragmentBytes:&t->cmd.color length:sizeof(t->cmd.color) atIndex:0];
        }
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
        if (t->cmd.program) {
            fprintf(stderr, "[G7SM2] fence=%u diffuse=%08x add=%08x\n",
                    seq, t->cmd.diffuse, t->cmd.add);
            if (t->cmd.program != G7_TRI_SM2)
                fprintf(stderr, "[G7SCALE] fence=%u x=%u y=%u\n", seq,
                        G7_TRI_SCALE_X(t->cmd.program), G7_TRI_SCALE_Y(t->cmd.program));
            fprintf(stderr, "[G7INPUT] fence=%u vertices=%u xy=%08x\n",
                    seq, 3u * t->cmd.count, g7_tri_input_hash(&t->cmd));
        }
        return 0;
    }
}
