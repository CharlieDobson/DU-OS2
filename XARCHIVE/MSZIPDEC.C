/*===========================================================================
 * MSZIPDEC.C  -  MSZIP block decoder (deflate with a carried-over window)
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * See MSZIPDEC.H for what MSZIP adds to deflate.  The deflate itself is
 * INFLATE.C's, the one ZIPARC.C uses: what is MSZIP's is here - the "CK"
 * signature, a block that is whole in memory and may need no more than its
 * own bytes, at most outCap bytes out of a block, and the window kept from
 * one block to the next.  The window is decoded into and each block's bytes
 * copied out of it once; the fixed trees are built once per decoder.
 *===========================================================================*/

#include <stdlib.h>
#include <string.h>

#include "mszipdec.h"
#include "inflate.h"

struct MszipDec {
    InfWin   w;                         /* the last 32 KB of output          */
    InfTrees t;
};

/* A block's output: no more than outCap of it. */
typedef struct {
    uint8_t *out;
    uint32_t cap;
    uint32_t len;
} MzSink;

static int MzPut( void *user, const uint8_t *p, unsigned int n )
{
    MzSink *s = (MzSink *)user;

    if ( n > s->cap - s->len ) return SZ_ERR_DATA;
    memcpy( s->out + s->len, p, n );
    s->len += n;
    return SZ_OK;
}

/*---- Public ----------------------------------------------------------------*/
int MszipCreate( MszipDec **out )
{
    MszipDec *dec;

    *out = NULL;
    dec = (MszipDec *)calloc( 1, sizeof( MszipDec ) );
    if ( !dec ) return SZ_ERR_MEMORY;
    InfFixed( &dec->t );
    *out = dec;
    return SZ_OK;
}

void MszipFree( MszipDec *dec )
{
    if ( dec ) free( dec );
}

int MszipDecodeBlock( MszipDec *dec, const uint8_t *in, uint32_t inLen,
                      uint8_t *out, uint32_t outCap, uint32_t *outLen,
                      uint32_t *inUsed )
{
    InfBits br;
    MzSink  s;
    int     rc;

    *outLen = 0;
    if ( inUsed ) *inUsed = 0;
    if ( inLen < 2 || in[0] != 'C' || in[1] != 'K' ) return SZ_ERR_DATA;

    memset( &br, 0, sizeof( br ) );     /* no load: the block is all there is */
    br.in    = in + 2;
    br.inLen = (unsigned int)( inLen - 2 );
    s.out = out;
    s.cap = outCap;
    s.len = 0;
    rc = InfStream( &br, &dec->w, &dec->t, 1, MzPut, &s );
    if ( rc != SZ_OK ) return rc;

    *outLen = s.len;
    if ( inUsed )
        *inUsed = 2 + ( br.inPos * 8 - (uint32_t)br.bitsLeft + 7 ) / 8;
    return SZ_OK;
}

uint32_t MszipMemNeeded( void )
{
    return (uint32_t)sizeof( MszipDec );
}
