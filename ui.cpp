//
// The window body. Plain ImGui, drawn on IML's own D3D9 device in IML's own
// window, so nothing here can affect the game's frame.
//

#include "iml.hpp"

#include <shellapi.h>

#include <cstring>
#include <string>

#include "imgui.h"
#include "lua.hpp"

namespace
{
    int g_Tab = 0;
    bool g_Follow_Tail = true;
    bool g_Visible = true;

    const char* const kTabs[] = { "Home", "Scripts", "Console", "Settings", "About" };

    const char* const kModPage = "https://www.nexusmods.com/games/left4dead2/mods/639";

    ImU32 Status_Colour(const int state)
    {
        if (state == 1)
            return IM_COL32(120, 200, 120, 255);

        if (state == 2)
            return IM_COL32(230, 110, 110, 255);

        return IM_COL32(140, 140, 140, 255);
    }

    const char* Status_Text(const int state)
    {
        if (state == 1)
            return "Loaded";

        if (state == 2)
            return "Error";

        return "Unloaded";
    }

    void Draw_Home()
    {
        ImGui::TextUnformatted("Internal Mod Loader");
        ImGui::SameLine();
        ImGui::TextDisabled("%s  -  %s", IML_VERSION, LUA_RELEASE);
        ImGui::Spacing();

        ImGui::TextWrapped("Beyond VPKs. Load, unload and reload Lua scripts while the game runs. "
            "Every script is sandboxed: no file system, no processes, no network, no direct memory. "
            "A script that loops forever is stopped before it can cost a frame.");

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const bool ready = game::Hooks_Ready();

        ImGui::TextUnformatted("Game hooks");
        ImGui::SameLine(150.0f);

        if (ready)
            ImGui::TextColored(ImVec4(0.47f, 0.78f, 0.47f, 1.0f), "ready");
        else
            ImGui::TextColored(ImVec4(0.90f, 0.43f, 0.43f, 1.0f), "not ready - %s", game::Last_Problem());

        ImGui::TextUnformatted("In a level");
        ImGui::SameLine(150.0f);
        ImGui::TextUnformatted(game::In_Play() ? "yes" : "no");

        int loaded = 0;
        const int installed = scripts::Count();

        for (int i = 0; i < installed; ++i)
        {
            scripts::Info info = {};

            if (scripts::Snapshot(i, info) && info.state == 1)
                loaded += 1;
        }

        ImGui::TextUnformatted("Scripts");
        ImGui::SameLine(150.0f);
        ImGui::Text("%d installed, %d loaded", installed, loaded);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextDisabled("What a script may ask for");
        ImGui::BulletText("hooks.on_frame(fn)    - once per engine frame          -- @perm frame");
        ImGui::BulletText("hooks.on_command(fn)  - once per user command          -- @perm command");
        ImGui::BulletText("game.local(), game.players(), game.in_play()");
        ImGui::BulletText("log(...) / print(...) - the Console tab");
    }

    void Draw_Scripts()
    {
        ImGui::TextUnformatted("Installed scripts");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 150.0f);
        ImGui::TextDisabled("%s", scripts::Folder());

        ImGui::Spacing();

        const int count = scripts::Count();

        if (count == 0)
        {
            ImGui::TextDisabled("No .lua files in the scripts folder.");
            ImGui::TextDisabled("Drop a script there and press Refresh on the Settings tab.");

            return;
        }

        ImGui::BeginChild("script_list", ImVec2(0, 0), ImGuiChildFlags_None);

        for (int i = 0; i < count; ++i)
        {
            scripts::Info info = {};

            if (!scripts::Snapshot(i, info))
                continue;

            ImGui::PushID(i);

            ImGui::BeginChild("card", ImVec2(0, info.error[0] ? 140.0f : 112.0f), ImGuiChildFlags_Borders);

            ImGui::TextUnformatted(info.file);

            const ImVec2 dot(ImGui::GetCursorScreenPos().x + 4.0f, ImGui::GetCursorScreenPos().y + 6.0f);
            ImGui::Dummy(ImVec2(8.0f, 12.0f));
            ImGui::SameLine();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Status_Colour(info.state)), "%s", Status_Text(info.state));

            if (info.author[0])
            {
                ImGui::SameLine();
                ImGui::TextDisabled("  by %s", info.author);
            }

            if (info.perms[0])
            {
                ImGui::SameLine();
                ImGui::TextDisabled("  [%s]", info.perms);
            }

            if (info.state == 1)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("  %lld calls, %lld instructions", info.calls, info.instructions);
            }

            ImGui::GetWindowDrawList()->AddCircleFilled(dot, 3.0f, Status_Colour(info.state));

            if (info.error[0])
                ImGui::TextWrapped("%s", info.error);

            ImGui::Spacing();

            const float width = 110.0f;
            const float bind_width = 104.0f;
            const float total = width + bind_width + 8.0f;

            // Aligned to the card's own right edge, on a row of its own. The
            // text above cannot push these off the card, whatever its length.
            const float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

            if (right_edge > total)
                ImGui::SetCursorPosX(right_edge - total);

            const bool waiting = scripts::Capturing() == i;

            if (ImGui::Button(waiting ? "press a key" : (info.bind > 0 ? info.bind_key : "Bind key"),
                ImVec2(bind_width, 0)))
            {
                if (waiting)
                    scripts::Cancel_Capture();
                else
                    scripts::Begin_Capture(i);
            }

            if (ImGui::IsItemHovered())
            {
                if (info.bind > 0)
                    ImGui::SetTooltip("%s switches this script on and off. Right-click clears it.", info.bind_key);
                else
                    ImGui::SetTooltip("Pick a key that switches this script on and off while you play.");
            }

            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
            {
                scripts::Cancel_Capture();
                scripts::Set_Bind(i, 0);
            }

            ImGui::SameLine();

            if (info.state == 1)
            {
                if (ImGui::Button("Unload", ImVec2(width, 0)))
                    scripts::Unload(i);
            }
            else
            {
                if (ImGui::Button(info.state == 2 ? "Retry" : "Load", ImVec2(width, 0)))
                    scripts::Load(i);
            }

            ImGui::EndChild();
            ImGui::PopID();
        }

        ImGui::EndChild();
    }

    void Draw_Console()
    {
        if (ImGui::Button("Clear"))
        {
            console::Clear();
            g_Follow_Tail = true;
        }

        ImGui::SameLine();

        if (ImGui::Button("Reload all"))
            scripts::Reload_All();

        ImGui::SameLine();
        ImGui::Checkbox("Follow", &g_Follow_Tail);

        ImGui::Separator();

        ImGui::BeginChild("console_lines", ImVec2(0, 0), ImGuiChildFlags_Borders);

        const int lines = console::Count();

        for (int i = 0; i < lines; ++i)
        {
            const char* const line = console::Line(i);

            if (line)
                ImGui::TextUnformatted(line);
        }

        if (g_Follow_Tail && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f)
            ImGui::SetScrollHereY(1.0f);

        ImGui::EndChild();
    }

    void Draw_Settings()
    {
        ImGui::TextUnformatted("Scripts folder");
        ImGui::SameLine(150.0f);
        ImGui::TextDisabled("%s", scripts::Folder());

        if (ImGui::Button("Refresh"))
            scripts::Refresh();

        ImGui::SameLine();

        if (ImGui::Button("Reload all"))
            scripts::Reload_All();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        bool auto_reload = scripts::Auto_Reload();

        if (ImGui::Checkbox("Load a script again when you save its file", &auto_reload))
            scripts::Set_Auto_Reload(auto_reload);

        ImGui::TextDisabled("Only a script that is on, or one that failed, is loaded again.");

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextUnformatted("Menu key");
        ImGui::SameLine(150.0f);
        ImGui::TextDisabled("INSERT");

        ImGui::TextUnformatted("Version");
        ImGui::SameLine(150.0f);
        ImGui::TextDisabled("%s", IML_VERSION);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextDisabled("Limits, per script");
        ImGui::BulletText("memory       8 MB");
        ImGui::BulletText("instructions 200,000 per call");
        ImGui::BulletText("time         3 ms per call");
        ImGui::BulletText("source       256 KB");
    }

    void Draw_About()
    {
        ImGui::TextUnformatted("Internal Mod Loader");
        ImGui::TextDisabled("%s - %s", IML_VERSION, LUA_RELEASE);

        ImGui::Spacing();

        ImGui::TextWrapped("A Lua modding core for Left 4 Dead 2: an internal C++ core with an "
            "embedded Lua engine, managed from this standalone window.");

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextDisabled("Mod page");

        // The address is on screen, so a copy and paste works even if the
        // browser does not open.
        ImGui::TextUnformatted(kModPage);
        ImGui::SameLine();

        if (ImGui::SmallButton("Open"))
            ShellExecuteA(nullptr, "open", kModPage, nullptr, nullptr, SW_SHOWNORMAL);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextDisabled("Safety, by construction");
        ImGui::BulletText("io, os, package and debug are not compiled into the loader");
        ImGui::BulletText("no path, no socket, no process call reaches a script");
        ImGui::BulletText("one lua_State per script, memory and instruction caps");
        ImGui::BulletText("text chunks only, so bytecode cannot be smuggled in");
        ImGui::BulletText("the loader's tables are read-only to scripts");
    }
}

void ui::Draw()
{
    const float footer = ImGui::GetTextLineHeightWithSpacing() + 10.0f;

    const ImGuiViewport* const viewport = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    ImGui::Begin("Internal Mod Loader", nullptr,
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);

    // Header
    ImGui::TextUnformatted("Internal Mod Loader");
    ImGui::SameLine();
    ImGui::TextDisabled("Left 4 Dead 2 - Script Manager");

    ImGui::Separator();
    ImGui::Spacing();

    // Left nav
    ImGui::BeginChild("nav", ImVec2(150.0f, ImGui::GetContentRegionAvail().y - footer - 10.0f), ImGuiChildFlags_None);

    for (int i = 0; i < 5; ++i)
    {
        if (ImGui::Selectable(kTabs[i], g_Tab == i))
            g_Tab = i;
    }

    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("body", ImVec2(0, ImGui::GetContentRegionAvail().y - footer - 10.0f), ImGuiChildFlags_None);

    switch (g_Tab)
    {
    case 0: Draw_Home(); break;
    case 1: Draw_Scripts(); break;
    case 2: Draw_Console(); break;
    case 3: Draw_Settings(); break;
    default: Draw_About(); break;
    }

    ImGui::EndChild();

    ImGui::Separator();

    int loaded = 0;
    const int installed = scripts::Count();

    for (int i = 0; i < installed; ++i)
    {
        scripts::Info info = {};

        if (scripts::Snapshot(i, info) && info.state == 1)
            loaded += 1;
    }

    ImGui::TextDisabled("IML v%s - %s", IML_VERSION, LUA_RELEASE);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 210.0f);
    ImGui::TextDisabled("%d scripts installed - %d loaded", installed, loaded);

    ImGui::End();
}

bool ui::Visible()
{
    return g_Visible;
}

void ui::Toggle()
{
    g_Visible = !g_Visible;
}

void ui::Set_Visible(const bool visible)
{
    g_Visible = visible;
}
