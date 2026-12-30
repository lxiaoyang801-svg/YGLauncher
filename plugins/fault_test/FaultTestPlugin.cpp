#include "LauncherPluginAPI.h"
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

const SonicHostAPI* g_host = nullptr;

// 1. 空指针解引用崩溃 (Access Violation)
void TriggerNullDeref() {
    volatile int* p = nullptr;
    *p = 0x1234;
}

// 2. 整数除零异常 (Divide by Zero)
void TriggerDivZero() {
    volatile int a = 42;
    volatile int b = 0;
    volatile int c = a / b;
    (void)c;
}

// 3. 无限递归栈溢出 (Stack Overflow)
#pragma optimize("", off)
void TriggerStackOverflow(volatile int depth) {
    volatile char pad[4096];
    pad[0] = static_cast<char>(depth);
    TriggerStackOverflow(depth + 1);
}
#pragma optimize("", on)

// 4. 强制 abort / 未捕获异常
void TriggerAbort() {
    std::abort();
}

// 5. 内存泄漏暴涨（持续申请并写入物理页，突破 512MB Job Object 限制被 OS 强杀）
void TriggerMemoryLeak() {
    std::vector<char*> blocks;
    for (int i = 0; i < 600; ++i) {
        char* p = new char[1024 * 1024]; // 每次 1MB
        std::memset(p, i & 0xFF, 1024 * 1024); // 强制提交物理内存页
        blocks.push_back(p);
    }
}

// 6. 死循环卡死主线程（触发主程序连续心跳超时强杀并自动禁用）
void TriggerInfiniteLoop() {
    volatile uint64_t x = 0;
    while (true) {
        ++x;
    }
}

void ExecuteFaultById(int id) {
    switch (id) {
    case 1: TriggerNullDeref(); break;
    case 2: TriggerDivZero(); break;
    case 3: TriggerStackOverflow(1); break;
    case 4: TriggerAbort(); break;
    case 5: TriggerMemoryLeak(); break;
    case 6: TriggerInfiniteLoop(); break;
    default: break;
    }
}

BOOL WINAPI PluginOnLoad(const SonicHostAPI* host) {
    g_host = host;
    // 支持自动化压测：通过环境变量 YG_FAULT_ON_LOAD=1..6 在加载阶段直接触发故障
    wchar_t envBuf[16] = {};
    if (GetEnvironmentVariableW(L"YG_FAULT_ON_LOAD", envBuf, _countof(envBuf)) > 0) {
        int id = _wtoi(envBuf);
        if (id >= 1 && id <= 6) {
            ExecuteFaultById(id);
        }
    }
    return TRUE;
}

void WINAPI PluginOnUnload() {
    g_host = nullptr;
}

void WINAPI PluginOnClick(HWND hostHwnd, RECT anchorRectScreen) {
    (void)hostHwnd;
    // 自动化压测支持：YG_FAULT_ON_CLICK=1..6
    wchar_t envBuf[16] = {};
    if (GetEnvironmentVariableW(L"YG_FAULT_ON_CLICK", envBuf, _countof(envBuf)) > 0) {
        int id = _wtoi(envBuf);
        if (id >= 1 && id <= 6) {
            ExecuteFaultById(id);
            return;
        }
    }

    if (g_host && g_host->SetPopupActive) g_host->SetPopupActive(TRUE);

    HWND hDummy = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP,
                                  anchorRectScreen.left, anchorRectScreen.top, 1, 1,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, 1, L"1. 触发空指针崩溃 (0xC0000005)");
    AppendMenuW(hMenu, MF_STRING, 2, L"2. 触发整数除零崩溃 (0xC0000094)");
    AppendMenuW(hMenu, MF_STRING, 3, L"3. 触发无限递归栈溢出 (0xC00000FD)");
    AppendMenuW(hMenu, MF_STRING, 4, L"4. 触发 std::abort() 强杀");
    AppendMenuW(hMenu, MF_STRING, 5, L"5. 触发内存暴涨超 512MB (Job 强杀)");
    AppendMenuW(hMenu, MF_STRING, 6, L"6. 触发死循环卡死 (心跳超时强杀)");

    if (hDummy) SetForegroundWindow(hDummy);
    UINT cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
                              anchorRectScreen.left, anchorRectScreen.top, 0, hDummy, nullptr);
    DestroyMenu(hMenu);
    if (hDummy) DestroyWindow(hDummy);
    if (g_host && g_host->SetPopupActive) g_host->SetPopupActive(FALSE);

    if (cmd >= 1 && cmd <= 6) {
        ExecuteFaultById(static_cast<int>(cmd));
    }
}

void WINAPI PluginOnToggle(HWND hostHwnd) {
    RECT rc = {};
    POINT pt = {};
    GetCursorPos(&pt);
    rc = { pt.x, pt.y, pt.x + 24, pt.y + 24 };
    PluginOnClick(hostHwnd, rc);
}

const SonicPluginAPI g_api = {
    SONIC_PLUGIN_API_VERSION,
    L"yg.fault_test",
    L"故障隔离压测",
    L"用于测试空指针/除零/栈溢出/abort/爆内存/死循环隔离与自动禁用",
    L"1.0.0",
    &PluginOnLoad,
    &PluginOnUnload,
    &PluginOnClick,
    &PluginOnToggle
};

} // namespace

extern "C" __declspec(dllexport) const SonicPluginAPI* WINAPI SonicPlugin_GetAPI() {
    return &g_api;
}
