/*===========================================================================
 * INFLATE.H  -  The deflate decoder (RFC 1951) shared by zip and MSZIP
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * One core for ZIPARC.C's entries and MSZIPDEC.C's cabinet and KWAJ blocks.
 * What differs between them stays with them: where the input comes from
 * (InfBits.load: a zip reads and decrypts its entry a buffer at a time, an
 * MSZIP block is whole in memory and has no more) and where the output
 * goes (the InfSink: a zip's CRC and file, an MSZIP caller's block buffer).
 *
 * The window IS the output buffer: bytes are stored once, and handed to the
 * sink each time the window fills and when the stream ends.  It carries the
 * history from one call to the next, which is what MSZIP needs - each of its
 * blocks is a whole deflate stream that may reach back into the ones before.
 *
 * Bits past the end of the input may be LOOKED at (a code is looked up from
 * the next 15 bits, and the last code of a stream is usually shorter) but
 * not taken: a code, extra bits or a header field that needs them makes the
 * stream SZ_ERR_DATA.  That is MSZIP's rule that a block needs no more than
 * its own bytes, and a zip entry's rule that it needs no more than its data.
 *===========================================================================*/

#ifndef INFLATE_H
#define INFLATE_H

#include "arcdefs.h"

#define INF_WSIZE     32768U
#define INF_MAXBITS   15
#define INF_FASTBITS  9

/* The input, least significant bit first.  in[inPos..inLen) is not taken in
 * yet; load, when there is one, refills in/inPos/inLen and returns 0, or -1
 * when there is no more. */
typedef struct InfBits InfBits;
struct InfBits {
    unsigned long  bitBuf;      /* the next bit is bit 0                    */
    unsigned long  bitsLeft;    /* real bits in bitBuf; those above are 0   */
    const uint8_t *in;
    unsigned int   inPos;
    unsigned int   inLen;
    int            eof;         /* a bit was wanted past the end            */
    int          ( *load )( InfBits *br );
};

/* The output and the history behind it: win[0..pos) is this lap's,
 * win[pos..INF_WSIZE) still the lap before. */
typedef struct {
    uint8_t       win[INF_WSIZE];
    unsigned int  pos;          /* where the next byte goes                 */
    unsigned long total;        /* bytes decoded, kept to at most about
                                 * INF_WSIZE: how far back a distance may go */
} InfWin;

/* A code set: fast[] holds ( length << 9 ) | symbol for each code of up to
 * INF_FASTBITS bits, at every index whose low bits are that code as it
 * arrives; 0 means the code there is longer (no real code has length 0). */
typedef struct {
    uint16_t count[INF_MAXBITS + 1];    /* codes of each length             */
    uint16_t symbol[288];               /* symbols in canonical order       */
    uint16_t fast[1U << INF_FASTBITS];
} InfHuff;

typedef struct {
    InfHuff lit, dist;          /* a dynamic block's; dist holds the code-
                                 * length code while the two are read       */
    InfHuff fixLit, fixDist;    /* the fixed trees (InfFixed)               */
} InfTrees;

/* Where the window's bytes go: SZ_OK, or the result code to stop with. */
typedef int ( *InfSink )( void *user, const uint8_t *p, unsigned int n );

/* The next n bits (n <= 24), taken; 0 and eof set when the input ends. */
unsigned long InfRead( InfBits *br, unsigned n );

/* Build t's fixed trees. */
void InfFixed( InfTrees *t );

/* Decode one deflate stream, to its final block, into w, sending each lap
 * and then the rest to sink.  haveFixed: InfFixed has been run on t (else
 * the fixed trees are built when a fixed block first comes).  SZ_OK,
 * SZ_ERR_DATA for a stream that is not deflate or needs more input than
 * there is, or the sink's code. */
int InfStream( InfBits *br, InfWin *w, InfTrees *t, int haveFixed,
               InfSink sink, void *user );

#endif /* INFLATE_H */
