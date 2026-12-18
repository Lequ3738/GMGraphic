#pragma once
#include "../main.h"

// 表面深度缓冲的 GML 功能面：开关、清除、读回与 shader 采样绑定。
// 深度资源由 GMDirectX9 持有；本层负责读回纹理上传与采样器绑定。

exp_real surface_set_depth_enabled(double surface_id, double enable);
exp_real surface_get_depth_enabled(double surface_id);
exp_real surface_depth_clear(double z);
exp_real surface_depth_update(double surface_id);
exp_real surface_depth_bind(double stage, double surface_id);

void surface_depth_reset_pre();
void surface_depth_reset_post(bool recreated);
