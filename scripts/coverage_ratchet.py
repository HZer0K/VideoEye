#!/usr/bin/env python3
"""覆盖率棘轮: 按模块比较当前覆盖率与已提交基线，只允许"不下滑"。

为什么需要它
============
CI 的 coverage job 从建起来那天起就是 report-only —— 注释里写得很清楚："基线未知时
挂 fail-under 只会逼着大家把阈值改成 0"。问题是基线拿到之后也没人收紧，于是这份
报告永远只是 artifact 里的一个数字，删掉一半测试也没人红。

这里不设"绝对值门槛"（那个数只能拍脑袋），而是**棘轮**:

    当前覆盖率 < 基线 - tolerance  ->  红
    当前覆盖率 >= 基线 - tolerance ->  绿

基线文件随代码提交，`--update` 重新生成。分母变化（新增文件）会让覆盖率自然波动，
所以留一个 tolerance（默认 0.5 个百分点），避免每次加文件都要改基线。

基线怎么来
==========
本机没有 gcov / gcovr 时跑不了，所以首次由 CI 生成候选文件（与性能基线的做法一致）:

    1) 正常跑 coverage job，本脚本发现基线文件不存在时：
       - 打印 ::warning:: 说明门禁本轮未生效；
       - 把当前结果写成候选文件（--candidate-out，默认 coverage-baseline-candidate.json）；
       - 退出 0，不拦 job。
    2) 从 artifact 下载候选文件，人工确认后 `git add` 到 --baseline 指定的路径。
    3) 之后的每次运行就是真正的棘轮门禁。

用法:
    python3 scripts/coverage_ratchet.py --json coverage.json \
        --baseline tests/coverage/baseline_linux.json
    python3 scripts/coverage_ratchet.py --json coverage.json \
        --baseline tests/coverage/baseline_linux.json --update

退出码: 0 通过（含首次生成候选），1 覆盖率下滑 / 输入缺失，2 参数错误。
"""
from __future__ import annotations

import argparse
import json
import os
import sys

SCHEMA = 1
DEFAULT_TOLERANCE_PP = 0.5
# 只看这些顶层：tests/third_party/build 不该进分母。
MODULE_TOPS = ("core", "ui", "infrastructure")


def module_of(path: str) -> str | None:
    """core/analysis/foo.cpp -> core/analysis；ui/foo.cpp -> ui。"""
    rel = (path or "").replace("\\", "/").lstrip("./")
    parts = [p for p in rel.split("/") if p]
    if not parts or parts[0] not in MODULE_TOPS:
        return None
    if parts[0] == "core" and len(parts) > 1:
        return "core/" + parts[1]
    return parts[0]


def read_gcovr_json(path: str) -> dict[str, dict[str, int]]:
    """gcovr --json -> {module: {"covered": n, "total": n}}。"""
    with open(path, "r", encoding="utf-8") as fh:
        data = json.load(fh)
    files = data.get("files")
    if not isinstance(files, list):
        raise ValueError("不是 gcovr --json 的输出：缺少 files 数组")

    modules: dict[str, dict[str, int]] = {}
    for item in files:
        if not isinstance(item, dict):
            continue
        module = module_of(str(item.get("file", "")))
        if not module:
            continue
        covered = int(item.get("line_covered", 0) or 0)
        total = int(item.get("line_total", 0) or 0)
        if total <= 0:
            continue
        bucket = modules.setdefault(module, {"covered": 0, "total": 0})
        bucket["covered"] += covered
        bucket["total"] += total
    return modules


def percentages(modules: dict[str, dict[str, int]]) -> dict[str, float]:
    out = {}
    for name, bucket in modules.items():
        total = bucket["total"]
        if total <= 0:
            continue
        out[name] = round(100.0 * bucket["covered"] / total, 2)
    return dict(sorted(out.items()))


def overall(modules: dict[str, dict[str, int]]) -> float:
    covered = sum(b["covered"] for b in modules.values())
    total = sum(b["total"] for b in modules.values())
    return round(100.0 * covered / total, 2) if total else 0.0


def make_baseline(modules: dict[str, dict[str, int]]) -> dict:
    pct = percentages(modules)
    return {
        "schema": SCHEMA,
        "note": "按模块的行覆盖率基线（gcovr --json）。--update 重新生成；分母变化时靠 tolerance 吸收。",
        "tolerance_pp": DEFAULT_TOLERANCE_PP,
        "overall": overall(modules),
        "modules": pct,
    }


def compare(current: dict[str, float], current_overall: float, baseline: dict,
            tolerance: float) -> tuple[list[str], list[str]]:
    """返回 (下滑项, 说明项)。每项形如 "core/analysis: 61.20% < 基线 63.40%"。"""
    regressions = []
    notes = []
    base_modules = baseline.get("modules") or {}
    for name, base_value in base_modules.items():
        if name not in current:
            notes.append("%s 在当前结果里不存在（模块被删或改名），跳过比较" % name)
            continue
        floor = float(base_value) - tolerance
        if current[name] < floor:
            regressions.append("%s: %.2f%% < 基线 %.2f%%（容差 %.2f）"
                               % (name, current[name], float(base_value), tolerance))
    for name in current:
        if name not in base_modules:
            notes.append("%s 不在基线里（新模块），本次不参与比较" % name)
    base_overall = baseline.get("overall")
    if isinstance(base_overall, (int, float)):
        floor = float(base_overall) - tolerance
        if current_overall < floor:
            regressions.append("整体: %.2f%% < 基线 %.2f%%（容差 %.2f）"
                               % (current_overall, float(base_overall), tolerance))
    return regressions, notes


def _write_json(path: str, payload: dict) -> None:
    directory = os.path.dirname(os.path.abspath(path))
    if directory and not os.path.isdir(directory):
        os.makedirs(directory, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, ensure_ascii=False, indent=2, sort_keys=True)
        fh.write("\n")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="覆盖率棘轮（按模块只允许不下滑）")
    ap.add_argument("--json", required=True, help="gcovr --json 的输出")
    ap.add_argument("--baseline", required=True, help="已提交的基线文件")
    ap.add_argument("--tolerance", type=float, default=None, help="允许下滑的百分点（默认取基线里的值）")
    ap.add_argument("--update", action="store_true", help="用当前结果重写基线")
    ap.add_argument("--candidate-out", default="coverage-baseline-candidate.json",
                    help="基线不存在时写出候选文件的路径")
    args = ap.parse_args(argv)

    if not os.path.isfile(args.json):
        print("::error::覆盖率结果不存在（%r）：gcovr 那一步没落盘？" % args.json)
        return 1

    try:
        modules = read_gcovr_json(args.json)
    except (OSError, ValueError) as exc:
        print("::error::读取覆盖率结果失败：%s" % exc)
        return 1
    if not modules:
        print("::error::覆盖率结果里没有任何 core/ui/infrastructure 文件，分母为空")
        return 1

    current = percentages(modules)
    current_overall = overall(modules)

    if args.update:
        payload = make_baseline(modules)
        if args.tolerance is not None:
            payload["tolerance_pp"] = args.tolerance
        _write_json(args.baseline, payload)
        print("已更新覆盖率基线: %s（整体 %.2f%%）" % (args.baseline, current_overall))
        return 0

    if not os.path.isfile(args.baseline):
        payload = make_baseline(modules)
        _write_json(args.candidate_out, payload)
        print("## 覆盖率棘轮")
        print("")
        print("::warning::基线文件 %s 不存在，本轮不判红；候选基线已写到 %s。"
              "确认后提交到 %s，之后才会真正拦截。"
              % (args.baseline, args.candidate_out, args.baseline))
        print("")
        print("当前整体行覆盖率：%.2f%%" % current_overall)
        for name, value in current.items():
            print("- %s: %.2f%%" % (name, value))
        return 0

    try:
        with open(args.baseline, "r", encoding="utf-8") as fh:
            baseline = json.load(fh)
    except (OSError, ValueError) as exc:
        print("::error::读取基线失败：%s" % exc)
        return 1

    tolerance = args.tolerance
    if tolerance is None:
        tolerance = float(baseline.get("tolerance_pp", DEFAULT_TOLERANCE_PP))

    regressions, notes = compare(current, current_overall, baseline, tolerance)

    print("## 覆盖率棘轮")
    print("")
    print("整体行覆盖率：当前 %.2f%%，基线 %.2f%%（容差 %.2f 个百分点）"
          % (current_overall, float(baseline.get("overall", 0.0)), tolerance))
    print("")
    print("| 模块 | 当前 | 基线 |")
    print("| --- | --- | --- |")
    base_modules = baseline.get("modules") or {}
    for name, value in current.items():
        base_value = base_modules.get(name)
        print("| %s | %.2f%% | %s |" % (name, value,
                                        ("%.2f%%" % float(base_value)) if base_value is not None else "（新增）"))
    for note in notes:
        print("")
        print("注：%s" % note)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        try:
            with open(summary, "a") as fh:
                fh.write("## 覆盖率棘轮\n\n整体：当前 %.2f%%，基线 %.2f%%\n"
                         % (current_overall, float(baseline.get("overall", 0.0))))
        except OSError:
            pass

    if regressions:
        print("")
        for item in regressions:
            print("::error::覆盖率下滑：%s" % item)
        return 1

    print("")
    print("覆盖率棘轮通过（无模块跌破基线）。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
