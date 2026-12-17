#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <climits>

// 预览自绘滚动条的几何计算 —— draw()/FL_PUSH 命中/FL_DRAG 拖动三处共用一份。
//
// 为什么单独成文件（2026-12-17）：
//   预览滚动条不是 Fl_Scrollbar，而是 ViewWidget 自己画的；三处各自写了一份
//   `m_scroll_y * (vis_h - thumb_h) / max_y`。乘法的两个因子都是 int：分块文档
//   的总高随内容线性增长，实测 6.29 MB 文件约 414 万像素（见 block_layout.h 的
//   px/KB 系数），则滚到底时 m_scroll_y*(vis_h-thumb_h) 稳超 INT_MAX，32 位有符号
//   乘法回绕成负数 —— 滑块被画到视口上方（"滑块消失"），拖动 dy 也翻转符号。
//   三处公式必须逐字一致，否则又会出现"画的位置与能抓到的位置错位"那类问题
//   （FLTK 侧 D 类似的补丁见 build/FLTK_PATCHES.md 的 Fl_Scrollbar 条）。
//
//   这里把所有乘除放到 64 位上，入口仍是 int（调用方的滚动量/视口都是 int），
//   出口钳回 int 供现有 draw/fl_rectf 使用。纯计算、无 FLTK/litehtml 依赖，
//   由 test_scroll_geom 直接测试（含溢出区间的用例）。
namespace pecia {
namespace scroll_geom {

// 滑块长度：max(minLen, vis*vis/total)，再钳到 [0, vis]。
// 上游写法 `std::max(20, vis_h * vis_h / total_h)` 没有上界；当 total <= vis
// （不该画滚动条却进到命中分支）时会算出远大于轨道的长度。加钳不影响正常
// 情形（need_v 为真时 total > vis ⇒ vis²/total < vis）。
inline int thumb_length(int total, int vis, int minLen = 20) {
    if (total <= 0 || vis <= 0) return 0;
    long long len = (long long)vis * vis / total;
    if (len < minLen) len = minLen;
    if (len > vis) len = vis;
    return (int)len;
}

// 滑块沿轨道起点相对轨道原点的偏移（像素）。
// 等价于 `scroll * (vis - thumbLen) / (total - vis)`，但全程 64 位：
// 超长文档 scroll 可达数百万，乘 (vis-thumbLen) 会溢出 int32 并翻转符号。
// total-vis <= 1 时按 1 处理，与原代码 `std::max(1, ...)` 一致。
inline int thumb_offset(int total, int vis, int scroll, int thumbLen) {
    if (vis <= 0) return 0;
    long long maxScroll = (long long)total - vis;
    if (maxScroll < 1) maxScroll = 1;
    long long span = (long long)vis - thumbLen;
    if (span < 0) span = 0;
    long long off = (long long)scroll * span / maxScroll;
    if (off < 0) off = 0;
    if (off > span) off = span;
    return (int)off;
}

// 拖动 dy 像素后的目标滚动位置（绝对值，交给 scroll_to 做最终钳制）。
// 等价于 `start + dy * (total - vis) / max(1, vis - thumbLen)`，全程 64 位：
// dy * maxScroll 在超长文档下同样会溢出 int32 并翻转符号（拖上变成拖下）。
// 这里只把结果饱和到 int 范围避免窄化回绕，真正的 [0, 内容高] 钳制由
// scroll_to() 按它自己的口径完成，保持与修复前一致的语义。
inline int drag_scroll_target(int start, int dy, int total, int vis, int thumbLen) {
    long long maxScroll = (long long)total - vis;
    if (maxScroll < 1) maxScroll = 1;
    long long span = (long long)vis - thumbLen;
    if (span < 1) span = 1;   // 极小面板下限，与原代码一致
    long long delta = (long long)dy * maxScroll / span;
    long long target = (long long)start + delta;
    if (target > INT_MAX) target = INT_MAX;
    if (target < INT_MIN) target = INT_MIN;
    return (int)target;
}

} // namespace scroll_geom
} // namespace pecia
