// See crash_log.h.
#include <windows.h>
#include <dbghelp.h>
#include <cstdio>
#include <cstring>

#include "crash_log.h"
#include "debug_log.h"

namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;

// "module.dll+0x1234", or the bare address when it is in no module.
void Describe(const void* address, char* out, size_t size) {
    MEMORY_BASIC_INFORMATION info = {};
    char path[MAX_PATH] = {};
    if (VirtualQuery(address, &info, sizeof(info)) != 0 && info.AllocationBase != nullptr &&
        GetModuleFileNameA((HMODULE)info.AllocationBase, path, sizeof(path)) != 0) {
        const char* name = strrchr(path, '\\');
        snprintf(out, size, "%s+0x%zx", name ? name + 1 : path, (size_t)((const char*)address - (const char*)info.AllocationBase));
    } else {
        snprintf(out, size, "%p", address);
    }
}

void WriteDump(EXCEPTION_POINTERS* info) {
    char path[512];
    if (!GetDebugLogPath(path, sizeof(path))) {
        return;
    }
    char* dot = strrchr(path, '.');
    if (dot == nullptr || (size_t)(dot - path) + sizeof("_crash.dmp") > sizeof(path)) {
        return;
    }
    strcpy(dot, "_crash.dmp");
    // Loaded here, not linked: nothing but a crash needs it.
    HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
    auto write = dbghelp ? (decltype(&MiniDumpWriteDump))GetProcAddress(dbghelp, "MiniDumpWriteDump") : nullptr;
    HANDLE file = write ? CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)
                        : INVALID_HANDLE_VALUE;
    if (file == INVALID_HANDLE_VALUE) {
        printf("[opengl32_enh_cpp] crash: could not write %s\n", path);
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION exception = {GetCurrentThreadId(), info, FALSE};
    BOOL ok = write(GetCurrentProcess(), GetCurrentProcessId(), file,
                    (MINIDUMP_TYPE)(MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory), &exception,
                    nullptr, nullptr);
    CloseHandle(file);
    printf("[opengl32_enh_cpp] crash: %s %s\n", ok ? "details saved in" : "could not write", path);
}

LONG WINAPI OnCrash(EXCEPTION_POINTERS* info) {
    static LONG entered = 0;
    if (InterlockedExchange(&entered, 1) == 0) {
        const EXCEPTION_RECORD& e = *info->ExceptionRecord;
        char where[MAX_PATH + 32];
        Describe(e.ExceptionAddress, where, sizeof(where));
        printf("[opengl32_enh_cpp] crash: exception 0x%08lx at %s", e.ExceptionCode, where);
        if (e.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e.NumberParameters >= 2) {
            printf(", %s address 0x%p", e.ExceptionInformation[0] == 1 ? "writing" : "reading",
                   (void*)e.ExceptionInformation[1]);
        }
        printf("\n");
#if defined(_M_IX86)
        const CONTEXT& c = *info->ContextRecord;
        printf("[opengl32_enh_cpp] crash: eax %08lx ebx %08lx ecx %08lx edx %08lx esi %08lx edi %08lx ebp %08lx esp %08lx\n",
               c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp, c.Esp);
        // Not a proper unwind (the game has no frame data to unwind with): every value on the
        // stack that points into a module, which is the call chain plus some leftovers.
        printf("[opengl32_enh_cpp] crash: on the stack:");
        const uintptr_t* stack = (const uintptr_t*)c.Esp;
        MEMORY_BASIC_INFORMATION region = {};
        size_t readable = VirtualQuery(stack, &region, sizeof(region)) != 0
                              ? ((uintptr_t)region.BaseAddress + region.RegionSize - (uintptr_t)stack) / sizeof(uintptr_t)
                              : 0;
        int shown = 0;
        for (size_t i = 0; i < readable && i < 1024 && shown < 24; ++i) {
            MEMORY_BASIC_INFORMATION target = {};
            if (stack[i] >= 0x10000 && VirtualQuery((const void*)stack[i], &target, sizeof(target)) != 0 &&
                target.Type == MEM_IMAGE && (target.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0) {
                Describe((const void*)stack[i], where, sizeof(where));
                printf(" %s", where);
                ++shown;
            }
        }
        printf("\n");
#endif
        WriteDump(info);
    }
    return g_previous != nullptr ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void InstallCrashLog() {
    g_previous = SetUnhandledExceptionFilter(OnCrash);
}
