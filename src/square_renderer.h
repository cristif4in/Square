#pragma once

#include "square_internal.h"

namespace sqrl {

RendererConfig renderer_config_from_env();

void renderer_gpu_budget_policy(size_t adapter_vram_bytes,
                                size_t* per_tab_bytes,
                                size_t* browser_bytes);

} // namespace sqrl
