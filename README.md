# ORGHair

Strand hair as an OpenRenderGraph module: groom import and building (`HairCore`), and a runtime with simulation, level of
detail, rasterization and shading that any ORG host can register (`HairModule`).

The module reaches its host only through:

- OpenRenderGraph: `IRenderGraphExtension`, and `org::ModuleBindings`, which map hair's logical resource names
  (`HairIn::*`), symbolic anchors (`vis.*`, `shading.*`, `post.*`) and symbolic epochs onto the host's;
- ORGModuleServices: the `org::modules` services (pipelines, settings, commands, readback, device info, upscaler hints)
  and the shader interfaces in `shaders/interfaces/`, which the host implements in HLSL. The view, scene and surface-read
  implementations read `HairIn::` imports that hair's passes declare. The lighting and surface-write ones list what they
  read and write;
- `IHairSceneSource` (`include/ORGHair/HairSceneSource.h`), for attach targets, transforms, skinning and collision meshes;
- `HairFrame` (`include/ORGHair/HairExtension.h`), which the host makes once per frame and carries in the frame's host data
  (`ORGModuleServices/Modules/HostFrame.h`). A frame without one updates and records nothing.

`HairModuleBoundaryAudit` fails if anything here includes a host header, names a host resource or links a host library.

## Building

As a subdirectory of a host (BasicRenderer adds it), or on its own:

```powershell
cmake -S . -B build -DORGHAIR_OPENRENDERGRAPH_DIR=<OpenRenderGraph> -DORGHAIR_MODULE_SERVICES_DIR=<ORGModuleServices>
```

The defaults are `external/OpenRenderGraph` and `external/ORGModuleServices`. HairCore needs Alembic and nlohmann_json.

A host stages the shaders with `hair_stage_module_shaders(<target> <dir>)` and compiles them at run time from `<dir>`,
together with its own implementations of the interfaces under the `HairHost/` include prefix.

The design and the solver are documented in BasicRenderer's `docs/hair.md`.
