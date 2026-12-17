#pragma once

// MP4 / fMP4 样本表子页：轨道选择 + 样本级展开表（含结构树联动高亮）
// + 一致性问题表 + 分片(moof)表 + CSV 导出。
//
// 从 ContainerStructurePage 拆出来的独立控件：只负责「样本表」这一块，
// 对外接缝：
//   - SetSamples()       容器解析 / 全文件诊断扫描喂样本表结果
//   - SetFocusBox()      结构树点击样本相关 box 时的列高亮联动
//   - ShowFragmentTab()  分片类 box 联动时切到底部「分片 (moof)」tab
// 页面本体负责把本控件放进 mp4_detail_tabs_，并按需切 detail_stack_ / 外层 tab。

#include <QString>
#include <QWidget>

#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QTableView>
#include <QTableWidget>
#include <QVector>

#include <cstdint>

#include "core/domain/model/ContainerStructureInfo.h"
#include "core/domain/model/Mp4ConsistencyIssue.h"
#include "ui/analysis_panel/RecordTableModel.h"

namespace videoeye {
namespace ui {

class Mp4SampleTableWidget : public QWidget {
    Q_OBJECT

public:
    explicit Mp4SampleTableWidget(QWidget* parent = nullptr);

    // 喂入样本表结果：填充轨道下拉 + 概要 + 三张表（样本/问题/分片）
    void SetSamples(const model::Mp4SampleTableResult& samples);

    // 结构树点击样本相关 box 时的联动：设置高亮列 + 重绘样本表
    void SetFocusBox(const QString& box);

    // 分片类 box 联动时，把底部 tab 切到「分片 (moof)」
    void ShowFragmentTab();

    int TrackCount() const {
        return track_combo_->count();
    }
    void SetTrackIndex(int index) {
        track_combo_->setCurrentIndex(index);
    }

    // 导出入口：由所属页的页头统一「导出」菜单调用，本子页不再单放按钮。
    void OnExportCsv();

private:
    // 样本表的一行：只存指向样本的指针 + 两个派生标记。
    // 9 列文本在 data() 里现算 —— 5000 行不再意味着 45000 个 QTableWidgetItem。
    struct SampleRow {
        const model::Mp4Sample* sample = nullptr;
        uint32_t timescale = 0;
        bool error = false;
        bool warn = false;
        QString problems; // 异常原因（空串 = 正常行）
    };

    // 分片表的一行：同样只存指针 + 两个派生值（分片数随切片时长线性涨，
    // 长节目里可达数千条，逐格建 item 是最容易被忽略的那笔内存）。
    struct FragmentRow {
        const model::Mp4FragmentInfo* fragment = nullptr;
        uint32_t timescale = 0;
        bool incomplete = false; // 缺 tfdt / 数据偏移：整行标底色
    };

    void SetupUi();
    void UpdateSummary();
    void RebuildSampleTable();
    void RebuildIssueTable();
    void RebuildFragmentTable();
    void OnTrackChanged(int index);
    // 结构树联动要染色的列（stts/ctts/stsz/stsc/stco/stss 各自不同）
    QVector<int> FocusColumns() const;

    QComboBox* track_combo_ = nullptr;
    QLabel* summary_label_ = nullptr;
    QLabel* focus_label_ = nullptr;
    QTableView* sample_table_ = nullptr;
    RecordTableModel<SampleRow>* sample_model_ = nullptr;
    QTableWidget* issue_table_ = nullptr;
    QTableView* fragment_table_ = nullptr;
    RecordTableModel<FragmentRow>* fragment_model_ = nullptr;

    model::Mp4SampleTableResult samples_;
    QString focus_box_; // 结构树点击的 box 名（"" = 不过滤）
};

} // namespace ui
} // namespace videoeye
