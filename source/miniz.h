/* miniz.h - project-local decoder-only shim over the vendored miniz sources.

   Vendored upstream: https://github.com/richgel999/miniz (public domain / Unlicense)
   Only the raw-deflate decoder (miniz_tinfl.c) and its support header are used.
   The project defines its own platform macros here instead of the upstream
   top-level header so we never pull in the compressor or the zip API. */
#pragma once

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

/* ---- platform macros (x86-64 Windows) ---- */
#define MINIZ_X86_OR_X64_CPU 1
#define MINIZ_HAS_64BIT_REGISTERS 1
#define MINIZ_LITTLE_ENDIAN 1
#define MINIZ_USE_UNALIGNED_LOADS_AND_STORES 0

/* Static, in-process linkage everywhere. */
#include "miniz_export.h"

#include "miniz_common.h"
#include "miniz_tinfl.h"
