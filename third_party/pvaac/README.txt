PacketVideo's MPEG-4 AAC decoder (Copyright (C) 1998-2009 PacketVideo; Apache License 2.0: LICENSE) for
the video player's sound (src/media/av.c: an .mp4's AAC track -- YouTube's MP4s).

From AOSP, platform/frameworks/base at tag android-4.0.4_r2.1, media/libstagefright/codecs/aacdec (the last
Android release that carried it; later ones use Fraunhofer's), fetched as gitiles' archive of that folder:
https://android.googlesource.com/platform/frameworks/base/+archive/refs/tags/android-4.0.4_r2.1/media/libstagefright/codecs/aacdec.tar.gz
(SHA-256 7a2e4e2f23aa65bc3530a4df66187908b72a97b761afcf9aa256cd9985245fbf).

Taken: the 141 sources of its Android.mk's library (libstagefright_aacdec) and its headers, not
SoftAAC.cpp / SoftAAC.h (Android's OMX wrapper).  Changed by AliApp: the sources are named .c instead of .cpp
(they are C, and are compiled as C), and src/get_audio_specific_config.c has one cast made C (marked there).
shim/string.h is ours: the string.h functions the decoder calls.

build.py compiles src/*.c into a library (warnings off: it is not our code) without AAC_PLUS -- plain AAC-LC
(what YouTube's 360p MP4s carry, mp4a.40.2), no SBR / PS -- and links the demo against it.  All of the
decoder's state is in one block its caller gives it (PVMP4AudioDecoderGetMemRequirements()); its tables are
constant.
