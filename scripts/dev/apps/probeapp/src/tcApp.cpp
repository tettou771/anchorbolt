#include "tcApp.h"
#include <cmath>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

string tcApp::scene() const {
    const char* scenes[] = {"idle", "attract", "play"};
    return scenes[int(getElapsedTimef() / 5) % 3];
}

void tcApp::setup() {
    // Apart from the other test app's windows: a fully covered window renders no frames.
    setWindowPos(40, 60);
    mcp::setToolLevel(mcp::ToolLevel::Control);
    controls.setup();
    mcp::status("scene", [this] { return scene(); });
    mcp::statusGraph("frames", [this] { return frames; });
    mcp::statusGraph("visitors", [this] { return visitors; });
    mcp::statusGraph("leakKiB", [this] { return controls.leakKiB; });
    mcp::statusImage("gradient", [] {
        Pixels gradient;
        gradient.allocate(160, 90, 4);
        float phase = getElapsedTimef() * TAU * 0.1f;
        for (int y = 0; y < 90; ++y)
            for (int x = 0; x < 160; ++x)
                gradient.setColor(x, y, Color(x / 159.0f, y / 89.0f, 0.5f + 0.5f * sin(phase), 1.0f));
        return gradient;
    });

    mcp::tool("probe_echo", "Repeat text, separated by spaces")
        .level(mcp::ToolLevel::ReadOnly)
        .arg<string>("text", "Text to echo").arg<int>("repeat", "Repetitions (0..100)")
        .bind(function<json(string, int)>([](string text, int repeat) {
            repeat = clamp(repeat, 0, 100);
            string echo;
            for (int i = 0; i < repeat; ++i) { if (i) echo += " "; echo += text; }
            return json{{"status", "ok"}, {"echo", echo}, {"repeat", repeat}};
        }));
    mcp::tool("probe_fail", "Return a deliberate tool error")
        .level(mcp::ToolLevel::ReadOnly).bind([] {
            return json{{"status", "error"}, {"message", "probe_fail: deliberate failure"}};
        });
    mcp::tool("probe_throw", "Throw a deliberate exception")
        .level(mcp::ToolLevel::ReadOnly).bind([]() -> json {
            throw runtime_error("probe_throw: deliberate exception");
        });
    mcp::tool("probe_slow", "Sleep on the main thread")
        .level(mcp::ToolLevel::ReadOnly).arg<int>("ms", "Milliseconds (0..5000)")
        .bind(function<json(int)>([](int ms) {
            ms = clamp(ms, 0, 5000);
            this_thread::sleep_for(chrono::milliseconds(ms));
            return json{{"status", "ok"}, {"sleptMs", ms}};
        }));
    mcp::tool("probe_alert", "Raise an operator alert")
        .level(mcp::ToolLevel::Control).arg<string>("text", "Alert message")
        .bind(function<json(string)>([](string text) {
            mcp::alert(text);
            return json{{"status", "ok"}};
        }));
    mcp::tool("probe_hang", "Hang the main thread after replying")
        .level(mcp::ToolLevel::Control).bind([this] { return controls.schedule("hang"); });
    mcp::tool("probe_crash", "Crash after replying")
        .level(mcp::ToolLevel::Control).bind([this] { return controls.schedule("crash"); });
    mcp::tool("probe_exit", "Exit after replying")
        .level(mcp::ToolLevel::Control).arg<int>("code", "Exit code")
        .bind(function<json(int)>([this](int code) { return controls.schedule("exit", code); }));
    mcp::tool("probe_leak", "Retain touched memory every second; zero stops")
        .level(mcp::ToolLevel::Control).arg<int>("kibPerSec", "KiB per second")
        .bind(function<json(int)>([this](int rate) {
            controls.setLeak(rate);
            return json{{"status", "ok"}};
        }));
    mcp::tool("probe_mcp_off", "Stop MCP after replying; keep drawing")
        .level(mcp::ToolLevel::Control).bind([this] { return controls.schedule("mcp-off"); });
    mcp::tool("probe_burst", "Start a worker log burst")
        .level(mcp::ToolLevel::Control).arg<int>("lines", "Number of log lines")
        .bind(function<json(int)>([this](int lines) {
            controls.startBurst(lines);
            return json{{"status", "ok"}};
        }));
    mcp::tool("probe_state", "Read fixture state")
        .level(mcp::ToolLevel::ReadOnly).bind([this] {
#ifdef _WIN32
            int pid = _getpid();
#else
            int pid = getpid();
#endif
            return json{{"status", "ok"}, {"scene", scene()}, {"frames", frames},
                        {"leakKiB", controls.leakKiB}, {"bursting", controls.bursting.load()}, {"pid", pid}};
        });
}

void tcApp::update() {
    ++frames;
    controls.update();
    float now = getElapsedTimef();
    if (now >= nextVisitor) {
        nextVisitor = now + 2;
        walk = walk * 1664525u + 1013904223u;
        visitors = max(0, visitors + int((walk >> 16) % 3) - 1);
    }
}

void tcApp::draw() {
    clear(0.06f, 0.08f, 0.14f);
    setColor(0.3f, 0.85f, 0.7f);
    drawCircle(320 + 230 * sin(getElapsedTimef() * TAU * 0.2f), 210, 35);
    setColor(1.0f);
    drawBitmapString("probeapp  " + scene(), 20, 30);
    drawBitmapString("frame " + to_string(frames) + "  visitors " + to_string(visitors), 20, 50);
}
