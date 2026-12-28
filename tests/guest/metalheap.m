// SPDX-License-Identifier: GPL-3.0-or-later

// scripts/test-gpu.sh /usr/local/bin/metalheap
// #4369: the Shared buffer memory type on Adreno 830 may exclude this render
// target. Exercise placement and use, since a failed host placement can leave
// the guest with a texture whose first command buffer fails.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return 1;
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:1624 height:750 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    MTLSizeAndAlign fit = [device heapTextureSizeAndAlignWithDescriptor:d];
    if (!fit.size || !fit.align) return 1;
    MTLHeapDescriptor* h = [MTLHeapDescriptor new];
    h.type = MTLHeapTypePlacement;
    h.storageMode = d.storageMode;
    h.size = fit.size;
    id<MTLHeap> heap = [device newHeapWithDescriptor:h];
    id<MTLTexture> texture = [heap newTextureWithDescriptor:d offset:0];
    if (!texture) {
      puts("metalheap: shared placement failed");
      return 1;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      NSLog(@"metalheap: clear failed: %@", cb.error);
      return 1;
    }
    uint32_t pixel = 0;
    [texture getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(d.width - 1, d.height - 1, 1, 1) mipmapLevel:0];
    if (pixel != 0xffff0000) {
      printf("metalheap: last BGRA pixel %#x, expected red\n", pixel);
      return 1;
    }
    puts("metalheap: done");
    return 0;
  }
}
