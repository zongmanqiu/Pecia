// test_scroll_geom.cpp - 预览自绘滚动条几何的回归测试（mdview/scroll_geom.h）。
//
// 背景（2026-12-17）：用户用 6.29 MB / 40 万行的 big_preview_test.md 复现出
// "渲染后快速拖动垂直滑块，滑块有时消失"。定位到 ViewWidget 滚动条三处各自
// 用 int 写 `m_scroll_y * (vis_h - thumb_h)`：分块文档总高按实测密度 674 px/KB
// 可达 414 万像素，滚到底时该乘积 2.8e9 超 INT_MAX(2.147e9)，32 位有符号回绕
// 成负数，thumb_y 落到视口上方（画不出来）；同样的溢出让拖动 dy 翻转符号。
//
// 这是"计算溢出"而非"平台行为"，所以测试直接喂那组长文档数值给生产函数本身
// （不是复刻）：修复前这些用例必红，修复后必绿。同时覆盖短文档的既有语义，
// 保证 64 位化没有改变正常文档的位置/长度/拖动量。

#include "test_assert.h"
#include "mdview/scroll_geom.h"

#include <climits>

using pecia::scroll_geom::drag_scroll_target;
using pecia::scroll_geom::thumb_length;
using pecia::scroll_geom::thumb_offset;

// 正常文档：结果与修复前的 int 公式逐字节一致。
static void test_normal_document() {
    const int total = 20000, vis = 700, thumb = thumb_length(total, vis);
    CHECK_EQ(thumb, 24);                       // max(20, 700*700/20000=24)
    CHECK_EQ(thumb_offset(total, vis, 0, thumb), 0);
    CHECK_EQ(thumb_offset(total, vis, total - vis, thumb), vis - thumb);
    CHECK_EQ(thumb_offset(total, vis, (total - vis) / 2, thumb), (vis - thumb) / 2);

    // 拖动：dy 落在轨道内，位移按 内容可滚距 / 可拖距 比例换算。
    const int start = 1000;
    const int target = drag_scroll_target(start, 200, total, vis, thumb);
    const long long expect = 1000LL + 200LL * (total - vis) / (vis - thumb);
    CHECK_EQ(target, (int)expect);
}

// 超长文档（真实复现区间）：总高 4,141,071 px，m_scroll_y 到底。
// 修复前 m_scroll_y*(vis-thumb_h) = 2,815,928,280 > INT_MAX → 回绕为负。
static void test_huge_document_no_overflow() {
    const int total = 4141071, vis = 700;
    const int thumb = thumb_length(total, vis);
    CHECK_EQ(thumb, 20);                       // 700*700/4141071 = 0 → 下限 20

    const int scroll = total - vis;            // 拖到最底（探针里的滚到底状态）
    const int off = thumb_offset(total, vis, scroll, thumb);
    // 修复前这里会是负偏移（y()+负数 → 滑块画到视口上方 = "消失"）。
    CHECK(off >= 0);
    CHECK_EQ(off, vis - thumb);                // 满量程时滑块贴轨道底
    CHECK_EQ(off, 680);

    // 中间位置也不能溢出；偏移应落在 [0, vis-thumb] 且单调随 scroll 增长。
    const int mid = thumb_offset(total, vis, total / 2, thumb);
    CHECK(mid > 0 && mid < off);
    CHECK_EQ(mid, (int)((long long)(total / 2) * (vis - thumb) / (total - vis)));
}

// 超长文档的拖动：dy=600 时 delta = 3,653,268，修复前
// 600 * 4,141,371 = 2,484,822,600 > INT_MAX → 回绕为 -2,662,859（符号翻转）。
static void test_huge_document_drag_direction() {
    const int total = 4141071, vis = 700, thumb = 20;
    const int start = 0;

    const int down = drag_scroll_target(start, 600, total, vis, thumb);
    CHECK(down > 0);                           // 修复前为负 → 向下拖变成向上跳
    CHECK_EQ(down, 3653268);

    const int up = drag_scroll_target(2000000, -600, total, vis, thumb);
    CHECK(up < 2000000);                       // 向上拖必须减小滚动量（修复前反而增大）
    // 目标可为负 —— 最终 [0, ...] 钳制由 scroll_to 负责，这里只保证没有 int32 回绕。
    CHECK_EQ(up, 2000000 - 3653268);

    // 目标若溢出 int 范围，应饱和到 INT_MAX 而不是窄化回绕成负数。
    const int sat = drag_scroll_target(0, 600000, total, vis, thumb);
    CHECK_EQ(sat, INT_MAX);
}

// 退化区间：不该画滚动条却进了命中分支（total <= vis），不能除零、长度不越界。
static void test_degenerate() {
    CHECK_EQ(thumb_length(100, 700), 700);     // 钳到轨道长度，不再是 4900
    CHECK_EQ(thumb_offset(100, 700, 0, 700), 0);
    CHECK_EQ(thumb_offset(100, 700, 100, 700), 0);
    // 退化区间 span 被钳到 1，delta=dy；最终范围钳制仍由 scroll_to 负责，
    // 这里只要求不除零、不产生 int 回绕。
    CHECK_EQ(drag_scroll_target(0, 10, 100, 700, 700), 10);
    CHECK_EQ(thumb_length(0, 0), 0);
    CHECK_EQ(thumb_offset(0, 0, 0, 0), 0);
}

int main() {
    test_normal_document();
    test_huge_document_no_overflow();
    test_huge_document_drag_direction();
    test_degenerate();

    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
