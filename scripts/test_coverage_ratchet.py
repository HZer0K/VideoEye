#!/usr/bin/env python3
"""coverage_ratchet.py 的判别力自测。

棘轮门禁最容易坏在"比较方向"和"首次运行"两处：

    比较写反 -> 覆盖率涨了判红、跌了判绿，没人会发现；
    首次直接判红 -> 基线还不存在时把整条 CI 卡死，最后只能被删掉。

所以这里把四种状态钉死：无基线、持平、真下滑、容差内的正常波动。

用法:
    python scripts/test_coverage_ratchet.py
退出码: 全部通过 0，任一断言失败 1。
"""
from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT_PATH = os.path.join(HERE, "coverage_ratchet.py")


def _load():
    spec = importlib.util.spec_from_file_location("coverage_ratchet", SCRIPT_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _write(path: str, payload) -> None:
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh)


def _coverage(analysis_covered: int, analysis_total: int,
              qc_covered: int, qc_total: int) -> dict:
    return {
        "files": [
            {"file": "core/analysis/a.cpp", "line_covered": analysis_covered,
             "line_total": analysis_total},
            {"file": "core/qc/b.cpp", "line_covered": qc_covered, "line_total": qc_total},
            {"file": "ui/c.cpp", "line_covered": 10, "line_total": 10},
            {"file": "tests/unit/d.cpp", "line_covered": 0, "line_total": 100},
        ]
    }


def _run(module, argv: list[str]) -> int:
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(buf):
        return module.main(argv)


def main() -> int:
    module = _load()
    failures = []

    def check(name: str, got: int, want: int) -> None:
        print("[%s] %s (exit=%d, want=%d)" % ("PASS" if got == want else "FAIL", name, got, want))
        if got != want:
            failures.append(name)

    with tempfile.TemporaryDirectory() as tmp:
        cov = os.path.join(tmp, "coverage.json")
        baseline = os.path.join(tmp, "baseline.json")
        candidate = os.path.join(tmp, "candidate.json")
        _write(cov, _coverage(50, 100, 30, 100))

        # case 1: 基线不存在 -> 不判红，写候选
        check("无基线时放行",
              _run(module, ["--json", cov, "--baseline", baseline,
                            "--candidate-out", candidate]), 0)
        check("候选文件已生成", 0 if os.path.isfile(candidate) else 1, 0)
        with open(candidate, encoding="utf-8") as fh:
            seed = json.load(fh)
        check("候选包含 core/analysis", 0 if "core/analysis" in seed["modules"] else 1, 0)
        check("候选排除 tests", 0 if all(not m.startswith("tests") for m in seed["modules"]) else 1, 0)

        # case 2: 基线更高 -> 红
        _write(baseline, {"schema": 1, "tolerance_pp": 0.5, "overall": 99.0,
                          "modules": {"core/analysis": 90.0}})
        check("覆盖率下滑判红", _run(module, ["--json", cov, "--baseline", baseline]), 1)

        # case 3: 基线持平 -> 绿
        _write(baseline, {"schema": 1, "tolerance_pp": 0.5, "overall": seed["overall"],
                          "modules": seed["modules"]})
        check("持平放行", _run(module, ["--json", cov, "--baseline", baseline]), 0)

        # case 4: 下滑 0.4pp，在 0.5pp 容差内 -> 绿
        decreased = {"schema": 1, "tolerance_pp": 0.5, "overall": seed["overall"],
                     "modules": dict(seed["modules"], **{"core/analysis": 50.4})}
        _write(baseline, decreased)
        check("容差内波动放行", _run(module, ["--json", cov, "--baseline", baseline]), 0)

        # case 5: --update 之后按新基线比较 -> 绿
        check("--update 写基线", _run(module, ["--json", cov, "--baseline", baseline,
                                               "--update"]), 0)
        check("更新后可比较", _run(module, ["--json", cov, "--baseline", baseline]), 0)

        # case 6: 输入缺失 -> 红（不能静默变绿）
        check("覆盖率结果缺失判红",
              _run(module, ["--json", os.path.join(tmp, "nope.json"),
                            "--baseline", baseline]), 1)

    if failures:
        print("\n失败: " + ", ".join(failures))
        return 1
    print("\n全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
