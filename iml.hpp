//
// Internal Mod Loader (IML) - a Lua modding core for Left 4 Dead 2.
//
// The shape of the thing:
//
//   * main.cpp    owns the standalone window (own Win32 window, own D3D9
//                 device, own ImGui context). The game's device is never
//                 touched, so the loader cannot break the game's rendering.
//   * game.cpp    the internal half: signature scan, two detours, player
//                 reads. Everything fails closed - a signature that stops
//                 resolving leaves scripts unable to hook, not the game
//                 broken.
//   * scripts.cpp the Lua side: one sandboxed lua_State per script, a memory
//                 cap, an instruction cap, a time cap, and an API that only
//                 ever passes numbers, strings and tables.
//   * ui.cpp      the window's body.
//
// The promise this code makes is the one that matters for a community loader:
// a script cannot touch the file system, cannot start a process, cannot reach
// the network, cannot read or write game memory directly, and cannot freeze
// the game even if it is a deliberate infinite loop. See README.md for how each
// of those is enforced, and for what a script writer may use.
//

#pragma once

#include <windows.h>
#include <cstdint>
#include <cstddef>

#define IML_VERSION "0.1.0"

// One player, copied game-side. Scripts only ever see a plain table made from
// this; the pointer to the entity never crosses into Lua.
struct ImlPlayer
{
    int   index;    // entity index, 1..32
    int   alive;    // 1 = alive
    int   health;
    int   team;     // 2 = survivor, 3 = infected, 0 = none
    float x, y, z;  // world origin, game units
};

// One user command. The writable half is pitch/yaw/roll, forward/side/up and
// buttons; the loader writes those back and clamps them, nothing else.
struct ImlCommand
{
    int   number;
    int   tick;
    float pitch, yaw, roll;
    float forward, side, up;
    int   buttons;
};

//  Console - a fixed ring of text lines, written game-side and drawn by the
//  window. Every write is one lock and one vsnprintf.
namespace console
{
    void Write(const char* format, ...);
    int  Count();                 // lines held, oldest first
    const char* Line(int index);  // nullptr when the index is out of range
    void Clear();
}

//  Scripts - discovery, sandbox, load/unload, and the two game entry points.
namespace scripts
{
    struct Info
    {
        char  file[96];        // auto_pistol.lua
        char  name[96];        // -- @name
        char  author[64];      // -- @author
        char  api[16];         // -- @api
        char  perms[64];       // -- @perm, comma separated
        char  error[512];      // last error, empty when healthy
        int   bind;            // virtual-key code that switches it, 0 = none
        char  bind_key[32];    // "F1", "none"
        int   size;            // source bytes
        int   state;           // 0 = unloaded, 1 = loaded, 2 = disabled by an error
        long long instructions; // steps used by the last call
        long long calls;        // entries since load
    };

    void Init();             // find the scripts folder next to the DLL, list it
    void Refresh();          // re-scan the folder, keep the states of known files
    int  Count();
    bool Snapshot(int index, Info& out);
    bool Load(int index);
    void Unload(int index);
    bool Reload(int index);
    void Reload_All();

    // Window thread only. Both are cheap and safe to call every frame.
    void Poll_Keys();              // edge-detects the bound keys
    void Poll_Watch();             // loads again a script whose file changed
    void Set_Bind(int index, int vk);   // 0 clears the bind
    void Begin_Capture(int index); // the next key pressed becomes the bind
    int  Capturing();              // the index waiting for a key, or -1
    void Cancel_Capture();
    void Set_Auto_Reload(bool on);
    bool Auto_Reload();

    const char* Folder();
    void Shutdown();

    // Game thread only. CL_Move drives TickFrame, the command detour drives
    // TickCommand; both are no-ops until something is loaded.
    void TickFrame();

    struct Command
    {
        int   number;
        int   tick;
        float pitch, yaw, roll;
        float forward, side, up;
        int   buttons;
    };

    void TickCommand(ImlCommand& cmd);
}

//  Game - the internal half.
namespace game
{
    bool Start();     // scan + hook; call again after a failure, it is idempotent
    bool Hooks_Ready();
    const char* Last_Problem();   // why Start failed, for the Home tab
    bool In_Play();
    int  Local(ImlPlayer& out);
    int  Players(ImlPlayer* out, int max);

    // Loader-owned patches. A script names one; it never names an address,
    // a module or a byte. The table of patches, and every address in it, live
    // in game.cpp.
    bool Patch_Enable(const char* name);
    bool Patch_Disable(const char* name);
    bool Patch_On(const char* name);
    int  Patch_Names(const char** out, int max);

    // Loader-owned features (detours). Same rule as the patches: a script
    // names one, and can never point a hook anywhere.
    bool Feature_Enable(const char* name);
    bool Feature_Disable(const char* name);
    bool Feature_On(const char* name);
    int  Feature_Names(const char** out, int max);

    // Advanced view: one FOV number plus a camera position offset, all clamped
    // here. 0 means "leave what the game chose".
    void View_Set_Fov(float degrees);
    void View_Set_Offset(float x, float y, float z);
    void View_Get(float* fov, float* x, float* y, float* z);

    // Convar-backed view controls, the same route the reference cheat uses:
    // fov_desired, cl_viewmodelfovsurvivor and viewmodel_x / y / z. The
    // original values are saved on the first write and put back on reset.
    bool Player_Fov_Set(float degrees);          // 0 = put the original back
    // Returns a bitmask of what actually took the value: 1 fov, 2 x, 4 y, 8 z.
    int  Viewmodel_Set(float fov, float x, float y, float z);
    bool Viewmodel_Reset();
    bool Viewmodel_On();

    void Shutdown();
}

//  Window body.
namespace ui
{
    void Draw();
    bool Visible();
    void Toggle();
    void Set_Visible(bool visible);
}
