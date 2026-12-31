// anchorbolt start: the supervision loop, with setup and teardown owned by cmdStart.
#pragma once
#include "StartInternal.h"

namespace startimpl {

class PushSender;
class CommandChannel;
class RdScanner;

// What the loop works with. Everything here belongs to cmdStart and outlives
// the loop; the pointers are null when there is no such part.
struct SuperviseInputs {
    const StartOptions& opt;
    const fs::path& inbox;
    const string& inheritedMcpToken;
    const fs::path& mcpTokenFile;
    bool& mcpTokenWritten;
    Notifier* notifier;
    PushSender* push;
    CommandChannel* channel;
    RdScanner* rdScanner;
    bool canReboot;
    string& pruneDay;   // the day old logs were last pruned
    FirstLaunch firstLaunch = FirstLaunch::Normal;   // until that launch is judged
};

struct SuperviseResult {
    bool gaveUp = false;   // the app cannot run here: no stop event was recorded
    int exitCode = 0;
};

// Launch the app, watch it and start it again until a stop is asked for.
SuperviseResult superviseApp(SuperviseInputs& in);

} // namespace startimpl
