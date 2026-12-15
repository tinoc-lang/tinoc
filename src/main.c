// main.c — Program entry point forwarding directly to `tinoc_cli_main`.

#ifndef TINOC_UNITY_BUILD
#include "cli.h"
#endif

int main(int argc, char **argv)
{
    return tinoc_cli_main(argc, argv);
}
