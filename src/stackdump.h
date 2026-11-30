#pragma once
// Dev: log the calling thread and its return-address chain (module+offset) - HFWVR frame structure research.
namespace stackdump {
void Log(const char* what);
}
