# HEVC 运动矢量导出补丁（未启用，PoC 归档）

**状态：未纳入构建。** 本目录是 2026-11-30 验证通过的技术储备，不参与任何 preset、
不参与 CI、不被 `CMakeLists.txt` 引用。当前构建链仍使用
`cmake/ffmpeg-version.json` 锁定的 BtbN 预编译包。

存档原因与重启条件见 `docs/local/FFMPEG_MV_POC_DECISION.md`（本地文档，不进远端）。

## 它解决什么

FFmpeg 的运动矢量导出（`AV_FRAME_DATA_MOTION_VECTORS` side data）只在 H.264 与
mpegvideo 系（MPEG-1/2/4、H.263、FLV1、MSMPEG4）解码器里接了出口。HEVC 解码器内部
**始终**维护完整的 4×4 粒度 MV 表（`HEVCFrame::tab_mvf`，帧间预测必需），帧内单元也已
用 `pred_flag == PF_INTRA` 标好，但从不把它发布成 side data —— 所以 HEVC 素材在
「运动矢量与块分析」页只能拿到软件估计值，拿不到真实块划分。

本补丁只加出口，不改解码逻辑。

## 文件

| 文件 | 作用 |
|---|---|
| `patch_hevc_mvs.py` | 幂等注入脚本，直接改源码树（重复运行无副作用） |
| `0001-hevc-export-mvs.patch` | 已导出的 `git apply` / `patch -p1` 形式，等价物 |
| `verify_mvs.c` | 校验程序：逐帧 dump 矢量条数、前向/后向分布、模矢 |
| `gen_shift.py` | 生成"整帧已知平移"的 YUV 序列，用于对真值 |

两种注入方式二选一：`patch -p1 < 0001-hevc-export-mvs.patch`，或
`python3 patch_hevc_mvs.py`（在 FFmpeg 源码根目录执行）。补丁已用 `patch -p1 --dry-run`
在 FFmpeg 8.1 原始树上验证可干净应用。

## ⚠️ 时序：三次"看起来正确"的位置都是错的

这是本补丁最贵的部分，重做要再花同样时间。FFmpeg 8 的 HEVC 输出时序有三个陷阱：

1. **在 `ff_hevc_output_frames()` 导出** —— 输出被 DPB 重排，此时 `tab_mvf` 已归还
   refstruct pool 并可能被新帧复用。实测帧 N 与 N+5 的 `tab_mvf` **指针完全相同**。
   症状极具误导性：前 5~6 帧为 0，后面"正常"其实是别的帧的数据。
2. **在 `hevc_frame_start()` 导出** —— 该函数在 slice 解码**之前**运行，表是刚清零的。
3. **解码后挂到 `cur_frame->f`** —— 帧在 `hevc_frame_start()` 里就已被排进
   `output_fifo`，FIFO 用 `av_frame_ref()` 另存了一份引用，后挂的 side data 到不了调用方。

最终方案：slice 解码完成后立刻**快照**，然后按两种情况投递 ——
已入队的（低延迟流常见）遍历 `output_fifo` 按 `data[0]` 找到本帧副本直接挂；
尚未入队的（B 帧重排）存入 `HEVCContext` 上按 POC 索引的旁路表，等输出时补挂。

**`buf[0]` 不能用来认帧**：`av_frame_ref()` 会给每个 plane 新建 `AVBufferRef`，指针必然
不同；只有 `data[0]` 共享同一块内存。

## 验证结果（FFmpeg 8.1 + 纯 C 构建）

| 素材 | 真值 | 实测 |
|---|---|---|
| 整帧右移 8px | MV = (-8, 0) | 4800 条/帧，100% 命中共模 |
| 整帧上移 5px | MV = (0, 5) | 100% 命中（y 轴符号正确） |
| testsrc2 含 B 帧 | 非 I 帧全部有矢量 | 22/25，前后向均正确 |
| 1080p 8bit / 10bit | 同上 | 22/25，0.45s / 0.53s 解完整片 |

## 复现步骤

```bash
# 1. 取源码（注意版本偏差，见下）
curl -sSLO https://ffmpeg.org/releases/ffmpeg-8.1.tar.xz && tar -xf ffmpeg-8.1.tar.xz
cd ffmpeg-8.1

# 2. 注入
python3 /path/to/patch_hevc_mvs.py

# 3. 构建（无 nasm 时走纯 C，对验证逻辑无影响）
./configure --disable-x86asm --disable-doc --disable-network --disable-autodetect \
            --disable-everything --enable-decoder=hevc --enable-parser=hevc \
            --enable-demuxer=hevc,mov,matroska --enable-protocol=file \
            --disable-ffmpeg --disable-ffplay --enable-ffprobe
make -j8

# 4. 建校验程序
gcc -O2 -o ~/verify_mvs verify_mvs.c -I. -Llibavformat -Llibavcodec -Llibavutil \
    -lavformat -lavcodec -lavutil -lm -lpthread

# 5. 生成真值素材并比对
python3 gen_shift.py shift_x8.yuv 8 0 24
ffmpeg -f rawvideo -pix_fmt yuv420p -s 320x240 -r 25 -i shift_x8.yuv \
       -c:v libx265 -x265-params "log-level=none:bframes=0:keyint=250:min-keyint=250:scenecut=0" \
       shift_x8.mp4
~/verify_mvs shift_x8.mp4 --hist   # 期望模矢 (-8, 0)
```

`ffprobe -export_side_data mvs -show_frames` 也能快速确认 P/B 帧出现
`Motion vectors` side data、I 帧为空。

## 启用前必须处理的三件事

1. **版本偏差**：补丁基于 **FFmpeg 8.1**（libavcodec 62.28.100）验证，项目锁定的是
   **8.1.3**（62.28.103）。同分支但未在 8.1.3 上实测，启用前必须重新对齐并跑完整验证。
2. **许可证义务实质化**：当前是 BtbN 的 LGPLv3 **预编译包**，只需随附许可证文本 + 提供
   上游源码获取方式。一旦自己打补丁分发，就要**额外提供修改后的 FFmpeg 源码** —— 这条
   必须同步进 `cmake/ffmpeg-version.json` 的 license 块与 `THIRD_PARTY_NOTICES`。
3. **校验链改造**：`cmake/ffmpeg-version.json` 现在靠 SHA256 校验下载包。改成自建后，
   要么改成可复现构建 + 产物校验，要么固定发布自建产物并校验其哈希。

## 数据量提醒

4×4 粒度是忠实输出（零启发式），但 1080p 每帧约 13 万条 × 16B ≈ 2MB side data，
导出本身约 2~3ms/帧。若用于实时 UI，建议加一层"同 MV 合并成矩形"把记录数降到
1/16 左右，代价是丢失真实 CU 边界。
