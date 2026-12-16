// gw2-test: metal
// gw2-build: clang++ -std=c++20 -DGW2_TEST_REAL_ENV -fobjc-arc -Wall -Wextra -mmacosx-version-min=26.0 -Itests/gw2/shim -Isrc/dxmt tests/gw2/elide_ds_metal_test.mm src/dxmt/dxmt_gw2_switches.cpp -framework Metal -framework Foundation -o $OUT
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=0 MTL_DEBUG_LAYER=1 "$OUT"
// gw2-run: DXMT_ELIDE_UNUSED_DS=1 DXMT_ELIDE_UNUSED_STENCIL=1 MTL_DEBUG_LAYER=1 "$OUT"

#import <Metal/Metal.h>
#include "dxmt_gw2_ds.hpp"
#include <cassert>
#include <cstring>

using namespace dxmt::gw2;

int main() {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (![device supportsFamily:MTLGPUFamilyMetal4])
      return 77;
    bool depth = elideUnusedStencil();
    auto policy = DsPolicy::make(false, elideUnusedDS(), true, true, depth);
    auto plan = planDS(policy.elide, 3, depth ? kDepthPlane : 0, 0, 0, true, true, policy.stencil);
    assert(plan.omit == (depth ? kStencilPlane : 3));
    constexpr unsigned width = 64, stride = 256;
    auto texture = [&](MTLPixelFormat format) {
      auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:1 mipmapped:NO];
      desc.storageMode = MTLStorageModePrivate;
      desc.usage = MTLTextureUsageRenderTarget;
      return [device newTextureWithDescriptor:desc];
    };
    auto ds = texture(MTLPixelFormatDepth32Float_Stencil8);
    auto color = texture(MTLPixelFormatRGBA8Unorm);
    auto seed = [device newBufferWithLength:2 * stride options:MTLResourceStorageModeShared];
    auto out = [device newBufferWithLength:3 * stride options:MTLResourceStorageModeShared];
    auto bytes = static_cast<uint8_t *>(seed.contents);
    for (unsigned i = 0; i < width; ++i) {
      static_cast<float *>(seed.contents)[i] = (i + 1) / 128.f;
      bytes[stride + i] = uint8_t(197 * i + 13);
    }
    auto queue = [device newCommandQueue];
    auto size = MTLSizeMake(width, 1, 1);
    auto origin = MTLOriginMake(0, 0, 0);
    auto upload = [queue commandBuffer];
    auto blit = [upload blitCommandEncoder];
    for (unsigned i = 0; i < 2; ++i)
      [blit copyFromBuffer:seed sourceOffset:i * stride sourceBytesPerRow:stride sourceBytesPerImage:stride
                sourceSize:size toTexture:ds destinationSlice:0 destinationLevel:0 destinationOrigin:origin
                   options:i ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil];
    [blit endEncoding];
    [upload commit];
    [upload waitUntilCompleted];
    assert(upload.status == MTLCommandBufferStatusCompleted);

    NSError *error = nil;
    auto lib = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 vs(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.75, 1); }"
        "fragment float4 ps() { return float4(1,0,1,1); }" options:nil error:&error];
    assert(lib && !error);
    struct Key { MTLPixelFormat DepthStencilFormat; };
    Key key{ds.pixelFormat};
    if (plan.omit & kDepthPlane)
      key = withoutDS(key, MTLPixelFormatInvalid);
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"vs"];
    desc.fragmentFunction = [lib newFunctionWithName:@"ps"];
    desc.colorAttachments[0].pixelFormat = color.pixelFormat;
    desc.depthAttachmentPixelFormat = key.DepthStencilFormat;
    desc.stencilAttachmentPixelFormat = MTLPixelFormatInvalid;
    auto pso = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    assert(pso && !error);
    auto q = [device newMTL4CommandQueue];
    auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
    assert(set && !error);
    [set addAllocation:color];
    if (depth) [set addAllocation:ds];
    [set addAllocation:(id<MTLAllocation>)pso];
    [set commit];
    [q addResidencySet:set];
    __attribute__((objc_precise_lifetime)) id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    __attribute__((objc_precise_lifetime)) id<MTL4CommandBuffer> cmd = [device newCommandBuffer];
    [cmd beginCommandBufferWithAllocator:allocator];
    auto pass = [MTL4RenderPassDescriptor new];
    pass.renderTargetWidth = width;
    pass.renderTargetHeight = 1;
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (depth) {
      pass.depthAttachment.texture = ds;
      pass.depthAttachment.loadAction = MTLLoadActionLoad;
      pass.depthAttachment.storeAction = MTLStoreActionStore;
    }
    assert(!pass.stencilAttachment.texture);
    auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    auto state = [MTLDepthStencilDescriptor new];
    state.depthWriteEnabled = depth;
    state.depthCompareFunction = depth ? MTLCompareFunctionGreater : MTLCompareFunctionAlways;
    state.frontFaceStencil = state.backFaceStencil = nil;
    __attribute__((objc_precise_lifetime)) id<MTLDepthStencilState> depthState = [device newDepthStencilStateWithDescriptor:state];
    assert(depthState);
    [enc setDepthStencilState:depthState];
    [enc setStencilReferenceValue:37];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    [enc endEncoding];
    [cmd endCommandBuffer];
    auto done = dispatch_semaphore_create(0);
    auto options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
      assert(!feedback.error);
      dispatch_semaphore_signal(done);
    }];
    [q commit:&cmd count:1 options:options];
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)));

    auto download = [queue commandBuffer];
    blit = [download blitCommandEncoder];
    for (unsigned i = 0; i < 3; ++i)
      [blit copyFromTexture:i == 2 ? color : ds sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                   toBuffer:out destinationOffset:i * stride destinationBytesPerRow:stride destinationBytesPerImage:stride
                    options:i == 2 ? MTLBlitOptionNone : i ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil];
    [blit endEncoding];
    [download commit];
    [download waitUntilCompleted];
    assert(download.status == MTLCommandBufferStatusCompleted);
    if (depth)
      for (unsigned i = 0; i < width; ++i)
        static_cast<float *>(seed.contents)[i] = 0.75f;
    assert(!memcmp(bytes, out.contents, stride + width));
    for (unsigned i = 0; i < width; ++i)
      assert(static_cast<uint32_t *>(out.contents)[2 * width + i] == 0xffff00ff);

    // gw2 (#418): MSAA (4x) + color resolve with stencil omitted (or full DS omitted).
    if ([device supportsTextureSampleCount:4]) {
      auto msaa_desc = [&](MTLPixelFormat fmt) {
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:width height:1 mipmapped:NO];
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = 4;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageRenderTarget;
        return [device newTextureWithDescriptor:d];
      };
      auto msaa_color = msaa_desc(MTLPixelFormatRGBA8Unorm);
      auto msaa_ds = msaa_desc(MTLPixelFormatDepth32Float_Stencil8);
      auto resolved = texture(MTLPixelFormatRGBA8Unorm);
      auto mdesc = [MTLRenderPipelineDescriptor new];
      mdesc.vertexFunction = [lib newFunctionWithName:@"vs"];
      mdesc.fragmentFunction = [lib newFunctionWithName:@"ps"];
      mdesc.rasterSampleCount = 4;
      mdesc.colorAttachments[0].pixelFormat = msaa_color.pixelFormat;
      mdesc.depthAttachmentPixelFormat = depth ? msaa_ds.pixelFormat : MTLPixelFormatInvalid;
      mdesc.stencilAttachmentPixelFormat = MTLPixelFormatInvalid;
      auto mpso = [device newRenderPipelineStateWithDescriptor:mdesc error:&error];
      assert(mpso && !error);
      [set addAllocation:msaa_color];
      [set addAllocation:resolved];
      if (depth) [set addAllocation:msaa_ds];
      [set addAllocation:(id<MTLAllocation>)mpso];
      [set commit];
      [allocator reset];
      [cmd beginCommandBufferWithAllocator:allocator];
      auto mpass = [MTL4RenderPassDescriptor new];
      mpass.renderTargetWidth = width;
      mpass.renderTargetHeight = 1;
      mpass.colorAttachments[0].texture = msaa_color;
      mpass.colorAttachments[0].resolveTexture = resolved;
      mpass.colorAttachments[0].loadAction = MTLLoadActionClear;
      mpass.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
      if (depth) {
        mpass.depthAttachment.texture = msaa_ds;
        mpass.depthAttachment.loadAction = MTLLoadActionClear;
        mpass.depthAttachment.clearDepth = 0.25;
        mpass.depthAttachment.storeAction = MTLStoreActionStore;
      }
      auto menc = [cmd renderCommandEncoderWithDescriptor:mpass];
      [menc setRenderPipelineState:mpso];
      [menc setDepthStencilState:depthState];
      [menc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
      [menc endEncoding];
      [cmd endCommandBuffer];
      auto mdone = dispatch_semaphore_create(0);
      auto mopt = [MTL4CommitOptions new];
      [mopt addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        assert(!feedback.error);
        dispatch_semaphore_signal(mdone);
      }];
      [q commit:&cmd count:1 options:mopt];
      assert(!dispatch_semaphore_wait(mdone, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)));
      auto mdown = [queue commandBuffer];
      auto mblit = [mdown blitCommandEncoder];
      [mblit copyFromTexture:resolved sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                    toBuffer:out destinationOffset:2 * stride destinationBytesPerRow:stride destinationBytesPerImage:stride];
      [mblit endEncoding];
      [mdown commit];
      [mdown waitUntilCompleted];
      assert(mdown.status == MTLCommandBufferStatusCompleted);
      for (unsigned i = 0; i < width; ++i)
        assert(static_cast<uint32_t *>(out.contents)[2 * width + i] == 0xffff00ff);
    }
  }
}
