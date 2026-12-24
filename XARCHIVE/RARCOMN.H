/*===========================================================================
 * RARCOMN.H  -  What the RAR4 and RAR5 back ends share
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * RARARC.C (RAR 2.x/3.x) and RAR5ARC.C (RAR 5) walk different headers over
 * the same container: a set of volumes, each a whole little archive; entries
 * whose data may cross a volume join in pieces; one password, taken before
 * the walk; and a delete that copies the kept blocks byte for byte.  That
 * part is here, once.  The block walks and the header parsing stay with each
 * format.
 *===========================================================================*/

#ifndef RARCOMN_H
#define RARCOMN_H

#include <stdio.h>

#include "arcdefs.h"
#include "szarc.h"
#include "arccryp.h"    /* AC_MAX_PW */
#include "volio.h"

/* One run of an entry's data inside one volume.  An ordinary entry has a
 * single piece; an entry that spans volumes has one per volume it crosses,
 * because the pieces are NOT adjacent - each volume's marker and headers sit
 * between them.  That is the whole difference between RAR volumes and the
 * byte-split sets VOLIO joins on its own. */
typedef struct {
    long     off;                        /* offset in the joined stream      */
    uint32_t len;
} RarPiece;

/* The first member of RarArchive and Rar5Archive.  RAR has no up-front file
 * count - the entries are found while walking the blocks - so the per-entry
 * tables start small and double. */
typedef struct {
    VolFile  *fp;
    int       numEntries;
    int       cap;                       /* entries the tables can hold      */
    long     *dataOffset;                /* file offset of each data area    */

    /* Multi-volume.  pieces is a flat pool; pieceFirst/pieceCount index into
     * it per entry.  volumes is 1 for an ordinary archive. */
    int       volumes;
    int       volIncomplete;             /* set ran out while a file was open */
    RarPiece *pieces;
    int       pieceN, pieceCap;
    int      *pieceFirst;
    int      *pieceCount;

    char      password[ AC_MAX_PW + 1 ];
    int       havePw;
    int       keyValid;                  /* the format's derived key is good */
} RarCom;

/* Gather the volume set from any one of its names, and take the password
 * (with -hp there is nothing to read without it).  SZ_OK, or the code to
 * close the archive with. */
int  RarComOpen( RarCom *c, const char *path, const char *pw );

/* Room for one more entry: 1, 0 out of memory, -1 at the entry limit (the
 * caller reports those two differently).  'own' grows the format's own
 * per-entry tables to n; RarComTrim hands back the slack the doubling left
 * once the walk is done, 'own' then shrinking them. */
typedef int (*RarTablesFn)( void *arc, int n );
int  RarComGrow( RarCom *c, RarTablesFn own, void *arc );
void RarComTrim( RarCom *c, RarTablesFn own, void *arc );

/* *pp (a pointer to any table pointer) reallocated to n entries of 'size'
 * bytes; 0, the table as it was, when there is no memory. */
int  RarRealloc( void *pp, int n, size_t size );

/* One run of data for the entry being built; 0 out of memory. */
int  RarComAddPiece( RarCom *c, int entry, long off, uint32_t len );

/* The next block: "len" bytes on from "body", or the largest long when a
 * long cannot hold that. */
long RarNextPos( long body, uint32_t len );

void RarComSetPassword( RarCom *c, const char *pw );

/* Closes the volume set and frees the shared tables (not the record). */
void RarComFree( RarCom *c );

/* An entry's data, read across its pieces. */
typedef struct {
    RarCom  *c;
    int      first, count;               /* the entry's slice of the pool    */
    int      pi;                         /* piece being read, from first     */
    uint32_t used;                       /* bytes taken from that piece      */
    int      started;
} RarDataReader;

void RarDataInit( RarDataReader *r, RarCom *c, int idx );
int  RarDataRead( RarDataReader *r, void *buf, uint32_t len );

/*---- Deleting: the kept blocks copied to a new archive -------------------- *
 * The format's walk runs twice over the block chain: first deciding (out is
 * NULL: refusals, and the bytes and entries to write, for the progress bar),
 * then copying.  arc is the format's own record.
 *-------------------------------------------------------------------------- */
typedef struct {
    void           *arc;
    VolFile        *fp;
    const uint8_t  *del;
    FILE           *out;          /* NULL while deciding                    */
    ArcCompProgress prog;
    void           *user;
    uint8_t        *buf;
    long            fileLen;
    int             keptN;        /* entries to write, from the first pass  */
    int             kept;         /* entries met so far that stay           */
    uint32_t        total;        /* bytes to write, from the first pass    */
    uint32_t        done;         /* bytes written                          */
    uint32_t        nextTick;
    const char     *name;         /* entry being copied, for the progress   */
} RarDel;

typedef int (*RarDelWalkFn)( RarDel *d, const char **why );

/* The whole delete: a locked archive and a volume set refused, then the two
 * passes.  ArcDeleteItems' arguments (del NULL: refusals only; out NULL:
 * the deciding pass only). */
int  RarDelRun( RarDelWalkFn walk, void *arc, RarCom *c, int locked, int multi,
                const uint8_t *del, FILE *out, ArcCompProgress prog,
                void *user, const char **why );
int  RarDelTick( RarDel *d );
int  RarDelPut( RarDel *d, const uint8_t *src, uint32_t len );
int  RarDelCopy( RarDel *d, long from, long len );

/* The walks' two refusals: *why set, SZ_ERR_UNSUPPORTED returned. */
int  RarDelTooBig( const char **why );
int  RarDelSolid( const char **why, const char *name );

#endif /* RARCOMN_H */
