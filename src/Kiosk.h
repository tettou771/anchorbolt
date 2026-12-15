#pragma once

#include <filesystem>
#include <string>
#include <vector>

// The command name in one place (help texts and hints are built from it).
inline constexpr const char* kKioskCommand = "kiosk";

// `anchorbolt kiosk [--yes | --items a,b] | status | undo` — set an Ubuntu
// desktop up for unattended exhibition use (no update or crash popups, no
// notification banners, no screen blanking, lock or idle suspend, ...).
// Every change is recorded with its previous value, and `undo` restores them.
int cmdKiosk(const std::vector<std::string>& args);

// True on Ubuntu with GNOME's settings tool (gsettings) present: where
// `deploy` offers the setup.
bool kioskSuitableHere();

// The setup as `deploy` runs it after its entry question: the item list,
// then apply all / choose / quit. applyAll skips the question (--kiosk).
void kioskFromDeploy(bool applyAll);

// The record of what the setup changed (under the state dir).
std::filesystem::path kioskRecordPath();
