// elevation_probe.cpp - 权限提升状态判定探针（无需管理员权限）
//
// 用桩函数覆盖 TokenElevation 的 Elevated / NotElevated / Unknown 分支，
// 确保查询失败不会被误判为“未提升”，且令牌句柄总被关闭。
#include <cstdio>

#include "elevation_util.h"

namespace {

HANDLE fakeToken() { return reinterpret_cast<HANDLE>(0x1234); }

bool g_closed = false;

BOOL WINAPI openOk(HANDLE, DWORD, PHANDLE out) {
    *out = fakeToken();
    return TRUE;
}

BOOL WINAPI openFail(HANDLE, DWORD, PHANDLE) {
    return FALSE;
}

BOOL WINAPI queryElevated(HANDLE, TOKEN_INFORMATION_CLASS cls, LPVOID buf, DWORD len, DWORD* returned) {
    if (cls != TokenElevation || len < sizeof(TOKEN_ELEVATION) || !returned) return FALSE;
    TOKEN_ELEVATION value{};
    value.TokenIsElevated = 1;
    *static_cast<TOKEN_ELEVATION*>(buf) = value;
    *returned = sizeof(TOKEN_ELEVATION);
    return TRUE;
}

BOOL WINAPI queryNotElevated(HANDLE, TOKEN_INFORMATION_CLASS cls, LPVOID buf, DWORD len, DWORD* returned) {
    if (cls != TokenElevation || len < sizeof(TOKEN_ELEVATION) || !returned) return FALSE;
    TOKEN_ELEVATION value{};
    value.TokenIsElevated = 0;
    *static_cast<TOKEN_ELEVATION*>(buf) = value;
    *returned = sizeof(TOKEN_ELEVATION);
    return TRUE;
}

BOOL WINAPI queryFail(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, DWORD*) {
    return FALSE;
}

BOOL WINAPI queryShort(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, DWORD* returned) {
    if (returned) *returned = 0;
    return TRUE;
}

BOOL WINAPI closeOk(HANDLE h) {
    g_closed = (h == fakeToken());
    return TRUE;
}

ElevationApi makeApi(BOOL (WINAPI *open)(HANDLE, DWORD, PHANDLE),
                     BOOL (WINAPI *query)(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, DWORD*)) {
    ElevationApi api;
    api.openProcessToken = open;
    api.getTokenInformation = query;
    api.closeHandle = closeOk;
    return api;
}

int failures = 0;

void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

bool contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

} // namespace

int main() {
    g_closed = false;
    check("Elevated", queryElevationState(makeApi(openOk, queryElevated)) == ElevationState::Elevated);
    check("Elevated closes token", g_closed);
    g_closed = false;
    check("NotElevated", queryElevationState(makeApi(openOk, queryNotElevated)) == ElevationState::NotElevated);
    check("NotElevated closes token", g_closed);
    g_closed = false;
    check("OpenProcessToken failure => Unknown",
          queryElevationState(makeApi(openFail, queryElevated)) == ElevationState::Unknown);
    check("Open failure does not close token", !g_closed);
    g_closed = false;
    check("GetTokenInformation failure => Unknown",
          queryElevationState(makeApi(openOk, queryFail)) == ElevationState::Unknown);
    check("Query failure still closes token", g_closed);
    g_closed = false;
    check("Short returned length => Unknown",
          queryElevationState(makeApi(openOk, queryShort)) == ElevationState::Unknown);

    PermissionMessage m;

    m = etwPermissionMessage(true, ElevationState::Elevated, "");
    check("ETW success + Elevated => no message", m.level == PermissionMessageLevel::None);

    m = etwPermissionMessage(true, ElevationState::NotElevated, "");
    check("ETW success + NotElevated => info, not warn",
          m.level == PermissionMessageLevel::Info && contains(m.text, "已成功启动"));

    m = etwPermissionMessage(true, ElevationState::Unknown, "");
    check("ETW success + Unknown => info, not warn",
          m.level == PermissionMessageLevel::Info && contains(m.text, "已成功启动"));

    m = etwPermissionMessage(false, ElevationState::Elevated, "StartTrace failed (error 5)");
    check("ETW failure + Elevated => factual warn only",
          m.level == PermissionMessageLevel::Warn &&
          contains(m.text, "StartTrace failed (error 5)") &&
          !contains(m.text, "未以提升权限"));

    m = etwPermissionMessage(false, ElevationState::NotElevated, "StartTrace failed (error 5)");
    check("ETW failure + NotElevated => actionable warn",
          m.level == PermissionMessageLevel::Warn &&
          contains(m.text, "未以提升权限") && contains(m.text, "error 5"));

    m = etwPermissionMessage(false, ElevationState::Unknown, "StartTrace failed (error 5)");
    check("ETW failure + Unknown => non-definitive warn",
          m.level == PermissionMessageLevel::Warn &&
          contains(m.text, "无法确认") && contains(m.text, "error 5"));

    ElevationState real = queryElevationState();
    check("Real query returns valid state",
          real == ElevationState::Elevated ||
          real == ElevationState::NotElevated ||
          real == ElevationState::Unknown);
    std::printf("[INFO] current process elevation: %s\n", elevationStateName(real));

    std::printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
