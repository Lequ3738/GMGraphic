#pragma once
#include "../main.h"

// 等价 draw_sprite_ext；图集与原生 sprite 共用同一顶点批。
// rot 非 0、纹理缺失或越界等失败返回 0，调用方应回退 atlas_draw_sprite_ext。
exp_real gmg_draw_sprite_ext(gm_real id, gm_real subimg, gm_real x, gm_real y,
	gm_real xscale, gm_real yscale, gm_real rot, gm_real color, gm_real alpha);
