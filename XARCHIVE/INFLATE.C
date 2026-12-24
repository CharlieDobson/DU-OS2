/*===========================================================================
 * INFLATE.C  -  The deflate decoder (RFC 1951) shared by zip and MSZIP
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * See INFLATE.H.  This is ZIPARC.C's inflater, table-driven since
 * 2026-10-07 (a code of up to INF_FASTBITS bits is one lookup; only a
 * longer one walks the code lengths), moved here so that MSZIPDEC.C runs on
 * it too: MSZIP keeps its own "CK" check, block buffer and history.
 *
 * Corrupt data is refused where zlib refuses it: a code set that is
 * over-subscribed, a length repeat with nothing before it or running past
 * the end, no end-of-block code, a stored block whose length check fails,
 * and a distance back past the first byte.
 *===========================================================================*/

#include <string.h>

#include "inflate.h"

#define INF_WMASK     ( INF_WSIZE - 1 )
#define INF_FASTSIZE  ( 1U << INF_FASTBITS )

static const uint16_t s_lenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t s_lenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t s_distBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};
static const uint8_t s_distExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static const uint8_t s_clOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

/*---- Bits -----------------------------------------------------------------*/

/* At least n bits (n <= 24) in bitBuf.  -1 when the input ends first; the
 * bits that are there stay, and the ones above them read as 0. */
static int InfNeed( InfBits *br, unsigned n )
{
    while ( br->bitsLeft < n )
    {
        if ( br->inPos == br->inLen && ( !br->load || br->load( br ) ) )
            return -1;
        br->bitBuf |= (unsigned long)br->in[br->inPos++] << br->bitsLeft;
        br->bitsLeft += 8;
    }
    return 0;
}

static void InfConsume( InfBits *br, unsigned n )
{
    br->bitBuf >>= n;
    br->bitsLeft -= n;
}

/* As ZIPARC.C's BrRead always did, the n bits are taken even when the input
 * has ended: eof is the answer, and every caller tests it before a result
 * counts. */
unsigned long InfRead( InfBits *br, unsigned n )
{
    unsigned long v = 0;

    if ( InfNeed( br, n ) ) br->eof = 1;
    else                    v = br->bitBuf & ( ( 1UL << n ) - 1UL );
    InfConsume( br, n );
    return v;
}

/*---- Code sets --------------------------------------------------------------
 * -1 for a set of lengths that is over-subscribed.  An incomplete set is
 * allowed, as RFC 1951 allows a distance tree of one code; a bit pattern
 * that is no code at all is caught when it is decoded.
 *-------------------------------------------------------------------------- */
static int InfBuild( InfHuff *ht, const uint8_t *lens, int n )
{
    uint16_t      offs[INF_MAXBITS + 2];
    unsigned long next[INF_MAXBITS + 2];
    unsigned long code;
    int           len, sym, left;

    memset( ht->count, 0, sizeof( ht->count ) );
    for ( sym = 0; sym < n; sym++ )
        ht->count[lens[sym]]++;
    ht->count[0] = 0;

    left = 1;
    for ( len = 1; len <= INF_MAXBITS; len++ )
    {
        left <<= 1;
        left -= ht->count[len];
        if ( left < 0 ) return -1;
    }

    offs[1] = 0;
    for ( len = 1; len < INF_MAXBITS; len++ )
        offs[len + 1] = (uint16_t)( offs[len] + ht->count[len] );
    for ( sym = 0; sym < n; sym++ )
        if ( lens[sym] ) ht->symbol[offs[lens[sym]]++] = (uint16_t)sym;

    /* RFC 1951 sends a code's most significant bit first, into a stream
     * read least significant first, so the index is the code reversed. */
    memset( ht->fast, 0, sizeof( ht->fast ) );
    code = 0;
    for ( len = 1; len <= INF_MAXBITS; len++ )
    {
        code = ( code + ht->count[len - 1] ) << 1;
        next[len] = code;
    }
    for ( sym = 0; sym < n; sym++ )
    {
        unsigned long rev = 0, val;
        int           i;

        len = lens[sym];
        if ( !len || len > INF_FASTBITS ) continue;
        val = next[len]++;
        for ( i = 0; i < len; i++ )
        {
            rev = ( rev << 1 ) | ( val & 1 );
            val >>= 1;
        }
        for ( ; rev < INF_FASTSIZE; rev += 1UL << len )
            ht->fast[rev] = (uint16_t)( ( len << 9 ) | sym );
    }
    return 0;
}

/* The next symbol, or -1 for a pattern that is no code or a code that
 * would need bits past the end of the input. */
static int InfDecode( const InfHuff *ht, InfBits *br )
{
    unsigned int entry, len;
    int          code, first, index, count;

    InfNeed( br, INF_MAXBITS );        /* short only at the very end */
    entry = ht->fast[br->bitBuf & ( INF_FASTSIZE - 1 )];
    if ( entry )
    {
        len = entry >> 9;
        if ( len > br->bitsLeft ) { br->eof = 1; return -1; }
        InfConsume( br, len );
        return (int)( entry & 0x1FF );
    }

    /* Longer than the table: walk the lengths a code bit at a time.  'code'
     * never falls below 'first', so the subtraction cannot wrap. */
    code = first = index = 0;
    for ( len = 1; len <= INF_MAXBITS; len++ )
    {
        if ( len > br->bitsLeft ) { br->eof = 1; return -1; }
        code |= (int)( ( br->bitBuf >> ( len - 1 ) ) & 1 );
        count = ht->count[len];
        if ( code - first < count )
        {
            InfConsume( br, len );
            return ht->symbol[index + code - first];
        }
        index += count;
        first  = ( first + count ) << 1;
        code <<= 1;
    }
    return -1;
}

void InfFixed( InfTrees *t )
{
    uint8_t lens[288];
    int     i;

    for ( i = 0;   i < 144; i++ ) lens[i] = 8;
    for ( i = 144; i < 256; i++ ) lens[i] = 9;
    for ( i = 256; i < 280; i++ ) lens[i] = 7;
    for ( i = 280; i < 288; i++ ) lens[i] = 8;
    InfBuild( &t->fixLit, lens, 288 );
    for ( i = 0; i < 32; i++ ) lens[i] = 5;
    InfBuild( &t->fixDist, lens, 32 );
}

/*---- Output -----------------------------------------------------------------
 * win[sent..pos) is this stream's and not handed on yet.  A full window
 * goes to the sink and the next lap starts at 0; total is cut back there,
 * since no distance reaches further than one window.
 *-------------------------------------------------------------------------- */
typedef struct {
    InfWin      *w;
    unsigned int sent;
    InfSink      sink;
    void        *user;
} InfOut;

static int InfLap( InfOut *o )
{
    InfWin *w  = o->w;
    int     rc = o->sink( o->user, w->win + o->sent, INF_WSIZE - o->sent );

    o->sent = 0;
    w->pos  = 0;
    if ( w->total > INF_WSIZE ) w->total = INF_WSIZE;
    return rc;
}

/*---- Blocks ---------------------------------------------------------------*/
static int InfStored( InfBits *br, InfOut *o )
{
    InfWin      *w = o->w;
    unsigned int len, nlen;
    int          rc;

    InfConsume( br, (unsigned)( br->bitsLeft & 7U ) );  /* to a byte edge */
    len  = (unsigned int)InfRead( br, 16 );
    nlen = (unsigned int)InfRead( br, 16 );
    if ( br->eof || len != ( ~nlen & 0xFFFFU ) ) return SZ_ERR_DATA;

    while ( len > 0 )
    {
        if ( br->bitsLeft >= 8 )            /* whole bytes already taken in */
        {
            w->win[w->pos++] = (uint8_t)br->bitBuf;
            w->total++;
            InfConsume( br, 8 );
            len--;
        }
        else                                /* then straight from the input */
        {
            unsigned int run;

            if ( br->inPos == br->inLen && ( !br->load || br->load( br ) ) )
                return SZ_ERR_DATA;
            run = br->inLen - br->inPos;
            if ( run > len ) run = len;
            if ( run > INF_WSIZE - w->pos ) run = INF_WSIZE - w->pos;
            memcpy( w->win + w->pos, br->in + br->inPos, run );
            br->inPos += run;
            w->pos    += run;
            w->total  += run;
            len       -= run;
        }
        if ( w->pos == INF_WSIZE )
        {
            rc = InfLap( o );
            if ( rc != SZ_OK ) return rc;
        }
    }
    return SZ_OK;
}

static int InfCodes( InfBits *br, InfOut *o, const InfHuff *hl,
                     const InfHuff *hd )
{
    InfWin       *w   = o->w;
    uint8_t      *win = w->win;
    unsigned int  pos = w->pos;
    int           rc  = SZ_OK;

    for ( ;; )
    {
        int sym = InfDecode( hl, br );

        if ( sym < 256 )
        {
            if ( sym < 0 ) { rc = SZ_ERR_DATA; break; }
            win[pos++] = (uint8_t)sym;
            w->total++;
            if ( pos == INF_WSIZE )
            {
                rc = InfLap( o );
                if ( rc != SZ_OK ) break;
                pos = 0;
            }
        }
        else if ( sym == 256 )
            break;
        else
        {
            unsigned int len, dist, src;
            int          li = sym - 257, di;

            if ( li >= 29 ) { rc = SZ_ERR_DATA; break; }
            len = s_lenBase[li] + (unsigned int)InfRead( br, s_lenExtra[li] );
            di  = InfDecode( hd, br );
            if ( di < 0 || di >= 30 ) { rc = SZ_ERR_DATA; break; }
            dist = s_distBase[di] +
                   (unsigned int)InfRead( br, s_distExtra[di] );
            if ( br->eof || dist > w->total ) { rc = SZ_ERR_DATA; break; }
            w->total += len;

            /* In runs that wrap neither end.  A run of 16 or more whose two
             * ends do not overlap goes in one memcpy; any other a byte at a
             * time, so a distance shorter than the length repeats as it
             * should. */
            src = ( pos - dist ) & INF_WMASK;
            while ( len > 0 )
            {
                unsigned int run = len, i;

                if ( run > INF_WSIZE - pos ) run = INF_WSIZE - pos;
                if ( run > INF_WSIZE - src ) run = INF_WSIZE - src;
                if ( run >= 16 && ( src + run <= pos || pos + run <= src ) )
                {
                    memcpy( win + pos, win + src, run );
                }
                else
                {
                    for ( i = 0; i < run; i++ ) win[pos + i] = win[src + i];
                }
                pos += run;
                src  = ( src + run ) & INF_WMASK;
                len -= run;
                if ( pos == INF_WSIZE )
                {
                    rc = InfLap( o );
                    if ( rc != SZ_OK ) goto out;
                    pos = 0;
                }
            }
        }
    }
out:
    w->pos = pos;
    return rc;
}

/* A dynamic block's header: the code-length code (in t->dist for the
 * while), then the two trees. */
static int InfDynamic( InfBits *br, InfTrees *t )
{
    uint8_t clLens[19];
    uint8_t allLens[288 + 32];
    int     hlit, hdist, hclen, ci, total, idx;

    hlit  = (int)InfRead( br, 5 ) + 257;
    hdist = (int)InfRead( br, 5 ) + 1;
    hclen = (int)InfRead( br, 4 ) + 4;

    memset( clLens, 0, sizeof( clLens ) );
    for ( ci = 0; ci < hclen; ci++ )
        clLens[s_clOrder[ci]] = (uint8_t)InfRead( br, 3 );
    if ( br->eof || InfBuild( &t->dist, clLens, 19 ) ) return SZ_ERR_DATA;

    total = hlit + hdist;
    idx   = 0;
    while ( idx < total )
    {
        int     s = InfDecode( &t->dist, br ), rep;
        uint8_t val;

        if ( s < 0 ) return SZ_ERR_DATA;
        if ( s < 16 )
        {
            allLens[idx++] = (uint8_t)s;
            continue;
        }
        if ( s == 16 )
        {
            if ( idx == 0 ) return SZ_ERR_DATA;      /* nothing to repeat */
            val = allLens[idx - 1];
            rep = (int)InfRead( br, 2 ) + 3;
        }
        else if ( s == 17 )
        {
            val = 0;
            rep = (int)InfRead( br, 3 ) + 3;
        }
        else
        {
            val = 0;
            rep = (int)InfRead( br, 7 ) + 11;
        }
        if ( br->eof || idx + rep > total ) return SZ_ERR_DATA;
        while ( rep-- ) allLens[idx++] = val;
    }

    if ( allLens[256] == 0 ) return SZ_ERR_DATA;     /* no end-of-block code */
    if ( InfBuild( &t->lit, allLens, hlit ) ) return SZ_ERR_DATA;
    if ( InfBuild( &t->dist, allLens + hlit, hdist ) ) return SZ_ERR_DATA;
    return SZ_OK;
}

int InfStream( InfBits *br, InfWin *w, InfTrees *t, int haveFixed,
               InfSink sink, void *user )
{
    InfOut o;
    int    rc, bfinal, btype;

    o.w = w; o.sent = w->pos; o.sink = sink; o.user = user;
    do
    {
        bfinal = (int)InfRead( br, 1 );
        btype  = (int)InfRead( br, 2 );
        if ( br->eof ) return SZ_ERR_DATA;

        if ( btype == 0 )
            rc = InfStored( br, &o );
        else if ( btype == 1 )
        {
            if ( !haveFixed ) { InfFixed( t ); haveFixed = 1; }
            rc = InfCodes( br, &o, &t->fixLit, &t->fixDist );
        }
        else if ( btype == 2 )
        {
            rc = InfDynamic( br, t );
            if ( rc == SZ_OK ) rc = InfCodes( br, &o, &t->lit, &t->dist );
        }
        else
            rc = SZ_ERR_DATA;
        if ( rc != SZ_OK ) return rc;
    }
    while ( !bfinal );

    if ( w->pos > o.sent )
        return sink( user, w->win + o.sent, w->pos - o.sent );
    return SZ_OK;
}
