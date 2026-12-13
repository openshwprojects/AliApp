/* aac.c: AAC (LC) sound for the video player (av.c: an .mp4's AAC track -- YouTube's MP4s), on PacketVideo's
   decoder (third_party/pvaac, Apache 2.0).  Its state lives in the caller's memory; its output is mono (a
   stereo stream's channels mixed) at the stream's own rate. */
#ifndef DEMO_AAC_H
#define DEMO_AAC_H

#define AAC_FRAME 1024u                 /* samples a frame gives (plain AAC: 1024 at the stream's rate) */

/* the decoder's state's size: what aac_open's `mem` must hold */
unsigned aac_mem_size(void);
/* the decoder set up for the stream an AudioSpecificConfig (an .mp4's esds) describes, its state in `mem`
   (aac_mem_size() bytes, 8-byte aligned; `out` 4096 samples of work memory): 0 (*rate, *channels), -1 */
int aac_open(const unsigned char *asc, unsigned n, void *mem, short *out, unsigned *rate, unsigned *channels);
/* one frame (an .mp4 sample) decoded into `mono` (AAC_FRAME samples): how many, -1 a damaged frame */
int aac_decode(const unsigned char *frame, unsigned n, short *mono);

#endif
