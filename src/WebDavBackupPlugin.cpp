#include "PluginInterface.h"

#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <comdef.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

#ifndef TM_WEBDAV_BACKUP_VERSION
#define TM_WEBDAV_BACKUP_VERSION L"1.0.0"
#endif

namespace
{
constexpr const wchar_t* kConfigFileName = L"TrafficMonitorWebDavBackup.ini";
constexpr const wchar_t* kPluginName = L"WebDAV备份";
constexpr const wchar_t* kPluginVersion = TM_WEBDAV_BACKUP_VERSION;
constexpr const wchar_t* kLegacyDefaultWebDavUrl = L"https://example.com/dav";
constexpr const wchar_t* kDefaultWebDavUrl = L"";
constexpr const wchar_t* kDefaultWebDavPath = L"/TrafficMonitor";
constexpr const wchar_t* kBackupFilePrefix = L"TrafficMonitorBackup-";
constexpr const wchar_t* kBackupFileSuffix = L".zip";
constexpr const wchar_t* kDefaultScheduleCron = L"0 3 * * *";
constexpr int kDefaultKeepCount = 3;

struct PluginConfig
{
    std::wstring url;
    std::wstring path;
    std::wstring username;
    std::wstring password;
    bool include_config_dir{ true };
    bool include_plugins{ true };
    bool include_skins{ true };
    bool include_history{ true };
    int keep_count{ kDefaultKeepCount };
    bool schedule_enabled{};
    std::wstring schedule_cron{ kDefaultScheduleCron };
};

std::wstring TrimSlash(std::wstring value)
{
    while (!value.empty() && (value.back() == L'\\' || value.back() == L'/'))
        value.pop_back();
    return value;
}

std::wstring AddBackslash(std::wstring value)
{
    if (!value.empty() && value.back() != L'\\')
        value.push_back(L'\\');
    return value;
}

std::wstring GetModulePath()
{
    HMODULE module{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&GetModulePath), &module);

    std::wstring buffer(MAX_PATH, L'\0');
    DWORD size{};
    do
    {
        size = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (size >= buffer.size())
            buffer.resize(buffer.size() * 2, L'\0');
    } while (size >= buffer.size());
    buffer.resize(size);
    return buffer;
}

std::wstring GetDllDirectoryPath()
{
    fs::path path(GetModulePath());
    return path.parent_path().wstring();
}

std::wstring GetProgramDirectoryPath()
{
    fs::path directory(GetDllDirectoryPath());
    if (_wcsicmp(directory.filename().c_str(), L"plugins") == 0)
        return directory.parent_path().wstring();
    return directory.wstring();
}

std::wstring GetTimestamp()
{
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[32]{};
    swprintf_s(buffer, L"%04u%02u%02u-%02u%02u%02u", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    return buffer;
}

std::wstring GetDisplayTimestamp()
{
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[32]{};
    swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    return buffer;
}

bool FileExists(const fs::path& path)
{
    std::error_code error;
    return fs::exists(path, error) && fs::is_regular_file(path, error);
}

bool DirectoryExists(const fs::path& path)
{
    std::error_code error;
    return fs::exists(path, error) && fs::is_directory(path, error);
}

void EnsureDirectory(const fs::path& path)
{
    std::error_code error;
    fs::create_directories(path, error);
}

bool IsSamePath(const fs::path& left, const fs::path& right)
{
    std::error_code error;
    const auto canonical_left = fs::weakly_canonical(left, error);
    if (error)
        return false;
    const auto canonical_right = fs::weakly_canonical(right, error);
    if (error)
        return false;
    return _wcsicmp(canonical_left.c_str(), canonical_right.c_str()) == 0;
}

bool CopyDirectoryContents(const fs::path& source, const fs::path& target, std::wstring& error_message, const fs::path* skip_destination = nullptr)
{
    if (!DirectoryExists(source))
        return true;

    std::error_code error;
    fs::create_directories(target, error);
    if (error)
    {
        error_message = L"创建目录失败：" + target.wstring();
        return false;
    }

    for (const auto& entry : fs::recursive_directory_iterator(source, error))
    {
        if (error)
        {
            error_message = L"遍历目录失败：" + source.wstring();
            return false;
        }

        const auto relative_path = fs::relative(entry.path(), source, error);
        if (error)
            continue;

        const auto destination = target / relative_path;
        if (entry.is_directory(error))
        {
            fs::create_directories(destination, error);
        }
        else if (entry.is_regular_file(error))
        {
            if (skip_destination && IsSamePath(destination, *skip_destination))
                continue;
            fs::create_directories(destination.parent_path(), error);
            fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, error);
        }

        if (error)
        {
            error_message = L"复制文件失败：" + entry.path().wstring();
            return false;
        }
    }
    return true;
}

bool CopyFileIfExists(const fs::path& source, const fs::path& target, std::wstring& error_message)
{
    if (!FileExists(source))
        return true;

    std::error_code error;
    fs::create_directories(target.parent_path(), error);
    fs::copy_file(source, target, fs::copy_options::overwrite_existing, error);
    if (error)
    {
        error_message = L"复制文件失败：" + source.wstring();
        return false;
    }
    return true;
}

bool WriteEmptyZip(const fs::path& zip_path)
{
    const unsigned char empty_zip[] = { 0x50, 0x4b, 0x05, 0x06, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    std::ofstream file(zip_path, std::ios::binary | std::ios::trunc);
    if (!file)
        return false;
    file.write(reinterpret_cast<const char*>(empty_zip), sizeof(empty_zip));
    return static_cast<bool>(file);
}

bool InvokePowerShell(const std::wstring& arguments, DWORD& exit_code)
{
    std::wstring command = L"powershell.exe -NoProfile -ExecutionPolicy Bypass " + arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};

    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');

    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        return false;

    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

std::wstring QuotePowerShell(const std::wstring& value)
{
    std::wstring escaped;
    escaped.reserve(value.size() + 2);
    escaped.push_back(L'\'');
    for (wchar_t ch : value)
    {
        if (ch == L'\'')
            escaped += L"''";
        else
            escaped.push_back(ch);
    }
    escaped.push_back(L'\'');
    return escaped;
}

bool ZipDirectory(const fs::path& source_directory, const fs::path& zip_path, std::wstring& error_message)
{
    std::error_code error;
    fs::remove(zip_path, error);
    if (!WriteEmptyZip(zip_path))
    {
        error_message = L"创建 zip 文件失败：" + zip_path.wstring();
        return false;
    }

    DWORD exit_code{};
    std::wstring arguments = L"-Command \"Get-ChildItem -LiteralPath " + QuotePowerShell(source_directory.wstring()) +
        L" -Force | Compress-Archive -DestinationPath " + QuotePowerShell(zip_path.wstring()) + L" -Force\"";

    if (!InvokePowerShell(arguments, exit_code) || exit_code != 0)
    {
        error_message = L"压缩备份文件失败";
        return false;
    }
    return true;
}

bool ExpandZip(const fs::path& zip_path, const fs::path& target_directory, std::wstring& error_message)
{
    EnsureDirectory(target_directory);
    DWORD exit_code{};
    std::wstring arguments = L"-Command \"Expand-Archive -LiteralPath " + QuotePowerShell(zip_path.wstring()) +
        L" -DestinationPath " + QuotePowerShell(target_directory.wstring()) + L" -Force\"";
    if (!InvokePowerShell(arguments, exit_code) || exit_code != 0)
    {
        error_message = L"解压备份文件失败";
        return false;
    }
    return true;
}

std::wstring ReadIniString(const fs::path& path, const wchar_t* section, const wchar_t* key, const wchar_t* fallback = L"")
{
    std::wstring buffer(4096, L'\0');
    DWORD length = GetPrivateProfileStringW(section, key, fallback, buffer.data(), static_cast<DWORD>(buffer.size()), path.c_str());
    buffer.resize(length);
    return buffer;
}

bool ReadIniBool(const fs::path& path, const wchar_t* section, const wchar_t* key, bool fallback)
{
    return GetPrivateProfileIntW(section, key, fallback ? 1 : 0, path.c_str()) != 0;
}

int ReadIniInt(const fs::path& path, const wchar_t* section, const wchar_t* key, int fallback)
{
    return GetPrivateProfileIntW(section, key, fallback, path.c_str());
}

int NormalizeKeepCount(int keep_count)
{
    if (keep_count < 1)
        return kDefaultKeepCount;
    if (keep_count > 999)
        return 999;
    return keep_count;
}

bool HasIniValue(const fs::path& path, const wchar_t* section, const wchar_t* key)
{
    constexpr wchar_t sentinel[] = L"\x1f";
    wchar_t buffer[8]{};
    const DWORD length = GetPrivateProfileStringW(section, key, sentinel, buffer, static_cast<DWORD>(_countof(buffer)), path.c_str());
    return !(length == 1 && buffer[0] == sentinel[0]);
}

bool SplitLegacyWebDavUrl(std::wstring& url, std::wstring& path)
{
    const size_t scheme_end = url.find(L"://");
    const size_t host_start = scheme_end == std::wstring::npos ? 0 : scheme_end + 3;
    const size_t path_start = url.find(L'/', host_start);
    if (path_start == std::wstring::npos || path_start + 1 >= url.size())
        return false;

    path = url.substr(path_start);
    url = url.substr(0, path_start);
    return true;
}

std::wstring NormalizeWebDavPath(std::wstring path)
{
    std::replace(path.begin(), path.end(), L'\\', L'/');
    return path;
}

bool EndsWithInsensitive(const std::wstring& value, const wchar_t* suffix)
{
    const size_t suffix_length = wcslen(suffix);
    if (value.size() < suffix_length)
        return false;
    return _wcsicmp(value.c_str() + value.size() - suffix_length, suffix) == 0;
}

std::wstring NormalizeRemoteDirectoryPath(std::wstring path)
{
    path = NormalizeWebDavPath(path);
    while (path.size() > 1 && path.back() == L'/')
        path.pop_back();

    const size_t slash = path.find_last_of(L'/');
    const std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (EndsWithInsensitive(name, kBackupFileSuffix))
    {
        if (slash == std::wstring::npos || slash == 0)
            return L"/";
        return path.substr(0, slash);
    }
    return path.empty() ? kDefaultWebDavPath : path;
}

std::wstring CombineWebDavPath(std::wstring base_path, std::wstring remote_path)
{
    base_path = NormalizeWebDavPath(base_path);
    remote_path = NormalizeWebDavPath(remote_path);

    if (base_path.empty())
        base_path = L"/";
    if (remote_path.empty())
        return base_path;

    while (!remote_path.empty() && remote_path.front() == L'/')
        remote_path.erase(remote_path.begin());
    while (base_path.size() > 1 && base_path.back() == L'/')
        base_path.pop_back();

    if (base_path == L"/")
        return L"/" + remote_path;
    return base_path + L"/" + remote_path;
}

std::wstring CombineRemoteFilePath(const PluginConfig& config, const std::wstring& file_name)
{
    return CombineWebDavPath(config.path, file_name);
}

std::wstring MakeBackupFileName()
{
    return std::wstring(kBackupFilePrefix) + GetTimestamp() + kBackupFileSuffix;
}

bool IsBackupFileName(const std::wstring& value)
{
    const size_t prefix_length = wcslen(kBackupFilePrefix);
    return value.size() > prefix_length + wcslen(kBackupFileSuffix) &&
        _wcsnicmp(value.c_str(), kBackupFilePrefix, prefix_length) == 0 &&
        EndsWithInsensitive(value, kBackupFileSuffix);
}

std::wstring TrimWhitespace(const std::wstring& value);

void CreateDefaultConfig(const fs::path& config_path)
{
    if (FileExists(config_path))
        return;

    EnsureDirectory(config_path.parent_path());
    WritePrivateProfileStringW(L"webdav", L"url", kDefaultWebDavUrl, config_path.c_str());
    WritePrivateProfileStringW(L"webdav", L"path", kDefaultWebDavPath, config_path.c_str());
    WritePrivateProfileStringW(L"webdav", L"username", L"", config_path.c_str());
    WritePrivateProfileStringW(L"webdav", L"password", L"", config_path.c_str());
    WritePrivateProfileStringW(L"backup", L"include_config_dir", L"1", config_path.c_str());
    WritePrivateProfileStringW(L"backup", L"include_plugins", L"1", config_path.c_str());
    WritePrivateProfileStringW(L"backup", L"include_skins", L"1", config_path.c_str());
    WritePrivateProfileStringW(L"backup", L"include_history", L"1", config_path.c_str());
    WritePrivateProfileStringW(L"backup", L"keep_count", L"3", config_path.c_str());
    WritePrivateProfileStringW(L"schedule", L"enabled", L"0", config_path.c_str());
    WritePrivateProfileStringW(L"schedule", L"cron", kDefaultScheduleCron, config_path.c_str());
}

PluginConfig ReadConfigForEdit(const fs::path& config_path)
{
    CreateDefaultConfig(config_path);
    PluginConfig config;
    config.url = ReadIniString(config_path, L"webdav", L"url", kDefaultWebDavUrl);
    if (config.url == kLegacyDefaultWebDavUrl)
        config.url.clear();
    config.path = ReadIniString(config_path, L"webdav", L"path");
    if (!HasIniValue(config_path, L"webdav", L"path") && !SplitLegacyWebDavUrl(config.url, config.path))
        config.path = kDefaultWebDavPath;
    config.path = NormalizeRemoteDirectoryPath(config.path);
    config.username = ReadIniString(config_path, L"webdav", L"username");
    config.password = ReadIniString(config_path, L"webdav", L"password");
    config.include_config_dir = ReadIniBool(config_path, L"backup", L"include_config_dir", true);
    config.include_plugins = ReadIniBool(config_path, L"backup", L"include_plugins", true);
    config.include_skins = ReadIniBool(config_path, L"backup", L"include_skins", true);
    config.include_history = ReadIniBool(config_path, L"backup", L"include_history", true);
    config.keep_count = NormalizeKeepCount(ReadIniInt(config_path, L"backup", L"keep_count", kDefaultKeepCount));
    config.schedule_enabled = ReadIniBool(config_path, L"schedule", L"enabled", false);
    config.schedule_cron = TrimWhitespace(ReadIniString(config_path, L"schedule", L"cron", kDefaultScheduleCron));
    if (config.schedule_cron.empty())
        config.schedule_cron = kDefaultScheduleCron;
    return config;
}

bool SaveConfig(const fs::path& config_path, const PluginConfig& config)
{
    EnsureDirectory(config_path.parent_path());
    return WritePrivateProfileStringW(L"webdav", L"url", config.url.c_str(), config_path.c_str()) &&
        WritePrivateProfileStringW(L"webdav", L"path", config.path.c_str(), config_path.c_str()) &&
        WritePrivateProfileStringW(L"webdav", L"username", config.username.c_str(), config_path.c_str()) &&
        WritePrivateProfileStringW(L"webdav", L"password", config.password.c_str(), config_path.c_str()) &&
        WritePrivateProfileStringW(L"backup", L"include_config_dir", config.include_config_dir ? L"1" : L"0", config_path.c_str()) &&
        WritePrivateProfileStringW(L"backup", L"include_plugins", config.include_plugins ? L"1" : L"0", config_path.c_str()) &&
        WritePrivateProfileStringW(L"backup", L"include_skins", config.include_skins ? L"1" : L"0", config_path.c_str()) &&
        WritePrivateProfileStringW(L"backup", L"include_history", config.include_history ? L"1" : L"0", config_path.c_str()) &&
        WritePrivateProfileStringW(L"backup", L"keep_count", std::to_wstring(config.keep_count).c_str(), config_path.c_str()) &&
        WritePrivateProfileStringW(L"schedule", L"enabled", config.schedule_enabled ? L"1" : L"0", config_path.c_str()) &&
        WritePrivateProfileStringW(L"schedule", L"cron", config.schedule_cron.c_str(), config_path.c_str());
}

std::wstring GetWindowTextString(HWND hWnd)
{
    const int length = GetWindowTextLengthW(hWnd);
    std::wstring text(length + 1, L'\0');
    GetWindowTextW(hWnd, text.data(), length + 1);
    text.resize(length);
    return text;
}

std::wstring TrimWhitespace(const std::wstring& value)
{
    size_t first = 0;
    while (first < value.size() && iswspace(value[first]))
        ++first;

    size_t last = value.size();
    while (last > first && iswspace(value[last - 1]))
        --last;

    return value.substr(first, last - first);
}

bool ParseKeepCount(const std::wstring& text, int& keep_count)
{
    const std::wstring trimmed = TrimWhitespace(text);
    if (trimmed.empty())
        return false;

    wchar_t* end{};
    const long value = wcstol(trimmed.c_str(), &end, 10);
    if (!end || *end != L'\0' || value < 1 || value > 999)
        return false;

    keep_count = static_cast<int>(value);
    return true;
}

bool ParseCronNumber(const std::wstring& text, int min_value, int max_value, int& value)
{
    if (text.empty())
        return false;

    wchar_t* end{};
    const long parsed = wcstol(text.c_str(), &end, 10);
    if (!end || *end != L'\0' || parsed < min_value || parsed > max_value)
        return false;

    value = static_cast<int>(parsed);
    return true;
}

bool FillCronRange(std::vector<bool>& allowed, int start, int end, int step)
{
    if (step < 1 || start > end || start < 0 || end >= static_cast<int>(allowed.size()))
        return false;

    for (int value = start; value <= end; value += step)
        allowed[value] = true;
    return true;
}

bool ParseCronField(const std::wstring& field, int min_value, int max_value, bool allow_question, std::vector<bool>& allowed)
{
    allowed.assign(max_value + 1, false);
    if (field.empty())
        return false;

    std::wstringstream parts(field);
    std::wstring part;
    while (std::getline(parts, part, L','))
    {
        part = TrimWhitespace(part);
        if (part.empty())
            return false;

        std::wstring range = part;
        int step = 1;
        const size_t slash = part.find(L'/');
        if (slash != std::wstring::npos)
        {
            range = part.substr(0, slash);
            if (!ParseCronNumber(part.substr(slash + 1), 1, max_value - min_value + 1, step))
                return false;
        }

        if (range == L"*" || (allow_question && range == L"?"))
        {
            if (!FillCronRange(allowed, min_value, max_value, step))
                return false;
            continue;
        }

        int start{};
        int end{};
        const size_t dash = range.find(L'-');
        if (dash == std::wstring::npos)
        {
            if (!ParseCronNumber(range, min_value, max_value, start))
                return false;
            end = start;
        }
        else
        {
            if (!ParseCronNumber(range.substr(0, dash), min_value, max_value, start) ||
                !ParseCronNumber(range.substr(dash + 1), min_value, max_value, end))
                return false;
        }

        if (!FillCronRange(allowed, start, end, step))
            return false;
    }
    return std::find(allowed.begin(), allowed.end(), true) != allowed.end();
}

bool SplitCronExpression(const std::wstring& expression, std::vector<std::wstring>& fields)
{
    fields.clear();
    std::wstringstream stream(TrimWhitespace(expression));
    std::wstring field;
    while (stream >> field)
        fields.push_back(field);
    return fields.size() == 5;
}

bool IsCronWildcardField(const std::wstring& field, bool allow_question)
{
    const std::wstring trimmed = TrimWhitespace(field);
    return trimmed == L"*" || (allow_question && trimmed == L"?");
}

bool IsCronExpressionValid(const std::wstring& expression)
{
    std::vector<std::wstring> fields;
    if (!SplitCronExpression(expression, fields))
        return false;

    std::vector<bool> allowed;
    return ParseCronField(fields[0], 0, 59, false, allowed) &&
        ParseCronField(fields[1], 0, 23, false, allowed) &&
        ParseCronField(fields[2], 1, 31, true, allowed) &&
        ParseCronField(fields[3], 1, 12, false, allowed) &&
        ParseCronField(fields[4], 0, 7, true, allowed);
}

bool CronMatches(const std::wstring& expression, const SYSTEMTIME& time)
{
    std::vector<std::wstring> fields;
    if (!SplitCronExpression(expression, fields))
        return false;

    std::vector<bool> minutes;
    std::vector<bool> hours;
    std::vector<bool> days;
    std::vector<bool> months;
    std::vector<bool> weekdays;
    if (!ParseCronField(fields[0], 0, 59, false, minutes) ||
        !ParseCronField(fields[1], 0, 23, false, hours) ||
        !ParseCronField(fields[2], 1, 31, true, days) ||
        !ParseCronField(fields[3], 1, 12, false, months) ||
        !ParseCronField(fields[4], 0, 7, true, weekdays))
        return false;

    if (time.wMinute >= minutes.size() || time.wHour >= hours.size() || time.wDay >= days.size() || time.wMonth >= months.size())
        return false;

    const int day_of_week = time.wDayOfWeek == 0 ? 7 : time.wDayOfWeek;
    const bool day_matches = days[time.wDay];
    const bool weekday_matches = weekdays[time.wDayOfWeek] || weekdays[day_of_week];
    const bool day_is_wildcard = IsCronWildcardField(fields[2], true);
    const bool weekday_is_wildcard = IsCronWildcardField(fields[4], true);
    const bool calendar_matches = day_is_wildcard && weekday_is_wildcard ? true :
        day_is_wildcard ? weekday_matches :
        weekday_is_wildcard ? day_matches :
        day_matches || weekday_matches;

    return minutes[time.wMinute] && hours[time.wHour] && months[time.wMonth] && calendar_matches;
}

unsigned long long ScheduleMinuteKey(const SYSTEMTIME& time)
{
    return static_cast<unsigned long long>(time.wYear) * 100000000ULL +
        static_cast<unsigned long long>(time.wMonth) * 1000000ULL +
        static_cast<unsigned long long>(time.wDay) * 10000ULL +
        static_cast<unsigned long long>(time.wHour) * 100ULL + time.wMinute;
}

bool TestWebDavConnection(const PluginConfig& config, std::wstring& error_message);

struct ConfigDialogState
{
    fs::path config_path;
    bool saved{};
    HWND url_edit{};
    HWND path_edit{};
    HWND username_edit{};
    HWND password_edit{};
    HWND config_dir_check{};
    HWND plugins_check{};
    HWND skins_check{};
    HWND history_check{};
    HWND keep_count_edit{};
    HWND schedule_enabled_check{};
    HWND schedule_cron_edit{};
    HWND save_button{};
    HWND test_button{};
    bool connection_tested{};
    std::wstring tested_url;
    std::wstring tested_path;
    std::wstring tested_username;
    std::wstring tested_password;
};

enum ConfigDialogControlId
{
    IDC_WEBDAV_URL = 1001,
    IDC_WEBDAV_PATH,
    IDC_WEBDAV_USERNAME,
    IDC_WEBDAV_PASSWORD,
    IDC_INCLUDE_CONFIG_DIR,
    IDC_INCLUDE_PLUGINS,
    IDC_INCLUDE_SKINS,
    IDC_INCLUDE_HISTORY,
    IDC_KEEP_COUNT,
    IDC_SCHEDULE_ENABLED,
    IDC_SCHEDULE_CRON,
    IDC_TEST_CONNECTION,
};

bool ReadConfigFromDialog(const ConfigDialogState& state, PluginConfig& config, HWND hWnd)
{
    config.url = TrimWhitespace(GetWindowTextString(state.url_edit));
    config.path = NormalizeRemoteDirectoryPath(GetWindowTextString(state.path_edit));
    config.username = GetWindowTextString(state.username_edit);
    config.password = GetWindowTextString(state.password_edit);
    config.include_config_dir = SendMessageW(state.config_dir_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.include_plugins = SendMessageW(state.plugins_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.include_skins = SendMessageW(state.skins_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.include_history = SendMessageW(state.history_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.schedule_enabled = SendMessageW(state.schedule_enabled_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.schedule_cron = TrimWhitespace(GetWindowTextString(state.schedule_cron_edit));
    if (!ParseKeepCount(GetWindowTextString(state.keep_count_edit), config.keep_count))
    {
        MessageBoxW(hWnd, L"保存份数请输入 1 到 999 之间的整数", kPluginName, MB_OK | MB_ICONWARNING);
        return false;
    }
    if (config.schedule_enabled && !IsCronExpressionValid(config.schedule_cron))
    {
        MessageBoxW(hWnd, L"Cron 表达式格式无效，请使用 5 段格式：分 时 日 月 周，例如 0 3 * * *", kPluginName, MB_OK | MB_ICONWARNING);
        return false;
    }
    if (config.url.empty())
    {
        MessageBoxW(hWnd, L"请填写 WebDAV URL", kPluginName, MB_OK | MB_ICONWARNING);
        return false;
    }
    if (config.path.empty())
    {
        MessageBoxW(hWnd, L"请填写远端路径", kPluginName, MB_OK | MB_ICONWARNING);
        return false;
    }
    return true;
}

bool IsTestedConnectionCurrent(const ConfigDialogState& state, const PluginConfig& config)
{
    return state.connection_tested &&
        state.tested_url == config.url &&
        state.tested_path == config.path &&
        state.tested_username == config.username &&
        state.tested_password == config.password;
}

void MarkConnectionTested(ConfigDialogState& state, const PluginConfig& config)
{
    state.connection_tested = true;
    state.tested_url = config.url;
    state.tested_path = config.path;
    state.tested_username = config.username;
    state.tested_password = config.password;
}

void UpdateConnectionTestState(ConfigDialogState& state)
{
    PluginConfig config;
    config.url = TrimWhitespace(GetWindowTextString(state.url_edit));
    config.path = NormalizeRemoteDirectoryPath(GetWindowTextString(state.path_edit));
    config.username = GetWindowTextString(state.username_edit);
    config.password = GetWindowTextString(state.password_edit);

    const bool current_connection_tested = IsTestedConnectionCurrent(state, config);
    if (state.save_button)
        EnableWindow(state.save_button, current_connection_tested);
    if (state.test_button)
        EnableWindow(state.test_button, !current_connection_tested);
}

void SetChildFonts(HWND hWnd, HFONT font)
{
    SendMessageW(hWnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    for (HWND child = GetWindow(hWnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
}

void CenterWindow(HWND hWnd, HWND parent)
{
    RECT window_rect{};
    RECT base_rect{};
    GetWindowRect(hWnd, &window_rect);
    if (parent && IsWindow(parent))
        GetWindowRect(parent, &base_rect);
    else
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &base_rect, 0);

    const int width = window_rect.right - window_rect.left;
    const int height = window_rect.bottom - window_rect.top;
    const int x = base_rect.left + ((base_rect.right - base_rect.left) - width) / 2;
    const int y = base_rect.top + ((base_rect.bottom - base_rect.top) - height) / 2;
    SetWindowPos(hWnd, nullptr, x, y, 0, 0, SWP_NOZORDER | SWP_NOSIZE);
}

HWND CreateLabel(HWND parent, const wchar_t* text, int x, int y, int width, int height)
{
    return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, width, height, parent, nullptr, nullptr, nullptr);
}

HWND CreateEdit(HWND parent, int id, const std::wstring& text, int x, int y, int width, int height, DWORD style = 0)
{
    return CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | style,
        x, y, width, height, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
}

HWND CreateCheckbox(HWND parent, int id, const wchar_t* text, bool checked, int x, int y, int width, int height)
{
    HWND hWnd = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        x, y, width, height, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    SendMessageW(hWnd, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
    return hWnd;
}

LRESULT CALLBACK ConfigDialogProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<ConfigDialogState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));

    switch (message)
    {
    case WM_NCCREATE:
    {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    case WM_CREATE:
    {
        state = reinterpret_cast<ConfigDialogState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
        const PluginConfig config = ReadConfigForEdit(state->config_path);
        CreateLabel(hWnd, L"WebDAV URL", 18, 22, 90, 22);
        state->url_edit = CreateEdit(hWnd, IDC_WEBDAV_URL, config.url, 118, 18, 440, 24);
        CreateLabel(hWnd, L"远端路径", 18, 58, 90, 22);
        state->path_edit = CreateEdit(hWnd, IDC_WEBDAV_PATH, config.path, 118, 54, 440, 24);
        CreateLabel(hWnd, L"用户名", 18, 94, 90, 22);
        state->username_edit = CreateEdit(hWnd, IDC_WEBDAV_USERNAME, config.username, 118, 90, 200, 24);
        CreateLabel(hWnd, L"密码", 18, 130, 90, 22);
        state->password_edit = CreateEdit(hWnd, IDC_WEBDAV_PASSWORD, config.password, 118, 126, 200, 24, ES_PASSWORD);
        state->config_dir_check = CreateCheckbox(hWnd, IDC_INCLUDE_CONFIG_DIR, L"备份主配置文件", config.include_config_dir, 118, 168, 180, 24);
        state->plugins_check = CreateCheckbox(hWnd, IDC_INCLUDE_PLUGINS, L"备份插件目录", config.include_plugins, 320, 168, 180, 24);
        state->skins_check = CreateCheckbox(hWnd, IDC_INCLUDE_SKINS, L"备份皮肤目录", config.include_skins, 118, 200, 180, 24);
        state->history_check = CreateCheckbox(hWnd, IDC_INCLUDE_HISTORY, L"包含历史流量数据", config.include_history, 320, 200, 180, 24);
        CreateLabel(hWnd, L"保存份数", 18, 238, 90, 22);
        state->keep_count_edit = CreateEdit(hWnd, IDC_KEEP_COUNT, std::to_wstring(config.keep_count), 118, 234, 80, 24, ES_NUMBER);
        state->schedule_enabled_check = CreateCheckbox(hWnd, IDC_SCHEDULE_ENABLED, L"启用定时备份", config.schedule_enabled, 220, 234, 130, 24);
        CreateLabel(hWnd, L"Cron", 18, 274, 90, 22);
        state->schedule_cron_edit = CreateEdit(hWnd, IDC_SCHEDULE_CRON, config.schedule_cron, 118, 270, 160, 24);
        CreateLabel(hWnd, L"分 时 日 月 周", 288, 274, 120, 22);
        state->test_button = CreateWindowExW(0, L"BUTTON", L"测试连接", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            260, 322, 90, 30, hWnd, reinterpret_cast<HMENU>(IDC_TEST_CONNECTION), nullptr, nullptr);
        state->save_button = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            364, 322, 90, 30, hWnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            468, 322, 90, 30, hWnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        if (!config.url.empty())
            MarkConnectionTested(*state, config);
        UpdateConnectionTestState(*state);
        SetChildFonts(hWnd, static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT)));
        return 0;
    }
    case WM_COMMAND:
        if (state && (HIWORD(wParam) == EN_CHANGE) &&
            (LOWORD(wParam) == IDC_WEBDAV_URL || LOWORD(wParam) == IDC_WEBDAV_PATH ||
                LOWORD(wParam) == IDC_WEBDAV_USERNAME || LOWORD(wParam) == IDC_WEBDAV_PASSWORD))
        {
            UpdateConnectionTestState(*state);
            return 0;
        }
        if (LOWORD(wParam) == IDC_TEST_CONNECTION && state)
        {
            PluginConfig config;
            if (!ReadConfigFromDialog(*state, config, hWnd))
                return 0;

            std::wstring error_message;
            if (!TestWebDavConnection(config, error_message))
            {
                UpdateConnectionTestState(*state);
                MessageBoxW(hWnd, (L"连接失败：" + error_message).c_str(), kPluginName, MB_OK | MB_ICONERROR);
                return 0;
            }

            MarkConnectionTested(*state, config);
            UpdateConnectionTestState(*state);
            MessageBoxW(hWnd, L"连接成功，可以保存配置", kPluginName, MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        if (LOWORD(wParam) == IDOK && state)
        {
            PluginConfig config;
            if (!ReadConfigFromDialog(*state, config, hWnd))
                return 0;
            if (!IsTestedConnectionCurrent(*state, config))
            {
                MessageBoxW(hWnd, L"请先测试连接，成功后再保存", kPluginName, MB_OK | MB_ICONWARNING);
                return 0;
            }
            if (!SaveConfig(state->config_path, config))
            {
                MessageBoxW(hWnd, L"保存配置失败", kPluginName, MB_OK | MB_ICONERROR);
                return 0;
            }
            state->saved = true;
            DestroyWindow(hWnd);
            return 0;
        }
        if (LOWORD(wParam) == IDCANCEL)
        {
            DestroyWindow(hWnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;
    }
    return DefWindowProcW(hWnd, message, wParam, lParam);
}

bool ShowConfigDialog(HWND parent, const fs::path& config_path)
{
    ConfigDialogState state{ config_path };
    const wchar_t* class_name = L"TrafficMonitorWebDavBackupConfigDialog";
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = ConfigDialogProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    window_class.lpszClassName = class_name;
    RegisterClassW(&window_class);

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME, class_name, L"WebDAV 备份配置",
        WS_CAPTION | WS_SYSMENU | WS_POPUP, CW_USEDEFAULT, CW_USEDEFAULT, 590, 404,
        parent, nullptr, window_class.hInstance, &state);
    if (!dialog)
        return false;

    CenterWindow(dialog, parent);
    if (parent && IsWindow(parent))
        EnableWindow(parent, FALSE);
    ShowWindow(dialog, SW_SHOWNORMAL);
    UpdateWindow(dialog);

    MSG message{};
    BOOL message_result{};
    while (IsWindow(dialog) && (message_result = GetMessageW(&message, nullptr, 0, 0)) > 0)
    {
        if (!IsDialogMessageW(dialog, &message))
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (parent && IsWindow(parent))
    {
        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
    }
    return state.saved;
}

bool LoadConfig(const fs::path& config_path, PluginConfig& config, std::wstring& error_message)
{
    CreateDefaultConfig(config_path);
    config.url = ReadIniString(config_path, L"webdav", L"url");
    config.path = ReadIniString(config_path, L"webdav", L"path");
    if (!HasIniValue(config_path, L"webdav", L"path") && !SplitLegacyWebDavUrl(config.url, config.path))
        config.path = kDefaultWebDavPath;
    config.path = NormalizeRemoteDirectoryPath(config.path);
    config.username = ReadIniString(config_path, L"webdav", L"username");
    config.password = ReadIniString(config_path, L"webdav", L"password");
    config.include_config_dir = ReadIniBool(config_path, L"backup", L"include_config_dir", true);
    config.include_plugins = ReadIniBool(config_path, L"backup", L"include_plugins", true);
    config.include_skins = ReadIniBool(config_path, L"backup", L"include_skins", true);
    config.include_history = ReadIniBool(config_path, L"backup", L"include_history", true);
    config.keep_count = NormalizeKeepCount(ReadIniInt(config_path, L"backup", L"keep_count", kDefaultKeepCount));
    config.schedule_enabled = ReadIniBool(config_path, L"schedule", L"enabled", false);
    config.schedule_cron = TrimWhitespace(ReadIniString(config_path, L"schedule", L"cron", kDefaultScheduleCron));
    if (config.schedule_cron.empty())
        config.schedule_cron = kDefaultScheduleCron;

    if (config.url.empty() || config.url.find(L"example.com") != std::wstring::npos)
    {
        error_message = L"请先配置 WebDAV url";
        return false;
    }
    if (config.path.empty())
    {
        error_message = L"请先配置 WebDAV 远端路径";
        return false;
    }
    return true;
}

struct ParsedUrl
{
    INTERNET_PORT port{};
    bool secure{};
    std::wstring host;
    std::wstring path;
};

bool ParseUrl(const std::wstring& url, ParsedUrl& parsed, std::wstring& error_message)
{
    URL_COMPONENTSW components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &components))
    {
        error_message = L"WebDAV URL 格式无效";
        return false;
    }

    parsed.secure = components.nScheme == INTERNET_SCHEME_HTTPS;
    parsed.port = components.nPort;
    parsed.host.assign(components.lpszHostName, components.dwHostNameLength);
    parsed.path.assign(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength > 0)
        parsed.path.append(components.lpszExtraInfo, components.dwExtraInfoLength);

    if (parsed.path.empty())
        parsed.path = L"/";

    if (parsed.host.empty())
    {
        error_message = L"WebDAV URL 必须包含主机";
        return false;
    }
    return true;
}

std::wstring StatusCodeToMessage(DWORD status_code)
{
    wchar_t buffer[64]{};
    swprintf_s(buffer, L"HTTP 状态码：%lu", status_code);
    return buffer;
}

bool IsPropfindSuccess(DWORD status_code)
{
    return status_code == 200 || status_code == 207;
}

bool SendWebDavRequest(const PluginConfig& config, const wchar_t* method, const std::wstring& request_path,
    const std::vector<unsigned char>* body, std::vector<unsigned char>* response, DWORD& status_code, std::wstring& error_message,
    const wchar_t* headers = WINHTTP_NO_ADDITIONAL_HEADERS)
{
    ParsedUrl parsed;
    if (!ParseUrl(config.url, parsed, error_message))
        return false;

    HINTERNET session = WinHttpOpen(L"TrafficMonitorWebDavBackup/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
    {
        error_message = L"初始化 WinHTTP 失败";
        return false;
    }

    HINTERNET connection = WinHttpConnect(session, parsed.host.c_str(), parsed.port, 0);
    if (!connection)
    {
        WinHttpCloseHandle(session);
        error_message = L"连接 WebDAV 服务器失败";
        return false;
    }

    DWORD flags = parsed.secure ? WINHTTP_FLAG_SECURE : 0;
    const std::wstring path = CombineWebDavPath(parsed.path, request_path.empty() ? config.path : request_path);
    HINTERNET request = WinHttpOpenRequest(connection, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request)
    {
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        error_message = L"创建 WebDAV 请求失败";
        return false;
    }

    if (!config.username.empty())
    {
        WinHttpSetCredentials(request, WINHTTP_AUTH_TARGET_SERVER, WINHTTP_AUTH_SCHEME_BASIC,
            config.username.c_str(), config.password.c_str(), nullptr);
    }

    const DWORD body_size = body ? static_cast<DWORD>(body->size()) : 0;
    const DWORD headers_length = headers == WINHTTP_NO_ADDITIONAL_HEADERS ? 0 : static_cast<DWORD>(-1L);
    bool ok = WinHttpSendRequest(request, headers, headers_length, WINHTTP_NO_REQUEST_DATA, 0, body_size, 0) != FALSE;
    if (ok && body_size > 0)
    {
        DWORD written{};
        ok = WinHttpWriteData(request, body->data(), body_size, &written) != FALSE && written == body_size;
    }
    if (ok)
        ok = WinHttpReceiveResponse(request, nullptr) != FALSE;

    if (!ok && GetLastError() == ERROR_WINHTTP_RESEND_REQUEST)
    {
        ok = WinHttpSendRequest(request, headers, headers_length, WINHTTP_NO_REQUEST_DATA, 0, body_size, 0) != FALSE;
        if (ok && body_size > 0)
        {
            DWORD written{};
            ok = WinHttpWriteData(request, body->data(), body_size, &written) != FALSE && written == body_size;
        }
        if (ok)
            ok = WinHttpReceiveResponse(request, nullptr) != FALSE;
    }

    if (!ok)
    {
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        error_message = L"发送 WebDAV 请求失败";
        return false;
    }

    DWORD status_size = sizeof(status_code);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX);

    if (response)
    {
        response->clear();
        DWORD available{};
        while (WinHttpQueryDataAvailable(request, &available) && available > 0)
        {
            const size_t offset = response->size();
            response->resize(offset + available);
            DWORD read{};
            if (!WinHttpReadData(request, response->data() + offset, available, &read))
                break;
            response->resize(offset + read);
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return true;
}

bool SendWebDavRequest(const PluginConfig& config, const wchar_t* method, const std::vector<unsigned char>* body,
    std::vector<unsigned char>* response, DWORD& status_code, std::wstring& error_message)
{
    return SendWebDavRequest(config, method, std::wstring(), body, response, status_code, error_message);
}

bool EnsureRemoteDirectory(const PluginConfig& config, const std::wstring& remote_path, std::wstring& error_message, bool* created_target_directory = nullptr)
{
    std::wstring remote_directory_path = NormalizeRemoteDirectoryPath(remote_path);
    if (!remote_directory_path.empty() && remote_directory_path.front() != L'/')
        remote_directory_path.insert(remote_directory_path.begin(), L'/');
    if (remote_directory_path.empty() || remote_directory_path == L"/")
        return true;

    if (created_target_directory)
        *created_target_directory = false;

    std::wstring current_path;
    size_t offset = 0;
    while (offset < remote_directory_path.size())
    {
        while (offset < remote_directory_path.size() && remote_directory_path[offset] == L'/')
            ++offset;
        if (offset >= remote_directory_path.size())
            break;

        const size_t next = remote_directory_path.find(L'/', offset);
        if (current_path.empty())
            current_path = L"/";
        current_path = CombineWebDavPath(current_path, remote_directory_path.substr(offset, next == std::wstring::npos ? std::wstring::npos : next - offset));

        DWORD status_code{};
        if (!SendWebDavRequest(config, L"MKCOL", current_path, nullptr, nullptr, status_code, error_message))
            return false;

        if (status_code == 201 || status_code == 204)
        {
            if (created_target_directory && current_path == remote_directory_path)
                *created_target_directory = true;
        }
        else if (status_code == 405)
        {
        }
        else if (status_code == 409 || status_code == 403)
        {
            DWORD propfind_status{};
            std::vector<unsigned char> response;
            if (!SendWebDavRequest(config, L"PROPFIND", current_path, nullptr, &response, propfind_status, error_message, L"Depth: 0\r\n"))
                return false;
            if (!IsPropfindSuccess(propfind_status))
            {
                error_message = L"创建远端目录失败，" + StatusCodeToMessage(status_code);
                return false;
            }
        }
        else if (status_code < 200 || status_code >= 300)
        {
            error_message = L"创建远端目录失败，" + StatusCodeToMessage(status_code);
            return false;
        }

        if (next == std::wstring::npos)
            break;
        offset = next + 1;
    }
    return true;
}

bool EnsureRemoteDirectory(const PluginConfig& config, std::wstring& error_message)
{
    return EnsureRemoteDirectory(config, config.path, error_message);
}

bool UploadFile(const PluginConfig& config, const fs::path& file_path, const std::wstring& remote_file_path, std::wstring& error_message)
{
    std::ifstream file(file_path, std::ios::binary);
    if (!file)
    {
        error_message = L"读取备份文件失败";
        return false;
    }

    std::vector<unsigned char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!EnsureRemoteDirectory(config, error_message))
        return false;

    DWORD status_code{};
    if (!SendWebDavRequest(config, L"PUT", remote_file_path, &data, nullptr, status_code, error_message))
        return false;

    if (status_code < 200 || status_code >= 300)
    {
        error_message = L"上传失败，" + StatusCodeToMessage(status_code);
        return false;
    }
    return true;
}

bool UploadFile(const PluginConfig& config, const fs::path& file_path, std::wstring& error_message)
{
    return UploadFile(config, file_path, CombineRemoteFilePath(config, MakeBackupFileName()), error_message);
}

bool DownloadFile(const PluginConfig& config, const std::wstring& remote_file_path, const fs::path& file_path, std::wstring& error_message)
{
    std::vector<unsigned char> data;
    DWORD status_code{};
    if (!SendWebDavRequest(config, L"GET", remote_file_path, nullptr, &data, status_code, error_message))
        return false;

    if (status_code < 200 || status_code >= 300)
    {
        error_message = L"下载失败，" + StatusCodeToMessage(status_code);
        return false;
    }

    std::ofstream file(file_path, std::ios::binary | std::ios::trunc);
    if (!file)
    {
        error_message = L"保存下载文件失败";
        return false;
    }
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(file);
}

bool DownloadFile(const PluginConfig& config, const fs::path& file_path, std::wstring& error_message)
{
    return DownloadFile(config, config.path, file_path, error_message);
}

std::vector<std::wstring> ExtractBackupFileNames(const std::wstring& response_text)
{
    std::vector<std::wstring> file_names;
    size_t offset = 0;
    while ((offset = response_text.find(kBackupFilePrefix, offset)) != std::wstring::npos)
    {
        const size_t end = response_text.find(kBackupFileSuffix, offset);
        if (end == std::wstring::npos)
            break;

        const std::wstring file_name = response_text.substr(offset, end - offset + wcslen(kBackupFileSuffix));
        if (IsBackupFileName(file_name) && std::find(file_names.begin(), file_names.end(), file_name) == file_names.end())
            file_names.push_back(file_name);
        offset = end + wcslen(kBackupFileSuffix);
    }
    std::sort(file_names.begin(), file_names.end());
    return file_names;
}

bool ListRemoteBackups(const PluginConfig& config, std::vector<std::wstring>& file_names, DWORD& status_code, std::wstring& error_message)
{
    std::vector<unsigned char> response;
    if (!SendWebDavRequest(config, L"PROPFIND", config.path, nullptr, &response, status_code, error_message, L"Depth: 1\r\n"))
        return false;

    if (status_code < 200 || status_code >= 300)
    {
        error_message = L"读取远端备份列表失败，" + StatusCodeToMessage(status_code);
        return false;
    }

    const std::wstring response_text(response.begin(), response.end());
    file_names = ExtractBackupFileNames(response_text);
    return true;
}

bool TestWebDavConnection(const PluginConfig& config, std::wstring& error_message)
{
    bool created_target_directory{};
    if (!EnsureRemoteDirectory(config, config.path, error_message, &created_target_directory))
    {
        error_message = L"远端路径不可用";
        return false;
    }

    DWORD status_code{};
    std::vector<unsigned char> response;
    if (!SendWebDavRequest(config, L"PROPFIND", config.path, nullptr, &response, status_code, error_message, L"Depth: 0\r\n"))
        return false;

    if (IsPropfindSuccess(status_code))
        return true;
    if (status_code == 404 && created_target_directory)
        return true;
    if (status_code == 401 || status_code == 403)
    {
        error_message = L"认证失败或没有访问权限，" + StatusCodeToMessage(status_code);
        return false;
    }

    error_message = StatusCodeToMessage(status_code);
    return false;
}

bool DeleteRemoteBackup(const PluginConfig& config, const std::wstring& file_name, std::wstring& error_message)
{
    DWORD status_code{};
    const std::wstring remote_file_path = CombineRemoteFilePath(config, file_name);
    if (!SendWebDavRequest(config, L"DELETE", remote_file_path, nullptr, nullptr, status_code, error_message))
        return false;
    return status_code == 200 || status_code == 202 || status_code == 204 || status_code == 404;
}

void PruneRemoteBackups(const PluginConfig& config)
{
    std::vector<std::wstring> file_names;
    DWORD status_code{};
    std::wstring error_message;
    if (!ListRemoteBackups(config, file_names, status_code, error_message))
        return;

    while (static_cast<int>(file_names.size()) > config.keep_count)
    {
        std::wstring ignored_error;
        DeleteRemoteBackup(config, file_names.front(), ignored_error);
        file_names.erase(file_names.begin());
    }
}

bool ResolveLatestRemoteBackup(const PluginConfig& config, std::wstring& remote_file_path, std::wstring& error_message)
{
    std::vector<std::wstring> file_names;
    DWORD status_code{};
    if (!ListRemoteBackups(config, file_names, status_code, error_message))
        return false;
    if (file_names.empty())
    {
        error_message = L"远端路径中没有可恢复的备份文件";
        return false;
    }

    remote_file_path = CombineRemoteFilePath(config, file_names.back());
    return true;
}

class WebDavStatusItem final : public IPluginItem
{
public:
    const wchar_t* GetItemName() const override { return L"WebDAV备份"; }
    const wchar_t* GetItemId() const override { return L"TMWebDavBackup"; }
    const wchar_t* GetItemLableText() const override { return L"Backup"; }
    const wchar_t* GetItemValueText() const override { return status_.c_str(); }
    const wchar_t* GetItemValueSampleText() const override { return L"2026-07-24 03:00:00 备份成功"; }

    void SetStatus(std::wstring status)
    {
        status_ = std::move(status);
    }

private:
    std::wstring status_{ L"就绪" };
};

class WebDavBackupPlugin final : public ITMPlugin
{
public:
    static WebDavBackupPlugin& Instance()
    {
        static WebDavBackupPlugin instance;
        return instance;
    }

    IPluginItem* GetItem(int index) override
    {
        if (index == 0)
            return &status_item_;
        return nullptr;
    }

    void DataRequired() override
    {
        CheckScheduledBackup();
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override
    {
        switch (index)
        {
        case TMI_NAME:
            return kPluginName;
        case TMI_DESCRIPTION:
            return L"通过 WebDAV 备份和恢复 TrafficMonitor 设置、插件和皮肤";
        case TMI_AUTHOR:
            return L"bmqy";
        case TMI_COPYRIGHT:
            return L"MIT";
        case TMI_VERSION:
            return kPluginVersion;
        case TMI_URL:
            return L"https://github.com/bmqy/trafficmonitor-webdav";
        default:
            return L"";
        }
    }

    OptionReturn ShowOptionsDialog(void* hParent) override
    {
        return ShowConfigDialog(reinterpret_cast<HWND>(hParent), ConfigFilePath()) ? OR_OPTION_CHANGED : OR_OPTION_UNCHANGED;
    }

    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override
    {
        if (index == EI_CONFIG_DIR && data)
            config_directory_ = data;
    }

    void OnInitialize(ITrafficMonitor* app) override
    {
        app_ = app;
        if (config_directory_.empty() && app_ && app_->GetAPIVersion() >= 1)
            config_directory_ = app_->GetPluginConfigDir();
        LoadLastBackupResult();
    }

    const wchar_t* GetTooltipInfo() override
    {
        tooltip_ = L"WebDAV备份：" + last_message_;
        return tooltip_.c_str();
    }

    int GetCommandCount() override
    {
        return 3;
    }

    const wchar_t* GetCommandName(int command_index) override
    {
        switch (command_index)
        {
        case 0:
            return L"备份到 WebDAV";
        case 1:
            return L"从 WebDAV 恢复";
        case 2:
            return L"WebDAV 备份配置";
        default:
            return nullptr;
        }
    }

    void OnPluginCommand(int command_index, void* hWnd, void* para) override
    {
        HWND parent = reinterpret_cast<HWND>(hWnd);
        switch (command_index)
        {
        case 0:
            if (backup_running_.exchange(true))
            {
                Notify(parent, L"备份正在进行");
                break;
            }
            Backup(parent, true, true);
            backup_running_ = false;
            break;
        case 1:
            Restore(parent);
            break;
        case 2:
            ShowConfigDialog(parent, ConfigFilePath());
            break;
        default:
            break;
        }
    }

private:
    WebDavBackupPlugin() = default;

    fs::path ConfigDirectory() const
    {
        if (!config_directory_.empty())
            return fs::path(config_directory_);
        return fs::path(GetDllDirectoryPath());
    }

    fs::path ConfigFilePath() const
    {
        return ConfigDirectory() / kConfigFileName;
    }

    fs::path TempRoot() const
    {
        wchar_t temp_path[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temp_path);
        return fs::path(temp_path) / (L"TrafficMonitorWebDavBackup-" + GetTimestamp());
    }

    void SetStatus(std::wstring message)
    {
        last_message_ = message;
        status_item_.SetStatus(std::move(message));
    }

    void ShowMessage(HWND parent, const std::wstring& message)
    {
        if (app_)
            app_->ShowNotifyMessage(message.c_str());
        else
            MessageBoxW(parent, message.c_str(), kPluginName, MB_OK | MB_ICONINFORMATION);
    }

    void Notify(HWND parent, const std::wstring& message)
    {
        SetStatus(message);
        ShowMessage(parent, message);
    }

    void LoadLastBackupResult()
    {
        const std::wstring result = ReadIniString(ConfigFilePath(), L"status", L"last_backup_result");
        if (!result.empty())
            SetStatus(result);
    }

    void RecordBackupResult(bool success, const std::wstring& detail)
    {
        std::wstring result = GetDisplayTimestamp() + (success ? L" 备份成功" : L" 备份失败");
        if (!success && !detail.empty())
            result += L"：" + detail;

        SetStatus(result);
        const fs::path config_path = ConfigFilePath();
        EnsureDirectory(config_path.parent_path());
        WritePrivateProfileStringW(L"status", L"last_backup_result", result.c_str(), config_path.c_str());
    }

    bool LoadPluginConfig(PluginConfig& config, std::wstring& error_message)
    {
        return LoadConfig(ConfigFilePath(), config, error_message);
    }

    void CheckScheduledBackup()
    {
        SYSTEMTIME time{};
        GetLocalTime(&time);
        const unsigned long long minute_key = ScheduleMinuteKey(time);
        if (minute_key == last_schedule_checked_minute_)
            return;
        last_schedule_checked_minute_ = minute_key;

        PluginConfig config;
        std::wstring error_message;
        if (!LoadPluginConfig(config, error_message) || !config.schedule_enabled || !CronMatches(config.schedule_cron, time))
            return;
        if (minute_key == last_schedule_triggered_minute_ || backup_running_.exchange(true))
            return;

        last_schedule_triggered_minute_ = minute_key;
        std::thread([this]() {
            Backup(nullptr, false, false);
            backup_running_ = false;
        }).detach();
    }

    bool PrepareBackupDirectory(const PluginConfig& config, const fs::path& backup_root, std::wstring& error_message)
    {
        const fs::path program_dir = GetProgramDirectoryPath();
        EnsureDirectory(backup_root);

        if (config.include_config_dir)
        {
            const fs::path target = backup_root / L"config";
            std::vector<std::wstring> names{ L"config.ini", L"global_cfg.ini" };
            if (config.include_history)
            {
                names.push_back(L"history_traffic.dat");
                names.push_back(L"history_traffic.dat.bak");
            }

            for (const auto& name : names)
            {
                if (!CopyFileIfExists(program_dir / name, target / name, error_message))
                    return false;
            }

        }

        if (config.include_plugins && !CopyDirectoryContents(program_dir / L"plugins", backup_root / L"program" / L"plugins", error_message))
            return false;
        if (config.include_skins && !CopyDirectoryContents(program_dir / L"skins", backup_root / L"program" / L"skins", error_message))
            return false;

        return true;
    }

    bool ApplyRestoreDirectory(const fs::path& restored_root, std::wstring& error_message)
    {
        const fs::path program_dir = GetProgramDirectoryPath();
        const fs::path current_plugin = GetModulePath();

        if (!CopyDirectoryContents(restored_root / L"config", program_dir, error_message))
            return false;
        if (!CopyDirectoryContents(restored_root / L"program" / L"plugins", program_dir / L"plugins", error_message, &current_plugin))
            return false;
        if (!CopyDirectoryContents(restored_root / L"program" / L"skins", program_dir / L"skins", error_message))
            return false;
        return true;
    }

    void Backup(HWND parent, bool interactive, bool notify_result)
    {
        PluginConfig config;
        std::wstring error_message;
        if (!LoadPluginConfig(config, error_message))
        {
            RecordBackupResult(false, error_message);
            if (notify_result)
                ShowMessage(parent, error_message);
            if (interactive)
                ShowConfigDialog(parent, ConfigFilePath());
            return;
        }

        const fs::path temp_root = TempRoot();
        const fs::path backup_root = temp_root / L"backup";
        const fs::path zip_path = temp_root / L"TrafficMonitorBackup.zip";

        if (!PrepareBackupDirectory(config, backup_root, error_message) ||
            !ZipDirectory(backup_root, zip_path, error_message) ||
            !UploadFile(config, zip_path, error_message))
        {
            RecordBackupResult(false, error_message);
            if (notify_result)
                ShowMessage(parent, L"备份失败：" + error_message);
            return;
        }
        PruneRemoteBackups(config);

        std::error_code error;
        fs::remove_all(temp_root, error);
        RecordBackupResult(true, L"");
        if (notify_result)
            ShowMessage(parent, L"备份完成");
    }

    void Restore(HWND parent)
    {
        if (MessageBoxW(parent, L"恢复会覆盖本地配置、插件和皮肤文件。是否继续？", kPluginName, MB_YESNO | MB_ICONWARNING) != IDYES)
            return;

        PluginConfig config;
        std::wstring error_message;
        if (!LoadPluginConfig(config, error_message))
        {
            Notify(parent, error_message);
            ShowConfigDialog(parent, ConfigFilePath());
            return;
        }

        const fs::path temp_root = TempRoot();
        const fs::path zip_path = temp_root / L"TrafficMonitorBackup.zip";
        const fs::path restore_root = temp_root / L"restore";
        EnsureDirectory(temp_root);

        std::wstring remote_file_path;
        if (!ResolveLatestRemoteBackup(config, remote_file_path, error_message))
        {
            Notify(parent, L"恢复失败：" + error_message);
            return;
        }

        if (!DownloadFile(config, remote_file_path, zip_path, error_message) ||
            !ExpandZip(zip_path, restore_root, error_message) ||
            !ApplyRestoreDirectory(restore_root, error_message))
        {
            Notify(parent, L"恢复失败：" + error_message);
            return;
        }

        std::error_code error;
        fs::remove_all(temp_root, error);
        Notify(parent, L"恢复完成，请重启 TrafficMonitor");
    }

    ITrafficMonitor* app_{};
    WebDavStatusItem status_item_;
    std::wstring config_directory_;
    std::wstring last_message_{ L"就绪" };
    std::wstring tooltip_;
    unsigned long long last_schedule_checked_minute_{};
    unsigned long long last_schedule_triggered_minute_{};
    std::atomic_bool backup_running_{};
};
}

extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance()
{
    return &WebDavBackupPlugin::Instance();
}
