#pragma once

#include "arena.h"
#include "parser.h"
#include "types.h"

// Emits a complete C source program for `root` into `arena`.
Str codegen(Arena *arena, const Node *root);
