#!/usr/bin/env python3
"""visual_qc_calibrate.py 的判别力自测。

标定报表的用途是"拿数字判断阈值能不能当验收依据"，所以它自己错的时候必须报得出来。
这里只钉三件会直接改变结论的事：

  * 问题明细必须跟着**本次运行**走 —— 曾经所有批次共用一个固定文件名，跑第二次就
    覆盖第一次，做"修复前 / 修复后"对照时把后一次的规则统计贴到前一次的报表上，
    而数字本身看不出任何异常；
  * 硬判定与待复核不能混算 —— 只有硬判定影响结论，混在一起就又会得出"阈值没问题"；
  * 分母是"有视频流的样本"，不是"全部样本" —— 音频/图片样本会把命中率稀释掉。
"""

from __future__ import annotations

import contextlib
import csv
import io
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import visual_qc_calibrate as calib  # noqa: E402

FILES_COLUMNS = ["path", "width", "ok", "verdict",
                 "blur_p05", "blur_p50", "cast_p95", "dark_p95", "highlight_p95"]
DEFECT_COLUMNS = ["path", "type", "severity", "review_only"]
ISSUE_COLUMNS = ["path", "rule_id", "severity"]

# 90 个视频样本里 45 个命中，命中率正好 50% —— 一眼能算出对不对，
# 免得断言写成"差不多"。
VIDEO_SAMPLES = 90
AUDIO_SAMPLES = 30


def write_csv(path: Path, columns: list[str], rows: list[dict[str, str]]) -> None:
    with path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)


def sample_files() -> list[dict[str, str]]:
    rows: list[dict[str, str]] = []
    for index in range(VIDEO_SAMPLES):
        rows.append({"path": f"v{index}.mp4", "width": "1920", "ok": "1", "verdict": "警告",
                     "blur_p05": "0.4", "blur_p50": "0.6", "cast_p95": "0.1",
                     "dark_p95": "0.2", "highlight_p95": "0.0"})
    for index in range(AUDIO_SAMPLES):
        rows.append({"path": f"a{index}.m4a", "width": "0", "ok": "1", "verdict": "通过",
                     "blur_p05": "-1", "blur_p50": "-1", "cast_p95": "-1",
                     "dark_p95": "-1", "highlight_p95": "-1"})
    return rows


def sample_defects() -> list[dict[str, str]]:
    rows: list[dict[str, str]] = []
    for index in range(45):
        rows.append({"path": f"v{index}.mp4", "type": "blur", "severity": "警告", "review_only": "1"})
    for index in range(9):
        rows.append({"path": f"v{index}.mp4", "type": "freeze_frame", "severity": "错误", "review_only": "0"})
    # 提示级不参与命中统计：混进来会把所有分母都带偏。
    for index in range(5):
        rows.append({"path": f"v{index}.mp4", "type": "over_exposure", "severity": "提示", "review_only": "0"})
    return rows


class ResolveIssuesTest(unittest.TestCase):
    """问题明细的归属：串了批次就等于报表在说谎。"""

    def test_defects_suffix_is_stripped(self) -> None:
        root = Path("/tmp") / "calib"
        self.assertEqual(calib.resolve_issues(root / "b150_defects.csv").name, "b150_issues.csv")

    def test_plain_name_keeps_stem(self) -> None:
        root = Path("/tmp") / "calib"
        self.assertEqual(calib.resolve_issues(root / "run2.csv").name, "run2_issues.csv")

    def test_no_fallback_to_shared_legacy_file(self) -> None:
        # 关键回归：早期版本共用 visual_qc_issues.csv，跑第二次覆盖第一次。
        # 即使那个文件存在，也不许拿它顶替本次运行的明细。
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / "visual_qc_issues.csv").write_text("", encoding="utf-8")
            resolved = calib.resolve_issues(directory / "b150_defects.csv")
            self.assertEqual(resolved.name, "b150_issues.csv")


class ReportTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        write_csv(self.root / "run_files.csv", FILES_COLUMNS, sample_files())
        write_csv(self.root / "run_defects.csv", DEFECT_COLUMNS, sample_defects())

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def render(self) -> str:
        argv = ["visual_qc_calibrate.py",
                "--files", str(self.root / "run_files.csv"),
                "--defects", str(self.root / "run_defects.csv")]
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer), contextlib.redirect_stderr(io.StringIO()):
            original = sys.argv
            sys.argv = argv
            try:
                code = calib.main()
            finally:
                sys.argv = original
        self.assertEqual(code, 0)
        return buffer.getvalue()

    def test_review_only_and_hard_verdict_are_counted_apart(self) -> None:
        out = self.render()
        self.assertIn("| blur | 待复核 | 45 | 50% |", out)
        self.assertIn("| freeze_frame | 硬判定 | 9 | 10% |", out)

    def test_hint_severity_is_not_a_hit(self) -> None:
        self.assertNotIn("over_exposure", self.render())

    def test_denominator_is_video_samples_only(self) -> None:
        # 120 个样本里只有 90 个有视频流；用 120 当分母会算成 38%。
        out = self.render()
        self.assertIn("其中有视频流的 90 个", out)

    def test_missing_issues_is_declared_not_silent(self) -> None:
        out = self.render()
        self.assertIn("缺失（run_issues.csv）", out)

    def test_issues_are_attributed_to_this_run(self) -> None:
        write_csv(self.root / "run_issues.csv", ISSUE_COLUMNS,
                  [{"path": "v1.mp4", "rule_id": "visual.review", "severity": "提示"}])
        out = self.render()
        self.assertIn("（run_issues.csv）", out)
        self.assertIn("| visual.review | 提示 | 1 |", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
