/*===========================================================================
 * RAR3DEC.C  -  RAR2 (unpack v20) and RAR3 (unpack v29/36) LZ decoder
 * Target: MSVC 2.2  Win32s
 *
 * The decompression logic here is adapted from the UnRAR source code by
 * Alexander L. Roshal (files unpack20.cpp, unpack30.cpp and unpack.cpp - the
 * functions Unpack20, Unpack29, ReadTables20, ReadTables30, ReadEndOfBlock
 * and DecodeNumber, together with their decode tables).
 *
 *   The UnRAR sources may be used in any software to handle RAR archives
 *   without limitations free of charge, but cannot be used to re-create the
 *   RAR compression algorithm, which is proprietary.  Distribution of modified
 *   UnRAR sources in separate form or as a part of other software is
 *   permitted, provided that it is clearly stated in the documentation and
 *   source comments that the code may not be used to develop a RAR (WinRAR)
 *   compatible archiver.
 *
 * >>> THIS CODE MAY NOT BE USED TO DEVELOP A RAR (WinRAR) COMPATIBLE ARCHIVER.
 *
 * Only the LZ path is implemented.  PPMd (model H) blocks and the RAR3 filter
 * virtual machine (symbol 257) are intentionally not supported and return
 * SZ_ERR_UNSUPPORTED, as do RAR2 multimedia/audio blocks.  The bounded
 * ring-window streaming (output handed to a sink in spans) and the
 * Rar2Ctx/Rar3Ctx context API wrapped around the decoder are original to
 * XArchive, and the Huffman tables are HUFFMSB.C's (LZXDEC.C's), not UnRAR's.
 *===========================================================================*/

#include <stdlib.h>
#include <string.h>
#include "rar3dec.h"
#include "huffmsb.h"

/*---- code-table sizes (UnRAR: NC/DC/LDC/RC/BC for v2 "20" and v3 "30") ---- */
#define NC20  298
#define DC20   48
#define RC20   28
#define BC20   19
#define LT20_SIZE (NC20 + DC20 + RC20)          /* 374 */

#define NC30  299
#define DC30   60
#define LDC30  17
#define RC30   28
#define BC30   20
#define LT30_SIZE (NC30 + DC30 + LDC30 + RC30)  /* 404 */

#define LOW_DIST_REP_COUNT 16

/* Bounded ring window shared by both decoders.  It must exceed the largest
 * possible match distance: RAR2 offsets reach ~1 MB and RAR3 offsets reach
 * 4 MB-1 (0x3FFFFF), so a 4 MB window covers both exactly. */
#define RAR_WIN_BITS 22
#define RAR_WIN_SIZE (1UL << RAR_WIN_BITS)
#define RAR_WIN_MASK (RAR_WIN_SIZE - 1)

/* ...but 4 MB is the LARGEST window RAR can have asked for, not the one this
 * archive did ask for, and allocating the maximum every time was costing four
 * megabytes to unpack a file compressed with -md64.  It is the single reason
 * a RAR - any RAR, of any size, with any dictionary - would not open on a
 * small machine while a 7z with a 64 KB dictionary would.
 *
 * RAR records the dictionary in the file header, in the same three flag bits
 * it uses to mark a directory (all three set), as 64 KB << n.  RARARC.C reads
 * those bits and passes the answer here; a request of 0 keeps the old
 * behaviour for callers that have no header to ask.
 *
 * UnRAR's modern Unpack::Init raises anything smaller than 1 MB to 1 MB.
 * That is a convenience on a machine where a megabyte is nothing, and it is
 * deliberately NOT copied here, because on the machines this build exists for
 * the difference between 64 KB and 1 MB is the difference between working and
 * not.  Nothing is risked by the smaller window: the decoder already refuses
 * any match whose distance exceeds wmask + 1, so a window smaller than the
 * stream really needs fails loudly as SZ_ERR_DATA rather than quietly
 * producing wrong bytes. */
#define RAR_WIN_MIN  (1UL << 16)                 /* 64 KB, RAR's smallest    */

uint32_t RarWindowFor( uint32_t want )
{
    uint32_t w = RAR_WIN_MIN;

    if ( want == 0 ) return RAR_WIN_SIZE;        /* "don't know" = the max   */
    while ( w < want && w < RAR_WIN_SIZE ) w <<= 1;
    return w;
}

/*---- decode tables (values from UnRAR) ----------------------------------- */
/* Length bases/bits are shared by v2 and v3 (UnRAR LDecode/LBits). */
static const unsigned char LDecode[28] =
    {  0, 1, 2, 3, 4, 5, 6, 7, 8,10,12,14,16,20,
      24,28,32,40,48,56,64,80,96,112,128,160,192,224 };
static const unsigned char LBits[28] =
    { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5 };
/* Short-distance table, shared by v2 and v3 (UnRAR SDDecode/SDBits). */
static const unsigned char SDDecode[8] = { 0, 4, 8, 16, 32, 64, 128, 192 };
static const unsigned char SDBits[8]   = { 2, 2, 3, 4, 5, 6, 6, 6 };

/* RAR2 distance table (UnRAR DDecode/DBits in unpack20.cpp). */
static const uint32_t DDecode20[48] =
    {      0,      1,      2,      3,      4,      6,      8,     12,
          16,     24,     32,     48,     64,     96,    128,    192,
         256,    384,    512,    768,   1024,   1536,   2048,   3072,
        4096,   6144,   8192,  12288,  16384,  24576,  32768UL,49152UL,
       65536UL,98304UL,131072UL,196608UL,262144UL,327680UL,393216UL,458752UL,
      524288UL,589824UL,655360UL,720896UL,786432UL,851968UL,917504UL,983040UL };
static const unsigned char DBits20[48] =
    {  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4,
       5, 5, 6, 6, 7, 7, 8, 8, 9, 9,10,10,
      11,11,12,12,13,13,14,14,15,15,16,16,
      16,16,16,16,16,16,16,16,16,16,16,16 };

/* RAR3 distance table (UnRAR builds DDecode/DBits from DBitLengthCounts). */
static uint32_t      DDecode30[DC30];
static unsigned char DBits30[DC30];
static int           g_v3TablesReady = 0;

static void InitV3DistTables( void )
{
    static const int counts[19] =
        { 4,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,14,0,12 };
    uint32_t dist = 0;
    int      bitlen = 0, slot = 0, i, j;

    if ( g_v3TablesReady ) return;
    for ( i = 0; i < 19; i++, bitlen++ )
        for ( j = 0; j < counts[i]; j++, slot++, dist += ( 1UL << bitlen ) )
        {
            DDecode30[slot] = dist;
            DBits30[slot]   = (unsigned char)bitlen;
        }
    g_v3TablesReady = 1;
}

/*---- MSB-first bit reader ------------------------------------------------ *
 * Modelled on UnRAR's BitInput getbits()/addbits(): getbits() returns the
 * next 16 bits (MSB-first) without consuming, and addbits() advances.  Here
 * BitPeek16() is getbits() and BitAdd() is addbits(); BitGet(n) reads n<=16
 * bits, i.e. UnRAR's "getbits()>>(16-n); addbits(n)".
 *-------------------------------------------------------------------------- */
typedef struct {
    const uint8_t *buf;
    uint32_t       size;
    uint32_t       bytePos;
    int            bitPos;   /* 0..7, measured from the MSB */
    int            overrun;
} RBit;

static uint32_t BitPeek16( RBit *b )
{
    uint32_t v;
    uint32_t b0, b1, b2;

    if ( b->bytePos >= b->size ) b->overrun = 1;
    b0 = ( b->bytePos     < b->size ) ? b->buf[b->bytePos]     : 0;
    b1 = ( b->bytePos + 1 < b->size ) ? b->buf[b->bytePos + 1] : 0;
    b2 = ( b->bytePos + 2 < b->size ) ? b->buf[b->bytePos + 2] : 0;
    v = ( b0 << 16 ) | ( b1 << 8 ) | b2;      /* 24 bits, b0 most significant */
    return ( v >> ( 8 - b->bitPos ) ) & 0xFFFF;
}

static void BitAdd( RBit *b, int n )
{
    b->bitPos += n;
    b->bytePos += (uint32_t)( b->bitPos >> 3 );
    b->bitPos &= 7;
}

static uint32_t BitGet( RBit *b, int n )      /* read n bits, 0 <= n <= 16 */
{
    uint32_t v;
    if ( n == 0 ) return 0;
    v = BitPeek16( b ) >> ( 16 - n );
    BitAdd( b, n );
    return v;
}

/*---- canonical Huffman: HUFFMSB.C's tables, read through BitPeek16 ------- *
 * Each tree's table width (HmTree.fastBits) is the length most of its codes
 * fit; a longer code goes to HmSlow.
 *-------------------------------------------------------------------------- */
#define RAR_FAST_LD   10                 /* main: literals and match codes   */
#define RAR_FAST_DD    8                 /* distances                        */
#define RAR_FAST_LDD   7                 /* RAR3's low distance bits         */
#define RAR_FAST_RD    8                 /* lengths of repeated matches      */
#define RAR_FAST_BD    6                 /* the code-length tree             */

static void RarTree( HmTree *t, uint16_t *sym, uint16_t *fast, int fastBits )
{
    t->symbol   = sym;
    t->fast     = fast;
    t->fastBits = fastBits;
}

/* One symbol.  A pattern no code owns, which only a damaged stream sends, is
 * answered as UnRAR's DecodeNumber (this file's decoder until 2026-12) did:
 * 15 bits taken, and the symbol in its table's slot past the codes - 0, or
 * the first symbol when that slot is past the alphabet - so that a damaged
 * archive fails just as it always has.  An over-subscribed set, which RAR
 * reads where LZX refuses it, has no such pattern (see HmBuild). */
static int DecodeNumber( RBit *b, const HmTree *t )
{
    uint32_t bits = BitPeek16( b ) << 16;
    unsigned entry = HM_FAST( t, bits );
    uint32_t field, pos;
    int      len, sym;

    if ( entry )
    {
        BitAdd( b, HM_LEN( entry ) );
        return HM_SYM( entry );
    }
    sym = HmSlow( t, bits, &len );
    if ( sym >= 0 )
    {
        BitAdd( b, len );
        return sym;
    }
    BitAdd( b, 15 );
    field = ( bits >> 16 ) & 0xFFFE;
    pos   = t->start[15] + ( ( field - ( t->first[15] << 1 ) ) >> 1 );
    return ( pos >= (uint32_t)t->n && t->start[16] ) ? t->symbol[0] : 0;
}

/*---- the ring window both decoders write to ------------------------------- *
 * Output goes into the window only, and the sink is handed the window in
 * spans: when a decode stops, and whenever the bytes not yet handed on come
 * within RAR_DRAIN_ROOM of the window's size.  That room is kept for one more
 * symbol (the longest match is 260 bytes), so no byte is overwritten before
 * the sink has had it.
 *-------------------------------------------------------------------------- */
#define RAR_DRAIN_ROOM 0x200

typedef struct {
    RBit      b;                /* the member's packed bits                 */
    uint8_t  *win;
    uint32_t  wmask;
    uint32_t  pos;              /* bytes out since the context was made     */
    uint32_t  flushed;          /* how many of those the sink has had       */
    uint32_t  drainAt;          /* pos - flushed at which they are handed on */
} RarWin;

/* The window of a context calloc made, so the rest is zero already. */
static int RarWinOpen( RarWin *w, uint32_t winSize )
{
    uint32_t size = RarWindowFor( winSize );

    w->win = (uint8_t *)malloc( size );
    if ( !w->win ) return 0;
    w->wmask   = size - 1;
    w->drainAt = size - RAR_DRAIN_ROOM;
    return 1;
}

/* A member's packed bytes, read from the start. */
static void RarWinInput( RarWin *w, const uint8_t *src, uint32_t srcLen )
{
    w->b.buf     = src;
    w->b.size    = srcLen;
    w->b.bytePos = 0;
    w->b.bitPos  = 0;
    w->b.overrun = 0;
}

/* The bytes the sink has not had yet, as one piece, or two where they wrap
 * the end of the window. */
static int RarDrain( RarWin *w, RarSink sink, void *user )
{
    uint32_t len   = w->pos - w->flushed;
    uint32_t from  = w->flushed & w->wmask;
    uint32_t first = w->wmask + 1 - from;
    int      rc;

    if ( len == 0 ) return SZ_OK;
    w->flushed = w->pos;
    if ( first > len ) first = len;
    rc = sink( user, w->win + from, first );
    if ( rc == SZ_OK && first < len ) rc = sink( user, w->win, len - first );
    return rc;
}

/* A match: length bytes from distance back, cut at endPos.  Forward a byte at
 * a time, since a distance under the length repeats what the copy has just
 * written. */
static int RarCopyMatch( RarWin *w, int length, int distance, uint32_t endPos )
{
    uint32_t n, from, to;

    if ( distance <= 0 || (uint32_t)distance > w->pos ||
         (uint32_t)distance > w->wmask + 1 ) return SZ_ERR_DATA;
    if ( length <= 0 || w->pos >= endPos ) return SZ_OK;
    n = endPos - w->pos;
    if ( (uint32_t)length < n ) n = (uint32_t)length;

    from    = ( w->pos - (uint32_t)distance ) & w->wmask;
    to      = w->pos & w->wmask;
    w->pos += n;
    if ( from + n <= w->wmask + 1 && to + n <= w->wmask + 1 )
    {
        const uint8_t *src = w->win + from;
        uint8_t       *dst = w->win + to;

        while ( n-- > 0 ) *dst++ = *src++;
    }
    else
    {
        while ( n-- > 0 )
        {
            w->win[to] = w->win[from];
            from = ( from + 1 ) & w->wmask;
            to   = ( to + 1 ) & w->wmask;
        }
    }
    return SZ_OK;
}

/* Stored bytes into the window up to its end, handed on, and again. */
static int RarWinFeed( RarWin *w, RarSink sink, void *user,
                       const uint8_t *data, uint32_t len )
{
    int rc = RarDrain( w, sink, user );

    while ( rc == SZ_OK && len > 0 )
    {
        uint32_t at   = w->pos & w->wmask;
        uint32_t take = w->wmask + 1 - at;

        if ( take > len ) take = len;
        memcpy( w->win + at, data, take );
        w->pos += take;
        data   += take;
        len    -= take;
        rc = RarDrain( w, sink, user );
    }
    return rc;
}

/* What a decode leaves: the bytes made before it stopped go to the sink as
 * well, and the sink refusing one of them is the answer, as it was when each
 * byte went out on its own.  A decode also hands on its first bytes as soon as
 * they are made, and the rest at drainAt: a solid sink opens the member's file
 * (and shows its name) at its first byte, which must not wait for a window's
 * worth of decoding. */
static int RarDecodeDone( RarWin *w, RarSink sink, void *user, int rc )
{
    int drc = RarDrain( w, sink, user );

    return ( drc != SZ_OK ) ? drc : rc;
}

/* The code lengths after the bit-length tree, in UnRAR's ReadTables20/30
 * form: below 16 a length, as a change to the one the symbol had last time;
 * above, a run of the length before or of zeros.  RAR2's 16 repeats (2 bits
 * of count), 17 and 18 are zeros (3 and 7 bits); RAR3's 16 and 17 repeat, 18
 * and 19 are zeros, an even symbol with 3 bits of count and an odd one 7. */
static int RarReadLens( RBit *b, const HmTree *bd, const unsigned char *old,
                        unsigned char *table, int size, int v3 )
{
    int i, number, n, rep;

    for ( i = 0; i < size; )
    {
        number = DecodeNumber( b, bd );
        if ( b->overrun ) return SZ_ERR_DATA;
        if ( number < 16 )
        {
            table[i] = (unsigned char)( ( number + old[i] ) & 0x0F );
            i++;
            continue;
        }
        if ( v3 )
        {
            rep = number < 18;
            n   = ( number & 1 ) ? (int)BitGet( b, 7 ) + 11
                                 : (int)BitGet( b, 3 ) + 3;
        }
        else
        {
            rep = number == 16;
            n   = rep               ? (int)BitGet( b, 2 ) + 3
                : ( number == 17 ) ? (int)BitGet( b, 3 ) + 3
                                   : (int)BitGet( b, 7 ) + 11;
        }
        if ( rep )
        {
            if ( i == 0 ) return SZ_ERR_DATA;
            while ( n-- > 0 && i < size ) { table[i] = table[i-1]; i++; }
        }
        else
            while ( n-- > 0 && i < size ) table[i++] = 0;
    }
    return b->overrun ? SZ_ERR_DATA : SZ_OK;
}

/*---- shared buffer sink (non-solid wrappers write to one output buffer) --- */
typedef struct { uint8_t *buf; uint32_t pos; uint32_t cap; } RarBufSink;

static int RarBufWrite( void *user, const uint8_t *data, uint32_t len )
{
    RarBufSink *s    = (RarBufSink *)user;
    uint32_t    take = ( s->pos < s->cap ) ? s->cap - s->pos : 0;

    if ( take > len ) take = len;
    if ( take > 0 ) memcpy( s->buf + s->pos, data, take );
    s->pos += len;
    return SZ_OK;
}

/*===========================================================================
 * RAR2  (unpack version 20)  -  UnRAR Unpack20 / ReadTables20
 *===========================================================================*/
struct Rar2Ctx {
    HmTree        LD, DD, RD, BD;          /* main / dist / length / bit-len  */
    uint16_t      ldSym[NC20], ddSym[DC20], rdSym[RC20], bdSym[BC20];
    uint16_t      ldFast[1 << RAR_FAST_LD], ddFast[1 << RAR_FAST_DD];
    uint16_t      rdFast[1 << RAR_FAST_RD], bdFast[1 << RAR_FAST_BD];
    unsigned char lengthtable[LT20_SIZE];
    int           oldoffset[4];
    unsigned      oldoffsetindex;
    int           lastoffset, lastlength;
    RarWin        w;
};

Rar2Ctx *Rar2CreateSized( uint32_t winSize )
{
    Rar2Ctx *c = (Rar2Ctx *)calloc( 1, sizeof( Rar2Ctx ) );

    if ( !c ) return NULL;
    if ( !RarWinOpen( &c->w, winSize ) ) { free( c ); return NULL; }
    RarTree( &c->LD, c->ldSym, c->ldFast, RAR_FAST_LD );
    RarTree( &c->DD, c->ddSym, c->ddFast, RAR_FAST_DD );
    RarTree( &c->RD, c->rdSym, c->rdFast, RAR_FAST_RD );
    RarTree( &c->BD, c->bdSym, c->bdFast, RAR_FAST_BD );
    return c;
}

void Rar2Free( Rar2Ctx *c ) { if ( c ) { free( c->w.win ); free( c ); } }

void Rar2SetInput( Rar2Ctx *c, const uint8_t *src, uint32_t srcLen )
{
    RarWinInput( &c->w, src, srcLen );
}

/* UnRAR ReadTables20 (LZ path only; audio blocks are refused). */
int Rar2ReadTables( Rar2Ctx *c )
{
    RBit          *b = &c->w.b;
    unsigned char  bitLength[BC20];
    unsigned char  table[LT20_SIZE];
    uint32_t       bitField;
    int            i, rc;

    bitField = BitPeek16( b );
    if ( bitField & 0x8000 ) return SZ_ERR_UNSUPPORTED;   /* audio block */
    if ( !( bitField & 0x4000 ) )
        memset( c->lengthtable, 0, sizeof( c->lengthtable ) );
    BitAdd( b, 2 );

    for ( i = 0; i < BC20; i++ )
        bitLength[i] = (unsigned char)BitGet( b, 4 );
    if ( b->overrun ) return SZ_ERR_DATA;
    (void)HmBuild( &c->BD, bitLength, BC20 );

    rc = RarReadLens( b, &c->BD, c->lengthtable, table, LT20_SIZE, 0 );
    if ( rc != SZ_OK ) return rc;

    (void)HmBuild( &c->LD, &table[0],           NC20 );
    (void)HmBuild( &c->DD, &table[NC20],        DC20 );
    (void)HmBuild( &c->RD, &table[NC20 + DC20], RC20 );
    memcpy( c->lengthtable, table, LT20_SIZE );
    return SZ_OK;
}

/* Push a distance onto the recent-distance ring and copy the match (UnRAR
 * CopyString20 semantics: every match updates LastDist/LastLength). */
static int Rar2Match( Rar2Ctx *c, int length, int distance, uint32_t endPos )
{
    int rc;

    c->lastoffset = distance;
    c->oldoffset[c->oldoffsetindex & 3] = distance;
    c->oldoffsetindex++;
    c->lastlength = length;

    rc = RarCopyMatch( &c->w, length, distance, endPos );
    if ( rc == SZ_OK && c->w.b.overrun ) rc = SZ_ERR_DATA;
    return rc;
}

int Rar2Decode2( Rar2Ctx *c, RarSink sink, void *user, uint32_t endPos )
{
    RBit    *b       = &c->w.b;
    RarWin  *w       = &c->w;
    uint32_t drainAt = 1;              /* see RarDecodeDone */
    int      rc      = SZ_OK;

    while ( w->pos < endPos )
    {
        int number, length, distance, bits, dn, ln;

        if ( w->pos - w->flushed >= drainAt )
        {
            rc = RarDrain( w, sink, user );
            if ( rc != SZ_OK ) return rc;
            drainAt = w->drainAt;
        }
        number = DecodeNumber( b, &c->LD );
        if ( b->overrun ) { rc = SZ_ERR_DATA; break; }

        if ( number < 256 )                              /* literal */
        {
            w->win[w->pos & w->wmask] = (uint8_t)number;
            w->pos++;
            continue;
        }
        if ( number > 269 )                              /* normal match */
        {
            length = LDecode[ number - 270 ] + 3;
            bits   = LBits[ number - 270 ];
            if ( bits ) length += (int)BitGet( b, bits );

            dn = DecodeNumber( b, &c->DD );
            if ( dn < 0 || dn >= DC20 ) { rc = SZ_ERR_DATA; break; }
            distance = (int)DDecode20[dn] + 1;
            bits = DBits20[dn];
            if ( bits ) distance += (int)BitGet( b, bits );
            if ( distance >= 0x2000 )
            {
                length++;
                if ( distance >= 0x40000L ) length++;
            }
            if ( ( rc = Rar2Match( c, length, distance, endPos ) ) != SZ_OK ) break;
            continue;
        }
        if ( number == 269 )                             /* new tables */
        {
            rc = Rar2ReadTables( c );
            if ( rc != SZ_OK ) break;
            continue;
        }
        if ( number == 256 )                             /* repeat last match */
        {
            if ( ( rc = Rar2Match( c, c->lastlength, c->lastoffset, endPos ) )
                 != SZ_OK ) break;
            continue;
        }
        if ( number < 261 )                              /* 257..260 old dist */
        {
            distance = c->oldoffset[ ( c->oldoffsetindex - (unsigned)( number - 256 ) ) & 3 ];
            ln = DecodeNumber( b, &c->RD );
            if ( ln < 0 || ln >= RC20 ) { rc = SZ_ERR_DATA; break; }
            length = LDecode[ln] + 2;
            bits = LBits[ln];
            if ( bits ) length += (int)BitGet( b, bits );
            if ( distance >= 0x101 )
            {
                length++;
                if ( distance >= 0x2000 )
                {
                    length++;
                    if ( distance >= 0x40000L ) length++;
                }
            }
            if ( ( rc = Rar2Match( c, length, distance, endPos ) ) != SZ_OK ) break;
            continue;
        }
        /* 261..268 short distance */
        distance = SDDecode[ number - 261 ] + 1;
        bits = SDBits[ number - 261 ];
        if ( bits ) distance += (int)BitGet( b, bits );
        if ( ( rc = Rar2Match( c, 2, distance, endPos ) ) != SZ_OK ) break;
    }
    return RarDecodeDone( w, sink, user, rc );
}

/* Push raw (stored) bytes through the window to the sink (solid stored
 * entries). */
int Rar2Feed( Rar2Ctx *c, RarSink sink, void *user, const uint8_t *data, uint32_t len )
{
    return RarWinFeed( &c->w, sink, user, data, len );
}


/*===========================================================================
 * RAR3  (unpack version 29/36)  -  UnRAR Unpack29 / ReadTables30 /
 * ReadEndOfBlock.  Same streaming ring-window contract as the RAR2 context;
 * tables / distance history / window position persist across solid files.
 *===========================================================================*/
struct Rar3Ctx {
    HmTree        LD, DD, LDD, RD, BD;     /* main/dist/lowdist/length/bit-len */
    uint16_t      ldSym[NC30], ddSym[DC30], lddSym[LDC30], rdSym[RC30];
    uint16_t      bdSym[BC30];
    uint16_t      ldFast[1 << RAR_FAST_LD], ddFast[1 << RAR_FAST_DD];
    uint16_t      lddFast[1 << RAR_FAST_LDD], rdFast[1 << RAR_FAST_RD];
    uint16_t      bdFast[1 << RAR_FAST_BD];
    unsigned char lengthtable[LT30_SIZE];
    int           oldoffset[4];
    int           lastlength;
    int           prevLowDist, lowDistRepCount;
    RarWin        w;
    int           tablesRead;            /* see Rar3EndOfFile below         */
    int           sawFileEnd;           /* trailer already consumed        */
};

Rar3Ctx *Rar3CreateSized( uint32_t winSize )
{
    Rar3Ctx *c;

    InitV3DistTables();
    c = (Rar3Ctx *)calloc( 1, sizeof( Rar3Ctx ) );
    if ( !c ) return NULL;
    if ( !RarWinOpen( &c->w, winSize ) ) { free( c ); return NULL; }
    RarTree( &c->LD,  c->ldSym,  c->ldFast,  RAR_FAST_LD );
    RarTree( &c->DD,  c->ddSym,  c->ddFast,  RAR_FAST_DD );
    RarTree( &c->LDD, c->lddSym, c->lddFast, RAR_FAST_LDD );
    RarTree( &c->RD,  c->rdSym,  c->rdFast,  RAR_FAST_RD );
    RarTree( &c->BD,  c->bdSym,  c->bdFast,  RAR_FAST_BD );
    return c;
}

void Rar3Free( Rar3Ctx *c ) { if ( c ) { free( c->w.win ); free( c ); } }

void Rar3SetInput( Rar3Ctx *c, const uint8_t *src, uint32_t srcLen )
{
    c->sawFileEnd = 0;                   /* a new member, a new trailer */
    RarWinInput( &c->w, src, srcLen );
}

/* UnRAR ReadTables30 (LZ path only; PPMd blocks are refused). */
int Rar3ReadTables( Rar3Ctx *c )
{
    RBit          *b = &c->w.b;
    unsigned char  bitLength[BC30];
    unsigned char  table[LT30_SIZE];
    uint32_t       bitField;
    int            i, rc;

    if ( b->bitPos ) { b->bitPos = 0; b->bytePos++; }     /* byte-align */

    bitField = BitPeek16( b );
    if ( bitField & 0x8000 ) return SZ_ERR_UNSUPPORTED;   /* PPMd block */

    c->prevLowDist = 0;
    c->lowDistRepCount = 0;
    if ( !( bitField & 0x4000 ) )
        memset( c->lengthtable, 0, sizeof( c->lengthtable ) );
    BitAdd( b, 2 );

    for ( i = 0; i < BC30; i++ )
    {
        int length = (int)BitGet( b, 4 );
        if ( length == 15 )
        {
            int zeroCount = (int)BitGet( b, 4 );
            if ( zeroCount == 0 )
                bitLength[i] = 15;
            else
            {
                for ( zeroCount += 2; zeroCount > 0 && i < BC30; zeroCount-- )
                    bitLength[i++] = 0;
                i--;
            }
        }
        else
            bitLength[i] = (unsigned char)length;
    }
    if ( b->overrun ) return SZ_ERR_DATA;
    (void)HmBuild( &c->BD, bitLength, BC30 );

    rc = RarReadLens( b, &c->BD, c->lengthtable, table, LT30_SIZE, 1 );
    if ( rc != SZ_OK ) return rc;

    (void)HmBuild( &c->LD,  &table[0],                   NC30 );
    (void)HmBuild( &c->DD,  &table[NC30],                DC30 );
    (void)HmBuild( &c->LDD, &table[NC30 + DC30],         LDC30 );
    (void)HmBuild( &c->RD,  &table[NC30 + DC30 + LDC30], RC30 );
    memcpy( c->lengthtable, table, LT30_SIZE );
    c->tablesRead = 1;
    return SZ_OK;
}

/* UnRAR InsertOldDist + CopyString for the v3 context: shift the recent
 * distance ring, record LastLength, then copy the match. */
static int Rar3Match( Rar3Ctx *c, int length, int distance, uint32_t endPos,
                      int insert )
{
    int rc;

    if ( insert )
    {
        c->oldoffset[3] = c->oldoffset[2];
        c->oldoffset[2] = c->oldoffset[1];
        c->oldoffset[1] = c->oldoffset[0];
        c->oldoffset[0] = distance;
    }
    c->lastlength = length;

    rc = RarCopyMatch( &c->w, length, distance, endPos );
    if ( rc == SZ_OK && c->w.b.overrun ) rc = SZ_ERR_DATA;
    return rc;
}

/* UnRAR ReadEndOfBlock (symbol 256): returns SZ_OK to continue decoding, a
 * positive "stop" sentinel at a new-file boundary, or an SZ_ERR_* code. */
#define RAR3_STOP 1

static int Rar3ReadEndOfBlock( Rar3Ctx *c )
{
    RBit    *b = &c->w.b;
    uint32_t bitField = BitPeek16( b );
    int      newTable, newFile = 0;

    if ( bitField & 0x8000 ) { newTable = 1; BitAdd( b, 1 ); }
    else { newFile = 1; newTable = ( bitField & 0x4000 ) != 0; BitAdd( b, 2 ); }

    /* This bit is the ONLY statement anywhere in the stream about whether
     * the next block - which, at a file boundary, is the start of the next
     * solid member - begins with a fresh set of tables.  UnRAR records it
     * in both branches, and so must we: see Rar3EndOfFile. */
    c->tablesRead = !newTable;

    if ( newFile ) { c->sawFileEnd = 1; return RAR3_STOP; }  /* file ends here */
    if ( !newTable ) return SZ_OK;
    return Rar3ReadTables( c );
}

int Rar3Decode2( Rar3Ctx *c, RarSink sink, void *user, uint32_t endPos )
{
    RBit    *b       = &c->w.b;
    RarWin  *w       = &c->w;
    uint32_t drainAt = 1;              /* see RarDecodeDone */
    int      rc      = SZ_OK;

    while ( w->pos < endPos )
    {
        int number, length, distance, bits, dn, ln, i;

        if ( w->pos - w->flushed >= drainAt )
        {
            rc = RarDrain( w, sink, user );
            if ( rc != SZ_OK ) return rc;
            drainAt = w->drainAt;
        }
        number = DecodeNumber( b, &c->LD );
        if ( b->overrun ) { rc = SZ_ERR_DATA; break; }

        if ( number < 256 )                              /* literal */
        {
            w->win[w->pos & w->wmask] = (uint8_t)number;
            w->pos++;
            continue;
        }
        if ( number >= 271 )                             /* normal match */
        {
            length = LDecode[ number - 271 ] + 3;
            bits   = LBits[ number - 271 ];
            if ( bits ) length += (int)BitGet( b, bits );

            dn = DecodeNumber( b, &c->DD );
            if ( dn < 0 || dn >= DC30 ) { rc = SZ_ERR_DATA; break; }
            distance = (int)DDecode30[dn] + 1;
            bits = DBits30[dn];
            if ( bits )
            {
                if ( dn > 9 )
                {
                    if ( bits > 4 )
                        distance += (int)( BitGet( b, bits - 4 ) << 4 );
                    if ( c->lowDistRepCount > 0 )
                    {
                        c->lowDistRepCount--;
                        distance += c->prevLowDist;
                    }
                    else
                    {
                        int lowDist = DecodeNumber( b, &c->LDD );
                        if ( lowDist == 16 )
                        {
                            c->lowDistRepCount = LOW_DIST_REP_COUNT - 1;
                            distance += c->prevLowDist;
                        }
                        else
                        {
                            distance += lowDist;
                            c->prevLowDist = lowDist;
                        }
                    }
                }
                else
                    distance += (int)BitGet( b, bits );
            }
            if ( distance >= 0x2000 )
            {
                length++;
                if ( distance >= 0x40000L ) length++;
            }
            if ( ( rc = Rar3Match( c, length, distance, endPos, 1 ) ) != SZ_OK )
                break;
            continue;
        }
        if ( number == 256 )                             /* end of block */
        {
            rc = Rar3ReadEndOfBlock( c );
            if ( rc == RAR3_STOP ) { rc = SZ_OK; break; }
            if ( rc != SZ_OK ) break;
            continue;
        }
        if ( number == 257 )                             /* filter/VM */
        { rc = SZ_ERR_UNSUPPORTED; break; }
        if ( number == 258 )                             /* repeat last match */
        {
            if ( c->lastlength != 0 &&
                 ( rc = Rar3Match( c, c->lastlength, c->oldoffset[0],
                                   endPos, 0 ) ) != SZ_OK )
                break;
            continue;
        }
        if ( number < 263 )                              /* 259..262 old dist */
        {
            int distNum = number - 259;
            distance = c->oldoffset[distNum];
            for ( i = distNum; i > 0; i-- )
                c->oldoffset[i] = c->oldoffset[i-1];
            c->oldoffset[0] = distance;

            ln = DecodeNumber( b, &c->RD );
            if ( ln < 0 || ln >= RC30 ) { rc = SZ_ERR_DATA; break; }
            length = LDecode[ln] + 2;
            bits = LBits[ln];
            if ( bits ) length += (int)BitGet( b, bits );
            if ( ( rc = Rar3Match( c, length, distance, endPos, 0 ) ) != SZ_OK )
                break;
            continue;
        }
        /* 263..270 short distance */
        distance = SDDecode[ number - 263 ] + 1;
        bits = SDBits[ number - 263 ];
        if ( bits ) distance += (int)BitGet( b, bits );
        if ( ( rc = Rar3Match( c, 2, distance, endPos, 1 ) ) != SZ_OK ) break;
    }
    return RarDecodeDone( w, sink, user, rc );
}

/* Consume the end-of-block trailer that closes a solid member's packed data,
 * and report whether the NEXT member starts with fresh tables.
 *
 * WHY THIS IS NEEDED.  A solid chain is one continuous LZ stream, but each
 * member is a separate byte range with its own bit stream, and the encoder
 * closes every member at a block boundary.  That closing block carries two
 * bits: "a new file starts here" and "the next block has new tables".  The
 * second one is what the next member needs, and Rar3Decode2 never sees it,
 * because it stops the instant the member's byte count is reached - one
 * symbol BEFORE the trailer.  UnRAR does see it, because its loop runs until
 * the member's packed INPUT is exhausted rather than until its output count
 * is met, so the trailer is decoded on the way out.
 *
 * Reading it here is the same thing done explicitly.  Getting it wrong is
 * silent: the next member decodes with the previous member's Huffman tables,
 * which is not a detectable error - it just produces the wrong bytes, and
 * fails later as a CRC mismatch or as a bogus symbol 257 reported as
 * SZ_ERR_UNSUPPORTED.
 *
 * Only unpack v3 works this way.  RAR2 has no such trailer: it signals new
 * tables inline with symbol 269, which Rar2Decode2 already handles, so the
 * v2 path needs nothing equivalent and must not be given one. */
void Rar3EndOfFile( Rar3Ctx *c )
{
    int number;
    if ( c->sawFileEnd ) return;             /* decode already ran into it */
    if ( c->w.b.overrun ) return;              /* nothing left to read it from */
    number = DecodeNumber( &c->w.b, &c->LD );
    if ( c->w.b.overrun ) return;
    if ( number == 256 ) (void)Rar3ReadEndOfBlock( c );
}

/* Does the next solid member begin with its own tables?  True before the
 * first member of a chain, because nothing has been read yet. */
int Rar3NeedTables( Rar3Ctx *c ) { return !c->tablesRead; }

int Rar3Feed( Rar3Ctx *c, RarSink sink, void *user, const uint8_t *data, uint32_t len )
{
    return RarWinFeed( &c->w, sink, user, data, len );
}

/*===========================================================================
 * Non-solid: one whole stream, RAR2 or RAR3, through a context of its own
 *===========================================================================*/
int RarDecodeTo( int v3, const uint8_t *src, uint32_t srcLen, uint32_t outLen,
                 uint32_t winSize, RarSink sink, void *user )
{
    int rc = SZ_ERR_MEMORY;

    if ( v3 )
    {
        Rar3Ctx *c = Rar3CreateSized( winSize );

        if ( c )
        {
            Rar3SetInput( c, src, srcLen );
            rc = Rar3ReadTables( c );
            if ( rc == SZ_OK ) rc = Rar3Decode2( c, sink, user, outLen );
            Rar3Free( c );
        }
    }
    else
    {
        Rar2Ctx *c = Rar2CreateSized( winSize );

        if ( c )
        {
            Rar2SetInput( c, src, srcLen );
            rc = Rar2ReadTables( c );
            if ( rc == SZ_OK ) rc = Rar2Decode2( c, sink, user, outLen );
            Rar2Free( c );
        }
    }
    return rc;
}

/* The same into a caller's buffer. */
int RarDecodeSized( int v3, const uint8_t *src, uint32_t srcLen, uint8_t *dst,
                    uint32_t dstLen, uint32_t winSize )
{
    RarBufSink buf;

    buf.buf = dst; buf.pos = 0; buf.cap = dstLen;
    return RarDecodeTo( v3, src, srcLen, dstLen, winSize, RarBufWrite, &buf );
}
