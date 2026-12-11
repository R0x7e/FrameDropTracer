// elevation_util.cpp - 基于 TokenElevation 的权限提升状态判定
#include "elevation_util.h"

const char* elevationStateName(ElevationState state) {
    switch (state) {
        case ElevationState::Elevated:    return "已提升";
        case ElevationState::NotElevated: return "未提升";
        case ElevationState::Unknown:     return "未知";
        default:                          return "未知";
    }
}

ElevationState queryElevationState(const ElevationApi& api) {
    HANDLE token = nullptr;
    if (!api.openProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return ElevationState::Unknown;
    }

    TOKEN_ELEVATION elevation{};
    DWORD returned = 0;
    BOOL ok = api.getTokenInformation(token, TokenElevation, &elevation,
                                      sizeof(elevation), &returned);
    api.closeHandle(token);

    if (!ok || returned != sizeof(elevation)) {
        return ElevationState::Unknown;
    }

    return elevation.TokenIsElevated ? ElevationState::Elevated
                                     : ElevationState::NotElevated;
}

PermissionMessage etwPermissionMessage(bool etwStarted,
                                       ElevationState elevation,
                                       const std::string& lastError) {
    PermissionMessage msg;

    if (etwStarted) {
        if (elevation != ElevationState::Elevated) {
            msg.level = PermissionMessageLevel::Info;
            msg.text = "权限自检为“" + std::string(elevationStateName(elevation)) +
                       "”，但 ETW 会话已成功启动；以实际启动结果为准。";
        }
        return msg;
    }

    msg.level = PermissionMessageLevel::Warn;
    if (elevation == ElevationState::NotElevated) {
        msg.text = "ETW 会话启动失败（" + lastError +
                   "）；当前进程未以提升权限运行，请右键“以管理员身份运行”。";
    } else if (elevation == ElevationState::Unknown) {
        msg.text = "ETW 会话启动失败（" + lastError +
                   "）；无法确认进程权限状态，请尝试右键“以管理员身份运行”。";
    } else {
        msg.text = "ETW 会话启动失败（" + lastError + "）。";
    }
    return msg;
}
