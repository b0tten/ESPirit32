// Minimal libc-free memcpy/memset/memmove for game ELFs.
//
// Games are built freestanding + nostdlib (see each game's CMakeLists.txt ram_game custom
// command) and link only their own object file plus this one -- no libc is available. GCC can
// still silently synthesize calls to these three symbols at -Os for patterns that don't come
// from an explicit call in game source (struct copies, array copies, loop-recognition passes),
// so every game links this stub in defensively. Compiled with
// -fno-tree-loop-distribute-patterns so these straightforward byte loops don't get "recognized"
// and rewritten back into calls to themselves.
//
// Not part of the BIOS's own build (bios/main/CMakeLists.txt lists SRCS explicitly, no glob),
// so this never conflicts with the real libc memcpy/memset/memmove the BIOS itself links against.

#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

// newlib's libm (linked in via -lm for games that use float math, e.g. sqrtf/expf) reports
// domain/range errors through errno, reached via this hook -- games are single-threaded, so one
// static cell is enough; nothing in this freestanding environment ever reads it, this only exists
// to satisfy the link.
static int s_game_errno;

int *__errno(void)
{
    return &s_game_errno;
}
