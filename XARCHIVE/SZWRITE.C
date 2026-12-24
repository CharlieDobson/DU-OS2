/*===========================================================================
 * SZWRITE.C  -  Writing a solid .7z
 * Target: MSVC 2.2  Win32s
 *
 * The layout is the one 7-Zip writes, checked field by field against an
 * archive it made (7-Zip 26.02, -mhc=off): a 32-byte start header pointing
 * at a header written last, the packed streams between them, and in the
 * header one FOLDER per coded stream.
 *
 * FOUR KINDS OF FOLDER, chosen per file by CompSniff:
 *
 *   LZMA2         everything that compresses.  Solid: the files run into
 *                 one another in a single stream, sorted by extension and
 *                 then by name so that similar files sit together and a
 *                 match can reach back into the last one.  LZMA2 rather
 *                 than plain LZMA because 7-Zip has used it by default
 *                 since 9.x, and because a stretch that will not compress -
 *                 something the sniff missed - goes in as stored chunks
 *                 instead of growing.
 *   BCJ2 + LZMA2  x86 executables.  Each CALL and JMP target is cut out of
 *                 the code into a side stream of its own as an absolute
 *                 address, so the code compresses without them and the
 *                 same call made from two places becomes the same bytes in
 *                 the side stream.  Four coders and four packed streams, in
 *                 7-Zip's own order.  An executables folder past
 *                 SZW_BCJ2_MAX gets the older BCJ filter instead (one
 *                 coder, in place), since BCJ2's side streams are held in
 *                 memory until the main pass is over.
 *   Delta + LZMA2 sampled data - PCM sound, true-colour pictures - where
 *                 each byte goes in as its difference from the byte one
 *                 frame back.  One folder per frame size.
 *   Copy          files that are already compressed.  Squeezing a JPEG
 *                 again costs time and comes out a little bigger.
 *
 * A folder is closed and the next of its kind begun at 1 GB, the largest
 * XArchive's extractor will take (SZ_MAX_UNPACK_SIZE).
 *
 * THE DICTIONARY decides both how well a big solid archive compresses and
 * how much memory anyone will need to extract it.  It is the largest power
 * of two whose ENCODER fits in this machine's measured budget (about 11.5
 * bytes per dictionary byte - LzmaEncMemNeeded), no larger than the folder's
 * data, no larger than 64 MB (7-Zip's own ultra setting), no smaller than
 * 64 KB.  On Win32 and OS/2 the budget is also held under the physical
 * memory free, since a paged match finder runs at the speed of the disk.
 *
 * NAMES are UTF-16 with '/' between folders, as 7-Zip stores them.
 * Attributes and modification times go in for every entry; folders come
 * first, then empty files, then the files with data, in folder order.
 *
 * THE HEADER is itself compressed when that makes it smaller (it always
 * does past a few dozen names) - with plain LZMA, as 7-Zip does its own.
 *===========================================================================*/

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arccompi.h"
#include "lzmaenc.h"
#include "platform.h"
#include "crc32.h"
#include "aes.h"       /* AES-256-CBC, for deleting from an encrypted 7z */

#define SZW_MAX_FOLDERS       64
#define SZW_DICT_MIN          ( (uint32_t)1 << 16 )
#define SZW_DICT_MAX          ( (uint32_t)1 << 26 )
#define SZW_BCJ_BUF           65536U
#define SZW_BCJ2_MAX          ( (uint32_t)64 << 20 )  /* BCJ2 up to here    */
#define SZW_SIDE_DICT_MAX     ( (uint32_t)1 << 20 )   /* CALL/JUMP streams  */

typedef struct {
    int      kind;            /* CK_DATA, CK_EXE, CK_PACKED or CK_DELTA      */
    uint32_t first, count;    /* range of j->order-style indices in 'files'  */
    uint32_t planned;         /* bytes the scan said                         */
    uint32_t packSize;        /* the main packed stream                      */
    uint32_t unpackSize;      /* bytes of file data in the folder            */
    uint32_t dictSize;
    uint32_t numSubs;         /* files that came out with data               */
    uint8_t  lzProp;          /* LZMA2's property byte                       */
    unsigned delta;           /* CK_DELTA: the frame size                    */

    /* BCJ2: three more packed streams follow the main one, in this order. */
    int      bcj2;
    uint32_t mainLen;           /* the main stream, before LZMA2             */
    uint32_t rcSize;            /* the range-coded bits, written raw         */
    uint32_t callLen, callPack; /* CALL targets, before and after LZMA       */
    uint32_t jumpLen, jumpPack; /* JUMP targets                              */
    uint8_t  callProps[5];
    uint8_t  jumpProps[5];
} SzwFolder;

/*===========================================================================
 * A growable byte buffer, for building the header
 *===========================================================================*/
void HPut( HBuf *h, const void *data, uint32_t n )
{
    if ( h->failed ) return;
    if ( h->len + n > h->cap )
    {
        uint32_t cap = ( h->cap ? h->cap * 2 : 4096 );
        uint8_t *np;
        while ( cap < h->len + n ) cap *= 2;
        np = (uint8_t *)realloc( h->p, cap );
        if ( !np ) { h->failed = 1; return; }
        h->p = np;
        h->cap = cap;
    }
    memcpy( h->p + h->len, data, n );
    h->len += n;
}

void HByte( HBuf *h, uint8_t b ) { HPut( h, &b, 1 ); }

void HUInt32( HBuf *h, uint32_t v )
{
    uint8_t b[4];
    b[0] = (uint8_t)v; b[1] = (uint8_t)( v >> 8 ); b[2] = (uint8_t)( v >> 16 ); b[3] = (uint8_t)( v >> 24 );
    HPut( h, b, 4 );
}

/* 7z's variable-length number: the leading 1 bits of the first byte say how
 * many little-endian bytes follow. */
void HNum( HBuf *h, uint32_t v )
{
    if ( v < 0x80UL )             HByte( h, (uint8_t)v );
    else if ( v < 0x4000UL )
    {
        HByte( h, (uint8_t)( 0x80 | ( v >> 8 ) ) );
        HByte( h, (uint8_t)v );
    }
    else if ( v < 0x200000UL )
    {
        HByte( h, (uint8_t)( 0xC0 | ( v >> 16 ) ) );
        HByte( h, (uint8_t)v );
        HByte( h, (uint8_t)( v >> 8 ) );
    }
    else if ( v < 0x10000000UL )
    {
        HByte( h, (uint8_t)( 0xE0 | ( v >> 24 ) ) );
        HByte( h, (uint8_t)v );
        HByte( h, (uint8_t)( v >> 8 ) );
        HByte( h, (uint8_t)( v >> 16 ) );
    }
    else
    {
        HByte( h, 0xF0 );
        HUInt32( h, v );
    }
}

/* A bit vector, most significant bit first. */
void HBits( HBuf *h, const uint8_t *bits, uint32_t n )
{
    uint8_t  cur = 0;
    unsigned i;
    for ( i = 0; i < n; i++ )
    {
        if ( bits[i] ) cur |= (uint8_t)( 0x80 >> ( i & 7 ) );
        if ( ( i & 7 ) == 7 ) { HByte( h, cur ); cur = 0; }
    }
    if ( n & 7 ) HByte( h, cur );
}

/*===========================================================================
 * BCJ x86, both ways
 *
 * Igor Pavlov's public-domain x86 filter; 'encoding' picks the sign of the
 * address change, the one difference between the two.  SZARC.C decodes
 * with it.  Returns how many of the bytes are FINISHED; the last few are
 * kept back until the bytes after them arrive, and when the input ends they
 * go out unconverted, as the decoder expects.
 *
 * The history is aged by the bytes skipped at the end of a call, as it
 * would have been had the scan gone on into the next: the caller hands
 * those bytes back at the head of the next buffer, and the scan there
 * measures its distance from THEM.  Leaving the mask as it was decoded
 * wrongly whenever an E8/E9 sat in the carried tail - rare at 32 KB a call,
 * but measured: 3 to 36 wrong bytes per DLL at 517- and 4099-byte calls
 * (2026-10-06, DU32's TOOLS\BCJTEST.C).
 *===========================================================================*/
#define Test86MSByte( b )  ( ( ( (b) + 1 ) & 0xFE ) == 0 )

uint32_t BcjX86Convert( BcjX86 *b, uint8_t *data, uint32_t size, int encoding )
{
    uint32_t pos = 0, mask = b->mask, lim;
    const uint32_t ip = 5;

    if ( size < 5 ) return 0;
    lim = size - 4;
    for ( ;; )
    {
        unsigned p;
        for ( p = pos; p < lim; p++ )
            if ( ( data[p] & 0xFE ) == 0xE8 ) break;
        {
            uint32_t d = p - pos;
            pos = p;
            if ( p >= lim )
            {
                mask = ( d > 2 ) ? 0 : mask >> (unsigned)d;
                break;
            }
            if ( d > 2 )
                mask = 0;
            else
            {
                mask >>= (unsigned)d;
                if ( mask != 0 && ( mask > 4 || mask == 3 ||
                                    Test86MSByte( data[pos + ( mask >> 1 ) + 1] ) ) )
                {
                    mask = ( mask >> 1 ) | 4;
                    pos++;
                    continue;
                }
            }
        }
        if ( Test86MSByte( data[pos + 4] ) )
        {
            uint32_t v = ( (uint32_t)data[pos + 4] << 24 ) | ( (uint32_t)data[pos + 3] << 16 ) |
                       ( (uint32_t)data[pos + 2] << 8 ) | (uint32_t)data[pos + 1];
            uint32_t cur = ip + b->base + pos;
            if ( encoding ) v += cur; else v -= cur;
            if ( mask != 0 )
            {
                unsigned sh = ( mask & 6 ) << 2;
                if ( Test86MSByte( (uint8_t)( v >> sh ) ) )
                {
                    v ^= ( ( (uint32_t)0x100 << sh ) - 1 );
                    if ( encoding ) v += cur; else v -= cur;
                }
                mask = 0;
            }
            data[pos + 1] = (uint8_t)v;
            data[pos + 2] = (uint8_t)( v >> 8 );
            data[pos + 3] = (uint8_t)( v >> 16 );
            data[pos + 4] = (uint8_t)( 0 - ( ( v >> 24 ) & 1 ) );
            pos += 5;
        }
        else
        {
            mask = ( mask >> 1 ) | 4;
            pos++;
        }
    }
    b->mask = mask;
    b->base += pos;
    return pos;
}

/*===========================================================================
 * BCJ2, encoding
 *
 * The mirror of SZARC.C's BCJ2 stage.  The code goes out as four streams:
 * the bytes with every converted branch target cut out (MAIN, which LZMA2
 * then codes as the folder's stream), the targets of E8 CALLs and of E9 and
 * 0F 8x jumps as absolute big-endian addresses (CALL and JUMP, each
 * LZMA-coded once the main pass is over), and one range-coded bit per
 * branch opcode saying whether its target was cut out (RC, written raw).
 * A target is cut out when the top byte of its displacement is 00 or FF -
 * within 16 MB either way, the BCJ filter's own test, and what 7-Zip's
 * encoder does for a file under 16 MB.
 *
 * Positions are counted from the start of the folder's stream, files run
 * together, exactly as the decoder counts what it emits; an opcode's
 * absolute target is its displacement plus the address just past the
 * operand.  The bit for an opcode in the last four bytes of the stream,
 * which cannot own an operand, is coded as 0, as the decoder expects one
 * bit for every opcode it meets.
 *
 * The range coder is LZMAENC.C's (LzmaRcStart, LzmaRcBit, LzmaRcEnd).  Its
 * first byte is the zero every LZMA stream starts with, and the decoder
 * skips it.
 *===========================================================================*/
#define SZW_RC_BUF        512    /* the range coder's bytes, a block at a time */

#define Bcj2IsJ( b0, b1 ) ( ( ( (b1) & 0xFE ) == 0xE8 ) || \
                            ( (b0) == 0x0F && ( (b1) & 0xF0 ) == 0x80 ) )

/* The range coder's bytes go into the RC stream's buffer. */
static int Bcj2RcWrite( void *user, const uint8_t *data, uint32_t len )
{
    HBuf *h = (HBuf *)user;

    HPut( h, data, len );
    return !h->failed;
}

typedef struct {
    uint8_t *in;              /* raw bytes waiting, SZW_BCJ_BUF              */
    uint32_t inHave, inPos;
    int      inEof;
    uint32_t nowPos;          /* stream offset of in[0]                      */
    uint8_t  prevByte;
    uint8_t *out;             /* main-stream bytes ready, SZW_BCJ_BUF        */
    uint32_t outN, outPos;
    HBuf     call, jump, rcOut;
    LzmaRangeEnc rc;
    uint8_t  rcBuf[SZW_RC_BUF];
    uint16_t probs[2 + 256];  /* Jcc, E9, then E8 by the byte before it      */
} Bcj2Enc;

static Bcj2Enc *Bcj2EncCreate( void )
{
    Bcj2Enc *b = (Bcj2Enc *)calloc( 1, sizeof( Bcj2Enc ) );
    int      i;

    if ( !b ) return 0;
    b->in  = (uint8_t *)malloc( SZW_BCJ_BUF );
    b->out = (uint8_t *)malloc( SZW_BCJ_BUF );
    if ( !b->in || !b->out )
    {
        free( b->in );
        free( b->out );
        free( b );
        return 0;
    }
    for ( i = 0; i < 2 + 256; i++ ) b->probs[i] = 1024;
    LzmaRcStart( &b->rc, b->rcBuf, SZW_RC_BUF, Bcj2RcWrite, &b->rcOut );
    return b;
}

static void Bcj2EncFree( Bcj2Enc *b )
{
    if ( !b ) return;
    free( b->in );
    free( b->out );
    free( b->call.p );
    free( b->jump.p );
    free( b->rcOut.p );
    free( b );
}

/* Turn what is waiting in 'in' into main-stream bytes in 'out', stopping at
 * an opcode whose operand has not all arrived yet (unless the input is at
 * its end, when the opcode goes out unconverted with a 0 bit). */
static void Bcj2Process( Bcj2Enc *b )
{
    while ( b->inPos < b->inHave && b->outN < SZW_BCJ_BUF )
    {
        uint8_t  c = b->in[b->inPos];
        unsigned idx;

        if ( !Bcj2IsJ( b->prevByte, c ) )
        {
            b->out[b->outN++] = c;
            b->prevByte = c;
            b->inPos++;
            continue;
        }
        if ( b->inHave - b->inPos < 5 && !b->inEof ) break;

        idx = ( c == 0xE8 ) ? 2 + (unsigned)b->prevByte : ( c == 0xE9 ) ? 1 : 0;
        b->out[b->outN++] = c;
        if ( b->inHave - b->inPos >= 5 )
        {
            const uint8_t *p = b->in + b->inPos + 1;
            uint8_t nextByte = p[3];
            if ( Test86MSByte( nextByte ) )
            {
                uint32_t src  = (uint32_t)p[0] | ( (uint32_t)p[1] << 8 ) |
                              ( (uint32_t)p[2] << 16 ) | ( (uint32_t)p[3] << 24 );
                uint32_t dest = b->nowPos + b->inPos + 5 + src;
                HBuf    *s    = ( c == 0xE8 ) ? &b->call : &b->jump;

                LzmaRcBit( &b->rc, &b->probs[idx], 1 );
                HByte( s, (uint8_t)( dest >> 24 ) );
                HByte( s, (uint8_t)( dest >> 16 ) );
                HByte( s, (uint8_t)( dest >> 8 ) );
                HByte( s, (uint8_t)dest );
                b->prevByte = nextByte;
                b->inPos += 5;
                continue;
            }
        }
        LzmaRcBit( &b->rc, &b->probs[idx], 0 );
        b->prevByte = c;
        b->inPos++;
    }
}

/*===========================================================================
 * Reading a folder's files as one stream
 *===========================================================================*/
typedef struct {
    ArcCompJob *j;
    uint32_t   *files;        /* entry indices, in folder order              */
    uint32_t    count;
    uint32_t    next;         /* the next one to open                        */
    uint32_t    overall;      /* index of files[0] in the progress count     */
    FILE       *fp;
    CompEntry  *cur;
    uint32_t    crc;
    int         readError;

    uint32_t    rawIn;        /* file bytes read, whatever a stage made of them */

    /* BCJ stage, when this is a large executables folder, or Delta, when
     * it is sampled data: RawRead through the filter */
    SzwFilterIn fin;

    /* BCJ2 stage, when this is an executables folder up to SZW_BCJ2_MAX */
    Bcj2Enc    *b2;
} FolderReader;

static void FinishFile( FolderReader *r )
{
    if ( !r->fp ) return;
    fclose( r->fp );
    r->fp = 0;
    r->cur->crc = Crc32Done( r->crc );
    r->cur->state = CS_DONE;
    r->j->inBytes += r->cur->realSize;
}

/* Raw file bytes, the files one after another.  'user' is the FolderReader. */
static uint32_t RawRead( void *user, uint8_t *buf, uint32_t len )
{
    FolderReader *r = (FolderReader *)user;
    ArcCompJob   *j = r->j;

    for ( ;; )
    {
        size_t n;

        if ( !r->fp )
        {
            CompEntry *e;
            if ( r->next >= r->count || r->readError || j->cancelled ) return 0;
            e = &j->ents[ r->files[r->next] ];
            CompProgress( j, (int)( r->overall + r->next ), (int)j->nOrder,
                          CompStoredName( j, e ) );
            r->next++;
            r->fp = CompOpenSource( j, e );
            if ( !r->fp ) continue;              /* skipped, and counted     */
            r->cur = e;
            r->crc = Crc32Init();
            e->realSize = 0;
        }

        n = fread( buf, 1, len, r->fp );
        if ( n > 0 )
        {
            r->crc = Crc32Update( r->crc, buf, (uint32_t)n );
            r->cur->realSize += (uint32_t)n;
            r->rawIn += (uint32_t)n;
            j->doneBytes += (uint32_t)n;
            return (uint32_t)n;
        }
        if ( ferror( r->fp ) )
        {
            char path[SZ_MAX_NAME * 2];
            CompSourcePath( j, r->cur, path, sizeof( path ) );
            CompSetProblem( j, path );
            r->readError = 1;
            fclose( r->fp );
            r->fp = 0;
            return 0;
        }
        FinishFile( r );
    }
}

/* The raw stream through BCJ2: refill the window, convert, hand out main. */
static uint32_t Bcj2Read( FolderReader *r, uint8_t *buf, uint32_t len )
{
    Bcj2Enc *b = r->b2;

    for ( ;; )
    {
        if ( b->outPos < b->outN )
        {
            uint32_t n = b->outN - b->outPos;
            if ( n > len ) n = len;
            memcpy( buf, b->out + b->outPos, n );
            b->outPos += n;
            return n;
        }
        b->outN = b->outPos = 0;
        if ( !b->inEof )
        {
            uint32_t tail = b->inHave - b->inPos;
            if ( tail && b->inPos ) memmove( b->in, b->in + b->inPos, tail );
            b->nowPos += b->inPos;
            b->inHave  = tail;
            b->inPos   = 0;
            while ( !b->inEof && b->inHave < SZW_BCJ_BUF )
            {
                uint32_t got = RawRead( r, b->in + b->inHave, SZW_BCJ_BUF - b->inHave );
                if ( got == 0 ) b->inEof = 1;
                b->inHave += got;
            }
        }
        if ( b->inPos == b->inHave ) return 0;
        Bcj2Process( b );
        if ( b->outN == 0 ) return 0;             /* cannot happen: a guard */
    }
}

/* An encoder's input through the Delta or BCJ filter, or neither.  The
 * Delta filter: each byte minus the byte one frame back. */
uint32_t SzwFilterRead( SzwFilterIn *s, uint8_t *buf, uint32_t len )
{
    uint32_t n;

    if ( s->delta )
    {
        unsigned k = s->dPos, d = s->delta;
        uint32_t i;

        n = s->raw( s->rawUser, buf, len );
        for ( i = 0; i < n; i++ )
        {
            uint8_t cur = buf[i];
            buf[i] = (uint8_t)( cur - s->dHist[k] );
            s->dHist[k] = cur;
            if ( ++k == d ) k = 0;
        }
        s->dPos = k;
        return n;
    }
    if ( !s->bcj ) return s->raw( s->rawUser, buf, len );

    if ( s->bPos == s->bDone )
    {
        uint32_t tail = s->bHave - s->bDone;
        if ( tail ) memmove( s->bbuf, s->bbuf + s->bDone, tail );
        s->bHave = tail;
        s->bDone = s->bPos = 0;
        while ( !s->bEof && s->bHave < s->bbufSize )
        {
            uint32_t got = s->raw( s->rawUser, s->bbuf + s->bHave, s->bbufSize - s->bHave );
            if ( got == 0 ) s->bEof = 1;
            s->bHave += got;
        }
        if ( s->bHave == 0 ) return 0;
        s->bDone = BcjX86Convert( &s->bst, s->bbuf, s->bHave, 1 );
        if ( s->bEof ) s->bDone = s->bHave;      /* the tail goes as it is */
        if ( s->bDone == 0 ) return 0;
    }
    n = s->bDone - s->bPos;
    if ( n > len ) n = len;
    memcpy( buf, s->bbuf + s->bPos, n );
    s->bPos += n;
    return n;
}

/* What the encoder reads: the raw stream, through this folder's filter. */
static uint32_t FolderRead( void *user, uint8_t *buf, uint32_t len )
{
    FolderReader *r = (FolderReader *)user;

    if ( r->b2 ) return Bcj2Read( r, buf, len );
    return SzwFilterRead( &r->fin, buf, len );
}

static int FileSink( void *user, const uint8_t *data, uint32_t len )
{
    FILE *f = (FILE *)user;
    return fwrite( data, 1, len, f ) == len;
}

typedef struct {
    ArcCompJob   *j;
    FolderReader *r;
} EncProg;

static int EncProgress( void *user, uint32_t inDone, uint32_t outDone )
{
    EncProg *p = (EncProg *)user;
    FolderReader *r = p->r;
    (void)inDone; (void)outDone;
    return CompProgress( p->j, (int)( r->overall + ( r->next ? r->next - 1 : 0 ) ),
                         (int)p->j->nOrder,
                         r->cur ? CompStoredName( p->j, r->cur ) : "" );
}

/*===========================================================================
 * Choosing the dictionary
 *===========================================================================*/
/* Asked afresh each time: in a GUI that stays up all day, the physical
 * memory free at the second archive is not what it was at the first. */
static uint32_t DictCap( void )
{
    uint32_t budget, phys, d;

    budget = ArcMaxDictSize();
    phys = PlatPhysFree();
    if ( phys )
    {
        phys -= phys / 4;
        if ( phys < budget ) budget = phys;
    }
    for ( d = SZW_DICT_MAX; d > SZW_DICT_MIN; d >>= 1 )
        if ( LzmaEncMemNeeded( d ) <= budget ) break;
    return d;
}

uint32_t SzwDictFor( uint32_t bytes )
{
    uint32_t d = SZW_DICT_MIN, cap = DictCap();
    while ( d < bytes && d < cap ) d <<= 1;
    return d;
}

/*===========================================================================
 * Planning: which file goes in which folder, in what order
 *===========================================================================*/
static ArcCompJob *g_sj;

static const char *ExtOf( const char *rel )
{
    const char *p, *leaf = rel, *dot = 0;
    for ( p = rel; *p; p++ )
    {
        if ( *p == '\\' || *p == '/' ) { leaf = p + 1; dot = 0; }
        else if ( *p == '.' ) dot = p;
    }
    (void)leaf;
    return dot ? dot + 1 : "";
}

static int StreamCmp( const void *a, const void *b )
{
    const CompEntry *x = &g_sj->ents[ *(const uint32_t *)a ];
    const CompEntry *y = &g_sj->ents[ *(const uint32_t *)b ];
    int c;
    if ( x->kind != y->kind ) return (int)x->kind - (int)y->kind;
    if ( x->kind == CK_DELTA && x->delta != y->delta )
        return (int)x->delta - (int)y->delta;
    c = ArcNameCmp( ExtOf( x->rel ), ExtOf( y->rel ), -1, 0 );
    if ( c ) return c;
    c = ArcNameCmp( CompStoredName( g_sj, x ), CompStoredName( g_sj, y ), -1, 0 );
    if ( c ) return c;
    /* Last the entry numbers, which are different for different entries:
     * 0 only for an entry against itself, which a qsort may ask about and
     * must be told is equal (Open Watcom's can loop forever if not). */
    return ( *(const uint32_t *)a < *(const uint32_t *)b ) ? -1 :
           ( *(const uint32_t *)a > *(const uint32_t *)b ) ? 1 : 0;
}

/*===========================================================================
 * The header
 *===========================================================================*/

/* An LZMA coder: 3-byte id, has properties. */
static void LzmaCoder( HBuf *h, const uint8_t props[5] )
{
    HByte( h, 0x23 );
    HByte( h, 0x03 ); HByte( h, 0x01 ); HByte( h, 0x01 );
    HNum( h, 5 );
    HPut( h, props, 5 );
}

/* AES-256: 4-byte id, has properties. */
static void AesCoder( HBuf *h, const uint8_t props[SZW_AES_PROPS] )
{
    HByte( h, 0x24 );
    HByte( h, 0x06 ); HByte( h, 0xF1 ); HByte( h, 0x07 ); HByte( h, 0x01 );
    HNum( h, SZW_AES_PROPS );
    HPut( h, props, SZW_AES_PROPS );
}

/* A folder's coders (ARCCOMPI.H): the main coder, then the filter, then
 * AES, and the bind pairs, (in, out), between: the filter reads the main
 * coder's output, and the main coder reads what AES decrypts.  The one
 * input left over - AES's, or the main coder's - is the packed stream. */
void SzwCoders( HBuf *h, int copy, uint8_t lzProp, int bcj, unsigned delta,
                const uint8_t *aesProps )
{
    uint32_t n = 1 + ( bcj || delta ) + ( aesProps != NULL );

    HNum( h, n );
    if ( copy )
    {
        HByte( h, 0x01 );                 /* Copy: 1-byte id, no properties */
        HByte( h, 0x00 );
    }
    else
    {
        HByte( h, 0x21 );                 /* LZMA2: 1-byte id, has properties */
        HByte( h, 0x21 );
        HNum( h, 1 );
        HByte( h, lzProp );
    }
    if ( bcj )
    {
        HByte( h, 0x04 );                 /* BCJ: 4-byte id, no properties */
        HByte( h, 0x03 ); HByte( h, 0x03 ); HByte( h, 0x01 ); HByte( h, 0x03 );
    }
    else if ( delta )
    {
        HByte( h, 0x21 );                 /* Delta: 1-byte id, has properties */
        HByte( h, 0x03 );
        HNum( h, 1 );
        HByte( h, (uint8_t)( delta - 1 ) );
    }
    if ( aesProps ) AesCoder( h, aesProps );
    if ( bcj || delta )
    {
        HNum( h, 1 );
        HNum( h, 0 );
    }
    if ( aesProps )
    {
        HNum( h, 0 );
        HNum( h, n - 1 );
    }
}

static void WriteCoder( HBuf *h, const SzwFolder *fo )
{
    if ( fo->bcj2 )
    {
        /* 7-Zip's own order: the JUMP and CALL coders, the main LZMA2, then
         * BCJ2 with its four inputs.  In-streams count up coder by coder
         * (0, 1, 2, then BCJ2's 3..6: main, call, jump, rc), out-streams
         * likewise (0..3); the bind pairs and the packed-stream list say
         * what feeds what, and the four packed streams follow one another
         * in the archive in the order listed. */
        HNum( h, 4 );
        LzmaCoder( h, fo->jumpProps );
        LzmaCoder( h, fo->callProps );
        HByte( h, 0x21 );                 /* LZMA2 */
        HByte( h, 0x21 );
        HNum( h, 1 );
        HByte( h, fo->lzProp );
        HByte( h, 0x14 );                 /* BCJ2: 4-byte id, complex        */
        HByte( h, 0x03 ); HByte( h, 0x03 ); HByte( h, 0x01 ); HByte( h, 0x1B );
        HNum( h, 4 );                     /* four in, one out                */
        HNum( h, 1 );
        HNum( h, 5 ); HNum( h, 0 );       /* BCJ2's jump input <- coder 0    */
        HNum( h, 4 ); HNum( h, 1 );       /* BCJ2's call input <- coder 1    */
        HNum( h, 3 ); HNum( h, 2 );       /* BCJ2's main input <- LZMA2      */
        HNum( h, 2 ); HNum( h, 6 );       /* packed: main, the raw rc bits,  */
        HNum( h, 1 ); HNum( h, 0 );       /*         call, jump              */
        return;
    }

    SzwCoders( h, fo->kind == CK_PACKED, fo->lzProp, fo->kind == CK_EXE,
               fo->kind == CK_DELTA ? fo->delta : 0, NULL );
}

/* Packed streams a folder puts in the archive. */
static uint32_t FolderPacks( const SzwFolder *fo ) { return fo->bcj2 ? 4 : 1; }

static void WriteStreamsInfo( HBuf *h, uint32_t packPos, SzwFolder *fo, int nFo,
                              int withSubs, ArcCompJob *j, uint32_t *files,
                              const uint32_t *folderCrc )
{
    int i;
    unsigned k, nPack = 0;

    for ( i = 0; i < nFo; i++ ) nPack += FolderPacks( &fo[i] );
    HByte( h, k7zPackInfo );
    HNum( h, packPos );
    HNum( h, nPack );
    HByte( h, k7zSize );
    for ( i = 0; i < nFo; i++ )
    {
        HNum( h, fo[i].packSize );
        if ( fo[i].bcj2 )
        {
            HNum( h, fo[i].rcSize );
            HNum( h, fo[i].callPack );
            HNum( h, fo[i].jumpPack );
        }
    }
    HByte( h, k7zEnd );

    HByte( h, k7zUnpackInfo );
    HByte( h, k7zFolder );
    HNum( h, (uint32_t)nFo );
    HByte( h, 0 );                        /* not external */
    for ( i = 0; i < nFo; i++ ) WriteCoder( h, &fo[i] );
    HByte( h, k7zCodersUnpackSize );
    for ( i = 0; i < nFo; i++ )
    {
        /* One size per coder output, in coder order. */
        if ( fo[i].bcj2 )
        {
            HNum( h, fo[i].jumpLen );
            HNum( h, fo[i].callLen );
            HNum( h, fo[i].mainLen );
            HNum( h, fo[i].unpackSize );  /* BCJ2's: the code as it was */
            continue;
        }
        HNum( h, fo[i].unpackSize );      /* LZMA2's (or Copy's) output */
        if ( fo[i].kind == CK_EXE || fo[i].kind == CK_DELTA )
            HNum( h, fo[i].unpackSize );  /* the filter's: the same size */
    }
    if ( folderCrc )
    {
        HByte( h, k7zCRC );
        HByte( h, 1 );
        for ( i = 0; i < nFo; i++ ) HUInt32( h, folderCrc[i] );
    }
    HByte( h, k7zEnd );

    if ( withSubs )
    {
        int anyMulti = 0;
        HByte( h, k7zSubStreamsInfo );
        for ( i = 0; i < nFo; i++ ) if ( fo[i].numSubs != 1 ) anyMulti = 1;
        if ( anyMulti )
        {
            HByte( h, k7zNumUnpackStream );
            for ( i = 0; i < nFo; i++ ) HNum( h, fo[i].numSubs );
            HByte( h, k7zSize );
            for ( i = 0; i < nFo; i++ )
            {
                uint32_t left = fo[i].numSubs;
                for ( k = fo[i].first; k < fo[i].first + fo[i].count && left > 1; k++ )
                {
                    CompEntry *e = &j->ents[ files[k] ];
                    if ( e->state != CS_DONE || e->realSize == 0 ) continue;
                    HNum( h, e->realSize );
                    left--;
                }
            }
        }
        HByte( h, k7zCRC );
        HByte( h, 1 );                    /* every one defined */
        for ( i = 0; i < nFo; i++ )
            for ( k = fo[i].first; k < fo[i].first + fo[i].count; k++ )
            {
                CompEntry *e = &j->ents[ files[k] ];
                if ( e->state == CS_DONE && e->realSize > 0 ) HUInt32( h, e->crc );
            }
        HByte( h, k7zEnd );
    }
    HByte( h, k7zEnd );
}

/* The name as UTF-16, '/' between folders. */
static void PutName( HBuf *h, const char *name )
{
    WCHAR w[SZ_MAX_NAME + 1];
    int   n, i;

    n = MultiByteToWideChar( CP_ACP, 0, name, -1, w, SZ_MAX_NAME + 1 );
    if ( n <= 0 ) { w[0] = 0; n = 1; }
    w[SZ_MAX_NAME] = 0;
    for ( i = 0; i < n && w[i]; i++ )
    {
        WCHAR c = ( w[i] == '\\' ) ? (WCHAR)'/' : w[i];
        HByte( h, (uint8_t)c );
        HByte( h, (uint8_t)( c >> 8 ) );
    }
    HByte( h, 0 );
    HByte( h, 0 );
}

static uint32_t NameBytes( const char *name )
{
    WCHAR w[SZ_MAX_NAME + 1];
    int   n = MultiByteToWideChar( CP_ACP, 0, name, -1, w, SZ_MAX_NAME + 1 );
    if ( n <= 0 ) n = 1;
    return (uint32_t)n * 2;
}

/* An encoder's input from memory. */
typedef struct { const uint8_t *p; uint32_t len, pos; } MemIn;

static uint32_t MemRead( void *user, uint8_t *buf, uint32_t len )
{
    MemIn *m = (MemIn *)user;
    uint32_t n = m->len - m->pos;
    if ( n > len ) n = len;
    if ( n ) memcpy( buf, m->p + m->pos, n );
    m->pos += n;
    return n;
}

/* A BCJ2 side stream (CALL or JUMP targets) as plain LZMA, straight into the
 * archive after the main stream: lc 0, lp 2, pb 2 for 4-byte big-endian
 * addresses, as 7-Zip codes them, and a dictionary no bigger than the
 * stream or 1 MB. */
static int WriteSideStream( FILE *f, const uint8_t *p, uint32_t len, uint8_t props[5], uint32_t *packed )
{
    LzmaEncProps lp;
    MemIn        m;
    uint32_t     inT = 0, outT = 0, d = SZW_DICT_MIN, cap = DictCap();
    int          rc;

    while ( d < len && d < SZW_SIDE_DICT_MAX ) d <<= 1;
    if ( d > cap ) d = cap;
    LzmaEncPropsInit( &lp, d );
    lp.lc = 0;
    lp.lp = 2;
    lp.pb = 2;
    LzmaEncPropsBytes( &lp, props );
    m.p = p; m.len = len; m.pos = 0;
    rc = LzmaEncode( &lp, MemRead, &m, FileSink, f, 0, 0, &inT, &outT );
    *packed = outT;
    return rc;
}

/* The main pass is over: the range-coder bits go out raw, then the two
 * target streams through LZMA.  Fills in the folder's sizes and props. */
static int Bcj2Finish( Bcj2Enc *b, FILE *f, SzwFolder *fo )
{
    int rc;

    LzmaRcEnd( &b->rc );
    if ( b->call.failed || b->jump.failed || b->rcOut.failed ) return SZ_ERR_MEMORY;
    if ( fwrite( b->rcOut.p, 1, b->rcOut.len, f ) != b->rcOut.len ) return SZ_ERR_WRITE;
    fo->rcSize  = b->rcOut.len;
    fo->callLen = b->call.len;
    fo->jumpLen = b->jump.len;
    rc = WriteSideStream( f, b->call.p, b->call.len, fo->callProps, &fo->callPack );
    if ( rc == SZ_OK )
        rc = WriteSideStream( f, b->jump.p, b->jump.len, fo->jumpProps, &fo->jumpPack );
    return rc;
}

/*===========================================================================
 * Coder output and the end header, shared with deleting (ARCCOMPI.H)
 *===========================================================================*/
void SzwOutAes( SzwOut *o, const uint8_t *rk, const uint8_t props[SZW_AES_PROPS] )
{
    o->rk = rk;
    memcpy( o->iv, props + 2, 16 );
}

static int OutRaw( SzwOut *o, const uint8_t *data, uint32_t len )
{
    o->written += len;
    if ( o->mem )
    {
        HPut( o->mem, data, len );
        return !o->mem->failed;
    }
    return fwrite( data, 1, (size_t)len, o->f ) == (size_t)len;
}

static void OutBlock( SzwOut *o )
{
    unsigned k;

    for ( k = 0; k < 16; k++ ) o->blk[k] ^= o->iv[k];
    aes_encrypt( o->rk, 14, o->blk, o->blk );
    memcpy( o->iv, o->blk, 16 );
    o->have = 0;
}

int SzwOutPut( void *user, const uint8_t *data, uint32_t len )
{
    SzwOut *o = (SzwOut *)user;

    o->plain += len;
    if ( !o->rk ) return OutRaw( o, data, len );
    while ( len > 0 )
    {
        unsigned take = 16 - o->have;
        if ( take > len ) take = (unsigned)len;
        memcpy( o->blk + o->have, data, take );
        o->have += take;
        data += take;
        len  -= take;
        if ( o->have == 16 )
        {
            OutBlock( o );
            if ( !OutRaw( o, o->blk, 16 ) ) return 0;
        }
    }
    return 1;
}

/* The last block, padded with zeros as 7-Zip pads it. */
int SzwOutEnd( SzwOut *o )
{
    if ( !o->rk || o->have == 0 ) return 1;
    memset( o->blk + o->have, 0, 16 - o->have );
    OutBlock( o );
    return OutRaw( o, o->blk, 16 );
}

/* The end header, packed as 7-Zip packs its own, and the 32-byte start
 * header: signature, version 0.4, its own CRC, then where the end header
 * is, how long, and its CRC (ARCCOMPI.H). */
int SzwFinish( FILE *f, long base, const HBuf *h, const uint8_t *rk,
               const uint8_t *aesProps, long *end )
{
    static const uint8_t sig[6] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };
    HBuf           packed, rec;
    const uint8_t *hdr    = h->p;
    uint32_t       hdrLen = h->len;
    long           hdrPos = ftell( f ), at;
    uint8_t        start[32];
    int            rc = SZ_OK;

    memset( &packed, 0, sizeof( packed ) );
    memset( &rec, 0, sizeof( rec ) );
    if ( hdrPos < 0 ) return SZ_ERR_WRITE;

    if ( hdrLen > 128 || ( hdrLen > 0 && rk ) )
    {
        LzmaEncProps p;
        MemIn        m;
        SzwOut       o;
        uint8_t      lzProps[5];
        uint32_t     inT = 0, outT = 0;
        int          prc;               /* how the packing itself went */

        memset( &o, 0, sizeof( o ) );
        o.mem = &packed;
        if ( rk ) SzwOutAes( &o, rk, aesProps );
        m.p = h->p; m.len = h->len; m.pos = 0;
        LzmaEncPropsInit( &p, SzwDictFor( hdrLen ) );
        LzmaEncPropsBytes( &p, lzProps );
        prc = LzmaEncode( &p, MemRead, &m, SzwOutPut, &o, 0, 0, &inT, &outT );
        if ( prc == SZ_OK && !SzwOutEnd( &o ) ) prc = SZ_ERR_MEMORY;
        if ( packed.failed ) prc = SZ_ERR_MEMORY;  /* puts fail only so */

        /* The packing runs from memory to memory, so it fails only for want
         * of memory - the encoder alone wants over a megabyte, even for a
         * small header.  A plain header is then written as it is: the
         * archive is whole either way, and the work before is not thrown
         * away over an option.  An encrypted header has to be packed, since
         * that is how it gets encrypted, so there the failure stands. */
        if ( prc != SZ_OK && rk ) rc = prc;

        /* Plain, a header has to be worth packing; encrypted, it is packed
         * whatever the saving. */
        if ( prc == SZ_OK && ( rk || o.written + 32 < hdrLen ) )
        {
            HByte( &rec, k7zEncodedHeader );
            HByte( &rec, k7zPackInfo );
            HNum( &rec, (uint32_t)( hdrPos - base - 32 ) );
            HNum( &rec, 1 );
            HByte( &rec, k7zSize );
            HNum( &rec, o.written );
            HByte( &rec, k7zEnd );
            HByte( &rec, k7zUnpackInfo );
            HByte( &rec, k7zFolder );
            HNum( &rec, 1 );
            HByte( &rec, 0 );                   /* not external */
            HNum( &rec, rk ? 2 : 1 );
            LzmaCoder( &rec, lzProps );
            if ( rk )
            {
                AesCoder( &rec, aesProps );
                HNum( &rec, 0 );                /* LZMA reads what AES gives */
                HNum( &rec, 1 );
            }
            HByte( &rec, k7zCodersUnpackSize );
            HNum( &rec, hdrLen );
            if ( rk ) HNum( &rec, o.plain );
            HByte( &rec, k7zCRC );
            HByte( &rec, 1 );
            HUInt32( &rec, Crc32Calc( h->p, h->len ) );
            HByte( &rec, k7zEnd );
            HByte( &rec, k7zEnd );
            if ( rec.failed ) rc = SZ_ERR_MEMORY;
            else if ( fwrite( packed.p, 1, packed.len, f ) != packed.len )
            {
                rc = SZ_ERR_WRITE;
            }
            else
            {
                hdrPos = ftell( f );
                hdr = rec.p;
                hdrLen = rec.len;
            }
        }
    }
    if ( rc == SZ_OK && hdrLen && fwrite( hdr, 1, hdrLen, f ) != hdrLen )
    {
        rc = SZ_ERR_WRITE;
    }

    if ( rc == SZ_OK )
    {
        at = ftell( f );
        if ( end ) *end = at;
        memset( start, 0, 32 );
        memcpy( start, sig, 6 );
        start[7] = 4;
        if ( hdrLen )
        {
            ArcPut32( start + 12, (uint32_t)( hdrPos - base - 32 ) );
            ArcPut32( start + 20, hdrLen );
            ArcPut32( start + 28, Crc32Calc( hdr, hdrLen ) );
        }
        ArcPut32( start + 8, Crc32Calc( start + 12, 20 ) );
        if ( fseek( f, base, SEEK_SET ) != 0 ||
             fwrite( start, 1, 32, f ) != 32 || fflush( f ) != 0 )
        {
            rc = SZ_ERR_WRITE;
        }
    }
    free( packed.p );
    free( rec.p );
    return rc;
}

/*===========================================================================
 * The writer
 *===========================================================================*/
int SzWriteArchive( ArcCompJob *j, FILE *f )
{
    SzwFolder  fo[SZW_MAX_FOLDERS];
    int        nFo = 0, rc = SZ_OK, i;
    uint32_t  *files = 0, nFiles = 0;
    unsigned   k;
    uint32_t  *dirs = 0, nDirs = 0;
    uint32_t   nEmpty = 0, nStream = 0, nAll;
    HBuf       h;
    uint8_t    start[32];
    uint8_t   *sniff = 0;

    memset( &h, 0, sizeof( h ) );
    memset( fo, 0, sizeof( fo ) );
    j->dictSize = 0;

    files = (uint32_t *)malloc( ( j->nOrder ? j->nOrder : 1 ) * sizeof( uint32_t ) );
    dirs  = (uint32_t *)malloc( ( j->nOrder ? j->nOrder : 1 ) * sizeof( uint32_t ) );
    sniff = (uint8_t *)malloc( SNIFF_BYTES );
    if ( !files || !dirs || !sniff ) { rc = SZ_ERR_MEMORY; goto done; }

    /*---- Look at each file, and sort them into folders ----------------- */
    for ( k = 0; k < j->nOrder; k++ )
    {
        CompEntry *e = &j->ents[ j->order[k] ];
        if ( e->isDir ) { dirs[nDirs++] = j->order[k]; continue; }
        if ( e->size == 0 ) { e->kind = CK_DATA; files[nFiles++] = j->order[k]; continue; }
        if ( !CompProgress( j, (int)k, -1, CompStoredName( j, e ) ) )
        {
            rc = SZ_ERR_CANCEL;
            goto done;
        }
        {
            char  path[SZ_MAX_NAME * 2];
            FILE *s;
            int   isText = 0;
            CompSourcePath( j, e, path, sizeof( path ) );
            s = fopen( path, "rb" );
            if ( s )
            {
                size_t   got = fread( sniff, 1, SNIFF_BYTES, s );
                unsigned frame = 0;
                e->kind  = (uint8_t)CompSniff( sniff, (uint32_t)got, e->size, &isText, &frame );
                e->delta = (uint8_t)frame;
                fclose( s );
            }
            else
                e->kind = CK_DATA;      /* found again, and counted, below */
        }
        files[nFiles++] = j->order[k];
    }

    g_sj = j;
    qsort( files, nFiles, sizeof( uint32_t ), StreamCmp );

    /* Empty files lead (they need no folder); the rest are grouped by kind
     * (and, for sampled data, by frame size), a new folder at each change
     * and at the 1 GB mark. */
    {
        unsigned a = 0, b;
        uint32_t *tmp = (uint32_t *)malloc( ( nFiles ? nFiles : 1 ) * sizeof( uint32_t ) );
        if ( !tmp ) { rc = SZ_ERR_MEMORY; goto done; }
        for ( b = 0; b < nFiles; b++ )
            if ( j->ents[ files[b] ].size == 0 ) tmp[a++] = files[b];
        nEmpty = a;
        for ( b = 0; b < nFiles; b++ )
            if ( j->ents[ files[b] ].size != 0 ) tmp[a++] = files[b];
        memcpy( files, tmp, nFiles * sizeof( uint32_t ) );
        free( tmp );
    }
    for ( k = nEmpty; k < nFiles; k++ )
    {
        CompEntry *e = &j->ents[ files[k] ];
        SzwFolder *cur = nFo ? &fo[nFo - 1] : 0;
        if ( !cur || cur->kind != e->kind ||
             ( e->kind == CK_DELTA && cur->delta != (unsigned)e->delta ) ||
             ( cur->count && cur->planned + e->size > SZ_MAX_UNPACK_SIZE ) )
        {
            if ( nFo == SZW_MAX_FOLDERS ) { rc = SZ_ERR_TOOBIG; goto done; }
            cur = &fo[nFo++];
            cur->kind  = e->kind;
            cur->delta = e->delta;
            cur->first = k;
        }
        cur->count++;
        cur->planned += e->size;
        e->folder = (uint8_t)( nFo - 1 );
    }
    nStream = nFiles - nEmpty;

    /*---- The packed streams -------------------------------------------- */
    memset( start, 0, sizeof( start ) );
    if ( fwrite( start, 1, 32, f ) != 32 ) { rc = SZ_ERR_WRITE; goto done; }

    for ( i = 0; i < nFo && rc == SZ_OK; i++ )
    {
        FolderReader r;
        long         startPos = ftell( f );
        uint32_t     inT = 0, outT = 0;

        memset( &r, 0, sizeof( r ) );
        r.fin.raw     = RawRead;
        r.fin.rawUser = &r;
        r.j       = j;
        r.files   = files + fo[i].first;
        r.count   = fo[i].count;
        r.overall = nDirs + fo[i].first;

        if ( fo[i].kind == CK_PACKED )
        {
            uint8_t *buf = (uint8_t *)malloc( COMP_IOBUF );
            uint32_t n;
            if ( !buf ) { rc = SZ_ERR_MEMORY; break; }
            while ( ( n = RawRead( &r, buf, COMP_IOBUF ) ) > 0 )
            {
                if ( fwrite( buf, 1, n, f ) != n ) { rc = SZ_ERR_WRITE; break; }
                inT += n;
                outT += n;
                if ( !CompProgress( j, (int)( r.overall + r.next - 1 ), (int)j->nOrder,
                                    r.cur ? CompStoredName( j, r.cur ) : "" ) )
                {
                    rc = SZ_ERR_CANCEL;
                    break;
                }
            }
            free( buf );
        }
        else
        {
            LzmaEncProps p;
            EncProg      ep;

            fo[i].dictSize = SzwDictFor( fo[i].planned );
            if ( fo[i].dictSize > j->dictSize ) j->dictSize = fo[i].dictSize;
            LzmaEncPropsInit( &p, fo[i].dictSize );
            fo[i].lzProp   = Lzma2EncPropByte( &p );
            fo[i].bcj2     = ( fo[i].kind == CK_EXE && fo[i].planned <= SZW_BCJ2_MAX );
            if ( fo[i].bcj2 )
            {
                r.b2 = Bcj2EncCreate();
                if ( !r.b2 ) { rc = SZ_ERR_MEMORY; break; }
            }
            else if ( fo[i].kind == CK_EXE )
            {
                r.fin.bcj      = 1;
                r.fin.bbufSize = SZW_BCJ_BUF;
                r.fin.bbuf     = (uint8_t *)malloc( SZW_BCJ_BUF );
                if ( !r.fin.bbuf ) { rc = SZ_ERR_MEMORY; break; }
            }
            else if ( fo[i].kind == CK_DELTA )
                r.fin.delta = fo[i].delta;        /* dHist and dPos are 0 */
            ep.j = j;
            ep.r = &r;
            rc = Lzma2Encode( &p, FolderRead, &r, FileSink, f, EncProgress, &ep, &inT, &outT );
            free( r.fin.bbuf );
            if ( r.b2 )
            {
                /* The main stream is down; now the three cut out of it.
                 * Nothing read means nothing to follow: the folder goes. */
                if ( rc == SZ_OK && !j->cancelled && !r.readError && r.rawIn > 0 )
                    rc = Bcj2Finish( r.b2, f, &fo[i] );
                Bcj2EncFree( r.b2 );
            }
        }
        if ( r.fp ) { fclose( r.fp ); r.fp = 0; }
        if ( rc == SZ_OK && j->cancelled ) rc = SZ_ERR_CANCEL;
        if ( rc == SZ_OK && r.readError ) rc = SZ_ERR_READ;
        if ( rc != SZ_OK ) break;

        fo[i].packSize   = outT;
        fo[i].mainLen    = inT;               /* BCJ2: less than went in */
        fo[i].unpackSize = r.rawIn;
        fo[i].numSubs = 0;
        for ( k = fo[i].first; k < fo[i].first + fo[i].count; k++ )
        {
            CompEntry *e = &j->ents[ files[k] ];
            if ( e->state == CS_DONE && e->realSize > 0 ) fo[i].numSubs++;
        }
        if ( fo[i].unpackSize == 0 )
        {
            /* Everything in it vanished or was empty by the time it was
             * read: take the folder out, and its few bytes with it. */
            fseek( f, startPos, SEEK_SET );
            fo[i].packSize = 0;
            fo[i].numSubs = 0;
        }
    }
    if ( rc != SZ_OK ) goto done;

    /* Drop folders that came out empty, keeping the order of the rest. */
    {
        int w = 0;
        for ( i = 0; i < nFo; i++ )
            if ( fo[i].unpackSize > 0 ) fo[w++] = fo[i];
        nFo = w;
    }

    /* Empty files never went through a folder: they are done as they are. */
    for ( k = 0; k < nEmpty; k++ )
    {
        CompEntry *e = &j->ents[ files[k] ];
        FILE *s = CompOpenSource( j, e );
        if ( s ) { fclose( s ); e->state = CS_DONE; e->realSize = 0; e->crc = 0; }
    }

    /*---- The header ---------------------------------------------------- */
    nAll = 0;
    for ( k = 0; k < nDirs; k++ )  j->ents[ dirs[k] ].state = CS_DONE;
    {
        /* Entry order: folders, then everything without data, then the
         * files with data in folder order - the order their substreams
         * are in, which is what ties a file to its bytes. */
        uint32_t *list = (uint32_t *)malloc( ( nDirs + nFiles + 1 ) * sizeof( uint32_t ) );
        uint8_t  *bits = 0;
        uint32_t  nEmptyStream = 0, nEmptyFile = 0, n = 0, namesLen = 1;

        if ( !list ) { rc = SZ_ERR_MEMORY; goto done; }
        for ( k = 0; k < nDirs; k++ ) list[n++] = dirs[k];
        for ( k = 0; k < nFiles; k++ )
        {
            CompEntry *e = &j->ents[ files[k] ];
            if ( e->state == CS_DONE && e->realSize == 0 ) list[n++] = files[k];
        }
        nEmptyStream = n;
        nEmptyFile = n - nDirs;
        for ( k = 0; k < nFiles; k++ )
        {
            CompEntry *e = &j->ents[ files[k] ];
            if ( e->state == CS_DONE && e->realSize > 0 ) list[n++] = files[k];
        }
        nAll = n;
        j->nFiles = (int)( nAll - nDirs );

        HByte( &h, k7zHeader );
        if ( nFo > 0 )
        {
            HByte( &h, k7zMainStreamsInfo );
            WriteStreamsInfo( &h, 0, fo, nFo, 1, j, files, 0 );
        }

        HByte( &h, k7zFilesInfo );
        HNum( &h, nAll );

        bits = (uint8_t *)calloc( nAll + 1, 1 );
        if ( !bits ) { free( list ); rc = SZ_ERR_MEMORY; goto done; }
        if ( nEmptyStream > 0 )
        {
            for ( k = 0; k < nAll; k++ ) bits[k] = (uint8_t)( k < nEmptyStream );
            HByte( &h, k7zEmptyStream );
            HNum( &h, ( nAll + 7 ) / 8 );
            HBits( &h, bits, nAll );
            if ( nEmptyFile > 0 )
            {
                for ( k = 0; k < nEmptyStream; k++ ) bits[k] = (uint8_t)( k >= nDirs );
                HByte( &h, k7zEmptyFile );
                HNum( &h, ( nEmptyStream + 7 ) / 8 );
                HBits( &h, bits, nEmptyStream );
            }
        }
        free( bits );

        for ( k = 0; k < nAll; k++ )
            namesLen += NameBytes( CompStoredName( j, &j->ents[ list[k] ] ) );
        HByte( &h, k7zName );
        HNum( &h, namesLen );
        HByte( &h, 0 );
        for ( k = 0; k < nAll; k++ )
            PutName( &h, CompStoredName( j, &j->ents[ list[k] ] ) );

        HByte( &h, k7zMTime );
        HNum( &h, 2 + 8 * nAll );
        HByte( &h, 1 );
        HByte( &h, 0 );
        for ( k = 0; k < nAll; k++ )
        {
            HUInt32( &h, j->ents[ list[k] ].mtLo );
            HUInt32( &h, j->ents[ list[k] ].mtHi );
        }

        HByte( &h, k7zWinAttributes );
        HNum( &h, 2 + 4 * nAll );
        HByte( &h, 1 );
        HByte( &h, 0 );
        for ( k = 0; k < nAll; k++ )
            HUInt32( &h, j->ents[ list[k] ].attr & 0xFF );

        HByte( &h, k7zEnd );
        HByte( &h, k7zEnd );
        free( list );
    }
    if ( h.failed ) { rc = SZ_ERR_MEMORY; goto done; }

    /* The header after the packed streams, packed itself when that saves
     * anything: 7-Zip's default, and a big saving for an archive of many
     * small files (UTF-16 names). */
    {
        long end = 0;

        rc = SzwFinish( f, 0, &h, NULL, NULL, &end );
        if ( rc == SZ_OK ) j->outBytes = (uint32_t)end;
    }

done:
    free( h.p );
    free( files );
    free( dirs );
    free( sniff );
    (void)nStream;
    return rc;
}
