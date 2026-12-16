#!/usr/bin/env python3
"""编译告警门禁: 只拦「本次改动行上新出现的告警」。

为什么需要它
============
CMakeLists 里已经把告警打出来了（VIDEOEYE_COMPILER_WARNINGS，MSVC /W4、
GCC/Clang -Wall -Wextra），但「打出来」和「拦住」是两件事 —— 243k 行存量代码上
的告警没人会逐条翻构建日志。而直接从零开 `-Werror` 又不可行：存量告警一屏，
门一开就红，最后只能被关掉。

所以判据从「全仓零告警」换成「**改动行零告警**」:

    一条告警只有在 (1) 落在本次改动的文件里 且 (2) 行号落在 diff 的新增行区间内
    时才算「本次引入」，判红；其余一律放行。

这个口径有三个好处:
  * 不需要维护基线文件 —— 基线就是 diff 本身，天然随代码走;
  * 存量文件被顺带碰一下不会逼人先清理全文件，只要求别把新告警带进来;
  * 修完告警不需要更新任何快照，下次 diff 里没有那几行就自然放行。

已知边界（刻意不拦，写在这里免得被当成漏洞）:
  * 告警位置落在头文件里（模板实例化、inline 函数）时，头文件不在改动集合里，
    不判红。这类告警的正确修法通常是改调用方，但编译器给的位置在头文件上，
    硬拦会把一切模板改动变成谜题。
  * 只在「测试构建」的 Linux job 上跑。Windows 侧 build.bat 的日志形态没接。

用法:
    python3 scripts/warning_gate.py --log build-warnings.log --workspace "$PWD"
    python3 scripts/warning_gate.py --log build-warnings.log --base origin/main --mode warn

退出码: 0 无新增告警（或 mode=warn），1 有新增告警 / 日志缺失 / 基线无法确定。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys

# 与 sanitizer_gate.py 保持同一套「哪算本仓库源码」的口径。
EXCLUDE_PREFIXES = ("build/", "third_party/", "vcpkg_installed/", "out/", ".git/")
SOURCE_TOPS = ("core/", "ui/", "infrastructure/", "tests/", "tools/", "scripts/", "cmake/")

# GCC/Clang: core/foo.cpp:42:13: warning: ... [-Wxxx]
GCC_WARNING = re.compile(
    r"^(?P<path>.+?):(?P<line>\d+):(?:(?P<col>\d+):)?\s*(?P<sev>warning|error):\s*(?P<msg>.+)$")
# MSVC: D:\repo\core\foo.cpp(42,13): warning C4456: ...
MSVC_WARNING = re.compile(
    r"^(?P<path>.+?)\((?P<line>\d+)(?:,(?P<col>\d+))?\)\s*:\s*(?P<sev>warning|error)\s+"
    r"(?P<code>[A-Za-z]+\d+)?\s*:\s*(?P<msg>.+)$")
# Ninja/CMake 行首可能带时间戳或 `[12/345] ` 之类的进度前缀。
LEADING_NOISE = re.compile(r"^(?:\[\d+/\d+\]\s+)?(?:[\dT:.\-+]+Z?\s+)?")


def project_relative(path: str, workspace: str) -> str | None:
    """本仓库内的相对路径；Qt/系统头/构建目录返回 None。"""
    p = (path or "").strip().replace("\\", "/").strip('"')
    if not p:
        return None
    absolute = p.startswith("/") or re.match(r"^[A-Za-z]:/", p)
    if absolute:
        if not workspace:
            return None
        try:
            rel = os.path.relpath(os.path.normpath(p), os.path.normpath(workspace))
        except ValueError:
            return None
        rel = rel.replace("\\", "/")
        if rel == ".." or rel.startswith("../"):
            return None
    else:
        rel = os.path.normpath(p).replace("\\", "/")
        while rel.startswith("../"):
            rel = rel[3:]
        if not rel.startswith(SOURCE_TOPS):
            return None
    if any(rel.startswith(t) for t in EXCLUDE_PREFIXES):
        return None
    return rel


def parse_warnings(lines, workspace: str) -> list[dict]:
    """从构建日志里抽出本仓库源码的告警（note / 第三方路径一律丢弃）。"""
    out = []
    for raw in lines:
        line = LEADING_NOISE.sub("", raw.rstrip("\n"))
        m = MSVC_WARNING.match(line) or GCC_WARNING.match(line)
        if not m:
            continue
        rel = project_relative(m.group("path"), workspace)
        if not rel:
            continue
        out.append({
            "file": rel,
            "line": int(m.group("line")),
            "severity": m.group("sev"),
            "message": (m.groupdict().get("msg") or "").strip(),
        })
    return out


def _git(workspace: str, *args: str) -> str:
    proc = subprocess.run(["git", *args], cwd=workspace, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError("git %s 失败: %s" % (" ".join(args), proc.stderr.strip()))
    return proc.stdout


def _rev_ok(workspace: str, ref: str) -> bool:
    if not ref:
        return False
    proc = subprocess.run(["git", "rev-parse", "--verify", "--quiet", ref + "^{commit}"],
                          cwd=workspace, capture_output=True, text=True)
    return proc.returncode == 0


def _push_before() -> str:
    """push 事件的 before。环境变量里没有它，只能读事件 JSON。"""
    before = os.environ.get("GITHUB_EVENT_BEFORE", "").strip()
    if before:
        return before
    event_path = os.environ.get("GITHUB_EVENT_PATH", "").strip()
    if not event_path or not os.path.isfile(event_path):
        return ""
    try:
        with open(event_path, "r", encoding="utf-8") as fh:
            payload = json.load(fh)
    except (OSError, ValueError):
        return ""
    return str(payload.get("before", "") or "").strip()


def resolve_base(workspace: str, explicit: str) -> str:
    """与 scripts/ci-changed-files.sh 同一套基线规则，省得两处口径漂移。"""
    if explicit:
        return explicit
    if os.environ.get("GITHUB_EVENT_NAME") == "pull_request":
        ref = os.environ.get("GITHUB_BASE_REF", "").strip()
        if ref:
            base = "origin/" + ref
            if not _rev_ok(workspace, base):
                subprocess.run(["git", "fetch", "--no-tags", "origin", ref],
                               cwd=workspace, capture_output=True, text=True)
                base = "FETCH_HEAD"
            if _rev_ok(workspace, base):
                try:
                    merge_base = _git(workspace, "merge-base", base, "HEAD").strip()
                except RuntimeError:
                    merge_base = ""
                if merge_base:
                    return merge_base
        return ""
    before = _push_before()
    if before and set(before) != {"0"} and _rev_ok(workspace, before):
        return before
    if _rev_ok(workspace, "HEAD~1"):
        return "HEAD~1"
    return ""


def changed_files(workspace: str, base: str) -> tuple[set[str], set[str]]:
    """(改动文件集合, 新增文件集合)。"""
    listing = _git(workspace, "diff", "--name-only", "--diff-filter=ACMR", base, "HEAD")
    changed = {p.strip().replace("\\", "/") for p in listing.splitlines() if p.strip()}
    added = {p.strip().replace("\\", "/")
             for p in _git(workspace, "diff", "--name-only", "--diff-filter=A", base, "HEAD").splitlines()
             if p.strip()}
    return changed, added


def added_ranges(workspace: str, base: str, files: list[str]) -> dict[str, list[tuple[int, int]]]:
    """每个文件的新增行区间 [start, end]（新文件即整份文件）。"""
    if not files:
        return {}
    diff = _git(workspace, "diff", "-U0", "--no-color", base, "HEAD", "--", *files)
    ranges: dict[str, list[tuple[int, int]]] = {}
    current = None
    for line in diff.splitlines():
        if line.startswith("+++ b/"):
            current = line[len("+++ b/"):].strip()
            continue
        if not line.startswith("@@") or current is None:
            continue
        m = re.search(r"\+(\d+)(?:,(\d+))?", line)
        if not m:
            continue
        start = int(m.group(1))
        count = int(m.group(2)) if m.group(2) is not None else 1
        if count > 0:
            ranges.setdefault(current, []).append((start, start + count - 1))
    return ranges


def in_ranges(line: int, ranges: list[tuple[int, int]]) -> bool:
    return any(start <= line <= end for start, end in ranges)


def evaluate(warnings: list[dict], changed: set[str], added: set[str],
             ranges: dict[str, list[tuple[int, int]]]) -> list[dict]:
    hits = []
    for warning in warnings:
        path = warning["file"]
        if path not in changed:
            continue
        if path in added or in_ranges(warning["line"], ranges.get(path, [])):
            hits.append(warning)
    return hits


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="编译告警门禁（只拦改动行上的新增告警）")
    ap.add_argument("--log", required=True, help="构建日志（cmake --build 的 stdout+stderr）")
    ap.add_argument("--workspace", default=os.getcwd())
    ap.add_argument("--base", default="", help="比较基线；留空时按 GitHub Actions 上下文推断")
    ap.add_argument("--mode", default="strict", help="strict（默认）/ warn（只报告不判红）")
    args = ap.parse_args(argv)

    workspace = args.workspace.rstrip("/\\")
    strict = (args.mode or "strict").strip().lower() != "warn"

    # 日志缺失 = 变量没传进步骤 / 构建步骤没把输出落盘。此时若静默放行，
    # 这道门禁就会永远绿，且没人知道它没在跑 —— 宁可红。
    if not os.path.isfile(args.log):
        print("::error::构建日志不存在（%r），告警门禁无法执行" % args.log)
        return 1

    base = resolve_base(workspace, args.base)
    if not base or not _rev_ok(workspace, base):
        print("::error::无法确定比较基线（base=%r）：告警门禁无法判断哪些行是本次新增" % base)
        return 1

    try:
        changed, added = changed_files(workspace, base)
        ranges = added_ranges(workspace, base, sorted(changed))
    except RuntimeError as exc:
        print("::error::%s" % exc)
        return 1

    with open(args.log, "r", errors="replace") as fh:
        warnings = parse_warnings(fh, workspace)

    hits = evaluate(warnings, changed, added, ranges)

    print("## 编译告警（仅统计本仓库源码）")
    print("")
    print("基线：`%s`；改动文件 %d 个；日志内本仓库告警 %d 条；落在改动行上 %d 条。"
          % (base, len(changed), len(warnings), len(hits)))
    if hits:
        print("")
        print("| 位置 | 告警 |")
        print("| --- | --- |")
        for hit in hits[:60]:
            print("| `%s:%d` | %s |" % (hit["file"], hit["line"], hit["message"].replace("|", "\\|")[:160]))
        if len(hits) > 60:
            print("")
            print("（另有 %d 条未列出，见 job 日志）" % (len(hits) - 60))

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        try:
            with open(summary, "a") as fh:
                fh.write("## 编译告警（改动行）\n\n")
                fh.write("- 基线：`%s`\n" % base)
                fh.write("- 改动行上的告警：%d 条\n" % len(hits))
        except OSError:
            pass

    for hit in hits[:20]:
        note = hit["message"].replace("%", "%25").replace("\r", "").replace("\n", " ")[:180]
        print("::error file=%s,line=%d,title=compiler warning::%s" % (hit["file"], hit["line"], note))

    if hits and strict:
        print("")
        print("::error::本次改动在 %d 处引入了编译告警；修掉或改用显式抑制并写明理由。"
              % len(hits))
        return 1
    if hits:
        print("")
        print("告警门禁：%d 条落在改动行上，但 mode=warn，本轮不判红。" % len(hits))
    else:
        print("")
        print("告警门禁：改动行上无新增告警。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
