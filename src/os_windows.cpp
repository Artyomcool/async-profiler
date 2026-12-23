/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <cpuid.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <unistd.h>
#include "os.h"


// The number of 100ns intervals between 1601-01-01 and 1970-01-01
const u64 EPOCH_OFFSET = 116444736000000000ULL;

// Windows reports CPU times in 100ns units
const long FILETIME_TICKS_PER_SEC = 10000000;

static inline u64 toU64(const FILETIME& ft) {
    return (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

static size_t systemPageSize() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize;
}

static u64 performanceFrequency() {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    return freq.QuadPart;
}


class WindowsThreadList : public ThreadList {
  private:
    DWORD* _threads;
    u32 _capacity;

    void fill() {
        _index = _count = 0;

        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }

        DWORD pid = GetCurrentProcessId();
        THREADENTRY32 te;
        te.dwSize = sizeof(te);
        if (Thread32First(snapshot, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) {
                    continue;
                }
                if (_count >= _capacity) {
                    u32 new_capacity = _capacity * 2;
                    DWORD* new_threads = (DWORD*)realloc(_threads, new_capacity * sizeof(DWORD));
                    if (new_threads == NULL) {
                        break;
                    }
                    _threads = new_threads;
                    _capacity = new_capacity;
                }
                _threads[_count++] = te.th32ThreadID;
            } while (Thread32Next(snapshot, &te));
        }

        CloseHandle(snapshot);
    }

  public:
    WindowsThreadList() : _capacity(256) {
        _threads = (DWORD*)malloc(_capacity * sizeof(DWORD));
        if (_threads != NULL) {
            fill();
        }
    }

    ~WindowsThreadList() {
        free(_threads);
    }

    int next() {
        return (int)_threads[_index++];
    }

    void update() {
        if (_threads != NULL) {
            fill();
        }
    }
};


JitWriteProtection::JitWriteProtection(bool enable) {
    // Not required on Windows
}

JitWriteProtection::~JitWriteProtection() {
}


const size_t OS::page_size = systemPageSize();
const size_t OS::page_mask = OS::page_size - 1;
const long OS::clock_ticks_per_sec = FILETIME_TICKS_PER_SEC;

u64 OS::nanotime() {
    static const u64 freq = performanceFrequency();

    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    u64 ticks = counter.QuadPart;
    return ticks / freq * 1000000000 + ticks % freq * 1000000000 / freq;
}

u64 OS::micros() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (toU64(ft) - EPOCH_OFFSET) / 10;
}

void OS::sleep(u64 nanos) {
    Sleep((DWORD)((nanos + 999999) / 1000000));
}

void OS::uninterruptibleSleep(u64 nanos, volatile bool* flag) {
    // Sleep() is not interrupted on Windows
    if (*flag) {
        OS::sleep(nanos);
    }
}

u64 OS::overrun(siginfo_t* siginfo) {
    return 0;
}

u64 OS::processStartTime() {
    static u64 start_time = 0;

    if (start_time == 0) {
        FILETIME creation, exit, kernel, user;
        if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
            start_time = (toU64(creation) - EPOCH_OFFSET) / 10000;
        }
    }

    return start_time;
}

u64 OS::hton64(u64 x) {
    return __builtin_bswap64(x);
}

u64 OS::ntoh64(u64 x) {
    return __builtin_bswap64(x);
}

int OS::getMaxThreadId() {
    return 0x7fffffff;
}

int OS::processId() {
    static const int self_pid = (int)GetCurrentProcessId();

    return self_pid;
}

int OS::threadId() {
    return (int)GetCurrentThreadId();
}

const char* OS::schedPolicy(int thread_id) {
    // Not used on Windows
    return "SCHED_OTHER";
}

bool OS::threadName(int thread_id, char* name_buf, size_t name_len) {
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)thread_id);
    if (thread == NULL) {
        return false;
    }

    bool result = false;
    PWSTR description = NULL;
    if (SUCCEEDED(GetThreadDescription(thread, &description)) && description != NULL) {
        if (description[0] != 0) {
            int len = WideCharToMultiByte(CP_UTF8, 0, description, -1, name_buf, (int)name_len, NULL, NULL);
            result = len > 1;
        }
        LocalFree(description);
    }

    CloseHandle(thread);
    return result;
}

ThreadState OS::threadState(int thread_id) {
    // There is no cheap way to get the scheduling state of a thread on Windows
    return THREAD_UNKNOWN;
}

u64 OS::threadFingerprint(int thread_id) {
    return 0;
}

u64 OS::threadCpuTime(int thread_id) {
    HANDLE thread = thread_id == 0 ? GetCurrentThread()
                                   : OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)thread_id);
    if (thread == NULL) {
        return 0;
    }

    u64 result = 0;
    FILETIME creation, exit, kernel, user;
    if (GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
        result = (toU64(kernel) + toU64(user)) * 100;
    }

    if (thread_id != 0) {
        CloseHandle(thread);
    }
    return result;
}

ThreadList* OS::listThreads() {
    return new WindowsThreadList();
}

bool OS::isLinux() {
    return false;
}

bool OS::isMusl() {
    return false;
}

SigAction OS::installSignalHandler(int signo, SigAction action, SigHandler handler) {
    // No POSIX signals on Windows
    return NULL;
}

SigAction OS::replaceCrashHandler(SigAction action) {
    return NULL;
}

int OS::getProfilingSignal(int mode) {
    return mode == 0 ? SIGPROF : SIGVTALRM;
}

bool OS::sendSignalToThread(int thread_id, int signo) {
    return false;
}

void* OS::safeAlloc(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void OS::safeFree(void* addr, size_t size) {
    VirtualFree(addr, 0, MEM_RELEASE);
}

bool OS::getCpuDescription(char* buf, size_t size) {
    unsigned int regs[12];
    if (__get_cpuid_max(0x80000000, NULL) < 0x80000004) {
        return false;
    }
    __get_cpuid(0x80000002, &regs[0], &regs[1], &regs[2], &regs[3]);
    __get_cpuid(0x80000003, &regs[4], &regs[5], &regs[6], &regs[7]);
    __get_cpuid(0x80000004, &regs[8], &regs[9], &regs[10], &regs[11]);

    if (size == 0) {
        return false;
    }
    size_t len = size - 1 < sizeof(regs) ? size - 1 : sizeof(regs);
    memcpy(buf, regs, len);
    buf[len] = 0;
    return true;
}

int OS::getCpuCount() {
    DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count > 0 ? (int)count : 1;
}

u64 OS::getProcessCpuTime(u64* utime, u64* stime) {
    FILETIME creation, exit, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
        return (u64)-1;
    }
    GetSystemTimeAsFileTime(&now);

    *utime = toU64(user);
    *stime = toU64(kernel);
    return toU64(now);
}

u64 OS::getTotalCpuTime(u64* utime, u64* stime) {
    FILETIME idle, kernel, user;
    if (!GetSystemTimes(&idle, &kernel, &user)) {
        return (u64)-1;
    }

    // Kernel time includes idle time
    *utime = toU64(user);
    *stime = toU64(kernel) - toU64(idle);
    return toU64(kernel) + toU64(user);
}

int OS::createMemoryFile(const char* name) {
    // Not supported on Windows
    return -1;
}

void OS::copyFile(int src_fd, int dst_fd, off_t offset, size_t size) {
    char* buf = (char*)malloc(262144);
    if (buf == NULL) {
        return;
    }

    if (_lseeki64(src_fd, offset, SEEK_SET) >= 0) {
        while (size > 0) {
            int bytes = _read(src_fd, buf, size < 262144 ? (unsigned int)size : 262144);
            if (bytes <= 0 || _write(dst_fd, buf, bytes) != bytes) {
                break;
            }
            size -= (size_t)bytes;
        }
    }

    free(buf);
}

void OS::freePageCache(int fd, off_t start_offset) {
    // Not supported on Windows
}

int OS::mprotect(void* addr, size_t size, int prot) {
    DWORD protect;
    if (prot & PROT_EXEC) {
        protect = (prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    } else if (prot & PROT_WRITE) {
        protect = PAGE_READWRITE;
    } else if (prot & PROT_READ) {
        protect = PAGE_READONLY;
    } else {
        protect = PAGE_NOACCESS;
    }

    DWORD old_protect;
    return VirtualProtect(addr, size, protect, &old_protect) ? 0 : -1;
}

bool OS::checkPreloaded() {
    return false;
}

u64 OS::getSystemBootTime() {
    return 0;
}

u64 OS::getRamSize() {
    return 0;
}

int OS::getProcessIds(int* pids, int max_pids) {
    return 0;
}

bool OS::getBasicProcessInfo(int pid, ProcessInfo* info) {
    return false;
}

bool OS::getDetailedProcessInfo(ProcessInfo* info) {
    return false;
}


// POSIX functions declared in src/compat/windows

extern "C" void* dlopen(const char* filename, int flags) {
    if (filename == NULL) {
        return GetModuleHandleA(NULL);
    }
    if (flags & RTLD_NOLOAD) {
        // Increments the reference count only if the module is already loaded
        HMODULE module;
        return GetModuleHandleExA(0, filename, &module) ? module : NULL;
    }
    return LoadLibraryA(filename);
}

extern "C" void* dlsym(void* handle, const char* symbol) {
    if (handle != RTLD_DEFAULT && handle != RTLD_NEXT) {
        return (void*)GetProcAddress((HMODULE)handle, symbol);
    }

    // Look through all modules of the process
    HMODULE modules[1024];
    DWORD size;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &size)) {
        return NULL;
    }

    DWORD count = size / sizeof(HMODULE);
    if (count > 1024) count = 1024;
    for (DWORD i = 0; i < count; i++) {
        void* addr = (void*)GetProcAddress(modules[i], symbol);
        if (addr != NULL) {
            return addr;
        }
    }
    return NULL;
}

extern "C" int dlclose(void* handle) {
    return FreeLibrary((HMODULE)handle) ? 0 : -1;
}

extern "C" char* dlerror(void) {
    static __thread char buf[64];
    snprintf(buf, sizeof(buf), "error %lu", GetLastError());
    return buf;
}

extern "C" int dladdr(const void* addr, Dl_info* info) {
    static __thread char path[MAX_PATH];

    HMODULE module;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)addr, &module)) {
        return 0;
    }

    DWORD len = GetModuleFileNameA(module, path, sizeof(path));
    info->dli_fname = len > 0 && len < sizeof(path) ? path : NULL;
    info->dli_fbase = module;
    info->dli_sname = NULL;
    info->dli_saddr = NULL;
    return 1;
}

extern "C" int uname(struct utsname* buf) {
    memset(buf, 0, sizeof(*buf));
    strcpy(buf->sysname, "Windows");
#if defined(__x86_64__)
    strcpy(buf->machine, "x86_64");
#elif defined(__aarch64__)
    strcpy(buf->machine, "aarch64");
#endif

    DWORD size = sizeof(buf->nodename);
    GetComputerNameA(buf->nodename, &size);

    // GetVersionEx() lies about the version unless the application has a manifest
    typedef LONG (WINAPI *RtlGetVersionFunc)(OSVERSIONINFOW*);
    RtlGetVersionFunc rtlGetVersion = (RtlGetVersionFunc)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (rtlGetVersion != NULL && rtlGetVersion(&vi) == 0) {
        snprintf(buf->release, sizeof(buf->release), "%lu.%lu", vi.dwMajorVersion, vi.dwMinorVersion);
        snprintf(buf->version, sizeof(buf->version), "build %lu", vi.dwBuildNumber);
    }
    return 0;
}

extern "C" ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
    // Unlike POSIX pwrite(), WriteFile() with an explicit offset moves the file pointer
    __int64 saved_pos = _lseeki64(fd, 0, SEEK_CUR);
    if (saved_pos < 0 || _lseeki64(fd, offset, SEEK_SET) < 0) {
        return -1;
    }

    int result = _write(fd, buf, (unsigned int)count);
    _lseeki64(fd, saved_pos, SEEK_SET);
    return result;
}

extern "C" int pipe(int fds[2]) {
    return _pipe(fds, 4096, _O_BINARY);
}

#endif // _WIN32
