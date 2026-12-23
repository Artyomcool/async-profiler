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

// Thread cycle counters are measured in the units of CPU timestamp counter.
// Its frequency is found by comparing with the performance counter over a period of time.
struct CycleCalibration {
    u64 tsc;
    u64 qpc;

    CycleCalibration() {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        qpc = counter.QuadPart;
        tsc = __builtin_ia32_rdtsc();
    }
};

static CycleCalibration cycle_calibration_start;

static u64 cyclesPerSecond() {
    static volatile u64 frequency = 0;

    u64 result = frequency;
    if (result == 0) {
        const u64 qpf = performanceFrequency();
        CycleCalibration now;
        if (now.qpc - cycle_calibration_start.qpc < qpf / 50) {
            // Too short period for a reliable estimate
            Sleep(20);
            now = CycleCalibration();
        }
        result = (u64)((double)(now.tsc - cycle_calibration_start.tsc) * qpf / (now.qpc - cycle_calibration_start.qpc));
        frequency = result;
    }
    return result;
}

static bool queueApc(int thread_id, int signo, int overrun);


// Declarations missing in older SDK headers

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#  define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC  0x00000001
#define QUEUE_USER_APC_CALLBACK_DATA_CONTEXT   0x00010000

struct APC_CALLBACK_DATA {
    ULONG_PTR Parameter;
    PCONTEXT ContextRecord;
    ULONG_PTR Reserved0;
    ULONG_PTR Reserved1;
};

typedef BOOL (WINAPI *QueueUserAPC2Func)(PAPCFUNC, HANDLE, ULONG_PTR, int);

typedef LONG (NTAPI *NtQueryInformationThreadFunc)(HANDLE, int, PVOID, ULONG, PULONG);

typedef LONG (NTAPI *NtGetNextThreadFunc)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);

const int ThreadSystemThreadInformation = 40;

// Layout of SYSTEM_THREAD_INFORMATION
struct SystemThreadInformation {
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
    LONG Priority;
    LONG BasePriority;
    ULONG ContextSwitches;
    ULONG ThreadState;
    ULONG WaitReason;
};

const ULONG KTHREAD_STATE_TERMINATED = 4;
const ULONG KTHREAD_STATE_WAITING = 5;


// Emulation of signal handlers

const int MAX_SIGNALS = 32;

static SigAction installed_sigaction[MAX_SIGNALS];
static SigAction crash_action = NULL;

struct CrashContext {
    CONTEXT* context;
    bool handled;
    bool redirected;

    CrashContext() : context(NULL), handled(false), redirected(false) {
    }
};

// Compiler-generated thread local storage may allocate memory on first access,
// which is not acceptable in an exception handler
static DWORD crash_context_tls = TLS_OUT_OF_INDEXES;

static void longjmpTrampoline(void** buf) {
    __builtin_longjmp(buf, 1);
}

// State of a pending asynchronous request to a thread
struct ApcTarget {
    volatile u64 key;  // thread_id << 8 | signo
    volatile int pending;
    volatile int skipped;
    volatile u64 queue_time;
};

const u32 APC_TARGETS = 16384;
const u32 APC_TARGET_PROBES = 64;
const u64 APC_REQUEUE_INTERVAL_NS = 1000000000;

static ApcTarget apc_targets[APC_TARGETS];

static DWORD64 apc_dispatcher_start = 0;
static DWORD64 apc_dispatcher_end = 0;

static ApcTarget* findApcTarget(int thread_id, int signo) {
    u64 key = (u64)(u32)thread_id << 8 | (u32)signo;
    u32 index = (u32)((key * 0x9E3779B97F4A7C15ULL) >> 40);

    for (u32 i = 0; i < APC_TARGET_PROBES; i++) {
        ApcTarget* target = &apc_targets[(index + i) % APC_TARGETS];
        u64 current = target->key;
        if (current == key || (current == 0 && __sync_bool_compare_and_swap(&target->key, 0, key))) {
            return target;
        }
        if (current == 0 && target->key == key) {
            return target;
        }
    }
    return NULL;
}


class WindowsThreadList : public ThreadList {
  private:
    DWORD* _threads;
    u32 _capacity;

    bool add(DWORD thread_id) {
        if (_count >= _capacity) {
            u32 new_capacity = _capacity * 2;
            DWORD* new_threads = (DWORD*)realloc(_threads, new_capacity * sizeof(DWORD));
            if (new_threads == NULL) {
                return false;
            }
            _threads = new_threads;
            _capacity = new_capacity;
        }
        _threads[_count++] = thread_id;
        return true;
    }

    // Toolhelp snapshot includes threads of all processes in the system, which makes it
    // too slow for periodic use. NtGetNextThread walks threads of the given process only.
    bool fillFast() {
        static const NtGetNextThreadFunc get_next_thread =
            (NtGetNextThreadFunc)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtGetNextThread");

        if (get_next_thread == NULL) {
            return false;
        }

        HANDLE process = GetCurrentProcess();
        HANDLE thread = NULL;
        HANDLE next;
        while (get_next_thread(process, thread, THREAD_QUERY_LIMITED_INFORMATION, 0, 0, &next) == 0) {
            if (thread != NULL) {
                CloseHandle(thread);
            }
            thread = next;
            DWORD thread_id = GetThreadId(thread);
            if (thread_id != 0 && !add(thread_id)) {
                break;
            }
        }
        if (thread != NULL) {
            CloseHandle(thread);
        }
        return _count > 0;
    }

    void fill() {
        _index = _count = 0;

        if (fillFast()) {
            return;
        }
        _count = 0;

        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }

        DWORD pid = GetCurrentProcessId();
        THREADENTRY32 te;
        te.dwSize = sizeof(te);
        if (Thread32First(snapshot, &te)) {
            do {
                if (te.th32OwnerProcessID == pid && !add(te.th32ThreadID)) {
                    break;
                }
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
    // Regular Sleep() is limited by the system timer resolution, which is 15.6 ms by default
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer != NULL) {
        LARGE_INTEGER due_time;
        due_time.QuadPart = -(LONGLONG)((nanos + 99) / 100);
        if (SetWaitableTimer(timer, &due_time, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            CloseHandle(timer);
            return;
        }
        CloseHandle(timer);
    }

    Sleep((DWORD)((nanos + 999999) / 1000000));
}

void OS::uninterruptibleSleep(u64 nanos, volatile bool* flag) {
    // Sleep() is not interrupted on Windows
    if (*flag) {
        OS::sleep(nanos);
    }
}

u64 OS::overrun(siginfo_t* siginfo) {
    // The number of requests skipped while the previous one was pending
    return siginfo->si_overrun;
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
    static const NtQueryInformationThreadFunc query_thread =
        (NtQueryInformationThreadFunc)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");

    if (query_thread == NULL) {
        return THREAD_UNKNOWN;
    }

    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)thread_id);
    if (thread == NULL) {
        return THREAD_UNKNOWN;
    }

    SystemThreadInformation info;
    LONG status = query_thread(thread, ThreadSystemThreadInformation, &info, sizeof(info), NULL);
    CloseHandle(thread);

    if (status != 0) {
        return THREAD_UNKNOWN;
    }
    return info.ThreadState == KTHREAD_STATE_WAITING || info.ThreadState == KTHREAD_STATE_TERMINATED
        ? THREAD_SLEEPING : THREAD_RUNNING;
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

    // Thread times reported by GetThreadTimes() are sampled at clock interrupts,
    // whereas cycle counters are precise
    u64 result = 0;
    ULONG64 cycles;
    u64 frequency = cyclesPerSecond();
    if (frequency != 0 && QueryThreadCycleTime(thread, &cycles)) {
        result = cycles / frequency * 1000000000 + cycles % frequency * 1000000000 / frequency;
    } else {
        FILETIME creation, exit, kernel, user;
        if (GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
            result = (toU64(kernel) + toU64(user)) * 100;
        }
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

// There are no POSIX signals on Windows. Asynchronous execution of a handler in the context
// of a target thread is emulated with special user APC: unlike regular APC, it interrupts
// a thread at any user mode instruction, and the handler receives the interrupted context.
// A thread blocked in the kernel runs the handler only when it returns to user mode.

SigAction OS::installSignalHandler(int signo, SigAction action, SigHandler handler) {
    if (signo <= 0 || signo >= MAX_SIGNALS) {
        return NULL;
    }
    return __atomic_exchange_n(&installed_sigaction[signo], action, __ATOMIC_ACQ_REL);
}

static void crashNotHandled(int signo, siginfo_t* siginfo, void* ucontext) {
    CrashContext* cc = (CrashContext*)TlsGetValue(crash_context_tls);
    if (cc != NULL && !cc->redirected) {
        cc->handled = false;
    }
}

static LONG CALLBACK vectoredExceptionHandler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    SigAction action = crash_action;
    if (action == NULL) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    DWORD last_error = GetLastError();
    CrashContext* prev = (CrashContext*)TlsGetValue(crash_context_tls);

    CrashContext cc;
    cc.context = info->ContextRecord;
    cc.handled = true;
    TlsSetValue(crash_context_tls, &cc);

    siginfo_t siginfo = {};
    siginfo.si_signo = SIGSEGV;
    if (info->ExceptionRecord->NumberParameters >= 2) {
        siginfo.si_addr = (void*)info->ExceptionRecord->ExceptionInformation[1];
    }
    action(SIGSEGV, &siginfo, info->ContextRecord);

    TlsSetValue(crash_context_tls, prev);
    SetLastError(last_error);

    return cc.handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

SigAction OS::replaceCrashHandler(SigAction action) {
    if (crash_context_tls == TLS_OUT_OF_INDEXES) {
        crash_context_tls = TlsAlloc();
        AddVectoredExceptionHandler(1, vectoredExceptionHandler);
    }
    crash_action = action;

    // The returned action tells the exception dispatcher to proceed to the next handler
    return crashNotHandled;
}

// Called instead of siglongjmp() from a crash handler. Rather than jumping out of the exception
// dispatcher, redirect the faulting thread to a trampoline that performs the actual jump.
extern "C" void compat_siglongjmp(void** buf) {
    CrashContext* cc = crash_context_tls != TLS_OUT_OF_INDEXES ? (CrashContext*)TlsGetValue(crash_context_tls) : NULL;
    if (cc == NULL) {
        __builtin_longjmp(buf, 1);
    }

#if defined(__x86_64__)
    cc->context->Rip = (DWORD64)longjmpTrampoline;
    cc->context->Rcx = (DWORD64)buf;
    // Keep the stack below the faulting frame and properly aligned for a function entry
    cc->context->Rsp = ((cc->context->Rsp - 256) & ~0xfULL) - 8;
#else
#  error "Unsupported architecture"
#endif
    cc->handled = true;
    cc->redirected = true;
}

int OS::getProfilingSignal(int mode) {
    return mode == 0 ? SIGPROF : SIGVTALRM;
}

// Finds the address range of ntdll function that calls APC routines
static void findApcDispatcher() {
    DWORD64 addr = (DWORD64)GetProcAddress(GetModuleHandleA("ntdll.dll"), "KiUserApcDispatcher");
    if (addr == 0) {
        return;
    }

#if defined(__x86_64__)
    DWORD64 image_base;
    RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(addr, &image_base, NULL);
    if (rf != NULL) {
        apc_dispatcher_start = image_base + rf->BeginAddress;
        apc_dispatcher_end = image_base + rf->EndAddress;
        return;
    }
#endif
    apc_dispatcher_start = addr;
    apc_dispatcher_end = addr + 128;
}

static void CALLBACK apcRoutine(ULONG_PTR param) {
    APC_CALLBACK_DATA* data = (APC_CALLBACK_DATA*)param;
    ApcTarget* target = (ApcTarget*)data->Parameter;

#if defined(__x86_64__)
    // When a thread receives several APCs at once, they are delivered in a nested manner:
    // the inner one interrupts the dispatcher of the outer one. Leave the request pending
    // for the outermost APC that has the context of the application code.
    DWORD64 pc = data->ContextRecord->Rip;
    if (pc >= apc_dispatcher_start && pc < apc_dispatcher_end) {
        return;
    }
#endif

    // Only the first of the duplicate requests is served
    if (!__sync_bool_compare_and_swap(&target->pending, 1, 0)) {
        return;
    }

    int signo = (int)(target->key & 0xff);
    SigAction action = installed_sigaction[signo];
    if (action != NULL) {
        DWORD last_error = GetLastError();

        siginfo_t siginfo = {};
        siginfo.si_signo = signo;
        siginfo.si_overrun = (int)__atomic_exchange_n(&target->skipped, 0, __ATOMIC_ACQ_REL);
        action(signo, &siginfo, data->ContextRecord);

        SetLastError(last_error);
    }
}

bool OS::sendSignalToThread(int thread_id, int signo) {
    return queueApc(thread_id, signo, -1);
}

bool OS::sendSignalToThread(int thread_id, int signo, int overrun) {
    return queueApc(thread_id, signo, overrun);
}

// If overrun is negative, requests skipped while the previous one is pending are counted as overruns.
// Otherwise, the given number of overruns is passed to the handler.
static bool queueApc(int thread_id, int signo, int overrun) {
    static const QueueUserAPC2Func queue_user_apc2 =
        (QueueUserAPC2Func)GetProcAddress(GetModuleHandleA("kernel32.dll"), "QueueUserAPC2");

    if (queue_user_apc2 == NULL || signo <= 0 || signo >= MAX_SIGNALS) {
        return false;
    }

    if (apc_dispatcher_start == 0) {
        findApcDispatcher();
    }

    ApcTarget* target = findApcTarget(thread_id, signo);
    if (target == NULL) {
        return false;
    }

    u64 now = OS::nanotime();
    if (!__sync_bool_compare_and_swap(&target->pending, 0, 1)) {
        // The thread has not yet handled the previous request: most likely, it is blocked.
        // Do not flood it with requests.
        if (overrun < 0) {
            atomicInc(target->skipped);
        }
        if (now - target->queue_time < APC_REQUEUE_INTERVAL_NS) {
            return false;
        }
        if (overrun >= 0) {
            // The caller keeps track of the pending work itself.
            // Allow a new request in case thread ID has been reused by a new thread.
            target->queue_time = now;
            target->pending = 0;
            return false;
        }
        // Repeat the request from time to time in case thread ID has been reused by a new thread
    } else if (overrun >= 0) {
        target->skipped = overrun;
    }
    target->queue_time = now;

    HANDLE thread = OpenThread(THREAD_SET_CONTEXT, FALSE, (DWORD)thread_id);
    if (thread == NULL) {
        target->pending = 0;
        target->skipped = 0;
        return false;
    }

    BOOL result = queue_user_apc2(apcRoutine, thread, (ULONG_PTR)target,
                                  QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC | QUEUE_USER_APC_CALLBACK_DATA_CONTEXT);
    CloseHandle(thread);

    if (!result) {
        target->pending = 0;
        target->skipped = 0;
    }
    return result;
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
