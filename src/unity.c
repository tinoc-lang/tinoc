#define TINOC_UNITY_BUILD

// === base layer ===

#include "arena.h"
#include "map.h"
#include "str.h"
#include "term.h"
#include "type.h"
#include "types.h"
#include "vec.h"

// === compiler headers ===

#include "codegen.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include "sema.h"

// === compiler modules ===

#include "codegen.c"
#include "diag.c"
#include "lexer.c"
#include "main.c"
#include "parser.c"
#include "sema.c"
#include "type.c"
