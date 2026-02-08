// Dear ImGui: standalone example application for Windows API + DirectX 9

// Learn about Dear ImGui:
// - FAQ                  https://dearimgui.com/faq
// - Getting Started      https://dearimgui.com/getting-started
// - Documentation        https://dearimgui.com/docs (same as your local docs/ folder).
// - Introduction, links and more at the top of imgui.cpp

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#include <windows.h>
#include <atomic>
#include <thread>
#include <mutex>
#include <vector>
#include <string>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <iostream>
#include <cstdio>

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"
#include <d3d9.h>
#include <tchar.h>

#include "Sound.h"

static Sound msound;
enum class SoundType : uint8_t {
    Room,   
    DM      
};
static std::mutex s_mtx;
static std::vector<SoundType> s_queue;
static void pushIncomingSound(SoundType t) {
    std::lock_guard<std::mutex> lk(s_mtx);
    s_queue.push_back(t);
}
static std::vector<SoundType> popAllIncomingSound() {
    std::lock_guard<std::mutex> lk(s_mtx);
    std::vector<SoundType> out;
    out.swap(s_queue);
    return out;
}

static void PrintWSAError(const char* where) {
    std::cerr << "[Error] " << where << " WSAGetLastError=" << WSAGetLastError() << "\n";
}

enum class MsgType : uint8_t {
    HELLO = 1,
    BROADCAST = 2,
    SYS = 3,
    ASSIGN_ID = 4,
    USERLIST = 5,
    DM = 6,
};
struct ParsedMsg {
    MsgType type{};
    uint32_t from_id{};
    uint32_t to_id{};
    std::string text;
};
struct ChatLine {
    bool is_system = false;
    std::string text;
};
static std::mutex msg_mtx;
static std::vector<ChatLine> incoming;   // Temporary chatline
static std::vector<ChatLine> chat_msg;   // Final chat message
// Online users
static std::mutex user_mtx;
static std::unordered_map<uint32_t, std::string> users;
// Private chat
static std::mutex dm_mtx;
static std::unordered_map<uint32_t, std::vector<ChatLine>> dm_msg; // DM messages
static std::unordered_map<uint32_t, bool> dm_open; // DM window

static void pushIncoming(ChatLine line) {
    std::lock_guard<std::mutex> lk(msg_mtx);
    incoming.push_back(std::move(line));
}
static std::vector<ChatLine> popAllIncoming() {
    std::lock_guard<std::mutex> lk(msg_mtx);
    std::vector<ChatLine> out;
    out.swap(incoming);
    return out;
}

static bool sendAll(SOCKET s, const char* data, int len) {
    int sent_total = 0;
    while (sent_total < len) {
        int n = send(s, data + sent_total, len - sent_total, 0);
        if (n == SOCKET_ERROR) return false;
        sent_total += n;
    }
    return true;
}
static std::vector<char> buildPacket(MsgType type, uint32_t from_id, uint32_t to_id, const std::string& text) {
    uint32_t payload_len = 1u + 4u + 4u + (uint32_t)text.size();
    uint32_t net_len = htonl(payload_len);
    uint32_t net_from = htonl(from_id);
    uint32_t net_to = htonl(to_id);

    std::vector<char> buf;
    buf.resize(4 + payload_len);

    std::memcpy(buf.data(), &net_len, 4);
    buf[4] = (char)type;
    std::memcpy(buf.data() + 5, &net_from, 4);
    std::memcpy(buf.data() + 9, &net_to, 4);
    if (!text.empty()) std::memcpy(buf.data() + 13, text.data(), text.size());
    return buf;
}
static bool parseFromBuffer(std::vector<char>& inbuf, std::vector<ParsedMsg>& out_msgs) {
    while (true) {
        if (inbuf.size() < 4) return true;

        uint32_t net_len = 0;
        std::memcpy(&net_len, inbuf.data(), 4);
        uint32_t payload_len = ntohl(net_len);

        if (payload_len < 1 + 4 + 4 || payload_len > 1024 * 1024) {
            return false;
        }
        if (inbuf.size() < 4 + payload_len) return true;

        const char* payload = inbuf.data() + 4;
        MsgType type = (MsgType)(uint8_t)payload[0];

        uint32_t net_from = 0, net_to = 0;
        std::memcpy(&net_from, payload + 1, 4);
        std::memcpy(&net_to, payload + 5, 4);

        ParsedMsg msg;
        msg.type = type;
        msg.from_id = ntohl(net_from);
        msg.to_id = ntohl(net_to);

        int text_len = (int)payload_len - (1 + 4 + 4);
        if (text_len > 0) msg.text.assign(payload + 9, payload + 9 + text_len);

        out_msgs.push_back(std::move(msg));
        inbuf.erase(inbuf.begin(), inbuf.begin() + (4 + payload_len));
    }
}
static std::unordered_map<uint32_t, std::string> parseUserlist(const std::string& text) {
    std::unordered_map<uint32_t, std::string> users;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        auto pos = line.find(':');
        if (pos == std::string::npos) continue;
        uint32_t id = (uint32_t)std::stoul(line.substr(0, pos));
        std::string name = line.substr(pos + 1);
        users[id] = name;
    }
    return users;
}

// About client
struct Client {
    SOCKET sock = INVALID_SOCKET;
    std::thread rx_thread;
    std::atomic<bool> running{ false };
    uint32_t my_id = 0;
    std::vector<char> inbuf;

    bool Connect(const char* server_ip, unsigned short port, const std::string& nickname) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            pushIncoming({ true, "[SYS] WSAStartup failed" });
            return false;
        }
        sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) {
            int err = WSAGetLastError();
            pushIncoming({ true, "[SYS] socket() failed, WSA=" + std::to_string(err) });
            WSACleanup();
            return false;
        }
        sockaddr_in server{};
        server.sin_family = AF_INET;
        server.sin_port = htons(port);
        if (inet_pton(AF_INET, server_ip, &server.sin_addr) != 1) {
            pushIncoming({ true, "[SYS] invalid server ip" });
            closesocket(sock);
            sock = INVALID_SOCKET;
            WSACleanup();
            return false;
        }
        if (connect(sock, (sockaddr*)&server, sizeof(server)) == SOCKET_ERROR) {
            int err = WSAGetLastError();
            pushIncoming({ true, "[SYS] connect failed" });
            std::cerr << "[Client] connect failed WSA=" << err << "\n";
            closesocket(sock);
            sock = INVALID_SOCKET;
            WSACleanup();
            return false;
        }
        // HELLO
        auto hello = buildPacket(MsgType::HELLO, 0, 0, nickname);
        if (!sendAll(sock, hello.data(), (int)hello.size())) {
            pushIncoming({ true, "[SYS] send HELLO failed" });
            closesocket(sock);
            sock = INVALID_SOCKET;
            WSACleanup();
            return false;
        }
        running.store(true);
        rx_thread = std::thread([this]() { this->Loop(); });

        pushIncoming({ true, "[SYS] Connected Successfully." });
        return true;
    }
    bool IsConnected() const {
        return sock != INVALID_SOCKET && running.load();
    }

    void Loop() {
        char tmp[4096];
        while (running.load()) {
            int n = recv(sock, tmp, (int)sizeof(tmp), 0);
            if (n > 0) {
                inbuf.insert(inbuf.end(), tmp, tmp + n);
                std::vector<ParsedMsg> msgs;
                if (!parseFromBuffer(inbuf, msgs)) {
                    pushIncoming({ true, "[SYS] protocol parse failed (disconnect)" });
                    running.store(false);
                    break;
                }
                for (auto& m : msgs) {
                    if (m.type == MsgType::ASSIGN_ID) {
                        my_id = m.from_id;
                        //pushIncoming({ true, "[SYS] " + m.text });
                    }
                    else if (m.type == MsgType::SYS) {
                        //pushIncoming({ true, "[SYS] " + m.text });
                    }
                    else if (m.type == MsgType::BROADCAST) {
                        pushIncoming({ false, m.text });
                        pushIncomingSound(SoundType::Room);
                    }
                    else if (m.type == MsgType::USERLIST) {
                        auto newUsers = parseUserlist(m.text);
                        {
                            std::lock_guard<std::mutex> lk(user_mtx);
                            users = std::move(newUsers);
                        }
                        //pushIncoming({ true, "[SYS] user list updated" });
                    }
                    else if (m.type == MsgType::DM) {
                        // peer_id
                        uint32_t peer = (m.from_id == my_id) ? m.to_id : m.from_id;
                        std::lock_guard<std::mutex> lk(dm_mtx);
                        // Open DM window
                        dm_open[peer] = true;
                        dm_msg[peer].push_back(ChatLine{ false, m.text });
                        pushIncomingSound(SoundType::DM);
                    }
                }
            }
            else if (n == 0) {
                pushIncoming({ true, "[SYS] Server closed connection" });
                running.store(false);
                break;
            }
            else {
                int err = WSAGetLastError();
                if (err == 10054) pushIncoming({ true, "[SYS] Connection reset by peer (10054)" });
                else pushIncoming({ true, "[SYS] recv failed err=" + std::to_string(err) });
                running.store(false);
                break;
            }
        }
    }

    void sendBroadcast(const std::string& text) {
        if (sock == INVALID_SOCKET) return;
        auto pkt = buildPacket(MsgType::BROADCAST, my_id, 0, text);
        if (!sendAll(sock, pkt.data(), (int)pkt.size())) {
            pushIncoming({ true, "[SYS] send broadcast failed" });
        }
    }
    void sendDM(uint32_t to_id, const std::string& text) {
        if (sock == INVALID_SOCKET) return;
        auto pkt = buildPacket(MsgType::DM, my_id, to_id, text);
        if (!sendAll(sock, pkt.data(), (int)pkt.size())) {
            pushIncoming({ true, "[SYS] send DM failed" });
        }
    }

    void Disconnect() {
        running.store(false);
        if (sock != INVALID_SOCKET) {
            shutdown(sock, SD_BOTH);
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
        if (rx_thread.joinable()) rx_thread.join();
        WSACleanup();
    }
};

static Client client;
// Data
static LPDIRECT3D9              g_pD3D = nullptr;
static LPDIRECT3DDEVICE9        g_pd3dDevice = nullptr;
static bool                     g_DeviceLost = false;
static UINT                     g_ResizeWidth = 0, g_ResizeHeight = 0;
static D3DPRESENT_PARAMETERS    g_d3dpp = {};

// Forward declarations of helper functions
bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void ResetDevice();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Main code
int main(int, char**)
{
    // Make process DPI aware and obtain main monitor scale
    ImGui_ImplWin32_EnableDpiAwareness();
    float main_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(::MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));

    // Create application window
    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, GetModuleHandle(nullptr), nullptr, nullptr, nullptr, nullptr, L"ImGui Example", nullptr };
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"Dear ImGui DirectX9 Example", WS_OVERLAPPEDWINDOW, 100, 100, (int)(1280 * main_scale), (int)(800 * main_scale), nullptr, nullptr, wc.hInstance, nullptr);

    // Initialize Direct3D
    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    // Show the window
    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;     // Enable Keyboard Controls
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;      // Enable Gamepad Controls

    // Setup Dear ImGui style
    ImGui::StyleColorsDark();
    //ImGui::StyleColorsLight();

    // Setup scaling
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(main_scale);        // Bake a fixed style scale. (until we have a solution for dynamic style scaling, changing this requires resetting Style + calling this again)
    style.FontScaleDpi = main_scale;        // Set initial font scale. (using io.ConfigDpiScaleFonts=true makes this unnecessary. We leave both here for documentation purpose)

    // Setup Platform/Renderer backends
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX9_Init(g_pd3dDevice);

    // Load Fonts
    // - If no fonts are loaded, dear imgui will use the default font. You can also load multiple fonts and use ImGui::PushFont()/PopFont() to select them.
    // - AddFontFromFileTTF() will return the ImFont* so you can store it if you need to select the font among multiple.
    // - If the file cannot be loaded, the function will return a nullptr. Please handle those errors in your application (e.g. use an assertion, or display an error and quit).
    // - Use '#define IMGUI_ENABLE_FREETYPE' in your imconfig file to use Freetype for higher quality font rendering.
    // - Read 'docs/FONTS.md' for more instructions and details. If you like the default font but want it to scale better, consider using the 'ProggyVector' from the same author!
    // - Remember that in C/C++ if you want to include a backslash \ in a string literal you need to write a double backslash \\ !
    //style.FontSizeBase = 20.0f;
    //io.Fonts->AddFontDefault();
    //io.Fonts->AddFontFromFileTTF("c:\\Windows\\Fonts\\segoeui.ttf");
    //io.Fonts->AddFontFromFileTTF("../../misc/fonts/DroidSans.ttf");
    //io.Fonts->AddFontFromFileTTF("../../misc/fonts/Roboto-Medium.ttf");
    //io.Fonts->AddFontFromFileTTF("../../misc/fonts/Cousine-Regular.ttf");
    //ImFont* font = io.Fonts->AddFontFromFileTTF("c:\\Windows\\Fonts\\ArialUni.ttf");
    //IM_ASSERT(font != nullptr);

    // Our state
    //bool show_demo_window = false;
    //bool show_another_window = false;
    ImVec4 clear_color = ImVec4(0.45f, 0.55f, 0.60f, 1.00f);

    if (!msound.Init("machinegun.mp3", "IR2.wav")) {
        std::cerr << "[FMOD] " << msound.LastError() << "\n";
    }
    std::vector<uint32_t> to_open_dm;//

    // Main loop
    bool done = false;
    while (!done)
    {
        // Poll and handle messages (inputs, window resize, etc.)
        // See the WndProc() function below for our to dispatch events to the Win32 backend.
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        // Handle lost D3D9 device
        if (g_DeviceLost)
        {
            HRESULT hr = g_pd3dDevice->TestCooperativeLevel();
            if (hr == D3DERR_DEVICELOST)
            {
                ::Sleep(10);
                continue;
            }
            if (hr == D3DERR_DEVICENOTRESET)
                ResetDevice();
            g_DeviceLost = false;
        }

        // Handle window resize (we don't resize directly in the WM_SIZE handler)
        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            g_d3dpp.BackBufferWidth = g_ResizeWidth;
            g_d3dpp.BackBufferHeight = g_ResizeHeight;
            g_ResizeWidth = g_ResizeHeight = 0;
            ResetDevice();
        }

        // Start the Dear ImGui frame
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        msound.Update();
        //  //////////////////
        for (auto& line : popAllIncoming()) {
            chat_msg.push_back(std::move(line));
        }
        for (SoundType t : popAllIncomingSound()) {
            if (t == SoundType::Room) msound.playRoomSound();  
            else                      msound.playDMSound();    
        }
        static bool show_panel = true;

        // 0. Connect window
        // ------------------ Connect panel：input IP/port/nickname ------------------
        static char ip[64] = "127.0.0.1";
        static int  port = 5000;
        static char nickname[64] = "UserName";
        static bool connect_failed = false;
        static std::string connect_err;
        if (show_panel) {
            if (!client.IsConnected())
            {
                ImGui::Text("Not connected");
                ImGui::InputText("Server IP", ip, IM_ARRAYSIZE(ip));
                ImGui::InputInt("Port", &port);
                if (port < 1) port = 1;
                if (port > 65535) port = 65535;

                ImGui::InputText("Nickname", nickname, IM_ARRAYSIZE(nickname));
                if (ImGui::Button("Connect"))
                {
                    connect_failed = false;
                    connect_err.clear();
                    std::string nick = nickname;
                    if (nick.empty()) nick = "Anonymous";
                    bool ok = client.Connect(ip, (unsigned short)port, nick);
                    if (!ok) {
                        connect_failed = true;
                        connect_err = "Connect failed. Check server is running / IP / port.";
                    }
                }
                if (connect_failed) {
                    ImGui::TextWrapped("%s", connect_err.c_str());
                }
                ImGui::Separator();
            }
            else
            {
                show_panel = false;
                ImGui::Text("Connected (id=%u)", client.my_id);
                ImGui::Separator();
            }
        }

        // 1. Show the big demo window (Most of the sample code is in ImGui::ShowDemoWindow()! You can browse its code to learn more about Dear ImGui!).
        //if (show_demo_window)
            //ImGui::ShowDemoWindow(&show_demo_window);

        // 2. Show the main window for main chat room.
        {// /////////////////
            static char input_buf[512] = { 0 };
            static bool auto_scroll = true;

            ImGui::SetNextWindowSize(ImVec2(1000, 650), ImGuiCond_Once);
            ImGui::Begin("Chat Room");

            if (ImGui::Button("Exit")) {
                client.Disconnect();
                ::PostQuitMessage(0);   
            }
            // Online users
            ImGui::BeginChild("Users", ImVec2(220, 0), true);
            ImGui::Text("Users");
            ImGui::Separator();
            {
                std::lock_guard<std::mutex> lk(user_mtx);
                for (auto& kv : users) {
                    uint32_t uid = kv.first;
                    const std::string& name = kv.second;
                    // Not showing oneself
                    if (uid == client.my_id) continue;
                    std::string label = std::to_string(uid) + " - " + name;
                    if (ImGui::Selectable(label.c_str())) {
                        // Click username -> open DM window
                        //dm_open[uid] = true;
                        to_open_dm.push_back(uid);
                    }
                }
            }
            if (!to_open_dm.empty()) {
                std::lock_guard<std::mutex> lk(dm_mtx);
                for (uint32_t uid : to_open_dm) {
                    dm_open[uid] = true;
                    //(void)dm_msg[uid];
                }
                to_open_dm.clear();
            }
            ImGui::EndChild();
            ImGui::SameLine();
            // Main chat room
            ImGui::BeginChild("MainChat", ImVec2(0, 0), true);
            ImGui::Text("Main Room");
            ImGui::Separator();

            // Message scrolling
            ImGui::BeginChild("ChatScroll", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), true);
            for (const auto& line : chat_msg) {
                if (line.is_system) {
                    ImGui::TextWrapped("%s", line.text.c_str());
                }
                else {
                    ImGui::TextWrapped("%s", line.text.c_str());
                }
            }
            if (auto_scroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
                ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();

            // Input + Send
            ImGui::PushItemWidth(-80);
            bool enter_pressed = ImGui::InputText("##input", input_buf, IM_ARRAYSIZE(input_buf),
                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            bool send_clicked = ImGui::Button("Send");
            if (send_clicked || enter_pressed) {
                std::string msg = input_buf;
                if (!msg.empty()) {
                    client.sendBroadcast(msg);
                    input_buf[0] = '\0';
                }
            }

            ImGui::Checkbox("Auto-scroll", &auto_scroll);
            ImGui::EndChild();
            ImGui::End();
        }

        // 3. Show another simple window.
        /*if (show_another_window)
        {
            ImGui::Begin("Another Window", &show_another_window);   // Pass a pointer to our bool variable (the window will have a closing button that will clear the bool when clicked)
            ImGui::Text("Hello from another window!");
            if (ImGui::Button("Close Me"))
                show_another_window = false;
            ImGui::End();
        }*/

        // 4////////////////DM window
        std::lock_guard<std::mutex> lk(dm_mtx);
        for (auto& kv : dm_open) {
            uint32_t peer_id = kv.first;
            bool& open = kv.second;
            if (!open) continue;
            std::string peer_name;
            {
                std::lock_guard<std::mutex> lk(user_mtx);
                auto it = users.find(peer_id);
                peer_name = (it != users.end()) ? it->second : ("User#" + std::to_string(peer_id));
            }
            std::string title = "DM: " + peer_name + " (" + std::to_string(peer_id) + ")";
            ImGui::SetNextWindowSize(ImVec2(500, 400), ImGuiCond_Once);
            if (ImGui::Begin(title.c_str(), &open)) {
                // DM message
                ImGui::BeginChild(("dm_scroll_" + std::to_string(peer_id)).c_str(),
                    ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), true);
                auto& msg = dm_msg[peer_id];
                for (auto& line : msg) {
                    ImGui::TextWrapped("%s", line.text.c_str());
                }
                ImGui::EndChild();
                // DM input
                static std::unordered_map<uint32_t, std::string> dm_input; 
                std::string& buf = dm_input[peer_id];

                char tmp[512];
                std::snprintf(tmp, sizeof(tmp), "%s", buf.c_str());

                ImGui::PushItemWidth(-80);
                bool enter = ImGui::InputText(("##dm_input_" + std::to_string(peer_id)).c_str(),
                    tmp, IM_ARRAYSIZE(tmp), ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::PopItemWidth();
                ImGui::SameLine();
                bool send = ImGui::Button(("Send##dm_" + std::to_string(peer_id)).c_str());

                if (send || enter) {
                    std::string msg = tmp;
                    if (!msg.empty()) {
                        client.sendDM(peer_id, msg);  
                        buf.clear();
                    }
                }
                else {
                    buf = tmp; // Keep input
                }
            }
            ImGui::End();
        }

        // Rendering
        ImGui::EndFrame();
        g_pd3dDevice->SetRenderState(D3DRS_ZENABLE, FALSE);
        g_pd3dDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        g_pd3dDevice->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        D3DCOLOR clear_col_dx = D3DCOLOR_RGBA((int)(clear_color.x*clear_color.w*255.0f), (int)(clear_color.y*clear_color.w*255.0f), (int)(clear_color.z*clear_color.w*255.0f), (int)(clear_color.w*255.0f));
        g_pd3dDevice->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, clear_col_dx, 1.0f, 0);
        if (g_pd3dDevice->BeginScene() >= 0)
        {
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
            g_pd3dDevice->EndScene();
        }
        HRESULT result = g_pd3dDevice->Present(nullptr, nullptr, nullptr, nullptr);
        if (result == D3DERR_DEVICELOST)
            g_DeviceLost = true;
    }

    // Cleanup
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    msound.Shutdown();
    // Quit and disconnect
    client.Disconnect();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

// Helper functions

bool CreateDeviceD3D(HWND hWnd)
{
    if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)
        return false;

    // Create the D3DDevice
    ZeroMemory(&g_d3dpp, sizeof(g_d3dpp));
    g_d3dpp.Windowed = TRUE;
    g_d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    g_d3dpp.BackBufferFormat = D3DFMT_UNKNOWN; // Need to use an explicit format with alpha if needing per-pixel alpha composition.
    g_d3dpp.EnableAutoDepthStencil = TRUE;
    g_d3dpp.AutoDepthStencilFormat = D3DFMT_D16;
    g_d3dpp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;           // Present with vsync
    //g_d3dpp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;   // Present without vsync, maximum unthrottled framerate
    if (g_pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &g_d3dpp, &g_pd3dDevice) < 0)
        return false;

    return true;
}

void CleanupDeviceD3D()
{
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
    if (g_pD3D) { g_pD3D->Release(); g_pD3D = nullptr; }
}

void ResetDevice()
{
    ImGui_ImplDX9_InvalidateDeviceObjects();
    HRESULT hr = g_pd3dDevice->Reset(&g_d3dpp);
    if (hr == D3DERR_INVALIDCALL)
        IM_ASSERT(0);
    ImGui_ImplDX9_CreateDeviceObjects();
}

// Forward declare message handler from imgui_impl_win32.cpp
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Win32 message handler
// You can read the io.WantCaptureMouse, io.WantCaptureKeyboard flags to tell if dear imgui wants to use your inputs.
// - When io.WantCaptureMouse is true, do not dispatch mouse input data to your main application, or clear/overwrite your copy of the mouse data.
// - When io.WantCaptureKeyboard is true, do not dispatch keyboard input data to your main application, or clear/overwrite your copy of the keyboard data.
// Generally you may always pass all inputs to dear imgui, and hide them from your application based on those two flags.
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED)
            return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam); // Queue resize
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) // Disable ALT application menu
            return 0;
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
