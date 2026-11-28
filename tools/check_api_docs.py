#!/usr/bin/env python3
"""Parity check: /api/... routes in src/WebRoutes.cpp vs README.md + docs/*.md.

Reports (a) routes registered in code but not mentioned in README/docs,
(b) /api/... paths mentioned in README/docs but absent from the code,
(c) README API-table rows whose HTTP method is not registered for that path
    (e.g. a row `GET/POST` for a route that only has POST).
Exit 1 on (a) and (c); (b) is only a warning unless --strict.
Known doc-only paths (other firmware, examples) go in IGNORE_DOC_ONLY.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
strict = "--strict" in sys.argv
IGNORE_DOC_ONLY = set()
# Compile-gated lab-only routes (#ifdef DEV_STRESS, never in release envs).
IGNORE_UNDOCUMENTED = {"/api/dev/oom"}

src = "\n".join(p.read_text(encoding="utf-8") for p in [ROOT / "src" / "WebRoutes.cpp", *sorted((ROOT / "src" / "web").glob("*.cpp"))])
code = set(re.findall(
    r'(?:server->on\(\s*(?:AsyncURIMatcher::\w+\(\s*)?|registerTlsTrustRoute\(\s*)"(/api/[A-Za-z0-9_/\-]+)"', src))
# (method, path) pairs. A route registered via registerTlsTrustRoute() is GET+POST.
code_methods = {}
for m in re.finditer(
        r'server->on\(\s*(?:AsyncURIMatcher::\w+\(\s*)?"(/api/[A-Za-z0-9_/\-]+)"\s*\)?\s*,\s*(HTTP_[A-Z]+)', src):
    code_methods.setdefault(m.group(1), set()).add(m.group(2)[5:])
for m in re.finditer(r'registerTlsTrustRoute\(\s*"(/api/[A-Za-z0-9_/\-]+)"', src):
    code_methods.setdefault(m.group(1), set()).update({"GET", "POST"})
code_methods = {re.sub(r'^(/api/config/snapshots)/\d+$', r'\1/:slot', k): v for k, v in code_methods.items()}
# /api/config/snapshots/{0,1,2} are documented as /api/config/snapshots/:slot
code = {re.sub(r'^(/api/config/snapshots)/\d+$', r'\1/:slot', p) for p in code}

docs = [ROOT / "README.md"] + sorted((ROOT / "docs").glob("*.md"))
text = "\n".join(d.read_text(encoding="utf-8") for d in docs if d.exists())
doc_paths = {p.rstrip("/") for p in re.findall(r'(/api/[A-Za-z0-9_/\-]*[A-Za-z0-9_](?:/:slot)?)', text)}

undocumented = sorted(p for p in code if p not in doc_paths and p not in IGNORE_UNDOCUMENTED)
doc_only = sorted(
    p for p in doc_paths - code - IGNORE_DOC_ONLY
    if not any(c.startswith(p + "/") for c in code)  # skip bare prefixes
)
# (c) method check on README table rows: | GET/POST | `/api/x` · `/api/y` | ... |
IGNORE_METHOD_CHECK = set()
method_errors = []
readme = (ROOT / "README.md").read_text(encoding="utf-8")
for row in re.finditer(r'^\|\s*((?:GET|POST|DELETE|PUT)(?:\s*/\s*(?:GET|POST|DELETE|PUT))*)\s*\|([^|]*)\|', readme, re.M):
    methods = {x.strip() for x in row.group(1).split("/")}
    for path in re.findall(r'`(/api/[A-Za-z0-9_/\-]*[A-Za-z0-9_](?:/:slot)?)`', row.group(2)):
        if path in IGNORE_METHOD_CHECK or path not in code_methods:
            continue
        missing = sorted(methods - code_methods[path])
        if missing:
            method_errors.append(f"{path}: README documents {'/'.join(sorted(methods))}, code registers {'/'.join(sorted(code_methods[path]))}")
print(f"routes in code: {len(code)}, paths in docs: {len(doc_paths)}")
print(f"UNDOCUMENTED ({len(undocumented)}):", *undocumented, sep="\n  ")
print(f"DOC-ONLY / absent in code ({len(doc_only)}):", *doc_only, sep="\n  ")
print(f"METHOD MISMATCH ({len(method_errors)}):", *method_errors, sep="\n  ")
sys.exit(1 if undocumented or method_errors or (strict and doc_only) else 0)
