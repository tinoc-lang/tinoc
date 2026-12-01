#pragma once

#include "cli.h"

// Runs the Tinoc Language Server Protocol (LSP) over stdin/stdout.
int tinoc_lsp_main(BuildPlan *plan);
