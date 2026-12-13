// cameravtable.cpp - runtime discovery of the FH6 cockpit camera vtable.
//
// Why this exists: the camera vtable lives at a fixed RVA inside
// forzahorizon6.exe, and that RVA changes with every game build. A DLL
// carrying a hard-coded RVA simply does not work on any other build (and a
// wrong RVA can patch an unrelated vtable and crash the game).
//
// The game ships with an obfuscation layer: .text is encrypted on disk and
// decrypted into the image at runtime, and the camera code physically ends up
// inside the .rdata range. So discovery has to happen in memory, after the
// game has unpacked itself.
//
// The chain:
//   1. find the camera compose function by its byte signature (the function
//      the game calls through vtable slot 0x60),
//   2. map the hit back to a real function entry via the .pdata unwind
//      table (exact function boundaries, no guessing),
//   3. find the function that writes the "Driver" tag into the camera object
//      (camera+0x610) - that is the cockpit camera's own class,
//   4. walk .rdata for vtables whose slot 0x60 is the compose function; the
//      cockpit camera's vtable is the one that ALSO references the
//      Driver-tag writer, which distinguishes it from sibling camera classes
//      that share the compose function,
//   5. validate the candidate hard (see ValidateCameraVtable in fh6proxy.cpp).
//
// Everything here runs inside the game process, so it is plain pointer work.
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
int g_chaseVtStart = 0;   // set by DiscoverCameraVtables
namespace {

// Signature of the camera compose function (vtable slot 0x60). It starts
// after the standard prologue: mov rdi,rcx / mov rbx,rdx / mov rcx,[rcx+48]
// / test rcx,rcx / je / mov rax,[rcx].
// 48 bytes of the camera compose function (vtable slot 0x60), starting at its
// entry point. Long enough to be unique in the whole image - the short 16-byte
// variant also matches unrelated functions.
const unsigned char kComposeSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40,
    0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0x49, 0x48,
    0x48, 0x85, 0xC9, 0x74, 0x74, 0x48, 0x8B, 0x01, 0x48, 0x8D,
    0x54, 0x24, 0x30, 0x41, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xFF,
    0x50, 0x28
};
const size_t kComposeSigLen = sizeof(kComposeSig);

struct Section {
    const char* name = nullptr;
    uint32_t vaddr = 0;
    uint32_t vsize = 0;
    uint32_t rsize = 0;
    uint32_t raddr = 0;
};

struct Image {
    uint8_t* base = nullptr;
    uint32_t size = 0;
    Section text, rdata, pdata;
    bool haveText = false, haveRdata = false, havePdata = false;
};

bool ReadImage(Image& img)
{
    img.base = (uint8_t*)GetModuleHandleW(nullptr);   // the game itself
    if (!img.base) return false;

    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)img.base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(img.base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    img.size = nt->OptionalHeader.SizeOfImage;
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
    {
        Section s;
        s.name = (const char*)sec->Name;
        s.vaddr = sec->VirtualAddress;
        s.vsize = sec->Misc.VirtualSize;
        s.rsize = sec->SizeOfRawData;
        s.raddr = sec->PointerToRawData;
        if (strncmp(s.name, ".text", 5) == 0) { img.text = s; img.haveText = true; }
        else if (strncmp(s.name, ".rdata", 6) == 0) { img.rdata = s; img.haveRdata = true; }
        else if (strncmp(s.name, ".pdata", 6) == 0) { img.pdata = s; img.havePdata = true; }
    }
    return img.haveText && img.haveRdata;
}

// .pdata holds RUNTIME_FUNCTION { BeginAddress, EndAddress, UnwindInfo } for
// every function in the image - the exact boundaries we need.
uint32_t FunctionStart(const Image& img, uint32_t rva)
{
    if (!img.havePdata) return rva;
    const uint32_t pEnd = img.pdata.vaddr + img.pdata.vsize;
    for (uint32_t off = img.pdata.vaddr; off + 12 <= pEnd; off += 12)
    {
        const uint32_t* rf = (const uint32_t*)(img.base + off);
        if (rf[0] == 0 && rf[1] == 0) continue;
        if (rf[0] <= rva && rva < rf[1]) return rf[0];
    }
    return rva;
}

// Scan the whole image for the compose-function signature. The game decrypts
// its code into memory at runtime, so the function does NOT live in the PE's
// .text section - it ends up in the .rdata range. Scanning the entire image
// finds it wherever the unpacker put it.
uint32_t FindComposeSignature(const Image& img)
{
    const uint32_t end = img.size;
    for (uint32_t off = 0; off + kComposeSigLen <= end; )
    {
        const uint8_t* p = img.base + off;
        if (memcmp(p, kComposeSig, kComposeSigLen) == 0)
            return off;
        ++off;
    }
    return 0;
}

} // namespace

// The car locator a camera class reads its position from.
//
// The game keeps a camera definition table in its data: every camera has a
// "<class>Cam" config name and, right next to it, the car locator it uses
// (BumperHighCam -> carLocator_bumperF, HoodCam -> carLocator_hood, ...).
// Reading that table means the mapping never has to be hard-coded - a camera
// the game adds later works without a new build of the tool.
bool DiscoverClassLocator(const char* mode, char* out, size_t cap)
{
    if (!mode || !mode[0] || !out || cap == 0) return false;
    out[0] = 0;

    Image img;
    if (!ReadImage(img)) return false;
    if (!img.haveRdata) return false;

    char cfg[64];
    snprintf(cfg, sizeof(cfg), "%sCam", mode);
    const uint32_t cfgLen = (uint32_t)strlen(cfg) + 1;

    const uint32_t end = img.rdata.vaddr + img.rdata.vsize;
    for (uint32_t off = img.rdata.vaddr; off + cfgLen <= end; off++)
    {
        if (memcmp(img.base + off, cfg, cfgLen) != 0) continue;
        // the locator sits within the same entry of the table
        const uint32_t limit = (off + 0x100 < end) ? off + 0x100 : end;
        for (uint32_t k = off; k + 11 <= limit; k++)
        {
            if (memcmp(img.base + k, "carLocator_", 11) != 0) continue;
            uint32_t e = k + 11;
            while (e < end && img.base[e] >= 32 && img.base[e] < 127) e++;
            if (e == k + 11) continue;
            size_t n = e - k;   // include the "carLocator_" prefix: callers
                                // look the name up verbatim in the XML/catalog
            if (n >= cap) n = cap - 1;
            memcpy(out, img.base + k, n);
            out[n] = 0;
            return true;
        }
    }
    return false;
}


// The camera vtables of one family share most of their slots: only the
// class-specific ones (0x00, 0x10, 0x48) differ. Slot 0x38 is the same
// function in every member of the family - so it is the anchor that finds
// the WHOLE family, including the camera classes that have their own
// compose function (the wheels camera, the chase/drone cameras, ...) and
// would never be found through the compose signature alone.
static bool VtableLooksLikeCamera(const Image& img, uint32_t vtRva)
{
    if (vtRva % 8) return false;
    if (vtRva < img.rdata.vaddr) return false;
    if (vtRva + 0x68 > img.rdata.vaddr + img.rdata.vsize) return false;
    if (vtRva + 0x68 > img.size) return false;

    const uintptr_t imageBase = (uintptr_t)img.base;
    int codeSlots = 0;
    for (uint32_t k = 0; k < 0x68; k += 8)
    {
        uintptr_t v = *(const uintptr_t*)(img.base + vtRva + k);
        if (v >= imageBase && v < imageBase + img.size) codeSlots++;
    }
    return codeSlots >= 11;
}

// Collect the vtables whose slot 0x60 is the camera compose function, plus
// every sibling of that family (found through the shared slot 0x38).
// The game has several sibling camera classes (cockpit / hood / bumper /
// wheels / chase) and only the first group shares one compose function.
int DiscoverCameraVtables(uint32_t* out, int maxOut, uint32_t seedRva)
{
    if (!out || maxOut <= 0) return 0;
    int count = 0;

    Image img;
    if (!ReadImage(img)) return 0;

    const uint32_t rEnd = img.rdata.vaddr + img.rdata.vsize;
    if (rEnd > img.size) return 0;

    const uint32_t composeHit = FindComposeSignature(img);
    if (composeHit)
    {
        const uint32_t composeFn = FunctionStart(img, composeHit);
        for (uint32_t off = img.rdata.vaddr; off + 8 <= rEnd; off += 8)
        {
            if (*(const uint64_t*)(img.base + off) != (uint64_t)(img.base + composeFn))
                continue;                                   // not a slot-0x60 entry
            const uint32_t vtRva = off - 0x60;
            if (vtRva % 8) continue;
            if (vtRva < img.rdata.vaddr) continue;
            if (vtRva + 0x68 > rEnd) continue;
            if (vtRva + 0x68 > img.size) continue;

            // the slots must look like a vtable: mostly pointers into the image
            const uintptr_t imageBase = (uintptr_t)img.base;
            int codeSlots = 0;
            for (uint32_t k = 0; k < 0x68; k += 8)
            {
                uintptr_t v = *(const uintptr_t*)(img.base + vtRva + k);
                if (v >= imageBase && v < imageBase + img.size) codeSlots++;
            }
            if (codeSlots < 11) continue;

            // skip duplicates
            bool dup = false;
            for (int i = 0; i < count; i++)
                if (out[i] == vtRva) { dup = true; break; }
            if (dup) continue;

            if (count < maxOut) out[count++] = vtRva;
        }
    }

    // If the compose signature was not found (the image may not be fully
    // decrypted yet, or the build changed), seed from the validated known
    // camera vtable and let the shared slot-0x38 anchor find the family.
    // This is a fallback only - the signature result is preferred.
    if (count == 0 && seedRva && seedRva + 0x68 <= img.size &&
        VtableLooksLikeCamera(img, seedRva))
    {
        out[count++] = seedRva;
    }
    if (count == 0) return 0;

    // ---- second stage: the rest of the family --------------------------------
    // Every camera vtable of this family shares slot 0x38. Take that value
    // from the family we already found and look for every other vtable that
    // uses it - that reaches sibling camera classes (wheels etc.) that share
    // the family compose function.
    uint64_t anchor = *(const uint64_t*)(img.base + out[0] + 0x38);
    if (anchor)
    {
        for (uint32_t off = img.rdata.vaddr; off + 8 <= rEnd; off += 8)
        {
            if (*(const uint64_t*)(img.base + off) != anchor) continue;
            const uint32_t vtRva = off - 0x38;
            if (!VtableLooksLikeCamera(img, vtRva)) continue;

            bool dup = false;
            for (int i = 0; i < count; i++)
                if (out[i] == vtRva) { dup = true; break; }
            if (dup) continue;

            if (count < maxOut) out[count++] = vtRva;
            else break;
        }
    }
    // Third stage (chase-family vtables) DISABLED: patching them causes FPS
    // drop (hook runs on 15 vtables instead of 7). The swap-burst thread
    // handles the instant restore. Chase cameras don't need vtable patching.
    g_chaseVtStart = count;
    return count;
}
