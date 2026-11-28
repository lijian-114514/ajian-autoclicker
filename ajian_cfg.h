// ajian_cfg.h —— 连点器参数持久化
//
// 读取：程序启动、弹出主窗口之前调用 cfgLoad()。C:/ajian_autoclicker.cfg 优先，兜底 %LOCALAPPDATA%。
// 保存：程序退出前调用 cfgSave()。先直写 C:/；无权限则在桌面生成脚本借管理员权限写入，
//       并【等待脚本结束】后返回。兜底再写一份 %LOCALAPPDATA%。
//
// 【关键约束】cfgSave 会阻塞等待脚本结束（最多 30 秒）。调用前必须先卸载鼠标钩子，
//   否则主线程一停，钩子不被调用，会冻结全部鼠标输入（表现为点什么都反应、关不掉）。
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <windows.h>
#include <shellapi.h>
#include <ShlObj.h>

static const char* CFG_C = "C:/ajian_autoclicker.cfg";

inline static bool cfgWriteFile(const char* p, int mi, int ma, int ho) {
    FILE* f = fopen(p, "w");
    if (!f) return false;
    fprintf(f, "min=%d\nmax=%d\nhold=%d\n", mi, ma, ho);
    fclose(f);
    return true;
}

// 完整写入（含左右键开关状态）—— 0.5.0 标准版用
inline static bool cfgWriteFileFull(const char* p, int mi, int ma, int ho, int lf, int rt) {
    FILE* f = fopen(p, "w");
    if (!f) return false;
    fprintf(f, "min=%d\nmax=%d\nhold=%d\nleft=%d\nright=%d\n", mi, ma, ho, lf, rt);
    fclose(f);
    return true;
}

inline static bool cfgExistsOnC() {
    FILE* f = fopen(CFG_C, "r");
    if (!f) return false;
    fclose(f);
    return true;
}

// 读配置，成功返回 true
inline static bool cfgLoad(int& mi, int& ma, int& ho) {
    FILE* f = fopen(CFG_C, "r");
    if (!f) {
        const char* la = getenv("LOCALAPPDATA");
        char p[MAX_PATH];
        if (!la || snprintf(p, MAX_PATH, "%s/ajian_autoclicker.cfg", la) <= 0) return false;
        f = fopen(p, "r");
    }
    if (!f) return false;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        int v = 0;
        if      (sscanf(line, "min=%d",  &v) == 1 && v > 0) mi = v;
        else if (sscanf(line, "max=%d",  &v) == 1 && v > 0) ma = v;
        else if (sscanf(line, "hold=%d", &v) == 1 && v > 0) ho = v;
    }
    fclose(f);
    return true;
}

// 5 参版本：额外读取/回写左右键禁用状态（lf/rt: 非0=禁用）
inline static bool cfgLoad(int& mi, int& ma, int& ho, int& lf, int& rt) {
    FILE* f = fopen(CFG_C, "r");
    if (!f) {
        const char* la = getenv("LOCALAPPDATA");
        char p[MAX_PATH];
        if (!la || snprintf(p, MAX_PATH, "%s/ajian_autoclicker.cfg", la) <= 0) return false;
        f = fopen(p, "r");
    }
    if (!f) return false;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        int v = 0;
        if      (sscanf(line, "min=%d",  &v) == 1 && v > 0) mi = v;
        else if (sscanf(line, "max=%d",  &v) == 1 && v > 0) ma = v;
        else if (sscanf(line, "hold=%d", &v) == 1 && v > 0) ho = v;
        else if (sscanf(line, "left=%d",  &v) == 1) lf = (v ? 1 : 0);
        else if (sscanf(line, "right=%d", &v) == 1) rt = (v ? 1 : 0);
    }
    fclose(f);
    return true;
}

// 保存：直写 C:/；失败则桌面脚本提权写入并等脚本结束；再兜底 LOCALAPPDATA。
// 【调用前必须先卸载鼠标钩子】
inline static void cfgSave(int mi, int ma, int ho) {
    if (cfgWriteFile(CFG_C, mi, ma, ho)) return;   // 有权限直接写，毫秒级

    wchar_t desk[MAX_PATH], bat[MAX_PATH] = L"";
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_DESKTOP, NULL, 0, desk))) {
        lstrcpyW(bat, desk);
        lstrcatW(bat, L"\\ajian_ac_save.bat");
        FILE* bf = _wfopen(bat, L"w");
        if (bf) {
            fwprintf(bf, L"@echo off\r\n");
            fwprintf(bf, L"(echo min=%d\r\n", mi);
            fwprintf(bf, L"echo max=%d\r\n", ma);
            fwprintf(bf, L"echo hold=%d) > C:\\ajian_autoclicker.cfg\r\n", ho);
            fclose(bf);

            SHELLEXECUTEINFOW sei = { sizeof(sei) };
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = bat;
            sei.nShow = SW_HIDE;
            if (ShellExecuteExW(&sei) && sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 30000);   // 等脚本跑完，最多 30 秒
                CloseHandle(sei.hProcess);
            }
        }
    }
    DeleteFileW(bat);   // 无论成败都删脚本

    if (!cfgExistsOnC()) {   // 脚本没成功，兜底写 LOCALAPPDATA，参数不丢
        const char* la = getenv("LOCALAPPDATA");
        char p[MAX_PATH];
        if (la && snprintf(p, MAX_PATH, "%s/ajian_autoclicker.cfg", la) > 0)
            cfgWriteFile(p, mi, ma, ho);
    }
}

// 5 参版本：额外把左右键禁用状态写入保存脚本
inline static void cfgSave(int mi, int ma, int ho, int lf, int rt) {
    if (cfgWriteFileFull(CFG_C, mi, ma, ho, lf, rt)) return;   // 有权限直接写

    wchar_t desk[MAX_PATH], bat[MAX_PATH] = L"";
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_DESKTOP, NULL, 0, desk))) {
        lstrcpyW(bat, desk);
        lstrcatW(bat, L"\\ajian_ac_save.bat");
        FILE* bf = _wfopen(bat, L"w");
        if (bf) {
            fwprintf(bf, L"@echo off\r\n");
            fwprintf(bf, L"(echo min=%d\r\n", mi);
            fwprintf(bf, L"echo max=%d\r\n", ma);
            fwprintf(bf, L"echo hold=%d\r\n", ho);
            fwprintf(bf, L"echo left=%d\r\n", lf);
            fwprintf(bf, L"echo right=%d) > C:\\ajian_autoclicker.cfg\r\n", rt);
            fclose(bf);

            SHELLEXECUTEINFOW sei = { sizeof(sei) };
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = bat;
            sei.nShow = SW_HIDE;
            if (ShellExecuteExW(&sei) && sei.hProcess) {
                WaitForSingleObject(sei.hProcess, 30000);   // 等脚本跑完，最多 30 秒
                CloseHandle(sei.hProcess);
            }
        }
    }
    DeleteFileW(bat);   // 无论成败都删脚本

    if (!cfgExistsOnC()) {   // 脚本没成功，兜底写 LOCALAPPDATA，参数不丢
        const char* la = getenv("LOCALAPPDATA");
        char p[MAX_PATH];
        if (la && snprintf(p, MAX_PATH, "%s/ajian_autoclicker.cfg", la) > 0)
            cfgWriteFileFull(p, mi, ma, ho, lf, rt);
    }
}
