// explain.h — Offline diagnostic code registry and `tinoc explain <CODE>` CLI.

#pragma once

#include "cli.h"
#include "diag.h"

typedef struct
{
    const char *code;        // Stable code, e.g. "E0102" or "W0001"
    const char *alias;       // Optional short alias, e.g. "W001"
    const char *category;    // "syntax" | "type" | "memory" | "errors" | "warning"
    const char *title;       // Short one-line title
    const char *why;         // Plain explanation of why this happens
    const char *bad_snippet; // Minimal failing Tinoc snippet
    const char *fix_snippet; // Minimal fixed Tinoc snippet
    const char *guide_topic; // Related `tinoc guide <topic>` slug
} ExplainEntry;

// Infers a stable diagnostic code from a Diag if diag->code is unset.
const char *diag_infer_code(const Diag *diag);

// Looks up an ExplainEntry by code (case-insensitive, supports W001 -> W0001).
const ExplainEntry *explain_lookup(const char *code);

// Runs `tinoc explain [CODE | list | help] [--json] [--plain]`.
int run_explain_command(const BuildPlan *plan);
