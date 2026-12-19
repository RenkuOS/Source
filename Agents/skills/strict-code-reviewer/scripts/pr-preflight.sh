#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Local pre-push gate mirroring RenkuOS/Source policy checks, REVIEW.md §2/§4,
# CodeReviewer auto-fail rules, Haiku style checks, and static security traps.

set -euo pipefail

BASE="origin/main"
HEAD="HEAD"
ALLOW_OVERSIZE=0
CHECK_HEADERS=0

usage() {
	cat <<'EOF'
Usage: pr-preflight.sh [options]
  --base <ref>       Base branch/commit (default: origin/main)
  --head <ref>       Head branch/commit to audit (default: HEAD)
  --allow-oversize   Do not fail on more than 1000 changed lines (oversize-approved PRs)
  --check-headers    Double-include test modified/added standalone headers with g++
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--base) BASE="$2"; shift 2 ;;
		--head) HEAD="$2"; shift 2 ;;
		--allow-oversize) ALLOW_OVERSIZE=1; shift ;;
		--check-headers) CHECK_HEADERS=1; shift ;;
		-h|--help) usage; exit 0 ;;
		*) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
	esac
done

python3 - "$BASE" "$HEAD" "$ALLOW_OVERSIZE" "$CHECK_HEADERS" <<'PY'
import os, re, subprocess, sys, tempfile

base, head = sys.argv[1], sys.argv[2]
allow_oversize = sys.argv[3] == "1"
check_headers = sys.argv[4] == "1"

def git(*args):
    return subprocess.check_output(["git", *args], text=True, errors="replace")

fails = []
warns = []

print(f"=== RenkuOS PR Preflight: {base}...{head} ===")

# 1. Diff size check (REVIEW.md §2)
numstat = git("diff", "--numstat", f"{base}...{head}").strip().splitlines()
add_total = del_total = 0
changed_files = []
for line in numstat:
    parts = line.split("\t")
    if len(parts) < 3:
        continue
    a, d, path = parts[0], parts[1], parts[2]
    changed_files.append(path)
    if a != "-" and d != "-":
        add_total += int(a)
        del_total += int(d)

total_lines = add_total + del_total
print(f"[Size] {len(changed_files)} file(s), +{add_total}/-{del_total} ({total_lines} total lines)")
if total_lines > 1000:
    msg = f"Diff is {total_lines} lines (over the 1,000-line REVIEW.md §2 cap; needs split or oversize-approved)"
    if allow_oversize:
        warns.append(msg)
    else:
        fails.append(msg)
elif total_lines > 400:
    warns.append(f"Diff is {total_lines} lines (> 400 routine guideline; ensure single logical change)")

# 2. High-risk REVIEW.md §4 path detection
sec4_prefixes = (
    "src/system/kernel/",
    "src/system/boot/",
    "src/system/runtime_loader/",
)
fs_prefix = "src/add-ons/kernel/file_systems/"
sec4_hits = [f for f in changed_files if f.startswith(sec4_prefixes)]
fs_hits = [f for f in changed_files if f.startswith(fs_prefix)]
non_sec4_hits = [f for f in changed_files if f not in sec4_hits]

if sec4_hits:
    print(f"[§4] Touches {len(sec4_hits)} high-risk core path(s): {', '.join(sec4_hits[:5])}")
    warns.append("Touches REVIEW.md §4 path(s) -> requires 2 write approvals and a Revert Plan in PR body")
    if non_sec4_hits and total_lines > 1000:
        fails.append(f"REVIEW.md §4 path(s) ({sec4_hits[0]}) bundled into an oversize ({total_lines}-line) PR -> split out!")
if fs_hits:
    print(f"[FS] Touches {len(fs_hits)} filesystem path(s) (write paths require 2 approvals under §4; read-only needs 1)")

# 3. Commit hygiene (AGENTS.md / CodeReviewer)
commits = git("rev-list", "--reverse", f"{base}..{head}").strip().splitlines()
print(f"[Commits] Checking {len(commits)} commit(s)...")
ai_author_re = re.compile(r"\b(antigravity|claude|copilot|chatgpt|gemini|openai|anthropic)\b", re.I)

for sha in commits:
    short = sha[:10]
    subject = git("show", "-s", "--format=%s", sha).strip()
    author = git("show", "-s", "--format=%an <%ae>", sha).strip()
    body = git("show", "-s", "--format=%B", sha)

    if len(subject) > 72:
        fails.append(f"Commit {short}: subject is {len(subject)} chars (> 72 limit): {subject!r}")
    if ":" not in subject:
        warns.append(f"Commit {short}: subject lacks 'subsystem: ' prefix: {subject!r}")
    if ai_author_re.search(author):
        fails.append(f"Commit {short}: Author must be the human contributor, not AI ({author})")
    if not re.search(r"^Signed-off-by:\s+\S+", body, re.M):
        fails.append(f"Commit {short}: missing Signed-off-by trailer")
    has_ported = bool(re.search(r"^Ported-from:\s+\S+", body, re.M))
    has_ported_lic = bool(re.search(r"^Ported-from-license:\s+\S+", body, re.M))
    if has_ported != has_ported_lic:
        fails.append(f"Commit {short}: Ported-from and Ported-from-license trailers must appear together")

# 4. SPDX header check on all newly added files (including Jamfiles & README.md)
added_files = git("diff", "--name-only", "--diff-filter=A", f"{base}...{head}").strip().splitlines()
text_exts = (".c", ".cpp", ".cc", ".h", ".hpp", ".S", ".s", ".sh", ".py", ".md")
for path in added_files:
    bn = os.path.basename(path)
    if bn == "Jamfile" or path.endswith(text_exts):
        content = git("show", f"{head}:{path}")
        head_lines = "\n".join(content.splitlines()[:15])
        if "SPDX-License-Identifier:" not in head_lines:
            fails.append(f"New file missing SPDX-License-Identifier in first 15 lines: {path}")

# 5. Haiku style & static pitfall scan on added C/C++ lines
diff_text = git("diff", "-U0", f"{base}...{head}", "--", "*.c", "*.cpp", "*.cc", "*.h", "*.hpp")
cur_file = None
cur_line = 0
long_lines = []
trailing_ops = []
sec_hits = []

for raw in diff_text.splitlines():
    if raw.startswith("+++ b/"):
        cur_file = raw[6:]
        continue
    if raw.startswith("@@ "):
        m = re.search(r"\+(\d+)", raw)
        cur_line = int(m.group(1)) if m else 0
        continue
    if raw.startswith("+") and not raw.startswith("+++"):
        code = raw[1:]
        expanded = code.expandtabs(4)
        stripped = code.strip()
        is_comment = stripped.startswith(("//", "/*", "*"))
        if cur_file and not is_comment and "http://" not in code and "https://" not in code:
            if len(expanded) > 100 and '"' not in code:
                long_lines.append(f"{cur_file}:{cur_line} ({len(expanded)} cols)")
            if re.search(r"(\&\&|\|\|)\s*$", code):
                trailing_ops.append(f"{cur_file}:{cur_line}")
        if cur_file and not is_comment:
            if "ReturnAddress().Team()" in code:
                sec_hits.append(f"{cur_file}:{cur_line}: ReturnAddress().Team() is caller-controlled (not authenticated IPC)")
            if re.search(r"\b(strcpy|strcat|sprintf)\s*\(", code):
                sec_hits.append(f"{cur_file}:{cur_line}: unbounded C string op (prefer strlcpy/strlcat/snprintf)")
            if "open_module_list_etc(" in code and "device_manager.cpp" in cur_file:
                sec_hits.append(f"{cur_file}:{cur_line}: avoid post-boot open_module_list_etc() in device_manager")
        cur_line += 1

if long_lines:
    warns.append(f"{len(long_lines)} added C/C++ line(s) exceed 100 cols (Haiku limit): {', '.join(long_lines[:5])}")
if trailing_ops:
    warns.append(f"{len(trailing_ops)} line(s) end with &&/|| (Haiku puts operators at line start): {', '.join(trailing_ops[:5])}")
for hit in sec_hits[:10]:
    warns.append(f"[Security/Trap] {hit}")

# 6. Optional double-inclusion check for standalone headers
if check_headers:
    hdrs = [f for f in changed_files if f.endswith((".h", ".hpp")) and os.path.exists(f)]
    for h in hdrs:
        with tempfile.NamedTemporaryFile("w", suffix=".cpp", delete=False) as tf:
            tf.write(f'#include "{os.path.abspath(h)}"\n#include "{os.path.abspath(h)}"\n')
            tpath = tf.name
        try:
            rc = subprocess.run(["g++", "-fsyntax-only", "-Werror", tpath],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if rc.returncode != 0:
                warns.append(f"Header double-include check skipped/failed for {h} (may need Haiku include paths)")
        finally:
            os.unlink(tpath)

print()
if warns:
    print(f"WARNINGS ({len(warns)}):")
    for w in warns:
        print(f"  WARN: {w}")
if fails:
    print(f"FAILURES ({len(fails)}):")
    for f in fails:
        print(f"  FAIL: {f}")
    sys.exit(1)

print("PREFLIGHT PASS: zero blocking policy/hygiene failures.")
PY
