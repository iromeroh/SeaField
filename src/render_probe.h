#pragma once

#include "logger.h"

// Research probe for the water shader (docs/DESIGN_PLAN.md, step S0). Hooks
// CreationRendererPrivate::HDRCompositeRenderPass vfunc 7 (execute: pass, context, resources) and, once after the
// world renders and again on each Insert press (max 6 dumps), logs the native command list, the pass's resource
// handles and every resource in the frame's render-graph registry (D3D12 desc + debug name). Read-only, no drawing.
namespace RenderProbe
{
bool install(Logger& logger);
}
