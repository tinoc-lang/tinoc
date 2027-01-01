#!/usr/bin/env python3
"""Generate src/guide_data.h from docs/guide/topics.tsv and docs/guide/*.md.

Usage:
  python3 scripts/gen_guide.py           # regenerate src/guide_data.h
  python3 scripts/gen_guide.py --check   # verify src/guide_data.h is up-to-date
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GUIDE_DIR = ROOT / "docs" / "guide"
TOPICS_TSV = GUIDE_DIR / "topics.tsv"
OUT_HEADER = ROOT / "src" / "guide_data.h"

ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]*$")
RESERVED_NAMES = {"list", "ls", "search", "find"}


def c_escape_str(s: str) -> str:
    out: list[str] = ['"']
    for ch in s:
        code = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif code < 0x20 or code == 0x7F:
            out.append(f"\\x{code:02x}")
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def load_topics() -> list[dict[str, object]]:
    if not TOPICS_TSV.exists():
        raise SystemExit(f"error: missing {TOPICS_TSV}")
    raw_tsv = TOPICS_TSV.read_bytes()
    if raw_tsv.startswith(b"\xef\xbb\xbf"):
        raise SystemExit(f"error: {TOPICS_TSV.relative_to(ROOT)} must not contain a UTF-8 BOM")
    lines = raw_tsv.decode("utf-8").splitlines()
    if not lines or not lines[0].startswith("id\t"):
        raise SystemExit("error: invalid topics.tsv header")

    topics: list[dict[str, object]] = []
    seen_ids: set[str] = set()
    seen_aliases: set[str] = set()
    seen_cnames: set[str] = set()

    for idx, line in enumerate(lines[1:], start=2):
        if not line.strip():
            continue
        parts = line.split("\t")
        if len(parts) != 5:
            raise SystemExit(f"error: topics.tsv:{idx}: expected 5 tab-separated columns")
        tid, aliases_raw, max_lines_s, title, summary = parts
        tid_low = tid.lower()
        if not ID_RE.match(tid_low):
            raise SystemExit(f"error: topics.tsv:{idx}: invalid ASCII topic id '{tid}'")
        if tid_low in RESERVED_NAMES:
            raise SystemExit(f"error: topics.tsv:{idx}: reserved topic id '{tid}'")
        if tid_low in seen_ids or tid_low in seen_aliases:
            raise SystemExit(f"error: topics.tsv:{idx}: duplicate/colliding topic id '{tid}'")
        seen_ids.add(tid_low)

        cname = "GUIDE_BODY_" + tid_low.upper().replace("-", "_")
        if cname in seen_cnames:
            raise SystemExit(f"error: topics.tsv:{idx}: C identifier collision '{cname}'")
        seen_cnames.add(cname)

        norm_aliases: list[str] = []
        for al_raw in aliases_raw.split(","):
            al = al_raw.strip().lower()
            if not al:
                continue
            if al in RESERVED_NAMES:
                raise SystemExit(f"error: topics.tsv:{idx}: reserved alias '{al}'")
            if al in seen_aliases or al in seen_ids:
                raise SystemExit(f"error: topics.tsv:{idx}: duplicate/colliding alias '{al}'")
            seen_aliases.add(al)
            norm_aliases.append(al)

        try:
            max_lines = int(max_lines_s)
        except ValueError as exc:
            raise SystemExit(f"error: topics.tsv:{idx}: invalid max_lines '{max_lines_s}'") from exc
        if max_lines <= 0:
            raise SystemExit(f"error: topics.tsv:{idx}: max_lines must be > 0")

        md_path = GUIDE_DIR / f"{tid_low}.md"
        if not md_path.exists():
            raise SystemExit(f"error: missing guide card {md_path}")
        raw_md = md_path.read_bytes()
        if raw_md.startswith(b"\xef\xbb\xbf"):
            raise SystemExit(f"error: {md_path.relative_to(ROOT)} must not contain a UTF-8 BOM")
        body = raw_md.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")
        if not body.strip():
            raise SystemExit(f"error: {md_path.relative_to(ROOT)} is empty")
        body = body.rstrip("\n") + "\n"
        line_count = len(body.splitlines())
        if line_count > max_lines:
            raise SystemExit(
                f"error: {md_path.relative_to(ROOT)} has {line_count} lines "
                f"(max {max_lines} in topics.tsv)"
            )

        topics.append(
            {
                "id": tid_low,
                "cname": cname,
                "aliases": ",".join(norm_aliases),
                "title": title,
                "summary": summary,
                "body": body,
                "line_count": line_count,
            }
        )

    if not topics:
        raise SystemExit("error: topics.tsv has no topics")

    # Flag orphan .md files in docs/guide/
    for md_file in sorted(GUIDE_DIR.glob("*.md")):
        if md_file.stem.lower() not in seen_ids:
            raise SystemExit(
                f"error: orphan guide card {md_file.relative_to(ROOT)} not listed in topics.tsv"
            )

    return topics


def format_byte_array(name: str, data: bytes) -> str:
    raw = data + b"\x00"
    rows: list[str] = []
    for i in range(0, len(raw), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in raw[i : i + 16])
        rows.append(f"    {chunk},")
    body = "\n".join(rows)
    return f"static const unsigned char {name}[{len(raw)}] = {{\n{body}\n}};\n"


def generate_header(topics: list[dict[str, object]]) -> bytes:
    parts: list[str] = [
        "// clang-format off",
        "// guide_data.h — AUTO-GENERATED by scripts/gen_guide.py from docs/guide/.",
        "// Do not edit by hand; edit docs/guide/*.md and run `python3 scripts/gen_guide.py`.",
        "",
        "#pragma once",
        "",
        "#include <stddef.h>",
        "",
        "typedef struct",
        "{",
        "    const char *id;",
        "    const char *aliases;",
        "    const char *title;",
        "    const char *summary;",
        "    const char *body;",
        "    size_t      body_len;",
        "} GuideTopic;",
        "",
    ]

    for t in topics:
        cname = str(t["cname"])
        data = str(t["body"]).encode("utf-8")
        parts.append(format_byte_array(cname, data))

    parts.append(f"static const GuideTopic GUIDE_TOPICS[{len(topics)}] = {{")
    for t in topics:
        tid = str(t["id"])
        cname = str(t["cname"])
        data = str(t["body"]).encode("utf-8")
        parts.append("    {")
        parts.append(f"        .id       = {c_escape_str(tid)},")
        parts.append(f"        .aliases  = {c_escape_str(str(t['aliases']))},")
        parts.append(f"        .title    = {c_escape_str(str(t['title']))},")
        parts.append(f"        .summary  = {c_escape_str(str(t['summary']))},")
        parts.append(f"        .body     = (const char *){cname},")
        parts.append(f"        .body_len = {len(data)}u,")
        parts.append("    },")
    parts.append("};")
    parts.append("")
    parts.append(f"#define GUIDE_TOPIC_COUNT ((size_t){len(topics)}u)")
    parts.append("")
    return ("\n".join(parts)).encode("utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate or check src/guide_data.h")
    ap.add_argument("--check", action="store_true", help="Exit non-zero if out of date")
    args = ap.parse_args()

    topics = load_topics()
    rendered = generate_header(topics)

    if args.check:
        if not OUT_HEADER.exists():
            print(f"error: {OUT_HEADER.relative_to(ROOT)} does not exist", file=sys.stderr)
            return 1
        existing = OUT_HEADER.read_bytes()
        if existing != rendered:
            print(
                f"error: {OUT_HEADER.relative_to(ROOT)} is out of date; "
                "run `python3 scripts/gen_guide.py`",
                file=sys.stderr,
            )
            return 1
        print(
            f"ok: {OUT_HEADER.relative_to(ROOT)} matches {len(topics)} guide cards "
            f"({sum(len(str(t['body']).encode('utf-8')) for t in topics)} bytes)"
        )
        return 0

    OUT_HEADER.write_bytes(rendered)
    total_bytes = sum(len(str(t["body"]).encode("utf-8")) for t in topics)
    print(f"generated {OUT_HEADER.relative_to(ROOT)} ({len(topics)} cards, {total_bytes} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
