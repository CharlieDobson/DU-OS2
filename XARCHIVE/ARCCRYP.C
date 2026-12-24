/*===========================================================================
 * ARCCRYP.C  -  Password handling and decryption for XArchive
 * Target: MSVC 2.2  Win32s / Open Watcom 1.9 (DOS/32A, OS/2 PM)
 *
 * See ARCCRYP.H for what this module is and is not.  The short version: the
 * primitives come from NETSPLOR's crypto stack (AES.C, SHA.C - copied here
 * verbatim and known-answer tested there), and what is written below is the
 * archive-specific layer, which is mostly key derivation.
 *
 * A note on why the derivations look so different from each other.  Each was
 * designed at a different time against a different idea of what an attacker
 * could do, and each is frozen into archives that already exist, so none of
 * them can be improved - only implemented exactly:
 *
 *   1989  ZipCrypto  no key derivation at all; the password bytes are stirred
 *                    straight into a 96-bit CRC-driven state.
 *   2003  Zip AES    PBKDF2 with 1000 iterations, which was a reasonable
 *                    number in 2003 and is a rounding error now.
 *   2004  7z AES     2^19 rounds of SHA-256 over salt+password+counter.  Not
 *                    PBKDF2, not HMAC, just a very long hash - and the reason
 *                    opening a 7z asks for the password ONCE and then pauses.
 *
 * All three are deliberately slow to key and fast to run, so every derivation
 * here is computed once per archive and cached by the caller, never per entry.
 *===========================================================================*/

#include <windows.h>    /* MultiByteToWideChar: the password into Unicode */
#include "arccryp.h"
#include "crc32.h"
#include "aes.h"
#include "sha.h"
#include <string.h>

/*===========================================================================
 * Password widening
 *
 * A password arrives as the bytes the user typed: in the ANSI code page on
 * Win32s (an edit control), in the code page in use on DOS, OS/2 and PM-DOS
 * (the keyboard, an entry field, the command line).  Each format keys from it
 * in its own form - the forms 7-Zip and unrar use, read in their sources:
 *
 *   7z AES, RAR 3.x   the Unicode password as UTF-16LE         PwToUtf16
 *   RAR5              the Unicode password as UTF-8            PwToUtf8
 *   zip, both kinds   the typed bytes as they are.  The format says nothing
 *                     about them: PKZIP on DOS used the OEM code page, and
 *                     Windows tools - 7-Zip 17 and later among them - the
 *                     ANSI code page, which are what each platform types.
 *
 * The Unicode comes from MultiByteToWideChar: Windows' own on Win32s, and on
 * DOS, OS/2 and PM-DOS the code page tables in COMPAT.C and PMDOSPLT.C, which
 * follow the code page in use - the same tables the archive names go
 * through.  Until 2026-12-06 the DOS, OS/2 and PM-DOS builds read bytes
 * 80h-FFh as code page 437 whatever the page, Win32s read them as Latin-1,
 * and RAR5 took the typed bytes as they were, so a password with an accent
 * in it only worked by luck.
 *===========================================================================*/

/* The typed password as at most 'max' UTF-16 code units; the count.  At most
 * 'max' bytes are converted: one byte is never fewer than one character. */
static int PwWide( const char *pw, WCHAR *wide, int max )
{
    int len = (int)strlen( pw ), count;

    if ( len > max ) len = max;
    if ( len <= 0 ) return 0;
    count = MultiByteToWideChar( CP_ACP, 0, pw, len, wide, max );
    return ( count > 0 && count <= max ) ? count : 0;
}

int PwToUtf16( const char *pw, uint8_t *out, int outMax )
{
    WCHAR wide[ AC_MAX_PW ];
    int   count, i;

    if ( outMax > AC_MAX_PW ) outMax = AC_MAX_PW;
    count = PwWide( pw, wide, outMax );
    for ( i = 0; i < count; i++ )
    {
        out[ i * 2 + 0 ] = (uint8_t)( wide[i] & 0xFF );
        out[ i * 2 + 1 ] = (uint8_t)( wide[i] >> 8 );
    }
    return count;
}

/* The password as UTF-8, for RAR5: at most AC_MAX_PW code units, so at most
 * AC_MAX_PW * 3 bytes (a surrogate pair is two units and four bytes).  The
 * byte count; 'out' is not NUL-ended. */
#define AC_MAX_PW_UTF8  ( AC_MAX_PW * 3 )

static int PwToUtf8( const char *pw, uint8_t out[ AC_MAX_PW_UTF8 ] )
{
    WCHAR wide[ AC_MAX_PW ];
    int   count = PwWide( pw, wide, AC_MAX_PW ), i, len = 0;

    for ( i = 0; i < count; i++ )
    {
        uint32_t ch = wide[i];

        if ( ch >= 0xD800 && ch < 0xDC00 && i + 1 < count &&
             wide[i + 1] >= 0xDC00 && wide[i + 1] < 0xE000 )
        {
            ch = 0x10000UL + ( ( ch - 0xD800 ) << 10 ) + ( wide[i + 1] - 0xDC00 );
            i++;
        }
        if ( ch < 0x80 )
        {
            out[len++] = (uint8_t)ch;
        }
        else if ( ch < 0x800 )
        {
            out[len++] = (uint8_t)( 0xC0 | ( ch >> 6 ) );
            out[len++] = (uint8_t)( 0x80 | ( ch & 0x3F ) );
        }
        else if ( ch < 0x10000UL )
        {
            out[len++] = (uint8_t)( 0xE0 | ( ch >> 12 ) );
            out[len++] = (uint8_t)( 0x80 | ( ( ch >> 6 ) & 0x3F ) );
            out[len++] = (uint8_t)( 0x80 | ( ch & 0x3F ) );
        }
        else
        {
            out[len++] = (uint8_t)( 0xF0 | ( ch >> 18 ) );
            out[len++] = (uint8_t)( 0x80 | ( ( ch >> 12 ) & 0x3F ) );
            out[len++] = (uint8_t)( 0x80 | ( ( ch >> 6 ) & 0x3F ) );
            out[len++] = (uint8_t)( 0x80 | ( ch & 0x3F ) );
        }
    }
    return len;
}

/*===========================================================================
 * ZipCrypto - PKWARE traditional encryption
 *
 * Three 32-bit registers stirred by CRC-32.  The CRC step here is the RAW
 * table step with no pre- or post-inversion, taken from CRC32.C's table so
 * the image holds one.  Every byte takes two of them, so they are written
 * out inline rather than called.
 *===========================================================================*/

#define ZC_CRC( k, b )  ( g_crc32Table[( (k) ^ (b) ) & 0xFF] ^ ( (k) >> 8 ) )

/* Stir one plaintext byte into the three keys. */
#define ZC_STIR( k0, k1, k2, c )                              \
    do {                                                      \
        k0 = ZC_CRC( k0, c );                                 \
        k1 = ( k1 + ( k0 & 0xFF ) ) * 134775813UL + 1;        \
        k2 = ZC_CRC( k2, k1 >> 24 );                          \
    } while ( 0 )

void ZipCryptInit( ZipCryptState *zc, const char *pw )
{
    const uint8_t *p = (const uint8_t *)pw;

    (void)Crc32Init();                       /* fills g_crc32Table */
    zc->k[0] = 0x12345678UL;
    zc->k[1] = 0x23456789UL;
    zc->k[2] = 0x34567890UL;

    while ( *p )
    {
        ZC_STIR( zc->k[0], zc->k[1], zc->k[2], *p );
        p++;
    }
}

void ZipCryptDecrypt( ZipCryptState *zc, uint8_t *buf, uint32_t len )
{
    uint32_t k0 = zc->k[0], k1 = zc->k[1], k2 = zc->k[2];
    uint32_t temp, c;

    while ( len-- )
    {
        /* The key-stream byte comes from the low 16 bits of k2.  Decrypt,
         * THEN stir the plaintext back in - the state advances on what the
         * file said, not on what was on the disk. */
        temp = ( k2 | 2 ) & 0xFFFF;
        c    = ( *buf ^ ( ( temp * ( temp ^ 1 ) ) >> 8 ) ) & 0xFF;
        *buf = (uint8_t)c;
        ZC_STIR( k0, k1, k2, c );
        buf++;
    }
    zc->k[0] = k0;
    zc->k[1] = k1;
    zc->k[2] = k2;
}

int ZipCryptCheck( const uint8_t hdr12[12], uint32_t crc, uint16_t modTime,
                   int hasDesc )
{
    uint8_t want = hasDesc ? (uint8_t)( modTime >> 8 )
                        : (uint8_t)( crc >> 24 );

    return hdr12[11] == want;
}

/*===========================================================================
 * AES-CTR, WinZip flavour
 *===========================================================================*/

/*
 * AES-192 is missing on purpose.  NETSPLOR's AES.C provides the 128- and
 * 256-bit key schedules and nothing else, and adding a 192-bit one HERE would
 * mean a second copy of the S-box in the image, because AES.C keeps its own
 * static.  Since 7-Zip and WinZip both write AES-256 by default and 192 has to
 * be asked for deliberately, the trade is not worth it: we refuse strength 2
 * with a precise message rather than carrying 256 bytes of duplicate table for
 * an archive nobody has.  If one ever turns up, the honest fix is to export
 * the schedule from AES.C, not to duplicate the table.
 */
static int RkExpand( uint8_t *rk, int *nr, const uint8_t *key, int keyBytes )
{
    if ( keyBytes == 16 )
    {
        aes128_expand_key( key, rk );
        *nr = 10;
        return SZ_OK;
    }
    if ( keyBytes == 32 )
    {
        aes256_expand_key( key, rk );
        *nr = 14;
        return SZ_OK;
    }
    return SZ_ERR_UNSUPPORTED;
}

int AesCtrInit( AesCtrState *s, const uint8_t *key, int keyBytes )
{
    int rc = RkExpand( s->rk, &s->nr, key, keyBytes );

    if ( rc != SZ_OK )
        return rc;

    memset( s->ctr, 0, 16 );
    memset( s->pad, 0, 16 );
    s->used = 16;               /* forces a fresh block, so the FIRST counter
                                 * value used is 1 and not 0                 */
    return SZ_OK;
}

void AesCtrXor( AesCtrState *s, uint8_t *buf, uint32_t len )
{
    while ( len-- )
    {
        if ( s->used >= 16 )
        {
            int i = 0;

            /* Increment as a little-endian 128-bit integer.  Only the first
             * byte ever moves for files under 4GB, but the carry chain is
             * three lines and saves having to think about it again. */
            while ( i < 16 && ++s->ctr[i] == 0 )
                i++;

            aes_encrypt( s->rk, s->nr, s->ctr, s->pad );
            s->used = 0;
        }

        *buf++ ^= s->pad[ s->used++ ];
    }
}

/*===========================================================================
 * AES-CBC decryption
 *
 * AES.C deciphers one block at a time (aes_decrypt); the CBC chaining is done
 * here, with the IV carried from one call to the next, because a 7z folder can
 * be larger than memory and has to be deciphered a piece at a time.
 *===========================================================================*/

int AesCbcInit( AesCbcState *s, const uint8_t *key, int keyBytes,
                const uint8_t iv[16] )
{
    int rc = RkExpand( s->rk, &s->nr, key, keyBytes );

    if ( rc != SZ_OK )
        return rc;

    memcpy( s->iv, iv, 16 );
    return SZ_OK;
}

void AesCbcDecrypt( AesCbcState *s, uint8_t *buf, uint32_t len )
{
    uint8_t  prev[16];
    unsigned off;

    for ( off = 0; off + 16 <= len; off += 16 )
    {
        int i;

        memcpy( prev, buf + off, 16 );          /* this block feeds the next */
        aes_decrypt( s->rk, s->nr, buf + off, buf + off );
        for ( i = 0; i < 16; i++ )
            buf[ off + i ] ^= s->iv[i];
        memcpy( s->iv, prev, 16 );
    }
}

/*===========================================================================
 * HMAC (RFC 2104)
 *
 *   HMAC(K, m) = H( (K ^ opad) || H( (K ^ ipad) || m ) )
 *
 * Keys longer than the 64-byte block are hashed first - which never happens
 * here, since every key we pass is 16 or 32 bytes, but leaving the case out
 * would make this subtly not-HMAC and someone would reuse it.
 *
 * Both pad blocks are hashed once, when the key is set, and the two hash
 * states kept: each HMAC after that starts from copies of them.  That is the
 * same HMAC as SHA.C's hmac_sha1/hmac_sha256, which hash both pads on every
 * call - half the work of each one, and PBKDF2 makes thousands of them under
 * one key.
 *===========================================================================*/

/* The key's two pad blocks, K ^ ipad and K ^ opad. */
static void HmacPads( int use256, const uint8_t *key, int keyLen,
                      uint8_t ipad[64], uint8_t opad[64] )
{
    uint8_t k[64];
    int     i;

    memset( k, 0, 64 );
    if ( keyLen > 64 )
    {
        if ( use256 ) sha256( key, (unsigned)keyLen, k );   /* long key: hash it down */
        else          sha1( key, (unsigned)keyLen, k );
    }
    else
    {
        memcpy( k, key, keyLen );
    }
    for ( i = 0; i < 64; i++ )
    {
        ipad[i] = (uint8_t)( k[i] ^ 0x36 );
        opad[i] = (uint8_t)( k[i] ^ 0x5C );
    }
}

/* One key, many messages: PBKDF2's HMAC. */
typedef struct {
    int use256;
    union { SHA1_CTX s1; SHA256_CTX s256; } inner, outer;
} HmacKey;

static void HmacKeySet( HmacKey *hk, int use256, const uint8_t *key, int keyLen )
{
    uint8_t ipad[64], opad[64];

    HmacPads( use256, key, keyLen, ipad, opad );
    hk->use256 = use256;
    if ( use256 )
    {
        sha256_init( &hk->inner.s256 );
        sha256_update( &hk->inner.s256, ipad, 64 );
        sha256_init( &hk->outer.s256 );
        sha256_update( &hk->outer.s256, opad, 64 );
    }
    else
    {
        sha1_init( &hk->inner.s1 );
        sha1_update( &hk->inner.s1, ipad, 64 );
        sha1_init( &hk->outer.s1 );
        sha1_update( &hk->outer.s1, opad, 64 );
    }
}

/* HMAC of msg under the key: 20 bytes into out, or 32 with SHA-256. */
static void HmacKeyRun( const HmacKey *hk, const uint8_t *msg, int msgLen,
                        uint8_t *out )
{
    uint8_t inner[32];

    if ( hk->use256 )
    {
        SHA256_CTX c = hk->inner.s256;

        sha256_update( &c, msg, (unsigned)msgLen );
        sha256_final( &c, inner );
        c = hk->outer.s256;
        sha256_update( &c, inner, 32 );
        sha256_final( &c, out );
    }
    else
    {
        SHA1_CTX c = hk->inner.s1;

        sha1_update( &c, msg, (unsigned)msgLen );
        sha1_final( &c, inner );
        c = hk->outer.s1;
        sha1_update( &c, inner, 20 );
        sha1_final( &c, out );
    }
}

/*---- Streaming HMAC-SHA1: the inner hash runs as the data streams past -----*/
void HmacSha1Init( HmacSha1Ctx *h, const uint8_t *key, int keyLen )
{
    uint8_t ipad[64], opad[64];

    HmacPads( 0, key, keyLen, ipad, opad );
    sha1_init( &h->ctx );
    sha1_update( &h->ctx, ipad, 64 );
    sha1_init( &h->outer );
    sha1_update( &h->outer, opad, 64 );
}

void HmacSha1Update( HmacSha1Ctx *h, const void *data, unsigned len )
{
    sha1_update( &h->ctx, data, len );
}

void HmacSha1Final( HmacSha1Ctx *h, uint8_t out[20] )
{
    uint8_t  inner[20];
    SHA1_CTX o = h->outer;

    sha1_final( &h->ctx, inner );
    sha1_update( &o, inner, 20 );
    sha1_final( &o, out );
}

/*===========================================================================
 * PBKDF2 (RFC 2898)
 *===========================================================================*/

#define AC_MAX_SALT  64         /* the formats use 8..16; 64 is headroom     */

static void Pbkdf2Core( int sha256, const uint8_t *pw, int pwLen,
                        const uint8_t *salt, int saltLen,
                        unsigned iter, uint8_t *out, int outLen )
{
    uint8_t  sb[ AC_MAX_SALT + 4 ];
    uint8_t  U[32], Un[32], T[32];
    int      hLen = sha256 ? 32 : 20;
    uint32_t blk  = 1;
    HmacKey  hk;

    if ( saltLen > AC_MAX_SALT )
        saltLen = AC_MAX_SALT;
    memcpy( sb, salt, saltLen );
    HmacKeySet( &hk, sha256, pw, pwLen );

    while ( outLen > 0 )
    {
        unsigned j;
        int      i, n;

        /* INT(blk) is big-endian, even though everything else in these
         * formats is little-endian.  RFC 2898 says network order and the
         * archivers followed it. */
        sb[ saltLen + 0 ] = (uint8_t)( blk >> 24 );
        sb[ saltLen + 1 ] = (uint8_t)( blk >> 16 );
        sb[ saltLen + 2 ] = (uint8_t)( blk >> 8  );
        sb[ saltLen + 3 ] = (uint8_t)( blk       );

        HmacKeyRun( &hk, sb, saltLen + 4, U );
        memcpy( T, U, hLen );

        for ( j = 1; j < iter; j++ )
        {
            /* Into a separate buffer: HmacKeyRun makes no promise that its
             * output may alias its input, and relying on one that happens to
             * hold today is how a crypto bug gets planted for later. */
            HmacKeyRun( &hk, U, hLen, Un );
            memcpy( U, Un, hLen );

            for ( i = 0; i < hLen; i++ )
                T[i] ^= U[i];
        }

        n = ( outLen < hLen ) ? outLen : hLen;
        memcpy( out, T, n );
        out    += n;
        outLen -= n;
        blk++;
    }
}

void Pbkdf2Sha1( const uint8_t *pw, int pwLen, const uint8_t *salt, int saltLen,
                 unsigned iter, uint8_t *out, int outLen )
{
    Pbkdf2Core( 0, pw, pwLen, salt, saltLen, iter, out, outLen );
}

void Pbkdf2Sha256( const uint8_t *pw, int pwLen, const uint8_t *salt, int saltLen,
                   unsigned iter, uint8_t *out, int outLen )
{
    Pbkdf2Core( 1, pw, pwLen, salt, saltLen, iter, out, outLen );
}

/*===========================================================================
 * WinZip AES key derivation
 *===========================================================================*/

int ZipAesSaltLen( int strength )
{
    switch ( strength )
    {
        case 1: return 8;       /* AES-128 */
        case 2: return 12;      /* AES-192 */
        case 3: return 16;      /* AES-256 */
    }
    return 0;
}

int ZipAesDeriveKeys( const char *pw, const uint8_t *salt, int strength,
                      uint8_t *cipherKey, uint8_t *macKey, uint8_t pwVerify[2],
                      int *keyBytes )
{
    uint8_t material[ 32 + 32 + 2 ];
    int     kb, total;

    if ( strength == 1 )
        kb = 16;
    else if ( strength == 3 )
        kb = 32;
    else
        return SZ_ERR_UNSUPPORTED;      /* 2 = AES-192, see RkExpand above */

    total = kb * 2 + 2;

    /* Zip AES hashes the password as the typed BYTES, not UTF-16 or UTF-8:
     * the format names no code page, and 7-Zip hands it the ANSI code page's
     * bytes (its UTF-8 path is compiled out) - see "Password widening". */
    Pbkdf2Sha1( (const uint8_t *)pw, (int)strlen( pw ),
                salt, ZipAesSaltLen( strength ), 1000, material, total );

    memcpy( cipherKey, material,      kb );
    memcpy( macKey,    material + kb, kb );
    pwVerify[0] = material[ kb * 2 + 0 ];
    pwVerify[1] = material[ kb * 2 + 1 ];
    *keyBytes   = kb;

    return SZ_OK;
}

/*===========================================================================
 * 7z AES-256 key derivation
 *
 * Not PBKDF2 and not HMAC: one SHA-256 context is fed 2^numCyclesPower copies
 * of (salt || passwordUTF16LE || counter), where the counter is a 64-bit
 * little-endian round number, and the final digest is the key.  The cost is
 * the point - at the 7-Zip default of 19 that is 524288 rounds.
 *===========================================================================*/

void SzAesDeriveKey( const char *pw, int numCyclesPower,
                     const uint8_t *salt, int saltLen, uint8_t key[32] )
{
    uint8_t pwW[ AC_MAX_PW_W ];
    int     pwLen = PwToUtf16( pw, pwW, AC_MAX_PW ) * 2;

    if ( numCyclesPower == 0x3F )
    {
        /* "No derivation": salt then password, zero padded.  Nothing writes
         * this, but the format defines it and honouring it is three lines. */
        int i, pos = 0;

        memset( key, 0, 32 );
        for ( i = 0; i < saltLen && pos < 32; i++ )
            key[ pos++ ] = salt[i];
        for ( i = 0; i < pwLen && pos < 32; i++ )
            key[ pos++ ] = pwW[i];
        return;
    }

    {
        SHA256_CTX c;
        uint8_t    ctr[8];
        unsigned   i, rounds;

        sha256_init( &c );
        memset( ctr, 0, 8 );

        /* numCyclesPower is six bits, so in principle up to 2^62 rounds - a
         * number no machine will finish.  The caller refuses anything absurd
         * before we get here (see SZARC.C); the clamp is a backstop so a
         * malformed header cannot hang the program outright. */
        rounds = ( numCyclesPower >= 31 ) ? 0x80000000UL
                                          : ( 1UL << numCyclesPower );

        for ( i = 0; i < rounds; i++ )
        {
            int k;

            sha256_update( &c, salt, (unsigned)saltLen );
            sha256_update( &c, pwW,  (unsigned)pwLen );
            sha256_update( &c, ctr,  8 );

            for ( k = 0; k < 8; k++ )       /* ++counter, little-endian */
                if ( ++ctr[k] != 0 )
                    break;
        }

        sha256_final( &c, key );
    }
}

/*===========================================================================
 * RAR5 key derivation
 *
 * PBKDF2-HMAC-SHA256, but with a twist that has to be read carefully: the
 * three outputs are SNAPSHOTS OF ONE RUNNING CHAIN, not three separate
 * derivations.  The chain runs 2^kdfCount iterations and the key is taken;
 * it then runs 16 more and the HMAC key is taken; 16 more again and the
 * password check value is taken.
 *
 * Doing three independent PBKDF2s would be the natural reading, would cost
 * three times as much, and would produce three wrong answers.
 *===========================================================================*/

void Rar5DeriveKeys( const char *pw, const uint8_t salt[16], int kdfCount,
                     uint8_t key[32], uint8_t hashKey[32], uint8_t pswCheck[8] )
{
    uint8_t  sb[ 16 + 4 ];
    uint8_t  U[32], Un[32], Fn[32];
    uint8_t  check[32];
    unsigned counts[3];
    uint8_t *outs[3];
    uint8_t  pwUtf8[ AC_MAX_PW_UTF8 ];      /* RAR5 keys from UTF-8 */
    int      pwLen = PwToUtf8( pw, pwUtf8 );
    int      i, k;
    HmacKey  hk;

    memcpy( sb, salt, 16 );
    sb[16] = 0; sb[17] = 0; sb[18] = 0; sb[19] = 1;   /* INT(1), big-endian */

    HmacKeySet( &hk, 1, pwUtf8, pwLen );
    HmacKeyRun( &hk, sb, 20, U );
    memcpy( Fn, U, 32 );                    /* the chain after one iteration */

    /* The first leg is 2^kdfCount MINUS ONE more, because the iteration above
     * already counts as the first.  kdfCount is a log: WinRAR writes 15 by
     * default, so this is 32768 rounds and not 15. */
    {
        unsigned total = ( kdfCount >= 24 ) ? ( 1UL << 24 ) : ( 1UL << kdfCount );
        counts[0] = ( total > 0 ) ? total - 1 : 0;
    }
    counts[1] = 16;
    counts[2] = 16;
    outs[0]   = key;
    outs[1]   = hashKey;
    outs[2]   = check;

    for ( i = 0; i < 3; i++ )
    {
        unsigned j;

        for ( j = 0; j < counts[i]; j++ )
        {
            HmacKeyRun( &hk, U, 32, Un );
            memcpy( U, Un, 32 );
            for ( k = 0; k < 32; k++ )
                Fn[k] ^= U[k];
        }
        memcpy( outs[i], Fn, 32 );
    }

    /* The check value is the 32-byte snapshot folded into 8 by XOR. */
    memset( pswCheck, 0, 8 );
    for ( i = 0; i < 32; i++ )
        pswCheck[ i & 7 ] ^= check[i];
}

uint32_t Rar5TweakCrc( uint32_t crc, const uint8_t hashKey[32] )
{
    uint8_t  raw[4], digest[32];
    uint32_t out = 0;
    int      i;

    /* LITTLE-endian, like the rest of RAR5 - unrar spells this RawPut4.  It
     * was written big-endian here first, on the reasoning that a value being
     * fed to a hash is usually in network order; the result was a transform
     * that was wrong in a way nothing else could reveal, because the decrypted
     * DATA was already perfect and only the checksum comparison failed. */
    raw[0] = (uint8_t)( crc       );
    raw[1] = (uint8_t)( crc >> 8  );
    raw[2] = (uint8_t)( crc >> 16 );
    raw[3] = (uint8_t)( crc >> 24 );

    hmac_sha256( hashKey, 32, raw, 4, digest );

    for ( i = 0; i < 32; i++ )
        out ^= (uint32_t)digest[i] << ( ( i & 3 ) * 8 );

    return out;
}

/*===========================================================================
 * RAR3 (RAR 2.9 / 3.x / 4.x) key derivation - AES-128-CBC
 *
 * 262144 rounds of SHA-1 over (password as UTF-16LE ++ 8-byte salt ++ a
 * 3-byte little-endian round counter), all in ONE running hash.  The final
 * digest is the AES key; sixteen snapshots taken every 16384 rounds give the
 * sixteen IV bytes, one byte each.
 *
 * Two details are pure convention and cannot be guessed from the shape of the
 * algorithm - both were settled by decrypting real WinRAR archives:
 *
 *   - the AES key is the digest with each 4-byte word BYTE-REVERSED, not the
 *     digest as it comes out of SHA-1;
 *   - each IV byte is digest[19], the LOW byte of the last state word.
 *
 * And then there is the famous part.  RAR 2.9 hashes with a SHA-1 that has a
 * BUG in it, and the bug is load-bearing: WinRAR has to keep producing it
 * forever or old archives stop opening.  Its transform expands the message
 * schedule IN PLACE in a 16-word circular buffer (the Steve Reid public-domain
 * SHA-1, built without SHA1HANDSOFF), so when the transform is handed the
 * CALLER's buffer it hands it back containing the last sixteen schedule words
 * instead of the data that went in.  Because every round re-hashes the same
 * password buffer, each corruption feeds the next round.
 *
 * Whether that ever fires depends on the buffering, which is the part that is
 * genuinely easy to get wrong:
 *
 *   - a block is only ever corrupted if the transform reads it DIRECTLY from
 *     the password buffer;
 *   - data that gets assembled in the hash's own 64-byte buffer first is safe,
 *     and this implementation (like the original) fills that buffer whenever
 *     it can, even when it is empty.
 *
 * So a direct block needs more than a full block LEFT OVER after topping up
 * the internal buffer.  With 2*passwordLen+8 bytes per round that cannot
 * happen at all until the password passes 28 characters - which is exactly why
 * a plain, correct SHA-1 decrypts ordinary RAR3 archives perfectly and then
 * silently produces garbage for a long password.  Both halves were verified
 * against WinRAR-written archives at 15 password lengths from 4 to 100
 * characters; a correct SHA-1 matches to 28 and diverges from 29 on.
 *===========================================================================*/

#define R3_ROUNDS      0x40000      /* 262144                               */
#define R3_SNAPSHOTS   16           /* one IV byte each                     */
#define R3_MAXPW       127          /* WinRAR's own limit                   */

typedef struct {
    uint32_t h[5];
    uint32_t lenLo, lenHi;          /* message length in BITS               */
    uint8_t  buf[64];
    int      nbuf;
} Rar3Sha;

#define R3ROL(x,n)  ( ( (x) << (n) ) | ( (x) >> ( 32 - (n) ) ) )

/* One SHA-1 block.  When 'writeBack' is set, p is the caller's own buffer and
 * the last sixteen schedule words are written back over it - see above. */
static void Rar3ShaBlock( Rar3Sha *c, uint8_t *p, int writeBack )
{
    uint32_t w[80], a, b, d, e, f, k, t;
    int      i;

    for ( i = 0; i < 16; i++ )
        w[i] = ( (uint32_t)p[i*4] << 24 ) | ( (uint32_t)p[i*4+1] << 16 ) |
               ( (uint32_t)p[i*4+2] << 8 ) | (uint32_t)p[i*4+3];

    for ( i = 16; i < 80; i++ )
    {
        t = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
        w[i] = R3ROL( t, 1 );
    }

    a = c->h[0]; b = c->h[1]; d = c->h[2]; e = c->h[3]; f = c->h[4];

    for ( i = 0; i < 80; i++ )
    {
        if      ( i < 20 ) { k = 0x5A827999UL; t = ( b & d ) | ( ~b & e ); }
        else if ( i < 40 ) { k = 0x6ED9EBA1UL; t = b ^ d ^ e; }
        else if ( i < 60 ) { k = 0x8F1BBCDCUL; t = ( b & d ) | ( b & e ) | ( d & e ); }
        else               { k = 0xCA62C1D6UL; t = b ^ d ^ e; }
        t += R3ROL( a, 5 ) + f + k + w[i];
        f = e; e = d; d = R3ROL( b, 30 ); b = a; a = t;
    }

    c->h[0] += a; c->h[1] += b; c->h[2] += d; c->h[3] += e; c->h[4] += f;

    /* The bug, reproduced deliberately: w[64..79] is what an in-place circular
     * schedule leaves behind, stored in the host's little-endian order. */
    if ( writeBack )
        for ( i = 0; i < 16; i++ )
        {
            uint32_t v = w[64+i];
            p[i*4+0] = (uint8_t)( v       );
            p[i*4+1] = (uint8_t)( v >> 8  );
            p[i*4+2] = (uint8_t)( v >> 16 );
            p[i*4+3] = (uint8_t)( v >> 24 );
        }
}

static void Rar3ShaInit( Rar3Sha *c )
{
    c->h[0] = 0x67452301UL; c->h[1] = 0xEFCDAB89UL; c->h[2] = 0x98BADCFEUL;
    c->h[3] = 0x10325476UL; c->h[4] = 0xC3D2E1F0UL;
    c->lenLo = c->lenHi = 0;
    c->nbuf  = 0;
}

/* 'direct' says the caller's buffer is one this hash is allowed to corrupt;
 * it is 0 for the padding inside Rar3ShaFinal, which must not be touched. */
static void Rar3ShaUpdate( Rar3Sha *c, uint8_t *data, int len, int direct )
{
    int fill;

    c->lenLo += (uint32_t)len << 3;
    if ( c->lenLo < ( (uint32_t)len << 3 ) ) c->lenHi++;
    c->lenHi += (uint32_t)len >> 29;

    /* Top the internal buffer up FIRST, even when it is empty.  That single
     * choice is what keeps short passwords on the correct-SHA-1 path. */
    fill = 64 - c->nbuf;
    if ( len >= fill )
    {
        memcpy( c->buf + c->nbuf, data, (unsigned)fill );
        Rar3ShaBlock( c, c->buf, 0 );
        data += fill; len -= fill; c->nbuf = 0;
    }
    while ( len >= 64 )
    {
        Rar3ShaBlock( c, data, direct );
        data += 64; len -= 64;
    }
    if ( len )
    {
        memcpy( c->buf + c->nbuf, data, (unsigned)len );
        c->nbuf += len;
    }
}

static void Rar3ShaFinal( Rar3Sha *c, uint8_t out[20] )
{
    uint8_t  pad[136];
    int      n, i;
    uint32_t lo = c->lenLo, hi = c->lenHi;

    n = ( c->nbuf < 56 ) ? ( 56 - c->nbuf ) : ( 120 - c->nbuf );
    memset( pad, 0, sizeof( pad ) );
    pad[0] = 0x80;
    Rar3ShaUpdate( c, pad, n, 0 );
    c->lenLo = lo; c->lenHi = hi;       /* padding is not message length */

    pad[0] = (uint8_t)( hi >> 24 ); pad[1] = (uint8_t)( hi >> 16 );
    pad[2] = (uint8_t)( hi >> 8  ); pad[3] = (uint8_t)( hi       );
    pad[4] = (uint8_t)( lo >> 24 ); pad[5] = (uint8_t)( lo >> 16 );
    pad[6] = (uint8_t)( lo >> 8  ); pad[7] = (uint8_t)( lo       );
    Rar3ShaUpdate( c, pad, 8, 0 );

    for ( i = 0; i < 5; i++ )
    {
        out[i*4+0] = (uint8_t)( c->h[i] >> 24 );
        out[i*4+1] = (uint8_t)( c->h[i] >> 16 );
        out[i*4+2] = (uint8_t)( c->h[i] >> 8  );
        out[i*4+3] = (uint8_t)( c->h[i]       );
    }
}

void Rar3DeriveKeys( const char *pw, const uint8_t salt[8],
                     uint8_t key[16], uint8_t iv[16] )
{
    uint8_t raw[ R3_MAXPW * 2 + 8 ];
    uint8_t digest[20], num[3];
    Rar3Sha c, snap;
    int     rawLen, chars, i, j;

    chars  = PwToUtf16( pw, raw, R3_MAXPW );
    rawLen = chars * 2;
    memcpy( raw + rawLen, salt, 8 );
    rawLen += 8;

    Rar3ShaInit( &c );
    for ( i = 0; i < R3_ROUNDS; i++ )
    {
        Rar3ShaUpdate( &c, raw, rawLen, 1 );

        num[0] = (uint8_t)( i       );
        num[1] = (uint8_t)( i >> 8  );
        num[2] = (uint8_t)( i >> 16 );
        Rar3ShaUpdate( &c, num, 3, 1 );

        if ( ( i % ( R3_ROUNDS / R3_SNAPSHOTS ) ) == 0 )
        {
            snap = c;                       /* the running hash CONTINUES */
            Rar3ShaFinal( &snap, digest );
            iv[ i / ( R3_ROUNDS / R3_SNAPSHOTS ) ] = digest[19];
        }
    }
    Rar3ShaFinal( &c, digest );

    for ( i = 0; i < 4; i++ )
        for ( j = 0; j < 4; j++ )
            key[ i*4 + j ] = digest[ i*4 + 3 - j ];
}
