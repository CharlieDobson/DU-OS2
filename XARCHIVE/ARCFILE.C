/*===========================================================================
 * ARCFILE.C  -  Format-agnostic archive front door (7z / zip dispatch)
 * Target: MSVC 2.2  Win32s
 *===========================================================================*/

#include <windows.h>     /* FILETIME / SYSTEMTIME conversion + wsprintf */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <direct.h>      /* _mkdir: ArcMakeDirs */

#include "arcfile.h"
#include "numfmt.h"
#include "szarc.h"
#include "ziparc.h"
#include "rararc.h"
#include "rar5arc.h"
#include "diskarc.h"
#include "cabarc.h"
#include "mslzarc.h"
#include "arccryp.h"      /* AC_MAX_PW */
#include "volio.h"
#include "platform.h"     /* ClearFileAttr */

#define FMT_NONE  0      /* emptied: a reopen after a delete failed */
#define FMT_7Z    1
#define FMT_ZIP   2
#define FMT_RAR   3      /* RAR 2.x/3.x (RAR4) */
#define FMT_RAR5  4
#define FMT_DISK  5      /* FAT12/16 floppy image (.img/.dsk) */
#define FMT_CAB   6      /* Microsoft cabinet, or a set of them */
#define FMT_MSLZ  7      /* one file packed by COMPRESS.EXE (SZDD / KWAJ) */

struct ArcFile {
    int          fmt;
    SzArchive   *sz;
    ZipArchive  *zip;
    RarArchive  *rar;
    Rar5Archive *rar5;
    DiskArchive *disk;
    CabArchive  *cab;
    MslzArchive *mslz;

    /* Kept for ArcDeleteItems, which has to write the file again and then
     * open what it wrote - with the same password, so that an archive whose
     * names are encrypted does not ask for it a second time. */
    char         path[SZ_MAX_NAME * 2];
    char         pw[ AC_MAX_PW + 1 ];
};

static const uint8_t SIG_7Z[6]  = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };
static const uint8_t SIG_RAR[6] = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07 };

/*===========================================================================
 * How much memory this program may use (see ARCDEFS.H)
 *
 * The old build baked 32 MB into a header and refused anything above it.
 * That number was wrong in both directions at once: too big for a 386 with
 * 8 MB, and absurdly small for the 8 GB DOS machines people actually run.
 * So ask the machine instead.
 *
 * Two questions get asked, because either alone lies:
 *
 *   1. The system: how much does it say is free?  Cheap, and it stops the
 *      probe below from trying to grab a gigabyte on a machine that has
 *      nothing like it.
 *   2. The heap: what is the largest block malloc will really hand over?
 *      This is the question that matters, since the LZMA dictionary is one
 *      allocation.  Under a DOS extender the system figure and the heap
 *      figure can differ by a lot, and only the second one is a promise.
 *
 * A binary search between the two, then three quarters of the answer: the
 * dictionary is the largest single allocation but not the only one, and the
 * packed buffer, the entry table and the output file's buffering all still
 * have to fit alongside it.
 *===========================================================================*/

#if !defined(_WIN32) && !defined(__OS2__) && !defined(__PMDOS__)
#include <i86.h>            /* int386x, segread - the DOS DPMI query below */
#endif

static uint32_t g_memBudget = 0;    /* 0 = not measured yet          */

/* The two raw readings the budget is derived from, kept so a user can be
 * asked what their machine actually reported instead of only what the
 * program decided.  "1 GB of RAM but it says 46 MB" is not answerable from
 * the budget alone: it is one number with three quite different causes
 * behind it, and these two separate them.
 *
 *   g_memSysFree - what the system claims is free in one block (DPMI 0500h
 *                  under DOS, GlobalMemoryStatus under Win32, DosQuerySysInfo
 *                  under OS/2, INT 21h/48h under PM-DOS).  0 when it would
 *                  not say.
 *   g_memProbed  - the largest block malloc actually produced.
 *
 * A g_memSysFree near 64 MB on a machine with far more than that is the
 * classic one: the XMS 2.0 "free extended memory" call reports KILOBYTES in
 * a 16-bit register, so it saturates at 65535 KB and no extender asking it
 * can ever see past 64 MB.  XMS 3.0 (function 88h, HIMEM.SYS 3.x) has the
 * 32-bit version of the same call.  See ArcMemReport. */
static uint32_t g_memSysFree = 0;
static uint32_t g_memProbed  = 0;

/* The requirement that was last REFUSED, in KB, so ArcNoRamHint can name both
 * numbers instead of saying "not enough".  Zero means no archive-specific
 * refusal has happened, and the hint falls back to general wording. */
static uint32_t g_needKB = 0;
static uint32_t g_haveKB = 0;

/* What the system claims is available, in bytes, or 0 when it will not say.
 * Only ever used as the upper bound of the heap probe, never as the answer. */
static uint32_t ArcMemSystemFree( void )
{
#if defined(_WIN32)
    MEMORYSTATUS ms;
    DWORD        total;

    ms.dwLength = sizeof( ms );
    GlobalMemoryStatus( &ms );

    /* Free RAM plus whatever the swapfile can still grow by, but never more
     * address space than is left - on Win32s the last of those is the one
     * that bites first. */
    total = ms.dwAvailPhys;
    if ( total > 0xFFFFFFFFUL - ms.dwAvailPageFile ) total = 0xFFFFFFFFUL;
    else                                             total += ms.dwAvailPageFile;
    if ( total > ms.dwAvailVirtual ) total = ms.dwAvailVirtual;
    return (uint32_t)total;

#elif defined(__OS2__)
    /* OS2PLAT.C: DosQuerySysInfo's free-memory and largest-private-allocation
     * figures, whichever is smaller, or 0 when OS/2 will not say.  This one
     * is not optional the way the Win32 figure is: OS/2 would happily grant a
     * 768 MB probe by growing the swap file, so the bound has to come from
     * somewhere other than malloc's willingness. */
    extern unsigned int Os2MemFree( void );
    return (uint32_t)Os2MemFree();

#elif defined(__PMDOS__)
    /* PMDOSPLT.C: the largest block INT 21h/48h says it could hand over -
     * the program's own heap, or what its slot could still grow by, which
     * ever is bigger - or 0 when the kernel will not say.  A native PM-DOS
     * program has no extender between it and the kernel, so this is the
     * same pool malloc draws on and nothing in it is paged: the DOS rule
     * below (probe to the ceiling, keep this for the report) is the right
     * one here too. */
    extern unsigned int PmMemFree( void );
    return (uint32_t)PmMemFree();

#else
    /* DPMI 0500h "get free memory information": a 48-byte block whose first
     * dword is the largest available free block in bytes.  DOS/32A answers
     * it whether it is running raw, under VCPI, or under a DPMI host; a host
     * that does not sets carry, and we fall through to the heap probe. */
    union  REGS  r;
    struct SREGS sr;
    uint32_t     info[12];
    int          i;

    for ( i = 0; i < 12; i++ ) info[i] = 0;
    memset( &r, 0, sizeof( r ) );
    segread( &sr );
    r.x.eax = 0x0500;
    r.x.edi = (unsigned long)info;      /* flat offset; ES == DS in this model */
    sr.es   = sr.ds;
    int386x( 0x31, &r, &r, &sr );

    if ( r.x.cflag ) return 0;
    if ( info[0] == 0 || info[0] == 0xFFFFFFFFUL ) return 0;
    return info[0];
#endif
}

/* Largest block malloc will actually produce, searched between 0 and 'hi'.
 * Each failed try costs nothing and each successful one is freed immediately.
 *
 * THE RESOLUTION HAS TO SCALE.  This was a flat 1 MB, which is sensible at
 * the top of the range and catastrophic at the bottom: a machine that could
 * produce 350 KB measured as ZERO, because the search stopped as soon as the
 * bracket was under a megabyte and lo had never moved off 0.  Nothing
 * downstream could recover from that - the budget was zero, the floor lifted
 * it to 4 MB, and the program went back to believing it had memory it did
 * not.  Finding the honest floor is what exposed it; on a roomy machine the
 * old resolution hid it completely.
 *
 * So the bracket closes to a sixty-fourth of what has been proved so far, and
 * never coarser than 4 KB.  That is 4 KB resolution at the bottom, where the
 * difference between 300 KB and 0 decides whether the program works at all,
 * and about 1.5% higher up, where nothing cares.  The cost is a handful more
 * allocations than before - about 19 rather than 11, each a malloc and an
 * immediate free.
 *
 * UNDER WIN32 THE PROBE MAY NOT GO THROUGH MALLOC.  MSVC 2.x's heap meets a
 * big request by reserving a whole new region with VirtualAlloc, and free()
 * does not hand the region back - so nineteen probes of a few hundred MB each
 * left nineteen reserved regions behind, in the one address space every
 * Win32s program shares, and the CRT heap died of it with R6018 "unexpected
 * heap error" before the main window ever appeared.  VirtualAlloc asks the
 * same question the CRT's own heap growth will ask later, and VirtualFree
 * gives every byte of it back.
 *-------------------------------------------------------------------------- */
static uint32_t ArcMemProbeHeap( uint32_t hi )
{
    uint32_t lo = 0, mid, res;
    void    *p;

    for ( ;; )
    {
        res = lo / 64;
        if ( res < 4096UL ) res = 4096UL;
        if ( hi - lo <= res ) break;

        mid = lo + ( hi - lo ) / 2;
#if defined(_WIN32)
        p   = VirtualAlloc( NULL, mid, MEM_RESERVE | MEM_COMMIT,
                            PAGE_READWRITE );
        if ( p ) { VirtualFree( p, 0, MEM_RELEASE ); lo = mid; }
#else
        p   = malloc( mid );
        if ( p ) { free( p ); lo = mid; }
#endif
        else       hi = mid;
    }
    return lo;
}

/* The measured budget in bytes, decided once. */
static uint32_t ArcMemBudget( void )
{
    uint32_t sys, hi, got;

    if ( g_memBudget ) return g_memBudget;

    sys = ArcMemSystemFree();

    /*---- What the system says is a HINT, not a lid ------------------------ *
     * The system figure exists to stop the probe measuring memory that is
     * not really there.  That is a live danger on Win32 and OS/2, where a
     * large malloc succeeds by growing the swap file and then measures
     * address space rather than RAM - so there it stays a hard cap.
     *
     * Under DOS it is neither necessary nor safe.  Nothing overcommits: a
     * malloc that succeeds has the memory, so the probe cannot be fooled and
     * needs no lid.  And the figure itself is not to be trusted downward -
     * the DPMI host is answering out of a pool it obtained through XMS, and
     * the XMS 2.0 free-memory call reports kilobytes in a 16-bit register, so
     * a machine with a gigabyte can be told 64 MB and nothing further up the
     * stack ever learns otherwise.  Capping the probe at that figure turned a
     * host's underestimate into OUR refusal, on a machine that would have
     * handed over the memory if it had simply been asked.
     *
     * So on DOS the probe runs to the ceiling and lets malloc give the
     * answer; sys is kept only for the diagnostics box, which is where an
     * underestimate is worth showing rather than acting on.
     *---------------------------------------------------------------------- */
#if defined(_WIN32) || defined(__OS2__)
    hi = sys ? sys : ARC_MEM_CEILING;
#else
    hi = ARC_MEM_CEILING + ARC_MEM_CEILING / 2;
#endif

    /* Never ask the heap for more than the largest dictionary that can exist,
     * plus the third we are about to give away - probing past that would only
     * measure address space nothing will ever want. */
    if ( hi > ARC_MEM_CEILING + ARC_MEM_CEILING / 2 )
        hi = ARC_MEM_CEILING + ARC_MEM_CEILING / 2;

    got = ArcMemProbeHeap( hi );

    g_memSysFree = sys;                      /* keep the two raw readings */
    g_memProbed  = got;

    got -= got / 4;                          /* leave a quarter for the rest */

    /*---- THE FLOOR MAY NOT INVENT MEMORY --------------------------------- *
     * The floor exists so that a pessimistic probe does not make us refuse a
     * 4 MB dictionary on a machine that could have managed it.  That is a
     * fair thing to want, but it was written as an unconditional lift, and on
     * a genuinely small machine it did real harm: a probe that measured
     * 300 KB was reported as 4 MB, so EVERY check in this program passed, and
     * the shortage surfaced instead as a bare malloc failure in the middle of
     * an extraction - the worst message of the several available, arriving at
     * the worst moment.
     *
     * So the floor applies only when the heap has actually produced that
     * much.  Below it there is nothing to be generous WITH, and the reserve
     * taken off above - the quarter left for everything that is not the
     * dictionary - is needed more on a small machine than anywhere else, so
     * the floor must not eat it either.  On a machine with room the behaviour
     * is exactly as before; on one without, the budget now tells the truth
     * and the existing NORAM checks - correct all along - finally get a
     * number they can act on.
     *--------------------------------------------------------------------- */
    if ( got < ARC_MEM_FLOOR && g_memProbed >= ARC_MEM_FLOOR )
        got = ARC_MEM_FLOOR;
    if ( got > ARC_MEM_CEILING ) got = ARC_MEM_CEILING;

    g_memBudget = got;
    return g_memBudget;
}

uint32_t ArcMaxDictSize( void )   { return ArcMemBudget(); }
uint32_t ArcMaxBufferSize( void ) { return ArcMemBudget(); }
uint32_t ArcMemLimitMB( void )    { return ArcMemBudget() / ( 1024UL * 1024 ); }

/*---- Where the budget came from ------------------------------------------- *
 * The three numbers the decision was made from, so a report of "1 GB of RAM
 * and it says 46 MB" can be settled rather than guessed at.  Reading them
 * forces the measurement if it has not happened yet, so they always describe
 * the budget in force.
 *-------------------------------------------------------------------------- */
void ArcMemReport( uint32_t *sysFreeMB, uint32_t *largestMB, uint32_t *budgetMB )
{
    uint32_t budget = ArcMemBudget();        /* measures on the first call */

    if ( sysFreeMB ) *sysFreeMB = g_memSysFree / ( 1024UL * 1024 );
    if ( largestMB ) *largestMB = g_memProbed / ( 1024UL * 1024 );
    if ( budgetMB )  *budgetMB  = budget / ( 1024UL * 1024 );
}

/* The same three figures in KB.  Not a convenience: on the machines this
 * diagnostic exists FOR, every one of them rounds to 0 MB, and a screen
 * whose whole job is telling "the machine is short" apart from "the program
 * is broken" cannot do it in units that print zero for both.  A real machine
 * with DOSBox memsize=2 reports 490 KB obtained and a 367 KB budget; in MB
 * that reads 0 and 0.
 *
 * sysFree stays capable of being 0, which means "the system would not say"
 * and not "there is none" - the caller has to distinguish those two, since
 * DPMI 0500h declining to answer is routine on a small machine and is
 * precisely why the heap probe exists. */
void ArcMemReportKB( uint32_t *sysFreeKB, uint32_t *largestKB, uint32_t *budgetKB )
{
    uint32_t budget = ArcMemBudget();        /* measures on the first call */

    if ( sysFreeKB ) *sysFreeKB = g_memSysFree / 1024;
    if ( largestKB ) *largestKB = g_memProbed / 1024;
    if ( budgetKB )  *budgetKB  = budget / 1024;
}

/*---- The MEASURED capacity, with no policy on top ------------------------- *
 * ArcMemLimitMB is a BUDGET: three quarters of what was measured, lifted to
 * the floor and clipped to the ceiling.  That is the right number to weigh an
 * archive's appetite against, and it is the wrong number to answer "can this
 * machine do it at all", because both clamps are deliberate departures from
 * the measurement.  This is the measurement.
 *-------------------------------------------------------------------------- */
uint32_t ArcMemLargest( void )
{
    (void)ArcMemBudget();               /* measures on the first call */
    return g_memProbed;
}

/*---- Can this machine extract ANYTHING? ----------------------------------- *
 * Below a certain point the format stops mattering.  Zip is the cheapest
 * thing here and it still needs its 32 KB window, its 8 KB output buffer and
 * its trees; under that, no archive of any kind can be extracted and the only
 * useful thing to do is say so plainly, once, rather than let the user pick a
 * file and meet a malloc failure.
 *
 * This is a WARNING and not a refusal, and the distinction is the point:
 * listing an archive costs a few KB per entry and works fine on a machine
 * that cannot extract from it.  Being able to see what is in a file you
 * cannot unpack is still worth something, so the program stays usable and
 * says what it cannot do.
 *-------------------------------------------------------------------------- */
int ArcMemStartupOk( uint32_t *haveKB, uint32_t *needKB )
{
    uint32_t have = ArcMemLargest();
    /* The cheapest extraction in the program, asked of the code that does
     * it rather than written down here a second time.  ZipMemNeeded gives
     * the same answer for every zip, which is why it can be asked with no
     * archive in hand - and asking it is what stops this floor drifting
     * away from the check that actually refuses things. */
    uint32_t need = ZipMemNeeded( NULL ) + ARC_MEM_SLACK;

    if ( haveKB ) *haveKB = have / 1024;
    if ( needKB ) *needKB = ( need + 1023 ) / 1024;
    return have >= need;
}

/*---- What THIS archive will cost ------------------------------------------ *
 * The question "how much RAM does XArchive need" has no answer, and that is
 * not evasion - it is the finding.  A zip needs 173 KB whether it holds two
 * files or twenty thousand.  A .7z needs whatever its largest folder
 * declares as a dictionary - 193 KB to 65,664 KB across the fixtures here,
 * for archives that look identical in a listing.  A RAR needs its window
 * plus one member's packed bytes.
 *
 * So the check cannot live at startup, where nothing is known, and it cannot
 * live per format, because the spread WITHIN a format is far wider than the
 * spread between them.  It lives here, on an OPEN archive, where the headers
 * have been read and the figure is a fact rather than an estimate.  Each
 * backend answers for itself from what its own decoder will really allocate.
 *
 * Returns 0 when nothing can be said (a disk image is already in memory and
 * costs nothing further to read out of).
 *-------------------------------------------------------------------------- */
uint32_t ArcMemNeeded( ArcFile *a )
{
    uint32_t need;

    if ( !a ) return 0;

    if      ( a->fmt == FMT_7Z )   need = SzMemNeeded( a->sz );
    else if ( a->fmt == FMT_ZIP )  need = ZipMemNeeded( a->zip );
    else if ( a->fmt == FMT_RAR )  need = RarMemNeeded( a->rar );
    else if ( a->fmt == FMT_RAR5 ) need = Rar5MemNeeded( a->rar5 );
    else if ( a->fmt == FMT_CAB )  need = CabMemNeeded( a->cab );
    else if ( a->fmt == FMT_MSLZ ) need = MslzMemNeeded( a->mslz );
    else                           return 0;      /* FMT_DISK: already held */

    if ( need == 0 ) return 0;

    /* What gets allocated ALONGSIDE the big block - see ARC_MEM_SLACK in
     * ARCDEFS.H, which records both the measurement it came from and why it
     * is deliberately not more generous than that. */
    if ( need > 0xFFFFFFFFUL - ARC_MEM_SLACK ) return 0xFFFFFFFFUL;
    return need + ARC_MEM_SLACK;
}

/*---- The verdict ---------------------------------------------------------- *
 * SZ_OK, or SZ_ERR_NORAM with both figures filled in so the message can name
 * them.  "Not enough memory" on its own sends a user to look for a fault that
 * is not there; "this archive needs 4.2 MB and 300 KB is free" tells them
 * what to do about it, and tells us which of the two numbers is wrong if they
 * come back and say it is nonsense.
 *
 * Weighed against the MEASUREMENT, not the budget: the budget's floor exists
 * to keep us from refusing archives a roomy machine could manage, and letting
 * it speak here would defeat the whole check on exactly the machines it was
 * written for.
 *-------------------------------------------------------------------------- */
int ArcMemCheck( ArcFile *a, uint32_t *needKB, uint32_t *haveKB )
{
    uint32_t need = ArcMemNeeded( a );
    uint32_t have = ArcMemLargest();

    if ( needKB ) *needKB = ( need + 1023 ) / 1024;
    if ( haveKB ) *haveKB = have / 1024;

    if ( need == 0 ) return SZ_OK;          /* nothing to weigh */
    if ( need <= have ) return SZ_OK;

    /* Kept for the message, and ONLY on a refusal.  A figure recorded on the
     * way past would still be sitting here when a later NORAM arrived from
     * somewhere else entirely - the entry-count check, say - and the hint
     * would confidently quote a requirement that had nothing to do with it. */
    g_needKB = ( need + 1023 ) / 1024;
    g_haveKB = have / 1024;
    return SZ_ERR_NORAM;
}

/*---- How many entries will fit (see ARCDEFS.H) ---------------------------- *
 * What one listed entry costs while an archive is open: the backend's entry
 * record - whichever of the seven is largest, all of them dominated by their
 * fixed SZ_MAX_NAME name field - plus the parse-time scratch 7z keeps beside
 * it and the front end's per-row bookkeeping.  Measured from the structs
 * rather than guessed, so it stays right if one of them gains a field.
 *-------------------------------------------------------------------------- */
static uint32_t ArcEntryCost( void )
{
    uint32_t big = (uint32_t)sizeof( SzEntry );

    if ( (uint32_t)sizeof( ZipEntry )  > big ) big = (uint32_t)sizeof( ZipEntry );
    if ( (uint32_t)sizeof( RarEntry )  > big ) big = (uint32_t)sizeof( RarEntry );
    if ( (uint32_t)sizeof( Rar5Entry ) > big ) big = (uint32_t)sizeof( Rar5Entry );
    if ( (uint32_t)sizeof( DiskEntry ) > big ) big = (uint32_t)sizeof( DiskEntry );
    if ( (uint32_t)sizeof( CabEntry )  > big ) big = (uint32_t)sizeof( CabEntry );
    if ( (uint32_t)sizeof( MslzEntry ) > big ) big = (uint32_t)sizeof( MslzEntry );

    /* Generous slack for 7z's ParseState scratch (a substream record plus
     * three bit arrays plus a CRC per entry, all live at once while the
     * header is read) and for the view row and mark byte the TUI keeps. */
    return big + 64;
}

uint32_t ArcMaxEntries( void )
{
    /* Half the budget, not all of it: the entry table has to coexist with
     * the dictionary during extraction, and the table lives for the whole
     * time the archive is open while the dictionary comes and goes. */
    uint32_t n = ( ArcMemBudget() / 2 ) / ArcEntryCost();

    if ( n < ARC_MIN_ENTRIES ) n = ARC_MIN_ENTRIES;
    if ( n > ARC_MAX_ENTRIES ) n = ARC_MAX_ENTRIES;
    return n;
}

int ArcCheckEntryCount( uint32_t n )
{
    if ( n > ARC_MAX_ENTRIES ) return SZ_ERR_TOOBIG;   /* corrupt, not big */
    if ( n > ArcMaxEntries() ) return SZ_ERR_NORAM;    /* real, but too big
                                                        * for this machine */
    return SZ_OK;
}

/* Cap on the decompressed image we will unwrap from a .imz and hold in memory
 * (a mounted image lives in RAM whole - see SZ_MAX_BUFFER_SIZE). */
#define IMZ_MAX_IMAGE  SZ_MAX_BUFFER_SIZE

/* A WinImage .imz is an ordinary zip holding a single raw disk image (.ima).
 * If 'zip' looks like one, decompress that image into memory and mount it as a
 * FAT volume so the user browses the files *inside* the image, not the .ima
 * entry.  Returns 1 and sets *outDisk on success; 0 to fall back to plain zip. */
static int TryMountImz( ZipArchive *zip, DiskArchive **outDisk )
{
    int             i, n, imgIdx = -1, fileCount = 0;
    const ZipEntry *e;
    uint8_t        *buf;
    uint32_t        len;

    *outDisk = NULL;

    /* An .imz carries exactly one file (the image). */
    n = ZipNumEntries( zip );
    for ( i = 0; i < n; i++ )
    {
        e = ZipGetEntry( zip, i );
        if ( !e || e->isDir ) continue;
        fileCount++;
        imgIdx = i;
    }
    if ( fileCount != 1 || imgIdx < 0 ) return 0;

    /* Cheap pre-filter: a raw image is a whole number of 512-byte sectors in
     * the floppy / small-disk range.  Skip the decompress for anything else so
     * ordinary single-file zips are not needlessly inflated. */
    e = ZipGetEntry( zip, imgIdx );
    if ( !e || e->size < 512 || e->size > IMZ_MAX_IMAGE || ( e->size & 511 ) )
        return 0;

    if ( ZipExtractToMemory( zip, imgIdx, &buf, &len ) != SZ_OK )
        return 0;
    if ( !DiskProbeBuf( buf, len ) ) { free( buf ); return 0; }

    /* DiskOpenMemory takes ownership of buf (frees it, even on failure). */
    if ( DiskOpenMemory( buf, len, 1, outDisk ) != SZ_OK )
        return 0;
    return 1;
}

int ArcOpenPw( const char *path, const char *pw, ArcFile **out )
{
    ArcFile      *a;
    VolFile      *fp;
    uint8_t       sig[8];
    uint32_t      got;
    int           fmt  = FMT_ZIP;
    int           isMZ = 0;
    int           rc;

    *out = NULL;

    /* Peek the signature to choose the backend.  7z and RAR have fixed magics
     * (RAR's 7th byte is 0x00 for RAR4, 0x01 for RAR5), and so do a cabinet
     * ("MSCF" and four zero bytes) and COMPRESS.EXE's two formats ("SZDD",
     * "KWAJ" and the QBasic-era "SZ ", each with four more fixed bytes).
     * Anything else may be a plain zip, a self-extracting zip, or a
     * self-extracting 7z or cabinet - the last three are .exe files starting
     * with "MZ". */
    /* Sniff through VOLIO, not a bare fopen: when the user opens a LATER
     * volume of a split set - .004 of six - that file has no signature of
     * its own, and only the joined stream starts with the archive.  Reading
     * the named file directly would call a perfectly good 7z a bad one. */
    if ( VolOpen( path, &fp ) != SZ_OK ) return SZ_ERR_OPEN;
    got = VolRead( sig, 1, 8, fp );
    if ( got >= 7 )
    {
        if ( memcmp( sig, SIG_7Z, 6 ) == 0 )
            fmt = FMT_7Z;
        else if ( memcmp( sig, SIG_RAR, 6 ) == 0 )
            fmt = ( sig[6] == 0x01 ) ? FMT_RAR5 : FMT_RAR;
        else if ( CabProbe( sig, (int)got ) )
            fmt = FMT_CAB;
        else if ( MslzProbe( sig, (int)got ) )
            fmt = FMT_MSLZ;
        else if ( sig[0] == 'M' && sig[1] == 'Z' )
            isMZ = 1;
    }
    VolClose( fp );

    a = (ArcFile *)calloc( 1, sizeof( ArcFile ) );
    if ( !a ) return SZ_ERR_MEMORY;

    if ( fmt == FMT_7Z )        rc = SzOpenPw( path, pw, &a->sz );
    else if ( fmt == FMT_RAR )  rc = RarOpenPw( path, pw, &a->rar );
    else if ( fmt == FMT_RAR5 ) rc = Rar5OpenPw( path, pw, &a->rar5 );
    else if ( fmt == FMT_CAB )  rc = CabOpen( path, &a->cab );
    else if ( fmt == FMT_MSLZ ) rc = MslzOpen( path, &a->mslz );
    else
    {
        /* A raw FAT12/16 floppy image (.img/.dsk): a jump-opcode boot sector
         * with a sane BPB, distinct from zip ("PK") or MZ executables. */
        int drc = DiskProbe( path ) ? DiskOpen( path, &a->disk ) : SZ_ERR_SIG;

        if ( drc == SZ_OK )
        {
            fmt = FMT_DISK;
            rc  = SZ_OK;
        }
        else if ( drc != SZ_ERR_SIG && drc != SZ_ERR_FORMAT )
        {
            /* The probe said FAT and the boot sector agreed, so this IS a disk
             * image and drc says what is actually wrong with it - too many
             * files to list, out of memory, unreadable.  Only a verdict about
             * its FORMAT may fall through to the scans below; anything else
             * would be buried under "not an archive", which is both wrong and
             * leaves the user nothing to act on. */
            free( a );
            return drc;
        }
        /* Try zip (the trailing central directory scan handles both plain and
         * self-extracting zips).  If that fails and the file is an .exe, try a
         * self-extracting 7z (SzOpen scans for the embedded 7z signature). */
        else
        {
            rc = ZipOpen( path, &a->zip );
            if ( rc == SZ_OK )
            {
                DiskArchive *dsk;
                if ( TryMountImz( a->zip, &dsk ) )  /* WinImage .imz -> FAT   */
                {
                    ZipClose( a->zip );
                    a->zip  = NULL;
                    a->disk = dsk;
                    fmt = FMT_DISK;
                }
                else
                    fmt = FMT_ZIP;
            }
            else if ( isMZ && SzOpenPw( path, pw, &a->sz ) == SZ_OK )
            {
                fmt = FMT_7Z;
                rc  = SZ_OK;
            }
            /* An IExpress package or a Microsoft update keeps a cabinet in
             * its resources.  Last, because it scans the whole file, and an
             * .exe that is none of these has already been read twice. */
            else if ( isMZ && CabOpenScan( path, &a->cab ) == SZ_OK )
            {
                fmt = FMT_CAB;
                rc  = SZ_OK;
            }
        }
    }

    a->fmt = fmt;
    if ( rc != SZ_OK ) { free( a ); return rc; }

    /* 7z and both RARs took the password at open time, because any of the
     * three can hide its directory behind it (7z's encoded header, RAR's -hp).
     * Zip cannot - its central directory is always readable - so it is opened
     * first and told afterwards.  Doing it here rather than making the caller
     * do it means one password covers the archive whichever format it turned
     * out to be, which matters because the format is decided by sniffing and
     * the caller cannot know in advance which of these to call. */
    lstrcpyn( a->path, path, sizeof( a->path ) );
    if ( pw ) lstrcpyn( a->pw, pw, sizeof( a->pw ) );
    if ( pw && pw[0] && fmt == FMT_ZIP )
        ArcSetPassword( a, pw );

    *out = a;
    return SZ_OK;
}

int ArcOpen( const char *path, ArcFile **out )
{
    return ArcOpenPw( path, NULL, out );
}

void ArcSetPassword( ArcFile *a, const char *pw )
{
    if ( !a ) return;
    if ( pw ) lstrcpyn( a->pw, pw, sizeof( a->pw ) );
    else      a->pw[0] = '\0';
    if ( a->fmt == FMT_7Z )   SzSetPassword( a->sz, pw );
    if ( a->fmt == FMT_ZIP )  ZipSetPassword( a->zip, pw );
    if ( a->fmt == FMT_RAR5 ) Rar5SetPassword( a->rar5, pw );
    if ( a->fmt == FMT_RAR )  RarSetPassword( a->rar, pw );
    /* Disk images, cabinets and COMPRESS.EXE files: nothing to set - none of
     * the three has any encryption. */
}

int ArcNeedsPassword( ArcFile *a )
{
    if ( !a ) return 0;
    if ( a->fmt == FMT_7Z )   return SzNeedsPassword( a->sz );
    if ( a->fmt == FMT_ZIP )  return ZipNeedsPassword( a->zip );
    if ( a->fmt == FMT_RAR5 ) return Rar5NeedsPassword( a->rar5 );
    if ( a->fmt == FMT_RAR )  return RarNeedsPassword( a->rar );
    return 0;
}

int ArcNumEntries( ArcFile *a )
{
    if ( !a ) return 0;
    if ( a->fmt == FMT_7Z )   return SzGetNumEntries( a->sz );
    if ( a->fmt == FMT_RAR )  return RarNumEntries( a->rar );
    if ( a->fmt == FMT_RAR5 ) return Rar5NumEntries( a->rar5 );
    if ( a->fmt == FMT_DISK ) return DiskNumEntries( a->disk );
    if ( a->fmt == FMT_CAB )  return CabNumEntries( a->cab );
    if ( a->fmt == FMT_MSLZ ) return MslzNumEntries( a->mslz );
    if ( a->fmt == FMT_NONE ) return 0;
    return ZipNumEntries( a->zip );
}

const char *ArcEntryName( ArcFile *a, int index )
{
    if ( !a ) return NULL;
    if ( a->fmt == FMT_7Z )
    {
        const SzEntry *e = SzGetEntry( a->sz, index );
        return e ? e->name : NULL;
    }
    if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        return e ? e->name : NULL;
    }
    if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        return e ? e->name : NULL;
    }
    if ( a->fmt == FMT_DISK )
    {
        const DiskEntry *e = DiskGetEntry( a->disk, index );
        return e ? e->name : NULL;
    }
    if ( a->fmt == FMT_CAB )
    {
        const CabEntry *e = CabGetEntry( a->cab, index );
        return e ? e->name : NULL;
    }
    if ( a->fmt == FMT_MSLZ )
    {
        const MslzEntry *e = MslzGetEntry( a->mslz, index );
        return e ? e->name : NULL;
    }
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        return e ? e->name : NULL;
    }
}

uint32_t ArcEntrySize( ArcFile *a, int index )
{
    if ( !a ) return 0;
    if ( a->fmt == FMT_7Z )
    {
        const SzEntry *e = SzGetEntry( a->sz, index );
        return e ? e->size : 0;
    }
    if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        return e ? e->size : 0;
    }
    if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        return e ? e->size : 0;
    }
    if ( a->fmt == FMT_DISK )
    {
        const DiskEntry *e = DiskGetEntry( a->disk, index );
        return e ? e->size : 0;
    }
    if ( a->fmt == FMT_CAB )
    {
        const CabEntry *e = CabGetEntry( a->cab, index );
        return e ? e->size : 0;
    }
    if ( a->fmt == FMT_MSLZ )
    {
        const MslzEntry *e = MslzGetEntry( a->mslz, index );
        return e ? e->size : 0;
    }
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        return e ? e->size : 0;
    }
}

int ArcEntryIsDir( ArcFile *a, int index )
{
    if ( !a ) return 0;
    if ( a->fmt == FMT_7Z )
    {
        const SzEntry *e = SzGetEntry( a->sz, index );
        return e ? e->isDir : 0;
    }
    if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        return e ? e->isDir : 0;
    }
    if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        return e ? e->isDir : 0;
    }
    if ( a->fmt == FMT_DISK )
    {
        const DiskEntry *e = DiskGetEntry( a->disk, index );
        return e ? e->isDir : 0;
    }
    if ( a->fmt == FMT_CAB || a->fmt == FMT_MSLZ )
        return 0;                   /* neither format stores directories */
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        return e ? e->isDir : 0;
    }
}

uint32_t ArcEntryPacked( ArcFile *a, int index )
{
    if ( !a ) return 0xFFFFFFFFUL;
    if ( a->fmt == FMT_7Z )
        return SzEntryPacked( a->sz, index );
    if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        return e ? e->packed : 0xFFFFFFFFUL;
    }
    if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        return e ? e->packed : 0xFFFFFFFFUL;
    }
    if ( a->fmt == FMT_DISK )
    {
        const DiskEntry *e = DiskGetEntry( a->disk, index );
        return e ? e->packed : 0xFFFFFFFFUL;
    }
    if ( a->fmt == FMT_CAB )
        return CabEntryPacked( a->cab, index );
    if ( a->fmt == FMT_MSLZ )
    {
        const MslzEntry *e = MslzGetEntry( a->mslz, index );
        return e ? e->packed : 0xFFFFFFFFUL;
    }
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        return e ? e->packed : 0xFFFFFFFFUL;
    }
}

const char *ArcEntryMethod( ArcFile *a, int index )
{
    if ( !a ) return "";
    if ( a->fmt == FMT_7Z )
        return SzEntryMethod( a->sz, index );
    if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        if ( !e ) return "";
        return ( e->methodCode == 0x30 ) ? "Store" : "RAR";
    }
    if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        if ( !e ) return "";
        return ( e->methodCode == 0 ) ? "Store" : "RAR5";
    }
    if ( a->fmt == FMT_DISK )
        return "None";
    if ( a->fmt == FMT_CAB )
        return CabEntryMethod( a->cab, index );
    if ( a->fmt == FMT_MSLZ )
        return MslzMethod( a->mslz );
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        if ( !e ) return "";
        if ( e->methodCode == 0 ) return "Store";
        if ( e->methodCode == 6 ) return "Implode";
        if ( e->methodCode == 8 ) return "Deflate";
        return "?";
    }
}

void ArcEntryDate( ArcFile *a, int index, char *buf, int buflen )
{
    buf[0] = '\0';
    if ( !a || buflen < 20 ) return;

    if ( a->fmt == FMT_7Z || a->fmt == FMT_RAR5 )   /* stored as UTC FILETIME */
    {
        uint32_t   lo = 0, hi = 0;
        int        has = 0;
        FILETIME   ft, lf;
        SYSTEMTIME st;

        if ( a->fmt == FMT_7Z )
        {
            const SzEntry *e = SzGetEntry( a->sz, index );
            if ( e ) { lo = e->mtimeLo; hi = e->mtimeHi; has = e->hasMtime; }
        }
        else
        {
            const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
            if ( e ) { lo = e->mtimeLo; hi = e->mtimeHi; has = e->hasMtime; }
        }
        if ( !has ) return;

        ft.dwLowDateTime = lo; ft.dwHighDateTime = hi;
        if ( !FileTimeToLocalFileTime( &ft, &lf ) ) lf = ft;
        if ( !FileTimeToSystemTime( &lf, &st ) ) return;
        wsprintf( buf, "%04d-%02d-%02d %02d:%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute );
    }
    else      /* zip, RAR4 and cabinets store MS-DOS packed date/time */
    {
        unsigned d = 0, t = 0;
        if ( a->fmt == FMT_RAR )
        {
            const RarEntry *e = RarGetEntry( a->rar, index );
            if ( !e ) return;
            d = e->modDate; t = e->modTime;
        }
        else if ( a->fmt == FMT_DISK )
        {
            const DiskEntry *e = DiskGetEntry( a->disk, index );
            if ( !e ) return;
            d = e->modDate; t = e->modTime;
        }
        else if ( a->fmt == FMT_CAB )
        {
            const CabEntry *e = CabGetEntry( a->cab, index );
            if ( !e ) return;
            d = e->modDate; t = e->modTime;
        }
        else if ( a->fmt == FMT_MSLZ )   /* the compressed file's own date */
        {
            const MslzEntry *e = MslzGetEntry( a->mslz, index );
            if ( !e ) return;
            d = e->modDate; t = e->modTime;
        }
        else
        {
            const ZipEntry *e = ZipGetEntry( a->zip, index );
            if ( !e ) return;
            d = e->modDate; t = e->modTime;
        }
        if ( d == 0 && t == 0 ) return;
        wsprintf( buf, "%04d-%02d-%02d %02d:%02d",
                  (int)( ( ( d >> 9 ) & 0x7F ) + 1980 ),
                  (int)( ( d >> 5 ) & 0x0F ),
                  (int)( d & 0x1F ),
                  (int)( ( t >> 11 ) & 0x1F ),
                  (int)( ( t >> 5 ) & 0x3F ) );
    }
}

/* DOS attribute bits (shared low byte of Win attrs and zip external attrs). */
static void FormatDosAttr( uint32_t attr, char *buf )
{
    char *p = buf;
    if ( attr & 0x10 ) *p++ = 'D';   /* directory */
    if ( attr & 0x01 ) *p++ = 'R';   /* read-only */
    if ( attr & 0x02 ) *p++ = 'H';   /* hidden    */
    if ( attr & 0x04 ) *p++ = 'S';   /* system    */
    if ( attr & 0x20 ) *p++ = 'A';   /* archive   */
    *p = '\0';
}

void ArcEntryAttr( ArcFile *a, int index, char *buf, int buflen )
{
    buf[0] = '\0';
    if ( !a || buflen < 8 ) return;

    if ( a->fmt == FMT_7Z )
    {
        const SzEntry *e = SzGetEntry( a->sz, index );
        if ( !e || !e->hasAttrib ) return;
        FormatDosAttr( e->attrib, buf );
    }
    else if ( a->fmt == FMT_RAR )
    {
        const RarEntry *e = RarGetEntry( a->rar, index );
        if ( !e ) return;
        FormatDosAttr( e->attrib, buf );
    }
    else if ( a->fmt == FMT_RAR5 )
    {
        const Rar5Entry *e = Rar5GetEntry( a->rar5, index );
        if ( !e ) return;
        FormatDosAttr( e->attrib, buf );
    }
    else if ( a->fmt == FMT_DISK )
    {
        const DiskEntry *e = DiskGetEntry( a->disk, index );
        if ( !e ) return;
        FormatDosAttr( e->attrib, buf );
    }
    else if ( a->fmt == FMT_CAB )
    {
        const CabEntry *e = CabGetEntry( a->cab, index );
        if ( !e ) return;
        FormatDosAttr( e->attrib, buf );
    }
    else if ( a->fmt == FMT_MSLZ )
        return;                     /* COMPRESS.EXE keeps no attributes */
    else
    {
        const ZipEntry *e = ZipGetEntry( a->zip, index );
        if ( !e ) return;
        FormatDosAttr( e->attrib, buf );
    }
}

/* Defined with ArcFsName at the end of this file. */
static int NamesNeed83( const char *destDir );
static int g_names83 = -1;             /* per-operation latch, -1 = undecided */
static int g_flatten = 0;              /* 1 = extract without folder names   */

void ArcSetFlattenPaths( int on ) { g_flatten = on ? 1 : 0; }
int  ArcFlattenPaths( void )      { return g_flatten; }

/*---- Overwrite confirmation (see ARCDEFS.H) ------------------------------- */
static ArcOverwriteFn g_owFn   = NULL;
static void          *g_owUser = NULL;
static int            g_owAll  = -1;   /* latched ARC_OW_*ALL, -1 = ask */

void ArcSetOverwritePrompt( ArcOverwriteFn fn, void *user )
{
    g_owFn   = fn;
    g_owUser = user;
    g_owAll  = -1;
}

/* Whether to write over a file that is there.  The answer is the prompt's,
 * when there is one - a read-only file is not asked about separately.  It is
 * the user's own copy and the user has already said yes to replacing it. */
static int OverwriteAnswer( const char *path )
{
    int ans;

    if ( g_owAll == ARC_OW_YESALL ) return 1;
    if ( g_owAll == ARC_OW_NOALL )  return 0;
    if ( !g_owFn ) return 1;               /* no prompt hook: old behaviour */

    ans = g_owFn( g_owUser, path );
    if ( ans == ARC_OW_YESALL ) { g_owAll = ans; return 1; }
    if ( ans == ARC_OW_NOALL )  { g_owAll = ans; return 0; }
    return ( ans == ARC_OW_YES );
}

int ArcWantWrite( const char *path )
{
    FILE *f;

    f = fopen( path, "rb" );
    if ( !f ) return 1;                    /* nothing there - just write   */
    fclose( f );

    if ( !OverwriteAnswer( path ) ) return 0;
    ClearFileAttr( path );                 /* or "wb" fails on R (and on
                                              H or S under Windows NT)     */
    return 1;
}

/* Defined with the rest of the short-name registry, far below: declared here
 * because the extract entry points are the only callers and they come first.
 * Watcom accepted the use without this (C89 implicit declaration, then a
 * clash it did not report at -w0); MSVC called it a redefinition, which is
 * the right answer. */
static void SnRelease( void );

int ArcExtractAll( ArcFile *a, const char *destDir,
                   SzProgress prog, void *user )
{
    int rc;

    g_owAll   = -1;                        /* new operation: forget "all"   */
    g_names83 = NamesNeed83( destDir );    /* and re-read the destination   */
    ArcResetNames();                       /* and start the ~N count over   */
    if ( !a || a->fmt == FMT_NONE ) return SZ_ERR_FORMAT;

    /* BEFORE anything is opened for writing.  See ArcMemCheck: refusing here
     * costs the user a message, whereas discovering it half way through costs
     * them a part-written output directory and a malloc failure to read. */
    rc = ArcMemCheck( a, NULL, NULL );
    if ( rc != SZ_OK ) return rc;

    if ( a->fmt == FMT_7Z )        rc = SzExtractAll( a->sz, destDir, prog, user );
    else if ( a->fmt == FMT_RAR )  rc = RarExtractAll( a->rar, destDir, prog, user );
    else if ( a->fmt == FMT_RAR5 ) rc = Rar5ExtractAll( a->rar5, destDir, prog, user );
    else if ( a->fmt == FMT_DISK ) rc = DiskExtractAll( a->disk, destDir, prog, user );
    else if ( a->fmt == FMT_CAB )  rc = CabExtractAll( a->cab, destDir, prog, user );
    else if ( a->fmt == FMT_MSLZ ) rc = MslzExtractAll( a->mslz, destDir, prog, user );
    else                           rc = ZipExtractAll( a->zip, destDir, prog, user );

    SnRelease();                           /* the names are decided: let go  */
    return rc;
}

int ArcExtractItems( ArcFile *a, const int *indices, int count,
                     const char *destDir, SzProgress prog, void *user )
{
    int rc;

    g_owAll   = -1;                        /* new operation: forget "all"   */
    g_names83 = NamesNeed83( destDir );    /* and re-read the destination   */
    ArcResetNames();                       /* and start the ~N count over   */
    if ( !a || a->fmt == FMT_NONE ) return SZ_ERR_FORMAT;

    rc = ArcMemCheck( a, NULL, NULL );
    if ( rc != SZ_OK ) return rc;

    if ( a->fmt == FMT_7Z )
        rc = SzExtractItems( a->sz, indices, count, destDir, prog, user );
    else if ( a->fmt == FMT_RAR )
        rc = RarExtractItems( a->rar, indices, count, destDir, prog, user );
    else if ( a->fmt == FMT_RAR5 )
        rc = Rar5ExtractItems( a->rar5, indices, count, destDir, prog, user );
    else if ( a->fmt == FMT_DISK )
        rc = DiskExtractItems( a->disk, indices, count, destDir, prog, user );
    else if ( a->fmt == FMT_CAB )
        rc = CabExtractItems( a->cab, indices, count, destDir, prog, user );
    else if ( a->fmt == FMT_MSLZ )
        rc = MslzExtractItems( a->mslz, indices, count, destDir, prog, user );
    else
        rc = ZipExtractItems( a->zip, indices, count, destDir, prog, user );

    SnRelease();                           /* the names are decided: let go  */
    return rc;
}

/* Test integrity: run each backend's extractor with destDir == NULL, which the
 * backends treat as "decode + CRC-check, write nothing." */
int ArcTestAll( ArcFile *a, SzProgress prog, void *user )
{
    int rc;

    if ( !a || a->fmt == FMT_NONE ) return SZ_ERR_FORMAT;

    /* Testing decodes exactly what extracting decodes, so it costs exactly
     * the same and is refused on exactly the same grounds.  Leaving Test out
     * would have been the worse kind of helpful: it would report an archive
     * as untestable-for-lack-of-memory only by failing inside the decoder. */
    rc = ArcMemCheck( a, NULL, NULL );
    if ( rc != SZ_OK ) return rc;

    if ( a->fmt == FMT_7Z )   return SzExtractAll( a->sz, NULL, prog, user );
    if ( a->fmt == FMT_RAR )  return RarExtractAll( a->rar, NULL, prog, user );
    if ( a->fmt == FMT_RAR5 ) return Rar5ExtractAll( a->rar5, NULL, prog, user );
    if ( a->fmt == FMT_DISK ) return DiskExtractAll( a->disk, NULL, prog, user );
    if ( a->fmt == FMT_CAB )  return CabExtractAll( a->cab, NULL, prog, user );
    if ( a->fmt == FMT_MSLZ ) return MslzExtractAll( a->mslz, NULL, prog, user );
    return ZipExtractAll( a->zip, NULL, prog, user );
}

/* See ARCFILE.H: only the formats WITHOUT a CRC per entry say anything. */
const char *ArcIntegrityNote( ArcFile *a )
{
    if ( !a ) return NULL;

    if ( a->fmt == FMT_CAB )
    {
        uint32_t checked, bare;

        CabChecksumCount( a->cab, &checked, &bare );
        if ( checked == 0 && bare == 0 )      /* nothing but empty files */
            return "Every file decoded.";
        if ( bare == 0 )
            return "Every file decoded and every data block's checksum "
                   "matched.  (A cabinet has no checksum per file, only "
                   "per block.)";
        if ( checked == 0 )
            return "Every file decoded, but this cabinet carries no "
                   "checksums, so damage that still decodes would not show.";
        return "Every file decoded, and every data block that carries a "
               "checksum matched it.  Some blocks carry none.";
    }

    if ( a->fmt == FMT_MSLZ )
        return MslzHasLength( a->mslz )
             ? "The file decoded to the length its header gives.  Files "
               "made by COMPRESS.EXE carry no checksum, so that is all "
               "that can be checked."
             : "The file decoded without error.  It carries no checksum, "
               "and its header gives no length to check against.";

    return NULL;
}

/* The archive's own comment, or NULL when it has none.  Only zip, RAR4 and a
 * KWAJ file (the free text COMPRESS -t puts in its header) have anywhere to
 * keep one: 7z, RAR5 and cabinets have no comment field at all, and a disk
 * image is a filesystem.  Those return NULL, which the front end reports as
 * "no comment" rather than "not supported" - from where the user is standing
 * they are the same thing. */
const char *ArcComment( ArcFile *a )
{
    if ( !a ) return NULL;
    if ( a->fmt == FMT_ZIP )  return ZipComment( a->zip );
    if ( a->fmt == FMT_RAR )  return RarComment( a->rar );
    if ( a->fmt == FMT_MSLZ ) return MslzComment( a->mslz );
    return NULL;
}

/* The comment with CRLF line endings - see the header for why the GUI ports
 * cannot use the raw bytes.  Lone CR, lone LF and CRLF all come out as CRLF;
 * swallowing the LF of an existing pair is what stops a comment that was
 * ALREADY correct from gaining a blank line between every line of it. */
uint32_t ArcCommentText( ArcFile *a, char *buf, uint32_t bufLen )
{
    const char *src = ArcComment( a );
    unsigned    need = 0, out = 0, i;

    if ( !src )
    {
        if ( buf && bufLen ) buf[0] = '\0';
        return 0;
    }

    for ( i = 0; src[i]; i++ )
    {
        char c = src[i];

        if ( c == '\r' || c == '\n' )
        {
            if ( c == '\r' && src[i + 1] == '\n' ) i++;   /* one ending, not two */
            need += 2;
            if ( buf && out + 2 < bufLen )
            { buf[out++] = '\r'; buf[out++] = '\n'; }
        }
        else
        {
            need += 1;
            if ( buf && out + 1 < bufLen ) buf[out++] = c;
        }
    }

    need += 1;                                    /* the terminator */
    if ( buf && bufLen ) buf[out] = '\0';
    return need;
}

/* Let go of the archive's files: ArcClose, and a delete before the new
 * archive takes the old one's place.  'a' is left empty (FMT_NONE) until
 * DelReopen fills it again. */
static void DropParts( ArcFile *a )
{
    if ( a->fmt == FMT_7Z )        SzClose( a->sz );
    else if ( a->fmt == FMT_RAR )  RarClose( a->rar );
    else if ( a->fmt == FMT_RAR5 ) Rar5Close( a->rar5 );
    else if ( a->fmt == FMT_DISK ) DiskClose( a->disk );
    else if ( a->fmt == FMT_CAB )  CabClose( a->cab );
    else if ( a->fmt == FMT_MSLZ ) MslzClose( a->mslz );
    else if ( a->fmt == FMT_ZIP )  ZipClose( a->zip );
    a->sz   = NULL;  a->zip = NULL;  a->rar  = NULL;  a->rar5 = NULL;
    a->disk = NULL;  a->cab = NULL;  a->mslz = NULL;
    a->fmt  = FMT_NONE;
}

void ArcClose( ArcFile *a )
{
    if ( !a ) return;
    DropParts( a );
    free( a );
}

const char *ArcErrorText( int code )
{
    return SzErrorText( code );      /* shared SZ_ERR_* table */
}

const char *ArcFormatName( ArcFile *a )
{
    int fmt = a ? a->fmt : 0;
    switch ( fmt )
    {
    case FMT_7Z:   return "7z";
    case FMT_ZIP:  return "Zip";
    case FMT_RAR:  return "RAR (2.x/3.x)";
    case FMT_RAR5: return "RAR5";
    case FMT_DISK: return DiskFsName( a->disk );   /* "FAT12" / "FAT16" */
    case FMT_CAB:  return "Cabinet";
    case FMT_MSLZ: return MslzFormatName( a->mslz );   /* "SZDD" / "KWAJ" */
    default:       return "?";
    }
}

int ArcVolumeCount( ArcFile *a )
{
    if ( !a ) return 1;
    switch ( a->fmt )
    {
    case FMT_7Z:   return SzVolumeCount( a->sz );
    case FMT_ZIP:  return ZipVolumeCount( a->zip );
    case FMT_RAR:  return RarVolumeCount( a->rar );
    case FMT_RAR5: return Rar5VolumeCount( a->rar5 );
    case FMT_CAB:  return CabVolumeCount( a->cab );
    default:       return 1;      /* a disk image is always one file, and so
                                   * is a COMPRESS.EXE file */
    }
}

const char *ArcNoRamHint( void )
{
    static char text[448];

    /* BOTH NUMBERS, whenever we have them.  "Not enough memory" on its own
     * sends someone looking for a fault that is not there; "needs 4,371 KB,
     * has 288 KB" tells them what to do about it, and tells us which of the
     * two figures is wrong if they come back and say it is nonsense.
     *
     * KB and not MB.  The old wording quoted ArcMemLimitMB, which on the
     * machines this message exists for reads "more than the 0 MB this machine
     * can spare" - true, useless, and it looks like a bug in the program
     * rather than a shortage on the machine.
     *
     * Worded for the shortage rather than for the dictionary: a big
     * dictionary is much the commonest way to get here, but a single huge
     * RAR entry or a mounted disk image can do it too, and telling someone
     * to shrink a dictionary that was never the problem wastes their time. */
    if ( g_needKB )
    {
        char needBuf[ NUM_FMT_MAX ], haveBuf[ NUM_FMT_MAX ];

        sprintf( text,
                 "Not enough memory for this archive.\n"
                 "It needs about %s KB in one block and this machine can "
                 "spare %s KB.\n"
                 "Close other programs, or unload what else is resident, and "
                 "try again.\n"
                 "Failing that, re-create the archive with a smaller "
                 "dictionary (in 7-Zip, the Dictionary size setting, or "
                 "simply a lower compression level; in WinRAR, -md).",
                 NumFmt( g_needKB, needBuf ), NumFmt( g_haveKB, haveBuf ) );
        return text;
    }

    /* No archive-specific figure: this NORAM came from somewhere that weighs
     * the BUDGET rather than one archive - the entry-count check, or a
     * backend refusing a declared size.  Quote the budget, and in KB when it
     * is too small to have whole megabytes. */
    {
        uint32_t budget = ArcMemLimitMB();
        char     b1[ NUM_FMT_MAX ], b2[ NUM_FMT_MAX ];

        if ( budget )
            sprintf( text,
                     "Not enough memory for this archive.\n"
                     "It needs more than the %s MB this machine can spare in "
                     "one block, usually because it was compressed with a "
                     "large dictionary.\n"
                     "Close other programs, or unload what else is resident, "
                     "and try again.\n"
                     "Failing that, re-create the archive with a dictionary "
                     "of %s MB or less (in 7-Zip, the Dictionary size "
                     "setting, or simply a lower compression level).",
                     NumFmt( budget, b1 ), NumFmt( budget, b2 ) );
        else
            sprintf( text,
                     "Not enough memory for this archive.\n"
                     "This machine can spare only %s KB in one block, which "
                     "is not enough to extract anything.\n"
                     "Close other programs, or unload what else is resident, "
                     "and try again.",
                     NumFmt( ArcMemLargest() / 1024, b1 ) );
    }
    return text;
}

/*---- "this machine cannot extract anything", in words --------------------- *
 * Shared rather than written out in each of the three front ends, for the
 * usual reason and one particular one: the two FIGURES in it have to be the
 * ones ArcMemStartupOk actually compared, and three copies of a sentence with
 * two numbers in it is three chances for one of them to be quoted from
 * somewhere else.
 *
 * It deliberately stops short of telling the user which command to run - that
 * differs per front end (the DOS build has XARC /MEM, the GUIs have Archive
 * Info), so whichever one is showing this appends its own sentence.
 *
 * Same static-buffer caveat as the hints above: good until the next call.
 *-------------------------------------------------------------------------- */
const char *ArcMemWarnText( void )
{
    static char text[384];
    uint32_t    haveKB = 0, needKB = 0;
    char        b1[ NUM_FMT_MAX ], b2[ NUM_FMT_MAX ];

    ArcMemStartupOk( &haveKB, &needKB );
    sprintf( text,
             "This machine has only %s KB of memory free in one block, and "
             "the smallest archive needs about %s KB.\n\n"
             "Archives can still be listed and browsed, but nothing can be "
             "extracted or tested until more memory is free.",
             NumFmt( haveKB, b1 ), NumFmt( needKB, b2 ) );
    return text;
}

const char *ArcMemFailHint( void )
{
    static char text[448];

    /* SZ_ERR_MEMORY is the OTHER shortage, and it needs different advice.
     * Here the archive asked for LESS than the budget and the system still
     * said no, so quoting the budget as a dictionary size to aim for would
     * be nonsense: a 64 MB dictionary that failed under a 200 MB budget is
     * not fixed by re-compressing to 200 MB. */
    sprintf( text,
             "Not enough memory for this archive.\n"
             "It asked for less than the %lu MB this program allows itself, "
             "and the system still could not provide it in one block.\n"
             "Close other programs and try again - the budget was measured "
             "when the program started and the machine may have less to give "
             "now than it did then.\n"
             "Failing that, re-create the archive with a smaller dictionary "
             "(in 7-Zip, the Dictionary size setting, or simply a lower "
             "compression level).",
             (unsigned long)ArcMemLimitMB() );
    return text;
}

const char *ArcUnsupportedHint( ArcFile *a )
{
    int fmt = a ? a->fmt : 0;
    switch ( fmt )
    {
    /* These list encryption among the things that DO work.  Saying otherwise
     * here does real harm: this text is what the user is shown when something
     * has already failed, so an out-of-date "not supported: encryption" reads
     * as the explanation for the failure and stops them looking further. */
    case FMT_7Z:
        return "Some entries use a feature this extractor does not support, "
               "and were skipped.  Everything else was extracted.\n"
               "Supported: LZMA, LZMA2, stored, the BCJ x86 and Delta filters, "
               "BCJ2, and AES-256 encryption (including encrypted headers).\n"
               "Not supported: other codecs (PPMd, BZip2, Deflate, ARM/other "
               "filters).";
    case FMT_RAR:
        return "This RAR entry uses a feature this extractor does not support.\n"
               "Supported: stored and \"Normal\" LZ compression for RAR2 and "
               "RAR3, including solid archives, and AES-128 encryption "
               "(including encrypted headers).\n"
               "Not supported: PPMd compression, compression filters, and "
               "RAR2 audio.";
    case FMT_RAR5:
        return "This is a RAR5 archive.\n"
               "Only stored (uncompressed) entries can be extracted, but those "
               "may be AES-256 encrypted, encrypted headers included.\n"
               "RAR5 compression is not supported.";
    case FMT_ZIP:
        return "This zip entry uses a method this extractor does not support.\n"
               "Supported: stored, Deflate, Implode (PKZIP 1.x method 6), "
               "ZipCrypto, and WinZip AES.\n"
               "Not supported: Deflate64, BZip2/LZMA/PPMd, Zip64, and true "
               "SPANNED zips (.z01/.z02/.zip, which number their disks).  A "
               "zip SPLIT by bytes into .zip.001/.002/... is supported.";
    case FMT_DISK:
        return "This disk image uses a feature this extractor does not support.\n"
               "Supported: raw FAT12 and FAT16 floppy/disk images with 8.3 and "
               "long file names.\n"
               "Not supported: FAT32, NTFS, other filesystems, and disk-image "
               "container formats other than a raw sector dump.";
    case FMT_CAB:
        return "Some files in this cabinet use a compression type this "
               "extractor does not support, and were skipped.  Everything "
               "else was extracted.\n"
               "Supported: stored, MSZIP, Quantum and LZX, cabinet sets "
               "(files that carry on from one .cab into the next), and "
               "cabinets inside self-extracting .exe files.\n"
               "Not supported: any other compression type.";
    case FMT_MSLZ:
        return "This file was packed by COMPRESS.EXE with a method this "
               "extractor does not support.\n"
               "Supported: SZDD files (COMPRESS -r, as on the MS-DOS and "
               "Windows 3.1 disks), and KWAJ files that are stored, XORed, "
               "or packed with LZSS, LZSS + Huffman or MSZIP.\n"
               "Not supported: any other KWAJ method.";
    default:
        return "This archive uses a feature, compression method, or encryption "
               "that this extractor does not support.";
    }
}

/*===========================================================================
 * Filesystem-safe output names (ArcFsName)
 *
 * Entry names come out of the archive and cannot be trusted to be legal - or
 * safe - filenames on the extraction target.  Every backend's output-path
 * builder passes the stored name through ArcFsName before appending it to the
 * destination folder, which
 *
 *   - normalises '/' to '\' and strips any leading separators;
 *   - drops "." components and rewrites ".." to "__", so a hostile name
 *     cannot climb out of the destination folder (a ':' is replaced too,
 *     which also disarms "C:..." drive prefixes);
 *   - replaces characters the filesystem cannot take (control characters
 *     and  " * : < > ? |  ) with '_', and trims the trailing dots/spaces
 *     FAT and NTFS refuse to store;
 *   - appends '_' to a base name that matches a DOS device (CON, PRN, AUX,
 *     NUL, CLOCK$, COM1-9, LPT1-9 - with or without an extension), which
 *     would otherwise open the device instead of a file;
 *   - and, when the target only understands 8.3 names, reduces every
 *     component to the upper-case 8.3 form the way DOS 7 does it (below).
 *
 *===========================================================================
 * The numeric tail (~1, ~2, ~3 ...)
 *
 * Plain truncation is what this used to do, and it quietly ate files: "Long
 * filename 1.txt" and "Long filename 2.txt" both truncate to LONGFILE.TXT, so
 * the second entry landed on top of the first and the only warning was an
 * overwrite prompt naming a file the user had never heard of.
 *
 * DOS 7 / VFAT solved this years ago and we now do the same thing:
 *
 *   - a component that ALREADY fits 8.3 keeps itself, only upper-cased.
 *     README.TXT stays README.TXT; it never grows a tail it did not need.
 *   - a component that has to give something up - length, a space, a second
 *     dot, a character FAT will not store - gets its base cut to make room
 *     for "~N", and N counts up from 1 until the name is free.  So the pair
 *     above becomes LONGFI~1.TXT and LONGFI~2.TXT.
 *
 * "Free" means free within ONE destination folder, for the length of ONE
 * extraction, which is what the two little hash tables below remember:
 *
 *   g_snMap   (parent folder + stored name) -> the short name it was given.
 *             A folder mentioned by four hundred entries is shortened once
 *             and every entry underneath agrees about where it went.
 *   g_snUsed  (parent folder + short name) -> taken.  What makes N count up.
 *
 * Both are cleared by ArcResetNames at the start of every extraction, which
 * is deliberate: extracting the same archive twice must produce the same
 * names both times, so that the second run recognises the first run's files
 * and asks about overwriting them rather than laying down a parallel set of
 * ~2s.  The tables are only built on the 8.3 path, so long-name targets pay
 * nothing for any of this.
 *
 * Two things this does not do, both matching DOS rather than fighting it: a
 * stored name that IS already an 8.3 name can still collide with another
 * entry's tail (an archive holding both "LONGFI~1.TXT" and "Long filename
 * 1.txt"), which lands in the overwrite prompt as before; and extracting a
 * marked subset numbers only what it extracts, so a subset's names need not
 * match the same entries' names in a whole-archive extraction.
 *===========================================================================*/

#ifdef __OS2__
/* OS2PLAT.C: 1 when the drive holding 'path' (the current drive when path is
 * NULL or relative) carries an 8.3-only filesystem (FAT); 0 for HPFS and
 * other long-name filesystems. */
extern int Os2NamesNeed83( const char *path );
#endif

#ifdef __PMDOS__
/* PMDOSPLT.C: 1 when the volume holding 'path' (the current drive when path
 * is NULL or relative) takes 8.3 names only - the kernel's long-name calls
 * are switched off (LFN=OFF in CONFIG.SYS), or 71A0h says the volume's
 * longest name is twelve characters; 0 when it takes long names. */
extern int PmNamesNeed83( const char *path );
#endif

#if defined(_WIN32)
/*---- Ask the destination VOLUME, not the operating system ----------------- *
 * GetVolumeInformation reports the longest component name a volume will
 * store: 255 on NTFS and on a VFAT drive, 12 on plain FAT.  That is the
 * question actually being asked, and it is not the same question as "which
 * Windows is this".  A Win32s machine reached an HPFS or NTFS share over the
 * network can hold long names perfectly well, and deciding from GetVersion
 * threw them away; an NT machine extracting onto a FAT floppy cannot, and
 * deciding from GetVersion would have written names it could not store.
 *
 * Called through GetProcAddress rather than imported.  A static import of a
 * function Win32s might not export would stop the program LOADING on the
 * systems that lack it, which is exactly the platform this has to keep
 * working on (the same lesson as GetScrollInfo, in BUILD-NOTES.txt).
 *
 * Returns 1 for 8.3-only, 0 for long names, and -1 for "could not tell" so
 * the caller can fall back.
 *-------------------------------------------------------------------------- */
typedef BOOL (WINAPI *ArcPfnGetVolInfo)( LPCSTR, LPSTR, DWORD, LPDWORD,
                                         LPDWORD, LPDWORD, LPSTR, DWORD );

static int Win32VolumeNeeds83( const char *destDir )
{
    char             root[MAX_PATH];
    const char      *rootArg = NULL;
    DWORD            serial = 0, maxComp = 0, flags = 0;
    HMODULE          k32;
    ArcPfnGetVolInfo pGetVolInfo;
    UINT             oldMode;
    BOOL             ok;

    k32 = GetModuleHandle( "KERNEL32.DLL" );
    if ( !k32 ) return -1;
    pGetVolInfo = (ArcPfnGetVolInfo)GetProcAddress( k32, "GetVolumeInformationA" );
    if ( !pGetVolInfo )      /* an ANSI-only Win32s may export the bare name */
        pGetVolInfo = (ArcPfnGetVolInfo)GetProcAddress( k32, "GetVolumeInformation" );
    if ( !pGetVolInfo ) return -1;

    /* GetVolumeInformation wants a volume ROOT, or NULL for the current
     * drive - which is the right answer for a relative destination. */
    if ( destDir && destDir[0] && destDir[1] == ':' )
    {
        root[0] = destDir[0];
        root[1] = ':';
        root[2] = '\\';
        root[3] = '\0';
        rootArg = root;
    }
    else if ( destDir && destDir[0] == '\\' && destDir[1] == '\\' )
    {
        /* "\\server\share\..." - keep everything up to and including the
         * separator after the share name. */
        int i, seps = 0;
        for ( i = 2; destDir[i] && i < MAX_PATH - 2; i++ )
        {
            root[i] = destDir[i];
            if ( destDir[i] == '\\' && ++seps == 2 ) { i++; break; }
        }
        if ( seps < 2 ) { root[i] = '\\'; i++; }   /* "\\server\share" bare */
        root[0] = root[1] = '\\';
        root[i] = '\0';
        rootArg = root;
    }

    /* A destination on a drive with no disk in it would otherwise raise the
     * system's "drive not ready" box from inside a backend. */
    oldMode = SetErrorMode( SEM_FAILCRITICALERRORS );
    ok = pGetVolInfo( (LPCSTR)rootArg, NULL, 0, &serial, &maxComp, &flags,
                      NULL, 0 );
    SetErrorMode( oldMode );

    if ( !ok || maxComp == 0 ) return -1;
    return ( maxComp <= 12 );
}
#endif /* _WIN32 */

/* True when extracted names must fit the FAT 8.3 form, decided from the
 * extraction's destination:
 *   - DOS build: always (real-mode FAT; the LFN INT 21h/71h API is a
 *     Windows 95 service and is not there under plain DOS).
 *   - Win32 build: whatever the destination VOLUME says it can store
 *     (Win32VolumeNeeds83 above).  Only if the volume will not answer does
 *     it fall back to the old rule of thumb - GetVersion with the high bit
 *     set and a major version of 3 is Win32s, and a Win32s machine is on
 *     FAT far more often than not.
 *   - OS/2 build: whatever the destination drive's filesystem is
 *     (DosQueryFSAttach via Os2NamesNeed83): FAT is 8.3, HPFS and JFS and
 *     everything else take long names.
 *   - PM-DOS build: the kernel answers the 71h long-name calls itself, so
 *     it is whatever the destination volume says through them
 *     (PmNamesNeed83), and 8.3 when they have been switched off.
 * ArcExtractAll / ArcExtractItems latch the answer per operation in
 * g_names83; ArcFsName probes the current drive if somehow asked outside
 * one. */
static int NamesNeed83( const char *destDir )
{
#if defined(_WIN32)
    DWORD v;
    int   probed = Win32VolumeNeeds83( destDir );

    if ( probed >= 0 ) return probed;
    v = GetVersion();
    return ( ( v & 0x80000000UL ) != 0 && ( v & 0xFFUL ) == 3 );
#elif defined(__OS2__)
    return Os2NamesNeed83( destDir );
#elif defined(__PMDOS__)
    return PmNamesNeed83( destDir );
#else
    (void)destDir;
    return 1;
#endif
}

/* Characters FAT accepts inside an 8.3 name (input already upper-cased). */
static int Fs83Valid( int c )
{
    if ( c >= 'A' && c <= 'Z' ) return 1;
    if ( c >= '0' && c <= '9' ) return 1;
    if ( c >= 0x80 ) return 1;                   /* code-page characters */
    return c != 0 && strchr( "!#$%&'()-@^_`{}~", c ) != NULL;
}

/* If the part of 'comp' before the extension names a DOS device, append '_'
 * to it: "CON" -> "CON_", "con.txt" -> "con_.txt".  DOS resolves device
 * names BEFORE extensions, so "CON.TXT" is still the console. */
static void GuardDevice( char *comp )
{
    static const char *dev[] = { "CON", "PRN", "AUX", "NUL", "CLOCK$", 0 };
    char up[8];
    int  i, n, match = 0;

    for ( n = 0; n < 7 && comp[n] && comp[n] != '.'; n++ )
    {
        char c = comp[n];
        if ( c >= 'a' && c <= 'z' ) c = (char)( c - 'a' + 'A' );
        up[n] = c;
    }
    if ( comp[n] && comp[n] != '.' ) return;     /* base > 7 chars: safe */
    up[n] = '\0';

    for ( i = 0; dev[i]; i++ )
        if ( !strcmp( up, dev[i] ) ) match = 1;
    if ( !match && n == 4 && up[3] >= '1' && up[3] <= '9' &&
         ( !memcmp( up, "COM", 3 ) || !memcmp( up, "LPT", 3 ) ) )
        match = 1;
    if ( !match ) return;

    memmove( comp + n + 1, comp + n, strlen( comp + n ) + 1 );
    comp[n] = '_';
}

/* Long-name target: substitute forbidden characters, trim the trailing dots
 * and spaces the filesystem will not store.  In place; may shrink. */
static void CleanLong( char *comp )
{
    int r, w = 0;

    for ( r = 0; comp[r]; r++ )
    {
        int c = (unsigned char)comp[r];
        if ( c < 0x20 || strchr( "\"*:<>?|", c ) ) c = '_';
        comp[w++] = (char)c;
    }
    while ( w > 0 && ( comp[w-1] == '.' || comp[w-1] == ' ' ) ) w--;
    comp[w] = '\0';
    GuardDevice( comp );
}

/* 8.3 target: split into the upper-case base and extension DOS would use.
 * The text after the LAST dot becomes the extension; spaces and other dots
 * are dropped; anything else FAT cannot take becomes '_'.  'base' takes at
 * least 9 bytes and 'ext' at least 4.
 *
 * Returns 1 when nothing had to be given up - the stored name already WAS an
 * 8.3 name and only its case changed - and 0 when characters were dropped,
 * substituted, or truncated away.  That 0 is what earns the name a numeric
 * tail; a name that survives intact never gets one.
 *
 * 'wantExt' 0 means there is no such thing as an extension in this name: no
 * dot is looked for, and every character that survives goes into the base.
 * That is how a FOLDER is shortened - see ArcFsName in ARCDEFS.H.  The dots
 * are still dropped and still cost the name its exactness, which is right:
 * the name did lose something. */
static int Clean83( const char *comp, char *base, char *ext, int wantExt )
{
    int bi = 0, xi = 0, i, dot = -1, exact = 1;

    if ( wantExt )
        for ( i = 0; comp[i]; i++ )
            if ( comp[i] == '.' ) dot = i;
    if ( dot == 0 ) dot = -1;          /* ".profile": the whole name is the base */

    for ( i = 0; comp[i]; i++ )
    {
        int   c     = (unsigned char)comp[i];
        int   isExt = ( dot >= 0 && i > dot );
        char *out   = isExt ? ext  : base;
        int  *n     = isExt ? &xi  : &bi;
        int   max   = isExt ? 3    : 8;

        if ( i == dot ) continue;
        if ( c == ' ' || c == '.' ) { exact = 0; continue; }
        if ( c >= 'a' && c <= 'z' ) c = c - 'a' + 'A';
        if ( !Fs83Valid( c ) ) { c = '_'; exact = 0; }
        if ( *n < max ) out[(*n)++] = (char)c;
        else            exact = 0;                     /* did not fit 8 or 3 */
    }
    base[bi] = '\0';
    ext[xi]  = '\0';

    /* "name." renders as NAME, which is a perfectly good 8.3 name but is not
     * the SAME name - a trailing dot is one of the things FAT will not store.
     * Left unsaid, "name." and "name" in one folder would both come out NAME
     * and the second would land on the first. */
    if ( dot >= 0 && comp[dot + 1] == '\0' ) exact = 0;

    if ( bi == 0 && xi > 0 )           /* nothing survived before the dot */
    {
        lstrcpy( base, ext );
        ext[0] = '\0';
        exact  = 0;
    }
    if ( base[0] == '\0' )
    {
        base[0] = '_';
        base[1] = '\0';
        exact   = 0;
    }
    return exact;
}

/* base + ext -> "BASE.EXT" (or just "BASE"). */
static void Join83( char *comp, const char *base, const char *ext )
{
    lstrcpy( comp, base );
    if ( ext[0] )
    {
        lstrcat( comp, "." );
        lstrcat( comp, ext );
    }
}

/* "LONGFI~2.TXT": the base cut back far enough to make room for the tail, so
 * the whole name still fits in eight characters however long N grows. */
static void Tail83( char *comp, const char *base, const char *ext, int n )
{
    char num[10];
    int  room, i;

    sprintf( num, "~%d", n );
    room = 8 - (int)strlen( num );
    if ( room < 1 ) room = 1;

    for ( i = 0; i < room && base[i]; i++ ) comp[i] = base[i];
    comp[i] = '\0';
    lstrcat( comp, num );
    if ( ext[0] )
    {
        lstrcat( comp, "." );
        lstrcat( comp, ext );
    }
}

/*---- The per-extraction short-name registry (see the block comment above) -- */

#define SN_BUCKETS 1024                /* power of two: SnHash masks with it */

typedef struct SnNode {
    struct SnNode *next;
    char          *key;
    char          *val;
} SnNode;

/* g_snMap is the fast path and g_snUsed is the authority.  g_snUsed records
 * which STORED name each short name was handed to, not merely that it is
 * taken, so a component whose memo failed to allocate still recognises its
 * own name on the second look instead of counting past it - which would put
 * half of a folder's files in FOLDER~1 and half in FOLDER~2. */
static SnNode *g_snMap[SN_BUCKETS];    /* (parent, stored name) -> short name */
static SnNode *g_snUsed[SN_BUCKETS];   /* (parent, short name)  -> stored name*/

/* Where the ~N count of each (parent, base, extension) has got to: the last N
 * handed out, as decimal text, so that the next long name with the same base
 * starts counting there instead of at 1 - a folder of IMG_2026...JPG names
 * was n*n/2 tries.  Only used while g_snNumOk says every name handed out so
 * far is in both tables above; see SnNumber. */
static SnNode *g_snNext[SN_BUCKETS];   /* (parent, BASE \x02 EXT) -> last N   */
static int     g_snNumOk = 1;

static int SnUpper( int c )
{
    return ( c >= 'a' && c <= 'z' ) ? c - 'a' + 'A' : c;
}

/* "PARENT\PATH" + a separator FAT cannot contain + "NAME", upper-cased,
 * which is what makes the lookup per-folder and case-blind the way FAT is. */
static void SnKey( char *key, int keySize, const char *parent, const char *name )
{
    int i = 0;

    while ( parent && parent[i] && i < keySize - 3 )
    {
        key[i] = (char)SnUpper( (unsigned char)parent[i] );
        i++;
    }
    key[i++] = '\x01';
    for ( ; *name && i < keySize - 1; name++ )
        key[i++] = (char)SnUpper( (unsigned char)*name );
    key[i] = '\0';
}

static unsigned SnHash( const char *s )
{
    unsigned h = 5381;
    while ( *s ) h = h * 33u + (unsigned char)*s++;
    return h & ( SN_BUCKETS - 1 );
}

static SnNode *SnFind( SnNode **tab, const char *key )
{
    SnNode *n;
    for ( n = tab[SnHash( key )]; n; n = n->next )
        if ( strcmp( n->key, key ) == 0 ) return n;
    return NULL;
}

/* Best effort: a failed allocation costs the memory of the decision, not the
 * extraction - the worst that happens is a name gets decided twice.  0 when
 * the allocation failed. */
static int SnAdd( SnNode **tab, const char *key, const char *val )
{
    unsigned h = SnHash( key );
    SnNode  *n = (SnNode *)malloc( sizeof( SnNode ) );

    if ( !n ) return 0;
    n->key = (char *)malloc( strlen( key ) + 1 );
    n->val = val ? (char *)malloc( strlen( val ) + 1 ) : NULL;
    if ( !n->key || ( val && !n->val ) )
    {
        free( n->key );
        free( n->val );
        free( n );
        return 0;
    }
    strcpy( n->key, key );
    if ( val ) strcpy( n->val, val );
    n->next = tab[h];
    tab[h]  = n;
    return 1;
}

static void SnClear( SnNode **tab )
{
    int i;
    for ( i = 0; i < SN_BUCKETS; i++ )
    {
        SnNode *n = tab[i];
        while ( n )
        {
            SnNode *next = n->next;
            free( n->key );
            free( n->val );
            free( n );
            n = next;
        }
        tab[i] = NULL;
    }
}

/* The verdict on the name ArcFsName was last given.  g_snAbort is separate and
 * STICKY: once the user cancels, every later name reports ABORT without the
 * prompt going up again, so a backend unwinding a solid folder entry by entry
 * does not ask four hundred more times on the way out. */
static int g_nameVerdict = ARC_NAME_OK;
static int g_snAbort     = 0;

/* The folder ArcMakeDirs last made sure of: files that land in the folder
 * the one before landed in cost no _mkdir.  ArcResetNames clears it at the
 * start of each extraction, the only time a folder could have gone. */
static char g_dirDone[SZ_MAX_NAME * 4];

int ArcNameVerdict( void )
{
    return g_snAbort ? ARC_NAME_ABORT : g_nameVerdict;
}

void ArcResetNames( void )
{
    SnClear( g_snMap );
    SnClear( g_snUsed );
    SnClear( g_snNext );
    g_snNumOk     = 1;
    g_nameVerdict = ARC_NAME_OK;
    g_snAbort     = 0;
    g_dirDone[0]  = '\0';
}

/* Give the registry's memory back the moment the extraction that needed it has
 * FINISHED.  It has to live for the whole of one extraction - it is what makes
 * the ~N count agree across every entry of a folder - so this is the earliest
 * it can go.  ArcResetNames at the start of the NEXT extraction used to be the
 * only thing freeing it, which left a four-hundred-file extraction's worth of
 * nodes on the heap until the user happened to extract something else: the
 * "it does not give the memory back after loading an archive" report.
 *
 * The VERDICT FLAGS are deliberately left alone.  Callers read them after the
 * extraction returns, and clearing the abort here would throw away the one
 * fact they are asking for. */
static void SnRelease( void )
{
    SnClear( g_snMap );
    SnClear( g_snUsed );
    SnClear( g_snNext );
    g_snNumOk = 1;
}

/* The 8.3 name one stored component gets inside one destination folder.
 *   parent - the already-shortened path of the folders above it, "" at the
 *            top of the destination;
 *   orig   - the component exactly as the archive stored it;
 *   comp   - receives the name to create (at least 14 bytes).
 * Asking twice for the same component in the same folder gives the same
 * answer both times, which is what keeps a folder's hundred entries agreeing
 * about where the folder went. */
static int SnSameName( const char *a, const char *b )
{
    while ( *a && *b )
    {
        if ( SnUpper( (unsigned char)*a ) != SnUpper( (unsigned char)*b ) )
            return 0;
        a++; b++;
    }
    return *a == *b;
}

/*---- Letting the user name it instead ------------------------------------- *
 * With no prompt installed nothing below changes: a name that will not fit
 * 8.3 gets the ~N tail and the extraction never stops.  That stays the
 * default, because it is the only behaviour that can run unattended.
 *
 * A front end that installs one is asked ONCE per (folder, stored name) -
 * the memo table above sees to that, so a folder mentioned by four hundred
 * entries is still one question - and only for names that actually have to
 * lose something.  A name that already fits 8.3 is never worth asking about.
 *
 * Whatever comes back is run through Clean83 like any other name: the user
 * is choosing between legal names, not being handed the ability to write
 * "my file.txt" onto a FAT volume.  If their choice is already taken by a
 * DIFFERENT stored name, it gets the ~N treatment on top - the alternative
 * is letting one entry silently land on another, which is the bug the tail
 * exists to prevent.
 *-------------------------------------------------------------------------- */
static ArcShortNamePrompt g_snAsk     = 0;
static void              *g_snAskUser = 0;

void ArcSetShortNamePrompt( ArcShortNamePrompt fn, void *user )
{
    g_snAsk     = fn;
    g_snAskUser = user;
}

/* Is 'comp' free in 'parent', or already ours?  The one question the
 * numbering loop and the user's answer both have to pass. */
static int SnNameFree( const char *parent, const char *comp, const char *orig )
{
    char    key[SZ_MAX_NAME * 2 + 8];
    SnNode *hit;

    SnKey( key, sizeof( key ), parent, comp );
    hit = SnFind( g_snUsed, key );
    return ( !hit || SnSameName( hit->val, orig ) );
}

/* The ~N tail runs from ~1 to ~999999. */
#define SN_TAIL_LIMIT 1000000

/* The key g_snNext keeps a (parent, base, extension) under. */
static void SnNextKey( char *key, int keySize, const char *parent,
                       const char *base, const char *ext )
{
    char name[16];                      /* 8 + the \x02 + 3 + the NUL */

    lstrcpy( name, base );
    lstrcat( name, "\x02" );
    lstrcat( name, ext );
    SnKey( key, keySize, parent, name );
}

/* Number 'base' and 'ext' with the first ~N that is free in 'parent' or
 * already belongs to 'orig', into 'comp'.  Returns N, or 0 when all of them
 * are taken - 'comp' then holds the last one tried, as it always has.
 *
 * Counting starts after the last N handed out for the same base and
 * extension.  Every N up to that one was taken when it was passed or handed
 * out then, and a name handed out stays in g_snUsed until the extraction
 * ends, so those are still taken; the first free N is the one counting from
 * 1 finds.  That holds only while every name handed out is in g_snUsed and
 * every stored name that got one is in g_snMap (a stored name not in g_snMap
 * would count again from 1 and find its own name free) - g_snNumOk says so,
 * and a failed allocation clears it for the rest of the extraction. */
static int SnNumber( const char *parent, const char *orig, char *comp,
                     const char *base, const char *ext )
{
    char    key[SZ_MAX_NAME * 2 + 8];
    SnNode *hit;
    long    start = 1;
    int     n;

    if ( g_snNumOk )
    {
        SnNextKey( key, sizeof( key ), parent, base, ext );
        hit = SnFind( g_snNext, key );
        if ( hit ) start = atol( hit->val ) + 1;
    }
    if ( start >= SN_TAIL_LIMIT )
    {
        Tail83( comp, base, ext, SN_TAIL_LIMIT - 1 );
        return 0;
    }
    for ( n = (int)start; n < SN_TAIL_LIMIT; n++ )
    {
        Tail83( comp, base, ext, n );
        if ( SnNameFree( parent, comp, orig ) ) return n;
    }
    return 0;
}

/* After N of 'base' and 'ext' was handed out: start there next time.  A
 * failed allocation leaves the old start, which is still a right one. */
static void SnNextSet( const char *parent, const char *base, const char *ext,
                       int n )
{
    char    key[SZ_MAX_NAME * 2 + 8];
    char    num[12];
    SnNode *hit;

    sprintf( num, "%d", n );
    SnNextKey( key, sizeof( key ), parent, base, ext );
    hit = SnFind( g_snNext, key );
    if ( !hit )
    {
        SnAdd( g_snNext, key, num );
    }
    else
    {
        char *text = (char *)malloc( strlen( num ) + 1 );

        if ( text )
        {
            strcpy( text, num );
            free( hit->val );
            hit->val = text;
        }
    }
}

static void Resolve83( const char *parent, const char *orig, char *comp,
                       int isDir )
{
    char    base[10], ext[4];
    char    key[SZ_MAX_NAME * 2 + 8];
    char    numBase[10], numExt[4];     /* what comp was numbered from */
    SnNode *hit;
    int     n, numN = 0;

    SnKey( key, sizeof( key ), parent, orig );
    hit = SnFind( g_snMap, key );
    if ( hit ) { lstrcpy( comp, hit->val ); return; }

    if ( Clean83( orig, base, ext, 1 ) )
    {
        Join83( comp, base, ext );      /* already an 8.3 name: leave it alone */
        GuardDevice( comp );
    }
    else
    {
        /* It has to be shortened, and for a FOLDER that means the extension
         * goes: the dots in "...(3.5-720k)(5.25-360k)" are disk capacities,
         * and three characters of one presented as a file type is worse than
         * no extension at all.  Re-clean with no extension so the whole name
         * competes for the eight characters there are.  Only reached when the
         * name did not already fit, so DATA.OLD is never touched. */
        if ( isDir ) Clean83( orig, base, ext, 0 );

        /* Count up until the name is either free or already ours.  "Already
         * ours" is what makes this safe to re-run for a component we have met
         * before but could not afford to memo. */
        n = SnNumber( parent, orig, comp, base, ext );
        if ( n > 0 )
        {
            lstrcpy( numBase, base );
            lstrcpy( numExt, ext );
            numN = n;
        }

        /* The auto-renamed name is now the SUGGESTION.  Ask, and if the user
         * offers something else, legalise it and make room for it. */
        if ( g_snAsk && !g_snAbort )
        {
            char chosen[16];
            int  said;

            lstrcpyn( chosen, comp, sizeof( chosen ) );
            said = g_snAsk( g_snAskUser, parent, orig, chosen, sizeof( chosen ) );

            if ( said == ARC_SN_ABORT )
            {
                g_snAbort = 1;
                return;                 /* nothing memoed: the run is over */
            }
            if ( said == ARC_SN_SKIP )
            {
                g_nameVerdict = ARC_NAME_SKIP;
                return;                 /* likewise - do not reserve a name */
            }
            if ( said == ARC_SN_USE && chosen[0] )
            {
                char ubase[10], uext[4], cand[16];

                /* A name the USER typed keeps its extension whatever it names:
                 * they typed the dot on purpose.  The folder rule above is
                 * about what to discard when a name is cut down automatically,
                 * and nothing here is automatic. */
                Clean83( chosen, ubase, uext, 1 );
                Join83( cand, ubase, uext );
                GuardDevice( cand );

                if ( SnNameFree( parent, cand, orig ) )
                {
                    if ( strcmp( cand, comp ) != 0 )
                    {
                        numN = 0;       /* not the numbered suggestion */
                    }
                    lstrcpy( comp, cand );
                }
                else
                {
                    numN = 0;
                    n = SnNumber( parent, orig, comp, ubase, uext );
                    if ( n > 0 )
                    {
                        lstrcpy( numBase, ubase );
                        lstrcpy( numExt, uext );
                        numN = n;
                    }
                }
            }
        }
    }

    SnKey( key, sizeof( key ), parent, comp );
    if ( !SnFind( g_snUsed, key ) && !SnAdd( g_snUsed, key, orig ) )
    {
        g_snNumOk = 0;
    }
    SnKey( key, sizeof( key ), parent, orig );
    if ( !SnAdd( g_snMap, key, comp ) )
    {
        g_snNumOk = 0;
    }
    if ( numN > 0 && g_snNumOk )
    {
        SnNextSet( parent, numBase, numExt, numN );
    }
}

void ArcFsName( char *dst, int dstSize, const char *name, int isDir )
{
    char        orig[SZ_MAX_NAME + 2];
    char        comp[SZ_MAX_NAME + 2];   /* +2: GuardDevice may grow it by one */
    const char *s  = name;
    int         di = 0, ci, e83;
    int         real = 0;        /* components that were more than "." */
    int         compIsDir;       /* this component, not the whole entry     */

    if ( dstSize <= 0 ) return;
    g_nameVerdict = ARC_NAME_OK;
    if ( g_snAbort ) { dst[0] = '\0'; return; }

    /* WITH PATHS OFF, A DIRECTORY ENTRY HAS NOTHING TO CONTRIBUTE.  Its whole
     * purpose is to create a folder, and "extract without pathnames" means no
     * folders are created - so it is skipped here rather than renamed.  It used
     * to fall through and be treated like any other name, which asked the user
     * to name a folder that was then never created. */
    if ( g_flatten && isDir )
    { dst[0] = '\0'; g_nameVerdict = ARC_NAME_SKIP; return; }
    if ( g_names83 < 0 )
        g_names83 = NamesNeed83( NULL );
    e83 = g_names83;
    while ( s && *s )
    {
        while ( *s == '\\' || *s == '/' ) s++;
        ci = 0;
        while ( *s && *s != '\\' && *s != '/' )
        {
            if ( ci < SZ_MAX_NAME ) orig[ci++] = *s;
            s++;
        }
        orig[ci] = '\0';
        if ( ci == 0 ) break;

        /* Anything with a path component after it is a folder whatever the
         * entry as a whole is; only the last one has to be taken on trust
         * from the caller.  Trailing separators are skipped first, so
         * "FOLDER/" is the last component and not an empty one after it. */
        {
            const char *look = s;
            while ( *look == '\\' || *look == '/' ) look++;
            compIsDir = ( *look != '\0' ) ? 1 : isDir;
        }

        /* "Extract without paths": every component lands at the top of the
         * destination, so the one before it is dropped instead of kept as a
         * parent.  Done here rather than to the finished path, because the
         * numbering below has to see the folder the file is REALLY going
         * into: two "readme.txt" from two archive folders collide once they
         * are flattened, and have to be numbered apart.
         *
         * A FOLDER COMPONENT IS DROPPED BEFORE IT CAN BE NAMED.  It is not
         * going to exist, so shortening it is pointless and PROMPTING for it
         * is worse than pointless: the user was asked to name a folder that
         * was never created, and answering Skip or Cancel took the file - or
         * the whole extraction - with it.  Only the last component of the name
         * survives flattening, so only the last one is worth a question. */
        if ( g_flatten )
        {
            if ( compIsDir ) continue;
            di = 0;
        }

        if ( orig[0] == '.' && orig[1] == '\0' )
            continue;                           /* "." drops out entirely */
        ++real;
        if ( orig[0] == '.' && orig[1] == '.' && orig[2] == '\0' )
        {
            comp[0] = comp[1] = '_';            /* cannot climb out of dest */
            comp[2] = '\0';
        }
        else if ( e83 )
        {
            dst[di] = '\0';                     /* the parent, for the registry */
            Resolve83( dst, orig, comp, compIsDir );
            if ( g_snAbort || g_nameVerdict == ARC_NAME_SKIP )
            {
                dst[0] = '\0';                  /* caller checks the verdict */
                return;
            }
        }
        else
        {
            lstrcpy( comp, orig );
            CleanLong( comp );
        }
        if ( comp[0] == '\0' ) continue;

        if ( di > 0 && di < dstSize - 1 ) dst[di++] = '\\';
        for ( ci = 0; comp[ci] && di < dstSize - 1; ci++ )
            dst[di++] = comp[ci];
    }

    /* Nothing left.  Two different reasons, and they need opposite answers:
     *
     *   every component was "."  - the entry names the destination itself
     *     ("." is the whole of it).  There is nothing to create, and the "_"
     *     this used to fall back on produced a stray directory called _ in
     *     every extraction of a Unix-made archive.  Say SKIP.
     *
     *   there were real components and they all vanished - the name was made
     *     entirely of characters the filesystem forbids.  That IS an entry;
     *     dropping it silently would lose data, so it keeps the "_" and the
     *     collision numbering sorts out the second one. */
    if ( di == 0 )
    {
        if ( !real ) g_nameVerdict = ARC_NAME_SKIP;
        else if ( dstSize > 1 ) dst[di++] = '_';
    }
    dst[di] = '\0';
}

/*---- Output paths, for every back end (see ARCDEFS.H) --------------------- */
/* Little-endian writers (ARCDEFS.H). */
void ArcPut16( uint8_t *p, uint32_t v )
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)( v >> 8 );
}

void ArcPut32( uint8_t *p, uint32_t v )
{
    ArcPut16( p, v );
    ArcPut16( p + 2, v >> 16 );
}

void ArcMakeDirs( const char *path, int includeLast )
{
    char  buf[SZ_MAX_NAME * 4];
    char *scan;
    char *cut;

    lstrcpyn( buf, path, sizeof( buf ) );
    if ( !includeLast )
    {
        cut = strrchr( buf, '\\' );
        if ( !cut ) return;
        *cut = '\0';
    }
    if ( buf[0] && strcmp( buf, g_dirDone ) == 0 ) return;
    scan = buf;
    if ( scan[0] && scan[1] == ':' ) scan += 2;     /* skip the drive */
    if ( *scan == '\\' ) scan++;                    /* and the root   */
    if ( !includeLast && !*scan ) return;           /* a file in the root */
    for ( ; *scan; scan++ )
    {
        if ( *scan == '\\' )
        {
            *scan = '\0';
            _mkdir( buf );
            *scan = '\\';
        }
    }
    _mkdir( buf );
    lstrcpyn( g_dirDone, buf, sizeof( g_dirDone ) );
}

void ArcBuildOut( char *dst, int dstSize,
                  const char *destDir, const char *name, int isDir )
{
    char        fsname[SZ_MAX_NAME];
    const char *src = fsname;
    int         len = 0;

    ArcFsName( fsname, sizeof( fsname ), name, isDir );
    /* Join with EXACTLY one separator.  The root of a drive is spelt "C:\"
     * (or "C:/"), and pasting another backslash on made "C:\\FILE.TXT",
     * which INT 21h will not open: extracting to the root of a drive failed
     * while every subfolder worked. */
    if ( destDir && destDir[0] )
    {
        while ( destDir[len] && len < dstSize - 2 )
        {
            dst[len] = destDir[len];
            len++;
        }
        if ( len > 0 && dst[len - 1] != '\\' && dst[len - 1] != '/' )
        {
            dst[len++] = '\\';
        }
    }
    while ( *src && len < dstSize - 1 ) dst[len++] = *src++;
    dst[len] = '\0';
}

/* A name beside 'target' that no file has yet: the folder part of target,
 * then the four letters of prefix and a number, ".TMP".  Beside it, so a
 * rename stays on one drive.  0 when all 10,000 are taken: the last one
 * tried is somebody's file, and it is not handed back to be written over. */
int ArcTempBeside( const char *target, const char *prefix, char *dst, int size )
{
    const char *leaf = target;
    const char *scan;
    int         dirLen, i;

    for ( scan = target; *scan; scan++ )
    {
        if ( *scan == '\\' || *scan == '/' || *scan == ':' ) leaf = scan + 1;
    }
    dirLen = (int)( leaf - target );
    if ( dirLen > size - 13 ) dirLen = size - 13;
    if ( dirLen < 0 ) return 0;
    for ( i = 0; i < 10000; i++ )
    {
        FILE *probe;

        memcpy( dst, target, (size_t)dirLen );
        sprintf( dst + dirLen, "%.4s%04d.TMP", prefix, i );
        probe = fopen( dst, "rb" );
        if ( !probe ) return 1;
        fclose( probe );
    }
    dst[0] = '\0';
    return 0;
}

int ArcNameCmp( const char *a, const char *b, int len, int sepsSame )
{
    int i;

    for ( i = 0; len < 0 || i < len; i++ )
    {
        int ca = (unsigned char)a[i];
        int cb = (unsigned char)b[i];

        if ( sepsSame && ca == '/' ) ca = '\\';
        if ( sepsSame && cb == '/' ) cb = '\\';
        if ( ca >= 'A' && ca <= 'Z' ) ca += 'a' - 'A';
        if ( cb >= 'A' && cb <= 'Z' ) cb += 'a' - 'A';
        if ( ca != cb ) return ca - cb;
        if ( ca == 0 ) return 0;
    }
    return 0;
}

/*---- A UTF-8 name into the local code page (see ARCDEFS.H) --------------- */
void ArcUtf8Name( const char *src, int srcLen, char *dst, int dstSize )
{
    WCHAR          wide[SZ_MAX_NAME];
    const uint8_t *in  = (const uint8_t *)src;
    const uint8_t *end = in + ( srcLen > 0 ? srcLen : 0 );
    int            len = 0;

    if ( dstSize <= 0 ) return;
    while ( in < end && *in && len < SZ_MAX_NAME - 1 )
    {
        uint32_t ch = *in++;

        if ( ch >= 0xC0 && ch < 0xE0 && end - in >= 1 &&
             ( in[0] & 0xC0 ) == 0x80 )
        {
            ch = ( ( ch & 0x1F ) << 6 ) | ( in[0] & 0x3F );
            in += 1;
            if ( ch < 0x80 ) ch = '_';          /* a long way round to ASCII */
        }
        else if ( ch >= 0xE0 && ch < 0xF0 && end - in >= 2 &&
                  ( in[0] & 0xC0 ) == 0x80 && ( in[1] & 0xC0 ) == 0x80 )
        {
            ch = ( ( ch & 0x0F ) << 12 ) | ( (uint32_t)( in[0] & 0x3F ) << 6 ) |
                 ( in[1] & 0x3F );
            in += 2;
            if ( ch < 0x800 || ( ch >= 0xD800 && ch < 0xE000 ) ) ch = '_';
        }
        else if ( ch >= 0x80 )
        {
            ch = '_';
            while ( in < end && ( *in & 0xC0 ) == 0x80 ) in++;
        }
        wide[len++] = (WCHAR)ch;
    }
    wide[len] = 0;
    WideCharToMultiByte( CP_ACP, 0, wide, -1, dst, dstSize, NULL, NULL );
    dst[dstSize - 1] = '\0';        /* even where the code page ran it over */
}

/*===========================================================================
 * Deleting entries (see ARCFILE.H)
 *
 * The per-format halves all take the same arguments:
 *
 *     XxxDeleteWrite( x, del, out, prog, user, &why )
 *
 *   del   one byte per entry, non-zero for the ones to go; already widened
 *         here so that a folder's contents go with it.  NULL asks only
 *         whether this archive can lose entries at all.
 *   out   the new archive, opened "w+b" (a writer may seek back to patch a
 *         header).  NULL asks whether THIS selection can go, writing
 *         nothing.  A disk image is changed in place, so DiskDeleteWrite
 *         takes the image's path here instead, and NULL means the same.
 *   why   set to a sentence whenever the answer is SZ_ERR_UNSUPPORTED.
 *
 * Everything a front end sees goes through the three functions below, which
 * own the temporary file, the swap and the reopen.
 *===========================================================================*/

static const char *g_delHint = NULL;

const char *ArcDeleteHint( void )
{
    return g_delHint ? g_delHint
                     : "Files cannot be deleted from this archive.";
}

static int DelRefuse( const char *why )
{
    g_delHint = why;
    return SZ_ERR_UNSUPPORTED;
}

/* The format's own answer, for a whole archive (del NULL) or a selection. */
static int DelCheck( ArcFile *a, const uint8_t *del )
{
    const char *why = NULL;
    int         rc;

    switch ( a->fmt )
    {
    case FMT_ZIP:  rc = ZipDeleteWrite( a->zip, del, NULL, NULL, NULL, &why );   break;
    case FMT_7Z:   rc = SzDeleteWrite( a->sz, del, NULL, NULL, NULL, &why );     break;
    case FMT_RAR:  rc = RarDeleteWrite( a->rar, del, NULL, NULL, NULL, &why );   break;
    case FMT_RAR5: rc = Rar5DeleteWrite( a->rar5, del, NULL, NULL, NULL, &why ); break;
    case FMT_CAB:  rc = CabDeleteWrite( a->cab, del, NULL, NULL, NULL, &why );   break;
    case FMT_DISK: rc = DiskDeleteWrite( a->disk, del, NULL, NULL, NULL, &why ); break;
    default:       return DelRefuse( NULL );
    }
    if ( rc == SZ_ERR_UNSUPPORTED ) g_delHint = why;
    return rc;
}

int ArcCanDelete( ArcFile *a )
{
    g_delHint = NULL;
    if ( !a || a->fmt == FMT_NONE ) return SZ_ERR_FORMAT;

    if ( a->fmt == FMT_MSLZ )
        return DelRefuse( "A file packed by COMPRESS.EXE holds only one "
                          "file.  To delete that file, delete the packed "
                          "file itself." );
    if ( ArcVolumeCount( a ) > 1 )
        return DelRefuse( "This archive is split into several volumes.  "
                          "Files cannot be deleted from a multi-volume "
                          "archive." );
    return DelCheck( a, NULL );
}

/* The selection as one byte per entry, with each folder entry's contents
 * added - an archive lists "SRC" and "SRC\MAIN.C" as two entries, and
 * deleting the first alone would leave the second behind under a folder
 * that is no longer listed.  NULL when out of memory. */
static uint8_t *DelMarks( ArcFile *a, const int *indices, int count, int *nDel )
{
    int      n = ArcNumEntries( a );
    int      i, k;
    uint8_t *del = (uint8_t *)calloc( n > 0 ? (size_t)n : 1, 1 );

    *nDel = 0;
    if ( !del ) return NULL;

    for ( k = 0; k < count; k++ )
    {
        int idx = indices[k];
        if ( idx < 0 || idx >= n ) continue;
        del[idx] = 1;
    }
    for ( k = 0; k < n; k++ )
    {
        const char *dir;
        int         len;

        if ( !del[k] || !ArcEntryIsDir( a, k ) ) continue;
        dir = ArcEntryName( a, k );
        if ( !dir ) continue;
        len = (int)strlen( dir );
        while ( len > 0 && ( dir[len - 1] == '\\' || dir[len - 1] == '/' ) )
            len--;
        if ( len == 0 ) continue;
        for ( i = 0; i < n; i++ )
        {
            const char *name = ArcEntryName( a, i );
            if ( del[i] || !name ) continue;
            if ( strncmp( name, dir, (size_t)len ) == 0 &&
                 ( name[len] == '\\' || name[len] == '/' ) )
                del[i] = 1;
        }
    }
    for ( k = 0; k < n; k++ )
        if ( del[k] ) ( *nDel )++;
    return del;
}

int ArcDeleteCheck( ArcFile *a, const int *indices, int count )
{
    uint8_t *del;
    int      nDel, rc;

    rc = ArcCanDelete( a );
    if ( rc != SZ_OK ) return rc;
    del = DelMarks( a, indices, count, &nDel );
    if ( !del ) return SZ_ERR_MEMORY;
    rc = nDel ? DelCheck( a, del ) : SZ_OK;
    free( del );
    return rc;
}

/* Scratch files for the writers (ARCDEFS.H).  g_delPath is the archive being
 * changed, set only while ArcDeleteItems runs. */
#define DEL_SCRATCH_MAX 4

static const char *g_delPath = NULL;
static struct {
    FILE *f;
    char  name[SZ_MAX_NAME * 2];
} g_scratch[DEL_SCRATCH_MAX];

FILE *ArcDelScratch( void )
{
    int i;

    if ( !g_delPath ) return NULL;
    for ( i = 0; i < DEL_SCRATCH_MAX; i++ )
    {
        if ( g_scratch[i].f ) continue;
        if ( !ArcTempBeside( g_delPath, "XDEL", g_scratch[i].name,
                             sizeof( g_scratch[i].name ) ) )
        {
            return NULL;
        }
        g_scratch[i].f = fopen( g_scratch[i].name, "w+b" );
        return g_scratch[i].f;
    }
    return NULL;
}

void ArcDelScratchDone( FILE *f )
{
    int i;

    if ( !f ) return;
    for ( i = 0; i < DEL_SCRATCH_MAX; i++ )
        if ( g_scratch[i].f == f )
        {
            fclose( f );
            remove( g_scratch[i].name );
            g_scratch[i].f = NULL;
            return;
        }
}

static void DelScratchAll( void )
{
    int i;

    for ( i = 0; i < DEL_SCRATCH_MAX; i++ )
        if ( g_scratch[i].f ) ArcDelScratchDone( g_scratch[i].f );
    g_delPath = NULL;
}

/* Open a->path again into 'a' itself, so the front end's handle stays
 * good.  The path and password live in 'a' and come back unchanged. */
static int DelReopen( ArcFile *a )
{
    ArcFile *n;
    int      rc;

    DropParts( a );
    rc = ArcOpenPw( a->path, a->pw[0] ? a->pw : NULL, &n );
    if ( rc != SZ_OK ) return rc;
    *a = *n;
    free( n );
    return SZ_OK;
}

int ArcDeleteItems( ArcFile *a, const int *indices, int count,
                    ArcCompProgress prog, void *user )
{
    char        temp[SZ_MAX_NAME * 2], old[SZ_MAX_NAME * 2];
    const char *why = NULL;
    uint8_t    *del;
    FILE       *f;
    int         nDel, rc;

    rc = ArcCanDelete( a );
    if ( rc != SZ_OK ) return rc;
    del = DelMarks( a, indices, count, &nDel );
    if ( !del ) return SZ_ERR_MEMORY;
    if ( nDel == 0 ) { free( del ); return SZ_OK; }

    /* A read-only archive is refused before any work is done rather than
     * after it.  Asked of the directory, not by opening the file for
     * writing: the archive is open already, and OS/2 may refuse a second
     * handle to it.  One that another program holds open is found out at
     * the rename instead, and is left as it was. */
    {
        PlatFind pf;
        void    *fh = PlatFindFirst( a->path, &pf );

        if ( fh )
        {
            PlatFindClose( fh );
            if ( pf.attr & 0x01 ) { free( del ); return SZ_ERR_WRITE; }
        }
    }

    if ( a->fmt == FMT_DISK )
    {
        /* In place.  Each file goes completely or not at all, so after an
         * error or a cancel part way the image is still sound - but it may
         * have changed, so it is read again whatever happened, except after
         * a refusal, which comes before anything is written. */
        int rr;

        rc = DiskDeleteWrite( a->disk, del, a->path, prog, user, &why );
        free( del );
        if ( rc == SZ_ERR_UNSUPPORTED ) { g_delHint = why; return rc; }
        rr = DelReopen( a );
        return ( rc != SZ_OK ) ? rc : rr;
    }

    f = ArcTempBeside( a->path, "XDEL", temp, sizeof( temp ) )
        ? fopen( temp, "w+b" ) : NULL;
    if ( !f ) { free( del ); return SZ_ERR_WRITE; }

    g_delPath = a->path;
    switch ( a->fmt )
    {
    case FMT_ZIP:  rc = ZipDeleteWrite( a->zip, del, f, prog, user, &why );   break;
    case FMT_7Z:   rc = SzDeleteWrite( a->sz, del, f, prog, user, &why );     break;
    case FMT_RAR:  rc = RarDeleteWrite( a->rar, del, f, prog, user, &why );   break;
    case FMT_RAR5: rc = Rar5DeleteWrite( a->rar5, del, f, prog, user, &why ); break;
    case FMT_CAB:  rc = CabDeleteWrite( a->cab, del, f, prog, user, &why );   break;
    default:       rc = SZ_ERR_UNSUPPORTED;                                   break;
    }
    DelScratchAll();
    free( del );
    if ( fclose( f ) != 0 && rc == SZ_OK ) rc = SZ_ERR_WRITE;
    if ( rc != SZ_OK )
    {
        remove( temp );
        if ( rc == SZ_ERR_UNSUPPORTED ) g_delHint = why;
        return rc;
    }

    /* Change places: the old archive moves aside, the new one takes its
     * name, and only then does the old one go.  Whichever rename fails, the
     * archive the user had is still there under its own name. */
    DropParts( a );
    if ( !ArcTempBeside( a->path, "XDEL", old, sizeof( old ) ) ||
         rename( a->path, old ) != 0 )
    {
        remove( temp );
        DelReopen( a );
        return SZ_ERR_WRITE;
    }
    if ( rename( temp, a->path ) != 0 )
    {
        rename( old, a->path );
        remove( temp );
        DelReopen( a );
        return SZ_ERR_WRITE;
    }
    remove( old );
    return DelReopen( a );
}
