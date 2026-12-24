#pragma once

#include <TrussC.h>
#include "ProbeControls.h"
using namespace std;
using namespace tc;

class tcApp : public App {
public:
    void setup() override;
    void update() override;
    void draw() override;
    void exit() override { controls.stopBurst(); }

private:
    string scene() const;
    ProbeControls controls;
    unsigned long long frames = 0;
    unsigned int walk = 1;
    int visitors = 0;
    float nextVisitor = 0;
};
