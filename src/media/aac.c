/* aac.c: AAC (LC) sound for the video player, on PacketVideo's MPEG-4 AAC decoder (third_party/pvaac/README.txt:
   from Android 4.0, Apache 2.0) -- what av.c needs of it: set up from an .mp4's AudioSpecificConfig, one frame
   at a time to mono 16-bit samples.  The decoder's headers stay here (build.py gives this file their folder as
   a system include path: their own type names and macros, none of the demo's).

   Decoding in place: each frame's 2048 interleaved samples (desiredChannels 2: a mono stream comes out on
   both) into `out`, then the two channels' mean into the caller's buffer.  Plain AAC only (the library is
   built without AAC_PLUS): an HE-AAC stream's core plays at half its rate, without the SBR's upper band. */
#include <stdbool.h>
#include "pvmp4audiodecoder_api.h"
#include "aac.h"

static tPVMP4AudioDecoderExternal cfg;  /* (the decoder's description of the stream and of each call) */
static void *state;
static short *work;                     /* 4096 samples: the decoder's interleaved output (+ AAC+'s half) */

unsigned aac_mem_size(void)
{
    return (unsigned)PVMP4AudioDecoderGetMemRequirements();
}

int aac_open(const unsigned char *asc, unsigned n, void *mem, short *out, unsigned *rate, unsigned *channels)
{
    unsigned char *z = (unsigned char *)&cfg;
    for (unsigned i = 0; i < sizeof(cfg); i++)
        z[i] = 0;
    cfg.outputFormat = OUTPUTFORMAT_16PCM_INTERLEAVED;
    cfg.aacPlusEnabled = false;
    cfg.desiredChannels = 2;
    state = mem;
    work = out;
    if (PVMP4AudioDecoderInitLibrary(&cfg, state) != 0)
        return -1;
    cfg.pInputBuffer = (UChar *)asc;
    cfg.inputBufferCurrentLength = (Int)n;
    cfg.inputBufferMaxLength = 0;
    if (PVMP4AudioDecoderConfig(&cfg, state) != 0 || cfg.samplingRate <= 0)
        return -1;
    *rate = (unsigned)cfg.samplingRate;
    *channels = (unsigned)cfg.encodedChannels;
    return 0;
}

int aac_decode(const unsigned char *frame, unsigned n, short *mono)
{
    cfg.pInputBuffer = (UChar *)frame;
    cfg.inputBufferCurrentLength = (Int)n;
    cfg.inputBufferMaxLength = 0;
    cfg.inputBufferUsedLength = 0;
    cfg.remainderBits = 0;
    cfg.pOutputBuffer = work;
    cfg.pOutputBuffer_plus = work + 2048;
    cfg.repositionFlag = false;
    if (PVMP4AudioDecodeFrame(&cfg, state) != 0)
        return -1;
    int k = cfg.frameLength > 0 && cfg.frameLength <= (Int)AAC_FRAME ? cfg.frameLength : (Int)AAC_FRAME;
    for (int i = 0; i < k; i++)
        mono[i] = (short)(((int)work[2 * i] + (int)work[2 * i + 1]) >> 1);
    return k;
}
