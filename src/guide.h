// guide.h — Offline embedded language, stdlib, and AI-agent reference guide
// (`tinoc guide [topic|list|search <query>|help|--all] [--json] [--plain]`).

#pragma once

#include "cli.h"

void guide_print_help(bool plain);
int  run_guide_command(const BuildPlan *plan);
