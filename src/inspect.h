// inspect.h — One-shot semantic inspection (`tinoc inspect`).

#pragma once

#include "cli.h"

// Runs `tinoc inspect <file> [--symbols] [--json] [--plain]` or
// `tinoc inspect <file>:<line>:<col> [--json] [--plain]`.
int run_inspect_command(const BuildPlan *plan);
