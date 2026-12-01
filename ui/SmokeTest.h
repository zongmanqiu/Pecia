// SmokeTest.h - test hook for the UI smoke test.
//
// When set true, modal windows return from show()/runModal() immediately
// after building + showing (instead of blocking in their internal
// `while (shown()) Fl::wait()` loop). No behavior in normal runs changes.
// Declared header-only/inline so the flag is a single global shared by the
// main target and the test target.
#pragma once

#include <deque>

namespace ui {
inline bool g_smokeMode = false;
inline int g_smokeConfirmResult = -1;
// Per-dialog answer queue: when non-empty, ConfirmDialog::run() pops the
// front value (lets one scenario answer several prompts differently, e.g.
// "Don't Save" on the first tab and "Cancel" on the second). Empty queue
// falls back to g_smokeConfirmResult.
inline std::deque<int> g_smokeConfirmSequence;
}
