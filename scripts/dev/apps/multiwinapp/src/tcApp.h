#pragma once

#include <TrussC.h>
#include "ProbeControls.h"
using namespace std;
using namespace tc;

class SecondApp : public App {
public:
    void draw() override;
private:
    unsigned long long frames = 0;
};

class tcApp : public App {
public:
    void setup() override;
    void update() override;
    void draw() override;
    void exit() override { controls.stopBurst(); }

private:
    void openSecond();
    int windowCount() const { return second && second->isOpen() ? 2 : 1; }
    shared_ptr<Window> second;
    bool closingSecond = false;
    ProbeControls controls;
    unsigned long long frames = 0;
};
