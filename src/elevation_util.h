// elevation_util.h - 进程权限提升状态判定（供权限提示与测试注入使用）
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <string>

// 三态而非 bool：权限查询失败不能等价于“未提升”。
enum class ElevationState {
    Elevated,
    NotElevated,
    Unknown
};

const char* elevationStateName(ElevationState state);

// 可注入的 Win32 API 集合；生产代码使用空构造（真实系统 API），
// 测试可替换为桩函数覆盖 Elevated / NotElevated / Unknown 分支。
struct ElevationApi {
    BOOL (WINAPI *openProcessToken)(HANDLE, DWORD, PHANDLE) = ::OpenProcessToken;
    BOOL (WINAPI *getTokenInformation)(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, DWORD*) = ::GetTokenInformation;
    BOOL (WINAPI *closeHandle)(HANDLE) = ::CloseHandle;
};

// 判断当前进程令牌是否处于提升态。
ElevationState queryElevationState(const ElevationApi& api = ElevationApi{});

enum class PermissionMessageLevel {
    None,
    Info,
    Warn
};

struct PermissionMessage {
    PermissionMessageLevel level = PermissionMessageLevel::None;
    std::string text;
};

// 根据 ETW 实际启动结果与权限自检状态生成提示。
// 原则：ETW 成功是最高判据；权限状态只用于解释失败原因。
PermissionMessage etwPermissionMessage(bool etwStarted,
                                       ElevationState elevation,
                                       const std::string& lastError);
