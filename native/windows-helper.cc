#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cwchar>
#include <climits>
#include <wtsapi32.h>
#include <psapi.h>
#include <intrin.h>
#include <string>
#include <cstring>
#include <thread>
#include <vector>

using QueryProcess = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using QuerySystem = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
static DWORD Priority(HANDLE process, ULONG kind) {
  auto query = reinterpret_cast<QueryProcess>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
  DWORD value = 0, returned = 0;
  if (!query || query(process, kind, &value, sizeof(value), &returned) != 0 || returned != sizeof(value)) return 0;
  return value;
}
static bool Elevated() {
  HANDLE token{};
  TOKEN_ELEVATION elevation{};
  DWORD bytes{};
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return true;
  const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes);
  CloseHandle(token);
  return !ok || elevation.TokenIsElevated;
}
static std::string Sid() {
  HANDLE token{};
  DWORD bytes{};
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return "";
  GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
  auto buffer = new BYTE[bytes];
  std::string sid;
  if (GetTokenInformation(token, TokenUser, buffer, bytes, &bytes)) {
    PSID s = reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid;
    const auto authority = GetSidIdentifierAuthority(s);
    unsigned long long auth = 0;
    for (BYTE b : authority->Value) auth = (auth << 8) | b;
    sid = "S-1-" + std::to_string(auth);
    for (int i = 0; i < *GetSidSubAuthorityCount(s); ++i) sid += "-" + std::to_string(*GetSidSubAuthority(s, i));
  }
  delete[] buffer;
  CloseHandle(token);
  return sid;
}
static bool Desktop() {
  HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!desk) return false;
  wchar_t name[256]{}; DWORD size{};
  const BOOL ok = GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &size);
  CloseDesktop(desk);
  return ok && std::wcscmp(name, L"Default") == 0;
}
static DWORD Sessions() {
  WTS_SESSION_INFOW* sessions{}; DWORD count{}, users{};
  if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) return 999;
  for (DWORD i = 0; i < count; ++i) {
    if (sessions[i].State != WTSActive) continue;
    LPWSTR user{}; DWORD bytes{};
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessions[i].SessionId, WTSUserName, &user, &bytes)) {
      if (user && user[0]) ++users;
      WTSFreeMemory(user);
    }
  }
  WTSFreeMemory(sessions);
  return users;
}

static bool UnlockedDesktop() {
  LPWSTR data{};
  DWORD bytes{};
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                    WTSSessionInfoEx, &data, &bytes)) {
    std::fprintf(stderr, "Could not query Windows session lock state (%lu).\n", GetLastError());
    return false;
  }
  const auto* info = reinterpret_cast<const WTSINFOEXW*>(data);
  const LONG flags = bytes >= sizeof(*info) && info->Level == 1
      ? info->Data.WTSInfoExLevel1.SessionFlags : -1;
  WTSFreeMemory(data);
  if (flags == WTS_SESSIONSTATE_UNLOCK && Desktop()) return true;
  std::fputs(flags == WTS_SESSIONSTATE_LOCK ? "Windows session is locked.\n"
      : "Could not verify an unlocked Windows input desktop.\n", stderr);
  return false;
}

static constexpr UINT kCheckDesktop = WM_APP;
static constexpr UINT kControllerClosed = WM_APP + 1;
static constexpr UINT kCheckIdlePolicy = WM_APP + 2;
static bool session_interrupted = false;

static LRESULT CALLBACK WatchSession(HWND window, UINT message, WPARAM event, LPARAM param) {
  if (message == WM_SETTINGCHANGE) {
    PostThreadMessageW(GetCurrentThreadId(), kCheckIdlePolicy, 0, 0);
    return 0;
  }
  if (message == WM_WTSSESSION_CHANGE) {
    if (event == WTS_SESSION_LOCK || event == WTS_CONSOLE_DISCONNECT ||
        event == WTS_REMOTE_DISCONNECT || event == WTS_SESSION_LOGOFF) {
      session_interrupted = true;
      std::fputs(event == WTS_SESSION_LOCK ? "Windows session locked during warm startup.\n"
          : "Windows session disconnected or logged off during warm startup.\n", stderr);
      PostQuitMessage(1);
    }
    return 0;
  }
  return DefWindowProcW(window, message, event, param);
}

static bool TimeoutPolicy(HKEY root, const wchar_t* key, const wchar_t* name) {
  DWORD timeout{}, size = sizeof(timeout);
  const LSTATUS status = RegGetValueW(root, key, name, RRF_RT_REG_DWORD, nullptr, &timeout, &size);
  if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return false;
  return status != ERROR_SUCCESS || size != sizeof(timeout) || timeout != 0;
}

static bool HasIdlePolicy() {
  // A display request can suppress the same idle signal used by sign-in policies.
  if (TimeoutPolicy(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
                    L"InactivityTimeoutSecs")) return true;
  const wchar_t* device_lock = L"SOFTWARE\\Microsoft\\PolicyManager\\current\\device\\DeviceLock";
  if (TimeoutPolicy(HKEY_LOCAL_MACHINE, device_lock, L"MaxInactivityTimeDeviceLock") ||
      TimeoutPolicy(HKEY_LOCAL_MACHINE, device_lock, L"MaxInactivityTimeDeviceLockWithExternalDisplay")) return true;

  const wchar_t* screen_saver = L"Software\\Policies\\Microsoft\\Windows\\Control Panel\\Desktop";
  for (const wchar_t* name : { L"ScreenSaveActive", L"ScreenSaverIsSecure", L"ScreenSaveTimeOut", L"SCRNSAVE.EXE" }) {
    DWORD size{};
    const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, screen_saver, name, RRF_RT_ANY, nullptr, nullptr, &size);
    if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) return true;
  }
  return false;
}

static HANDLE RequestAwake() {
  wchar_t reason[] = L"Electron Benchmarks visible warm startup";
  REASON_CONTEXT context{};
  context.Version = POWER_REQUEST_CONTEXT_VERSION;
  context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
  context.Reason.SimpleReasonString = reason;
  HANDLE request = PowerCreateRequest(&context);
  if (request == INVALID_HANDLE_VALUE) {
    std::fprintf(stderr, "Could not create the benchmark power request (%lu).\n", GetLastError());
    return nullptr;
  }
  const BOOL display = PowerSetRequest(request, PowerRequestDisplayRequired);
  if (display && PowerSetRequest(request, PowerRequestSystemRequired)) return request;
  std::fprintf(stderr, "Could not acquire the benchmark power request (%lu).\n", GetLastError());
  if (display) PowerClearRequest(request, PowerRequestDisplayRequired);
  CloseHandle(request);
  return nullptr;
}

static int HoldDesktop() {
  WNDCLASSW window_class{};
  window_class.lpfnWndProc = WatchSession;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.lpszClassName = L"ElectronBenchmarksSessionWatch";
  if (!RegisterClassW(&window_class)) {
    std::fprintf(stderr, "Could not register the desktop guard window (%lu).\n", GetLastError());
    return 1;
  }
  HWND window = CreateWindowW(window_class.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0,
      nullptr, nullptr, window_class.hInstance, nullptr);
  if (!window || !WTSRegisterSessionNotification(window, NOTIFY_FOR_THIS_SESSION)) {
    std::fprintf(stderr, "Could not watch Windows session changes (%lu).\n", GetLastError());
    return 1;
  }
  if (!UnlockedDesktop()) return 1;

  const bool watch_only = HasIdlePolicy();
  HANDLE request = watch_only ? nullptr : RequestAwake();
  if (!watch_only && !request) return 1;

  // The controller owns the pipe's write end. Normal shutdown and a killed
  // controller both close it, even while this thread waits for WTS events.
  std::thread([thread = GetCurrentThreadId()] {
    char command{};
    DWORD bytes{};
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), &command, 1, &bytes, nullptr) && bytes == 1) {
      if (!PostThreadMessageW(thread, kCheckDesktop, 0, 0)) break;
    }
    // A stuck WTS query must not keep the power request after the pipe closes.
    HANDLE main = OpenThread(SYNCHRONIZE, FALSE, thread);
    if (!main || !PostThreadMessageW(thread, kControllerClosed, 0, 0) ||
        WaitForSingleObject(main, 3000) != WAIT_OBJECT_0) {
      TerminateProcess(GetCurrentProcess(), 1);
    }
    if (main) CloseHandle(main);
  }).detach();
  std::puts(watch_only ? "watching" : "ready");
  std::fflush(stdout);
  int result = 1;
  MSG message{};
  BOOL received{};
  while ((received = GetMessageW(&message, nullptr, 0, 0)) > 0) {
    if (session_interrupted) break;
    if (message.message == kControllerClosed) { result = 0; break; }
    if (request && (message.message == kCheckDesktop || message.message == kCheckIdlePolicy) && HasIdlePolicy()) {
      std::fputs("Windows idle lock policy changed during warm startup. The power requests were released.\n", stderr);
      break;
    }
    if (message.message == kCheckDesktop) {
      if (!UnlockedDesktop()) break;
      std::puts("unlocked");
      std::fflush(stdout);
    } else {
      DispatchMessageW(&message);
    }
  }
  if (received == 0) result = static_cast<int>(message.wParam);
  if (request) {
    PowerClearRequest(request, PowerRequestSystemRequired);
    PowerClearRequest(request, PowerRequestDisplayRequired);
    CloseHandle(request);
  }
  WTSUnRegisterSessionNotification(window);
  DestroyWindow(window);
  return result;
}

static uint64_t Value(FILETIME value) {
  return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

static int ObserveCpu(const wchar_t* pid_list) {
  std::vector<HANDLE> handles;
  std::vector<DWORD> pids;
  std::wstring list(pid_list); size_t offset = 0;
  while (offset < list.size()) {
    size_t end = list.find(L',', offset);
    DWORD pid = static_cast<DWORD>(std::wcstoul(list.substr(offset, end - offset).c_str(), nullptr, 10));
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!pid || !handle) return 10;
    handles.push_back(handle); pids.push_back(pid);
    if (end == std::wstring::npos) break;
    offset = end + 1;
  }
  if (handles.empty()) return 11;
  std::vector<uint64_t> before;
  for (HANDLE handle : handles) {
    FILETIME c{}, e{}, k{}, u{};
    if (!GetProcessTimes(handle, &c, &e, &k, &u)) return 12;
    before.push_back(Value(k) + Value(u));
  }
  LARGE_INTEGER start{}, finish{}, frequency{};
  QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&start);
  Sleep(20000);
  QueryPerformanceCounter(&finish);
  std::printf("{\"durationSeconds\":%.9f,\"logicalCpus\":%lu,\"processes\":[", static_cast<double>(finish.QuadPart - start.QuadPart) / frequency.QuadPart, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
  for (size_t i = 0; i < handles.size(); ++i) {
    FILETIME c{}, e{}, k{}, u{}; DWORD exit_code{};
    if (!GetProcessTimes(handles[i], &c, &e, &k, &u) || !GetExitCodeProcess(handles[i], &exit_code) || exit_code != STILL_ACTIVE) return 13;
    const uint64_t after = Value(k) + Value(u);
    if (after < before[i]) return 14;
    std::printf("%s{\"pid\":%lu,\"creationFileTime100ns\":\"%llu\",\"cpuBefore100ns\":\"%llu\",\"cpuAfter100ns\":\"%llu\"}", i ? "," : "", pids[i], static_cast<unsigned long long>(Value(c)), static_cast<unsigned long long>(before[i]), static_cast<unsigned long long>(after));
    CloseHandle(handles[i]);
  }
  std::printf("]}\n"); return 0;
}

int wmain(int argc, wchar_t** argv) {
  if (argc == 2 && std::wcscmp(argv[1], L"--hold-desktop") == 0) return HoldDesktop();
  if (argc == 3 && std::wcscmp(argv[1], L"--observe-cpu") == 0) return ObserveCpu(argv[2]);
  // Read-only inspection: common Windows QPC + precise FILETIME bridge.
  const DWORD pid = argc == 2 ? static_cast<DWORD>(std::wcstoul(argv[1], nullptr, 10)) : GetCurrentProcessId();
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return 1;
  FILETIME creation{}, exit{}, kernel{}, user{};
  if (!GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
    CloseHandle(process);
    return 2;
  }
  const DWORD cpu_priority = GetPriorityClass(process);
  const DWORD io_priority = Priority(process, 33), memory_priority = Priority(process, 39);
  IO_COUNTERS io{};
  if (!GetProcessIoCounters(process, &io)) { CloseHandle(process); return 4; }
  CloseHandle(process);
  LARGE_INTEGER frequency{}, before{}, after{}, best_before{}, best_after{};
  FILETIME utc{}, best_utc{};
  if (!QueryPerformanceFrequency(&frequency)) return 3;
  LONGLONG minimum = LLONG_MAX;
  for (int i = 0; i < 32; ++i) {
    QueryPerformanceCounter(&before);
    GetSystemTimePreciseAsFileTime(&utc);
    QueryPerformanceCounter(&after);
    if (after.QuadPart - before.QuadPart < minimum) {
      minimum = after.QuadPart - before.QuadPart;
      best_before = before;
      best_after = after;
      best_utc = utc;
    }
  }
  unsigned char time_info[48]{};
  auto query_system = reinterpret_cast<QuerySystem>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
  if (!query_system || query_system(3, time_info, sizeof(time_info), nullptr) != 0) return 5;
  unsigned long long boot{};
  std::memcpy(&boot, time_info, sizeof(boot));
  FILETIME idle{}, system_kernel{}, system_user{};
  if (!GetSystemTimes(&idle, &system_kernel, &system_user)) return 6;
  DWORD session{};
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return 7;
  int cpu_info[4]{}; __cpuid(cpu_info, 1);
  const std::string sid = Sid();
  std::printf("{\"pid\":%lu,\"frequency\":\"%lld\",\"qpcBefore\":\"%lld\","
              "\"qpcAfter\":\"%lld\",\"utcFileTime100ns\":\"%llu\","
              "\"creationFileTime100ns\":\"%llu\","
              "\"cpuPriority\":%lu,\"ioPriority\":%lu,\"memoryPriority\":%lu,"
              "\"readBytes\":\"%llu\",\"writeBytes\":\"%llu\","
              "\"bootId\":\"%llu\",\"uptimeSeconds\":%.3f,"
              "\"idleTime\":\"%llu\",\"kernelTime\":\"%llu\",\"userTime\":\"%llu\","
              "\"elevated\":%s,\"desktop\":\"%s\",\"sessionId\":%lu,"
              "\"interactiveSessions\":%lu,\"userSid\":\"%s\",\"virtualized\":%s}\n",
              pid, frequency.QuadPart, best_before.QuadPart, best_after.QuadPart,
              static_cast<unsigned long long>(Value(best_utc)),
              static_cast<unsigned long long>(Value(creation)), cpu_priority, io_priority, memory_priority,
              static_cast<unsigned long long>(io.ReadTransferCount), static_cast<unsigned long long>(io.WriteTransferCount),
              boot, static_cast<double>(GetTickCount64()) / 1000,
              static_cast<unsigned long long>(Value(idle)), static_cast<unsigned long long>(Value(system_kernel)),
              static_cast<unsigned long long>(Value(system_user)), Elevated() ? "true" : "false", Desktop() ? "Default" : "Unavailable",
              session, Sessions(), sid.c_str(), (cpu_info[2] & (1 << 31)) ? "true" : "false");
  return 0;
}
