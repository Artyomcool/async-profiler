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
#include <algorithm>
#include <unordered_set>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include "symbols.h"
#include "dwarf.h"
#include "log.h"
#include "pdb.h"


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


const DWORD MAX_LEAF_FUNCTION_SIZE = 64;

struct ExportedSymbol {
    DWORD rva;
    const char* name;

    bool operator<(const ExportedSymbol& other) const {
        return rva < other.rva;
    }
};

// Operations of x64 unwind codes
const u8 UWOP_PUSH_NONVOL = 0;
const u8 UWOP_ALLOC_LARGE = 1;
const u8 UWOP_ALLOC_SMALL = 2;
const u8 UWOP_SET_FPREG = 3;
const u8 UWOP_SAVE_NONVOL = 4;
const u8 UWOP_SAVE_NONVOL_FAR = 5;
const u8 UWOP_EPILOG = 6;
const u8 UWOP_SPARE_CODE = 7;
const u8 UWOP_SAVE_XMM128 = 8;
const u8 UWOP_SAVE_XMM128_FAR = 9;
const u8 UWOP_PUSH_MACHFRAME = 10;

const u8 UNWIND_REG_RBP = 5;
const int MAX_UNWIND_CHAIN = 8;

struct UnwindOp {
    u8 offset;  // offset of the end of the prologue instruction
    u8 op;
    u8 info;
    u32 value;
};

const DWORD CODEVIEW_RSDS = 0x53445352;  // "RSDS"

// CodeView record of the debug directory
struct CodeViewInfo {
    DWORD signature;
    unsigned char guid[16];
    DWORD age;
    char pdb_name[1];
};

// Parses in-memory image of a loaded PE module
class PEParser {
  private:
    CodeCache* _cc;
    const char* _image_base;
    const IMAGE_NT_HEADERS* _nt;
    std::unordered_set<DWORD> _known_symbols;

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

        std::vector<ExportedSymbol> symbols;
        symbols.reserve(exports->NumberOfNames);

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
            ExportedSymbol symbol = {rva, at(names[i])};
            symbols.push_back(symbol);
            _known_symbols.insert(rva);
        }

        std::sort(symbols.begin(), symbols.end());

        // Export table does not tell symbol sizes. Without them, any address would be attributed
        // to the nearest preceding exported symbol, even if it belongs to a different function.
        for (size_t i = 0; i < symbols.size(); i++) {
            DWORD rva = symbols[i].rva;
            DWORD next_rva = i + 1 < symbols.size() ? symbols[i + 1].rva : rva;
            DWORD length = functionLength(rva);
            if (length == 0 && isCode(rva)) {
                // A leaf function with no unwind info
                length = next_rva - rva < MAX_LEAF_FUNCTION_SIZE ? next_rva - rva : MAX_LEAF_FUNCTION_SIZE;
            }
            if (length == 0) {
                length = 1;
            }
            _cc->add(at(rva), length, symbols[i].name);
        }
    }

    // Finds the size of a function using the exception directory (.pdata)
    DWORD functionLength(DWORD rva) {
#if defined(__x86_64__)
        const IMAGE_DATA_DIRECTORY* dir = directory(IMAGE_DIRECTORY_ENTRY_EXCEPTION);
        if (dir == NULL) {
            return 0;
        }

        const RUNTIME_FUNCTION* table = (const RUNTIME_FUNCTION*)at(dir->VirtualAddress);
        int low = 0;
        int high = (int)(dir->Size / sizeof(RUNTIME_FUNCTION)) - 1;
        while (low <= high) {
            int mid = (unsigned int)(low + high) >> 1;
            if (table[mid].BeginAddress < rva) {
                low = mid + 1;
            } else if (table[mid].BeginAddress > rva) {
                high = mid - 1;
            } else {
                return table[mid].EndAddress - table[mid].BeginAddress;
            }
        }
#endif
        return 0;
    }

#if defined(__x86_64__)

    // Decodes unwind codes of a function in the order of unwinding, i.e. reverse to the order
    // of prologue instructions. Codes of chained parents follow, and are always in effect.
    bool collectUnwindOps(DWORD unwind_rva, std::vector<UnwindOp>& ops, u8& frame_reg, u8& frame_offset,
                          bool chained, int depth) {
        if (unwind_rva == 0 || unwind_rva >= _nt->OptionalHeader.SizeOfImage - 4 || depth > MAX_UNWIND_CHAIN) {
            return false;
        }

        const u8* info = (const u8*)at(unwind_rva);
        u8 version = info[0] & 7;
        u8 flags = info[0] >> 3;
        u8 count = info[2];
        if (version != 1 && version != 2) {
            return false;
        }

        if (frame_reg == 0 && (info[3] & 15) != 0) {
            frame_reg = info[3] & 15;
            frame_offset = info[3] >> 4;
        }

        const u8* codes = info + 4;
        for (int i = 0; i < count; ) {
            UnwindOp op;
            op.offset = chained ? 0 : codes[i * 2];
            op.op = codes[i * 2 + 1] & 15;
            op.info = codes[i * 2 + 1] >> 4;
            op.value = 0;

            int slots = 1;
            switch (op.op) {
                case UWOP_PUSH_NONVOL:
                    op.value = 8;
                    break;
                case UWOP_ALLOC_LARGE:
                    if (op.info == 0) {
                        op.value = *(const u16*)(codes + (i + 1) * 2) * 8;
                        slots = 2;
                    } else {
                        op.value = *(const u32*)(codes + (i + 1) * 2);
                        slots = 3;
                    }
                    break;
                case UWOP_ALLOC_SMALL:
                    op.value = op.info * 8 + 8;
                    break;
                case UWOP_SET_FPREG:
                case UWOP_PUSH_MACHFRAME:
                    break;
                case UWOP_SAVE_NONVOL:
                    op.value = *(const u16*)(codes + (i + 1) * 2) * 8;
                    slots = 2;
                    break;
                case UWOP_SAVE_NONVOL_FAR:
                    op.value = *(const u32*)(codes + (i + 1) * 2);
                    slots = 3;
                    break;
                case UWOP_EPILOG:
                case UWOP_SAVE_XMM128:
                    slots = 2;
                    break;
                case UWOP_SPARE_CODE:
                case UWOP_SAVE_XMM128_FAR:
                    slots = 3;
                    break;
                default:
                    return false;
            }

            if (i + slots > count) {
                return false;
            }
            if (op.op <= UWOP_SAVE_NONVOL_FAR || op.op == UWOP_PUSH_MACHFRAME) {
                ops.push_back(op);
            }
            i += slots;
        }

        if (flags & UNW_FLAG_CHAININFO) {
            // Unwind codes are followed by RUNTIME_FUNCTION of the parent
            const RUNTIME_FUNCTION* parent = (const RUNTIME_FUNCTION*)(codes + ((count + 1) & ~1) * 2);
            return collectUnwindOps(parent->UnwindData, ops, frame_reg, frame_offset, true, depth + 1);
        }
        return true;
    }

    // Describes how to find the caller's frame when the given tail of unwind codes is in effect
    static FrameDesc makeFrameDesc(DWORD loc, const std::vector<UnwindOp>& ops, size_t first,
                                   u8 frame_reg, u8 frame_offset) {
        FrameDesc f = {loc, DW_REG_INVALID, DW_SAME_FP, -DW_STACK_SLOT};

        // When a frame pointer is established, stack allocations made after that do not matter
        size_t start = first;
        bool fp_based = false;
        for (size_t i = first; i < ops.size(); i++) {
            if (ops[i].op == UWOP_SET_FPREG) {
                fp_based = true;
                start = i + 1;
            } else if (ops[i].op == UWOP_PUSH_MACHFRAME) {
                // Interrupt frames are not supported
                return f;
            }
        }

        int frame_size = 0;
        for (size_t i = start; i < ops.size(); i++) {
            if (ops[i].op == UWOP_PUSH_NONVOL || ops[i].op == UWOP_ALLOC_LARGE || ops[i].op == UWOP_ALLOC_SMALL) {
                frame_size += ops[i].value;
            }
        }

        // Where the caller's RBP is saved relative to the base of the frame
        int pushed = 0;
        bool fp_pushed = false;
        for (size_t i = start; i < ops.size(); i++) {
            if (ops[i].op == UWOP_PUSH_NONVOL) {
                if (ops[i].info == UNWIND_REG_RBP) {
                    f.fp_off = pushed - frame_size - DW_STACK_SLOT;
                    fp_pushed = true;
                }
                pushed += ops[i].value;
            } else if (ops[i].op == UWOP_ALLOC_LARGE || ops[i].op == UWOP_ALLOC_SMALL) {
                pushed += ops[i].value;
            }
        }
        if (!fp_pushed) {
            for (size_t i = first; i < ops.size(); i++) {
                if ((ops[i].op == UWOP_SAVE_NONVOL || ops[i].op == UWOP_SAVE_NONVOL_FAR) && ops[i].info == UNWIND_REG_RBP) {
                    f.fp_off = (int)ops[i].value - frame_size - DW_STACK_SLOT;
                    break;
                }
            }
        }

        if (!fp_based) {
            f.cfa = DW_REG_SP | (frame_size + DW_STACK_SLOT) << 8;
        } else if (frame_reg == UNWIND_REG_RBP) {
            f.cfa = DW_REG_FP | (frame_size + DW_STACK_SLOT - frame_offset * 16) << 8;
        }
        return f;
    }

    // Converts Windows unwind information to the table used by the stack walker.
    // Limitation: an epilogue of a function is treated as its body.
    void loadUnwindTable() {
        const IMAGE_DATA_DIRECTORY* dir = directory(IMAGE_DIRECTORY_ENTRY_EXCEPTION);
        if (dir == NULL) {
            return;
        }

        const RUNTIME_FUNCTION* functions = (const RUNTIME_FUNCTION*)at(dir->VirtualAddress);
        DWORD count = dir->Size / sizeof(RUNTIME_FUNCTION);
        DWORD image_size = _nt->OptionalHeader.SizeOfImage;

        // A function without unwind information is a leaf function that does not touch the stack
        const FrameDesc leaf = {0, DW_REG_SP | DW_STACK_SLOT << 8, DW_SAME_FP, -DW_STACK_SLOT};

        std::vector<FrameDesc> table;
        table.reserve((size_t)count * 3 + 1);
        table.push_back(leaf);

        std::vector<UnwindOp> ops;
        for (DWORD i = 0; i < count; i++) {
            const RUNTIME_FUNCTION* rf = &functions[i];
            DWORD begin = rf->BeginAddress;
            DWORD end = rf->EndAddress;
            if (begin >= end || end > image_size) {
                continue;
            }

            DWORD unwind_rva = rf->UnwindData;
            if (unwind_rva & 1) {
                // Indirection to another function entry
                DWORD target = unwind_rva & ~1U;
                if (target >= image_size - sizeof(RUNTIME_FUNCTION)) {
                    continue;
                }
                unwind_rva = ((const RUNTIME_FUNCTION*)at(target))->UnwindData;
            }

            ops.clear();
            u8 frame_reg = 0;
            u8 frame_offset = 0;
            if (!collectUnwindOps(unwind_rva, ops, frame_reg, frame_offset, false, 0)) {
                FrameDesc invalid = {begin, DW_REG_INVALID, DW_SAME_FP, -DW_STACK_SLOT};
                table.push_back(invalid);
            } else {
                // Prologue: each instruction changes the layout of the frame
                size_t n = ops.size();
                for (size_t k = n + 1; k-- > 0; ) {
                    DWORD offset = k < n ? ops[k].offset : 0;
                    if (k > 0 && ops[k - 1].offset == offset) {
                        continue;  // empty range
                    }
                    if (begin + offset >= end) {
                        continue;
                    }
                    table.push_back(makeFrameDesc(begin + offset, ops, k, frame_reg, frame_offset));
                }
            }

            if (i + 1 >= count || functions[i + 1].BeginAddress > end) {
                FrameDesc gap = leaf;
                gap.loc = end;
                table.push_back(gap);
            }
        }

        // Although the exception directory is sorted, do not rely on that
        std::stable_sort(table.begin(), table.end(), [](const FrameDesc& a, const FrameDesc& b) {
            return a.loc < b.loc;
        });

        size_t length = table.size();
        FrameDesc* result = (FrameDesc*)malloc(length * sizeof(FrameDesc));
        if (result != NULL) {
            memcpy(result, &table[0], length * sizeof(FrameDesc));
            _cc->setDwarfTable(result, (int)length);
        }
    }

#else

    void loadUnwindTable() {
    }

#endif // __x86_64__

    // Debug directory of an image refers to the matching PDB file
    const CodeViewInfo* findCodeViewInfo() {
        const IMAGE_DATA_DIRECTORY* dir = directory(IMAGE_DIRECTORY_ENTRY_DEBUG);
        if (dir == NULL) {
            return NULL;
        }

        const IMAGE_DEBUG_DIRECTORY* entry = (const IMAGE_DEBUG_DIRECTORY*)at(dir->VirtualAddress);
        for (DWORD i = 0; i < dir->Size / sizeof(IMAGE_DEBUG_DIRECTORY); i++, entry++) {
            if (entry->Type == IMAGE_DEBUG_TYPE_CODEVIEW && entry->AddressOfRawData != 0 &&
                    entry->SizeOfData > sizeof(CodeViewInfo)) {
                const CodeViewInfo* cv = (const CodeViewInfo*)at(entry->AddressOfRawData);
                if (cv->signature == CODEVIEW_RSDS &&
                        memchr(cv->pdb_name, 0, entry->SizeOfData - offsetof(CodeViewInfo, pdb_name)) != NULL) {
                    return cv;
                }
            }
        }
        return NULL;
    }

    static bool openPdb(PdbReader& pdb, const CodeViewInfo* cv, const char* dir, size_t dir_len,
                        const char* subdir, const char* file_name) {
        char path[MAX_PATH * 2];
        int len = subdir == NULL
            ? snprintf(path, sizeof(path), "%.*s/%s", (int)dir_len, dir, file_name)
            : snprintf(path, sizeof(path), "%.*s/%s/%s/%s", (int)dir_len, dir, file_name, subdir, file_name);
        if (len <= 0 || len >= (int)sizeof(path)) {
            return false;
        }
        return pdb.open(path) && pdb.matches(cv->guid);
    }

    // Looks for PDB next to the module, at the path recorded by the linker,
    // and in local directories listed in _NT_SYMBOL_PATH
    bool findPdb(PdbReader& pdb, const CodeViewInfo* cv, const char* module_path) {
        const char* file_name = cv->pdb_name;
        for (const char* p = cv->pdb_name; *p != 0; p++) {
            if (*p == '\\' || *p == '/') {
                file_name = p + 1;
            }
        }
        if (file_name[0] == 0) {
            return false;
        }

        const char* slash = strrchr(module_path, '/');
        if (slash != NULL && openPdb(pdb, cv, module_path, slash - module_path, NULL, file_name)) {
            return true;
        }

        if (file_name != cv->pdb_name && pdb.open(cv->pdb_name) && pdb.matches(cv->guid)) {
            return true;
        }

        // Symbols can be also placed next to the profiler library. This is the only option
        // when attaching to a running process, since its environment cannot be changed.
        char profiler_path[MAX_PATH];
        HMODULE profiler_module;
        DWORD profiler_path_len = 0;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)PdbReader::undecorate, &profiler_module)) {
            profiler_path_len = GetModuleFileNameA(profiler_module, profiler_path, sizeof(profiler_path));
        }
        if (profiler_path_len > 0 && profiler_path_len < sizeof(profiler_path)) {
            const char* profiler_slash = strrchr(profiler_path, '\\');
            if (profiler_slash != NULL && openPdb(pdb, cv, profiler_path, profiler_slash - profiler_path, NULL, file_name)) {
                return true;
            }
        }

        const char* symbol_path = getenv("_NT_SYMBOL_PATH");
        if (symbol_path == NULL) {
            return false;
        }

        // Symbol store layout: <root>/<pdb name>/<GUID><age>/<pdb name>
        const unsigned char* g = cv->guid;
        char store_dir[48];
        snprintf(store_dir, sizeof(store_dir), "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%X",
                 g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
                 g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], (unsigned int)cv->age);

        // Entries are separated by ';'. An entry may have the form srv*<local cache>*<url>.
        const char* entry = symbol_path;
        while (*entry != 0) {
            size_t entry_len = strcspn(entry, ";");
            const char* token = entry;
            const char* entry_end = entry + entry_len;
            while (token < entry_end) {
                size_t token_len = strcspn(token, "*;");
                bool is_keyword = (token_len == 3 && _strnicmp(token, "srv", 3) == 0) ||
                                  (token_len == 5 && _strnicmp(token, "cache", 5) == 0) ||
                                  (token_len == 6 && _strnicmp(token, "symsrv", 6) == 0);
                bool is_url = token_len > 8 && (_strnicmp(token, "http://", 7) == 0 || _strnicmp(token, "https://", 8) == 0);
                bool is_dll = token_len > 4 && _strnicmp(token + token_len - 4, ".dll", 4) == 0;
                if (token_len > 0 && !is_keyword && !is_url && !is_dll) {
                    if (openPdb(pdb, cv, token, token_len, NULL, file_name) ||
                            openPdb(pdb, cv, token, token_len, store_dir, file_name)) {
                        return true;
                    }
                }
                token += token_len + 1;
            }
            entry = *entry_end != 0 ? entry_end + 1 : entry_end;
        }
        return false;
    }

    void loadPdbSymbols(const char* module_path) {
        const CodeViewInfo* cv = findCodeViewInfo();
        if (cv == NULL) {
            return;
        }

        PdbReader pdb;
        std::vector<PdbSymbol> symbols;
        if (!findPdb(pdb, cv, module_path) || !pdb.readSymbols(symbols)) {
            return;
        }

        const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(_nt);
        DWORD section_count = _nt->FileHeader.NumberOfSections;
        DWORD image_size = _nt->OptionalHeader.SizeOfImage;

        int added = 0;
        DWORD prev_rva = 0;
        char buf[1024];

        for (size_t i = 0; i < symbols.size(); i++) {
            const PdbSymbol& symbol = symbols[i];
            if (symbol.segment == 0 || symbol.segment > section_count) {
                continue;
            }

            const IMAGE_SECTION_HEADER* section = &sections[symbol.segment - 1];
            if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
                continue;
            }

            DWORD rva = section->VirtualAddress + symbol.offset;
            if (rva >= image_size || rva == prev_rva || _known_symbols.find(rva) != _known_symbols.end()) {
                // Symbols are sorted so that the best name for each address comes first
                continue;
            }
            prev_rva = rva;

            DWORD length = symbol.size != 0 ? symbol.size : functionLength(rva);
            if (length == 0) {
                length = 1;
            }

            const char* name = symbol.name;
            if (symbol.decorated && PdbReader::undecorate(name, buf, sizeof(buf))) {
                name = buf;
            }
            _cc->add(at(rva), length, name);
            added++;
        }

        if (added > 0) {
            _cc->setDebugSymbols(true);
        }
        Log::debug("Loaded %d symbols from PDB for %s", added, module_path);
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
        loadPdbSymbols(_cc->name());
        loadUnwindTable();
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

    const char* base_name = strrchr(path, '/');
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

        // Platform-independent code expects forward slashes in library paths
        for (char* p = path; *p != 0; p++) {
            if (*p == '\\') *p = '/';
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
