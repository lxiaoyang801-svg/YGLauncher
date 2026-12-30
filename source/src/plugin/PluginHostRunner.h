#pragma once

#include <windows.h>

namespace sonic {

// 当 YGLauncher.exe 以 --plugin-host 参数自拉起时进入此轻量沙箱分支
int RunPluginHostMode(HINSTANCE hInstance, int argc, LPWSTR* argv);

} // namespace sonic
