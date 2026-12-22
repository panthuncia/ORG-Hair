#ifndef HAIR_STRUCTS_HLSLI
#define HAIR_STRUCTS_HLSLI

// The groom structs the CPU builder writes and the runtime structs the plugin uploads, shared with C++. The build
// stages these headers into an ORGHair/ folder beside the hair shaders (Plugins/Hair/CMakeLists.txt). HairLodShared.h is
// the LOD rules, the same source the CPU compiles.
#include "ORGHair/HairGPUTypes.h"
#include "ORGHair/HairRuntimeGPUTypes.h"
#include "ORGHair/HairLodShared.h"

#endif // HAIR_STRUCTS_HLSLI
