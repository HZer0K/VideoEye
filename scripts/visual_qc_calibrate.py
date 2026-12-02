#!/usr/bin/env python3
"""视觉 QC 阈值标定：把 visual_qc_probe 落盘的 CSV 汇总成"误报率"报表。

为什么需要它
------------
模糊 / 曝光 / 色偏 / 块效应这几条判定用的是无参考常数阈值，阈值合不合适只能拿
"合法素材该不该报"来量。探针（tools/visual_qc_probe）负责跑与落盘，本脚本负责
把结果收敛成几个可比较的数字：

  * 结论分布（通过 / 警告 / 不通过）—— 一个默认模板在合法素材上的通过率；
  * 每个缺陷类型的命中文件数 —— 谁在误报、误报多少；
  * 硬判定（扣分）与待复核（不扣分）分开统计 —— 只有硬判定会影响验收；
  * 逐帧指标的分位数 —— 下次调阈值时看"阈值落在分布的哪个位置"。

用法
----
  visual_qc_probe --root <语料根> --index <根>/INDEX.tsv --limit 150 \
                  --files out/files.csv --defects out/defects.csv
  python scripts/visual_qc_calibrate.py --files out/files.csv --defects out/defects.csv

探针会把问题明细写在 defects.csv 旁边，名字是 defects 去掉 `_defects` 再加
`_issues`（例如 `b150_defects.csv` -> `b150_issues.csv`），脚本自动找它；早期版本
统一写 `visual_qc_issues.csv`，作为兜底也认（缺失时跳过按规则的统计）。
"""

from __future__ import annotations

import argparse
import csv
import os
import sys
from collections import Counter, defaultdict
from pathlib import Path

# 严重度（中文）到"是否算命中"的门槛。只有警告及以上才可能影响结论。
COUNTING_SEVERITIES = {"警告", "错误", "严重"}


def read_csv(path: Path) -> list[dict[str, str]]:
    if not path.exists():
        return []
    with path.open(encoding="utf-8", newline="") as handle:
        return list(csv.DictReader(handle))


def as_float(text: str, fallback: float = -1.0) -> float:
    try:
        return float(text)
    except (TypeError, ValueError):
        return fallback


def quantiles(values: list[float], points: tuple[int, ...] = (0, 5, 25, 50, 75, 95, 100)) -> dict[int, float]:
    if not values:
        return {}
    ordered = sorted(values)
    last = len(ordered) - 1
    return {p: ordered[min(last, int(p / 100.0 * last))] for p in points}


def resolve_issues(defects_path: Path) -> Path:
    """按探针的命名规则推出问题明细路径：x_defects.csv -> x_issues.csv。

    故意不兜底到早期的固定名 visual_qc_issues.csv：那个文件是所有批次共用的，
    跑第二次就覆盖了第一次，做"修复前 / 修复后"对照时会把后一次的规则统计贴到
    前一次的报表上，而且从数字上完全看不出来。旧数据要用 --issues 显式指路。
    """
    stem = defects_path.stem
    if stem.endswith("_defects"):
        stem = stem[: -len("_defects")]
    return defects_path.with_name(f"{stem}_issues.csv")


def main() -> int:
    parser = argparse.ArgumentParser(description="视觉 QC 阈值标定报表")
    parser.add_argument("--files", required=True, help="visual_qc_probe 的 --files 输出")
    parser.add_argument("--defects", required=True, help="visual_qc_probe 的 --defects 输出")
    parser.add_argument("--issues", default="", help="问题明细（默认按 defects 同名规则推导）")
    parser.add_argument("--out", default="", help="把 Markdown 报表写到该文件（默认只打印）")
    args = parser.parse_args()

    files = read_csv(Path(args.files))
    defects = read_csv(Path(args.defects))
    issues_path = Path(args.issues) if args.issues else resolve_issues(Path(args.defects))
    issues = read_csv(issues_path)
    if not files:
        print(f"读不到文件级结果: {args.files}", file=sys.stderr)
        return 1

    video = [row for row in files if as_float(row.get("width", "0")) > 0]
    analyzed = [row for row in files if row.get("ok") == "1"]

    lines: list[str] = []
    add = lines.append

    add(f"# 视觉 QC 标定报表\n")
    add(f"- 样本 {len(files)} 个（成功分析 {len(analyzed)} 个，其中有视频流的 {len(video)} 个）")
    # 明细来源也打出来：对照两组结果时，串了文件光看数字是看不出来的。
    source = issues_path.name if issues else f"缺失（{issues_path.name}）"
    add(f"- 缺陷明细 {len(defects)} 条，问题明细 {len(issues)} 条（{source}）\n")

    add("## 结论分布\n")
    add("| 结论 | 文件数 | 占比 |")
    add("|---|---|---|")
    for verdict, count in Counter((row.get("verdict") or "(空)") for row in files).most_common():
        add(f"| {verdict} | {count} | {count * 100.0 / len(files):.1f}% |")
    add("")

    # 缺陷按"类型 × 是否待复核"聚合。待复核不扣分，所以两者必须分开看。
    per_type: defaultdict[tuple[str, str], set[str]] = defaultdict(set)
    for row in defects:
        if row.get("severity") not in COUNTING_SEVERITIES:
            continue
        kind = "待复核" if row.get("review_only") == "1" else "硬判定"
        per_type[(row.get("type", "?"), kind)].add(row.get("path", ""))

    add("## 缺陷命中（警告及以上，按文件数）\n")
    add("| 类型 | 判定 | 命中文件 | 占视频样本 |")
    add("|---|---|---|---|")
    denominator = max(1, len(video))
    for (defect_type, kind), paths in sorted(per_type.items(), key=lambda kv: -len(kv[1])):
        add(f"| {defect_type} | {kind} | {len(paths)} | {len(paths) * 100.0 / denominator:.0f}% |")
    add("")

    if issues:
        add("## 规则命中（警告及以上）\n")
        add("| 规则 | 严重度 | 条数 |")
        add("|---|---|---|")
        counts = Counter((row.get("rule_id", "?"), row.get("severity", "?")) for row in issues)
        for (rule_id, severity), count in counts.most_common(25):
            add(f"| {rule_id} | {severity} | {count} |")
        add("")

    # 逐帧指标分布：下次调阈值时看阈值落在哪个分位。
    add("## 逐帧指标分位（仅视频样本，-1 = 无有效值）\n")
    add("| 指标 | p0 | p5 | p25 | p50 | p95 | p100 |")
    add("|---|---|---|---|---|---|---|")
    for column in ("blur_p05", "blur_p50", "cast_p95", "dark_p95", "highlight_p95"):
        values = [as_float(row.get(column, "")) for row in video]
        values = [value for value in values if value >= 0.0]
        stats = quantiles(values)
        if not stats:
            continue
        add(
            f"| {column} | "
            + " | ".join(f"{stats[p]:.3f}" for p in (0, 5, 25, 50, 95, 100))
            + " |"
        )
    add("")

    text = "\n".join(lines)
    print(text)
    if args.out:
        Path(args.out).write_text(text, encoding="utf-8")
        print(f"\n已写入 {args.out}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
