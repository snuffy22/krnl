// vrtl: the memory of DOS: its own data, memory blocks and program segments
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "libc/time.h"

#include <stddef.h>
#include <stdint.h>

#include <string>

namespace vrtl {

// Segments. Programs begin at 64 KiB, as those packed by EXEPACK do not run below.
constexpr uint16_t kDosData = 0x0060, kFirstBlock = 0x0100, kProgramArea = 0x0FFF, kMemoryTop = 0xA000;
constexpr uint32_t kFastKeySlow = 1, kCritErr = 2, kInDos = kCritErr + 1, kMediaId = 4, kCountry = 0x10, kLists = 0x42, kUpper = 0x80, kCollate = 0x110, kNameChars = 0x220, kNoLeadBytes = 0x240, kSft = 0x250; // in kDosData
constexpr uint32_t kCountryBytes = 34;
constexpr uint16_t kSystem = 8;                                // the owner of blocks of DOS itself

struct [[gnu::packed]] Mcb { // the header of a memory block, one paragraph
    uint8_t type;            // 'M', or 'Z' for the last one
    uint16_t owner;          // 0: free
    uint16_t size;           // paragraphs behind it
    uint8_t reserved[3];
    char name[8];
};
static_assert(sizeof(Mcb) == 16);

constexpr uint32_t kPspBytes = 0x100, kPspTop = 2, kPspVectors = 0x0A, kPspParent = 0x16, kPspHandles = 0x18, kPspEnv = 0x2C, kPspCount = 0x32, kPspTable = 0x34, kPspTail = 0x80;
constexpr uint32_t kHandles = 20, kTailMax = 126;

constexpr size_t kName = 8, kExtension = 3; // of a file

uint8_t capital(uint8_t c); // of code page 437
inline char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; }
void dos_time(time_t when, uint16_t& time, uint16_t& date);
bool is_dos_name(const char* s); // whether a host's name is one DOS can have
// The name DOS has for a file of the host: its own in capitals, or two of its characters, a hash and ~1
std::string dos_alias(const char* name);
// To the 11 characters of a directory entry; '*' becomes '?' up to the end of its part.
void pad(const std::string& s, char (&out)[kName + kExtension]);

} // namespace vrtl
