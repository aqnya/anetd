#pragma once

namespace paths {
inline constexpr const char* kProxySocket = "/dev/socket/dnsproxyd";
inline constexpr const char* kRealSocket = "/dev/socket/dnsproxyd_real";
inline constexpr const char* kDataDir = "/data/adb/anetd";
inline constexpr const char* kDefaultRules = "/data/adb/anetd/rules";
inline constexpr const char* kLogDir = "/data/adb/anetd/log";
inline constexpr const char* kLogFile = "/data/adb/anetd/log/anetd.log";
inline constexpr const char* kPidFile = "/data/adb/anetd/anetd.pid";
inline constexpr const char* kLockFile = "/data/adb/anetd/anetd.lock";
}
