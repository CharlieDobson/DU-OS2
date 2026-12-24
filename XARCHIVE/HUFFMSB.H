/*===========================================================================
 * HUFFMSB.H  -  Canonical Huffman codes sent most significant bit first
 * Target: MSVC 2.2  Win32s, and the Open Watcom DOS/32A and OS/2 builds
 *
 * LZX (cabinets), RAR 2 and 3, and KWAJ's method 3 all send their codes the
 * same way: canonical, given out in symbol order within each length, read
 * from the top bit down.  One builder and one decode serve the three; each
 * decoder keeps its own bit reader and hands over its next bits left-aligned
 * in a 32-bit word (the next bit is bit 31, at least HM_MAXBITS of them good,
 * zeros past the end of the data).
 *
 * A decoder's hot path is the table step alone, HM_FAST, written into its
 * own symbol read; only a code longer than the table goes to HmSlow.
 *===========================================================================*/

#ifndef HUFFMSB_H
#define HUFFMSB_H

#include "arcdefs.h"

#define HM_MAXBITS  16                   /* the longest code                 */

typedef struct {
    uint16_t  count[HM_MAXBITS + 1];     /* how many codes of each length     */
    uint16_t  n;                         /* symbols in the alphabet (<= 1024);
                                          * here it fills count's padding    */
    uint32_t  first[HM_MAXBITS + 1];     /* the lowest code of each length    */
    uint16_t  start[HM_MAXBITS + 2];     /* where that length's symbols begin */
    uint16_t *symbol;                    /* the caller's: one per symbol      */
    uint16_t *fast;                      /* the caller's: 2^fastBits entries  */
    int       fastBits;                  /* 1..HM_MAXBITS, set by the caller  */
} HmTree;

/* The tables from one code length per symbol (0 = not used; at most
 * HM_MAXBITS).  0 for a usable set.  -1 for an over-subscribed one, which
 * LZX and KWAJ refuse: the tables are made all the same, the codes past the
 * end of the code space left out, which is how RAR has always read such a
 * set.  An incomplete set is fine - LZX's length tree is empty in a block
 * with no long matches - and a pattern no code owns is caught when it is
 * decoded. */
int HmBuild( HmTree *t, const uint8_t *lens, int n );

/* The table step: nonzero is ( code length << 10 ) | symbol for the code
 * 'bits' starts with; 0 means the code is longer than the table (or no code
 * owns the pattern), and HmSlow has the answer. */
#define HM_FAST( t, bits ) \
    ( (t)->fast[(uint32_t)(bits) >> ( 32 - (t)->fastBits )] )
#define HM_LEN( e )         ( (int)( (e) >> 10 ) )
#define HM_SYM( e )         ( (int)( (e) & 0x3FF ) )

/* A code longer than the table: its symbol, and its length in *len; -1, *len
 * untouched, for a pattern no code owns. */
int HmSlow( const HmTree *t, uint32_t bits, int *len );

#endif /* HUFFMSB_H */
