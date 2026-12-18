// ScreenReplay - common utilities (timing, strings, paths).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sr {

// Monotonic clock in microseconds (QueryPerformanceCounter based).
int64_t NowUs();
// Milliseconds since process start (monotonic).
int64_t UptimeMs();
// Unix epoch seconds.
int64_t UnixNowSec();

std::wstring Utf8ToWide(const std::string& s);
std::string WideToUtf8(const std::wstring& s);

std::string FormatStr(const char* fmt, ...);
std::wstring FormatStrW(const wchar_t* fmt, ...);

std::string ToLowerAscii(std::string s);
std::wstring ToLower(std::wstring s);
std::string Trim(const std::string& s);

std::wstring ExeDir();
std::wstring KnownFolderPath(const GUID& id);
// %LOCALAPPDATA%\ScreenReplay (config, logs, cache).
std::wstring DefaultDataDir();
std::wstring DefaultVideoDir();

bool EnsureDir(const std::wstring& path);
bool EnsureParentDir(const std::wstring& filePath);
bool FileExists(const std::wstring& path);
uint64_t FileSizeBytes(const std::wstring& path);
uint64_t FreeBytesOnDisk(const std::wstring& path);
std::wstring FileNameOf(const std::wstring& path);
std::wstring ParentDir(const std::wstring& path);
std::wstring JoinPath(const std::wstring& dir, const std::wstring& name);

// Local time formatted "YYYY-MM-DD_HH-MM-SS".
std::wstring TimestampForFile(time_t t = 0);
// "HH:MM:SS" from milliseconds (duration).
std::wstring FormatDurationHms(int64_t ms);

}  // namespace sr
