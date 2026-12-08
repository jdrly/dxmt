/* gw2 (sl-on-mac): DXMT_PASS_TIMING Metal 3 per-encoder timestamp sample buffer bridge calls. */
#ifndef __WINEMETAL_UNIX_PASS_TIMING_H
#define __WINEMETAL_UNIX_PASS_TIMING_H

typedef int NTSTATUS;

NTSTATUS _MTLCommandBuffer_renderCommandEncoderWithSampleBuffers(void *obj);
NTSTATUS _MTLCommandBuffer_computeCommandEncoderWithSampleBuffers(void *obj);
NTSTATUS _MTLDevice_sampleTimestamps(void *obj);

#endif
