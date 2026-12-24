/*===========================================================================
 * LZXDEC.C  -  LZX decoder, in the form cabinets use it
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * Written fresh from the format's public description - Microsoft's [MS-PATCH]
 * specification documents LZX, and a cabinet's LZX is that minus the reset
 * interval and the reference data - with no code taken from another decoder.
 * See LZXDEC.H for how a cabinet feeds it.
 *
 * The bit stream is a sequence of 16-bit little-endian words, each read from
 * its most significant bit down.  Inside it:
 *
 *   folder start   1 bit: is E8 translation on?  If so, 32 bits of "file
 *                  size" that the translation uses as its range.
 *   block header   3 bits type, 24 bits uncompressed length, then per type:
 *     verbatim     the main tree's lengths in two runs (the 256 literals,
 *                  then the match headers) and the length tree's, each run
 *                  sent through its own 20-symbol pretree as DELTAS against
 *                  the previous block's lengths;
 *     aligned      eight 3-bit lengths for the aligned-offset tree, then as
 *                  verbatim;
 *     stored       padding to the next word, the three repeated offsets as
 *                  raw 32-bit values, then the bytes themselves.
 *
 * A main-tree symbol below 256 is a literal.  Above it, the low three bits
 * are the match length (7 means "and more, from the length tree") and the
 * rest is a position slot: slots 0-2 reuse one of the three recent offsets,
 * the rest carry their own, with extra bits read raw or, in an aligned
 * block, split between raw bits and the aligned tree.
 *===========================================================================*/

#include <stdlib.h>
#include <string.h>

#include "lzxdec.h"
#include "huffmsb.h"

#define LZX_NUM_CHARS       256
#define LZX_MIN_MATCH       2
#define LZX_PRIMARY_LENS    7
#define LZX_PRETREE_SYMS    20
#define LZX_ALIGNED_SYMS    8
#define LZX_LENGTH_SYMS     249
#define LZX_MAX_SLOTS       50
#define LZX_MAIN_MAX        ( LZX_NUM_CHARS + LZX_MAX_SLOTS * 8 )
#define LZX_MAXBITS         16

/* A run of zero lengths may overshoot the end of the range being read - the
 * format does not forbid it, and the only harm is to lengths past the end,
 * which the next range overwrites or nothing reads.  The length arrays have
 * this much room beyond their symbols so an overshoot lands somewhere. */
#define LZX_LEN_SLACK       64

#define LZX_BLOCK_VERBATIM  1
#define LZX_BLOCK_ALIGNED   2
#define LZX_BLOCK_STORED    3

#define LZX_MAIN_FAST       10
#define LZX_LENGTH_FAST     10
#define LZX_ALIGNED_FAST    7
#define LZX_PRE_FAST        6

struct LzxDec {
    uint8_t *window;
    uint32_t wsize, wmask;
    uint32_t wpos;                       /* next write position               */
    uint32_t total;                      /* bytes out since the folder began  */
    uint32_t framePos;                   /* where the current frame began     */
    uint32_t frames;                     /* frames finished                   */
    int      numSlots, mainSyms;

    uint32_t r0, r1, r2;                 /* the three repeated offsets        */
    int      headerDone;
    int32_t  e8Size;                     /* 0 = no E8 translation             */

    int      blockType;
    uint32_t blockLen, blockLeft;
    int      padPending;                 /* a stored block's pad byte is owed */

    uint8_t mainLen[LZX_MAIN_MAX + LZX_LEN_SLACK];
    uint8_t lengthLen[LZX_LENGTH_SYMS + LZX_LEN_SLACK];
    uint8_t alignedLen[LZX_ALIGNED_SYMS];

    HmTree   mainTree, lengthTree, alignedTree, preTree;
    uint16_t mainSym[LZX_MAIN_MAX],      mainFast[1 << LZX_MAIN_FAST];
    uint16_t lengthSym[LZX_LENGTH_SYMS], lengthFast[1 << LZX_LENGTH_FAST];
    uint16_t alignedSym[LZX_ALIGNED_SYMS], alignedFast[1 << LZX_ALIGNED_FAST];
    uint16_t preSym[LZX_PRETREE_SYMS],   preFast[1 << LZX_PRE_FAST];

    uint32_t slotBase[LZX_MAX_SLOTS];
    uint8_t  slotBits[LZX_MAX_SLOTS];
};

/*---- Bits ------------------------------------------------------------------ *
 * Running off the end of the frame's data supplies zero words rather than
 * failing at once, because every code is decoded with 16 bits of look-ahead.
 * Whether any made-up bit was CONSUMED is what LxOverran answers at the end.
 *--------------------------------------------------------------------------- */
typedef struct {
    const uint8_t *in;
    uint32_t       inLen, inPos;
    uint32_t       buf;                  /* the next bit is bit 31            */
    int            cnt;
    uint32_t       fake;                 /* zero bytes supplied past the end  */
} LxBits;

static void LxNeed( LxBits *br, int n )             /* n <= 17 */
{
    while ( br->cnt < n )
    {
        uint32_t word;

        if ( br->inPos + 2 <= br->inLen )
        {
            word = br->in[br->inPos] | ( (uint32_t)br->in[br->inPos + 1] << 8 );
            br->inPos += 2;
        }
        else if ( br->inPos < br->inLen )           /* an odd last byte */
        {
            word = br->in[br->inPos++];
            br->fake++;
        }
        else
        {
            word = 0;
            br->fake += 2;
        }
        br->buf |= word << ( 16 - br->cnt );
        br->cnt += 16;
    }
}

#define LX_PEEK( br, n )  ( (br)->buf >> ( 32 - (n) ) )

static void LxDrop( LxBits *br, int n )
{
    br->buf <<= n;
    br->cnt -= n;
}

static uint32_t LxGetBits( LxBits *br, int n )
{
    uint32_t val;

    if ( n == 0 ) return 0;
    LxNeed( br, n );
    val = LX_PEEK( br, n );
    LxDrop( br, n );
    return val;
}

static int LxOverran( const LxBits *br )
{
    return ( br->inPos + br->fake ) * 8 - (uint32_t)br->cnt > br->inLen * 8;
}

/* A stored block starts on the next word boundary, and LZX always spends 1 to
 * 16 bits getting there - never 0, so a stream already on a boundary skips a
 * whole word.  From then on the block is read as bytes. */
static int LxAlignStored( LxBits *br )
{
    int      pad  = ( br->cnt & 15 ) ? ( br->cnt & 15 ) : 16;
    uint32_t bits = ( br->inPos + br->fake ) * 8 - (uint32_t)br->cnt + (uint32_t)pad;

    br->buf   = 0;
    br->cnt   = 0;
    br->fake  = 0;
    br->inPos = bits / 8;
    return ( br->inPos <= br->inLen ) ? SZ_OK : SZ_ERR_DATA;
}

static uint32_t LxLe32( const uint8_t *ptr )
{
    return ptr[0] | ( (uint32_t)ptr[1] << 8 ) |
           ( (uint32_t)ptr[2] << 16 ) | ( (uint32_t)ptr[3] << 24 );
}

/*---- Huffman trees ---------------------------------------------------------
 * HUFFMSB.C builds them (over-subscribed length sets refused, incomplete ones
 * allowed: LZX's length tree is legitimately EMPTY in a block with no long
 * matches, and an unused bit pattern is caught when something decodes it).
 *--------------------------------------------------------------------------- */
static int LxDecode( LxBits *br, const HmTree *tree )
{
    unsigned entry;
    int      len, sym;

    LxNeed( br, LZX_MAXBITS );
    entry = HM_FAST( tree, br->buf );
    if ( entry )
    {
        LxDrop( br, HM_LEN( entry ) );
        return HM_SYM( entry );
    }
    sym = HmSlow( tree, br->buf, &len );
    if ( sym >= 0 ) LxDrop( br, len );
    return sym;
}

/* One range of tree lengths through a fresh pretree.  Each pretree symbol is
 * a DELTA against the length the same symbol had in the previous block:
 *   0-16  one length, (old - delta) mod 17
 *   17    4..19 zeroes
 *   18    20..51 zeroes
 *   19    4..5 copies of one delta-coded length, worked out once from the
 *         first position of the run */
static int LxReadLens( LzxDec *dec, LxBits *br, uint8_t *lens, int cap,
                       int first, int last )
{
    uint8_t pre[LZX_PRETREE_SYMS];
    int     i, pos, sym, run, val;

    for ( i = 0; i < LZX_PRETREE_SYMS; i++ )
        pre[i] = (uint8_t)LxGetBits( br, 4 );
    if ( HmBuild( &dec->preTree, pre, LZX_PRETREE_SYMS ) ) return SZ_ERR_DATA;

    pos = first;
    while ( pos < last )
    {
        sym = LxDecode( br, &dec->preTree );
        if ( sym < 0 || br->fake > 8 ) return SZ_ERR_DATA;

        if ( sym == 17 || sym == 18 )
        {
            run = ( sym == 17 ) ? 4 + (int)LxGetBits( br, 4 )
                                : 20 + (int)LxGetBits( br, 5 );
            if ( pos + run > cap ) return SZ_ERR_DATA;
            while ( run-- ) lens[pos++] = 0;
        }
        else if ( sym == 19 )
        {
            run = 4 + (int)LxGetBits( br, 1 );
            sym = LxDecode( br, &dec->preTree );
            if ( sym < 0 || sym > 16 ) return SZ_ERR_DATA;
            val = lens[pos] - sym;
            if ( val < 0 ) val += 17;
            if ( pos + run > cap ) return SZ_ERR_DATA;
            while ( run-- ) lens[pos++] = (uint8_t)val;
        }
        else
        {
            val = lens[pos] - sym;
            if ( val < 0 ) val += 17;
            lens[pos++] = (uint8_t)val;
        }
    }
    return SZ_OK;
}

static int LxBlockHeader( LzxDec *dec, LxBits *br )
{
    uint32_t hi, lo;
    int      i, rc;

    dec->blockType = (int)LxGetBits( br, 3 );
    hi = LxGetBits( br, 16 );
    lo = LxGetBits( br, 8 );
    dec->blockLen  = ( hi << 8 ) | lo;
    dec->blockLeft = dec->blockLen;

    switch ( dec->blockType )
    {
    case LZX_BLOCK_ALIGNED:
        for ( i = 0; i < LZX_ALIGNED_SYMS; i++ )
            dec->alignedLen[i] = (uint8_t)LxGetBits( br, 3 );
        if ( HmBuild( &dec->alignedTree, dec->alignedLen, LZX_ALIGNED_SYMS ) )
            return SZ_ERR_DATA;
        /* and the rest is a verbatim block's header */

    case LZX_BLOCK_VERBATIM:
        rc = LxReadLens( dec, br, dec->mainLen, (int)sizeof( dec->mainLen ),
                         0, LZX_NUM_CHARS );
        if ( rc == SZ_OK )
            rc = LxReadLens( dec, br, dec->mainLen, (int)sizeof( dec->mainLen ),
                             LZX_NUM_CHARS, dec->mainSyms );
        if ( rc == SZ_OK &&
             HmBuild( &dec->mainTree, dec->mainLen, dec->mainSyms ) )
            rc = SZ_ERR_DATA;
        if ( rc == SZ_OK )
            rc = LxReadLens( dec, br, dec->lengthLen,
                             (int)sizeof( dec->lengthLen ),
                             0, LZX_LENGTH_SYMS );
        if ( rc == SZ_OK &&
             HmBuild( &dec->lengthTree, dec->lengthLen, LZX_LENGTH_SYMS ) )
            rc = SZ_ERR_DATA;
        return rc;

    case LZX_BLOCK_STORED:
        if ( LxAlignStored( br ) != SZ_OK ) return SZ_ERR_DATA;
        if ( br->inLen - br->inPos < 12 ) return SZ_ERR_DATA;
        dec->r0 = LxLe32( br->in + br->inPos );
        dec->r1 = LxLe32( br->in + br->inPos + 4 );
        dec->r2 = LxLe32( br->in + br->inPos + 8 );
        br->inPos += 12;
        return SZ_OK;

    default:
        return SZ_ERR_DATA;
    }
}

/*---- Block bodies ----------------------------------------------------------
 * Both decode exactly 'run' bytes.  A match that would run past that crosses
 * the end of the block or of the frame, which no LZX stream does.
 *--------------------------------------------------------------------------- */
static int LxStored( LzxDec *dec, LxBits *br, uint32_t run )
{
    uint32_t first;

    if ( br->inPos > br->inLen || br->inLen - br->inPos < run )
        return SZ_ERR_DATA;
    /* Up to the window's end, then on from its start: a run is at most a
     * frame, and the window at least one, so it wraps once at most. */
    first = dec->wsize - dec->wpos;
    if ( first > run ) first = run;
    memcpy( dec->window + dec->wpos, br->in + br->inPos, first );
    memcpy( dec->window, br->in + br->inPos + first, run - first );
    br->inPos  += run;
    dec->wpos   = ( dec->wpos + run ) & dec->wmask;
    dec->total += run;
    return SZ_OK;
}

/* The write position and the count are kept in locals for the run and stored
 * back on the way out, whichever way that is. */
static int LxCompressed( LzxDec *dec, LxBits *br, uint32_t run )
{
    uint8_t *win   = dec->window;
    uint32_t mask  = dec->wmask;
    uint32_t wpos  = dec->wpos;
    uint32_t total = dec->total;
    int      rc    = SZ_OK;

    while ( run > 0 )
    {
        int      sym = LxDecode( br, &dec->mainTree );
        uint32_t len, offset, slot, src, left;

        if ( sym < 0 || br->fake > 8 ) { rc = SZ_ERR_DATA; break; }

        if ( sym < LZX_NUM_CHARS )
        {
            win[wpos] = (uint8_t)sym;
            wpos = ( wpos + 1 ) & mask;
            total++;
            run--;
            continue;
        }

        sym -= LZX_NUM_CHARS;
        len = (uint32_t)( sym & LZX_PRIMARY_LENS );
        if ( len == LZX_PRIMARY_LENS )
        {
            int more = LxDecode( br, &dec->lengthTree );

            if ( more < 0 ) { rc = SZ_ERR_DATA; break; }
            len += (uint32_t)more;
        }
        len += LZX_MIN_MATCH;

        slot = (uint32_t)sym >> 3;
        if ( slot > 2 )
        {
            uint32_t extra = dec->slotBits[slot];

            offset = dec->slotBase[slot] - 2;
            if ( dec->blockType == LZX_BLOCK_ALIGNED && extra >= 3 )
            {
                int aligned;

                offset += LxGetBits( br, (int)extra - 3 ) << 3;
                aligned = LxDecode( br, &dec->alignedTree );
                if ( aligned < 0 ) { rc = SZ_ERR_DATA; break; }
                offset += (uint32_t)aligned;
            }
            else
                offset += LxGetBits( br, (int)extra );

            dec->r2 = dec->r1;
            dec->r1 = dec->r0;
            dec->r0 = offset;
        }
        else if ( slot == 0 )
            offset = dec->r0;
        else if ( slot == 1 )
        {
            offset  = dec->r1;
            dec->r1 = dec->r0;
            dec->r0 = offset;
        }
        else
        {
            offset  = dec->r2;
            dec->r2 = dec->r0;
            dec->r0 = offset;
        }

        if ( len > run ) { rc = SZ_ERR_DATA; break; }
        if ( offset == 0 || offset > total || offset > dec->wsize )
        {
            rc = SZ_ERR_DATA;
            break;
        }

        src  = ( wpos - offset ) & mask;
        left = len;
        if ( wpos + len <= dec->wsize && src + len <= dec->wsize )
        {
            /* Neither end reaches the window's end: no masking.  Forward, a
             * byte at a time, since an offset under the length means the
             * match repeats what it has just written. */
            uint8_t       *to   = win + wpos;
            const uint8_t *from = win + src;

            while ( left-- )
            {
                *to++ = *from++;
            }
            wpos = ( wpos + len ) & mask;
        }
        else
        {
            while ( left-- )
            {
                win[wpos] = win[src];
                src  = ( src + 1 ) & mask;
                wpos = ( wpos + 1 ) & mask;
            }
        }
        total += len;
        run   -= len;
    }
    dec->wpos  = wpos;
    dec->total = total;
    return rc;
}

/*---- E8 translation --------------------------------------------------------
 * The compressor rewrote the 32-bit target of every E8 byte (an x86 CALL, or
 * anything that looks like one) from relative to absolute, so that calls to
 * the same function compress as the same bytes.  This undoes it on the
 * frame's OUTPUT copy only: the window must keep what was really decoded,
 * because later matches refer to that.  The last ten bytes of a frame are
 * never translated, and nothing is after the first 32768 frames (1 GB).
 *--------------------------------------------------------------------------- */
static void LxUndoE8( uint8_t *data, uint32_t len, uint32_t framePos, int32_t fileSize )
{
    uint8_t *ptr = data;
    uint8_t *end = data + len - 10;
    int32_t cur = (int32_t)framePos;

    while ( ptr < end )
    {
        int32_t absolute, rel;

        if ( *ptr++ != 0xE8 )
        {
            cur++;
            continue;
        }
        absolute = (int32_t)LxLe32( ptr );
        if ( absolute >= -cur && absolute < fileSize )
        {
            rel = ( absolute >= 0 ) ? absolute - cur : absolute + fileSize;
            ptr[0] = (uint8_t)rel;
            ptr[1] = (uint8_t)( rel >> 8 );
            ptr[2] = (uint8_t)( rel >> 16 );
            ptr[3] = (uint8_t)( rel >> 24 );
        }
        ptr += 4;
        cur += 5;
    }
}

/*---- Public ----------------------------------------------------------------*/
int LzxCreate( int windowBits, LzxDec **out )
{
    /* Position slots per window size, 2^15 .. 2^21. */
    static const int slotsFor[7] = { 30, 32, 34, 36, 38, 42, 50 };
    LzxDec *dec;
    int     slot;

    *out = NULL;
    if ( windowBits < LZX_MIN_WINDOW || windowBits > LZX_MAX_WINDOW )
        return SZ_ERR_UNSUPPORTED;

    dec = (LzxDec *)calloc( 1, sizeof( LzxDec ) );
    if ( !dec ) return SZ_ERR_MEMORY;
    dec->wsize  = 1UL << windowBits;
    dec->wmask  = dec->wsize - 1;
    /* Not cleared: a match may reach back no further than what the folder
     * has produced (LxCompressed), so no byte is read before it is written. */
    dec->window = (uint8_t *)malloc( dec->wsize );
    if ( !dec->window )
    {
        free( dec );
        return SZ_ERR_MEMORY;
    }

    dec->numSlots = slotsFor[windowBits - LZX_MIN_WINDOW];
    dec->mainSyms = LZX_NUM_CHARS + dec->numSlots * 8;
    dec->r0 = dec->r1 = dec->r2 = 1;

    /* Extra bits per slot: 0,0,0,0,1,1,2,2,3,3 ... rising every second slot
     * and stopping at 17; each slot's base is the last one's plus its span. */
    for ( slot = 0; slot < LZX_MAX_SLOTS; slot++ )
    {
        int bits = ( slot < 4 ) ? 0 : ( slot - 2 ) >> 1;

        dec->slotBits[slot] = (uint8_t)( ( bits > 17 ) ? 17 : bits );
        dec->slotBase[slot] = ( slot == 0 ) ? 0
                         : dec->slotBase[slot - 1] + ( 1UL << dec->slotBits[slot - 1] );
    }

    dec->mainTree.symbol    = dec->mainSym;
    dec->mainTree.fast      = dec->mainFast;
    dec->mainTree.fastBits  = LZX_MAIN_FAST;
    dec->lengthTree.symbol  = dec->lengthSym;
    dec->lengthTree.fast    = dec->lengthFast;
    dec->lengthTree.fastBits = LZX_LENGTH_FAST;
    dec->alignedTree.symbol = dec->alignedSym;
    dec->alignedTree.fast   = dec->alignedFast;
    dec->alignedTree.fastBits = LZX_ALIGNED_FAST;
    dec->preTree.symbol     = dec->preSym;
    dec->preTree.fast       = dec->preFast;
    dec->preTree.fastBits   = LZX_PRE_FAST;

    *out = dec;
    return SZ_OK;
}

void LzxFree( LzxDec *dec )
{
    if ( !dec ) return;
    if ( dec->window ) free( dec->window );
    free( dec );
}

int LzxDecodeFrame( LzxDec *dec, const uint8_t *in, uint32_t inLen,
                    uint8_t *out, uint32_t outLen )
{
    LxBits   br;
    uint32_t frameStart = dec->wpos;
    uint32_t done       = 0;
    int      rc;

    if ( outLen > LZX_FRAME_SIZE ) return SZ_ERR_DATA;

    br.in    = in;
    br.inLen = inLen;
    br.inPos = 0;
    br.buf   = 0;
    br.cnt   = 0;
    br.fake  = 0;

    /* The pad byte an odd-length stored block ended the previous frame with,
     * when that frame's data ran out before it. */
    if ( dec->padPending )
    {
        if ( inLen == 0 ) return SZ_ERR_DATA;
        br.inPos = 1;
        dec->padPending = 0;
    }

    if ( !dec->headerDone )
    {
        if ( LxGetBits( &br, 1 ) )
        {
            uint32_t hi = LxGetBits( &br, 16 );
            uint32_t lo = LxGetBits( &br, 16 );

            dec->e8Size = (int32_t)( ( hi << 16 ) | lo );
        }
        dec->headerDone = 1;
    }

    while ( done < outLen )
    {
        uint32_t run;

        if ( dec->blockLeft == 0 )
        {
            rc = LxBlockHeader( dec, &br );
            if ( rc != SZ_OK ) return rc;
            if ( br.fake > 8 ) return SZ_ERR_DATA;
            continue;                     /* an empty block is legal */
        }

        run = dec->blockLeft;
        if ( run > outLen - done ) run = outLen - done;

        rc = ( dec->blockType == LZX_BLOCK_STORED )
           ? LxStored( dec, &br, run )
           : LxCompressed( dec, &br, run );
        if ( rc != SZ_OK ) return rc;

        dec->blockLeft -= run;
        done           += run;

        /* An odd-length stored block is followed by a pad byte that keeps the
         * stream on a word boundary.  It is the next byte of this frame's data
         * when there is one, and the first byte of the next frame's when not. */
        if ( dec->blockType == LZX_BLOCK_STORED && dec->blockLeft == 0 &&
             ( dec->blockLen & 1 ) )
        {
            if ( br.inPos < br.inLen ) br.inPos++;
            else                       dec->padPending = 1;
        }
    }

    if ( LxOverran( &br ) ) return SZ_ERR_DATA;

    /* Out of the window, which the frame may have wrapped around. */
    {
        uint32_t first = dec->wsize - frameStart;

        if ( first >= outLen )
            memcpy( out, dec->window + frameStart, outLen );
        else
        {
            memcpy( out, dec->window + frameStart, first );
            memcpy( out + first, dec->window, outLen - first );
        }
    }

    if ( dec->e8Size && outLen > 10 && dec->frames < 32768UL )
        LxUndoE8( out, outLen, dec->framePos, dec->e8Size );

    dec->framePos += outLen;
    dec->frames++;
    return SZ_OK;
}

uint32_t LzxMemNeeded( int windowBits )
{
    if ( windowBits < LZX_MIN_WINDOW ) windowBits = LZX_MIN_WINDOW;
    if ( windowBits > LZX_MAX_WINDOW ) windowBits = LZX_MAX_WINDOW;
    return (uint32_t)sizeof( LzxDec ) + ( 1UL << windowBits );
}
