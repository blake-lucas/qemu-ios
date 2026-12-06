/* iOS 10's amfid answer names the primary code directory (slot 0), by its own hash type, never a stronger
 * alternate: 14G61's AMFI refused an app signed with SHA-1 and SHA-256 directories ("Possible race detected") while
 * the answer named the SHA-256 one.
 * SLICE contrib/appsync/appsync.c fn be32
 * SLICE contrib/appsync/appsync_ios10.h fn as_digest
 * SLICE contrib/appsync/appsync_ios10.h range struct as_best { | \nstatic int as_cdhash
 * CFLAGS -Wall -Wextra -Werror
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* Stand-ins for CommonCrypto: each digest names its algorithm in every byte. */
static unsigned char *CC_SHA1(const void *b, unsigned n, unsigned char *out)
{
    (void)b;
    (void)n;
    memset(out, 0x11, 20);
    return out;
}
static unsigned char *CC_SHA256(const void *b, unsigned n, unsigned char *out)
{
    (void)b;
    (void)n;
    memset(out, 0x22, 32);
    return out;
}
static void put(unsigned char *p, unsigned v)
{
    for (int i = 0; i < 4; i++)
        p[i] = v >> (24 - 8 * i);
}
#include "slice.h"

/* A superblob whose index lists slot s1 (hash type t1) and then slot s2 (t2), each directory 60 bytes. */
static unsigned blob(unsigned char *b, unsigned s1, unsigned t1, unsigned s2, unsigned t2)
{
    memset(b, 0, 160);
    put(b, 0xfade0cc0);
    put(b + 4, 160);
    put(b + 8, 2);
    put(b + 12, s1);
    put(b + 16, 40);
    put(b + 20, s2);
    put(b + 24, 100);
    put(b + 40, 0xfade0c02);
    put(b + 44, 60);
    b[40 + 37] = t1;
    put(b + 100, 0xfade0c02);
    put(b + 104, 60);
    b[100 + 37] = t2;
    return 160;
}

int main(void)
{
    unsigned char b[160];
    struct as_best best;
    /* the SHA-256 alternate listed first; the SHA-1 primary is the answer */
    memset(&best, 0, sizeof best);
    assert(as_primary_directory(b, blob(b, 0x1000, 2, 0, 1), &best) && best.found && best.hash[0] == 0x11);
    /* a SHA-256 primary: its digest, first 20 bytes */
    memset(&best, 0, sizeof best);
    assert(as_primary_directory(b, blob(b, 0, 2, 0x1000, 1), &best) && best.hash[19] == 0x22);
    /* no primary: nothing to vouch for */
    memset(&best, 0, sizeof best);
    assert(!as_primary_directory(b, blob(b, 0x1000, 2, 0x1001, 1), &best) && !best.found);
    /* a primary outside the blob, or an unknown hash type: nothing */
    blob(b, 0, 1, 0x1000, 2);
    put(b + 16, 150);
    assert(!as_primary_directory(b, 160, &best));
    blob(b, 0, 9, 0x1000, 2);
    assert(!as_primary_directory(b, 160, &best));
    puts("PASS: amfid vouches for the primary code directory, by its own hash type, never a stronger alternate");
}
