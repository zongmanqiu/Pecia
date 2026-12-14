// test_mainwindow_stubs.cpp - empty stubs for MainWindow static callbacks
// referenced by Editor.cpp but not needed in unit tests.
#include "ui/MainWindow.h"

void MainWindow::cbToggleWrap(Fl_Widget *, void *) {}
void MainWindow::cbToggleLineNumbers(Fl_Widget *, void *) {}
void MainWindow::cbToggleStatusbar(Fl_Widget *, void *) {}
void MainWindow::cbToggleMenuBar(Fl_Widget *, void *) {}
void MainWindow::cbToggleScriptBar(Fl_Widget *, void *) {}
void MainWindow::cbToggleSidePanel(Fl_Widget *, void *) {}
void MainWindow::cbToggleHighlightLine(Fl_Widget *, void *) {}
void MainWindow::cbToggleShowWhitespace(Fl_Widget *, void *) {}
bool MainWindow::nativeEditorShortcutAllowed(int, unsigned) const { return true; }
bool MainWindow::hasShortcutBinding(int, unsigned) const { return false; }
void MainWindow::syncPreviewMenu() {}
void MainWindow::syncAutoRefreshMenu() {}
MainWindow::Tab *MainWindow::activeTab() { return nullptr; }
bool MainWindow::canGoToLine() const { return true; }
