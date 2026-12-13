// zipex.cpp public API.
#pragma once
#include <windows.h>
#include <cstddef>
#include <string>

// Extract the single member whose file-name tail matches `suffixLower`
// (case-insensitive, path-segment aware) from a .zip archive, writing it to
// `destPath`. The write is atomic (temp file in the same folder, then rename).
// On failure, `reason` (if non-null) receives a short human-readable cause.
bool ZipExtractToFile(const char* zipPath, const char* suffixLower,
                      const char* destPath, char* reason, size_t reasonCap);

// Same lookup, but the member is returned in memory instead of written out.
// The stock position of ANY locator in a car is needed to work out what the
// game shipped with (the tool supports more camera modes than the game has
// seat anchors for), so the stock data has to come straight from the zip.
bool ZipExtractToString(const char* zipPath, const char* suffixLower,
                        std::string& out, char* reason, size_t reasonCap);
