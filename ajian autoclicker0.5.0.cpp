// ajian autoclicker0.5.0.cpp  —  Windows 连点器（虚拟鼠标 / 驱动级，Unicode）
//
// 0.5.0 核心变化：建立「虚拟鼠标」（Interception 内核输入驱动模拟的真实输入设备）。
//   - 实际鼠标 = 控制器：按住左/右键 -> 虚拟鼠标以 [min,max]ms 随机间隔自动连点；松开停止。
//   - 实际鼠标的左右键"点击"本身【不录入系统】，全部由虚拟鼠标产出（短按=1次，按住超阈值=连点）。
//   - 实际鼠标的移动、滚轮照常转发，光标照常用。
//   - 因虚拟鼠标是系统认可的"真实设备"，彻底绕过 UIPI，本程序【无需管理员】也能向高权限窗口注入。
//   ⚠️ 反作弊红线：Interception 属驱动级输入模拟，带反作弊的联机游戏（VAC/EAC/BattlEye 等）可能判外挂封号。
//      仅建议单机/离线/无反作弊场景使用。
//
// 动态加载 interception.dll：编译时无需静态库，运行时同目录放 interception.dll + 已安装驱动即可。
//
// 编译（静态链接，双击即跑）:
//   g++ -O2 -Wall -static -pthread -mwindows "ajian autoclicker0.5.0.cpp" autoclicker_res.o -o "ajian autoclicker0.5.0.exe" -lshell32
//
// 参数（命令行预设，弹窗里可实时改）:
//   -i N   最小点击间隔(ms)，默认 90
//   -j N   最大点击间隔(ms)，默认 110
//   -h N   长按触发阈值(ms)，默认 300
//
// 操作：Tab+左/右键 禁用/启用连点 ｜ 关闭窗口 / Esc 退出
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

// ---------- Interception 常量/结构体（来自官方 interception.h，动态绑定用）----------
#define INTERCEPTION_KEYBOARD(index) ((index) + 1)
#define INTERCEPTION_MOUSE(index)    ((index) + 11)
#define INTERCEPTION_FILTER_MOUSE_ALL 0xFFFFu
#define INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN   0x001u
#define INTERCEPTION_MOUSE_LEFT_BUTTON_UP     0x002u
#define INTERCEPTION_MOUSE_RIGHT_BUTTON_DOWN  0x004u
#define INTERCEPTION_MOUSE_RIGHT_BUTTON_UP    0x008u
#define INTERCEPTION_MOUSE_MIDDLE_BUTTON_DOWN 0x010u
#define INTERCEPTION_MOUSE_MIDDLE_BUTTON_UP   0x020u
#define INTERCEPTION_MOUSE_WHEEL              0x400u
#define INTERCEPTION_MOUSE_HWHEEL             0x800u

typedef struct {
    unsigned short state;
    unsigned short flags;
    short          rolling;
    int            x;
    int            y;
    unsigned int   information;
} InterceptionMouseStroke;

typedef void* (*PFN_create_context)(void);
typedef void  (*PFN_destroy_context)(void*);
typedef void  (*PFN_set_filter)(void*, int(*)(int), unsigned long);
typedef int   (*PFN_receive)(void*, int, void*, unsigned int);
typedef unsigned int (*PFN_send)(void*, int, const void*, unsigned int);
typedef int   (*PFN_is_keyboard)(int);
typedef int   (*PFN_is_mouse)(int);
typedef int   (*PFN_wait)(void*);

struct IcApi {
    HMODULE dll = NULL;
    PFN_create_context  create_context  = nullptr;
    PFN_destroy_context destroy_context = nullptr;
    PFN_set_filter      set_filter      = nullptr;
    PFN_receive         receive         = nullptr;
    PFN_send            send            = nullptr;
    PFN_is_keyboard     is_keyboard     = nullptr;
    PFN_is_mouse        is_mouse        = nullptr;
    PFN_wait            wait            = nullptr;
};
static IcApi g_ic_api;
static void* g_ic = nullptr;          // InterceptionContext
static CRITICAL_SECTION g_cs;         // 保护 interception_send（worker 转发 + 连点线程 并发）

// ---------- 配置 / 状态 ----------
struct Cfg {
    std::atomic<int> minInterval{90};
    std::atomic<int> maxInterval{110};
    std::atomic<int> holdMs{300};
};
struct BtnState {
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
};
static BtnState g_btn[2];
static std::atomic<bool> g_disabled[2] = {false, false}; // [0]=左键禁用, [1]=右键禁用
static std::atomic<bool> g_exiting{false};
static Cfg        g_cfg;
static HWND       g_hWnd = NULL;
static HWND       g_edMin = NULL, g_edMax = NULL, g_edHold = NULL;
static HWND       g_stStatus = NULL;
static std::mt19937 g_rng(std::random_device{}());
static NOTIFYICONDATAW g_nid{};

// ---- 发送一次"虚拟鼠标"点击（当前光标位置，down+up）----
static void icSendMouse(int device, unsigned short state) {
    InterceptionMouseStroke s{};
    s.state = state;
    EnterCriticalSection(&g_cs);
    if (g_ic && g_ic_api.send) g_ic_api.send(g_ic, device, &s, 1);
    LeaveCriticalSection(&g_cs);
}
// ---- 原样转发一笔物理鼠标 stroke（移动/滚轮/中键）----
static void icForward(int device, InterceptionMouseStroke* s) {
    EnterCriticalSection(&g_cs);
    if (g_ic && g_ic_api.send) g_ic_api.send(g_ic, device, s, 1);
    LeaveCriticalSection(&g_cs);
}

// ---- 连点工作线程（每个键一条，互不影响）----
static void clickerLoop(int btn, int device, BtnState* st) {
    st->stop = false;
    unsigned short down = (btn == VK_LBUTTON) ? (unsigned short)INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN
                                              : (unsigned short)INTERCEPTION_MOUSE_RIGHT_BUTTON_DOWN;
    unsigned short up   = (btn == VK_LBUTTON) ? (unsigned short)INTERCEPTION_MOUSE_LEFT_BUTTON_UP
                                              : (unsigned short)INTERCEPTION_MOUSE_RIGHT_BUTTON_UP;
    auto start = std::chrono::steady_clock::now();
    // 阈值内：等待 holdMs；若期间松开 -> 视为一次短按，虚拟鼠标补 1 次点击
    while (!st->stop &&
           std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start).count() < g_cfg.holdMs.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (st->stop) {
        icSendMouse(device, down);
        icSendMouse(device, up);
        st->running = false;
        return;
    }
    // 进入连点：每次从 [min, max] 随机取整数作为延迟
    while (!st->stop) {
        icSendMouse(device, down);
        int lo = g_cfg.minInterval.load();
        int hi = g_cfg.maxInterval.load();
        if (hi < lo) hi = lo;
        int range = hi - lo + 1;
        int d = lo + (int)(g_rng() % (unsigned)range);
        std::this_thread::sleep_for(std::chrono::milliseconds(d));
        if (st->stop) { icSendMouse(device, up); break; }   // 收尾：保证 down/up 成对
        icSendMouse(device, up);
    }
    st->running = false;
}

// ---- 系统托盘气泡通知 ----
static void ShowBalloon(LPCWSTR title, LPCWSTR text) {
    g_nid.uFlags = NIF_INFO | NIF_ICON;
    g_nid.dwInfoFlags = NIIF_INFO;
    g_nid.uTimeout = 3000;
    wcsncpy(g_nid.szInfoTitle, title, _countof(g_nid.szInfoTitle) - 1);
    g_nid.szInfoTitle[_countof(g_nid.szInfoTitle) - 1] = L'\0';
    wcsncpy(g_nid.szInfo, text, _countof(g_nid.szInfo) - 1);
    g_nid.szInfo[_countof(g_nid.szInfo) - 1] = L'\0';
    if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid)) MessageBeep(MB_ICONASTERISK);
}

// ---- 更新主窗口"左/右键状态 开/关"标签 ----
static void updateStatusLabel() {
    if (!g_stStatus) return;
    std::wstring s = L"左键: " + std::wstring(g_disabled[0].load() ? L"关" : L"开")
                   + L"      右键: " + std::wstring(g_disabled[1].load() ? L"关" : L"开");
    SetWindowTextW(g_stStatus, s.c_str());
}

// ---- worker 线程：跑 interception_receive 鼠标循环 ----
static DWORD WINAPI MouseWorker(LPVOID) {
    InterceptionMouseStroke s;
    while (!g_exiting) {
        int device = g_ic_api.wait(g_ic);          // 阻塞等任意鼠标设备事件
        if (g_exiting) break;
        if (device == 0) continue;
        if (!g_ic_api.is_mouse(device)) continue;
        int n = g_ic_api.receive(g_ic, device, &s, 1);
        if (n <= 0) continue;

        // 只关心左右键；移动/滚轮/中键一律原样转发
        unsigned short b = s.state & (INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN | INTERCEPTION_MOUSE_LEFT_BUTTON_UP
                                    | INTERCEPTION_MOUSE_RIGHT_BUTTON_DOWN | INTERCEPTION_MOUSE_RIGHT_BUTTON_UP
                                    | INTERCEPTION_MOUSE_MIDDLE_BUTTON_DOWN | INTERCEPTION_MOUSE_MIDDLE_BUTTON_UP);
        if (b == 0) { icForward(device, &s); continue; }                 // 移动/滚轮
        if (b & (INTERCEPTION_MOUSE_MIDDLE_BUTTON_DOWN | INTERCEPTION_MOUSE_MIDDLE_BUTTON_UP)) {
            icForward(device, &s); continue;                            // 中键不处理
        }
        bool isDown = (b & (INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN | INTERCEPTION_MOUSE_RIGHT_BUTTON_DOWN)) != 0;
        int  idx = (b & INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN) ? 0 : 1;
        int  btn = (b & INTERCEPTION_MOUSE_LEFT_BUTTON_DOWN) ? VK_LBUTTON : VK_RBUTTON;

        if (isDown) {
            bool tabHeld = (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
            if (tabHeld) {
                // Tab+按键：切换禁用/启用（实际点击不录入，也不连点）
                bool was = g_disabled[idx].load();
                g_disabled[idx] = !was;
                ShowBalloon(L"ajian autoclicker0.5.0",
                    (btn == VK_LBUTTON)
                        ? (was ? L"左键连点已启用" : L"左键连点已禁用")
                        : (was ? L"右键连点已启用" : L"右键连点已禁用"));
                updateStatusLabel();
                // 消费这笔物理点击（不转发、不连点）
            } else if (g_disabled[idx].load()) {
                // 已禁用：消费物理点击，啥也不做
            } else {
                // 启用：实际鼠标按下 -> 启动虚拟鼠标连点；消费物理点击
                if (!g_btn[idx].running.exchange(true))
                    std::thread(clickerLoop, btn, device, &g_btn[idx]).detach();
            }
        } else {
            // 抬起：若处于连点会话则停止（消费，由虚拟鼠标收尾）；否则消费
            if (g_btn[idx].running.load()) g_btn[idx].stop = true;
        }
    }
    return 0;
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
            if (id == ID_TRAY_OPEN) { ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); return 0; }
            if (id == ID_TRAY_EXIT) { SendMessageW(h, WM_CLOSE, 0, 0); return 0; }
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
            TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, h, NULL);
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
            g_exiting = true;
            for (int i = 0; i < 2; ++i) g_btn[i].stop = true;
            cfgSave(g_cfg.minInterval.load(), g_cfg.maxInterval.load(), g_cfg.holdMs.load());
            DestroyWindow(h);
        }
        return 0;
    }
    case WM_DESTROY:
        g_exiting = true;
        for (int i = 0; i < 2; ++i) { g_btn[i].stop = true; g_btn[i].running = false; }
        if (g_ic && g_ic_api.destroy_context) g_ic_api.destroy_context(g_ic);
        g_ic = nullptr;
        if (g_ic_api.dll) { FreeLibrary(g_ic_api.dll); g_ic_api.dll = NULL; }
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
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

// 动态加载 interception.dll 并绑定 API
// 返回值：0=成功  1=dll 缺失（未放到同目录）  2=导出函数缺失（版本不匹配/损坏）
static int loadInterception() {
    g_ic_api.dll = LoadLibraryW(L"interception.dll");
    if (!g_ic_api.dll) return 1;
    auto get = [](LPCSTR n) -> FARPROC { return GetProcAddress(g_ic_api.dll, n); };
    g_ic_api.create_context  = (PFN_create_context)get("interception_create_context");
    g_ic_api.destroy_context = (PFN_destroy_context)get("interception_destroy_context");
    g_ic_api.set_filter      = (PFN_set_filter)get("interception_set_filter");
    g_ic_api.receive         = (PFN_receive)get("interception_receive");
    g_ic_api.send            = (PFN_send)get("interception_send");
    g_ic_api.is_keyboard     = (PFN_is_keyboard)get("interception_is_keyboard");
    g_ic_api.is_mouse        = (PFN_is_mouse)get("interception_is_mouse");
    g_ic_api.wait            = (PFN_wait)get("interception_wait");
    if (!(g_ic_api.create_context && g_ic_api.destroy_context && g_ic_api.set_filter
        && g_ic_api.receive && g_ic_api.send && g_ic_api.is_mouse && g_ic_api.wait)) {
        FreeLibrary(g_ic_api.dll); g_ic_api.dll = NULL; return 2;
    }
    return 0;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    // 0.5.0：UIPI 已由虚拟鼠标绕过，本程序无需管理员；但未装驱动/interception.dll 则无法运行
    int lr = loadInterception();
    if (lr != 0) {
        if (lr == 1) {
            MessageBoxW(NULL,
                L"错误：未找到 interception.dll（请将其放到本程序同目录）\r\n请阅读《ajian autoclicker 0.5.0 安装与反作弊说明.md》，或加 QQ 3778247612 联系作者",
                L"ajian autoclicker0.5.0", MB_OK | MB_ICONERROR);
        } else {
            MessageBoxW(NULL,
                L"错误：interception.dll 缺少必要导出函数（版本不匹配或已损坏）\r\n请阅读《ajian autoclicker 0.5.0 安装与反作弊说明.md》，或加 QQ 3778247612 联系作者",
                L"ajian autoclicker0.5.0", MB_OK | MB_ICONERROR);
        }
        return 0;
    }
    g_ic = g_ic_api.create_context();
    if (!g_ic) {
        MessageBoxW(NULL,
            L"错误：Interception 驱动未加载（create_context 返回空，请确认驱动已安装并启用）\r\n请阅读《ajian autoclicker 0.5.0 安装与反作弊说明.md》，或加 QQ 3778247612 联系作者",
            L"ajian autoclicker0.5.0", MB_OK | MB_ICONERROR);
        if (g_ic_api.dll) FreeLibrary(g_ic_api.dll);
        return 0;
    }
    // 只拦截鼠标设备（键盘完全不碰，避免影响打字）
    g_ic_api.set_filter(g_ic, g_ic_api.is_mouse, (unsigned long)INTERCEPTION_FILTER_MOUSE_ALL);
    InitializeCriticalSection(&g_cs);

    {   // 弹出主窗口前，先读上次保存的参数
        int mi = g_cfg.minInterval.load(), ma = g_cfg.maxInterval.load(), ho = g_cfg.holdMs.load();
        cfgLoad(mi, ma, ho);
        g_cfg.minInterval = mi; g_cfg.maxInterval = ma; g_cfg.holdMs = ho;
    }
    parseArgs();

    // 启动鼠标 worker 线程（虚拟鼠标事件循环在此跑，不占用 GUI 主线程）
    std::thread([]() { MouseWorker(nullptr); }).detach();

    WNDCLASSW wc{};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"AutoClickerWnd";
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    g_hWnd = CreateWindowExW(
        WS_EX_TOPMOST, L"AutoClickerWnd", L"ajian autoclicker0.5.0",
        WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX,
        200, 200, 400, 290, NULL, NULL, hInst, NULL);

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
        L"虚拟鼠标模式：实际鼠标按住=虚拟鼠标连点，实际点击不录入",
        WS_CHILD | WS_VISIBLE, 12, 150, 360, 20, g_hWnd, NULL, hInst, NULL);
    CreateWindowExW(0, L"STATIC",
        L"Tab+左/右键 禁用/启用连点  |  Esc 退出",
        WS_CHILD | WS_VISIBLE, 12, 200, 360, 20, g_hWnd, NULL, hInst, NULL);
    CreateWindowExW(0, L"STATIC", L"林剑开发AC，别当菜鸡了",
        WS_CHILD | WS_VISIBLE, 12, 226, 360, 20, g_hWnd, NULL, hInst, NULL);
    CreateWindowExW(0, L"STATIC", L"⚠ 驱动级：联机反作弊游戏有封号风险，仅单机用",
        WS_CHILD | WS_VISIBLE, 12, 252, 360, 20, g_hWnd, NULL, hInst, NULL);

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
    lstrcpyW(g_nid.szTip, L"ajian autoclicker0.5.0");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
