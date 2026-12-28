// 在活动控制台会话（session 1）里跑一个带参数的命令行，并抓输出。
//
// 与 session1_run.exe 的差别（三个都是必需的）：
//   1. argv[1] 是**完整命令行**，不是单个 exe 路径 —— smoke.exe 要 `--frames 20` 才能自己退出；
//   2. 超时后 TerminateProcess 掉整棵进程树 —— 老版本只 WaitForSingleObject 就返回，
//      子进程会活着把窗口留在桌面上（已踩过：桌面出现两个残留窗口）；
//   3. 超时仍然报告 exit code 并标注 timed_out，避免把「跑起来了」误读成「退出了」。
//
// Build: zig cc -target x86_64-windows-gnu -mcpu=baseline -O2 -o session1_run_cmd.exe session1_run_cmd.c
// Run:   session1_run_cmd.exe "<完整命令行>" <out-file> [timeout_sec]

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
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
    if (argc < 3) {
        printf("usage: session1_run_cmd.exe \"<command line>\" <out-file> [timeout_sec]\n");
        return 2;
    }
    DWORD timeout_ms = 60000u;
    if (argc >= 4) {
        DWORD secs = (DWORD)atoi(argv[3]);
        if (secs > 0u && secs < 3600u) timeout_ms = secs * 1000u;
    }

    HMODULE wts = LoadLibraryA("wtsapi32.dll");
    HMODULE adv = LoadLibraryA("advapi32.dll");
    if (!wts || !adv) { printf("cannot load wtsapi32/advapi32\n"); return 1; }

    PFN_WTSQueryUserToken q = (PFN_WTSQueryUserToken)(void *)GetProcAddress(wts, "WTSQueryUserToken");
    PFN_DuplicateTokenEx      d = (PFN_DuplicateTokenEx)(void *)GetProcAddress(adv, "DuplicateTokenEx");
    PFN_CreateProcessAsUserW  c = (PFN_CreateProcessAsUserW)(void *)GetProcAddress(adv, "CreateProcessAsUserW");
    if (!q || !d || !c) { printf("missing exports\n"); return 1; }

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

    wchar_t wcmdline[2048], wout[512];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, wcmdline, 2048);
    MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, wout, 512);

    wchar_t cmd[2400];
    _snwprintf(cmd, 2400, L"/c \"%s > \"%s\" 2>&1\"", wcmdline, wout);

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
    printf("launched pid=%lu, waiting up to %lu ms...\n", (unsigned long)pi.dwProcessId, (unsigned long)timeout_ms);

    DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    if (wait == WAIT_TIMEOUT) {
        // 整棵进程树一起杀：cmd 的子进程（smoke.exe）不会因为 cmd 死掉而退出。
        typedef HANDLE (WINAPI *PFN_CreateToolhelp32Snapshot)(DWORD, DWORD);
        typedef BOOL (WINAPI *PFN_Process32FirstW)(HANDLE, LPPROCESSENTRY32W);
        typedef BOOL (WINAPI *PFN_Process32NextW)(HANDLE, LPPROCESSENTRY32W);
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        PFN_CreateToolhelp32Snapshot snap = (PFN_CreateToolhelp32Snapshot)(void *)GetProcAddress(k32, "CreateToolhelp32Snapshot");
        PFN_Process32FirstW first = (PFN_Process32FirstW)(void *)GetProcAddress(k32, "Process32FirstW");
        PFN_Process32NextW  next  = (PFN_Process32NextW)(void *)GetProcAddress(k32, "Process32NextW");
        int killed = 0;
        if (snap && first && next) {
            HANDLE h = snap(TH32CS_SNAPPROCESS, 0);
            if (h != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe;
                memset(&pe, 0, sizeof(pe));
                pe.dwSize = sizeof(pe);
                if (first(h, &pe)) {
                    do {
                        if (pe.th32ParentProcessID == pi.dwProcessId && pe.th32ProcessID != 0u) {
                            HANDLE victim = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                            if (victim) { TerminateProcess(victim, 0xDEADu); killed++; CloseHandle(victim); }
                        }
                    } while (next(h, &pe));
                }
                CloseHandle(h);
            }
        }
        TerminateProcess(pi.hProcess, 0xDEADu);
        printf("TIMED OUT after %lu ms (killed %d child proc%s)\n",
               (unsigned long)timeout_ms, killed, killed == 1 ? "" : "s");
    } else {
        printf("exit code: %lu\n", (unsigned long)code);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(dup);
    CloseHandle(tok);
    return 0;
}
