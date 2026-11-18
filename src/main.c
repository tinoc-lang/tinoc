#ifndef TINOC_UNITY_BUILD
#include "arena.h"
#include "types.h"
#endif

#include <stdio.h>

int main(int argc, char **argv)
{
    UNUSED(argc);
    UNUSED(argv);

    Arena arena = arena_create(mb(1));
    (void)printf("Tinoc bootstrap ready (arena: %zu bytes)\n", arena.cap);
    arena_destroy(&arena);

    return 0;
}
