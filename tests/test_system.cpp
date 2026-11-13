// Out-of-game test of ConvictionSystem.asi.
//
//   test_system.exe <path to ConvictionSystem.asi>
//
// Makes %TEMP%\scc-system-test-<pid>\ with a copy of this exe named Conviction_game.exe (the plugin
// only runs in that process) and scripts\ConvictionSystem.asi + ConvictionSystem.ini, then runs that
// copy as child processes:
//   load       LoadLibrary the plugin, wait for "Ready" in the log; check priority class, power
//              throttling state, then raise and catch an access violation (first chance, handled:
//              must not write a dump) and exit 0.
//   off        same with every switch off: priority unchanged, no filter installed, no dump.
//   crash-main access violation on the main thread (exe module); a filter installed before the
//              plugin must still be called (chaining).
//   crash-ntdll access violation inside ntdll (RtlCompareMemory) on a second thread.
//   crash-early access violation right after LoadLibrary, before the plugin's worker thread ran.
// Checks the log lines, that each crash wrote a valid MDMP dump and that CrashDumpKeep=2 pruned the
// older ones. The temp folder is deleted when everything passes.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0, g_pass = 0;
#define CHECK(c, ...)                                         \
    do {                                                      \
        if (c) {                                              \
            ++g_pass;                                         \
        } else {                                              \
            ++g_fail;                                         \
            printf("FAIL line %d: %s  ", __LINE__, #c);       \
            printf(__VA_ARGS__);                              \
            printf("\n");                                     \
        }                                                     \
    } while (0)

static char g_root[MAX_PATH], g_scripts[MAX_PATH], g_logDir[MAX_PATH], g_log[MAX_PATH], g_gameExe[MAX_PATH];

static bool ReadAll(const char* path, char* buf, size_t size) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    ReadFile(h, buf, (DWORD)size - 1, &got, nullptr);
    CloseHandle(h);
    buf[got] = 0;
    return true;
}

// ------------------------------------------------------------------------------------------------
// Child side (runs as ...\Conviction_game.exe)
// ------------------------------------------------------------------------------------------------
static LONG WINAPI PrevFilter(EXCEPTION_POINTERS*) {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    strcpy(strrchr(p, '\\') + 1, "prev-filter-called");
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CloseHandle(h);
    return EXCEPTION_CONTINUE_SEARCH;
}

static volatile int* g_null = nullptr;

// The parent deletes the log before every run, so "Ready" can only come from this process.
static HMODULE LoadPlugin(bool early) {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    strcpy(strrchr(p, '\\') + 1, "scripts\\ConvictionSystem.asi");
    HMODULE m = LoadLibraryA(p);
    if (!m) return nullptr;
    if (early) *g_null = 7;  // crash before the plugin's worker thread has run
    strcpy(strrchr(p, '\\') + 1, ".log\\ConvictionSystem.log");
    static char buf[65536];
    for (int i = 0; i < 200; ++i) {  // 10 s
        if (ReadAll(p, buf, sizeof(buf)) && strstr(buf, "] Ready\r\n")) return m;
        Sleep(50);
    }
    return nullptr;
}

static DWORD WINAPI NtdllCrash(void*) {
    using CmpFn = SIZE_T(NTAPI*)(const void*, const void*, SIZE_T);
    auto cmp = (CmpFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCompareMemory");
    return (DWORD)cmp((const void*)0x10, (const void*)0x20, 64);
}

static int Child(const char* mode) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);  // no WER dialog for the test crashes
    if (!strcmp(mode, "crash-main")) SetUnhandledExceptionFilter(PrevFilter);
    LPTOP_LEVEL_EXCEPTION_FILTER before = SetUnhandledExceptionFilter(nullptr);
    SetUnhandledExceptionFilter(before);
    DWORD prioBefore = GetPriorityClass(GetCurrentProcess());
    HMODULE m = LoadPlugin(!strcmp(mode, "crash-early"));
    if (!m) return 10;

    LPTOP_LEVEL_EXCEPTION_FILTER top = SetUnhandledExceptionFilter(nullptr);
    SetUnhandledExceptionFilter(top);
    HMODULE owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)top, &owner);
    bool ours = top && owner == m;

    if (!strcmp(mode, "load") || !strcmp(mode, "off")) {
        bool off = !strcmp(mode, "off");
        DWORD prio = GetPriorityClass(GetCurrentProcess());
        if (off ? prio != prioBefore : prio != ABOVE_NORMAL_PRIORITY_CLASS) return 11;
        if (!ours) return 12;  // always installed (ConvictionReload can switch CrashDump on); with 0 it only chains
        PROCESS_POWER_THROTTLING_STATE s = {PROCESS_POWER_THROTTLING_CURRENT_VERSION};
        using GetInfoFn = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
        auto get = (GetInfoFn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetProcessInformation");
        if (get && get(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s))) {
            const ULONG want = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
            if (!off && ((s.ControlMask & want) != want || (s.StateMask & want))) return 13;
            if (off && s.ControlMask) return 14;
        } else {
            printf("  (GetProcessInformation(ProcessPowerThrottling) unavailable: error %lu)\n", GetLastError());
        }
        // timer resolution (informational: NtQueryTimerResolution reports the system-wide value)
        using QueryFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
        auto q = (QueryFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryTimerResolution");
        ULONG mn, mx, cur;
        if (q && q(&mn, &mx, &cur) == 0) printf("  [%s] current system timer resolution %.3f ms\n", mode, cur / 10000.0);
        // a first-chance exception the program handles itself: must not produce a dump
        __try {
            *g_null = 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        RaiseException(0xE0001234, 0, 0, nullptr);  // a software exception, handled by main()s __except
        return 0;
    }
    if (!ours) return 15;
    if (!strcmp(mode, "crash-main")) {
        *g_null = 42;  // unhandled
        return 16;
    }
    if (!strcmp(mode, "crash-ntdll")) {
        HANDLE t = CreateThread(nullptr, 0, NtdllCrash, nullptr, 0, nullptr);
        WaitForSingleObject(t, 30000);
        return 17;
    }
    return 18;
}

// ------------------------------------------------------------------------------------------------
// Parent side
// ------------------------------------------------------------------------------------------------
static void WriteIni(const char* body) {
    char p[MAX_PATH];
    snprintf(p, sizeof(p), "%s\\ConvictionSystem.ini", g_scripts);
    FILE* f = fopen(p, "wb");
    fputs(body, f);
    fclose(f);
}

static DWORD Run(const char* mode) {
    DeleteFileA(g_log);
    char cmd[MAX_PATH * 2];
    snprintf(cmd, sizeof(cmd), "\"%s\" --child %s", g_gameExe, mode);
    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(g_gameExe, cmd, nullptr, nullptr, FALSE, 0, nullptr, g_root, &si, &pi)) return 0xFFFFFFFF;
    DWORD r = WaitForSingleObject(pi.hProcess, 90000);
    DWORD code = 0xFFFFFFFE;
    if (r == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

struct Dumps {
    int n;
    char names[32][MAX_PATH];
};

static Dumps ListDumps() {
    Dumps d = {};
    char pat[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s\\crash-*.dmp", g_logDir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return d;
    do {
        if (d.n < 32) strcpy(d.names[d.n++], fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return d;
}

static bool IsMiniDump(const char* name) {
    char p[MAX_PATH], buf[8];
    snprintf(p, sizeof(p), "%s\\%s", g_logDir, name);
    FILE* f = fopen(p, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t got = fread(buf, 1, 4, f);
    fclose(f);
    return got == 4 && !memcmp(buf, "MDMP", 4) && size > 4096;
}

// The dump file named in the log's last CRASH line, and that line.
static bool LastCrash(char* line, size_t lineSize, char* dump, size_t dumpSize) {
    static char buf[65536];
    if (!ReadAll(g_log, buf, sizeof(buf))) return false;
    char* last = nullptr;
    for (char* p = strstr(buf, "CRASH: "); p; p = strstr(p + 1, "CRASH: ")) last = p;
    if (!last) return false;
    char* e = strstr(last, "\r\n");
    size_t n = e ? (size_t)(e - last) : strlen(last);
    if (n >= lineSize) n = lineSize - 1;
    memcpy(line, last, n);
    line[n] = 0;
    const char* d = strstr(line, "dump crash-");
    if (!d) return false;
    d += 5;
    const char* s = strchr(d, ' ');
    size_t dn = s ? (size_t)(s - d) : strlen(d);
    if (dn >= dumpSize) return false;
    memcpy(dump, d, dn);
    dump[dn] = 0;
    return true;
}

static void DeleteTree(const char* dir) {
    char pat[MAX_PATH], p[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(p, sizeof(p), "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) DeleteTree(p);
            else DeleteFileA(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

static const char kOn[] =
    "[System]\r\nPriority=AboveNormal\r\nDisablePowerThrottling=1\r\nTimerResolution=1\r\nCrashDump=1\r\n"
    "CrashDumpKeep=2\r\nLog=1\r\n";
static const char kOff[] =
    "[System]\r\nPriority=Bogus\r\nDisablePowerThrottling=0\r\nTimerResolution=0\r\nCrashDump=0\r\nLog=1\r\n";

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "--child")) {
        __try {
            return Child(argv[2]);
        } __except (GetExceptionCode() == 0xE0001234 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            return 0;  // the RaiseException of the load/off modes, handled
        }
    }
    if (argc < 2) {
        printf("usage: test_system <ConvictionSystem.asi>\n");
        return 2;
    }
    char tmp[MAX_PATH], self[MAX_PATH], p[MAX_PATH];
    GetTempPathA(sizeof(tmp), tmp);
    snprintf(g_root, sizeof(g_root), "%sscc-system-test-%lu", tmp, GetCurrentProcessId());
    snprintf(g_scripts, sizeof(g_scripts), "%s\\scripts", g_root);
    snprintf(g_logDir, sizeof(g_logDir), "%s\\.log", g_scripts);
    snprintf(g_log, sizeof(g_log), "%s\\ConvictionSystem.log", g_logDir);
    snprintf(g_gameExe, sizeof(g_gameExe), "%s\\Conviction_game.exe", g_root);
    CreateDirectoryA(g_root, nullptr);
    CreateDirectoryA(g_scripts, nullptr);
    GetModuleFileNameA(nullptr, self, sizeof(self));
    CHECK(CopyFileA(self, g_gameExe, FALSE), "copy exe");
    snprintf(p, sizeof(p), "%s\\ConvictionSystem.asi", g_scripts);
    CHECK(CopyFileA(argv[1], p, FALSE), "copy %s", argv[1]);
    static char log[65536];

    // 1. settings applied, first-chance exception handled without a dump
    WriteIni(kOn);
    DWORD rc = Run("load");
    CHECK(rc == 0, "load exit code %lu", rc);
    CHECK(ReadAll(g_log, log, sizeof(log)), "log written");
    CHECK(strstr(log, "Priority: AboveNormal (was Normal)") != nullptr, "priority line");
    CHECK(strstr(log, "Power throttling: off") != nullptr, "power line");
    CHECK(strstr(log, "Timer resolution: 1 ms requested") != nullptr, "timer line");
    CHECK(strstr(log, "Crash dumps: on;") && strstr(log, "dbghelp ready"), "crash dump line");
    CHECK(!strstr(log, "CRASH:"), "no crash logged for handled exceptions");
    CHECK(ListDumps().n == 0, "no dump for handled exceptions");
    printf("--- log (load) ---\n%s------------------\n", log);

    // 2. everything off
    WriteIni(kOff);
    rc = Run("off");
    CHECK(rc == 0, "off exit code %lu", rc);
    CHECK(ReadAll(g_log, log, sizeof(log)), "log written (off)");
    CHECK(strstr(log, "Priority=Bogus is not Normal") && strstr(log, "Power throttling: left to Windows") &&
              strstr(log, "Timer resolution: left to the game") && strstr(log, "Crash dumps: off"),
          "off lines");
    CHECK(ListDumps().n == 0, "no dump with CrashDump=0");

    // 3. five crashes with CrashDumpKeep=2 (the first before the plugin's worker has run)
    WriteIni(kOn);
    const char* modes[] = {"crash-early", "crash-main", "crash-ntdll", "crash-main", "crash-ntdll"};
    const int kRuns = 5;
    char lastDumps[kRuns][MAX_PATH] = {};
    for (int i = 0; i < kRuns; ++i) {
        if (i) Sleep(1100);  // distinct crash-<time> names
        snprintf(p, sizeof(p), "%s\\prev-filter-called", g_root);
        DeleteFileA(p);
        rc = Run(modes[i]);
        CHECK(rc == EXCEPTION_ACCESS_VIOLATION, "%s exit code %08lX", modes[i], rc);
        char line[1024] = "", dump[MAX_PATH] = "";
        bool got = LastCrash(line, sizeof(line), dump, sizeof(dump));
        CHECK(got, "%s: CRASH line with a dump in the log", modes[i]);
        printf("  %s: %s\n", modes[i], line);
        if (strcmp(modes[i], "crash-ntdll")) {
            CHECK(strstr(line, "access violation C0000005") && strstr(line, "= Conviction_game.exe+0x") &&
                      strstr(line, "(write of 00000000)"),
                  "main crash line: %s", line);
            if (!strcmp(modes[i], "crash-main"))
                CHECK(GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES, "previous filter chained");
        } else {
            CHECK(strstr(line, "= ntdll.dll+0x") && strstr(line, "(read of 000000"), "ntdll crash line: %s", line);
        }
        CHECK(got && IsMiniDump(dump), "%s is a minidump", dump);
        strcpy(lastDumps[i], dump);
        Dumps d = ListDumps();
        CHECK(d.n == (i < 2 ? i + 1 : 2), "after crash %d: %d dump(s)", i + 1, d.n);
    }
    Dumps d = ListDumps();
    bool keptNewest = d.n == 2;
    for (int i = 0; i < d.n; ++i)
        keptNewest = keptNewest && (!strcmp(d.names[i], lastDumps[kRuns - 2]) || !strcmp(d.names[i], lastDumps[kRuns - 1]));
    CHECK(keptNewest, "the two newest dumps are kept");
    for (int i = 0; i < d.n; ++i) printf("  kept %s\n", d.names[i]);

    printf("%d passed, %d failed\n", g_pass, g_fail);
    if (!g_fail) DeleteTree(g_root);
    else printf("test folder kept: %s\n", g_root);
    return g_fail ? 1 : 0;
}
