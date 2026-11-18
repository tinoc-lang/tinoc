#ifndef TINOC_UNITY_BUILD
#include "arena.h"
#include "types.h"
#endif

#include <stdio.h>

int main(int argc, char **argv)
{
    // UNUSED(argc);
    // UNUSED(argv);

    if (argc < 2)
    {
        (void)fprintf(stderr, "%s: args must be >= 2", argv[0]);
    }

    Arena arena = arena_create(mb(1));
    (void)printf("Tinoc bootstrap ready (arena: %zu bytes)\n", arena.cap);
    arena_destroy(&arena);

    printf("  .globl main\n");
    printf("main:\n");
    printf("  mov $%d, %%rax\n", atoi(argv[1]));
    printf("  ret\n");

    return 0;
}
