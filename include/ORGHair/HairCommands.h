#pragma once

#include "ORGHair/HairRuntime.h"

#include <ORGModuleServices/Modules/CommandService.h>
#include <ORGModuleServices/Modules/ModuleHost.h>

#include <memory>
#include <vector>

namespace org::hair {

// Registers the hair control commands with the host's command service, for its control pipe and C# scenarios (docs/hair.md
// lists their fields): hair.load, hair.attach, hair.clear, hair.selfcheck, hair.stats and the rest. Each command stays
// registered while its registration is held.
std::vector<org::modules::Registration> RegisterHairCommands(org::modules::ICommandService& commands, std::shared_ptr<HairRuntime> runtime);
// The same through the host's ICommandService. Without one it registers nothing and logs once.
std::vector<org::modules::Registration> RegisterHairCommands(org::modules::IModuleHost& host, std::shared_ptr<HairRuntime> runtime);

} // namespace org::hair
