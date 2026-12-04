// 视觉 QC 阈值标定探针（离线 / 人工跑）。
//
// 目的：把「模糊 / 曝光 / 色偏 / 冻结」这几条的判定口径从"凭感觉定的常数"变成
// 有分布支撑的阈值。探针不判对错，只负责把每一帧的指标原样落盘：
//
//   * files.csv   —— 一个文件一行：维度覆盖率、解码记账、总评、以及逐帧指标的分位数；
//   * defects.csv —— 一条缺陷一行：类型 / 严重度 / 区间 / 触发值与阈值。
//
// 之后用 scripts/visual_qc_calibrate.py 按"正常素材该不该报"统计误报率，并看
// 触发值相对阈值的余量（余量太小说明阈值贴着实测噪声，换个编码器就会翻）。
//
// 为什么用 QcRunner 而不是自己拼 AnalysisEngine：报告里的 coverage / verdict 是
// 上一轮修的 P0 口径，探针如果绕过它，测出来的就和用户看到的不是一回事。
//
// 编译开关: cmake --preset <preset> -DVIDEOEYE_BUILD_VISUAL_QC_PROBE=ON

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/DimensionStatus.h"
#include "core/domain/model/VisualDefect.h"
#include "core/qc/QcAnalyzeRequest.h"
#include "core/qc/QcProfile.h"
#include "core/qc/QcProfileMapper.h"
#include "core/qc/QcRunBudgets.h"
#include "core/qc/QcRunner.h"
#include "infrastructure/logging/Logger.h"

namespace {

namespace fs = std::filesystem;
using videoeye::model::AnalysisDimension;
using videoeye::model::AnalysisResult;
using videoeye::model::FrameQualityMetric;
using videoeye::model::VisualDefect;
using videoeye::model::VisualDefectReport;

// 索引里的一行。只取探针用得到的列，其余留给 python 侧自己回查 INDEX.tsv。
struct IndexRow {
    std::string path;
    std::string category;
    std::string source;
    std::string container;
    std::string codec;
    double duration_s = -1.0;
    std::string parse;
};

std::vector<std::string> SplitTab(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : line) {
        if (c == '\t') {
            out.push_back(cur);
            cur.clear();
            continue;
        }
        if (c != '\r')
            cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}

double ToDouble(const std::string& text, double fallback) {
    try {
        return std::stod(text);
    } catch (...) {
        return fallback;
    }
}

// 图片 / 清单不该进这条探针：它们没有"逐帧画面"这回事，混进来只会把统计搞脏。
bool IsFrameSequenceContainer(const std::string& container) {
    static const char* kSkip[] = {"image", "xml", "dash-manifest", "hls-playlist", "-", ""};
    for (const char* s : kSkip) {
        if (container == s)
            return true;
    }
    return false;
}

std::vector<IndexRow> LoadIndex(const fs::path& index_path) {
    std::vector<IndexRow> rows;
    std::ifstream in(index_path, std::ios::binary);
    if (!in) {
        std::cerr << "无法打开索引: " << index_path.string() << "\n";
        return rows;
    }
    std::string line;
    bool header = true;
    std::map<std::string, int> col;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // UTF-8 BOM：第一行开头可能带，直接按 tab 切会把首列名弄脏。
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        if (line.empty())
            continue;
        const std::vector<std::string> cells = SplitTab(line);
        if (header) {
            for (std::size_t i = 0; i < cells.size(); ++i)
                col[cells[i]] = static_cast<int>(i);
            header = false;
            continue;
        }
        auto get = [&cells](const std::map<std::string, int>& c, const char* name) -> std::string {
            const auto it = c.find(name);
            if (it == c.end() || it->second < 0 || static_cast<std::size_t>(it->second) >= cells.size())
                return std::string();
            return cells[static_cast<std::size_t>(it->second)];
        };
        IndexRow row;
        row.path = get(col, "path");
        // 索引里的 path 用反斜杠（Windows 侧生成）。Linux 上 fs::path 不把 '\\'
        // 当分隔符，不转换就会一路 "在 --root 下找不到"。统一成 '/'，两个平台都认。
        std::replace(row.path.begin(), row.path.end(), '\\', '/');
        row.category = get(col, "category");
        row.source = get(col, "source");
        row.container = get(col, "container");
        row.codec = get(col, "codec");
        row.duration_s = ToDouble(get(col, "duration_s"), -1.0);
        row.parse = get(col, "parse");
        if (!row.path.empty())
            rows.push_back(std::move(row));
    }
    return rows;
}

// 从探针自己落盘的 CSV 里读回 path 列（第一列）。支持 CSV 的引号包裹与 "" 转义，
// 因为路径里理论上可以出现逗号。
std::vector<std::string> LoadPathColumn(const fs::path& csv_path) {
    std::vector<std::string> paths;
    std::ifstream in(csv_path, std::ios::binary);
    if (!in) {
        std::cerr << "无法打开路径清单: " << csv_path.string() << "\n";
        return paths;
    }
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        if (line.empty())
            continue;
        if (header) {
            header = false;
            continue;
        }
        std::string cell;
        if (line.front() == '"') {
            for (std::size_t i = 1; i < line.size();) {
                if (line[i] == '"') {
                    if (i + 1 < line.size() && line[i + 1] == '"') {
                        cell.push_back('"');
                        i += 2;
                        continue;
                    }
                    break;
                }
                cell.push_back(line[i++]);
            }
        } else {
            const std::size_t comma = line.find(',');
            cell = line.substr(0, comma == std::string::npos ? line.size() : comma);
        }
        if (!cell.empty()) {
            // 与 LoadIndex 保持一致：旧 CSV 里的反斜杠路径在 Linux 上必须转成 '/'。
            std::replace(cell.begin(), cell.end(), '\\', '/');
            paths.push_back(std::move(cell));
        }
    }
    return paths;
}

std::string CsvCell(const std::string& text) {
    if (text.find_first_of(",\"\n\r") == std::string::npos)
        return text;
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"')
            out += "\"\"";
        else
            out.push_back(c);
    }
    out += "\"";
    return out;
}

double Number(double value, int decimals = 4) {
    if (!std::isfinite(value))
        return -1.0;
    const double scale = std::pow(10.0, decimals);
    return std::round(value * scale) / scale;
}

double Quantile(std::vector<double> values, double q) {
    if (values.empty())
        return -1.0;
    std::sort(values.begin(), values.end());
    const double pos = q * static_cast<double>(values.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    const double frac = pos - static_cast<double>(lo);
    return values[lo] * (1.0 - frac) + values[hi] * frac;
}

// 把逐帧指标收集成"分位数表"。为什么不用均值：单帧全黑/闪白会把均值拽走，
// 而阈值判定看的是"有多少帧越线"，分位数才对应得上。
struct MetricDigest {
    std::vector<double> blur;
    std::vector<double> cast;
    std::vector<double> dark;
    std::vector<double> highlight;
    std::vector<double> luma;

    void Add(const FrameQualityMetric& m) {
        auto push = [](std::vector<double>& dst, double v) {
            if (std::isfinite(v))
                dst.push_back(v);
        };
        push(blur, m.blur_score);
        push(cast, m.color_cast_score);
        push(dark, m.dark_ratio);
        push(highlight, m.highlight_ratio);
        push(luma, m.luma_mean);
    }
};

const char* CapabilityCode(videoeye::model::AnalysisCapability capability) {
    using videoeye::model::AnalysisCapability;
    switch (capability) {
    case AnalysisCapability::Supported:
        return "supported";
    case AnalysisCapability::Partial:
        return "partial";
    case AnalysisCapability::Unavailable:
        return "unavailable";
    case AnalysisCapability::Failed:
        return "failed";
    }
    return "unknown";
}

void PrintUsage() {
    std::cout << "用法: visual_qc_probe --root <语料根> [选项]\n"
                 "  --index <tsv>        索引（默认 <root>/INDEX.tsv）\n"
                 "  --files <csv>        逐文件输出（默认 visual_qc_files.csv）\n"
                 "  --defects <csv>      缺陷明细输出（默认 visual_qc_defects.csv）\n"
                 "  --limit <n>          最多分析多少个文件（默认 100，0 = 不限）\n"
                 "  --min-duration <s>   只看时长不少于该值的样本（默认 2）\n"
                 "  --max-duration <s>   只看时长不超过该值的样本（默认 60）\n"
                 "  --depth <d>          fast / standard / deep（默认 standard）\n"
                 "  --budget-ms <n>      单文件分析预算（默认 180000，0 = 不限）\n"
                 "  --seed <n>           抽样随机种子（默认 20261202，同一语料可复现）\n"
                 "  --paths-file <csv>   按给定 CSV 里的 path 列逐条分析（用于复跑历史批次，严格可比）\n"
                 "  --filter <substr>    只保留路径含该子串的样本\n"
                 "  --exclude <substr>   跳过路径含该子串的样本（可重复；用于避开已知会让进程退出的样本）\n"
                 "  --verbose            打印分析器日志（默认只打 WARNING 以上，避免刷屏）\n"
                 "  --no-blockiness      关闭块效应探针（排查裁剪路径崩溃时用）\n"
                 "  --no-rgb             不采集 RGB 小图（排查色偏/证据图路径时用）\n"
                 "  --no-audio           关闭音频 QC（排查音频解码路径时用）\n";
}

} // namespace

int main(int argc, char** argv) {
    fs::path root;
    fs::path index_path;
    fs::path files_csv = "visual_qc_files.csv";
    fs::path defects_csv = "visual_qc_defects.csv";
    int limit = 100;
    double min_duration = 2.0;
    double max_duration = 60.0;
    std::string depth = "standard";
    int budget_ms = 180000;
    unsigned seed = 20261202u;
    std::string filter;
    fs::path paths_file;
    std::vector<std::string> excludes;
    bool verbose = false;
    bool no_blockiness = false;
    bool no_rgb = false;
    bool no_audio = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << name << " 缺少参数值\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--root")
            root = next("--root");
        else if (arg == "--index")
            index_path = next("--index");
        else if (arg == "--files")
            files_csv = next("--files");
        else if (arg == "--defects")
            defects_csv = next("--defects");
        else if (arg == "--limit")
            limit = std::atoi(next("--limit").c_str());
        else if (arg == "--min-duration")
            min_duration = std::atof(next("--min-duration").c_str());
        else if (arg == "--max-duration")
            max_duration = std::atof(next("--max-duration").c_str());
        else if (arg == "--depth")
            depth = next("--depth");
        else if (arg == "--budget-ms")
            budget_ms = std::atoi(next("--budget-ms").c_str());
        else if (arg == "--seed")
            seed = static_cast<unsigned>(std::strtoul(next("--seed").c_str(), nullptr, 10));
        else if (arg == "--filter")
            filter = next("--filter");
        else if (arg == "--paths-file")
            paths_file = next("--paths-file");
        else if (arg == "--exclude")
            excludes.push_back(next("--exclude"));
        else if (arg == "--verbose")
            verbose = true;
        else if (arg == "--no-blockiness")
            no_blockiness = true;
        else if (arg == "--no-rgb")
            no_rgb = true;
        else if (arg == "--no-audio")
            no_audio = true;
        else if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        } else {
            std::cerr << "未知参数: " << arg << "\n";
            PrintUsage();
            return 2;
        }
    }

    if (root.empty()) {
        PrintUsage();
        return 2;
    }
    // 几千个文件 × 每文件几十条 INFO，日志会把进度行冲掉；默认只留告警。
    // （FFmpeg 自己的解析告警走 stderr，不在这个日志器里，批量跑时把 stderr 重定向掉即可。）
    videoeye::Logger::GetInstance().SetLevel(verbose ? videoeye::LogLevel::INFO : videoeye::LogLevel::WARNING);
    if (index_path.empty())
        index_path = root / "INDEX.tsv";

    std::vector<IndexRow> rows = LoadIndex(index_path);
    if (rows.empty())
        return 1;

    std::vector<IndexRow> candidates;
    std::size_t missing_on_disk = 0;
    for (const IndexRow& row : rows) {
        if (IsFrameSequenceContainer(row.container))
            continue;
        if (row.duration_s < min_duration || row.duration_s > max_duration)
            continue;
        if (!filter.empty() && row.path.find(filter) == std::string::npos)
            continue;
        bool excluded = false;
        for (const std::string& pattern : excludes) {
            if (!pattern.empty() && row.path.find(pattern) != std::string::npos) {
                excluded = true;
                break;
            }
        }
        if (excluded)
            continue;
        if (!fs::exists(root / fs::u8path(row.path))) {
            ++missing_on_disk;
            continue;
        }
        candidates.push_back(row);
    }

    // 空结果不许静默通过：曾经把 --root 指到语料根（而不是里面的 media/），探针
    // 一路"完成 0 个"退出，看日志才知道白跑一趟。索引里路径是相对 root 的。
    if (candidates.empty()) {
        std::cout << "候选 0 个文件，未分析任何样本。\n";
        std::cout << "  索引 " << index_path.string() << " 共 " << rows.size() << " 行";
        if (missing_on_disk > 0)
            std::cout << "，其中 " << missing_on_disk << " 个在 --root 下找不到";
        std::cout << "\n";
        std::cout << "  当前 --root = " << root.string() << "；索引里的 path 是相对该目录的，\n"
                  << "  索引与实际文件不在同一层时请显式给 --root <媒体目录> --index <媒体目录>/INDEX.tsv\n";
        return 1;
    }

    // 给了 --paths-file 就只跑这批：用于"改完代码复跑同一批样本"，
    // 前后结果才严格可比。曾经靠固定种子抽样做对照，结果两次运行的候选集合
    // 本身就不同（150 个只重叠 17 个），把"配置变化"误读成了"修复生效"。
    if (!paths_file.empty()) {
        const std::vector<std::string> wanted = LoadPathColumn(paths_file);
        if (wanted.empty()) {
            std::cerr << "读不到路径清单: " << paths_file.string() << "\n";
            return 1;
        }
        std::map<std::string, IndexRow> by_path;
        for (const IndexRow& row : rows)
            by_path.emplace(row.path, row);
        std::vector<IndexRow> picked;
        std::size_t not_in_index = 0;
        std::size_t not_on_disk = 0;
        for (const std::string& path : wanted) {
            auto it = by_path.find(path);
            if (it == by_path.end()) {
                ++not_in_index;
                continue;
            }
            if (!fs::exists(root / fs::u8path(path))) {
                ++not_on_disk;
                continue;
            }
            picked.push_back(it->second);
        }
        if (picked.empty()) {
            std::cerr << "路径清单里没有可分析的样本（不在索引 " << not_in_index << " / 不在磁盘 " << not_on_disk
                      << "）\n";
            return 1;
        }
        if (not_in_index > 0 || not_on_disk > 0) {
            std::cout << "清单 " << wanted.size() << " 条，跳过 " << not_in_index << " 条不在索引 / " << not_on_disk
                      << " 条不在磁盘\n";
        }
        candidates = std::move(picked);
    } else {
        // 固定种子打散：语料是按来源目录排的，直接取前 N 会全落在同一个来源上
        // （例如全是 matroska 测试片），误报率就没有代表性。
        std::sort(candidates.begin(), candidates.end(),
                  [](const IndexRow& a, const IndexRow& b) { return a.path < b.path; });
        std::mt19937 rng(seed);
        std::shuffle(candidates.begin(), candidates.end(), rng);
        if (limit > 0 && static_cast<int>(candidates.size()) > limit)
            candidates.resize(static_cast<std::size_t>(limit));
    }

    std::cout << "候选 " << candidates.size() << " 个文件（语料根 " << root.string() << "，档位 " << depth << "）\n";

    std::ofstream files_out(files_csv, std::ios::binary);
    std::ofstream defects_out(defects_csv, std::ios::binary);
    // 问题明细跟着本次运行的输出名走（x_defects.csv -> x_issues.csv）。曾经用固定的
    // visual_qc_issues.csv，两次不同批次的运行会互相覆盖，把"修复前"的报表贴上
    // "修复后"的规则统计 —— 恰恰是最需要对照的场景串了数据。
    std::string issues_stem = defects_csv.stem().string();
    constexpr std::string_view kDefectsSuffix = "_defects";
    if (issues_stem.size() > kDefectsSuffix.size() &&
        issues_stem.compare(issues_stem.size() - kDefectsSuffix.size(), kDefectsSuffix.size(), kDefectsSuffix) == 0) {
        issues_stem.resize(issues_stem.size() - kDefectsSuffix.size());
    }
    const fs::path issues_csv = defects_csv.parent_path() / (issues_stem + "_issues.csv");
    std::ofstream issues_out(issues_csv, std::ios::binary);
    if (!files_out || !defects_out || !issues_out) {
        std::cerr << "无法写入输出 CSV\n";
        return 1;
    }
    // 逐条问题（规则 id + 严重度）也落盘：只统计画面缺陷看不出"结论为什么不通过"，
    // 而语料实测里真正把合法素材推成"警告/不通过"的往往不是画面那几条规则。
    issues_out << "path,rule_id,severity,title,metric_value,threshold,detail\n";
    files_out << "path,category,source,container,codec,ok,error,duration_s,width,height,fps,"
                 "decoded_frames,expected_frames,analyzed_frames,coverage_ratio,capability,"
                 "packets_failed,frames_failed,first_failure_s,last_failure_s,"
                 "verdict,score,coverage_complete,elapsed_ms,"
                 "blur_min,blur_p05,blur_p25,blur_p50,cast_max,cast_p95,cast_p50,"
                 "dark_p95,dark_p50,highlight_p95,luma_p05,luma_p50,defect_count,"
                 "confirmed_defects,review_defects\n";
    defects_out << "path,depth,type,severity,review_only,start_s,end_s,duration_s,score,threshold,description\n";

    const videoeye::qc::QcProfile* profile = videoeye::qc::FindBuiltinQcProfile("general");
    if (profile == nullptr) {
        std::cerr << "找不到内置模板 general\n";
        return 1;
    }

    videoeye::AnalysisOptions options;
    if (depth == "fast")
        options = videoeye::qc::OptionsForDepth(videoeye::qc::QcAnalysisDepth::Fast);
    else if (depth == "deep")
        options = videoeye::qc::OptionsForDepth(videoeye::qc::QcAnalysisDepth::Deep);
    else
        options = videoeye::qc::OptionsForDepth(videoeye::qc::QcAnalysisDepth::Standard);
    if (no_blockiness)
        options.visual_qc_options.detect_blockiness = false;
    if (no_rgb)
        options.visual_qc_options.capture_rgb = false;
    if (no_audio)
        options.analyze_audio_qc = false;

    videoeye::qc::QcRunBudgets budgets;
    budgets.analysis_budget_ms = budget_ms;

    int done = 0;
    int ok_count = 0;
    int with_coverage_gap = 0;
    std::map<std::string, int> verdict_hist;

    for (const IndexRow& row : candidates) {
        const fs::path full = root / fs::u8path(row.path);
        // 先打一行"开始"再分析：个别样本会让进程直接退出（崩溃/被杀），
        // 重定向到文件时缓冲的行会一起丢掉，看不出停在哪一个。
        std::cout << "[" << (done + 1) << "/" << candidates.size() << "] " << row.path << " ... " << std::flush;
        videoeye::qc::MediaInput input;
        input.uri = full.string();
        input.kind = videoeye::qc::MediaInput::Kind::LocalFile;

        videoeye::qc::QcRunner runner;
        const videoeye::qc::QcRunResult result =
            runner.AnalyzeFile(input, *profile, options, videoeye::qc::QcRunCallbacks{}, budgets);

        const AnalysisResult& analysis = result.analysis;
        const VisualDefectReport& visual = analysis.visual_qc;
        const videoeye::model::StreamDigest* video_stream = analysis.FirstVideoStream();

        videoeye::model::DimensionStatus visual_status;
        bool has_visual_status = false;
        for (const videoeye::model::DimensionStatus& status : analysis.dimensions) {
            if (status.dimension == AnalysisDimension::VisualQuality) {
                visual_status = status;
                has_visual_status = true;
                break;
            }
        }

        MetricDigest digest;
        for (const FrameQualityMetric& sample : visual.samples)
            digest.Add(sample);

        // 硬判定（扣分）与待复核分开数：文件级一行就能看出"到底有几条真问题"。
        int confirmed_count = 0;
        int review_count = 0;
        for (const VisualDefect& defect : visual.defects) {
            const bool counts =
                static_cast<int>(defect.severity) >= static_cast<int>(videoeye::model::VisualDefectSeverity::Warning);
            if (!counts)
                continue;
            if (defect.review_only)
                ++review_count;
            else
                ++confirmed_count;
        }

        const double width = video_stream != nullptr ? video_stream->width : 0;
        const double height = video_stream != nullptr ? video_stream->height : 0;
        const double fps = video_stream != nullptr ? video_stream->avg_fps : 0.0;

        files_out << CsvCell(row.path) << ',' << CsvCell(row.category) << ',' << CsvCell(row.source) << ','
                  << CsvCell(row.container) << ',' << CsvCell(row.codec) << ',' << (result.ok ? 1 : 0) << ','
                  << CsvCell(result.ok ? std::string() : result.error) << ',' << Number(row.duration_s, 3) << ','
                  << std::lround(width) << ',' << std::lround(height) << ',' << Number(fps, 3) << ','
                  << visual.total_frames << ',' << (has_visual_status ? visual_status.units_total : 0) << ','
                  << visual.analyzed_frames << ',' << Number(has_visual_status ? visual_status.coverage_ratio : -1.0, 6)
                  << ',' << (has_visual_status ? CapabilityCode(visual_status.capability) : "not-run") << ','
                  << visual.decode.packets_failed << ',' << visual.decode.frames_failed << ','
                  << Number(visual.decode.first_failure_seconds, 3) << ','
                  << Number(visual.decode.last_failure_seconds, 3) << ',' << CsvCell(result.report.verdict) << ','
                  << Number(result.report.score, 2) << ',' << (result.report.coverage_complete ? 1 : 0) << ','
                  << Number(result.elapsed_ms, 1) << ',' << Number(Quantile(digest.blur, 0.0)) << ','
                  << Number(Quantile(digest.blur, 0.05)) << ',' << Number(Quantile(digest.blur, 0.25)) << ','
                  << Number(Quantile(digest.blur, 0.50)) << ',' << Number(Quantile(digest.cast, 1.0)) << ','
                  << Number(Quantile(digest.cast, 0.95)) << ',' << Number(Quantile(digest.cast, 0.50)) << ','
                  << Number(Quantile(digest.dark, 0.95)) << ',' << Number(Quantile(digest.dark, 0.50)) << ','
                  << Number(Quantile(digest.highlight, 0.95)) << ',' << Number(Quantile(digest.luma, 0.05)) << ','
                  << Number(Quantile(digest.luma, 0.50)) << ',' << visual.defects.size() << ',' << confirmed_count
                  << ',' << review_count << "\n";

        for (const VisualDefect& defect : visual.defects) {
            defects_out << CsvCell(row.path) << ',' << depth << ',' << videoeye::model::DefectTypeCode(defect.type)
                        << ',' << videoeye::model::ToString(defect.severity) << ',' << (defect.review_only ? 1 : 0)
                        << ',' << Number(defect.start_seconds, 3) << ',' << Number(defect.end_seconds, 3) << ','
                        << Number(defect.DurationSeconds(), 3) << ',' << Number(defect.score) << ','
                        << Number(defect.threshold) << ',' << CsvCell(defect.description) << "\n";
        }

        for (const videoeye::model::DiagnosticIssue& issue : result.report.issues) {
            issues_out << CsvCell(row.path) << ',' << CsvCell(issue.rule_id) << ','
                       << videoeye::model::ToString(issue.severity) << ',' << CsvCell(issue.title) << ','
                       << Number(issue.metric_value, 3) << ',' << Number(issue.threshold, 3) << ','
                       << CsvCell(issue.detail) << "\n";
        }

        ++done;
        if (result.ok)
            ++ok_count;
        if (!result.report.coverage_complete || result.report.HasCoverageGap())
            ++with_coverage_gap;
        // 每处理完一个文件就落盘：批量跑几千个样本时，个别样本可能让进程直接退出
        // （语料里确实存在会让解码器越界的文件），已经跑出来的结果不能再丢一遍。
        files_out.flush();
        defects_out.flush();
        issues_out.flush();
        ++verdict_hist[result.ok ? result.report.verdict : std::string("(分析失败)")];

        std::cout << "ok=" << (result.ok ? 1 : 0) << " 缺陷=" << visual.defects.size()
                  << " 覆盖=" << Number(visual_status.coverage_ratio, 3) << " 结论=" << result.report.verdict << " ("
                  << Number(result.elapsed_ms, 0) << " ms)" << (result.ok ? "" : (" 原因=" + result.error))
                  << std::endl;
    }

    std::cout << "\n完成 " << done << " 个，成功 " << ok_count << " 个，覆盖不全 " << with_coverage_gap << " 个\n";
    for (const auto& [verdict, count] : verdict_hist)
        std::cout << "  结论 " << verdict << ": " << count << "\n";
    return 0;
}
