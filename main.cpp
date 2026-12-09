//
// The standalone window.
//
// IML creates its own Win32 window and its own D3D9 device. It never hooks the
// game's Present, so the loader cannot break or slow the game's rendering: if
// this window is closed, hidden, or its device fails, the game does not notice.
//

#include "iml.hpp"

#include <d3d9.h>

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

namespace
{
    HWND g_Window = nullptr;
    IDirect3DDevice9* g_Device = nullptr;
    volatile bool g_Running = true;

    const char* const kWindowClass = "IML_Window";
    const char* const kWindowTitle = "Internal Mod Loader - Left 4 Dead 2";

    LRESULT CALLBACK Wnd_Proc(HWND hwnd, const UINT message, const WPARAM wparam, const LPARAM lparam)
    {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam) != 0)
            return 1;

        switch (message)
        {
        case WM_CLOSE:
            // Closing hides it: INSERT brings it back, and the game keeps running.
            ui::Set_Visible(false);
            ShowWindow(hwnd, SW_HIDE);

            return 0;

        case WM_DESTROY:
            g_Running = false;

            return 0;

        case WM_SYSCOMMAND:
            if ((wparam & 0xFFF0) == SC_KEYMENU)
                return 0;

            break;

        default:
            break;
        }

        return DefWindowProcA(hwnd, message, wparam, lparam);
    }

    bool Create_Window(const HINSTANCE instance)
    {
        WNDCLASSEXA wc = {};

        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = Wnd_Proc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClass;

        if (RegisterClassExA(&wc) == 0)
            return false;

        // No resize frame on purpose: a fixed client area means no device reset.
        g_Window = CreateWindowExA(0, kWindowClass, kWindowTitle,
            WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 1160, 740,
            nullptr, nullptr, instance, nullptr);

        return g_Window != nullptr;
    }

    bool Create_Device()
    {
        IDirect3D9* const d3d = Direct3DCreate9(D3D_SDK_VERSION);

        if (!d3d)
            return false;

        D3DPRESENT_PARAMETERS present = {};

        present.Windowed = TRUE;
        present.SwapEffect = D3DSWAPEFFECT_DISCARD;
        present.BackBufferFormat = D3DFMT_UNKNOWN;
        present.BackBufferCount = 1;
        present.hDeviceWindow = g_Window;
        present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

        HRESULT result = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_Window,
            D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, &g_Device);

        if (FAILED(result))
        {
            result = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_Window,
                D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, &g_Device);
        }

        d3d->Release();

        return SUCCEEDED(result) && g_Device != nullptr;
    }

    void Setup_Style()
    {
        ImGui::GetIO().IniFilename = nullptr;   // never write imgui.ini anywhere

        ImGuiStyle& style = ImGui::GetStyle();

        style.WindowRounding = 0.0f;
        style.ChildRounding = 6.0f;
        style.FrameRounding = 4.0f;
        style.GrabRounding = 4.0f;
        style.WindowPadding = ImVec2(16.0f, 14.0f);
        style.FramePadding = ImVec2(8.0f, 4.0f);
        style.ItemSpacing = ImVec2(8.0f, 7.0f);
        style.ChildBorderSize = 1.0f;

        ImVec4* const colours = style.Colors;

        colours[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.07f, 0.08f, 1.00f);
        colours[ImGuiCol_ChildBg] = ImVec4(0.10f, 0.10f, 0.11f, 1.00f);
        colours[ImGuiCol_Border] = ImVec4(0.20f, 0.20f, 0.22f, 1.00f);
        colours[ImGuiCol_FrameBg] = ImVec4(0.15f, 0.15f, 0.17f, 1.00f);
        colours[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.20f, 0.23f, 1.00f);
        colours[ImGuiCol_Button] = ImVec4(0.16f, 0.16f, 0.18f, 1.00f);
        colours[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.26f, 0.30f, 1.00f);
        colours[ImGuiCol_ButtonActive] = ImVec4(0.32f, 0.32f, 0.36f, 1.00f);
        colours[ImGuiCol_Header] = ImVec4(0.18f, 0.18f, 0.21f, 1.00f);
        colours[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.26f, 0.30f, 1.00f);
        colours[ImGuiCol_HeaderActive] = ImVec4(0.32f, 0.32f, 0.36f, 1.00f);
        colours[ImGuiCol_Text] = ImVec4(0.92f, 0.92f, 0.92f, 1.00f);
        colours[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.55f, 0.58f, 1.00f);
    }

    DWORD WINAPI Game_Hook_Thread(void*)
    {
        // The modules come up on their own schedule. Try, wait, try again; the
        // window is already usable while this is running.
        while (g_Running)
        {
            if (game::Start())
                break;

            Sleep(2000);
        }

        return 0;
    }

    DWORD WINAPI Run(void* parameter)
    {
        const HINSTANCE instance = static_cast<HINSTANCE>(parameter);

        if (!Create_Window(instance))
            return 1;

        if (!Create_Device())
        {
            MessageBoxA(nullptr, "IML could not create a Direct3D 9 device.", "Internal Mod Loader", MB_ICONERROR);
            DestroyWindow(g_Window);

            return 1;
        }

        ImGui::CreateContext();
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

        ImGui_ImplWin32_Init(g_Window);
        ImGui_ImplDX9_Init(g_Device);

        Setup_Style();

        scripts::Init();

        CreateThread(nullptr, 0, Game_Hook_Thread, nullptr, 0, nullptr);

        ShowWindow(g_Window, SW_SHOW);
        UpdateWindow(g_Window);

        while (g_Running)
        {
            MSG message = {};

            while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE) != 0)
            {
                TranslateMessage(&message);
                DispatchMessageA(&message);
            }

            if ((GetAsyncKeyState(VK_INSERT) & 1) != 0)
            {
                const bool show = !ui::Visible();

                ui::Set_Visible(show);
                ShowWindow(g_Window, show ? SW_SHOW : SW_HIDE);
            }

            // Both work while the window is hidden: a bound key is there to be
            // used while you play, and a saved file needs no window at all.
            scripts::Poll_Keys();
            scripts::Poll_Watch();

            if (IsWindowVisible(g_Window) == 0)
            {
                Sleep(10);   // short, so a quick tap on a bound key is not missed

                continue;
            }

            ImGui_ImplDX9_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();

            ui::Draw();

            ImGui::EndFrame();
            ImGui::Render();

            g_Device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_RGBA(12, 12, 13, 255), 1.0f, 0);
            g_Device->BeginScene();

            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());

            g_Device->EndScene();
            g_Device->Present(nullptr, nullptr, nullptr, nullptr);

            Sleep(1);
        }

        scripts::Shutdown();

        ImGui_ImplDX9_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();

        if (g_Device)
        {
            g_Device->Release();
            g_Device = nullptr;
        }

        DestroyWindow(g_Window);

        return 0;
    }
}

BOOL WINAPI DllMain(const HINSTANCE instance, const DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);

        CreateThread(nullptr, 0, Run, instance, 0, nullptr);
    }

    return TRUE;
}
