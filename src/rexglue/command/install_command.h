#pragma once

#include "../cli_context.h"

namespace CLI {
class App;
}

namespace rexglue::cli {

void RegisterInstall(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending);

}  // namespace rexglue::cli
