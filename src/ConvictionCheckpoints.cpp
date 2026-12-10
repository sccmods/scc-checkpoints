// ConvictionCheckpoints - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe:
// retail 1.04 and the Ubisoft Connect 2015 build; any other build is left alone).
//
// Checkpoint anywhere, then respawn back and forward through every checkpoint of the current level, in
// every mode (story, co-op story, Hunter, Last Stand, Infiltration, Face-Off).
//
//   Save key     take a checkpoint where you stand (the game's own checkpoint save: the whole world)
//   Back key     respawn at the checkpoint before the current one
//   Forward key  respawn at the checkpoint after the current one
//   Reload key   respawn at the current checkpoint
//   Toggle key   cheat on/off: Forward past the last checkpoint jumps to one you have not reached
//
// The level's own checkpoints (level start, story checkpoints) go into the same list as yours, in the
// order they were taken. Dying or the menu's "restart checkpoint" reloads the checkpoint you last
// respawned at or saved.
//
// How the game does it (see notes\checkpoints.md; retail 1.04 addresses, the Ubisoft Connect ones are in
// the tables below):
//   * UGameEngine (vtable 0x10B7FEC) keeps checkpoints in memory as FCheckpointMemWriter objects
//     (0x4C bytes; TArray<BYTE> data at +0x3C, count at +0x40): +0x298 the level baseline taken at map
//     load, +0x29C the level's initial checkpoint, +0x2A0 the last checkpoint. Each checkpoint is a delta
//     against the baseline.
//   * SaveCheckpoint 0x79B87C (thiscall engine, saveId, spawnInfo*, 0; ret 0xC) serialises the world,
//     stores a copy in +0x2A0 (and in +0x29C the first time), writes it to the profile and shows the
//     checkpoint icon. Callers: hard checkpoints 0x55E1B5 / 0x560C63, console SAVECHECKPOINT 0x79C44E,
//     level start 0x79F0AF.
//   * Engine flag +0x1FC bit 0x80000 makes the next engine Tick load +0x2A0 (bit 0x40000: +0x29C); the
//     Tick (vtable +0x5C, 0x79F0D9) does it through vfunc +0x24C (0x7A2016: baseline, then the delta).
//   * Offline, RequestLoadLastCheckpoint (vfunc +0x258, 0x7974DD) sets that bit. In a networked session
//     ([0x142DFC4] != 0, SyncSim lockstep) it sends sync event 0x0D instead; sync events are run on every
//     machine at the same simulation step by the dispatcher 0x7CA734 (called from 0x7CAD7D).
//
// The mod copies every checkpoint the engine takes into its own list. A respawn puts a fresh copy of the
// chosen one into +0x2A0 and asks for the "load last checkpoint" the game already has. In co-op it sends
// its own sync event (id 0x43, ignored by unmodded games), and the save/respawn runs on both machines at
// the same step, so both simulations stay identical (both players need the mod). A respawn names its
// checkpoint by id, kind and number (not by list position), so a list shifted on one PC still picks the
// same one, and a checkpoint one PC lacks is refused (and logged as an error).
//
// Unvisited-checkpoint cheat ([Cheats] Unvisited / the Toggle key): Forward at the end of the list
//   * co-op maps (match manager gate list mm+0x3AC/+0x3B0): the gate (AECoopGateBBLVolume, vtable
//     0xFF65D4) from the current black box to the next higher one is switched the way a player walking
//     through it does (gate+0x3B0 = target side, then the gate's own switch 0x55E00E: match manager
//     OnGateSwitched, area transition, and its checkpoint at the gate's spawn targets +0x3D8/+0x3DC);
//   * otherwise the nearest AESaveTriggerVolume (vtable 0xFF99BC; SaveID +0x488, spawn targets
//     +0x48C/+0x490) whose SaveID is not in the level's used list (ULevel+0x418) is taken.
//   Then the new checkpoint is respawned at. Level scripts are not advanced (objectives, cutscenes).
//
// Every address is checked against its expected bytes first; on any mismatch (or an unknown game build)
// nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <share.h>
#include <initializer_list>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_pid;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ParseKey;
using scc::GameIsForeground;
using scc::CheckBytes;
using scc::PatchSlot;

#pragma intrinsic(_ReturnAddress)

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR): scc::VA(retail 1.04, Ubisoft
// Connect 2015), 0 on any other build (Install refuses it).
// ---------------------------------------------------------------------------------------------
const DWORD VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
constexpr DWORD SLOT_Tick = 0x5C;                  // void __thiscall(engine, float dt), ret 4
const DWORD FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);
constexpr DWORD SLOT_LocalController = 0x128;      // APlayerController* __thiscall(engine)
const DWORD FN_LocalController = scc::VA(0x00796F8A, 0x00797210);
constexpr DWORD SLOT_RequestLoadLast = 0x258;      // void __thiscall(engine)
const DWORD FN_RequestLoadLast = scc::VA(0x007974DD, 0x00797763);

const DWORD FN_SaveCheckpoint = scc::VA(0x0079B87C, 0x0079BD97);    // int __thiscall(engine, int saveId, SpawnInfo*, int), ret 0xC
const DWORD FN_CanCheckpoint = scc::VA(0x007957D2, 0x00795A47);     // int __thiscall(engine)
const DWORD FN_TakeBaseline = scc::VA(0x0079B81F, 0x0079BD3A);      // void __thiscall(engine)   (map load)
const DWORD FN_ClearCheckpoints = scc::VA(0x00795759, 0x0079599B);  // void __thiscall(engine)
const DWORD FN_WriterCopy = scc::VA(0x007989E1, 0x00798F21);        // FCheckpointMemWriter* __thiscall(mem, const writer& src), ret 4
const DWORD FN_GameNew = scc::VA(0x0040C477, 0x0040CB3A);           // void* __cdecl(size_t)
const DWORD FN_SendSyncEvent = scc::VA(0x007D16A8, 0x007D1A78);     // void __thiscall(controller, int id, SyncBuf*), ret 8
const DWORD FN_SyncDispatch = scc::VA(0x007CA734, 0x007CAADD);      // void __thiscall(this, int id, SyncBuf*), ret 8
const DWORD FN_GetEngine = scc::VA(0x00792C63, 0x00792ECC);         // UGameEngine* __cdecl()

const DWORD G_NetSession = scc::VA(0x0142DFC4, 0x0142F084);  // != 0: networked (sync events instead of local flags)

// Unvisited-checkpoint cheat
const DWORD G_MatchManager = scc::VA(0x0141E8FC, 0x0141F9BC);       // AEMatchManager*
const DWORD FN_CurrentBB = scc::VA(0x00550A93, 0x005511D7);         // int __cdecl()   current black box id
const DWORD FN_GateSwitch = scc::VA(0x0055E00E, 0x0055E6DA);        // void __thiscall(gate)   a player passed the gate
const DWORD FN_IdListHas = scc::VA(0x004C9EE6, 0x0047296D);         // int __thiscall(TArray<int>*, const int*), ret 4
const DWORD FN_IdListAdd = scc::VA(0x0087D941, 0x007F9EE3);         // void __thiscall(TArray<int>*, const int*), ret 4
const DWORD VT_CoopGate = scc::VA(0x00FF65D4, 0x00FF660C);          // AECoopGateBBLVolume
const DWORD VT_SaveTrigger = scc::VA(0x00FF99BC, 0x00FF99F4);       // AESaveTriggerVolume
const DWORD FN_GateTouch = scc::VA(0x0055E3BA, 0x0055EA86);         // AECoopGateBBLVolume vtable +0x42C
const DWORD FN_TriggerTouch = scc::VA(0x00560B1C, 0x00561179);      // AESaveTriggerVolume vtable +0x498
// AEMatchManager and its five game-mode subclasses (CoopStory, FaceOff, Hunter, PureStealth, LastStand)
constexpr DWORD kMatchManagerVtsRetail[] = {0x00FF1D64, 0x00FF22F4, 0x00FF2884, 0x00FF2E74, 0x00FF3414, 0x00FF39B4};
constexpr DWORD kMatchManagerVtsUbi[] = {0x00FF1D9C, 0x00FF232C, 0x00FF28BC, 0x00FF2EAC, 0x00FF344C, 0x00FF39EC};

struct CallSite {
    DWORD va;
    DWORD target;
    const char* what;
};
const CallSite kSaveSites[] = {
    {scc::VA(0x0055E1B5, 0x0055E881), FN_SaveCheckpoint, "hard checkpoint"},
    {scc::VA(0x00560C63, 0x005612C0), FN_SaveCheckpoint, "checkpoint (script)"},
    {scc::VA(0x0079C44E, 0x0079C976), FN_SaveCheckpoint, "console SAVECHECKPOINT"},
    {scc::VA(0x0079F0AF, 0x0079F5D7), FN_SaveCheckpoint, "level start"},
};
const CallSite kBaselineSite = {scc::VA(0x007A1A6A, 0x007A1F92), FN_TakeBaseline, "map load baseline"};
const CallSite kClearSite = {scc::VA(0x0079CF62, 0x0079D48A), FN_ClearCheckpoints, "clear checkpoints"};
const CallSite kDispatchSite = {scc::VA(0x007CAD7D, 0x007CB0F1), FN_SyncDispatch, "sync event dispatch"};

// Engine fields
constexpr DWORD ENG_Client = 0x44;
constexpr DWORD ENG_Level = 0x19C;
constexpr DWORD ENG_Flags = 0x1FC;
constexpr DWORD ENG_Initial = 0x29C;
constexpr DWORD ENG_Last = 0x2A0;
constexpr DWORD ENG_SaveId = 0x2A4;
constexpr DWORD FLAG_LoadInitial = 0x40000;
constexpr DWORD FLAG_LoadLast = 0x80000;
constexpr DWORD FLAG_FromDisk = 0x100000;  // a checkpoint read from the profile waits for the map load

constexpr DWORD WR_Data = 0x3C;
constexpr DWORD WR_Count = 0x40;
constexpr DWORD WR_Size = 0x4C;

// hex: the retail 1.04 bytes; ubiHex: the Ubisoft Connect bytes where they differ (rel32 / absolute
// operands), null = the same bytes.
struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
    const char* ubiHex;
};
const char* SigHex(const Sig& s) {
    return scc::UbiLayout() && s.ubiHex ? s.ubiHex : s.hex;
}
const Sig kSigs[] = {
    // Ubisoft Connect: the prologue is laid out differently (saveId != 0 also sets a byte flag first,
    // then the same CanCheckpoint gate, serialise, +0x29C / +0x2A0 copies and ret 0xC).
    {FN_SaveCheckpoint, "56 8B F1 E8 4E 9F FF FF 85 C0 0F 84 CD 00 00 00", "UGameEngine::SaveCheckpoint",
     "56 57 33 FF 39 7C 24 0C 8B F1 74 07 C6 05 74 A7 42 01 01 E8 98 9C FF FF 85 C0 0F 84 C9 00 00 00"},
    {scc::VA(0x0079B91F, 0x0079BE47), "FF B6 A4 02 00 00 8B CE 50 89 86 A0 02 00 00", "SaveCheckpoint: store +0x2A0"},
    {FN_CanCheckpoint, "83 3D 7C 21 3A 01 00 75 17 83 3D 4C 23 3A 01 00", "CanCheckpoint",
     "83 3D 3C 32 3A 01 00 75 17 83 3D 08 34 3A 01 00"},
    {FN_WriterCopy, "53 56 57 8B F9 E8 12 DA C7 FF 8B 5C 24 10 33 C0", "FCheckpointMemWriter copy",
     "53 56 57 8B F9 E8 AD E0 C7 FF 8B 5C 24 10 33 C0"},
    {FN_GameNew, "E8 E4 6B 03 00 85 C0 74 07", "operator new", "E8 E4 6D 03 00 85 C0 74 07"},
    {FN_SendSyncEvent, "83 3D C4 DF 42 01 00 74 0F 8B 89 30 04 00 00 85", "send sync event",
     "83 3D 84 F0 42 01 00 74 0F 8B 89 30 04 00 00 85"},
    {FN_SyncDispatch, "55 8D AC 24 68 FC FF FF 81 EC 18 04 00 00", "sync event dispatcher"},
    {scc::VA(0x007CA75C, 0x007CAB05), "48 83 F8 12", "dispatcher: ids 1..0x13"},
    {FN_RequestLoadLast, "55 8B EC 81 EC 0C 04 00 00 A1 7C 82 34 01 33 C5", "RequestLoadLastCheckpoint",
     "55 8B EC 81 EC 0C 04 00 00 A1 1C 93 34 01 33 C5"},
    {scc::VA(0x00797588, 0x0079780E), "81 8E FC 01 00 00 00 00 08 00", "RequestLoadLastCheckpoint: flag"},
    {scc::VA(0x0079F7DD, 0x0079FD05), "8B 86 FC 01 00 00 A9 00 00 04 00", "Tick: load-initial test"},
    {scc::VA(0x0079F879, 0x0079FDA1), "A9 00 00 08 00", "Tick: load-last test"},
    {FN_TakeBaseline, "55 8B EC 83 EC 30 57 8B F9 E8 A5 9F FF FF 85 C0", "TakeBaseline",
     "55 8B EC 83 EC 30 57 8B F9 E8 FF 9C FF FF 85 C0"},
    {FN_ClearCheckpoints, "56 8B F1 57 8D BE 98 02 00 00 8B 0F 85 C9 74 09", "ClearCheckpoints"},
    {FN_LocalController, "8B 81 9C 01 00 00 56 33 F6 3B C6 75", "GetLocalController"},
    {FN_GetEngine, "83 3D 78 21 3A 01 00 75 09 A1 70 23", "GetEngine", "83 3D 38 32 3A 01 00 75 09 A1 2C 34"},
};
// Only the cheat depends on these; a mismatch turns the cheat off and leaves the rest working.
const Sig kCheatSigs[] = {
    {FN_GateSwitch, "55 8D 6C 24 88 81 EC 90 00 00 00 53 56 8B D9", "coop gate switch"},
    {FN_IdListHas, "8B 41 04 56 33 F6 85 C0 7E 14 8B 54 24 08 8B 12", "id list contains"},
    {FN_IdListAdd, "56 6A 04 6A 01 8B F1 E8", "id list add"},
    {FN_CurrentBB, "E8 CB 21 24 00 85 C0 74 0F E8 C2 21 24 00 8B 10", "current black box",
     "E8 F0 1C 24 00 85 C0 74 0F E8 E7 1C 24 00 8B 10"},
    {scc::VA(0x00560B4F, 0x005611AC), "8B B3 34 01 00 00 57 8D BE 18 04 00 00", "save trigger: level used-id list +0x418"},
    {scc::VA(0x0055DEBB, 0x0055E587), "8B 81 A8 03 00 00 85 C0 8B 54 24 04 74 2C 39 90 88 04 00 00",
     "gate sides +0x3A8, hold id +0x488"},
};

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
struct Config {
    int keySave = VK_F5;
    int keyBack = VK_NEXT;      // Page Down
    int keyForward = VK_PRIOR;  // Page Up
    int keyReload = VK_INSERT;
    int modifier = 0;           // optional key that must be held with the others
    int maxCheckpoints = 32;
    bool requireAlive = true;
    bool coop = true;
    bool beep = true;
    bool log = true;
    int keyToggle = VK_END;     // cheat: allow checkpoints you did not reach
    bool unvisited = false;
};
Config g_cfg;
char g_dir[MAX_PATH];

void LoadConfig() {
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof(ini), "%s\\ConvictionCheckpoints.ini", g_dir);
    auto key = [&](const char* name, const char* def) {
        GetPrivateProfileStringA("Keys", name, def, buf, sizeof(buf), ini);
        return ParseKey(buf);
    };
    g_cfg.keySave = key("Save", "F5");
    g_cfg.keyBack = key("Back", "PageDown");
    g_cfg.keyForward = key("Forward", "PageUp");
    g_cfg.keyReload = key("Reload", "Insert");
    g_cfg.modifier = key("Modifier", "None");
    g_cfg.keyToggle = key("ToggleUnvisited", "End");
    g_cfg.unvisited = GetPrivateProfileIntA("Cheats", "Unvisited", 0, ini) != 0;
    g_cfg.maxCheckpoints = GetPrivateProfileIntA("Checkpoints", "MaxCheckpoints", 32, ini);
    if (g_cfg.maxCheckpoints < 2) g_cfg.maxCheckpoints = 2;
    if (g_cfg.maxCheckpoints > 256) g_cfg.maxCheckpoints = 256;
    g_cfg.requireAlive = GetPrivateProfileIntA("Checkpoints", "RequireAlive", 1, ini) != 0;
    g_cfg.coop = GetPrivateProfileIntA("Checkpoints", "Coop", 1, ini) != 0;
    g_cfg.beep = GetPrivateProfileIntA("Checkpoints", "Beep", 1, ini) != 0;
    g_cfg.log = GetPrivateProfileIntA("Checkpoints", "Log", 1, ini) != 0;
}

inline DWORD& U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }

// ---------------------------------------------------------------------------------------------
// Game function types
// ---------------------------------------------------------------------------------------------
using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
using SaveFn = int(__fastcall*)(BYTE* eng, void*, int saveId, void* spawn, int baseline);
using VoidFn = void(__fastcall*)(BYTE* eng, void*);
using IntFn = int(__fastcall*)(BYTE* eng, void*);
using PtrFn = BYTE*(__fastcall*)(BYTE* eng, void*);
using WriterCopyFn = BYTE*(__fastcall*)(BYTE* mem, void*, const BYTE* src);
using GameNewFn = void*(__cdecl*)(size_t);
using SendFn = void(__fastcall*)(BYTE* pc, void*, int id, void* buf);
using DispatchFn = void(__fastcall*)(BYTE* self, void*, int id, BYTE* buf);
using DtorFn = void(__fastcall*)(BYTE* obj, void*, int flags);

TickFn g_origTick = reinterpret_cast<TickFn>(FN_Tick);

// ---------------------------------------------------------------------------------------------
// The checkpoint list (game thread only)
// ---------------------------------------------------------------------------------------------
enum Kind : BYTE { K_Start, K_Story, K_Script, K_Console, K_Manual, K_Loaded, K_Cheat };
const char* KindName(BYTE k) {
    switch (k) {
    case K_Start: return "level start";
    case K_Story: return "area gate checkpoint";
    case K_Script: return "script checkpoint";
    case K_Console: return "console";
    case K_Manual: return "yours";
    case K_Cheat: return "unvisited (cheat)";
    default: return "loaded save";
    }
}

struct Entry {
    BYTE* data;
    DWORD size;
    int saveId;
    BYTE kind;
};
Entry g_list[256];
int g_count = 0;
int g_cursor = -1;          // the checkpoint in +0x2A0 (the one a death reloads)
bool g_replaceNext = false; // the next game checkpoint right after a respawn may be the same one again
bool g_seedFromDisk = false; // the map was loaded from a saved game: its checkpoint is the first entry

void ClearList(const char* why) {
    if (g_count) Log("Checkpoint list cleared (%s), %d dropped", why, g_count);
    for (int i = 0; i < g_count; ++i) free(g_list[i].data);
    g_count = 0;
    g_cursor = -1;
    g_replaceNext = false;
}

void DropEntry(int i) {
    free(g_list[i].data);
    memmove(&g_list[i], &g_list[i + 1], sizeof(Entry) * (size_t)(g_count - i - 1));
    --g_count;
    if (g_cursor > i) --g_cursor;
    else if (g_cursor == i) g_cursor = -1;
}

int g_captures = 0;  // bumped on every checkpoint copied into the list

// Copy the engine's +0x2A0 into the list.
void Capture(BYTE* eng, int saveId, BYTE kind) {
    ++g_captures;
    BYTE* w = PTR(eng, ENG_Last);
    if (!w) return;
    DWORD n = U32(w, WR_Count);
    const void* src = reinterpret_cast<const void*>(U32(w, WR_Data));
    if (!n || !src) return;
    BYTE* copy = static_cast<BYTE*>(malloc(n));
    if (!copy) {
        Log("Out of memory copying a %lu byte checkpoint", n);
        return;
    }
    memcpy(copy, src, n);

    if (g_replaceNext && kind != K_Manual && g_cursor >= 0 && g_cursor < g_count &&
        g_list[g_cursor].saveId == saveId) {
        // The game took its checkpoint again just after the respawn: keep the list as it was.
        Entry& e = g_list[g_cursor];
        free(e.data);
        e.data = copy;
        e.size = n;
        g_replaceNext = false;
        Log("Checkpoint %d/%d refreshed (%s, id %d, %lu bytes)", g_cursor + 1, g_count, KindName(e.kind), saveId, n);
        return;
    }
    g_replaceNext = false;

    if (g_count >= g_cfg.maxCheckpoints) DropEntry(g_count > 1 ? 1 : 0);  // keep the level start
    Entry& e = g_list[g_count++];
    e.data = copy;
    e.size = n;
    e.saveId = saveId;
    e.kind = kind;
    g_cursor = g_count - 1;
    Log("Checkpoint %d/%d saved (%s, id %d, %lu bytes)", g_cursor + 1, g_count, KindName(kind), saveId, n);
}

// ---------------------------------------------------------------------------------------------
// Engine access
// ---------------------------------------------------------------------------------------------
bool CanCheckpoint(BYTE* eng) {
    __try {
        return PTR(eng, ENG_Level) && reinterpret_cast<IntFn>(FN_CanCheckpoint)(eng, nullptr) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Networked() {
    __try {
        return *reinterpret_cast<volatile DWORD*>(G_NetSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

BYTE* LocalController(BYTE* eng) {
    __try {
        return reinterpret_cast<PtrFn>(FN_LocalController)(eng, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// [[pawn+0x668]+0x50] is the health float (the Cheat Engine table's "Bulletproof" entry).
bool PawnAlive(BYTE* pawn) {
    __try {
        if (!pawn) return false;
        BYTE* h = PTR(pawn, 0x668);
        if (!h) return true;
        return *reinterpret_cast<float*>(h + 0x50) > 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// The players' spawn points, built as the level-start checkpoint does (0x79EFAB): GameInfo's
// controller list order, so every machine in co-op builds the same one.
struct SpawnInfo {
    float loc1[3];
    int rot1[3];
    float loc2[3];
    int rot2[3];
};

bool BuildSpawn(BYTE* eng, SpawnInfo& s) {
    memset(&s, 0, sizeof(s));
    __try {
        BYTE* level = PTR(eng, ENG_Level);
        BYTE* actors = level ? PTR(level, 0x28) : nullptr;
        BYTE* levelInfo = actors ? PTR(actors, 0) : nullptr;
        BYTE* gi = levelInfo ? PTR(levelInfo, 0x7FC) : nullptr;
        if (!gi) return false;
        BYTE** ctrls = reinterpret_cast<BYTE**>(U32(gi, 0x3C0));
        int n = (int)U32(gi, 0x3C4);
        if (!ctrls || n < 1 || !ctrls[0]) return false;
        BYTE* p1 = PTR(ctrls[0], 0x388);
        if (!p1) return false;
        memcpy(s.loc1, p1 + 0x94, 12);
        memcpy(s.rot1, p1 + 0xA0, 12);
        BYTE* p2 = (n >= 2 && ctrls[1]) ? PTR(ctrls[1], 0x388) : nullptr;
        if (p2) {
            memcpy(s.loc2, p2 + 0x94, 12);
            memcpy(s.rot2, p2 + 0xA0, 12);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DoSave(BYTE* eng) {
    if (!CanCheckpoint(eng)) {
        Log("Save: checkpoints are not available right now (menu or loading)");
        return false;
    }
    if (U32(eng, ENG_Flags) & (FLAG_FromDisk | FLAG_LoadLast | FLAG_LoadInitial)) {
        Log("Save: a checkpoint load is pending; try again in a moment");
        return false;
    }
    SpawnInfo s;
    if (!BuildSpawn(eng, s)) {
        Log("Save: no player pawn");
        return false;
    }
    int id = (int)U32(eng, ENG_SaveId);
    if (id < 0) id = 0;  // keep the level's checkpoint id, so the profile's progress is unchanged
    int r = 0;
    __try {
        r = reinterpret_cast<SaveFn>(FN_SaveCheckpoint)(eng, nullptr, id, &s, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Save: exception in the game's checkpoint save");
        return false;
    }
    if (!r) {
        Log("Save: the game refused the checkpoint");
        return false;
    }
    __try {
        Capture(eng, id, K_Manual);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Save: exception copying the checkpoint");
        return false;
    }
    return true;
}

// Put a fresh copy of entry idx into +0x2A0.
bool InstallEntry(BYTE* eng, int idx) {
    const Entry& e = g_list[idx];
    BYTE src[WR_Size] = {};
    *reinterpret_cast<const void**>(src + WR_Data) = e.data;
    *reinterpret_cast<DWORD*>(src + WR_Count) = e.size;
    BYTE* mem = static_cast<BYTE*>(reinterpret_cast<GameNewFn>(FN_GameNew)(WR_Size));
    if (!mem) return false;
    BYTE* w = reinterpret_cast<WriterCopyFn>(FN_WriterCopy)(mem, nullptr, src);
    if (!w || U32(w, WR_Count) != e.size) {
        Log("Respawn: copying the checkpoint failed");
        if (w) reinterpret_cast<DtorFn>(U32(PTR(w, 0), 0))(w, nullptr, 1);  // destroy and free the short copy
        return false;
    }
    BYTE* old = PTR(eng, ENG_Last);
    U32(eng, ENG_Last) = reinterpret_cast<DWORD>(w);
    if (old) {
        BYTE* vt = PTR(old, 0);
        reinterpret_cast<DtorFn>(U32(vt, 0))(old, nullptr, 1);
    }
    return true;
}

// local: offline (ask the engine the vanilla way); otherwise we are inside the synced event.
bool DoRespawn(BYTE* eng, int idx, bool local) {
    if (idx < 0 || idx >= g_count) {
        Log("Respawn: there is no checkpoint %d (%d in the list)", idx + 1, g_count);
        return false;
    }
    if (!CanCheckpoint(eng)) {
        Log("Respawn: checkpoints are not available right now (menu or loading)");
        return false;
    }
    if (U32(eng, ENG_Flags) & FLAG_FromDisk) {
        Log("Respawn: the level is still loading a saved game");
        return false;
    }
    bool ok = false;
    __try {
        ok = InstallEntry(eng, idx);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Respawn: exception while installing checkpoint %d", idx + 1);
        ok = false;
    }
    if (!ok) return false;
    int from = g_cursor;
    g_cursor = idx;
    g_replaceNext = true;
    if (local) {
        DWORD before = U32(eng, ENG_Flags);
        __try {
            BYTE* vt = PTR(eng, 0);
            reinterpret_cast<VoidFn>(U32(vt, SLOT_RequestLoadLast))(eng, nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (!(U32(eng, ENG_Flags) & FLAG_LoadLast) && !(before & FLAG_LoadLast)) {
            Log("Respawn: the engine did not accept the load request; it will be used on the next death/restart");
            return false;
        }
    } else {
        U32(eng, ENG_Flags) |= FLAG_LoadLast;  // what the co-op death path 0x5639A5 does
    }
    Log("Respawn at checkpoint %d/%d (%s, id %d), was %d", idx + 1, g_count, KindName(g_list[idx].kind),
        g_list[idx].saveId, from + 1);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Cheat: jump to a checkpoint you have not reached
// ---------------------------------------------------------------------------------------------
bool g_cheatOk = false;    // its signatures matched
bool g_unvisited = false;  // on/off (INI default, Toggle key)

using GateSwitchFn = void(__fastcall*)(BYTE* gate, void*);
using IdListFn = int(__fastcall*)(BYTE* list, void*, const int* id);
using CurBBFn = int(__cdecl*)();

void FillSpawn(SpawnInfo& s, BYTE* t1, BYTE* t2) {
    memset(&s, 0, sizeof(s));
    memcpy(s.loc1, t1 + 0x94, 12);
    memcpy(s.rot1, t1 + 0xA0, 12);
    memcpy(s.loc2, t2 + 0x94, 12);
    memcpy(s.rot2, t2 + 0xA0, 12);
}

// Save a checkpoint at spawn s (not through a level trigger) and add it to the list.
bool SaveAt(BYTE* eng, int saveId, SpawnInfo& s) {
    int r = 0;
    __try {
        r = reinterpret_cast<SaveFn>(FN_SaveCheckpoint)(eng, nullptr, saveId, &s, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  exception in the game's checkpoint save");
        return false;
    }
    if (!r) {
        Log("  the game refused the checkpoint");
        return false;
    }
    g_replaceNext = false;
    Capture(eng, saveId, K_Cheat);
    return true;
}

bool IsMatchManager(BYTE* mm) {
    DWORD vt = U32(mm, 0);
    const DWORD* vts = scc::UbiLayout() ? kMatchManagerVtsUbi : kMatchManagerVtsRetail;
    for (int i = 0; i < 6; ++i)
        if (vt == (scc::GameBuild() == scc::BUILD_STEAM ? scc::VA(0, vts[i]) : vts[i])) return true;
    return false;
}

// Co-op maps: the gate from the current black box into the next higher one.
bool NextGate(BYTE*& gate, BYTE*& hold, int& from, int& to) {
    gate = hold = nullptr;
    BYTE* mm = *reinterpret_cast<BYTE**>(G_MatchManager);
    if (!mm || !IsMatchManager(mm)) return false;
    BYTE** gates = reinterpret_cast<BYTE**>(U32(mm, 0x3AC));
    int n = (int)U32(mm, 0x3B0);
    if (!gates || n <= 0 || n > 256) return false;
    int cur = reinterpret_cast<CurBBFn>(FN_CurrentBB)();
    from = cur;
    int best = INT_MAX;
    for (int i = 0; i < n; ++i) {
        BYTE* g = gates[i];
        if (!g || U32(g, 0) != VT_CoopGate) continue;
        BYTE* a = PTR(g, 0x3A8);
        BYTE* b = PTR(g, 0x3AC);
        if (!a || !b) continue;
        int ia = (int)U32(a, 0x488), ib = (int)U32(b, 0x488);
        BYTE* tgt = nullptr;
        int id = 0;
        if (ia == cur && ib > cur) tgt = b, id = ib;
        else if (ib == cur && ia > cur) tgt = a, id = ia;
        if (tgt && id < best) {
            best = id;
            gate = g;
            hold = tgt;
        }
    }
    to = best;
    return gate != nullptr;
}

bool JumpGate(BYTE* eng, BYTE* gate, BYTE* hold, int from, int to) {
    Log("  passing gate %p from area %d to area %d (gate SaveID %d)", gate, from, to, (int)U32(gate, 0x3D4));
    int before = g_captures;
    g_replaceNext = false;
    __try {
        U32(gate, 0x3B0) = reinterpret_cast<DWORD>(hold);  // the side the players go to
        reinterpret_cast<GateSwitchFn>(FN_GateSwitch)(gate, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  exception in the gate switch");
        return false;
    }
    int now = reinterpret_cast<CurBBFn>(FN_CurrentBB)();
    if (now != to) Log("  WARNING: current area is %d after the switch (expected %d)", now, to);
    if (g_captures != before && g_cursor == g_count - 1) {
        Log("  the gate saved its own checkpoint");
        return true;
    }
    // No checkpoint on this gate (or its id was used already): save one at its spawn points.
    BYTE* t1 = PTR(gate, 0x3D8);
    BYTE* t2 = PTR(gate, 0x3DC);
    if (!t1) t1 = hold;
    if (!t2) t2 = t1;
    SpawnInfo s;
    FillSpawn(s, t1, t2);
    int id = (int)U32(eng, ENG_SaveId);
    if (id < 0) id = 0;
    return SaveAt(eng, id, s);
}

// Other levels: the nearest save trigger whose checkpoint was not taken yet (measured from player 1,
// so every machine in co-op picks the same one).
bool JumpTrigger(BYTE* eng) {
    BYTE* level = PTR(eng, ENG_Level);
    if (!level) return false;
    BYTE** actors = reinterpret_cast<BYTE**>(U32(level, 0x28));
    int n = (int)U32(level, 0x2C);
    if (!actors || n <= 0) return false;
    SpawnInfo me;
    if (!BuildSpawn(eng, me)) {
        Log("  no player pawn");
        return false;
    }
    BYTE* used = level + 0x418;
    BYTE* best = nullptr;
    float bestD = 0;
    int candidates = 0;
    for (int i = 0; i < n; ++i) {
        BYTE* a = actors[i];
        if (!a || U32(a, 0) != VT_SaveTrigger) continue;
        int id = (int)U32(a, 0x488);
        if (id == -1) continue;
        if (reinterpret_cast<IdListFn>(FN_IdListHas)(used, nullptr, &id)) continue;
        ++candidates;
        const float* p = reinterpret_cast<const float*>(a + 0x94);
        float dx = p[0] - me.loc1[0], dy = p[1] - me.loc1[1], dz = p[2] - me.loc1[2];
        float d = dx * dx + dy * dy + dz * dz;
        if (!best || d < bestD) best = a, bestD = d;
    }
    Log("  %d save trigger(s) not reached yet", candidates);
    if (!best) return false;
    int id = (int)U32(best, 0x488);
    reinterpret_cast<IdListFn>(FN_IdListAdd)(used, nullptr, &id);  // as the trigger does: it won't fire again
    BYTE* t1 = PTR(best, 0x48C);
    BYTE* t2 = PTR(best, 0x490);
    if (!t1) t1 = best;
    if (!t2) t2 = best;
    SpawnInfo s;
    FillSpawn(s, t1, t2);
    Log("  save trigger %p, SaveID %d", best, id);
    return SaveAt(eng, id, s);
}

// local: offline; otherwise we are inside the synced event (runs on every machine).
bool DoUnvisited(BYTE* eng, bool local) {
    if (!g_cheatOk) {
        Log("  unvisited cheat unavailable (signature mismatch at load)");
        return false;
    }
    if (!CanCheckpoint(eng) || (U32(eng, ENG_Flags) & (FLAG_FromDisk | FLAG_LoadLast | FLAG_LoadInitial))) {
        Log("  unvisited: checkpoints not available or a load is pending");
        return false;
    }
    bool ok = false;
    __try {
        BYTE *gate, *hold;
        int from = -1, to = -1;
        if (NextGate(gate, hold, from, to)) {
            ok = JumpGate(eng, gate, hold, from, to);
        } else {
            Log("  no later area gate (area %d); looking for save triggers", from);
            ok = JumpTrigger(eng);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("  exception looking for an unvisited checkpoint");
        ok = false;
    }
    if (!ok) {
        Log("  no unvisited checkpoint found");
        return false;
    }
    return DoRespawn(eng, g_cursor, local);
}

// ---------------------------------------------------------------------------------------------
// Co-op: our own sync event, run on every machine at the same simulation step
// ---------------------------------------------------------------------------------------------
constexpr int EVT_Checkpoints = 0x43;
constexpr DWORD EVT_Magic = 0x54504B43;  // "CKPT"
enum Action : BYTE { A_Save = 1, A_Respawn = 2, A_Unvisited = 3 };

#pragma pack(push, 1)
struct SyncBuf {
    BYTE data[0x400];
    DWORD size;
    DWORD readPos;
};
struct Payload {
    DWORD magic;
    BYTE action;
    int index;
    int count;
    // Respawn: which entry, by what it is rather than where (the peers' lists can be shifted): its
    // checkpoint id, kind and how many entries with the same id and kind come before it.
    int saveId;
    BYTE kind;
    int ordinal;
};
#pragma pack(pop)

// How many entries before i have the same checkpoint id and kind.
int Ordinal(int i) {
    int n = 0;
    for (int k = 0; k < i; ++k) n += g_list[k].saveId == g_list[i].saveId && g_list[k].kind == g_list[i].kind;
    return n;
}

// The entry with this identity, or -1.
int FindEntry(int saveId, BYTE kind, int ordinal) {
    for (int i = 0, n = 0; i < g_count; ++i)
        if (g_list[i].saveId == saveId && g_list[i].kind == kind && n++ == ordinal) return i;
    return -1;
}

bool SendEvent(BYTE* eng, BYTE action, int index) {
    BYTE* pc = LocalController(eng);
    if (!pc) {
        Log("Co-op: no local player controller");
        return false;
    }
    SyncBuf b;
    memset(&b, 0, sizeof(b));
    Payload p{EVT_Magic, action, index, g_count, -1, 0, 0};
    if (action == A_Respawn && index >= 0 && index < g_count) {
        p.saveId = g_list[index].saveId;
        p.kind = g_list[index].kind;
        p.ordinal = Ordinal(index);
    }
    memcpy(b.data, &p, sizeof(p));
    b.size = sizeof(p);
    __try {
        reinterpret_cast<SendFn>(FN_SendSyncEvent)(pc, nullptr, EVT_Checkpoints, &b);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Co-op: exception sending the sync event");
        return false;
    }
    Log("Co-op: sent %s %d to the session",
        action == A_Save ? "save" : action == A_Respawn ? "respawn" : "unvisited jump", index + 1);
    return true;
}

BYTE* Engine();

void __fastcall Hook_Dispatch(BYTE* self, void* edx, int id, BYTE* raw) {
    // Coop=0 after a reload: behave as if the hook were not installed.
    if ((id & 0xFF) != EVT_Checkpoints || !g_cfg.coop) {
        reinterpret_cast<DispatchFn>(FN_SyncDispatch)(self, edx, id, raw);
        return;
    }
    __try {
        auto b = reinterpret_cast<SyncBuf*>(raw);
        if (b->size > sizeof(b->data) || b->readPos > b->size || b->size - b->readPos < sizeof(Payload)) return;
        Payload p;
        memcpy(&p, b->data + b->readPos, sizeof(p));
        if (p.magic != EVT_Magic) return;
        BYTE* eng = Engine();
        if (!eng) eng = reinterpret_cast<BYTE* (__cdecl*)()>(FN_GetEngine)();
        if (!eng) return;
        if (p.count != g_count)
            Log("Co-op WARNING: the sender has %d checkpoints, this machine %d (were the peers already out of sync?)",
                p.count, g_count);
        bool ok = false;
        if (p.action == A_Save) {
            ok = DoSave(eng);
        } else if (p.action == A_Respawn) {
            // Every machine (the sender too) looks the entry up by identity, not by index, so a shifted
            // list still respawns at the same checkpoint, and a missing one is refused.
            int idx = FindEntry(p.saveId, p.kind, p.ordinal);
            if (idx < 0) {
                Log("Co-op ERROR: respawn refused, this machine has no %s checkpoint id %d #%d (the sender's was "
                    "%d/%d): the peers' checkpoint lists differ",
                    KindName(p.kind), p.saveId, p.ordinal + 1, p.index + 1, p.count);
            } else {
                if (idx != p.index) Log("Co-op: the sender's checkpoint %d is %d here", p.index + 1, idx + 1);
                ok = DoRespawn(eng, idx, false);
            }
        } else if (p.action == A_Unvisited) {
            ok = DoUnvisited(eng, false);
        }
        // Each check above reads game state that both machines share at this step, so both should agree;
        // if this machine refused, the other one probably did not, and the session is likely to desync.
        if (!ok) Log("Co-op ERROR: this machine could not run the synced checkpoint event (action %d); if the "
                     "other machine did, the session is out of sync", p.action);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Co-op: exception handling a checkpoint event");
    }
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
BYTE* g_engine = nullptr;
BYTE* Engine() { return g_engine; }

int __fastcall Hook_Save(BYTE* eng, void* edx, int saveId, void* spawn, int baseline) {
    DWORD ret = reinterpret_cast<DWORD>(_ReturnAddress());
    BYTE kind = K_Console;
    if (ret == kSaveSites[0].va + 5) kind = K_Story;
    else if (ret == kSaveSites[1].va + 5) kind = K_Script;
    else if (ret == kSaveSites[2].va + 5) kind = K_Console;
    else if (ret == kSaveSites[3].va + 5) kind = K_Start;
    bool keep = !(U32(eng, ENG_Flags) & FLAG_FromDisk);
    int r = reinterpret_cast<SaveFn>(FN_SaveCheckpoint)(eng, edx, saveId, spawn, baseline);
    if (r && keep) {
        __try {
            Capture(eng, saveId, kind);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Exception copying a checkpoint");
        }
    }
    return r;
}

void __fastcall Hook_Baseline(BYTE* eng, void* edx) {
    ClearList("new map");
    // Continuing a saved game: the engine loads the profile's checkpoint right after this baseline
    // (0x7A1D22) and makes it the initial and last checkpoint; the first tick adds it to the list.
    g_seedFromDisk = (U32(eng, ENG_Flags) & FLAG_FromDisk) != 0;
    reinterpret_cast<VoidFn>(FN_TakeBaseline)(eng, edx);
}

void __fastcall Hook_Clear(BYTE* eng, void* edx) {
    ClearList("level unloaded");
    reinterpret_cast<VoidFn>(FN_ClearCheckpoints)(eng, edx);
}

// Keys: polled on the game thread, once per engine tick.
bool g_prev[5] = {};

void Fail() {
    if (g_cfg.beep) MessageBeep(MB_ICONHAND);
}

void OnKey(BYTE* eng, int which) {
    static const char* kNames[] = {"Save", "Back", "Forward", "Reload"};
    if (which == 4) {
        g_unvisited = !g_unvisited;
        Log("Unvisited-checkpoint cheat %s%s", g_unvisited ? "ON" : "OFF",
            g_cheatOk ? "" : " (unavailable: signature mismatch)");
        if (g_cfg.beep) MessageBeep(g_unvisited ? MB_ICONASTERISK : MB_OK);
        return;
    }
    Log("%s key (%d checkpoints, current %d)", kNames[which], g_count, g_cursor + 1);
    if (!CanCheckpoint(eng)) {
        Log("  not in a level (menu or loading)");  // no beep: the keys may mean something in the menus
        return;
    }
    bool net = Networked();
    if (net && !g_cfg.coop) {
        Log("  networked session and Coop=0: ignored");
        Fail();
        return;
    }
    if (which == 0) {
        if (g_cfg.requireAlive) {
            BYTE* pc = LocalController(eng);
            BYTE* pawn = nullptr;
            __try {
                pawn = pc ? PTR(pc, 0x388) : nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            if (!PawnAlive(pawn)) {
                Log("  you are dead (RequireAlive=1): not saved");
                Fail();
                return;
            }
        }
        bool ok = net ? SendEvent(eng, A_Save, 0) : DoSave(eng);
        if (!ok) Fail();
        return;
    }
    int target = g_cursor;
    if (which == 1) target = g_cursor - 1;
    else if (which == 2) target = g_cursor + 1;
    if (which == 2 && g_unvisited && g_count > 0 && target >= g_count) {
        Log("  at the last checkpoint: cheat jumps to one not reached yet");
        bool ok = net ? SendEvent(eng, A_Unvisited, 0) : DoUnvisited(eng, true);
        if (!ok) Fail();
        return;
    }
    if (g_count == 0 || target < 0 || target >= g_count) {
        if (which == 3 && g_count == 0 && PTR(eng, ENG_Last) && !net) {
            Log("  no checkpoint in the list yet: asking the game to reload its last one");
            __try {
                BYTE* vt = PTR(eng, 0);
                reinterpret_cast<VoidFn>(U32(vt, SLOT_RequestLoadLast))(eng, nullptr);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            return;
        }
        Log("  no %s checkpoint", which == 1 ? "earlier" : which == 2 ? "later" : "current");
        Fail();
        return;
    }
    bool ok = net ? SendEvent(eng, A_Respawn, target) : DoRespawn(eng, target, true);
    if (!ok) Fail();
}

void PollKeys(BYTE* eng) {
    const int keys[5] = {g_cfg.keySave, g_cfg.keyBack, g_cfg.keyForward, g_cfg.keyReload, g_cfg.keyToggle};
    bool fg = GameIsForeground();
    bool mod = !g_cfg.modifier || (GetAsyncKeyState(g_cfg.modifier) & 0x8000);
    for (int i = 0; i < 5; ++i) {
        bool down = fg && keys[i] && (GetAsyncKeyState(keys[i]) & 0x8000);
        if (down && !g_prev[i] && mod) OnKey(eng, i);
        g_prev[i] = down;
    }
}

bool g_tickSeen = false;

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    g_engine = eng;
    if (!g_tickSeen) {
        g_tickSeen = true;
        Log("Engine tick running (engine %p)", eng);
    }
    bool loadInitial = false;
    __try {
        DWORD f = U32(eng, ENG_Flags);
        loadInitial = (f & FLAG_LoadInitial) != 0;
        // A saved game that was continued: its checkpoint is the first one in the list.
        // Not in a networked session: whether a map came from a saved game is this machine's own state,
        // and an entry only one peer has would make the lists differ (both peers seed, or neither).
        if (g_seedFromDisk && !(f & (FLAG_FromDisk | FLAG_LoadLast | FLAG_LoadInitial)) && CanCheckpoint(eng)) {
            g_seedFromDisk = false;
            if (Networked()) Log("Saved game continued in a networked session: not added to the list");
            else if (g_count == 0 && PTR(eng, ENG_Last)) Capture(eng, (int)U32(eng, ENG_SaveId), K_Loaded);
        }
        PollKeys(eng);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
    // The game's own "load initial checkpoint" (LOADINITIALCHECKPOINT) loads +0x29C, which is the first
    // entry: the level start, or the saved game's checkpoint when the level was continued.
    if (loadInitial && g_count && (g_list[0].kind == K_Start || g_list[0].kind == K_Loaded) &&
        !(U32(eng, ENG_Flags) & FLAG_LoadInitial)) {
        g_cursor = 0;
        Log("Level restarted from its initial checkpoint: current checkpoint is 1/%d", g_count);
    }
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool CallTargetIs(const CallSite& c) {
    __try {
        auto p = reinterpret_cast<const BYTE*>(c.va);
        if (p[0] != 0xE8) return false;
        DWORD tgt = c.va + 5 + *reinterpret_cast<const DWORD*>(p + 1);
        return tgt == c.target;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchCall(const CallSite& c, void* repl) {
    auto p = reinterpret_cast<BYTE*>(c.va);
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<DWORD*>(p + 1) = reinterpret_cast<DWORD>(repl) - (c.va + 5);
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

bool g_installed = false;       // Install() succeeded
bool g_dispatchHooked = false;  // co-op event hook written (only needed with Coop=1)

bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    if (build == scc::BUILD_UNKNOWN) return false;
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(s.va, SigHex(s))) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    for (const CallSite& c : kSaveSites)
        if (!CallTargetIs(c)) {
            Log("Call site %08lX (%s) does not call %08lX", c.va, c.what, c.target);
            ok = false;
        }
    for (const CallSite* c : {&kBaselineSite, &kClearSite, &kDispatchSite})
        if (!CallTargetIs(*c)) {
            Log("Call site %08lX (%s) does not call %08lX", c->va, c->what, c->target);
            ok = false;
        }
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_GameEngine);
    if (vt[SLOT_LocalController / 4] != FN_LocalController || vt[SLOT_RequestLoadLast / 4] != FN_RequestLoadLast) {
        Log("UGameEngine vtable does not match");
        ok = false;
    }
    DWORD tick = vt[SLOT_Tick / 4];
    if (tick != FN_Tick) {
        // Another plugin wrapped the tick: chain to it, but only if it lives outside the exe.
        if (tick >= 0x400000 && tick < 0x1600000) {
            Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
            ok = false;
        } else {
            Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
        }
    }
    if (!ok) return false;
    g_origTick = reinterpret_cast<TickFn>(tick);

    g_cheatOk = true;
    for (const Sig& s : kCheatSigs)
        if (!CheckBytes(s.va, SigHex(s))) {
            Log("Cheat signature mismatch at %08lX (%s): unvisited-checkpoint cheat disabled", s.va, s.what);
            g_cheatOk = false;
        }
    const DWORD* gvt = reinterpret_cast<const DWORD*>(VT_CoopGate);
    const DWORD* tvt = reinterpret_cast<const DWORD*>(VT_SaveTrigger);
    if (gvt[0x42C / 4] != FN_GateTouch || tvt[0x498 / 4] != FN_TriggerTouch) {
        Log("Gate / save trigger vtables do not match: unvisited-checkpoint cheat disabled");
        g_cheatOk = false;
    }
    g_unvisited = g_cfg.unvisited;

    for (const CallSite& c : kSaveSites) ok &= PatchCall(c, reinterpret_cast<void*>(&Hook_Save));
    ok &= PatchCall(kBaselineSite, reinterpret_cast<void*>(&Hook_Baseline));
    ok &= PatchCall(kClearSite, reinterpret_cast<void*>(&Hook_Clear));
    if (g_cfg.coop) {
        ok &= PatchCall(kDispatchSite, reinterpret_cast<void*>(&Hook_Dispatch));
        g_dispatchHooked = true;
    }
    ok &= PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
    if (!ok) Log("A patch could not be written");
    g_installed = ok;
    return ok;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) {
        g_log = OpenLog(g_dir, "ConvictionCheckpoints");
    }
    g_pid = GetCurrentProcessId();
    Log("ConvictionCheckpoints 2 loaded: Save=0x%X Back=0x%X Forward=0x%X Reload=0x%X ToggleUnvisited=0x%X "
        "Modifier=0x%X MaxCheckpoints=%d RequireAlive=%d Coop=%d Unvisited=%d",
        g_cfg.keySave, g_cfg.keyBack, g_cfg.keyForward, g_cfg.keyReload, g_cfg.keyToggle, g_cfg.modifier,
        g_cfg.maxCheckpoints, g_cfg.requireAlive, g_cfg.coop, g_cfg.unvisited);
    if (!Install()) {
        Log("Unsupported game build; nothing was changed");
        return TRUE;
    }
    Log("Hooks installed");
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// Keys, RequireAlive, Coop, Beep and MaxCheckpoints are read when used; Coop=1 installs the co-op event hook
// if startup did not. [Cheats] Unvisited only sets the state the cheat starts in, so the current on/off
// state (Toggle key) is kept.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    LoadConfig();
    if (g_installed && g_cfg.coop && !g_dispatchHooked) {
        g_dispatchHooked = true;
        Log(PatchCall(kDispatchSite, reinterpret_cast<void*>(&Hook_Dispatch)) ? "Co-op event hook installed"
                                                                              : "Co-op event hook could not be written");
    }
    while (g_count > g_cfg.maxCheckpoints) {
        int i = g_count > 1 ? 1 : 0;  // keep the level start
        bool had = g_cursor >= 0;
        DropEntry(i);
        // The current checkpoint was dropped: point at the one that took its place, so Back / Forward /
        // Reload still have a position in the list.
        if (had && g_cursor < 0 && g_count > 0) g_cursor = i < g_count ? i : g_count - 1;
    }
    Log("Settings reloaded (Conviction.Sync): Save=0x%X Back=0x%X Forward=0x%X Reload=0x%X ToggleUnvisited=0x%X "
        "Modifier=0x%X MaxCheckpoints=%d RequireAlive=%d Coop=%d (cheat now %s)",
        g_cfg.keySave, g_cfg.keyBack, g_cfg.keyForward, g_cfg.keyReload, g_cfg.keyToggle, g_cfg.modifier,
        g_cfg.maxCheckpoints, g_cfg.requireAlive, g_cfg.coop, g_unvisited ? "ON" : "off");
    return 1;
}
