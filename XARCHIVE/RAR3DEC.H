/*===========================================================================
 * RAR3DEC.H  -  RAR 3.x (unpack version 3) LZ+Huffman decoder
 * Target: MSVC 2.2  Win32s
 *
 * Decodes the RAR2 (unpack v20) and RAR3 (unpack v29/36) LZ compression paths.
 * It does NOT implement PPMd (model H) blocks, the RAR3 filter virtual machine
 * (symbol 257), or RAR2 audio blocks; those return SZ_ERR_UNSUPPORTED.
 *
 * The decoder is adapted from the UnRAR source by Alexander L. Roshal.  The
 * UnRAR sources may be used freely to handle RAR archives, but MAY NOT be used
 * to develop a RAR (WinRAR) compatible archiver (see RAR3DEC.C for the full
 * notice).  The ring-window streaming and Rar2Ctx/Rar3Ctx API are original.
 *===========================================================================*/

#ifndef RAR3DEC_H
#define RAR3DEC_H

#include "arcdefs.h"

/*
 * Stateful RAR2 decoder with a bounded ring window, for SOLID archives (and
 * used by the non-solid wrappers too).  Output is handed to a sink in spans
 * taken straight from the window, so the caller can stream to disk; the ring
 * window (a few MB) supplies match look-back, so memory does not grow with the
 * archive size.  Tables / offset history / window position persist across
 * files, while each file provides a fresh bit stream (Rar2SetInput).
 *
 * The sink gets the output in order, in pieces of any length from 1 byte to
 * the window's size, and returns SZ_OK to go on or an SZ_ERR_* code to stop
 * the decode.  A decode hands on every byte it made before it returns.
 */
typedef int (*RarSink)( void *user, const uint8_t *data, uint32_t len );

typedef struct Rar2Ctx Rar2Ctx;
Rar2Ctx *Rar2CreateSized( uint32_t winSize );
void     Rar2Free( Rar2Ctx *c );
void     Rar2SetInput( Rar2Ctx *c, const uint8_t *src, uint32_t srcLen );
int      Rar2ReadTables( Rar2Ctx *c );

/* Decode until the absolute output position reaches endPos, handing the
 * output to the sink.  Rar2Feed pushes stored (uncompressed) bytes through
 * the window to the sink the same way. */
int      Rar2Decode2( Rar2Ctx *c, RarSink sink, void *user, uint32_t endPos );
int      Rar2Feed( Rar2Ctx *c, RarSink sink, void *user, const uint8_t *data, uint32_t len );

/*
 * Stateful RAR3 (unpack v3) decoder - same streaming/ring-window contract as
 * the RAR2 context above, and used both by the non-solid wrappers below and
 * by SOLID extraction.  Tables / LZ offset history / window
 * position persist across files; each file provides a fresh bit stream
 * (Rar3SetInput).  PPMd blocks and the filter VM return SZ_ERR_UNSUPPORTED.
 * Uses the same RarSink.
 */
typedef struct Rar3Ctx Rar3Ctx;
Rar3Ctx *Rar3CreateSized( uint32_t winSize );
void     Rar3Free( Rar3Ctx *c );
void     Rar3SetInput( Rar3Ctx *c, const uint8_t *src, uint32_t srcLen );
int      Rar3ReadTables( Rar3Ctx *c );
int      Rar3Decode2( Rar3Ctx *c, RarSink sink, void *user, uint32_t endPos );
int      Rar3Feed( Rar3Ctx *c, RarSink sink, void *user, const uint8_t *data, uint32_t len );

/* Solid chains only.  Call Rar3EndOfFile after decoding each member to
 * consume the end-of-block trailer that closes it, then Rar3NeedTables to
 * ask whether the next member starts with fresh tables.  Skipping this
 * decodes the next member with stale tables - see RAR3DEC.C for why that is
 * silent rather than an error.  There is deliberately no RAR2 equivalent. */
void     Rar3EndOfFile( Rar3Ctx *c );
int      Rar3NeedTables( Rar3Ctx *c );

/*---- THE WINDOW IS THE ARCHIVE'S, NOT THE FORMAT'S ------------------------ *
 * RAR's LARGEST possible window is 4 MB, and that is all a caller with no
 * header in hand can safely assume.  Allocating it every time cost four
 * megabytes to unpack a file that was compressed with -md64, and that single
 * allocation was the only reason a RAR of any size failed to open on a small
 * machine while a 7z with a 64 KB dictionary opened fine.
 *
 * A caller that HAS the file header knows better: RAR stores the dictionary
 * in bits 5-7 of the header flags as 64 KB << n (see RarWinSize in RARARC.C).
 * The ...Sized forms take that figure, round it up to a power of two and
 * clamp it to [64 KB, 4 MB].  Passing 0 means "no idea", which gives the 4 MB
 * maximum and the old behaviour.
 *
 * An UNDERSIZED window is safe to get wrong: the decoders reject any match
 * whose distance exceeds wmask + 1, so a window smaller than the stream needs
 * fails as SZ_ERR_DATA rather than quietly emitting wrong bytes.
 *-------------------------------------------------------------------------- */
/* What ...Sized will really allocate for a given request: the rounded,
 * clamped figure.  Exported so a memory estimate (RarMemNeeded) reports the
 * allocation rather than a second guess at it. */
uint32_t RarWindowFor( uint32_t want );

/* Decompress one whole RAR2 (v3 = 0: unpack v20) or RAR3 (v3 = 1: unpack v3)
 * stream, non-solid - outLen bytes, the known unpacked size - with the window
 * winSize asks for, handing the output to the sink as RarSink above
 * describes.  Only the window is held, so outLen can be any size.  Returns
 * SZ_OK, the sink's code if the sink stops the decode, or SZ_ERR_UNSUPPORTED
 * (v3 PPMd/filter, or v2 audio block), SZ_ERR_DATA, SZ_ERR_MEMORY.  A v3
 * stream that marks its own end early returns SZ_OK with fewer than outLen
 * bytes handed on, so a caller counts the bytes. */
int      RarDecodeTo( int v3, const uint8_t *src, uint32_t srcLen,
                      uint32_t outLen, uint32_t winSize, RarSink sink,
                      void *user );

/* The same into dst, which holds dstLen bytes, for a caller that wants the
 * whole output in memory (an archive comment). */
int      RarDecodeSized( int v3, const uint8_t *src, uint32_t srcLen,
                         uint8_t *dst, uint32_t dstLen, uint32_t winSize );

#endif /* RAR3DEC_H */
