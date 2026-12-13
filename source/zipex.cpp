// zipex.cpp - minimal .zip reader for a single member file.
//
// The tool needs exactly one member ("Locators.xml") out of each car zip
// shipped in the game. This reader does End-Of-Central-Directory probing,
// walks the central directory, and inflates the member with the vendored
// miniz decoder - no PowerShell, no COM, no external process, no UI popups.
// The output is written atomically (temp file next to the target, then
// renamed), so a crash can never leave a half-written override behind.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <string>
#include "miniz.h"
#include "zipex.h"

// ---- little-endian readers --------------------------------------------
static uint16_t ZipRd16(const uint8_t* p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t ZipRd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// File-name tail match, case-insensitive, path-segment aware:
//   "Locators.xml" matches (s == 0) and "foo\bar\Locators.xml" matches (preceded by slash).
static bool ZipNameTailMatches(const char* name, uint16_t nameLen,
                               const char* suffixLower, uint16_t suffixLen)
{
    if (nameLen < suffixLen) return false;
    size_t s = nameLen - suffixLen;
    if (s != 0 && name[s - 1] != '/' && name[s - 1] != '\\') return false;
    for (uint16_t j = 0; j < suffixLen; j++)
        if (tolower((unsigned char)name[s + j]) != (unsigned char)suffixLower[j]) return false;
    return true;
}

static void ZipSetReason(char* reason, size_t cap, const char* why)
{
    if (cap) strncpy_s(reason, cap, why ? why : "", _TRUNCATE);
}

// Read the member into memory. The file-writing half lives in
// ZipExtractToFile so both callers share one implementation.
bool ZipExtractToString(const char* zipPath, const char* suffixLower,
                        std::string& out, char* reason, size_t reasonCap)
{
    if (reasonCap) reason[0] = '\0';

    FILE* f = fopen(zipPath, "rb");
    if (!f) { ZipSetReason(reason, reasonCap, "could not open car zip"); return false; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 22) { fclose(f); ZipSetReason(reason, reasonCap, "car zip is not a valid zip file"); return false; }

    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { fclose(f); ZipSetReason(reason, reasonCap, "out of memory"); return false; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) { free(buf); ZipSetReason(reason, reasonCap, "could not read car zip"); return false; }

    // ---- locate End Of Central Directory (scan the last 64K+22 bytes) ----
    const uint32_t kEocd = 0x06054b50;
    const size_t from = (sz > (65536 + 22)) ? ((size_t)sz - (65536 + 22)) : 0;
    size_t eocd = SIZE_MAX;
    for (size_t i = ((size_t)sz - 22) + 1; i-- > from;) {
        if (ZipRd32(buf + i) == kEocd) { eocd = i; break; }
    }
    if (eocd == SIZE_MAX) { free(buf); ZipSetReason(reason, reasonCap, "car zip is not a valid zip file"); return false; }

    uint32_t cdCount  = ZipRd16(buf + eocd + 10);
    uint32_t cdOffset = ZipRd32(buf + eocd + 16);
    if ((size_t)cdOffset + 46 > (size_t)sz)
    {
        free(buf); ZipSetReason(reason, reasonCap, "car zip is corrupt (central directory out of range)"); return false;
    }

    const uint32_t kCentralDirHeader = 0x02014b50;
    const uint32_t kLocalHeader      = 0x04034b50;
    const uint16_t suffixLen = (uint16_t)strlen(suffixLower);

    size_t pos = cdOffset;
    for (uint32_t n = 0; n < cdCount; n++) {
        if (pos + 46 > (size_t)sz) break;
        if (ZipRd32(buf + pos) != kCentralDirHeader) break;

        uint16_t compression = ZipRd16(buf + pos + 10);
        uint32_t compSize    = ZipRd32(buf + pos + 20);
        uint32_t uncompSize  = ZipRd32(buf + pos + 24);
        uint16_t nameLen     = ZipRd16(buf + pos + 28);
        uint16_t extraLen    = ZipRd16(buf + pos + 30);
        uint16_t commentLen  = ZipRd16(buf + pos + 32);
        uint32_t localHeader = ZipRd32(buf + pos + 42);
        const char* name     = (const char*)(buf + pos + 46);
        size_t recSize       = 46 + (size_t)nameLen + extraLen + commentLen;
        if (pos + recSize > (size_t)sz) break;

        bool match = ZipNameTailMatches(name, nameLen, suffixLower, suffixLen);
        if (!match) { pos += recSize; continue; }

        // ---- read the local header to find where the data starts ----
        if ((size_t)localHeader + 30 > (size_t)sz || ZipRd32(buf + localHeader) != kLocalHeader)
        {
            free(buf); ZipSetReason(reason, reasonCap, "car zip is corrupt (bad local header)"); return false;
        }
        uint16_t lNameLen  = ZipRd16(buf + localHeader + 26);
        uint16_t lExtraLen = ZipRd16(buf + localHeader + 28);
        size_t dataStart   = (size_t)localHeader + 30 + lNameLen + lExtraLen;
        if (dataStart + compSize > (size_t)sz)
        {
            free(buf); ZipSetReason(reason, reasonCap, "car zip is corrupt (member out of range)"); return false;
        }

        // ---- inflate (or memcpy for stored members) ----
        std::string member;
        if (compression == 0) {
            member.assign((const char*)buf + dataStart, compSize);
        } else if (compression == 8) {
            size_t outLen = 0;
            void* data = tinfl_decompress_mem_to_heap(buf + dataStart, compSize, &outLen,
                                                      TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
            if (!data)
            {
                free(buf); ZipSetReason(reason, reasonCap, "could not decompress Locators.xml from car zip"); return false;
            }
            member.assign((const char*)data, outLen);
            free(data);
        } else {
            free(buf); ZipSetReason(reason, reasonCap, "unsupported compression method in car zip"); return false;
        }
        free(buf);

        if (member.size() != (size_t)uncompSize)
        {
            ZipSetReason(reason, reasonCap, "car zip member failed integrity check"); return false;
        }

        out.assign(member);
        return true;
    }

    free(buf);
    ZipSetReason(reason, reasonCap, "Locators.xml not found in car zip");
    return false;
}

// Extract to a file, atomically (temp file in the same folder, then rename).
bool ZipExtractToFile(const char* zipPath, const char* suffixLower,
                      const char* destPath, char* reason, size_t reasonCap)
{
    std::string data;
    if (!ZipExtractToString(zipPath, suffixLower, data, reason, reasonCap))
        return false;

    char tmpPath[MAX_PATH];
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", destPath);
    FILE* outf = fopen(tmpPath, "wb");
    if (!outf)
    {
        ZipSetReason(reason, reasonCap, "override folder not writable (check folder permissions)");
        return false;
    }
    size_t wrote = fwrite(data.data(), 1, data.size(), outf);
    fclose(outf);
    if (wrote != data.size() || rename(tmpPath, destPath) != 0)
    {
        DeleteFileA(tmpPath);
        ZipSetReason(reason, reasonCap, "override folder not writable (check folder permissions)");
        return false;
    }
    return true;
}
