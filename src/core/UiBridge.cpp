// UiBridge.cpp - global bridge holder. The concrete implementation is
// provided by the UI layer (ui/UiBridge.cpp) and installed at startup.
#include "core/UiBridge.h"

#include <atomic>

namespace {
// Core/worker threads read the bridge while the UI thread installs or
// replaces it at startup/teardown; a plain pointer would be a data race.
std::atomic<UiBridge *> g_bridge{nullptr};

class NullUiBridge : public UiBridge {
public:
    void message(const char *, const char *, const char *) override {}
    ConfirmChoice confirm(const char *, const char *,
                          const char *, const char *, const char *) override {
        return ConfirmChoice::Dismissed;
    }
};
NullUiBridge g_nullBridge;
}

UiBridge *uiBridge() {
    UiBridge *bridge = g_bridge.load();
    return bridge ? bridge : &g_nullBridge;
}
void setUiBridge(UiBridge *bridge) { g_bridge.store(bridge); }
