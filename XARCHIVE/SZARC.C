/*===========================================================================
 * SZARC.C  -  7z archive parsing and extraction (LZMA / LZMA2 / Copy + BCJ)
 * Target: MSVC 2.2  Win32s
 *===========================================================================*/

#include <windows.h>     /* WideCharToMultiByte */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <direct.h>      /* _mkdir */

#include "szarc.h"
#include "lzmadec.h"
#include "crc32.h"
#include "arccryp.h"    /* AES-256-CBC + the 7z key derivation */
#include "platform.h"   /* SetFileMTime */
#include "volio.h"      /* .7z.001/.002/... joined into one stream */
#include "arccompi.h"   /* HBuf, BcjEnc, SzwDictFor: deleting writes a header */
#include "lzmaenc.h"    /* and can compress a folder again */
#include "aes.h"
#include "sha.h"
#include <time.h>

/*---- 7z property IDs ----------------------------------------------------- */
#define k7zEnd                  0x00
#define k7zHeader               0x01
#define k7zArchiveProperties    0x02
#define k7zAdditionalStreams    0x03
#define k7zMainStreamsInfo      0x04
#define k7zFilesInfo            0x05
#define k7zPackInfo             0x06
#define k7zUnpackInfo           0x07
#define k7zSubStreamsInfo       0x08
#define k7zSize                 0x09
#define k7zCRC                  0x0A
#define k7zFolder               0x0B
#define k7zCodersUnpackSize     0x0C
#define k7zNumUnpackStream      0x0D
#define k7zEmptyStream          0x0E
#define k7zEmptyFile            0x0F
#define k7zAnti                 0x10
#define k7zName                 0x11
#define k7zCTime                0x12
#define k7zATime                0x13
#define k7zMTime                0x14
#define k7zWinAttributes        0x15
#define k7zEncodedHeader        0x17

/* "Main" coders (read the packed stream) */
#define SZ_M_COPY   0
#define SZ_M_LZMA   1
#define SZ_M_LZMA2  2

/* Optional filter coder applied to the main coder's output */
#define SZ_F_NONE     0
#define SZ_F_BCJ_X86  1
#define SZ_F_DELTA    2         /* each byte plus the one a frame back       */

/* Coder kinds, as recognised from the coder id while parsing a folder. */
#define SZ_C_UNKNOWN  0         /* parsed structurally, cannot be decoded    */
#define SZ_C_COPY     1
#define SZ_C_LZMA     2
#define SZ_C_LZMA2    3
#define SZ_C_BCJ_X86  4
#define SZ_C_BCJ2     5
#define SZ_C_DELTA    7         /* 03: one property byte, the frame size - 1 */
#define SZ_C_AES      6         /* 06F10701: AES-256-CBC over the packed
                                 * stream.  Unlike every other coder here it
                                 * is not a codec at all - it changes no
                                 * lengths and produces no structure, it just
                                 * unwraps the bytes on their way in.       */

/* The AES coder's properties are far bigger than any codec's: a cycles-power
 * byte, a sizes byte, then up to 16 bytes of salt and 16 of IV.  Coder props
 * used to be 8 bytes because LZMA needs 5. */
#define SZ_MAX_CODER_PROPS  40

/* A folder record: room for four coders with AES-sized properties. */
#define SZ_FOLDER_RAW_MAX   256

/* The staging buffer of each filter stage in extraction (BCJ, Delta, BCJ2's
 * output), and of a stored folder's copy.  The memory estimate counts BCJ2's. */
#define SZ_BCJ_BUF   32768

/*---- Internal structures ------------------------------------------------- *
 * A folder is a small graph of coders.  Every coder is parsed STRUCTURALLY,
 * whatever its id: the layout (coder count, per-coder in/out stream counts,
 * bind pairs, packed-stream indices) is self-describing and independent of
 * the codec, so an unknown coder can be stepped over without losing the
 * reader's place in the header.  Only after the whole folder is parsed do we
 * ask whether it can actually be DECODED; if not, 'unsupported' is set and
 * the archive still opens and lists, with just that folder's entries failing
 * at extract time.  This is what keeps one PPMd or encrypted folder from
 * making the entire archive unopenable.
 *
 * Three shapes are decodable:
 *   1 coder    - Copy / LZMA / LZMA2 straight from the packed stream.
 *   2 coders   - the above plus a filter over its output, bound so the main
 *                coder's output feeds the filter's input: BCJ x86, or Delta
 *                (what 7-Zip puts in front of a .wav of its own accord).
 *   4 coders   - BCJ2: three coders producing the main, call and jump
 *                streams, plus the BCJ2 coder itself whose fourth input is
 *                the raw range-coder packed stream.
 *-------------------------------------------------------------------------- */
typedef struct {
    int      kind;          /* SZ_C_*                                        */
    uint8_t  props[SZ_MAX_CODER_PROPS];
    uint32_t propsSize;
    uint32_t numIn, numOut;
    uint32_t firstIn;       /* folder-local index of this coder's first in   */
    uint32_t firstOut;      /*   and first out stream                        */
    uint32_t unpackSize;    /* size of its output stream                     */
} SzCoder;

typedef struct {
    int      method;          /* SZ_M_COPY / SZ_M_LZMA / SZ_M_LZMA2          */
    int      filter;          /* SZ_F_NONE / SZ_F_BCJ_X86 / SZ_F_DELTA       */
    unsigned deltaDist;       /* SZ_F_DELTA: the frame size, 1..256          */
    uint8_t  props[8];
    uint32_t propsSize;
    uint32_t numCoders;
    uint32_t mainOutLocal;    /* out-stream index (0-based, folder-local) of */
    uint32_t finalOutLocal;   /*   the main coder and the final output       */
    uint32_t mainUnpackSize;  /* main coder output size (LZMA decode buffer) */
    uint32_t unpackSize;      /* folder final output size                    */
    int      hasCrc;
    uint32_t crc;

    /* AES, when the folder's packed stream is wrapped in the 06F10701 coder.
     * The props carry the salt, the IV and the iteration count, so they are
     * kept whole and turned into a key only at decode time - deriving one is
     * expensive enough (half a million SHA-256 rounds at the 7-Zip default)
     * that doing it while merely LISTING an archive would be felt. */
    int      encrypted;
    uint8_t  aesProps[SZ_MAX_CODER_PROPS];
    uint32_t aesPropsSize;

    /* Generic structure, filled for every folder including unsupported ones */
    int      unsupported;   /* 1 = parsed but not decodable                  */
    SzCoder  coders[SZ_MAX_CODERS];
    uint32_t numOutStreams; /* total across coders (CodersUnpackSize count)  */
    uint32_t numInStreams;
    uint32_t numPackStreams;/* packed streams this folder consumes           */
    uint32_t firstPackStream;/* index of the first, into a->packSizes[]      */
    int      firstEntry;    /* first entry stored in this folder, -1 none    */
    /* packed stream n (folder-relative) feeds folder in-stream packToIn[n] */
    uint32_t packToIn[SZ_MAX_FOLDER_STRMS];
    /* bind pair b joins out-stream bpOut[b] to in-stream bpIn[b] */
    uint32_t numBindPairs;
    uint32_t bpIn[SZ_MAX_FOLDER_STRMS];
    uint32_t bpOut[SZ_MAX_FOLDER_STRMS];
    int      hasFinalOut;   /* exactly one unbound out-stream was found      */

    /* BCJ2 wiring, valid when isBcj2.  Each is a coder index, except rcPack
     * which is a folder-relative packed stream index. */
    int      isBcj2;
    int      bcj2Main, bcj2Call, bcj2Jump;
    uint32_t bcj2RcPack;

    /* The folder's record as it stood in the header, and the size of every
     * coder output, so that deleting can write a folder it keeps whole back
     * exactly as it found it - including one it could not decode.  rawLen 0:
     * the record was longer than raw[], and the folder cannot be copied. */
    uint8_t  raw[SZ_FOLDER_RAW_MAX];
    uint32_t rawLen;
    uint32_t outSizes[SZ_MAX_FOLDER_STRMS];
} SzFolder;

struct SzArchive {
    VolFile    *fp;
    uint32_t baseOffset;                    /* body start (past start hdr)  */

    uint32_t packPos;
    uint32_t numPackStreams;
    uint32_t packSizes[SZ_MAX_PACKSTREAMS];
    uint32_t packOffset[SZ_MAX_PACKSTREAMS];/* base-relative cumulative     */

    uint32_t numFolders;
    SzFolder folders[SZ_MAX_FOLDERS];
    uint32_t numUnpack[SZ_MAX_FOLDERS];     /* substreams per folder        */

    /* The entry table is sized to the archive's actual file count once the
     * header declares it (SZ_MAX_FILES is only the refusal limit).  A fixed
     * table here would cost ~4.8 MB for every archive opened, however small. */
    int      numEntries;
    SzEntry *entries;

    /* The password, set before opening when the header itself is encrypted and
     * otherwise before extracting.  Held for the archive's lifetime: one
     * password covers every folder, and the key derivation is far too slow to
     * repeat per entry. */
    char     password[ AC_MAX_PW + 1 ];
    int      havePw;

    /* For deleting.  The names as the header had them, UTF-16 and each with
     * its terminator, since the converted ones in 'entries' can have lost
     * characters this code page lacks; nameOff[i] is entry i's start in
     * nameBlob.  hdrEncrypted: the header was AES-encrypted (-mhe), so the
     * one written in its place must be too. */
    uint8_t  *nameBlob;
    uint32_t  nameBlobLen;
    uint32_t *nameOff;
    int       hdrEncrypted;
};

/* Declared here, defined down with the streaming reader: DecodeFolder needs it
 * hundreds of lines before that point.  Watcom would accept the implicit
 * declaration in C89 and quietly assume the wrong prototype; saying it out
 * loud is what keeps the two builds agreeing. */
static int SzFolderKey( SzArchive *a, const SzFolder *fo, AesCbcState *cbc );

/* The same for the BCJ2 helper the memory estimate (SzFolderMemCost) asks,
 * defined with the streaming reader that it serves. */
static int SzCoderPackIndex( SzArchive *a, SzFolder *fo, int coderIdx );

/*---- Buffer reader over the (decoded) header ----------------------------- */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    int            err;
} CRdr;

typedef struct {
    uint32_t folder;
    uint32_t size;
    uint32_t offsetInFolder;
    int      hasCrc;
    uint32_t crc;
} SzSub;

typedef struct {
    CRdr        rd;
    SzArchive  *a;
    uint32_t    numSubs;

    /* Header-parsing scratch, grown on demand to the substream / file count the
     * header declares (PsEnsure).  These must NOT be function locals: the DOS
     * build's whole stack is 128K, and one frame holding two full-size ones
     * would overflow it before a byte is parsed.  They live in this (heap)
     * parse context rather than in file statics so that the two contexts SzOpen
     * keeps alive at once - the outer archive and the encoded header - cannot
     * tread on each other. */
    uint32_t    cap;                /* elements allocated in each array below  */
    SzSub      *subs;               /* substream table from SubStreamsInfo     */
    uint8_t    *bitsA;              /* substream CRC-defined / emptyStream     */
    uint8_t    *bitsB;              /* emptyFile                               */
    uint8_t    *bitsC;              /* per-property "defined" bit vector        */
    uint32_t   *crcTmp;             /* substream CRC digests                   */
} ParseState;

/* Release a parse context and its scratch. */
static void PsFree( ParseState *ps )
{
    if ( !ps ) return;
    if ( ps->subs )   free( ps->subs );
    if ( ps->bitsA )  free( ps->bitsA );
    if ( ps->bitsB )  free( ps->bitsB );
    if ( ps->bitsC )  free( ps->bitsC );
    if ( ps->crcTmp ) free( ps->crcTmp );
    free( ps );
}

/* Make room for at least 'n' substreams / files in the scratch arrays.  Grows
 * only (an earlier phase's contents stay valid and in place), and reallocs so
 * the substream table built by SubStreamsInfo survives the later growth that
 * FilesInfo may ask for. */
static int PsEnsure( ParseState *ps, uint32_t n )
{
    SzSub    *ns;
    uint8_t  *nA, *nB, *nC;
    uint32_t *nCrc;

    {
        int vrc = ArcCheckEntryCount( n );
        if ( vrc != SZ_OK ) return vrc;
    }
    if ( n < 16 ) n = 16;               /* avoid a run of tiny reallocs, and
                                           keep the scratch non-NULL even for
                                           an archive with no files at all */
    if ( n <= ps->cap ) return SZ_OK;

    ns = (SzSub *)realloc( ps->subs, n * sizeof( SzSub ) );
    if ( !ns ) return SZ_ERR_MEMORY;
    ps->subs = ns;

    nA = (uint8_t *)realloc( ps->bitsA, n );
    if ( !nA ) return SZ_ERR_MEMORY;
    ps->bitsA = nA;

    nB = (uint8_t *)realloc( ps->bitsB, n );
    if ( !nB ) return SZ_ERR_MEMORY;
    ps->bitsB = nB;

    nC = (uint8_t *)realloc( ps->bitsC, n );
    if ( !nC ) return SZ_ERR_MEMORY;
    ps->bitsC = nC;

    nCrc = (uint32_t *)realloc( ps->crcTmp, n * sizeof( uint32_t ) );
    if ( !nCrc ) return SZ_ERR_MEMORY;
    ps->crcTmp = nCrc;

    ps->cap = n;
    return SZ_OK;
}

static uint8_t RdByte( CRdr *r )
{
    if ( r->p >= r->end ) { r->err = 1; return 0; }
    return *r->p++;
}

static uint32_t RdUInt32( CRdr *r )
{
    uint32_t v;
    v  = (uint32_t)RdByte( r );
    v |= (uint32_t)RdByte( r ) << 8;
    v |= (uint32_t)RdByte( r ) << 16;
    v |= (uint32_t)RdByte( r ) << 24;
    return v;
}

/* 7z variable-length number; clamped to 32 bits (overflow -> r->err). */
static uint32_t RdNum( CRdr *r )
{
    uint8_t  first = RdByte( r );
    uint8_t  mask  = 0x80;
    uint32_t value = 0;
    int      i;

    for ( i = 0; i < 8; i++ )
    {
        if ( ( first & mask ) == 0 )
        {
            uint32_t high = (uint32_t)( first & ( mask - 1 ) );
            if ( i < 4 )
                value |= high << ( 8 * i );
            else if ( high )
                r->err = 1;
            return value;
        }
        {
            uint8_t b = RdByte( r );
            if ( i < 4 )
                value |= (uint32_t)b << ( 8 * i );
            else if ( b )
                r->err = 1;
        }
        mask >>= 1;
    }
    return value;
}

/* Read numItems bits, MSB-first, into bits[] as 0/1 bytes. */
static void RdBits( CRdr *r, uint8_t *bits, uint32_t numItems )
{
    uint8_t  b = 0, mask = 0;
    unsigned i;
    for ( i = 0; i < numItems; i++ )
    {
        if ( mask == 0 ) { b = RdByte( r ); mask = 0x80; }
        bits[i] = ( b & mask ) ? 1 : 0;
        mask >>= 1;
    }
}

/* "AllAreDefined" byte, then either all-ones or an explicit bit vector. */
static void RdBitsOptional( CRdr *r, uint8_t *bits, uint32_t numItems )
{
    uint8_t allDefined = RdByte( r );
    if ( allDefined != 0 )
    {
        unsigned i;
        for ( i = 0; i < numItems; i++ )
            bits[i] = 1;
    }
    else
        RdBits( r, bits, numItems );
}

/*---- PackInfo ------------------------------------------------------------ */
static int ReadPackInfo( ParseState *ps )
{
    CRdr      *r = &ps->rd;
    SzArchive *a = ps->a;
    uint8_t    id;
    uint32_t   off;
    unsigned   i;

    a->packPos        = RdNum( r );
    a->numPackStreams = RdNum( r );
    if ( a->numPackStreams > SZ_MAX_PACKSTREAMS )
        return SZ_ERR_TOOBIG;

    id = RdByte( r );
    if ( id == k7zSize )
    {
        for ( i = 0; i < a->numPackStreams; i++ )
        {
            a->packSizes[i] = RdNum( r );
            if ( r->err ) return SZ_ERR_TOOBIG;
        }
        id = RdByte( r );
    }
    if ( id == k7zCRC )
    {
        uint8_t  defined[SZ_MAX_PACKSTREAMS]; /* one per PACK stream, and a
                                               * folder may own four */
        uint32_t c;
        RdBitsOptional( r, defined, a->numPackStreams );
        for ( i = 0; i < a->numPackStreams; i++ )
            if ( defined[i] ) c = RdUInt32( r );
        (void)c;
        id = RdByte( r );
    }
    if ( id != k7zEnd )
        return SZ_ERR_FORMAT;

    off = a->packPos;
    for ( i = 0; i < a->numPackStreams; i++ )
    {
        a->packOffset[i] = off;
        off += a->packSizes[i];
    }
    return SZ_OK;
}

/*---- Folder (one main coder, plus an optional BCJ x86 filter) ------------ *
 * We support a folder of one or two coders, each with exactly one input and
 * one output stream:
 *   - one "main" coder (Copy / LZMA / LZMA2) that consumes the packed stream;
 *   - optionally a BCJ x86 filter, bound so the main coder's output feeds the
 *     filter's input, with the filter's output being the folder's result.
 * Since every coder here is 1-in/1-out, the global out-stream index equals the
 * coder index, which lets us record which output is the main coder's (the LZMA
 * decode size) and which is the folder's final output.
 *-------------------------------------------------------------------------- */
/* Is folder in-stream 'inIdx' fed by a bind pair (rather than by a packed
 * stream)?  Returns the bind pair index, or -1. */
static int FolderBindForIn( const SzFolder *fo, uint32_t inIdx )
{
    unsigned b;
    for ( b = 0; b < fo->numBindPairs; b++ )
        if ( fo->bpIn[b] == inIdx ) return (int)b;
    return -1;
}

/* Which coder produces folder out-stream 'outIdx'?  Returns the coder index,
 * or -1 when the folder has more coders than we stored. */
static int FolderCoderForOut( const SzFolder *fo, uint32_t outIdx )
{
    unsigned c, n = fo->numCoders;
    if ( n > SZ_MAX_CODERS ) n = SZ_MAX_CODERS;
    for ( c = 0; c < n; c++ )
        if ( outIdx >= fo->coders[c].firstOut &&
             outIdx <  fo->coders[c].firstOut + fo->coders[c].numOut )
            return (int)c;
    return -1;
}

/* Folder-relative packed stream index feeding in-stream 'inIdx', or -1. */
static int FolderPackForIn( const SzFolder *fo, uint32_t inIdx )
{
    unsigned p;
    for ( p = 0; p < fo->numPackStreams; p++ )
        if ( fo->packToIn[p] == inIdx ) return (int)p;
    return -1;
}

/* A main coder reads the packed stream directly and produces bytes. */
static int CoderIsMain( int kind )
{
    return kind == SZ_C_COPY || kind == SZ_C_LZMA || kind == SZ_C_LZMA2;
}

static int CoderMethod( int kind )
{
    if ( kind == SZ_C_COPY )  return SZ_M_COPY;
    if ( kind == SZ_C_LZMA )  return SZ_M_LZMA;
    return SZ_M_LZMA2;
}

/* The filters that may sit over a main coder's output. */
static int CoderIsFilter( int kind )
{
    return kind == SZ_C_BCJ_X86 || kind == SZ_C_DELTA;
}

/* Record filter coder 'idx' in the folder.  0 when its properties are not
 * what that filter needs, which leaves the folder unsupported. */
static int SetFilter( SzFolder *fo, int idx )
{
    const SzCoder *c = &fo->coders[idx];

    if ( c->kind == SZ_C_DELTA )
    {
        if ( c->propsSize != 1 ) return 0;
        fo->filter    = SZ_F_DELTA;
        fo->deltaDist = (unsigned)c->props[0] + 1;
        return 1;
    }
    fo->filter = SZ_F_BCJ_X86;
    return 1;
}

/*---- Folder classification ----------------------------------------------- *
 * Decide, from the parsed structure alone, whether this folder is one of the
 * three decodable shapes, and fill in the fields the decoder uses.  Sets
 * fo->unsupported instead of failing: the caller carries on parsing either
 * way, so an unknown codec costs its own entries and nothing else.
 *-------------------------------------------------------------------------- */
/*
 * An encrypted folder is the same pipeline as an unencrypted one with one
 * extra link welded on the FRONT:
 *
 *     packed stream -> AES -> LZMA/LZMA2/Copy -> [BCJ] -> folder output
 *
 * That is the opposite end from BCJ, which filters the main coder's output,
 * and it is why encryption cannot simply reuse the filter slot.  What makes it
 * tractable is that AES here is length-preserving and stateless between calls
 * once keyed: strip the coder from the graph, decrypt the packed bytes as they
 * are read, and every stage downstream is exactly the pipeline that was
 * already working.  So the job of this function is to RECOGNISE the shape and
 * then describe the folder as if the AES coder were not there.
 *
 * Returns the AES coder index, or -1 if the folder has none.  Refuses (via
 * *bad) anything structurally odd - two AES coders, an AES coder that is not
 * fed directly by a packed stream - rather than guessing.
 */
static int FolderAesCoder( const SzFolder *fo, int *bad )
{
    unsigned c, n = fo->numCoders;
    int      idx = -1;

    *bad = 0;
    if ( n > SZ_MAX_CODERS ) n = SZ_MAX_CODERS;

    for ( c = 0; c < n; c++ )
        if ( fo->coders[c].kind == SZ_C_AES )
        {
            if ( idx >= 0 ) { *bad = 1; return -1; }   /* two of them */
            idx = (int)c;
        }

    if ( idx < 0 ) return -1;

    /* One in, one out, and its input must come straight off the disk. */
    if ( fo->coders[idx].numIn != 1 || fo->coders[idx].numOut != 1 )
    { *bad = 1; return -1; }
    if ( FolderPackForIn( fo, fo->coders[idx].firstIn ) != 0 )
    { *bad = 1; return -1; }

    return idx;
}

static void ClassifyFolder( SzFolder *fo )
{
    uint32_t finalOut = 0;
    unsigned o;
    int      bi;
    int      aesIdx, aesBad;

    fo->unsupported = 1;
    fo->isBcj2      = 0;
    fo->encrypted   = 0;

    if ( fo->numCoders > SZ_MAX_CODERS ) return;
    if ( !fo->hasFinalOut ) return;       /* not a single-result folder */
    finalOut = fo->finalOutLocal;
    (void)o;

    aesIdx = FolderAesCoder( fo, &aesBad );
    if ( aesBad ) return;                 /* unsupported, and says so         */

    if ( aesIdx >= 0 )
    {
        /* --- encrypted: AES + main [+ BCJ] --------------------------------
         * Only these two shapes are accepted.  An encrypted BCJ2 folder is
         * conceivable and is not handled: BCJ2 reads four packed streams and
         * each would need its own decryptor, which is a real amount of work
         * for a combination 7-Zip does not produce by default.  It lists and
         * reports unsupported rather than half-decoding.
         *----------------------------------------------------------------- */
        int      mainIdx = -1, filtIdx = -1;
        unsigned c;

        for ( c = 0; c < fo->numCoders; c++ )
        {
            if ( (int)c == aesIdx ) continue;
            if ( CoderIsMain( fo->coders[c].kind ) )        mainIdx = (int)c;
            else if ( CoderIsFilter( fo->coders[c].kind ) ) filtIdx = (int)c;
            else return;                  /* something we do not decode      */
        }
        if ( mainIdx < 0 ) return;
        if ( fo->numPackStreams != 1 ) return;

        /* AES output must feed the main coder's input. */
        {
            int b = FolderBindForIn( fo, fo->coders[mainIdx].firstIn );
            if ( b < 0 ) return;
            if ( fo->bpOut[b] != fo->coders[aesIdx].firstOut ) return;
        }

        if ( filtIdx < 0 )
        {
            if ( fo->numCoders != 2 || fo->numBindPairs != 1 ) return;
            if ( finalOut != fo->coders[mainIdx].firstOut ) return;
            fo->filter = SZ_F_NONE;
        }
        else
        {
            int b;
            if ( fo->numCoders != 3 || fo->numBindPairs != 2 ) return;
            b = FolderBindForIn( fo, fo->coders[filtIdx].firstIn );
            if ( b < 0 ) return;
            if ( fo->bpOut[b] != fo->coders[mainIdx].firstOut ) return;
            if ( finalOut != fo->coders[filtIdx].firstOut ) return;
            if ( !SetFilter( fo, filtIdx ) ) return;
        }

        fo->method       = CoderMethod( fo->coders[mainIdx].kind );
        fo->propsSize    = fo->coders[mainIdx].propsSize;
        memcpy( fo->props, fo->coders[mainIdx].props, sizeof( fo->props ) );
        fo->mainOutLocal = fo->coders[mainIdx].firstOut;
        fo->encrypted    = 1;
        fo->aesPropsSize = fo->coders[aesIdx].propsSize;
        memcpy( fo->aesProps, fo->coders[aesIdx].props,
                sizeof( fo->aesProps ) );
        fo->unsupported  = 0;
        return;
    }

    /* --- one coder: straight from the packed stream --------------------- */
    if ( fo->numCoders == 1 )
    {
        if ( !CoderIsMain( fo->coders[0].kind ) ) return;
        if ( fo->numPackStreams != 1 ) return;
        fo->method       = CoderMethod( fo->coders[0].kind );
        fo->filter       = SZ_F_NONE;
        fo->propsSize    = fo->coders[0].propsSize;
        memcpy( fo->props, fo->coders[0].props, sizeof( fo->props ) );
        fo->mainOutLocal = fo->coders[0].firstOut;
        fo->unsupported  = 0;
        return;
    }

    /* --- two coders: main + a filter (BCJ x86, Delta) over its output ---- */
    if ( fo->numCoders == 2 )
    {
        int mainIdx = -1, filtIdx = -1;
        unsigned c;
        for ( c = 0; c < 2; c++ )
        {
            if ( CoderIsMain( fo->coders[c].kind ) )        mainIdx = (int)c;
            else if ( CoderIsFilter( fo->coders[c].kind ) ) filtIdx = (int)c;
        }
        if ( mainIdx < 0 || filtIdx < 0 ) return;
        if ( fo->numPackStreams != 1 || fo->numBindPairs != 1 ) return;
        /* the filter's input must be fed by the main coder's output */
        if ( fo->bpIn[0]  != fo->coders[filtIdx].firstIn )  return;
        if ( fo->bpOut[0] != fo->coders[mainIdx].firstOut ) return;
        if ( finalOut != fo->coders[filtIdx].firstOut )     return;
        if ( !SetFilter( fo, filtIdx ) )                    return;

        fo->method       = CoderMethod( fo->coders[mainIdx].kind );
        fo->propsSize    = fo->coders[mainIdx].propsSize;
        memcpy( fo->props, fo->coders[mainIdx].props, sizeof( fo->props ) );
        fo->mainOutLocal = fo->coders[mainIdx].firstOut;
        fo->unsupported  = 0;
        return;
    }

    /* --- four coders: BCJ2 ---------------------------------------------- *
     * The BCJ2 coder takes four inputs - main, call, jump, and the raw
     * range-coder stream.  The first three are bound to the outputs of three
     * other coders (each reading its own packed stream); the fourth is a
     * packed stream directly.  Nothing here assumes 7-Zip's coder ORDER: the
     * wiring is read out of the bind pairs.
     *-------------------------------------------------------------------- */
    if ( fo->numCoders != 4 ) return;

    bi = -1;
    for ( o = 0; o < 4; o++ )
        if ( fo->coders[o].kind == SZ_C_BCJ2 )
        {
            if ( bi >= 0 ) return;                /* two BCJ2 coders */
            bi = (int)o;
        }
    if ( bi < 0 ) return;
    if ( fo->coders[bi].numIn != 4 || fo->coders[bi].numOut != 1 ) return;
    if ( finalOut != fo->coders[bi].firstOut ) return;
    if ( fo->numPackStreams != 4 || fo->numBindPairs != 3 ) return;

    {
        int  sub[3];
        int  k;
        for ( k = 0; k < 3; k++ )
        {
            uint32_t in = fo->coders[bi].firstIn + (uint32_t)k;
            int      b  = FolderBindForIn( fo, in );
            int      cd;
            if ( b < 0 ) return;                  /* must be a bound input */
            cd = FolderCoderForOut( fo, fo->bpOut[b] );
            if ( cd < 0 || cd == bi ) return;
            if ( !CoderIsMain( fo->coders[cd].kind ) ) return;
            /* each sub-coder must read a packed stream of its own */
            if ( FolderPackForIn( fo, fo->coders[cd].firstIn ) < 0 ) return;
            sub[k] = cd;
        }
        /* the fourth input is the range-coder stream, taken raw */
        {
            int p = FolderPackForIn( fo, fo->coders[bi].firstIn + 3 );
            if ( p < 0 ) return;
            fo->bcj2RcPack = (uint32_t)p;
        }
        fo->bcj2Main = sub[0];
        fo->bcj2Call = sub[1];
        fo->bcj2Jump = sub[2];
    }

    fo->isBcj2       = 1;
    fo->filter       = SZ_F_NONE;
    fo->method       = CoderMethod( fo->coders[fo->bcj2Main].kind );
    fo->propsSize    = fo->coders[fo->bcj2Main].propsSize;
    memcpy( fo->props, fo->coders[fo->bcj2Main].props, sizeof( fo->props ) );
    fo->mainOutLocal = fo->coders[fo->bcj2Main].firstOut;
    fo->unsupported  = 0;
}

/*---- Folder: structural parse -------------------------------------------- *
 * Reads the folder record whatever it contains.  Returns an error ONLY for a
 * malformed header - an unrecognised codec is not an error here, it is a
 * classification result (see ClassifyFolder).
 *-------------------------------------------------------------------------- */
static int ReadFolder( ParseState *ps, SzFolder *fo )
{
    CRdr          *r = &ps->rd;
    const uint8_t *recStart = r->p;
    uint32_t       numCoders;
    unsigned       c, totalIn = 0, totalOut = 0, i;

    memset( fo, 0, sizeof( *fo ) );
    fo->method   = -1;
    fo->filter   = SZ_F_NONE;
    fo->bcj2Main = fo->bcj2Call = fo->bcj2Jump = -1;

    numCoders = RdNum( r );
    if ( numCoders < 1 || numCoders > SZ_MAX_FOLDER_STRMS )
        return SZ_ERR_FORMAT;
    fo->numCoders = numCoders;

    for ( c = 0; c < numCoders; c++ )
    {
        uint8_t  flags     = RdByte( r );
        unsigned idSize    = flags & 0x0F;
        int      isComplex = ( flags & 0x10 ) != 0;
        int      hasAttr   = ( flags & 0x20 ) != 0;
        uint8_t  id[8];
        unsigned k;
        uint32_t nin = 1, nout = 1;
        SzCoder  cd;

        if ( idSize > 8 ) return SZ_ERR_FORMAT;
        for ( k = 0; k < idSize; k++ ) id[k] = RdByte( r );

        if ( isComplex )
        {
            nin  = RdNum( r );
            nout = RdNum( r );
            if ( nin > SZ_MAX_FOLDER_STRMS || nout > SZ_MAX_FOLDER_STRMS )
                return SZ_ERR_FORMAT;
        }

        memset( &cd, 0, sizeof( cd ) );
        cd.kind     = SZ_C_UNKNOWN;
        cd.numIn    = nin;
        cd.numOut   = nout;
        cd.firstIn  = totalIn;
        cd.firstOut = totalOut;

        if ( idSize == 1 && id[0] == 0x00 )
            cd.kind = SZ_C_COPY;
        else if ( idSize == 3 && id[0] == 0x03 && id[1] == 0x01 && id[2] == 0x01 )
            cd.kind = SZ_C_LZMA;
        else if ( idSize == 1 && id[0] == 0x21 )
            cd.kind = SZ_C_LZMA2;
        else if ( idSize == 4 && id[0] == 0x03 && id[1] == 0x03 &&
                  id[2] == 0x01 && id[3] == 0x03 )
            cd.kind = SZ_C_BCJ_X86;
        else if ( idSize == 4 && id[0] == 0x03 && id[1] == 0x03 &&
                  id[2] == 0x01 && id[3] == 0x1B )
            cd.kind = SZ_C_BCJ2;
        else if ( idSize == 1 && id[0] == 0x03 )
            cd.kind = SZ_C_DELTA;
        else if ( idSize == 4 && id[0] == 0x06 && id[1] == 0xF1 &&
                  id[2] == 0x07 && id[3] == 0x01 )
            cd.kind = SZ_C_AES;

        if ( hasAttr )
        {
            uint32_t propSize = RdNum( r );
            unsigned j;
            for ( j = 0; j < propSize; j++ )
            {
                uint8_t b = RdByte( r );
                if ( j < sizeof( cd.props ) ) cd.props[j] = b;
            }
            if ( propSize <= sizeof( cd.props ) )
                cd.propsSize = propSize;
            else
                cd.kind = SZ_C_UNKNOWN;   /* more props than we can hold */
        }

        totalIn  += nin;
        totalOut += nout;
        if ( totalIn > SZ_MAX_FOLDER_STRMS || totalOut > SZ_MAX_FOLDER_STRMS )
            return SZ_ERR_FORMAT;
        if ( c < SZ_MAX_CODERS ) fo->coders[c] = cd;
        if ( r->err ) return SZ_ERR_FORMAT;
    }

    fo->numInStreams  = totalIn;
    fo->numOutStreams = totalOut;
    if ( totalOut < 1 ) return SZ_ERR_FORMAT;

    /* Bind pairs: one fewer than the number of out-streams. */
    fo->numBindPairs = totalOut - 1;
    if ( fo->numBindPairs > SZ_MAX_FOLDER_STRMS ) return SZ_ERR_FORMAT;
    for ( i = 0; i < fo->numBindPairs; i++ )
    {
        fo->bpIn[i]  = RdNum( r );
        fo->bpOut[i] = RdNum( r );
        if ( fo->bpIn[i] >= totalIn || fo->bpOut[i] >= totalOut )
            return SZ_ERR_FORMAT;
    }

    /* Whatever is left unbound on the input side is fed by a packed stream. */
    if ( totalIn < fo->numBindPairs ) return SZ_ERR_FORMAT;
    fo->numPackStreams = totalIn - fo->numBindPairs;
    if ( fo->numPackStreams < 1 ||
         fo->numPackStreams > SZ_MAX_FOLDER_STRMS ) return SZ_ERR_FORMAT;

    if ( fo->numPackStreams == 1 )
    {
        /* Implicit: the single in-stream no bind pair claims.  Not stored. */
        int found = -1;
        for ( i = 0; i < totalIn; i++ )
            if ( FolderBindForIn( fo, i ) < 0 ) { found = (int)i; break; }
        if ( found < 0 ) return SZ_ERR_FORMAT;
        fo->packToIn[0] = (uint32_t)found;
    }
    else
    {
        for ( i = 0; i < fo->numPackStreams; i++ )
        {
            fo->packToIn[i] = RdNum( r );
            if ( fo->packToIn[i] >= totalIn ) return SZ_ERR_FORMAT;
        }
    }
    if ( r->err ) return SZ_ERR_FORMAT;

    if ( (uint32_t)( r->p - recStart ) <= sizeof( fo->raw ) )
    {
        fo->rawLen = (uint32_t)( r->p - recStart );
        memcpy( fo->raw, recStart, fo->rawLen );
    }

    /* The folder's result is the one out-stream no bind pair consumes.  This
     * is structural, so it is worked out here rather than during
     * classification: an unsupported folder still needs its output size, or
     * its entries would list as zero bytes. */
    {
        unsigned o, b;
        int      found = 0;
        for ( o = 0; o < fo->numOutStreams; o++ )
        {
            int bound = 0;
            for ( b = 0; b < fo->numBindPairs; b++ )
                if ( fo->bpOut[b] == o ) bound = 1;
            if ( !bound ) { fo->finalOutLocal = o; found++; }
        }
        fo->hasFinalOut = ( found == 1 );
    }

    ClassifyFolder( fo );
    fo->mainUnpackSize = 0;
    fo->unpackSize     = 0;
    fo->hasCrc         = 0;
    fo->crc            = 0;
    return SZ_OK;
}

/*---- UnpackInfo ---------------------------------------------------------- */
static int ReadUnpackInfo( ParseState *ps )
{
    CRdr      *r = &ps->rd;
    SzArchive *a = ps->a;
    uint8_t    id, external;
    unsigned   i;
    int        rc;

    id = RdByte( r );
    if ( id != k7zFolder )
        return SZ_ERR_FORMAT;

    a->numFolders = RdNum( r );
    if ( a->numFolders > SZ_MAX_FOLDERS )
        return SZ_ERR_TOOBIG;

    external = RdByte( r );
    if ( external != 0 )
        return SZ_ERR_UNSUPPORTED;     /* folder defs in another stream */

    {   /* Folders consume packed streams in order; a folder is not one
         * stream (BCJ2 takes four), so walk a running total. */
        uint32_t packBase = 0;
        for ( i = 0; i < a->numFolders; i++ )
        {
            SzFolder *fo = &a->folders[i];
            rc = ReadFolder( ps, fo );
            if ( rc ) return rc;
            fo->firstPackStream = packBase;
            packBase += fo->numPackStreams;
            if ( packBase > SZ_MAX_PACKSTREAMS ) return SZ_ERR_TOOBIG;
        }
    }

    id = RdByte( r );
    if ( id != k7zCodersUnpackSize )
        return SZ_ERR_FORMAT;
    /* One unpack size per coder OUTPUT STREAM, in folder/coder order - not
     * one per coder.  Pick out the main coder's output (the LZMA decode
     * size) and the folder's final output (after any filter or BCJ2). */
    for ( i = 0; i < a->numFolders; i++ )
    {
        SzFolder *fo = &a->folders[i];
        uint32_t  sizes[SZ_MAX_FOLDER_STRMS];
        unsigned  o, c, n;

        for ( o = 0; o < fo->numOutStreams; o++ )
        {
            sizes[o] = RdNum( r );
            if ( r->err )
                return SZ_ERR_TOOBIG;
            if ( sizes[o] > SZ_MAX_UNPACK_SIZE )
                return SZ_ERR_TOOBIG;
            fo->outSizes[o] = sizes[o];
        }

        n = ( fo->numCoders > SZ_MAX_CODERS ) ? SZ_MAX_CODERS : fo->numCoders;
        for ( c = 0; c < n; c++ )
            if ( fo->coders[c].firstOut < fo->numOutStreams )
                fo->coders[c].unpackSize = sizes[fo->coders[c].firstOut];

        /* The folder's output size is structural and is needed even for an
         * unsupported folder, so its entries still list their real sizes. */
        if ( fo->hasFinalOut && fo->finalOutLocal < fo->numOutStreams )
            fo->unpackSize = sizes[fo->finalOutLocal];

        if ( fo->unsupported )
            continue;                  /* nothing further to wire up */

        fo->mainUnpackSize = sizes[fo->mainOutLocal];
    }

    id = RdByte( r );
    if ( id == k7zCRC )
    {
        uint8_t  defined[SZ_MAX_FOLDERS];
        uint32_t crcs[SZ_MAX_FOLDERS];
        RdBitsOptional( r, defined, a->numFolders );
        for ( i = 0; i < a->numFolders; i++ )
            if ( defined[i] ) crcs[i] = RdUInt32( r );
        for ( i = 0; i < a->numFolders; i++ )
        {
            a->folders[i].hasCrc = defined[i];
            a->folders[i].crc    = defined[i] ? crcs[i] : 0;
        }
        id = RdByte( r );
    }
    if ( id != k7zEnd )
        return SZ_ERR_FORMAT;
    return SZ_OK;
}

/*---- SubStreamsInfo ------------------------------------------------------ */
static int ReadSubStreamsInfo( ParseState *ps )
{
    CRdr      *r = &ps->rd;
    SzArchive *a = ps->a;
    uint8_t    id;
    unsigned   f, s, totalSubs;
    int        rc;

    for ( f = 0; f < a->numFolders; f++ )
        a->numUnpack[f] = 1;

    id = RdByte( r );
    if ( id == k7zNumUnpackStream )
    {
        /* Each count is checked as it is read, not only their sum: a sum
         * of unchecked 32-bit counts can wrap round to a small total, and
         * the loops below would then fill ps->subs to the true counts, far
         * past the block sized from the wrapped one.  At most SZ_MAX_FOLDERS
         * counts of at most ARC_MAX_ENTRIES each cannot wrap. */
        for ( f = 0; f < a->numFolders; f++ )
        {
            a->numUnpack[f] = RdNum( r );
            if ( r->err ) return SZ_ERR_TOOBIG;
            rc = ArcCheckEntryCount( a->numUnpack[f] );
            if ( rc != SZ_OK ) return rc;
        }
        id = RdByte( r );
    }

    totalSubs = 0;
    for ( f = 0; f < a->numFolders; f++ )
        totalSubs += a->numUnpack[f];
    rc = ArcCheckEntryCount( totalSubs );
    if ( rc != SZ_OK ) return rc;

    rc = PsEnsure( ps, totalSubs );
    if ( rc ) return rc;

    ps->numSubs = 0;

    if ( id == k7zSize )
    {
        for ( f = 0; f < a->numFolders; f++ )
        {
            uint32_t n   = a->numUnpack[f];
            uint32_t sum = 0, off = 0;
            if ( n == 0 ) continue;
            for ( s = 0; s + 1 < n; s++ )
            {
                uint32_t sz = RdNum( r );
                if ( r->err ) return SZ_ERR_TOOBIG;
                ps->subs[ps->numSubs].folder         = f;
                ps->subs[ps->numSubs].offsetInFolder = off;
                ps->subs[ps->numSubs].size           = sz;
                ps->subs[ps->numSubs].hasCrc         = 0;
                ps->numSubs++;
                off += sz; sum += sz;
            }
            ps->subs[ps->numSubs].folder         = f;
            ps->subs[ps->numSubs].offsetInFolder = off;
            ps->subs[ps->numSubs].size           = a->folders[f].unpackSize - sum;
            ps->subs[ps->numSubs].hasCrc         = 0;
            ps->numSubs++;
        }
        id = RdByte( r );
    }
    else
    {
        for ( f = 0; f < a->numFolders; f++ )
        {
            if ( a->numUnpack[f] != 1 )
                return SZ_ERR_FORMAT;
            ps->subs[ps->numSubs].folder         = f;
            ps->subs[ps->numSubs].offsetInFolder = 0;
            ps->subs[ps->numSubs].size           = a->folders[f].unpackSize;
            ps->subs[ps->numSubs].hasCrc         = 0;
            ps->numSubs++;
        }
    }

    /* CRC digests: defined only for substreams without an inherited folder CRC */
    {
        uint32_t numDigests = 0;
        for ( f = 0; f < a->numFolders; f++ )
        {
            uint32_t n = a->numUnpack[f];
            if ( n != 1 || !a->folders[f].hasCrc )
                numDigests += n;
        }

        if ( id == k7zCRC )
        {
            uint8_t  *defined = ps->bitsA;    /* scratch: see ParseState */
            uint32_t *crcs    = ps->crcTmp;
            unsigned di = 0, si = 0, i;

            RdBitsOptional( r, defined, numDigests );
            for ( i = 0; i < numDigests; i++ )
                if ( defined[i] ) crcs[i] = RdUInt32( r );

            for ( f = 0; f < a->numFolders; f++ )
            {
                uint32_t n = a->numUnpack[f];
                if ( n == 1 && a->folders[f].hasCrc )
                {
                    ps->subs[si].hasCrc = 1;
                    ps->subs[si].crc    = a->folders[f].crc;
                    si++;
                }
                else
                {
                    for ( s = 0; s < n; s++ )
                    {
                        ps->subs[si].hasCrc = defined[di];
                        ps->subs[si].crc    = defined[di] ? crcs[di] : 0;
                        di++; si++;
                    }
                }
            }
            id = RdByte( r );
        }
        else
        {
            uint32_t si = 0;
            for ( f = 0; f < a->numFolders; f++ )
            {
                uint32_t n = a->numUnpack[f];
                if ( n == 1 && a->folders[f].hasCrc )
                {
                    ps->subs[si].hasCrc = 1;
                    ps->subs[si].crc    = a->folders[f].crc;
                }
                si += n;
            }
        }
    }

    if ( id != k7zEnd )
        return SZ_ERR_FORMAT;
    return SZ_OK;
}

/* Default substreams when no SubStreamsInfo is present (1 per folder). */
static int DefaultSubStreams( ParseState *ps )
{
    SzArchive *a = ps->a;
    unsigned   f;
    int        rc = PsEnsure( ps, a->numFolders );

    if ( rc ) return rc;
    ps->numSubs = 0;
    for ( f = 0; f < a->numFolders; f++ )
    {
        a->numUnpack[f] = 1;
        ps->subs[ps->numSubs].folder         = f;
        ps->subs[ps->numSubs].offsetInFolder = 0;
        ps->subs[ps->numSubs].size           = a->folders[f].unpackSize;
        ps->subs[ps->numSubs].hasCrc         = a->folders[f].hasCrc;
        ps->subs[ps->numSubs].crc            = a->folders[f].crc;
        ps->numSubs++;
    }
    return SZ_OK;
}

/*---- StreamsInfo (PackInfo + UnpackInfo + SubStreamsInfo) ----------------- */
static int ReadStreamsInfo( ParseState *ps )
{
    CRdr   *r = &ps->rd;
    uint8_t id;
    int     rc;

    id = RdByte( r );
    if ( id == k7zPackInfo )
    {
        rc = ReadPackInfo( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    if ( id == k7zUnpackInfo )
    {
        rc = ReadUnpackInfo( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    if ( id == k7zSubStreamsInfo )
    {
        rc = ReadSubStreamsInfo( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    else
    {
        rc = DefaultSubStreams( ps ); if ( rc ) return rc;
    }
    if ( id != k7zEnd )
        return SZ_ERR_FORMAT;

    /* Folders claim packed streams in order and a folder may claim more than
     * one (BCJ2 claims four), so the total has to add up rather than match
     * the folder count. */
    if ( ps->a->numFolders != 0 )
    {
        SzFolder *last = &ps->a->folders[ps->a->numFolders - 1];
        if ( last->firstPackStream + last->numPackStreams !=
             ps->a->numPackStreams )
            return SZ_ERR_FORMAT;
    }

    return SZ_OK;
}

/*---- ArchiveProperties (skipped) ----------------------------------------- */
static int SkipArchiveProps( ParseState *ps )
{
    CRdr *r = &ps->rd;
    for ( ;; )
    {
        uint8_t  type = RdByte( r );
        uint32_t size;
        if ( type == k7zEnd ) break;
        size = RdNum( r );
        r->p += size;
        if ( r->p > r->end ) return SZ_ERR_FORMAT;
    }
    return SZ_OK;
}

/*---- FilesInfo ----------------------------------------------------------- */
static int ReadFilesInfo( ParseState *ps )
{
    CRdr      *r = &ps->rd;
    SzArchive *a = ps->a;
    unsigned   numFiles, i;
    uint8_t   *emptyStream, *emptyFile;
    uint32_t   numEmptyStreams = 0;
    int        rc;

    numFiles = RdNum( r );
    rc = ArcCheckEntryCount( numFiles );
    if ( rc != SZ_OK ) return rc;

    /* Size the scratch and the entry table to what this archive actually holds
     * (the scratch may already be larger from SubStreamsInfo - PsEnsure only
     * grows, so the substream table it built stays intact). */
    rc = PsEnsure( ps, numFiles );
    if ( rc ) return rc;
    emptyStream = ps->bitsA;                 /* scratch: see ParseState */
    emptyFile   = ps->bitsB;

    if ( a->entries ) { free( a->entries ); a->entries = NULL; }
    a->entries = (SzEntry *)calloc( numFiles ? numFiles : 1, sizeof( SzEntry ) );
    if ( !a->entries ) return SZ_ERR_MEMORY;
    a->numEntries = (int)numFiles;

    memset( emptyStream, 0, numFiles );
    memset( emptyFile,   0, numFiles );
    for ( i = 0; i < numFiles; i++ )         /* calloc zeroed the rest */
        a->entries[i].folderIndex = -1;

    for ( ;; )
    {
        uint8_t        propType = RdByte( r );
        uint32_t       size;
        const uint8_t *next;

        if ( propType == k7zEnd ) break;
        size = RdNum( r );
        next = r->p + size;
        if ( next > r->end ) return SZ_ERR_FORMAT;

        switch ( propType )
        {
        case k7zEmptyStream:
            /* Counted afresh each time: a second EmptyStream property must
             * not add to the first, or EmptyFile below would read more bits
             * than emptyFile[] has room for. */
            RdBits( r, emptyStream, numFiles );
            numEmptyStreams = 0;
            for ( i = 0; i < numFiles; i++ )
                if ( emptyStream[i] ) numEmptyStreams++;
            break;

        case k7zEmptyFile:
            RdBits( r, emptyFile, numEmptyStreams );
            break;

        case k7zName:
        {
            uint8_t        external = RdByte( r );
            const uint8_t *blob;

            if ( external != 0 )
                return SZ_ERR_UNSUPPORTED;

            /* Kept raw as well, for deleting - see SzArchive. */
            blob = r->p;
            if ( a->nameBlob ) { free( a->nameBlob ); a->nameBlob = NULL; }
            if ( a->nameOff )  { free( a->nameOff );  a->nameOff = NULL; }
            a->nameBlobLen = (uint32_t)( next - blob );
            a->nameBlob = (uint8_t *)malloc( a->nameBlobLen ? a->nameBlobLen : 1 );
            a->nameOff  = (uint32_t *)malloc( sizeof( uint32_t ) * ( numFiles ? numFiles : 1 ) );
            if ( !a->nameBlob || !a->nameOff ) return SZ_ERR_MEMORY;
            memcpy( a->nameBlob, blob, a->nameBlobLen );

            for ( i = 0; i < numFiles; i++ )
            {
                WCHAR wbuf[SZ_MAX_NAME];
                int   wn = 0;

                a->nameOff[i] = (uint32_t)( r->p - blob );
                for ( ;; )
                {
                    uint32_t ch = RdByte( r );
                    ch |= (uint32_t)RdByte( r ) << 8;
                    if ( ch == 0 ) break;
                    if ( wn < SZ_MAX_NAME - 1 )
                        wbuf[wn++] = (WCHAR)ch;
                }
                wbuf[wn] = 0;
                WideCharToMultiByte( CP_ACP, 0, wbuf, -1,
                                     a->entries[i].name, SZ_MAX_NAME,
                                     NULL, NULL );
            }
            break;
        }

        case k7zMTime:
        {
            /* [AllAreDefined bits][external][per-defined: 8-byte FILETIME] */
            uint8_t *defined = ps->bitsC;    /* scratch: see ParseState */
            uint8_t  external;
            RdBitsOptional( r, defined, numFiles );
            external = RdByte( r );
            if ( external == 0 )
                for ( i = 0; i < numFiles; i++ )
                    if ( defined[i] )
                    {
                        a->entries[i].mtimeLo  = RdUInt32( r );
                        a->entries[i].mtimeHi  = RdUInt32( r );
                        a->entries[i].hasMtime = 1;
                    }
            break;
        }

        case k7zWinAttributes:
        {
            /* [AllAreDefined bits][external][per-defined: 4-byte attributes] */
            uint8_t *defined = ps->bitsC;    /* scratch: see ParseState */
            uint8_t  external;
            RdBitsOptional( r, defined, numFiles );
            external = RdByte( r );
            if ( external == 0 )
                for ( i = 0; i < numFiles; i++ )
                    if ( defined[i] )
                    {
                        a->entries[i].attrib    = RdUInt32( r );
                        a->entries[i].hasAttrib = 1;
                    }
            break;
        }

        default:
            break;   /* other properties skipped via next */
        }

        r->p = next;       /* resync to the declared property end */
    }

    /* Map files to substreams / mark directories and empty files.  Each
     * folder also notes its first entry, which is the one SzEntryPacked
     * reports the folder's packed size on. */
    {
        uint32_t subIdx = 0, emptyIdx = 0;
        for ( i = 0; i < a->numFolders; i++ )
            a->folders[i].firstEntry = -1;
        for ( i = 0; i < numFiles; i++ )
        {
            if ( !emptyStream[i] )
            {
                SzFolder *fo;
                if ( subIdx >= ps->numSubs )
                    return SZ_ERR_FORMAT;
                fo = &a->folders[ps->subs[subIdx].folder];
                if ( fo->firstEntry < 0 )
                    fo->firstEntry = (int)i;
                a->entries[i].folderIndex    = (int)ps->subs[subIdx].folder;
                a->entries[i].offsetInFolder = ps->subs[subIdx].offsetInFolder;
                a->entries[i].size           = ps->subs[subIdx].size;
                a->entries[i].hasCrc         = ps->subs[subIdx].hasCrc;
                a->entries[i].crc            = ps->subs[subIdx].crc;
                a->entries[i].isDir          = 0;
                subIdx++;
            }
            else
            {
                int isEmptyFile = emptyFile[emptyIdx++];
                a->entries[i].folderIndex = -1;
                a->entries[i].size        = 0;
                a->entries[i].isDir       = isEmptyFile ? 0 : 1;
            }
        }
    }
    return SZ_OK;
}

/*---- Header dispatcher --------------------------------------------------- */
static int ReadHeader( ParseState *ps )
{
    CRdr   *r = &ps->rd;
    uint8_t id;
    int     rc;

    id = RdByte( r );
    if ( id == k7zArchiveProperties )
    {
        rc = SkipArchiveProps( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    if ( id == k7zAdditionalStreams )
        return SZ_ERR_UNSUPPORTED;
    if ( id == k7zMainStreamsInfo )
    {
        rc = ReadStreamsInfo( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    if ( id == k7zFilesInfo )
    {
        rc = ReadFilesInfo( ps ); if ( rc ) return rc;
        id = RdByte( r );
    }
    if ( id != k7zEnd )
        return SZ_ERR_FORMAT;
    return SZ_OK;
}

/*---- BCJ x86 branch filter (decode) -------------------------------------- *
 * Inverse of the x86 BCJ filter that 7-Zip applies to executables ahead of
 * LZMA: it rewrites the 32-bit operand of E8/E9 (CALL/JMP rel32) instructions
 * from the filter's absolute form back to the original PE-relative form.  This
 * is the standard whole-buffer single pass (start IP = 0); the transform is
 * size-preserving, so it runs in place.
 *-------------------------------------------------------------------------- */
#define Test86MSByte( b )  ( ( ( (b) + 1 ) & 0xFE ) == 0 )   /* 0x00 or 0xFF */

/* Filter state.  'base' is the absolute stream offset of data[0] on the next
 * call and 'mask' the E8/E9 history, so the same pass can be run over a whole
 * buffer in one go or over a stream in pieces. */
typedef struct {
    uint32_t base;
    uint32_t mask;
} SzBcj;

static void BcjInit( SzBcj *b )
{
    b->base = 0;
    b->mask = 0;
}

/*
 * Convert 'size' bytes in place and return how many are FINISHED.  The last
 * bytes of the buffer are left unconverted whenever an E8/E9 there could still
 * own a rel32 operand that continues past the end - the caller keeps that tail
 * and passes it again at the head of the next call.  Called once with the
 * whole buffer, this is exactly the original single-pass filter.
 */
static uint32_t BcjX86Chunk( SzBcj *b, uint8_t *data, uint32_t size )
{
    uint32_t pos  = 0;
    uint32_t mask = b->mask;
    uint32_t lim;
    const uint32_t ip = 5;        /* start IP (0) + 5, per the SDK */

    if ( size < 5 )
        return 0;                 /* not enough to decide anything yet */
    lim = size - 4;

    for ( ;; )
    {
        unsigned p;

        for ( p = pos; p < lim; p++ )
            if ( ( data[p] & 0xFE ) == 0xE8 )
                break;

        {
            uint32_t d = p - pos;
            pos = p;
            /* Ran off the end of what can be decided.  The history has to be
             * aged by the bytes just skipped, exactly as it would have been
             * had the scan gone on into the next call: the caller hands those
             * last bytes back at the head of the next buffer, and the scan
             * there measures its distance from THEM, not from the last E8/E9
             * seen here.  Leaving the mask as it was decoded wrongly whenever
             * an E8/E9 sat in the carried tail - rare at 32 KB a call, but
             * measured: 3 to 36 wrong bytes per DLL at 517- and 4099-byte
             * calls (2026-10-06, TOOLS\BCJTEST.C). */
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
                if ( mask != 0 &&
                     ( mask > 4 || mask == 3 ||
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
            uint32_t v   = ( (uint32_t)data[pos + 4] << 24 ) |
                         ( (uint32_t)data[pos + 3] << 16 ) |
                         ( (uint32_t)data[pos + 2] << 8  ) |
                         ( (uint32_t)data[pos + 1] );
            uint32_t cur = ip + b->base + pos;

            v -= cur;
            if ( mask != 0 )
            {
                unsigned sh = ( mask & 6 ) << 2;
                if ( Test86MSByte( (uint8_t)( v >> sh ) ) )
                {
                    v ^= ( ( (uint32_t)0x100 << sh ) - 1 );
                    v -= cur;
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

    b->mask  = mask;
    b->base += pos;
    return pos;
}

/* Whole-buffer form, for the (small, already in memory) encoded header. */
static void BcjX86Decode( uint8_t *data, uint32_t size )
{
    SzBcj b;
    BcjInit( &b );
    BcjX86Chunk( &b, data, size );      /* the <5-byte tail never converts */
}

/*---- The Delta filter, undone ---------------------------------------------
 * 7-Zip's Delta coder (id 03) stores each byte as its difference from the
 * byte one frame back, the frame being 1 to 256 bytes (the coder's one
 * property, plus one).  Undoing it is each byte plus the byte one frame
 * back as already restored.  The only state is the last frame, 'hist', with
 * 'pos' the slot the next byte uses - zero both and a stream can come
 * through in any pieces. */
static void DeltaDecodeRun( uint8_t *hist, unsigned dist, unsigned *pos,
                            uint8_t *data, uint32_t n )
{
    unsigned k = *pos;
    unsigned i;

    for ( i = 0; i < n; i++ )
    {
        uint8_t v = (uint8_t)( data[i] + hist[k] );
        data[i] = v;
        hist[k] = v;
        if ( ++k == dist ) k = 0;
    }
    *pos = k;
}

/*---- What an LZMA dictionary will ACTUALLY cost --------------------------- *
 * The coder declares a dictionary size, and it is tempting to weigh that
 * figure against the memory budget.  It is the wrong figure.  A dictionary is
 * a window on to output that has already been produced, so a match can never
 * reach further back than the stream is long: LZMADEC's WinOpen allocates
 * min(dictSize, unpackSize), and the BUFFERED entry points allocate no
 * dictionary at all - the caller's output buffer is the window.
 *
 * Weighing the DECLARED size turned away archives that fit easily.  A 3 MB
 * .7z compressed at LZMA:26 declares a 64 MB dictionary and may unpack to
 * eight; on a machine that measured a 46 MB budget it was refused for want of
 * memory it was never going to ask for.  Weigh what gets allocated instead.
 *
 * unpackSize == 0 means "not known here", and then the declared size is all
 * there is to go on and it stands.
 *-------------------------------------------------------------------------- */
static uint32_t SzDictCost( uint32_t dictSize, uint32_t unpackSize )
{
    if ( unpackSize && unpackSize < dictSize ) return unpackSize;
    return dictSize;
}

/* x + y, held at 0xFFFFFFFF rather than wrapping: memory figures and packed
 * totals added from header fields must not come out small. */
static uint32_t SzAddSat( uint32_t x, uint32_t y )
{
    return ( x > 0xFFFFFFFFUL - y ) ? 0xFFFFFFFFUL : x + y;
}

/*---- The dictionary an LZMA or LZMA2 coder's props declare ---------------- *
 * The one place the props are turned into a size: LZMA keeps it in bytes 1-4,
 * LZMA2 in one byte (40 = 4 GB - 1).  SZ_ERR_UNSUPPORTED for props this
 * decoder cannot read.  Every decode site and SzMemNeeded below ask this, so
 * the estimate cannot drift from what actually gets allocated.
 *-------------------------------------------------------------------------- */
static int SzPropsDict( int lzma2, const uint8_t *props, uint32_t propsSize,
                        uint32_t *dictSize )
{
    if ( lzma2 )
    {
        if ( propsSize < 1 || props[0] > 40 ) return SZ_ERR_UNSUPPORTED;
        *dictSize = ( props[0] == 40 )
            ? 0xFFFFFFFFUL
            : ( (uint32_t)( 2 | ( props[0] & 1 ) ) << ( props[0] / 2 + 11 ) );
        return SZ_OK;
    }
    if ( propsSize < 5 ) return SZ_ERR_UNSUPPORTED;
    *dictSize = props[1] | ( (uint32_t)props[2] << 8 ) |
              ( (uint32_t)props[3] << 16 ) | ( (uint32_t)props[4] << 24 );
    return SZ_OK;
}

/* The same, weighed against this machine before a decode: SZ_ERR_NORAM when
 * the window the decoder will really allocate (SzDictCost) is over budget. */
static int SzDictCheck( int lzma2, const uint8_t *props, uint32_t propsSize,
                        uint32_t unpackSize, uint32_t *dictSize )
{
    int rc = SzPropsDict( lzma2, props, propsSize, dictSize );

    if ( rc == SZ_OK && SzDictCost( *dictSize, unpackSize ) > SZ_MAX_DICT_SIZE )
        rc = SZ_ERR_NORAM;
    return rc;
}

/*---- What one folder's dictionary will cost, from its coder props --------- */
static uint32_t SzFolderDictCost( const SzFolder *fo )
{
    uint32_t dictSize;

    if ( fo->method != SZ_M_LZMA && fo->method != SZ_M_LZMA2 )
        return 0;                           /* stored, or nothing we decode */
    if ( SzPropsDict( fo->method == SZ_M_LZMA2, fo->props, fo->propsSize,
                      &dictSize ) != SZ_OK )
        return 0;
    return SzDictCost( dictSize, fo->mainUnpackSize );
}

/* A packed stream's size by its absolute index, 0 for none. */
static uint32_t SzPackSizeAt( SzArchive *a, int packIdx )
{
    if ( packIdx < 0 || (uint32_t)packIdx >= a->numPackStreams ) return 0;
    return a->packSizes[packIdx];
}

/*---- What one folder costs to extract -------------------------------------- *
 * Its dictionary, and for BCJ2 the side streams as well.  SzStreamFolderEx
 * decodes the CALL and JUMP streams whole and reads the rc stream whole before
 * the main coder starts, and holds all three and a SZ_BCJ_BUF stage for the
 * whole main decode.  They grow with the folder - 4 bytes for every CALL and
 * JMP it converted - and their sizes are in the header.  Each side stream is
 * decoded from a buffer of its packed bytes, and with a small main dictionary
 * that moment can be the larger, so the cost is the largest of the three.
 *-------------------------------------------------------------------------- */
static uint32_t SzFolderMemCost( SzArchive *a, SzFolder *fo )
{
    uint32_t cost = SzFolderDictCost( fo );

    if ( fo->isBcj2 )
    {
        uint32_t callOut = fo->coders[fo->bcj2Call].unpackSize;
        uint32_t jumpOut = fo->coders[fo->bcj2Jump].unpackSize;
        uint32_t callIn  = SzPackSizeAt( a, SzCoderPackIndex( a, fo, fo->bcj2Call ) );
        uint32_t jumpIn  = SzPackSizeAt( a, SzCoderPackIndex( a, fo, fo->bcj2Jump ) );
        uint32_t rcIn    = SzPackSizeAt( a, (int)( fo->firstPackStream + fo->bcj2RcPack ) );
        uint32_t held    = SzAddSat( callOut, jumpOut );
        uint32_t step;

        /* the main decode, with the three side streams and the stage held */
        cost = SzAddSat( cost, SzAddSat( held, SzAddSat( rcIn, SZ_BCJ_BUF ) ) );
        step = SzAddSat( callIn, callOut );         /* CALL being decoded   */
        if ( step > cost ) cost = step;
        step = SzAddSat( held, jumpIn );            /* JUMP, CALL kept      */
        if ( step > cost ) cost = step;
    }
    return cost;
}

/*---- The largest single extraction this archive will ask for -------------- *
 * Extraction to disk STREAMS a folder (LzmaDecodeStream / Lzma2DecodeStream),
 * so the dictionary is the whole story - there is no packed buffer and no
 * output buffer to add to it - except for a BCJ2 folder, whose side streams
 * are held whole (SzFolderMemCost).  The answer is therefore the biggest cost
 * of any one folder, and folders are decoded one at a time, so they do not
 * add up.
 *
 * Measured against the tracking allocator: a .7z whose largest folder costs a
 * 64 MB dictionary peaks at 65.7 MB with a 64 MB largest block, and one at
 * 138 KB peaks at 292 KB.  Callers add the slack.
 *-------------------------------------------------------------------------- */
uint32_t SzMemNeeded( SzArchive *a )
{
    uint32_t best = 0;
    unsigned i;

    if ( !a ) return 0;
    for ( i = 0; i < a->numFolders; i++ )
    {
        uint32_t c;
        if ( a->folders[i].unsupported ) continue;
        c = SzFolderMemCost( a, &a->folders[i] );
        if ( c > best ) best = c;
    }
    return best;
}

/*---- Decode one folder to a freshly malloc'd buffer ---------------------- */

static int DecodeFolder( SzArchive *a, uint32_t fIdx, uint8_t **outBufOut )
{
    SzFolder *fo       = &a->folders[fIdx];
    uint32_t  packOff  = a->baseOffset + a->packOffset[fIdx];
    uint32_t  packSize = a->packSizes[fIdx];
    uint8_t  *packBuf  = NULL;
    uint8_t  *outBuf   = NULL;
    int       rc       = SZ_OK;

    /* Buffered: both the packed and the unpacked stream are held whole, so
     * this path is bounded by the in-RAM cap, not the streaming one.  It is
     * used for the encoded archive header, which is small.
     *
     * NORAM, not TOOBIG: that cap is a MEASURED memory budget now, so this is
     * "more than this machine can spare", not "past a limit somebody wrote
     * down".  Getting that wrong tells the user to go and shrink an archive
     * when what they need is to free some memory. */
    if ( packSize > SZ_MAX_BUFFER_SIZE )        return SZ_ERR_NORAM;
    if ( fo->unpackSize > SZ_MAX_BUFFER_SIZE )  return SZ_ERR_NORAM;

    packBuf = (uint8_t *)malloc( packSize ? packSize : 1 );
    if ( !packBuf ) return SZ_ERR_MEMORY;

    if ( VolSeek( a->fp, (long)packOff, SEEK_SET ) != 0 ||
         VolRead( packBuf, 1, packSize, a->fp ) != packSize )
    {
        free( packBuf );
        return SZ_ERR_READ;
    }

    /* Encrypted, and the whole packed stream is already in memory, so CBC is
     * a single pass with nothing to carry.  This is also the path an ENCRYPTED
     * HEADER takes (7-Zip's -mhe): the header is just a folder, so decrypting
     * it needs no special case beyond having the password before the archive
     * has been parsed - which is why SzOpenPw exists. */
    if ( fo->encrypted )
    {
        AesCbcState cbc;
        int         krc = SzFolderKey( a, fo, &cbc );

        if ( krc != SZ_OK ) { free( packBuf ); return krc; }
        if ( packSize & 15 ) { free( packBuf ); return SZ_ERR_DATA; }
        AesCbcDecrypt( &cbc, packBuf, packSize );
    }

    /* Decode the main coder into a buffer sized by its own output stream; a
     * filter, if present, then transforms that buffer in place (BCJ is
     * size-preserving, so the main output and the final output are equal). */
    {
        uint32_t mainSize = fo->mainUnpackSize;

        outBuf = (uint8_t *)malloc( mainSize ? mainSize : 1 );
        if ( !outBuf ) { free( packBuf ); return SZ_ERR_MEMORY; }

        if ( fo->method == SZ_M_COPY )
        {
            if ( packSize != mainSize ) rc = SZ_ERR_DATA;
            else memcpy( outBuf, packBuf, packSize );
        }
        else if ( fo->method == SZ_M_LZMA )
        {
            uint32_t dictSize;
            rc = SzDictCheck( 0, fo->props, fo->propsSize, mainSize, &dictSize );
            if ( rc == SZ_OK )
                rc = LzmaDecode( fo->props, fo->propsSize,
                                 packBuf, packSize, outBuf, mainSize );
        }
        else /* SZ_M_LZMA2 */
        {
            uint32_t dictSize;
            rc = SzDictCheck( 1, fo->props, fo->propsSize, mainSize, &dictSize );
            if ( rc == SZ_OK )
                rc = Lzma2Decode( fo->props[0], packBuf, packSize,
                                  outBuf, mainSize );
        }

        if ( rc == SZ_OK && fo->filter == SZ_F_BCJ_X86 )
        {
            if ( fo->unpackSize != mainSize )
                rc = SZ_ERR_DATA;            /* BCJ must preserve size */
            else
                BcjX86Decode( outBuf, mainSize );
        }
        else if ( rc == SZ_OK && fo->filter == SZ_F_DELTA )
        {
            if ( fo->unpackSize != mainSize )
                rc = SZ_ERR_DATA;            /* so must Delta */
            else
            {
                uint8_t  hist[256];
                unsigned pos = 0;
                memset( hist, 0, sizeof( hist ) );
                DeltaDecodeRun( hist, fo->deltaDist, &pos, outBuf, mainSize );
            }
        }
    }

    free( packBuf );
    if ( rc ) { free( outBuf ); return rc; }

    if ( fo->hasCrc )
    {
        if ( Crc32Calc( outBuf, fo->unpackSize ) != fo->crc )
        {
            free( outBuf );
            return SZ_ERR_CRC;
        }
    }

    *outBufOut = outBuf;
    return SZ_OK;
}

/*===========================================================================
 * Public API
 *===========================================================================*/

static const uint8_t g_sig[6] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };

/* Read and validate the 32-byte start header at file offset 'off'.  Returns 1
 * (and fills outHdr) only when both the 6-byte signature and the start-header
 * CRC check out, so a stray signature in a stub's code is rejected. */
static int SzCheckStartHeader( VolFile *fp, long off, uint8_t outHdr[32] )
{
    uint8_t  hdr[32];
    uint32_t startCrc;

    if ( VolSeek( fp, off, SEEK_SET ) != 0 )  return 0;
    if ( VolRead( hdr, 1, 32, fp ) != 32 )    return 0;
    if ( memcmp( hdr, g_sig, 6 ) != 0 )     return 0;
    startCrc = hdr[8] | ( (uint32_t)hdr[9] << 8 ) |
               ( (uint32_t)hdr[10] << 16 ) | ( (uint32_t)hdr[11] << 24 );
    if ( Crc32Calc( hdr + 12, 20 ) != startCrc ) return 0;
    memcpy( outHdr, hdr, 32 );
    return 1;
}

/* Locate the 7z start header: offset 0 for a plain .7z, or scanned for after
 * the stub of a self-extracting .exe.  Fills outHdr / *outOff.  SZ_OK on
 * success, SZ_ERR_SIG if no valid start header exists. */
#define SZ_SFX_CHUNK 65536

static int SzFindStartHeader( VolFile *fp, uint8_t outHdr[32], uint32_t *outOff )
{
    uint8_t *buf;
    long     fileLen, base;
    int      found = 0;

    if ( SzCheckStartHeader( fp, 0, outHdr ) ) { *outOff = 0; return SZ_OK; }

    if ( VolSeek( fp, 0, SEEK_END ) != 0 ) return SZ_ERR_READ;
    fileLen = VolTell( fp );
    if ( fileLen < 32 ) return SZ_ERR_SIG;

    buf = (uint8_t *)malloc( SZ_SFX_CHUNK + 5 ); /* +5 to span chunk boundaries */
    if ( !buf ) return SZ_ERR_MEMORY;

    for ( base = 0; base < fileLen && !found; base += SZ_SFX_CHUNK )
    {
        long toRead = fileLen - base;
        int  n, i;
        if ( toRead > SZ_SFX_CHUNK + 5 ) toRead = SZ_SFX_CHUNK + 5;
        if ( VolSeek( fp, base, SEEK_SET ) != 0 ) break;
        n = (int)VolRead( buf, 1, (size_t)toRead, fp );
        for ( i = 0; i + 6 <= n; i++ )
        {
            if ( buf[i] == 0x37 && memcmp( buf + i, g_sig, 6 ) == 0 &&
                 SzCheckStartHeader( fp, base + i, outHdr ) )
            {
                *outOff = (uint32_t)( base + i );
                found = 1;
                break;
            }
        }
    }
    free( buf );
    return found ? SZ_OK : SZ_ERR_SIG;
}

/*
 * SzOpenPw - open, with a password available from the start.
 *
 * The password has to be settable BEFORE parsing, not merely before
 * extracting, because 7-Zip can encrypt the header itself (-mhe=on).  Such an
 * archive cannot even be LISTED without the key - the file names live inside
 * the encrypted stream - so "open it, then ask" is not a possible order of
 * operations for those.  SzOpen is simply the no-password case of this, and a
 * caller that gets SZ_ERR_PASSWORD back from either should prompt and come
 * back here.
 */
int SzOpenPw( const char *path, const char *pw, SzArchive **out )
{
    SzArchive *a;
    VolFile      *fp;
    uint8_t    sigHdr[32];
    uint32_t   hdrOff = 0;
    uint32_t   nhOffLo, nhOffHi, nhSizeLo, nhSizeHi, nhCrc;
    uint8_t   *headerBuf = NULL;
    uint32_t   headerSize;
    ParseState *ps = NULL;
    int        rc = SZ_OK;
    uint8_t    id;

    *out = NULL;

    /* VolOpen joins a .7z.001/.002/... set into one stream; for an ordinary
     * single file it yields exactly what the old fopen did. */
    rc = VolOpen( path, &fp );
    if ( rc != SZ_OK ) return rc;

    /* Offset 0 for a plain .7z, or after the stub of a self-extracting .exe. */
    rc = SzFindStartHeader( fp, sigHdr, &hdrOff );
    if ( rc ) { VolClose( fp ); return rc; }

    nhOffLo  = sigHdr[12] | ( (uint32_t)sigHdr[13] << 8 ) |
               ( (uint32_t)sigHdr[14] << 16 ) | ( (uint32_t)sigHdr[15] << 24 );
    nhOffHi  = sigHdr[16] | ( (uint32_t)sigHdr[17] << 8 ) |
               ( (uint32_t)sigHdr[18] << 16 ) | ( (uint32_t)sigHdr[19] << 24 );
    nhSizeLo = sigHdr[20] | ( (uint32_t)sigHdr[21] << 8 ) |
               ( (uint32_t)sigHdr[22] << 16 ) | ( (uint32_t)sigHdr[23] << 24 );
    nhSizeHi = sigHdr[24] | ( (uint32_t)sigHdr[25] << 8 ) |
               ( (uint32_t)sigHdr[26] << 16 ) | ( (uint32_t)sigHdr[27] << 24 );
    nhCrc    = sigHdr[28] | ( (uint32_t)sigHdr[29] << 8 ) |
               ( (uint32_t)sigHdr[30] << 16 ) | ( (uint32_t)sigHdr[31] << 24 );

    if ( nhOffHi != 0 || nhSizeHi != 0 ) { VolClose( fp ); return SZ_ERR_TOOBIG; }

    a = (SzArchive *)calloc( 1, sizeof( SzArchive ) );
    if ( !a ) { VolClose( fp ); return SZ_ERR_MEMORY; }
    a->fp         = fp;
    a->baseOffset = hdrOff + 32;    /* archive body follows the 32-byte header */
    a->numEntries = 0;

    /* Set before any parsing, so a folder decode that happens during the
     * header walk - which is exactly what an encrypted header is - already has
     * what it needs. */
    if ( pw && pw[0] )
    {
        strncpy( a->password, pw, AC_MAX_PW );
        a->password[ AC_MAX_PW ] = '\0';
        a->havePw = 1;
    }

    if ( nhSizeLo == 0 )            /* empty archive: no files */
    {
        *out = a;
        return SZ_OK;
    }

    headerSize = nhSizeLo;
    headerBuf  = (uint8_t *)malloc( headerSize );
    if ( !headerBuf ) { rc = SZ_ERR_MEMORY; goto fail; }

    if ( VolSeek( fp, (long)( a->baseOffset + nhOffLo ), SEEK_SET ) != 0 ||
         VolRead( headerBuf, 1, headerSize, fp ) != headerSize )
    {
        /* The start header says exactly where the end header sits, so
         * "the bytes are not there" is a measurement, not a guess.  Across a
         * split set that means a volume has not been copied; on a single file
         * it means the file really is cut short.  Different faults, different
         * advice - see SZ_ERR_VOLUME in ARCDEFS.H. */
        rc = ( VolIsSet( fp ) &&
               (long)( a->baseOffset + nhOffLo ) + (long)headerSize
                   > VolSize( fp ) )
             ? SZ_ERR_VOLUME : SZ_ERR_READ;
        goto fail;
    }
    if ( Crc32Calc( headerBuf, headerSize ) != nhCrc )
    {
        rc = SZ_ERR_CRC; goto fail;
    }

    ps = (ParseState *)calloc( 1, sizeof( ParseState ) );
    if ( !ps ) { rc = SZ_ERR_MEMORY; goto fail; }
    ps->a       = a;
    ps->numSubs = 0;
    ps->rd.p    = headerBuf;
    ps->rd.end  = headerBuf + headerSize;
    ps->rd.err  = 0;

    id = RdByte( &ps->rd );
    if ( id == k7zHeader )
    {
        rc = ReadHeader( ps );
    }
    else if ( id == k7zEncodedHeader )
    {
        /* The real header is itself an LZMA-compressed folder. Parse the
         * StreamsInfo that describes it into a temporary context, decode it,
         * then parse the resulting bytes as a plain header. */
        SzArchive  *tmp  = (SzArchive *)calloc( 1, sizeof( SzArchive ) );
        ParseState *tps  = (ParseState *)calloc( 1, sizeof( ParseState ) );
        uint8_t    *hdr2 = NULL;

        if ( !tmp || !tps )
        {
            if ( tmp ) free( tmp );
            if ( tps ) PsFree( tps );
            rc = SZ_ERR_MEMORY; goto fail;
        }
        tmp->fp         = fp;
        tmp->baseOffset = a->baseOffset;
        /* The header folder is decoded through this temporary archive, so the
         * password has to travel with it - without this an encrypted header
         * asks for a password that was supplied, over and over. */
        memcpy( tmp->password, a->password, sizeof( tmp->password ) );
        tmp->havePw     = a->havePw;
        tps->a          = tmp;
        tps->numSubs    = 0;
        tps->rd         = ps->rd;        /* continue after the kEncodedHeader byte */

        rc = ReadStreamsInfo( tps );
        if ( rc == SZ_OK )
        {
            if ( tmp->numFolders != 1 )
                rc = SZ_ERR_UNSUPPORTED;
            else
            {
                a->hdrEncrypted = tmp->folders[0].encrypted;
                rc = DecodeFolder( tmp, 0, &hdr2 );
                /* 7z keeps no password check value, so the wrong password
                 * turns an encrypted header into noise that the decoder or
                 * the header's CRC refuses - just as damage would.  Say both
                 * rather than "corrupt" alone.  A header that decodes and
                 * passes its CRC was read with the right password, so what
                 * goes wrong after that is the archive's. */
                if ( a->hdrEncrypted && ( rc == SZ_ERR_DATA || rc == SZ_ERR_CRC ) )
                    rc = SZ_ERR_PWDAMAGED;
            }
        }

        if ( rc == SZ_OK )
        {
            ps->rd.p   = hdr2;
            ps->rd.end = hdr2 + tmp->folders[0].unpackSize;
            ps->rd.err = 0;
            id = RdByte( &ps->rd );
            if ( id != k7zHeader )
                rc = SZ_ERR_FORMAT;
            else
                rc = ReadHeader( ps );
        }

        if ( hdr2 ) free( hdr2 );
        PsFree( tps );
        if ( tmp->entries ) free( tmp->entries );   /* tmp->fp is 'a's, keep it */
        free( tmp );
    }
    else
    {
        rc = SZ_ERR_FORMAT;
    }

    if ( rc == SZ_OK && ps->rd.err )
        rc = SZ_ERR_FORMAT;

    PsFree( ps );  ps = NULL;
    free( headerBuf ); headerBuf = NULL;

    if ( rc != SZ_OK ) goto fail;

    *out = a;
    return SZ_OK;

fail:
    if ( ps )        PsFree( ps );
    if ( headerBuf ) free( headerBuf );
    if ( a )         SzClose( a );      /* closes the file, frees the tables */
    return rc;
}

int SzGetNumEntries( SzArchive *a )
{
    return a ? a->numEntries : 0;
}

int SzVolumeCount( SzArchive *a )
{
    return ( a && a->fp ) ? VolCount( a->fp ) : 1;
}

const SzEntry *SzGetEntry( SzArchive *a, int index )
{
    if ( !a || index < 0 || index >= a->numEntries )
        return NULL;
    return &a->entries[index];
}

const char *SzEntryMethod( SzArchive *a, int index )
{
    static char buf[32];
    SzEntry  *e;
    SzFolder *fo;
    const char *m;

    buf[0] = '\0';
    if ( !a || index < 0 || index >= a->numEntries )
        return buf;
    e = &a->entries[index];
    if ( e->folderIndex < 0 )                 /* directory / empty file */
        return buf;

    fo = &a->folders[e->folderIndex];
    if ( fo->unsupported )                    /* parsed, but not decodable */
    {
        lstrcpy( buf, "unsupported" );
        return buf;
    }
    m  = ( fo->method == SZ_M_COPY )  ? "Copy"
       : ( fo->method == SZ_M_LZMA )  ? "LZMA"
       : ( fo->method == SZ_M_LZMA2 ) ? "LZMA2"
       : "?";
    lstrcpy( buf, m );
    if ( fo->filter == SZ_F_BCJ_X86 )
        lstrcat( buf, "+BCJ" );
    if ( fo->filter == SZ_F_DELTA )
        lstrcat( buf, "+Delta" );
    if ( fo->isBcj2 )
        lstrcat( buf, "+BCJ2" );
    return buf;
}

/* The folder's packed size, reported on its first member only.  It is the
 * sum of every packed stream the folder owns - four for BCJ2 - and those
 * start at firstPackStream, not at the folder's own number: past a BCJ2
 * folder the two no longer match. */
uint32_t SzEntryPacked( SzArchive *a, int index )
{
    SzEntry  *e;
    SzFolder *fo;
    uint32_t  sum = 0, k;

    if ( !a || index < 0 || index >= a->numEntries )
        return 0xFFFFFFFFUL;
    e = &a->entries[index];
    if ( e->folderIndex < 0 || (uint32_t)e->folderIndex >= a->numFolders )
        return 0xFFFFFFFFUL;
    fo = &a->folders[e->folderIndex];
    if ( fo->firstEntry != index )
        return 0xFFFFFFFFUL;
    for ( k = 0; k < fo->numPackStreams; k++ )
    {
        uint32_t p = fo->firstPackStream + k;
        if ( p >= a->numPackStreams ) break;
        sum = SzAddSat( sum, a->packSizes[p] );
    }
    /* 0xFFFFFFFF is the "nothing to report" answer, so a full one stops
     * just short of it. */
    return ( sum == 0xFFFFFFFFUL ) ? 0xFFFFFFFEUL : sum;
}

int SzOpen( const char *path, SzArchive **out )
{
    return SzOpenPw( path, NULL, out );
}

void SzSetPassword( SzArchive *a, const char *pw )
{
    if ( !a ) return;

    if ( !pw || !pw[0] )
    {
        a->password[0] = '\0';
        a->havePw      = 0;
        return;
    }
    strncpy( a->password, pw, AC_MAX_PW );
    a->password[ AC_MAX_PW ] = '\0';
    a->havePw = 1;
}

int SzNeedsPassword( SzArchive *a )
{
    unsigned i;

    if ( !a ) return 0;
    for ( i = 0; i < a->numFolders; i++ )
        if ( a->folders[i].encrypted )
            return 1;
    return 0;
}

void SzClose( SzArchive *a )
{
    if ( a )
    {
        if ( a->fp )       VolClose( a->fp );
        if ( a->entries )  free( a->entries );
        if ( a->nameBlob ) free( a->nameBlob );
        if ( a->nameOff )  free( a->nameOff );
        free( a );
    }
}

/*---- Path helpers -------------------------------------------------------- */

/* Create directory 'path' and every parent component (back-slash separated). */
static void MakeTree( const char *path )
{
    char  buf[SZ_MAX_NAME * 2];
    char *p;

    lstrcpyn( buf, path, sizeof( buf ) );

    p = buf;
    if ( p[0] && p[1] == ':' ) p += 2;     /* skip drive spec   */
    if ( *p == '\\' ) p++;                 /* skip leading root */

    for ( ; *p; p++ )
    {
        if ( *p == '\\' )
        {
            *p = '\0';
            _mkdir( buf );
            *p = '\\';
        }
    }
    _mkdir( buf );
}

/* Create the parent directory tree of a file path. */
static void MakeParentTree( const char *filePath )
{
    char  buf[SZ_MAX_NAME * 2];
    char *bs;

    lstrcpyn( buf, filePath, sizeof( buf ) );
    bs = strrchr( buf, '\\' );
    if ( bs )
    {
        *bs = '\0';
        if ( buf[0] )
            MakeTree( buf );
    }
}

/* Build destDir\name with the name made filesystem-safe - ArcFsName also
 * normalises '/' to '\' (invalid characters, device names, 8.3 truncation
 * on DOS/Win32s; see ARCFILE.C). */
static void BuildPath( char *dst, int dstSize,
                       const char *destDir, const char *name, int isDir )
{
    char        rel[SZ_MAX_NAME];
    const char *s;
    int         n = 0;

    ArcFsName( rel, sizeof( rel ), name, isDir );

    /* Join with EXACTLY one separator.  A destination that already ends in
     * one is the whole reason this is not a wsprintf( "%s\\%s" ): the root of
     * a drive is spelt "C:\", and pasting another backslash on made
     * "C:\\FILE.TXT", which INT 21h will not open - so extracting to the root
     * of any drive failed while every subfolder worked.  '/' counts as a
     * separator too: a destination typed as "C:/" is the same folder. */
    if ( destDir && destDir[0] )
    {
        while ( destDir[n] && n < dstSize - 2 ) { dst[n] = destDir[n]; n++; }
        if ( n > 0 && dst[n-1] != '\\' && dst[n-1] != '/' ) dst[n++] = '\\';
    }
    for ( s = rel; *s && n < dstSize - 1; s++ ) dst[n++] = *s;
    dst[n] = '\0';
}

/*---- Extraction ---------------------------------------------------------- */

/* Stamp an extracted file with the entry's stored modification time (7z keeps
 * a UTC FILETIME, so it goes to SetFileMTime directly). */
static void ApplySzTime( const char *outPath, const SzEntry *e )
{
    FILETIME ft;
    if ( !e->hasMtime ) return;
    ft.dwLowDateTime  = e->mtimeLo;
    ft.dwHighDateTime = e->mtimeHi;
    SetFileMTime( outPath, &ft );
}

/* Then its attributes - after the time, which cannot be set on a file that
 * is already read-only. */
static void ApplySzAttr( const char *outPath, const SzEntry *e, int isDir )
{
    if ( e->hasAttrib ) SetFileDosAttr( outPath, e->attrib, isDir );
}

/* Create an empty file entry (no compressed data). */
static int WriteEmptyEntry( const SzEntry *e, const char *destDir )
{
    char  outPath[SZ_MAX_NAME * 4];
    FILE *fout;
    if ( !destDir ) return SZ_OK;              /* test only */
    /* An empty file, never a directory. */
    BuildPath( outPath, sizeof( outPath ), destDir, e->name, 0 );
    /* Nothing to create, or skipped/cancelled at the 8.3 prompt - see
     * ArcNameVerdict in ARCDEFS.H. */
    if ( ArcNameVerdict() == ARC_NAME_ABORT ) return SZ_ERR_CANCEL;
    if ( ArcNameVerdict() == ARC_NAME_SKIP )  return SZ_OK;
    if ( !ArcWantWrite( outPath ) )
        return SZ_OK;                  /* exists and the user chose to keep it */
    MakeParentTree( outPath );
    fout = fopen( outPath, "wb" );
    if ( !fout ) return SZ_ERR_WRITE;
    fclose( fout );
    ApplySzTime( outPath, e );
    ApplySzAttr( outPath, e, 0 );
    return SZ_OK;
}

/* Create a directory entry (and its parents). */
static void WriteDirEntry( const SzEntry *e, const char *destDir )
{
    char outPath[SZ_MAX_NAME * 4];
    if ( !destDir ) return;                    /* test only */
    if ( ArcFlattenPaths() ) return;           /* extracting without paths */
    BuildPath( outPath, sizeof( outPath ), destDir, e->name, 1 );
    if ( ArcNameVerdict() != ARC_NAME_OK ) return;   /* "." makes no folder */
    MakeTree( outPath );
    ApplySzAttr( outPath, e, 1 );
}

/*===========================================================================
 * Streaming folder extraction
 *
 * A folder's decoded bytes are pushed through a short pipeline rather than
 * collected in one buffer:
 *
 *     packed file bytes -> LZMA/LZMA2 (ring dictionary) -> [BCJ] -> sink
 *
 * The sink knows where each entry starts and ends inside the folder's output
 * stream, so it opens each file, writes and CRCs it as the bytes arrive, and
 * closes it at its boundary.  Nothing but the dictionary and small work
 * buffers is ever held, so a 500 MB solid folder costs the same as a 5 MB one.
 *===========================================================================*/

/*---- Packed input: read the folder's compressed bytes from the archive ----
 * When the folder is encrypted the same reader decrypts on the way through, so
 * the LZMA decoder above it is unchanged and unaware.
 *
 * The awkward part is that CBC only moves in 16-byte blocks while the decoder
 * asks for whatever it happens to want.  Rather than force the caller into
 * block-sized requests, whole blocks are decrypted straight into the caller's
 * buffer and a single block of spill is carried here for the ragged tail.  The
 * arithmetic that makes this safe: the encrypted stream length is always a
 * multiple of 16, so reading ceil(delivered/16) blocks can never run past the
 * end of the packed stream and into the next one.
 *--------------------------------------------------------------------------*/
typedef struct {
    VolFile  *fp;
    uint32_t remaining;

    int         encrypted;
    AesCbcState cbc;
    uint8_t     carry[16];      /* decrypted spill from a partial block     */
    int         carryPos, carryLen;
} SzPackSrc;

static void SzPackSrcInit( SzPackSrc *s, VolFile *fp, uint32_t remaining )
{
    memset( s, 0, sizeof( *s ) );
    s->fp        = fp;
    s->remaining = remaining;
}

static uint32_t SzReadPacked( void *user, uint8_t *buf, uint32_t len )
{
    SzPackSrc *s = (SzPackSrc *)user;
    size_t     n;
    uint32_t   done = 0;

    if ( len > s->remaining ) len = s->remaining;
    if ( len == 0 ) return 0;

    if ( !s->encrypted )
    {
        n = VolRead( buf, 1, len, s->fp );
        s->remaining -= (uint32_t)n;
        return (uint32_t)n;
    }

    /* 1. anything left over from the last partial block */
    while ( s->carryLen > 0 && done < len )
    {
        buf[ done++ ] = s->carry[ s->carryPos++ ];
        s->carryLen--;
    }

    /* 2. whole blocks, decrypted in place in the caller's buffer */
    {
        uint32_t whole = ( len - done ) & ~15UL;

        if ( whole )
        {
            n = VolRead( buf + done, 1, whole, s->fp );
            n &= ~(size_t)15;               /* a short read cannot be used  */
            if ( n )
            {
                AesCbcDecrypt( &s->cbc, buf + done, (uint32_t)n );
                done += (uint32_t)n;
            }
            if ( n < whole )
            {
                s->remaining -= done;       /* truncated stream             */
                return done;
            }
        }
    }

    /* 3. a ragged tail: decrypt one block and keep what is not wanted yet */
    if ( done < len )
    {
        n = VolRead( s->carry, 1, 16, s->fp );
        if ( n == 16 )
        {
            AesCbcDecrypt( &s->cbc, s->carry, 16 );
            s->carryPos = 0;
            s->carryLen = 16;
            while ( s->carryLen > 0 && done < len )
            {
                buf[ done++ ] = s->carry[ s->carryPos++ ];
                s->carryLen--;
            }
        }
    }

    s->remaining -= done;
    return done;
}

/*---------------------------------------------------------------------------
 * Turn a folder's AES coder properties into a keyed CBC state.
 *
 * The property layout is compact to the point of being cryptic:
 *   byte 0   bits 0-5  numCyclesPower
 *            bit  6    the IV is at least one byte long
 *            bit  7    the salt is at least one byte long
 *   byte 1   high nibble  extra salt bytes, low nibble  extra IV bytes
 *   then     salt, then IV - the IV zero-padded to the full 16 on use.
 *
 * Returns SZ_ERR_PASSWORD when no password has been set: the caller turns that
 * into a prompt.  Deriving the key is the expensive step (2^numCyclesPower
 * SHA-256 rounds), so this is called once per folder and never per entry.
 *--------------------------------------------------------------------------*/
#define SZ_MAX_CYCLES_POWER 24      /* 16.7M rounds; 7-Zip's default is 19  */

static int SzFolderKey( SzArchive *a, const SzFolder *fo, AesCbcState *cbc )
{
    const uint8_t *p = fo->aesProps;
    uint8_t        salt[16], iv[16], key[32];
    unsigned       saltSize, ivSize, off;
    int            ncp;

    if ( !a->havePw )
        return SZ_ERR_PASSWORD;
    if ( fo->aesPropsSize < 1 )
        return SZ_ERR_FORMAT;

    ncp      = p[0] & 0x3F;
    saltSize = ( p[0] >> 7 ) & 1;
    ivSize   = ( p[0] >> 6 ) & 1;

    if ( fo->aesPropsSize >= 2 )
    {
        saltSize += (unsigned)( p[1] >> 4 );
        ivSize   += (unsigned)( p[1] & 0x0F );
        off       = 2;
    }
    else
    {
        if ( saltSize || ivSize ) return SZ_ERR_FORMAT;
        off = 1;
    }

    if ( saltSize > 16 || ivSize > 16 )                  return SZ_ERR_FORMAT;
    if ( fo->aesPropsSize < off + saltSize + ivSize )    return SZ_ERR_FORMAT;

    /* A cycles power this high is not an archive anybody made on purpose; it
     * is either damage or a denial-of-service, and either way the machine
     * would appear to hang with no way to cancel - key derivation runs before
     * the progress callback exists.  Refuse with a reason instead. */
    if ( ncp > SZ_MAX_CYCLES_POWER && ncp != 0x3F )      return SZ_ERR_UNSUPPORTED;

    memset( salt, 0, sizeof( salt ) );
    memset( iv,   0, sizeof( iv ) );
    if ( saltSize ) memcpy( salt, p + off, saltSize );
    if ( ivSize )   memcpy( iv, p + off + saltSize, ivSize );

    SzAesDeriveKey( a->password, ncp, salt, (int)saltSize, key );
    return AesCbcInit( cbc, key, 32, iv );
}

/*---- BCJ x86 stage: filters the decoder's output on its way to the sink --- */

typedef struct {
    SzBcj    st;
    uint8_t *buf;            /* carry-over bytes + the run being converted */
    uint32_t nCarry;
    LzmaEmit next;           /* downstream sink */
    void    *nextUser;
} SzBcjStage;

static int SzBcjEmit( void *user, const uint8_t *data, uint32_t len )
{
    SzBcjStage *s = (SzBcjStage *)user;

    while ( len )
    {
        uint32_t take = SZ_BCJ_BUF - s->nCarry;
        uint32_t have, done;

        if ( take > len ) take = len;
        memcpy( s->buf + s->nCarry, data, take );
        have = s->nCarry + take;
        data += take;
        len  -= take;

        done = BcjX86Chunk( &s->st, s->buf, have );
        if ( done && !s->next( s->nextUser, s->buf, done ) )
            return 0;

        s->nCarry = have - done;
        if ( s->nCarry )
            memmove( s->buf, s->buf + done, s->nCarry );
    }
    return 1;
}

/* Push the last few bytes (too short to hold a rel32 operand) through as-is. */
static int SzBcjFinish( SzBcjStage *s )
{
    if ( s->nCarry )
    {
        if ( !s->next( s->nextUser, s->buf, s->nCarry ) ) return 0;
        s->nCarry = 0;
    }
    return 1;
}

/*---- Delta stage --------------------------------------------------------- *
 * The streamed form of DeltaDecodeRun: the decoder's output is copied into a
 * staging buffer a piece at a time, undone there, and passed on.  Nothing is
 * ever held back, so there is no finish step.
 *-------------------------------------------------------------------------- */
typedef struct {
    uint8_t  hist[256];
    unsigned dist, pos;
    uint8_t *buf;            /* SZ_BCJ_BUF staging */
    LzmaEmit next;           /* downstream sink */
    void    *nextUser;
} SzDeltaStage;

static int SzDeltaEmit( void *user, const uint8_t *data, uint32_t len )
{
    SzDeltaStage *s = (SzDeltaStage *)user;

    while ( len )
    {
        uint32_t take = ( len > SZ_BCJ_BUF ) ? SZ_BCJ_BUF : len;
        memcpy( s->buf, data, take );
        DeltaDecodeRun( s->hist, s->dist, &s->pos, s->buf, take );
        if ( !s->next( s->nextUser, s->buf, take ) ) return 0;
        data += take;
        len  -= take;
    }
    return 1;
}

/*---- BCJ2 stage ---------------------------------------------------------- *
 * BCJ2 splits x86 branch TARGETS out of the code into two side streams, so
 * that the main stream compresses without the noise of absolute addresses.
 * Rebuilding the code needs four inputs at once:
 *
 *   main  - the code with the target operands removed   (streamed)
 *   call  - the 4-byte big-endian targets of E8 CALLs   (buffered)
 *   jump  - the same for E9 JMPs and 0F 8x Jcc          (buffered)
 *   rc    - a range-coded bit per branch OPCODE saying whether that opcode
 *           really had its target extracted                (buffered)
 *
 * Only 'main' is streamed; the other three are held whole, which is what
 * keeps this affordable.  They are small - a few bytes per branch - and
 * their sizes are known from the header before anything is allocated, so an
 * oversized one is refused rather than attempted.  The converter itself is
 * a state machine over the main bytes: nothing about it needs main in RAM.
 *
 * The transform is position-dependent: a stored target is absolute and the
 * emitted operand is relative, so the output position at the operand has to
 * be tracked exactly - which is why outPos counts EMITTED bytes, including
 * the four this stage inserts itself.
 *-------------------------------------------------------------------------- */

/* Branch opcodes BCJ2 considers: E8, E9, and the 0F 8x two-byte Jcc. */
#define SZ_IS_J( b0, b1 ) ( ( ( (b1) & 0xFE ) == 0xE8 ) || \
                            ( (b0) == 0x0F && ( (b1) & 0xF0 ) == 0x80 ) )

#define SZ_RC_TOP_VALUE   ( 1UL << 24 )
#define SZ_RC_MODEL_TOTAL ( 1 << 11 )
#define SZ_RC_MOVE_BITS   5

typedef struct {
    /* range-coded control stream, held whole */
    const uint8_t *rc;
    uint32_t       rcLen, rcPos;
    uint32_t       range, code;
    uint16_t       probs[256 + 2];

    /* branch target streams, held whole */
    const uint8_t *call;  uint32_t callLen, callPos;
    const uint8_t *jump;  uint32_t jumpLen, jumpPos;

    /* output position and the byte before the current one */
    uint32_t    outPos, outSize;
    uint8_t     prevByte;

    uint8_t    *obuf;             /* staging, SZ_BCJ_BUF bytes */
    uint32_t    oN;

    LzmaEmit    next;             /* downstream sink */
    void       *nextUser;
    int         err;              /* SZ_OK or SZ_ERR_DATA on a short stream */
} SzBcj2Stage;

static void Bcj2Init( SzBcj2Stage *s )
{
    int i;
    for ( i = 0; i < 256 + 2; i++ )
        s->probs[i] = SZ_RC_MODEL_TOTAL >> 1;
    s->rcPos    = 0;
    s->callPos  = 0;
    s->jumpPos  = 0;
    s->outPos   = 0;
    s->prevByte = 0;
    s->oN       = 0;
    s->err      = SZ_OK;
    s->range    = 0xFFFFFFFFUL;
    s->code     = 0;
}

/* Prime the range decoder: five bytes, the first of which is discarded. */
static int Bcj2RcStart( SzBcj2Stage *s )
{
    int i;
    if ( s->rcLen < 5 ) { s->err = SZ_ERR_DATA; return 0; }
    s->rcPos = 1;                              /* byte 0 is always zero */
    s->code  = 0;
    for ( i = 0; i < 4; i++ )
        s->code = ( s->code << 8 ) | (uint32_t)s->rc[s->rcPos++];
    s->range = 0xFFFFFFFFUL;
    return 1;
}

/* One adaptive bit.  Returns 0/1, or -1 when the rc stream runs out. */
static int Bcj2Bit( SzBcj2Stage *s, unsigned idx )
{
    uint16_t *p = &s->probs[idx];
    uint32_t  bound = ( s->range >> 11 ) * (uint32_t)*p;
    int       sym;

    if ( s->code < bound )
    {
        s->range = bound;
        *p = (uint16_t)( *p + ( ( SZ_RC_MODEL_TOTAL - *p ) >> SZ_RC_MOVE_BITS ) );
        sym = 0;
    }
    else
    {
        s->range -= bound;
        s->code  -= bound;
        *p = (uint16_t)( *p - ( *p >> SZ_RC_MOVE_BITS ) );
        sym = 1;
    }
    while ( s->range < SZ_RC_TOP_VALUE )
    {
        if ( s->rcPos >= s->rcLen ) { s->err = SZ_ERR_DATA; return -1; }
        s->code   = ( s->code << 8 ) | (uint32_t)s->rc[s->rcPos++];
        s->range <<= 8;
    }
    return sym;
}

static int Bcj2Put( SzBcj2Stage *s, uint8_t b )
{
    if ( s->outPos >= s->outSize ) return 1;   /* folder complete; drop */
    s->obuf[s->oN++] = b;
    s->outPos++;
    if ( s->oN == SZ_BCJ_BUF )
    {
        if ( !s->next( s->nextUser, s->obuf, s->oN ) ) return 0;
        s->oN = 0;
    }
    return 1;
}

/* Emit callback: receives the main stream and rebuilds the original code. */
static int SzBcj2Emit( void *user, const uint8_t *data, uint32_t len )
{
    SzBcj2Stage *s = (SzBcj2Stage *)user;
    unsigned     i;

    for ( i = 0; i < len; i++ )
    {
        uint8_t b = data[i];

        if ( !Bcj2Put( s, b ) ) return 0;

        if ( SZ_IS_J( s->prevByte, b ) )
        {
            unsigned idx = ( b == 0xE8 ) ? 2 + (unsigned)s->prevByte
                         : ( b == 0xE9 ) ? 1 : 0;
            int bit = Bcj2Bit( s, idx );
            if ( bit < 0 ) return 0;

            if ( bit )
            {
                const uint8_t *v;
                uint32_t       dest;

                if ( b == 0xE8 )
                {
                    if ( s->callPos + 4 > s->callLen )
                        { s->err = SZ_ERR_DATA; return 0; }
                    v = s->call + s->callPos;
                    s->callPos += 4;
                }
                else
                {
                    if ( s->jumpPos + 4 > s->jumpLen )
                        { s->err = SZ_ERR_DATA; return 0; }
                    v = s->jump + s->jumpPos;
                    s->jumpPos += 4;
                }

                /* stored big-endian and absolute; emitted little-endian and
                 * relative to the address just past the operand */
                dest = ( (uint32_t)v[0] << 24 ) | ( (uint32_t)v[1] << 16 ) |
                       ( (uint32_t)v[2] <<  8 ) |   (uint32_t)v[3];
                dest -= ( s->outPos + 4 );

                if ( !Bcj2Put( s, (uint8_t)( dest       ) ) ) return 0;
                if ( !Bcj2Put( s, (uint8_t)( dest >>  8 ) ) ) return 0;
                if ( !Bcj2Put( s, (uint8_t)( dest >> 16 ) ) ) return 0;
                s->prevByte = (uint8_t)( dest >> 24 );
                if ( !Bcj2Put( s, s->prevByte ) ) return 0;
            }
            else
                s->prevByte = b;
        }
        else
            s->prevByte = b;
    }
    return 1;
}

static int SzBcj2Finish( SzBcj2Stage *s )
{
    if ( s->oN )
    {
        if ( !s->next( s->nextUser, s->obuf, s->oN ) ) return 0;
        s->oN = 0;
    }
    return 1;
}

/* Absolute packed-stream index feeding coder 'coderIdx' of folder 'fo', or
 * -1 if that coder is not fed by a packed stream. */
static int SzCoderPackIndex( SzArchive *a, SzFolder *fo, int coderIdx )
{
    int rel = FolderPackForIn( fo, fo->coders[coderIdx].firstIn );
    uint32_t abs;
    if ( rel < 0 ) return -1;
    abs = fo->firstPackStream + (uint32_t)rel;
    if ( abs >= a->numPackStreams ) return -1;
    return (int)abs;
}

/* Decode one sub-coder of a BCJ2 folder whole into a fresh buffer.  Sizes are
 * known from the header, so an oversized stream is refused before any
 * allocation is attempted.  The caller frees *outBuf. */
static int SzDecodeSubCoder( SzArchive *a, SzFolder *fo, int coderIdx,
                             uint8_t **outBuf, uint32_t *outLen )
{
    SzCoder *cd = &fo->coders[coderIdx];
    int      pk = SzCoderPackIndex( a, fo, coderIdx );
    uint32_t packOff, packSize, unpackSize;
    uint8_t *packBuf = NULL, *dst = NULL;
    int      rc = SZ_OK;

    *outBuf = NULL;
    *outLen = 0;
    if ( pk < 0 ) return SZ_ERR_FORMAT;

    packOff    = a->baseOffset + a->packOffset[pk];
    packSize   = a->packSizes[pk];
    unpackSize = cd->unpackSize;

    if ( packSize > SZ_MAX_BUFFER_SIZE || unpackSize > SZ_MAX_BUFFER_SIZE )
        return SZ_ERR_NORAM;

    packBuf = (uint8_t *)malloc( packSize ? packSize : 1 );
    if ( !packBuf ) return SZ_ERR_MEMORY;
    if ( VolSeek( a->fp, (long)packOff, SEEK_SET ) != 0 ||
         VolRead( packBuf, 1, packSize, a->fp ) != packSize )
    {
        free( packBuf );
        return SZ_ERR_READ;
    }

    dst = (uint8_t *)malloc( unpackSize ? unpackSize : 1 );
    if ( !dst ) { free( packBuf ); return SZ_ERR_MEMORY; }

    /* Buffered decode: dst doubles as the match dictionary, so this costs
     * the output size and no separate dictionary. */
    if ( cd->kind == SZ_C_COPY )
    {
        if ( packSize != unpackSize ) rc = SZ_ERR_DATA;
        else memcpy( dst, packBuf, unpackSize );
    }
    else if ( cd->kind == SZ_C_LZMA || cd->kind == SZ_C_LZMA2 )
    {
        int      lzma2 = ( cd->kind == SZ_C_LZMA2 );
        uint32_t dictSize;

        rc = SzDictCheck( lzma2, cd->props, cd->propsSize, unpackSize, &dictSize );
        if ( rc == SZ_OK )
            rc = lzma2 ? Lzma2Decode( cd->props[0], packBuf, packSize, dst, unpackSize )
                       : LzmaDecode( cd->props, cd->propsSize,
                                     packBuf, packSize, dst, unpackSize );
    }
    else
        rc = SZ_ERR_UNSUPPORTED;

    free( packBuf );
    if ( rc != SZ_OK ) { free( dst ); return rc; }
    *outBuf = dst;
    *outLen = unpackSize;
    return SZ_OK;
}

/* Read a folder's raw (uncoded) packed stream whole - the BCJ2 rc stream. */
static int SzReadRawPack( SzArchive *a, int packIdx, uint8_t **outBuf,
                          uint32_t *outLen )
{
    uint32_t off, len;
    uint8_t *buf;

    *outBuf = NULL;
    *outLen = 0;
    if ( packIdx < 0 || (uint32_t)packIdx >= a->numPackStreams )
        return SZ_ERR_FORMAT;
    off = a->baseOffset + a->packOffset[packIdx];
    len = a->packSizes[packIdx];
    if ( len > SZ_MAX_BUFFER_SIZE ) return SZ_ERR_NORAM;

    buf = (uint8_t *)malloc( len ? len : 1 );
    if ( !buf ) return SZ_ERR_MEMORY;
    if ( VolSeek( a->fp, (long)off, SEEK_SET ) != 0 ||
         VolRead( buf, 1, len, a->fp ) != len )
    {
        free( buf );
        return SZ_ERR_READ;
    }
    *outBuf = buf;
    *outLen = len;
    return SZ_OK;
}

/*---- The sink: folder bytes -> the right file, CRC-checked ---------------- */
typedef struct {
    SzArchive     *a;
    const char    *destDir;   /* NULL = test only: CRC but write nothing */
    const int     *order;     /* this folder's entries, ascending offset  */
    int            count;
    int            next;      /* next entry in 'order' to open            */
    const uint8_t *want;      /* per-entry selection flags, NULL = all    */
    uint32_t       pos;       /* absolute position in the folder stream   */

    int         cur;          /* entry currently open, -1 = none          */
    int         curSkip;      /* declined overwrite: decode past, keep    */
    uint32_t    curEnd;       /* folder offset where it ends              */
    FILE       *out;          /* NULL when testing or when not wanted     */
    uint32_t    crc;          /* running CRC of the current entry         */
    char        curPath[SZ_MAX_NAME * 4];

    uint32_t    folderCrc;    /* running CRC of the whole folder output   */
    SzProgress  prog;
    void       *user;
    int         rc;           /* first error, reported by the caller      */

    /* Deleting: the wanted entries' bytes, one after another, go to 'spill'
     * instead of to files (destDir is NULL), still CRC-checked; 'tick' hears
     * of every byte decoded, wanted or not, and may cancel. */
    FILE       *spill;
    int         curSpill;     /* the open entry goes to 'spill'           */
    int       (*tick)( void *tickUser, uint32_t bytes );
    void       *tickUser;
} SzSink;

static int SzSinkWanted( SzSink *s, int idx )
{
    return s->want ? ( s->want[idx] != 0 ) : 1;
}

/* Start the next entry at the current position. */
static int SzSinkOpen( SzSink *s )
{
    int            idx = s->order[s->next];
    const SzEntry *e   = &s->a->entries[idx];

    s->cur     = idx;
    s->curEnd  = e->offsetInFolder + e->size;
    s->crc     = Crc32Init();
    s->out     = NULL;
    s->curSkip = 0;
    s->curSpill = 0;
    s->next++;

    if ( !SzSinkWanted( s, idx ) )
        return 1;                       /* decode past it, write nothing */
    s->curSpill = ( s->spill != NULL );

    if ( s->prog &&
         !s->prog( s->user, idx, s->a->numEntries, e->name ) )
    {
        s->rc = SZ_ERR_CANCEL;
        return 0;
    }

    if ( s->destDir )
    {
        /* A folder's entries reach the sink as files; the directory entries
         * go through WriteDirEntry. */
        BuildPath( s->curPath, sizeof( s->curPath ), s->destDir, e->name, 0 );
        /* A cancelled 8.3 prompt ends the run.  This is the one place where
         * that has to be checked BEFORE the overwrite question, because a
         * solid folder cannot be re-entered: if we decoded past the rest of it
         * we would have to keep asking. */
        if ( ArcNameVerdict() == ARC_NAME_ABORT )
        {
            s->rc = SZ_ERR_CANCEL;
            return 0;
        }
        /* Declined overwrite, a skipped entry, or a name that produces
         * nothing: decode past like an unwanted entry, and never
         * CRC-fail/remove/timestamp the file the user chose to keep. */
        if ( ArcNameVerdict() == ARC_NAME_SKIP || !ArcWantWrite( s->curPath ) )
        {
            s->curSkip = 1;
            return 1;
        }
        MakeParentTree( s->curPath );
        s->out = fopen( s->curPath, "wb" );
        if ( !s->out ) { s->rc = SZ_ERR_WRITE; return 0; }
    }
    return 1;
}

/* Finish the entry at its boundary: verify the CRC and stamp the file. */
static int SzSinkClose( SzSink *s )
{
    const SzEntry *e     = &s->a->entries[s->cur];
    int            check = SzSinkWanted( s, s->cur ) && !s->curSkip;

    if ( s->out )
    {
        fclose( s->out );
        s->out = NULL;
    }

    if ( check && e->hasCrc && Crc32Done( s->crc ) != e->crc )
    {
        /* The bytes are wrong: drop what we wrote rather than leave a corrupt
         * file (the buffered decoder used to CRC before writing at all). */
        if ( s->destDir ) remove( s->curPath );
        s->rc  = SZ_ERR_CRC;
        s->cur = -1;
        return 0;
    }

    if ( check && s->destDir )
    {
        ApplySzTime( s->curPath, e );
        ApplySzAttr( s->curPath, e, 0 );
    }

    s->cur = -1;
    return 1;
}

static int SzSinkEmit( void *user, const uint8_t *data, uint32_t len )
{
    SzSink *s = (SzSink *)user;

    s->folderCrc = Crc32Update( s->folderCrc, data, len );
    if ( s->tick && !s->tick( s->tickUser, len ) )
    {
        s->rc = SZ_ERR_CANCEL;
        return 0;
    }

    while ( len )
    {
        uint32_t take;

        if ( s->cur < 0 )
        {
            uint32_t off;

            if ( s->next >= s->count )      /* nothing left to write */
            {
                s->pos += len;
                return 1;
            }
            off = s->a->entries[s->order[s->next]].offsetInFolder;
            if ( s->pos < off )             /* gap between entries */
            {
                uint32_t skip = off - s->pos;
                if ( skip > len ) skip = len;
                s->pos += skip; data += skip; len -= skip;
                continue;
            }
            if ( s->pos > off ) { s->rc = SZ_ERR_DATA; return 0; }
            if ( !SzSinkOpen( s ) ) return 0;
            if ( s->pos == s->curEnd )      /* zero-length entry */
            {
                if ( !SzSinkClose( s ) ) return 0;
                continue;
            }
        }

        take = s->curEnd - s->pos;
        if ( take > len ) take = len;

        s->crc = Crc32Update( s->crc, data, take );
        if ( s->out && fwrite( data, 1, take, s->out ) != take )
        {
            s->rc = SZ_ERR_WRITE;
            return 0;
        }
        if ( s->curSpill && fwrite( data, 1, take, s->spill ) != take )
        {
            s->rc = SZ_ERR_WRITE;
            return 0;
        }

        s->pos += take; data += take; len -= take;
        if ( s->pos == s->curEnd && !SzSinkClose( s ) ) return 0;
    }
    return 1;
}

/*
 * Decode one folder straight to disk.  'want' is a per-entry flag array (NULL
 * = every entry in the folder); entries that are not wanted are decoded past
 * but not written, which is what a solid folder requires.
 */
static int SzStreamFolderEx( SzArchive *a, uint32_t fIdx, const char *destDir,
                             const uint8_t *want, SzProgress prog, void *user,
                             FILE *spill,
                             int (*tick)( void *tickUser, uint32_t bytes ),
                             void *tickUser )
{
    SzFolder   *fo       = &a->folders[fIdx];
    uint32_t    packOff, packSize;
    SzPackSrc   src;
    SzSink      sink;
    SzBcjStage  bcj;
    SzBcj2Stage bcj2;
    SzDeltaStage delta;
    uint8_t    *callBuf = NULL, *jumpBuf = NULL, *rcBuf = NULL;
    uint32_t    callLen = 0,     jumpLen = 0,     rcLen = 0;
    LzmaEmit    emit     = SzSinkEmit;
    void       *emitUser = &sink;
    int        *order    = NULL;
    int         mainPack;
    int         i, n = 0;
    int         rc = SZ_OK;

    /* Parsed but not decodable (unknown codec, encryption, an odd coder
     * graph).  Only this folder's entries are lost; the rest extract. */
    if ( fo->unsupported )                     return SZ_ERR_UNSUPPORTED;

    /* Which packed stream feeds the main coder.  For a plain folder that is
     * the folder's only one; for BCJ2 it is whichever of the four the bind
     * pairs say, which need not be the first. */
    mainPack = fo->isBcj2
             ? SzCoderPackIndex( a, fo, fo->bcj2Main )
             : (int)fo->firstPackStream;
    if ( mainPack < 0 || (uint32_t)mainPack >= a->numPackStreams )
        return SZ_ERR_FORMAT;
    packOff  = a->baseOffset + a->packOffset[mainPack];
    packSize = a->packSizes[mainPack];

    if ( packSize > SZ_MAX_PACK_SIZE )         return SZ_ERR_TOOBIG;
    if ( fo->unpackSize > SZ_MAX_UNPACK_SIZE ) return SZ_ERR_TOOBIG;

    /* This folder's entries, in stream order. */
    for ( i = 0; i < a->numEntries; i++ )
        if ( a->entries[i].folderIndex == (int)fIdx ) n++;
    if ( n == 0 ) return SZ_OK;

    order = (int *)malloc( (size_t)n * sizeof( int ) );
    if ( !order ) return SZ_ERR_MEMORY;
    n = 0;
    for ( i = 0; i < a->numEntries; i++ )
        if ( a->entries[i].folderIndex == (int)fIdx ) order[n++] = i;
    {   /* sort by offset (they are produced in order, but do not rely on it) */
        int j, k;
        for ( j = 1; j < n; j++ )
        {
            int v = order[j];
            for ( k = j - 1; k >= 0 &&
                  a->entries[order[k]].offsetInFolder >
                  a->entries[v].offsetInFolder; k-- )
                order[k + 1] = order[k];
            order[k + 1] = v;
        }
    }

    sink.a         = a;
    sink.destDir   = destDir;
    sink.order     = order;
    sink.count     = n;
    sink.next      = 0;
    sink.want      = want;
    sink.pos       = 0;
    sink.cur       = -1;
    sink.curSkip   = 0;
    sink.curEnd    = 0;
    sink.out       = NULL;
    sink.crc       = 0;
    sink.folderCrc = Crc32Init();
    sink.prog      = prog;
    sink.user      = user;
    sink.rc        = SZ_OK;
    sink.spill     = spill;
    sink.curSpill  = 0;
    sink.tick      = tick;
    sink.tickUser  = tickUser;

    bcj2.obuf = NULL;
    if ( fo->isBcj2 )
    {
        /* Bring up the three side streams before touching main.  Their
         * sub-decodes are sequential and buffered, so their scratch is gone
         * again before the main dictionary is allocated. */
        rc = SzDecodeSubCoder( a, fo, fo->bcj2Call, &callBuf, &callLen );
        if ( rc == SZ_OK )
            rc = SzDecodeSubCoder( a, fo, fo->bcj2Jump, &jumpBuf, &jumpLen );
        if ( rc == SZ_OK )
            rc = SzReadRawPack( a,
                     (int)( fo->firstPackStream + fo->bcj2RcPack ),
                     &rcBuf, &rcLen );
        if ( rc == SZ_OK )
        {
            bcj2.obuf = (uint8_t *)malloc( SZ_BCJ_BUF );
            if ( !bcj2.obuf ) rc = SZ_ERR_MEMORY;
        }
        if ( rc != SZ_OK )
        {
            if ( callBuf ) free( callBuf );
            if ( jumpBuf ) free( jumpBuf );
            if ( rcBuf )   free( rcBuf );
            if ( bcj2.obuf ) free( bcj2.obuf );
            free( order );
            return rc;
        }

        bcj2.rc       = rcBuf;   bcj2.rcLen   = rcLen;
        bcj2.call     = callBuf; bcj2.callLen = callLen;
        bcj2.jump     = jumpBuf; bcj2.jumpLen = jumpLen;
        bcj2.outSize  = fo->unpackSize;
        bcj2.next     = SzSinkEmit;
        bcj2.nextUser = &sink;
        Bcj2Init( &bcj2 );
        if ( !Bcj2RcStart( &bcj2 ) )
        {
            free( callBuf ); free( jumpBuf ); free( rcBuf );
            free( bcj2.obuf ); free( order );
            return SZ_ERR_DATA;
        }
        emit     = SzBcj2Emit;
        emitUser = &bcj2;
    }

    bcj.buf = NULL;
    if ( fo->filter == SZ_F_BCJ_X86 )
    {
        if ( fo->unpackSize != fo->mainUnpackSize )
        {
            free( order );
            return SZ_ERR_DATA;              /* BCJ must preserve size */
        }
        bcj.buf = (uint8_t *)malloc( SZ_BCJ_BUF );
        if ( !bcj.buf ) { free( order ); return SZ_ERR_MEMORY; }
        BcjInit( &bcj.st );
        bcj.nCarry   = 0;
        bcj.next     = SzSinkEmit;
        bcj.nextUser = &sink;
        emit         = SzBcjEmit;
        emitUser     = &bcj;
    }

    delta.buf = NULL;
    if ( fo->filter == SZ_F_DELTA )
    {
        if ( fo->unpackSize != fo->mainUnpackSize )
        {
            free( order );
            return SZ_ERR_DATA;              /* Delta must preserve size */
        }
        delta.buf = (uint8_t *)malloc( SZ_BCJ_BUF );
        if ( !delta.buf ) { free( order ); return SZ_ERR_MEMORY; }
        memset( delta.hist, 0, sizeof( delta.hist ) );
        delta.dist     = fo->deltaDist;
        delta.pos      = 0;
        delta.next     = SzSinkEmit;
        delta.nextUser = &sink;
        emit           = SzDeltaEmit;
        emitUser       = &delta;
    }

    SzPackSrcInit( &src, a->fp, packSize );
    if ( fo->encrypted )
    {
        int krc = SzFolderKey( a, fo, &src.cbc );
        if ( krc != SZ_OK )
        {
            /* Free what the pipeline already allocated - returning straight
             * out of here would leak the BCJ buffer and the order table. */
            if ( bcj.buf )   free( bcj.buf );
            if ( delta.buf ) free( delta.buf );
            free( order );
            return krc;                 /* SZ_ERR_PASSWORD -> prompt        */
        }
        src.encrypted = 1;
    }
    if ( VolSeek( a->fp, (long)packOff, SEEK_SET ) != 0 )
        rc = SZ_ERR_READ;

    if ( rc == SZ_OK )
    {
        if ( fo->method == SZ_M_COPY )
        {
            /* Stored: hand the packed bytes straight to the pipeline. */
            uint8_t *buf = (uint8_t *)malloc( SZ_BCJ_BUF );
            if ( !buf ) rc = SZ_ERR_MEMORY;
            else
            {
                uint32_t left = fo->mainUnpackSize;

                /* Unencrypted, a stored folder's packed and unpacked sizes are
                 * the same thing.  ENCRYPTED, they are not: CBC works in
                 * 16-byte blocks, so the packed stream is the data padded up
                 * to the next boundary and is legitimately LONGER.  Requiring
                 * equality here is what made every stored-and-encrypted
                 * archive report corrupt data - and only for files whose size
                 * was not already a multiple of 16, which is why two of four
                 * test files passed and looked like a partial success. */
                if ( fo->encrypted )
                {
                    uint32_t padded = ( fo->mainUnpackSize + 15 ) & ~15UL;
                    if ( packSize != padded ) rc = SZ_ERR_DATA;
                }
                else if ( packSize != fo->mainUnpackSize )
                    rc = SZ_ERR_DATA;
                while ( rc == SZ_OK && left )
                {
                    uint32_t got = SzReadPacked( &src, buf,
                                     ( left < SZ_BCJ_BUF ) ? left : SZ_BCJ_BUF );
                    if ( got == 0 ) { rc = SZ_ERR_READ; break; }
                    if ( !emit( emitUser, buf, got ) )
                        rc = sink.rc ? sink.rc : SZ_ERR_CANCEL;
                    left -= got;
                }
                free( buf );
            }
        }
        else if ( fo->method == SZ_M_LZMA )
        {
            uint32_t dictSize;
            rc = SzDictCheck( 0, fo->props, fo->propsSize, fo->mainUnpackSize,
                              &dictSize );
            if ( rc == SZ_OK )
                rc = LzmaDecodeStream( fo->props, fo->propsSize,
                                       SzReadPacked, &src, packSize,
                                       fo->mainUnpackSize, dictSize,
                                       emit, emitUser );
        }
        else /* SZ_M_LZMA2 */
        {
            uint32_t dictSize;
            rc = SzDictCheck( 1, fo->props, fo->propsSize, fo->mainUnpackSize,
                              &dictSize );
            if ( rc == SZ_OK )
                rc = Lzma2DecodeStream( fo->props[0],
                                        SzReadPacked, &src, packSize,
                                        fo->mainUnpackSize, dictSize,
                                        emit, emitUser );
        }
    }

    if ( rc == SZ_OK && bcj.buf && !SzBcjFinish( &bcj ) )
        rc = sink.rc ? sink.rc : SZ_ERR_CANCEL;

    if ( fo->isBcj2 )
    {
        if ( rc == SZ_OK && !SzBcj2Finish( &bcj2 ) )
            rc = sink.rc ? sink.rc : SZ_ERR_CANCEL;
        /* A short call/jump/rc stream shows up as a stage error, not as a
         * decoder error - the main stream was fine. */
        if ( rc == SZ_OK && bcj2.err != SZ_OK )
            rc = bcj2.err;
    }

    /* A sink error (write failure, CRC mismatch, cancel) surfaces as a cancel
     * from the decoder; report what actually went wrong. */
    if ( sink.rc != SZ_OK && ( rc == SZ_OK || rc == SZ_ERR_CANCEL ) )
        rc = sink.rc;

    if ( rc == SZ_OK && sink.pos != fo->unpackSize )
        rc = SZ_ERR_DATA;
    if ( rc == SZ_OK && fo->hasCrc && Crc32Done( sink.folderCrc ) != fo->crc )
        rc = SZ_ERR_CRC;

    /* A file still open here was cut short (cancel, bad data, disk full):
     * remove the fragment rather than leave a truncated file behind. */
    if ( sink.out )
    {
        fclose( sink.out );
        remove( sink.curPath );
    }
    if ( bcj.buf )   free( bcj.buf );
    if ( delta.buf ) free( delta.buf );
    if ( bcj2.obuf ) free( bcj2.obuf );
    if ( callBuf )   free( callBuf );
    if ( jumpBuf )   free( jumpBuf );
    if ( rcBuf )     free( rcBuf );
    free( order );

    /* 7z keeps no password check value anywhere, so a wrong password cannot
     * be detected directly - it simply produces bytes that are not LZMA, and
     * the decoder says so.  When the folder was encrypted, "the data is
     * corrupt" is therefore far more likely to mean "that password is wrong",
     * and saying the latter sends the user somewhere useful.
     *
     * The trade is deliberate and one-directional: a genuinely damaged
     * encrypted archive gets described as a bad password.  That costs a
     * retyped password.  The other way round - telling someone their archive
     * is corrupt because they mistyped - costs them the archive. */
    if ( fo->encrypted && ( rc == SZ_ERR_DATA || rc == SZ_ERR_CRC ) )
        rc = SZ_ERR_BADPASS;

    return rc;
}

static int SzStreamFolder( SzArchive *a, uint32_t fIdx, const char *destDir,
                           const uint8_t *want, SzProgress prog, void *user )
{
    return SzStreamFolderEx( a, fIdx, destDir, want, prog, user,
                             NULL, NULL, NULL );
}

int SzExtractAll( SzArchive *a, const char *destDir,
                  SzProgress prog, void *user )
{
    int      rc = SZ_OK;
    unsigned f;
    int      i;

    if ( !a ) return SZ_ERR_FORMAT;

    /* 1. Directory entries first, so files can drop straight in. */
    for ( i = 0; i < a->numEntries; i++ )
    {
        const SzEntry *e = &a->entries[i];
        if ( e->isDir && e->name[0] )
            WriteDirEntry( e, destDir );
    }

    /* 2. Folder by folder, straight from the decoder to the files.  A folder
     * we cannot decode costs its own entries and nothing more: remember that
     * it happened, carry on, and report it once at the end.  Aborting here
     * would throw away every supported entry after the first bad folder. */
    for ( f = 0; f < a->numFolders; f++ )
    {
        int frc = SzStreamFolder( a, f, destDir, NULL, prog, user );
        if ( frc == SZ_ERR_UNSUPPORTED || frc == SZ_ERR_NORAM )
        {
            if ( rc == SZ_OK ) rc = frc;      /* first reason wins */
            continue;
        }
        if ( frc ) return frc;
    }

    /* 3. Empty files (no folder, not a directory). */
    for ( i = 0; i < a->numEntries; i++ )
    {
        const SzEntry *e = &a->entries[i];
        if ( e->folderIndex == -1 && !e->isDir && e->name[0] )
        {
            int erc;
            if ( prog && !prog( user, i, a->numEntries, e->name ) )
                return SZ_ERR_CANCEL;
            erc = WriteEmptyEntry( e, destDir );
            if ( erc ) return erc;
        }
    }

    /* SZ_OK, or the first skipped folder's reason. */
    return rc;
}

/*
 * Extract a chosen subset of entries (by entry index).  A folder holding any
 * selected entry is decoded once; unselected entries in it are decoded past
 * (a solid folder cannot be entered in the middle) but not written.
 */
int SzExtractItems( SzArchive *a, const int *indices, int count,
                    const char *destDir, SzProgress prog, void *user )
{
    int      rc = SZ_OK;
    int      k;
    unsigned f;
    uint8_t *want;

    if ( !a ) return SZ_ERR_FORMAT;
    if ( count <= 0 ) return SZ_OK;

    want = (uint8_t *)calloc( a->numEntries ? a->numEntries : 1, 1 );
    if ( !want ) return SZ_ERR_MEMORY;
    for ( k = 0; k < count; k++ )
        if ( indices[k] >= 0 && indices[k] < a->numEntries )
            want[indices[k]] = 1;

    /* 1. Selected directory entries. */
    for ( k = 0; k < count; k++ )
    {
        int idx = indices[k];
        if ( idx < 0 || idx >= a->numEntries ) continue;
        if ( a->entries[idx].isDir && a->entries[idx].name[0] )
            WriteDirEntry( &a->entries[idx], destDir );
    }

    /* 2. Folders holding at least one selected entry.  As in SzExtractAll, a
     * folder we cannot decode is noted and stepped over rather than ending
     * the run - the rest of the selection still extracts. */
    for ( f = 0; f < a->numFolders; f++ )
    {
        int used = 0, frc;
        for ( k = 0; k < a->numEntries; k++ )
            if ( want[k] && a->entries[k].folderIndex == (int)f ) { used = 1; break; }
        if ( !used ) continue;

        frc = SzStreamFolder( a, f, destDir, want, prog, user );
        if ( frc == SZ_ERR_UNSUPPORTED || frc == SZ_ERR_NORAM )
        {
            if ( rc == SZ_OK ) rc = frc;
            continue;
        }
        if ( frc ) { rc = frc; break; }
    }

    /* 3. Selected empty files. */
    for ( k = 0; k < count && rc == SZ_OK; k++ )
    {
        int            idx = indices[k];
        const SzEntry *e;
        if ( idx < 0 || idx >= a->numEntries ) continue;
        e = &a->entries[idx];
        if ( e->folderIndex == -1 && !e->isDir && e->name[0] )
        {
            if ( prog && !prog( user, idx, a->numEntries, e->name ) )
                rc = SZ_ERR_CANCEL;
            else
                rc = WriteEmptyEntry( e, destDir );
        }
    }

    free( want );
    return rc;
}

const char *SzErrorText( int code )
{
    switch ( code )
    {
    case SZ_OK:             return "OK";
    case SZ_ERR_OPEN:       return "Cannot open the archive file.";
    case SZ_ERR_READ:       return "Read error or truncated archive.";
    case SZ_ERR_SIG:        return "Not an archive this program recognises "
                                   "(no 7z, zip, RAR, cabinet, COMPRESS.EXE "
                                   "file or FAT image found in it).";
    case SZ_ERR_CRC:        return "CRC mismatch (corrupt archive).";
    case SZ_ERR_FORMAT:     return "Malformed or unexpected archive header.";
    case SZ_ERR_UNSUPPORTED:return "Unsupported archive feature, compression "
                                   "method, or encryption.";
    case SZ_ERR_MEMORY:     return "Out of memory.";
    case SZ_ERR_TOOBIG:     return "Archive exceeds a structural limit of this "
                                   "extractor (entry count, or a size the "
                                   "format should never reach).";
    case SZ_ERR_WRITE:      return "Cannot create or write an output file.";
    case SZ_ERR_DATA:       return "Corrupt compressed data.";
    case SZ_ERR_CANCEL:     return "Cancelled.";
    case SZ_ERR_NORAM:      return "Not enough memory: this archive needs more "
                                   "RAM in one block than this machine can "
                                   "spare.";
    case SZ_ERR_PASSWORD:   return "This archive is encrypted - a password is "
                                   "needed.";
    case SZ_ERR_BADPASS:    return "Wrong password.";
    case SZ_ERR_VOLUME:     return "This archive is in several volumes and "
                                   "one of them is missing - copy the whole "
                                   "set to one place and open the first.";
    case SZ_ERR_NOFILES:    return "No files to compress: nothing matched, or "
                                   "everything that matched was excluded.";
    case SZ_ERR_PWDAMAGED:  return "Wrong password, or the archive is damaged.";
    default:                return "Unknown error.";
    }
}

/*===========================================================================
 * Deleting entries (ArcDeleteItems in ARCFILE.H)
 *
 * A 7z keeps its files in folders - solid streams, often one for the whole
 * archive - so what deleting costs depends on which folders the files to go
 * are in:
 *
 *   a folder that keeps all its files is copied across byte for byte, its
 *     header record too, whatever its coders are and whether or not this
 *     program could decode them;
 *   a folder that keeps none is left out;
 *   a folder that keeps SOME is decoded into a scratch file beside the
 *     archive (ArcDelScratch), only the files being kept written to it, and
 *     those bytes are compressed again as a new folder: LZMA2, behind the
 *     filter the old folder had (BCJ2 becomes BCJ, which needs no side
 *     streams), or stored if the old one was stored.  If the old folder was
 *     encrypted, the new one is encrypted again with the same password.
 *
 * The header is written anew - pack sizes, folders, substreams, the file
 * list - from what SzOpen parsed, and packed with LZMA as 7-Zip packs its
 * own; AES-encrypted as well when the old header was.  The names go out as
 * the old header had them, in UTF-16, not as this code page shows them.
 * Each file keeps its name, size, CRC, modification time and attributes;
 * creation and access times, which 7-Zip only stores when asked to, are not
 * carried over, and neither are folder-level CRCs (every file still has its
 * own).
 *
 * A self-extracting archive keeps its stub: everything before the start
 * header goes across first, so the offsets in the new header, which count
 * from the end of the start header, come out the same way.
 *===========================================================================*/

#define SZD_BUF         32768U
#define SZD_AES_CYCLES  19              /* 7-Zip's default key stretching */
#define SZD_AES_PROPS   18              /* two bytes, then a 16-byte IV   */

/* One folder of the new archive. */
typedef struct {
    uint32_t src;                       /* its folder in the old archive  */
    int      rebuilt;                   /* compressed again, not copied   */

    /* rebuilt only */
    int      method;                    /* SZ_M_COPY or SZ_M_LZMA2        */
    int      filter;                    /* SZ_F_NONE / _BCJ_X86 / _DELTA  */
    unsigned delta;
    uint8_t  lzProp;                    /* LZMA2's property byte          */
    int      aes;
    uint8_t  aesProps[SZD_AES_PROPS];
    uint32_t unpack;                    /* the kept files' bytes          */
    uint32_t mainPack;                  /* what the main coder produced   */
    uint32_t packSize;                  /* what went into the archive     */
} SzdFolder;

typedef struct {
    SzArchive      *a;
    FILE           *out;
    ArcCompProgress prog;
    void           *user;
    uint32_t        done, total;        /* bytes of work                  */
    int             fileIndex, fileCount;
    const char     *name;
    int             cancelled;

    /* One key serves every folder this run encrypts, and the header: the
     * derivation is the slow part, and only the IV changes per folder. */
    int             haveKey;
    uint8_t         rk[240];
    uint8_t         ivSeed[32];
    uint32_t        ivCount;
} SzdJob;

static int SzdTick( SzdJob *j, uint32_t bytes )
{
    j->done += bytes;
    if ( !j->prog ) return 1;
    if ( !j->prog( j->user, j->fileIndex, j->fileCount, j->name ? j->name : "",
                   j->done / 1024, j->total / 1024 ) )
    {
        j->cancelled = 1;
        return 0;
    }
    return 1;
}

static int SzdSinkTick( void *user, uint32_t bytes )
{
    return SzdTick( (SzdJob *)user, bytes );
}

/* The sink names each file kept as its bytes start to arrive. */
static int SzdSinkEntry( void *user, int fileIndex, int fileCount,
                         const char *name )
{
    SzdJob *j = (SzdJob *)user;

    (void)fileIndex; (void)fileCount;
    j->name = name;
    j->fileIndex++;
    return !j->cancelled;
}

/*---- AES-256-CBC, writing ------------------------------------------------- */

/* A fresh IV.  It has only to differ from folder to folder and run to run,
 * not to be secret, so the clock and a counter through SHA-256 will do. */
static void SzdNewIv( SzdJob *j, uint8_t iv[16] )
{
    SHA256_CTX c;
    uint8_t    d[32];
    uint32_t   v[4];

    v[0] = (uint32_t)time( NULL );
    v[1] = j->ivCount++;
    v[2] = (uint32_t)ftell( j->out );
    v[3] = j->done;
    sha256_init( &c );
    sha256_update( &c, j->ivSeed, sizeof( j->ivSeed ) );
    sha256_update( &c, v, sizeof( v ) );
    sha256_final( &c, d );
    memcpy( j->ivSeed, d, sizeof( j->ivSeed ) );
    memcpy( iv, d, 16 );
}

/* The key from the archive's password - no salt, as 7-Zip writes it - and
 * the coder properties for a new IV. */
static int SzdAesBegin( SzdJob *j, uint8_t props[SZD_AES_PROPS], uint8_t iv[16] )
{
    if ( !j->a->havePw ) return SZ_ERR_PASSWORD;
    if ( !j->haveKey )
    {
        uint8_t key[32];
        SzAesDeriveKey( j->a->password, SZD_AES_CYCLES, NULL, 0, key );
        aes256_expand_key( key, j->rk );
        memset( key, 0, sizeof( key ) );
        j->haveKey = 1;
    }
    SzdNewIv( j, iv );
    props[0] = (uint8_t)( 0x40 | SZD_AES_CYCLES );  /* an IV, no salt   */
    props[1] = 0x0F;                                /* the IV: 16 bytes */
    memcpy( props + 2, iv, 16 );
    return SZ_OK;
}

/* Where a coder's output goes: the archive or a buffer, through AES-CBC
 * when 'rk' is set.  'plain' counts what came in, 'written' what went out -
 * the second rounded up to whole 16-byte blocks when encrypting. */
typedef struct {
    FILE          *f;
    HBuf          *mem;
    const uint8_t *rk;
    uint8_t        iv[16];
    uint8_t        blk[16];
    unsigned       have;
    uint32_t       plain, written;
} SzdOut;

static int SzdRaw( SzdOut *o, const uint8_t *data, uint32_t len )
{
    o->written += len;
    if ( o->mem )
    {
        HPut( o->mem, data, len );
        return !o->mem->failed;
    }
    return fwrite( data, 1, (size_t)len, o->f ) == (size_t)len;
}

static void SzdBlock( SzdOut *o )
{
    unsigned k;

    for ( k = 0; k < 16; k++ ) o->blk[k] ^= o->iv[k];
    aes_encrypt( o->rk, 14, o->blk, o->blk );
    memcpy( o->iv, o->blk, 16 );
    o->have = 0;
}

static int SzdPut( void *user, const uint8_t *data, uint32_t len )
{
    SzdOut *o = (SzdOut *)user;

    o->plain += len;
    if ( !o->rk ) return SzdRaw( o, data, len );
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
            SzdBlock( o );
            if ( !SzdRaw( o, o->blk, 16 ) ) return 0;
        }
    }
    return 1;
}

/* The last block, padded with zeros as 7-Zip pads it. */
static int SzdPutEnd( SzdOut *o )
{
    if ( !o->rk || o->have == 0 ) return 1;
    memset( o->blk + o->have, 0, 16 - o->have );
    SzdBlock( o );
    return SzdRaw( o, o->blk, 16 );
}

/*---- The kept bytes, back out of the scratch file ------------------------- */
typedef struct {
    FILE    *f;
    SzdJob  *j;
    int      err;
    int      filter;
    unsigned delta, dPos;
    uint8_t  dHist[256];
    BcjEnc   bcj;
    uint8_t *bbuf;
    uint32_t bHave, bDone, bPos;
    int      bEof;
} SzdIn;

static uint32_t SzdRawRead( SzdIn *in, uint8_t *buf, uint32_t len )
{
    size_t n = fread( buf, 1, (size_t)len, in->f );

    if ( n == 0 && ferror( in->f ) ) in->err = SZ_ERR_READ;
    return (uint32_t)n;
}

/* What the encoder pulls: the spilled bytes through the folder's filter -
 * the same stages SZWRITE.C runs over files read from disk. */
static uint32_t SzdRead( void *user, uint8_t *buf, uint32_t len )
{
    SzdIn *in = (SzdIn *)user;
    uint32_t n;

    if ( in->err || in->j->cancelled ) return 0;
    if ( in->filter == SZ_F_DELTA )
    {
        unsigned i;
        unsigned k = in->dPos;

        n = SzdRawRead( in, buf, len );
        for ( i = 0; i < n; i++ )
        {
            uint8_t cur = buf[i];
            buf[i] = (uint8_t)( cur - in->dHist[k] );
            in->dHist[k] = cur;
            if ( ++k == in->delta ) k = 0;
        }
        in->dPos = k;
        return n;
    }
    if ( in->filter != SZ_F_BCJ_X86 ) return SzdRawRead( in, buf, len );

    if ( in->bPos == in->bDone )
    {
        uint32_t tail = in->bHave - in->bDone;
        if ( tail ) memmove( in->bbuf, in->bbuf + in->bDone, tail );
        in->bHave = tail;
        in->bDone = in->bPos = 0;
        while ( !in->bEof && in->bHave < SZD_BUF )
        {
            uint32_t got = SzdRawRead( in, in->bbuf + in->bHave, SZD_BUF - in->bHave );
            if ( got == 0 ) in->bEof = 1;
            in->bHave += got;
        }
        if ( in->bHave == 0 ) return 0;
        in->bDone = BcjEncChunk( &in->bcj, in->bbuf, in->bHave );
        if ( in->bEof ) in->bDone = in->bHave;      /* the tail as it is */
        if ( in->bDone == 0 ) return 0;
    }
    n = in->bDone - in->bPos;
    if ( n > len ) n = len;
    memcpy( buf, in->bbuf + in->bPos, n );
    in->bPos += n;
    return n;
}

typedef struct {
    SzdJob  *j;
    uint32_t last;
} SzdEncProg;

static int SzdEncProgress( void *user, uint32_t inDone, uint32_t outDone )
{
    SzdEncProg *p = (SzdEncProg *)user;
    uint32_t    step = inDone - p->last;

    (void)outDone;
    p->last = inDone;
    return SzdTick( p->j, step );
}

/*---- Copying and rebuilding ----------------------------------------------- */

/* 'len' bytes from 'from' in the old archive to the end of the new one. */
static int SzdCopy( SzdJob *j, long from, uint32_t len, uint8_t *buf, int count )
{
    if ( VolSeek( j->a->fp, from, SEEK_SET ) != 0 ) return SZ_ERR_READ;
    while ( len > 0 )
    {
        uint32_t part = ( len > SZD_BUF ) ? SZD_BUF : len;

        if ( VolRead( buf, 1, part, j->a->fp ) != part ) return SZ_ERR_READ;
        if ( fwrite( buf, 1, (size_t)part, j->out ) != (size_t)part )
            return SZ_ERR_WRITE;
        len -= part;
        if ( count && !SzdTick( j, part ) ) return SZ_ERR_CANCEL;
    }
    return SZ_OK;
}

/* Decode folder fo->src keeping only what 'want' marks, then compress that
 * into the new archive as the folder 'fo' describes. */
static int SzdRebuild( SzdJob *j, SzdFolder *fo, const uint8_t *want, uint8_t *buf )
{
    SzArchive *a   = j->a;
    SzFolder  *sf  = &a->folders[fo->src];
    FILE      *spill;
    SzdIn      in;
    SzdOut     o;
    uint8_t    iv[16];
    uint32_t   inT = 0, outT = 0;
    int        rc;

    spill = ArcDelScratch();
    if ( !spill ) return SZ_ERR_WRITE;

    rc = SzStreamFolderEx( a, fo->src, NULL, want, SzdSinkEntry, j,
                           spill, SzdSinkTick, j );
    if ( j->cancelled ) rc = SZ_ERR_CANCEL;
    if ( rc == SZ_OK && ( fflush( spill ) != 0 || fseek( spill, 0L, SEEK_SET ) != 0 ) )
        rc = SZ_ERR_WRITE;

    fo->method = ( sf->method == SZ_M_COPY ) ? SZ_M_COPY : SZ_M_LZMA2;
    fo->filter = SZ_F_NONE;
    if ( fo->method == SZ_M_LZMA2 )
    {
        if ( sf->filter == SZ_F_BCJ_X86 || sf->isBcj2 ) fo->filter = SZ_F_BCJ_X86;
        else if ( sf->filter == SZ_F_DELTA )
        {
            fo->filter = SZ_F_DELTA;
            fo->delta  = sf->deltaDist;
        }
    }
    fo->aes = sf->encrypted;

    memset( &o, 0, sizeof( o ) );
    o.f = j->out;
    if ( rc == SZ_OK && fo->aes )
    {
        rc = SzdAesBegin( j, fo->aesProps, iv );
        o.rk = j->rk;
        memcpy( o.iv, iv, 16 );
    }

    memset( &in, 0, sizeof( in ) );
    in.f      = spill;
    in.j      = j;
    in.filter = fo->filter;
    in.delta  = fo->delta;
    if ( rc == SZ_OK && fo->filter == SZ_F_BCJ_X86 )
    {
        in.bbuf = (uint8_t *)malloc( SZD_BUF );
        if ( !in.bbuf ) rc = SZ_ERR_MEMORY;
    }

    if ( rc == SZ_OK && fo->method == SZ_M_LZMA2 )
    {
        LzmaEncProps p;
        SzdEncProg   ep;

        LzmaEncPropsInit( &p, SzwDictFor( fo->unpack ) );
        fo->lzProp = Lzma2EncPropByte( &p );
        ep.j = j;
        ep.last = 0;
        rc = Lzma2Encode( &p, SzdRead, &in, SzdPut, &o,
                          SzdEncProgress, &ep, &inT, &outT );
        if ( rc == SZ_OK && ep.last < inT ) SzdTick( j, inT - ep.last );
    }
    else if ( rc == SZ_OK )
    {
        for ( ;; )
        {
            uint32_t n = SzdRead( &in, buf, SZD_BUF );
            if ( n == 0 ) break;
            inT += n;
            if ( !SzdPut( &o, buf, n ) ) { rc = SZ_ERR_WRITE; break; }
            if ( !SzdTick( j, n ) ) { rc = SZ_ERR_CANCEL; break; }
        }
    }
    if ( rc == SZ_OK && j->cancelled ) rc = SZ_ERR_CANCEL;
    if ( rc == SZ_OK && in.err )       rc = in.err;
    if ( rc == SZ_OK && inT != fo->unpack ) rc = SZ_ERR_DATA;
    if ( rc == SZ_OK && !SzdPutEnd( &o ) ) rc = SZ_ERR_WRITE;

    fo->mainPack = o.plain;
    fo->packSize = o.written;
    if ( in.bbuf ) free( in.bbuf );
    ArcDelScratchDone( spill );
    return rc;
}

/*---- The header ----------------------------------------------------------- */

/* A rebuilt folder's record: the main coder, then the filter, then AES -
 * the order SZWRITE.C writes them in - and the bind pairs between. */
static void SzdCoders( HBuf *h, const SzdFolder *fo )
{
    uint32_t n = 1 + ( fo->filter != SZ_F_NONE ) + ( fo->aes != 0 );

    HNum( h, n );
    if ( fo->method == SZ_M_COPY )
    {
        HByte( h, 0x01 );                  /* Copy: 1-byte id, no props */
        HByte( h, 0x00 );
    }
    else
    {
        HByte( h, 0x21 );                  /* LZMA2 */
        HByte( h, 0x21 );
        HNum( h, 1 );
        HByte( h, fo->lzProp );
    }
    if ( fo->filter == SZ_F_BCJ_X86 )
    {
        HByte( h, 0x04 );
        HByte( h, 0x03 ); HByte( h, 0x03 ); HByte( h, 0x01 ); HByte( h, 0x03 );
    }
    else if ( fo->filter == SZ_F_DELTA )
    {
        HByte( h, 0x21 );
        HByte( h, 0x03 );
        HNum( h, 1 );
        HByte( h, (uint8_t)( fo->delta - 1 ) );
    }
    if ( fo->aes )
    {
        HByte( h, 0x24 );                  /* 4-byte id, has props */
        HByte( h, 0x06 ); HByte( h, 0xF1 ); HByte( h, 0x07 ); HByte( h, 0x01 );
        HNum( h, SZD_AES_PROPS );
        HPut( h, fo->aesProps, SZD_AES_PROPS );
    }
    /* Bind pairs, (in, out): the filter reads the main coder's output, and
     * the main coder reads what AES decrypts.  The one input left over -
     * AES's, or the main coder's - is the packed stream. */
    if ( fo->filter != SZ_F_NONE )
    {
        HNum( h, 1 );
        HNum( h, 0 );
    }
    if ( fo->aes )
    {
        HNum( h, 0 );
        HNum( h, n - 1 );
    }
}

static void SzdUnpackSizes( HBuf *h, const SzdFolder *fo )
{
    HNum( h, fo->unpack );
    if ( fo->filter != SZ_F_NONE ) HNum( h, fo->unpack );
    if ( fo->aes )                 HNum( h, fo->mainPack );
}

/* An entry's name in nameBlob, with its terminator.  0 if it is not whole. */
static uint32_t SzdNameLen( SzArchive *a, int i )
{
    uint32_t p = a->nameOff[i];

    while ( p + 1 < a->nameBlobLen )
    {
        if ( a->nameBlob[p] == 0 && a->nameBlob[p + 1] == 0 )
            return p + 2 - a->nameOff[i];
        p += 2;
    }
    return 0;
}

/* A time or attribute property: [all defined][bits if not][external 0][values]. */
static void SzdProp( HBuf *h, uint8_t id, const uint8_t *defined, uint32_t n,
                     uint32_t nDef, uint32_t width )
{
    uint32_t size = 2 + nDef * width;

    if ( nDef < n ) size += ( n + 7 ) / 8;
    HByte( h, id );
    HNum( h, size );
    if ( nDef == n ) HByte( h, 1 );
    else
    {
        HByte( h, 0 );
        HBits( h, defined, n );
    }
    HByte( h, 0 );
}

static int SzdHeader( SzdJob *j, HBuf *h, const uint8_t *del, SzdFolder *ofo,
                      int nOut, const uint32_t *packs, uint32_t nPacks,
                      const int *keptN, uint8_t *bits )
{
    SzArchive *a = j->a;
    unsigned   k, nKeep = 0, nEmpty = 0, nEmptyFile = 0, nData = 0, nCrc = 0;
    unsigned   nMt = 0, nAt = 0, namesLen = 0;
    int        i, f;

    for ( i = 0; i < a->numEntries; i++ )
    {
        const SzEntry *e = &a->entries[i];
        if ( del[i] ) continue;
        nKeep++;
        if ( e->folderIndex < 0 )
        {
            nEmpty++;
            if ( !e->isDir ) nEmptyFile++;
        }
        else
        {
            nData++;
            if ( e->hasCrc ) nCrc++;
        }
        if ( e->hasMtime )  nMt++;
        if ( e->hasAttrib ) nAt++;
        k = SzdNameLen( a, i );
        if ( k == 0 ) return SZ_ERR_FORMAT;
        namesLen += k;
    }

    HByte( h, k7zHeader );
    if ( nOut > 0 )
    {
        HByte( h, k7zMainStreamsInfo );

        HByte( h, k7zPackInfo );
        HNum( h, 0 );
        HNum( h, nPacks );
        HByte( h, k7zSize );
        for ( k = 0; k < nPacks; k++ ) HNum( h, packs[k] );
        HByte( h, k7zEnd );

        HByte( h, k7zUnpackInfo );
        HByte( h, k7zFolder );
        HNum( h, (uint32_t)nOut );
        HByte( h, 0 );                      /* not external */
        for ( f = 0; f < nOut; f++ )
        {
            if ( ofo[f].rebuilt ) SzdCoders( h, &ofo[f] );
            else
            {
                SzFolder *sf = &a->folders[ofo[f].src];
                HPut( h, sf->raw, sf->rawLen );
            }
        }
        HByte( h, k7zCodersUnpackSize );
        for ( f = 0; f < nOut; f++ )
        {
            if ( ofo[f].rebuilt ) SzdUnpackSizes( h, &ofo[f] );
            else
            {
                SzFolder *sf = &a->folders[ofo[f].src];
                for ( k = 0; k < sf->numOutStreams; k++ ) HNum( h, sf->outSizes[k] );
            }
        }
        HByte( h, k7zEnd );

        /* Substreams: how many files each folder holds, every size but each
         * folder's last, then the CRCs.  Files with data come in folder
         * order in the file list, so walking the entries in order and
         * picking out one folder's at a time lists them as the folders hold
         * them. */
        HByte( h, k7zSubStreamsInfo );
        HByte( h, k7zNumUnpackStream );
        for ( f = 0; f < nOut; f++ ) HNum( h, (uint32_t)keptN[ofo[f].src] );
        HByte( h, k7zSize );
        for ( f = 0; f < nOut; f++ )
        {
            int left = keptN[ofo[f].src];
            for ( i = 0; i < a->numEntries && left > 1; i++ )
            {
                if ( del[i] || a->entries[i].folderIndex != (int)ofo[f].src ) continue;
                HNum( h, a->entries[i].size );
                left--;
            }
        }
        if ( nCrc > 0 )
        {
            HByte( h, k7zCRC );
            if ( nCrc == nData ) HByte( h, 1 );
            else
            {
                k = 0;
                for ( f = 0; f < nOut; f++ )
                    for ( i = 0; i < a->numEntries; i++ )
                        if ( !del[i] && a->entries[i].folderIndex == (int)ofo[f].src )
                            bits[k++] = (uint8_t)a->entries[i].hasCrc;
                HByte( h, 0 );
                HBits( h, bits, nData );
            }
            for ( f = 0; f < nOut; f++ )
                for ( i = 0; i < a->numEntries; i++ )
                    if ( !del[i] && a->entries[i].folderIndex == (int)ofo[f].src &&
                         a->entries[i].hasCrc )
                        HUInt32( h, a->entries[i].crc );
        }
        HByte( h, k7zEnd );
        HByte( h, k7zEnd );
    }

    HByte( h, k7zFilesInfo );
    HNum( h, nKeep );
    if ( nEmpty > 0 )
    {
        k = 0;
        for ( i = 0; i < a->numEntries; i++ )
            if ( !del[i] ) bits[k++] = (uint8_t)( a->entries[i].folderIndex < 0 );
        HByte( h, k7zEmptyStream );
        HNum( h, ( nKeep + 7 ) / 8 );
        HBits( h, bits, nKeep );
        if ( nEmptyFile > 0 )
        {
            k = 0;
            for ( i = 0; i < a->numEntries; i++ )
                if ( !del[i] && a->entries[i].folderIndex < 0 )
                    bits[k++] = (uint8_t)!a->entries[i].isDir;
            HByte( h, k7zEmptyFile );
            HNum( h, ( nEmpty + 7 ) / 8 );
            HBits( h, bits, nEmpty );
        }
    }

    HByte( h, k7zName );
    HNum( h, namesLen + 1 );
    HByte( h, 0 );                          /* not external */
    for ( i = 0; i < a->numEntries; i++ )
        if ( !del[i] )
            HPut( h, a->nameBlob + a->nameOff[i], SzdNameLen( a, i ) );

    if ( nMt > 0 )
    {
        k = 0;
        for ( i = 0; i < a->numEntries; i++ )
            if ( !del[i] ) bits[k++] = (uint8_t)a->entries[i].hasMtime;
        SzdProp( h, k7zMTime, bits, nKeep, nMt, 8 );
        for ( i = 0; i < a->numEntries; i++ )
            if ( !del[i] && a->entries[i].hasMtime )
            {
                HUInt32( h, a->entries[i].mtimeLo );
                HUInt32( h, a->entries[i].mtimeHi );
            }
    }
    if ( nAt > 0 )
    {
        k = 0;
        for ( i = 0; i < a->numEntries; i++ )
            if ( !del[i] ) bits[k++] = (uint8_t)a->entries[i].hasAttrib;
        SzdProp( h, k7zWinAttributes, bits, nKeep, nAt, 4 );
        for ( i = 0; i < a->numEntries; i++ )
            if ( !del[i] && a->entries[i].hasAttrib )
                HUInt32( h, a->entries[i].attrib );
    }
    HByte( h, k7zEnd );
    HByte( h, k7zEnd );
    return h->failed ? SZ_ERR_MEMORY : SZ_OK;
}

typedef struct { const uint8_t *p; uint32_t len, pos; } SzdMemIn;

static uint32_t SzdMemRead( void *user, uint8_t *buf, uint32_t len )
{
    SzdMemIn *m = (SzdMemIn *)user;
    uint32_t  n = m->len - m->pos;

    if ( n > len ) n = len;
    if ( n ) memcpy( buf, m->p + m->pos, n );
    m->pos += n;
    return n;
}

/* The header after the packed data, packed with LZMA (and AES if the old one
 * was encrypted) unless that saves nothing, then the start header in front.
 * 'base' is where the start header goes: past a self-extractor's stub. */
static int SzdFinish( SzdJob *j, HBuf *h, long base )
{
    HBuf           packed, rec;
    const uint8_t *hdr = h->p;
    uint32_t       hdrLen = h->len;
    uint32_t       nextOff, nextCrc, sc;
    long           hdrPos = ftell( j->out );
    uint8_t        start[32];
    int            rc = SZ_OK;

    memset( &packed, 0, sizeof( packed ) );
    memset( &rec, 0, sizeof( rec ) );
    if ( hdrPos < 0 ) return SZ_ERR_WRITE;

    if ( hdrLen > 0 && ( hdrLen > 128 || j->a->hdrEncrypted ) )
    {
        LzmaEncProps p;
        SzdMemIn     m;
        SzdOut       o;
        uint8_t      lzProps[5], aesProps[SZD_AES_PROPS], iv[16];
        uint32_t     inT = 0, outT = 0;
        int          prc = SZ_OK;           /* how the packing itself went */

        memset( &o, 0, sizeof( o ) );
        o.mem = &packed;
        if ( j->a->hdrEncrypted )
        {
            rc = SzdAesBegin( j, aesProps, iv );
            o.rk = j->rk;
            memcpy( o.iv, iv, 16 );
        }
        m.p = h->p; m.len = h->len; m.pos = 0;
        LzmaEncPropsInit( &p, SzwDictFor( hdrLen ) );
        LzmaEncPropsBytes( &p, lzProps );
        if ( rc == SZ_OK )
            prc = LzmaEncode( &p, SzdMemRead, &m, SzdPut, &o, 0, 0, &inT, &outT );
        if ( prc == SZ_OK && !SzdPutEnd( &o ) ) prc = SZ_ERR_MEMORY;
        if ( prc == SZ_OK && packed.failed )   prc = SZ_ERR_MEMORY;

        /* The packing runs from memory to memory, so it fails only for want
         * of memory - the encoder alone wants over a megabyte, even for a
         * small header.  A plain header is then written as it is, just as
         * SzWriteArchive does when it makes an archive; the delete has done
         * all its work by now and is not thrown away over an option.  An
         * encrypted header has to be packed, so there the failure stands. */
        if ( prc != SZ_OK && j->a->hdrEncrypted )
            rc = prc;

        /* Plain, a header has to be worth packing; encrypted, it is packed
         * whatever the saving, since that is how it gets encrypted. */
        if ( rc == SZ_OK && prc == SZ_OK && ( o.rk || o.written + 32 < hdrLen ) )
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
            HByte( &rec, 0 );
            HNum( &rec, o.rk ? 2 : 1 );
            HByte( &rec, 0x23 );            /* LZMA: 3-byte id, has props */
            HByte( &rec, 0x03 ); HByte( &rec, 0x01 ); HByte( &rec, 0x01 );
            HNum( &rec, 5 );
            HPut( &rec, lzProps, 5 );
            if ( o.rk )
            {
                HByte( &rec, 0x24 );
                HByte( &rec, 0x06 ); HByte( &rec, 0xF1 );
                HByte( &rec, 0x07 ); HByte( &rec, 0x01 );
                HNum( &rec, SZD_AES_PROPS );
                HPut( &rec, aesProps, SZD_AES_PROPS );
                HNum( &rec, 0 );            /* LZMA reads what AES gives */
                HNum( &rec, 1 );
            }
            HByte( &rec, k7zCodersUnpackSize );
            HNum( &rec, hdrLen );
            if ( o.rk ) HNum( &rec, o.plain );
            HByte( &rec, k7zCRC );
            HByte( &rec, 1 );
            HUInt32( &rec, Crc32Calc( h->p, h->len ) );
            HByte( &rec, k7zEnd );
            HByte( &rec, k7zEnd );
            if ( rec.failed ) rc = SZ_ERR_MEMORY;
            else if ( fwrite( packed.p, 1, packed.len, j->out ) != packed.len )
                rc = SZ_ERR_WRITE;
            else
            {
                hdrPos = ftell( j->out );
                hdr = rec.p;
                hdrLen = rec.len;
            }
        }
    }
    if ( rc == SZ_OK && hdrLen && fwrite( hdr, 1, hdrLen, j->out ) != hdrLen )
        rc = SZ_ERR_WRITE;

    if ( rc == SZ_OK )
    {
        nextOff = hdrLen ? (uint32_t)( hdrPos - base - 32 ) : 0;
        nextCrc = hdrLen ? Crc32Calc( hdr, hdrLen ) : 0;
        memset( start, 0, sizeof( start ) );
        memcpy( start, g_sig, 6 );
        start[7] = 4;
        start[12] = (uint8_t)nextOff;           start[13] = (uint8_t)( nextOff >> 8 );
        start[14] = (uint8_t)( nextOff >> 16 ); start[15] = (uint8_t)( nextOff >> 24 );
        start[20] = (uint8_t)hdrLen;            start[21] = (uint8_t)( hdrLen >> 8 );
        start[22] = (uint8_t)( hdrLen >> 16 );  start[23] = (uint8_t)( hdrLen >> 24 );
        start[28] = (uint8_t)nextCrc;           start[29] = (uint8_t)( nextCrc >> 8 );
        start[30] = (uint8_t)( nextCrc >> 16 ); start[31] = (uint8_t)( nextCrc >> 24 );
        sc = Crc32Calc( start + 12, 20 );
        start[8]  = (uint8_t)sc;                start[9]  = (uint8_t)( sc >> 8 );
        start[10] = (uint8_t)( sc >> 16 );      start[11] = (uint8_t)( sc >> 24 );
        if ( fseek( j->out, base, SEEK_SET ) != 0 ||
             fwrite( start, 1, 32, j->out ) != 32 || fflush( j->out ) != 0 )
            rc = SZ_ERR_WRITE;
    }
    free( packed.p );
    free( rec.p );
    return rc;
}

/*---- The entry point ------------------------------------------------------ */
int SzDeleteWrite( SzArchive *a, const uint8_t *del, FILE *out,
                   ArcCompProgress prog, void *user, const char **why )
{
    SzdJob     j;
    SzdFolder *ofo   = NULL;
    int       *keptN = NULL, *delN = NULL;
    uint32_t  *keptBytes = NULL, *packs = NULL;
    uint8_t   *want = NULL, *bits = NULL, *buf = NULL;
    HBuf       h;
    unsigned   f, k, nPacks = 0, nf = a->numFolders;
    long       base = (long)a->baseOffset - 32;
    int        i, nOut = 0, nKeep = 0, rc;

    if ( !del ) return SZ_OK;
    memset( &h, 0, sizeof( h ) );

    rc = SZ_ERR_MEMORY;
    keptN     = (int *)calloc( nf + 1, sizeof( int ) );
    delN      = (int *)calloc( nf + 1, sizeof( int ) );
    keptBytes = (uint32_t *)calloc( nf + 1, sizeof( uint32_t ) );
    if ( !keptN || !delN || !keptBytes ) goto done;

    for ( i = 0; i < a->numEntries; i++ )
    {
        int fi = a->entries[i].folderIndex;

        if ( !del[i] ) nKeep++;
        if ( fi < 0 ) continue;
        if ( (uint32_t)fi >= nf ) { rc = SZ_ERR_FORMAT; goto done; }
        if ( del[i] ) delN[fi]++;
        else
        {
            keptN[fi]++;
            keptBytes[fi] += a->entries[i].size;
        }
    }

    /* What cannot be done, before anything is written. */
    rc = SZ_ERR_UNSUPPORTED;
    if ( nKeep > 0 && !a->nameBlob )
    {
        *why = "This archive's file list has no names in it, so the files "
               "kept could not be listed again.";
        goto done;
    }
    for ( f = 0; f < nf; f++ )
    {
        SzFolder *sf = &a->folders[f];

        if ( keptN[f] && delN[f] && sf->unsupported )
        {
            *why = "Some of the files to delete are packed together with "
                   "files to keep, in a block that uses a compression "
                   "method this program cannot decode.";
            goto done;
        }
        if ( keptN[f] && !delN[f] && sf->rawLen == 0 )
        {
            *why = "This archive has a compressed block whose description "
                   "is too long for this program to copy.";
            goto done;
        }
    }
    rc = SZ_OK;
    if ( !out ) goto done;

    memset( &j, 0, sizeof( j ) );
    j.a = a;
    j.out = out;
    j.prog = prog;
    j.user = user;
    for ( f = 0; f < nf; f++ )
    {
        if ( !keptN[f] ) continue;
        j.fileCount += keptN[f];
        if ( !delN[f] )
        {
            SzFolder *sf = &a->folders[f];
            for ( k = 0; k < sf->numPackStreams; k++ )
                j.total += a->packSizes[sf->firstPackStream + k];
        }
        else
        {
            j.total += a->folders[f].unpackSize + keptBytes[f];
            /* Decoding needs the password, and so does encrypting again. */
            if ( a->folders[f].encrypted && !a->havePw )
            {
                rc = SZ_ERR_PASSWORD;
                goto done;
            }
        }
    }

    rc = SZ_ERR_MEMORY;
    ofo   = (SzdFolder *)calloc( nf + 1, sizeof( SzdFolder ) );
    packs = (uint32_t *)malloc( sizeof( uint32_t ) * ( a->numPackStreams + nf + 1 ) );
    want  = (uint8_t *)calloc( (size_t)a->numEntries + 1, 1 );
    bits  = (uint8_t *)calloc( (size_t)a->numEntries + 1, 1 );
    buf   = (uint8_t *)malloc( SZD_BUF );
    if ( !ofo || !packs || !want || !bits || !buf ) goto done;

    /* The stub, if any, and room for the start header. */
    rc = SzdCopy( &j, 0L, (uint32_t)base, buf, 0 );
    if ( rc != SZ_OK ) goto done;
    memset( buf, 0, 32 );
    if ( fwrite( buf, 1, 32, out ) != 32 ) { rc = SZ_ERR_WRITE; goto done; }

    for ( f = 0; f < nf && rc == SZ_OK; f++ )
    {
        SzFolder  *sf = &a->folders[f];
        SzdFolder *fo = &ofo[nOut];

        if ( !keptN[f] ) continue;
        fo->src = f;
        for ( i = 0; i < a->numEntries; i++ )
            if ( a->entries[i].folderIndex == (int)f && !del[i] )
            {
                j.name = a->entries[i].name;
                break;
            }

        if ( !delN[f] )
        {
            for ( k = 0; k < sf->numPackStreams && rc == SZ_OK; k++ )
            {
                uint32_t p = sf->firstPackStream + k;
                rc = SzdCopy( &j, (long)( a->baseOffset + a->packOffset[p] ),
                              a->packSizes[p], buf, 1 );
                packs[nPacks++] = a->packSizes[p];
            }
            j.fileIndex += keptN[f];
        }
        else
        {
            for ( i = 0; i < a->numEntries; i++ )
                want[i] = (uint8_t)( a->entries[i].folderIndex == (int)f && !del[i] );
            fo->rebuilt = 1;
            fo->unpack  = keptBytes[f];
            rc = SzdRebuild( &j, fo, want, buf );
            packs[nPacks++] = fo->packSize;
        }
        nOut++;
    }
    if ( rc != SZ_OK ) goto done;

    if ( nKeep > 0 )
    {
        rc = SzdHeader( &j, &h, del, ofo, nOut, packs, nPacks, keptN, bits );
        if ( rc != SZ_OK ) goto done;
    }
    rc = SzdFinish( &j, &h, base );

done:
    free( keptN );
    free( delN );
    free( keptBytes );
    free( ofo );
    free( packs );
    free( want );
    free( bits );
    free( buf );
    free( h.p );
    return rc;
}
