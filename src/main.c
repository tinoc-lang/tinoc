#ifndef TINOC_UNITY_BUILD
#include "arena.h"
#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <string.h>

static char *read_file(Arena *arena, const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr)
    {
        error("cannot open file '%s': %s", path, strerror(errno));
    }

    if (fseek(fp, 0, SEEK_END) != 0)
    {
        (void)fclose(fp);
        error("failed to seek file '%s'", path);
    }

    long file_size = ftell(fp);
    if (file_size < 0)
    {
        (void)fclose(fp);
        error("failed to get size of '%s'", path);
    }
    if (fseek(fp, 0, SEEK_SET) != 0)
    {
        (void)fclose(fp);
        error("failed to seek file '%s'", path);
    }

    usize size = (usize)file_size;
    char *buf  = arena_push_array(arena, char, size + 1);

    usize bytes_read = fread(buf, 1, size, fp);
    (void)fclose(fp);

    if (bytes_read != size)
    {
        error("failed to read file '%s'", path);
    }

    buf[size] = '\0';
    return buf;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        (void)fprintf(stderr, "Usage: %s <file.tnc> | -e <expr>\n", argv[0]);
        return 1;
    }

    Arena       arena  = arena_create(mb(1));
    const char *source = nullptr;

    if (strcmp(argv[1], "-e") == 0)
    {
        if (argc < 3)
        {
            error("expected expression after '-e'");
        }
        source = argv[2];
    }
    else
    {
        source = read_file(&arena, argv[1]);
    }

    const char *diag_file =
        (argc >= 3 && strcmp(argv[1], "-e") == 0) ? "<eval>" : argv[1];
    diag_set_source(diag_file, source);

    Token  *tok  = lexme(&arena, source);
    Program prog = parse(&arena, tok);
    sema_analyze(&arena, &prog);
    Str c_src = codegen(&arena, &prog);

    (void)fwrite(c_src.ptr, 1, c_src.len, stdout);

    arena_destroy(&arena);
    return 0;
}
