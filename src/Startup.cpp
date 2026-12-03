// Startup.cpp - ConvictionSystem [Startup] and [Unlocks]: code patches in Conviction_game.exe 1.04,
// retail (timestamp 0x4BF6EA5E) or the Ubisoft Connect 2015 rebuild (0x55DC9376; scc::GameBuild).
// Addresses below are retail; each site has its Ubisoft Connect address in the table, with the same
// bytes and anchors. Any other exe: nothing is patched.
//
// DllMain (before WinMain) checks every feature's bytes. A mismatch, or bytes another mod already
// changed, turns off only that feature. Another installed mod that does them (scc::DoneByOther:
// all of them, or the ones marked lanFix) gets those sites to itself. Except SkipIntro and
// SkipPressStart when Fusion Fix has its [GENERAL] SkipIntro (one switch for both) off: then this mod
// does them. SignIn is sent on the next update so the opening page's any-input listeners are cleared
// before the next click. Live keys (NoUplay, AchievementFix,
// DLC) are switched with WriteCodeAtomic; the others only act while the game starts.
//
//   SkipIntro        0x41212A intro-movie function -> ret
//   SkipPressStart   mid 0xD7C8CC (end of the ResetPressStart command) remembers the pre-game
//                    manager; its next update (vt 0x11ACE64 +0x34) sends "SignIn"
//                    "LIVE=0 PRESSSTART=1" once through its command slot (+0x2C). On Ubisoft
//                    Connect the front end runs the subclass FlashMenu3DManager, whose update
//                    calls the base one directly: its own slot (vt 0x11AE974 +0x34) is hooked too
//   NoUplay          0xD7C8E3 jz -> jmp (the Uplay start command does nothing). On Ubisoft Connect
//                    that command presses Shift+F2 (the overlay hotkey; the main loop releases the keys
//                    20 frames later); it is skipped the same way. Other Shift+F2 callers stay.
//   NoHardwarePopup  0x442BD3 jnz -> jmp (no systemdetection.dll check window)
//   XboxPadLayout    mid 0x4128CC: picks KT_X360 (0x4128DA) for the DirectInput pad's VID/PID
//   AchievementFix   0x4D749E UESEQJobUnlockAchievement -> return 0
//   AnyRefreshRate   0x78DFF1 NOP the "> 120 Hz" jg
//   [Unlocks] DLC    the 8 ownership checks: PEC inventory weapons / gadgets, uniforms, challenge
//                    profile flags (bit 1 = Third Echelon HQ map, 0x4ED4D9), MapConfigurationDLC.xml.
//                    Live only 0 -> 1: the map list loader (0x8564E0) skips once it has read the list.
//                    Ubisoft Connect reads MapConfigurationDLC.xml unconditionally (loader 0x856770
//                    has no ownership gate), so only the first 5 checks exist there.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scc.h"
#include "startup.h"

namespace {

using scc::CheckBytes;
using scc::WriteCodeAtomic;

char g_ini[MAX_PATH];

struct Patch {
    DWORD va;
    const char* orig;    // bytes there now
    const char* repl;    // bytes written; null = jmp rel32 to stub, NOPs up to orig's length
    DWORD anchorVa;      // 0 = anchor starts at va
    const char* anchor;  // checked once, before the first write
    void* stub;
    DWORD ubiVa;         // Ubisoft Connect 2015 site; kNoSite = that build has no such check
    DWORD ubiAnchorVa;   // 0 = anchor starts at ubiVa
};

constexpr DWORD kNoSite = 1;  // nothing to patch on that build (the check is not in its code)

enum State { kReady, kOurs, kOther, kMismatch, kAside };

struct Feature {
    const char* sec;
    const char* key;
    bool live;
    bool lanFix;  // a LAN fix does it too
    Patch* p;
    int n;
    int want;     // 0 = off
    int state;
    DWORD bad;    // first site that did not match
    const char* aside;
};

// ---------------------------------------------------------------------------------------------
// Skip Press Start
// ---------------------------------------------------------------------------------------------
// CFlashMenuPreGameManager vtable and its command / update functions (retail; Ubisoft in Install).
DWORD VT_PreGameMgr = 0x011ACE64;
constexpr DWORD SLOT_Command = 0x2C, SLOT_Update = 0x34;
DWORD FN_Command = 0x00D7C2EA, FN_Update = 0x00D79D6F;

void* volatile g_pressMgr;
volatile LONG g_pressPending, g_pressDone;
DWORD g_pressRet = 0xD7F7B4;  // the original jmp's target

__declspec(naked) void Stub_PressStart() {
    __asm {
        push eax
        mov eax, [ebp + 0x68]
        mov g_pressMgr, eax
        mov dword ptr [g_pressPending], 1
        pop eax
        jmp dword ptr [g_pressRet]
    }
}

// FlashMenu3DManager (derives from CFlashMenuPreGameManager; the front end's manager on Ubisoft
// Connect): its update calls the base update directly, not through the vtable, so the base slot's
// hook never runs for it. Its own slot gets a second hook. Ubisoft Connect only (0 = not hooked);
// optional: if its bytes differ, only the base slot is hooked.
DWORD VT_3DMgr, FN_3DCommand, FN_3DUpdate;
int g_hook3D;  // 1 = hooked, -1 = bytes differ (see Report), 0 = not tried

using UpdateFn = void(__fastcall*)(void*, void*, float);
using CommandFn = int(__fastcall*)(void*, void*, const char*, const char*, int);
UpdateFn g_origUpdate, g_origUpdate3D;

// The next update after ResetPressStart: inside the handler the any-key listeners would survive.
// Sends SignIn once, whichever update hook gets there first.
void PressStartTick(void* mgr) {
    if (g_pressDone || !g_pressPending || mgr != g_pressMgr) return;
    if (InterlockedCompareExchange(&g_pressDone, 1, 0)) return;
    g_pressPending = 0;
    bool ok = true;
    __try {
        auto cmd = reinterpret_cast<CommandFn>((*reinterpret_cast<DWORD**>(mgr))[SLOT_Command / 4]);
        cmd(mgr, nullptr, "SignIn", "LIVE=0 PRESSSTART=1", 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    SystemLog("Startup: Press Start %s", ok ? "skipped" : "skip faulted");
}

void __fastcall Hook_Update(void* mgr, void* edx, float dt) {
    PressStartTick(mgr);
    g_origUpdate(mgr, edx, dt);
}

// The original calls the base update directly (not Hook_Update), so this never recurses.
void __fastcall Hook_Update3D(void* mgr, void* edx, float dt) {
    PressStartTick(mgr);
    g_origUpdate3D(mgr, edx, dt);
}

bool InExe(DWORD a) {
    return a >= 0x400000 && a < 0x400000 + (scc::GameBuild() == scc::BUILD_UBI2015 ? 0x1122000u : 0x1121000u);
}

// Hooks a vtable's update slot. Chains a wrapper another plugin put there; refuses an unknown exe
// function in the command or update slot, or an update whose bytes differ.
bool WrapUpdate(DWORD vtAddr, DWORD fnCmd, DWORD fnUpd, const char* updBytes, UpdateFn& orig, void* hook) {
    scc::PatchLock lock;
    const DWORD* vt = reinterpret_cast<const DWORD*>(vtAddr);
    DWORD cmd, upd;
    __try {
        cmd = vt[SLOT_Command / 4];
        upd = vt[SLOT_Update / 4];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (cmd != fnCmd && InExe(cmd)) return false;
    if (upd == fnUpd) {
        if (!CheckBytes(fnUpd, updBytes)) return false;
    } else if (InExe(upd)) {
        return false;
    }
    orig = reinterpret_cast<UpdateFn>(upd);
    return scc::PatchSlot(vtAddr, SLOT_Update, hook);
}

bool WrapUpdates() {
    if (!WrapUpdate(VT_PreGameMgr, FN_Command, FN_Update,
                    "55 8B EC D9 45 08 83 EC 48 56 57 51 D9 1C 24 8B F1 E8 ? ? ? ? 8B 8E C4 02 00 00", g_origUpdate,
                    reinterpret_cast<void*>(&Hook_Update)))
        return false;
    // Ubisoft Connect: FlashMenu3DManager update at 0xD81811 = push ecx; fstp [esp]; mov ebx, ecx;
    // call 0xD79A24 (the base update; rel32 checked).
    if (VT_3DMgr)
        g_hook3D = WrapUpdate(VT_3DMgr, FN_3DCommand, FN_3DUpdate,
                              "55 8B EC D9 45 08 83 EC 30 53 56 57 51 D9 1C 24 8B D9 E8 FC 81 FF FF 8B CB E8",
                              g_origUpdate3D, reinterpret_cast<void*>(&Hook_Update3D))
                       ? 1
                       : -1;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Xbox pad layout
// ---------------------------------------------------------------------------------------------
int g_padMode;  // 1 = XInput pads, 2 = every pad
DWORD g_padX360 = 0x4128DA, g_padNext = 0x4128D1;

// The game's own list (0x4128A0..0x4128D8).
bool GameListXbox(int vid, int pid) {
    return (vid == 0x045E && (pid == 0x028E || pid == 0x0719 || pid == 0x02A1)) ||
           (vid == 0x0738 && (pid == 0xCB02 || pid == 0xCB03)) || (vid == 0x046D && pid == 0xC242);
}

// Makers whose pads are XInput: Microsoft, Mad Catz, PDP, PowerA (two), HORI, Razer, 8BitDo,
// GameSir; Logitech F310 / F510 / F710 / Chillstream in XInput mode.
bool XInputMaker(int vid, int pid) {
    static const WORD kVids[] = {0x045E, 0x0738, 0x0E6F, 0x24C6, 0x20D6, 0x0F0D, 0x1532, 0x2DC8, 0x3537};
    for (WORD v : kVids)
        if (vid == v) return true;
    return vid == 0x046D && (pid == 0xC21D || pid == 0xC21E || pid == 0xC21F || pid == 0xC242);
}

// Any XInput slot connected. Calls XInputGetState; never hooks it (another mod may own the IAT slot).
bool AnyXInputPad() {
    using GetStateFn = DWORD(WINAPI*)(DWORD, void*);
    HMODULE m = GetModuleHandleA("xinput1_3.dll");
    if (!m) m = LoadLibraryExA("xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto get = m ? reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState"))) : nullptr;
    if (!get) return false;
    BYTE state[16];  // XINPUT_STATE
    for (DWORD i = 0; i < 4; ++i)
        if (get(i, state) == ERROR_SUCCESS) return true;
    return false;
}

int __cdecl PadIsXbox(int vid, int pid) {
    const char* why;
    bool r = true;
    if (GameListXbox(vid, pid)) why = "game list";
    else if (g_padMode == 2) why = "every pad";
    else if (XInputMaker(vid, pid)) why = "XInput maker";
    else if (AnyXInputPad()) why = "an XInput pad is connected";
    else why = "not XInput", r = false;
    static int s_logged;
    if (s_logged++ < 4)
        SystemLog("Startup: pad %04X:%04X -> %s (%s)", vid, pid, r ? "Xbox 360 layout" : "game's choice", why);
    return r;
}

// di = VID, si = PID (0x4127AB). Replaces "cmp di, 46Dh" (5 bytes).
__declspec(naked) void Stub_Pad() {
    __asm {
        pushad
        movzx eax, si
        push eax
        movzx eax, di
        push eax
        call PadIsXbox
        add esp, 8
        test eax, eax
        popad
        jnz x360
        cmp di, 0x46D
        jmp dword ptr [g_padNext]
    x360:
        jmp dword ptr [g_padX360]
    }
}

// ---------------------------------------------------------------------------------------------
// Feature table
// ---------------------------------------------------------------------------------------------
// The last two values of each row: the Ubisoft Connect 2015 site and anchor (same bytes as retail).
Patch kIntro[] = {{0x41212A, "55", "C3", 0,
                   "55 8D 6C 24 88 81 EC ? ? ? ? A1 ? ? ? ? 33 C5 89 45 74 53 56 57 BE ? ? ? ? 68 ? ? ? ? 8B CE "
                   "E8 ? ? ? ? E8 ? ? ? ? 50", nullptr, 0x41250A, 0}};
Patch kPress[] = {{0xD7C8CC, "E9 E3 2E 00 00", nullptr, 0xD7C8AC,
                   "68 ? ? ? ? 50 E8 ? ? ? ? 85 C0 59 59 74 14 E8 ? ? ? ? 8B 10 8B C8 FF 92 60 02 00 00 E9",
                   reinterpret_cast<void*>(&Stub_PressStart), 0xD7C581, 0xD7C561}};
Patch kUplay[] = {{0xD7C8E3, "74", "EB", 0, "74 28 E8 ? ? ? ? 8B 10 8B C8 FF 92 ? ? ? ? 3B C3", nullptr, 0xD7C598, 0}};
Patch kPopup[] = {{0x442BD3, "75", "EB", 0, "75 13 E8 ? ? ? ? 50 E8", nullptr, 0x443472, 0}};
Patch kPad[] = {{0x4128CC, "66 81 FF 6D 04", nullptr, 0, "66 81 FF ? ? 75 0E 66 81 FE ? ? 75 13",
                 reinterpret_cast<void*>(&Stub_Pad), 0x412CC5, 0}};
Patch kAchieve[] = {{0x4D749E, "56 8B F1", "33 C0 C3", 0, "56 8B F1 0F B6 46 ? 50 8B 46", nullptr, 0x4D789D, 0}};
Patch kRefresh[] = {{0x78DFF1, "7F 17", "90 90", 0, "7F 17 89 45 FC", nullptr, 0x78E24F, 0}};
Patch kDlc[] = {
    {0x4F0048, "74", "EB", 0, "74 15 FF 74 24 08 8B CE E8 ? ? ? ? 8B 40 08", nullptr, 0x4F043D, 0},
    {0x4F009E, "74", "EB", 0, "74 15 FF 74 24 08 8B CE E8 ? ? ? ? 8B 40 04 F7 D0", nullptr, 0x4F0493, 0},
    {0x784868, "75", "EB", 0, "75 25 FF 75 FC", nullptr, 0x784BB5, 0},
    {0x49BA61, "8B 41 7C", "33 C0 C3", 0, "8B 41 7C C1 E8 03", nullptr, 0x49BE20, 0},
    {0x49BA6D, "8B 41 7C", "33 C0 C3", 0, "8B 41 7C D1 E8 F7 D0", nullptr, 0x49BE2C, 0},
    {0x856525, "0F 84 D6 00 00 00", "90 90 90 90 90 90", 0, "0F 84 ? ? ? ? 8D 45 E8 50 8B CB", nullptr, kNoSite, 0},
    {0x856544, "0F 85 AF 00 00 00", "90 90 90 90 90 90", 0, "0F 85 ? ? ? ? 39 7D EC", nullptr, kNoSite, 0},
    {0x856557, "7E 50", "EB 15", 0, "7E 50 8B 45 E8", nullptr, kNoSite, 0},  // to 0x85656E (reads the DLC map list)
};

#define FEATURE(sec, key, live, lan, p) {sec, key, live, lan, p, (int)(sizeof(p) / sizeof(p[0])), 0, kReady, 0, nullptr}
Feature g_f[] = {
    FEATURE("Startup", "SkipIntro", false, true, kIntro),
    FEATURE("Startup", "SkipPressStart", false, false, kPress),
    FEATURE("Startup", "NoUplay", true, true, kUplay),
    FEATURE("Startup", "NoHardwarePopup", false, false, kPopup),
    FEATURE("Startup", "XboxPadLayout", false, true, kPad),
    FEATURE("Startup", "AchievementFix", true, true, kAchieve),
    FEATURE("Startup", "AnyRefreshRate", false, false, kRefresh),
    FEATURE("Unlocks", "DLC", true, true, kDlc),
};
constexpr int kPadFeature = 4;
constexpr int kPressFeature = 1;
constexpr int kDlcFeature = 7;
constexpr int kFeatures = sizeof(g_f) / sizeof(g_f[0]);

int Hex(const char* h, BYTE* out) {
    int n = 0;
    while (*h && n < 8) {
        while (*h == ' ') ++h;
        if (!*h) break;
        char b[3] = {h[0], h[1], 0};
        out[n++] = (BYTE)strtoul(b, nullptr, 16);
        h += 2;
    }
    return n;
}

// The bytes for one state of a patch; returns the length.
int Bytes(const Patch& p, bool on, BYTE* out) {
    int n = Hex(p.orig, out);
    if (!on) return n;
    if (p.repl) return Hex(p.repl, out);
    out[0] = 0xE9;
    *reinterpret_cast<DWORD*>(out + 1) = reinterpret_cast<DWORD>(p.stub) - (p.va + 5);
    for (int i = 5; i < n; ++i) out[i] = 0x90;
    return n;
}

bool Holds(DWORD va, const BYTE* b, int n) {
    __try {
        return !memcmp(reinterpret_cast<const void*>(va), b, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Check(Feature& f) {
    int orig = 0, repl = 0;
    for (int i = 0; i < f.n; ++i) {
        const Patch& p = f.p[i];
        BYTE a[8], b[8];
        int n = Bytes(p, false, a);
        Bytes(p, true, b);
        if (Holds(p.va, a, n) && CheckBytes(p.anchorVa ? p.anchorVa : p.va, p.anchor)) {
            ++orig;
            continue;
        }
        if (p.repl && Holds(p.va, b, n)) ++repl;
        if (!f.bad) f.bad = p.va;
    }
    f.state = orig == f.n ? kReady : repl == f.n ? kOther : kMismatch;
}

bool Write(Feature& f, bool on) {
    scc::PatchLock lock;
    for (int i = 0; i < f.n; ++i) {
        BYTE b[8];
        int n = Bytes(f.p[i], on, b);
        if (!WriteCodeAtomic(f.p[i].va, b, n)) {
            f.bad = f.p[i].va;
            return false;
        }
    }
    return true;
}

void Apply(Feature& f) {
    if (f.want && f.state == kReady) f.state = Write(f, true) ? kOurs : kMismatch;
    else if (!f.want && f.state == kOurs) f.state = Write(f, false) ? kReady : kMismatch;
}

// Fills want[] (one per feature) and returns the pad mode; touches no live state.
int ReadWants(int* want) {
    for (size_t i = 0; i < sizeof(g_f) / sizeof(g_f[0]); ++i) want[i] = GetPrivateProfileIntA(g_f[i].sec, g_f[i].key, 1, g_ini) != 0;
    char pad[16];
    GetPrivateProfileStringA("Startup", "XboxPadLayout", "XInput", pad, sizeof(pad), g_ini);
    int mode = !_stricmp(pad, "All") ? 2 : !_stricmp(pad, "Game") ? 0 : 1;
    want[kPadFeature] = mode;
    return mode;
}

const char* StateText(const Feature& f, char* buf, size_t n) {
    switch (f.state) {
        case kOurs: return f.want ? "on" : "off";
        case kReady: return "off";
        case kOther: return "already patched";
        case kAside: return f.aside;
        default: snprintf(buf, n, "skipped (bytes differ at %08lX)", f.bad); return buf;
    }
}

// "Startup: SkipIntro=on ..." and "Unlocks: DLC=on"
void LogStates(const char* prefix) {
    static const char* const kSecs[] = {"Startup", "Unlocks"};
    for (const char* sec : kSecs) {
        char line[768];
        int len = snprintf(line, sizeof(line), "%s%s:", prefix, sec);
        for (const Feature& f : g_f) {
            if (strcmp(f.sec, sec) || len >= (int)sizeof(line)) continue;
            char buf[48];
            const char* s = StateText(f, buf, sizeof(buf));
            if (&f == &g_f[kPadFeature] && f.state == kOurs) s = g_padMode == 2 ? "All" : "XInput";
            if (&f == &g_f[kPadFeature] && f.state == kReady) s = "Game";
            len += snprintf(line + len, sizeof(line) - len, " %s=%s", f.key, s);
        }
        SystemLog("%s", line);
    }
}

// A known exe build at 0x400000 (retail 1.04 or Ubisoft Connect 2015).
bool KnownExe() {
    return reinterpret_cast<DWORD>(GetModuleHandleA(nullptr)) == 0x400000 && scc::GameBuild() != scc::BUILD_UNKNOWN;
}

// Ubisoft Connect 2015: every site, anchor and game address moves to that build's value; a site that
// build doesn't have (kNoSite) leaves the feature's list. Retail keeps the table as it is.
void UseUbiAddresses() {
    for (Feature& f : g_f) {
        int n = 0;
        for (int i = 0; i < f.n; ++i) {
            Patch p = f.p[i];
            if (p.ubiVa == kNoSite) continue;
            p.va = p.ubiVa;
            p.anchorVa = p.ubiAnchorVa;
            f.p[n++] = p;
        }
        f.n = n;
    }
    VT_PreGameMgr = 0x011AD08C;
    FN_Command = 0x00D7BF9F;
    FN_Update = 0x00D79A24;
    VT_3DMgr = 0x011AE974;
    FN_3DCommand = 0x00D80B79;
    FN_3DUpdate = 0x00D81811;
    g_pressRet = 0xD7F469;
    g_padX360 = 0x412CD3;
    g_padNext = 0x412CCA;
}

}  // namespace

namespace startup {

// Fusion Fix skips the intro and Press Start itself ([GENERAL] SkipIntro, older builds [MAIN];
// default on). True when it does, or when its INI can't be read.
bool FusionSkipsIntro() {
    char p[MAX_PATH];
    if (!scc::FusionFixAsi(p, sizeof(p))) return true;
    char* dot = strrchr(p, '.');
    if (!dot) return true;
    strcpy_s(dot, p + sizeof(p) - dot, ".ini");
    static const char* const kSecs[] = {"GENERAL", "MAIN"};
    for (const char* sec : kSecs) {
        int v = GetPrivateProfileIntA(sec, "SkipIntro", -1, p);
        if (v != -1) return v != 0;
    }
    return true;
}

void Install(const char* ini) {
    strncpy_s(g_ini, ini, _TRUNCATE);
    int want[kFeatures];
    g_padMode = ReadWants(want);
    for (int i = 0; i < kFeatures; ++i) g_f[i].want = want[i];
    const char* aside = nullptr;
    if (!KnownExe()) aside = "unknown game build";
    else if (scc::GameBuild() == scc::BUILD_UBI2015) UseUbiAddresses();
    static char allOther[48], lanOther[48];
    if (!aside)
        if (const char* o = scc::DoneByOther(scc::Job::SystemFixes)) {
            snprintf(allOther, sizeof(allOther), "left to %s", o);
            aside = allOther;
        }
    const char* lan = aside ? nullptr : scc::DoneByOther(scc::Job::LanSystemFixes);
    if (lan) snprintf(lanOther, sizeof(lanOther), "left to %s", lan);
    // SkipIntro / SkipPressStart (features 0 and 1) are ours when Fusion Fix has them off.
    bool fusionAside = aside == allOther && strcmp(allOther, "left to Fusion Fix") == 0;
    bool startupOurs = fusionAside && !FusionSkipsIntro();
    // A LAN fix that skips the intro too still gets SkipIntro (scc-lan-fix; Fusion Fix has it off).
    static char lanReal[48];
    if (startupOurs) {
        const char* l = scc::DoneByOther(scc::Job::LanSystemFixes);
        if (l && strcmp(l, "Fusion Fix") != 0) snprintf(lanReal, sizeof(lanReal), "left to %s", l);
        SystemLog("Fusion Fix has SkipIntro off: SkipIntro and SkipPressStart are done here");
    }
    for (Feature& f : g_f) {
        bool startup = &f == &g_f[0] || &f == &g_f[kPressFeature];
        if (startupOurs && startup) {
            if (f.lanFix && lanReal[0]) {
                f.state = kAside;
                f.aside = lanReal;
                continue;
            }
        } else if (aside || (lan && f.lanFix)) {
            f.state = kAside;
            f.aside = aside ? aside : lanOther;
            continue;
        }
        Check(f);
        if (&f == &g_f[kPressFeature] && f.want && f.state == kReady && !WrapUpdates()) {
            f.state = kMismatch;
            f.bad = VT_PreGameMgr + SLOT_Update;
        }
        if (f.want) Apply(f);  // start-up keys are never switched off again
    }
}

void Report() {
    SystemLog("Game build: %s", scc::BuildName(scc::GameBuild()));
    if (g_f[kPressFeature].state == kAside)  // only a whole-exe reason sets aside a non-lanFix feature
        SystemLog("Startup, Unlocks: %s; game patches skipped", g_f[kPressFeature].aside);
    else
        LogStates("");  // also when only SkipIntro / SkipPressStart are ours next to Fusion Fix
    if (g_f[kPressFeature].state == kOurs && g_hook3D < 0)
        SystemLog("Startup: SkipPressStart: FlashMenu3DManager update (vtable %08lX +0x34) differs; not hooked, "
                  "the front end may still show Press Start",
                  VT_3DMgr);
}

void Reload() {
    int want[kFeatures];
    ReadWants(want);  // the pad mode is start-up only: g_padMode stays as it is
    for (int i = 0; i < kFeatures; ++i) {
        Feature& f = g_f[i];
        if (!f.live) continue;  // start-up only: the running game keeps what it started with
        // The DLC map list is read once (done flag set at 0x85654D): switching DLC off needs a restart.
        if (i == kDlcFeature && f.state == kOurs && !want[i]) {
            SystemLog("Unlocks: DLC=0 applies from the next start (the DLC maps stay loaded)");
            continue;
        }
        f.want = want[i];
        Apply(f);
    }
    LogStates("Reloaded ");
}

}  // namespace startup
