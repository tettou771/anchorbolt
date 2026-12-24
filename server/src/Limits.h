#pragma once

#include <chrono>
#include <string>
#include <vector>

namespace limits {

struct Retention {
    int keepDays = 90;
    int logDays = -1, heartbeatDays = -1, eventDays = -1, imageDays = -1;
    int thumbFullHours = 24;
};

// Resolve omitted per-kind values after all options have been parsed.
Retention resolve(Retention r);
int daysForPrefix(const std::string& prefix, const Retention& r);
std::string dropDate(std::chrono::system_clock::time_point now, int days);
std::string dropStamp(std::chrono::system_clock::time_point now, int days);
std::string hourlyBefore(std::chrono::system_clock::time_point now, int hours);
std::string thumbWindowText(int thumbFullHours, int imageDays);
bool parseCount(const std::string& text, int lo, int hi, int& out);

int cmdSelftest(const std::vector<std::string>& args);

}  // namespace limits
