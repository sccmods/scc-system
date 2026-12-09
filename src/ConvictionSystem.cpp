// ConvictionSystem - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe 1.04:
// retail, or the Ubisoft Connect 2015 rebuild; game addresses in comments are retail).
//
// Process-level tweaks (only exe import slots), plus the [Startup] / [Unlocks] game patches in
// Startup.cpp. Every switch is in ConvictionSystem.ini.
//
//   Priority                 SetPriorityClass: Normal / AboveNormal (default) / High. The game itself
//                            never sets its priority class (it imports SetThreadPriority only).
//   DisablePowerThrottling   SetProcessInformation(ProcessPowerThrottling) with EXECUTION_SPEED and
//                            IGNORE_TIMER_RESOLUTION in ControlMask and cleared in StateMask: Windows
//                            may not run the game in EcoQoS (efficiency cores / low clocks) and must
//                            keep honouring its timer resolution request while the window is hidden or
//                            minimised (Windows 11 ignores it then unless this is set). Resolved with
//                            GetProcAddress (Windows 8+; the flags need Windows 10 1709 / 11 22H2), so the
//                            plugin still loads on older Windows and just logs that it is unavailable.
//   TimerResolution          timeBeginPeriod(ms) from winmm (loaded with LoadLibrary), clamped to
//                            timeGetDevCaps. Kept until the game exits or a reload changes it (then the
//                            old period is ended first). 0 = leave it to the game.
//   CrashDump                SetUnhandledExceptionFilter (called from DllMain; the previous filter is
//                            chained). Installed even with CrashDump=0, and then it only passes the
//                            exception on, so a reload can switch dumps on. Only an exception nobody
//                            handles reaches it, so first-chance
//                            exceptions the game catches itself never write a dump. On a crash the
//                            faulting thread hands the EXCEPTION_POINTERS to a dump thread started at
//                            load (so a stack overflow still has a stack to write it with), waits for it
//                            (60 s at most), then calls the previous filter. The dump thread writes
//                            scripts\.log\crash-YYYYMMDD-HHMMSS.dmp with dbghelp's MiniDumpWriteDump
//                            (dbghelp resolved at load; MiniDumpWithIndirectlyReferencedMemory |
//                            MiniDumpScanMemory), logs one line with the code, address and faulting
//                            module + offset (GetModuleHandleEx FROM_ADDRESS), then deletes the oldest
//                            crash-*.dmp (by write time) beyond CrashDumpKeep (0 = keep all). The log is
//                            written with WriteFile into a stack buffer, no heap, no CRT stream locks.
//   [CPU] Cores              exe IAT SetProcessAffinityMask (the game's call at 0x45FAA3 restricts itself,
//                            observed mask 1 = one core, which freezes it on many-core CPUs): Game keeps
//                            the game's mask, 4 = 0xF, All = the system mask. A reload re-applies it.
//   [CPU] PreciseSleep       exe IAT Sleep / SleepEx: 10..100 ms, not alertable -> Sleep(ms - 2), then spin
//                            on QueryPerformanceCounter until ms have passed since the call.
//                            Each stays off when another installed mod does it (scc::DoneByOther).
//
// What it cannot see: a crash on the game's main thread. WinMain (0x442B22) runs the game loop inside
// __try / __except(0x412572): that filter builds the "General protection fault! History: ..." text
// and returns EXCEPTION_EXECUTE_HANDLER, the handler (0x442C4B) calls GError->HandleError and the game
// shuts down by itself, so the exception is handled and never reaches an unhandled-exception filter
// (only when a debugger is attached, GIsDebugger 0x13A21DC, does it skip the __try). Crashes on any
// other thread (render, audio, streaming, mod worker threads) and C++ throws nobody catches do reach
// it. The game's own thread-registry filter (0xE8C010, set at 0xE94330) chains to the previous filter
// whether it is installed before or after this one, as does the CRT's (0xDCD8FB).
//
// Load order: DllMain only reads the INI, installs the filter, the CPU hooks and the [Startup] /
// [Unlocks] patches (Startup.cpp; they log through the worker) and starts the worker thread; the
// worker (outside the loader lock) opens the log, applies the settings, loads dbghelp / winmm and
// starts the dump thread. It logs "Ready" when done. ConvictionReload (game thread) re-reads the INI
// and applies it again; g_applyLock keeps it and the worker from applying at the same time. A crash before that opens the log and loads
// dbghelp itself (InitOnce, shared with the worker) and writes the dump on the crashing thread.
// Only in Conviction_game.exe.
// Log: scripts\.log\ConvictionSystem.log (Log=1, the default).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "scc.h"
#include "startup.h"

namespace {

struct Config {
    int priority;        // priority class, 0 = unknown name (left alone)
    char priorityName[32];
    bool powerThrottlingOff;
    int timerMs;         // 0 = leave
    bool crashDump;
    int crashDumpKeep;   // 0 = keep all
    bool log;
    int cores;           // 0 = the game's mask, 4 = 0xF, -1 = all
    volatile bool preciseSleep;
};

Config g_cfg;
CRITICAL_SECTION g_applyLock;  // worker start-up apply vs ConvictionReload
char g_dir[MAX_PATH];     // the scripts folder (where this plugin is)
char g_logDir[MAX_PATH];  // scripts\.log
HANDLE g_log = INVALID_HANDLE_VALUE;
HMODULE g_self;

// ---------------------------------------------------------------------------------------------
// Log (heap-free: also used from the crash path)
// ---------------------------------------------------------------------------------------------
void LogV(const char* fmt, va_list ap) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char buf[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(buf, sizeof(buf), "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    int m = vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    if (m < 0) m = 0;
    n += m;
    if (n > (int)sizeof(buf) - 3) n = (int)sizeof(buf) - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    DWORD w;
    WriteFile(g_log, buf, n, &w, nullptr);  // the handle is append-only: whole lines, any thread
}

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

// Opened once, by the worker or by a crash that comes before it (InitOnce: whoever is second waits).
INIT_ONCE g_logOnce = INIT_ONCE_STATIC_INIT;
bool g_logWanted = false;

BOOL CALLBACK OpenLogOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (!g_logWanted) return TRUE;
    CreateDirectoryA(g_logDir, nullptr);  // logs go in scripts\.log
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\ConvictionSystem.log", g_logDir);
    g_log = CreateFileA(path, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    return TRUE;
}

void OpenLog() { InitOnceExecuteOnce(&g_logOnce, OpenLogOnce, nullptr, nullptr); }

char g_ini[MAX_PATH];

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------
void LoadConfig() {
    const char* ini = g_ini;
    GetPrivateProfileStringA("System", "Priority", "AboveNormal", g_cfg.priorityName, sizeof(g_cfg.priorityName), ini);
    struct Named { const char* name; int cls; };
    static const Named kClasses[] = {{"Normal", NORMAL_PRIORITY_CLASS},
                                     {"AboveNormal", ABOVE_NORMAL_PRIORITY_CLASS},
                                     {"High", HIGH_PRIORITY_CLASS}};
    g_cfg.priority = 0;
    for (const Named& c : kClasses)
        if (!_stricmp(g_cfg.priorityName, c.name)) g_cfg.priority = c.cls;
    g_cfg.powerThrottlingOff = GetPrivateProfileIntA("System", "DisablePowerThrottling", 1, ini) != 0;
    g_cfg.timerMs = GetPrivateProfileIntA("System", "TimerResolution", 1, ini);
    if (g_cfg.timerMs < 0) g_cfg.timerMs = 0;
    if (g_cfg.timerMs > 15) g_cfg.timerMs = 15;
    g_cfg.crashDump = GetPrivateProfileIntA("System", "CrashDump", 1, ini) != 0;
    g_cfg.crashDumpKeep = GetPrivateProfileIntA("System", "CrashDumpKeep", 5, ini);
    if (g_cfg.crashDumpKeep < 0) g_cfg.crashDumpKeep = 0;
    g_cfg.log = GetPrivateProfileIntA("System", "Log", 1, ini) != 0;
    char cores[16];
    GetPrivateProfileStringA("CPU", "Cores", "All", cores, sizeof(cores), ini);
    g_cfg.cores = !_stricmp(cores, "All") ? -1 : !_stricmp(cores, "Game") ? 0 : 4;
    g_cfg.preciseSleep = GetPrivateProfileIntA("CPU", "PreciseSleep", 1, ini) != 0;
}

const char* PriorityName(DWORD cls) {
    switch (cls) {
        case IDLE_PRIORITY_CLASS: return "Idle";
        case BELOW_NORMAL_PRIORITY_CLASS: return "BelowNormal";
        case NORMAL_PRIORITY_CLASS: return "Normal";
        case ABOVE_NORMAL_PRIORITY_CLASS: return "AboveNormal";
        case HIGH_PRIORITY_CLASS: return "High";
        case REALTIME_PRIORITY_CLASS: return "Realtime";
        default: return "?";
    }
}

// log = false (reload): only failures are logged; ConvictionReload writes one summary line.
void ApplyPriority(bool log) {
    if (!g_cfg.priority) {
        if (log) Log("Priority=%s is not Normal, AboveNormal or High; priority left alone", g_cfg.priorityName);
        return;
    }
    DWORD was = GetPriorityClass(GetCurrentProcess());
    if (!SetPriorityClass(GetCurrentProcess(), g_cfg.priority)) {
        Log("Priority: SetPriorityClass(%s) failed (error %lu); stays %s", PriorityName(g_cfg.priority),
            GetLastError(), PriorityName(was));
        return;
    }
    if (log) Log("Priority: %s (was %s)", PriorityName(GetPriorityClass(GetCurrentProcess())), PriorityName(was));
}

bool g_throttleSet = false;  // this plugin turned power throttling off

void ApplyPowerThrottling(bool log) {
    if (!g_cfg.powerThrottlingOff && !g_throttleSet) {
        if (log) Log("Power throttling: left to Windows (DisablePowerThrottling=0)");
        return;
    }
    using SetInfoFn = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    auto set = reinterpret_cast<SetInfoFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation")));
    if (!set) {
        if (log) Log("Power throttling: SetProcessInformation is not available on this Windows; nothing changed");
        return;
    }
    PROCESS_POWER_THROTTLING_STATE s = {};
    s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    if (!g_cfg.powerThrottlingOff) {
        // Switched off by a reload: ControlMask 0 hands the decision back to Windows.
        s.ControlMask = 0;
        s.StateMask = 0;
        if (set(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s))) g_throttleSet = false;
        else Log("Power throttling: could not hand it back to Windows (error %lu)", GetLastError());
        return;
    }
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    s.StateMask = 0;  // controlled and off
    if (set(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s))) {
        g_throttleSet = true;
        if (log) Log("Power throttling: off (EcoQoS execution-speed throttling and timer-resolution ignoring disabled)");
        return;
    }
    DWORD err = GetLastError();
    // Windows 10 before 2004 knows EXECUTION_SPEED but not IGNORE_TIMER_RESOLUTION
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    if (set(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s))) {
        g_throttleSet = true;
        if (log) Log("Power throttling: execution-speed throttling off (this Windows has no timer-resolution flag; error %lu)", err);
    } else {
        Log("Power throttling: SetProcessInformation failed (error %lu / %lu); nothing changed", err, GetLastError());
    }
}

using PeriodFn = MMRESULT(WINAPI*)(UINT);
using CapsFn = MMRESULT(WINAPI*)(LPTIMECAPS, UINT);
PeriodFn g_timeBegin, g_timeEnd;
CapsFn g_timeCaps;
bool g_winmmLooked = false;
UINT g_timerActive = 0;  // period this plugin has begun (and not ended), 0 = none

void ApplyTimerResolution(bool log) {
    if (!g_cfg.timerMs && !g_timerActive) {
        if (log) Log("Timer resolution: left to the game (TimerResolution=0)");
        return;
    }
    if (!g_winmmLooked) {
        g_winmmLooked = true;
        HMODULE winmm = LoadLibraryA("winmm.dll");  // the game imports it already; this only adds a reference
        if (winmm) {
            g_timeBegin = reinterpret_cast<PeriodFn>(reinterpret_cast<void*>(GetProcAddress(winmm, "timeBeginPeriod")));
            g_timeEnd = reinterpret_cast<PeriodFn>(reinterpret_cast<void*>(GetProcAddress(winmm, "timeEndPeriod")));
            g_timeCaps = reinterpret_cast<CapsFn>(reinterpret_cast<void*>(GetProcAddress(winmm, "timeGetDevCaps")));
        }
    }
    if (!g_timeBegin || !g_timeEnd) {
        Log("Timer resolution: winmm.dll / timeBeginPeriod not found; nothing changed");
        return;
    }
    UINT ms = (UINT)g_cfg.timerMs;
    TIMECAPS tc = {};
    if (ms && g_timeCaps && g_timeCaps(&tc, sizeof(tc)) == TIMERR_NOERROR) {
        if (ms < tc.wPeriodMin) ms = tc.wPeriodMin;
        if (ms > tc.wPeriodMax) ms = tc.wPeriodMax;
    }
    if (ms == g_timerActive) return;  // already requested (reload with the same value)
    // A new value replaces the old request: end it first so periods never pile up.
    if (g_timerActive) {
        g_timeEnd(g_timerActive);
        g_timerActive = 0;
    }
    if (!ms) return;
    MMRESULT r = g_timeBegin(ms);  // ended by a later reload, or by Windows when the process exits
    if (r == TIMERR_NOERROR) {
        g_timerActive = ms;
        if (log)
            Log("Timer resolution: %u ms requested (timeBeginPeriod; device range %u-%u ms)%s", ms, tc.wPeriodMin,
                tc.wPeriodMax, g_cfg.powerThrottlingOff ? "" : "; Windows 11 may ignore it while the window is hidden");
    } else {
        Log("Timer resolution: timeBeginPeriod(%u) failed (%u)", ms, r);
    }
}

// ---------------------------------------------------------------------------------------------
// Crash dumps
// ---------------------------------------------------------------------------------------------
using MiniDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                 PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpFn g_miniDump;
LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter;
bool g_filterInstalled = false;
HANDLE g_crashEvent, g_doneEvent;      // dump thread: request / finished
volatile LONG g_dumpThreadReady = 0;
volatile LONG g_crashing = 0;          // first crash only
volatile DWORD g_crashTid = 0;
volatile DWORD g_dumpTid = 0;          // the dump thread's id (it must never wait on itself)
EXCEPTION_POINTERS* g_crashEp;
INIT_ONCE g_dbgOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK LoadDbghelpOnce(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE dbg = GetModuleHandleA("dbghelp.dll");  // the game imports it
    if (!dbg) dbg = LoadLibraryExA("dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dbg) dbg = LoadLibraryA("dbghelp.dll");
    g_miniDump = dbg ? reinterpret_cast<MiniDumpFn>(reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump"))) : nullptr;
    return TRUE;
}

void LoadDbghelp() { InitOnceExecuteOnce(&g_dbgOnce, LoadDbghelpOnce, nullptr, nullptr); }

// Deletes the oldest crash-*.dmp in scripts\.log until at most `keep` are left. No heap of our own.
int PruneDumps(int keep) {
    if (keep <= 0) return 0;
    char pat[MAX_PATH], path[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s\\crash-*.dmp", g_logDir);
    int deleted = 0;
    for (int pass = 0; pass < 1000; ++pass) {
        WIN32_FIND_DATAA fd, oldest = {};
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) break;
        int count = 0;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!count++ || CompareFileTime(&fd.ftLastWriteTime, &oldest.ftLastWriteTime) < 0 ||
                (!CompareFileTime(&fd.ftLastWriteTime, &oldest.ftLastWriteTime) && strcmp(fd.cFileName, oldest.cFileName) < 0))
                oldest = fd;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        if (count <= keep) break;
        snprintf(path, sizeof(path), "%s\\%s", g_logDir, oldest.cFileName);
        if (!DeleteFileA(path)) {
            Log("Could not delete old dump %s (error %lu)", oldest.cFileName, GetLastError());
            break;
        }
        ++deleted;
    }
    return deleted;
}

const char* CodeName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
        case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
        case EXCEPTION_BREAKPOINT: return "breakpoint";
        case 0xE06D7363: return "uncaught C++ exception";
        case 0xC0000409: return "stack buffer overrun";
        case 0xC0000374: return "heap corruption";
        default: return "exception";
    }
}

// Writes the dump and the log line. Runs on the dump thread (or on the crashing thread if the dump
// thread is not up yet).
void WriteCrash(DWORD tid, EXCEPTION_POINTERS* ep) {
    OpenLog();      // no-ops once the worker has done them; needed for a crash that comes first
    LoadDbghelp();
    EXCEPTION_RECORD* er = ep ? ep->ExceptionRecord : nullptr;
    DWORD code = er ? er->ExceptionCode : 0;
    void* addr = er ? er->ExceptionAddress : nullptr;

    char where[MAX_PATH + 32] = "unknown module";
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(addr), &mod) && mod) {
        char mp[MAX_PATH];
        DWORD n = GetModuleFileNameA(mod, mp, sizeof(mp));
        const char* base = mp;
        for (DWORD i = 0; i < n; ++i)
            if (mp[i] == '\\' || mp[i] == '/') base = mp + i + 1;
        snprintf(where, sizeof(where), "%s+0x%lX", n ? base : "?",
                 static_cast<unsigned long>(reinterpret_cast<UINT_PTR>(addr) - reinterpret_cast<UINT_PTR>(mod)));
    }
    char detail[64] = "";
    if (er && (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) && er->NumberParameters >= 2) {
        ULONG_PTR op = er->ExceptionInformation[0];
        snprintf(detail, sizeof(detail), " (%s of %08lX)", op == 0 ? "read" : op == 8 ? "execute" : "write",
                 static_cast<unsigned long>(er->ExceptionInformation[1]));
    }

    char result[MAX_PATH + 96];
    if (!g_miniDump) {
        snprintf(result, sizeof(result), "no dump (dbghelp.dll MiniDumpWriteDump unavailable)");
    } else {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char name[64], path[MAX_PATH];
        HANDLE f = INVALID_HANDLE_VALUE;
        for (int i = 1; i < 10 && f == INVALID_HANDLE_VALUE; ++i) {
            if (i == 1)
                snprintf(name, sizeof(name), "crash-%04d%02d%02d-%02d%02d%02d.dmp", t.wYear, t.wMonth, t.wDay, t.wHour,
                         t.wMinute, t.wSecond);
            else
                snprintf(name, sizeof(name), "crash-%04d%02d%02d-%02d%02d%02d-%d.dmp", t.wYear, t.wMonth, t.wDay,
                         t.wHour, t.wMinute, t.wSecond, i);
            snprintf(path, sizeof(path), "%s\\%s", g_logDir, name);
            f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) break;
        }
        if (f == INVALID_HANDLE_VALUE) {
            snprintf(result, sizeof(result), "no dump (could not create %s, error %lu)", path, GetLastError());
        } else {
            MINIDUMP_EXCEPTION_INFORMATION mei = {tid, ep, FALSE};
            BOOL ok = g_miniDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                 static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory),
                                 ep ? &mei : nullptr, nullptr, nullptr);
            DWORD err = ok ? 0 : GetLastError();
            LARGE_INTEGER size = {};
            GetFileSizeEx(f, &size);
            CloseHandle(f);
            if (ok) {
                int pruned = PruneDumps(g_cfg.crashDumpKeep);
                snprintf(result, sizeof(result), "dump %s (%lu KB)%s", name, static_cast<unsigned long>(size.QuadPart / 1024),
                         pruned ? ", oldest dump(s) deleted" : "");
            } else {
                DeleteFileA(path);
                snprintf(result, sizeof(result), "MiniDumpWriteDump failed (error 0x%08lX)", err);
            }
        }
    }
    Log("CRASH: %s %08lX at %p = %s%s in thread %lu; %s", CodeName(code), code, addr, where, detail, tid, result);
}

DWORD WINAPI DumpThread(void*) {
    g_dumpTid = GetCurrentThreadId();
    InterlockedExchange(&g_dumpThreadReady, 1);
    WaitForSingleObject(g_crashEvent, INFINITE);
    WriteCrash(g_crashTid, g_crashEp);
    SetEvent(g_doneEvent);
    return 0;
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    if (!g_cfg.crashDump) return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;  // CrashDump=0
    DWORD tid = GetCurrentThreadId();
    if (InterlockedCompareExchange(&g_crashing, 1, 0) == 0) {
        g_crashTid = tid;
        g_crashEp = ep;
        if (g_dumpThreadReady && g_crashEvent && g_doneEvent) {
            SetEvent(g_crashEvent);
            WaitForSingleObject(g_doneEvent, 60000);
        } else {
            WriteCrash(tid, ep);
        }
    } else if (g_crashTid != tid && tid != g_dumpTid && g_doneEvent) {
        // A second thread crashed while the dump is written. (If the dump thread itself faults,
        // waiting here would wait on its own event, so it passes straight on.)
        WaitForSingleObject(g_doneEvent, 60000);
    }
    return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

bool g_dumpSetUp = false;  // dbghelp loaded and the dump thread started (once)

void SetUpCrashDumps(bool log) {
    if (!g_cfg.crashDump) {
        if (log) Log("Crash dumps: off (CrashDump=0)");
        return;
    }
    HANDLE th = nullptr;
    if (!g_dumpSetUp) {
        g_dumpSetUp = true;
        LoadDbghelp();
        g_crashEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        g_doneEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        th = (g_crashEvent && g_doneEvent) ? CreateThread(nullptr, 256 * 1024, DumpThread, nullptr, 0, nullptr) : nullptr;
        if (th) CloseHandle(th);
    }
    int pruned = PruneDumps(g_cfg.crashDumpKeep);
    if (!log) return;
    char keep[32];
    if (g_cfg.crashDumpKeep) snprintf(keep, sizeof(keep), "the newest %d", g_cfg.crashDumpKeep);
    else strcpy_s(keep, "all");
    Log("Crash dumps: on; unhandled crashes write %s\\crash-<date>-<time>.dmp, %s kept%s; %s%s; previous filter %p",
        g_logDir, keep, pruned ? " (old ones deleted now)" : "", g_miniDump ? "dbghelp ready" : "dbghelp NOT available",
        g_dumpThreadReady || th ? "" : ", no dump thread (dumps written on the crashing thread)", g_prevFilter);
}

// ---------------------------------------------------------------------------------------------
// CPU: affinity and precise Sleep (exe IAT)
// ---------------------------------------------------------------------------------------------
// The exe's import slot for dll!fn (by name), or null.
void** FindImport(const char* dll, const char* fn) {
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<char*>(base + d->Name), dll) || !d->OriginalFirstThunk) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto slots = reinterpret_cast<void**>(base + d->FirstThunk);
        for (int i = 0; names[i].u1.AddressOfData; ++i)
            if (!IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal) &&
                !strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData)->Name, fn))
                return &slots[i];
    }
    return nullptr;
}

// Swaps the slot if it still points into kernel32 / kernelbase (no other mod hooked it).
// Returns null, or why it didn't (DllMain: the log isn't open yet).
const char* HookSlot(void** slot, void* hook, void** real) {
    if (!slot) return "not imported by the game";
    HMODULE owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCSTR>(*slot), &owner);
    if (owner != GetModuleHandleA("kernel32.dll") && owner != GetModuleHandleA("kernelbase.dll"))
        return "already hooked by another module";
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return "VirtualProtect failed";
    *real = *slot;
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return nullptr;
}

using AffinityFn = BOOL(WINAPI*)(HANDLE, DWORD_PTR);
using SleepFn = void(WINAPI*)(DWORD);
using SleepExFn = DWORD(WINAPI*)(DWORD, BOOL);
AffinityFn g_realAffinity;
SleepFn g_realSleep;
SleepExFn g_realSleepEx;
DWORD_PTR g_gameMask = 0;   // what the game asked for
volatile bool g_gameMaskSeen = false;
LARGE_INTEGER g_qpf;

DWORD_PTR WantedMask(DWORD_PTR game) {
    DWORD_PTR proc = 0, sys = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    if (g_cfg.cores < 0 && sys) return sys;
    if (g_cfg.cores == 4 && (sys & 0xF)) return sys & 0xF;
    return game;
}

BOOL WINAPI Hook_SetProcessAffinityMask(HANDLE h, DWORD_PTR mask) {
    if (h != GetCurrentProcess() && GetProcessId(h) != GetCurrentProcessId()) return g_realAffinity(h, mask);
    g_gameMask = mask;
    g_gameMaskSeen = true;
    DWORD_PTR m = WantedMask(mask);
    BOOL ok = g_realAffinity(h, m);
    DWORD err = GetLastError();
    OpenLog();
    Log("CPU: the game asked for affinity %08lX; set %08lX (%s)", (unsigned long)mask, (unsigned long)m, ok ? "ok" : "failed");
    SetLastError(err);
    return ok;
}

void PreciseSleep(DWORD ms) {
    LARGE_INTEGER t0, t;
    QueryPerformanceCounter(&t0);
    g_realSleep(ms - 2);
    LONGLONG end = t0.QuadPart + g_qpf.QuadPart * ms / 1000;
    do {
        YieldProcessor();
        QueryPerformanceCounter(&t);
    } while (t.QuadPart < end);
}

void WINAPI Hook_Sleep(DWORD ms) {
    if (g_cfg.preciseSleep && ms >= 10 && ms <= 100) PreciseSleep(ms);
    else g_realSleep(ms);
}

DWORD WINAPI Hook_SleepEx(DWORD ms, BOOL alertable) {
    if (alertable || !g_cfg.preciseSleep || ms < 10 || ms > 100) return g_realSleepEx(ms, alertable);
    PreciseSleep(ms);
    return 0;
}

// DllMain: before the game's own SetProcessAffinityMask call. Logged later by the worker.
char g_cpuNote[256];

void InstallCpuHooks() {
    QueryPerformanceFrequency(&g_qpf);
    static char affOther[48], slpOther[48];
    void* real = nullptr;
    const char* aff = nullptr;
    if (const char* o = scc::DoneByOther(scc::Job::CpuAffinity)) {
        snprintf(affOther, sizeof(affOther), "left to %s", o);
        aff = affOther;
    }
    if (!aff) {
        aff = HookSlot(FindImport("kernel32.dll", "SetProcessAffinityMask"),
                       reinterpret_cast<void*>(&Hook_SetProcessAffinityMask), &real);
        if (!aff) g_realAffinity = reinterpret_cast<AffinityFn>(real);
    }
    const char* slp = nullptr;
    if (const char* o = scc::DoneByOther(scc::Job::PreciseSleep)) {
        snprintf(slpOther, sizeof(slpOther), "left to %s", o);
        slp = slpOther;
    }
    if (!slp) {
        slp = HookSlot(FindImport("kernel32.dll", "Sleep"), reinterpret_cast<void*>(&Hook_Sleep), &real);
        if (!slp) g_realSleep = reinterpret_cast<SleepFn>(real);
    }
    const char* slx = slp ? slp : HookSlot(FindImport("kernel32.dll", "SleepEx"), reinterpret_cast<void*>(&Hook_SleepEx), &real);
    if (!slx) g_realSleepEx = reinterpret_cast<SleepExFn>(real);
    snprintf(g_cpuNote, sizeof(g_cpuNote), "CPU: SetProcessAffinityMask %s, Sleep %s, SleepEx %s", aff ? aff : "hooked",
             slp ? slp : "hooked", slx ? slx : "hooked");
}

void ApplyCpu(bool log) {
    const char* name = g_cfg.cores < 0 ? "All" : g_cfg.cores == 0 ? "Game" : "4";
    if (log) Log("%s; Cores=%s PreciseSleep=%d", g_cpuNote, name, (int)g_cfg.preciseSleep);
    if (!g_realAffinity || !g_gameMaskSeen) return;
    DWORD_PTR m = WantedMask(g_gameMask);
    if (!g_realAffinity(GetCurrentProcess(), m)) Log("CPU: affinity %08lX failed (error %lu)", (unsigned long)m, GetLastError());
}

// Applies g_cfg (every step is idempotent, so the worker and a reload may both run it).
void ApplyAll(bool log) {
    ApplyPriority(log);
    ApplyPowerThrottling(log);  // before the timer request: it decides whether Windows 11 keeps honouring it
    ApplyTimerResolution(log);
    SetUpCrashDumps(log);
    ApplyCpu(log);
}

DWORD WINAPI Worker(void*) {
    OpenLog();
    char exe[MAX_PATH];
    GetModuleFileNameA(g_self, exe, sizeof(exe));
    EnterCriticalSection(&g_applyLock);
    Log("ConvictionSystem 1 loaded from %s: Priority=%s DisablePowerThrottling=%d TimerResolution=%d CrashDump=%d CrashDumpKeep=%d",
        exe, g_cfg.priorityName, g_cfg.powerThrottlingOff, g_cfg.timerMs, g_cfg.crashDump, g_cfg.crashDumpKeep);
    ApplyAll(true);
    startup::Report();
    LeaveCriticalSection(&g_applyLock);
    Log("Ready");
    return 0;
}

const char* BaseName(const char* p) {
    const char* b = p;
    for (const char* q = p; *q; ++q)
        if (*q == '\\' || *q == '/') b = q + 1;
    return b;
}

}  // namespace

void SystemLog(const char* fmt, ...) {
    OpenLog();
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// Priority, power throttling and the timer period are applied again (the old period is ended
// first); CrashDump switches the always-installed filter on or off and CrashDumpKeep prunes now.
// [Startup] NoUplay / AchievementFix and [Unlocks] DLC are patched or restored; the other
// [Startup] keys only act while the game starts.
// Log keeps its start-up value (the log file is opened once).
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not running in the game
    EnterCriticalSection(&g_applyLock);
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    ApplyAll(false);
    Log("Settings reloaded (Conviction.Sync): Priority=%s (now %s) DisablePowerThrottling=%d TimerResolution=%d "
        "(active %u ms) CrashDump=%d CrashDumpKeep=%d Cores=%d PreciseSleep=%d",
        g_cfg.priorityName, PriorityName(GetPriorityClass(GetCurrentProcess())), g_cfg.powerThrottlingOff,
        g_cfg.timerMs, g_timerActive, g_cfg.crashDump, g_cfg.crashDumpKeep, g_cfg.cores, (int)g_cfg.preciseSleep);
    startup::Reload();
    LeaveCriticalSection(&g_applyLock);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH) {
        // Unloaded while the process goes on (FreeLibrary): take the filter out if it is still on top.
        if (!reserved && g_filterInstalled) {
            LPTOP_LEVEL_EXCEPTION_FILTER top = SetUnhandledExceptionFilter(g_prevFilter);
            if (top != CrashFilter) SetUnhandledExceptionFilter(top);  // someone chained on us: leave it
        }
        return TRUE;
    }
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (_stricmp(BaseName(exe), "Conviction_game.exe") != 0) return TRUE;

    g_self = module;
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* s = strrchr(g_dir, '\\')) *s = 0;
    snprintf(g_logDir, sizeof(g_logDir), "%s\\.log", g_dir);
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionSystem.ini", g_dir);
    InitializeCriticalSection(&g_applyLock);
    LoadConfig();
    g_logWanted = g_cfg.log;
    // Always installed; with CrashDump=0 it only hands the exception to the previous filter.
    g_prevFilter = SetUnhandledExceptionFilter(CrashFilter);
    g_filterInstalled = true;
    InstallCpuHooks();
    startup::Install(g_ini);  // before WinMain: the intro, pad and Press Start code run early
    HANDLE th = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);  // runs once the loader lock is free
    if (th) CloseHandle(th);
    return TRUE;
}
