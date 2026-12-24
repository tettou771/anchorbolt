#include "tcApp.h"
#include <cmath>

void SecondApp::draw() {
    clear(0.65f, 0.24f, 0.06f);
    setColor(1.0f, 0.8f, 0.25f);
    drawCircle(180 + 120 * sin(getElapsedTimef() * TAU * 0.3f), 150, 25);
    setColor(1.0f);
    drawBitmapString("multiwinapp second", 20, 30);
    drawBitmapString("frame " + to_string(++frames), 20, 50);
}

void tcApp::openSecond() {
    if (second && second->isOpen()) {
        if (closingSecond) throw runtime_error("second window is still closing; retry next frame");
        return;
    }
    WindowSettings settings;
    settings.setSize(360, 240);
    settings.setTitle("multiwinapp second");
    second = createWindow(settings);
    if (!second) throw runtime_error("could not create second window");
    second->setPos(560, 460);
    second->setApp<SecondApp>();
    closingSecond = false;
}

void tcApp::setup() {
    // Apart from the other test app's windows: a fully covered window renders no frames.
    setWindowPos(40, 460);
    mcp::setToolLevel(mcp::ToolLevel::Control);
    controls.setup();
    openSecond();
    mcp::status("windows", [this] { return windowCount(); });
    mcp::statusGraph("frames", [this] { return frames; });
    mcp::tool("multi_close_second", "Request closure of the second window")
        .level(mcp::ToolLevel::Control).bind([this] {
            if (second && second->isOpen()) {
                second->close();
                closingSecond = true;
            }
            return json{{"status", "ok"}, {"windows", 1}};
        });
    mcp::tool("multi_open_second", "Open the second window if closed")
        .level(mcp::ToolLevel::Control).bind([this] {
            openSecond();
            return json{{"status", "ok"}, {"windows", 2}};
        });
}

void tcApp::update() {
    ++frames;
    controls.update();
}

void tcApp::draw() {
    clear(0.06f, 0.16f, 0.45f);
    setColor(0.3f, 0.75f, 1.0f);
    drawCircle(240 + 170 * sin(getElapsedTimef() * TAU * 0.2f), 200, 30);
    setColor(1.0f);
    drawBitmapString("multiwinapp main", 20, 30);
    drawBitmapString("frame " + to_string(frames) + "  windows " + to_string(windowCount()), 20, 50);
}
