#include "tcApp.h"

int main() {
    WindowSettings settings;
    settings.setSize(480, 320);
    settings.setTitle("multiwinapp main");
    return TC_RUN_APP(tcApp, settings);
}
