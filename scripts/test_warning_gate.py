#!/usr/bin/env python3
"""warning_gate.py 的判别力自测。

门禁最危险的失效方式是**静默变绿**：diff 区间算错、路径归一化写垮，命中就悄悄漏掉，
而 CI 一直是绿的。所以这里不测"能不能跑"，只测判据的判别力：

    case 1  改动行上的 GCC 告警           -> 红
    case 2  同一文件里未改动行上的告警     -> 绿（存量不算本次引入）
    case 3  未改动文件里的告警            -> 绿
    case 4  新增文件里的 MSVC 告警        -> 红（整份文件都算新增）
    case 5  构建日志不存在                -> 红（不能静默放行）

每个场景在临时 git 仓库里造一次真实提交，跑一遍 main()，断言退出码。

用法:
    python scripts/test_warning_gate.py
退出码: 全部通过 0，任一断言失败 1。
"""
from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GATE_PATH = os.path.join(HERE, "warning_gate.py")


def _load_gate():
    spec = importlib.util.spec_from_file_location("warning_gate", GATE_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _git(ws: str, *args: str) -> str:
    proc = subprocess.run(["git", *args], cwd=ws, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError("git %s: %s" % (" ".join(args), proc.stderr))
    return proc.stdout.strip()


def _commit(ws: str, message: str) -> str:
    _git(ws, "add", "-A")
    _git(ws, "commit", "-q", "-m", message)
    return _git(ws, "rev-parse", "HEAD")


def _run(gate, log_path: str, ws: str, base: str | None) -> int:
    argv = ["--log", log_path, "--workspace", ws]
    if base is not None:
        argv += ["--base", base]
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(buf):
        code = gate.main(argv)
    return code


def _write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)


def _prepare(ws: str) -> None:
    _git(ws, "init", "-q")
    _git(ws, "config", "user.email", "test@example.com")
    _git(ws, "config", "user.name", "gate test")
    _git(ws, "config", "core.autocrlf", "false")


def main() -> int:
    gate = _load_gate()
    failures = []

    def check(name: str, got: int, want: int) -> None:
        status = "PASS" if got == want else "FAIL"
        print("[%s] %s (exit=%d, want=%d)" % (status, name, got, want))
        if got != want:
            failures.append(name)

    with tempfile.TemporaryDirectory() as ws:
        _prepare(ws)
        src = os.path.join(ws, "core", "demo")
        os.makedirs(src)
        target = os.path.join(src, "demo.cpp")
        other = os.path.join(src, "other.cpp")
        _write(target, "int a = 1;\nint b = 2;\nint c = 3;\n")
        _write(other, "int e = 1;\n")
        base = _commit(ws, "base")

        # 改动: 追加第 4 行；第 2 行保持原样。
        _write(target, "int a = 1;\nint b = 2;\nint c = 3;\nint d = d;\n")
        head = _commit(ws, "change")

        def log_with(text: str, name: str) -> str:
            path = os.path.join(ws, name)
            _write(path, text)
            return path

        # case 1: 告警落在新增行 4
        path = log_with("%s(4): warning C4700: uninitialized local variable 'd' used\n" % target,
                        "case1.log")
        check("改动行上的 MSVC 告警判红", _run(gate, path, ws, base), 1)

        # case 2: 告警落在未改动的第 2 行
        path = log_with("%s:2:5: warning: unused variable 'b' [-Wunused-variable]\n" % target,
                        "case2.log")
        check("未改动行上的告警放行", _run(gate, path, ws, base), 0)

        # case 3: 告警在未改动文件里（other.cpp 只存在于基线提交里）
        path = log_with("%s:1:5: warning: unused variable 'e' [-Wunused-variable]\n" % other,
                        "case3.log")
        check("未改动文件里的告警放行", _run(gate, path, ws, base), 0)

        # case 4: 新增文件（整份文件都是新增行）
        fresh = os.path.join(src, "fresh.cpp")
        _write(fresh, "int f = 1;\n")
        _commit(ws, "add fresh")
        path = log_with("%s(1): warning C4101: 'f': unreferenced local variable\n" % fresh,
                        "case4.log")
        check("新增文件里的告警判红", _run(gate, path, ws, base), 1)

        # case 5: 日志缺失
        check("日志缺失判红", _run(gate, os.path.join(ws, "missing.log"), ws, base), 1)

        # case 6: push 事件的 before 只存在于事件 JSON 里（环境变量没有这个值）
        event = os.path.join(ws, "event.json")
        _write(event, json.dumps({"before": base}))
        path = log_with("%s:4:1: warning: unused variable 'd' [-Wunused-variable]\n" % target,
                        "case6.log")
        saved = {k: os.environ.get(k) for k in
                 ("GITHUB_EVENT_PATH", "GITHUB_EVENT_NAME", "GITHUB_EVENT_BEFORE")}
        os.environ["GITHUB_EVENT_PATH"] = event
        os.environ.pop("GITHUB_EVENT_NAME", None)
        os.environ.pop("GITHUB_EVENT_BEFORE", None)
        try:
            check("事件 JSON 里的 before 生效", _run(gate, path, ws, None), 1)
        finally:
            for key, value in saved.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value

        # sanity: 干净日志放行
        path = log_with("", "clean.log")
        check("干净日志放行", _run(gate, path, ws, base), 0)

    if failures:
        print("\n失败: " + ", ".join(failures))
        return 1
    print("\n全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
