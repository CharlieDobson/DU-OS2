/*===========================================================================
 * HUFFMSB.C  -  Canonical Huffman codes sent most significant bit first
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * The builder and the long-code decode LZXDEC.C was written with, shared
 * with RAR3DEC.C and MSLZARC.C (see HUFFMSB.H).
 *===========================================================================*/

#include <string.h>

#include "huffmsb.h"

/* A fast-table entry: the code's length above a 10-bit symbol. */
#define HM_ENTRY( len, sym )  (uint16_t)( ( (len) << 10 ) | (sym) )

int HmBuild( HmTree *t, const uint8_t *lens, int n )
{
    uint32_t next[HM_MAXBITS + 1];
    uint16_t fill[HM_MAXBITS + 1];
    uint32_t code;
    int32_t  left = 1;
    int      len, sym;

    t->n = (uint16_t)n;
    memset( t->count, 0, sizeof( t->count ) );
    for ( sym = 0; sym < n; sym++ )
        t->count[lens[sym]]++;
    t->count[0] = 0;

    /* Once the code space is overdrawn it stays so; stop there. */
    for ( len = 1; len <= HM_MAXBITS && left >= 0; len++ )
        left = ( left << 1 ) - t->count[len];

    code = 0;
    t->start[1] = 0;
    for ( len = 1; len <= HM_MAXBITS; len++ )
    {
        code = ( code + t->count[len - 1] ) << 1;
        t->first[len]     = code;
        next[len]         = code;
        t->start[len + 1] = (uint16_t)( t->start[len] + t->count[len] );
        fill[len]         = t->start[len];
    }
    for ( sym = 0; sym < n; sym++ )
        if ( lens[sym] ) t->symbol[fill[lens[sym]]++] = (uint16_t)sym;

    memset( t->fast, 0, ( (size_t)1 << t->fastBits ) * sizeof( uint16_t ) );
    for ( sym = 0; sym < n; sym++ )
    {
        uint32_t c, base, span, i;

        len = lens[sym];
        if ( !len || len > t->fastBits ) continue;
        c = next[len]++;
        if ( c >> len ) continue;            /* past the code space: unused */
        span = 1UL << ( t->fastBits - len );
        base = c << ( t->fastBits - len );
        for ( i = 0; i < span; i++ )
            t->fast[base + i] = HM_ENTRY( len, sym );
    }
    return ( left < 0 ) ? -1 : 0;
}

/* Every code of fastBits or fewer would have hit the table, so the search
 * starts one past it; the unsigned subtraction rejects a prefix below the
 * length's first code, and a code past the code space never matches. */
int HmSlow( const HmTree *t, uint32_t bits, int *len )
{
    int l;

    for ( l = t->fastBits + 1; l <= HM_MAXBITS; l++ )
    {
        uint32_t code = bits >> ( 32 - l );

        if ( code - t->first[l] < t->count[l] )
        {
            *len = l;
            return t->symbol[t->start[l] + code - t->first[l]];
        }
    }
    return -1;
}
