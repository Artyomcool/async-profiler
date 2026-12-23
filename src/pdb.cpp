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
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include "pdb.h"


static const char MSF_MAGIC[] = "Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0";
const u32 MSF_MAGIC_SIZE = 32;

const u32 PDB_STREAM_INFO = 1;
const u32 PDB_STREAM_DBI = 3;

const u32 NO_STREAM = 0xffff;
const u32 NO_STREAM_SIZE = 0xffffffff;

// The limit protects from corrupted files
const u32 MAX_STREAM_SIZE = 0x40000000;

// CodeView symbol record kinds
const u16 S_THUNK32 = 0x1102;
const u16 S_PUB32 = 0x110e;
const u16 S_LPROC32 = 0x110f;
const u16 S_GPROC32 = 0x1110;
const u16 S_LPROC32_ID = 0x1146;
const u16 S_GPROC32_ID = 0x1147;
const u16 S_LPROC32_DPC = 0x1155;
const u16 S_LPROC32_DPC_ID = 0x1156;

const u32 PUBLIC_SYMBOL_FUNCTION = 0x2;

struct MsfSuperBlock {
    char magic[MSF_MAGIC_SIZE];
    u32 block_size;
    u32 free_block_map;
    u32 num_blocks;
    u32 num_directory_bytes;
    u32 unknown;
    u32 block_map_addr;
};

struct DbiHeader {
    int version_signature;
    u32 version_header;
    u32 age;
    u16 global_stream;
    u16 build_number;
    u16 public_stream;
    u16 pdb_dll_version;
    u16 sym_record_stream;
    u16 pdb_dll_rbld;
    int mod_info_size;
    int section_contribution_size;
    int section_map_size;
    int source_info_size;
    int type_server_map_size;
    u32 mfc_type_server_index;
    int optional_dbg_header_size;
    int ec_substream_size;
    u16 flags;
    u16 machine;
    u32 padding;
};

struct DbiModuleInfo {
    u32 unused1;
    char section_contribution[28];
    u16 flags;
    u16 module_sym_stream;
    u32 sym_byte_size;
    u32 c11_byte_size;
    u32 c13_byte_size;
    u16 source_file_count;
    u16 padding;
    u32 unused2;
    u32 source_file_name_index;
    u32 pdb_file_path_name_index;
    // Followed by two null-terminated strings: module name and object file name
};

#pragma pack(push, 1)

struct SymRecord {
    u16 length;  // size of the record not including this field
    u16 kind;
};

struct ProcSym {
    SymRecord header;
    u32 parent;
    u32 end;
    u32 next;
    u32 code_size;
    u32 dbg_start;
    u32 dbg_end;
    u32 type_index;
    u32 offset;
    u16 segment;
    u8 flags;
    char name[1];
};

struct ThunkSym {
    SymRecord header;
    u32 parent;
    u32 end;
    u32 next;
    u32 offset;
    u16 segment;
    u16 code_size;
    u8 ordinal;
    char name[1];
};

struct PublicSym {
    SymRecord header;
    u32 flags;
    u32 offset;
    u16 segment;
    char name[1];
};

#pragma pack(pop)


PdbReader::PdbReader() :
    _file(INVALID_HANDLE_VALUE), _mapping(NULL), _base(NULL), _file_size(0),
    _block_size(0), _num_blocks(0), _num_streams(0),
    _stream_sizes(NULL), _stream_blocks(NULL), _directory(NULL) {
}

PdbReader::~PdbReader() {
    close();
}

void PdbReader::close() {
    for (size_t i = 0; i < _buffers.size(); i++) {
        free(_buffers[i]);
    }
    _buffers.clear();

    free(_stream_blocks);
    _stream_blocks = NULL;
    free(_directory);
    _directory = NULL;
    _num_streams = 0;

    if (_base != NULL) {
        UnmapViewOfFile(_base);
        _base = NULL;
    }
    if (_mapping != NULL) {
        CloseHandle((HANDLE)_mapping);
        _mapping = NULL;
    }
    if (_file != INVALID_HANDLE_VALUE) {
        CloseHandle((HANDLE)_file);
        _file = INVALID_HANDLE_VALUE;
    }
}

bool PdbReader::open(const char* path) {
    close();

    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    _file = file;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || (u64)size.QuadPart < sizeof(MsfSuperBlock)) {
        return false;
    }
    _file_size = size.QuadPart;

    _mapping = CreateFileMappingA(file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (_mapping == NULL) {
        return false;
    }

    _base = (const char*)MapViewOfFile((HANDLE)_mapping, FILE_MAP_READ, 0, 0, 0);
    if (_base == NULL) {
        return false;
    }

    const MsfSuperBlock* sb = (const MsfSuperBlock*)_base;
    if (memcmp(sb->magic, MSF_MAGIC, MSF_MAGIC_SIZE) != 0) {
        return false;
    }

    _block_size = sb->block_size;
    if (_block_size < 512 || _block_size > 65536 || (_block_size & (_block_size - 1)) != 0) {
        return false;
    }

    _num_blocks = sb->num_blocks;
    if ((u64)_num_blocks * _block_size > _file_size) {
        // Tolerate truncated files: never read past the mapped size
        _num_blocks = (u32)(_file_size / _block_size);
    }

    return readDirectory();
}

// Stream directory is itself stored in blocks listed in the block map
bool PdbReader::readDirectory() {
    const MsfSuperBlock* sb = (const MsfSuperBlock*)_base;
    u32 dir_bytes = sb->num_directory_bytes;
    if (dir_bytes < sizeof(u32) || dir_bytes > MAX_STREAM_SIZE) {
        return false;
    }

    u32 dir_blocks = blockCount(dir_bytes);
    u32 map_blocks = blockCount(dir_blocks * sizeof(u32));
    if ((u64)sb->block_map_addr + map_blocks > _num_blocks) {
        return false;
    }
    const u32* block_map = (const u32*)block(sb->block_map_addr);

    _directory = (char*)malloc((size_t)dir_blocks * _block_size);
    if (_directory == NULL) {
        return false;
    }
    for (u32 i = 0; i < dir_blocks; i++) {
        const char* src = block(block_map[i]);
        if (src == NULL) {
            return false;
        }
        memcpy(_directory + (size_t)i * _block_size, src, _block_size);
    }

    const u32* dir = (const u32*)_directory;
    const u32* dir_end = (const u32*)(_directory + dir_bytes);
    u32 num_streams = dir[0];
    if (num_streams > (dir_bytes - sizeof(u32)) / sizeof(u32)) {
        return false;
    }

    _stream_sizes = dir + 1;
    _stream_blocks = (const u32**)calloc(num_streams, sizeof(u32*));
    if (_stream_blocks == NULL) {
        return false;
    }

    const u32* blocks = _stream_sizes + num_streams;
    for (u32 i = 0; i < num_streams; i++) {
        u32 size = _stream_sizes[i];
        u32 count = size == NO_STREAM_SIZE ? 0 : blockCount(size);
        if (count > (u32)(dir_end - blocks)) {
            return false;
        }
        _stream_blocks[i] = blocks;
        blocks += count;
    }

    _num_streams = num_streams;
    return true;
}

// Copies contents of a stream to a contiguous buffer owned by the reader
char* PdbReader::readStream(u32 stream, u32* size) {
    if (stream >= _num_streams) {
        return NULL;
    }

    u32 stream_size = _stream_sizes[stream];
    if (stream_size == NO_STREAM_SIZE || stream_size == 0 || stream_size > MAX_STREAM_SIZE) {
        return NULL;
    }

    u32 count = blockCount(stream_size);
    char* buf = (char*)malloc((size_t)count * _block_size + 1);
    if (buf == NULL) {
        return NULL;
    }

    const u32* blocks = _stream_blocks[stream];
    for (u32 i = 0; i < count; i++) {
        const char* src = block(blocks[i]);
        if (src == NULL) {
            free(buf);
            return NULL;
        }
        memcpy(buf + (size_t)i * _block_size, src, _block_size);
    }
    // Make sure that the last string in the stream is terminated
    buf[stream_size] = 0;

    _buffers.push_back(buf);
    *size = stream_size;
    return buf;
}

bool PdbReader::matches(const unsigned char* guid) {
    struct InfoHeader {
        u32 version;
        u32 signature;
        u32 age;
        unsigned char guid[16];
    };

    u32 size;
    const InfoHeader* info = (const InfoHeader*)readStream(PDB_STREAM_INFO, &size);
    return info != NULL && size >= sizeof(InfoHeader) && memcmp(info->guid, guid, sizeof(info->guid)) == 0;
}

// Functions with full debug info: names are not decorated, sizes are known
void PdbReader::readProcedures(const char* data, u32 size, std::vector<PdbSymbol>& symbols) {
    u32 pos = 0;
    while (pos + sizeof(SymRecord) <= size) {
        const SymRecord* rec = (const SymRecord*)(data + pos);
        u32 next = pos + sizeof(rec->length) + rec->length;
        if (rec->length < sizeof(rec->kind) || next > size) {
            break;
        }

        PdbSymbol symbol;
        symbol.decorated = false;

        switch (rec->kind) {
            case S_LPROC32:
            case S_GPROC32:
            case S_LPROC32_ID:
            case S_GPROC32_ID:
            case S_LPROC32_DPC:
            case S_LPROC32_DPC_ID:
                if (next - pos > sizeof(ProcSym)) {
                    const ProcSym* proc = (const ProcSym*)rec;
                    symbol.segment = proc->segment;
                    symbol.offset = proc->offset;
                    symbol.size = proc->code_size;
                    symbol.name = proc->name;
                    if (memchr(proc->name, 0, next - pos - offsetof(ProcSym, name)) != NULL && proc->name[0] != 0) {
                        symbols.push_back(symbol);
                    }
                }
                break;
            case S_THUNK32:
                if (next - pos > sizeof(ThunkSym)) {
                    const ThunkSym* thunk = (const ThunkSym*)rec;
                    symbol.segment = thunk->segment;
                    symbol.offset = thunk->offset;
                    symbol.size = thunk->code_size;
                    symbol.name = thunk->name;
                    if (memchr(thunk->name, 0, next - pos - offsetof(ThunkSym, name)) != NULL && thunk->name[0] != 0) {
                        symbols.push_back(symbol);
                    }
                }
                break;
        }

        pos = next;
    }
}

// Public symbols are the only ones available in stripped PDB files
void PdbReader::readPublics(const char* data, u32 size, std::vector<PdbSymbol>& symbols) {
    u32 pos = 0;
    while (pos + sizeof(SymRecord) <= size) {
        const SymRecord* rec = (const SymRecord*)(data + pos);
        u32 next = pos + sizeof(rec->length) + rec->length;
        if (rec->length < sizeof(rec->kind) || next > size) {
            break;
        }

        if (rec->kind == S_PUB32 && next - pos > sizeof(PublicSym)) {
            const PublicSym* pub = (const PublicSym*)rec;
            if ((pub->flags & PUBLIC_SYMBOL_FUNCTION) != 0 && pub->name[0] != 0 &&
                    memchr(pub->name, 0, next - pos - offsetof(PublicSym, name)) != NULL) {
                PdbSymbol symbol;
                symbol.segment = pub->segment;
                symbol.offset = pub->offset;
                symbol.size = 0;
                symbol.name = pub->name;
                symbol.decorated = true;
                symbols.push_back(symbol);
            }
        }

        pos = next;
    }
}

bool PdbReader::readSymbols(std::vector<PdbSymbol>& symbols) {
    u32 dbi_size;
    const char* dbi = readStream(PDB_STREAM_DBI, &dbi_size);
    if (dbi == NULL || dbi_size < sizeof(DbiHeader)) {
        return false;
    }

    const DbiHeader* header = (const DbiHeader*)dbi;
    if (header->version_signature != -1 || header->mod_info_size < 0 ||
            (u32)header->mod_info_size > dbi_size - sizeof(DbiHeader)) {
        return false;
    }

    // Symbols of each compilation unit are stored in a separate stream
    const char* mod = dbi + sizeof(DbiHeader);
    const char* mod_end = mod + header->mod_info_size;
    while (mod + sizeof(DbiModuleInfo) < mod_end) {
        const DbiModuleInfo* info = (const DbiModuleInfo*)mod;

        const char* module_name = mod + sizeof(DbiModuleInfo);
        const char* module_name_end = (const char*)memchr(module_name, 0, mod_end - module_name);
        if (module_name_end == NULL) {
            break;
        }
        const char* obj_name = module_name_end + 1;
        const char* obj_name_end = (const char*)memchr(obj_name, 0, mod_end - obj_name);
        if (obj_name_end == NULL) {
            break;
        }

        if (info->module_sym_stream != NO_STREAM && info->sym_byte_size > sizeof(u32)) {
            u32 stream_size;
            const char* stream = readStream(info->module_sym_stream, &stream_size);
            if (stream != NULL && info->sym_byte_size <= stream_size) {
                // The stream starts with a 4-byte signature
                readProcedures(stream + sizeof(u32), info->sym_byte_size - sizeof(u32), symbols);
            }
        }

        size_t entry_size = (obj_name_end + 1 - mod + 3) & ~(size_t)3;
        mod += entry_size;
    }

    if (header->sym_record_stream != NO_STREAM) {
        u32 stream_size;
        const char* stream = readStream(header->sym_record_stream, &stream_size);
        if (stream != NULL) {
            readPublics(stream, stream_size, symbols);
        }
    }

    std::sort(symbols.begin(), symbols.end());
    return true;
}

// Handles the most common forms of decorated names:
//   ?name@Scope1@Scope2@@...   ->  Scope2::Scope1::name
//   ??0Class@Scope@@...        ->  Scope::Class::Class
//   ??1Class@Scope@@...        ->  Scope::Class::~Class
bool PdbReader::undecorate(const char* name, char* buf, size_t size) {
    if (name[0] != '?' || size == 0) {
        return false;
    }

    const char* p = name + 1;
    char special = 0;
    if (*p == '?') {
        // Constructors and destructors; operators are not supported
        special = p[1];
        if (special != '0' && special != '1') {
            return false;
        }
        p += 2;
    }

    const char* parts[16];
    size_t lengths[16];
    int count = 0;

    while (*p != '@') {
        // Templates and back references need a full-fledged demangler
        if (*p == '?' || *p == 0 || (*p >= '0' && *p <= '9') || count >= 16) {
            return false;
        }
        const char* end = strchr(p, '@');
        if (end == NULL) {
            return false;
        }
        parts[count] = p;
        lengths[count] = end - p;
        count++;
        p = end + 1;
    }

    if (count == 0) {
        return false;
    }

    // Name fragments are listed from the innermost scope to the outermost
    size_t pos = 0;
    for (int i = count - 1; i >= 0; i--) {
        if (pos + lengths[i] + 2 >= size) {
            return false;
        }
        memcpy(buf + pos, parts[i], lengths[i]);
        pos += lengths[i];
        if (i > 0) {
            buf[pos++] = ':';
            buf[pos++] = ':';
        }
    }

    if (special != 0) {
        // The innermost fragment is the class name
        if (pos + lengths[0] + 4 >= size) {
            return false;
        }
        buf[pos++] = ':';
        buf[pos++] = ':';
        if (special == '1') {
            buf[pos++] = '~';
        }
        memcpy(buf + pos, parts[0], lengths[0]);
        pos += lengths[0];
    }

    buf[pos] = 0;
    return true;
}

#endif // _WIN32
