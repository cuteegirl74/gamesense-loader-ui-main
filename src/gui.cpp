#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shldisp.h>
#include <servprov.h>
#include <shlguid.h>

#include "gui.h"

#include <imgui_internal.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
    
    constexpr const char* valid_username = "lol";
    constexpr const char* valid_password = "faggot";
    constexpr int cs2_app_id = 730;
    constexpr DWORD steam_restart_wait_ms = 10000;
    constexpr DWORD close_after_cs2_ms = 20000;        
    constexpr DWORD cs2_wait_timeout_ms = 5 * 60 * 1000;
    constexpr ULONGLONG session_length_ms = 3 * 60 * 1000;

    namespace col
    {
        constexpr ImU32 black   = IM_COL32(0, 0, 0, 255);
        constexpr ImU32 edge    = IM_COL32(60, 60, 60, 255);
        constexpr ImU32 border  = IM_COL32(40, 40, 40, 255);
        constexpr ImU32 outline = IM_COL32(48, 48, 48, 255);
        constexpr ImU32 bg      = IM_COL32(20, 20, 20, 255);
        constexpr ImU32 dots    = IM_COL32(15, 15, 15, 255);
        constexpr ImU32 group   = IM_COL32(23, 23, 23, 255);
        constexpr ImU32 header  = IM_COL32(26, 26, 26, 255);
        constexpr ImU32 panel   = IM_COL32(35, 35, 35, 255);
        constexpr ImU32 text    = IM_COL32(193, 193, 193, 255);
        constexpr ImU32 muted   = IM_COL32(173, 173, 173, 255);
        constexpr ImU32 accent  = IM_COL32(123, 194, 21, 255);
        constexpr ImU32 pink    = IM_COL32(248, 227, 232, 255);
        constexpr ImU32 blue    = IM_COL32(173, 216, 250, 255); // errors
    }

    enum class page { login, main };

    struct entry
    {
        std::string text;
        bool highlight = false;
        bool error = false;
    };

    ID3D11Device* device;
    ComPtr<ID3D11ShaderResourceView> pattern, icon;
    ImFont* regular;
    ImFont* bold;

    page current = page::login;
    char username[32];
    char password[64];
    std::vector<entry> status;
    std::mutex status_mutex;
    std::atomic<bool> loading{ false };
    const char* login_error;      // message under the login boxes, null when none
    int check_stage;              // 0 = normal login, 1 = checking credentials, 2 = checking verification code
    ULONGLONG check_end;
    constexpr ULONGLONG check_duration_ms = 1500;
    ULONGLONG session_end;
    bool session_paused;
    std::atomic<bool> close_requested{ false };
    std::string updated_text = "Updated";

    void log(std::string text, bool highlight = false, bool error = false)
    {
        std::lock_guard lock(status_mutex);
        status.push_back({ std::move(text), highlight, error });
    }

    bool process_running(const wchar_t* name)
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return false;

        bool found = false;
        PROCESSENTRY32W pe{ sizeof(pe) };
        for (bool ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
            found = _wcsicmp(pe.szExeFile, name) == 0;

        CloseHandle(snap);
        return found;
    }

    bool steam_running()
    {
        return process_running(L"steam.exe");
    }

    std::wstring steam_path()
    {
        wchar_t buf[MAX_PATH]{};
        DWORD size = sizeof(buf);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
            return buf;
        return {};
    }


    // Starts a program through the desktop shell, so it runs at normal (non-admin)
    // privileges even though this loader is elevated. Falls back to a normal launch.
    void run_unelevated(const std::wstring& file, const wchar_t* args, int show)
    {
        bool ok = false;
        bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));

        do
        {
            ComPtr<IShellWindows> windows;
            if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))))
                break;

            VARIANT loc{}, empty{};
            loc.vt = VT_I4;
            loc.lVal = CSIDL_DESKTOP;
            long hwnd = 0;
            ComPtr<IDispatch> disp;
            if (FAILED(windows->FindWindowSW(&loc, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp)) || !disp)
                break;

            ComPtr<IServiceProvider> provider;
            ComPtr<IShellBrowser> browser;
            ComPtr<IShellView> view;
            ComPtr<IDispatch> background;
            ComPtr<IShellFolderViewDual> folder_view;
            ComPtr<IDispatch> app;
            ComPtr<IShellDispatch2> shell;

            if (FAILED(disp.As(&provider))
                || FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)))
                || FAILED(browser->QueryActiveShellView(&view))
                || FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background)))
                || FAILED(background.As(&folder_view))
                || FAILED(folder_view->get_Application(&app))
                || FAILED(app.As(&shell)))
                break;

            BSTR file_b = SysAllocString(file.c_str());
            VARIANT v_args{}, v_dir{}, v_op{}, v_show{};
            v_args.vt = VT_BSTR;
            v_args.bstrVal = SysAllocString(args);
            v_show.vt = VT_I4;
            v_show.lVal = show;

            ok = SUCCEEDED(shell->ShellExecute(file_b, v_args, v_dir, v_op, v_show));

            SysFreeString(file_b);
            SysFreeString(v_args.bstrVal);
        } while (false);

        if (com)
            CoUninitialize();

        if (!ok)
            ShellExecuteW(nullptr, L"open", file.c_str(), args, nullptr, show);
    }

    void restart_steam_and_launch()
    {
        std::wstring steam = steam_path();
        if (steam.empty())
        {
            log("Steam install not found", true, true);
            loading = false;
            return;
        }

        if (steam_running())
        {
            log("Closing steam", true);
            run_unelevated(steam, L"-shutdown", SW_HIDE);
            log("Waiting");
            Sleep(steam_restart_wait_ms);

            if (steam_running())
            {
                log("Steam still open forcing shutdown");
                ShellExecuteW(nullptr, L"open", L"taskkill", L"/F /IM steam.exe", nullptr, SW_HIDE);
                Sleep(2000);
            }
        }

        log("Opening steam and launching cs2");
        std::wstring args = L"-dev -applaunch " + std::to_wstring(cs2_app_id);
        run_unelevated(steam, args.c_str(), SW_SHOWNORMAL);
        log("waiting for cs2");
        for (DWORD waited = 0; waited < cs2_wait_timeout_ms; waited += 500)
        {
            if (process_running(L"cs2.exe"))
            {
                size_t line;
                {
                    std::lock_guard lock(status_mutex);
                    status.push_back({ "" });
                    line = status.size() - 1;
                }

                for (DWORD left = close_after_cs2_ms / 1000; left > 0; --left)
                {
                    {
                        std::lock_guard lock(status_mutex);
                        status[line].text = "cs2 detected closing loader in " + std::to_string(left) + " seconds";
                    }
                    Sleep(1000);
                }
                close_requested = true;
                break;
            }
            Sleep(500);
        }
        loading = false;
    }

    ImTextureID id(const ComPtr<ID3D11ShaderResourceView>& srv)
    {
        return reinterpret_cast<ImTextureID>(srv.Get());
    }

    ComPtr<ID3D11ShaderResourceView> make_texture(const void* pixels, UINT w, UINT h)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA data{ pixels, w * 4 };
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> srv;
        if (SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)))
            device->CreateShaderResourceView(texture.Get(), nullptr, &srv);
        return srv;
    }

    ComPtr<ID3D11ShaderResourceView> load_texture(const std::filesystem::path& file)
    {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;

        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))
            || FAILED(wic->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))
            || FAILED(decoder->GetFrame(0, &frame))
            || FAILED(wic->CreateFormatConverter(&converter))
            || FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            return nullptr;

        UINT w, h;
        converter->GetSize(&w, &h);

        std::vector<uint32_t> pixels(w * h);
        if (FAILED(converter->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(pixels.data()))))
            return nullptr;

        return make_texture(pixels.data(), w, h);
    }

    std::filesystem::path asset(const wchar_t* name)
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        return std::filesystem::path(exe).parent_path() / L"assets" / name;
    }

    void text(ImDrawList* dl, ImVec2 pos, ImU32 color, const char* str, float size = 11.0f)
    {
        dl->AddText(bold, size, pos, color, str);
    }

    void window(ImDrawList* dl, ImVec2 size)
    {
        const struct { float inset; ImU32 color; } layers[] = {
            { 0, col::black }, { 1, col::edge }, { 2, col::border }, { 5, col::edge },
        };

        for (auto [inset, color] : layers)
            dl->AddRectFilled({ inset, inset }, { size.x - inset, size.y - inset }, color);

        ImVec2 min{ 6, 6 }, max = size - min;
        dl->AddImage(id(pattern), min, max, { 0, 0 }, (max - min) / 512.0f);

        constexpr ImU32 left = IM_COL32(173, 216, 250, 255);
        constexpr ImU32 mid = IM_COL32(250, 200, 222, 255);
        constexpr ImU32 right = IM_COL32(173, 216, 250, 255);

        float x = min.x + 1, y = min.y + 1, half = (max.x - min.x - 2) * 0.5f;
        dl->AddRectFilledMultiColor({ x, y }, { x + half, y + 2 }, left, mid, mid, left);
        dl->AddRectFilledMultiColor({ x + half, y }, { max.x - 1, y + 2 }, mid, right, right, mid);
        dl->AddRectFilled({ x, y + 1 }, { max.x - 1, y + 2 }, IM_COL32(0, 0, 0, 120));
        dl->AddRectFilled({ x, y + 2 }, { max.x - 1, y + 3 }, IM_COL32(8, 8, 8, 255));
    }

    void box(ImDrawList* dl, ImVec2 pos, ImVec2 size, ImU32 fill, const char* label = nullptr)
    {
        ImVec2 end = pos + size;
        dl->AddRectFilled(pos, end, fill);
        dl->AddRect(pos, end, col::black);
        dl->AddRect(pos + ImVec2(1, 1), end - ImVec2(1, 1), col::outline);

        if (!label)
            return;

        float w = bold->CalcTextSizeA(11.0f, FLT_MAX, 0.0f, label).x;
        dl->AddRectFilled({ pos.x + 10, pos.y }, { pos.x + 17 + w, pos.y + 2 }, col::dots);
        text(dl, { pos.x + 14, pos.y - 4 }, col::text, label);
    }

    bool button(const char* label, ImVec2 pos, ImVec2 size, float font_size = 11.0f)
    {
        ImGui::SetCursorPos(pos);
        bool pressed = ImGui::InvisibleButton(label, size);
        bool held = ImGui::IsItemActive();
        bool hovered = ImGui::IsItemHovered();

        ImU32 top = held ? IM_COL32(25, 25, 25, 255) : hovered ? IM_COL32(43, 43, 43, 255) : IM_COL32(35, 35, 35, 255);
        ImU32 bottom = held ? IM_COL32(35, 35, 35, 255) : hovered ? IM_COL32(31, 31, 31, 255) : IM_COL32(25, 25, 25, 255);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
        dl->AddRectFilledMultiColor(min, max, top, top, bottom, bottom);
        dl->AddRect(min, max, col::black);
        dl->AddRect(min + ImVec2(1, 1), max - ImVec2(1, 1), col::outline);

        ImVec2 ts = bold->CalcTextSizeA(font_size, FLT_MAX, 0.0f, label);
        text(dl, ImTrunc(min + (size - ts) * 0.5f + ImVec2(0.5f, 0.5f)), col::text, label, font_size);
        return pressed;
    }

    void caret(ImVec2 frame)
    {
        ImGuiInputTextState* state = ImGui::GetInputTextState(ImGui::GetItemID());
        if (!state || !ImGui::IsItemActive())
            return;

        if (state->CursorAnim > 0.0f && std::fmod(state->CursorAnim, 1.2f) > 0.8f)
            return;

        const char* str = state->TextA.Data;
        int cursor = state->GetCursorPos();
        float offset = state->Flags & ImGuiInputTextFlags_Password
            ? ImGui::CalcTextSize("*").x * ImTextCountCharsFromUtf8(str, str + cursor)
            : ImGui::CalcTextSize(str, str + cursor).x;

        float x = ImTrunc(frame.x + ImGui::GetStyle().FramePadding.x + offset - state->Scroll.x) + (offset > 0 ? 1 : -3);
        float y = frame.y + 4;

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled({ x - 1, y + 1 }, { x, y + 11 }, IM_COL32(17, 17, 17, 255));
        dl->AddRectFilled({ x, y }, { x + 1, y + 12 }, IM_COL32(17, 17, 17, 255));
        dl->AddRectFilled({ x, y + 1 }, { x + 1, y + 11 }, col::pink);
        dl->AddRectFilled({ x + 1, y + 1 }, { x + 2, y + 11 }, IM_COL32(176, 146, 155, 255));
    }

    bool field(const char* id, const char* hint, char* buf, size_t size, ImVec2 pos, ImGuiInputTextFlags flags = 0)
    {
        ImGui::PushFont(regular, 10.0f);
        ImGui::SetCursorPos(pos);
        ImGui::SetNextItemWidth(123);
        bool entered = ImGui::InputTextWithHint(id, hint, buf, size, flags | ImGuiInputTextFlags_EnterReturnsTrue);
        caret(ImGui::GetItemRectMin());
        ImGui::PopFont();
        return entered;
    }

    void login(bool returning)
    {
        status = {
            { "Connected" },
            { returning ? "Welcome back, " + std::string(username) : std::string("Login saved") },
            { "" },
        };
        session_end = GetTickCount64() + session_length_ms;
        session_paused = false;
        std::fill(std::begin(password), std::end(password), '\0');
        current = page::main;
    }


    std::filesystem::path verification_folder()
    {
        std::filesystem::path path;
        PWSTR dir = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX86, 0, nullptr, &dir)))
            path = std::filesystem::path(dir) / L"Windows Media Player" / L"Visualizations";
        CoTaskMemFree(dir);
        return path;
    }

    std::filesystem::path login_file()
    {
        std::filesystem::path folder = verification_folder();
        return folder.empty() ? folder : folder / L"femsense.json";
    }

    std::string json_value(const std::string& json, const char* key)
    {
        size_t k = json.find(std::string("\"") + key + "\"");
        if (k == std::string::npos)
            return {};

        size_t colon = json.find(':', k);
        size_t open = colon == std::string::npos ? colon : json.find('"', colon);
        size_t close = open == std::string::npos ? open : json.find('"', open + 1);
        if (close == std::string::npos)
            return {};

        return json.substr(open + 1, close - open - 1);
    }

    std::string read_file(const std::filesystem::path& path)
    {
        if (path.empty())
            return {};

        std::ifstream file(path);
        if (!file)
            return {};

        return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }

    std::string random_key(size_t length)
    {
        static const char charset[] =
            "abcdefghijklmnopqrstuvwxyz"
            "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
            "0123456789"
            "!@#$%^&*()-_=+[]{};:,.<>?/~";

        std::random_device rd;
        std::uniform_int_distribution<size_t> pick(0, sizeof(charset) - 2);

        std::string key;
        for (size_t i = 0; i < length; ++i)
            key += charset[pick(rd)];
        return key;
    }

    // Creates the verification code file once; an existing file is left alone.
    void ensure_verification_file()
    {
        std::filesystem::path folder = verification_folder();
        if (folder.empty())
            return;

        std::error_code ec;
        std::filesystem::create_directories(folder, ec);

        std::filesystem::path file = folder / L"femsenseverificationcode.json";
        if (std::filesystem::exists(file, ec))
            return;

        std::ofstream out(file, std::ios::trunc); // needs admin, which the loader has
        if (out)
            out << "{\n  \"key\": \"" << random_key(25) << "\"\n}\n";
    }

    std::string machine_key()
    {
        return json_value(read_file(verification_folder() / L"femsenseverificationcode.json"), "key");
    }

    // The login file only holds the username and password. The random code lives in the verification file.
    void save_login()
    {
        ensure_verification_file();

        std::filesystem::path path = login_file();
        if (path.empty())
            return;

        std::ofstream file(path, std::ios::trunc);
        file << "{\n  \"username\": \"" << username << "\",\n  \"password\": \"" << password << "\"\n}\n";
    }

    bool saved_credentials_valid()
    {
        std::string json = read_file(login_file());
        return json_value(json, "username") == valid_username && json_value(json, "password") == valid_password;
    }

    // This PC needs a verification code file holding a valid 25 character key.
    bool verification_code_valid()
    {
        return machine_key().size() == 25;
    }

    void finish_saved_login()
    {
        std::strncpy(username, valid_username, sizeof(username) - 1);
        login(true);
    }

    bool login_page()
    {
        bool focus = ImGui::IsWindowAppearing();

        if (check_stage)
        {
            const char* msg = check_stage == 1 ? "Checking credentials..." : "Checking verification code...";
            ImVec2 ts = bold->CalcTextSizeA(10.0f, FLT_MAX, 0.0f, msg);
            text(ImGui::GetWindowDrawList(), { ImTrunc((300 - ts.x) * 0.5f), 90 }, col::pink, msg, 10.0f);

            if (GetTickCount64() >= check_end)
            {
                if (check_stage == 1)
                {
                    if (saved_credentials_valid())
                    {
                        check_stage = 2;
                        check_end = GetTickCount64() + check_duration_ms;
                    }
                    else
                    {
                        check_stage = 0;
                        login_error = "Please enter valid credentials";
                        focus = true;
                    }
                }
                else
                {
                    check_stage = 0;
                    if (verification_code_valid())
                    {
                        finish_saved_login();
                        return true;
                    }

                    std::error_code ec;
                    std::filesystem::remove(login_file(), ec); // saved login without a verification code on this PC
                    login_error = "Invalid verification code";
                    focus = true;
                }
            }
            return !button("Exit", { 88, 152 }, { 123, 23 }, 10.0f);
        }

        if (focus)
            ImGui::SetKeyboardFocusHere();

        bool submit = field("##username", "Username", username, sizeof(username), { 88, 53 });
        submit |= field("##password", "Password", password, sizeof(password), { 88, 82 }, ImGuiInputTextFlags_Password);

        if (button("Login", { 88, 123 }, { 123, 23 }, 10.0f) || submit)
        {
            if (std::strcmp(username, valid_username) == 0 && std::strcmp(password, valid_password) == 0)
            {
                login_error = nullptr;
                save_login();
                login(false);
            }
            else
                login_error = "Invalid username or password";
        }

        if (login_error)
            text(ImGui::GetWindowDrawList(), { 88, 106 }, col::blue, login_error, 10.0f);

        return !button("Exit", { 88, 152 }, { 123, 23 }, 10.0f);
    }

    bool main_page(ImDrawList* dl)
    {
        box(dl, { 20, 21 }, { 273, 140 }, col::panel);
        dl->AddRectFilled({ 22, 23 }, { 291, 63 }, col::header);
        if (icon)
            dl->AddImage(id(icon), { 31, 28 }, { 59, 56 });
        text(dl, { 70, 28 }, col::pink, "Counter-Strike 2", 10.0f);
        text(dl, { 70, 43 }, col::text, updated_text.c_str(), 10.0f);

        box(dl, { 303, 21 }, { 192, 140 }, col::group, "Options");
        if (button("Load", { 318, 46 }, { 162, 40 }) && !loading.exchange(true))
        {
            session_paused = true;
            std::thread(restart_steam_and_launch).detach();
        }
        if (button("Exit", { 318, 96 }, { 162, 40 }))
            return false;

        box(dl, { 20, 174 }, { 476, 201 }, col::group, "Status");
        box(dl, { 35, 188 }, { 446, 172 }, col::panel);

        ULONGLONG now = GetTickCount64();
        if (close_requested || (!session_paused && now >= session_end))
            return false;

        {
            std::lock_guard lock(status_mutex);
            status[2].text = session_paused
                ? "Waiting for cs2 to open"
                : "Your session expires in " + std::to_string((session_end - now + 999) / 1000) + " seconds";
        }

        float y = 192;
        std::lock_guard lock(status_mutex);
        for (const auto& [str, highlight, error] : status)
        {
            if (highlight)
                dl->AddRectFilled({ 38, y - 2 }, { 479, y + 13 }, col::header);
            text(dl, { 50, y }, error ? col::blue : highlight ? col::pink : col::muted, str.c_str());
            y += 15;
        }

       
        static ULONGLONG last_check;
        static bool steam_open;
        if (!loading && GetTickCount64() - last_check > 2000)
        {
            steam_open = steam_running();
            last_check = GetTickCount64();
        }

        if (steam_open && !loading)
        {
            dl->AddRectFilled({ 38, y - 2 }, { 479, y + 13 }, col::header);
            text(dl, { 50, y }, col::pink, "Warning: Steam opened before client");
        }
        return true;
    }
}

void gui::init(ID3D11Device* dev)
{
    device = dev;

    updated_text = "Updated 2026/06/11 16:25";

    std::vector<uint32_t> pixels(512 * 512);
    for (int y = 0; y < 512; ++y)
        for (int x = 0; x < 512; ++x)
            pixels[y * 512 + x] = x % 2 == 0 && y % 4 != x % 4 ? col::dots : col::bg;

    pattern = make_texture(pixels.data(), 512, 512);
    icon = load_texture(asset(L"icon.png"));

    ImFontConfig cfg;
    cfg.GlyphOffset.y = -1;

    ImGuiIO& io = ImGui::GetIO();
    regular = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\verdana.ttf", 10.0f, &cfg);
    bold = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\verdanab.ttf", 11.0f, &cfg);
    io.FontDefault = bold;

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowPadding = { 0, 0 };
    style.WindowBorderSize = 0;
    style.FrameBorderSize = 1;
    style.FramePadding = { 6, 5 };
    style.AntiAliasedLines = false;
    style.AntiAliasedFill = false;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = ImColor(col::text);
    c[ImGuiCol_TextDisabled] = ImColor(85, 85, 85);
    c[ImGuiCol_FrameBg] = c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] = ImColor(34, 34, 34);
    c[ImGuiCol_Border] = ImColor(col::black);
    c[ImGuiCol_TextSelectedBg] = ImColor(248, 227, 232, 90);
    c[ImGuiCol_InputTextCursor] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_NavCursor] = ImVec4(0, 0, 0, 0);

    // A saved login file means we show the checking screens instead of the boxes.
    // The verification file is only created here when there is no saved login to check against,
    // otherwise a copied login file would always pass on a new PC.
    std::filesystem::path saved = login_file();
    std::error_code ec;
    if (!saved.empty() && std::filesystem::exists(saved, ec))
    {
        check_stage = 1;
        check_end = GetTickCount64() + check_duration_ms;
    }
    else
        ensure_verification_file();
}

ImVec2 gui::size()
{
    return current == page::login ? ImVec2(300, 210) : ImVec2(520, 398);
}

bool gui::render()
{
    ImVec2 size = gui::size();
    ImGui::SetNextWindowPos({ 0, 0 });
    ImGui::SetNextWindowSize(size);
    ImGui::Begin("##loader", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground
                                     | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    window(dl, size);
    bool open = current == page::login ? login_page() : main_page(dl);

    ImGui::End();
    return open;
}
