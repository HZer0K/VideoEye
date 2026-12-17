// 图形字幕（PGS / DVB）段头解析（从 SubtitleAnalyzer.cpp 拆出）。
//
// 只读段头（PCS / WDS / page composition / region composition），统计窗口、对象、
// 画幅与上屏次数；不解像素、不做 OCR（D3 边界）。与主流程的接口只有一个
// ParseGraphicPacket，按包累积 GraphicSlot 里的跨包状态。

#include "core/analysis/diagnostics/SubtitleAnalyzer.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace videoeye {

namespace {

int ReadBe16(const uint8_t* p) {
    return (static_cast<int>(p[0]) << 8) | p[1];
}

// 一次上屏（display set / page）的段头摘要。只读头，不碰像素。
struct GraphicPresentation {
    uint32_t id = 0; // PGS composition_number / DVB page version
    int object_count = 0;
    int region_count = 0;
    int screen_width = 0;
    int screen_height = 0;
    int out_of_bounds = 0;
    // PGS：对象在 PCS 里只有起点，尺寸在 ODS 里；窗口在 WDS 里。优先用 WDS 判越界，
    // 没有 WDS 时退到"对象起点是否已经落在画面外"。
    int max_object_x = 0;
    int max_object_y = 0;
    bool bounds_checked = false;
    // DVB：region 位置在 page composition 里，尺寸在 region composition 里，
    // 两者可能分包到达 —— 先把位置攒下来，整包解析完再判越界。
    std::vector<int> region_positions; // [region_id, x, y] 平铺

    bool HasContent() const {
        return object_count > 0 || region_count > 0;
    }
};

// PGS：raw 段是 type(1) + size(2) + payload；.sup 文件每段前还有
// "PG" + pts(4) + dts(4)，共 10 字节。两种封装都要认。
void ParsePgsPayload(const uint8_t* data, size_t size, std::vector<GraphicPresentation>& out, int& windows_max) {
    if (data == nullptr || size < 3)
        return;
    const bool sup = size >= 13 && data[0] == 'P' && data[1] == 'G';
    size_t pos = 0;
    GraphicPresentation current;
    bool open = false;
    auto flush = [&out, &current, &open]() {
        if (!open)
            return;
        if (!current.bounds_checked && current.screen_width > 0 && current.object_count > 0 &&
            (current.max_object_x >= current.screen_width || current.max_object_y >= current.screen_height)) {
            ++current.out_of_bounds;
        }
        out.push_back(current);
        current = GraphicPresentation{};
        open = false;
    };

    while (pos + 3 <= size) {
        if (sup) {
            if (pos + 13 > size)
                break;
            pos += 10;
        }
        const int type = data[pos];
        const int length = ReadBe16(data + pos + 1);
        pos += 3;
        if (length < 0 || pos + static_cast<size_t>(length) > size)
            break;
        const uint8_t* p = data + pos;

        if (type == 0x16) { // Presentation Composition Segment
            flush();
            if (length >= 11) {
                current.screen_width = ReadBe16(p);
                current.screen_height = ReadBe16(p + 2);
                current.id = static_cast<uint32_t>(ReadBe16(p + 5));
                current.object_count = p[10];
                size_t off = 11;
                for (int i = 0; i < current.object_count && off + 8 <= static_cast<size_t>(length); ++i) {
                    const uint8_t flags = p[off + 3];
                    const int x = ReadBe16(p + off + 4);
                    const int y = ReadBe16(p + off + 6);
                    if (x > current.max_object_x)
                        current.max_object_x = x;
                    if (y > current.max_object_y)
                        current.max_object_y = y;
                    off += 8 + ((flags & 0x80) ? 8 : 0);
                }
                open = true;
            }
        } else if (type == 0x17) { // Window Definition Segment
            if (length >= 1) {
                const int count = p[0];
                if (count > windows_max)
                    windows_max = count;
                if (open) {
                    // WDS 给出了窗口的权威外框，后续不再用对象起点兜底
                    current.bounds_checked = true;
                    size_t off = 1;
                    for (int i = 0; i < count && off + 9 <= static_cast<size_t>(length); ++i, off += 9) {
                        const int x = ReadBe16(p + off + 1);
                        const int y = ReadBe16(p + off + 3);
                        const int w = ReadBe16(p + off + 5);
                        const int h = ReadBe16(p + off + 7);
                        if (current.screen_width > 0 &&
                            (x + w > current.screen_width || y + h > current.screen_height)) {
                            ++current.out_of_bounds;
                        }
                    }
                }
            }
        }
        pos += static_cast<size_t>(length);
    }
    flush();
}

// DVB：每个段是 sync(0x0F) + type(1) + page_id(2) + length(2) + payload。
// page composition 给区域位置与数量，region composition 给区域尺寸；
// 区域尺寸跨包到达，状态保存在 regions（[id, width, height] 平铺）。
void ParseDvbPayload(const uint8_t* data, size_t size, int screen_width, int screen_height, std::vector<int>& regions,
                     std::vector<GraphicPresentation>& out, int& objects_max) {
    if (data == nullptr)
        return;
    size_t pos = 0;
    while (pos + 6 <= size) {
        if (data[pos] != 0x0F) {
            ++pos;
            continue;
        }
        const int type = data[pos + 1];
        const int length = ReadBe16(data + pos + 4); // sync + type + page_id(2) 之后
        pos += 6;
        if (length < 0 || pos + static_cast<size_t>(length) > size)
            break;
        const uint8_t* p = data + pos;

        if (type == 0x10) { // Page Composition Segment
            GraphicPresentation presentation;
            presentation.screen_width = screen_width;
            presentation.screen_height = screen_height;
            if (length >= 2) {
                presentation.id = static_cast<uint32_t>((p[1] >> 4) & 0x0F);
                size_t off = 2;
                while (off + 6 <= static_cast<size_t>(length)) {
                    const int region_id = p[off];
                    const int x = ReadBe16(p + off + 2);
                    const int y = ReadBe16(p + off + 4);
                    ++presentation.region_count;
                    presentation.region_positions.push_back(region_id);
                    presentation.region_positions.push_back(x);
                    presentation.region_positions.push_back(y);
                    off += 6;
                }
            }
            out.push_back(presentation);
        } else if (type == 0x11) { // Region Composition Segment
            if (length >= 10) {
                const int region_id = p[0];
                const int width = ReadBe16(p + 2);
                const int height = ReadBe16(p + 4);
                bool replaced = false;
                for (size_t r = 0; r + 2 < regions.size(); r += 3) {
                    if (regions[r] != region_id)
                        continue;
                    regions[r + 1] = width;
                    regions[r + 2] = height;
                    replaced = true;
                    break;
                }
                if (!replaced) {
                    regions.push_back(region_id);
                    regions.push_back(width);
                    regions.push_back(height);
                }
                const int objects = (length - 10) / 6;
                if (objects > objects_max)
                    objects_max = objects;
            }
        }
        pos += static_cast<size_t>(length);
    }

    // 位置与尺寸可能分包到达：整包解析完再统一判越界
    for (GraphicPresentation& presentation : out) {
        for (size_t i = 0; i + 2 < presentation.region_positions.size(); i += 3) {
            for (size_t r = 0; r + 2 < regions.size(); r += 3) {
                if (regions[r] != presentation.region_positions[i])
                    continue;
                if (presentation.screen_width > 0 &&
                    (presentation.region_positions[i + 1] + regions[r + 1] > presentation.screen_width ||
                     presentation.region_positions[i + 2] + regions[r + 2] > presentation.screen_height)) {
                    ++presentation.out_of_bounds;
                }
                break;
            }
        }
    }
}

} // namespace

SubtitleAnalyzer::GraphicSlot* SubtitleAnalyzer::FindOrCreateGraphicSlot(int stream_index) {
    for (GraphicSlot& slot : graphic_slots_) {
        if (slot.stream_index == stream_index)
            return &slot;
    }
    GraphicSlot slot;
    slot.stream_index = stream_index;
    graphic_slots_.push_back(std::move(slot));
    return &graphic_slots_.back();
}

void SubtitleAnalyzer::ParseGraphicPacket(model::SubtitleStreamInfo& info, const uint8_t* data, size_t size,
                                          double ts) {
    if (data == nullptr || size < 3)
        return;
    if (info.format != model::SubtitleFormat::HdmvPgs && info.format != model::SubtitleFormat::DvbSubtitle)
        return;

    GraphicSlot* slot = FindOrCreateGraphicSlot(info.stream_index);
    std::vector<GraphicPresentation> presentations;
    int windows_max = 0;
    int objects_max = 0;
    if (info.format == model::SubtitleFormat::HdmvPgs) {
        ParsePgsPayload(data, size, presentations, windows_max);
    } else {
        ParseDvbPayload(data, size, video_width_, video_height_, slot->regions, presentations, objects_max);
    }
    if (presentations.empty() && windows_max == 0 && objects_max == 0)
        return;

    model::GraphicSubtitleStats& stats = info.graphic;
    stats.present = true;
    if (windows_max > stats.window_count_max)
        stats.window_count_max = windows_max;
    if (objects_max > stats.object_count_max)
        stats.object_count_max = objects_max;

    for (const GraphicPresentation& presentation : presentations) {
        // 同一显示集可能被拆进多个包重复投递：时间与编号都相同就不重复记账
        if (slot->has_last && presentation.id == slot->last_id && ts >= 0.0 && std::fabs(ts - slot->last_ts) < 1e-6) {
            continue;
        }
        if (slot->has_last && slot->last_had_content && ts >= 0.0 && slot->last_ts >= 0.0) {
            const double gap = ts - slot->last_ts;
            // 一帧（约 40ms）内就被替换/清掉：观众实际看不到这条字幕
            if (gap >= -1e-6 && gap < 0.05)
                ++stats.zero_duration_count;
        }

        ++stats.presentation_count;
        if (!presentation.HasContent())
            ++stats.empty_presentation_count;
        if (presentation.object_count > stats.object_count_max)
            stats.object_count_max = presentation.object_count;
        if (presentation.screen_width > stats.screen_width)
            stats.screen_width = presentation.screen_width;
        if (presentation.screen_height > stats.screen_height)
            stats.screen_height = presentation.screen_height;
        stats.out_of_bounds_count += presentation.out_of_bounds;

        slot->has_last = ts >= 0.0;
        slot->last_ts = ts;
        slot->last_id = presentation.id;
        slot->last_had_content = presentation.HasContent();
    }
}

} // namespace videoeye
