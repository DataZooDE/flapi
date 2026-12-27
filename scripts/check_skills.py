#!/usr/bin/env python3
"""Verify the flAPI Claude Code plugin against the real code and binaries.

    make check-skills
    python3 scripts/check_skills.py [--flapi build/release/flapi] [--flapii flapii] [-v]

Skills are only useful if they are right, and they rot silently: a renamed key
or CLI flag keeps "working" in prose. This checker fails the build when the
plugin under plugins/flapi/ says something the code does not do.

Checks
------
1. Manifests: marketplace.json / plugin.json parse, names agree, every skill
   directory has a SKILL.md whose frontmatter `name` matches its directory.
2. Version: plugin.json `version`, every SKILL.md frontmatter `version` and its
   `**flAPI:** v<version>` banner equal the newest released heading in
   CHANGELOG.md (`## v<version> ...`), and so does the `**flAPI Version:**` header
   of docs/{CONFIG,CLI,CONFIG_SERVICE_API,MCP}_REFERENCE.md. Drift fails.
3. Config keys: every mapping key in every ```yaml block must be READ by the
   parser somewhere in src/ (a subscript `["key"]`, `safeGet(...,"key")`,
   `has("key")`, or a key list). Children of user-named maps (connection
   names, `properties`, JSON-schema `properties`, ...) are skipped.
4. Forbidden facts: deprecated keys and known-wrong forms
   (scripts/skill_snippets/forbidden.txt) may appear only where the text
   says they are gone ("deprecated", "no effect", "ignored", ...). This and
   checks 5, 6 and 8 also cover Readme.md, TELEMETRY.md and docs/ (not
   docs/archive, docs/blog, docs/promotion).
8. Links: every relative link and #anchor in the plugin and the docs resolves
   (anchors as GitHub generates them from headings).
9. Quick Start: the Readme's `<!-- flapi: quickstart ... -->` blocks run in a
   clean directory against the built binaries, as a newcomer would run them.
5. Template variables: every `{{cache.X}}` names a variable the template
   processor actually sets (src/sql_template_processor.cpp).
6. CLI: every `flapii ...` and `flapi ...` invocation in a code block or inline
   code names a real (sub)command, and every `--option` it uses exists on that
   command - learned from the binaries' own --help output.
7. Executable examples: tagged snippets are assembled into throwaway
   projects and run through the real server.

Snippet tags (first line of a fenced block)
-------------------------------------------
    ```yaml
    # flapi: config group=orders            -> flapi.yaml of group "orders"
    # flapi: endpoint group=orders file=orders.yaml [allow=MCP_UNAUTHENTICATED_TOOLS]
    #   (inside an endpoint) # flapi: check GET /orders?limit=2 -> 200
    ```sql
    -- flapi: template group=orders file=orders.sql

Check lines (skills: inside any tagged block; guides: as HTML comments after the block):
    # flapi: check GET /orders?id=1 [body={...}] [user=name:pw] -> 200 [contains "text"]
    # flapi: check-mcp get_orders [{"id": 1}] [user=name:pw] -> ok|error|401 [contains "text"]
Group attributes on any tag: `env="NAME=value ..."` (exported for the group, as the
text tells the reader to) and `allow=CODE,...` (auditor warnings it demonstrates).
Guides under docs/guides/ are run the same way; each guide is its own namespace, but their
tags are HTML comments a reader never copies, and every group brings its own config:
    <!-- flapi: endpoint group=g file=x.yaml -->      (the line before the fence)
    <!-- flapi: check GET /x -> 200 contains "..." --> (after the block it tests)

A group without its own config uses scripts/skill_snippets/fixture/flapi.yaml
(connections `customers` -> ./data/customers.parquet, `northwind` -> the
northwind sqlite attached as `nw`, caches on the default native backend). `./data` is linked to
examples/data, so a group's own config can use the same relative paths. Every group must pass `flapi --validate-config` with no
errors and no warnings; a group with `check` lines is then started with the
config service on and each check is requested.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

try:
    import yaml  # PyYAML
except ImportError:  # pragma: no cover - CI installs it
    yaml = None

REPO = Path(__file__).resolve().parent.parent
PLUGIN = REPO / "plugins" / "flapi"
GUIDES = REPO / "docs" / "guides"
SUPPORT = REPO / "scripts" / "skill_snippets"
FENCE = re.compile(r"^```(\w+)?[^\n]*\n(.*?)^```", re.S | re.M)
TAG = re.compile(r"^\s*(?:#|--)\s*flapi:\s*([\w-]+)(.*)$")

# Keys whose CHILDREN are names the user chooses, not config keys.
USER_NAMED_CHILDREN = {
    "connections",      # connection names (their children ARE checked)
    "methods",          # mcp.auth.methods: JSON-RPC method names
    "properties",       # connection properties / JSON-schema properties
    "env", "headers", "arguments", "params", "defaults",
    "examples", "example", "secrets-map", "variables", "presets",
}
# Keys whose whole subtree is user data (JSON schema bodies, free-form maps).
# `duckdb:` passes any other key straight to DuckDB as a setting (threads,
# max_memory, ...), so its children are DuckDB's namespace, not flAPI's.
OPAQUE_SUBTREES = {"duckdb", "input_schema", "inputSchema", "input-schema", "output_schema",
                   "outputSchema", "output-schema", "schema-properties", "items", "annotations",
                   "resource_attributes"}   # tracing.resource_attributes: OTel attribute names


@dataclass
class Snippet:
    path: Path
    line: int
    lang: str
    body: str
    tag: str | None = None
    attrs: dict = field(default_factory=dict)
    checks: list = field(default_factory=list)   # from <!-- flapi: check ... --> after the block


@dataclass
class Report:
    failures: list = field(default_factory=list)
    passes: int = 0
    verbose: bool = False

    def fail(self, where: str, msg: str):
        self.failures.append(f"FAIL {where}: {msg}")

    def ok(self, where: str, msg: str = ""):
        self.passes += 1
        if self.verbose:
            print(f"ok   {where} {msg}")


def rel(p: Path) -> str:
    try:
        return str(p.relative_to(REPO))
    except ValueError:
        return str(p)


# --------------------------------------------------------------------------- inputs

def plugin_markdown() -> list[Path]:
    files = sorted((PLUGIN / "skills").glob("*/**/*.md")) + sorted((PLUGIN / "commands").glob("*.md"))
    readme = PLUGIN / "README.md"
    return ([readme] if readme.exists() else []) + files


def doc_markdown() -> list[Path]:
    """The user-facing docs outside the plugin: the Readme and the maintained docs/ tree.

    docs/archive/ is unmaintained by design, docs/blog/ and docs/promotion/ are dated
    writing that describes the release they shipped with.
    """
    skip = ("archive", "blog", "promotion")
    files = [REPO / "Readme.md", REPO / "TELEMETRY.md"]
    for f in sorted((REPO / "docs").rglob("*.md")):
        if f.relative_to(REPO / "docs").parts[0] not in skip:
            files.append(f)
    return [f for f in files if f.exists()]


# In guides the tags are HTML comments a reader never sees or copies:
#   <!-- flapi: endpoint group=g file=sqls/x.yaml -->   on the line before a fence
#   <!-- flapi: check GET /x -> 200 contains "..." -->  anywhere after it; belongs to the
#                                                        tagged block above (or group=g)
HTML_TAG = re.compile(r"^<!--\s*flapi:\s*([\w-]+)(.*?)\s*-->\s*$")


def _attrs(raw: str) -> dict:
    out = {}
    for kv in shlex.split(raw):
        if "=" in kv:
            k, v = kv.split("=", 1)
            out[k] = v
    return out


def extract_snippets(path: Path) -> list[Snippet]:
    text = path.read_text(encoding="utf-8")
    out = []
    fences = list(FENCE.finditer(text))
    for m in fences:
        lang = (m.group(1) or "").lower()
        body = m.group(2)
        line = text.count("\n", 0, m.start()) + 1
        snip = Snippet(path, line, lang, body)
        first = body.splitlines()[0] if body.strip() else ""
        t = TAG.match(first)
        before = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
        h = HTML_TAG.match(before)
        if t:
            snip.tag, snip.attrs = t.group(1), _attrs(t.group(2))
        elif h and h.group(1) not in ("check", "check-mcp", "quickstart"):
            snip.tag, snip.attrs = h.group(1), _attrs(h.group(2))
        out.append(snip)
    # Check comments outside fences attach to the nearest tagged block above them.
    inside = [(m.start(), m.end()) for m in fences]
    for cm in re.finditer(r"^<!--\s*flapi:\s*(check|check-mcp)\s+(.*?)\s*-->\s*$", text, re.M):
        if any(a <= cm.start() < b for a, b in inside):
            continue
        spec = cm.group(2)
        g = re.match(r"^group=(\S+)\s+(.*)$", spec)
        group, spec = (g.group(1), g.group(2)) if g else (None, spec)
        owner = None
        for s in out:
            if s.tag and (s.line - 1) <= text.count("\n", 0, cm.start()) and \
                    (group is None or s.attrs.get("group") == group):
                owner = s
        if owner is None:
            out.append(Snippet(path, text.count("\n", 0, cm.start()) + 1, "", "", tag="orphan-check"))
            continue
        owner.checks.append(("mcp " if cm.group(1) == "check-mcp" else "") + spec)
    return out


def frontmatter(path: Path) -> dict:
    text = path.read_text(encoding="utf-8")
    if not text.startswith("---\n"):
        return {}
    end = text.find("\n---", 4)
    if end < 0 or yaml is None:
        return {}
    return yaml.safe_load(text[4:end]) or {}


def released_version() -> str | None:
    for line in (REPO / "CHANGELOG.md").read_text(encoding="utf-8").splitlines():
        m = re.match(r"^## v(\d+\.\d+\.\d+)\b", line)
        if m:
            return m.group(1)
    return None


def parser_keys() -> set[str]:
    """Every key the C++ code reads from YAML/JSON config."""
    keys: set[str] = set()
    patterns = [
        r'\[\s*"([A-Za-z][A-Za-z0-9_-]*)"\s*\]',
        r'safeGet<[^>]+>\s*\([^,]+,\s*"([A-Za-z][A-Za-z0-9_-]*)"',
        r'\.has\(\s*"([A-Za-z][A-Za-z0-9_-]*)"\s*\)',
        r'\bkey\s*==\s*"([A-Za-z][A-Za-z0-9_-]*)"',
        r'(?:firstExistingKey|getFirst\w*|readAny\w*)\([^{]*\{([^}]*)\}',
        r'KnownTopLevelKeys\(\)\s*\{(.*?)return keys;',
    ]
    for src in list((REPO / "src").rglob("*.cpp")) + list((REPO / "src").rglob("*.hpp")):
        text = src.read_text(encoding="utf-8", errors="replace")
        for pat in patterns:
            for m in re.finditer(pat, text, re.S):
                chunk = m.group(1)
                if '"' in chunk:
                    keys.update(re.findall(r'"([A-Za-z][A-Za-z0-9_-]*)"', chunk))
                else:
                    keys.add(chunk)
    return keys


def cache_template_vars() -> set[str]:
    text = (REPO / "src" / "sql_template_processor.cpp").read_text(encoding="utf-8")
    return set(re.findall(r'ctx\["cache"\]\["([A-Za-z]+)"\]', text))


def forbidden_terms() -> list[tuple[str, str]]:
    items = []
    f = SUPPORT / "forbidden.txt"
    if f.exists():
        for line in f.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.startswith("#"):
                term, _, why = line.partition("\t")
                items.append((term.strip(), why.strip()))   # a `re:` prefix makes it a regex
    return items


# --------------------------------------------------------------------------- checks

def check_manifests(rep: Report) -> str | None:
    try:
        market = json.loads((REPO / ".claude-plugin" / "marketplace.json").read_text())
        plugin = json.loads((PLUGIN / ".claude-plugin" / "plugin.json").read_text())
    except (OSError, json.JSONDecodeError) as exc:
        rep.fail("manifests", str(exc))
        return None
    entry = next((p for p in market.get("plugins", []) if p.get("name") == plugin.get("name")), None)
    if entry is None:
        rep.fail("marketplace.json", f"no plugin entry named {plugin.get('name')!r}")
    elif (REPO / entry.get("source", "")).resolve() != PLUGIN.resolve():
        rep.fail("marketplace.json", f"source {entry.get('source')} is not plugins/flapi")
    else:
        rep.ok("manifests")
    for mcp in [PLUGIN / ".mcp.json", PLUGIN / "hooks" / "hooks.json"]:
        if mcp.exists():
            try:
                json.loads(mcp.read_text())
                rep.ok(rel(mcp))
            except json.JSONDecodeError as exc:
                rep.fail(rel(mcp), str(exc))
    return plugin.get("version")


REFERENCE_DOCS = [REPO / "docs" / n for n in ("CONFIG_REFERENCE.md", "CLI_REFERENCE.md",
                                               "CONFIG_SERVICE_API_REFERENCE.md", "MCP_REFERENCE.md")]


CLI_MANIFESTS = [REPO / "cli" / n for n in ("package.json", "package-lock.json")]   # `flapii --version`
DEPLOY_README = REPO / "deploy" / "README.md"
IMAGE_TAG = re.compile(r"(ghcr\.io/datazoode/flapi:v)(\d+\.\d+\.\d+)")


def cli_versions(manifest: dict) -> list[dict]:
    """The objects of a package.json or package-lock.json that hold flapii's own version."""
    return [manifest] + ([manifest["packages"][""]] if "packages" in manifest else [])


def check_versions(rep: Report, plugin_version: str | None):
    expected = released_version()
    if not expected:
        rep.fail("CHANGELOG.md", "no '## vX.Y.Z' release heading found")
        return
    for doc in REFERENCE_DOCS:
        if f"**flAPI Version:** v{expected}" not in doc.read_text(encoding="utf-8"):
            rep.fail(rel(doc), f"header '**flAPI Version:** v{expected}' missing (--set-version stamps it)")
    for path in CLI_MANIFESTS:
        found = {entry.get("version") for entry in cli_versions(json.loads(path.read_text(encoding="utf-8")))}
        if found != {expected}:
            rep.fail(rel(path), f"version {', '.join(map(str, found))} != v{expected} (--set-version stamps it)")
    for _, version in IMAGE_TAG.findall(DEPLOY_README.read_text(encoding="utf-8")):
        if version != expected:
            rep.fail(rel(DEPLOY_README), f"image tag v{version} != v{expected} (--set-version stamps it)")
    if plugin_version != expected:
        rep.fail("plugin.json", f"version {plugin_version} != latest release v{expected} in CHANGELOG.md")
    for skill_dir in sorted((PLUGIN / "skills").iterdir()):
        skill = skill_dir / "SKILL.md"
        if not skill.exists():
            rep.fail(rel(skill_dir), "missing SKILL.md")
            continue
        fm = frontmatter(skill)
        if fm.get("name") != skill_dir.name:
            rep.fail(rel(skill), f"frontmatter name {fm.get('name')!r} != directory {skill_dir.name!r}")
        if not fm.get("description"):
            rep.fail(rel(skill), "frontmatter description missing")
        if str(fm.get("version")) != expected:
            rep.fail(rel(skill), f"frontmatter version {fm.get('version')} != v{expected}")
        if f"**flAPI:** v{expected}" not in skill.read_text(encoding="utf-8"):
            rep.fail(rel(skill), f"banner '**flAPI:** v{expected}' missing")
        rep.ok(rel(skill), "frontmatter")


def walk_keys(node, path=()):
    if isinstance(node, dict):
        for k, v in node.items():
            if not isinstance(k, str):
                continue
            yield path, k
            if k in OPAQUE_SUBTREES:
                continue
            if k in USER_NAMED_CHILDREN and isinstance(v, dict):
                for child in v.values():
                    yield from walk_keys(child, path + (k, "*"))
                continue
            yield from walk_keys(v, path + (k,))
    elif isinstance(node, list):
        for item in node:
            yield from walk_keys(item, path)


def check_guide_tags(rep: Report, snippets: list[Snippet]):
    """Guides keep their test annotations out of what a reader copies."""
    for s in snippets:
        if not s.path.is_relative_to(GUIDES):
            continue
        for k, line in enumerate(s.body.splitlines()):
            if TAG.match(line):
                rep.fail(f"{rel(s.path)}:{s.line + 1 + k}",
                         "a `flapi:` tag inside a guide's code block gets copied by readers; put it in an "
                         "HTML comment (<!-- flapi: ... -->) on the line before the fence, or after it for checks")


def check_guide_checks_visible(rep: Report, snippets: list[Snippet]):
    """What CI requests, the reader must see: every check's path (or MCP tool) is in a visible code block."""
    by_file: dict[Path, list[Snippet]] = {}
    for s in snippets:
        if s.path.is_relative_to(GUIDES):
            by_file.setdefault(s.path, []).append(s)
    for path, snips in by_file.items():
        visible = "\n".join(s.body for s in snips if s.lang in ("bash", "sh", "shell", "console", ""))
        for s in snips:
            for check in s.checks:
                m = MCP_CHECK.match(check)
                if m:
                    needle = m.group(1)
                else:
                    r = CHECK.match(check)
                    if not r:
                        continue
                    needle = r.group(2).split("?", 1)[0]
                if needle not in visible:
                    rep.fail(f"{rel(path)}:{s.line}", f"CI checks `{check[:60]}` but no visible command shows "
                                                      f"`{needle}`; give the reader the curl/flapii line too")


def check_yaml_keys(rep: Report, snippets: list[Snippet], known: set[str]):
    for s in snippets:
        if s.lang not in ("yaml", "yml"):
            continue
        where = f"{rel(s.path)}:{s.line}"
        # A line that is only an {{include ...}} directive is spliced in before parsing.
        body = re.sub(r"(?m)^[ \t]*\{\{include[^\n]*\}\}[ \t]*$", "", s.body)
        # Mustache sections are not YAML; blank them before parsing.
        body = re.sub(r"\{\{[^}]*\}\}\}?", "x", body)
        try:
            docs = list(yaml.safe_load_all(body))
        except yaml.YAMLError as exc:
            rep.fail(where, f"yaml does not parse: {str(exc).splitlines()[0]}")
            continue
        bad = sorted({k for doc in docs for _, k in walk_keys(doc) if k not in known})
        if bad:
            rep.fail(where, f"keys no parser reads: {', '.join(bad)}")
        else:
            rep.ok(where, "yaml keys")


# A forbidden term may be named where its sentence says it is gone. Sentences wrap,
# so the sentence may continue on the next line, but it ends at the first period.
# "deprecated" / "no effect" anywhere in the sentence; the everyday words
# ("removed", "ignored", ...) only within a few words of the term, so "removed
# snapshots" elsewhere in the sentence does not excuse it.
GONE_STRONG = re.compile(r"\b(deprecated|no effect|does not exist|earlier version)\b", re.I)
# "is ignored", "are dropped", "was removed": said of the subject, anywhere in the sentence.
GONE_PASSIVE = re.compile(r"\b(is|are|was|were|be|been|gets?|got)\s+(\w+\s+)?(ignored|removed|dropped)\b", re.I)
GONE_NEAR = re.compile(r"\b(drops|existed|ignored)\b", re.I)
NEAR = 40   # characters on either side of the term


def says_gone(lines: list[str], n: int, term: str) -> bool:
    """Whether the sentence holding `term` (on 1-based line n) says the term is gone."""
    if lines[n - 1].lstrip().startswith("|"):          # a table row is one statement
        row = lines[n - 1]
        return bool(GONE_STRONG.search(row) or GONE_PASSIVE.search(row) or GONE_NEAR.search(row))
    nxt = lines[n] if n < len(lines) else ""
    # The sentence goes on to the next line unless that line starts a new one (or a block).
    continues = bool(re.match(r"^\s*[a-z`(]", nxt))
    text = lines[n - 1] + (" " + nxt if continues else "")
    i = text.find(term)
    start = text.rfind(". ", 0, i) + 1
    end = text.find(". ", i)
    sentence = text[start:end if end >= 0 else len(text)]
    if GONE_STRONG.search(sentence) or GONE_PASSIVE.search(sentence):
        return True
    j = sentence.find(term)
    return bool(GONE_NEAR.search(sentence[max(0, j - NEAR):j + len(term) + NEAR]))


def check_forbidden(rep: Report, files: list[Path]):
    terms = forbidden_terms()
    for f in files:
        lines = f.read_text(encoding="utf-8").splitlines()
        for n, line in enumerate(lines, 1):
            for term, why in terms:
                if term.startswith("re:"):
                    m = re.search(term[3:], line)
                    found = m.group(0) if m else None
                else:
                    found = term if term in line else None
                if found and not says_gone(lines, n, found):
                    rep.fail(f"{rel(f)}:{n}", f"'{found}' ({why})")


def check_template_vars(rep: Report, files: list[Path], allowed: set[str]):
    pat = re.compile(r"\{\{\{?\s*[#^/]?\s*cache\.([A-Za-z]+)")
    for f in files:
        lines = f.read_text(encoding="utf-8").splitlines()
        for n, line in enumerate(lines, 1):
            for var in pat.findall(line):
                if var not in allowed and not says_gone(lines, n, f"cache.{var}"):
                    rep.fail(f"{rel(f)}:{n}", f"{{{{cache.{var}}}}} is not set by the template processor "
                                              f"(known: {', '.join(sorted(allowed))})")


def github_slug(heading: str, seen: dict[str, int]) -> str:
    """The anchor GitHub generates for a Markdown heading (github-slugger rules)."""
    # Inline HTML goes, except inside code spans (`--to <dir>` keeps "dir").
    parts = heading.split("`")
    text = "`".join(p if i % 2 else re.sub(r"<[^>]+>", "", p) for i, p in enumerate(parts))
    text = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", text)   # links and images keep their text
    parts = text.split("`")                                   # emphasis markers go, outside code
    text = "".join(p if i % 2 else re.sub(r"(\*\*|__|\*|\b_)(.+?)\1", r"\2", p) for i, p in enumerate(parts))
    # (the join drops the backticks themselves, as GitHub does)
    text = text.strip().lower()
    # Letters, digits, `_`, `-`, spaces and combining marks (the U+FE0F of an emoji) stay.
    slug = "".join(ch for ch in text if ch.isalnum() or ch in "_- " or unicodedata.category(ch).startswith("M"))
    slug = slug.replace(" ", "-")
    if slug in seen:
        n = seen[slug]
        while f"{slug}-{n}" in seen:
            n += 1
        seen[slug] = n + 1
        slug = f"{slug}-{n}"
    seen[slug] = seen.get(slug, 1)
    return slug


def anchors_of(path: Path, cache: dict[Path, set[str]]) -> set[str]:
    if path not in cache:
        text = path.read_text(encoding="utf-8")
        text = FENCE.sub("", text)  # a `# comment` in a code block is not a heading
        text = re.sub(r"\A---\n.*?\n---\n", "", text, flags=re.S)   # front matter
        seen: dict[str, int] = {}
        headings = re.findall(r"^#{1,6}\s+(.*?)\s*#*\s*$", text, re.M)
        headings += re.findall(r"^(\S[^\n]*?)[ \t]*\n(?:=+|-+)[ \t]*$", text, re.M)   # setext
        found = {github_slug(h, seen) for h in headings}
        found |= {a.lower() for a in re.findall(r"""<a\s+(?:name|id)=["']([^"']+)["']""", text)}
        cache[path] = found
    return cache[path]


LINK = re.compile(r"\[[^\]]*\]\(<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\)|<img[^>]+src=[\"']([^\"']+)[\"']"
                  r"|<a[^>]+href=[\"']([^\"']+)[\"']")


def tracked_files() -> set[Path] | None:
    try:
        out = subprocess.run(["git", "-C", str(REPO), "ls-files", "-co", "--exclude-standard"],
                             capture_output=True, text=True, timeout=60, check=True).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    files = {(REPO / p).resolve() for p in out.splitlines()}
    return files | {d for f in files for d in f.parents}


def check_links(rep: Report, files: list[Path]):
    """Every relative link resolves to a file in the repo, and every #anchor to a heading in it."""
    cache: dict[Path, set[str]] = {}
    tracked = tracked_files()   # an ignored file exists here but not on GitHub
    for f in files:
        text = FENCE.sub(lambda m: "\n" * m.group(0).count("\n"), f.read_text(encoding="utf-8"))
        for n, line in enumerate(text.splitlines(), 1):
            line = re.sub(r"`[^`]*`", "", line)   # `[x](y)` in inline code is not a link
            for m in LINK.finditer(line):
                target = next(g for g in m.groups() if g)
                if re.match(r"^[a-z][a-z0-9+.-]*:", target, re.I):   # http:, mailto:, ...
                    continue
                path_part, _, anchor = target.partition("#")
                path_part = urllib.parse.unquote(path_part.split("?", 1)[0])
                if not path_part:
                    dest = f
                elif path_part.startswith("/"):              # repo-absolute, as GitHub resolves it
                    dest = (REPO / path_part.lstrip("/")).resolve()
                else:
                    dest = (f.parent / path_part).resolve()
                where = f"{rel(f)}:{n}"
                if not dest.exists() or (tracked is not None and dest not in tracked):
                    rep.fail(where, f"link target {target} does not exist in the repository")
                    continue
                if anchor and dest.suffix == ".md" and anchor.lower() not in anchors_of(dest, cache):
                    rep.fail(where, f"anchor #{anchor} is not a heading in {rel(dest)}")
                    continue
                rep.ok(where, f"link {target}")


# ------------------------------------------------------------------ Readme Quick Start

QUICKSTART_MARK = re.compile(r"^<!--\s*flapi:\s*quickstart\b", re.M)
QUICKSTART = re.compile(r"^<!--\s*flapi:\s*quickstart\s+(\w+)([^>]*)-->\s*\n```[^\n]*\n(.*?)^```", re.S | re.M)
QUICKSTART_KINDS = {"run", "serve", "try"}


def stop_group(proc: subprocess.Popen):
    """Stop a process started with start_new_session=True, and everything it started."""
    for sig, wait in ((signal.SIGTERM, 15), (signal.SIGKILL, 5)):
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            return
        try:
            proc.wait(timeout=wait)
            return
        except subprocess.TimeoutExpired:
            continue


def run_quickstart(rep: Report, flapi: Path, flapii: list[str]):
    """Run the Readme Quick Start as a newcomer would, against the built binaries.

    Blocks are marked with an HTML comment on the line before the fence:
      <!-- flapi: quickstart run -->              run with bash, must exit 0
      <!-- flapi: quickstart serve -->            started in the background; the server must come up
      <!-- flapi: quickstart try expect="x" -->   run once the server is up; must exit 0 and print x
    `uvx --from flapi-io <cmd>` resolves to the binaries under test, and localhost:8080 to a free
    port (FLAPI_PORT for the server, a substitution in the blocks).
    """
    readme = REPO / "Readme.md"
    text = readme.read_text(encoding="utf-8")
    blocks = [(m.group(1), dict(re.findall(r'(\w+)="([^"]*)"', m.group(2))), m.group(3),
               text.count("\n", 0, m.start()) + 1)
              for m in QUICKSTART.finditer(text)]
    marks = len(QUICKSTART_MARK.findall(text))
    if marks != len(blocks):
        rep.fail("Readme.md", f"{marks} quickstart markers but {len(blocks)} parse: each needs a kind and a "
                              "fenced block on the very next line")
        return
    for kind, attrs, _, line in blocks:
        if kind not in QUICKSTART_KINDS:
            rep.fail(f"Readme.md:{line}", f"unknown quickstart kind {kind!r} (known: {', '.join(sorted(QUICKSTART_KINDS))})")
            return
        if kind == "try" and "expect" not in attrs:
            rep.fail(f"Readme.md:{line}", 'a quickstart try block needs expect="..." (curl -s exits 0 on a 500)')
            return
    if not any(k == "serve" for k, *_ in blocks) or not any(k == "try" for k, *_ in blocks):
        rep.fail("Readme.md", "no runnable Quick Start (<!-- flapi: quickstart serve/try --> blocks)")
        return
    port = free_port()
    shim = (
        "set -euo pipefail\n"
        f"FLAPI_BIN={shlex.quote(str(flapi))}\n"
        f"FLAPII_BIN=({' '.join(shlex.quote(a) for a in flapii)})\n"
        'uvx() { [ "${1:-}" = --from ] && shift 2; local cmd=$1; shift\n'
        '  case "$cmd" in flapi) "$FLAPI_BIN" "$@";; flapii) "${FLAPII_BIN[@]}" "$@";;\n'
        '  *) echo "quickstart: unexpected uvx command $cmd" >&2; return 2;; esac; }\n'
    )
    # FLAPI_PORT moves a server the Readme starts on its default port.
    env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", "FLAPI_NO_TELEMETRY": "1", "NO_COLOR": "1",
           "FLAPI_PORT": str(port)}
    with tempfile.TemporaryDirectory(prefix="flapi-quickstart-") as tmp:
        server = None
        log = Path(tmp) / "server.log"
        try:
            for kind, attrs, body, line in blocks:
                where = f"Readme.md:{line} (quickstart {kind})"
                script = shim + re.sub(r"\b(localhost|127\.0\.0\.1):8080\b", rf"\1:{port}", body)
                if kind == "serve":
                    if server is not None:
                        rep.fail(where, "a second quickstart serve block; the Quick Start starts one server")
                        return
                    with log.open("w") as log_out:   # the child keeps its own descriptor
                        server = subprocess.Popen(["bash", "-c", script], cwd=tmp, env=env,
                                                  stdout=log_out, stderr=subprocess.STDOUT,
                                                  start_new_session=True)
                    deadline = time.time() + 90
                    up = False
                    while time.time() < deadline and server.poll() is None:
                        try:
                            with urllib.request.urlopen(f"http://127.0.0.1:{port}/health/live", timeout=2):
                                up = True
                                break
                        except (urllib.error.URLError, OSError):
                            time.sleep(0.3)
                    if not up:
                        rep.fail(where, "server did not come up:\n" + log.read_text(errors="replace")[-1500:])
                        return
                    rep.ok(where, "server up")
                    continue
                step = subprocess.Popen(["bash", "-c", script], cwd=tmp, env=env, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True, start_new_session=True)
                try:
                    out, _ = step.communicate(timeout=300)
                except subprocess.TimeoutExpired:
                    stop_group(step)
                    rep.fail(where, "timed out after 300 s")
                    return
                if step.returncode != 0:
                    rep.fail(where, f"exit {step.returncode}:\n{out[-1500:]}")
                    return
                if "expect" in attrs and attrs["expect"] not in out:
                    rep.fail(where, f"output lacks {attrs['expect']!r}:\n{out[-1500:]}")
                    return
                rep.ok(where)
        finally:
            if server is not None:
                stop_group(server)


# ------------------------------------------------------------------ CLI help model

class HelpModel:
    """Command tree learned from `<bin> [path] --help`."""

    def __init__(self, argv: list[str], style: str):
        self.argv = argv
        self.style = style  # "commander" | "argparse"
        self.cache: dict[tuple, tuple[set, set]] = {}

    def help(self, path: tuple) -> tuple[set, set]:
        if path in self.cache:
            return self.cache[path]
        try:
            out = subprocess.run(self.argv + list(path) + ["--help"], capture_output=True,
                                 text=True, timeout=30, env={**os.environ, "NO_COLOR": "1",
                                                             "DATAZOO_DISABLE_TELEMETRY": "1"})
            text = out.stdout + out.stderr
        except (OSError, subprocess.TimeoutExpired):
            text = ""
        subs, opts = set(), set(re.findall(r"(--[a-z][a-z0-9-]*)", text))
        section = None
        for line in text.splitlines():
            head = line.strip().lower().rstrip(":")
            if head in ("commands", "subcommands"):
                section = "cmd"
                continue
            if head.endswith("arguments") or head == "options":
                section = None
                continue
            if section == "cmd":
                m = re.match(r"^  ([a-z][a-z0-9-]*)\b", line)
                if m and m.group(1) != "help":
                    subs.add(m.group(1))
        self.cache[path] = (subs, opts)
        return subs, opts

    def check(self, tokens: list[str]) -> str | None:
        path: tuple = ()
        i = 0
        # Leading global options (`flapii -o table templates ...`, `flapi -c x.yaml pack`).
        root_opts = self.help(())[1]
        while i < len(tokens) and tokens[i].startswith("-"):
            name = tokens[i].split("=", 1)[0]
            if name.startswith("--") and name not in root_opts and name not in ("--help", "--version"):
                return f"option {name} not accepted by '<root>'"
            i += 1
            # an option value follows unless the option is a flag or uses =
            if "=" not in tokens[i - 1] and i < len(tokens) and not tokens[i].startswith("-") \
                    and tokens[i] not in self.help(())[0]:
                i += 1
        while i < len(tokens):
            tok = tokens[i]
            subs, _ = self.help(path)
            if tok.startswith("-") or tok in ("|", "&&", ";", ">", "\\"):
                break
            if tok in subs:
                path = path + (tok,)
                i += 1
                continue
            if subs and not path:
                return f"unknown command '{tok}' (known: {', '.join(sorted(subs))})"
            if subs and path and not self._is_leaf(path):
                return f"unknown subcommand '{' '.join(path)} {tok}' (known: {', '.join(sorted(subs))})"
            break
        # Global options (e.g. flapii --output) are accepted after any command.
        opts = self.help(path)[1] | self.help(())[1]
        for tok in tokens[i:]:
            if tok in ("|", "&&", ";", ">"):
                break
            if tok.startswith("--"):
                name = tok.split("=", 1)[0]
                if name not in opts and name not in ("--help", "--version"):
                    return f"option {name} not accepted by '{' '.join(path) or '<root>'}'"
        return None

    def _is_leaf(self, path: tuple) -> bool:
        return not self.help(path)[0]


def code_only(text: str) -> str:
    """Keep fenced blocks and inline `code`; blank the prose ("flapi holds the lock" is no command)."""
    out, fenced = [], False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            fenced = not fenced
            out.append("")
        elif fenced:
            out.append(line)
        else:
            out.append(" ".join(f"`{m}`" for m in re.findall(r"`([^`]+)`", line)))
    return "\n".join(out)


def cli_invocations(files: list[Path], binary: str, prose_ok: bool = True) -> list[tuple[Path, int, list[str]]]:
    found = []
    pat = re.compile(rf"(?:^|[\s`$(]){re.escape(binary)}\s+([^`\n]*)")
    if not prose_ok:
        # In docs a command starts a line or a code span (after an optional prompt or
        # `&&`); "a running flapi holds the lock" inside a quoted message is no call.
        pat = re.compile(rf"(?:^\s*(?:[$>]\s+)?|`|&&\s*|\|\s*|\$\()(?:sudo\s+)?(?:[A-Z_][A-Z0-9_]*=\S*\s+)*"
                         rf"(?:uvx\s+--from\s+flapi-io(?:==\S+)?\s+|\S*/)?{re.escape(binary)}\s+([^`\n]*)")
    for f in files:
        text = f.read_text(encoding="utf-8")
        if not prose_ok:
            text = code_only(text)
        for n, line in enumerate(text.splitlines(), 1):
            for m in pat.finditer(line):
                rest = m.group(1).split("#", 1)[0].strip()
                if not rest or rest.startswith(("is ", "binary", "server", "itself")):
                    continue
                try:
                    tokens = shlex.split(rest)
                except ValueError:
                    tokens = rest.split()
                # The command ends at the first shell operator or redirection.
                cut = []
                for t in tokens:
                    if re.match(r"^(\|\|?|&&?|;|\d?>>?.*|<.*|\)+)$", t):
                        break
                    stripped = t.rstrip(";)")
                    if stripped:
                        cut.append(stripped)
                    if t != stripped:
                        break
                tokens = cut
                # `claude mcp add ... flapi http://...` names a server, it is not a flapi call
                if re.search(r"\bmcp\s+add\b[^`\n]*$", line[:m.start() + 1]):
                    continue
                if tokens and re.match(r"^[a-z-]", tokens[0]):
                    found.append((f, n, tokens))
    return found


def check_cli(rep: Report, files: list[Path], name: str, model: HelpModel | None, prose_ok: bool = True):
    if model is None:
        return
    for f, n, tokens in cli_invocations(files, name, prose_ok):
        problem = model.check(tokens)
        where = f"{rel(f)}:{n}"
        if problem:
            rep.fail(where, f"`{name} {' '.join(tokens)}`: {problem}")
        else:
            rep.ok(where, f"{name} {' '.join(tokens[:3])}")


# ----------------------------------------------------------- executable examples

def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_groups(rep: Report, snippets: list[Snippet], flapi: Path):
    groups: dict[str, list[Snippet]] = {}
    for s in snippets:
        if s.tag == "orphan-check":
            rep.fail(f"{rel(s.path)}:{s.line}", "a <!-- flapi: check --> with no tagged block above it")
            continue
        if s.tag in ("config", "endpoint", "template", "file"):
            g = s.attrs.get("group")
            if not g:
                rep.fail(f"{rel(s.path)}:{s.line}", f"`flapi: {s.tag}` needs group=")
                continue
            if s.path.is_relative_to(PLUGIN / "skills"):
                skill = s.path.relative_to(PLUGIN).parts[1]
            elif s.path.is_relative_to(GUIDES):
                skill = f"guide:{s.path.stem}"        # every guide is its own namespace
            else:
                skill = s.path.parent.name
            groups.setdefault(f"{skill}/{g}", []).append(s)
    for name, members in sorted(groups.items()):
        run_group(rep, name, members, flapi)


def strip_tag(body: str) -> str:
    lines = body.splitlines(keepends=True)
    return "".join(lines[1:]) if lines and TAG.match(lines[0]) else body


def run_group(rep: Report, name: str, members: list[Snippet], flapi: Path):
    where = f"group {name} ({rel(members[0].path)}:{members[0].line})"
    with tempfile.TemporaryDirectory(prefix="flapi-skill-") as tmp:
        root = Path(tmp)
        shutil.copytree(SUPPORT / "fixture", root, dirs_exist_ok=True)
        # Examples use the natural relative paths ./data/customers.parquet and
        # ./data/northwind.sqlite; link instead of copying 25 MB per group.
        (root / "data").symlink_to(REPO / "examples" / "data", target_is_directory=True)
        (root / "sqls").mkdir(exist_ok=True)
        checks = []
        # A guide's reader never sees the fixture config, so a guide group brings its own.
        if members[0].path.is_relative_to(GUIDES) and not any(s.tag == "config" for s in members):
            rep.fail(where, "a guide group needs its own `flapi: config` block (the reader has no fixture)")
            return
        for s in members:
            body = strip_tag(s.body)
            checks.extend(s.checks)
            for line in body.splitlines():   # inline check lines (skills), in any block kind
                t = TAG.match(line)
                if t and t.group(1) in ("check", "check-mcp"):
                    checks.append(("mcp " if t.group(1) == "check-mcp" else "") + t.group(2).strip())
            if s.tag == "config":
                (root / "flapi.yaml").write_text(body)
                continue
            target = s.attrs.get("file")
            if not target:
                rep.fail(f"{rel(s.path)}:{s.line}", f"`flapi: {s.tag}` needs file=")
                continue
            base = root if s.tag == "file" else root / "sqls"
            dest = base / target
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(body)
        # `env="NAME=value OTHER=value"` on any tag of the group: what a guide tells the reader to export.
        group_env = dict(kv.split("=", 1) for m in members for kv in shlex.split(m.attrs.get("env", "")) if "=" in kv)
        env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", "FLAPI_NO_TELEMETRY": "1", **group_env}
        proc = subprocess.run([str(flapi), "-c", "flapi.yaml", "--validate-config"], cwd=root,
                              capture_output=True, text=True, timeout=120, env=env)
        out = proc.stdout + proc.stderr
        # SECURITY WARNINGS goes to stderr as a banner, not a log line.
        # A group may accept specific auditor codes it demonstrates on purpose
        # (`allow=MCP_UNAUTHENTICATED_TOOLS` on any of its tags), never others.
        allowed = {c for m in members for c in m.attrs.get("allow", "").split(",") if c}
        security_codes = set(re.findall(r"^\[([A-Z_]+)\]", out, re.M))
        unexpected_security = security_codes - allowed
        log_warned = re.search(r"(?im)^\s*(⚠|warning)|\[WARNING", out)
        warned = log_warned or unexpected_security
        if proc.returncode != 0 or warned:
            rep.fail(where, "flapi --validate-config: " + " | ".join(
                l.strip() for l in out.splitlines()
                if re.search(r"(?i)error|warn|✗|⚠", l) or re.match(r"^\[[A-Z_]+\]", l))[:1500])
            return
        rep.ok(where, "validate-config")
        if checks:
            run_checks(rep, where, root, flapi, checks, env)


CHECK = re.compile(r"^(GET|POST|PUT|PATCH|DELETE)\s+(\S+)(?:\s+body=(\{.*?\}))?(?:\s+user=(\S+))?(?:\s+header=(\S+?):(\S+))?"
                   r"\s*->\s*(\d{3})(?:\s+contains\s+(?:\"(.*)\"|'(.*)'))?$")
MCP_CHECK = re.compile(r"^mcp\s+([A-Za-z0-9_.-]+)(?:\s+(\{.*?\}))?(?:\s+user=(\S+))?"
                       r"\s*->\s*(ok|error|\d{3})(?:\s+contains\s+(?:\"(.*)\"|'(.*)'))?$")


def run_one_check(rep: Report, where: str, root: Path, base: str, check: str, log):
    """One `# flapi: check` / `# flapi: check-mcp` line against the live server.

      GET /path [body={json}] [user=name:password] [header=Name:value] -> 200 [contains "text" | contains 'text with "quotes"']
      (the server runs with --config-service-token skill-check-token: header=X-Config-Token:skill-check-token)
      (check-mcp) tool_name [{arguments}] [user=name:password] -> ok|error|401 [contains "text"]
    """
    import base64
    mcp = MCP_CHECK.match(check)
    rest = None if mcp else CHECK.match(check)
    if not mcp and not rest:
        rep.fail(where, f"malformed check: {check!r}")
        return
    if mcp:
        tool, args, user, expect, needle, needle_sq = mcp.groups()
        needle = needle or needle_sq
        method, url = "POST", "/mcp/jsonrpc"
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                           "params": {"name": tool, "arguments": json.loads(args or "{}")}})
    else:
        method, url, body, user, hname, hvalue, expect, needle, needle_sq = rest.groups()
        needle = needle or needle_sq
    headers = {"Content-Type": "application/json"} if body else {}
    if not mcp and hname:
        headers[hname] = hvalue
    if user:
        headers["Authorization"] = "Basic " + base64.b64encode(user.encode()).decode()
    req = urllib.request.Request(base + url, method=method, data=body.encode() if body else None, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            code, text = r.status, r.read().decode(errors="replace")
    except urllib.error.HTTPError as exc:
        code, text = exc.code, exc.read().decode(errors="replace")
    except (urllib.error.URLError, OSError) as exc:
        code, text = -1, str(exc)
    label = f"MCP {mcp.group(1)}" if mcp else f"{method} {url}"
    if mcp and expect in ("ok", "error"):
        try:
            result = json.loads(text).get("result") or {}
            got = "error" if (code != 200 or result.get("isError") or "error" in json.loads(text)) else "ok"
        except ValueError:
            got = f"unparsable ({code})"
    else:
        got = str(code)
    problem = None
    if got != expect:
        problem = f"{label} -> {got}, expected {expect}: {text[:300]}"
    elif needle and needle not in text:
        problem = f"{label} -> {got}, but the body lacks {needle!r}: {text[:300]}"
    if problem:
        log.flush()
        tail = (root / "server.log").read_text(errors="replace")[-800:]
        rep.fail(where, f"{problem}\n--- server log tail ---\n{tail}")
    else:
        rep.ok(where, f"{label} -> {got}")


def run_checks(rep: Report, where: str, root: Path, flapi: Path, checks: list[str], env: dict):
    port = free_port()
    log = (root / "server.log").open("w")
    server = subprocess.Popen([str(flapi), "-c", "flapi.yaml", "-p", str(port), "--config-service",
                               "--config-service-token", "skill-check-token"],
                              cwd=root, stdout=log, stderr=subprocess.STDOUT, env=env,
                              start_new_session=True)
    base = f"http://127.0.0.1:{port}"
    try:
        deadline = time.time() + 90
        while time.time() < deadline:
            try:
                with urllib.request.urlopen(f"{base}/health/live", timeout=2):
                    break
            except (urllib.error.URLError, OSError):
                if server.poll() is not None:
                    break
                time.sleep(0.3)
        # caches warm asynchronously; give /health a chance to report ready
        for _ in range(100):
            try:
                with urllib.request.urlopen(f"{base}/health", timeout=2) as r:
                    if json.loads(r.read() or b"{}").get("status") in ("ready", "ok", "healthy"):
                        break
            except (urllib.error.URLError, OSError, ValueError):
                pass
            time.sleep(0.3)
        for check in checks:
            run_one_check(rep, where, root, base, check, log)
    finally:
        stop_group(server)
        log.close()


# ---------------------------------------------------------------------- main

def resolve_flapii(arg: str | None) -> list[str] | None:
    spec = arg or os.environ.get("FLAPII_BIN")
    if spec:
        # `node cli/dist/index.js` is relative to where check_skills runs, but the
        # Quick Start runs in a temp dir: make every existing path absolute.
        return [str(Path(t).resolve()) if ("/" in t and Path(t).exists()) else t for t in shlex.split(spec)]
    if shutil.which("flapii"):
        return ["flapii"]
    dist = REPO / "cli" / "dist" / "index.js"
    if dist.exists() and shutil.which("node"):
        return ["node", str(dist)]
    return None


def set_version(version: str) -> int:
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        print(f"--set-version: {version!r} is not X.Y.Z (no leading v)", file=sys.stderr)
        return 2
    manifest = PLUGIN / ".claude-plugin" / "plugin.json"
    data = json.loads(manifest.read_text())
    data["version"] = version
    manifest.write_text(json.dumps(data, indent=2) + "\n")
    for skill in sorted((PLUGIN / "skills").glob("*/SKILL.md")):
        text = skill.read_text(encoding="utf-8")
        text = re.sub(r"(?m)^version: .*$", f"version: {version}", text, count=1)
        text = re.sub(r"\*\*flAPI:\*\* v[0-9.]+", f"**flAPI:** v{version}", text)
        skill.write_text(text, encoding="utf-8")
    for doc in REFERENCE_DOCS:
        text = doc.read_text(encoding="utf-8")
        doc.write_text(re.sub(r"\*\*flAPI Version:\*\* v[0-9.]+", f"**flAPI Version:** v{version}", text),
                       encoding="utf-8")
    for path in CLI_MANIFESTS:
        data = json.loads(path.read_text(encoding="utf-8"))
        for entry in cli_versions(data):
            entry["version"] = version
        path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    text = DEPLOY_README.read_text(encoding="utf-8")
    DEPLOY_README.write_text(IMAGE_TAG.sub(rf"\g<1>{version}", text), encoding="utf-8")
    print(f"stamped plugin version {version}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--flapi", default=str(REPO / "build" / "release" / "flapi"))
    ap.add_argument("--flapii", default=None, help="command for the flapii CLI (default: PATH or cli/dist)")
    ap.add_argument("--static-only", action="store_true", help="skip everything that needs a binary")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--set-version", metavar="X.Y.Z",
                    help="release prep: stamp plugin.json, SKILL.md versions and banners, then exit")
    args = ap.parse_args()

    if args.set_version:
        return set_version(args.set_version)

    if yaml is None:
        print("check_skills: PyYAML is required (pip install pyyaml)", file=sys.stderr)
        return 2

    rep = Report(verbose=args.verbose)
    files = plugin_markdown()
    snippets = [s for f in files for s in extract_snippets(f)]
    # Guides carry runnable examples too: their yaml keys are checked and their
    # tagged groups run like the skills'.
    guide_snippets = [s for f in sorted(GUIDES.glob("*.md")) for s in extract_snippets(f)]

    version = check_manifests(rep)
    check_versions(rep, version)
    check_yaml_keys(rep, snippets + guide_snippets, parser_keys())
    check_guide_tags(rep, guide_snippets)
    check_guide_checks_visible(rep, guide_snippets)
    check_forbidden(rep, files)
    check_template_vars(rep, files, cache_template_vars())

    # The Readme and docs/ teach the same facts, so they get the same checks,
    # minus the runnable groups (their examples are not tagged).
    docs = doc_markdown()
    check_forbidden(rep, docs)
    check_template_vars(rep, docs, cache_template_vars())
    check_links(rep, docs + files)

    if not args.static_only:
        # Resolved now: groups run with cwd set to a temp project directory.
        flapi = Path(args.flapi).resolve()
        if not flapi.exists():
            rep.fail("flapi", f"{flapi} not found; build it (make release) or pass --static-only")
        else:
            flapi_help = HelpModel([str(flapi)], "argparse")
            check_cli(rep, files, "flapi", flapi_help)
            check_cli(rep, docs, "flapi", flapi_help, prose_ok=False)
            run_groups(rep, snippets + guide_snippets, flapi)
        flapii = resolve_flapii(args.flapii)
        if flapii is None:
            rep.fail("flapii", "CLI not found (PATH, FLAPII_BIN, or cli/dist after `npm run build`)")
        else:
            flapii_help = HelpModel(flapii, "commander")
            check_cli(rep, files, "flapii", flapii_help)
            check_cli(rep, docs, "flapii", flapii_help, prose_ok=False)
            if flapi.exists():
                run_quickstart(rep, flapi, flapii)

    # Claude Code's own validator, when the CLI is installed (it is not in CI).
    if not args.static_only and shutil.which("claude"):
        for target in (PLUGIN, REPO):
            proc = subprocess.run(["claude", "plugin", "validate", str(target)], capture_output=True,
                                  text=True, timeout=120)
            if proc.returncode != 0 or "Validation passed" not in proc.stdout + proc.stderr:
                rep.fail(f"claude plugin validate {rel(target) or '.'}", (proc.stdout + proc.stderr)[-1500:])
            else:
                rep.ok(f"claude plugin validate {rel(target) or '.'}")

    for line in rep.failures:
        print(line)
    print(f"check_skills: {rep.passes} passed, {len(rep.failures)} failed "
          f"({len(files)} plugin files, {len(docs)} doc files, {len(snippets)} snippets)")
    return 1 if rep.failures else 0


if __name__ == "__main__":
    sys.exit(main())
