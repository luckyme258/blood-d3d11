#ifndef BLOOD_UI_CRASH_DUMP_H
#define BLOOD_UI_CRASH_DUMP_H

#ifdef __cplusplus
extern "C" {
#endif

/* 装进程内未处理异常捕获。json_path 是崩溃报告落点（UTF-8，可相对）。
 * 装完之后进程崩在哪儿都会写出一份自描述 JSON，而不是只留一个 exit code。
 * 失败（路径转不了 / 没装成）时返回时无副作用，可安全重复调用。 */
void crash_dump_install(const char *json_path);

/* 同上，另外在崩溃时写一份 minidump（含全部线程的 CONTEXT）。
 * dump_path 为 NULL 或空则只写 JSON。
 * minidump 走系统自带的 dbghelp.dll，不需要装任何 SDK。 */
void crash_dump_install_ex(const char *json_path, const char *dump_path);

/* 1 = 已装 */
int crash_dump_is_installed(void);

#ifdef __cplusplus
}
#endif

#endif /* BLOOD_UI_CRASH_DUMP_H */
