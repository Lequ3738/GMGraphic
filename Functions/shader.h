#pragma once
#include "../main.h"
#include "structs.h"
#include <functional>

extern vert_ext vbuff_ext_int[vb_count];
extern vert_default vbuff_default_int[vb_count];
extern uint vbuff_c;
extern D3DPRIMITIVETYPE vbuff_prim;
extern bool vbuff_usevs;
extern bool vbuff_autoinc;
extern bool vbuff_use_struct;
extern bool vbuff_use_ext;

// SDF 字体着色器。init() 里按后端创建:
//   DX8 = asm ps_1.4(ps_sdf / ps_sdf_premul); DX9 = HLSL ps_2_0/3_0(ps_sdf_hlsl, smoothstep 阈值)。
extern int sdf_shader;
extern int sdf_shader_premul;
extern int sdf_shader_uniform;          // DX8: c0(scale/thickness) 句柄 = shader_get_uniform(sdf_shader, "ps.0")
extern int sdf_shader_uniform_buffer;   // DX9: "u_buffer"(thickness) 句柄
extern int sdf_shader_uniform_gamma;    // DX9: "u_gamma"(边缘软度) 句柄

// vertex_* submit: return current shader's VS handle (false = no VS / no shader).
bool vertex_current_vs(dword* vs_out);

// 设备真值读: 当前是否有像素着色器在绑(影子表, 零设备调用)。
bool device_ps_bound();

// D3DX 编译诊断 → 短报错: 错误行 + 对应源行与列位指示(^), 不倾倒全量源码。
std::string format_shader_error(const std::string& err, const char* src);

// #include VFS: 编译期包含的内存源(仅 D3D9 实际生效)。键 = #include "x" 引号内
// 原文, 大小写不敏感; set 为 upsert。启动与热重载前应全量重推(shaderDir\*.hlsli)。
exp_real shader_include_set(const char* name, const char* content);
exp_real shader_include_delete(const char* name);
exp_real shader_include_clear();

namespace gm
{
	extern int argument_list;
}

exp_real init(gm_real arg_list);

exp_str d3d_dev_get_name();
exp_real d3d_dev_get_point_max_size();
exp_real d3d_dev_get_ps_version();
exp_real d3d_dev_get_tex_max_width();
exp_real d3d_dev_get_tex_max_height();
exp_real d3d_dev_get_tex_max_stages();
exp_real d3d_dev_get_tex_mem();

// ---- Shader API(GMS2 风格, 权威文档: 桌面 "Shader API 设计.md") ----
// bundle{ps/vs}, 空字符串=passthrough; uniform=统一 map 索引, {ps_reg,vs_reg} 编码目标阶段。

// 创建 asm 着色器(D3D8/9 通用)。vs/ps 空字符串 = 不用该阶段; 双空返回 -1。
exp_real shader_create_asm(const char* vs, const char* ps);
// 创建 HLSL 着色器(单文件双入口, D3D9 only; D3D8 返回 -1)。
// vs_entry/ps_entry 空 → 用约定默认入口 mainVS/mainPS; 源码里没有则该阶段 passthrough。
exp_real shader_create(const char* src, const char* vs_entry, const char* ps_entry);
exp_real shader_destroy(double sh);      // 释放 vs/ps 对象 + 常量表 + 该 shader 的 uniform 条目
exp_real shader_set(double sh);          // 绑定 vs+ps; 自动 SetDefaults(仅 HLSL 常量表)
exp_real shader_reset();                 // 解除 shader(回 FVF), 等价 shader_set(-1)
exp_real shader_current();               // 当前绑定 shader, 无则 -1

// uniform: asm 传寄存器数字串("0"/"ps.0"/"vs.3"); HLSL 传常量名("uColor"/"ps.uColor"/"vs.uWVP")。
// 前缀大小写不敏感。找不到返回 -1。
exp_real shader_get_uniform(double sh, const char* uni);
exp_real shader_has_uniform(double sh, const char* uni);      // HLSL 专用(D3D9), 依赖常量表
exp_real shader_get_sampler_index(double sh, const char* uni);// 采样器句柄, 配 texture_set_stage

// uniform 写入: 固定参导出, GML 层变参脚本分发到 _f/_i/_b。
exp_real shader_set_uniform_f(double h, double x, double y, double z, double w);
exp_real shader_set_uniform_i(double h, double x, double y, double z, double w);
exp_real shader_set_uniform_b(double h, double x, double y, double z, double w);
exp_real shader_set_uniform_color(double h, double col, double alpha);
// 数组 uniform(一次喂多个寄存器): 三入口 = 输入值域契约, f 原样 / i 截断 int /
// b >=0.5 归一; 写入路由仍按句柄 kind 分寄存器库。可证明校验: float/int 契约
// 对 BOOL 声明报错(归一是唯一静默损坏数据的错配); SM2 侵蚀进 float 库无从校验。
// 变量名直读当前实例二维数组(GM8 数组过不了 external_call, 见 GML 侧包装)。
exp_real shader_set_uniform_f_array(double h, const char* varName);
exp_real shader_set_uniform_i_array(double h, const char* varName);
exp_real shader_set_uniform_b_array(double h, const char* varName);
// buffer uniform(一次喂多个寄存器, 值来自 buffer 插件的内存): f_buffer = GMS2 同名
// 同参(从 offset 字节起连续 count 个 buffer_f32); i/b_buffer = 本插件扩展, 与 _array
// 族同口径(i 截断 int / b 单字节 >=0.5 归一)。校验与行数钳制同 _array 族。
exp_real shader_set_uniform_f_buffer(double h, double buffer, double offset, double count);
exp_real shader_set_uniform_i_buffer(double h, double buffer, double offset, double count);
exp_real shader_set_uniform_b_buffer(double h, double buffer, double offset, double count);
// mtx_type 掩码: world=1 / view=2 / projection=4 / wvp=7。size = 写几个寄存器(默认 4)。
exp_real shader_set_uniform_matrix(double h, double mtx_type, double size);

// ---- 用户 shader 字节码缓存 + 异步编译(DX9 专属; asm 不支持缓存) ----
// 聚合缓存: 一个文件存 vs+ps 两段字节码; key = XXH64(src|vs_profile|vs_entry|ps_profile|ps_entry)。
// 新鲜度分支在 GML 侧做(shader_get_hash vs shader_cache_hash), DLL 导出保持原子。
exp_str shader_get_hash(const char* src, const char* vs_entry, const char* ps_entry); // key 的 16 位 hex 串
exp_str shader_cache_hash(const char* path);                                          // 缓存文件头 key 串; 缺失/损坏 ""
exp_real shader_create_cache(const char* path);                                       // 从缓存文件物化聚合 shader
exp_real shader_compile_begin(const char* cache_path, const char* vs_entry, const char* ps_entry);
exp_real shader_compile_add(const char* src, const char* cache_name);                 // cache_name 仅文件名(消毒)
exp_real shader_compile_end();                                                        // 结束声明并启动异步编译
exp_real shader_compile_progress();    // 0..1 进行中 / 1 成功 / -1 有失败(错误串见 shader_compile_error)
exp_real shader_compile_count();       // 当前工作流排队待编译数量(含 gpart 内部任务, 仅在确有陈旧时占 1)
exp_str shader_compile_error();        // 缓冲的首个错误串; 无则 ""
void    shader_compile_shutdown();     // 停止 worker 线程(DllMain 卸载用)

// ---- 内部: 供 gpart 等模块使用(不导出) ----
// 向当前工作流注册一个"内部编译任务": fn 在 worker 线程执行, 参数为工作流 cache_path。
// 返回 true=已加入(须在 shader_compile_begin 之后、end 之前); false=无活动工作流/已开始。
bool shader_workflow_add_internal(std::function<void(const std::string& cache_path)> fn);
// 当前工作流的 cache_path(无活动工作流返回 ""), 供 gpart 主线程侧新鲜度检查用。
std::string shader_workflow_cache_path();
// 阻塞直到当前工作流落定(无活动工作流则立即返回)。防 gpart_gpu_init 在工作流未结束时被调用的并发编译。
void shader_workflow_wait_finished();

// 采样器 stage。绑纹理用 texture_set_stage(GMS2 同名); 参数控制用 gpu_set_tex*_ext(GMS2 gpu_* 家族)。
exp_real texture_set_stage(double samp, double tex);
// 同 texture_set_stage，但图集子纹理的 stage UV 变换恒为单位阵（调用方自行算好图集 UV）。
exp_real texture_set_stage_raw(double samp, double tex);

// ---- GM8 纹理状态桥接: 先转调原生函数, 再同步 GMGraphic 采样器/图集路径 ----
// 原生 texture_set_interpolation/repeat 只写 stage0, 这里补齐其余 stage 的采样器状态;
// gpu_set_texfilter_ext 等显式设置过的 stage 在全局写入后按原值回放, 显式优先于全局。
exp_real texture_state_set_interpolation(double linear);
exp_real texture_state_set_blending(double blend);
exp_real texture_state_set_repeat(double repeat);
// 虚拟 ID 落到所属图集纹理: 图集纹理由 GMGraphic 自行上传与管理, 原生无对应项时安全空操作。
exp_real texture_state_preload(double texid);
exp_real texture_state_set_priority(double texid, double prio);
// GMS2 gpu_set_texfilter_ext, 参数扩展为 D3D 过滤值: 0=point/1=linear/2=anisotropic/3=none。
exp_real gpu_set_texfilter_ext(double sampler, double filter);
// GMS2 gpu_set_texrepeat_ext, 扩展 h/v 双轴寻址 + border 色(0→clamp, 否则 D3DTADDRESS_* 值)。
exp_real gpu_set_texrepeat_ext(double sampler, double h, double v, double border_col);
// GMS2 gpu_set_tex_max_aniso_ext。值 1,2,4,8,16。1=无。
exp_real gpu_set_tex_max_aniso_ext(double sampler, double maxaniso);
// GMS2 gpu_set_tex_mip_filter_ext。0=none/1=point/3=linear。
exp_real gpu_set_tex_mip_filter_ext(double sampler, double filter);
// D3D 扩展(无 GMS2 对等): border 寻址模式用的颜色。
exp_real gpu_set_tex_border_ext(double sampler, double col, double alpha);
exp_real gpu_set_sampler_state_ext(double sampler, double state, double value);  // D3D 扩展: 通用采样器状态(D3DSAMP_* 值)
exp_real gpu_get_sampler_state_ext(double sampler, double state);               // D3D 扩展: 查询采样器状态

// 内部助手(不导出): 清空所有纹理 stage。
void texture_clear_all();
// 内部助手(不导出): 读取 stage 的逻辑 UV→图集 UV 仿射变换 [m00,m01,m10,m11,tx,ty]。
// stage 无有效绑定时写出单位阵并返回 false。
bool texture_stage_get_uv_transform(int stage, float out[6]);
// 内部助手(不导出): stage 无绑定或 UV 变换为单位阵时返回 true。
bool texture_stage_is_identity(int stage);
// 内部助手(不导出): 自定义 shader 下无纹理图元的采样兜底 —— stage0 绑共享 1x1 白纹理,
// 其余清空。固定管线对空采样器透传顶点色, 可编程 PS 的 tex2D 返回黑 → 绑白后退化为顶点色。
void texture_bind_white_stage0();

// ---- GPU Control(GMS2 gpu_* 系列)----
// Fog 合并成一个 gpu_set_fog(不严格对齐 GMS2, 扩展 mode/density 保留 D3D 控制)。
// mode: 0=线性(默认, 用 start/end)/1=exp/2=exp2(用 density)。GML 传 4 参 → GM8 补 mode=0/density=0。
exp_real gpu_set_fog(double enable, double color, double start, double end, double mode, double density);

exp_real d3d_set_point_size(double size);
exp_real d3d_set_point_size_min(double size);
exp_real d3d_set_point_size_max(double size);
exp_real d3d_set_point_scale(double state);
exp_real d3d_set_point_scale_coef(double coef1, double coef2, double coef3);
exp_real d3d_set_point_sprite(double state);

// 颜色写掩码(GMS2 gpu_set_colorwriteenable): enable 总开关 + 各通道。全部启用时全开。
exp_real gpu_set_colorwriteenable(double enable, double r, double g, double b, double a);
exp_real gpu_set_zwriteenable(double enable);   // GMS2 同名, Z 缓冲写入
exp_real gpu_set_ztestenable(double enable);    // GMS2 同名, Z 测试开关(拆自 d3d_set_ztest)
exp_real gpu_set_ztestfunc(double func);        // GMS2 同名, Z 比较函数
exp_real gpu_set_alphatestenable(double enable);// GMS2 同名, Alpha 测试开关(拆自 d3d_set_alphatest)
exp_real gpu_set_alphatestref(double ref);      // GMS2 同名, 参考值 0-255
exp_real gpu_set_alphatestfunc(double func);    // D3D 扩展, Alpha 比较函数
exp_real gpu_set_depth(double depth);           // GMS2 同名, 深度偏移(原 d3d_set_zbias)
exp_real gpu_set_fillmode(double mode);         // GMS2 同名
exp_real gpu_set_normal_auto(double state);     // 自动归一化法线(GMS2 无对等, gpu_ 扩展)

exp_real d3d_use_ext_vertex_format(gm_real use);
exp_real d3d_primitive_begin_ext(double primitive, double textured);
// 绑定 texid 到 stage0 后开始带纹理扩展图元; 虚拟 ID 的 UV 变换由 vertex::end 自动应用。
// _raw 版本 stage0 恒为单位阵, 顶点 UV 原样透传给 shader。
exp_real d3d_primitive_begin_ext_texture(double primitive, double texid);
exp_real d3d_primitive_begin_ext_texture_raw(double primitive, double texid);
exp_real d3d_vertex_ext(double x, double y, double z, double nx, double ny, double nz, double col, double alpha, double speccol, double specalpha);
exp_real d3d_vertex_ext_tex(double set, double xtex, double ytex);
exp_real d3d_vertex_ext_next();
exp_real d3d_primitive_end_ext();
exp_real draw_primitive_begin_ext(double primitive, double textured);
exp_real draw_primitive_begin_ext_texture(double primitive, double texid);
exp_real draw_primitive_begin_ext_texture_raw(double primitive, double texid);
exp_real draw_vertex_ext(double x, double y, double col, double alpha, double speccol, double specalpha);
exp_real draw_vertex_ext_tex(double set, double xtex, double ytex);
exp_real draw_vertex_ext_next();
exp_real draw_primitive_end_ext();

namespace vertex
{
	// clear_stages: 开始前清空纹理 stage; snapshot_uv: 快照 stage UV 变换并在 end 时应用。
	void begin(D3DPRIMITIVETYPE primitive, bool autoinc, bool clear_stages, bool snapshot_uv);
	void add(float x, float y, float z, float nx, float ny, float nz, uint col, uint speccol);
	void add_tex(uint stage, float xtex, float ytex);
	void next();
	void end();

	// 批打开不整块清零顶点缓冲(见 vertex::begin), 每顶点字段由写入方全量负责:
	// z 恒 0(残留 z 会被近/远平面裁掉), ext 槽法线/高光补 0(FFP 光照/镜面行为不变);
	// 未写入的 uv stage 1-7 未定义(自定义 shader 采样未写通道自负, GMS2 同款)。
	inline void push_vertex_2d(float x, float y, float u, float v, dword c)
    {
        vbuff_use_struct = true;
        if (vbuff_use_ext)
        {
            vert_ext* vert = &vbuff_ext_int[vbuff_c++];
            vert->x = x; vert->y = y; vert->z = 0;
            vert->nx = 0; vert->ny = 0; vert->nz = 0;
            vert->c = c; vert->s = 0;
            vert->uv[0] = u; vert->uv[1] = v;
        }
        else
        {
            vert_default* vert = &vbuff_default_int[vbuff_c++];
            vert->x = x; vert->y = y; vert->z = 0; vert->c = c;
            vert->uv[0] = u; vert->uv[1] = v;
        }
    }
}