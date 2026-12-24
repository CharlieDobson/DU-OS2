/*===========================================================================
 * RARCOMN.C  -  What the RAR4 and RAR5 back ends share
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * See RARCOMN.H.  RAR5ARC.C was made from RARARC.C; these are the parts that
 * were the same in both, moved here as they stood.
 *===========================================================================*/

#include <windows.h>     /* lstrcpyn */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rarcomn.h"

#define RAR_MAX_VOLUMES 400      /* .r00-.z99 is 2600, but a set that big
                                    is not one anybody makes                */
#define VOL_PATH_MAX    260

#define RAR_DEL_BUF     32768U   /* copy buffer                             */
#define RAR_DEL_STEP    65536UL  /* progress every this many bytes copied   */

/*---- The volume set and the password ------------------------------------- *
 * Start from the FIRST volume whatever the user named - opening part3 of six
 * means the archive, not the fragment - and take names while the files are
 * there.  A single-volume archive comes out of this as a set of one and
 * behaves exactly as it always did.
 *
 * Note this is name-led, and it has to be: the only way to learn there is a
 * next volume is the current one saying so, and the name is how you find it.
 * The block walk cross-checks by asking whether the last file header expected
 * a continuation.  RAR5 only ever uses the .partN.rar scheme, but
 * VolRarNextName covers both.
 *
 * The password is taken BEFORE the walk, not set on the open archive
 * afterwards, because with -hp the block chain itself is enciphered and there
 * is no directory to read without it.  Same reason SzOpenPw takes one.
 *-------------------------------------------------------------------------- */
int RarComOpen( RarCom *c, const char *path, const char *pw )
{
    char  first[VOL_PATH_MAX];
    char  cur[VOL_PATH_MAX];
    char  next[VOL_PATH_MAX];
    char *names[RAR_MAX_VOLUMES];
    int   n = 0, i, rc;

    if ( !VolRarFirstName( path, first, sizeof first ) ) return SZ_ERR_OPEN;

    /* If the first volume is not there, fall back to what we were given: a
     * lone part3.rar is still worth opening and reporting on. */
    {
        FILE *probe = fopen( first, "rb" );
        if ( probe ) fclose( probe );
        else         lstrcpyn( first, path, sizeof first );
    }

    lstrcpyn( cur, first, sizeof cur );
    for ( ;; )
    {
        FILE *probe = fopen( cur, "rb" );
        if ( !probe ) break;
        fclose( probe );

        names[n] = (char *)malloc( strlen( cur ) + 1 );
        if ( !names[n] )
        {
            for ( i = 0; i < n; i++ ) free( names[i] );
            return SZ_ERR_MEMORY;
        }
        strcpy( names[n], cur );
        n++;
        if ( n >= RAR_MAX_VOLUMES ) break;
        if ( !VolRarNextName( cur, next, sizeof next ) ) break;
        lstrcpyn( cur, next, sizeof cur );
    }

    if ( n == 0 ) return SZ_ERR_OPEN;

    rc = VolOpenList( (const char *const *)names, n, &c->fp );
    for ( i = 0; i < n; i++ ) free( names[i] );
    if ( rc != SZ_OK ) return rc;
    c->volumes = n;

    if ( pw && pw[0] )
    {
        lstrcpyn( c->password, pw, sizeof( c->password ) );
        c->havePw = 1;
    }
    return SZ_OK;
}

/* Any change invalidates the derived key, clearing included - a key derived
 * from a password the user has retracted must not outlive it. */
void RarComSetPassword( RarCom *c, const char *pw )
{
    c->keyValid = 0;
    if ( !pw || !pw[0] )
    {
        c->password[0] = '\0';
        c->havePw      = 0;
        return;
    }
    lstrcpyn( c->password, pw, sizeof( c->password ) );
    c->havePw = 1;
}

void RarComFree( RarCom *c )
{
    if ( c->fp )         VolClose( c->fp );
    if ( c->dataOffset ) free( c->dataOffset );
    if ( c->pieces )     free( c->pieces );
    if ( c->pieceFirst ) free( c->pieceFirst );
    if ( c->pieceCount ) free( c->pieceCount );
}

/*---- The per-entry tables ------------------------------------------------- */
int RarRealloc( void *pp, int n, size_t size )
{
    void **p  = (void **)pp;
    void  *np = realloc( *p, (size_t)n * size );

    if ( !np ) return 0;
    *p = np;
    return 1;
}

int RarComGrow( RarCom *c, RarTablesFn own, void *arc )
{
    int n;

    if ( c->numEntries < c->cap ) return 1;
    if ( (uint32_t)c->numEntries >= SZ_MAX_FILES ) return -1;

    n = c->cap ? c->cap * 2 : 32;
    if ( (uint32_t)n > SZ_MAX_FILES ) n = (int)SZ_MAX_FILES;
    if ( n <= c->numEntries ) return 0;

    if ( !own( arc, n ) ||
         !RarRealloc( &c->dataOffset, n, sizeof( long ) ) ||
         !RarRealloc( &c->pieceFirst, n, sizeof( int ) ) ||
         !RarRealloc( &c->pieceCount, n, sizeof( int ) ) )
        return 0;
    c->cap = n;
    return 1;
}

/* A shrink that fails is harmless - that table just stays as it is - and
 * every table holds at least n entries either way, so cap is n after it.
 * The piece indexes keep their size: they are small. */
void RarComTrim( RarCom *c, RarTablesFn own, void *arc )
{
    int n = c->numEntries ? c->numEntries : 1;

    if ( n >= c->cap ) return;
    (void)own( arc, n );
    (void)RarRealloc( &c->dataOffset, n, sizeof( long ) );
    c->cap = n;
}

/* Entries are finished one at a time, so a piece always belongs to the last
 * entry and the pool only ever grows at the end. */
int RarComAddPiece( RarCom *c, int entry, long off, uint32_t len )
{
    if ( c->pieceN >= c->pieceCap )
    {
        int nc = c->pieceCap ? c->pieceCap * 2 : 32;

        if ( !RarRealloc( &c->pieces, nc, sizeof( RarPiece ) ) ) return 0;
        c->pieceCap = nc;
    }
    c->pieces[c->pieceN].off = off;
    c->pieces[c->pieceN].len = len;
    if ( c->pieceCount[entry] == 0 )
        c->pieceFirst[entry] = c->pieceN;
    c->pieceCount[entry]++;
    c->pieceN++;
    return 1;
}

/* That ends the walk, as any place past the volume does; a position that
 * wrapped would go back to a block already read. */
long RarNextPos( long body, uint32_t len )
{
    if ( len > (uint32_t)( 0x7FFFFFFFL - body ) ) return 0x7FFFFFFFL;
    return body + (long)len;
}

/*---- Reading an entry's data, which may be in pieces ---------------------- *
 * An entry that does not cross a volume join has exactly one piece and this
 * behaves as the plain seek-and-read it replaces.  One that does has the
 * volume's marker and headers sitting between its pieces, so the reader has
 * to step over them - which is why extraction cannot simply read `packed`
 * bytes from the start of the data.
 *-------------------------------------------------------------------------- */
void RarDataInit( RarDataReader *r, RarCom *c, int idx )
{
    r->c       = c;
    r->first   = c->pieceFirst[idx];
    r->count   = c->pieceCount[idx];
    r->pi      = 0;
    r->used    = 0;
    r->started = 0;
}

/* Fill buf with exactly len bytes, crossing pieces as needed.  1 on success. */
int RarDataRead( RarDataReader *r, void *buf, uint32_t len )
{
    uint8_t *p    = (uint8_t *)buf;
    uint32_t done = 0;

    while ( done < len )
    {
        RarPiece *pc;
        uint32_t  avail, take;

        if ( r->pi >= r->count ) return 0;      /* ran out of data */
        pc = &r->c->pieces[ r->first + r->pi ];

        if ( !r->started )
        {
            if ( VolSeek( r->c->fp, pc->off + (long)r->used, SEEK_SET ) != 0 )
                return 0;
            r->started = 1;
        }

        avail = pc->len - r->used;
        if ( avail == 0 ) { r->pi++; r->used = 0; r->started = 0; continue; }

        take = ( avail < len - done ) ? avail : len - done;
        if ( VolRead( p + done, 1, take, r->c->fp ) != take ) return 0;
        done    += take;
        r->used += take;
        if ( r->used >= pc->len ) { r->pi++; r->used = 0; r->started = 0; }
    }
    return 1;
}

/*---- Deleting -------------------------------------------------------------- */
static char g_rarDelWhy[400];

int RarDelTooBig( const char **why )
{
    *why = "This archive holds a file of 4 GB or more, which is "
           "too large to copy.";
    return SZ_ERR_UNSUPPORTED;
}

int RarDelSolid( const char **why, const char *name )
{
    sprintf( g_rarDelWhy,
             "This is a solid archive, and \"%.100s\" is unpacked "
             "using files that are selected for deleting.  Select "
             "\"%.100s\" and the files after that file as well, or "
             "keep the earlier files.", name, name );
    *why = g_rarDelWhy;
    return SZ_ERR_UNSUPPORTED;
}

int RarDelTick( RarDel *d )
{
    if ( !d->out || !d->prog ) return SZ_OK;
    if ( !d->prog( d->user, d->kept > 0 ? d->kept - 1 : 0, d->keptN,
                   d->name ? d->name : "", d->done >> 10, d->total >> 10 ) )
        return SZ_ERR_CANCEL;
    return SZ_OK;
}

/* Bytes from memory to the new archive (or only counted, while deciding). */
int RarDelPut( RarDel *d, const uint8_t *src, uint32_t len )
{
    if ( !d->out ) { d->total += len; return SZ_OK; }
    if ( fwrite( src, 1, (size_t)len, d->out ) != (size_t)len )
        return SZ_ERR_WRITE;
    d->done += len;
    return SZ_OK;
}

/* Bytes [from, from + len) of the old archive to the new one, unchanged. */
int RarDelCopy( RarDel *d, long from, long len )
{
    if ( !d->out ) { d->total += (uint32_t)len; return SZ_OK; }
    if ( VolSeek( d->fp, from, SEEK_SET ) != 0 ) return SZ_ERR_READ;

    while ( len > 0 )
    {
        uint32_t take = ( len > (long)RAR_DEL_BUF ) ? RAR_DEL_BUF : (uint32_t)len;

        if ( VolRead( d->buf, 1, take, d->fp ) != take ) return SZ_ERR_READ;
        if ( fwrite( d->buf, 1, (size_t)take, d->out ) != (size_t)take )
            return SZ_ERR_WRITE;
        len     -= (long)take;
        d->done += take;
        if ( d->done >= d->nextTick )
        {
            int rc = RarDelTick( d );
            if ( rc != SZ_OK ) return rc;
            d->nextTick = d->done + RAR_DEL_STEP;
        }
    }
    return SZ_OK;
}

int RarDelRun( RarDelWalkFn walk, void *arc, RarCom *c, int locked, int multi,
               const uint8_t *del, FILE *out, ArcCompProgress prog,
               void *user, const char **why )
{
    RarDel d;
    int    rc;

    if ( locked )
    {
        *why = "WinRAR has locked this archive, and a locked archive cannot "
               "be changed.";
        return SZ_ERR_UNSUPPORTED;
    }
    if ( c->volumes != 1 || multi )
    {
        *why = "This archive is one volume of a set.  Files cannot be "
               "deleted from a multi-volume archive.";
        return SZ_ERR_UNSUPPORTED;
    }
    if ( !del ) return SZ_OK;

    memset( &d, 0, sizeof( d ) );
    d.arc     = arc;
    d.fp      = c->fp;
    d.del     = del;
    d.fileLen = VolVolumeLen( c->fp, 0 );

    rc = walk( &d, why );
    if ( rc != SZ_OK || !out ) return rc;

    d.buf = (uint8_t *)malloc( RAR_DEL_BUF );
    if ( !d.buf ) return SZ_ERR_MEMORY;
    d.out      = out;
    d.prog     = prog;
    d.user     = user;
    d.nextTick = RAR_DEL_STEP;
    rc = walk( &d, why );
    if ( rc == SZ_OK ) rc = RarDelTick( &d );            /* the bar at 100% */
    free( d.buf );
    return rc;
}
