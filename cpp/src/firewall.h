#pragma once
#include <windows.h>
#include <string>

// Two Windows Firewall block rules (inbound + outbound) pin the executable
// path to the app: no telemetry, no network, even if the shell libraries
// loaded into the process tried to talk. Re-checked on every launch so a
// portable copy creates or updates them on a fresh Windows install.
namespace FirewallRules {

enum class State { Present, Missing, Error };

// Read-only check; works without elevation.
State Check(const std::wstring& exePath);

// Creates or refreshes both rules. Needs elevation (E_ACCESSDENIED otherwise).
HRESULT Add(const std::wstring& exePath);

} // namespace FirewallRules
