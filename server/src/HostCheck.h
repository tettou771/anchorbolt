#pragma once

#include <string>
#include <vector>

// Which Host header values `serve` answers while it has no login (no
// operator registered and no --require-auth): IP addresses, localhost, this
// machine's own name and the host of --public-url. Serve.cpp applies it to
// every request except the venue endpoints (/api/v/).

namespace hostcheck {

// This machine's host name as the OS reports it ("" if it cannot be read).
std::string machineName();

// The names allowed besides IP addresses and localhost, lowercase: the
// machine name with and without ".local", and the host of `publicUrl`
// (already normalized by --public-url; "" = none).
std::vector<std::string> ownNames(const std::string& machine, const std::string& publicUrl);

// True when `hostHeader` (host[:port]) is an IPv4 address, a bracketed IPv6
// address, localhost or one of `names`. Case and one trailing dot on the
// name are ignored. An empty value is false.
bool allowed(const std::string& hostHeader, const std::vector<std::string>& names);

// `anchorbolt-server host-selftest` (not in the help): table tests for the
// functions above. Exit 0 when every check passes.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace hostcheck
