// ============================================================================
//  loader/version_proxy.cpp
//
//  ScumPetMod -- AheadLib 风格的 version.dll 代理加载器（x64 only）。
//
//  原理：Windows 的 DLL 搜索顺序把「应用程序目录」排在 System32 之前，所以
//        SCUMServer.exe 启动时从自己所在目录（<root>\SCUM\Binaries\Win64\）加载
//        version.dll，实际拿到的是本文件编出来的 DLL。我们把 version.dll 的
//        17 个导出全部转发给 System32 里真正的那个 version.dll，然后把自己目录
//        下的 SCUMPetMod.dll（以及服务器可能已经在用的几个机器人 DLL）链式加载
//        进宿主进程，从而完成注入。
//
//  设计要点：
//    * DllMain 里只做两件事：记下自己的模块句柄、起一个工作线程。LoadLibrary 会
//      获取加载器锁，在 DllMain 里调用极易死锁（尤其是 /MT 静态 CRT 同时初始化
//      的时候），所以所有真实工作都放到工作线程里做。
//    * 真实 DLL 的解析结果会做「自我排除」检查：只要解析到的模块就是代理自己
//      （完整路径同名模块命中），立刻拒绝使用，绝不允许递归调用自身。
//    * 任何失败都只写 OutputDebugStringA，只有在调试器存在时才弹 MessageBox；
//      永远不调用 ExitProcess —— 那等于直接把游戏服务器杀掉。失败的桩函数一律
//      返回 FALSE / 0 / nullptr 这类无害值，不会崩。
//    * 桩函数在转发表还没就绪时会尝试一次「懒初始化」，但只使用非阻塞的门闩，
//      拿不到就立刻返回无害值，绝不阻塞、绝不在别人的加载器锁上等待。
//
//  导出清单必须与 loader/version.def 的 EXPORTS 完全一致。
// ============================================================================

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace
{
// ---------------------------------------------------------------------------
// 1. 导出索引表
//
//    顺序与 loader/version.def 的 EXPORTS 列表一致，也和真实
//    C:\Windows\System32\version.dll 的导出顺序（按名字排序）一致。
// ---------------------------------------------------------------------------
enum ExportIndex : std::size_t
{
    kGetFileVersionInfoA = 0,
    kGetFileVersionInfoByHandle,
    kGetFileVersionInfoExA,
    kGetFileVersionInfoExW,
    kGetFileVersionInfoSizeA,
    kGetFileVersionInfoSizeExA,
    kGetFileVersionInfoSizeExW,
    kGetFileVersionInfoSizeW,
    kGetFileVersionInfoW,
    kVerFindFileA,
    kVerFindFileW,
    kVerInstallFileA,
    kVerInstallFileW,
    kVerLanguageNameA,
    kVerLanguageNameW,
    kVerQueryValueA,
    kVerQueryValueW
};

// 与 version.def 中的条目数严格一致。
constexpr std::size_t kExportCount = 17;
static_assert(kVerQueryValueW + 1 == kExportCount, "export table size does not match version.def");

// 真实 DLL 的 ASCII 导出名 + 解析出来的函数地址。
struct ExportEntry
{
    const char* name;
    std::atomic<FARPROC> address;
};

ExportEntry g_exports[kExportCount] = {
    { "GetFileVersionInfoA",        nullptr },
    { "GetFileVersionInfoByHandle", nullptr },
    { "GetFileVersionInfoExA",      nullptr },
    { "GetFileVersionInfoExW",      nullptr },
    { "GetFileVersionInfoSizeA",    nullptr },
    { "GetFileVersionInfoSizeExA",  nullptr },
    { "GetFileVersionInfoSizeExW",  nullptr },
    { "GetFileVersionInfoSizeW",    nullptr },
    { "GetFileVersionInfoW",        nullptr },
    { "VerFindFileA",               nullptr },
    { "VerFindFileW",               nullptr },
    { "VerInstallFileA",            nullptr },
    { "VerInstallFileW",            nullptr },
    { "VerLanguageNameA",           nullptr },
    { "VerLanguageNameW",           nullptr },
    { "VerQueryValueA",             nullptr },
    { "VerQueryValueW",             nullptr },
};

// ---------------------------------------------------------------------------
// 2. 全局状态
// ---------------------------------------------------------------------------
HMODULE g_hSelfModule = nullptr;      // DllMain 的 hinstDLL，也就是代理自己
HMODULE g_hRealModule = nullptr;      // System32\version.dll 的句柄
bool g_ownsRealModuleRef = false;     // 只有我们自己 LoadLibrary 拿到的引用才允许 FreeLibrary

std::atomic<bool> g_attachComplete{ false };  // DllMain 的 PROCESS_ATTACH 分支已经跑完
std::atomic<bool> g_tableReady{ false };      // 转发表已经成功填好
std::atomic<bool> g_tableFailed{ false };     // 填表失败过，不再重试
std::atomic<bool> g_initGate{ false };        // 非阻塞门闩：同一时刻只允许一个线程填表
std::atomic<bool> g_workerDone{ false };      // 工作线程已经跑完

constexpr DWORD kMaxPathChars = 1024;         // 路径缓冲区（字符数）

// ---------------------------------------------------------------------------
// 3. 日志：只走 OutputDebugStringA（DebugView 可见），标识符与日志一律 ASCII
// ---------------------------------------------------------------------------
void LogLine(const char* message) noexcept
{
    OutputDebugStringA("[ScumPetMod/version] ");
    OutputDebugStringA(message);
    OutputDebugStringA("\n");
}

// 把宽字符串转成窄字符串再打日志（只为诊断用，失败就退化成只打标签）。
void LogWideLine(const char* label, const wchar_t* value) noexcept
{
    char narrow[static_cast<std::size_t>(kMaxPathChars) * 3];
    narrow[0] = '\0';

    const int converted = WideCharToMultiByte(
        CP_UTF8, 0, value, -1, narrow, static_cast<int>(sizeof(narrow)), nullptr, nullptr);
    if (converted <= 0)
    {
        LogLine(label);
        return;
    }

    char line[static_cast<std::size_t>(kMaxPathChars) * 3 + 64];
    const int written = std::snprintf(line, sizeof(line), "%s%s", label, narrow);
    LogLine((written > 0) ? line : label);
}

// MessageBoxW 属于 user32.dll。代理 DLL 刻意只依赖 kernel32（加静态 CRT），
// 这样 CMake 里的 version 目标不需要额外挂 user32.lib；需要时动态取一次即可。
// 这条路径只在「有调试器」时才会走到，生产环境零开销。
using MessageBoxWProc = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT);

void ShowMessageBox(const wchar_t* text, const wchar_t* caption) noexcept
{
    const HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (user32 == nullptr)
    {
        LogLine("user32.dll unavailable; cannot show the failure dialog");
        return;
    }

    const MessageBoxWProc messageBox =
        reinterpret_cast<MessageBoxWProc>(GetProcAddress(user32, "MessageBoxW"));
    if (messageBox != nullptr)
    {
        (void)messageBox(nullptr, text, caption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    }
    // user32 故意不卸载：留在进程里，省得以后再去抢加载器锁。
}

// 有调试器时才弹框：生产环境的服务器不该被一个模态框卡住。
void ShowDebuggerAlert(const char* reason) noexcept
{
    if (IsDebuggerPresent() == FALSE)
    {
        return;
    }

    wchar_t text[768];
    const int written = swprintf_s(
        text, ARRAYSIZE(text),
        L"SCUMPetMod: version.dll proxy could not initialize.\n\n%hs\n\n"
        L"The game server keeps running; version.dll exports return harmless defaults.",
        reason);
    if (written > 0)
    {
        ShowMessageBox(text, L"SCUMPetMod - version.dll proxy");
    }
}

// 失败汇报：先记日志，再（有调试器时）弹框。lastError 由调用方在失败的 API
// 返回后立刻取好传进来；没有错误码的语义时传 0。
void FailAndReport(const char* reason, DWORD lastError) noexcept
{
    char buffer[384];
    int written = 0;
    if (lastError != 0)
    {
        written = std::snprintf(buffer, sizeof(buffer), "%s failed (GetLastError=%lu)",
                                reason, static_cast<unsigned long>(lastError));
    }
    else
    {
        written = std::snprintf(buffer, sizeof(buffer), "%s", reason);
    }

    const char* message = (written > 0) ? buffer : reason;
    LogLine(message);
    ShowDebuggerAlert(message);
}

// ---------------------------------------------------------------------------
// 4. 路径小工具（全部使用安全版 CRT 函数，不产生 /W4 警告）
// ---------------------------------------------------------------------------
bool CopyWide(wchar_t* destination, std::size_t capacity, const wchar_t* source) noexcept
{
    if (destination == nullptr || source == nullptr || capacity == 0)
    {
        return false;
    }
    return wcscpy_s(destination, capacity, source) == 0;
}

bool AppendWide(wchar_t* destination, std::size_t capacity, const wchar_t* suffix) noexcept
{
    if (destination == nullptr || suffix == nullptr || capacity == 0)
    {
        return false;
    }
    return wcscat_s(destination, capacity, suffix) == 0;
}

// 目录 + 叶子名 -> 完整路径；目录有没有结尾反斜杠都能正确处理。
bool JoinPath(const wchar_t* directory, const wchar_t* leaf,
              wchar_t* out, std::size_t capacity) noexcept
{
    if (!CopyWide(out, capacity, directory))
    {
        return false;
    }

    const std::size_t length = wcslen(out);
    if (length == 0)
    {
        return false;
    }
    if (out[length - 1] != L'\\' && out[length - 1] != L'/')
    {
        if (!AppendWide(out, capacity, L"\\"))
        {
            return false;
        }
    }
    return AppendWide(out, capacity, leaf);
}

// 大小写不敏感的全路径比较（用 Win32 API，避免依赖 CRT 的 _wcsicmp）。
bool SamePath(const wchar_t* left, const wchar_t* right) noexcept
{
    return CompareStringOrdinal(left, -1, right, -1, TRUE) == CSTR_EQUAL;
}

// 构建 <SystemDirectory>\version.dll；GetSystemDirectoryW 失败时退回固定路径。
bool BuildRealDllPath(wchar_t* out, std::size_t capacity) noexcept
{
    wchar_t systemDirectory[kMaxPathChars];
    const UINT length = GetSystemDirectoryW(systemDirectory, kMaxPathChars);
    if (length == 0 || length >= kMaxPathChars)
    {
        if (!CopyWide(systemDirectory, kMaxPathChars, L"C:\\Windows\\System32"))
        {
            return false;
        }
        LogLine("GetSystemDirectoryW failed; falling back to C:\\Windows\\System32");
    }
    return JoinPath(systemDirectory, L"version.dll", out, capacity);
}

// 取本代理所在目录（保留结尾分隔符）。用 GetModuleFileNameW 而不是当前目录，
// 这样无论进程的 CWD 是什么都能找到同目录下的模组 DLL。
bool GetOwnDirectory(wchar_t* out, std::size_t capacity) noexcept
{
    if (g_hSelfModule == nullptr || capacity < 2 || capacity > 0xFFFFFFFFu)
    {
        return false;
    }

    const DWORD length = GetModuleFileNameW(g_hSelfModule, out, static_cast<DWORD>(capacity));
    if (length == 0 || length >= capacity)   // 长度不够时 API 返回 cch 且 LastError = ERROR_INSUFFICIENT_BUFFER
    {
        return false;
    }

    wchar_t* separator = wcsrchr(out, L'\\');
    wchar_t* forwardSlash = wcsrchr(out, L'/');
    if (forwardSlash != nullptr && (separator == nullptr || forwardSlash > separator))
    {
        separator = forwardSlash;
    }
    if (separator == nullptr)
    {
        return false;
    }

    separator[1] = L'\0';   // 保留结尾分隔符，方便后面直接拼文件名
    return true;
}

// ---------------------------------------------------------------------------
// 5. 自我排除：代理永远不能把「自己」当成真实 DLL
// ---------------------------------------------------------------------------
// 同名模块命中时，Windows 可能把对 System32 完整路径的加载请求交回给我们自己
// （这正是 DLL 劫持代理最容易踩的递归陷阱）。这里用句柄 + 完整路径双重比较。
bool IsSelfModule(HMODULE module) noexcept
{
    if (module == nullptr)
    {
        return true;                      // 空句柄一律视为不可用
    }
    if (module == g_hSelfModule)
    {
        return true;
    }
    if (g_hSelfModule == nullptr)
    {
        return false;
    }

    wchar_t candidatePath[kMaxPathChars];
    wchar_t selfPath[kMaxPathChars];
    if (GetModuleFileNameW(module, candidatePath, kMaxPathChars) == 0)
    {
        return false;
    }
    if (GetModuleFileNameW(g_hSelfModule, selfPath, kMaxPathChars) == 0)
    {
        return false;
    }
    return SamePath(candidatePath, selfPath);
}

// 查询指定完整路径的模块是否已经在本进程里（不增加引用计数，不触发加载）。
HMODULE ProbeLoadedModuleAtPath(const wchar_t* path) noexcept
{
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, path, &module))
    {
        return module;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 6. 转发表解析
// ---------------------------------------------------------------------------
void InitializeForwarding() noexcept;   // 前置声明（桩函数要用）

// 真实 version.dll 里的 VerLanguageNameA/W 本身就是转发到 KERNEL32 的导出，
// 拿到之后再从 kernel32 兜一次底，防止被替换/精简过的系统 DLL 缺这两个符号。
bool IsKernel32FallbackExport(const char* name) noexcept
{
    return std::strcmp(name, "VerLanguageNameA") == 0 || std::strcmp(name, "VerLanguageNameW") == 0;
}

FARPROC ResolveFromKernel32(const char* name) noexcept
{
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr)
    {
        return nullptr;
    }
    return GetProcAddress(kernel32, name);
}

// 加载真实 DLL 并逐个解析导出。返回 true 表示 17 个全部解析成功。
bool ResolveForwardingTable() noexcept
{
    if (g_hSelfModule == nullptr)
    {
        FailAndReport("proxy module handle is not available", 0);
        return false;
    }

    wchar_t realPath[kMaxPathChars];
    if (!BuildRealDllPath(realPath, kMaxPathChars))
    {
        FailAndReport("failed to build <SystemDirectory>\\version.dll", 0);
        return false;
    }
    LogWideLine("real version.dll: ", realPath);

    HMODULE candidate = ProbeLoadedModuleAtPath(realPath);
    if (candidate != nullptr && IsSelfModule(candidate))
    {
        // 说明进程里只有同名代理，这个句柄绝不能用。
        LogLine("GetModuleHandleExW resolved the proxy itself; ignoring that handle");
        candidate = nullptr;
    }

    bool ownsReference = false;
    if (candidate == nullptr)
    {
        // 真实 DLL 还没加载：用完整路径 + 只搜 System32 的方式加载。
        // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR / LOAD_LIBRARY_SEARCH_SYSTEM32 让依赖
        // 只在 System32 与 DLL 自身目录里找，避免被游戏目录里的同名 DLL 污染。
        constexpr DWORD kSearchFlags =
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;

        candidate = LoadLibraryExW(realPath, nullptr, kSearchFlags);
        if (candidate == nullptr && GetLastError() == ERROR_INVALID_PARAMETER)
        {
            // 极老的内核不认 LOAD_LIBRARY_SEARCH_* 标志，退回普通完整路径加载。
            LogLine("LOAD_LIBRARY_SEARCH_* unsupported; retrying without search flags");
            candidate = LoadLibraryExW(realPath, nullptr, 0);
        }
        if (candidate == nullptr)
        {
            FailAndReport("LoadLibraryW(<SystemDirectory>\\version.dll)", GetLastError());
            return false;
        }
        ownsReference = true;

        if (IsSelfModule(candidate))
        {
            // 完整路径的加载请求被交回给了代理自己 —— 立刻还掉这次多余的引用，
            // 绝不允许递归调用自身，也不允许把自己当真实 DLL。
            FreeLibrary(candidate);
            FailAndReport("LoadLibraryW resolved to the proxy itself; refusing to recurse", 0);
            return false;
        }
    }

    g_hRealModule = candidate;
    g_ownsRealModuleRef = ownsReference;

    // 理论上不该发生，但真出现时至少能在 DebugView 里看见（比如 System32 被改过）。
    wchar_t candidatePath[kMaxPathChars];
    if (GetModuleFileNameW(candidate, candidatePath, kMaxPathChars) != 0 && !SamePath(candidatePath, realPath))
    {
        LogWideLine("note: resolved module path differs from the requested path: ", candidatePath);
    }

    std::size_t missing = 0;
    const char* firstMissing = nullptr;
    for (std::size_t index = 0; index < kExportCount; ++index)
    {
        const char* name = g_exports[index].name;
        FARPROC address = GetProcAddress(g_hRealModule, name);

        if (address == nullptr && IsKernel32FallbackExport(name))
        {
            address = ResolveFromKernel32(name);
            if (address != nullptr)
            {
                char line[160];
                const int logged = std::snprintf(line, sizeof(line), "resolved from kernel32 fallback: %s", name);
                LogLine((logged > 0) ? line : "resolved from kernel32 fallback");
            }
        }

        g_exports[index].address.store(address, std::memory_order_release);

        if (address == nullptr)
        {
            ++missing;
            if (firstMissing == nullptr)
            {
                firstMissing = name;
            }
            char line[192];
            const int written = std::snprintf(line, sizeof(line), "unresolved export: %s", name);
            LogLine((written > 0) ? line : "unresolved export");
        }
    }

    if (missing != 0)
    {
        char reason[256];
        const int written = std::snprintf(
            reason, sizeof(reason), "%zu of %zu exports missing from the real version.dll (first: %s)",
            missing, kExportCount, (firstMissing != nullptr) ? firstMissing : "?");
        FailAndReport((written > 0) ? reason : "exports missing from the real version.dll", 0);
        return false;
    }

    char summary[160];
    const int written = std::snprintf(summary, sizeof(summary),
                                      "forwarding table ready (%zu exports resolved)", kExportCount);
    LogLine((written > 0) ? summary : "forwarding table ready");
    return true;
}

void InitializeForwarding() noexcept
{
    if (g_tableReady.load(std::memory_order_acquire) || g_tableFailed.load(std::memory_order_acquire))
    {
        return;
    }

    // 非阻塞门闩：别的线程正在填表就直接返回，绝不等待（可能正卡在加载器锁上）。
    if (g_initGate.exchange(true, std::memory_order_acq_rel))
    {
        return;
    }

    const bool ok = ResolveForwardingTable();

    if (ok)
    {
        g_tableReady.store(true, std::memory_order_release);
    }
    else
    {
        g_tableFailed.store(true, std::memory_order_release);
    }
    g_initGate.store(false, std::memory_order_release);
}

// 桩函数统一入口：先看表，表没填且还有机会时做一次懒初始化。
FARPROC ResolveExport(std::size_t index) noexcept
{
    FARPROC address = g_exports[index].address.load(std::memory_order_acquire);
    if (address != nullptr)
    {
        return address;
    }

    // 只在 DllMain 的 PROCESS_ATTACH 跑完之后才懒初始化：挂起状态下进程还在加载器
    // 锁里，这时去 LoadLibrary 就是自找死锁。
    if (!g_attachComplete.load(std::memory_order_acquire))
    {
        return nullptr;
    }

    InitializeForwarding();
    return g_exports[index].address.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// 7. 转发桩：每个导出查一次表，然后尾调用真实函数；失败返回无害值
// ---------------------------------------------------------------------------
extern "C" BOOL WINAPI GetFileVersionInfoA(LPCSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Signature = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoA));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(lptstrFilename, dwHandle, dwLen, lpData);
}

// 这个导出没有公开头文件，签名取自 MSDN：GetFileVersionInfoByHandle(dwFlags, hFile, lplpData, pdwLen)。
extern "C" BOOL WINAPI GetFileVersionInfoByHandle(DWORD dwFlags, HANDLE hFile, LPVOID* lplpData, PDWORD pdwLen)
{
    using Signature = BOOL(WINAPI*)(DWORD, HANDLE, LPVOID*, PDWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoByHandle));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(dwFlags, hFile, lplpData, pdwLen);
}

extern "C" BOOL WINAPI GetFileVersionInfoExA(DWORD dwFlags, LPCSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Signature = BOOL(WINAPI*)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoExA));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData);
}

extern "C" BOOL WINAPI GetFileVersionInfoExW(DWORD dwFlags, LPCWSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Signature = BOOL(WINAPI*)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoExW));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle)
{
    using Signature = DWORD(WINAPI*)(LPCSTR, LPDWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoSizeA));
    if (target == nullptr)
    {
        return 0;
    }
    return target(lptstrFilename, lpdwHandle);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeExA(DWORD dwFlags, LPCSTR lpwstrFilename, LPDWORD lpdwHandle)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCSTR, LPDWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoSizeExA));
    if (target == nullptr)
    {
        return 0;
    }
    return target(dwFlags, lpwstrFilename, lpdwHandle);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeExW(DWORD dwFlags, LPCWSTR lpwstrFilename, LPDWORD lpdwHandle)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCWSTR, LPDWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoSizeExW));
    if (target == nullptr)
    {
        return 0;
    }
    return target(dwFlags, lpwstrFilename, lpdwHandle);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle)
{
    using Signature = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoSizeW));
    if (target == nullptr)
    {
        return 0;
    }
    return target(lptstrFilename, lpdwHandle);
}

extern "C" BOOL WINAPI GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData)
{
    using Signature = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kGetFileVersionInfoW));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(lptstrFilename, dwHandle, dwLen, lpData);
}

extern "C" DWORD WINAPI VerFindFileA(DWORD uFlags, LPCSTR szFileName, LPCSTR szWinDir, LPCSTR szAppDir,
                                     LPSTR szCurDir, PUINT lpuCurDirLen, LPSTR szDestDir, PUINT lpuDestDirLen)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerFindFileA));
    if (target == nullptr)
    {
        return 0;
    }
    return target(uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen);
}

extern "C" DWORD WINAPI VerFindFileW(DWORD uFlags, LPCWSTR szFileName, LPCWSTR szWinDir, LPCWSTR szAppDir,
                                     LPWSTR szCurDir, PUINT lpuCurDirLen, LPWSTR szDestDir, PUINT lpuDestDirLen)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerFindFileW));
    if (target == nullptr)
    {
        return 0;
    }
    return target(uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen);
}

extern "C" DWORD WINAPI VerInstallFileA(DWORD uFlags, LPCSTR szSrcFileName, LPCSTR szDestFileName,
                                        LPCSTR szSrcDir, LPCSTR szDestDir, LPCSTR szCurDir,
                                        LPSTR szTmpFile, PUINT lpuTmpFileLen)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerInstallFileA));
    if (target == nullptr)
    {
        return 0;
    }
    return target(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen);
}

extern "C" DWORD WINAPI VerInstallFileW(DWORD uFlags, LPCWSTR szSrcFileName, LPCWSTR szDestFileName,
                                        LPCWSTR szSrcDir, LPCWSTR szDestDir, LPCWSTR szCurDir,
                                        LPWSTR szTmpFile, PUINT lpuTmpFileLen)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerInstallFileW));
    if (target == nullptr)
    {
        return 0;
    }
    return target(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen);
}

extern "C" DWORD WINAPI VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD cchLang)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerLanguageNameA));
    if (target == nullptr)
    {
        return 0;
    }
    return target(wLang, szLang, cchLang);
}

extern "C" DWORD WINAPI VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD cchLang)
{
    using Signature = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerLanguageNameW));
    if (target == nullptr)
    {
        return 0;
    }
    return target(wLang, szLang, cchLang);
}

extern "C" BOOL WINAPI VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen)
{
    using Signature = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerQueryValueA));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(pBlock, lpSubBlock, lplpBuffer, puLen);
}

extern "C" BOOL WINAPI VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen)
{
    using Signature = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    const Signature target = reinterpret_cast<Signature>(ResolveExport(kVerQueryValueW));
    if (target == nullptr)
    {
        return FALSE;
    }
    return target(pBlock, lpSubBlock, lplpBuffer, puLen);
}

// ---------------------------------------------------------------------------
// 8. 链式加载：SCUMPetMod.dll + 服务器可能已经在用的机器人 DLL
// ---------------------------------------------------------------------------
constexpr wchar_t kModDllName[] = L"SCUMPetMod.dll";

// 保持与现有 RCON 机器人兼容：这些是同目录下可能已经存在的 DLL。
// Dxs\ 是其中一种机器人自带的子目录布局。
const wchar_t* const kSiblingDlls[] = {
    L"FangZongYunBOT.dll",
    L"SCUMServerBot.dll",
    L"Dxs\\DXS_SCUMServerBot.dll",
};

bool FileExists(const wchar_t* path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        return false;
    }
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool IsSpaceChar(wchar_t value) noexcept
{
    return value == L' ' || value == L'\t' || value == L'\r' || value == L'\n';
}

// 环境变量开关：值为 "1"（允许前后空白）表示开启。
bool EnvSwitchIsOn(const wchar_t* name) noexcept
{
    wchar_t value[16];
    const DWORD length = GetEnvironmentVariableW(name, value, static_cast<DWORD>(ARRAYSIZE(value)));
    if (length == 0 || length >= ARRAYSIZE(value))
    {
        return false;                          // 未设置（或异常地长），视为关闭
    }

    std::size_t begin = 0;
    std::size_t end = length;
    while (begin < end && IsSpaceChar(value[begin]))
    {
        ++begin;
    }
    while (end > begin && IsSpaceChar(value[end - 1]))
    {
        --end;
    }
    return (end - begin) == 1 && value[begin] == L'1';
}

void LoadModFromPath(const wchar_t* fullPath, const wchar_t* displayName) noexcept
{
    // LOAD_WITH_ALTERED_SEARCH_PATH：依赖从 DLL 自己所在目录开始找，
    // 与宿主进程当前目录无关（服务器有时会把 CWD 切到别处）。
    const HMODULE module = LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (module != nullptr)
    {
        LogWideLine("loaded mod module: ", displayName);
        return;
    }

    const DWORD error = GetLastError();
    char line[256];
    const int written = std::snprintf(line, sizeof(line), "LoadLibraryExW failed (GetLastError=%lu)",
                                      static_cast<unsigned long>(error));
    LogLine((written > 0) ? line : "LoadLibraryExW failed");
    LogWideLine("  path: ", fullPath);
}

void ChainLoadMods() noexcept
{
    // 服务器管理员的紧急开关：置 PETMOD_DISABLE=1 之后只做转发，不加载任何模组。
    if (EnvSwitchIsOn(L"PETMOD_DISABLE"))
    {
        LogLine("PETMOD_DISABLE=1 -> skipping all mod loading (forwarding stays active)");
        return;
    }

    wchar_t ownDirectory[kMaxPathChars];
    if (!GetOwnDirectory(ownDirectory, kMaxPathChars))
    {
        FailAndReport("failed to determine the proxy directory", 0);
        return;
    }

    wchar_t modulePath[kMaxPathChars];
    if (JoinPath(ownDirectory, kModDllName, modulePath, kMaxPathChars) && FileExists(modulePath))
    {
        LoadModFromPath(modulePath, kModDllName);
    }
    // 模组 DLL 不在就静默跳过：这种服务器只是想用代理加载器，不该被日志或弹框打扰。

    for (const wchar_t* sibling : kSiblingDlls)
    {
        if (!JoinPath(ownDirectory, sibling, modulePath, kMaxPathChars))
        {
            continue;
        }
        if (!FileExists(modulePath))
        {
            continue;                          // 不存在就跳过，忽略失败
        }
        LoadModFromPath(modulePath, sibling);
    }
}

// ---------------------------------------------------------------------------
// 9. 工作线程：DllMain 只负责起它，真实工作全部在这里做
// ---------------------------------------------------------------------------
DWORD WINAPI ChainLoadThreadProc(LPVOID parameter) noexcept
{
    UNREFERENCED_PARAMETER(parameter);

    InitializeForwarding();   // 1) 先把转发表准备好（必须在加载模组之前）
    ChainLoadMods();          // 2) 再链式加载 SCUMPetMod.dll 与同目录的机器人 DLL

    g_workerDone.store(true, std::memory_order_release);
    return 0;
}
} // namespace

// ---------------------------------------------------------------------------
// 10. DllMain：除了记句柄和起线程，什么都不做
// ---------------------------------------------------------------------------
extern "C" BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
    switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
    {
        // 记下自己的句柄：后面「自我排除」和「相对自身目录找模组」都靠它。
        g_hSelfModule = reinterpret_cast<HMODULE>(hinstDLL);

        // 不需要线程 attach/detach 通知，顺手省掉一部分加载器锁开销。
        (void)DisableThreadLibraryCalls(hinstDLL);

        // 绝不在 DllMain 里 LoadLibrary：加载器锁 + 静态 CRT 初始化极易死锁。
        // 起一个工作线程，让它在我们退出 DllMain（加载器锁释放）之后干活。
        // 线程句柄用完即关：线程本身照常跑完，我们不再需要 join。
        const HANDLE worker = CreateThread(nullptr, 0, &ChainLoadThreadProc, nullptr, 0, nullptr);
        if (worker != nullptr)
        {
            (void)CloseHandle(worker);
        }
        else
        {
            // 这里只记日志、不弹框：弹框要 LoadLibrary(user32)，而此刻正握着加载器锁。
            LogLine("CreateThread failed; mod chain-loading will not happen");
        }

        // 只有到这里之后，桩函数才允许在表没填好时做懒初始化。
        g_attachComplete.store(true, std::memory_order_release);
        return TRUE;
    }

    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        return TRUE;

    case DLL_PROCESS_DETACH:
        // lpReserved != nullptr 表示进程正在终止（ExitProcess / 进程退出清理），
        // 这时系统会回收一切，什么都不用做，也不该去碰加载器。
        // lpReserved == nullptr 才是显式的 FreeLibrary(代理)。
        if (lpReserved == nullptr && g_workerDone.load(std::memory_order_acquire))
        {
            // 工作线程还在跑的时候绝不 FreeLibrary：它可能正卡在加载器锁上，而
            // DLL_PROCESS_DETACH 本身就持有加载器锁，等待或释放都会死锁。
            // 所以只在工作线程已经收工时释放，并且先清空转发表——之后万一还有人
            // 进代理的桩函数，也只会拿到 nullptr 返回无害值，而不是跳进已卸载的代码。
            for (std::size_t index = 0; index < kExportCount; ++index)
            {
                g_exports[index].address.store(nullptr, std::memory_order_release);
            }

            if (g_hRealModule != nullptr && g_ownsRealModuleRef)
            {
                (void)FreeLibrary(g_hRealModule);
            }
            g_hRealModule = nullptr;
            g_ownsRealModuleRef = false;
        }
        // 模组 DLL 故意不卸载：它们各自有 DllMain 清理逻辑，进程退出时交给系统处理更安全。
        return TRUE;

    default:
        break;
    }

    return TRUE;
}
