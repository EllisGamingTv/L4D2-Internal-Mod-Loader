//
// The Lua side: one sandboxed state per script.
//
// The safety model, in the order a hostile script would try it:
//
//   1. Reach the disk, a process or the network.
//      -> Not possible. The io, os, package and debug libraries are never even
//         compiled into this DLL (build.bat leaves them out of the link), and
//         dofile / loadfile / load / loadstring / require / collectgarbage are
//         removed from the base library before any chunk runs. A script cannot
//         name a path, because nothing that takes a path exists.
//
//   2. Sneak in precompiled bytecode.
//      -> luaL_loadbufferx runs with mode "t": binary chunks are refused, so a
//         .lua file must be source and must pass the parser.
//
//   3. Use preload to reach a C entry that is not meant for it.
//      -> package is gone, so preload cannot even be named.
//
//   4. Poke game memory.
//      -> The API never accepts a pointer. It takes numbers, strings and
//         tables, and it hands back numbers, strings and tables. There is no
//         light userdata and no function pointer in any table a script sees.
//
//   5. Break the loader's own tables, or another script.
//      -> hooks / game / iml are read-only proxies: reading goes through
//         __index, writing raises an error. Each script has its own lua_State,
//         its own globals, its own memory budget and its own error state, so
//         two scripts cannot see or damage each other.
//
//   6. Eat the RAM, or hang the game.
//      -> A custom allocator caps the state at kMemoryCap and returns NULL
//         after it, which Lua turns into a normal "not enough memory" error. A
//         count hook raises an error after kStepCap instructions or kTimeCapMs
//         of wall clock, checked every kHookCount instructions, so
//         `while true do end` cannot freeze the game: the script dies, the
//         game keeps the frame.
//
//   7. Lie about its permissions.
//      -> The manifest is read by the loader, not by the script. A script that
//         did not declare `-- @perm command` gets an error the moment it calls
//         hooks.on_command.
//

#include "iml.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "lua.hpp"

//  Console

namespace
{
    constexpr int kConsoleLines = 300;
    constexpr int kConsoleLineSize = 512;

    char g_Console[kConsoleLines][kConsoleLineSize];
    int g_ConsoleCount = 0;
    int g_ConsoleStart = 0;
    std::mutex g_ConsoleLock;
}

void console::Write(const char* format, ...)
{
    if (!format)
        return;

    char line[kConsoleLineSize];

    va_list args;
    va_start(args, format);
    _vsnprintf_s(line, sizeof(line), _TRUNCATE, format, args);
    va_end(args);

    std::lock_guard<std::mutex> lock(g_ConsoleLock);

    if (g_ConsoleCount < kConsoleLines)
    {
        strcpy_s(g_Console[(g_ConsoleStart + g_ConsoleCount) % kConsoleLines], line);
        g_ConsoleCount += 1;
    }
    else
    {
        strcpy_s(g_Console[g_ConsoleStart], line);
        g_ConsoleStart = (g_ConsoleStart + 1) % kConsoleLines;
    }
}

int console::Count()
{
    std::lock_guard<std::mutex> lock(g_ConsoleLock);

    return g_ConsoleCount;
}

const char* console::Line(const int index)
{
    static thread_local char buffer[kConsoleLineSize];

    std::lock_guard<std::mutex> lock(g_ConsoleLock);

    if (index < 0 || index >= g_ConsoleCount)
        return nullptr;

    strcpy_s(buffer, g_Console[(g_ConsoleStart + index) % kConsoleLines]);

    return buffer;
}

void console::Clear()
{
    std::lock_guard<std::mutex> lock(g_ConsoleLock);

    g_ConsoleCount = 0;
    g_ConsoleStart = 0;
}

//  Sandbox limits

namespace
{
    constexpr size_t    kMemoryCap   = 8u * 1024u * 1024u;   // per script state
    constexpr size_t    kFileCap     = 256u * 1024u;         // source bytes
    constexpr long long kStepCap     = 200000;               // instructions per entry
    constexpr ULONGLONG kTimeCapMs   = 3;                    // wall clock per entry
    constexpr int       kHookCount   = 2000;                 // instructions per check

    struct State_Info
    {
        size_t    used = 0;
        size_t    cap = kMemoryCap;
        ULONGLONG deadline = 0;
        long long steps = 0;
        int       frame_ref = LUA_NOREF;
        int       command_ref = LUA_NOREF;
        int       unload_ref = LUA_NOREF;
    };
}

//  A script

struct Script
{
    std::mutex    lock;          // load/unload/call: one at a time
    scripts::Info info = {};
    std::string   path;
    std::string   error;
    State_Info    sandbox;

    lua_State*    state = nullptr;   // nullptr = unloaded
    ULONGLONG     last_tick = 0;
    ULONGLONG     stamp = 0;         // the file's write time when last read
};

namespace
{
    std::vector<std::shared_ptr<Script>> g_Scripts;
    std::mutex g_ListLock;
    std::string g_Folder;
    bool g_Initialised = false;

    HMODULE Self_Module()
    {
        HMODULE handle = nullptr;

        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&Self_Module), &handle);

        return handle;
    }

    void Build_Folder()
    {
        char module[MAX_PATH] = {};

        if (GetModuleFileNameA(Self_Module(), module, MAX_PATH) == 0)
            return;

        std::string directory = module;
        const size_t slash = directory.find_last_of("\\/");

        if (slash == std::string::npos)
            return;

        directory.resize(slash);

        g_Folder = directory + "\\scripts";

        CreateDirectoryA(g_Folder.c_str(), nullptr);
    }

    // -- manifest -----------------------------------------------------------

    bool Read_File(const std::string& path, std::string& out)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);

        if (!file.is_open())
            return false;

        const std::streamoff size = file.tellg();

        if (size <= 0 || static_cast<size_t>(size) > kFileCap)
            return false;

        out.resize(static_cast<size_t>(size));
        file.seekg(0, std::ios::beg);

        if (!file.read(out.data(), size))
            return false;

        return true;
    }

    // The file's write time, for the change watcher. 0 = the file is gone.
    ULONGLONG File_Stamp(const std::string& path)
    {
        WIN32_FILE_ATTRIBUTE_DATA data = {};

        if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data))
            return 0;

        ULARGE_INTEGER stamp = {};

        stamp.LowPart = data.ftLastWriteTime.dwLowDateTime;
        stamp.HighPart = data.ftLastWriteTime.dwHighDateTime;

        return stamp.QuadPart;
    }

    // Reads `-- @key value` lines out of the first comment block.
    void Parse_Manifest(const std::string& source, scripts::Info& info)
    {
        size_t position = 0;
        int lines = 0;

        while (position < source.size() && lines < 48)
        {
            size_t end = source.find('\n', position);

            if (end == std::string::npos)
                end = source.size();

            std::string line = source.substr(position, end - position);

            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();

            position = end + 1;
            lines += 1;

            if (line.compare(0, 2, "--") != 0)
                continue;

            const size_t at = line.find('@');

            if (at == std::string::npos)
                continue;

            const size_t key_begin = at + 1;
            const size_t key_end = line.find(' ', key_begin);

            if (key_end == std::string::npos)
                continue;

            const std::string key = line.substr(key_begin, key_end - key_begin);

            size_t value_begin = line.find_first_not_of(' ', key_end);

            if (value_begin == std::string::npos)
                continue;

            const std::string value = line.substr(value_begin);

            if (key == "name")
                strcpy_s(info.name, value.c_str());
            else if (key == "author")
                strcpy_s(info.author, value.c_str());
            else if (key == "api")
                strcpy_s(info.api, value.c_str());
            else if (key == "perm")
                strcpy_s(info.perms, value.c_str());
        }
    }

    bool Permit(const char* perms, const char* wanted)
    {
        if (!perms || !*perms)
            return false;

        if (strstr(perms, "all") != nullptr)
            return true;

        const char* cursor = perms;
        const size_t length = strlen(wanted);

        while (*cursor)
        {
            while (*cursor == ' ' || *cursor == ',')
                ++cursor;

            const char* start = cursor;

            while (*cursor && *cursor != ',' && *cursor != ' ')
                ++cursor;

            const size_t span = static_cast<size_t>(cursor - start);

            if (span == length && _strnicmp(start, wanted, length) == 0)
                return true;
        }

        return false;
    }
}

//  Allocator, count hook, error handler

namespace
{
    void* Sandbox_Alloc(void* ud, void* pointer, const size_t old_size, const size_t new_size)
    {
        State_Info* const info = static_cast<State_Info*>(ud);

        if (!info)
            return nullptr;

        if (new_size == 0)
        {
            if (pointer)
            {
                info->used = old_size > info->used ? 0 : info->used - old_size;
                free(pointer);
            }

            return nullptr;
        }

        const size_t held = pointer ? old_size : 0;
        const size_t rest = held > info->used ? 0 : info->used - held;

        if (new_size > info->cap || rest > info->cap - new_size)
            return nullptr;   // Lua raises "not enough memory" - never a heap growth

        void* const next = realloc(pointer, new_size);

        if (!next)
            return nullptr;

        info->used = rest + new_size;

        return next;
    }

    State_Info* Info_Of(lua_State* L)
    {
        return *static_cast<State_Info**>(lua_getextraspace(L));
    }

    void Sandbox_Hook(lua_State* L, lua_Debug*)
    {
        State_Info* const info = Info_Of(L);

        if (!info)
            return;

        info->steps += kHookCount;

        if (info->steps > kStepCap)
            luaL_error(L, "script stopped: more than %d instructions in one call (infinite loop?)",
                static_cast<int>(kStepCap));

        if (GetTickCount64() > info->deadline)
            luaL_error(L, "script stopped: more than %d ms in one call", static_cast<int>(kTimeCapMs));
    }

    int Trace_Handler(lua_State* L)
    {
        const char* const message = lua_tostring(L, 1);

        luaL_traceback(L, L, message ? message : "(error object is not a string)", 1);

        return 1;
    }

    void Arm_Budget(lua_State* L)
    {
        State_Info* const info = Info_Of(L);

        if (!info)
            return;

        info->steps = 0;
        info->deadline = GetTickCount64() + kTimeCapMs;
    }

    // Function must be pushed, then its arguments. Leaves the results on the
    // stack (usually none).
    bool Protected_Call(lua_State* L, const int args, const char* what, std::string& error)
    {
        const int base = lua_gettop(L) - args;   // the function

        lua_pushcfunction(L, Trace_Handler);
        lua_insert(L, base);

        Arm_Budget(L);

        const int status = lua_pcall(L, args, 0, base);

        lua_remove(L, base);

        if (status == LUA_OK)
            return true;

        const char* const message = lua_tostring(L, -1);
        error = message ? message : "unknown Lua error";
        error = std::string(what) + ": " + error;

        lua_pop(L, 1);

        return false;
    }
}

//  The script API
//
//  hooks.on_frame(function(dt) end)          needs -- @perm frame
//  hooks.on_command(function(cmd) end)       needs -- @perm command
//  game.local() -> table | nil
//  game.players() -> array of tables
//  game.in_play() -> boolean
//  log(...) / print(...) -> console

namespace
{
    const char* Script_Name(lua_State* L)
    {
        lua_getfield(L, LUA_REGISTRYINDEX, "iml.name");

        const char* const name = lua_tostring(L, -1);

        lua_pop(L, 1);

        return name ? name : "script";
    }

    const char* Script_Perms(lua_State* L)
    {
        lua_getfield(L, LUA_REGISTRYINDEX, "iml.perms");

        const char* const perms = lua_tostring(L, -1);

        lua_pop(L, 1);

        return perms ? perms : "";
    }

    void Push_Player(lua_State* L, const ImlPlayer& player)
    {
        lua_createtable(L, 0, 7);

        lua_pushinteger(L, player.index);
        lua_setfield(L, -2, "index");

        lua_pushboolean(L, player.alive != 0);
        lua_setfield(L, -2, "alive");

        lua_pushinteger(L, player.health);
        lua_setfield(L, -2, "health");

        lua_pushinteger(L, player.team);
        lua_setfield(L, -2, "team");

        lua_pushnumber(L, player.x);
        lua_setfield(L, -2, "x");

        lua_pushnumber(L, player.y);
        lua_setfield(L, -2, "y");

        lua_pushnumber(L, player.z);
        lua_setfield(L, -2, "z");
    }

    int Api_Log(lua_State* L)
    {
        std::string line;

        const int count = lua_gettop(L);

        for (int i = 1; i <= count; ++i)
        {
            if (i > 1)
                line += '\t';

            size_t length = 0;
            const char* const text = luaL_tolstring(L, i, &length);

            if (text)
                line.append(text, length);

            lua_pop(L, 1);
        }

        console::Write("[%s] %s", Script_Name(L), line.c_str());

        return 0;
    }

    int Api_On_Frame(lua_State* L)
    {
        luaL_checktype(L, 1, LUA_TFUNCTION);

        State_Info* const info = Info_Of(L);

        if (!Permit(Script_Perms(L), "frame"))
            return luaL_error(L, "this script did not declare -- @perm frame");

        lua_pushvalue(L, 1);

        if (info->frame_ref != LUA_NOREF)
            luaL_unref(L, LUA_REGISTRYINDEX, info->frame_ref);

        info->frame_ref = luaL_ref(L, LUA_REGISTRYINDEX);

        return 0;
    }

    int Api_On_Command(lua_State* L)
    {
        luaL_checktype(L, 1, LUA_TFUNCTION);

        State_Info* const info = Info_Of(L);

        if (!Permit(Script_Perms(L), "command"))
            return luaL_error(L, "this script did not declare -- @perm command");

        lua_pushvalue(L, 1);

        if (info->command_ref != LUA_NOREF)
            luaL_unref(L, LUA_REGISTRYINDEX, info->command_ref);

        info->command_ref = luaL_ref(L, LUA_REGISTRYINDEX);

        return 0;
    }

    int Api_Local(lua_State* L)
    {
        ImlPlayer player = {};

        if (!game::Local(player))
        {
            lua_pushnil(L);

            return 1;
        }

        Push_Player(L, player);

        return 1;
    }

    int Api_Players(lua_State* L)
    {
        ImlPlayer list[32];
        const int count = game::Players(list, 32);

        lua_createtable(L, count, 0);

        for (int i = 0; i < count; ++i)
        {
            Push_Player(L, list[i]);
            lua_rawseti(L, -2, i + 1);
        }

        return 1;
    }

    int Api_In_Play(lua_State* L)
    {
        lua_pushboolean(L, game::In_Play() ? 1 : 0);

        return 1;
    }

    // -- patches ------------------------------------------------------------

    int Api_Patch_Enable(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        if (!game::Patch_Enable(name))
            return luaL_error(L, "the patch '%s' could not be applied - see the Console tab", name);

        lua_pushboolean(L, 1);

        return 1;
    }

    int Api_Patch_Disable(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        lua_pushboolean(L, game::Patch_Disable(name) ? 1 : 0);

        return 1;
    }

    int Api_Patch_Is_On(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        lua_pushboolean(L, game::Patch_On(name) ? 1 : 0);

        return 1;
    }

    // -- features -----------------------------------------------------------

    int Api_Feature_Enable(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        if (!game::Feature_Enable(name))
            return luaL_error(L, "the feature '%s' could not be switched on - see the Console tab", name);

        lua_pushboolean(L, 1);

        return 1;
    }

    int Api_Feature_Disable(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        lua_pushboolean(L, game::Feature_Disable(name) ? 1 : 0);

        return 1;
    }

    int Api_Feature_Is_On(lua_State* L)
    {
        const char* const name = luaL_checkstring(L, 1);

        lua_pushboolean(L, game::Feature_On(name) ? 1 : 0);

        return 1;
    }

    int Api_Feature_List(lua_State* L)
    {
        const char* names[16] = {};
        const int count = game::Feature_Names(names, 16);

        lua_createtable(L, count, 0);

        for (int i = 0; i < count; ++i)
        {
            lua_pushstring(L, names[i]);
            lua_rawseti(L, -2, i + 1);
        }

        return 1;
    }

    // -- advanced view ------------------------------------------------------

    int Api_View_Set_Fov(lua_State* L)
    {
        const float degrees = static_cast<float>(luaL_checknumber(L, 1));

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        game::View_Set_Fov(degrees);

        return 0;
    }

    int Api_View_Set_Offset(lua_State* L)
    {
        const float x = static_cast<float>(luaL_optnumber(L, 1, 0.0));
        const float y = static_cast<float>(luaL_optnumber(L, 2, 0.0));
        const float z = static_cast<float>(luaL_optnumber(L, 3, 0.0));

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        game::View_Set_Offset(x, y, z);

        return 0;
    }

    int Api_View_Reset(lua_State* L)
    {
        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        game::View_Set_Fov(0.0f);
        game::View_Set_Offset(0.0f, 0.0f, 0.0f);

        return 0;
    }

    int Api_View_Get(lua_State* L)
    {
        float fov = 0.0f;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;

        game::View_Get(&fov, &x, &y, &z);

        lua_createtable(L, 0, 4);

        lua_pushnumber(L, fov);
        lua_setfield(L, -2, "fov");

        lua_pushnumber(L, x);
        lua_setfield(L, -2, "x");

        lua_pushnumber(L, y);
        lua_setfield(L, -2, "y");

        lua_pushnumber(L, z);
        lua_setfield(L, -2, "z");

        return 1;
    }

    // -- viewmodel ----------------------------------------------------------
    //
    // Convar-backed, like the reference: cl_viewmodelfovsurvivor plus
    // viewmodel_x / y / z, and fov_desired for the player's own FOV.

    struct Viewmodel_Values
    {
        float fov = 0.0f;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    Viewmodel_Values s_Viewmodel = {};

    int Api_Viewmodel_Set(lua_State* L)
    {
        const float fov = static_cast<float>(luaL_checknumber(L, 1));
        const float x = static_cast<float>(luaL_optnumber(L, 2, 0.0));
        const float y = static_cast<float>(luaL_optnumber(L, 3, 0.0));
        const float z = static_cast<float>(luaL_optnumber(L, 4, 0.0));

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        const int mask = game::Viewmodel_Set(fov, x, y, z);

        // Only a total failure is an error. One missing convar must not hide a
        // viewmodel that did move, so the answer is a table of what applied.
        if (mask == 0)
            return luaL_error(L, "no viewmodel convar took its value - see the Console tab");

        if ((mask & 1) != 0)
            s_Viewmodel.fov = fov;

        if ((mask & 2) != 0)
            s_Viewmodel.x = x;

        if ((mask & 4) != 0)
            s_Viewmodel.y = y;

        if ((mask & 8) != 0)
            s_Viewmodel.z = z;

        lua_createtable(L, 0, 4);

        lua_pushboolean(L, (mask & 1) != 0);
        lua_setfield(L, -2, "fov");

        lua_pushboolean(L, (mask & 2) != 0);
        lua_setfield(L, -2, "x");

        lua_pushboolean(L, (mask & 4) != 0);
        lua_setfield(L, -2, "y");

        lua_pushboolean(L, (mask & 8) != 0);
        lua_setfield(L, -2, "z");

        return 1;
    }

    int Api_Viewmodel_Reset(lua_State* L)
    {
        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        game::Viewmodel_Reset();

        s_Viewmodel = {};

        return 0;
    }

    int Api_Viewmodel_Get(lua_State* L)
    {
        lua_createtable(L, 0, 4);

        lua_pushnumber(L, s_Viewmodel.fov);
        lua_setfield(L, -2, "fov");

        lua_pushnumber(L, s_Viewmodel.x);
        lua_setfield(L, -2, "x");

        lua_pushnumber(L, s_Viewmodel.y);
        lua_setfield(L, -2, "y");

        lua_pushnumber(L, s_Viewmodel.z);
        lua_setfield(L, -2, "z");

        return 1;
    }

    int Api_Viewmodel_Is_On(lua_State* L)
    {
        lua_pushboolean(L, game::Viewmodel_On() ? 1 : 0);

        return 1;
    }

    int Api_View_Set_Player_Fov(lua_State* L)
    {
        const float degrees = static_cast<float>(luaL_checknumber(L, 1));

        if (!Permit(Script_Perms(L), "patch"))
            return luaL_error(L, "this script did not declare -- @perm patch");

        if (!game::Player_Fov_Set(degrees))
            return luaL_error(L, "fov_desired could not be set - see the Console tab");

        return 0;
    }

    int Api_Patch_List(lua_State* L)
    {
        const char* names[16] = {};
        const int count = game::Patch_Names(names, 16);

        lua_createtable(L, count, 0);

        for (int i = 0; i < count; ++i)
        {
            lua_pushstring(L, names[i]);
            lua_rawseti(L, -2, i + 1);
        }

        return 1;
    }

    int Api_On_Unload(lua_State* L)
    {
        luaL_checktype(L, 1, LUA_TFUNCTION);

        State_Info* const info = Info_Of(L);

        lua_pushvalue(L, 1);

        if (info->unload_ref != LUA_NOREF)
            luaL_unref(L, LUA_REGISTRYINDEX, info->unload_ref);

        info->unload_ref = luaL_ref(L, LUA_REGISTRYINDEX);

        return 0;
    }

    int Api_Read_Only(lua_State* L)
    {
        return luaL_error(L, "the loader's tables are read-only");
    }

    // A read-only view of `table` (at the top of the stack): reads go through
    // __index, writes raise an error.
    void Make_Read_Only(lua_State* L, const char* global, const char* label)
    {
        // stack: real table
        lua_newtable(L);                       // metatable
        lua_pushvalue(L, -2);                  // the real table
        lua_setfield(L, -2, "__index");        // reads go to the real table

        lua_pushcfunction(L, Api_Read_Only);
        lua_setfield(L, -2, "__newindex");     // writes raise

        lua_pushstring(L, label);
        lua_setfield(L, -2, "__metatable");

        // stack: real table, metatable
        lua_newtable(L);                       // proxy
        lua_insert(L, -2);                     // real, proxy, metatable
        lua_setmetatable(L, -2);               // real, proxy
        lua_remove(L, -2);                     // proxy
        lua_setglobal(L, global);
    }

    void Open_Safe_Libraries(lua_State* L)
    {
        // No io, no os, no package, no debug, no coroutine: those libraries are
        // not in this DLL at all. These five are the whole surface.
        luaL_requiref(L, "_G", luaopen_base, 1);
        lua_pop(L, 1);

        luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
        lua_pop(L, 1);

        luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
        lua_pop(L, 1);

        luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
        lua_pop(L, 1);

        luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
        lua_pop(L, 1);
    }

    void Strip_Unsafe_Globals(lua_State* L)
    {
        static const char* const kRemoved[] =
        {
            "dofile", "loadfile", "load", "loadstring", "require",
            "collectgarbage", "module", "io", "os", "package", "debug",
            "coroutine", "arg", "print"
        };

        for (const char* name : kRemoved)
        {
            lua_pushnil(L);
            lua_setglobal(L, name);
        }
    }

    void Register_Api(lua_State* L, Script& script)
    {
        lua_pushstring(L, script.info.name[0] ? script.info.name : script.info.file);
        lua_setfield(L, LUA_REGISTRYINDEX, "iml.name");

        lua_pushstring(L, script.info.perms);
        lua_setfield(L, LUA_REGISTRYINDEX, "iml.perms");

        lua_pushcfunction(L, Api_Log);
        lua_setglobal(L, "log");

        lua_pushcfunction(L, Api_Log);
        lua_setglobal(L, "print");

        lua_newtable(L);
        lua_pushcfunction(L, Api_On_Frame);
        lua_setfield(L, -2, "on_frame");
        lua_pushcfunction(L, Api_On_Command);
        lua_setfield(L, -2, "on_command");
        lua_pushcfunction(L, Api_On_Unload);
        lua_setfield(L, -2, "on_unload");
        Make_Read_Only(L, "hooks", "hooks");   // pops the table

        lua_newtable(L);
        lua_pushcfunction(L, Api_Local);
        lua_setfield(L, -2, "me");

        // `local` is a reserved word, so game.local() cannot be written in a
        // script. The alias stays for game["local"](), the name above is the
        // one to document.
        lua_pushcfunction(L, Api_Local);
        lua_setfield(L, -2, "local");
        lua_pushcfunction(L, Api_Players);
        lua_setfield(L, -2, "players");
        lua_pushcfunction(L, Api_In_Play);
        lua_setfield(L, -2, "in_play");
        Make_Read_Only(L, "game", "game");

        lua_newtable(L);
        lua_pushcfunction(L, Api_Patch_Enable);
        lua_setfield(L, -2, "enable");
        lua_pushcfunction(L, Api_Patch_Disable);
        lua_setfield(L, -2, "disable");
        lua_pushcfunction(L, Api_Patch_Is_On);
        lua_setfield(L, -2, "is_on");
        lua_pushcfunction(L, Api_Patch_List);
        lua_setfield(L, -2, "list");
        Make_Read_Only(L, "patches", "patches");

        lua_newtable(L);
        lua_pushcfunction(L, Api_Feature_Enable);
        lua_setfield(L, -2, "enable");
        lua_pushcfunction(L, Api_Feature_Disable);
        lua_setfield(L, -2, "disable");
        lua_pushcfunction(L, Api_Feature_Is_On);
        lua_setfield(L, -2, "is_on");
        lua_pushcfunction(L, Api_Feature_List);
        lua_setfield(L, -2, "list");
        Make_Read_Only(L, "features", "features");

        lua_newtable(L);
        lua_pushcfunction(L, Api_View_Set_Fov);
        lua_setfield(L, -2, "set_fov");
        lua_pushcfunction(L, Api_View_Set_Offset);
        lua_setfield(L, -2, "set_offset");
        lua_pushcfunction(L, Api_View_Get);
        lua_setfield(L, -2, "get");
        lua_pushcfunction(L, Api_View_Reset);
        lua_setfield(L, -2, "reset");
        lua_pushcfunction(L, Api_View_Set_Player_Fov);
        lua_setfield(L, -2, "set_player_fov");
        Make_Read_Only(L, "view", "view");

        lua_newtable(L);
        lua_pushcfunction(L, Api_Viewmodel_Set);
        lua_setfield(L, -2, "set");
        lua_pushcfunction(L, Api_Viewmodel_Reset);
        lua_setfield(L, -2, "reset");
        lua_pushcfunction(L, Api_Viewmodel_Get);
        lua_setfield(L, -2, "get");
        lua_pushcfunction(L, Api_Viewmodel_Is_On);
        lua_setfield(L, -2, "is_on");
        Make_Read_Only(L, "viewmodel", "viewmodel");

        lua_newtable(L);
        lua_pushstring(L, IML_VERSION);
        lua_setfield(L, -2, "version");
        lua_pushinteger(L, 1);
        lua_setfield(L, -2, "api");
        lua_pushstring(L, LUA_RELEASE);
        lua_setfield(L, -2, "lua");
        Make_Read_Only(L, "iml", "iml");
    }
}

//  Load / unload

namespace
{
    void Fail(Script& script, const std::string& message)
    {
        script.error = message;
        script.info.state = 2;   // disabled: stays visible, stops being called
        console::Write("[%s] error: %s", script.info.file, message.c_str());
    }

    void Close_State(Script& script)
    {
        if (script.state)
        {
            lua_State* const L = script.state;

            // The script's one chance to put things back: whatever it switched
            // on goes off again, even if the user only pressed Unload.
            if (script.sandbox.unload_ref != LUA_NOREF)
            {
                lua_settop(L, 0);
                lua_rawgeti(L, LUA_REGISTRYINDEX, script.sandbox.unload_ref);

                std::string error;

                if (!Protected_Call(L, 0, "on_unload", error))
                    console::Write("[%s] unload: %s", script.info.file, error.c_str());

                lua_settop(L, 0);
            }

            lua_close(L);
            script.state = nullptr;
        }

        script.sandbox.used = 0;
        script.sandbox.frame_ref = LUA_NOREF;
        script.sandbox.command_ref = LUA_NOREF;
        script.sandbox.unload_ref = LUA_NOREF;
    }

    bool Load_Into(Script& script)
    {
        script.error.clear();
        script.info.instructions = 0;
        script.info.calls = 0;

        std::string source;

        if (!Read_File(script.path, source))
        {
            Fail(script, "the file could not be read, or it is larger than 256 KB");

            return false;
        }

        // Whatever the file looks like now is what the watcher compares against.
        script.stamp = File_Stamp(script.path);

        Parse_Manifest(source, script.info);

        lua_State* const L = lua_newstate(Sandbox_Alloc, &script.sandbox);

        if (!L)
        {
            Fail(script, "the state could not be created inside the memory cap");

            return false;
        }

        script.sandbox.used = 0;
        script.sandbox.steps = 0;
        script.sandbox.deadline = GetTickCount64() + kTimeCapMs;
        script.sandbox.frame_ref = LUA_NOREF;
        script.sandbox.command_ref = LUA_NOREF;
        script.sandbox.unload_ref = LUA_NOREF;

        *static_cast<State_Info**>(lua_getextraspace(L)) = &script.sandbox;

        Open_Safe_Libraries(L);
        Strip_Unsafe_Globals(L);
        Register_Api(L, script);

        lua_sethook(L, Sandbox_Hook, LUA_MASKCOUNT, kHookCount);

        script.state = L;

        const std::string chunk = "@" + std::string(script.info.file);

        // "t" = text only: a compiled chunk in a .lua file is refused.
        if (luaL_loadbufferx(L, source.data(), source.size(), chunk.c_str(), "t") != LUA_OK)
        {
            const char* const message = lua_tostring(L, -1);

            Fail(script, message ? message : "the file did not compile");
            lua_pop(L, 1);
            Close_State(script);

            return false;
        }

        Arm_Budget(L);

        lua_pushcfunction(L, Trace_Handler);
        lua_insert(L, 1);

        const int status = lua_pcall(L, 0, 0, 1);

        lua_remove(L, 1);

        if (status != LUA_OK)
        {
            const char* const message = lua_tostring(L, -1);

            Fail(script, message ? message : "the script raised an error while loading");
            lua_pop(L, 1);
            Close_State(script);

            return false;
        }

        script.info.state = 1;

        console::Write("[%s] loaded (%s, %s)", script.info.file,
            script.info.name[0] ? script.info.name : "no name",
            script.info.perms[0] ? script.info.perms : "no permissions");

        return true;
    }

    std::shared_ptr<Script> At(const int index)
    {
        std::lock_guard<std::mutex> lock(g_ListLock);

        if (index < 0 || index >= static_cast<int>(g_Scripts.size()))
            return nullptr;

        return g_Scripts[static_cast<size_t>(index)];
    }
}

void scripts::Init()
{
    if (g_Initialised)
        return;

    g_Initialised = true;

    Build_Folder();

    Refresh();

    console::Write("loader: Internal Mod Loader %s, %s", IML_VERSION, LUA_RELEASE);
    console::Write("loader: scripts folder %s", g_Folder.c_str());
}

const char* scripts::Folder()
{
    return g_Folder.c_str();
}

void scripts::Refresh()
{
    std::lock_guard<std::mutex> lock(g_ListLock);

    // Match by path so a loaded script keeps its state across a refresh.
    std::vector<std::shared_ptr<Script>> next;

    std::error_code error;

    if (!g_Folder.empty())
    {
        for (const auto& entry : std::filesystem::directory_iterator(g_Folder, error))
        {
            if (error)
                break;

            if (!entry.is_regular_file(error) || error)
                continue;

            if (entry.path().extension() != ".lua")
                continue;

            const std::string path = entry.path().string();

            std::shared_ptr<Script> script;

            for (const auto& existing : g_Scripts)
            {
                if (existing && existing->path == path)
                {
                    script = existing;

                    break;
                }
            }

            if (!script)
            {
                script = std::make_shared<Script>();
                script->path = path;
            }

            script->info.file[0] = 0;
            strcpy_s(script->info.file, entry.path().filename().string().c_str());

            const std::uintmax_t size = entry.file_size(error);

            script->info.size = static_cast<int>(error ? 0 : size);

            // A file that has just appeared is not a change to reload: only a
            // save of a file the loader already read is.
            if (script->stamp == 0)
                script->stamp = File_Stamp(path);

            next.push_back(script);
        }
    }

    // Whatever is gone from the folder is unloaded and dropped.
    for (const auto& existing : g_Scripts)
    {
        if (!existing)
            continue;

        const bool kept = std::any_of(next.begin(), next.end(),
            [&](const std::shared_ptr<Script>& item) { return item == existing; });

        if (!kept)
        {
            std::lock_guard<std::mutex> inner(existing->lock);

            Close_State(*existing);
            existing->info.state = 0;
        }
    }

    std::sort(next.begin(), next.end(), [](const std::shared_ptr<Script>& left, const std::shared_ptr<Script>& right)
        {
            return _stricmp(left->info.file, right->info.file) < 0;
        });

    g_Scripts = next;

    console::Write("loader: %d script%s in the folder", static_cast<int>(g_Scripts.size()),
        g_Scripts.size() == 1 ? "" : "s");
}

int scripts::Count()
{
    std::lock_guard<std::mutex> lock(g_ListLock);

    return static_cast<int>(g_Scripts.size());
}

bool scripts::Snapshot(const int index, Info& out)
{
    const std::shared_ptr<Script> script = At(index);

    if (!script)
        return false;

    std::lock_guard<std::mutex> inner(script->lock);

    out = script->info;
    strcpy_s(out.error, script->error.c_str());
    out.state = script->error.empty() ? (script->state != nullptr ? 1 : 0) : 2;

    return true;
}

bool scripts::Load(const int index)
{
    const std::shared_ptr<Script> script = At(index);

    if (!script)
        return false;

    std::lock_guard<std::mutex> inner(script->lock);

    if (script->state)
        return true;

    if (script->info.state == 2)
        script->info.state = 0;

    return Load_Into(*script);
}

void scripts::Unload(const int index)
{
    const std::shared_ptr<Script> script = At(index);

    if (!script)
        return;

    std::lock_guard<std::mutex> inner(script->lock);

    if (!script->state)
        return;

    Close_State(*script);

    script->info.state = 0;
    script->error.clear();

    console::Write("[%s] unloaded", script->info.file);
}

bool scripts::Reload(const int index)
{
    Unload(index);

    return Load(index);
}

void scripts::Reload_All()
{
    const int count = Count();

    for (int i = 0; i < count; ++i)
    {
        Info info = {};

        if (Snapshot(i, info) && info.state != 0)
            Reload(i);
    }
}

void scripts::Shutdown()
{
    std::vector<std::shared_ptr<Script>> list;

    {
        std::lock_guard<std::mutex> lock(g_ListLock);
        list = g_Scripts;
    }

    for (const auto& script : list)
    {
        if (!script)
            continue;

        std::lock_guard<std::mutex> inner(script->lock);

        Close_State(*script);
    }
}

//  Game-thread entry points

namespace
{
    std::vector<std::shared_ptr<Script>> Snapshot_List()
    {
        std::lock_guard<std::mutex> lock(g_ListLock);

        return g_Scripts;
    }
}

void scripts::TickFrame()
{
    if (!game::In_Play())
        return;

    std::vector<std::shared_ptr<Script>> list = Snapshot_List();

    if (list.empty())
        return;

    const ULONGLONG now = GetTickCount64();

    for (const auto& script : list)
    {
        if (!script)
            continue;

        std::lock_guard<std::mutex> inner(script->lock);

        if (!script->state || !script->error.empty() || script->sandbox.frame_ref == LUA_NOREF)
        {
            script->last_tick = now;

            continue;
        }

        lua_State* const L = script->state;

        const double dt = script->last_tick ? static_cast<double>(now - script->last_tick) / 1000.0 : 0.0;

        script->last_tick = now;

        lua_settop(L, 0);
        lua_rawgeti(L, LUA_REGISTRYINDEX, script->sandbox.frame_ref);
        lua_pushnumber(L, dt);

        std::string error;

        script->info.calls += 1;

        if (!Protected_Call(L, 1, "on_frame", error))
        {
            lua_settop(L, 0);
            Fail(*script, error);

            continue;
        }

        lua_settop(L, 0);

        script->info.instructions = script->sandbox.steps;
    }
}

void scripts::TickCommand(ImlCommand& cmd)
{
    if (!game::In_Play())
        return;

    std::vector<std::shared_ptr<Script>> list = Snapshot_List();

    if (list.empty())
        return;

    for (const auto& script : list)
    {
        if (!script)
            continue;

        std::lock_guard<std::mutex> inner(script->lock);

        if (!script->state || !script->error.empty() || script->sandbox.command_ref == LUA_NOREF)
            continue;

        lua_State* const L = script->state;

        lua_settop(L, 0);

        // The command table goes on first, so a kept copy survives the call.
        lua_createtable(L, 0, 9);

        lua_pushinteger(L, cmd.number);
        lua_setfield(L, -2, "number");

        lua_pushinteger(L, cmd.tick);
        lua_setfield(L, -2, "tick");

        lua_pushnumber(L, cmd.pitch);
        lua_setfield(L, -2, "pitch");

        lua_pushnumber(L, cmd.yaw);
        lua_setfield(L, -2, "yaw");

        lua_pushnumber(L, cmd.roll);
        lua_setfield(L, -2, "roll");

        lua_pushnumber(L, cmd.forward);
        lua_setfield(L, -2, "forward");

        lua_pushnumber(L, cmd.side);
        lua_setfield(L, -2, "side");

        lua_pushnumber(L, cmd.up);
        lua_setfield(L, -2, "up");

        lua_pushinteger(L, cmd.buttons);
        lua_setfield(L, -2, "buttons");

        lua_rawgeti(L, LUA_REGISTRYINDEX, script->sandbox.command_ref);   // 2: function
        lua_pushvalue(L, 1);                                              // 3: argument

        std::string error;

        script->info.calls += 1;

        if (!Protected_Call(L, 1, "on_command", error))
        {
            lua_settop(L, 0);
            Fail(*script, error);

            continue;
        }

        // The kept copy is the whole stack now: read back only own fields.
        lua_getfield(L, 1, "pitch");
        if (lua_isnumber(L, -1))
            cmd.pitch = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "yaw");
        if (lua_isnumber(L, -1))
            cmd.yaw = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "roll");
        if (lua_isnumber(L, -1))
            cmd.roll = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "forward");
        if (lua_isnumber(L, -1))
            cmd.forward = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "side");
        if (lua_isnumber(L, -1))
            cmd.side = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "up");
        if (lua_isnumber(L, -1))
            cmd.up = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_getfield(L, 1, "buttons");
        if (lua_isnumber(L, -1))
            cmd.buttons = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        lua_settop(L, 0);

        script->info.instructions = script->sandbox.steps;
    }
}

//  Keys and the file watcher
//
//  Both run on the window's thread, never on the game's: a file check has no
//  business in a frame that is drawing a horde. Each one takes the same lock a
//  game-side call takes, so a script is never closed while Lua is inside it.

namespace
{
    bool          g_Auto_Reload = true;
    int           g_Capture = -1;                 // index waiting for a key
    unsigned char g_Key_Was_Down[256] = {};

    void Fill_Key_Name(const int vk, char* out, const size_t size)
    {
        out[0] = 0;

        if (vk <= 0)
        {
            strcpy_s(out, size, "none");

            return;
        }

        const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
        wchar_t wide[64] = {};

        if (GetKeyNameTextW(static_cast<LONG>(scan) << 16, wide, 64) > 0 &&
            WideCharToMultiByte(CP_ACP, 0, wide, -1, out, static_cast<int>(size), nullptr, nullptr) > 0)
        {
            return;
        }

        sprintf_s(out, size, "VK %d", vk);
    }

    void Toggle(const int index)
    {
        scripts::Info info = {};

        if (!scripts::Snapshot(index, info))
            return;

        if (info.state == 1)
        {
            scripts::Unload(index);

            return;
        }

        console::Write("bind: %s switched on", info.file);

        scripts::Load(index);
    }
}

void scripts::Set_Bind(const int index, const int vk)
{
    const std::shared_ptr<Script> script = At(index);

    if (!script)
        return;

    std::lock_guard<std::mutex> inner(script->lock);

    script->info.bind = vk;
    Fill_Key_Name(vk, script->info.bind_key, sizeof(script->info.bind_key));

    console::Write("bind: %s -> %s", script->info.file, script->info.bind_key);
}

void scripts::Begin_Capture(const int index)
{
    // Whatever is held right now must not count as the new key.
    for (int vk = 0; vk < 256; ++vk)
        g_Key_Was_Down[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0 ? 1 : 0;

    g_Capture = index;
}

int scripts::Capturing()
{
    return g_Capture;
}

void scripts::Cancel_Capture()
{
    g_Capture = -1;
}

void scripts::Set_Auto_Reload(const bool on)
{
    g_Auto_Reload = on;
}

bool scripts::Auto_Reload()
{
    return g_Auto_Reload;
}

void scripts::Poll_Keys()
{
    unsigned char down[256] = {};
    bool pressed = false;

    for (int vk = 8; vk < 256; ++vk)   // mouse buttons are not bindable yet
    {
        down[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0 ? 1 : 0;

        if (down[vk] != 0 && g_Key_Was_Down[vk] == 0)
            pressed = true;
    }

    const int capturing = g_Capture;

    if (capturing >= 0)
    {
        if (pressed)
        {
            for (int vk = 8; vk < 256; ++vk)
            {
                if (down[vk] == 0 || g_Key_Was_Down[vk] != 0)
                    continue;

                if (vk == VK_ESCAPE)
                    console::Write("bind: cancelled");
                else
                    Set_Bind(capturing, vk);

                g_Capture = -1;

                break;
            }
        }
    }
    else if (pressed)
    {
        const int count = Count();

        for (int i = 0; i < count; ++i)
        {
            Info info = {};

            if (!Snapshot(i, info) || info.bind <= 0)
                continue;

            // A key that is held down switches once, not once per frame.
            if (down[info.bind] != 0 && g_Key_Was_Down[info.bind] == 0)
                Toggle(i);
        }
    }

    memcpy(g_Key_Was_Down, down, sizeof(g_Key_Was_Down));
}

void scripts::Poll_Watch()
{
    if (!g_Auto_Reload)
        return;

    static ULONGLONG next_check = 0;

    const ULONGLONG now = GetTickCount64();

    if (now < next_check)
        return;

    next_check = now + 400;   // twice a second is enough for a text editor

    const int count = Count();

    for (int i = 0; i < count; ++i)
    {
        const std::shared_ptr<Script> script = At(i);

        if (!script)
            continue;

        const ULONGLONG stamp = File_Stamp(script->path);

        if (stamp == 0)
            continue;

        std::lock_guard<std::mutex> inner(script->lock);

        if (script->stamp == 0 || stamp == script->stamp)
        {
            script->stamp = stamp;

            continue;
        }

        script->stamp = stamp;

        // A save is not a command: a script you never switched on stays off.
        // One that is running, or one that failed, is read again.
        if (!script->state && script->error.empty())
            continue;

        console::Write("[%s] file changed, loading it again", script->info.file);

        if (script->state)
            Close_State(*script);   // on_unload runs, so the game is put back

        script->info.state = 0;
        script->error.clear();

        Load_Into(*script);
    }
}
