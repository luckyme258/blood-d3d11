// 垫片：Blood 生成的 std.rt 引用了 WaitOnAddress / WakeByAddressAll（Win8+ 同步原语）。
// zig 的 mingw 库表里没有这两个导入项，这里用 GetProcAddress 动态绑定，提供真实实现。
#include <windows.h>

typedef BOOL(WINAPI *PFN_WaitOnAddress)(volatile void *, PVOID, SIZE_T, DWORD);
typedef void(WINAPI *PFN_WakeByAddressAll)(PVOID);
typedef void(WINAPI *PFN_WakeByAddressSingle)(PVOID);

BOOL WINAPI WaitOnAddress(volatile void *addr, PVOID compare, SIZE_T size, DWORD ms) {
    static PFN_WaitOnAddress fn = NULL;
    if (!fn) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        fn = (PFN_WaitOnAddress)GetProcAddress(k, "WaitOnAddress");
    }
    if (!fn) return FALSE;
    return fn(addr, compare, size, ms);
}

void WINAPI WakeByAddressAll(PVOID addr) {
    static PFN_WakeByAddressAll fn = NULL;
    if (!fn) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        fn = (PFN_WakeByAddressAll)GetProcAddress(k, "WakeByAddressAll");
    }
    if (fn) fn(addr);
}

void WINAPI WakeByAddressSingle(PVOID addr) {
    static PFN_WakeByAddressSingle fn = NULL;
    if (!fn) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        fn = (PFN_WakeByAddressSingle)GetProcAddress(k, "WakeByAddressSingle");
    }
    if (fn) fn(addr);
}
