#ifndef HAIR_INTERFACE_VIEW_HLSLI
#define HAIR_INTERFACE_VIEW_HLSLI

// Shader interface hair.view: the host's main view, for every hair pass that reads the camera or the frame.
//
// The host implements the functions below in HairHost/hairView.hlsli (a path under its HairHost/ include prefix) and
// registers the interface with IShaderInterfaceService. The implementation reads hair's imports HairIn::Cameras and,
// when the host binds it, HairIn::Frame (HairExtension.h), by those names or by the names the host binds them to. A hair
// pass whose shader includes this header declares them and adds the interface's defines.
//
// OrgCamera HairLoadCamera()
//     The main camera: the one the host's opaque visibility (HairIn::OpaqueVisibility) was rasterized with, in the
//     layout and conventions of orgSceneContracts.hlsli.
// uint HairViewScreenHeight()
//     The frame's render height in pixels, the height hair's visibility targets have: the scale of the main view's
//     pixel error.

#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"
#include "HairHost/hairView.hlsli"

#endif // HAIR_INTERFACE_VIEW_HLSLI
