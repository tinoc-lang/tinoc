// unity.c — Single-translation-unit (unity) build file that includes the
// entire Tinoc compiler for fast, zero-dependency compilation.

#define TINOC_UNITY_BUILD

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

// === base layer ===

#include "arena.h"
#include "map.h"
#include "str.h"
#include "term.h"
#include "type.h"
#include "types.h"
#include "vec.h"

// === compiler headers ===

#include "cli.h"
#include "codegen.h"
#include "diag.h"
#include "doc.h"
#include "explain.h"
#include "fmt.h"
#include "guide.h"
#include "inspect.h"
#include "lexer.h"
#include "lsp.h"
#include "parser.h"
#include "sema.h"
#include "tncc.h"

// === compiler modules ===

#include "cli.c"     // NOLINT(bugprone-suspicious-include)
#include "codegen.c" // NOLINT(bugprone-suspicious-include)
#include "diag.c"    // NOLINT(bugprone-suspicious-include)
#include "doc.c"     // NOLINT(bugprone-suspicious-include)
#include "explain.c" // NOLINT(bugprone-suspicious-include)
#include "fmt.c"     // NOLINT(bugprone-suspicious-include)
#include "guide.c"   // NOLINT(bugprone-suspicious-include)
#include "inspect.c" // NOLINT(bugprone-suspicious-include)
#include "lexer.c"   // NOLINT(bugprone-suspicious-include)
#include "lsp.c"     // NOLINT(bugprone-suspicious-include)
#include "main.c"    // NOLINT(bugprone-suspicious-include)
#include "parser.c"  // NOLINT(bugprone-suspicious-include)
#include "sema.c"    // NOLINT(bugprone-suspicious-include)
#include "tncc.c"    // NOLINT(bugprone-suspicious-include)
#include "type.c"    // NOLINT(bugprone-suspicious-include)
