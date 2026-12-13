/*===========================================================================
 * ZIPARC.C  -  PKZIP (.zip) parsing and extraction
 * Target: MSVC 2.2  Win32s
 *
 * Ported from the DOS/Win16 UNZIP module (S:\CPP\DUSOURCE\MISC\UNZIP.CPP):
 * far pointers stripped, Win16 GlobalAllocPtr replaced by malloc, the DOS
 * file-time restore removed.  Restructured from a one-shot ExtractZip into the
 * open/list/extract-subset shape that SZARC uses, and returning the shared
 * SZ_ERR_* result codes.  Supports stored (0), imploded (6) and deflated (8)
 * entries; the inflater has been table-driven since 2026-10-07 (see Inflate).
 *===========================================================================*/

#include <windows.h>     /* lstrcpyn */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <direct.h>      /* _mkdir */

#include "ziparc.h"
#include "arccryp.h"    /* ZipCrypto + WinZip AES */
#include "platform.h"   /* SetFileDosMTime */
#include "volio.h"      /* .zip.001/.002/... joined into one stream */

/*---- ZIP structure constants --------------------------------------------- */
#define SIG_LOCAL   0x04034B50UL
#define SIG_CENT    0x02014B50UL
#define SIG_END     0x06054B50UL

#define METHOD_STORE   0
#define METHOD_IMPLODE 6
#define METHOD_DEFLATE 8
#define METHOD_AES     99      /* not a compression method at all: a marker
                                * saying "see the 0x9901 extra field for the
                                * real one".  An extractor that does not know
                                * this reports a WinZip AES entry as using an
                                * unknown method, which is how they usually
                                * present themselves.                       */

#define FLAG_DATADESC  0x0008
#define FLAG_ENCRYPTED 0x0001

#define EXTRA_AES      0x9901  /* WinZip AES extra field                    */
#define AES_AUTH_LEN   10      /* truncated HMAC-SHA1 tag after the data    */
#define AES_PWVER_LEN  2       /* password check bytes after the salt       */
#define ZC_HDR_LEN     12      /* ZipCrypto encryption header               */

/*---------------------------------------------------------------------------
 * One entry's decryptor.
 *
 * Both zip encryption schemes are stream ciphers from the reader's point of
 * view, which is what makes this tidy: a single filter sits between the file
 * and the decompressor, and the decompressor never learns that the archive was
 * encrypted at all.  Everything above BrLoad and the stored-copy loop is
 * unchanged from the days when zips were plaintext.
 *
 * The HMAC is deliberately fed the CIPHERTEXT, before decryption, because that
 * is what WinZip authenticates - encrypt-then-MAC.  Feeding it the plaintext
 * would be a perfectly reasonable-looking mistake that produces a tag mismatch
 * on every correct archive.
 *--------------------------------------------------------------------------*/
#define CIPH_NONE  0
#define CIPH_ZC    1
#define CIPH_AES   2

typedef struct {
    int           kind;
    ZipCryptState zc;
    AesCtrState   ctr;
    HmacSha1Ctx   mac;
    uint32_t      nproc;        /* ciphertext bytes seen; see CiphFinish */
} ZipCipher;

static void CiphDecrypt( ZipCipher *c, uint8_t *buf, uint32_t len )
{
    if ( !c || c->kind == CIPH_NONE )
        return;

    c->nproc += len;

    if ( c->kind == CIPH_ZC )
    {
        ZipCryptDecrypt( &c->zc, buf, (uint32_t)len );
    }
    else
    {
        HmacSha1Update( &c->mac, buf, (unsigned)len );   /* ciphertext! */
        AesCtrXor( &c->ctr, buf, (uint32_t)len );
    }
}

#pragma pack(1)
typedef struct {
    uint32_t sig;
    uint16_t verNeeded;
    uint16_t flags;
    uint16_t method;
    uint16_t modTime;
    uint16_t modDate;
    uint32_t crc32;
    uint32_t compSize;
    uint32_t uncompSize;
    uint16_t fnLen;
    uint16_t extraLen;
} LocalHdr;

typedef struct {
    uint32_t sig;
    uint16_t verMade;
    uint16_t verNeeded;
    uint16_t flags;
    uint16_t method;
    uint16_t modTime;
    uint16_t modDate;
    uint32_t crc32;
    uint32_t compSize;
    uint32_t uncompSize;
    uint16_t fnLen;
    uint16_t extraLen;
    uint16_t commentLen;
    uint16_t diskStart;
    uint16_t intAttr;
    uint32_t extAttr;
    int32_t  localOffset;
} CentralHdr;

typedef struct {
    uint32_t sig;
    uint16_t diskNum;
    uint16_t diskStart;
    uint16_t entriesThis;
    uint16_t entriesTotal;
    uint32_t dirSize;
    uint32_t dirOffset;
    uint16_t commentLen;
} EndRec;
#pragma pack()

/*---- CRC-32 (self-contained, reflected, poly 0xEDB88320) ----------------- */
static uint32_t      crcTable[256];
static int           crcInited = 0;

static void BuildCrcTable( void )
{
    uint32_t c;
    int n, k;
    for ( n = 0; n < 256; n++ )
    {
        c = (uint32_t)n;
        for ( k = 0; k < 8; k++ )
            c = ( c & 1 ) ? ( 0xEDB88320UL ^ ( c >> 1 ) ) : ( c >> 1 );
        crcTable[n] = c;
    }
    crcInited = 1;
}

static uint32_t UpdateCrc( uint32_t crc,
                           const uint8_t *buf, uint32_t len )
{
    if ( !crcInited ) BuildCrcTable();
    crc ^= 0xFFFFFFFFUL;
    while ( len-- )
        crc = crcTable[(uint8_t)( crc ^ *buf++ )] ^ ( crc >> 8 );
    return crc ^ 0xFFFFFFFFUL;
}

/*===========================================================================
 * Inflate (RFC 1951) - sliding-window decoder streaming to a FILE
 *
 * TABLE-DRIVEN since 2026-10-07.  Every code used to be resolved a bit at a
 * time, with a call per bit and another per input byte, which made a zip
 * about thirty times slower to extract than the same files in an MSZIP
 * cabinet (MSZIPDEC.C).  Now, as there:
 *
 *   a code of up to FAST_BITS bits - nearly every code in a real stream - is
 *   one lookup in a table indexed by the next FAST_BITS input bits; only a
 *   longer one walks the code lengths;
 *
 *   input arrives BR_INBUF bytes at a time, decrypted a buffer at a time,
 *   and never past the entry's own data, so CiphFinish's byte count holds;
 *
 *   output goes straight into the 32 KB window - a match is copied in runs -
 *   and the window goes to the sink (CRC, file, memory) each time it fills.
 *
 * Corrupt data is refused where zlib refuses it: a code set that is
 * over-subscribed, a length repeat with nothing before it or running past
 * the end, no end-of-block code, a stored block whose length check fails,
 * and a distance back past the first byte.
 *===========================================================================*/
#define WSIZE        32768U
#define WSIZE_MASK   (WSIZE - 1)
#define BR_INBUF     4096U

typedef struct {
    VolFile       *fp;
    unsigned long  bitsLeft;    /* real bits in bitBuf; those above are 0  */
    unsigned long  bitBuf;      /* the next bit is bit 0                   */
    uint32_t       bytesLeft;   /* data not yet read from the file         */
    int            eof;         /* a bit was wanted past the end           */
    ZipCipher     *ciph;        /* NULL for a plaintext entry              */
    uint8_t       *in;          /* BR_INBUF bytes, read and decrypted      */
    unsigned int   inPos;
    unsigned int   inLen;
} BitReader;

static void BrInit( BitReader *br, VolFile *fp, uint32_t compSize,
                    ZipCipher *ciph, uint8_t *inBuf )
{
    br->fp = fp; br->bitsLeft = 0; br->bitBuf = 0;
    br->bytesLeft = compSize; br->eof = 0;
    br->ciph = ciph;
    br->in = inBuf; br->inPos = 0; br->inLen = 0;
}

/* Read and decrypt the next buffer of the entry's data.  -1 when there is no
 * more (or the read failed).  Decryption happens here and nowhere else: this
 * is where the compressed stream turns into bytes, and the decompressors
 * above never learn that an entry was encrypted. */
static int BrLoad( BitReader *br )
{
    unsigned int n = ( br->bytesLeft > BR_INBUF ) ? BR_INBUF
                                                  : (unsigned int)br->bytesLeft;
    if ( n == 0 ) return -1;
    n = (unsigned int)VolRead( br->in, 1, n, br->fp );
    if ( n == 0 ) { br->bytesLeft = 0; return -1; }
    CiphDecrypt( br->ciph, br->in, n );
    br->bytesLeft -= n;
    br->inPos = 0;
    br->inLen = n;
    return 0;
}

/* At least 'n' bits (n <= 24) in bitBuf.  -1 when the data ends first; the
 * bits that are there stay, and the ones above them read as 0. */
static int BrNeed( BitReader *br, unsigned n )
{
    while ( br->bitsLeft < n )
    {
        if ( br->inPos == br->inLen && BrLoad( br ) ) return -1;
        br->bitBuf |= (unsigned long)br->in[br->inPos++] << br->bitsLeft;
        br->bitsLeft += 8;
    }
    return 0;
}

static unsigned long BrBits( BitReader *br, unsigned n )
{
    if ( BrNeed( br, n ) ) { br->eof = 1; return 0; }
    return br->bitBuf & ( ( 1UL << n ) - 1UL );
}

static void BrConsume( BitReader *br, unsigned n )
{
    br->bitBuf >>= n;
    br->bitsLeft -= n;
}

static unsigned long BrRead( BitReader *br, unsigned n )
{
    unsigned long v = BrBits( br, n );
    BrConsume( br, n );
    return v;
}

#define MAX_BITS   15
#define MAX_CODES  288
#define FAST_BITS  9
#define FAST_SIZE  ( 1U << FAST_BITS )

/* fast[] holds ( length << 9 ) | symbol for each code of up to FAST_BITS
 * bits, at every index whose low bits are that code as it arrives; 0 means
 * the code there is longer - no real code has length 0. */
typedef struct {
    unsigned short count[MAX_BITS + 1];  /* codes of each length           */
    unsigned short symbol[MAX_CODES];    /* symbols in canonical order     */
    unsigned short fast[FAST_SIZE];
} HuffTree;

/* -1 for a set of lengths that is over-subscribed.  An incomplete set is
 * allowed, as RFC 1951 allows a distance tree of one code; a bit pattern
 * that is no code at all is caught when it is decoded. */
static int BuildHuff( HuffTree *ht, const unsigned char *lens, int n )
{
    unsigned short offs[MAX_BITS + 2];
    unsigned long  next[MAX_BITS + 2];
    unsigned long  code;
    int            len, sym, left;

    memset( ht->count, 0, sizeof( ht->count ) );
    for ( sym = 0; sym < n; sym++ )
        ht->count[lens[sym]]++;
    ht->count[0] = 0;

    left = 1;
    for ( len = 1; len <= MAX_BITS; len++ )
    {
        left <<= 1;
        left -= ht->count[len];
        if ( left < 0 ) return -1;
    }

    offs[1] = 0;
    for ( len = 1; len < MAX_BITS; len++ )
        offs[len + 1] = (unsigned short)( offs[len] + ht->count[len] );
    for ( sym = 0; sym < n; sym++ )
        if ( lens[sym] ) ht->symbol[offs[lens[sym]]++] = (unsigned short)sym;

    /* RFC 1951 sends a code's most significant bit first, into a stream
     * read least significant first, so the index is the code reversed. */
    memset( ht->fast, 0, sizeof( ht->fast ) );
    code = 0;
    for ( len = 1; len <= MAX_BITS; len++ )
    {
        code = ( code + ht->count[len - 1] ) << 1;
        next[len] = code;
    }
    for ( sym = 0; sym < n; sym++ )
    {
        unsigned long rev = 0, val;
        int           i;

        len = lens[sym];
        if ( !len || len > FAST_BITS ) continue;
        val = next[len]++;
        for ( i = 0; i < len; i++ )
        {
            rev = ( rev << 1 ) | ( val & 1 );
            val >>= 1;
        }
        for ( ; rev < FAST_SIZE; rev += 1UL << len )
            ht->fast[rev] = (unsigned short)( ( len << 9 ) | sym );
    }
    return 0;
}

/* The next symbol, or -1 for a pattern that is no code or a code that
 * would need bits past the end of the data. */
static int HuffDecode( const HuffTree *ht, BitReader *br )
{
    unsigned int entry, len;
    int          code, first, index, count;

    BrNeed( br, MAX_BITS );            /* short only at the very end */
    entry = ht->fast[br->bitBuf & ( FAST_SIZE - 1 )];
    if ( entry )
    {
        len = entry >> 9;
        if ( len > br->bitsLeft ) { br->eof = 1; return -1; }
        BrConsume( br, len );
        return (int)( entry & 0x1FF );
    }

    /* Longer than the table: walk the lengths a code bit at a time.  'code'
     * never falls below 'first', so the subtraction cannot wrap. */
    code = first = index = 0;
    for ( len = 1; len <= MAX_BITS; len++ )
    {
        if ( len > br->bitsLeft ) { br->eof = 1; return -1; }
        code |= (int)( ( br->bitBuf >> ( len - 1 ) ) & 1 );
        count = ht->count[len];
        if ( code - first < count )
        {
            BrConsume( br, len );
            return ht->symbol[index + code - first];
        }
        index += count;
        first  = ( first + count ) << 1;
        code <<= 1;
    }
    return -1;
}

static void StaticLens( unsigned char *llit, unsigned char *ldist )
{
    int i;
    for ( i = 0;   i <= 143; i++ ) llit[i] = 8;
    for ( i = 144; i <= 255; i++ ) llit[i] = 9;
    for ( i = 256; i <= 279; i++ ) llit[i] = 7;
    for ( i = 280; i <= 287; i++ ) llit[i] = 8;
    for ( i = 0;   i <= 31;  i++ ) ldist[i] = 5;
}

static const unsigned short lenBase[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
    35,43,51,59,67,83,99,115,131,163,195,227,258
};
static const unsigned char lenExtra[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,
    3,3,3,3,4,4,4,4,5,5,5,5,0
};
static const unsigned short distBase[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,
    257,385,513,769,1025,1537,2049,3073,4097,6145,
    8193,12289,16385,24577
};
static const unsigned char distExtra[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,
    7,7,8,8,9,9,10,10,11,11,12,12,13,13
};

#define OBUF_SIZE 8192U

/* Where decoded bytes go: the CRC always, and a file or a memory buffer
 * (neither when testing).  Explode collects bytes in buf and sends them a
 * buffer at a time; Inflate sends its window. */
typedef struct {
    FILE          *out;      /* file sink (NULL when testing or mem sink)   */
    uint8_t       *mem;      /* memory sink (NULL when file / test)         */
    unsigned long  memPos;
    unsigned long  memCap;
    uint8_t       *buf;      /* Explode only                                */
    unsigned int   len;
    uint32_t       crc;
    int            rc;       /* SZ_OK / SZ_ERR_WRITE */
} OutBuf;

static int OutWrite( OutBuf *o, const uint8_t *p, unsigned int n )
{
    if ( n == 0 ) return 0;
    o->crc = UpdateCrc( o->crc, p, (uint32_t)n );
    if ( o->out && fwrite( p, 1, n, o->out ) != n )
    {                                        /* out == NULL => test only */
        o->rc = SZ_ERR_WRITE;
        return -1;
    }
    if ( o->mem )                            /* memory sink (.imz unwrap)  */
    {
        if ( o->memPos + n > o->memCap )
        {
            o->rc = SZ_ERR_WRITE;
            return -1;
        }
        memcpy( o->mem + o->memPos, p, n );
        o->memPos += n;
    }
    return 0;
}

static int OutFlush( OutBuf *o )
{
    int r = OutWrite( o, o->buf, o->len );
    o->len = 0;
    return r;
}

static int OutByte( OutBuf *o, uint8_t b )
{
    o->buf[o->len++] = b;
    if ( o->len >= OBUF_SIZE )
        return OutFlush( o );
    return 0;
}

/* Inflate's window, which is also its output buffer: win[0..pos) has not
 * been sent on yet, and win[pos..WSIZE) still holds the lap before. */
typedef struct {
    uint8_t       *win;
    unsigned int   pos;
    unsigned long  total;    /* bytes decoded so far - how far back a
                              * distance may reach */
} InfWin;

static int WinPut( InfWin *w, OutBuf *o, uint8_t b )
{
    w->win[w->pos++] = b;
    w->total++;
    if ( w->pos == WSIZE )
    {
        w->pos = 0;
        return OutWrite( o, w->win, WSIZE );
    }
    return 0;
}

static int InflateStored( BitReader *br, OutBuf *o, InfWin *w )
{
    unsigned int len, nlen;

    BrConsume( br, (unsigned)( br->bitsLeft & 7U ) );  /* to a byte boundary */
    len  = (unsigned int)BrRead( br, 16 );
    nlen = (unsigned int)BrRead( br, 16 );
    if ( br->eof || len != ( ~nlen & 0xFFFFU ) ) return SZ_ERR_DATA;

    while ( len > 0 )
    {
        if ( br->bitsLeft >= 8 )            /* whole bytes already taken in */
        {
            if ( WinPut( w, o, (uint8_t)br->bitBuf ) ) return o->rc;
            BrConsume( br, 8 );
            len--;
        }
        else                                /* then straight from the buffer */
        {
            unsigned int run;

            if ( br->inPos == br->inLen && BrLoad( br ) ) return SZ_ERR_DATA;
            run = br->inLen - br->inPos;
            if ( run > len ) run = len;
            if ( run > WSIZE - w->pos ) run = WSIZE - w->pos;
            memcpy( w->win + w->pos, br->in + br->inPos, run );
            br->inPos += run;
            w->pos    += run;
            w->total  += run;
            len       -= run;
            if ( w->pos == WSIZE )
            {
                w->pos = 0;
                if ( OutWrite( o, w->win, WSIZE ) ) return o->rc;
            }
        }
    }
    return SZ_OK;
}

static int InflateCodes( BitReader *br, OutBuf *o, InfWin *w,
                         const HuffTree *hl, const HuffTree *hd )
{
    uint8_t       *win = w->win;
    unsigned int   pos = w->pos;
    int            rc  = SZ_OK;

    for ( ;; )
    {
        int sym = HuffDecode( hl, br );

        if ( sym < 256 )
        {
            if ( sym < 0 ) { rc = SZ_ERR_DATA; break; }
            win[pos++] = (uint8_t)sym;
            w->total++;
            if ( pos == WSIZE )
            {
                pos = 0;
                if ( OutWrite( o, win, WSIZE ) ) { rc = o->rc; break; }
            }
        }
        else if ( sym == 256 )
            break;
        else
        {
            unsigned int len, dist, src;
            int          li = sym - 257, di;

            if ( li >= 29 ) { rc = SZ_ERR_DATA; break; }
            len = lenBase[li] + (unsigned int)BrRead( br, lenExtra[li] );
            di  = HuffDecode( hd, br );
            if ( di < 0 || di >= 30 ) { rc = SZ_ERR_DATA; break; }
            dist = distBase[di] + (unsigned int)BrRead( br, distExtra[di] );
            if ( br->eof || dist > w->total ) { rc = SZ_ERR_DATA; break; }
            w->total += len;

            /* In runs that wrap neither end; a byte at a time inside a run,
             * so a distance shorter than the length repeats as it should. */
            src = ( pos - dist ) & WSIZE_MASK;
            while ( len > 0 )
            {
                unsigned int run = len, i;

                if ( run > WSIZE - pos ) run = WSIZE - pos;
                if ( run > WSIZE - src ) run = WSIZE - src;
                for ( i = 0; i < run; i++ ) win[pos + i] = win[src + i];
                pos += run;
                src  = ( src + run ) & WSIZE_MASK;
                len -= run;
                if ( pos == WSIZE )
                {
                    pos = 0;
                    if ( OutWrite( o, win, WSIZE ) ) { rc = o->rc; goto out; }
                }
            }
        }
    }
out:
    w->pos = pos;
    return rc;
}

static const int clOrder[19] = {
    16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

/* A dynamic block's header: the code-length code, then the two trees. */
static int InflateDynamic( BitReader *br, HuffTree *hl, HuffTree *hd,
                           HuffTree *hcl )
{
    unsigned char clLens[19];
    unsigned char allLens[288 + 32];
    int           hlit, hdist, hclen, ci, total, idx;

    hlit  = (int)BrRead( br, 5 ) + 257;
    hdist = (int)BrRead( br, 5 ) + 1;
    hclen = (int)BrRead( br, 4 ) + 4;

    memset( clLens, 0, sizeof( clLens ) );
    for ( ci = 0; ci < hclen; ci++ )
        clLens[clOrder[ci]] = (unsigned char)BrRead( br, 3 );
    if ( br->eof || BuildHuff( hcl, clLens, 19 ) ) return SZ_ERR_DATA;

    total = hlit + hdist;
    idx   = 0;
    while ( idx < total )
    {
        int           s = HuffDecode( hcl, br ), rep;
        unsigned char val;

        if ( s < 0 ) return SZ_ERR_DATA;
        if ( s < 16 )
        {
            allLens[idx++] = (unsigned char)s;
            continue;
        }
        if ( s == 16 )
        {
            if ( idx == 0 ) return SZ_ERR_DATA;      /* nothing to repeat */
            val = allLens[idx - 1];
            rep = (int)BrRead( br, 2 ) + 3;
        }
        else if ( s == 17 )
        {
            val = 0;
            rep = (int)BrRead( br, 3 ) + 3;
        }
        else
        {
            val = 0;
            rep = (int)BrRead( br, 7 ) + 11;
        }
        if ( br->eof || idx + rep > total ) return SZ_ERR_DATA;
        while ( rep-- ) allLens[idx++] = val;
    }

    if ( allLens[256] == 0 ) return SZ_ERR_DATA;     /* no end-of-block code */
    if ( BuildHuff( hl, allLens, hlit ) ) return SZ_ERR_DATA;
    if ( BuildHuff( hd, allLens + hlit, hdist ) ) return SZ_ERR_DATA;
    return SZ_OK;
}

static int Inflate( VolFile *in, FILE *out,
                    uint8_t *memSink, unsigned long memCap,
                    uint32_t compSize, uint32_t uncompSize,
                    uint32_t *crcOut, ZipCipher *ciph )
{
    uint8_t       *inBuf;
    unsigned char  llit[288], ldist[32];
    HuffTree      *hl, *hd, *hcl;
    BitReader      br;
    OutBuf         o;
    InfWin         w;
    int            rc, bfinal, btype;

    (void)uncompSize;
    w.win = (uint8_t *)malloc( WSIZE );
    inBuf = (uint8_t *)malloc( BR_INBUF );
    hl    = (HuffTree *)malloc( sizeof( HuffTree ) );
    hd    = (HuffTree *)malloc( sizeof( HuffTree ) );
    hcl   = (HuffTree *)malloc( sizeof( HuffTree ) );
    if ( !w.win || !inBuf || !hl || !hd || !hcl ) { rc = SZ_ERR_MEMORY; goto done; }
    w.pos = 0;
    w.total = 0;

    o.out = out; o.mem = memSink; o.memPos = 0; o.memCap = memCap;
    o.buf = NULL; o.len = 0; o.crc = 0; o.rc = SZ_OK;
    BrInit( &br, in, compSize, ciph, inBuf );

    for ( ;; )
    {
        bfinal = (int)BrRead( &br, 1 );
        btype  = (int)BrRead( &br, 2 );
        if ( br.eof ) { rc = SZ_ERR_DATA; goto done; }

        if ( btype == 0 )
            rc = InflateStored( &br, &o, &w );
        else if ( btype == 1 )
        {
            StaticLens( llit, ldist );
            BuildHuff( hl, llit, 288 );
            BuildHuff( hd, ldist, 32 );
            rc = InflateCodes( &br, &o, &w, hl, hd );
        }
        else if ( btype == 2 )
        {
            rc = InflateDynamic( &br, hl, hd, hcl );
            if ( rc == SZ_OK ) rc = InflateCodes( &br, &o, &w, hl, hd );
        }
        else
            rc = SZ_ERR_DATA;
        if ( rc ) goto done;
        if ( bfinal ) break;
    }

    if ( OutWrite( &o, w.win, w.pos ) ) { rc = o.rc; goto done; }
    *crcOut = o.crc;
    rc = SZ_OK;

done:
    if ( w.win ) free( w.win );
    if ( inBuf ) free( inBuf );
    if ( hl )    free( hl );
    if ( hd )    free( hd );
    if ( hcl )   free( hcl );
    return rc;
}

/*===========================================================================
 * Explode (ZIP method 6, Imploded) - the old PKZIP 1.x algorithm: 2 or 3
 * Shannon-Fano trees feeding a 4K/8K sliding dictionary.  Bits are read
 * LSB-first (same BitReader as inflate); the SF trees are byte-aligned at the
 * start of the data.  General-purpose flag bit 1 = 8K dict, bit 2 = a literal
 * tree is present (3 trees); with 2 trees literals are raw 8-bit bytes.
 *===========================================================================*/
typedef struct {
    unsigned short codeval[256];      /* code (clen bits, MSB-first) per symbol */
    unsigned char  clen[256];         /* bit length per symbol                  */
    int            n;
    int            maxlen;
} SfTree;

/* Read a run-length-encoded Shannon-Fano tree and derive each symbol's code.
   The code assignment is PKWARE's (APPNOTE): symbols ordered by (length, value),
   codes handed out longest-first with a 1<<(16-len) increment. */
static int SfLoad( SfTree *t, BitReader *br, int n )
{
    int           numbytes, i, sym, run, blen, j, k, lastlen;
    unsigned char order[256];
    unsigned long code, incr;

    t->n = n; t->maxlen = 0;
    numbytes = (int)BrRead( br, 8 ) + 1;
    sym = 0;
    for ( i = 0; i < numbytes; i++ )
    {
        int by = (int)BrRead( br, 8 );
        blen = ( by & 0x0F ) + 1;
        run  = ( ( by >> 4 ) & 0x0F ) + 1;
        while ( run-- > 0 )
        {
            if ( sym >= n ) return -1;
            t->clen[sym++] = (unsigned char)blen;
        }
    }
    if ( sym != n ) return -1;

    k = 0;
    for ( blen = 1; blen <= 16; blen++ )
        for ( j = 0; j < n; j++ )
            if ( t->clen[j] == blen )
            {
                order[k++] = (unsigned char)j;
                if ( blen > t->maxlen ) t->maxlen = blen;
            }

    code = 0; incr = 0; lastlen = 0;
    for ( i = n - 1; i >= 0; i-- )
    {
        int s = order[i];
        code += incr;
        if ( t->clen[s] != lastlen )
        { lastlen = t->clen[s]; incr = 1UL << ( 16 - lastlen ); }
        t->codeval[s] = (unsigned short)( code >> ( 16 - t->clen[s] ) );
    }
    return 0;
}

static int SfDecode( SfTree *t, BitReader *br )
{
    unsigned long acc = 0;
    int nbits = 0, i;
    while ( nbits < t->maxlen )
    {
        unsigned bit = (unsigned)BrRead( br, 1 );
        if ( br->eof ) return -1;
        acc = ( acc << 1 ) | bit;            /* codes assembled MSB-first */
        nbits++;
        for ( i = 0; i < t->n; i++ )
            if ( t->clen[i] == nbits && t->codeval[i] == acc )
                return i;
    }
    return -1;
}

static int Explode( VolFile *in, FILE *out,
                    uint8_t *memSink, unsigned long memCap,
                    uint32_t compSize, uint32_t uncompSize,
                    unsigned int gpflag, uint32_t *crcOut,
                    ZipCipher *ciph )
{
    uint8_t       *window, *inBuf;
    SfTree        *litT, *lenT, *distT;
    BitReader      br;
    OutBuf         o;
    unsigned int   wpos;
    unsigned long  produced;
    int            rc, bigDict, threeTrees, distLow, minMatch;

    window = NULL; inBuf = NULL; litT = NULL; lenT = NULL; distT = NULL;
    wpos = 0; produced = 0; rc = SZ_OK;
    o.buf = NULL;

    bigDict    = ( gpflag & 2 ) ? 1 : 0;     /* bit 1: 8K (else 4K) dictionary */
    threeTrees = ( gpflag & 4 ) ? 1 : 0;     /* bit 2: literal tree present    */
    distLow    = bigDict ? 7 : 6;
    minMatch   = threeTrees ? 3 : 2;

    window = (uint8_t *)malloc( WSIZE );
    inBuf  = (uint8_t *)malloc( BR_INBUF );
    lenT   = (SfTree *)malloc( sizeof( SfTree ) );
    distT  = (SfTree *)malloc( sizeof( SfTree ) );
    o.buf  = (uint8_t *)malloc( OBUF_SIZE );
    if ( threeTrees ) litT = (SfTree *)malloc( sizeof( SfTree ) );
    if ( !window || !inBuf || !lenT || !distT || !o.buf || ( threeTrees && !litT ) )
    { rc = SZ_ERR_MEMORY; goto edone; }
    memset( window, 0, WSIZE );

    o.out = out; o.mem = memSink; o.memPos = 0; o.memCap = memCap;
    o.len = 0; o.crc = 0; o.rc = SZ_OK;
    BrInit( &br, in, compSize, ciph, inBuf );

    if ( threeTrees && SfLoad( litT, &br, 256 ) ) { rc = SZ_ERR_DATA; goto edone; }
    if ( SfLoad( lenT,  &br, 64 ) )               { rc = SZ_ERR_DATA; goto edone; }
    if ( SfLoad( distT, &br, 64 ) )               { rc = SZ_ERR_DATA; goto edone; }

    while ( produced < uncompSize )
    {
        int bit = (int)BrRead( &br, 1 );
        if ( br.eof ) { rc = SZ_ERR_DATA; goto edone; }
        if ( bit )                               /* literal */
        {
            int lit;
            if ( threeTrees )
            {
                lit = SfDecode( litT, &br );
                if ( lit < 0 ) { rc = SZ_ERR_DATA; goto edone; }
            }
            else
                lit = (int)BrRead( &br, 8 );
            window[wpos] = (uint8_t)lit;
            wpos = ( wpos + 1 ) & WSIZE_MASK;
            if ( OutByte( &o, (uint8_t)lit ) ) { rc = o.rc; goto edone; }
            produced++;
        }
        else                                     /* (length, distance) match */
        {
            unsigned long dlow = BrRead( &br, (unsigned)distLow );
            int           dhigh = SfDecode( distT, &br );
            int           len   = SfDecode( lenT, &br );
            unsigned long dist;
            int           n;

            if ( dhigh < 0 || len < 0 ) { rc = SZ_ERR_DATA; goto edone; }
            dist = ( ( (unsigned long)dhigh ) << distLow ) | dlow;
            dist += 1;
            n = len;
            if ( n == 63 ) n += (int)BrRead( &br, 8 );
            n += minMatch;
            while ( n-- > 0 && produced < uncompSize )
            {
                unsigned int  back = ( wpos + WSIZE - (unsigned int)dist ) & WSIZE_MASK;
                uint8_t       b    = window[back];
                window[wpos] = b;
                wpos = ( wpos + 1 ) & WSIZE_MASK;
                if ( OutByte( &o, b ) ) { rc = o.rc; goto edone; }
                produced++;
            }
        }
    }

    if ( OutFlush( &o ) ) { rc = o.rc; goto edone; }
    *crcOut = o.crc;

edone:
    if ( window ) free( window );
    if ( inBuf )  free( inBuf );
    if ( litT )   free( litT );
    if ( lenT )   free( lenT );
    if ( distT )  free( distT );
    if ( o.buf )  free( o.buf );
    return rc;
}

/*===========================================================================
 * ZIP container
 *===========================================================================*/
/* The per-entry tables are sized to the central directory's own entry count
 * (SZ_MAX_FILES is only the refusal limit).  Fixed tables here would cost
 * ~5 MB for every zip opened, however few files it holds. */
struct ZipArchive {
    VolFile *fp;
    long     bias;                          /* SFX stub offset bias         */
    int      numEntries;
    ZipEntry      *entries;                 /* public: name/size/crc/isDir  */
    uint32_t      *compSize;                /* extraction metadata          */
    unsigned int  *method;
    unsigned int  *flags;
    long          *localOffset;
    char          *comment;                 /* EOCD comment, NULL if none   */

    /* WinZip AES, per entry.  strength is 0 for an entry that is not AES -
     * which includes ZipCrypto entries, whose scheme carries no parameters at
     * all and needs nothing remembered here. */
    uint8_t       *aesStrength;             /* 1 = 128, 2 = 192, 3 = 256    */
    uint8_t       *aesVer;                  /* 1 = AE-1 (has CRC), 2 = AE-2 */

    /* The password, held for the life of the archive because every entry
     * needs it and the user should be asked once.  Not scrubbed on close:
     * this is a single-user DOS box with no swap file and no other process to
     * hide it from, and pretending otherwise would be security theatre. */
    char           password[ AC_MAX_PW + 1 ];
    int            havePw;
};

/* The zip's own comment: the bytes after the end-of-central-directory record,
 * which is the one place a zip keeps free text.  Read here rather than in
 * FindEndRec because FindEndRec runs on files that turn out not to be zips at
 * all, and it has no business allocating for those.  A comment of zero length
 * stays NULL, which is what "no comment" means to the caller. */
static void ZipReadComment( ZipArchive *z, long eocdPos, uint16_t len )
{
    if ( !len ) return;
    z->comment = (char *)malloc( (size_t)len + 1 );
    if ( !z->comment ) return;                     /* best effort, like names */
    if ( VolSeek( z->fp, eocdPos + (long)sizeof( EndRec ), SEEK_SET ) != 0 ||
         VolRead( z->comment, 1, len, z->fp ) != len )
    { free( z->comment ); z->comment = NULL; return; }
    z->comment[len] = '\0';
}

/*---- The largest single extraction this archive will ask for -------------- *
 * Zip is the cheap one and it is cheap by a wide margin: extraction to disk
 * streams through a fixed 32 KB sliding window, a 4 KB input buffer and (for
 * Explode) an 8 KB output buffer, and neither Inflate nor Explode allocates
 * anything that grows with the entry.  It is the same figure for a 2 KB zip
 * and a 2 GB one, which is precisely why a single program-wide memory check
 * could never have been right - see ArcMemNeeded in ARCFILE.C.
 *
 * Measured against the tracking allocator (before the table-driven inflater
 * of 2026-10-07): NASTY.ZIP peaked at 44 KB with a 32 KB largest block, which
 * is the window.  The trees - about 1.6 KB each for Inflate's, with their
 * lookup tables - are counted here rather than waved away, since on the
 * machines this matters a few KB is a real fraction.  The sum covers either
 * decompressor; each needs less.
 *
 * z MAY BE NULL, and that is load-bearing rather than mere tolerance:
 * ArcMemStartupOk asks this function what the cheapest possible extraction
 * costs before any archive has been opened, so that the "this machine
 * cannot extract anything" floor is derived from the code that does the
 * work instead of being a second constant that can drift away from it.
 *-------------------------------------------------------------------------- */
uint32_t ZipMemNeeded( ZipArchive *z )
{
    uint32_t trees = (uint32_t)( sizeof( HuffTree ) * 3 + sizeof( SfTree ) * 3 );

    (void)z;
    return (uint32_t)WSIZE + (uint32_t)BR_INBUF + (uint32_t)OBUF_SIZE + trees;
}

const char *ZipComment( ZipArchive *z )
{
    return ( z && z->comment && z->comment[0] ) ? z->comment : NULL;
}

/* Allocate the parallel entry tables for 'n' entries.  0 on failure. */
static int ZipAllocTables( ZipArchive *z, unsigned n )
{
    if ( n == 0 ) n = 1;
    z->entries     = (ZipEntry *)calloc( n, sizeof( ZipEntry ) );
    z->compSize    = (uint32_t *)calloc( n, sizeof( uint32_t ) );
    z->method      = (unsigned int *)calloc( n, sizeof( unsigned int ) );
    z->flags       = (unsigned int *)calloc( n, sizeof( unsigned int ) );
    z->localOffset = (long *)calloc( n, sizeof( long ) );
    z->aesStrength = (uint8_t *)calloc( n, sizeof( uint8_t ) );
    z->aesVer      = (uint8_t *)calloc( n, sizeof( uint8_t ) );
    return ( z->entries && z->compSize && z->method &&
             z->flags && z->localOffset && z->aesStrength && z->aesVer );
}

/*---------------------------------------------------------------------------
 * Set up the decryptor for one entry.
 *
 * Called with the file positioned at the first byte of the entry's data (just
 * past the local header).  On success the file sits at the first byte of
 * COMPRESSED data - the encryption header or salt having been consumed - and
 * *dataLen is the compressed length with the encryption overhead removed.
 * That subtraction matters: compSize in the directory counts the salt, the
 * password verifier and the authentication tag, none of which are compressed
 * data, and handing the unadjusted figure to the decompressor makes it read
 * the tag as if it were deflate codes.
 *
 * Returns SZ_ERR_PASSWORD when the entry is encrypted and no password is set -
 * the signal for the front end to prompt - and SZ_ERR_BADPASS when one is set
 * and demonstrably wrong.
 *--------------------------------------------------------------------------*/
static int CiphBegin( ZipArchive *z, int idx, ZipCipher *ciph,
                      uint32_t *dataLen )
{
    ZipEntry *e = &z->entries[idx];

    memset( ciph, 0, sizeof( *ciph ) );
    ciph->kind = CIPH_NONE;
    *dataLen   = z->compSize[idx];

    if ( !( z->flags[idx] & FLAG_ENCRYPTED ) )
        return SZ_OK;
    if ( !z->havePw )
        return SZ_ERR_PASSWORD;

    if ( z->aesStrength[idx] )
    {
        uint8_t salt[16], wantVer[2], gotVer[2];
        uint8_t cipherKey[32], macKey[32];
        int     keyBytes, saltLen, rc;
        uint32_t overhead;

        saltLen = ZipAesSaltLen( z->aesStrength[idx] );
        if ( !saltLen )
            return SZ_ERR_FORMAT;

        overhead = (uint32_t)saltLen + AES_PWVER_LEN + AES_AUTH_LEN;
        if ( *dataLen < overhead )
            return SZ_ERR_FORMAT;

        if ( VolRead( salt, 1, saltLen, z->fp ) != (size_t)saltLen )
            return SZ_ERR_READ;
        if ( VolRead( gotVer, 1, AES_PWVER_LEN, z->fp ) != AES_PWVER_LEN )
            return SZ_ERR_READ;

        rc = ZipAesDeriveKeys( z->password, salt, z->aesStrength[idx],
                               cipherKey, macKey, wantVer, &keyBytes );
        if ( rc != SZ_OK )
            return rc;                       /* AES-192: unsupported        */

        /* Two bytes of check value.  Cheap, and it means a wrong password
         * costs the user a prompt rather than a whole failed extraction. */
        if ( wantVer[0] != gotVer[0] || wantVer[1] != gotVer[1] )
            return SZ_ERR_BADPASS;

        rc = AesCtrInit( &ciph->ctr, cipherKey, keyBytes );
        if ( rc != SZ_OK )
            return rc;
        HmacSha1Init( &ciph->mac, macKey, keyBytes );
        ciph->kind = CIPH_AES;
        *dataLen  -= overhead;
        return SZ_OK;
    }

    {
        uint8_t hdr[ ZC_HDR_LEN ];

        if ( *dataLen < ZC_HDR_LEN )
            return SZ_ERR_FORMAT;
        if ( VolRead( hdr, 1, ZC_HDR_LEN, z->fp ) != ZC_HDR_LEN )
            return SZ_ERR_READ;

        ZipCryptInit( &ciph->zc, z->password );
        ZipCryptDecrypt( &ciph->zc, hdr, ZC_HDR_LEN );
        if ( !ZipCryptCheck( hdr, e->crc, e->modTime,
                             ( z->flags[idx] & FLAG_DATADESC ) ? 1 : 0 ) )
            return SZ_ERR_BADPASS;

        ciph->kind = CIPH_ZC;
        *dataLen  -= ZC_HDR_LEN;
    }
    return SZ_OK;
}

/*---------------------------------------------------------------------------
 * Finish an entry: verify the WinZip authentication tag.
 *
 * Two things make this fiddlier than "read ten bytes and compare".
 *
 * First, the tag covers EVERY ciphertext byte, and the decompressor is not
 * obliged to have read them all - inflate stops at the end-of-stream symbol
 * and can leave padding behind.  So anything unread is streamed through the
 * MAC here before finalising.  Hashing only what inflate happened to want
 * would make the check pass or fail depending on the compressor's padding,
 * which is the sort of bug that appears in one archive out of fifty.
 *
 * Second, the file has to be positioned explicitly rather than assumed: the
 * decompressor left it wherever its look-ahead stopped.
 *
 * A mismatch is reported as SZ_ERR_CRC, not SZ_ERR_BADPASS.  By this point the
 * password has already passed its own check, so the overwhelmingly likely
 * explanation is a damaged archive, and telling the user to retype a correct
 * password would send them the wrong way.
 *--------------------------------------------------------------------------*/
static int CiphFinish( ZipArchive *z, ZipCipher *ciph,
                       long dataStart, uint32_t dataLen )
{
    uint8_t tag[20], want[ AES_AUTH_LEN ], buf[512];

    if ( ciph->kind != CIPH_AES )
        return SZ_OK;

    if ( ciph->nproc < dataLen )
    {
        uint32_t left = dataLen - ciph->nproc;

        if ( VolSeek( z->fp, dataStart + (long)ciph->nproc, SEEK_SET ) != 0 )
            return SZ_ERR_READ;
        while ( left )
        {
            unsigned int n = ( left > sizeof( buf ) )
                           ? (unsigned int)sizeof( buf ) : (unsigned int)left;
            if ( VolRead( buf, 1, n, z->fp ) != n )
                return SZ_ERR_READ;
            CiphDecrypt( ciph, buf, n );    /* for the MAC; plaintext dropped */
            left -= n;
        }
    }

    if ( VolSeek( z->fp, dataStart + (long)dataLen, SEEK_SET ) != 0 )
        return SZ_ERR_READ;
    if ( VolRead( want, 1, AES_AUTH_LEN, z->fp ) != AES_AUTH_LEN )
        return SZ_ERR_READ;

    HmacSha1Final( &ciph->mac, tag );
    if ( memcmp( tag, want, AES_AUTH_LEN ) != 0 )
        return SZ_ERR_CRC;
    return SZ_OK;
}

/*---- Path helpers -------------------------------------------------------- */

/* Create every directory component of 'path' (back-slash separated).  If
 * includeLast, also create the final component as a directory. */
static void MakeDirs( const char *path, int includeLast )
{
    char  buf[SZ_MAX_NAME * 2];
    char *p;

    lstrcpyn( buf, path, sizeof( buf ) );
    p = buf;
    if ( p[0] && p[1] == ':' ) p += 2;     /* skip drive   */
    if ( *p == '\\' ) p++;                 /* skip root    */

    for ( ; *p; p++ )
        if ( *p == '\\' )
        {
            *p = '\0';
            _mkdir( buf );
            *p = '\\';
        }
    if ( includeLast )
        _mkdir( buf );
}

/* Build destDir\name, with the name made filesystem-safe (invalid characters,
 * device names, 8.3 truncation on DOS/Win32s - see ArcFsName in ARCFILE.C). */
static void BuildOut( char *dst, int dstSize,
                      const char *destDir, const char *name, int isDir )
{
    char        fsname[SZ_MAX_NAME];
    const char *s = fsname;
    int         n = 0;

    ArcFsName( fsname, sizeof( fsname ), name, isDir );
    if ( destDir && destDir[0] )
    {
        while ( destDir[n] && n < dstSize - 2 ) { dst[n] = destDir[n]; n++; }
        /* '/' counts as an already-present separator too: "C:/" is the root
         * of C: spelt the other way round, and doubling it would build a path
         * DOS cannot open (see BuildPath in SZARC.C). */
        if ( n > 0 && dst[n-1] != '\\' && dst[n-1] != '/' ) dst[n++] = '\\';
    }
    while ( *s && n < dstSize - 1 ) dst[n++] = *s++;
    dst[n] = '\0';
}

/*---- End-of-central-directory scan --------------------------------------- */
/* The EOCD sits at the very end of the file unless a zip comment follows it,
 * and a comment length is 16 bits, so the record can begin no earlier than
 * 65557 bytes from EOF - hence the size of the window searched here.
 *
 * This used to walk backwards from EOF one byte at a time with an fseek and a
 * four-byte fread per position.  On a real zip that costs little, because the
 * signature is usually found in the first probe or two; but on a file that is
 * NOT a zip the loop runs to exhaustion - 65515 seek/read pairs, measured at
 * around 12 seconds per pass under DOS/32A.  The file browser offers every
 * .exe to this parser for the sake of self-extracting archives, so that was
 * the common case, not the rare one.  Reading the tail once and scanning it in
 * memory is what SzFindStartHeader in SZARC.C already does for the 7z
 * signature; this now matches it. */
#define ZIP_EOCD_WINDOW 65556L      /* furthest back the record can start */

static int FindEndRec( VolFile *fp, EndRec *er, long *eocdPos )
{
    uint8_t       *buf;
    long           fileLen, base, want, got, i;
    int            rc = SZ_ERR_SIG;

    VolSeek( fp, 0L, SEEK_END );
    fileLen = VolTell( fp );
    if ( fileLen < (long)sizeof( EndRec ) ) return SZ_ERR_SIG;

    want = ( fileLen < ZIP_EOCD_WINDOW ) ? fileLen : ZIP_EOCD_WINDOW;
    base = fileLen - want;

    buf = (uint8_t *)malloc( (size_t)want );
    if ( !buf ) return SZ_ERR_MEMORY;

    if ( VolSeek( fp, base, SEEK_SET ) != 0 ) { free( buf ); return SZ_ERR_READ; }
    got = (long)VolRead( buf, 1, (size_t)want, fp );

    /* Highest candidate first, so a comment that happens to contain the
     * signature cannot mask the real record - same order as the old walk. */
    for ( i = got - (long)sizeof( EndRec ); i >= 0L; i-- )
    {
        if ( buf[i]=='P' && buf[i+1]=='K' && buf[i+2]==5 && buf[i+3]==6 )
        {
            EndRec cand;
            memcpy( &cand, buf + i, sizeof( EndRec ) );
            if ( cand.sig == SIG_END &&
                 base + i + (long)sizeof( EndRec ) + cand.commentLen == fileLen )
            {
                *er      = cand;
                *eocdPos = base + i;
                rc       = SZ_OK;
                break;
            }
        }
    }

    free( buf );
    return rc;
}

/*---- Open + parse central directory -------------------------------------- */
int ZipOpen( const char *path, ZipArchive **out )
{
    ZipArchive *z;
    EndRec      er;
    CentralHdr  ch;
    char        fname[SZ_MAX_NAME];
    long        eocdPos, resumePos;
    unsigned    i;
    int         rc;

    *out = NULL;

    z = (ZipArchive *)calloc( 1, sizeof( ZipArchive ) );
    if ( !z ) return SZ_ERR_MEMORY;

    /* VolOpen joins a .zip.001/.002/... set - 7-Zip splits a finished zip by
     * raw bytes, so the join IS the original file.  A true SPANNED zip is a
     * different thing entirely (.z01/.z02/.zip, per-disk offsets) and is
     * caught below by its non-zero disk numbers. */
    rc = VolOpen( path, &z->fp );
    if ( rc != SZ_OK ) { ZipClose( z ); return rc; }

    rc = FindEndRec( z->fp, &er, &eocdPos );
    if ( rc )
    {
        /* No end-of-central-directory.  Across a split set that usually means
         * the LAST volume - which is where the EOCD lives - has not been
         * copied.  But only say so if this really is a zip: a stray .001 that
         * is not an archive at all must still be reported as "not an archive",
         * so require the local-file-header magic before blaming a volume. */
        if ( rc == SZ_ERR_SIG && VolIsSet( z->fp ) )
        {
            uint8_t lfh[4];

            if ( VolSeek( z->fp, 0L, SEEK_SET ) == 0 &&
                 VolRead( lfh, 1, 4, z->fp ) == 4 &&
                 lfh[0] == 0x50 && lfh[1] == 0x4B &&
                 lfh[2] == 0x03 && lfh[3] == 0x04 )
                rc = SZ_ERR_VOLUME;
        }
        ZipClose( z ); return rc;
    }

    ZipReadComment( z, eocdPos, er.commentLen );

    if ( er.diskNum != 0 || er.diskStart != 0 )
    { ZipClose( z ); return SZ_ERR_UNSUPPORTED; }

    rc = ArcCheckEntryCount( er.entriesTotal );
    if ( rc != SZ_OK ) { ZipClose( z ); return rc; }

    if ( !ZipAllocTables( z, er.entriesTotal ) )
    { ZipClose( z ); return SZ_ERR_MEMORY; }

    /* A self-extracting EXE prefixes the archive with a stub, so stored
     * offsets are short by its size; the central directory ends where the
     * EOCD begins, giving the bias to add to every offset. */
    z->bias = ( eocdPos - (long)er.dirSize ) - (long)er.dirOffset;

    if ( VolSeek( z->fp, (long)er.dirOffset + z->bias, SEEK_SET ) != 0 )
    { ZipClose( z ); return SZ_ERR_FORMAT; }

    z->numEntries = 0;
    for ( i = 0; i < er.entriesTotal; i++ )
    {
        ZipEntry *e;
        unsigned int fnLen;
        unsigned int aesMethod;
        uint8_t      aesStrength, aesVer;
        int          j, last;

        if ( VolRead( &ch, sizeof( CentralHdr ), 1, z->fp ) != 1 )
        { ZipClose( z ); return SZ_ERR_READ; }
        if ( ch.sig != SIG_CENT )
        { ZipClose( z ); return SZ_ERR_FORMAT; }

        fnLen = ( ch.fnLen < SZ_MAX_NAME - 1 ) ? ch.fnLen : SZ_MAX_NAME - 1;
        if ( VolRead( fname, 1, fnLen, z->fp ) != fnLen )
        { ZipClose( z ); return SZ_ERR_READ; }
        fname[fnLen] = '\0';
        /* skip any of the field we clamped, plus extra + comment */
        resumePos = VolTell( z->fp ) + (long)( ch.fnLen - fnLen ) +
                    (long)ch.extraLen + (long)ch.commentLen;

        /* The extra field used to be skipped wholesale.  It cannot be any
         * more: a WinZip AES entry keeps its REAL compression method in there,
         * and its method word says 99, so skipping the extra field leaves no
         * way to decompress the entry even once it has been decrypted. */
        e = &z->entries[z->numEntries];
        aesStrength = 0;
        aesVer      = 0;
        aesMethod   = ch.method;
        if ( ch.method == METHOD_AES && ch.extraLen > 0 )
        {
            uint8_t ex[ 512 ];
            unsigned int exLen = ( ch.extraLen < sizeof( ex ) )
                               ? ch.extraLen : (unsigned int)sizeof( ex );
            long  exPos = VolTell( z->fp ) + (long)( ch.fnLen - fnLen );

            if ( VolSeek( z->fp, exPos, SEEK_SET ) == 0 &&
                 VolRead( ex, 1, exLen, z->fp ) == exLen )
            {
                unsigned int p = 0;

                /* Walk the [id][size][data] chain looking for 0x9901.  The
                 * bounds test is  p + 4 + size <= exLen  rather than the
                 * tempting  p < exLen : a truncated final header would
                 * otherwise be read past the end of the buffer. */
                while ( p + 4 <= exLen )
                {
                    unsigned int id  = ex[p] | ( (unsigned int)ex[p+1] << 8 );
                    unsigned int siz = ex[p+2] | ( (unsigned int)ex[p+3] << 8 );

                    if ( p + 4 + siz > exLen ) break;
                    if ( id == EXTRA_AES && siz >= 7 )
                    {
                        aesVer      = ex[p+4];      /* 1 = AE-1, 2 = AE-2  */
                        aesStrength = ex[p+8];
                        aesMethod   = ex[p+9] |
                                      ( (unsigned int)ex[p+10] << 8 );
                        break;
                    }
                    p += 4 + siz;
                }
            }
        }
        /* Bit 11 marks a UTF-8 name: into the code page, the way RAR5, CAB
         * and 7z names go.  Any other name is taken as stored. */
        if ( ch.flags & 0x0800 )
            ArcUtf8Name( fname, (int)strlen( fname ), e->name, SZ_MAX_NAME );
        else
        {
            for ( j = 0; fname[j]; j++ )
                e->name[j] = fname[j];
            e->name[j] = '\0';
        }
        for ( j = 0; e->name[j]; j++ )
            if ( e->name[j] == '/' ) e->name[j] = '\\';
#if defined(_WIN32)
        /* A name made on MS-DOS, OS/2 or NT is in the OEM code page - PKZIP
         * and every DOS tool wrote it that way, and so does ZIPWRITE.C -
         * while a Win32 file name is ANSI.  The two only differ above 127,
         * and only a name with an accent in it would ever show it, but that
         * one would extract as the wrong file.  Bit 11 marks a UTF-8 name,
         * which is neither and was converted above. */
        if ( !( ch.flags & 0x0800 ) )
        {
            unsigned host = (unsigned)( ch.verMade >> 8 );
            if ( host == 0 || host == 6 || host == 11 || host == 14 )
                OemToCharBuff( e->name, e->name, (DWORD)strlen( e->name ) );
        }
#endif

        last = j - 1;
        e->isDir = ( last >= 0 && e->name[last] == '\\' );
        if ( e->isDir ) e->name[last] = '\0';     /* drop trailing slash */

        e->size       = ch.uncompSize;
        e->packed     = ch.compSize;
        e->crc        = ch.crc32;
        /* For an AES entry these are the REAL method, not 99, so the list view
         * says "Deflate" and the dispatch below needs no special case. */
        e->methodCode = (int)aesMethod;
        e->modDate    = ch.modDate;
        e->modTime    = ch.modTime;
        e->attrib     = ch.extAttr;
        {
            /* FAT, HPFS, NTFS (10 in PKWARE's list, 11 in Info-ZIP's and
             * 7-Zip's), VFAT.  Anything else keeps a mode, or nothing. */
            unsigned host = (unsigned)( ch.verMade >> 8 );
            e->dosAttr = ( host == 0 || host == 6 || host == 10 ||
                           host == 11 || host == 14 );
        }
        z->compSize[z->numEntries]    = ch.compSize;
        z->method[z->numEntries]      = aesMethod;
        z->aesStrength[z->numEntries] = aesStrength;
        z->aesVer[z->numEntries]      = aesVer;
        z->flags[z->numEntries]       = ch.flags;
        z->localOffset[z->numEntries] = ch.localOffset;
        z->numEntries++;

        VolSeek( z->fp, resumePos, SEEK_SET );
    }

    *out = z;
    return SZ_OK;
}

int ZipNumEntries( ZipArchive *z )
{
    return z ? z->numEntries : 0;
}

int ZipVolumeCount( ZipArchive *z )
{
    return ( z && z->fp ) ? VolCount( z->fp ) : 1;
}

const ZipEntry *ZipGetEntry( ZipArchive *z, int index )
{
    if ( !z || index < 0 || index >= z->numEntries ) return NULL;
    return &z->entries[index];
}

/*---- Extract one entry by index ------------------------------------------ */
static int ZipExtractIndex( ZipArchive *z, int idx, const char *destDir )
{
    ZipEntry     *e = &z->entries[idx];
    LocalHdr      lh;
    char          outPath[SZ_MAX_NAME * 4];
    FILE         *out;
    uint32_t      crc, remain, wrote;
    unsigned int  toRead;
    uint8_t       buf[512];
    int           rc;
    ZipCipher     ciph;
    uint32_t      dataLen;
    long          dataStart;

    /* destDir == NULL means "test only": decode + CRC-check but write nothing. */
    if ( destDir )
    {
        BuildOut( outPath, sizeof( outPath ), destDir, e->name, e->isDir );
        /* The name may have produced nothing to create - an entry that is
         * just "." - or the user may have skipped or cancelled at the 8.3
         * prompt.  See ArcNameVerdict in ARCDEFS.H. */
        if ( ArcNameVerdict() == ARC_NAME_ABORT ) return SZ_ERR_CANCEL;
        if ( ArcNameVerdict() == ARC_NAME_SKIP )  return SZ_OK;
    }

    if ( e->isDir )
    {
        if ( destDir && !ArcFlattenPaths() )
        {
            MakeDirs( outPath, 1 );
            if ( e->dosAttr ) SetFileDosAttr( outPath, e->attrib, 1 );
        }
        return SZ_OK;
    }
    if ( destDir && !ArcWantWrite( outPath ) )
        return SZ_OK;                  /* exists and the user chose to keep it */

    if ( z->method[idx] != METHOD_STORE &&
         z->method[idx] != METHOD_DEFLATE &&
         z->method[idx] != METHOD_IMPLODE )               return SZ_ERR_UNSUPPORTED;

    /* The local header repeats the name/extra fields; read it to find where
     * the compressed data actually starts (extra fields can differ from the
     * central directory copy). */
    if ( VolSeek( z->fp, z->localOffset[idx] + z->bias, SEEK_SET ) != 0 )
        return SZ_ERR_READ;
    if ( VolRead( &lh, sizeof( LocalHdr ), 1, z->fp ) != 1 )
        return SZ_ERR_READ;
    if ( lh.sig != SIG_LOCAL )
        return SZ_ERR_FORMAT;
    if ( VolSeek( z->fp, (long)lh.fnLen + (long)lh.extraLen, SEEK_CUR ) != 0 )
        return SZ_ERR_READ;

    /* Decryption is set up BEFORE the output file is created, so that a
     * missing or wrong password leaves no zero-length file behind. */
    rc = CiphBegin( z, idx, &ciph, &dataLen );
    if ( rc != SZ_OK ) return rc;
    dataStart = VolTell( z->fp );

    if ( destDir )
    {
        MakeDirs( outPath, 0 );
        out = fopen( outPath, "wb" );
        if ( !out ) return SZ_ERR_WRITE;
    }
    else
        out = NULL;

    rc  = SZ_OK;
    crc = 0;
    if ( z->method[idx] == METHOD_STORE )
    {
        remain = e->size;
        wrote  = 0;
        while ( remain > 0 )
        {
            toRead = ( remain > 512UL ) ? 512U : (unsigned int)remain;
            if ( VolRead( buf, 1, toRead, z->fp ) != toRead ) { rc = SZ_ERR_READ;  break; }
            CiphDecrypt( &ciph, buf, toRead );
            crc = UpdateCrc( crc, buf, toRead );
            if ( out && fwrite( buf, 1, toRead, out ) != toRead ) { rc = SZ_ERR_WRITE; break; }
            remain -= toRead;
            wrote  += toRead;
        }
    }
    else if ( z->method[idx] == METHOD_IMPLODE )
    {
        rc = Explode( z->fp, out, NULL, 0, dataLen, e->size,
                      z->flags[idx], &crc, &ciph );
    }
    else
    {
        rc = Inflate( z->fp, out, NULL, 0, dataLen, e->size, &crc, &ciph );
    }

    if ( out ) fclose( out );

    if ( rc == SZ_OK )
        rc = CiphFinish( z, &ciph, dataStart, dataLen );

    /* AE-2 does not store a CRC - the field is written as zero - so checking
     * it would fail every correct AE-2 entry.  The authentication tag that
     * CiphFinish just verified is the integrity check for those. */
    if ( rc == SZ_OK && z->aesVer[idx] != 2 && crc != e->crc )
        rc = SZ_ERR_CRC;
    if ( rc == SZ_OK )
    {
        if ( destDir )
        {
            SetFileDosMTime( outPath, e->modDate, e->modTime );
            if ( e->dosAttr ) SetFileDosAttr( outPath, e->attrib, 0 );
        }
    }
    else if ( destDir )
        remove( outPath );          /* don't leave a corrupt/partial file */
    return rc;
}

/* Decompress one entry wholly into memory (for unwrapping a .imz disk image). */
int ZipExtractToMemory( ZipArchive *z, int index,
                        uint8_t **outBuf, uint32_t *outLen )
{
    ZipEntry     *e;
    LocalHdr      lh;
    uint8_t      *buf;
    uint32_t      crc = 0;
    int           rc;
    ZipCipher     ciph;
    uint32_t      dataLen;
    long          dataStart;

    *outBuf = NULL;
    *outLen = 0;
    if ( !z || index < 0 || index >= z->numEntries ) return SZ_ERR_FORMAT;

    e = &z->entries[index];
    if ( e->isDir )                                       return SZ_ERR_FORMAT;
    if ( z->method[index] != METHOD_STORE &&
         z->method[index] != METHOD_DEFLATE &&
         z->method[index] != METHOD_IMPLODE )             return SZ_ERR_UNSUPPORTED;

    if ( VolSeek( z->fp, z->localOffset[index] + z->bias, SEEK_SET ) != 0 )
        return SZ_ERR_READ;
    if ( VolRead( &lh, sizeof( LocalHdr ), 1, z->fp ) != 1 )
        return SZ_ERR_READ;
    if ( lh.sig != SIG_LOCAL )
        return SZ_ERR_FORMAT;
    if ( VolSeek( z->fp, (long)lh.fnLen + (long)lh.extraLen, SEEK_CUR ) != 0 )
        return SZ_ERR_READ;

    rc = CiphBegin( z, index, &ciph, &dataLen );
    if ( rc != SZ_OK ) return rc;
    dataStart = VolTell( z->fp );

    buf = (uint8_t *)malloc( e->size ? e->size : 1 );
    if ( !buf ) return SZ_ERR_MEMORY;

    if ( z->method[index] == METHOD_STORE )
    {
        if ( e->size && VolRead( buf, 1, e->size, z->fp ) != e->size )
        { free( buf ); return SZ_ERR_READ; }
        CiphDecrypt( &ciph, buf, e->size );
        crc = UpdateCrc( 0, buf, e->size );
        rc  = SZ_OK;
    }
    else if ( z->method[index] == METHOD_IMPLODE )
    {
        rc = Explode( z->fp, NULL, buf, e->size,
                      dataLen, e->size, z->flags[index], &crc, &ciph );
        if ( rc != SZ_OK ) { free( buf ); return rc; }
    }
    else
    {
        rc = Inflate( z->fp, NULL, buf, e->size,
                      dataLen, e->size, &crc, &ciph );
        if ( rc != SZ_OK ) { free( buf ); return rc; }
    }

    rc = CiphFinish( z, &ciph, dataStart, dataLen );
    if ( rc != SZ_OK ) { free( buf ); return rc; }

    if ( z->aesVer[index] != 2 && crc != e->crc )
    { free( buf ); return SZ_ERR_CRC; }

    *outBuf = buf;
    *outLen = e->size;
    return SZ_OK;
}

int ZipExtractAll( ZipArchive *z, const char *destDir,
                   SzProgress prog, void *user )
{
    int i, rc;
    if ( !z ) return SZ_ERR_FORMAT;
    for ( i = 0; i < z->numEntries; i++ )
    {
        if ( !z->entries[i].name[0] ) continue;
        if ( prog && !prog( user, i, z->numEntries, z->entries[i].name ) )
            return SZ_ERR_CANCEL;
        rc = ZipExtractIndex( z, i, destDir );
        if ( rc ) return rc;
    }
    return SZ_OK;
}

int ZipExtractItems( ZipArchive *z, const int *indices, int count,
                     const char *destDir, SzProgress prog, void *user )
{
    int k, idx, rc;
    if ( !z ) return SZ_ERR_FORMAT;
    for ( k = 0; k < count; k++ )
    {
        idx = indices[k];
        if ( idx < 0 || idx >= z->numEntries ) continue;
        if ( !z->entries[idx].name[0] ) continue;
        if ( prog && !prog( user, idx, z->numEntries, z->entries[idx].name ) )
            return SZ_ERR_CANCEL;
        rc = ZipExtractIndex( z, idx, destDir );
        if ( rc ) return rc;
    }
    return SZ_OK;
}

void ZipClose( ZipArchive *z )
{
    if ( z )
    {
        if ( z->fp )          VolClose( z->fp );
        if ( z->entries )     free( z->entries );
        if ( z->compSize )    free( z->compSize );
        if ( z->method )      free( z->method );
        if ( z->flags )       free( z->flags );
        if ( z->localOffset ) free( z->localOffset );
        if ( z->comment )     free( z->comment );
        if ( z->aesStrength ) free( z->aesStrength );
        if ( z->aesVer )      free( z->aesVer );
        free( z );
    }
}

/*---- Password ------------------------------------------------------------ */

void ZipSetPassword( ZipArchive *z, const char *pw )
{
    if ( !z ) return;

    if ( !pw || !pw[0] )
    {
        z->password[0] = '\0';
        z->havePw      = 0;
        return;
    }

    strncpy( z->password, pw, AC_MAX_PW );
    z->password[ AC_MAX_PW ] = '\0';
    z->havePw = 1;
}

int ZipEntryEncrypted( ZipArchive *z, int index )
{
    if ( !z || index < 0 || index >= z->numEntries ) return 0;
    return ( z->flags[index] & FLAG_ENCRYPTED ) ? 1 : 0;
}

int ZipNeedsPassword( ZipArchive *z )
{
    int i;

    if ( !z ) return 0;
    for ( i = 0; i < z->numEntries; i++ )
        if ( z->flags[i] & FLAG_ENCRYPTED )
            return 1;
    return 0;
}

/*===========================================================================
 * Deleting entries (ArcDeleteItems in ARCFILE.H)
 *
 * Every zip entry stands alone - its local header, its data, and a data
 * descriptor if it has one - so the entries kept are copied across byte for
 * byte, encrypted or not, and only the central directory is written anew,
 * with each local header's new offset in it.
 *
 * An entry's bytes run from its local header to the next local header in
 * the file, or to the central directory after the last one.  Taking the
 * span that way, rather than adding up header + name + extra + packed size,
 * is what carries a data descriptor along without having to decide whether
 * one is there (bit 3 says it may be, and some writers leave out its
 * signature).
 *
 * A self-extracting zip keeps its stub: everything before the first local
 * header goes across first, unchanged, and the offsets written keep the
 * same bias as the old ones had - so a stub that expects offsets from the
 * start of the .exe, and one that expects them from the start of the zip,
 * both still find their entries.
 *===========================================================================*/

#define ZDEL_BUF  32768U

typedef struct {
    long off;                   /* local header offset, as stored */
    int  idx;                   /* the entry                      */
} ZipSpan;

static int SpanCmp( const void *pa, const void *pb )
{
    const ZipSpan *sa = (const ZipSpan *)pa;
    const ZipSpan *sb = (const ZipSpan *)pb;

    if ( sa->off != sb->off ) return ( sa->off < sb->off ) ? -1 : 1;
    return sa->idx - sb->idx;
}

static void ZPut16( uint8_t *p, uint32_t v ) { p[0] = (uint8_t)v; p[1] = (uint8_t)( v >> 8 ); }
static void ZPut32( uint8_t *p, uint32_t v )
{
    ZPut16( p, v & 0xFFFFUL );
    ZPut16( p + 2, v >> 16 );
}
static uint32_t ZGet16( const uint8_t *p ) { return (uint32_t)p[0] | ( (uint32_t)p[1] << 8 ); }
static uint32_t ZGet32( const uint8_t *p ) { return ZGet16( p ) | ( ZGet16( p + 2 ) << 16 ); }

typedef struct {
    ArcCompProgress prog;
    void           *user;
    uint32_t        doneBytes, totalBytes;
} ZipDelProg;

static int ZipDelTick( ZipDelProg *zp, int index, int count, const char *name )
{
    if ( !zp->prog ) return 1;
    return zp->prog( zp->user, index, count, name,
                     zp->doneBytes / 1024, zp->totalBytes / 1024 );
}

/* Copy 'len' bytes from 'from' in the archive to the end of 'out'. */
static int ZipCopyRange( ZipArchive *z, long from, uint32_t len, FILE *out,
                         uint8_t *buf, ZipDelProg *zp, int index, int count,
                         const char *name )
{
    if ( VolSeek( z->fp, from, SEEK_SET ) != 0 ) return SZ_ERR_READ;
    while ( len > 0 )
    {
        uint32_t part = ( len > ZDEL_BUF ) ? ZDEL_BUF : len;

        if ( VolRead( buf, 1, part, z->fp ) != part ) return SZ_ERR_READ;
        if ( fwrite( buf, 1, (size_t)part, out ) != (size_t)part )
            return SZ_ERR_WRITE;
        len -= part;
        zp->doneBytes += part;
        if ( !ZipDelTick( zp, index, count, name ) ) return SZ_ERR_CANCEL;
    }
    return SZ_OK;
}

int ZipDeleteWrite( ZipArchive *z, const uint8_t *del, FILE *out,
                    ArcCompProgress prog, void *user, const char **why )
{
    EndRec      er;
    ZipDelProg  zp;
    ZipSpan    *spans = NULL;
    uint8_t    *cdir = NULL, *buf = NULL;
    long       *newOff = NULL;
    uint32_t   *recPos = NULL;
    long        eocdPos, cdStart, first, outPos;
    uint32_t    pos, cdOutSize;
    int         n = z->numEntries, kept = 0, done = 0, i, k, rc;
    uint8_t     eocd[22];

    (void)why;
    /* Nothing in a single-file zip stops an entry from going. */
    if ( !del || !out ) return SZ_OK;

    zp.prog = prog;
    zp.user = user;
    zp.doneBytes = zp.totalBytes = 0;

    rc = FindEndRec( z->fp, &er, &eocdPos );
    if ( rc != SZ_OK ) return rc;
    if ( (int)er.entriesTotal != n ) return SZ_ERR_FORMAT;
    cdStart = (long)er.dirOffset + z->bias;

    rc = SZ_ERR_MEMORY;
    cdir   = (uint8_t *)malloc( er.dirSize ? (size_t)er.dirSize : 1 );
    buf    = (uint8_t *)malloc( ZDEL_BUF );
    spans  = (ZipSpan *)malloc( sizeof( ZipSpan ) * ( n ? n : 1 ) );
    newOff = (long *)malloc( sizeof( long ) * ( n ? n : 1 ) );
    recPos = (uint32_t *)malloc( sizeof( uint32_t ) * ( n ? n : 1 ) );
    if ( !cdir || !buf || !spans || !newOff || !recPos ) goto done;

    /* The central directory again, whole and raw: the records kept go out
     * with only their offset changed. */
    rc = SZ_ERR_READ;
    if ( VolSeek( z->fp, cdStart, SEEK_SET ) != 0 ) goto done;
    if ( VolRead( cdir, 1, er.dirSize, z->fp ) != er.dirSize ) goto done;

    rc = SZ_ERR_FORMAT;
    for ( pos = 0, i = 0; i < n; i++ )
    {
        uint32_t recLen;

        if ( er.dirSize - pos < 46 || ZGet32( cdir + pos ) != SIG_CENT ) goto done;
        recLen = 46 + ZGet16( cdir + pos + 28 ) + ZGet16( cdir + pos + 30 ) +
                 ZGet16( cdir + pos + 32 );
        if ( recLen > er.dirSize - pos ) goto done;
        recPos[i]    = pos;
        spans[i].off = (long)ZGet32( cdir + pos + 42 );
        spans[i].idx = i;
        pos += recLen;
    }
    qsort( spans, (size_t)n, sizeof( ZipSpan ), SpanCmp );

    /* Work to do: the bytes of every entry kept. */
    for ( k = 0; k < n; k++ )
    {
        long end = ( k + 1 < n ) ? spans[k + 1].off : (long)er.dirOffset;
        if ( end < spans[k].off ) goto done;
        if ( !del[spans[k].idx] )
        {
            kept++;
            zp.totalBytes += (uint32_t)( end - spans[k].off );
        }
    }

    /* The stub, or whatever else sits in front of the first entry. */
    first = ( n > 0 ) ? spans[0].off + z->bias : cdStart;
    if ( first < 0 ) goto done;
    zp.totalBytes += (uint32_t)first + er.commentLen;
    rc = ZipCopyRange( z, 0L, (uint32_t)first, out, buf, &zp, 0, kept, "" );
    if ( rc != SZ_OK ) goto done;
    outPos = first;

    /* The entries kept, in the order they lie in the file. */
    for ( k = 0; k < n; k++ )
    {
        int  idx = spans[k].idx;
        long end = ( k + 1 < n ) ? spans[k + 1].off : (long)er.dirOffset;

        if ( del[idx] ) continue;
        newOff[idx] = outPos - z->bias;
        rc = ZipCopyRange( z, spans[k].off + z->bias,
                           (uint32_t)( end - spans[k].off ), out, buf, &zp,
                           done, kept, z->entries[idx].name );
        if ( rc != SZ_OK ) goto done;
        outPos += end - spans[k].off;
        done++;
    }

    /* The new central directory, in the old one's order. */
    rc = SZ_ERR_WRITE;
    cdOutSize = 0;
    for ( i = 0; i < n; i++ )
    {
        uint8_t *rec = cdir + recPos[i];
        uint32_t recLen = 46 + ZGet16( rec + 28 ) + ZGet16( rec + 30 ) +
                        ZGet16( rec + 32 );

        if ( del[i] ) continue;
        ZPut32( rec + 42, (uint32_t)newOff[i] );
        if ( fwrite( rec, 1, (size_t)recLen, out ) != (size_t)recLen ) goto done;
        cdOutSize += recLen;
    }

    /* And the end record, with the comment the archive already had. */
    memset( eocd, 0, sizeof( eocd ) );
    ZPut32( eocd, SIG_END );
    ZPut16( eocd + 8, (uint32_t)kept );
    ZPut16( eocd + 10, (uint32_t)kept );
    ZPut32( eocd + 12, cdOutSize );
    ZPut32( eocd + 16, (uint32_t)( outPos - z->bias ) );
    ZPut16( eocd + 20, er.commentLen );
    if ( fwrite( eocd, 1, sizeof( eocd ), out ) != sizeof( eocd ) ) goto done;
    rc = SZ_OK;
    if ( er.commentLen )
        rc = ZipCopyRange( z, eocdPos + 22, er.commentLen, out, buf, &zp,
                           kept, kept, "" );

done:
    free( cdir );
    free( buf );
    free( spans );
    free( newOff );
    free( recPos );
    return rc;
}
