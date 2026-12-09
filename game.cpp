//
// The internal half: signature scan, two detours, player reads.
//
// Everything here is copied from the mechanics that are proven on this build
// (TONK's CL_Move and Copy_Command seats, its engine interface slots and its
// player offsets). Nothing is guessed, and nothing is absolute: client.dll and
// engine.dll are both DYNAMIC_BASE, so the signatures wildcard every operand
// that the loader rewrites at load time.
//
// Fail-closed rule: if a signature stops resolving after a game update, Start
// keeps returning false and reports why on the Home tab. Scripts can still be
// loaded and inspected; they simply never get called. The game is untouched.
//

#include "iml.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include "MinHook.h"

//  Module and interface helpers

static void* I_EngineClient = nullptr;
static void* I_ClientEntityList = nullptr;

static void* Create_Interface(const char* module, const char* name)
{
    const HMODULE handle = GetModuleHandleA(module);

    if (!handle)
        return nullptr;

    using CreateFn = void* (__cdecl*)(const char*, int*);

    const CreateFn create = reinterpret_cast<CreateFn>(GetProcAddress(handle, "CreateInterface"));

    if (!create)
        return nullptr;

    return create(name, nullptr);
}

// ClientEntityList::GetClientEntity is vtable slot 3.
static void* Get_Client_Entity(const int index)
{
    if (!I_ClientEntityList)
        return nullptr;

    void** const vtable = *reinterpret_cast<void***>(I_ClientEntityList);

    if (!vtable || !vtable[3])
        return nullptr;

    return reinterpret_cast<void* (__fastcall*)(void*, void*, int)>(vtable[3])(I_ClientEntityList, nullptr, index);
}

// EngineClient: GetLocalPlayer 12, IsInGame 26, IsConnected 27,
// IsDrawingLoadingImage 28.
static bool Engine_Bool(int slot)
{
    if (!I_EngineClient)
        return false;

    void** const vtable = *reinterpret_cast<void***>(I_EngineClient);

    if (!vtable || !vtable[slot])
        return false;

    __try
    {
        return reinterpret_cast<bool (__fastcall*)(void*, void*)>(vtable[slot])(I_EngineClient, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static int Engine_Local_Player()
{
    if (!I_EngineClient)
        return 0;

    void** const vtable = *reinterpret_cast<void***>(I_EngineClient);

    if (!vtable || !vtable[12])
        return 0;

    __try
    {
        return reinterpret_cast<int (__fastcall*)(void*, void*)>(vtable[12])(I_EngineClient, nullptr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

// Guarded read. SEH only, no C++ objects in the frame, so /EHsc is enough.
static bool Read_Bytes(const std::uintptr_t address, void* out, const size_t size)
{
    __try
    {
        memcpy(out, reinterpret_cast<const void*>(address), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

//  Player fields, as this build ships them

namespace Player
{
    constexpr std::uintptr_t kAlive  = 327;      // 0 = alive
    constexpr std::uintptr_t kTeam   = 228;
    constexpr std::uintptr_t kHealth = 0xEC;
    constexpr std::uintptr_t kOrigin = 0x124;    // CBaseEntity::m_vecOrigin
}

static bool Read_Player(void* const entity, ImlPlayer& out)
{
    if (!entity)
        return false;

    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(entity);

    unsigned char life = 1;
    int health = 0;
    int team = 0;
    float origin[3] = {};

    if (!Read_Bytes(base + Player::kAlive, &life, sizeof(life)))
        return false;

    if (!Read_Bytes(base + Player::kHealth, &health, sizeof(health)))
        return false;

    if (!Read_Bytes(base + Player::kTeam, &team, sizeof(team)))
        return false;

    if (!Read_Bytes(base + Player::kOrigin, origin, sizeof(origin)))
        return false;

    out.alive = life == 0 ? 1 : 0;
    out.health = health;
    out.team = team;
    out.x = origin[0];
    out.y = origin[1];
    out.z = origin[2];

    return true;
}

//  Recv tables - enough of the client SDK to find a networked property
//  offset by name. Layouts follow the public recv structures; the asserts make
//  a mistake fail the build instead of producing a wrong offset at runtime.

struct Game_Vector
{
    float x, y, z;
};

struct Recv_Prop
{
    const char* m_pVarName;
    int         m_RecvType;
    int         m_Flags;
    int         m_StringBufferSize;
    bool        m_bInsideArray;
    const void* m_pExtraData;
    Recv_Prop*  m_pArrayProp;
    void*       m_ArrayLengthProxy;
    void*       m_ProxyFn;
    void*       m_DataTableProxyFn;
    struct Recv_Table* m_pDataTable;
    int         m_Offset;
    int         m_ElementStride;
    int         m_nElements;
    const char* m_pParentArrayPropName;
};

struct Recv_Table
{
    Recv_Prop*  m_pProps;
    int         m_nProps;
    void*       m_pDecoder;
    const char* m_pNetTableName;
    bool        m_bInitialized;
    bool        m_bInMainList;
};

struct Client_Class
{
    void*         m_pCreateFn;
    void*         m_pCreateEventFn;
    const char*   m_pNetworkName;
    Recv_Table*   m_pRecvTable;
    Client_Class* m_pNext;
    int           m_ClassID;
};

static_assert(sizeof(Recv_Prop) == 60, "Recv_Prop layout changed");
static_assert(sizeof(Recv_Table) == 20, "Recv_Table layout changed");
static_assert(sizeof(Client_Class) == 24, "Client_Class layout changed");

static bool Find_In_Table(Recv_Table* const table, const char* const name, const int parent, int& out)
{
    if (!table || !name)
        return false;

    __try
    {
        for (int i = 0; i < table->m_nProps; ++i)
        {
            Recv_Prop* const prop = &table->m_pProps[i];

            if (!prop->m_pVarName)
                continue;

            if (strcmp(prop->m_pVarName, name) == 0)
            {
                out = parent + prop->m_Offset;

                return true;
            }

            if (prop->m_pDataTable && Find_In_Table(prop->m_pDataTable, name, parent + prop->m_Offset, out))
                return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }

    return false;
}

static int Find_Net_Var(Client_Class* const classes, const char* const table_name, const char* const var_name)
{
    if (!classes || !table_name || !var_name)
        return 0;

    for (Client_Class* entry = classes; entry; entry = entry->m_pNext)
    {
        Recv_Table* const table = entry->m_pRecvTable;

        if (!table)
            continue;

        const char* const class_name = entry->m_pNetworkName;
        const char* const send_name = table->m_pNetTableName;

        const bool matches =
            (class_name && strcmp(class_name, table_name) == 0) ||
            (send_name && strcmp(send_name, table_name) == 0);

        if (!matches)
            continue;

        int offset = 0;

        if (Find_In_Table(table, var_name, 0, offset))
            return offset;
    }

    return 0;
}

//  Signature scan

struct Token
{
    unsigned char value;
    bool wildcard;
};

static int Parse_Pattern(const char* text, Token* tokens, const int max_tokens)
{
    int count = 0;

    while (*text && count < max_tokens)
    {
        while (*text == ' ')
            ++text;

        if (!*text)
            break;

        if (*text == '?')
        {
            int question_marks = 0;

            while (*text == '?')
            {
                ++question_marks;
                ++text;
            }

            tokens[count].wildcard = true;
            tokens[count].value = 0;

            if (question_marks >= 2 && *text == ' ')
                ++text;
        }
        else
        {
            const int high = ((*text & ~0x20) >= 'A') ? ((*text & ~0x20) - 'A' + 10) : (*text - '0');

            tokens[count].wildcard = false;

            if (text[1] && text[1] != ' ')
            {
                const int low = ((text[1] & ~0x20) >= 'A') ? ((text[1] & ~0x20) - 'A' + 10) : (text[1] - '0');

                tokens[count].value = static_cast<unsigned char>((high << 4) | low);
                text += 2;
            }
            else
            {
                tokens[count].value = static_cast<unsigned char>((high << 4) | high);
                text += 1;
            }
        }

        count += 1;
    }

    return count;
}

static std::uintptr_t Find_Signature(const char* module, const char* pattern)
{
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(module));

    if (base == 0)
        return 0;

    const IMAGE_DOS_HEADER* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);

    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;

    const IMAGE_NT_HEADERS* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);

    if (headers->Signature != IMAGE_NT_SIGNATURE)
        return 0;

    const std::uintptr_t start = base + headers->OptionalHeader.BaseOfCode;
    const std::uintptr_t size = headers->OptionalHeader.SizeOfCode;

    Token tokens[64];
    const int count = Parse_Pattern(pattern, tokens, 64);

    if (count <= 0)
        return 0;

    const std::uintptr_t end = start + size;

    for (std::uintptr_t address = start; address + static_cast<std::uintptr_t>(count) <= end; ++address)
    {
        const unsigned char* const bytes = reinterpret_cast<const unsigned char*>(address);

        int i = 0;

        for (; i < count; ++i)
        {
            if (!tokens[i].wildcard && bytes[i] != tokens[i].value)
                break;
        }

        if (i == count)
            return address;
    }

    return 0;
}

//  The two seats

class Iml_CUserCmd
{
public:
    virtual ~Iml_CUserCmd() {}

    int            command_number;
    int            tick_count;
    float          viewangles[3];
    float          forwardmove;
    float          sidemove;
    float          upmove;
    int            buttons;
    unsigned char  impulse;
    int            weaponselect;
    int            weaponsubtype;
    int            random_seed;
    short          mousedx;
    short          mousedy;
    bool           hasbeenpredicted;
};

using CL_Move_Fn = void (__cdecl*)(float, unsigned);
using Copy_Command_Fn = void (__fastcall*)(void*, void*, Iml_CUserCmd*);

static CL_Move_Fn pOriginal_CL_Move = nullptr;
static Copy_Command_Fn pOriginal_Copy_Command = nullptr;

static void __cdecl CL_Move_Detour(const float sample, const unsigned final_tick)
{
    // One entry per engine frame, before the engine moves anybody: the frame
    // hook and the command hook of every loaded script run from here.
    scripts::TickFrame();

    if (pOriginal_CL_Move)
        pOriginal_CL_Move(sample, final_tick);
}

static void __fastcall Copy_Command_Detour(void* self, void* unused, Iml_CUserCmd* cmd)
{
    if (cmd && !cmd->hasbeenpredicted)
    {
        ImlCommand copy = {};

        copy.number = cmd->command_number;
        copy.tick = cmd->tick_count;
        copy.pitch = cmd->viewangles[0];
        copy.yaw = cmd->viewangles[1];
        copy.roll = cmd->viewangles[2];
        copy.forward = cmd->forwardmove;
        copy.side = cmd->sidemove;
        copy.up = cmd->upmove;
        copy.buttons = cmd->buttons;

        scripts::TickCommand(copy);

        // Write back only the fields the API owns, clamped: a script cannot
        // hand the engine a NaN viewangle or a forwardmove of one million.
        if (copy.pitch > -89.0f && copy.pitch < 89.0f)
            cmd->viewangles[0] = copy.pitch;

        if (copy.yaw > -3600.0f && copy.yaw < 3600.0f)
            cmd->viewangles[1] = copy.yaw;

        if (copy.roll > -89.0f && copy.roll < 89.0f)
            cmd->viewangles[2] = copy.roll;

        if (copy.forward >= -450.0f && copy.forward <= 450.0f)
            cmd->forwardmove = copy.forward;

        if (copy.side >= -450.0f && copy.side <= 450.0f)
            cmd->sidemove = copy.side;

        if (copy.up >= -450.0f && copy.up <= 450.0f)
            cmd->upmove = copy.up;

        cmd->buttons = copy.buttons;
    }

    if (pOriginal_Copy_Command)
        pOriginal_Copy_Command(self, unused, cmd);
}

//  Install

namespace
{
    bool s_Started = false;
    bool s_Hooks_Ready = false;
    char s_Problem[256] = "not started";

    void* I_BaseClient = nullptr;

    void Set_Problem(const char* text)
    {
        lstrcpynA(s_Problem, text, static_cast<int>(sizeof(s_Problem)));
    }
}

bool game::Start()
{
    if (s_Started)
        return s_Hooks_Ready;

    if (!GetModuleHandleA("client.dll") || !GetModuleHandleA("engine.dll"))
    {
        Set_Problem("waiting for client.dll and engine.dll");

        return false;
    }

    const MH_STATUS init = MH_Initialize();

    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED)
    {
        Set_Problem("MinHook could not start");
        s_Started = true;

        return false;
    }

    I_EngineClient = Create_Interface("engine.dll", "VEngineClient013");
    I_ClientEntityList = Create_Interface("client.dll", "VClientEntityList003");

    static const char* const kBaseClientVersions[] =
    { "VClient016", "VClient017", "VClient015", "VClient018", "VClient014" };

    for (int i = 0; i < 5 && !I_BaseClient; ++i)
        I_BaseClient = Create_Interface("client.dll", kBaseClientVersions[i]);

    if (!I_EngineClient || !I_ClientEntityList)
    {
        Set_Problem("engine interfaces did not resolve");
        s_Started = true;

        return false;
    }

    const std::uintptr_t cl_move = Find_Signature("engine.dll",
        "55 8B EC 81 EC ? ? ? ? A1 ? ? ? ? 33 C5 89 45 FC 56 E8 ? ? ? ? 8B F0 83 7E 68 02 0F 8C");

    if (!cl_move)
    {
        Set_Problem("CL_Move signature did not match");
        s_Started = true;

        return false;
    }

    void* trampoline = nullptr;

    if (MH_CreateHook(reinterpret_cast<void*>(cl_move), &CL_Move_Detour, &trampoline) != MH_OK || !trampoline)
    {
        Set_Problem("CL_Move hook failed");
        s_Started = true;

        return false;
    }

    pOriginal_CL_Move = reinterpret_cast<CL_Move_Fn>(trampoline);

    if (MH_EnableHook(reinterpret_cast<void*>(cl_move)) != MH_OK)
    {
        MH_RemoveHook(reinterpret_cast<void*>(cl_move));
        pOriginal_CL_Move = nullptr;
        Set_Problem("CL_Move hook could not be enabled");
        s_Started = true;

        return false;
    }

    // The command seat. Non-fatal on its own: without it frame hooks still run.
    const std::uintptr_t copy_command = Find_Signature("client.dll", "55 8B EC 8B 45 08 85 C0 74 0C 50 81");

    void* command_trampoline = nullptr;

    if (copy_command
        && MH_CreateHook(reinterpret_cast<void*>(copy_command), &Copy_Command_Detour, &command_trampoline) == MH_OK
        && command_trampoline
        && MH_EnableHook(reinterpret_cast<void*>(copy_command)) == MH_OK)
    {
        pOriginal_Copy_Command = reinterpret_cast<Copy_Command_Fn>(command_trampoline);
    }
    else
    {
        if (copy_command)
            MH_RemoveHook(reinterpret_cast<void*>(copy_command));

        pOriginal_Copy_Command = nullptr;
        console::Write("game: command seat did not resolve - 'command' permission scripts cannot hook");
    }

    s_Started = true;
    s_Hooks_Ready = true;
    Set_Problem("ok");
    console::Write("game: CL_Move seat up, command seat %s", pOriginal_Copy_Command ? "up" : "down");

    return true;
}

bool game::Hooks_Ready()
{
    return s_Hooks_Ready;
}

const char* game::Last_Problem()
{
    return s_Problem;
}

bool game::In_Play()
{
    if (!I_EngineClient)
        return false;

    return Engine_Bool(27) && Engine_Bool(26) && !Engine_Bool(28);
}

int game::Local(ImlPlayer& out)
{
    if (!I_ClientEntityList || !I_EngineClient)
        return 0;

    const int index = Engine_Local_Player();

    if (index <= 0)
        return 0;

    ImlPlayer player = {};
    player.index = index;

    if (!Read_Player(Get_Client_Entity(index), player))
        return 0;

    out = player;

    return 1;
}

int game::Players(ImlPlayer* out, const int max)
{
    if (!out || max <= 0 || !I_ClientEntityList)
        return 0;

    int count = 0;

    for (int index = 1; index <= 32 && count < max; ++index)
    {
        ImlPlayer player = {};
        player.index = index;

        if (!Read_Player(Get_Client_Entity(index), player))
            continue;

        out[count] = player;
        count += 1;
    }

    return count;
}

//  Patches
//
//  A short whitelist, not a memory writer. The name, the module, the offset
//  and the byte all live here, so a script can only ask for a change this
//  loader already knows how to make and undo - it can never name a byte of
//  its own, which is the whole point of the sandbox.

namespace
{
    struct Patch_Entry
    {
        const char*  name;
        const char*  module;
        std::uintptr_t offset;
        unsigned char value;
        const char*  note;
    };

    // The byte the "enable mods online" PowerShell script forced: the
    // addon-online flag in engine.dll. Same offset, same value.
    Patch_Entry kPatches[] =
    {
        { "online_mods", "engine.dll", 350575, 0x5E, "addons allowed online" },
    };

    struct Patch_State
    {
        bool          applied = false;
        bool          have_original = false;
        unsigned char original = 0;
    };

    Patch_State g_Patches[sizeof(kPatches) / sizeof(kPatches[0])];
    std::mutex g_PatchLock;

    int Patch_Index(const char* name)
    {
        if (!name)
            return -1;

        for (int i = 0; i < static_cast<int>(sizeof(kPatches) / sizeof(kPatches[0])); ++i)
        {
            if (_stricmp(kPatches[i].name, name) == 0)
                return i;
        }

        return -1;
    }

    // Refuses an offset that does not land inside the module's own image, so a
    // game update that moves things fails closed instead of writing into some
    // other page.
    bool Module_Contains(const char* module, const std::uintptr_t offset)
    {
        const HMODULE base = GetModuleHandleA(module);

        if (!base)
            return false;

        const IMAGE_DOS_HEADER* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);

        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;

        const IMAGE_NT_HEADERS* const headers =
            reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<std::uintptr_t>(base) + dos->e_lfanew);

        if (headers->Signature != IMAGE_NT_SIGNATURE)
            return false;

        return offset < headers->OptionalHeader.SizeOfImage;
    }

    bool Write_Byte(void* const target, const unsigned char value)
    {
        const HANDLE process = GetCurrentProcess();

        DWORD old = 0;

        if (!VirtualProtectEx(process, target, 1, PAGE_EXECUTE_READWRITE, &old))
            return false;

        const bool written = WriteProcessMemory(process, target, &value, 1, nullptr) != 0;

        VirtualProtectEx(process, target, 1, old, &old);
        FlushInstructionCache(process, target, 1);

        return written;
    }
}

bool game::Patch_Enable(const char* name)
{
    std::lock_guard<std::mutex> lock(g_PatchLock);

    const int index = Patch_Index(name);

    if (index < 0)
    {
        console::Write("patch: there is no patch called '%s'", name ? name : "null");

        return false;
    }

    Patch_Entry& entry = kPatches[index];
    Patch_State& state = g_Patches[index];

    if (state.applied)
        return true;

    const HMODULE base = GetModuleHandleA(entry.module);

    if (!base || !Module_Contains(entry.module, entry.offset))
    {
        console::Write("patch: %s+%lu is outside %s - the game build moved", entry.module,
            static_cast<unsigned long>(entry.offset), entry.module);

        return false;
    }

    void* const target = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(base) + entry.offset);

    unsigned char current = 0;

    if (!Read_Bytes(reinterpret_cast<std::uintptr_t>(target), &current, 1))
    {
        console::Write("patch: %s is not readable", entry.name);

        return false;
    }

    if (current != entry.value)
    {
        if (!Write_Byte(target, entry.value))
        {
            console::Write("patch: %s could not be written", entry.name);

            return false;
        }

        state.original = current;
        state.have_original = true;
    }

    state.applied = true;

    console::Write("patch: %s on (%s+%lu set to 0x%02X)", entry.name, entry.module,
        static_cast<unsigned long>(entry.offset), entry.value);

    return true;
}

bool game::Patch_Disable(const char* name)
{
    std::lock_guard<std::mutex> lock(g_PatchLock);

    const int index = Patch_Index(name);

    if (index < 0)
        return false;

    Patch_Entry& entry = kPatches[index];
    Patch_State& state = g_Patches[index];

    if (!state.applied)
        return true;

    const HMODULE base = GetModuleHandleA(entry.module);

    if (!base || !state.have_original)
    {
        state.applied = false;

        return false;
    }

    void* const target = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(base) + entry.offset);

    if (!Write_Byte(target, state.original))
    {
        console::Write("patch: %s could not be put back", entry.name);

        return false;
    }

    state.applied = false;

    console::Write("patch: %s off", entry.name);

    return true;
}

bool game::Patch_On(const char* name)
{
    std::lock_guard<std::mutex> lock(g_PatchLock);

    const int index = Patch_Index(name);

    return index >= 0 && g_Patches[index].applied;
}

int game::Patch_Names(const char** out, const int max)
{
    const int total = static_cast<int>(sizeof(kPatches) / sizeof(kPatches[0]));
    const int count = max < total ? max : total;

    for (int i = 0; i < count; ++i)
        out[i] = kPatches[i].name;

    return count;
}

//  ConVars
//
//  The route the reference cheat uses for its advanced viewmodel, and the one
//  the third-person port in this workspace already proved on this build:
//
//    ICvar       CreateInterface("VEngineCvar007") out of vstdlib.dll
//    FindVar     ICvar vtable slot 13
//    verify      the ConVar's name sits at +0x0C, so a wrong guess is refused
//    SetValue    ConVar vtable slot 13  (float)
//    cheat flag  ConVar vtable slot 4, flag 16384 - without this a cheat-flagged
//                convar silently ignores the write

namespace
{
    using Cvar_Find_Fn = void* (__thiscall*)(void*, const char*);
    using Cvar_Set_Float_Fn = void (__thiscall*)(void*, float);
    using Cvar_Set_Flags_Fn = void (__thiscall*)(void*, int);

    constexpr std::uintptr_t kCvarSlotFindVar = 13;
    constexpr std::uintptr_t kCvarSlotSetValue = 13;
    constexpr std::uintptr_t kCvarSlotRemoveFlags = 4;
    constexpr std::uintptr_t kCvarNameOffset = 0x0C;
    constexpr std::uintptr_t kCvarFloatOffset = 0x2C;
    constexpr int kCvarCheatFlag = 16384;

    void* I_Cvar = nullptr;
    bool  s_CvarTried = false;

    void* Cvar_Interface()
    {
        if (s_CvarTried)
            return I_Cvar;

        s_CvarTried = true;

        static const char* const kVersions[] =
        { "VEngineCvar007", "VEngineCvar006", "VEngineCvar008", "VEngineCvar005", "VEngineCvar" };

        for (const char* version : kVersions)
        {
            I_Cvar = Create_Interface("vstdlib.dll", version);

            if (!I_Cvar)
                I_Cvar = Create_Interface("engine.dll", version);

            if (I_Cvar)
                break;
        }

        if (I_Cvar)
            console::Write("game: cvar interface up");
        else
            console::Write("game: no cvar interface - convars are unavailable");

        return I_Cvar;
    }

    bool Resolve_Cvars()
    {
        return Cvar_Interface() != nullptr;
    }

    void* Cvar_Find(const char* name)
    {
        void* const cvar = Cvar_Interface();

        if (!cvar || !name)
            return nullptr;

        __try
        {
            void** const vtable = *reinterpret_cast<void***>(cvar);

            if (!vtable || !vtable[kCvarSlotFindVar])
                return nullptr;

            void* const var = reinterpret_cast<Cvar_Find_Fn>(vtable[kCvarSlotFindVar])(cvar, name);

            if (!var)
                return nullptr;

            // A wrong slot or a wrong interface returns something that is not a
            // ConVar. The name check is what makes the guess safe.
            const char* const found = *reinterpret_cast<const char**>(
                reinterpret_cast<std::uintptr_t>(var) + kCvarNameOffset);

            if (!found || _stricmp(found, name) != 0)
                return nullptr;

            return var;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return nullptr;
        }
    }

    bool Cvar_Set_Float(const char* name, const float value)
    {
        void* const var = Cvar_Find(name);

        if (!var)
        {
            console::Write("cvar: '%s' was not found", name);

            return false;
        }

        __try
        {
            void** const vtable = *reinterpret_cast<void***>(var);

            if (!vtable || !vtable[kCvarSlotSetValue])
                return false;

            if (vtable[kCvarSlotRemoveFlags])
                reinterpret_cast<Cvar_Set_Flags_Fn>(vtable[kCvarSlotRemoveFlags])(var, kCvarCheatFlag);

            reinterpret_cast<Cvar_Set_Float_Fn>(vtable[kCvarSlotSetValue])(var, value);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool Cvar_Read_Float(void* const var, float& out)
    {
        if (!var)
            return false;

        __try
        {
            out = *reinterpret_cast<const float*>(reinterpret_cast<std::uintptr_t>(var) + kCvarFloatOffset);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // Direct write to the convar's float storage. The viewmodel offsets are
    // ConVar_Intf_Float: their own setter does not always take a float, which
    // is why the reference needs a separate helper for exactly these three.
    bool Cvar_Write_Raw(void* const var, const float value)
    {
        if (!var)
            return false;

        void* const target = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(var) + kCvarFloatOffset);

        DWORD old = 0;

        if (!VirtualProtect(target, sizeof(float), PAGE_READWRITE, &old))
            return false;

        __try
        {
            *reinterpret_cast<float*>(target) = value;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            VirtualProtect(target, sizeof(float), old, &old);

            return false;
        }

        VirtualProtect(target, sizeof(float), old, &old);

        return true;
    }

    bool Same_Float(const float left, const float right)
    {
        const float delta = left - right;

        return delta > -0.05f && delta < 0.05f;
    }

    // Reads back the float. The value must land inside the range the caller
    // expects, so a wrong offset is rejected instead of saved and restored.
    bool Cvar_Get_Float(const char* name, const float low, const float high, float& out)
    {
        void* const var = Cvar_Find(name);

        if (!var)
            return false;

        float value = 0.0f;

        __try
        {
            value = *reinterpret_cast<const float*>(reinterpret_cast<std::uintptr_t>(var) + kCvarFloatOffset);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }

        if (!(value >= low) || !(value <= high))   // also catches NaN
            return false;

        out = value;

        return true;
    }

    struct Saved_Cvar
    {
        const char* name;
        float low;
        float high;
        float original;
        bool  have;
        bool  applied;
    };

    Saved_Cvar s_Saved[] =
    {
        { "fov_desired",             50.0f, 130.0f, 0.0f, false, false },
        { "cl_viewmodelfovsurvivor", 30.0f, 180.0f, 0.0f, false, false },
        { "viewmodel_x",            -100.0f, 100.0f, 0.0f, false, false },
        { "viewmodel_y",            -100.0f, 100.0f, 0.0f, false, false },
        { "viewmodel_z",            -100.0f, 100.0f, 0.0f, false, false },
    };

    constexpr int kSavedCount = static_cast<int>(sizeof(s_Saved) / sizeof(s_Saved[0]));

    Saved_Cvar* Saved_For(const char* name)
    {
        for (int i = 0; i < kSavedCount; ++i)
        {
            if (_stricmp(s_Saved[i].name, name) == 0)
                return &s_Saved[i];
        }

        return nullptr;
    }

    // Writes the value and then reads it back. If the convar's own setter did
    // not take it, the float storage is written directly - that is the path the
    // ConVar_Intf_Float viewmodel offsets need. True only when the read-back
    // matches, so a "worked" answer is never a guess.
    bool Cvar_Set_Verified(const char* name, const float value)
    {
        void* const var = Cvar_Find(name);

        if (!var)
        {
            console::Write("cvar: '%s' was not found", name);

            return false;
        }

        Cvar_Set_Float(name, value);

        float read = 0.0f;

        if (Cvar_Read_Float(var, read) && Same_Float(read, value))
            return true;

        if (Cvar_Write_Raw(var, value) && Cvar_Read_Float(var, read) && Same_Float(read, value))
        {
            console::Write("cvar: %s written directly (its own setter did not take it)", name);

            return true;
        }

        console::Write("cvar: %s did not take the value (read back %.2f)", name, read);

        return false;
    }

    bool Set_Convar(const char* name, const float value)
    {
        Saved_Cvar* const saved = Saved_For(name);

        if (!saved)
            return false;

        if (!saved->have)
        {
            float original = 0.0f;

            saved->have = Cvar_Get_Float(name, saved->low, saved->high, original);
            saved->original = original;
        }

        if (!Cvar_Set_Verified(name, value))
            return false;

        saved->applied = true;

        return true;
    }

    std::atomic<bool> s_ViewmodelOn{ false };
}

bool game::Player_Fov_Set(const float degrees)
{
    Saved_Cvar* const saved = Saved_For("fov_desired");

    if (!saved)
        return false;

    if (!(degrees > 0.0f))
    {
        if (!saved->have || !saved->applied)
            return true;

        const bool back = Cvar_Set_Float("fov_desired", saved->original);
        saved->applied = false;

        console::Write("cvar: fov_desired back to %.0f", saved->original);

        return back;
    }

    const float wanted = degrees > 179.0f ? 179.0f : degrees;
    const bool ok = Set_Convar("fov_desired", wanted);

    if (ok)
        console::Write("cvar: fov_desired %.0f", wanted);

    return ok;
}

int game::Viewmodel_Set(const float fov, const float x, const float y, const float z)
{
    // Bit 0 = fov, 1 = x, 2 = y, 3 = z. A partial result is a real result:
    // reporting the whole thing as failed hides a working viewmodel.
    int mask = 0;

    if (!Resolve_Cvars())
        return 0;

    if (fov > 0.0f && Set_Convar("cl_viewmodelfovsurvivor", fov > 179.0f ? 179.0f : fov))
        mask |= 1;

    if (Set_Convar("viewmodel_x", x))
        mask |= 2;

    if (Set_Convar("viewmodel_y", y))
        mask |= 4;

    if (Set_Convar("viewmodel_z", z))
        mask |= 8;

    s_ViewmodelOn.store(mask != 0);

    console::Write("viewmodel: applied 0x%X (fov %s, x %s, y %s, z %s)", mask,
        (mask & 1) ? "ok" : "no", (mask & 2) ? "ok" : "no",
        (mask & 4) ? "ok" : "no", (mask & 8) ? "ok" : "no");

    return mask;
}

bool game::Viewmodel_Reset()
{
    bool ok = true;

    for (int i = 0; i < kSavedCount; ++i)
    {
        Saved_Cvar& saved = s_Saved[i];

        if (!saved.applied)
            continue;

        if (saved.have)
            ok = Cvar_Set_Float(saved.name, saved.original) && ok;

        saved.applied = false;
    }

    s_ViewmodelOn.store(false);

    console::Write("viewmodel: back to the game's own settings");

    return ok;
}

bool game::Viewmodel_On()
{
    return s_ViewmodelOn.load();
}

//  Features
//
//  Loader-owned detours, switched on and off by name. Same rule as the
//  patches: the code lives here, a script only asks for it.
//
//  no_visual_recoil is the reference port: C_BasePlayer::CalcPlayerView builds
//  the rendered view from the eye angles plus m_vecPunchAngle. Clearing that
//  vector for the length of the call removes the shake from the camera and
//  leaves the real punch, and therefore the aim, exactly as it was.

namespace
{
    constexpr const char* kCalcPlayerViewPattern =
        "55 8B EC 83 EC 1C 53 56 8B F1 8B 0D ? ? ? ? 8B 01 8B 50 38 57 FF D2 84 C0 75 0D";

    using Calc_Player_View_Fn = void (__fastcall*)(void*, void*, Game_Vector&, Game_Vector&, float&);

    Calc_Player_View_Fn pOriginal_Calc_Player_View = nullptr;
    std::atomic<bool> s_NoVisualRecoil{ false };
    int  s_PunchOffset = 0;
    bool s_ViewSeatReady = false;

    // Advanced view. The same seat hands back the eye origin, the eye angles
    // and the field of view by reference, so its outputs are exactly what the
    // renderer draws. 0 means "leave what the game chose".
    std::atomic<bool>  s_ViewOn{ false };
    std::atomic<float> s_ViewFov{ 0.0f };
    std::atomic<float> s_ViewX{ 0.0f };
    std::atomic<float> s_ViewY{ 0.0f };
    std::atomic<float> s_ViewZ{ 0.0f };

    void __fastcall Calc_Player_View_Detour(void* self, void* edx, Game_Vector& origin, Game_Vector& angles, float& fov)
    {
        if (!pOriginal_Calc_Player_View)
            return;

        // No visual recoil: clear the punch for the length of the call only.
        Game_Vector* punch = nullptr;
        Game_Vector saved = {};

        if (self && s_PunchOffset > 0 && s_NoVisualRecoil.load(std::memory_order_relaxed))
        {
            punch = reinterpret_cast<Game_Vector*>(reinterpret_cast<std::uintptr_t>(self) + s_PunchOffset);
            saved = *punch;

            punch->x = 0.0f;
            punch->y = 0.0f;
            punch->z = 0.0f;
        }

        pOriginal_Calc_Player_View(self, edx, origin, angles, fov);

        if (punch)
            *punch = saved;

        // Advanced view: override the three outputs, after the game filled
        // them, so this is what the camera gets.
        if (s_ViewOn.load(std::memory_order_relaxed))
        {
            const float wanted = s_ViewFov.load(std::memory_order_relaxed);

            if (wanted > 1.0f && wanted < 179.0f)
                fov = wanted;

            origin.x += s_ViewX.load(std::memory_order_relaxed);
            origin.y += s_ViewY.load(std::memory_order_relaxed);
            origin.z += s_ViewZ.load(std::memory_order_relaxed);
        }
    }

    bool Resolve_View_Seat()
    {
        if (s_ViewSeatReady)
            return true;

        if (!I_BaseClient)
            return false;

        void** const vtable = *reinterpret_cast<void***>(I_BaseClient);

        // IBaseClientDLL: GetAllClasses is the eighth virtual (slot 7).
        if (!vtable || !vtable[7])
            return false;

        Client_Class* const classes =
            reinterpret_cast<Client_Class* (__fastcall*)(void*, void*)>(vtable[7])(I_BaseClient, nullptr);

        // A class list whose first entry has no readable name is not a class
        // list. Refuse rather than walk it.
        if (!classes || !classes->m_pNetworkName || classes->m_pNetworkName[0] == 0)
            return false;

        int offset = Find_Net_Var(classes, "DT_BasePlayer", "m_vecPunchAngle");

        if (offset <= 0)
            offset = Find_Net_Var(classes, "CBasePlayer", "m_vecPunchAngle");

        if (offset <= 0)
            return false;

        const std::uintptr_t target = Find_Signature("client.dll", kCalcPlayerViewPattern);

        if (!target)
            return false;

        if (MH_CreateHook(reinterpret_cast<void*>(target), &Calc_Player_View_Detour,
                reinterpret_cast<void**>(&pOriginal_Calc_Player_View)) != MH_OK || !pOriginal_Calc_Player_View)
            return false;

        if (MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK)
        {
            MH_RemoveHook(reinterpret_cast<void*>(target));
            pOriginal_Calc_Player_View = nullptr;

            return false;
        }

        s_PunchOffset = offset;
        s_ViewSeatReady = true;

        console::Write("game: view seat ready (m_vecPunchAngle at +%d)", offset);

        return true;
    }

    struct Feature_Entry
    {
        const char* name;
        std::atomic<bool>* flag;
        bool (*ready)();
        const char* note;
    };

    Feature_Entry kFeatures[] =
    {
        { "no_visual_recoil", &s_NoVisualRecoil, &Resolve_View_Seat, "camera punch hidden, aim untouched" },
        { "advanced_view", &s_ViewOn, &Resolve_View_Seat, "own field of view and camera offsets" },
        { "viewmodel", &s_ViewmodelOn, &Resolve_Cvars, "own viewmodel FOV and X, Y, Z position" },
    };

    constexpr int kFeatureCount = static_cast<int>(sizeof(kFeatures) / sizeof(kFeatures[0]));

    int Feature_Index(const char* name)
    {
        if (!name)
            return -1;

        for (int i = 0; i < kFeatureCount; ++i)
        {
            if (_stricmp(kFeatures[i].name, name) == 0)
                return i;
        }

        return -1;
    }
}

bool game::Feature_Enable(const char* name)
{
    const int index = Feature_Index(name);

    if (index < 0)
    {
        console::Write("feature: there is no feature called '%s'", name ? name : "null");

        return false;
    }

    Feature_Entry& entry = kFeatures[index];

    if (!entry.ready())
    {
        console::Write("feature: %s is not ready - the game build did not match", entry.name);

        return false;
    }

    entry.flag->store(true);

    console::Write("feature: %s on (%s)", entry.name, entry.note);

    return true;
}

bool game::Feature_Disable(const char* name)
{
    const int index = Feature_Index(name);

    if (index < 0)
        return false;

    kFeatures[index].flag->store(false);

    console::Write("feature: %s off", kFeatures[index].name);

    return true;
}

bool game::Feature_On(const char* name)
{
    const int index = Feature_Index(name);

    return index >= 0 && kFeatures[index].flag->load();
}

int game::Feature_Names(const char** out, const int max)
{
    const int count = max < kFeatureCount ? max : kFeatureCount;

    for (int i = 0; i < count; ++i)
        out[i] = kFeatures[i].name;

    return count;
}

//  Advanced view values
//
//  Clamped here, not in Lua: a script cannot hand the camera a NaN or a value
//  that would throw the view into the sky.

void game::View_Set_Fov(const float degrees)
{
    float value = degrees;

    if (!(value > 0.0f) || value > 179.0f)   // also catches NaN
        value = 0.0f;                       // 0 = leave the game's own

    s_ViewFov.store(value);
}

void game::View_Set_Offset(const float x, const float y, const float z)
{
    const float limit = 256.0f;

    auto tame = [](const float value, const float range)
    {
        if (!(value > -range) || !(value < range))
            return 0.0f;

        return value;
    };

    s_ViewX.store(tame(x, limit));
    s_ViewY.store(tame(y, limit));
    s_ViewZ.store(tame(z, limit));
}

void game::View_Get(float* const fov, float* const x, float* const y, float* const z)
{
    if (fov)
        *fov = s_ViewFov.load();

    if (x)
        *x = s_ViewX.load();

    if (y)
        *y = s_ViewY.load();

    if (z)
        *z = s_ViewZ.load();
}

void game::Shutdown()
{
    // Flags only: the detours act on them on the game thread. IML does not
    // unhook under a live game thread; it goes down with the process.
    s_Hooks_Ready = false;
}
