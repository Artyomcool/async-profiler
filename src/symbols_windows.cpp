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
#include <string.h>
#include <unordered_set>
#include "symbols.h"
#include "log.h"


UnloadProtection::UnloadProtection(const CodeCache* cc) {
    // Protect library from unloading while parsing its in-memory PE headers
    HMODULE module;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCSTR)cc->imageBase(), &module)
        && (const char*)module == cc->imageBase()) {
        _lib_handle = module;
        _valid = true;
    } else {
        _lib_handle = NULL;
        _valid = false;
    }
}

UnloadProtection::~UnloadProtection() {
    if (_lib_handle != NULL) {
        FreeLibrary((HMODULE)_lib_handle);
    }
}


// Parses in-memory image of a loaded PE module
class PEParser {
  private:
    CodeCache* _cc;
    const char* _image_base;
    const IMAGE_NT_HEADERS* _nt;

    const char* at(DWORD rva) {
        return _image_base + rva;
    }

    const IMAGE_DATA_DIRECTORY* directory(int index) {
        const IMAGE_OPTIONAL_HEADER* opt = &_nt->OptionalHeader;
        if ((DWORD)index >= opt->NumberOfRvaAndSizes || opt->DataDirectory[index].Size == 0) {
            return NULL;
        }
        return &opt->DataDirectory[index];
    }

    bool isCode(DWORD rva) {
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(_nt);
        for (int i = 0; i < _nt->FileHeader.NumberOfSections; i++, section++) {
            if (rva >= section->VirtualAddress && rva - section->VirtualAddress < section->Misc.VirtualSize) {
                return (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
            }
        }
        return false;
    }

    void loadExports() {
        const IMAGE_DATA_DIRECTORY* dir = directory(IMAGE_DIRECTORY_ENTRY_EXPORT);
        if (dir == NULL) {
            return;
        }

        const IMAGE_EXPORT_DIRECTORY* exports = (const IMAGE_EXPORT_DIRECTORY*)at(dir->VirtualAddress);
        const DWORD* functions = (const DWORD*)at(exports->AddressOfFunctions);
        const DWORD* names = (const DWORD*)at(exports->AddressOfNames);
        const WORD* ordinals = (const WORD*)at(exports->AddressOfNameOrdinals);

        for (DWORD i = 0; i < exports->NumberOfNames; i++) {
            WORD ordinal = ordinals[i];
            if (ordinal >= exports->NumberOfFunctions) {
                continue;
            }
            DWORD rva = functions[ordinal];
            if (rva == 0 || (rva >= dir->VirtualAddress && rva - dir->VirtualAddress < dir->Size)) {
                // Skip forwarders: they point to a string inside the export directory
                continue;
            }
            _cc->add(at(rva), 0, at(names[i]));
        }
    }

  public:
    PEParser(CodeCache* cc, const char* image_base) : _cc(cc), _image_base(image_base), _nt(NULL) {
    }

    bool parse() {
        const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)_image_base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return false;
        }

        _nt = (const IMAGE_NT_HEADERS*)at(dos->e_lfanew);
        if (_nt->Signature != IMAGE_NT_SIGNATURE || _nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC) {
            return false;
        }

        loadExports();
        return true;
    }
};


Mutex Symbols::_parse_lock;
bool Symbols::_have_kernel_symbols = false;
bool Symbols::_libs_limit_reported = false;
static std::unordered_set<const void*> _parsed_libraries;

static const void* getProfilerImageBase() {
    HMODULE module;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              (LPCSTR)getProfilerImageBase, &module) ? module : NULL;
}

static const void* _profiler_image_base = getProfilerImageBase();

static bool isEssentialLibrary(const char* path, const void* image_base) {
    if (image_base == _profiler_image_base) {
        return true;  // async-profiler's own library
    }

    const char* base_name = strrchr(path, '\\');
    base_name = base_name != NULL ? base_name + 1 : path;
    return _stricmp(base_name, "jvm.dll") == 0 || _strnicmp(base_name, "j9", 2) == 0;
}


void Symbols::parseKernelSymbols(CodeCache* cc) {
}

void Symbols::parseLibraries(CodeCacheArray* array, bool kernel_symbols, bool essential_only) {
    MutexLocker ml(_parse_lock);

    HMODULE modules[MAX_NATIVE_LIBS];
    DWORD size;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &size)) {
        return;
    }

    DWORD module_count = size / sizeof(HMODULE);
    if (module_count > MAX_NATIVE_LIBS) {
        module_count = MAX_NATIVE_LIBS;
    }

    for (DWORD i = 0; i < module_count; i++) {
        const char* image_base = (const char*)modules[i];

        char path[MAX_PATH];
        DWORD len = GetModuleFileNameA(modules[i], path, sizeof(path));
        if (len == 0 || len >= sizeof(path)) {
            continue;
        }
        if (essential_only && !isEssentialLibrary(path, image_base)) {
            continue;
        }
        if (_parsed_libraries.find(image_base) != _parsed_libraries.end()) {
            continue;  // the library was already parsed
        }

        int count = array->count();
        if (count >= MAX_NATIVE_LIBS) {
            if (!_libs_limit_reported) {
                Log::warn("Number of parsed libraries reached the limit of %d", MAX_NATIVE_LIBS);
                _libs_limit_reported = true;
            }
            break;
        }

        MODULEINFO mi;
        if (!K32GetModuleInformation(GetCurrentProcess(), modules[i], &mi, sizeof(mi))) {
            continue;
        }

        CodeCache* cc = new CodeCache(path, count, image_base, image_base + mi.SizeOfImage, image_base);
        cc->setTextBase(image_base);

        UnloadProtection handle(cc);
        if (handle.isValid()) {
            _parsed_libraries.insert(image_base);
            PEParser parser(cc, image_base);
            if (!parser.parse()) {
                Log::warn("Could not parse symbols from %s", path);
            }
            cc->sort();
            array->add(cc);
        } else {
            delete cc;
        }
    }
}

#endif // _WIN32
