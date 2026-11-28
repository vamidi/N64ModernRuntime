#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"

#include "recomp.h"
#include "helpers.hpp"

// The Controller Pak file system (osPfsInitPak, osPfsAllocateFile, osPfsFindFile,
// osPfsReadWriteFile, osPfsDeleteFile, osPfsFileState, osPfsChecker,
// osPfsNumFiles, osPfsFreeBlocks, osPfsRepairId) is implemented by the game's
// runtime in src/runtime/guest_pfs.cpp, because it has to read and write the
// emulated pak image that src/runtime/guest_pak.cpp owns. The stubs that used to
// live here all returned PFS_ERR_NOPACK, which made every save fail.
