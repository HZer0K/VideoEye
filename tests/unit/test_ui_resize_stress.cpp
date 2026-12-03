// UI 缩放 / 放大压测：真实主窗口在"拖到最小 → 常见笔记本 → 4K → 最大化"之间
// 反复变化，每一页、每个 tab 都重新量几何；页头操作与页签、侧栏用真实鼠标事件点击。
//
// 与已有用例的分工（别重复，也别指望别人替你守）
// ----------------------------------------------
//   * test_analysis_page_layout：单页在 900x300 / 1200x760 两个尺寸下"建得对不对"；
//   * test_reporting_panel_layout：报告页单独一份几何判据；
//   * test_main_window_e2e：打开 / 取消 / 配置持久化的数据链路；
//   * test_video_widget_zoom：缩放的倍率语义与单次光标锚点；
//   * 本用例：把真实 MainWindow 接起来，按用户动作压它 —— 改窗口尺寸、最大化、
//     连续换页、点页签、点页头开关、点布局段按钮、放大画面后改视口尺寸。
//
// 判据
// ----
//   1) 兄弟控件不重叠、没有停在默认几何（复用 tests/support/WidgetLayoutScan.h，
//      与分析页 / 报告页同一份）；
//   2) 滚动层里的内容不比自身 minimumSizeHint 更矮（没被压扁）；
//   3) 页头操作（「启用分析」/「开始分析」/「导出」）必须点得到：滚动到可见后，
//      按钮中心命中的是按钮本身（不被兄弟控件盖住），且尺寸足以点击；
//   4) 用真实鼠标事件点侧栏行 / 页签后，选中状态与页面下标必须同步；
//   5) 画面放大后反复改变视口尺寸：画面仍铺满视口的方向不能露出背景色，
//      露出背景的方向只能是"画面本来就比视口小"。
//
// 不做像素级截图对比：offscreen 字体度量与真实平台有差异，判据不稳（同前几例）。
//
// 为什么可以只 new 主窗口、不打开媒体
// ----------------------------------
// 布局与点击链路与"有没有媒体"无关；打开真实文件会把本用例变成 IO 集成用例，
// 失败时分不清是布局坏了还是解复用器坏了。容器结构只喂一份内存里的 fixture，
// 让"有数据才显示"的控件参与几何比对（与 test_analysis_page_layout 同一份）。

#include <gtest/gtest.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QImage>
#include <QItemSelectionModel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QStackedWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "tests/support/AnalysisPageDataFixture.h"
#include "tests/support/WidgetLayoutScan.h"
#include "ui/analysis_panel/AnalysisPageCatalog.h"
#include "ui/analysis_panel/AnalysisPanel.h"
#include "ui/main_window/MainWindow.h"
#include "ui/main_window/VideoWidget.h"
#include "ui/main_window/window_layout.h"

namespace {

using videoeye::ui::AnalysisPageCatalog;
using videoeye::ui::IsBelowMinimum;
using videoeye::ui::MainWindow;
using videoeye::ui::VideoWidget;
using videoeye_test::ScanEveryTabState;

QApplication* EnsureApp() {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    static QApplication* app = [] {
        static int argc = 1;
        static char name[] = "test_ui_resize_stress";
        static char* argv[] = {name, nullptr};
        return new QApplication(argc, argv);
    }();
    return app;
}

// 配置隔离：主窗口启动会读 ui/playerLayoutPreset / ui/playerAreaVisible。
// 不隔离就会读到开发机上的真实配置，布局断言随环境漂移。
void ResetSettingsForTest() {
    static QTemporaryDir root;
    ASSERT_TRUE(root.isValid()) << "无法创建临时设置目录";
    static int counter = 0;
    const QString dir = root.path() + QStringLiteral("/case-") + QString::number(++counter);
    ASSERT_TRUE(QDir().mkpath(dir)) << dir.toStdString();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir);
    QCoreApplication::setOrganizationName(QStringLiteral("VideoEyeTests"));
    QCoreApplication::setApplicationName(QStringLiteral("UiResizeStress"));
    QSettings settings;
    settings.clear();
}

void Pump() {
    // 布局、样式、延迟删除都靠事件循环推进；一次不够，沿用现有 UI 用例的两轮。
    QApplication::processEvents();
    QApplication::processEvents();
}

QString PageId(QWidget* page) {
    return page ? page->property("pageId").toString() : QString();
}

QString PageTitle(QWidget* page) {
    return page ? page->property("pageTitle").toString() : QString();
}

std::string Where(QWidget* page) {
    return (PageId(page) + QStringLiteral("（") + PageTitle(page) + QStringLiteral("）")).toStdString();
}

QSet<QString> CatalogPageIds() {
    QSet<QString> ids;
    for (const auto& entry : AnalysisPageCatalog())
        ids.insert(QString::fromUtf8(entry.id));
    return ids;
}

// 内容区堆栈：全窗口里带 pageId 页面最多的那个 QStackedWidget。
// 直接按"页数最多"找，不依赖私有成员与对象名 —— 主窗口内部还有嵌套 stack。
QStackedWidget* FindPageStack(MainWindow& window) {
    QStackedWidget* best = nullptr;
    int best_pages = 0;
    for (QStackedWidget* stack : window.findChildren<QStackedWidget*>()) {
        int pages = 0;
        for (int i = 0; i < stack->count(); ++i) {
            if (!PageId(stack->widget(i)).isEmpty())
                ++pages;
        }
        if (pages > best_pages) {
            best_pages = pages;
            best = stack;
        }
    }
    return best;
}

int CountVisibleDescendants(QWidget* root) {
    int count = 0;
    std::vector<QWidget*> pending{root};
    while (!pending.empty()) {
        QWidget* parent = pending.back();
        pending.pop_back();
        for (QObject* child : parent->children()) {
            auto* widget = qobject_cast<QWidget*>(child);
            if (!widget || widget->isWindow())
                continue;
            pending.push_back(widget);
            if (widget->isVisible())
                ++count;
        }
    }
    return count;
}

// 溢出时把"谁把页面撑宽"指出来，避免下次只看到一句"按钮被挤出视口"。
// 递归展开最宽的那个子控件，通常一层就能看到是工具条还是某个不换行的长标签。
std::string WidestChildren(QWidget* root, int depth) {
    if (!root || depth <= 0)
        return {};
    QList<QWidget*> children = root->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly);
    std::sort(children.begin(), children.end(),
              [](QWidget* a, QWidget* b) { return a->minimumSizeHint().width() > b->minimumSizeHint().width(); });
    std::string text;
    for (size_t i = 0; i < children.size() && i < 3; ++i) {
        if (!text.empty())
            text += ", ";
        text += std::string(children[i]->metaObject()->className()) + "(" + children[i]->objectName().toStdString() +
                ")=" + std::to_string(children[i]->minimumSizeHint().width());
    }
    if (!children.empty() && children.front()->minimumSizeHint().width() > 120) {
        const std::string deeper = WidestChildren(children.front(), depth - 1);
        if (!deeper.empty())
            text += " → {" + deeper + "}";
    }
    return text;
}

// 判据 3：按钮中心真的点到按钮自己（滚动层内）。
// 页头操作不允许靠横向滚动"找出来"：页头就在第一屏，用户不应该先滚一下才能看到
// 「启用分析」/「导出」。以前这里用 ensureWidgetVisible 兜底，结果"文件结构图谱"
// 在应用最小窗口下把页头操作推到视口外也没被发现（实机 1394x752 复现）。
//
// require_enabled=false 用于「导出」：它在"还没有结果"时被刻意禁用
// （DiagnosticsPage 等页明确按 has_result_ 控制），那是产品状态不是布局故障。
void RequireReachable(QWidget* action, QScrollArea* scroll, const std::string& where,
                      std::vector<std::string>& findings, bool require_enabled = true) {
    if (!action->isVisible()) {
        findings.push_back(where + ": 页头操作不可见");
        return;
    }
    if (require_enabled && !action->isEnabled()) {
        findings.push_back(where + ": 页头操作被禁用（分析入口在空态下应当可用）");
        return;
    }
    if (action->width() < 16 || action->height() < 16) {
        findings.push_back(where + ": 按钮尺寸过小，点不中 —— " + std::to_string(action->width()) + "x" +
                           std::to_string(action->height()));
        return;
    }

    QWidget* viewport = scroll->viewport();
    scroll->verticalScrollBar()->setValue(0);
    scroll->horizontalScrollBar()->setValue(0);
    QApplication::processEvents();

    const QPoint center = action->mapTo(viewport, action->rect().center());
    if (!viewport->rect().contains(center)) {
        findings.push_back(where + ": 页头操作被挤出视口（需要横向滚动才能看到）—— 按钮中心 " +
                           std::to_string(center.x()) + "," + std::to_string(center.y()) + "，视口 " +
                           std::to_string(viewport->width()) + "x" + std::to_string(viewport->height()) +
                           "，页面最小值 " +
                           std::to_string(scroll->widget() ? scroll->widget()->minimumSizeHint().width() : 0) +
                           "，撑宽者: " + WidestChildren(scroll->widget(), 3));
        return;
    }

    QWidget* hit = viewport->childAt(center);
    bool hit_is_action = false;
    for (QWidget* widget = hit; widget != nullptr; widget = widget->parentWidget()) {
        if (widget == action) {
            hit_is_action = true;
            break;
        }
        if (widget == viewport)
            break;
    }
    if (!hit_is_action) {
        findings.push_back(where + ": 按钮中心被其它控件遮挡（命中 " +
                           std::string(hit ? hit->metaObject()->className() : "nullptr") + "）");
    }
}

// 判据 3 的收集：分析页必须恰好一个「导出」，且本页所有分析入口都点得到。
void CheckHeaderActions(QWidget* page, const QSet<QString>& catalog_ids, std::vector<std::string>& findings) {
    auto* scroll = qobject_cast<QScrollArea*>(page);
    if (!scroll) {
        findings.push_back(Where(page) + ": 页面没有套 QScrollArea");
        return;
    }

    const std::string where = Where(page);
    const auto exports = page->findChildren<QPushButton*>(QStringLiteral("ExportMenuButton"));
    if (catalog_ids.contains(PageId(page))) {
        if (exports.size() != 1)
            findings.push_back(where + ": 页头「导出」入口不是恰好一个（实际 " + std::to_string(exports.size()) + "）");
    }
    for (QPushButton* button : exports) {
        if (!button->menu())
            findings.push_back(where + ": 「导出」按钮没有挂菜单");
        // 导出在"没有结果"时是刻意禁用的，这里只要求它可见、点得到。
        RequireReachable(button, scroll, where + " 导出", findings, /*require_enabled=*/false);
    }

    for (QAbstractButton* button : page->findChildren<QAbstractButton*>()) {
        const QString text = button->text();
        if (text != QStringLiteral("启用分析") && text != QStringLiteral("开始分析"))
            continue;
        RequireReachable(button, scroll, where + " " + text.toStdString(), findings);
    }
}

// 应用栏操作（打开文件 / 打开URL）必须留在窗口里。默认启动尺寸与最小尺寸各查一遍：
// 实机首屏 1200x800 时这两个按钮曾被布局挤出窗口，切页/放大后才恢复。
void CheckAppBarActions(MainWindow& window, const std::string& where, std::vector<std::string>& findings) {
    QWidget* app_bar = window.findChild<QWidget*>(QStringLiteral("AppBar"));
    if (!app_bar) {
        findings.push_back(where + ": 找不到应用栏");
        return;
    }
    for (const QString& text : {QStringLiteral("打开文件"), QStringLiteral("打开URL")}) {
        QPushButton* action = nullptr;
        for (QPushButton* button : app_bar->findChildren<QPushButton*>()) {
            if (button->text() == text) {
                action = button;
                break;
            }
        }
        if (!action) {
            findings.push_back(where + ": 应用栏没有「" + text.toStdString() + "」");
            continue;
        }
        if (!action->isVisible()) {
            findings.push_back(where + ": 应用栏「" + text.toStdString() + "」不可见");
            continue;
        }
        const QPoint center = action->mapTo(&window, action->rect().center());
        if (!window.rect().contains(center)) {
            findings.push_back(where + ": 应用栏「" + text.toStdString() + "」被挤出窗口 —— 中心 " +
                               std::to_string(center.x()) + "," + std::to_string(center.y()) + "，窗口 " +
                               std::to_string(window.width()) + "x" + std::to_string(window.height()));
            continue;
        }
        QWidget* hit = window.childAt(center);
        bool hit_is_action = false;
        for (QWidget* widget = hit; widget != nullptr; widget = widget->parentWidget()) {
            if (widget == action) {
                hit_is_action = true;
                break;
            }
            if (widget == &window)
                break;
        }
        if (!hit_is_action) {
            findings.push_back(where + ": 应用栏「" + text.toStdString() + "」中心被其它控件遮挡");
        }
    }
}

// 扫一页：逐 tab 量几何 + 页头操作可达性 + 内容没被压扁。
void ScanPage(QWidget* page, const QSet<QString>& catalog_ids, std::vector<std::string>& findings,
              int* visible_widgets) {
    const std::string where = Where(page);
    ScanEveryTabState(page, where, findings);

    auto* scroll = qobject_cast<QScrollArea*>(page);
    if (!scroll || !scroll->widget()) {
        findings.push_back(where + ": 滚动层没有内容控件");
        return;
    }
    QWidget* content = scroll->widget();
    if (!content->isVisible())
        findings.push_back(where + ": 内容控件不可见");
    const int wanted = content->minimumSizeHint().height();
    if (content->height() > 0 && content->height() < wanted) {
        findings.push_back(where + ": 内容被压扁 —— 实际高 " + std::to_string(content->height()) + " < 最小高 " +
                           std::to_string(wanted));
    }
    if (visible_widgets != nullptr)
        *visible_widgets += CountVisibleDescendants(page);

    CheckHeaderActions(page, catalog_ids, findings);
    // 页头检查可能把滚动条挪过，下一轮从顶部开始，避免状态串到别的判断里。
    scroll->verticalScrollBar()->setValue(0);
    scroll->horizontalScrollBar()->setValue(0);
    QApplication::processEvents();
}

// 遍历整棵页面栈，返回这一轮的失败清单与可见控件总数（覆盖守护用）。
std::vector<std::string> ScanAllPages(QStackedWidget* stack, const QSize& size, int* visible_widgets) {
    const QSet<QString> catalog_ids = CatalogPageIds();
    // 让失败信息带上尺寸，方便复现
    const std::string prefix = std::to_string(size.width()) + "x" + std::to_string(size.height()) + ": ";
    std::vector<std::string> findings;
    for (int i = 0; i < stack->count(); ++i) {
        QWidget* page = stack->widget(i);
        if (!page)
            continue;
        stack->setCurrentIndex(i);
        Pump();
        const size_t before = findings.size();
        if (!page->isVisible())
            findings.push_back(Where(page) + ": 切到该页后页面仍不可见");
        ScanPage(page, catalog_ids, findings, visible_widgets);
        for (size_t k = before; k < findings.size(); ++k)
            findings[k] = prefix + findings[k];
    }
    return findings;
}

// 真实鼠标点击：侧栏行 / 页签都走控件的 viewport，而不是直接调 setCurrent*。
void ClickAt(QWidget* target, const QPoint& pos) {
    const QPointF local(pos);
    const QPointF global(target->mapToGlobal(pos));
    QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(target, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(target, &release);
}

bool ClickSidebarRow(QListWidget* sidebar, int row) {
    QListWidgetItem* item = sidebar->item(row);
    if (!item || !(item->flags() & Qt::ItemIsSelectable))
        return false;
    sidebar->scrollToItem(item);
    QApplication::processEvents();
    const QRect rect = sidebar->visualItemRect(item);
    if (rect.isEmpty())
        return false;
    ClickAt(sidebar->viewport(), rect.center());
    return true;
}

bool ClickTab(QTabBar* bar, int index) {
    const QRect rect = bar->tabRect(index);
    if (rect.isEmpty())
        return false;
    ClickAt(bar, rect.center());
    return true;
}

QImage SolidImage(int width, int height, QColor color) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(color);
    return image;
}

void SendMouseDrag(VideoWidget& widget, const QPoint& from, const QPoint& to) {
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(from), QPointF(widget.mapToGlobal(from)), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &press);
    QMouseEvent move(QEvent::MouseMove, QPointF(to), QPointF(widget.mapToGlobal(to)), Qt::NoButton, Qt::LeftButton,
                     Qt::NoModifier);
    QApplication::sendEvent(&widget, &move);
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(to), QPointF(widget.mapToGlobal(to)), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &release);
}

} // namespace

// ---------------------------------------------------------------------------
// 一、窗口尺寸压测：最小 → 笔记本 → 桌面 → 4K → 最大化
// ---------------------------------------------------------------------------
TEST(UiResizeStress, EveryPageStaysLaidOutAcrossWindowSizes) {
    EnsureApp();
    ResetSettingsForTest();

    MainWindow window;
    window.show();
    Pump();

    {
        // 首屏就要能点到「打开文件 / 打开URL」：启动默认尺寸不能小于最终的页面最小尺寸。
        std::vector<std::string> app_bar_findings;
        CheckAppBarActions(window, "启动默认尺寸", app_bar_findings);
        for (size_t i = 0; i < app_bar_findings.size() && i < 10; ++i)
            ADD_FAILURE() << app_bar_findings[i];
    }

    QStackedWidget* stack = FindPageStack(window);
    ASSERT_NE(stack, nullptr) << "主窗口里找不到内容页栈";
    EXPECT_GE(stack->count(), static_cast<int>(AnalysisPageCatalog().size()) + 4)
        << "内容页数量比「目录 + 总览/FFmpeg/修复/转换」还少，页面没建全";

    auto* panel = window.findChild<videoeye::ui::AnalysisPanel*>();
    ASSERT_NE(panel, nullptr);
    // 喂一份容器结构：让「文件结构 / 结构图谱 / 流媒体包」在"有数据"状态下一起量。
    panel->OnContainerStructureReady(videoeye_test::MakeRichContainerStructure());
    Pump();

    const QSize minimum = window.minimumSize();
    ASSERT_GT(minimum.width(), 0);
    ASSERT_GT(minimum.height(), 0);

    std::vector<QSize> sizes;
    // 刻意低于最小尺寸：Qt 会钳回去，这条验证"钳制之后仍没有重叠/叠字"。
    sizes.push_back(QSize(std::max(480, minimum.width() - 250), std::max(320, minimum.height() - 120)));
    sizes.push_back(minimum);
    sizes.push_back(QSize(1280, 720));
    sizes.push_back(QSize(1366, 768));
    sizes.push_back(QSize(1600, 900));
    sizes.push_back(QSize(1920, 1080));
    sizes.push_back(QSize(2560, 1440));
    sizes.push_back(QSize(3840, 2160));

    for (const QSize& requested : sizes) {
        window.resize(requested);
        Pump();
        const QSize actual = window.size();
        EXPECT_FALSE(IsBelowMinimum(actual, minimum))
            << "窗口被压到最小尺寸以下: " << actual.width() << "x" << actual.height();

        {
            std::vector<std::string> app_bar_findings;
            CheckAppBarActions(window,
                               std::to_string(actual.width()) + "x" + std::to_string(actual.height()) + " 应用栏",
                               app_bar_findings);
            for (size_t i = 0; i < app_bar_findings.size() && i < 10; ++i)
                ADD_FAILURE() << app_bar_findings[i];
        }

        int visible_widgets = 0;
        const std::vector<std::string> findings = ScanAllPages(stack, actual, &visible_widgets);
        for (size_t i = 0; i < findings.size() && i < 30; ++i)
            ADD_FAILURE() << findings[i];
        if (findings.size() > 30)
            ADD_FAILURE() << "... 另有 " << (findings.size() - 30) << " 条（已截断）";

        // 覆盖守护：控件数异常地少说明页面根本没排过，上面那些"没重叠"就没有意义。
        EXPECT_GE(visible_widgets, 100) << actual.width() << "x" << actual.height() << " 下可见控件只有 "
                                        << visible_widgets << " 个，逐页扫描可能已失效";
    }

    // 最大化：offscreen 平台会把窗口改成屏幕尺寸，并不保证遵守最小尺寸；
    // 真实平台的窗口管理器会钳住。这里按最小尺寸兜底，避免在"产品明确不支持"的
    // 尺寸上报布局问题（那只会得到一堆假红）。
    window.showMaximized();
    Pump();
    EXPECT_TRUE(window.isVisible());
    if (IsBelowMinimum(window.size(), minimum)) {
        window.resize(minimum);
        Pump();
    }
    EXPECT_FALSE(IsBelowMinimum(window.size(), minimum));
    {
        std::vector<std::string> app_bar_findings;
        CheckAppBarActions(window, "最大化", app_bar_findings);
        for (size_t i = 0; i < app_bar_findings.size() && i < 10; ++i)
            ADD_FAILURE() << app_bar_findings[i];
    }
    int maximized_visible = 0;
    const std::vector<std::string> maximized_findings = ScanAllPages(stack, window.size(), &maximized_visible);
    for (size_t i = 0; i < maximized_findings.size() && i < 20; ++i)
        ADD_FAILURE() << "最大化: " << maximized_findings[i];
    window.showNormal();
    Pump();
}

// ---------------------------------------------------------------------------
// 二、连续换页 + 连续改尺寸：侧栏选中、内容栈、当前页可见性必须始终一致
// ---------------------------------------------------------------------------
TEST(UiResizeStress, RapidResizeAndSidebarClicksKeepNavigationInSync) {
    EnsureApp();
    ResetSettingsForTest();

    MainWindow window;
    window.show();
    Pump();

    auto* sidebar = window.findChild<QListWidget*>(QStringLiteral("Sidebar"));
    QStackedWidget* stack = FindPageStack(window);
    ASSERT_NE(sidebar, nullptr) << "找不到侧栏";
    ASSERT_NE(stack, nullptr) << "找不到内容页栈";
    ASSERT_GT(sidebar->count(), 0);

    const QSize minimum = window.minimumSize();
    const std::vector<QSize> sizes = {
        minimum, QSize(1366, 768), minimum, QSize(1920, 1080), QSize(1280, 720), QSize(3840, 2160),
    };

    int switches = 0;
    for (int round = 0; round < 4; ++round) {
        for (int row = 0; row < sidebar->count(); ++row) {
            QListWidgetItem* item = sidebar->item(row);
            if (!item || !(item->flags() & Qt::ItemIsSelectable))
                continue; // 分组标题不是页面

            // 每切 3 页改一次窗口尺寸，模拟用户边拖边点。
            if (switches % 3 == 0) {
                window.resize(sizes[(switches / 3) % sizes.size()]);
                Pump();
            }
            ++switches;
            ASSERT_TRUE(ClickSidebarRow(sidebar, row)) << "侧栏第 " << row << " 行点不动";
            Pump();

            const int expected = item->data(Qt::UserRole).toInt();
            EXPECT_EQ(sidebar->currentRow(), row);
            ASSERT_EQ(stack->currentIndex(), expected)
                << "点侧栏第 " << row << " 行后内容栈停在下标 " << stack->currentIndex();
            QWidget* current = stack->currentWidget();
            ASSERT_NE(current, nullptr);
            EXPECT_TRUE(current->isVisible());
            EXPECT_GT(current->width(), 0);
            EXPECT_GT(current->height(), 0);
        }
    }
}

// ---------------------------------------------------------------------------
// 二·补：只改选择、不改 currentRow（读屏软件 / UI Automation 的 SelectionItem
//        Select 就是这种行为）：侧栏高亮动了，页面也必须跟着切。
// ---------------------------------------------------------------------------
TEST(UiResizeStress, SidebarSelectionOnlyAlsoNavigates) {
    EnsureApp();
    ResetSettingsForTest();

    MainWindow window;
    window.show();
    Pump();

    auto* sidebar = window.findChild<QListWidget*>(QStringLiteral("Sidebar"));
    QStackedWidget* stack = FindPageStack(window);
    ASSERT_NE(sidebar, nullptr);
    ASSERT_NE(stack, nullptr);

    int checked = 0;
    for (int row = 0; row < sidebar->count(); ++row) {
        QListWidgetItem* item = sidebar->item(row);
        if (!item || !(item->flags() & Qt::ItemIsSelectable))
            continue;
        const QModelIndex index = sidebar->model()->index(row, 0);
        // 模拟辅助功能：只改选择集，不碰 currentRow。
        sidebar->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect);
        Pump();

        const int expected = item->data(Qt::UserRole).toInt();
        EXPECT_EQ(stack->currentIndex(), expected) << "只改选中（不点鼠标）时第 " << row << " 行没有切页";
        ++checked;
    }
    EXPECT_GT(checked, 10) << "几乎没检查到任何页面行";
}

// ---------------------------------------------------------------------------
// 三、页签与页头开关的真实点击：点了要变，变了要能变回来
// ---------------------------------------------------------------------------
TEST(UiResizeStress, TabsAndHeaderTogglesRespondToRealClicks) {
    EnsureApp();
    ResetSettingsForTest();

    MainWindow window;
    window.show();
    window.resize(1280, 800);
    Pump();

    QStackedWidget* stack = FindPageStack(window);
    ASSERT_NE(stack, nullptr);

    int clicked_tabs = 0;
    int toggled_boxes = 0;

    for (int i = 0; i < stack->count(); ++i) {
        QWidget* page = stack->widget(i);
        if (!page)
            continue;
        stack->setCurrentIndex(i);
        Pump();

        // 页签：用鼠标点，而不是 setCurrentIndex —— 后者不验证命中区。
        for (QTabWidget* tabs : page->findChildren<QTabWidget*>()) {
            if (!tabs->isVisible() || tabs->count() < 2)
                continue;
            for (int k = 0; k < tabs->count(); ++k) {
                if (!tabs->isTabEnabled(k))
                    continue;
                ASSERT_TRUE(ClickTab(tabs->tabBar(), k)) << Where(page) << " 第 " << k << " 个页签没有几何";
                Pump();
                EXPECT_EQ(tabs->currentIndex(), k) << Where(page) << " 点击页签 " << k << " 后没有切过去";
                ++clicked_tabs;
            }
            tabs->setCurrentIndex(0);
            Pump();
        }

        // 页头「启用分析」：点一次必须变，再点必须能还原（聚合开关是三态，
        // 允许中间经过半选，但最终要回到原状态）。
        for (QCheckBox* box : page->findChildren<QCheckBox*>()) {
            if (!box->isVisible() || !box->isEnabled() || box->text() != QStringLiteral("启用分析"))
                continue;
            const Qt::CheckState before = box->checkState();
            box->click();
            Pump();
            EXPECT_NE(box->checkState(), before) << Where(page) << " 的「启用分析」点了不响应";
            int guard = 0;
            while (box->checkState() != before && guard++ < 4) {
                box->click();
                Pump();
            }
            EXPECT_EQ(box->checkState(), before) << Where(page) << " 的「启用分析」无法回到原状态";
            ++toggled_boxes;
        }
    }

    EXPECT_GT(clicked_tabs, 10) << "几乎没有点到任何页签，逐页遍历可能已失效";
    EXPECT_GT(toggled_boxes, 3) << "几乎没有点到任何页头开关，页面状态可能变了";

    // 布局段按钮：三个预设逐个点一遍，每次都要求当前页还能正常排布。
    const auto segments = window.findChildren<QPushButton*>(QStringLiteral("LayoutSegment"));
    ASSERT_EQ(segments.size(), 3) << "应用栏的布局段按钮不是 3 个";
    for (QPushButton* segment : segments) {
        segment->click();
        Pump();
        EXPECT_TRUE(segment->isChecked()) << segment->text().toStdString() << " 点完后没有被选中";

        QWidget* current = stack->currentWidget();
        ASSERT_NE(current, nullptr);
        std::vector<std::string> findings;
        ScanPage(current, CatalogPageIds(), findings, nullptr);
        for (const std::string& finding : findings)
            ADD_FAILURE() << "切到「" << segment->text().toStdString() << "」布局后: " << finding;
    }
}

// ---------------------------------------------------------------------------
// 四、极端尺寸下真实重绘：图表 / 表格 / 自绘控件的 paintEvent 不能崩
// ---------------------------------------------------------------------------
TEST(UiResizeStress, PagesRepaintAtExtremeSizes) {
    EnsureApp();
    ResetSettingsForTest();

    MainWindow window;
    window.show();
    Pump();

    QStackedWidget* stack = FindPageStack(window);
    ASSERT_NE(stack, nullptr);

    auto* panel = window.findChild<videoeye::ui::AnalysisPanel*>();
    ASSERT_NE(panel, nullptr);
    panel->OnContainerStructureReady(videoeye_test::MakeRichContainerStructure());
    Pump();

    for (const QSize& size : {window.minimumSize(), QSize(1920, 1080)}) {
        window.resize(size);
        Pump();
        for (int i = 0; i < stack->count(); ++i) {
            QWidget* page = stack->widget(i);
            if (!page)
                continue;
            stack->setCurrentIndex(i);
            Pump();

            // 直接 render 到内存图：不截图比对，只保证每种尺寸下都画得出来。
            QImage canvas(page->size(), QImage::Format_ARGB32_Premultiplied);
            ASSERT_FALSE(canvas.isNull())
                << Where(page) << " 在 " << page->width() << "x" << page->height() << " 下画布分配失败";
            canvas.fill(Qt::transparent);
            page->render(&canvas);
            EXPECT_FALSE(canvas.isNull());
        }
    }
}

// ---------------------------------------------------------------------------
// 五、画面缩放 + 视口反复变化：不露底、不越界、1:1 仍成立
// ---------------------------------------------------------------------------
TEST(UiResizeStress, VideoZoomStaysConsistentWhenViewportResizes) {
    EnsureApp();

    VideoWidget widget;
    widget.resize(800, 450);
    widget.show();
    widget.SetCenterPlayButtonVisible(false); // 中央播放按钮会盖住采样点
    const QColor frame_color(0, 200, 0);
    widget.SetFrame(SolidImage(640, 360, frame_color));
    Pump();

    const QColor background(1, 6, 14); // VideoWidget 的占位底色（#01060E）
    const double zooms[] = {0.05, 0.5, 1.0, 2.0, 8.0, 32.0};
    const QSize sizes[] = {QSize(320, 160),   QSize(640, 360), QSize(1280, 720),
                           QSize(1920, 1080), QSize(800, 450), QSize(3840, 2160)};

    for (double zoom : zooms) {
        widget.SetZoom(zoom);
        for (const QSize& size : sizes) {
            widget.resize(size);
            Pump();

            const QRectF rect = widget.DisplayRect();
            ASSERT_FALSE(rect.isEmpty()) << "zoom=" << zoom << " size=" << size.width() << "x" << size.height();

            // 适应窗口：整幅画面必须在控件内（留 1px 浮点余量）。
            if (qFuzzyCompare(zoom, 1.0)) {
                EXPECT_GE(rect.left(), -0.5);
                EXPECT_GE(rect.top(), -0.5);
                EXPECT_LE(rect.right(), widget.width() + 0.5);
                EXPECT_LE(rect.bottom(), widget.height() + 0.5);
            }
            // 画面比视口大：平移钳制后左右/上下必须贴边，不能露出背景。
            if (rect.width() > widget.width()) {
                EXPECT_LE(rect.left(), 0.5);
                EXPECT_GE(rect.right(), widget.width() - 0.5);
            } else {
                EXPECT_NEAR(rect.left(), (widget.width() - rect.width()) / 2.0, 1.0);
            }
            if (rect.height() > widget.height()) {
                EXPECT_LE(rect.top(), 0.5);
                EXPECT_GE(rect.bottom(), widget.height() - 0.5);
            } else {
                EXPECT_NEAR(rect.top(), (widget.height() - rect.height()) / 2.0, 1.0);
            }

            // 重绘：采样点落在画面里必须是帧色，落在画面外必须是底色。
            // 只对大一点的视口做，避免测试自己把时间花在 4K 缓冲上。
            if (widget.width() * widget.height() <= 1280 * 720) {
                QImage canvas(widget.size(), QImage::Format_RGB32);
                canvas.fill(background);
                widget.render(&canvas);

                const QRectF visible = rect.intersected(QRectF(widget.rect()));
                const int cx = static_cast<int>(visible.center().x());
                const int cy = static_cast<int>(visible.center().y());
                if (visible.width() >= 4 && visible.height() >= 4) {
                    const QColor inside = canvas.pixelColor(std::clamp(cx, 1, widget.width() - 2),
                                                            std::clamp(cy, 1, widget.height() - 2));
                    EXPECT_GT(inside.green(), 150)
                        << "zoom=" << zoom << " " << size.width() << "x" << size.height() << " 画面内不是帧色";
                }
                if (visible.left() > 10) {
                    const QColor outside = canvas.pixelColor(2, widget.height() / 2);
                    EXPECT_LT(outside.green(), 60)
                        << "zoom=" << zoom << " " << size.width() << "x" << size.height() << " 左侧露出了非底色";
                }
                if (visible.top() > 10) {
                    const QColor outside = canvas.pixelColor(widget.width() / 2, 2);
                    EXPECT_LT(outside.green(), 60)
                        << "zoom=" << zoom << " " << size.width() << "x" << size.height() << " 顶部露出了非底色";
                }
            }
        }
    }

    // 放大后拖到边角，再连续改视口尺寸：平移量必须重新钳制，不能把画面推出去。
    widget.resize(800, 450);
    widget.SetZoom(8.0);
    Pump();
    SendMouseDrag(widget, QPoint(400, 225), QPoint(4000, 4000));
    Pump();
    for (const QSize& size : sizes) {
        widget.resize(size);
        Pump();
        const QRectF rect = widget.DisplayRect();
        if (rect.width() > widget.width()) {
            EXPECT_LE(rect.left(), 0.5);
            EXPECT_GE(rect.right(), widget.width() - 0.5);
        }
        if (rect.height() > widget.height()) {
            EXPECT_LE(rect.top(), 0.5);
            EXPECT_GE(rect.bottom(), widget.height() - 0.5);
        }
    }

    // 1:1 像素语义在多次 resize 之后仍然成立：画面尺寸回到源尺寸。
    widget.resize(640, 360);
    widget.SetFrame(SolidImage(320, 180, frame_color));
    widget.SetActualSize();
    Pump();
    EXPECT_NEAR(widget.DisplayRect().width(), 320.0, 1.0);
    EXPECT_NEAR(widget.DisplayRect().height(), 180.0, 1.0);
    widget.ResetZoom();
    EXPECT_DOUBLE_EQ(widget.zoomFactor(), 1.0);
}
