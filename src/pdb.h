/*
 * Copyright The async-profiler authors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PDB_H
#define _PDB_H

#ifdef _WIN32

#include <vector>
#include "arch.h"


struct PdbSymbol {
    u32 segment;      // 1-based index of the image section
    u32 offset;       // offset within the section
    u32 size;         // 0, if not known
    const char* name; // valid as long as PdbReader is alive
    bool decorated;   // true for public symbols with C++ decorated names

    bool operator<(const PdbSymbol& other) const {
        return segment != other.segment ? segment < other.segment :
               offset != other.offset ? offset < other.offset :
               decorated < other.decorated;
    }
};

// A reader of Microsoft Program Database files (MSF 7.00 container).
// Extracts function symbols only.
class PdbReader {
  private:
    void* _file;
    void* _mapping;
    const char* _base;
    u64 _file_size;

    u32 _block_size;
    u32 _num_blocks;
    u32 _num_streams;
    const u32* _stream_sizes;
    const u32** _stream_blocks;
    char* _directory;

    std::vector<char*> _buffers;

    const char* block(u32 index) const {
        return index < _num_blocks ? _base + (u64)index * _block_size : NULL;
    }

    u32 blockCount(u32 bytes) const {
        return (u32)(((u64)bytes + _block_size - 1) / _block_size);
    }

    bool readDirectory();
    char* readStream(u32 stream, u32* size);
    void readProcedures(const char* data, u32 size, std::vector<PdbSymbol>& symbols);
    void readPublics(const char* data, u32 size, std::vector<PdbSymbol>& symbols);

  public:
    PdbReader();
    ~PdbReader();

    bool open(const char* path);
    void close();

    // Checks whether PDB corresponds to the image with the given signature
    bool matches(const unsigned char* guid);

    // Collects function symbols, sorted by address. For each address, a symbol
    // with a readable name goes before a symbol with a decorated name.
    bool readSymbols(std::vector<PdbSymbol>& symbols);

    // Converts a decorated name of a public symbol to a qualified name without arguments.
    // Returns false if the name is not decorated or is too complex.
    static bool undecorate(const char* name, char* buf, size_t size);
};

#endif // _WIN32

#endif // _PDB_H
