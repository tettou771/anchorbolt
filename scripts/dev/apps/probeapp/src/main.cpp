#include "tcApp.h"

int main() {
    WindowSettings settings;
    settings.setSize(640, 360);
    settings.setTitle("probeapp");
    return TC_RUN_APP(tcApp, settings);
}
