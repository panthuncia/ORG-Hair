#ifndef HAIR_INTERFACE_VIEW_V1_HLSLI
#define HAIR_INTERFACE_VIEW_V1_HLSLI

// Shader interface hair.view.v1: the host's main view, for every hair pass that reads the camera or the frame.
//
// The host implements the functions below in HairHost/hairView.v1.hlsli (a path under its HairHost/ include prefix) and
// registers the interface with IShaderInterfaceService, listing the resources its implementation reads. A hair pass
// whose shader includes this header declares those resources and adds the interface's defines.
//
// OrgCamera HairLoadCamera()
//     The main camera: the one the host's opaque visibility (HairIn::OpaqueVisibility) was rasterized with, in the
//     layout and conventions of orgSceneContracts.hlsli.
// uint HairViewScreenHeight()
//     The frame's render height in pixels, the height hair's visibility targets have: the scale of the main view's
//     pixel error.

#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"
#include "HairHost/hairView.v1.hlsli"

#endif // HAIR_INTERFACE_VIEW_V1_HLSLI
