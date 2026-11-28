// ajian autoclicker0.4.5.cpp  —  Windows 连点器（GUI 弹窗版，Unicode）
//
// 功能：按住鼠标左键/右键超过阈值 -> 以 [min,max]ms 随机间隔自动连点；松开停止。
//       短按(未到阈值) -> 补发一次普通单击，保证单击不失效。
//       Tab+左键 -> 禁用/启用左键连点
//       Tab+右键 -> 禁用/启用右键连点
// 左右键通用；只处理鼠标左右键，不模拟键盘点击。
//
// 编译（静态链接，不依赖 mingw 运行库 DLL，双击即跑）:
//   g++ -O2 -Wall -static -pthread -mwindows "ajian autoclicker0.4.5.cpp" autoclicker_res.o -o "ajian autoclicker0.4.5.exe" -lshell32
//
// 参数（也可命令行预设，弹窗里可实时改）:
//   -i N   最小点击间隔(ms)，默认 90
//   -j N   最大点击间隔(ms)，默认 110
//   -h N   长按触发阈值(ms)，默认 300
//
// 间隔机制：每次点击后从 [min, max] 中随机取一个整数作为延迟(ms)
//
// 操作：Tab+左/右键 禁用/启用 ｜ 关闭窗口 / Esc 退出
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define _WIN32_IE 0x0600
#include <windows.h>
#include <shellapi.h>
#include <VersionHelpers.h>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <random>
#include <cstdlib>
#include <cstdio>
#include "ajian_cfg.h"
#ifndef NIF_SHOWTIP
#define NIF_SHOWTIP 0x00000080
#endif
#ifndef NOTIFYICON_VERSION_4
#define NOTIFYICON_VERSION_4 4
#endif
#define WM_APP_TRAY  (WM_APP + 2)
#define ID_TRAY_OPEN 1001
#define ID_TRAY_EXIT 1002

struct Cfg {
    std::atomic<int> minInterval{90};   // 最小间隔
    std::atomic<int> maxInterval{110};  // 最大间隔
    std::atomic<int> holdMs{300};
};
struct BtnState {
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
};
static BtnState g_btn[2];
static std::atomic<bool> g_disabled[2] = {false, false}; // [0]=左键禁用, [1]=右键禁用
static std::atomic<bool> g_passthrough[2] = {false, false}; // 切换手势按下周期内透传，避免释放被吞成"卡长按"
static int btnIndex(int btn) { return (btn == VK_LBUTTON) ? 0 : 1; }
static Cfg        g_cfg;
static HHOOK      g_hMouse = NULL;
static HWND       g_hWnd = NULL;
static HWND       g_edMin = NULL, g_edMax = NULL, g_edHold = NULL;
static HWND       g_stStatus = NULL;
static std::mt19937 g_rng(std::random_device{}());
static NOTIFYICONDATAW g_nid{};

// ---- 发送一次鼠标点击（当前光标位置，down+up）----
static void sendClick(int btn) {
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    DWORD down = (btn == VK_LBUTTON) ? MOUSEEVENTF_LEFTDOWN
               : (btn == VK_RBUTTON) ? MOUSEEVENTF_RIGHTDOWN
                                     : MOUSEEVENTF_MIDDLEDOWN;
    DWORD up   = (btn == VK_LBUTTON) ? MOUSEEVENTF_LEFTUP
               : (btn == VK_RBUTTON) ? MOUSEEVENTF_RIGHTUP
                                     : MOUSEEVENTF_MIDDLEUP;
    inp.mi.dwFlags = down; SendInput(1, &inp, sizeof(inp));
    inp.mi.dwFlags = up;   SendInput(1, &inp, sizeof(inp));
}

// ---- 连点工作线程（每个键一条，互不影响）----
static void clickerLoop(int btn, BtnState* st) {
    st->stop = false;
    auto start = std::chrono::steady_clock::now();
    while (!st->stop &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start).count() < g_cfg.holdMs.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (st->stop) {
        sendClick(btn);
        st->running = false;
        return;
    }
    // 进入连点：每次从 [min, max] 随机取整数作为延迟
    while (!st->stop) {
        sendClick(btn);
        int lo = g_cfg.minInterval.load();
        int hi = g_cfg.maxInterval.load();
        if (hi < lo) hi = lo;
        int range = hi - lo + 1;
        int d = lo + (int)(g_rng() % (unsigned)range);
        std::this_thread::sleep_for(std::chrono::milliseconds(d));
    }
    st->running = false;
}

// ---- 右下角系统托盘气泡通知 ----
static void ShowBalloon(LPCWSTR title, LPCWSTR text) {
    g_nid.uFlags = NIF_INFO | NIF_ICON;
    g_nid.dwInfoFlags = NIIF_INFO;
    g_nid.uTimeout = 3000;
    wcsncpy(g_nid.szInfoTitle, title, _countof(g_nid.szInfoTitle) - 1);
    g_nid.szInfoTitle[_countof(g_nid.szInfoTitle) - 1] = L'\0';
    wcsncpy(g_nid.szInfo, text, _countof(g_nid.szInfo) - 1);
    g_nid.szInfo[_countof(g_nid.szInfo) - 1] = L'\0';
    if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid)) {
        MessageBeep(MB_ICONASTERISK);
    }
}

// ---- 更新主窗口“左/右键状态 开/关”标签 ----
static void updateStatusLabel() {
    if (!g_stStatus) return;
    std::wstring s = L"左键: " + std::wstring(g_disabled[0].load() ? L"关" : L"开")
                   + L"      右键: " + std::wstring(g_disabled[1].load() ? L"关" : L"开");
    SetWindowTextW(g_stStatus, s.c_str());
}

// ---- 低层鼠标钩子 ----
static LRESULT CALLBACK MouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        MSLLHOOKSTRUCT* p = (MSLLHOOKSTRUCT*)lParam;
        if (p->flags & LLMHF_INJECTED)
            return CallNextHookEx(g_hMouse, nCode, wParam, lParam);
        bool isL = (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP);
        bool isR = (wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP);
        if (isL || isR) {
            int  btn  = isL ? VK_LBUTTON : VK_RBUTTON;
            int  idx  = btnIndex(btn);
            BtnState* st = &g_btn[idx];
            bool down = (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN);

            // 检测 Tab 是否按住
            bool tabHeld = (GetAsyncKeyState(VK_TAB) & 0x8000);

            if (down && tabHeld) {
                // Tab+按键：切换禁用/启用
                bool wasDisabled = g_disabled[idx].load();
                g_disabled[idx] = !wasDisabled;
                if (!wasDisabled) {
                    ShowBalloon(L"ajian autoclicker0.4.5",
                        (btn == VK_LBUTTON) ? L"左键连点已禁用" : L"右键连点已禁用");
                } else {
                    ShowBalloon(L"ajian autoclicker0.4.5",
                        (btn == VK_LBUTTON) ? L"左键连点已启用" : L"右键连点已启用");
                }
                updateStatusLabel();
                g_passthrough[idx] = true;   // 0.4.3 行为：标记本次按下周期，DOWN 透传
                return CallNextHookEx(g_hMouse, nCode, wParam, lParam);
            }

            // 切换手势的释放：透传并清除标记（与 DOWN 成对，避免目标程序只收 DOWN 没收 UP 而卡长按）
            if (g_passthrough[idx]) {
                if (!down) g_passthrough[idx] = false;
                return CallNextHookEx(g_hMouse, nCode, wParam, lParam);
            }

            // 如果该键已被禁用，直接透传，不连点
            if (g_disabled[idx]) {
                return CallNextHookEx(g_hMouse, nCode, wParam, lParam);
            }

            // 正常连点逻辑
            if (down) {
                if (!st->running.exchange(true))
                    std::thread(clickerLoop, btn, st).detach();
                return 1;
            } else {
                st->stop = true;
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hMouse, nCode, wParam, lParam);
}

static void readEdits() {
    auto get = [](HWND e) -> int {
        wchar_t b[32] = {0}; GetWindowTextW(e, b, 31); return _wtoi(b);
    };
    int iv = get(g_edMin);  if (iv > 0) g_cfg.minInterval = iv;
    int jv = get(g_edMax);  if (jv > 0) g_cfg.maxInterval = jv;
    int hv = get(g_edHold); if (hv > 0) g_cfg.holdMs = hv;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { SendMessageW(h, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_COMMAND:
        if (HIWORD(w) == EN_CHANGE) {
            readEdits();
        } else {
            WORD id = LOWORD(w);
            if (id == ID_TRAY_OPEN) {
                ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); return 0;
            }
            if (id == ID_TRAY_EXIT) {
                SendMessageW(h, WM_CLOSE, 0, 0); return 0;
            }
        }
        break;
    case WM_APP_TRAY: {
        UINT msgId = LOWORD(l);
        if (msgId == WM_RBUTTONUP || msgId == WM_RBUTTONDOWN || msgId == WM_CONTEXTMENU) {
            POINT pt; GetCursorPos(&pt);
            HMENU hMenu = CreatePopupMenu();
            AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN, L"打开主窗口");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"退出");
            SetForegroundWindow(h);
            TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                           pt.x, pt.y, 0, h, NULL);
            PostMessageW(h, WM_NULL, 0, 0);
            DestroyMenu(hMenu);
        } else if (msgId == WM_LBUTTONUP || msgId == WM_LBUTTONDBLCLK) {
            ShowWindow(h, SW_RESTORE); SetForegroundWindow(h);
        }
        return 0;
    }
    case WM_CLOSE: {
        int r = MessageBoxW(h, L"确定退出应用？", L"连点器",
                            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (r == IDYES) {
            // 先卸载钩子，避免 cfgSave 等待脚本期间冻结鼠标输入
            if (g_hMouse) { UnhookWindowsHookEx(g_hMouse); g_hMouse = NULL; }
            cfgSave(g_cfg.minInterval.load(), g_cfg.maxInterval.load(), g_cfg.holdMs.load());
            DestroyWindow(h);
        }
        return 0;
    }
    case WM_DESTROY:
        for (int i = 0; i < 2; ++i) { g_btn[i].stop = true; g_btn[i].running = false; }
        if (g_hMouse) UnhookWindowsHookEx(g_hMouse);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(h, m, w, l);
}

static void parseArgs() {
    char* cmd = GetCommandLineA();
    char* tok = strtok(cmd, " \t");
    while (tok) {
        std::string a = tok;
        if (a == "-i" || a == "--min") {
            tok = strtok(NULL, " \t"); if (tok) { int v = atoi(tok); if (v > 0) g_cfg.minInterval = v; }
        } else if (a == "-j" || a == "--max") {
            tok = strtok(NULL, " \t"); if (tok) { int v = atoi(tok); if (v > 0) g_cfg.maxInterval = v; }
        } else if (a == "-h" || a == "--hold") {
            tok = strtok(NULL, " \t"); if (tok) { int v = atoi(tok); if (v > 0) g_cfg.holdMs = v; }
        }
        tok = strtok(NULL, " \t");
    }
}

// ---- 检测当前进程是否以管理员身份运行（UIPI：非管理员无法向高权限程序注入输入）----
static bool IsElevated() {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev = {0};
    DWORD sz = 0;
    BOOL elevated = FALSE;
    if (GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &sz))
        elevated = elev.TokenIsElevated;
    CloseHandle(token);
    return elevated != FALSE;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    if (!IsElevated()) {
        MessageBoxW(NULL, L"请用管理员身份执行", L"ajian autoclicker0.4.5",
                    MB_OK | MB_ICONWARNING);
        return 0;   // 非管理员直接退出
    }
    {   // 弹出主窗口前，先读上次保存的参数
        int mi = g_cfg.minInterval.load(), ma = g_cfg.maxInterval.load(), ho = g_cfg.holdMs.load();
        cfgLoad(mi, ma, ho);
        g_cfg.minInterval = mi; g_cfg.maxInterval = ma; g_cfg.holdMs = ho;
    }
    parseArgs();
    WNDCLASSW wc{};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"AutoClickerWnd";
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    g_hWnd = CreateWindowExW(
        WS_EX_TOPMOST, L"AutoClickerWnd", L"ajian autoclicker0.4.5",
        WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX,
        200, 200, 400, 280, NULL, NULL, hInst, NULL);

    CreateWindowExW(0, L"STATIC", L"最小间隔(ms):", WS_CHILD | WS_VISIBLE, 12, 20, 110, 20, g_hWnd, NULL, hInst, NULL);
    g_edMin = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 130, 16, 80, 22, g_hWnd, NULL, hInst, NULL);

    CreateWindowExW(0, L"STATIC", L"最大间隔(ms):", WS_CHILD | WS_VISIBLE, 12, 50, 110, 20, g_hWnd, NULL, hInst, NULL);
    g_edMax = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 130, 46, 80, 22, g_hWnd, NULL, hInst, NULL);

    CreateWindowExW(0, L"STATIC", L"长按阈值(ms):", WS_CHILD | WS_VISIBLE, 12, 80, 110, 20, g_hWnd, NULL, hInst, NULL);
    g_edHold = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 130, 76, 80, 22, g_hWnd, NULL, hInst, NULL);

    g_stStatus = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | SS_LEFT, 12, 118, 360, 20, g_hWnd, NULL, hInst, NULL);
    updateStatusLabel();

    CreateWindowExW(0, L"STATIC",
        L"Tab+左/右键 禁用/启用连点  |  Esc 退出",
        WS_CHILD | WS_VISIBLE, 12, 200, 340, 20, g_hWnd, NULL, hInst, NULL);
    CreateWindowExW(0, L"STATIC", L"林剑开发AC，别当菜鸡了",
        WS_CHILD | WS_VISIBLE, 12, 226, 340, 20, g_hWnd, NULL, hInst, NULL);

    wchar_t buf[16];
    wsprintfW(buf, L"%d", g_cfg.minInterval.load()); SetWindowTextW(g_edMin, buf);
    wsprintfW(buf, L"%d", g_cfg.maxInterval.load()); SetWindowTextW(g_edMax, buf);
    wsprintfW(buf, L"%d", g_cfg.holdMs.load());      SetWindowTextW(g_edHold, buf);

    HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    EnumChildWindows(g_hWnd, [](HWND c, LPARAM p) -> BOOL {
        SendMessageW(c, WM_SETFONT, p, TRUE); return TRUE;
    }, (LPARAM)f);
    ShowWindow(g_hWnd, SW_SHOW);
    SetFocus(g_hWnd);

    HICON hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(101));
    SendMessageW(g_hWnd, WM_SETICON, ICON_BIG, (LPARAM)hIcon);
    SendMessageW(g_hWnd, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);

    g_nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_nid.hWnd   = g_hWnd;
    g_nid.uID    = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon  = hIcon ? hIcon : LoadIconW(NULL, IDI_APPLICATION);
    lstrcpyW(g_nid.szTip, L"ajian autoclicker0.4.5");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);

    g_hMouse = SetWindowsHookExW(WH_MOUSE_LL, MouseProc, hInst, 0);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
