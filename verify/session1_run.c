// Launch a program inside the active console session (session 1) from session 0.
// Needed because swapchain creation requires the desktop compositor, and this agent
// runs as SYSTEM in session 0. The launched program creates no window, so nothing
// appears on the user's desktop.
//
// Build: zig cc -O2 -o session1_run.exe session1_run.c
// Run:   session1_run.exe <exe-path> <out-file>

#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef BOOL (WINAPI *PFN_WTSQueryUserToken)(ULONG, PHANDLE);
typedef BOOL (WINAPI *PFN_DuplicateTokenEx)(HANDLE, DWORD, LPSECURITY_ATTRIBUTES,
                                            SECURITY_IMPERSONATION_LEVEL, TOKEN_TYPE, PHANDLE);
typedef BOOL (WINAPI *PFN_CreateProcessAsUserW)(HANDLE, LPCWSTR, LPWSTR,
                                                LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                                BOOL, DWORD, LPVOID, LPCWSTR,
                                                LPSTARTUPINFOW, LPPROCESS_INFORMATION);

static BOOL enable_priv(HANDLE tok, const wchar_t *name)
{
    LUID luid;
    if (!LookupPrivilegeValueW(NULL, name, &luid)) return FALSE;
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    return AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), NULL, NULL);
}

int main(int argc, char **argv)
{
    if (argc < 3) { printf("usage: session1_run.exe <exe> <out>\n"); return 2; }

    HMODULE kw = GetModuleHandleW(L"kernel32.dll");
    HMODULE wts = LoadLibraryA("wtsapi32.dll");
    HMODULE adv = LoadLibraryA("advapi32.dll");
    if (!wts || !adv) { printf("cannot load wtsapi32/advapi32\n"); return 1; }

    PFN_WTSQueryUserToken q = (PFN_WTSQueryUserToken)(void *)GetProcAddress(wts, "WTSQueryUserToken");
    PFN_DuplicateTokenEx      d = (PFN_DuplicateTokenEx)(void *)GetProcAddress(adv, "DuplicateTokenEx");
    PFN_CreateProcessAsUserW  c = (PFN_CreateProcessAsUserW)(void *)GetProcAddress(adv, "CreateProcessAsUserW");
    if (!q || !d || !c) { printf("missing exports\n"); return 1; }

    /* self-elevate our own token privileges */
    HANDLE self = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &self)) {
        enable_priv(self, L"SeTcbPrivilege");
        enable_priv(self, L"SeAssignPrimaryTokenPrivilege");
        enable_priv(self, L"SeIncreaseQuotaPrivilege");
        CloseHandle(self);
    }

    DWORD sid = WTSGetActiveConsoleSessionId();
    printf("console session: %lu\n", (unsigned long)sid);
    if (sid == 0xFFFFFFFFu) { printf("no active console session\n"); return 1; }

    HANDLE tok = NULL;
    if (!q(sid, &tok)) { printf("WTSQueryUserToken failed err=%lu\n", (unsigned long)GetLastError()); return 1; }

    HANDLE dup = NULL;
    if (!d(tok, MAXIMUM_ALLOWED, NULL, SecurityImpersonation, TokenPrimary, &dup)) {
        printf("DuplicateTokenEx failed err=%lu\n", (unsigned long)GetLastError());
        CloseHandle(tok); return 1;
    }

    wchar_t wexe[512], wout[512];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, wexe, 512);
    MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, wout, 512);

    wchar_t cmd[1600];
    _snwprintf(cmd, 1600, L"/c \"\"%s\" > \"%s\" 2>&1\"", wexe, wout);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.lpDesktop = L"winsta0\\default";
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    wchar_t cmdexe[MAX_PATH];
    GetSystemDirectoryW(cmdexe, MAX_PATH);
    wcscat_s(cmdexe, MAX_PATH, L"\\cmd.exe");

    if (!c(dup, cmdexe, cmd, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, NULL, NULL, &si, &pi)) {
        printf("CreateProcessAsUser failed err=%lu\n", (unsigned long)GetLastError());
        CloseHandle(dup); CloseHandle(tok); return 1;
    }
    printf("launched pid=%lu, waiting...\n", (unsigned long)pi.dwProcessId);

    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    printf("exit code: %lu\n", (unsigned long)code);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(dup);
    CloseHandle(tok);
    (void)kw;
    return 0;
}
